/*
 * Interprocess maintenance lock for the Spotlight Xapian backend.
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
 * @brief Portable per-volume interprocess maintenance lock for Xapian indexes
 *
 * Lock API selection, close semantics, and fork safety:
 *
 * 1. Open File Description (OFD) locks (`F_OFD_SETLK`) where supported by the
 *    OS headers and kernel (Linux 3.15+, modern FreeBSD, illumos/Solaris 11.4).
 *    OFD locks attach to the open file description rather than the process, so
 *    closing an unrelated descriptor on the same file never drops the lock.
 *    If `F_OFD_SETLK` fails at runtime with `EINVAL`, we fall back to `flock()`.
 *
 * 2. `flock(LOCK_EX | LOCK_NB)` on macOS, NetBSD, OpenBSD, and as the runtime
 *    fallback above. Like OFD locks, `flock()` attaches to the open file
 *    description and survives unrelated opens/closes within the same process.
 *
 * 3. Classic POSIX `fcntl(F_SETLK)` only as a last-resort fallback on platforms
 *    providing neither `F_OFD_SETLK` nor `flock()`.
 *
 * Fork and exec safety:
 * - The lock file is always opened with `O_NOFOLLOW | O_CLOEXEC`, so `exec()`
 *   (e.g. `afprun`, `preexec`, `postexec`) never inherits the descriptor.
 * - Both OFD locks and `flock()` share the underlying open file description
 *   across `fork()`. A `pthread_atfork()` child handler closes every tracked
 *   lock descriptor in the child process immediately after `fork()`. Because
 *   closing the child's duplicate descriptor leaves the parent's descriptor
 *   open, the parent retains the lock and the child neither holds nor can
 *   release it.
 * - The lock file `maint.lock` lives inside the owner-only `0700` per-volume
 *   state directory on local state storage and is never unlinked or replaced.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "etc/spotlight/xapian/sl_xapian_lock.h"

#define SL_XAPIAN_LOCK_FILENAME "maint.lock"
#define SL_XAPIAN_MAX_TRACKED_LOCKS 16

static pthread_mutex_t tracked_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t atfork_once = PTHREAD_ONCE_INIT;
static int tracked_fds[SL_XAPIAN_MAX_TRACKED_LOCKS];
static bool tracked_initialized = false;

/*!
 * @brief Ensure the tracked descriptor slots are initialized to -1
 */
static void tracked_init_locked(void)
{
    if (!tracked_initialized) {
        for (size_t i = 0; i < SL_XAPIAN_MAX_TRACKED_LOCKS; i++) {
            tracked_fds[i] = -1;
        }

        tracked_initialized = true;
    }
}

/*!
 * @brief Child-side pthread_atfork() handler: drop inherited lock descriptors
 *
 * Closing the child's copy of an OFD or flock() descriptor leaves the parent's
 * lock intact while ensuring the child neither keeps nor unlocks it.
 */
static void sl_xapian_lock_atfork_child(void)
{
    pthread_mutex_init(&tracked_mutex, NULL);

    if (!tracked_initialized) {
        return;
    }

    for (size_t i = 0; i < SL_XAPIAN_MAX_TRACKED_LOCKS; i++) {
        if (tracked_fds[i] >= 0) {
            close(tracked_fds[i]);
            tracked_fds[i] = -1;
        }
    }
}

/*!
 * @brief Register the fork child handler once per process
 */
static void register_atfork(void)
{
    (void)pthread_atfork(NULL, NULL, &sl_xapian_lock_atfork_child);
}

/*!
 * @brief Record an acquired lock descriptor for fork cleanup
 *
 * @param[in] fd  locked descriptor
 */
static void track_lock_fd(int fd)
{
    (void)pthread_once(&atfork_once, &register_atfork);
    (void)pthread_mutex_lock(&tracked_mutex);
    tracked_init_locked();

    for (size_t i = 0; i < SL_XAPIAN_MAX_TRACKED_LOCKS; i++) {
        if (tracked_fds[i] < 0) {
            tracked_fds[i] = fd;
            break;
        }
    }

    (void)pthread_mutex_unlock(&tracked_mutex);
}

/*!
 * @brief Remove a lock descriptor from the fork-cleanup table
 *
 * @param[in] fd  descriptor being released
 */
static void untrack_lock_fd(int fd)
{
    (void)pthread_mutex_lock(&tracked_mutex);

    if (tracked_initialized) {
        for (size_t i = 0; i < SL_XAPIAN_MAX_TRACKED_LOCKS; i++) {
            if (tracked_fds[i] == fd) {
                tracked_fds[i] = -1;
                break;
            }
        }
    }

    (void)pthread_mutex_unlock(&tracked_mutex);
}

/*!
 * @brief Attempt a nonblocking exclusive lock on an open descriptor
 *
 * @param[in]  fd     open descriptor for maint.lock
 * @param[out] busy   set to true when another process holds the lock
 * @returns 0 if acquired, -1 otherwise (with errno preserved on non-busy errors)
 */
