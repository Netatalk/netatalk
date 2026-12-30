/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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
 * @brief Fault-injection framework for the afpdtest unit harness.
 *
 * One source, two roles selected by -DFAULTINJECT_PRELOAD:
 *
 *  - Linked into the afpdtest executable (no define): provides the `fi` control
 *    block and fault_inject_reset().  A test arms a failure on `fi` right before
 *    the operation under test and disarms it right after.
 *
 *  - Built as libfaultinject.so (-DFAULTINJECT_PRELOAD) and loaded via
 *    LD_PRELOAD: interposes the libc calls defined below at dynamic-symbol
 *    resolution, so calls made INSIDE libatalk.so (ad_open/ad_close/ad_lock/…)
 *    are intercepted — which a link-time --wrap on the executable cannot reach,
 *    because libatalk is a shared library.  The interposer references the `fi`
 *    block exported by the executable (export_dynamic), forwarding to the real
 *    libc symbol via dlsym(RTLD_NEXT) unless a failure is armed.
 *
 * Trigger model (countdown + errno): the per-call "armed" flag enables
 * interception; "fail_after" = N lets the next N armed calls succeed and fails
 * call N+1 once, with the per-call "errno".  Because LD_PRELOAD interposition is
 * global, the armed flag MUST be set only around the operation under test (and
 * cleared with fault_inject_reset()), or unrelated infrastructure calls get hit.
 *
 * Interception is not reliable on every platform (notably macOS's two-level
 * namespace ignores plain symbol preloads); the self-test probes whether it
 * works and dependent tests skip when it does not.
 */

#include "faultinject.h"

#ifndef FAULTINJECT_PRELOAD

/* ---- Role 1: control block, linked into the afpdtest executable ---- */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

struct fault_inject fi;

void fault_inject_reset(void)
{
    fi = (struct fault_inject) {
        0
    };
}

/*!
 * @brief Is the LD_PRELOAD open() interposer active on this platform?
 *
 * Arms a one-shot open() failure and probes it against the given scratch path.
 * Returns 1 if the injected failure fired (interception works), 0 otherwise
 * (e.g. macOS two-level namespace, or the preload was not loaded).  Leaves `fi`
 * reset.  Injection-dependent tests should gate on this and return TEST_SKIP
 * when it is 0, so coverage stays honest per platform.
 */
int faultinject_open_works(const char *scratch_path)
{
    int worked;
    int fd;
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = 0;          /* fail the very next open() */
    fi.open_errno = EMFILE;
    errno = 0;
    fd = open(scratch_path, O_RDONLY | O_CREAT, 0600);
    /* Interception works iff the armed failure fired (open returned -1/EMFILE);
     * if it returned a real fd the preload is not active on this platform. */
    worked = (fd < 0 && errno == EMFILE);

    if (fd >= 0) {
        close(fd);
        (void)unlink(scratch_path);
    }

    fault_inject_reset();
    return worked;
}

#else /* FAULTINJECT_PRELOAD */

/* ---- Role 2: LD_PRELOAD interposer (libfaultinject.so) ---- */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/sendfile.h>
#endif

#ifdef HAVE_POSIX_ACLS
#include <sys/acl.h>
#endif /* HAVE_POSIX_ACLS */

/* `fi` is defined in the afpdtest executable and exported dynamically; this is
 * the same object the test code arms.  A weak fallback keeps the preload
 * self-consistent if ever loaded into a process that does not define it. */
struct fault_inject __attribute__((weak)) fi;

/* Returns 1 (and sets errno) when this armed counter should fire now. */
static int fault_should_fire(int armed, int *fail_after, int errnum)
{
    if (!armed) {
        return 0;
    }

    if (*fail_after > 0) {
        (*fail_after)--;
        return 0;
    }

    if (*fail_after == 0) {
        *fail_after = -1;       /* fire once, then stop */
        errno = errnum;
        return 1;
    }

    return 0;
}

/*! @brief Count an armed call on c and tell whether it fails now */
static int fi_call_fire(struct fi_call *c)
{
    if (c->armed) {
        c->calls++;
    }

    /* past its first failure, fail_more calls fail too */
    if (c->armed && c->fail_after < 0 && c->fail_more > 0) {
        c->fail_more--;
        errno = c->errnum;
        return 1;
    }

    return fault_should_fire(c->armed, &c->fail_after, c->errnum);
}

/*!
 * @brief The real call of an interposer: under 64-bit offsets glibc names the
 *        definition name64, and on a 32-bit build its plain name is the
 *        32-bit call, so name64 is looked up first
 */
static void *fi_real64(const char *name64, const char *name)
{
    void *real = dlsym(RTLD_NEXT, name64);
    return real != NULL ? real : dlsym(RTLD_NEXT, name);
}

typedef int (*open_fn)(const char *, int, ...);
typedef int (*open2_fn)(const char *, int);
typedef int (*close_fn)(int);
typedef int (*fcntl_fn)(int, int, ...);
typedef int (*chdir_fn)(const char *);
typedef int (*openat_fn)(int, const char *, int, ...);
typedef int (*fchdir_fn)(int);
#ifndef dirfd
typedef int (*dirfd_fn)(DIR *);
#endif

static open_fn   real_open;
static open2_fn  real_open_2;
static open2_fn  real_open64_2;
static close_fn  real_close;
static fcntl_fn  real_fcntl;
static chdir_fn  real_chdir;
static openat_fn real_openat;
static fchdir_fn real_fchdir;
#ifndef dirfd
static dirfd_fn  real_dirfd;
#endif

#ifndef O_TMPFILE
#define O_TMPFILE 0
#endif

/*!
 * @brief Whether an open with flags passes a mode: O_CREAT, or all of
 *        O_TMPFILE, which holds O_DIRECTORY's bit
 *
 * Reading a mode the call did not pass is undefined behaviour.
 *
 * @param[in] flags  the open flags
 * @returns 1 when the call carries a mode, else 0
 */
static int open_takes_mode(int flags)
{
    return (flags & O_CREAT)
           || (O_TMPFILE != 0 && (flags & O_TMPFILE) == O_TMPFILE);
}

/*!
 * @brief Run a one-shot hook, cleared and with its interposer disarmed while
 *        it runs, so the calls the hook makes pass through
 *
 * @param[in,out] hook   the hook, NULL afterwards
 * @param[in,out] armed  the interposer's arming, restored afterwards
 */
static void fi_run_hook(void (**hook)(void), int *armed)
{
    void (*fn)(void) = *hook;
    const int was_armed = *armed;
    *hook = NULL;
    *armed = 0;
    fn();
    *armed = was_armed;
}

/*!
 * @brief Record an open-family call and decide whether to fail it
 *
 * The attempt is recorded before the decision, only while armed; an open
 * without the flags of open_fail_flags is neither recorded nor failed. A hook
 * runs first, so the opens it makes pass through.
 *
 * @param[in] flags  the open flags
 * @returns 1 when the caller injects the failure, with errno set
 */
static int open_armed_should_fire(int flags)
{
    if (fi.open_hook != NULL
            && (flags & fi.open_hook_flags) == fi.open_hook_flags) {
        fi_run_hook(&fi.open_hook, &fi.open_armed);
    }

    if (!fi.open_armed) {
        return 0;
    }

    if (fi.open_fail_flags
            && (flags & fi.open_fail_flags) != fi.open_fail_flags) {
        return 0;
    }

    fi.open_calls++;
    fi.open_last_flags = flags;
    return fault_should_fire(fi.open_armed, &fi.open_fail_after, fi.open_errno);
}

