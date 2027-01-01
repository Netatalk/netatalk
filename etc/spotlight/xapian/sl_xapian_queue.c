/*
 * Persistent recovery request queue for the Spotlight Xapian backend.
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
 * @brief Persistent per-volume pending/claimed recovery requests and state
 *
 * Crash-safe request protocol:
 * - Each producer process generates a 128-bit random ID (regenerated after
 *   fork() so children never collide with their parent's slot).
 * - Publishing writes a tiny fixed payload (containing no filenames and no
 *   file text) to a single per-producer temp file `pending/.tmp-<id>`, calls
 *   fsync(), atomically renames it to `pending/req-<id>`, and fsyncs
 *   `pending/`. No Xapian writer is required.
 * - Claiming (under the per-volume maintenance lock, before traversal) records
 *   any abandoned batches already in `claimed/`, moves every `pending/req-*`
 *   file into a fresh `claimed/batch-<time>-<rand>/` directory via renameat(),
 *   and fsyncs the directories.
 * - Completing a full scan with complete coverage acknowledges ONLY the
 *   claimed batches recorded before traversal, so any new request published to
 *   `pending/` during the scan survives untouched.
 * - If an owner crashes before commit or after commit before acknowledgement,
 *   its `claimed/batch-*` remains on disk and forces the next owner to run a
 *   full scan.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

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
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atalk/unix.h>

#include "etc/spotlight/xapian/sl_xapian.h"
#include "etc/spotlight/xapian/sl_xapian_queue.h"

#define SL_XAPIAN_PENDING_DIR "pending"
#define SL_XAPIAN_CLAIMED_DIR "claimed"
#define SL_XAPIAN_STATE_FILE "maint.state"
#define SL_XAPIAN_REQ_PREFIX "req-"
#define SL_XAPIAN_TMP_PREFIX ".tmp-"
#define SL_XAPIAN_BATCH_PREFIX "batch-"
#define SL_XAPIAN_REQ_PAYLOAD "v=1\nkind=full_rescan\n"

static char producer_id_cache[SL_XAPIAN_PRODUCER_ID_LEN];
static pid_t producer_id_pid;

/*!
 * @brief Fill a buffer with random bytes from OS entropy
 *
 * @param[out] buf  destination buffer
 * @param[in]  len  byte count
 */
static void fill_random_bytes(uint8_t *buf, size_t len)
{
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) \
    || defined(__NetBSD__)
    arc4random_buf(buf, len);
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    size_t off = 0;

    if (fd >= 0) {
        while (off < len) {
            ssize_t n = read(fd, buf + off, len - off);

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }

                break;
            }

            if (n == 0) {
                break;
            }

            off += (size_t)n;
        }

        close(fd);
    }

    if (off < len) {
        uint64_t seed = ((uint64_t)time(NULL) << 32)
                        ^ ((uint64_t)(uintptr_t)&seed)
                        ^ (uint64_t)getpid();

        for (size_t i = off; i < len; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = (uint8_t)(seed >> 56);
        }
    }

#endif
}

/*!
 * @brief Return this process's 128-bit random producer ID (regenerated on fork)
 *
 * @param[out] out  buffer of size SL_XAPIAN_PRODUCER_ID_LEN
 */
void sl_xapian_get_producer_id(char out[SL_XAPIAN_PRODUCER_ID_LEN])
{
    pid_t me = getpid();

    if (producer_id_pid != me || producer_id_cache[0] == '\0') {
        uint8_t raw[16];
        fill_random_bytes(raw, sizeof(raw));

        for (size_t i = 0; i < sizeof(raw); i++) {
            snprintf(producer_id_cache + i * 2, 3, "%02x", raw[i]);
        }

        producer_id_cache[32] = '\0';
        producer_id_pid = me;
    }

    memcpy(out, producer_id_cache, SL_XAPIAN_PRODUCER_ID_LEN);
}

/*!
 * @brief Best-effort fsync on a directory descriptor
 *
 * Some virtual filesystems return EINVAL/EROFS on directory fsync; treat real
 * I/O and space errors (EIO, ENOSPC, EDQUOT) as fatal.
 *
 * @param[in] dirfd  directory descriptor
 * @returns 0 on success or unsupported fsync, -1 on I/O or space error
 */
