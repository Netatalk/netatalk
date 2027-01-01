/*
 * Spotlight Xapian backend for Netatalk.
 *
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

/*!
 * @file
 * @brief Spotlight Xapian backend: coordinated index maintenance and queries
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <talloc.h>

#include <atalk/cnid.h>
#include <atalk/errchk.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/spotlight.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "etc/afpd/volume.h"
#include "etc/spotlight/sl_backends.h"
#include "etc/spotlight/spotlight_private.h"
#include "etc/spotlight/xapian/sl_xapian.h"
#include "etc/spotlight/xapian/sl_xapian_lock.h"
#include "etc/spotlight/xapian/sl_xapian_queue.h"

#define SL_XAPIAN_PAGE_SIZE 20
#define SL_XAPIAN_DB_ID_MAX 128
/* The Spotlight state directory, and in it the root-only index directory */
#define SL_XAPIAN_STATE_DIR _PATH_STATEDIR "spotlight"
#define SL_XAPIAN_INDEX_NAME "xapian"
#define SL_XAPIAN_INDEX_DIR SL_XAPIAN_STATE_DIR "/" SL_XAPIAN_INDEX_NAME
#define SL_XAPIAN_DB_SUBDIR "db"
/* An untrusted index directory gets one look per pass: one to move it aside,
 * one for the directory made in its place, one for a session racing us */
#define SL_XAPIAN_STORAGE_PASSES 3
/* Default retry backoff after a failed or partial scan (seconds) */
#define SL_XAPIAN_DEFAULT_RETRY_SEC 60
/* Default periodic reconciliation age for multi-protocol volumes (seconds) */
#define SL_XAPIAN_DEFAULT_MULTIPROTO_AGE_SEC 300
/* Bounded wait for a concurrent session finishing an initial baseline (ms) */
#define SL_XAPIAN_DEFAULT_INIT_WAIT_MS 5000
#define SL_XAPIAN_INIT_POLL_MS 50

struct sl_xapian_query {
    char **paths;
    size_t count;
    size_t pos;
};

/*!
 * @brief Switch to the owner of the Xapian indexes, root
 *
 * The indexes live in a directory only their owner can enter, so the C++
 * wrapper makes every libxapian call, a database's destruction included,
 * between this call and sl_xapian_unbecome_index_owner(). The files being
 * indexed are read as the session in between. A server not run as root,
 * single-user mode included, owns its indexes itself, and the call does
 * nothing. Calls nest.
 */
void sl_xapian_become_index_owner(void)
{
    become_root();
}

/*!
 * @brief Return from sl_xapian_become_index_owner() to the session's euid
 */
void sl_xapian_unbecome_index_owner(void)
{
    unbecome_root();
}

/*!
 * @brief Open a state directory below a directory descriptor, creating it
 *        with a mode first when it is missing
 *
 * The open refuses a symbolic link as the last component.
 *
 * @param[in]  dirfd  descriptor of the parent, or AT_FDCWD
 * @param[in]  name   directory
 * @param[in]  mode   mode of a new directory
 * @param[out] st     receives the status of the directory opened
 * @returns a descriptor, or -1 with errno set
 */
static int sl_xapian_open_state_dir(int dirfd, const char *name, mode_t mode,
                                    struct stat *st)
{
    int fd;

    if (mkdirat(dirfd, name, mode) != 0 && errno != EEXIST) {
        return -1;
    }

    fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, st) != 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    return fd;
}

/*!
 * @brief Move an untrusted entry out of the way of a volume's index
 *
 * @param[in] index_fd  descriptor of the index directory
 * @param[in] db_id     name of the volume's index
 * @param[in] judged    status of the entry the caller found untrusted
 * @returns 0, or -1 with errno set
 */