/*!
 * @brief open() interposer: records an armed open and fails it as
 *        open_armed_should_fire() decides
 *
 * Under glibc with _FILE_OFFSET_BITS=64 <fcntl.h> renames this definition to
 * open64(), the symbol LFS callers reference, so no second definition exists;
 * musl keeps it as open(). The mode is read only where the call passes one.
 */
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (open_takes_mode(flags)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }

    if (!real_open) {
        real_open = (open_fn)fi_real64("open64", "open");
    }

    if (open_armed_should_fire(flags)) {
        return -1;
    }

    return real_open(path, flags, mode);
}

/* _FORTIFY_SOURCE (default on Ubuntu's GCC, glibc >= 2.42) rewrites a no-mode
 * open(path, flags) to __open_2()/__open64_2() instead of open()/open64().
 * Every of_get_locks/deletefile probe open is no-O_CREAT, so without these
 * interposers an armed failure never fires on a fortified build and a
 * fail-closed test reads a real ENOENT as "no rfork".  No O_CREAT here means no
 * mode argument.  The __asm__ labels pin the real symbol names: under
 * _FILE_OFFSET_BITS=64 the identifier __open_2 would itself emit __open64_2 and
 * collide, so private identifiers keep both interposers distinct (LFS + 32-bit). */
int fi_open_2(const char *path, int flags) __asm__("__open_2");
int fi_open64_2(const char *path, int flags) __asm__("__open64_2");

int fi_open_2(const char *path, int flags)
{
    if (!real_open_2) {
        real_open_2 = (open2_fn)dlsym(RTLD_NEXT, "__open_2");
    }

    if (open_armed_should_fire(flags)) {
        return -1;
    }

    return real_open_2(path, flags);
}

int fi_open64_2(const char *path, int flags)
{
    if (!real_open64_2) {
        real_open64_2 = (open2_fn)dlsym(RTLD_NEXT, "__open64_2");
    }

    if (open_armed_should_fire(flags)) {
        return -1;
    }

    return real_open64_2(path, flags);
}

/*! @brief close() interposer: counts and fails armed calls */
int close(int fd)
{
    if (!real_close) {
        real_close = (close_fn)dlsym(RTLD_NEXT, "close");
    }

    if (fi_call_fire(&fi.close)) {
        /* The fd IS still closed (mirror real close-on-error semantics); only
         * the reported result is the injected failure. */
        real_close(fd);
        return -1;
    }

    return real_close(fd);
}

/*! @brief count, cut to max when max is set */
static size_t fi_cap(size_t count, int max)
{
    return max > 0 && count > (size_t)max ? (size_t)max : count;
}

typedef ssize_t (*read_fn)(int, void *, size_t);
static read_fn real_read;

/*! @brief read() interposer: counts and fails armed calls, and reads no
 *         more than read_max bytes a call when it is set */
ssize_t read(int fd, void *buf, size_t count)
{
    if (!real_read) {
        real_read = (read_fn)dlsym(RTLD_NEXT, "read");
    }

    if (fi_call_fire(&fi.read)) {
        return -1;
    }

    return real_read(fd, buf, fi_cap(count, fi.read_max));
}

typedef ssize_t (*write_fn)(int, const void *, size_t);
static write_fn real_write;

/*!
 * @brief write() interposer: a call write_hook answers 1 and the next
 *        write_zero calls write nothing and return 0, and with write_max set
 *        a call writes no more than write_max bytes
 */
ssize_t write(int fd, const void *buf, size_t count)
{
    if (!real_write) {
        real_write = (write_fn)dlsym(RTLD_NEXT, "write");
    }

    if (fi.write_hook != NULL && fi.write_hook(fd, buf, count) == 1) {
        return 0;
    }

    if (fi.write_zero > 0) {
        fi.write_zero--;
        return 0;
    }

    return real_write(fd, buf, fi_cap(count, fi.write_max));
}

typedef ssize_t (*sendmsg_fn)(int, const struct msghdr *, int);
static sendmsg_fn real_sendmsg;

/*!
 * @brief sendmsg() interposer that hands write_hook a call's first buffer
 */
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags)
{
    if (!real_sendmsg) {
#if defined(__sun) && defined(_XPG4_2)
        /* X/Open sockets rename sendmsg(), this definition included */
        real_sendmsg = (sendmsg_fn)dlsym(RTLD_NEXT, "__xnet_sendmsg");
#else
        real_sendmsg = (sendmsg_fn)dlsym(RTLD_NEXT, "sendmsg");
#endif
    }

    if (fi.write_hook != NULL && msg->msg_iovlen > 0
            && fi.write_hook(fd, msg->msg_iov[0].iov_base,
                             msg->msg_iov[0].iov_len) == 1) {
        errno = EPIPE;
        return -1;
    }

    return real_sendmsg(fd, msg, flags);
}

typedef ssize_t (*pread_fn)(int, void *, size_t, off_t);
static pread_fn real_pread;

/*! @brief pread() interposer: counts every call, and has read()'s countdown
 *         and cap */
ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
    if (!real_pread) {
        real_pread = (pread_fn)fi_real64("pread64", "pread");
    }

    fi.pread_calls++;

    if (fi_call_fire(&fi.read)) {
        return -1;
    }

    return real_pread(fd, buf, fi_cap(count, fi.read_max), offset);
}

typedef ssize_t (*pwrite_fn)(int, const void *, size_t, off_t);
static pwrite_fn real_pwrite;

/*! @brief pwrite() interposer: counts and fails armed calls */
ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
    if (!real_pwrite) {
        real_pwrite = (pwrite_fn)fi_real64("pwrite64", "pwrite");
    }

    if (fi_call_fire(&fi.pwrite)) {
        return -1;
    }

    return real_pwrite(fd, buf, count, offset);
}

typedef off_t (*lseek_fn)(int, off_t, int);
static lseek_fn real_lseek;

/*! @brief lseek() interposer: counts and fails armed calls */
off_t lseek(int fd, off_t offset, int whence)
{
    if (!real_lseek) {
        real_lseek = (lseek_fn)fi_real64("lseek64", "lseek");
    }

    if (fi_call_fire(&fi.lseek)) {
        return -1;
    }

    return real_lseek(fd, offset, whence);
}

typedef int (*asp_wrtcont_fn)(void *, char *, size_t *);
static asp_wrtcont_fn real_asp_wrtcont;

/*!
 * @brief asp_wrtcont() interposer: counts and fails armed calls, or with
 *        asp_wrtcont_fill hands back the bytes asked for, 0xa5 each, as an
 *        AppleTalk client's write continuation would
 */
int asp_wrtcont(void *asp, char *buf, size_t *buflen)
{
    if (fi_call_fire(&fi.asp_wrtcont)) {
        return -1;
    }

    if (fi.asp_wrtcont_fill) {
        memset(buf, 0xa5, *buflen);
        return 0;
    }

    if (!real_asp_wrtcont) {
        real_asp_wrtcont = (asp_wrtcont_fn)dlsym(RTLD_NEXT, "asp_wrtcont");
    }

    return real_asp_wrtcont(asp, buf, buflen);
}

/* fcntl()'s third argument is absent, an int or a pointer by command; it is
 * read and forwarded as one pointer-sized slot, as libc's own fcntl() reads
 * it, so every command keeps its argument. */
