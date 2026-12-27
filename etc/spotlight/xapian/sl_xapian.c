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
 * @brief Spotlight Xapian backend: index state, queries, and results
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
#include "etc/spotlight/spotlight_private.h"
#include "etc/spotlight/xapian/sl_xapian.h"

#define SL_XAPIAN_PAGE_SIZE 20
/* Safety cap used when the global result limit is configured as unlimited. */
#define SL_XAPIAN_DB_ID_MAX 128
/* The Spotlight state directory, and in it the root-only index directory */
#define SL_XAPIAN_STATE_DIR _PATH_STATEDIR "spotlight"
#define SL_XAPIAN_INDEX_NAME "xapian"
#define SL_XAPIAN_INDEX_DIR SL_XAPIAN_STATE_DIR "/" SL_XAPIAN_INDEX_NAME
/* An untrusted index directory gets one look per pass: one to move it aside,
 * one for the directory made in its place, one for a session racing us */
#define SL_XAPIAN_STORAGE_PASSES 3

struct sl_xapian_seeded {
    char *volpath;
    struct sl_xapian_seeded *next;
};

struct sl_xapian_query {
    char **paths;
    size_t count;
    size_t pos;
};

static struct sl_xapian_seeded *seeded_volumes;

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
 * with a mode first when it is missing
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
 * The entry keeps its contents under NAME~untrusted-TIME-PID in the
 * owner-only index directory, for the administrator to remove. No index can
 * take that name, since sl_xapian_db_id_safe() refuses '~'. An entry that is
 * gone, or is no longer the one the caller judged, was moved or replaced by
 * another session, and the caller looks at the name again.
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
 * @brief Make sure the index directory of a volume is the index owner's alone
 *
 * A missing directory is made with mode 0700. An entry that is not a
 * directory, or a directory that another account owns or that group or others
 * can reach, may hold anything a local user wrote, as an index made while the
 * index directory was world-writable does. It is moved aside and a new
 * directory made in its place.
 *
 * @param[in]  index_fd  descriptor of the index directory
 * @param[in]  db_id     name of the volume's index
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

            /* only a link or a file in the way is moved aside */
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
 * @brief Make the owner-only storage of a volume's Xapian index ready
 *
 * The index owner is root, or the server's user when the server does not run
 * as root. The Spotlight state directory must be the owner's and closed to
 * writes by group and others. Its xapian directory, which holds the indexes,
 * must be the owner's: another mode, such as the 01777 of earlier releases,
 * is cut back to 0700. The volume's own directory then goes through
 * sl_xapian_prepare_index_dir(). No directory is opened through a symbolic
 * link.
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

    ret = sl_xapian_prepare_index_dir(index_fd, db_id, owner, errbuf,
                                      errlen);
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
    const uint64_t *c1 = p1, *c2 = p2;

    if (*c1 == *c2) {
        return 0;
    }

    return (*c1 < *c2) ? -1 : 1;
}

/*!
 * @brief Tell whether this process has the Xapian index of a volume ready
 *
 * @param[in] vol  volume
 * @returns true when the volume path is in the seeded list
 */
static bool sl_xapian_seeded(const struct vol *vol)
{
    for (struct sl_xapian_seeded *p = seeded_volumes; p != NULL; p = p->next) {
        if (strcmp(p->volpath, vol->v_path) == 0) {
            return true;
        }
    }

    return false;
}

/*!
 * @brief Add a volume to the seeded list, which holds the volumes whose Xapian
 * index is ready
 *
 * @param[in] vol  volume
 * @returns 0, or -1 when an allocation fails
 */
static int sl_xapian_mark_seeded(const struct vol *vol)
{
    struct sl_xapian_seeded *p;
    p = calloc(1, sizeof(*p));

    if (p == NULL) {
        return -1;
    }

    p->volpath = strdup(vol->v_path);

    if (p->volpath == NULL) {
        free(p);
        return -1;
    }

    p->next = seeded_volumes;
    seeded_volumes = p;
    return 0;
}

/*!
 * @brief Remove a volume from the seeded list
 *
 * @param[in] vol  volume, or NULL
 */