static int sl_xapian_move_aside(int index_fd, const char *db_id,
                                const struct stat *judged)
{
    char aside[256];
    struct stat now;
    int len;

    if (fstatat(index_fd, db_id, &now, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? 0 : -1;
    }

    if (now.st_dev != judged->st_dev || now.st_ino != judged->st_ino) {
        return 0;
    }

    len = snprintf(aside, sizeof(aside), "%s~untrusted-%jd-%jd", db_id,
                   (intmax_t)time(NULL), (intmax_t)getpid());

    if (len < 0 || (size_t)len >= sizeof(aside)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (renameat(index_fd, db_id, index_fd, aside) != 0) {
        return errno == ENOENT ? 0 : -1;
    }

    LOG(log_warning, logtype_sl,
        "xapian backend: %s/%s was not the index owner's alone, moved it to "
        "%s/%s; the index is rebuilt, remove the old one",
        SL_XAPIAN_INDEX_DIR, db_id, SL_XAPIAN_INDEX_DIR, aside);
    return 0;
}

/*!
 * @brief Make sure the per-volume state directory is the index owner's alone
 *
 * @param[in]  index_fd  descriptor of the index root directory
 * @param[in]  db_id     name of the volume's state directory
 * @param[in]  owner     euid of the index owner
 * @param[out] errbuf    receives the error text
 * @param[in]  errlen    size of errbuf
 * @returns 0, or -1 with the reason in errbuf
 */
static int sl_xapian_prepare_index_dir(int index_fd, const char *db_id,
                                       uid_t owner, char *errbuf,
                                       size_t errlen)
{
    for (int pass = 0; pass < SL_XAPIAN_STORAGE_PASSES; pass++) {
        struct stat st;
        int fd = sl_xapian_open_state_dir(index_fd, db_id, 0700, &st);

        if (fd >= 0) {
            close(fd);

            if (st.st_uid == owner
                    && (st.st_mode & (S_IRWXG | S_IRWXO)) == 0) {
                return 0;
            }
        } else {
            int saved_errno = errno;

            if (fstatat(index_fd, db_id, &st, AT_SYMLINK_NOFOLLOW) != 0
                    || S_ISDIR(st.st_mode)) {
                snprintf(errbuf, errlen, "%s/%s: %s", SL_XAPIAN_INDEX_DIR,
                         db_id, strerror(saved_errno));
                return -1;
            }
        }

        if (sl_xapian_move_aside(index_fd, db_id, &st) != 0) {
            snprintf(errbuf, errlen, "%s/%s: can't move it aside: %s",
                     SL_XAPIAN_INDEX_DIR, db_id, strerror(errno));
            return -1;
        }
    }

    snprintf(errbuf, errlen, "%s/%s: still not the index owner's alone",
             SL_XAPIAN_INDEX_DIR, db_id);
    return -1;
}

/*!
 * @brief Ensure the Xapian database subdirectory exists inside vol_state_dir
 *        with owner-only 0700 permissions
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[out] db_path        receives "<vol_state_dir>/db"
 * @param[in]  db_path_len    capacity of db_path
 * @param[out] errbuf         receives error message on failure
 * @param[in]  errlen         size of errbuf
 * @returns 0 on success, or -1 on error
 */
static int sl_xapian_ensure_db_subdir(const char *vol_state_dir,
                                      char *db_path,
                                      size_t db_path_len,
                                      char *errbuf,
                                      size_t errlen)
{
    int state_fd = -1;
    int db_fd = -1;
    struct stat st;
    int len;
    int ret = -1;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        snprintf(errbuf, errlen, "missing Xapian state directory");
        return -1;
    }

    len = snprintf(db_path, db_path_len, "%s/%s",
                   vol_state_dir, SL_XAPIAN_DB_SUBDIR);

    if (len < 0 || (size_t)len >= db_path_len) {
        snprintf(errbuf, errlen, "Xapian database path too long");
        return -1;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open(vol_state_dir,
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (state_fd < 0) {
        snprintf(errbuf, errlen, "%s: %s", vol_state_dir, strerror(errno));
        goto cleanup;
    }

    if (fstat(state_fd, &st) != 0
            || !S_ISDIR(st.st_mode)
            || st.st_uid != owner
            || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        snprintf(errbuf, errlen, "%s must be owner-only (uid %ju)",
                 vol_state_dir, (uintmax_t)owner);
        goto cleanup;
    }

    db_fd = sl_xapian_open_state_dir(state_fd, SL_XAPIAN_DB_SUBDIR, 0700, &st);

    if (db_fd < 0) {
        snprintf(errbuf, errlen, "%s: %s", db_path, strerror(errno));
        goto cleanup;
    }

    if (st.st_uid != owner || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        snprintf(errbuf, errlen, "%s must be owner-only (uid %ju)",
                 db_path, (uintmax_t)owner);
        goto cleanup;
    }

    ret = 0;
cleanup:

    if (db_fd >= 0) {
        close(db_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Make the owner-only storage of a volume's Xapian index ready
 *
 * @param[in]  db_id   name of the volume's index
 * @param[out] errbuf  receives the error text
 * @param[in]  errlen  size of errbuf
 * @returns 0, or -1 with the reason in errbuf
 */
static int sl_xapian_prepare_storage(const char *db_id, char *errbuf,
                                     size_t errlen)
{
    struct stat st;
    int state_fd = -1;
    int index_fd = -1;
    int ret = -1;
    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = sl_xapian_open_state_dir(AT_FDCWD, SL_XAPIAN_STATE_DIR, 0755,
                                        &st);

    if (state_fd < 0) {
        snprintf(errbuf, errlen, "%s: %s", SL_XAPIAN_STATE_DIR,
                 strerror(errno));
        goto cleanup;
    }

    if (st.st_uid != owner || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        snprintf(errbuf, errlen,
                 "%s must be owned by uid %ju and not writable by group or "
                 "others", SL_XAPIAN_STATE_DIR, (uintmax_t)owner);
        goto cleanup;
    }

    index_fd = sl_xapian_open_state_dir(state_fd, SL_XAPIAN_INDEX_NAME, 0700,
                                        &st);

    if (index_fd < 0) {
        snprintf(errbuf, errlen, "%s: %s", SL_XAPIAN_INDEX_DIR,
                 strerror(errno));
        goto cleanup;
    }

    if (st.st_uid != owner) {
        snprintf(errbuf, errlen, "%s must be owned by uid %ju",
                 SL_XAPIAN_INDEX_DIR, (uintmax_t)owner);
        goto cleanup;
    }

    if ((st.st_mode & 07777) != 0700) {
        if (fchmod(index_fd, 0700) != 0) {
            snprintf(errbuf, errlen, "%s: can't make it owner-only: %s",
                     SL_XAPIAN_INDEX_DIR, strerror(errno));
            goto cleanup;
        }

        LOG(log_note, logtype_sl,
            "xapian backend: made %s owner-only, mode 0700",
            SL_XAPIAN_INDEX_DIR);
    }

    ret = sl_xapian_prepare_index_dir(index_fd, db_id, owner, errbuf, errlen);
cleanup:

    if (index_fd >= 0) {
        close(index_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Order two 64-bit host-order CNIDs, for bsearch over the client filter
 *
 * @param[in] p1  first CNID
 * @param[in] p2  second CNID
 * @returns -1, 0, or 1
 */
static int cnid_comp_fn(const void *p1, const void *p2)
{
    const uint64_t *c1 = p1;
    const uint64_t *c2 = p2;

    if (*c1 == *c2) {
        return 0;
    }

    return (*c1 < *c2) ? -1 : 1;
}

/*!
 * @brief Tell whether a byte may appear in a Xapian database ID
 *
 * @param[in] c  byte
 * @returns true for an ASCII letter, a digit, '-', '_', or '.'
 */
static bool sl_xapian_db_id_char_safe(unsigned char c)
{
    return (c >= 'A' && c <= 'Z')
           || (c >= 'a' && c <= 'z')
           || (c >= '0' && c <= '9')
           || c == '-' || c == '_' || c == '.';
}

/*!
 * @brief Fold the bytes of a string into a 64-bit FNV-1a hash
 *
 * @param[in] hash  running hash
 * @param[in] s     string, or NULL to add nothing
 * @returns the updated hash
 */
static uint64_t sl_xapian_fnv1a_update(uint64_t hash, const char *s)
{
    while (s != NULL && *s != '\0') {
        hash ^= (unsigned char) * s++;
        hash *= 1099511628211ULL;
    }

    return hash;
}

/*!
 * @brief Tell whether an ID can name a Xapian database directory as it is
 *
 * @param[in] id  candidate ID, or NULL
 * @returns true for a safe ID
 */
static bool sl_xapian_db_id_safe(const char *id)
{
    size_t len;

    if (id == NULL || id[0] == '\0') {
        return false;
    }

    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) {
        return false;
    }

    len = strnlen(id, SL_XAPIAN_DB_ID_MAX + 1);

    if (len > SL_XAPIAN_DB_ID_MAX) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        if (!sl_xapian_db_id_char_safe((unsigned char)id[i])) {
            return false;
        }
    }

    return true;
}

/*!
 * @brief Hash an unsafe ID and the volume path into a 64-bit FNV-1a value
 *
 * @param[in] vol  volume, or NULL
 * @param[in] id   ID
 * @returns the hash
 */
static uint64_t sl_xapian_db_id_hash(const struct vol *vol, const char *id)
{
    uint64_t hash = 1469598103934665603ULL;
    hash = sl_xapian_fnv1a_update(hash, id);
    hash = sl_xapian_fnv1a_update(hash, "\xff");
    return sl_xapian_fnv1a_update(hash, vol ? vol->v_path : NULL);
}

/*!
 * @brief Return the directory name of a volume's Xapian state directory
 *
 * @param[in] mem_ctx  talloc context for the name
 * @param[in] vol      volume
 * @returns the name, or NULL when talloc fails
 */
static char *sl_xapian_db_id(TALLOC_CTX *mem_ctx, const struct vol *vol)
{
    const char *uuid = vol->v_uuid && vol->v_uuid[0] != '\0'
                       ? vol->v_uuid : vol->v_localname;

    if (uuid == NULL || uuid[0] == '\0') {
        uuid = "unknown";
    }

    if (sl_xapian_db_id_safe(uuid)) {
        return talloc_strdup(mem_ctx, uuid);
    }

    return talloc_asprintf(mem_ctx, "unsafe-%016" PRIx64,
                           sl_xapian_db_id_hash(vol, uuid));
}

/*!
 * @brief Return the path of a volume's Xapian state directory
 *
 * @param[in] mem_ctx  talloc context for the path
 * @param[in] db_id    name from sl_xapian_db_id(), or NULL
 * @returns the path, or NULL without a name or when talloc fails
 */
static char *sl_xapian_vol_state_dir(TALLOC_CTX *mem_ctx, const char *db_id)
{
    if (db_id == NULL) {
        return NULL;
    }

    return talloc_asprintf(mem_ctx, SL_XAPIAN_INDEX_DIR "/%s", db_id);
}

/*!
 * @brief Return the volume UUID that the index metadata records, or the local
 *        name without one
 *
 * @param[in] vol  volume, or NULL
 * @returns the UUID, the local name, or ""
 */
static const char *sl_xapian_volume_uuid(const struct vol *vol)
{
    if (vol == NULL) {
        return "";
    }

    if (vol->v_uuid != NULL && vol->v_uuid[0] != '\0') {
        return vol->v_uuid;
    }

    if (vol->v_localname != NULL && vol->v_localname[0] != '\0') {
        return vol->v_localname;
    }

    return "";
}

/*!
 * @brief Decide whether a volume's index needs a maintenance scan
 *
 * @param[in] info             shared metadata snapshot from inspect_index
 * @param[in] has_queue_work   true if pending/ or claimed/ has recovery work
 * @param[in] multi_protocol   true if volume is configured with multi protocol
 * @param[in] scan_age_sec     periodic rescan interval for multi-protocol vols
 * @param[in] now              current wall time
 * @returns true when a full scan is due
 */
static bool sl_xapian_scan_needed(const sl_xapian_index_info_t *info,
                                  bool has_queue_work,
                                  bool multi_protocol,
                                  time_t scan_age_sec,
                                  time_t now)
{
    if (!info->has_baseline) {
        return true;
    }

    if (has_queue_work) {
        return true;
    }

    if (info->coverage != SL_XAPIAN_COVERAGE_COMPLETE) {
        return true;
    }

    if (multi_protocol && scan_age_sec > 0
            && (info->last_scan_time == 0
                || now < info->last_scan_time
                || (now - info->last_scan_time) >= scan_age_sec)) {
        return true;
    }

    return false;
}

/*!
 * @brief Check whether a retry backoff window is still active after a recent
 *        failure or partial scan
 *
 * @param[in] vol_state_dir       per-volume root-only state directory
 * @param[in] retry_interval_sec  backoff duration in seconds
 * @param[in] now                 current wall time
 * @returns true when maintenance should wait before retrying
 */
static bool sl_xapian_in_retry_backoff(const char *vol_state_dir,
                                       time_t retry_interval_sec,
                                       time_t now)
{
    if (retry_interval_sec <= 0) {
        return false;
    }

    time_t last_fail = sl_xapian_state_last_failure(vol_state_dir);

    if (last_fail <= 0 || now < last_fail) {
        return false;
    }

    return (now - last_fail) < retry_interval_sec;
}

/*!
 * @brief Execute a full reconciliation scan while holding the per-volume
 *        maintenance lock
 *
 * Follows the required ownership order:
 * 1. Claim pending requests & adopt abandoned claimed batches before traversal.
 * 2. Open the writer (no DB_RETRY_LOCK) and verify identity.
 * 3. Reconcile the volume in one transaction.
 * 4. Commit or roll back, then close the writer.
 * 5. On complete coverage: acknowledge ONLY the claimed batches and clear
 *    failure backoff. On partial coverage: commit the usable baseline, keep a
 *    pending recovery request, and record failure time for retry backoff.
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[in]  db_path        "<vol_state_dir>/db"
 * @param[in]  volume_path    volume root path
 * @param[in]  volume_uuid    volume UUID
 * @param[out] errbuf         optional error buffer
 * @param[in]  errlen         size of errbuf
 * @returns SL_XAPIAN_OK, SL_XAPIAN_PARTIAL, SL_XAPIAN_BUSY,
 *          SL_XAPIAN_IDENTITY_MISMATCH, or SL_XAPIAN_ERROR
 */
static sl_xapian_status_t sl_xapian_run_full_scan_locked(
    const char *vol_state_dir,
    const char *db_path,
    const char *volume_path,
    const char *volume_uuid,
    char *errbuf,
    size_t errlen)
{
    sl_xapian_claim_t claim;
    sl_xapian_writer_t *writer = NULL;
    bool partial = false;
    sl_xapian_status_t status;
    char aux_err[256] = {0};
    memset(&claim, 0, sizeof(claim));

    if (sl_xapian_queue_claim(vol_state_dir, &claim, errbuf, errlen) != 0) {
        return SL_XAPIAN_ERROR;
    }

    status = sl_xapian_writer_open(db_path, volume_path, volume_uuid, true,
                                   &writer, errbuf, errlen);

    if (status != SL_XAPIAN_OK) {
        if (status == SL_XAPIAN_BUSY) {
            /*
             * External tool holds Xapian's lock even though Netatalk holds
             * maint.lock: never remove flintlock; preserve recovery request.
             */
            LOG(log_warning, logtype_sl,
                "xapian backend: external lock contention on %s: %s",
                db_path, errbuf ? errbuf : "");

            if (claim.count == 0) {
                (void)sl_xapian_queue_publish(vol_state_dir, aux_err,
                                              sizeof(aux_err));
            }
        }

        sl_xapian_claim_free(&claim);
        return status;
    }

    status = sl_xapian_writer_reconcile(writer, &partial, errbuf, errlen);

    if (status != SL_XAPIAN_OK && status != SL_XAPIAN_PARTIAL) {
        sl_xapian_writer_close(writer);
        (void)sl_xapian_state_record_failure(vol_state_dir, time(NULL));

        if (claim.count == 0) {
            (void)sl_xapian_queue_publish(vol_state_dir, aux_err,
                                          sizeof(aux_err));
        }

        sl_xapian_claim_free(&claim);
        return status;
    }

    sl_xapian_status_t commit_status = sl_xapian_writer_commit(writer, errbuf,
                                                               errlen);
    sl_xapian_writer_close(writer);

    if (commit_status != SL_XAPIAN_OK) {
        (void)sl_xapian_state_record_failure(vol_state_dir, time(NULL));
        sl_xapian_claim_free(&claim);
        return commit_status;
    }

    if (partial) {
        /*
         * Usable baseline committed with partial coverage: keep recovery
         * pending and apply retry backoff.
         */
        (void)sl_xapian_state_record_failure(vol_state_dir, time(NULL));

        if (claim.count == 0) {
            (void)sl_xapian_queue_publish(vol_state_dir, aux_err,
                                          sizeof(aux_err));
        }

        sl_xapian_claim_free(&claim);
        LOG(log_warning, logtype_sl,
            "xapian backend: reconcile for %s completed with partial coverage",
            volume_path);
        return SL_XAPIAN_PARTIAL;
    }

    if (sl_xapian_queue_ack(vol_state_dir, &claim, aux_err,
                            sizeof(aux_err)) != 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: failed to acknowledge claimed recovery batch "
            "for %s: %s", volume_path, aux_err);
    }

    (void)sl_xapian_state_clear_failure(vol_state_dir);
    return SL_XAPIAN_OK;
}

/*!
 * @brief Ensure a volume has a usable baseline index and perform maintenance
 *        scans when due under interprocess lock coordination
 *
 * With a usable baseline already on disk, queries proceed even if another
 * session holds the maintenance lock or recovery requests are pending. Without
 * a baseline, one racing session builds it while losers wait up to
 * init_wait_ms before returning SL_XAPIAN_BUSY (never an empty result set).
 *
 * @param[in]  vol_state_dir       per-volume root-only state directory
 * @param[in]  volume_path         volume root path
 * @param[in]  volume_uuid         volume UUID
 * @param[in]  multi_protocol      true for multi-protocol volumes
 * @param[in]  scan_age_sec        periodic scan age (seconds)
 * @param[in]  retry_interval_sec  backoff after failure/partial scan (seconds)
 * @param[in]  init_wait_ms        bounded wait for initial baseline build (ms)
 * @param[out] errbuf              optional error message buffer
 * @param[in]  errlen              size of errbuf
 * @returns SL_XAPIAN_OK (or SL_XAPIAN_PARTIAL) when a usable baseline exists,
 *          SL_XAPIAN_BUSY / SL_XAPIAN_NOT_READY / SL_XAPIAN_IDENTITY_MISMATCH
 *          / SL_XAPIAN_ERROR otherwise
 */
sl_xapian_status_t sl_xapian_engine_ensure_ready(const char *vol_state_dir,
                                                 const char *volume_path,
                                                 const char *volume_uuid,
                                                 bool multi_protocol,
                                                 time_t scan_age_sec,
                                                 time_t retry_interval_sec,
                                                 unsigned int init_wait_ms,
                                                 char *errbuf,
                                                 size_t errlen)
{
    char db_path[PATH_MAX];
    sl_xapian_index_info_t info;
    sl_xapian_status_t inspect_st;
    sl_xapian_lock_t lock = SL_XAPIAN_LOCK_INIT;
    time_t now = time(NULL);

    if (sl_xapian_ensure_db_subdir(vol_state_dir, db_path, sizeof(db_path),
                                   errbuf, errlen) != 0) {
        return SL_XAPIAN_ERROR;
    }

    inspect_st = sl_xapian_inspect_index(db_path, volume_path, volume_uuid,
                                         &info, errbuf, errlen);

    if (inspect_st == SL_XAPIAN_IDENTITY_MISMATCH
            || inspect_st == SL_XAPIAN_ERROR) {
        return inspect_st;
    }

    bool has_work = sl_xapian_queue_has_work(vol_state_dir);

    if (!sl_xapian_scan_needed(&info, has_work, multi_protocol, scan_age_sec,
                               now)) {
        return SL_XAPIAN_OK;
    }

    /*
     * Case 1: Usable baseline already exists. Perform best-effort maintenance
     * if not in retry backoff, not an admin session, and the lock is free;
     * otherwise answer immediately from the usable baseline.
     */
    if (info.has_baseline) {
        if (geteuid() == 0) {
            return SL_XAPIAN_OK;
        }

        if ((has_work || info.coverage != SL_XAPIAN_COVERAGE_COMPLETE)
                && sl_xapian_in_retry_backoff(vol_state_dir,
                                              retry_interval_sec, now)) {
            return SL_XAPIAN_OK;
        }

        char lock_err[256] = {0};

        if (sl_xapian_lock_try(vol_state_dir, &lock, lock_err,
                               sizeof(lock_err)) != SL_XAPIAN_OK) {
            return SL_XAPIAN_OK;
        }

        /* Recheck under lock: another session may have just finished. */
        now = time(NULL);
        inspect_st = sl_xapian_inspect_index(db_path, volume_path, volume_uuid,
                                             &info, lock_err,
                                             sizeof(lock_err));
        has_work = sl_xapian_queue_has_work(vol_state_dir);

        if (inspect_st == SL_XAPIAN_OK
                && sl_xapian_scan_needed(&info, has_work, multi_protocol,
                                         scan_age_sec, now)
                && !sl_xapian_in_retry_backoff(vol_state_dir,
                                               retry_interval_sec, now)) {
            char scan_err[512] = {0};
            sl_xapian_status_t scan_st = sl_xapian_run_full_scan_locked(
                                             vol_state_dir, db_path,
                                             volume_path, volume_uuid,
                                             scan_err, sizeof(scan_err));

            if (scan_st == SL_XAPIAN_ERROR) {
                LOG(log_warning, logtype_sl,
                    "xapian backend: maintenance scan failed for %s "
                    "(serving from existing baseline): %s",
                    volume_path, scan_err);
            }
        }

        sl_xapian_lock_release(&lock);
        return SL_XAPIAN_OK;
    }

    /*
     * Case 2: No usable baseline exists yet. Never extract as root.
     */
    if (geteuid() == 0) {
        snprintf(errbuf, errlen,
                 "no baseline Xapian index for %s and root/admin sessions "
                 "do not extract files", volume_path);
        return SL_XAPIAN_NOT_READY;
    }

    unsigned int waited_ms = 0;

    for (;;) {
        sl_xapian_status_t lock_st = sl_xapian_lock_try(vol_state_dir, &lock,
                                                        errbuf, errlen);

        if (lock_st == SL_XAPIAN_OK) {
            /* Recheck under lock: another session may have built baseline. */
            inspect_st = sl_xapian_inspect_index(db_path, volume_path,
                                                 volume_uuid, &info, errbuf,
                                                 errlen);

            if (inspect_st == SL_XAPIAN_IDENTITY_MISMATCH
                    || inspect_st == SL_XAPIAN_ERROR) {
                sl_xapian_lock_release(&lock);
                return inspect_st;
            }

            if (info.has_baseline) {
                sl_xapian_lock_release(&lock);
                return SL_XAPIAN_OK;
            }

            sl_xapian_status_t scan_st = sl_xapian_run_full_scan_locked(
                                             vol_state_dir, db_path,
                                             volume_path, volume_uuid,
                                             errbuf, errlen);
            sl_xapian_lock_release(&lock);
            return scan_st;
        }

        if (lock_st != SL_XAPIAN_BUSY) {
            return lock_st;
        }

        /* Another session is building the baseline: check if it finished. */
        inspect_st = sl_xapian_inspect_index(db_path, volume_path, volume_uuid,
                                             &info, errbuf, errlen);

        if (inspect_st == SL_XAPIAN_OK && info.has_baseline) {
            return SL_XAPIAN_OK;
        }

        if (inspect_st == SL_XAPIAN_IDENTITY_MISMATCH
                || inspect_st == SL_XAPIAN_ERROR) {
            return inspect_st;
        }

        if (waited_ms >= init_wait_ms) {
            snprintf(errbuf, errlen,
                     "Xapian initial index build in progress for %s",
                     volume_path);
            return SL_XAPIAN_BUSY;
        }

        struct timespec ts = {
            .tv_sec = 0,
            .tv_nsec = (long)SL_XAPIAN_INIT_POLL_MS * 1000000L
        };

        (void)nanosleep(&ts, NULL);

        waited_ms += SL_XAPIAN_INIT_POLL_MS;
    }
}

/*!
 * @brief Apply an incremental filesystem event under the per-volume lock, or
 *        publish a durable recovery request on contention or error
 *
 * Never blocks AFP operations on a contended lock and never acknowledges
 * pending full-rescan requests on incremental success.
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[in]  volume_path    volume root path
 * @param[in]  volume_uuid    volume UUID
 * @param[in]  event          SL_INDEX_* change
 * @param[in]  path           target path
 * @param[in]  oldpath        source path for moves, or NULL
 * @param[out] errbuf         optional error buffer
 * @param[in]  errlen         size of errbuf
 * @returns SL_XAPIAN_OK, SL_XAPIAN_BUSY, SL_XAPIAN_PARTIAL,
 *          SL_XAPIAN_IDENTITY_MISMATCH, or SL_XAPIAN_ERROR
 */
sl_xapian_status_t sl_xapian_engine_event(const char *vol_state_dir,
                                          const char *volume_path,
                                          const char *volume_uuid,
                                          sl_index_event_t event,
                                          const char *path,
                                          const char *oldpath,
                                          char *errbuf,
                                          size_t errlen)
{
    char db_path[PATH_MAX];
    char pub_err[256] = {0};
    sl_xapian_lock_t lock = SL_XAPIAN_LOCK_INIT;
    sl_xapian_index_info_t info;
    sl_xapian_writer_t *writer = NULL;
    sl_xapian_status_t status;

    if (sl_xapian_ensure_db_subdir(vol_state_dir, db_path, sizeof(db_path),
                                   errbuf, errlen) != 0) {
        (void)sl_xapian_queue_publish(vol_state_dir, pub_err, sizeof(pub_err));
        return SL_XAPIAN_ERROR;
    }

    /*
     * Admin-group sessions (euid 0) must not extract files; publish a durable
     * recovery request so the next non-root session reconciles the change.
     */
    if (geteuid() == 0) {
        if (sl_xapian_queue_publish(vol_state_dir, pub_err,
                                    sizeof(pub_err)) != 0) {
            LOG(log_warning, logtype_sl,
                "xapian backend: failed to publish recovery request for %s: %s",
                volume_path, pub_err);

            if (errbuf != NULL && errlen > 0) {
                snprintf(errbuf, errlen, "%s", pub_err);
            }

            return SL_XAPIAN_ERROR;
        }

        return SL_XAPIAN_OK;
    }

    status = sl_xapian_lock_try(vol_state_dir, &lock, errbuf, errlen);

    if (status == SL_XAPIAN_BUSY) {
        if (sl_xapian_queue_publish(vol_state_dir, pub_err,
                                    sizeof(pub_err)) != 0) {
            LOG(log_error, logtype_sl,
                "xapian backend: failed to publish recovery request during "
                "contention for %s: %s", volume_path, pub_err);
            return SL_XAPIAN_ERROR;
        }

        return SL_XAPIAN_BUSY;
    }

    if (status != SL_XAPIAN_OK) {
        return status;
    }

    /* 1. Recheck readiness and identity under the lock. */
    status = sl_xapian_inspect_index(db_path, volume_path, volume_uuid, &info,
                                     errbuf, errlen);

    if (status == SL_XAPIAN_IDENTITY_MISMATCH) {
        sl_xapian_lock_release(&lock);
        return status;
    }

    if (status == SL_XAPIAN_NOT_READY
            || (status == SL_XAPIAN_OK && !info.has_baseline)) {
        /* No baseline yet: the initial query will build the full index. */
        sl_xapian_lock_release(&lock);
        return SL_XAPIAN_OK;
    }

    if (status != SL_XAPIAN_OK) {
        if (sl_xapian_queue_publish(vol_state_dir, pub_err,
                                    sizeof(pub_err)) != 0) {
            LOG(log_error, logtype_sl,
                "xapian backend: failed to publish recovery request after "
                "inspection error for %s: %s", volume_path, pub_err);
        }

        sl_xapian_lock_release(&lock);
        return status;
    }

    /* 2. Open the writer (no DB_RETRY_LOCK). */
    status = sl_xapian_writer_open(db_path, volume_path, volume_uuid, false,
                                   &writer, errbuf, errlen);

    if (status != SL_XAPIAN_OK) {
        if (status == SL_XAPIAN_BUSY) {
            LOG(log_warning, logtype_sl,
                "xapian backend: external writer lock held on %s: %s",
                db_path, errbuf ? errbuf : "");
        }

        if (status != SL_XAPIAN_IDENTITY_MISMATCH) {
            if (sl_xapian_queue_publish(vol_state_dir, pub_err,
                                        sizeof(pub_err)) != 0) {
                LOG(log_error, logtype_sl,
                    "xapian backend: failed to publish recovery request for "
                    "%s: %s", volume_path, pub_err);

                if (errbuf != NULL && errlen > 0) {
                    snprintf(errbuf, errlen, "%s", pub_err);
                }

                status = SL_XAPIAN_ERROR;
            }
        }

        sl_xapian_lock_release(&lock);
        return status;
    }

    /* 3-4. Apply the entire logical update inside one transaction. */
    switch (event) {
    case SL_INDEX_FILE_CREATE:
    case SL_INDEX_DIR_CREATE:
    case SL_INDEX_FILE_MODIFY:
        status = sl_xapian_writer_upsert_path(writer, path, errbuf, errlen);
        break;

    case SL_INDEX_FILE_DELETE:
        status = sl_xapian_writer_delete_path(writer, path, errbuf, errlen);
        break;

    case SL_INDEX_DIR_DELETE:
        status = sl_xapian_writer_delete_prefix(writer, path, errbuf, errlen);
        break;

    case SL_INDEX_FILE_MOVE:
        status = sl_xapian_writer_move_file(writer, oldpath, path, errbuf,
                                            errlen);
        break;

    case SL_INDEX_DIR_MOVE:
        status = sl_xapian_writer_move_dir(writer, oldpath, path, errbuf,
                                           errlen);
        break;

    default:
        status = SL_XAPIAN_ERROR;
        break;
    }

    /* 5-6. Commit or roll back, then close the writer. */
    if (status == SL_XAPIAN_OK) {
        status = sl_xapian_writer_commit(writer, errbuf, errlen);
    }

    sl_xapian_writer_close(writer);

    if (status != SL_XAPIAN_OK) {
        if (sl_xapian_queue_publish(vol_state_dir, pub_err,
                                    sizeof(pub_err)) != 0) {
            LOG(log_error, logtype_sl,
                "xapian backend: failed to publish recovery request for "
                "%s: %s", volume_path, pub_err);
        }
    }

    /* 8. Release the maintenance lock (incremental success never acks full
     * rescan requests). */
    sl_xapian_lock_release(&lock);
    return status;
}

/*!
 * @brief Ensure index readiness and execute a Spotlight query
 *
 * @param[in]  vol_state_dir   per-volume root-only state directory
 * @param[in]  volume_path     volume root path
 * @param[in]  volume_uuid     volume UUID
 * @param[in]  multi_protocol  true for multi-protocol volumes
 * @param[in]  scope           search scope path
 * @param[in]  qstring         Spotlight query string
 * @param[in]  offset          starting match offset
 * @param[in]  limit           max visible results (0 = unlimited, paged)
 * @param[in]  filter_cb       optional candidate filter callback
 * @param[in]  filter_ctx      context pointer for filter_cb
 * @param[out] paths           allocated array of matching paths
 * @param[out] count           number of returned paths
 * @param[out] more            set to 1 if results were truncated
 * @param[out] errbuf          optional error message buffer
 * @param[in]  errlen          size of errbuf
 * @returns SL_XAPIAN_OK on success, or error status
 */
sl_xapian_status_t sl_xapian_engine_query(const char *vol_state_dir,
                                          const char *volume_path,
                                          const char *volume_uuid,
                                          bool multi_protocol,
                                          const char *scope,
                                          const char *qstring,
                                          size_t offset,
                                          size_t limit,
                                          sl_xapian_path_filter_fn filter_cb,
                                          void *filter_ctx,
                                          char ***paths,
                                          size_t *count,
                                          int *more,
                                          char *errbuf,
                                          size_t errlen)
{
    char db_path[PATH_MAX];
    sl_xapian_status_t ready_st;
    ready_st = sl_xapian_engine_ensure_ready(vol_state_dir, volume_path,
                                             volume_uuid, multi_protocol,
                                             SL_XAPIAN_DEFAULT_MULTIPROTO_AGE_SEC,
                                             SL_XAPIAN_DEFAULT_RETRY_SEC,
                                             SL_XAPIAN_DEFAULT_INIT_WAIT_MS,
                                             errbuf, errlen);

    if (ready_st != SL_XAPIAN_OK && ready_st != SL_XAPIAN_PARTIAL) {
        return ready_st;
    }

    int len = snprintf(db_path, sizeof(db_path), "%s/%s",
                       vol_state_dir, SL_XAPIAN_DB_SUBDIR);

    if (len < 0 || (size_t)len >= sizeof(db_path)) {
        snprintf(errbuf, errlen, "Xapian database path too long");
        return SL_XAPIAN_ERROR;
    }

    return sl_xapian_query(db_path, scope, qstring, offset, limit,
                           filter_cb, filter_ctx, paths, count, more,
                           errbuf, errlen);
}

/*!
 * @brief Filter a Xapian candidate path under the session's effective credentials
 *
 * @param[in] path  candidate path from Xapian
 * @param[in] ctx   slq_t pointer
 * @returns true when the path is in scope, exists, and is readable
 */
static bool sl_xapian_filter_candidate(const char *path, void *ctx)
{
    const slq_t *slq = ctx;
    struct stat sb;

    if (path == NULL || slq == NULL) {
        return false;
    }

    if (!sl_path_in_scope(path, slq->slq_scope)) {
        return false;
    }

    if (stat(path, &sb) != 0) {
        return false;
    }

    return unix_path_readable(path, &sb);
}

/*!
 * @brief Recursively remove every entry inside an open directory descriptor,
 *        optionally keeping one top-level entry (e.g. maint.lock)
 *
 * @param[in]  dirfd          open descriptor of the directory to empty
 * @param[in]  preserve_name  optional filename to keep at this level, or NULL
 * @param[out] removed_out    optional counter incremented for each removed entry
 * @returns 0 on success, or -1 on error
 */
static int sl_xapian_empty_dir_fd(int dirfd, const char *preserve_name,
                                  size_t *removed_out)
{
    int dup_fd = dup(dirfd);
    DIR *dir;
    const struct dirent *de;
    int ret = 0;

    if (dup_fd < 0) {
        return -1;
    }

    dir = fdopendir(dup_fd);

    if (dir == NULL) {
        close(dup_fd);
        return -1;
    }

    rewinddir(dir);

    while ((de = readdir(dir)) != NULL) {
        struct stat st;

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }

        if (preserve_name != NULL && strcmp(de->d_name, preserve_name) == 0) {
            continue;
        }

        if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) {
                ret = -1;
            }

            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            int sub_fd = openat(dirfd, de->d_name,
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

            if (sub_fd >= 0) {
                if (sl_xapian_empty_dir_fd(sub_fd, NULL, removed_out) != 0) {
                    ret = -1;
                }

                close(sub_fd);
            } else if (errno != ENOENT) {
                ret = -1;
            }

            if (unlinkat(dirfd, de->d_name, AT_REMOVEDIR) == 0) {
                if (removed_out != NULL) {
                    (*removed_out)++;
                }
            } else if (errno != ENOENT) {
                ret = -1;
            }
        } else if (unlinkat(dirfd, de->d_name, 0) == 0) {
            if (removed_out != NULL) {
                (*removed_out)++;
            }
        } else if (errno != ENOENT) {
            ret = -1;
        }
    }

    closedir(dir);
    return ret;
}

/*!
 * @brief Delete a volume's stale Xapian index contents when it belongs to that
 *        volume and no Xapian session holds the maintenance lock
 *
 * Acquires maint.lock without blocking and checks both the current "<db_id>/db"
 * layout and the legacy "<db_id>" layout (including recorded volume root
 * dev/ino) before clearing the database and recovery queue. Keeps maint.lock in
 * place so any pre-reload session still referencing the lock file shares the
 * same lock inode.
 *
 * @param[in] index_root   parent directory holding per-volume Xapian indexes
 * @param[in] db_id        per-volume state directory name
 * @param[in] volume_path  volume path
 * @param[in] volume_uuid  volume UUID or fallback name
 * @returns 0 if cleaned or absent, 1 if left untouched due to mismatch or
 *          active lock, -1 on error
 */
int sl_xapian_cleanup_stale_index_at(const char *index_root,
                                     const char *db_id,
                                     const char *volume_path,
                                     const char *volume_uuid)
{
    int root_fd = -1;
    int dir_fd = -1;
    struct stat root_st;
    struct stat dir_st;
    char state_path[PATH_MAX];
    char db_subpath[PATH_MAX];
    char lock_err[256] = {0};
    sl_xapian_lock_t lock = SL_XAPIAN_LOCK_INIT;
    sl_xapian_status_t lock_st;
    bool locked = false;
    size_t removed = 0;
    int len;
    int belongs_sub;
    int belongs_root;
    int ret = -1;

    if (index_root == NULL || db_id == NULL || !sl_xapian_db_id_safe(db_id)
            || volume_path == NULL) {
        return -1;
    }

    len = snprintf(state_path, sizeof(state_path), "%s/%s", index_root, db_id);

    if (len < 0 || (size_t)len >= sizeof(state_path)) {
        return -1;
    }

    len = snprintf(db_subpath, sizeof(db_subpath), "%s/%s",
                   state_path, SL_XAPIAN_DB_SUBDIR);

    if (len < 0 || (size_t)len >= sizeof(db_subpath)) {
        return -1;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    root_fd = open(index_root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (root_fd < 0) {
        ret = errno == ENOENT ? 0 : -1;
        goto cleanup;
    }

    if (fstat(root_fd, &root_st) != 0 || root_st.st_uid != owner) {
        goto cleanup;
    }

    dir_fd = openat(root_fd, db_id,
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (dir_fd < 0) {
        ret = errno == ENOENT ? 0 : -1;
        goto cleanup;
    }

    if (fstat(dir_fd, &dir_st) != 0
            || dir_st.st_uid != owner
            || (dir_st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        goto cleanup;
    }

    lock_st = sl_xapian_lock_try(state_path, &lock, lock_err, sizeof(lock_err));

    if (lock_st == SL_XAPIAN_BUSY) {
        LOG(log_debug, logtype_sl,
            "xapian backend: deferring stale index cleanup for %s while "
            "maintenance lock is held", state_path);
        ret = 1;
        goto cleanup;
    }

    if (lock_st != SL_XAPIAN_OK) {
        goto cleanup;
    }

    locked = true;
    belongs_sub = sl_xapian_index_belongs_to(db_subpath, volume_path,
                                             volume_uuid);
    belongs_root = sl_xapian_index_belongs_to(state_path, volume_path,
                                              volume_uuid);

    if (belongs_sub == 0 || belongs_root == 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: not removing %s because it belongs to another "
            "volume", state_path);
        ret = 1;
        goto cleanup;
    }

    if (belongs_sub < 0 || belongs_root < 0) {
        goto cleanup;
    }

    if (sl_xapian_empty_dir_fd(dir_fd, "maint.lock", &removed) != 0) {
        goto cleanup;
    }

    if (removed > 0) {
        LOG(log_info, logtype_sl,
            "xapian backend: removed stale index %s for volume %s",
            state_path, volume_path);
    }

    ret = 0;
cleanup:

    if (locked) {
        sl_xapian_lock_release(&lock);
    }

    if (dir_fd >= 0) {
        close(dir_fd);
    }

    if (root_fd >= 0) {
        close(root_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Remove a stale Xapian index when a volume no longer uses Xapian
 *
 * @param[in] vol  volume opened without the Xapian backend
 */
void sl_xapian_cleanup_stale_index(const struct vol *vol)
{
    TALLOC_CTX *tmp;
    const char *db_id;

    if (vol == NULL || vol->v_path == NULL) {
        return;
    }

    tmp = talloc_new(NULL);

    if (tmp == NULL) {
        return;
    }

    db_id = sl_xapian_db_id(tmp, vol);

    if (db_id != NULL) {
        (void)sl_xapian_cleanup_stale_index_at(SL_XAPIAN_INDEX_DIR, db_id,
                                               vol->v_path,
                                               sl_xapian_volume_uuid(vol));
    }

    talloc_free(tmp);
}

/*!
 * @brief Add up to SL_XAPIAN_PAGE_SIZE results from the candidate paths to the
 *        result page
 *
 * @param[in,out] slq  query with the result page and the candidate paths
 * @returns 0, or -1 on error
 */
static int sl_xapian_fill_results(slq_t *slq)
{
    EC_INIT;
    struct sl_xapian_query *xsq = slq->slq_backend_private;
    int page_count = 0;

    if (slq->query_results == NULL) {
        LOG(log_error, logtype_sl, "xapian backend: no result handle");
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    if (xsq == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    if (slq->slq_state == SLQ_STATE_CANCEL_PENDING
            || slq->slq_state == SLQ_STATE_CANCELLED) {
        slq->slq_state = SLQ_STATE_CANCELLED;
        EC_EXIT_STATUS(0);
    }

    while (xsq->pos < xsq->count && page_count < SL_XAPIAN_PAGE_SIZE) {
        const char *path = xsq->paths[xsq->pos++];
        struct stat sb;
        cnid_t did, id;
        uint64_t uint64var;
        bool ok;

        if (!sl_path_in_scope(path, slq->slq_scope)) {
            continue;
        }

        if (stat(path, &sb) != 0) {
            LOG(log_debug, logtype_sl,
                "xapian backend: skipping stale result: %s", path);
            continue;
        }

        if (!unix_path_readable(path, &sb)) {
            LOG(log_debug, logtype_sl,
                "xapian backend: access denied: %s", path);
            continue;
        }

        id = cnid_for_path(slq->slq_vol->v_cdb, slq->slq_vol->v_path, path,
                           &did);

        if (id == CNID_INVALID) {
            if (CNID_ERRNO() == CNID_ERR_RESET) {
                LOG(log_error, logtype_sl,
                    "xapian backend: CNID table for volume '%s' was reset "
                    "during search", slq->slq_vol->v_path);
                cnid_volume_reset(slq->slq_vol);
                slq->slq_state = SLQ_STATE_ERROR;
                EC_FAIL;
            }

            LOG(log_debug, logtype_sl,
                "xapian backend: no CNID for result: %s", path);
            continue;
        }

        uint64var = ntohl(id);

        if (slq->slq_cnids) {
            ok = bsearch(&uint64var, slq->slq_cnids, slq->slq_cnids_num,
                         sizeof(uint64_t), cnid_comp_fn);

            if (!ok) {
                continue;
            }
        }

        dalloc_add_copy(slq->query_results->cnids->ca_cnids,
                        &uint64var, uint64_t);
        ok = add_filemeta(slq->slq_reqinfo, slq->query_results->fm_array,
                          path, &sb);

        if (!ok) {
            LOG(log_error, logtype_sl, "xapian backend: add_filemeta error");
            slq->slq_state = SLQ_STATE_ERROR;
            EC_FAIL;
        }

        slq->query_results->num_results++;
        page_count++;
    }

    slq->slq_state = xsq->pos < xsq->count ? SLQ_STATE_FULL : SLQ_STATE_DONE;
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Start the Xapian backend, which only logs once per process
 *
 * @param[in] obj  AFP object, unused
 * @returns 0
 */
static int sl_xapian_init(AFPObj *obj _U_)
{
    static bool initialized;

    if (initialized) {
        return 0;
    }

    LOG(log_info, logtype_sl, "Initializing xapian backend (lock: %s)",
        sl_xapian_lock_mechanism());
    initialized = true;
    return 0;
}

/*!
 * @brief Stop the Xapian backend
 *
 * @param[in] obj  AFP object, unused
 */
static void sl_xapian_close(AFPObj *obj _U_)
{
    /* No process-local readiness cache to clean up; all state is shared. */
}

/*!
 * @brief Run a Spotlight query on the Xapian index of the volume
 *
 * @param[in,out] slq  query
 * @returns 0, or -1 on error
 */
static int sl_xapian_open_query(slq_t *slq)
{
    EC_INIT;
    struct sl_xapian_query *xsq;
    const char *db_id = NULL;
    const char *state_dir = NULL;
    const char *volume_uuid;
    char errbuf[512] = {0};
    size_t limit;
    int more = 0;
    bool multi_proto;
    sl_xapian_status_t st;
    xsq = talloc_zero(slq, struct sl_xapian_query);

    if (xsq == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    slq->slq_backend_private = xsq;
    db_id = sl_xapian_db_id(slq, slq->slq_vol);
    state_dir = sl_xapian_vol_state_dir(slq, db_id);

    if (state_dir == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    if (sl_xapian_prepare_storage(db_id, errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: failed to prepare state directory: %s", errbuf);
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    volume_uuid = sl_xapian_volume_uuid(slq->slq_vol);
    multi_proto = (slq->slq_vol->v_flags & AFPVOL_MULTIPROTO) != 0;
    limit = slq->slq_result_limit;
    st = sl_xapian_engine_query(state_dir, slq->slq_vol->v_path, volume_uuid,
                                multi_proto, slq->slq_scope, slq->slq_qstring,
                                0, limit, sl_xapian_filter_candidate, slq,
                                &xsq->paths, &xsq->count, &more,
                                errbuf, sizeof(errbuf));

    if (st != SL_XAPIAN_OK) {
        LOG(log_error, logtype_sl,
            "xapian backend: query failed for %s: %s",
            slq->slq_vol->v_path, errbuf);
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    LOG(log_debug, logtype_sl,
        "xapian backend: query returned %zu visible result(s)%s",
        xsq->count, more ? " (truncated)" : "");

    if (more) {
        LOG(log_info, logtype_sl,
            "xapian backend: query truncated at %zu visible result(s); "
            "raise 'spotlight results limit' (0 removes the limit)",
            xsq->count);
    }

    EC_ZERO(sl_xapian_fill_results(slq));
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Fill the next result page of a Xapian query
 *
 * @param[in,out] slq  query
 * @returns 0, or -1 without a result set or when the fill fails
 */
static int sl_xapian_fetch_results(slq_t *slq)
{
    if (slq->query_results == NULL) {
        LOG(log_error, logtype_sl, "xapian backend: no result handle");
        slq->slq_state = SLQ_STATE_ERROR;
        return -1;
    }

    if (slq->slq_state == SLQ_STATE_CANCEL_PENDING
            || slq->slq_state == SLQ_STATE_CANCELLED) {
        slq->slq_state = SLQ_STATE_CANCELLED;
        return 0;
    }

    if (slq->query_results->num_results > 0
            || slq->slq_state == SLQ_STATE_DONE) {
        return 0;
    }

    return sl_xapian_fill_results(slq);
}

/*!
 * @brief Free the candidate paths and the backend state of a Xapian query
 *
 * @param[in,out] slq  query
 */
static void sl_xapian_close_query(slq_t *slq)
{
    struct sl_xapian_query *xsq = slq->slq_backend_private;

    if (xsq != NULL) {
        sl_xapian_free_paths(xsq->paths, xsq->count);
        xsq->paths = NULL;
        xsq->count = 0;
        talloc_free(xsq);
        slq->slq_backend_private = NULL;
    }
}

/*!
 * @brief Apply a file system change of a volume to its Xapian index
 *
 * Acquires the per-volume maintenance lock without blocking. On contention or
 * failure, publishes a durable recovery request in pending/ and returns so AFP
 * file operations are never delayed or broken by indexing.
 *
 * @param[in] obj      AFP object, unused
 * @param[in] vol      volume
 * @param[in] event    SL_INDEX_* change
 * @param[in] path     new path
 * @param[in] oldpath  old path of a move, or NULL
 * @returns 0 on success or queued recovery, or -1 on hard error
 */
static int sl_xapian_index_event(const AFPObj *obj _U_,
                                 const struct vol *vol,
                                 sl_index_event_t event,
                                 const char *path,
                                 const char *oldpath)
{
    TALLOC_CTX *tmp;
    const char *db_id;
    const char *state_dir;
    const char *volume_uuid = sl_xapian_volume_uuid(vol);
    char errbuf[512] = {0};
    sl_xapian_status_t st;
    tmp = talloc_new(NULL);

    if (tmp == NULL) {
        return -1;
    }

    db_id = sl_xapian_db_id(tmp, vol);
    state_dir = sl_xapian_vol_state_dir(tmp, db_id);

    if (state_dir == NULL) {
        talloc_free(tmp);
        return -1;
    }

    if (sl_xapian_prepare_storage(db_id, errbuf, sizeof(errbuf)) != 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: failed to prepare state directory: %s",
            errbuf);
        talloc_free(tmp);
        return -1;
    }

    st = sl_xapian_engine_event(state_dir, vol->v_path, volume_uuid,
                                event, path, oldpath, errbuf, sizeof(errbuf));

    if (st == SL_XAPIAN_BUSY) {
        LOG(log_debug, logtype_sl,
            "xapian backend: index busy for %s, queued recovery request",
            vol->v_path);
        talloc_free(tmp);
        return 0;
    }

    if (st != SL_XAPIAN_OK) {
        LOG(log_warning, logtype_sl,
            "xapian backend: incremental index update failed for %s: %s",
            path ? path : "(null)", errbuf);
        talloc_free(tmp);
        return -1;
    }

    talloc_free(tmp);
    return 0;
}

const sl_backend_ops sl_xapian_ops = {
    .sbo_name          = "xapian",
    .sbo_init          = sl_xapian_init,
    .sbo_close         = sl_xapian_close,
    .sbo_open_query    = sl_xapian_open_query,
    .sbo_fetch_results = sl_xapian_fetch_results,
    .sbo_close_query   = sl_xapian_close_query,
    .sbo_index_event   = sl_xapian_index_event,
};