int fcntl(int fd, int cmd, ...)
{
    va_list ap;
    void *arg;
    va_start(ap, cmd);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (!real_fcntl) {
        real_fcntl = (fcntl_fn)dlsym(RTLD_NEXT, "fcntl");
    }

    /* Record lock-fcntl calls so a test can assert HOW a probe locked (count,
     * range, type) — e.g. that a range probe never issues l_len == 0 (which would
     * sweep the share-mode band).  Only while watching, to stay inert otherwise. */
    if (fi.fcntl_watch && arg != NULL
            && (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW)) {
        const struct flock *flk = arg;

        if (cmd == F_GETLK) {
            fi.getlk_calls++;
        } else {
            fi.setlk_calls++;
        }

        fi.lock_last_cmd   = cmd;
        fi.lock_last_type  = flk->l_type;
        fi.lock_last_start = flk->l_start;
        fi.lock_last_len   = flk->l_len;

        if (fi.lock_calls < FI_LOCK_CALLS) {
            fi.lock_call[fi.lock_calls] = (struct fi_lock) {
                cmd, flk->l_type, flk->l_start, flk->l_len
            };
        }

        fi.lock_calls++;
    }

    /* another process's truncate, landing after the caller sized the file */
    if (fi.shrink_armed && (cmd == F_SETLK || cmd == F_SETLKW)) {
        fi.shrink_armed = 0;

        if (ftruncate(fi.shrink_fd, fi.shrink_to) != 0) {
            return -1;
        }
    }

    /* another process's rename onto a name, landing after the caller's stat
     * of it */
    if (fi.rename_armed && (cmd == F_SETLK || cmd == F_SETLKW)) {
        fi.rename_armed = 0;

        if (rename(fi.rename_from, fi.rename_to) != 0) {
            return -1;
        }
    }

    if (fault_should_fire(fi.fcntl_armed, &fi.fcntl_fail_after, fi.fcntl_errno)) {
        return -1;
    }

#ifdef F_SETPIPE_SZ

    /* over the pipe budget the kernel makes two-page pipes and grows none */
    if (fi.pipe_budget_spent && cmd == F_GETPIPE_SZ) {
        return 2 * (int)sysconf(_SC_PAGESIZE);
    }

    if (cmd == F_SETPIPE_SZ) {
        int size = (int)(intptr_t)arg;

        /* the kernel's refusal over the budget or above fs.pipe-max-size */
        if (fi.pipe_budget_spent
                || (fi.pipe_size_limit > 0 && size > fi.pipe_size_limit)) {
            errno = EPERM;
            return -1;
        }
    }

#endif
    return real_fcntl(fd, cmd, arg);
}

/*!
 * @brief chdir() interposer: runs chdir_hook ahead of a relative path, counts
 *        armed calls, those of an absolute path apart, fails them, and fails
 *        the absolute paths chdir_fail_abs_but excludes
 */
int chdir(const char *path)
{
    const int absolute = path != NULL && path[0] == '/';

    if (!real_chdir) {
        real_chdir = (chdir_fn)dlsym(RTLD_NEXT, "chdir");
    }

    if (!absolute && fi.chdir_hook != NULL) {
        fi_run_hook(&fi.chdir_hook, &fi.chdir.armed);
    }

    if (fi.chdir.armed && absolute) {
        fi.chdir_abs_calls++;
    }

    if (fi_call_fire(&fi.chdir)) {
        return -1;
    }

    if (absolute && fi.chdir_fail_abs_but != NULL
            && strcmp(path, fi.chdir_fail_abs_but) != 0) {
        errno = EACCES;
        return -1;
    }

    return real_chdir(path);
}

/*!
 * @brief openat() interposer: counts the calls from openat_fd while
 *        openat_watch is set
 *
 * Under glibc with _FILE_OFFSET_BITS=64 this definition is openat64(), as
 * open()'s is open64().
 */
int openat(int fd, const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (open_takes_mode(flags)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }

    if (!real_openat) {
        real_openat = (openat_fn)fi_real64("openat64", "openat");
    }

    if (fi.openat_watch && fd == fi.openat_fd) {
        fi.openat_fd_calls++;
    }

    return real_openat(fd, path, flags, mode);
}

int fchdir(int fd)
{
    if (!real_fchdir) {
        real_fchdir = (fchdir_fn)dlsym(RTLD_NEXT, "fchdir");
    }

    if (fault_should_fire(fi.fchdir_armed, &fi.fchdir_fail_after,
                          fi.fchdir_errno)) {
        return -1;
    }

    return real_fchdir(fd);
}

/* Some systems (notably NetBSD) define dirfd as a DIR-field macro.  Those
 * calls cannot reach an interposer; the veto fault test probes and skips. */
#ifndef dirfd
int dirfd(DIR *dirp)
{
    int fd;

    if (!real_dirfd) {
        real_dirfd = (dirfd_fn)dlsym(RTLD_NEXT, "dirfd");
    }

    fd = real_dirfd(dirp);

    if (fi.dirfd_armed) {
        fi.dirfd_calls++;
    }

    if (fault_should_fire(fi.dirfd_armed, &fi.dirfd_fail_after,
                          fi.dirfd_errno)) {
        fi.dirfd_failed_fd = fd;
        return -1;
    }

    return fd;
}
#endif

#ifdef __linux__
typedef int (*pipe2_fn)(int[2], int);
static pipe2_fn real_pipe2;

/*! @brief pipe2() interposer: counts and fails armed calls */
int pipe2(int fds[2], int flags)
{
    if (!real_pipe2) {
        real_pipe2 = (pipe2_fn)dlsym(RTLD_NEXT, "pipe2");
    }

    if (fi_call_fire(&fi.pipe2)) {
        return -1;
    }

    return real_pipe2(fds, flags);
}

typedef ssize_t (*splice_fn)(int, loff_t *, int, loff_t *, size_t,
                             unsigned int);
static splice_fn real_splice;

/*!
 * @brief splice() interposer: counts and fails armed calls, a call with an
 *        output offset on the file side and one without on the socket side
 */
ssize_t splice(int fd_in, loff_t *off_in, int fd_out, loff_t *off_out,
               size_t len, unsigned int flags)
{
    struct fi_call *side = off_out != NULL ? &fi.splice_file
                               : &fi.splice_sock;

    if (!real_splice) {
        real_splice = (splice_fn)dlsym(RTLD_NEXT, "splice");
    }

    if (fi_call_fire(side)) {
        return -1;
    }

    return real_splice(fd_in, off_in, fd_out, off_out, len, flags);
}

typedef int (*poll_fn)(struct pollfd *, nfds_t, int);
static poll_fn real_poll;

/*!
 * @brief poll() interposer: with poll_urgent, a wait for POLLPRI on one
 *        descriptor reports an urgent byte and no data at once, as an urgent
 *        byte past a gap in the stream does, and every one-descriptor wait
 *        is counted
 *
 * With poll_full, no descriptor has room to write.
 */
int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    int ready;

    if (!real_poll) {
        real_poll = (poll_fn)dlsym(RTLD_NEXT, "poll");
    }

    if (fi.poll_urgent && nfds == 1) {
        fi.poll_waits++;

        if (fds[0].events & POLLPRI) {
            fds[0].revents = POLLPRI;
            fi.poll_urgent_wakeups++;
            return 1;
        }
    }

    ready = real_poll(fds, nfds, timeout);

    for (nfds_t i = 0; fi.poll_full && ready > 0 && i < nfds; i++) {
        if (fds[i].revents & POLLOUT) {
            fds[i].revents &= ~POLLOUT;

            if (fds[i].revents == 0) {
                ready--;
            }
        }
    }

    return ready;
}
#endif /* __linux__ */

#if defined(__linux__) || defined(__FreeBSD__)
/* the option dsi_cork() sets */
#ifdef __linux__
#define FI_CORK TCP_CORK
#else
#define FI_CORK TCP_NOPUSH
#endif

typedef int (*setsockopt_fn)(int, int, int, const void *, socklen_t);
static setsockopt_fn real_setsockopt;

/*! @brief setsockopt() interposer: records the cork cork_fd takes */
int setsockopt(int fd, int level, int name, const void *val, socklen_t len)
{
    int ret;

    if (!real_setsockopt) {
        real_setsockopt = (setsockopt_fn)dlsym(RTLD_NEXT, "setsockopt");
    }

    ret = real_setsockopt(fd, level, name, val, len);

    if (ret == 0 && fi.cork_watch && fd == fi.cork_fd && level == IPPROTO_TCP
            && name == FI_CORK) {
        fi.cork_on = *(const int *)val != 0;
        fi.cork_sets++;
    }

    return ret;
}