static void sl_xapian_unmark_seeded(const struct vol *vol)
{
    struct sl_xapian_seeded **pp = &seeded_volumes;

    if (vol == NULL) {
        return;
    }

    while (*pp != NULL) {
        struct sl_xapian_seeded *p = *pp;

        if (strcmp(p->volpath, vol->v_path) == 0) {
            *pp = p->next;
            free(p->volpath);
            free(p);
            return;
        }

        pp = &p->next;
    }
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
 * The ID needs 1 to SL_XAPIAN_DB_ID_MAX bytes that sl_xapian_db_id_char_safe
 * accepts, and "." and ".." fail.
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
 * A 0xff byte separates the ID from the path.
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
 * @brief Return the name of the directory that holds a volume's Xapian
 * database in the index directory
 *
 * The directory takes the volume UUID as its name, or the local name without
 * one, or "unknown" without either. A name that sl_xapian_db_id_safe refuses
 * becomes unsafe- and the hex of sl_xapian_db_id_hash.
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
 * @brief Return the path of a volume's Xapian database
 *
 * @param[in] mem_ctx  talloc context for the path
 * @param[in] db_id    name from sl_xapian_db_id(), or NULL
 * @returns the path, or NULL without a name or when talloc fails
 */
static char *sl_xapian_db_path(TALLOC_CTX *mem_ctx, const char *db_id)
{
    if (db_id == NULL) {
        return NULL;
    }

    return talloc_asprintf(mem_ctx, SL_XAPIAN_INDEX_DIR "/%s", db_id);
}

/*!
 * @brief Return the volume UUID that the index metadata records, or the local
 * name without one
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
 * @brief Make sure the Xapian index of the query volume is ready, once per
 * process
 *
 * The call prepares the owner-only storage and checks the index metadata
 * against the volume path and UUID. An index that is not ready, or whose
 * check fails, goes through sl_xapian_reconcile. Either way the volume then
 * joins the seeded list.
 *
 * @param[in] slq      query with the volume
 * @param[in] db_id    name of the volume's index
 * @param[in] db_path  path of the Xapian database
 * @returns 0, or -1 when the storage, the reconcile, or an allocation fails
 */
static int sl_xapian_ensure_seeded(slq_t *slq, const char *db_id,
                                   const char *db_path)
{
    char errbuf[512] = {0};
    const char *volume_uuid = sl_xapian_volume_uuid(slq->slq_vol);
    int ready;

    if (sl_xapian_seeded(slq->slq_vol)) {
        return 0;
    }

    if (sl_xapian_prepare_storage(db_id, errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: failed to prepare state directory: %s",
            errbuf);
        return -1;
    }

    ready = sl_xapian_index_ready(db_path, slq->slq_vol->v_path, volume_uuid,
                                  errbuf, sizeof(errbuf));

    if (ready > 0) {
        if (sl_xapian_mark_seeded(slq->slq_vol) != 0) {
            LOG(log_error, logtype_sl, "xapian backend: out of memory");
            return -1;
        }

        return 0;
    }

    if (ready < 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: index metadata check failed for %s: %s",
            slq->slq_vol->v_path, errbuf);
    }

    if (geteuid() == 0) {
        LOG(log_info, logtype_sl,
            "xapian backend: skipping index build for root/admin session on %s",
            slq->slq_vol->v_path);
        return -1;
    }

    LOG(log_info, logtype_sl,
        "xapian backend: reconciling index for volume %s",
        slq->slq_vol->v_path);

    if (sl_xapian_reconcile(db_path, slq->slq_vol->v_path, volume_uuid,
                            errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: reconcile failed for %s: %s",
            slq->slq_vol->v_path, errbuf);
        return -1;
    }

    if (sl_xapian_mark_seeded(slq->slq_vol) != 0) {
        LOG(log_error, logtype_sl, "xapian backend: out of memory");
        return -1;
    }

    return 0;
}

/*!
 * @brief Add up to SL_XAPIAN_PAGE_SIZE results from the candidate paths to the
 * result page
 *
 * The call skips a path out of scope, a stale or unreadable file, a file
 * without a CNID, and a CNID outside the client filter. A CNID reset during a
 * lookup marks the volume reset and fails the query. Candidates left after a
 * full page set SLQ_STATE_FULL, and none left set SLQ_STATE_DONE.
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

        id = cnid_for_path(slq->slq_vol->v_cdb, slq->slq_vol->v_path, path, &did);

        if (id == CNID_INVALID) {
            if (CNID_ERRNO() == CNID_ERR_RESET) {
                /* The lookup emptied the table: CNIDs every session holds
                 * will name other files as it refills. Not a missing result. */
                LOG(log_error, logtype_sl,
                    "xapian backend: CNID table for volume '%s' was reset "
                    "during search", slq->slq_vol->v_path);
                cnid_volume_reset(slq->slq_vol);
                /* Breaking would report the pre-wipe rows as a successful,
                 * resumable result set, every CNID in it recycled */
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

    LOG(log_info, logtype_sl, "Initializing xapian backend");
    initialized = true;
    return 0;
}