static int fsync_dir_strict(int dirfd)
{
    const sl_xapian_fault_hooks_t *hooks = sl_xapian_get_fault_hooks();

    if (hooks != NULL && hooks->fsync_fail_errno != 0) {
        errno = hooks->fsync_fail_errno;
        return -1;
    }

    if (fsync(dirfd) == 0) {
        return 0;
    }

    if (errno == EINVAL || errno == EBADF || errno == ENOTSUP) {
        return 0;
    }

    return -1;
}

/*!
 * @brief Open and validate an owner-only subdirectory under parent_fd,
 *        creating it with mode 0700 when create is true
 *
 * Persists the newly created directory entry in parent_fd before returning.
 *
 * @param[in] parent_fd  parent directory descriptor (or AT_FDCWD)
 * @param[in] name       directory name
 * @param[in] owner      required owner UID
 * @param[in] create     create with 0700 if absent
 * @returns open directory fd, or -1 with errno set
 */
static int open_owner_dir(int parent_fd, const char *name, uid_t owner,
                          bool create)
{
    struct stat st;
    int fd;
    bool created = false;

    if (create) {
        if (mkdirat(parent_fd, name, 0700) == 0) {
            created = true;
        } else if (errno != EEXIST) {
            return -1;
        }
    }

    if (created && parent_fd != AT_FDCWD
            && fsync_dir_strict(parent_fd) != 0) {
        return -1;
    }

    fd = openat(parent_fd, name,
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, &st) != 0
            || !S_ISDIR(st.st_mode)
            || st.st_uid != owner
            || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        close(fd);
        errno = EACCES;
        return -1;
    }

    return fd;
}

/*!
 * @brief Write a file atomically inside dirfd (temp -> fsync -> rename -> fsync)
 *
 * @param[in] dirfd               destination directory descriptor
 * @param[in] tmp_name            temp filename inside dirfd
 * @param[in] dst_name            final filename inside dirfd
 * @param[in] data                payload bytes
 * @param[in] len                 payload byte length
 * @param[in] inject_write_errno  optional test fault errno injected after
 *                                opening/writing the temp file (0 in production)
 * @returns 0 on success, or -1 with errno set
 */
static int atomic_write_file(int dirfd,
                             const char *tmp_name,
                             const char *dst_name,
                             const char *data,
                             size_t len,
                             int inject_write_errno)
{
    int fd = openat(dirfd, tmp_name,
                    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                    0600);
    int saved_errno;

    if (fd < 0) {
        return -1;
    }

    if (write_full(fd, data, len) != 0) {
        saved_errno = errno;
        close(fd);
        (void)unlinkat(dirfd, tmp_name, 0);
        errno = saved_errno;
        return -1;
    }

    if (inject_write_errno != 0) {
        close(fd);
        (void)unlinkat(dirfd, tmp_name, 0);
        errno = inject_write_errno;
        return -1;
    }

    if (fsync(fd) != 0) {
        saved_errno = errno;
        close(fd);
        (void)unlinkat(dirfd, tmp_name, 0);
        errno = saved_errno;
        return -1;
    }

    if (close(fd) != 0) {
        saved_errno = errno;
        (void)unlinkat(dirfd, tmp_name, 0);
        errno = saved_errno;
        return -1;
    }

    if (renameat(dirfd, tmp_name, dirfd, dst_name) != 0) {
        saved_errno = errno;
        (void)unlinkat(dirfd, tmp_name, 0);
        errno = saved_errno;
        return -1;
    }

    if (fsync_dir_strict(dirfd) != 0) {
        return -1;
    }

    return 0;
}

/*!
 * @brief Publish a durable full-rescan recovery request for a volume
 *
 * Runs as the index owner with no Xapian writer. Uses a single per-producer
 * temp file so the number of temp files stays strictly bounded.
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[out] errbuf         optional error message buffer
 * @param[in]  errlen         size of errbuf
 * @returns 0 on success, or -1 on error (including ENOSPC)
 */