/*! @brief Count a send call on cork_fd, and whether the cork held it */
static void fi_cork_count(int fd)
{
    if (fi.cork_watch && fd == fi.cork_fd) {
        fi.cork_calls++;
        fi.cork_held += fi.cork_on;
    }
}

#ifdef __linux__
typedef ssize_t (*sendfile_fn)(int, int, off_t *, size_t);
#else
typedef int (*sendfile_fn)(int, int, off_t, size_t, struct sf_hdtr *, off_t *,
                           int);
#endif
static sendfile_fn real_sendfile;

/*! @brief Count an armed sendfile() call; does it fail? */
static int sendfile_should_fire(void)
{
    if (!real_sendfile) {
        real_sendfile = (sendfile_fn)fi_real64("sendfile64", "sendfile");
    }

    return fi_call_fire(&fi.sendfile);
}
#endif

#ifdef __linux__
typedef ssize_t (*send_fn)(int, const void *, size_t, int);
static send_fn real_send;

/*! @brief send() interposer: counts and fails armed calls, and sends no
 *         more than send_max bytes a call when it is set */
ssize_t send(int fd, const void *buf, size_t len, int flags)
{
    if (!real_send) {
        real_send = (send_fn)dlsym(RTLD_NEXT, "send");
    }

    fi_cork_count(fd);

    if (fi_call_fire(&fi.send)) {
        return -1;
    }

    return real_send(fd, buf, fi_cap(len, fi.send_max), flags);
}

/*! @brief sendfile() interposer: counts and fails armed calls; with
 *         sendfile_fake reports a call that sent its count, moving none, and
 *         with sendfile_eof_einval fails a call at the end of the file with
 *         EINVAL, as illumos's sendfilev() does */
ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count)
{
    ssize_t len;
    fi_cork_count(out_fd);

    if (sendfile_should_fire()) {
        return -1;
    }

    if (fi.sendfile_fake) {
        /* a native 32-bit kernel refuses a count no ssize_t holds */
        if (count > SSIZE_MAX) {
            errno = EINVAL;
            return -1;
        }

        /* the most one Linux call sends */
        if (count > 0x7ffff000) {
            count = 0x7ffff000;
        }

        *offset += (off_t)count;
        return (ssize_t)count;
    }

    len = real_sendfile(out_fd, in_fd, offset, count);

    if (len == 0 && count > 0 && fi.sendfile_eof_einval) {
        errno = EINVAL;
        return -1;
    }

    return len;
}
#elif defined(__FreeBSD__)
/*! @brief sendfile() interposer: counts and fails armed calls, sending none */
int sendfile(int fd, int s, off_t offset, size_t nbytes, struct sf_hdtr *hdtr,
             off_t *sbytes, int flags)
{
    fi_cork_count(s);

    if (sendfile_should_fire()) {
        if (sbytes != NULL) {
            *sbytes = 0;
        }

        return -1;
    }

    return real_sendfile(fd, s, offset, nbytes, hdtr, sbytes, flags);
}
#endif

typedef int (*fstat_fn)(int, void *);
static fstat_fn real_fstat;
static fstat_fn real_fstat64;
static fstat_fn real_fstat50;
static fstat_fn real_fstat64_time64;
static fstat_fn real_fstat_time64;

/* a large-file glibc build calls fstat64, NetBSD's headers rename fstat()
 * to __fstat50, a 32-bit build with a 64-bit time_t calls __fstat64_time64
 * (glibc) or __fstat_time64 (musl), other builds call fstat; each forwards
 * to its own name, so the caller's struct stat layout is kept */
int fi_fstat(int fd, void *st) __asm__("fstat");
int fi_fstat64(int fd, void *st) __asm__("fstat64");
int fi_fstat50(int fd, void *st) __asm__("__fstat50");
int fi_fstat64_time64(int fd, void *st) __asm__("__fstat64_time64");
int fi_fstat_time64(int fd, void *st) __asm__("__fstat_time64");

/*! @brief Count an fstat() of the watched descriptor, of any while
 *         fstat_fd is -1 */
static void fstat_watched(int fd)
{
    if (fi.fstat_watch && (fi.fstat_fd == -1 || fd == fi.fstat_fd)) {
        fi.fstat_calls++;
    }
}

/*! @brief fstat() interposer: counts watched calls on fi.fstat_fd */
int fi_fstat(int fd, void *st)
{
    if (!real_fstat) {
        real_fstat = (fstat_fn)dlsym(RTLD_NEXT, "fstat");
    }

    fstat_watched(fd);
    return real_fstat(fd, st);
}

/*! @brief fstat64() interposer: counts watched calls on fi.fstat_fd */
int fi_fstat64(int fd, void *st)
{
    if (!real_fstat64) {
        real_fstat64 = (fstat_fn)dlsym(RTLD_NEXT, "fstat64");
    }

    fstat_watched(fd);
    return real_fstat64(fd, st);
}

/*! @brief __fstat50() interposer: counts watched calls on fi.fstat_fd */
int fi_fstat50(int fd, void *st)
{
    if (!real_fstat50) {
        real_fstat50 = (fstat_fn)dlsym(RTLD_NEXT, "__fstat50");
    }

    fstat_watched(fd);
    return real_fstat50(fd, st);
}

/*! @brief __fstat64_time64() interposer: counts watched calls on fi.fstat_fd */
int fi_fstat64_time64(int fd, void *st)
{
    if (!real_fstat64_time64) {
        real_fstat64_time64 = (fstat_fn)dlsym(RTLD_NEXT, "__fstat64_time64");
    }

    fstat_watched(fd);
    return real_fstat64_time64(fd, st);
}

/*! @brief __fstat_time64() interposer: counts watched calls on fi.fstat_fd */
int fi_fstat_time64(int fd, void *st)
{
    if (!real_fstat_time64) {
        real_fstat_time64 = (fstat_fn)dlsym(RTLD_NEXT, "__fstat_time64");
    }

    fstat_watched(fd);
    return real_fstat_time64(fd, st);
}

typedef time_t (*time_fn)(time_t *);
typedef int64_t (*time64_fn)(int64_t *);
static time_fn real_time;
static time_fn real_time50;
static time64_fn real_time64;

/* NetBSD's headers rename time() to __time50, a 32-bit build with a 64-bit
 * time_t calls __time64, whose time_t this build's may not be, and other
 * builds call time; pinned names keep a header's rename off the
 * definitions */
time_t fi_time(time_t *t) __asm__("time");
time_t fi_time50(time_t *t) __asm__("__time50");
int64_t fi_time64(int64_t *t) __asm__("__time64");

/*! @brief Count a time() call while fi.time_watch is set */
static void time_watched(void)
{
    if (fi.time_watch) {
        fi.time_calls++;
    }
}

/*! @brief time() interposer: counts calls while fi.time_watch is set */
time_t fi_time(time_t *t)
{
    if (!real_time) {
        real_time = (time_fn)dlsym(RTLD_NEXT, "time");
    }

    time_watched();
    return real_time(t);
}

/*! @brief __time50() interposer: counts calls while fi.time_watch is set */
time_t fi_time50(time_t *t)
{
    if (!real_time50) {
        real_time50 = (time_fn)dlsym(RTLD_NEXT, "__time50");
    }

    time_watched();
    return real_time50(t);
}

/*! @brief __time64() interposer: counts calls while fi.time_watch is set */
int64_t fi_time64(int64_t *t)
{
    if (!real_time64) {
        real_time64 = (time64_fn)dlsym(RTLD_NEXT, "__time64");
    }

    time_watched();
    return real_time64(t);
}