/*!
 * @brief Stop the Xapian backend and empty the seeded list
 *
 * @param[in] obj  AFP object, unused
 */
static void sl_xapian_close(AFPObj *obj _U_)
{
    struct sl_xapian_seeded *p = seeded_volumes;

    while (p != NULL) {
        struct sl_xapian_seeded *next = p->next;
        free(p->volpath);
        free(p);
        p = next;
    }

    seeded_volumes = NULL;
}

/*!
 * @brief Filter a Xapian candidate path under the session's effective credentials
 *
 * Runs outside the index-owner scope before result limits are applied so
 * unreadable or out-of-scope entries never consume the client's result limit.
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
 * @brief Recursively remove every entry inside an open directory descriptor
 *
 * Refuses to follow symlinks by opening child directories with O_NOFOLLOW.
 *
 * @param[in] dirfd  open descriptor of the directory to empty
 * @returns 0 on success, or -1 on error
 */
static int sl_xapian_empty_dir_fd(int dirfd)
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

    while ((de = readdir(dir)) != NULL) {
        struct stat st;

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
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
                if (sl_xapian_empty_dir_fd(sub_fd) != 0) {
                    ret = -1;
                }

                close(sub_fd);
            } else if (errno != ENOENT) {
                ret = -1;
            }

            if (unlinkat(dirfd, de->d_name, AT_REMOVEDIR) != 0
                    && errno != ENOENT) {
                ret = -1;
            }
        } else if (unlinkat(dirfd, de->d_name, 0) != 0 && errno != ENOENT) {
            ret = -1;
        }
    }

    closedir(dir);
    return ret;
}

/*!
 * @brief Delete a volume's stale Xapian index directory when it belongs to that
 *        volume
 *
 * Opens index_root and db_id without following symlinks, checks ownership, and
 * verifies that any database inside db_id matches volume_path and volume_uuid
 * before removing it. A colliding database belonging to another volume is left
 * untouched.
 *
 * @param[in] index_root   parent directory holding per-volume Xapian indexes
 * @param[in] db_id        per-volume index directory name
 * @param[in] volume_path  volume path
 * @param[in] volume_uuid  volume UUID or fallback name
 * @returns 0 if cleaned or absent, 1 if left untouched due to mismatch, -1 on error
 */