int sl_xapian_queue_publish(const char *vol_state_dir,
                            char *errbuf,
                            size_t errlen)
{
    const sl_xapian_fault_hooks_t *hooks = sl_xapian_get_fault_hooks();
    char producer_id[SL_XAPIAN_PRODUCER_ID_LEN];
    char tmp_name[64];
    char req_name[64];
    int state_fd = -1;
    int pending_fd = -1;
    int ret = -1;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "missing Xapian state directory");
        }

        return -1;
    }

    const int inject_errno = hooks != NULL ? hooks->publish_fail_errno : 0;
    sl_xapian_get_producer_id(producer_id);
    snprintf(tmp_name, sizeof(tmp_name), "%s%s",
             SL_XAPIAN_TMP_PREFIX, producer_id);
    snprintf(req_name, sizeof(req_name), "%s%s",
             SL_XAPIAN_REQ_PREFIX, producer_id);
    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s: %s", vol_state_dir, strerror(errno));
        }

        goto cleanup;
    }

    pending_fd = open_owner_dir(state_fd, SL_XAPIAN_PENDING_DIR, owner, true);

    if (pending_fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s/%s: %s", vol_state_dir,
                     SL_XAPIAN_PENDING_DIR, strerror(errno));
        }

        goto cleanup;
    }

    if (atomic_write_file(pending_fd, tmp_name, req_name,
                          SL_XAPIAN_REQ_PAYLOAD,
                          sizeof(SL_XAPIAN_REQ_PAYLOAD) - 1,
                          inject_errno) != 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s/%s/%s: %s", vol_state_dir,
                     SL_XAPIAN_PENDING_DIR, req_name, strerror(errno));
        }

        goto cleanup;
    }

    ret = 0;
cleanup:

    if (pending_fd >= 0) {
        close(pending_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Return true if a directory contains any entry starting with prefix
 *
 * @param[in] dirfd   open directory descriptor (not closed by this helper)
 * @param[in] prefix  required entry name prefix
 * @returns true when at least one matching entry exists
 */
static bool dir_has_prefix_entry(int dirfd, const char *prefix)
{
    int dup_fd = dup(dirfd);
    DIR *dir;
    const struct dirent *de;
    size_t plen = strlen(prefix);
    bool found = false;

    if (dup_fd < 0) {
        return false;
    }

    dir = fdopendir(dup_fd);

    if (dir == NULL) {
        close(dup_fd);
        return false;
    }

    rewinddir(dir);

    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, prefix, plen) == 0) {
            found = true;
            break;
        }
    }

    closedir(dir);
    return found;
}

/*!
 * @brief Tell whether a volume has any pending or abandoned claimed recovery
 *        requests
 *
 * @param[in] vol_state_dir  per-volume root-only state directory
 * @returns true when pending/ or claimed/ holds work
 */
bool sl_xapian_queue_has_work(const char *vol_state_dir)
{
    int state_fd = -1;
    int sub_fd = -1;
    bool work = false;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        return false;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd < 0) {
        goto cleanup;
    }

    sub_fd = open_owner_dir(state_fd, SL_XAPIAN_PENDING_DIR, owner, false);

    if (sub_fd >= 0) {
        work = dir_has_prefix_entry(sub_fd, SL_XAPIAN_REQ_PREFIX);
        close(sub_fd);
        sub_fd = -1;
    }

    if (!work) {
        sub_fd = open_owner_dir(state_fd, SL_XAPIAN_CLAIMED_DIR, owner, false);

        if (sub_fd >= 0) {
            work = dir_has_prefix_entry(sub_fd, SL_XAPIAN_BATCH_PREFIX);
            close(sub_fd);
            sub_fd = -1;
        }
    }