typedef int (*statvfs_fn)(const char *, struct statvfs *);
static statvfs_fn real_statvfs;

/*!
 * @brief statvfs() interposer: reports the filesystem read-only while armed
 *
 * The header renames this definition where libc versions the call (glibc
 * statvfs64, NetBSD __statvfs90); the real function with the same struct
 * carries that name too, so it is looked up under this definition's own
 * name first, when dladdr() names this very definition. A call whose real
 * function is not found fails with ENOSYS.
 */
int statvfs(const char *path, struct statvfs *buf)
{
    int ret;

    if (!real_statvfs) {
        Dl_info self;

        if (dladdr((void *)statvfs, &self) && self.dli_sname
                && self.dli_saddr == (void *)statvfs) {
            real_statvfs = (statvfs_fn)dlsym(RTLD_NEXT, self.dli_sname);
        }

        if (!real_statvfs) {
            real_statvfs = (statvfs_fn)fi_real64("statvfs64", "statvfs");
        }

        if (!real_statvfs) {
            errno = ENOSYS;
            return -1;
        }
    }

    ret = real_statvfs(path, buf);

    if (ret == 0 && fi.statvfs_rdonly) {
        buf->f_flag |= ST_RDONLY;
    }

    return ret;
}

typedef int (*access_fn)(const char *, int);
static access_fn real_access;

/*!
 * @brief access() interposer: fails an armed call with the armed errno
 */
int access(const char *path, int mode)
{
    if (!real_access) {
        real_access = (access_fn)dlsym(RTLD_NEXT, "access");
    }

    if (fault_should_fire(fi.access_armed, &fi.access_fail_after,
                          fi.access_errno)) {
        return -1;
    }

    return real_access(path, mode);
}

/* No <utime.h>: NetBSD renames utime() there, and a renamed definition
 * would take the 64-bit call yet forward it to the old one */
struct utimbuf;
typedef int (*utime_fn)(const char *, const struct utimbuf *);
static utime_fn real_utime;

/*!
 * @brief utime() interposer: counts watched calls and fails an armed one
 */
int utime(const char *path, const struct utimbuf *times)
{
    if (!real_utime) {
        real_utime = (utime_fn)dlsym(RTLD_NEXT, "utime");
    }

    if (fi.utime_watch) {
        fi.utime_calls++;
    }

    if (fi_call_fire(&fi.utime)) {
        return -1;
    }

    return real_utime(path, times);
}

typedef int (*utimensat_fn)(int, const char *, const struct timespec *, int);
static utimensat_fn real_utimensat;

/*!
 * @brief utimensat() interposer: counts watched calls with utime()'s, fails
 *        an armed one with them, and stamps a call without times
 *        utime_lag_ms behind the clock
 *
 * <sys/stat.h> renames this definition where libc versions the call (glibc
 * with 64-bit time on a 32-bit build), so the real function is looked up
 * under this definition's own name first, as statvfs() is.
 */
int utimensat(int dirfd, const char *path, const struct timespec *times,
              int flags)
{
    struct timespec lag[2];

    if (!real_utimensat) {
        Dl_info self;

        if (dladdr((void *)utimensat, &self) && self.dli_sname
                && self.dli_saddr == (void *)utimensat) {
            real_utimensat = (utimensat_fn)dlsym(RTLD_NEXT, self.dli_sname);
        }

        if (!real_utimensat) {
            real_utimensat = (utimensat_fn)dlsym(RTLD_NEXT, "utimensat");
        }
    }

    if (fi.utime_watch) {
        fi.utime_calls++;
    }

    if (fi_call_fire(&fi.utime)) {
        return -1;
    }

    if (times == NULL && fi.utime_lag_ms > 0
            && clock_gettime(CLOCK_REALTIME, &lag[0]) == 0) {
        lag[0].tv_sec -= fi.utime_lag_ms / 1000;
        lag[0].tv_nsec -= (fi.utime_lag_ms % 1000) * 1000L * 1000L;

        if (lag[0].tv_nsec < 0) {
            lag[0].tv_nsec += 1000L * 1000L * 1000L;
            lag[0].tv_sec--;
        }

        lag[1] = lag[0];
        times = lag;
    }

    return real_utimensat(dirfd, path, times, flags);
}

/* the clock coarse_time() reads, by its choice */
#if defined(CLOCK_REALTIME_COARSE)
#define FI_COARSE_CLOCK CLOCK_REALTIME_COARSE
#elif defined(CLOCK_REALTIME_FAST)
#define FI_COARSE_CLOCK CLOCK_REALTIME_FAST
#else
#define FI_COARSE_CLOCK CLOCK_REALTIME
#endif

typedef int (*clock_gettime_fn)(clockid_t, struct timespec *);
static clock_gettime_fn real_clock_gettime;

/*!
 * @brief clock_gettime() interposer: while clock_fake is set, the wall clock
 *        and the clock coarse_time() reads answer clock_sec, and
 *        clock_calls counts those answers
 *
 * <time.h> renames this definition where libc versions the call (glibc with
 * 64-bit time on a 32-bit build), so the real function is looked up under
 * this definition's own name first, as utimensat()'s is.
 */
int clock_gettime(clockid_t clk, struct timespec *ts)
{
    if (!real_clock_gettime) {
        Dl_info self;

        if (dladdr((void *)clock_gettime, &self) && self.dli_sname
                && self.dli_saddr == (void *)clock_gettime) {
            real_clock_gettime = (clock_gettime_fn)dlsym(RTLD_NEXT,
                                                         self.dli_sname);
        }

        if (!real_clock_gettime) {
            real_clock_gettime = (clock_gettime_fn)dlsym(RTLD_NEXT,
                                                         "clock_gettime");
        }
    }

    if (fi.clock_fake
            && (clk == CLOCK_REALTIME || clk == FI_COARSE_CLOCK)) {
        fi.clock_calls++;
        ts->tv_sec = fi.clock_sec;
        ts->tv_nsec = 0;
        return 0;
    }

    return real_clock_gettime(clk, ts);
}

typedef int (*nanosleep_fn)(const struct timespec *, struct timespec *);
static nanosleep_fn real_nanosleep;

/*!
 * @brief Look up the real nanosleep(), at load: a session's two threads call
 *        it at once
 *
 * <time.h> may rename the interposer (NetBSD's __nanosleep50), so the name
 * dladdr() gives comes first.
 */
__attribute__((constructor)) static void fi_nanosleep_init(void)
{
    Dl_info self;

    if (dladdr((void *)nanosleep, &self) && self.dli_sname
            && self.dli_saddr == (void *)nanosleep) {
        real_nanosleep = (nanosleep_fn)dlsym(RTLD_NEXT, self.dli_sname);
    }

    if (!real_nanosleep) {
        real_nanosleep = (nanosleep_fn)dlsym(RTLD_NEXT, "nanosleep");
    }
}

/*!
 * @brief nanosleep() interposer: sleep_hook runs ahead of a sleep of
 *        sleep_min seconds or more, and nonzero skips the sleep
 */
int nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (!real_nanosleep) {
        /* a call ahead of this library's constructor */
        fi_nanosleep_init();
    }

    if (fi.sleep_hook != NULL && req != NULL && req->tv_sec >= fi.sleep_min
            && fi.sleep_hook() != 0) {
        return 0;
    }

    return real_nanosleep(req, rem);
}

#ifdef HAVE_POSIX_ACLS
typedef acl_t (*acl_get_file_fn)(const char *, acl_type_t);
static acl_get_file_fn real_acl_get_file;

/*!
 * @brief acl_get_file() interposer: counts watched calls
 */