int sl_xapian_cleanup_stale_index_at(const char *index_root,
                                     const char *db_id,
                                     const char *volume_path,
                                     const char *volume_uuid)
{
    int root_fd = -1;
    int db_fd = -1;
    struct stat root_st;
    struct stat db_st;
    char db_path[PATH_MAX];
    int len;
    int belongs;
    int ret = -1;

    if (index_root == NULL || db_id == NULL || !sl_xapian_db_id_safe(db_id)
            || volume_path == NULL) {
        return -1;
    }

    len = snprintf(db_path, sizeof(db_path), "%s/%s", index_root, db_id);

    if (len < 0 || (size_t)len >= sizeof(db_path)) {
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

    db_fd = openat(root_fd, db_id,
                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (db_fd < 0) {
        ret = errno == ENOENT ? 0 : -1;
        goto cleanup;
    }

    if (fstat(db_fd, &db_st) != 0 || db_st.st_uid != owner) {
        goto cleanup;
    }

    belongs = sl_xapian_index_belongs_to(db_path, volume_path, volume_uuid);

    if (belongs == 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: not removing %s because it belongs to another "
            "volume", db_path);
        ret = 1;
        goto cleanup;
    }

    if (belongs < 0) {
        goto cleanup;
    }

    if (sl_xapian_empty_dir_fd(db_fd) != 0) {
        goto cleanup;
    }

    close(db_fd);
    db_fd = -1;

    if (unlinkat(root_fd, db_id, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        goto cleanup;
    }

    LOG(log_info, logtype_sl,
        "xapian backend: removed stale index %s for volume %s",
        db_path, volume_path);
    ret = 0;
cleanup:

    if (db_fd >= 0) {
        close(db_fd);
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
 * @brief Run a Spotlight query on the Xapian index of the volume
 *
 * The call seeds the index first when this process has not. The search
 * returns candidate paths up to the result limit, and a truncated result logs
 * a hint to raise the spotlight results limit. The first page fills at once.
 *
 * @param[in,out] slq  query
 * @returns 0, or -1 on error
 */
static int sl_xapian_open_query(slq_t *slq)
{
    EC_INIT;
    struct sl_xapian_query *xsq;
    const char *db_id = NULL;
    const char *db_path = NULL;
    char errbuf[512] = {0};
    size_t limit;
    int more = 0;
    xsq = talloc_zero(slq, struct sl_xapian_query);

    if (xsq == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    slq->slq_backend_private = xsq;
    db_id = sl_xapian_db_id(slq, slq->slq_vol);
    db_path = sl_xapian_db_path(slq, db_id);

    if (db_path == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    EC_ZERO(sl_xapian_ensure_seeded(slq, db_id, db_path));
    /* 0 = unlimited, handled in the wrapper */
    limit = slq->slq_result_limit;

    if (sl_xapian_query(db_path, slq->slq_scope, slq->slq_qstring,
                        0, limit, sl_xapian_filter_candidate, slq,
                        &xsq->paths, &xsq->count, &more,
                        errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: query failed: %s", errbuf);
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    LOG(log_debug, logtype_sl,
        "xapian backend: query returned %zu candidate result(s)%s",
        xsq->count, more ? " (truncated)" : "");

    if (more) {
        LOG(log_info, logtype_sl,
            "xapian backend: query truncated at %zu candidate result(s); "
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
 * A page that holds results already goes out first, since open_query fills
 * the first one. A finished query adds nothing.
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

    if (slq->query_results->num_results > 0 || slq->slq_state == SLQ_STATE_DONE) {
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
 * Creates and modifications upsert the path, and a file delete drops it. A
 * directory delete drops every path under it. A file move drops the old path
 * and upserts the new one, and a directory move reindexes the subtree. A
 * failed update marks the index dirty and drops the volume from the seeded
 * list, so the next query reconciles the index.
 *
 * @param[in] obj      AFP object, unused
 * @param[in] vol      volume
 * @param[in] event    SL_INDEX_* change
 * @param[in] path     new path
 * @param[in] oldpath  old path of a move, or NULL
 * @returns 0, or -1 when the update fails
 */
static int sl_xapian_index_event(const AFPObj *obj _U_,
                                 const struct vol *vol,
                                 sl_index_event_t event,
                                 const char *path,
                                 const char *oldpath)
{
    TALLOC_CTX *tmp;
    const char *db_id;
    const char *db_path;
    const char *volume_uuid = sl_xapian_volume_uuid(vol);
    char errbuf[512] = {0};
    int ret = 0;

    if (geteuid() == 0) {
        LOG(log_debug, logtype_sl,
            "xapian backend: skipping index event for root/admin session on %s",
            vol->v_path);
        return 0;
    }

    tmp = talloc_new(NULL);

    if (tmp == NULL) {
        return -1;
    }

    db_id = sl_xapian_db_id(tmp, vol);
    db_path = sl_xapian_db_path(tmp, db_id);

    if (db_path == NULL) {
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

    switch (event) {
    case SL_INDEX_FILE_CREATE:
    case SL_INDEX_DIR_CREATE:
    case SL_INDEX_FILE_MODIFY:
        ret = sl_xapian_upsert_path(db_path, vol->v_path, volume_uuid, path,
                                    errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_FILE_DELETE:
        ret = sl_xapian_delete_path(db_path, vol->v_path, volume_uuid, path,
                                    errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_DIR_DELETE:
        ret = sl_xapian_delete_prefix(db_path, vol->v_path, volume_uuid, path,
                                      errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_FILE_MOVE:
        ret = sl_xapian_delete_path(db_path, vol->v_path, volume_uuid, oldpath,
                                    errbuf, sizeof(errbuf));

        if (ret == 0) {
            ret = sl_xapian_upsert_path(db_path, vol->v_path, volume_uuid, path,
                                        errbuf, sizeof(errbuf));
        }

        break;

    case SL_INDEX_DIR_MOVE:
        ret = sl_xapian_reindex_subtree(db_path, vol->v_path, volume_uuid, path,
                                        oldpath, errbuf, sizeof(errbuf));
        break;
    }

    if (ret != 0) {
        char dirty_errbuf[512] = {0};
        sl_xapian_unmark_seeded(vol);

        if (sl_xapian_mark_dirty(db_path, dirty_errbuf,
                                 sizeof(dirty_errbuf)) != 0) {
            LOG(log_warning, logtype_sl,
                "xapian backend: failed to mark index dirty for %s: %s",
                vol->v_path, dirty_errbuf);
        }

        LOG(log_warning, logtype_sl,
            "xapian backend: incremental index update failed for %s: %s",
            path ? path : "(null)", errbuf);
    }

    talloc_free(tmp);
    return ret;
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