cleanup:

    if (sub_fd >= 0) {
        close(sub_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return work;
}

/*!
 * @brief Append a batch name to a sl_xapian_claim_t
 *
 * @param[in,out] claim  claim handle
 * @param[in]     name   batch subdirectory name
 * @returns 0 on success, -1 on OOM
 */
static int claim_append_batch(sl_xapian_claim_t *claim, const char *name)
{
    char **grown;
    char *copy = strdup(name);

    if (copy == NULL) {
        return -1;
    }

    grown = realloc(claim->batches, (claim->count + 1) * sizeof(char *));

    if (grown == NULL) {
        free(copy);
        return -1;
    }

    claim->batches = grown;
    claim->batches[claim->count++] = copy;
    return 0;
}

/*!
 * @brief Claim all pending recovery requests and adopt any abandoned batches
 *
 * Must be called while holding the volume's maintenance lock and before
 * starting traversal. Requests published to pending/ after this call returns
 * stay in pending/ and are untouched when this claim is acknowledged.
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[out] claim          populated with claimed batch names
 * @param[out] errbuf         optional error message buffer
 * @param[in]  errlen         size of errbuf
 * @returns 0 on success, -1 on error
 */
int sl_xapian_queue_claim(const char *vol_state_dir,
                          sl_xapian_claim_t *claim,
                          char *errbuf,
                          size_t errlen)
{
    int state_fd = -1;
    int pending_fd = -1;
    int claimed_fd = -1;
    int batch_fd = -1;
    int ret = -1;
    DIR *cdir = NULL;
    DIR *pdir = NULL;

    if (claim == NULL || vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        return -1;
    }

    memset(claim, 0, sizeof(*claim));
    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s: %s", vol_state_dir, strerror(errno));
        }

        goto cleanup;
    }

    pending_fd = open_owner_dir(state_fd, SL_XAPIAN_PENDING_DIR, owner, true);
    claimed_fd = open_owner_dir(state_fd, SL_XAPIAN_CLAIMED_DIR, owner, true);

    if (pending_fd < 0 || claimed_fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s: cannot open pending/claimed: %s",
                     vol_state_dir, strerror(errno));
        }

        goto cleanup;
    }

    /* 1. Adopt any abandoned batches left in claimed/ by a crashed owner. */
    {
        int dup_fd = dup(claimed_fd);

        if (dup_fd < 0 || (cdir = fdopendir(dup_fd)) == NULL) {
            if (dup_fd >= 0 && cdir == NULL) {
                close(dup_fd);
            }

            goto cleanup;
        }

        rewinddir(cdir);
        const struct dirent *de;
        size_t blen = strlen(SL_XAPIAN_BATCH_PREFIX);

        while ((de = readdir(cdir)) != NULL) {
            if (strncmp(de->d_name, SL_XAPIAN_BATCH_PREFIX, blen) != 0) {
                continue;
            }

            if (claim_append_batch(claim, de->d_name) != 0) {
                goto cleanup;
            }

            claim->had_abandoned = true;
        }

        closedir(cdir);
        cdir = NULL;
    }

    /* 2. Move every pending/req-* slot into a fresh claimed/batch-* dir. */
    if (dir_has_prefix_entry(pending_fd, SL_XAPIAN_REQ_PREFIX)) {
        uint8_t rbytes[8];
        uint64_t rval = 0;
        char batch_name[64];
        size_t moved = 0;
        int dup_fd;
        fill_random_bytes(rbytes, sizeof(rbytes));
        memcpy(&rval, rbytes, sizeof(rval));
        snprintf(batch_name, sizeof(batch_name), "%s%jd-%016" PRIx64,
                 SL_XAPIAN_BATCH_PREFIX, (intmax_t)time(NULL), rval);
        batch_fd = open_owner_dir(claimed_fd, batch_name, owner, true);

        if (batch_fd < 0) {
            if (errbuf != NULL && errlen > 0) {
                snprintf(errbuf, errlen, "%s/%s/%s: %s", vol_state_dir,
                         SL_XAPIAN_CLAIMED_DIR, batch_name, strerror(errno));
            }

            goto cleanup;
        }

        dup_fd = dup(pending_fd);

        if (dup_fd < 0 || (pdir = fdopendir(dup_fd)) == NULL) {
            if (dup_fd >= 0 && pdir == NULL) {
                close(dup_fd);
            }

            goto cleanup;
        }

        rewinddir(pdir);
        const struct dirent *de;
        size_t rlen = strlen(SL_XAPIAN_REQ_PREFIX);

        while ((de = readdir(pdir)) != NULL) {
            if (strncmp(de->d_name, SL_XAPIAN_REQ_PREFIX, rlen) != 0) {
                continue;
            }

            if (renameat(pending_fd, de->d_name, batch_fd, de->d_name) == 0) {
                moved++;
            } else if (errno != ENOENT) {
                if (errbuf != NULL && errlen > 0) {
                    snprintf(errbuf, errlen,
                             "failed to claim %s: %s", de->d_name,
                             strerror(errno));
                }

                goto cleanup;
            }
        }

        closedir(pdir);
        pdir = NULL;

        if (moved > 0) {
            if (fsync_dir_strict(batch_fd) != 0) {
                if (errbuf != NULL && errlen > 0) {
                    snprintf(errbuf, errlen,
                             "failed to sync claimed batch %s: %s",
                             batch_name, strerror(errno));
                }

                goto cleanup;
            }

            close(batch_fd);
            batch_fd = -1;

            if (fsync_dir_strict(claimed_fd) != 0) {
                if (errbuf != NULL && errlen > 0) {
                    snprintf(errbuf, errlen,
                             "failed to sync %s: %s",
                             SL_XAPIAN_CLAIMED_DIR, strerror(errno));
                }

                goto cleanup;
            }

            if (fsync_dir_strict(pending_fd) != 0) {
                if (errbuf != NULL && errlen > 0) {
                    snprintf(errbuf, errlen,
                             "failed to sync %s: %s",
                             SL_XAPIAN_PENDING_DIR, strerror(errno));
                }

                goto cleanup;
            }

            if (claim_append_batch(claim, batch_name) != 0) {
                goto cleanup;
            }
        } else {
            close(batch_fd);
            batch_fd = -1;
            (void)unlinkat(claimed_fd, batch_name, AT_REMOVEDIR);
        }
    }

    ret = 0;