acl_t acl_get_file(const char *path, acl_type_t type)
{
    if (!real_acl_get_file) {
        real_acl_get_file = (acl_get_file_fn)dlsym(RTLD_NEXT, "acl_get_file");
    }

    if (fi.acl_get_file_watch) {
        fi.acl_get_file_calls++;
    }

    return real_acl_get_file(path, type);
}
#endif /* HAVE_POSIX_ACLS */

typedef int (*chmod_fn)(const char *, mode_t);
static chmod_fn real_chmod;

/*!
 * @brief Inject a chmod failure for the selected path
 *
 * Only calls whose path matches fi.chmod_path consult the fault injector.
 * When the fault fires, set the configured errno. Otherwise call chmod
 * through the real libc symbol.
 *
 * @param[in] path  path to change and compare against the configured path
 * @param[in] mode  requested mode
 * @returns 0 on success, or -1 with errno set on an injected or libc failure
 */
int chmod(const char *path, mode_t mode)
{
    if (!real_chmod) {
        real_chmod = (chmod_fn)dlsym(RTLD_NEXT, "chmod");
    }

    if (fi.chmod_path != NULL && strcmp(path, fi.chmod_path) == 0
            && fi_call_fire(&fi.chmod)) {
        return -1;
    }

    return real_chmod(path, mode);
}

typedef int (*renameat_fn)(int, const char *, int, const char *);
static renameat_fn real_renameat;

/*!
 * @brief renameat() interposer: counts and fails armed calls
 */
int renameat(int olddirfd, const char *oldpath, int newdirfd,
             const char *newpath)
{
    if (!real_renameat) {
        real_renameat = (renameat_fn)dlsym(RTLD_NEXT, "renameat");
    }

    if ((fi.renameat_to == NULL || strcmp(newpath, fi.renameat_to) == 0)
            && fi_call_fire(&fi.renameat)) {
        return -1;
    }

    return real_renameat(olddirfd, oldpath, newdirfd, newpath);
}

typedef int (*rename_fn)(const char *, const char *);
static rename_fn real_rename;

/*!
 * @brief rename() interposer that runs fi.rename_hook.fn after its rename
 */
int rename(const char *oldpath, const char *newpath)
{
    int ret;

    if (!real_rename) {
        real_rename = (rename_fn)dlsym(RTLD_NEXT, "rename");
    }

    ret = real_rename(oldpath, newpath);

    if (ret == 0 && fi.rename_hook.fn != NULL && fi.rename_hook.to != NULL
            && newpath != NULL && strcmp(newpath, fi.rename_hook.to) == 0) {
        const int saved_errno = errno;
        void (*fn)(void) = fi.rename_hook.fn;
        fi.rename_hook.fn = NULL;
        fn();
        errno = saved_errno;
    }

    return ret;
}

typedef int (*fchown_fn)(int, uid_t, gid_t);
typedef int (*lchown_fn)(const char *, uid_t, gid_t);
static fchown_fn real_fchown;
static lchown_fn real_lchown;

/*! @brief Run fi.chown_hook once, ahead of a chown */
static void chown_hooked(void)
{
    void (*fn)(void) = fi.chown_hook;

    if (fn != NULL) {
        const int saved_errno = errno;
        fi.chown_hook = NULL;
        fn();
        errno = saved_errno;
    }
}

/*!
 * @brief fchown() interposer that runs fi.chown_hook first, then fails an
 *        armed call on the file of inode fi.fchown_ino
 */
int fchown(int fd, uid_t owner, gid_t group)
{
    struct stat st;

    if (!real_fchown) {
        real_fchown = (fchown_fn)dlsym(RTLD_NEXT, "fchown");
    }

    chown_hooked();

    /* the descriptor's number is the caller's own; its file names it */
    if (fi.fchown.armed && fstat(fd, &st) == 0 && st.st_ino == fi.fchown_ino
            && fi_call_fire(&fi.fchown)) {
        return -1;
    }

    return real_fchown(fd, owner, group);
}

/*!
 * @brief lchown() interposer that runs fi.chown_hook first
 */
int lchown(const char *path, uid_t owner, gid_t group)
{
    if (!real_lchown) {
        real_lchown = (lchown_fn)dlsym(RTLD_NEXT, "lchown");
    }

    chown_hooked();
    return real_lchown(path, owner, group);
}

/* macOS declares the gid as an int, and its preloads interpose nothing */
#ifndef __APPLE__
typedef int (*initgroups_fn)(const char *, gid_t);
static initgroups_fn real_initgroups;

/*!
 * @brief initgroups() interposer: counts and fails armed calls
 */
int initgroups(const char *user, gid_t gid)
{
    if (!real_initgroups) {
        real_initgroups = (initgroups_fn)dlsym(RTLD_NEXT, "initgroups");
    }

    return fi_call_fire(&fi.initgroups) ? -1 : real_initgroups(user, gid);
}
#endif /* __APPLE__ */

struct adouble;
typedef int (*ad_copy_header_fn)(struct adouble *, struct adouble *);
static ad_copy_header_fn real_ad_copy_header;

/*!
 * @brief ad_copy_header() interposer: counts and fails armed calls
 */
int ad_copy_header(struct adouble *add, struct adouble *ads)
{
    if (!real_ad_copy_header) {
        real_ad_copy_header = (ad_copy_header_fn)dlsym(RTLD_NEXT,
                                                       "ad_copy_header");
    }

    if (fi_call_fire(&fi.ad_copy_header)) {
        return -1;
    }

    return real_ad_copy_header(add, ads);
}

typedef int (*unlink_fn)(const char *);
static unlink_fn real_unlink;

/*!
 * @brief unlink() interposer: counts and fails armed calls
 */
int unlink(const char *path)
{
    if (!real_unlink) {
        real_unlink = (unlink_fn)dlsym(RTLD_NEXT, "unlink");
    }

    if (fi_call_fire(&fi.unlink)) {
        return -1;
    }

    return real_unlink(path);
}

typedef int (*stat_fn)(const char *, struct stat *);
static stat_fn real_stat;
static stat_fn real_lstat;

/*! @brief Count a stat() or lstat() of a path that ends in fi.stat_suffix */
static void stat_watched(const char *path)
{
    size_t plen;
    size_t slen;

    if (fi.stat_suffix == NULL) {
        return;
    }

    plen = strlen(path);
    slen = strlen(fi.stat_suffix);

    if (plen >= slen && strcmp(path + plen - slen, fi.stat_suffix) == 0) {
        fi.stat_suffix_calls++;
    }
}

/*!
 * @brief The stat()/lstat() interposers' body for fi.stat_name and fi.stat_dev
 *
 * <sys/stat.h> renames the definitions where libc versions the calls (glibc
 * stat64 under 64-bit offsets, NetBSD __stat50), so the real function is
 * looked up under the definition's own name first, as statvfs()'s is. Where
 * libc inlines a call into another, nothing reaches the definition.
 *
 * @param[in,out] real    the real function, found at the first call
 * @param[in]     self    the interposer's definition
 * @param[in]     name64  the real function's name under 64-bit offsets
 * @param[in]     name    its plain name
 * @param[in]     path    the call's path
 * @param[out]    buf     the call's stat buffer
 * @returns the real call's result, or -1 with errno
 */
static int fi_stat_call(stat_fn *real, void *self, const char *name64,
                        const char *name, const char *path, struct stat *buf)
{
    if (!*real) {
        Dl_info info;

        if (dladdr(self, &info) && info.dli_sname && info.dli_saddr == self) {
            *real = (stat_fn)dlsym(RTLD_NEXT, info.dli_sname);
        }

        if (!*real) {
            *real = (stat_fn)fi_real64(name64, name);
        }

        if (!*real) {
            errno = ENOSYS;
            return -1;
        }
    }

    if (fi.stat_name != NULL && strcmp(path, fi.stat_name) == 0) {
        fi.stat_calls++;

        if (fi.stat_calls > fi.stat_pass) {
            errno = fi.stat_errno;
            return -1;
        }
    }

    int ret = (*real)(path, buf);

    if (ret == 0 && fi.stat_dev.path != NULL
            && strcmp(path, fi.stat_dev.path) == 0) {
        buf->st_dev = fi.stat_dev.dev;
    }

    return ret;
}