static int try_lock_fd(int fd, bool *busy)
{
    *busy = false;
#if defined(F_OFD_SETLK)
    {
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;

        for (;;) {
            if (fcntl(fd, F_OFD_SETLK, &fl) == 0) {
                return 0;
            }

            if (errno == EINTR) {
                continue;
            }

            if (errno == EAGAIN || errno == EACCES) {
                *busy = true;
                return -1;
            }

            if (errno == EINVAL) {
                /* Older kernel without OFD locks: fall through to flock(). */
                break;
            }

            return -1;
        }
    }
#endif
#if defined(LOCK_EX) && defined(LOCK_NB)

    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            return 0;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            *busy = true;
            return -1;
        }

        return -1;
    }

#else
    {
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;

        for (;;) {
            if (fcntl(fd, F_SETLK, &fl) == 0) {
                return 0;
            }

            if (errno == EINTR) {
                continue;
            }

            if (errno == EAGAIN || errno == EACCES) {
                *busy = true;
                return -1;
            }

            return -1;
        }
    }
#endif
}

/*!
 * @brief Return the name of the active compile-time locking mechanism
 *
 * @returns "ofd", "flock", or "posix"
 */
const char *sl_xapian_lock_mechanism(void)
{
#if defined(F_OFD_SETLK)
    return "ofd";
#elif defined(LOCK_EX) && defined(LOCK_NB)
    return "flock";
#else
    return "posix";
#endif
}

/*!
 * @brief Acquire a per-volume Xapian maintenance lock without blocking
 *
 * Validates that vol_state_dir is an owner-only directory, opens or creates
 * maint.lock with O_NOFOLLOW|O_CLOEXEC and mode 0600, validates that it is a
 * regular file owned by the index owner with no group/other bits, and takes a
 * nonblocking exclusive lock. Runs under sl_xapian_become_index_owner().
 *
 * @param[in]  vol_state_dir  per-volume root-only state directory
 * @param[out] lock           populated with the held lock descriptor on success
 * @param[out] errbuf         optional error message buffer
 * @param[in]  errlen         size of errbuf
 * @returns SL_XAPIAN_OK on acquisition, SL_XAPIAN_BUSY if contended, or
 *          SL_XAPIAN_ERROR on failure
 */
sl_xapian_status_t sl_xapian_lock_try(const char *vol_state_dir,
                                      sl_xapian_lock_t *lock,
                                      char *errbuf,
                                      size_t errlen)
{
    int dirfd = -1;
    int fd = -1;
    struct stat dir_st;
    struct stat file_st;
    bool busy = false;
    sl_xapian_status_t status = SL_XAPIAN_ERROR;

    if (lock == NULL) {
        return SL_XAPIAN_ERROR;
    }

    lock->fd = -1;

    if (vol_state_dir == NULL || vol_state_dir[0] == '\0') {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "missing Xapian state directory");
        }

        return SL_XAPIAN_ERROR;
    }

    sl_xapian_become_index_owner();
    const uid_t owner = geteuid();
    dirfd = open(vol_state_dir,
                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (dirfd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s: %s", vol_state_dir, strerror(errno));
        }

        goto cleanup;
    }

    if (fstat(dirfd, &dir_st) != 0
            || !S_ISDIR(dir_st.st_mode)
            || dir_st.st_uid != owner
            || (dir_st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen,
                     "%s must be an owner-only directory (uid %ju)",
                     vol_state_dir, (uintmax_t)owner);
        }

        goto cleanup;
    }

    fd = openat(dirfd, SL_XAPIAN_LOCK_FILENAME,
                O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);

    if (fd < 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s/%s: %s", vol_state_dir,
                     SL_XAPIAN_LOCK_FILENAME, strerror(errno));
        }

        goto cleanup;
    }

    if (fstat(fd, &file_st) != 0
            || !S_ISREG(file_st.st_mode)
            || file_st.st_uid != owner
            || (file_st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen,
                     "%s/%s must be an owner-only regular file",
                     vol_state_dir, SL_XAPIAN_LOCK_FILENAME);
        }

        goto cleanup;
    }

    if (try_lock_fd(fd, &busy) != 0) {
        if (busy) {
            if (errbuf != NULL && errlen > 0) {
                snprintf(errbuf, errlen, "%s/%s is held by another session",
                         vol_state_dir, SL_XAPIAN_LOCK_FILENAME);
            }

            status = SL_XAPIAN_BUSY;
        } else if (errbuf != NULL && errlen > 0) {
            snprintf(errbuf, errlen, "%s/%s lock failed: %s",
                     vol_state_dir, SL_XAPIAN_LOCK_FILENAME, strerror(errno));
        }

        goto cleanup;
    }

    track_lock_fd(fd);
    lock->fd = fd;
    fd = -1;
    status = SL_XAPIAN_OK;
cleanup:

    if (fd >= 0) {
        close(fd);
    }

    if (dirfd >= 0) {
        close(dirfd);
    }

    sl_xapian_unbecome_index_owner();
    return status;
}

/*!
 * @brief Release a held maintenance lock and close its descriptor
 *
 * The lock file itself is never unlinked. Safe to call on an unheld handle.
 *
 * @param[in,out] lock  lock handle
 */
void sl_xapian_lock_release(sl_xapian_lock_t *lock)
{
    if (lock == NULL || lock->fd < 0) {
        return;
    }

    int fd = lock->fd;
    lock->fd = -1;
    untrack_lock_fd(fd);
    /* Closing the descriptor releases the OFD/flock/POSIX lock automatically. */
    close(fd);
}