cleanup:

    if (cdir != NULL) {
        closedir(cdir);
    }

    if (pdir != NULL) {
        closedir(pdir);
    }

    if (batch_fd >= 0) {
        close(batch_fd);
    }

    if (claimed_fd >= 0) {
        close(claimed_fd);
    }

    if (pending_fd >= 0) {
        close(pending_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();

    if (ret != 0) {
        sl_xapian_claim_free(claim);
    }

    return ret;
}

/*!
 * @brief Remove only the claimed batches listed in claim after a successful
 *        complete full scan
 *
 * Leaves any new requests published to pending/ during the scan untouched.
 *
 * @param[in]     vol_state_dir  per-volume root-only state directory
 * @param[in,out] claim          claim handle returned by sl_xapian_queue_claim
 * @param[out]    errbuf         optional error message buffer
 * @param[in]     errlen         size of errbuf
 * @returns 0 on success, -1 on error
 */
int sl_xapian_queue_ack(const char *vol_state_dir,
                        sl_xapian_claim_t *claim,
                        char *errbuf,
                        size_t errlen)
{
    const sl_xapian_fault_hooks_t *hooks = sl_xapian_get_fault_hooks();
    int state_fd = -1;
    int claimed_fd = -1;
    int ret = -1;

    if (claim == NULL || claim->count == 0) {
        return 0;
    }

    if (hooks != NULL && hooks->after_commit_before_ack != NULL) {
        hooks->after_commit_before_ack(hooks->hook_ctx);
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s: %s", vol_state_dir, strerror(errno));
        }

        goto cleanup;
    }

    claimed_fd = open_owner_dir(state_fd, SL_XAPIAN_CLAIMED_DIR, owner, false);

    if (claimed_fd < 0) {
        if (errno == ENOENT) {
            ret = 0;
        } else if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s/%s: %s", vol_state_dir,
                     SL_XAPIAN_CLAIMED_DIR, strerror(errno));
        }

        goto cleanup;
    }

    for (size_t i = 0; i < claim->count; i++) {
        int bfd = open_owner_dir(claimed_fd, claim->batches[i], owner, false);

        if (bfd < 0) {
            if (errno == ENOENT) {
                continue;
            }

            goto cleanup;
        }

        DIR *bdir = fdopendir(bfd);

        if (bdir == NULL) {
            close(bfd);
            goto cleanup;
        }

        int dir_fd = dirfd(bdir);

        if (dir_fd < 0) {
            closedir(bdir);
            goto cleanup;
        }

        const struct dirent *de;

        while ((de = readdir(bdir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }

            (void)unlinkat(dir_fd, de->d_name, 0);
        }

        closedir(bdir);

        if (unlinkat(claimed_fd, claim->batches[i], AT_REMOVEDIR) != 0
                && errno != ENOENT) {
            if (errbuf != NULL && errlen > 0) {
                snprintf(errbuf, errlen, "cannot remove claimed batch %s: %s",
                         claim->batches[i], strerror(errno));
            }

            goto cleanup;
        }
    }

    (void)fsync_dir_strict(claimed_fd);
    ret = 0;
cleanup:

    if (claimed_fd >= 0) {
        close(claimed_fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    sl_xapian_claim_free(claim);
    return ret;
}

/*!
 * @brief Release memory owned by a sl_xapian_claim_t
 *
 * @param[in,out] claim  claim handle
 */
void sl_xapian_claim_free(sl_xapian_claim_t *claim)
{
    if (claim == NULL) {
        return;
    }

    for (size_t i = 0; i < claim->count; i++) {
        free(claim->batches[i]);
    }

    free(claim->batches);
    claim->batches = NULL;
    claim->count = 0;
    claim->had_abandoned = false;
}

/*!
 * @brief Persist the last failure or partial-scan timestamp for retry backoff
 *
 * @param[in] vol_state_dir  per-volume root-only state directory
 * @param[in] when           epoch timestamp
 * @returns 0 on success, -1 on error
 */
int sl_xapian_state_record_failure(const char *vol_state_dir, time_t when)
{
    char producer_id[SL_XAPIAN_PRODUCER_ID_LEN];
    char tmp_name[64];
    char payload[64];
    int state_fd = -1;
    int len;
    int ret = -1;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        return -1;
    }

    sl_xapian_get_producer_id(producer_id);
    snprintf(tmp_name, sizeof(tmp_name), ".state-%s", producer_id);
    len = snprintf(payload, sizeof(payload), "last_failure_time=%jd\n",
                   (intmax_t)when);

    if (len < 0 || (size_t)len >= sizeof(payload)) {
        return -1;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd >= 0) {
        ret = atomic_write_file(state_fd, tmp_name, SL_XAPIAN_STATE_FILE,
                                payload, (size_t)len, 0);
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Clear the persisted failure timestamp after a clean complete scan
 *
 * @param[in] vol_state_dir  per-volume root-only state directory
 * @returns 0 on success or if absent, -1 on error
 */
int sl_xapian_state_clear_failure(const char *vol_state_dir)
{
    int state_fd = -1;
    int ret = -1;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        return -1;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd >= 0) {
        if (unlinkat(state_fd, SL_XAPIAN_STATE_FILE, 0) == 0
                || errno == ENOENT) {
            (void)fsync_dir_strict(state_fd);
            ret = 0;
        }

        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return ret;
}

/*!
 * @brief Read the persisted last failure timestamp, or 0 if none is recorded
 *
 * @param[in] vol_state_dir  per-volume root-only state directory
 * @returns epoch timestamp, or 0
 */
time_t sl_xapian_state_last_failure(const char *vol_state_dir)
{
    int state_fd = -1;
    int fd = -1;
    char buf[128];
    time_t result = 0;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        return 0;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    state_fd = open_owner_dir(AT_FDCWD, vol_state_dir, owner, false);

    if (state_fd < 0) {
        goto cleanup;
    }

    fd = openat(state_fd, SL_XAPIAN_STATE_FILE,
                O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
        goto cleanup;
    }

    ssize_t n = read(fd, buf, sizeof(buf) - 1);

    if (n > 0) {
        buf[n] = '\0';
        const char *p = strstr(buf, "last_failure_time=");

        if (p != NULL) {
            char *end = NULL;
            errno = 0;
            long long val = strtoll(p + strlen("last_failure_time="), &end, 10);

            if (errno == 0 && end != NULL && val > 0) {
                result = (time_t)val;
            }
        }
    }

cleanup:

    if (fd >= 0) {
        close(fd);
    }

    if (state_fd >= 0) {
        close(state_fd);
    }

    sl_xapian_unbecome_index_owner();
    return result;
}