/*!
 * @brief stat() interposer, as fi_stat_call() describes, which also counts
 *        the calls on fi.stat_suffix's paths
 */
int stat(const char *path, struct stat *buf)
{
    stat_watched(path);
    return fi_stat_call(&real_stat, (void *)stat, "stat64", "stat", path,
                        buf);
}

/*!
 * @brief lstat() interposer, as fi_stat_call() describes, which also counts
 *        the calls on fi.stat_suffix's paths
 */
int lstat(const char *path, struct stat *buf)
{
    stat_watched(path);
    return fi_stat_call(&real_lstat, (void *)lstat, "lstat64", "lstat",
                        path, buf);
}

typedef struct dirent *(*readdir_fn)(DIR *);
static readdir_fn real_readdir;

/*!
 * @brief Tell whether dp reads the directory a readdir() hook names
 */
static int fi_reads(DIR *dp, const struct fi_readdir_hook *hook)
{
    struct stat st;
    return fstat(dirfd(dp), &st) == 0 && st.st_dev == hook->dev
           && st.st_ino == hook->ino;
}

/*!
 * @brief readdir() interposer: runs readdir_hook.fn once ahead of a read of
 *        its directory, then counts and fails armed calls
 *
 * <dirent.h> renames this definition where libc versions the call (glibc
 * readdir64 under 64-bit offsets, NetBSD __readdir30), so the real function
 * is looked up under this definition's own name first, as statvfs() is.
 */
struct dirent *readdir(DIR *dp)
{
    if (!real_readdir) {
        Dl_info self;

        if (dladdr((void *)readdir, &self) && self.dli_sname
                && self.dli_saddr == (void *)readdir) {
            real_readdir = (readdir_fn)dlsym(RTLD_NEXT, self.dli_sname);
        }

        if (!real_readdir) {
            real_readdir = (readdir_fn)fi_real64("readdir64", "readdir");
        }
    }

    if (fi.readdir_hook.fn != NULL) {
        /* the reader takes a NULL with errno 0 for the directory's end */
        const int saved_errno = errno;

        if (fi_reads(dp, &fi.readdir_hook)) {
            void (*fn)(void) = fi.readdir_hook.fn;
            fi.readdir_hook.fn = NULL;
            fn();
        }

        errno = saved_errno;
    }

    if (fi_call_fire(&fi.readdir)) {
        return NULL;
    }

    return real_readdir(dp);
}

typedef char *(*getcwd_fn)(char *, size_t);
static getcwd_fn real_getcwd;

/*!
 * @brief getcwd() interposer: counts and fails armed calls
 */
char *getcwd(char *buf, size_t size)
{
    if (!real_getcwd) {
        real_getcwd = (getcwd_fn)dlsym(RTLD_NEXT, "getcwd");
    }

    if (fi_call_fire(&fi.getcwd)) {
        return NULL;
    }

    return real_getcwd(buf, size);
}

#ifdef __linux__
typedef ssize_t (*getxattr_fn)(const char *, const char *, void *, size_t);
typedef ssize_t (*fgetxattr_fn)(int, const char *, void *, size_t);
typedef ssize_t (*listxattr_fn)(const char *, char *, size_t);

static getxattr_fn  real_getxattr;
static getxattr_fn  real_lgetxattr;
static fgetxattr_fn real_fgetxattr;
static listxattr_fn real_listxattr;
static listxattr_fn real_llistxattr;

/*!
 * @brief Count one xattr read libatalk issued, while a test watches
 */
static void xattr_watched(int *counter)
{
    if (fi.xattr_watch) {
        (*counter)++;
    }
}

/*!
 * @brief getxattr(2), counted
 */
ssize_t getxattr(const char *path, const char *name, void *value, size_t size)
{
    if (!real_getxattr) {
        real_getxattr = (getxattr_fn)dlsym(RTLD_NEXT, "getxattr");
    }

    xattr_watched(&fi.getxattr_calls);
    return real_getxattr(path, name, value, size);
}

/*!
 * @brief lgetxattr(2), counted with getxattr
 */
ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size)
{
    if (!real_lgetxattr) {
        real_lgetxattr = (getxattr_fn)dlsym(RTLD_NEXT, "lgetxattr");
    }

    xattr_watched(&fi.getxattr_calls);
    return real_lgetxattr(path, name, value, size);
}

/*!
 * @brief fgetxattr(2), counted with getxattr
 */
ssize_t fgetxattr(int fd, const char *name, void *value, size_t size)
{
    if (!real_fgetxattr) {
        real_fgetxattr = (fgetxattr_fn)dlsym(RTLD_NEXT, "fgetxattr");
    }

    xattr_watched(&fi.getxattr_calls);
    return real_fgetxattr(fd, name, value, size);
}

/*!
 * @brief listxattr(2), counted
 */
ssize_t listxattr(const char *path, char *list, size_t size)
{
    if (!real_listxattr) {
        real_listxattr = (listxattr_fn)dlsym(RTLD_NEXT, "listxattr");
    }

    xattr_watched(&fi.listxattr_calls);
    return real_listxattr(path, list, size);
}

/*!
 * @brief llistxattr(2), counted with listxattr
 */
ssize_t llistxattr(const char *path, char *list, size_t size)
{
    if (!real_llistxattr) {
        real_llistxattr = (listxattr_fn)dlsym(RTLD_NEXT, "llistxattr");
    }

    xattr_watched(&fi.listxattr_calls);
    return real_llistxattr(path, list, size);
}

typedef int (*fsetxattr_fn)(int, const char *, const void *, size_t, int);
static fsetxattr_fn real_fsetxattr;

/*!
 * @brief fsetxattr(2) interposer: counts and fails armed calls
 */
int fsetxattr(int fd, const char *name, const void *value, size_t size,
              int flags)
{
    if (!real_fsetxattr) {
        real_fsetxattr = (fsetxattr_fn)dlsym(RTLD_NEXT, "fsetxattr");
    }

    if (fi_call_fire(&fi.fsetxattr)) {
        return -1;
    }

    return real_fsetxattr(fd, name, value, size, flags);
}
#endif /* __linux__ */

/* sqlite3 and MYSQL stay incomplete: the shim builds without either
 * library's headers, and an interposer that a binary never calls is inert */
struct sqlite3;
struct st_mysql;

typedef int (*sqlite3_exec_fn)(struct sqlite3 *, const char *,
                               int (*)(void *, int, char **, char **), void *,
                               char **);
typedef int (*mysql_query_fn)(struct st_mysql *, const char *);
static sqlite3_exec_fn real_sqlite3_exec;
static mysql_query_fn real_mysql_query;

/*! @brief Run a statement on a sqlite connection through the real call */
static int fi_sqlite_exec(void *con, const char *sql)
{
    return real_sqlite3_exec(con, sql, NULL, NULL, NULL);
}

/*! @brief Run a statement on a MySQL connection through the real call */
static int fi_mysql_exec(void *con, const char *sql)
{
    return real_mysql_query(con, sql);
}

/*!
 * @brief Run fi.sql.hook once ahead of a statement starting with fi.sql.prefix
 *
 * @returns 1 when the hook ran, else 0
 */
static int fi_sql_statement(void *con, const char *sql,
                            int (*exec)(void *, const char *))
{
    void (*fn)(void *) = fi.sql.hook;

    if (fn != NULL && sql != NULL && fi.sql.prefix != NULL
            && strncmp(sql, fi.sql.prefix, strlen(fi.sql.prefix)) == 0) {
        fi.sql.hook = NULL;
        fi.sql.exec = exec;
        fn(con);
        return 1;
    }

    return 0;
}

/*!
 * @brief sqlite3_exec() interposer that runs fi_sql_statement() first
 */
int sqlite3_exec(struct sqlite3 *con, const char *sql,
                 int (*callback)(void *, int, char **, char **), void *arg,
                 char **errmsg)
{
    if (!real_sqlite3_exec) {
        real_sqlite3_exec = (sqlite3_exec_fn)dlsym(RTLD_NEXT, "sqlite3_exec");
    }

    fi_sql_statement(con, sql, fi_sqlite_exec);
    return real_sqlite3_exec(con, sql, callback, arg, errmsg);
}

/*!
 * @brief mysql_query() interposer that runs fi_sql_statement() first
 */
int mysql_query(struct st_mysql *con, const char *sql)
{
    if (!real_mysql_query) {
        real_mysql_query = (mysql_query_fn)dlsym(RTLD_NEXT, "mysql_query");
    }

    if (fi_sql_statement(con, sql, fi_mysql_exec) && fi.sql.fail) {
        fi.sql.fail = 0;
        return 1;
    }

    return real_mysql_query(con, sql);
}

struct sqlite3_stmt;
struct st_mysql_stmt;

typedef int (*sqlite3_step_fn)(struct sqlite3_stmt *);
typedef const char *(*sqlite3_sql_fn)(struct sqlite3_stmt *);
typedef struct sqlite3 *(*sqlite3_db_handle_fn)(struct sqlite3_stmt *);
static sqlite3_step_fn real_sqlite3_step;
static sqlite3_sql_fn real_sqlite3_sql;
static sqlite3_db_handle_fn real_sqlite3_db_handle;

/*!
 * @brief sqlite3_step() interposer that runs fi_sql_statement() first
 */
int sqlite3_step(struct sqlite3_stmt *stmt)
{
    if (!real_sqlite3_step) {
        real_sqlite3_step = (sqlite3_step_fn)dlsym(RTLD_NEXT, "sqlite3_step");
        real_sqlite3_sql = (sqlite3_sql_fn)dlsym(RTLD_NEXT, "sqlite3_sql");
        real_sqlite3_db_handle =
            (sqlite3_db_handle_fn)dlsym(RTLD_NEXT, "sqlite3_db_handle");
    }

    if (!real_sqlite3_exec) {
        real_sqlite3_exec = (sqlite3_exec_fn)dlsym(RTLD_NEXT, "sqlite3_exec");
    }

    if (fi.sql.hook != NULL && real_sqlite3_sql != NULL
            && real_sqlite3_db_handle != NULL) {
        fi_sql_statement(real_sqlite3_db_handle(stmt), real_sqlite3_sql(stmt),
                         fi_sqlite_exec);
    }

    return real_sqlite3_step(stmt);
}

typedef struct st_mysql_stmt *(*mysql_stmt_init_fn)(struct st_mysql *);
typedef int (*mysql_stmt_prepare_fn)(struct st_mysql_stmt *, const char *,
                                     unsigned long);
typedef int (*mysql_stmt_execute_fn)(struct st_mysql_stmt *);
static mysql_stmt_init_fn real_mysql_stmt_init;
static mysql_stmt_prepare_fn real_mysql_stmt_prepare;
static mysql_stmt_execute_fn real_mysql_stmt_execute;

/*! A MySQL statement's connection and the start of its text, which the
 *  client library hands back through no call */
struct fi_mysql_stmt {
    struct st_mysql_stmt *stmt;
    struct st_mysql *con;
    char sql[128];
};

#define FI_MYSQL_STMTS 128
static struct fi_mysql_stmt fi_mysql_stmts[FI_MYSQL_STMTS];

/*!
 * @brief The shim's record of a MySQL statement
 *
 * @param[in] stmt  the statement
 * @param[in] make  hand back a free record when the statement has none
 * @returns the record, or NULL
 */
static struct fi_mysql_stmt *fi_mysql_stmt_record(
    const struct st_mysql_stmt *stmt, int make)
{
    struct fi_mysql_stmt *spare = NULL;

    for (size_t i = 0; i < FI_MYSQL_STMTS; i++) {
        if (fi_mysql_stmts[i].stmt == stmt) {
            return &fi_mysql_stmts[i];
        }

        if (spare == NULL && fi_mysql_stmts[i].stmt == NULL) {
            spare = &fi_mysql_stmts[i];
        }
    }

    return make ? spare : NULL;
}

/*!
 * @brief mysql_stmt_init() interposer that records the statement's connection
 */
struct st_mysql_stmt *mysql_stmt_init(struct st_mysql *con)
{
    struct st_mysql_stmt *stmt;
    struct fi_mysql_stmt *rec;

    if (!real_mysql_stmt_init) {
        real_mysql_stmt_init =
            (mysql_stmt_init_fn)dlsym(RTLD_NEXT, "mysql_stmt_init");
    }

    stmt = real_mysql_stmt_init(con);

    if (stmt != NULL && (rec = fi_mysql_stmt_record(stmt, 1)) != NULL) {
        rec->stmt = stmt;
        rec->con = con;
        rec->sql[0] = '\0';
    }

    return stmt;
}

/*!
 * @brief mysql_stmt_prepare() interposer that records the statement's start
 */
int mysql_stmt_prepare(struct st_mysql_stmt *stmt, const char *sql,
                       unsigned long length)
{
    struct fi_mysql_stmt *rec;

    if (!real_mysql_stmt_prepare) {
        real_mysql_stmt_prepare =
            (mysql_stmt_prepare_fn)dlsym(RTLD_NEXT, "mysql_stmt_prepare");
    }

    if (sql != NULL && (rec = fi_mysql_stmt_record(stmt, 0)) != NULL) {
        size_t n = length < sizeof(rec->sql) ? length : sizeof(rec->sql) - 1;
        memcpy(rec->sql, sql, n);
        rec->sql[n] = '\0';
    }

    return real_mysql_stmt_prepare(stmt, sql, length);
}

/*!
 * @brief mysql_stmt_execute() interposer that runs fi_sql_statement() first
 */
int mysql_stmt_execute(struct st_mysql_stmt *stmt)
{
    const struct fi_mysql_stmt *rec;

    if (!real_mysql_stmt_execute) {
        real_mysql_stmt_execute =
            (mysql_stmt_execute_fn)dlsym(RTLD_NEXT, "mysql_stmt_execute");
    }

    if (!real_mysql_query) {
        real_mysql_query = (mysql_query_fn)dlsym(RTLD_NEXT, "mysql_query");
    }

    if (fi.sql.hook != NULL && (rec = fi_mysql_stmt_record(stmt, 0)) != NULL) {
        fi_sql_statement(rec->con, rec->sql, fi_mysql_exec);
    }

    return real_mysql_stmt_execute(stmt);
}

/* the client library's my_bool or bool result, a byte either way */
typedef char (*mysql_stmt_close_fn)(struct st_mysql_stmt *);
static mysql_stmt_close_fn real_mysql_stmt_close;

/*!
 * @brief mysql_stmt_close() interposer, which frees the statement's record
 */
char mysql_stmt_close(struct st_mysql_stmt *stmt)
{
    struct fi_mysql_stmt *rec;

    if (!real_mysql_stmt_close) {
        real_mysql_stmt_close =
            (mysql_stmt_close_fn)dlsym(RTLD_NEXT, "mysql_stmt_close");
    }

    if (stmt != NULL && (rec = fi_mysql_stmt_record(stmt, 0)) != NULL) {
        rec->stmt = NULL;
    }

    return real_mysql_stmt_close(stmt);
}

#endif /* FAULTINJECT_PRELOAD */
