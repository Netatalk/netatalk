/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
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
 * @brief Netatalk utility functions: unix
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <poll.h>
#include <pwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __FreeBSD__
#include <sys/param.h>
#include <sys/mount.h>
#endif

#include <atalk/acl.h>
#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/bstrlib_compat.h>
#include <atalk/compat.h>
#include <atalk/ea.h>
#include <atalk/logger.h>
#include <atalk/uam.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>

/*!
 * @brief Close every descriptor from fd up to the process's limit
 *
 * @param[in] fd  lowest descriptor to close
 */
void closeall(int fd)
{
#ifdef HAVE_CLOSEFROM
    closefrom(fd);
#else
#ifdef SYS_close_range

    /* musl and glibc before 2.34 have no closefrom(); Linux 5.9 has this */
    if (syscall(SYS_close_range, (unsigned int)fd, ~0U, 0) == 0) {
        return;
    }

#endif
    long fdlimit = sysconf(_SC_OPEN_MAX);
    struct rlimit rl;

    /* no limit sysconf can name: the soft limit, or the largest a master sets */
    if (fdlimit < 0) {
        fdlimit = getrlimit(RLIMIT_NOFILE, &rl) == 0
                  && rl.rlim_cur != RLIM_INFINITY ? (long)rl.rlim_cur : RLIM_MAX;
    }

    while (fd < fdlimit) {
        close(fd++);
    }

#endif
}

/*!
 * @brief Fork, exit parent, setsid(), chdir("/"), close all fds
 *
 * @returns -1 on failure, but you can't do much except exit in that case
 * since we may already have forked
 */
int daemonize(void)
{
    switch (fork()) {
    case 0:
        break;

    case -1:
        return -1;

    default:
        _exit(0);
    }

    if (setsid() < 0) {
        return -1;
    }

    switch (fork()) {
    case 0:
        break;

    case -1:
        return -1;

    default:
        _exit(0);
    }

    if (chdir("/") < 0) {
        LOG(log_error, logtype_default, "Can't chdir(/): %s", strerror(errno));
        return -1;
    }

    /* the logger's descriptors go with the rest; a process that logged
     * before daemonizing gets them back once 0-2 are /dev/null */
    log_close_all();
    closeall(0);
    open("/dev/null", O_RDWR);

    if (dup(0) < 0) {
        LOG(log_error, logtype_default, "Can't dup /dev/null first time: %s",
            strerror(errno));
        return -1;
    }

    if (dup(0) < 0) {
        LOG(log_error, logtype_default, "Can't dup /dev/null second time: %s",
            strerror(errno));
        return -1;
    }

    log_reopen();
    return 0;
}

#define FD_POLL_CHUNK 1024

/*!
 * @brief Count open descriptors in [base, base + n) with one fcntl(2) each
 *
 * @param[in] base  first descriptor
 * @param[in] n     descriptors to probe
 *
 * @returns number of open descriptors in the range
 */
static int count_fds_probed(int base, int n)
{
    int open_fds = 0;

    for (int fd = base; fd < base + n; fd++) {
        if (fcntl(fd, F_GETFD) != -1) {
            open_fds++;
        }
    }

    return open_fds;
}

/*!
 * @brief Count open descriptors below @p max, FD_POLL_CHUNK per poll(2)
 *
 * poll() marks a closed descriptor POLLNVAL without using a descriptor of
 * its own.  macOS poll() rejects device descriptors and DragonFly's
 * kqueue-based poll() miscounts them, so both probe instead.
 *
 * @param[in] max  number of descriptors to scan from 0
 *
 * @returns number of open descriptors below @p max
 */
static int count_fds_polled(int max)
{
#if defined(__APPLE__) || defined(__DragonFly__)
    return count_fds_probed(0, max);
#else
    struct pollfd pfd[FD_POLL_CHUNK];
    int open_fds = 0;

    for (int base = 0; base < max; base += FD_POLL_CHUNK) {
        int n = (max - base < FD_POLL_CHUNK) ? max - base : FD_POLL_CHUNK;

        for (int i = 0; i < n; i++) {
            pfd[i].fd = base + i;
            pfd[i].events = 0;
            pfd[i].revents = 0;
        }

        if (poll(pfd, (nfds_t)n, 0) < 0) {
            open_fds += count_fds_probed(base, n);
            continue;
        }

        for (int i = 0; i < n; i++) {
            if (!(pfd[i].revents & POLLNVAL)) {
                open_fds++;
            }
        }
    }

    return open_fds;
#endif
}

/*!
 * @brief Count the descriptors this process has open
 *
 * Lists /proc/self/fd where procfs enumerates every descriptor; otherwise,
 * or when no descriptor is free for the listing, scans the descriptors
 * below the limit with poll(2).  Meant for logging on rare events.
 *
 * @param[out] limit  set to getdtablesize() unless NULL
 *
 * @returns number of open descriptors
 */
int count_open_fds(int *limit)
{
    int max = getdtablesize();

    if (limit != NULL) {
        *limit = max;
    }

#if defined(__linux__) || defined(__sun)
    DIR *dp = opendir("/proc/self/fd");

    if (dp != NULL) {
        const struct dirent *de;
        int open_fds = 0;

        while ((de = readdir(dp)) != NULL) {
            if (de->d_name[0] != '.') {
                open_fds++;
            }
        }

        closedir(dp);
        /* the listing includes the descriptor opendir() holds */
        return open_fds - 1;
    }

#endif
    return count_fds_polled(max);
}

/*!
 * @brief Append fd to the list fds of n entries with room for cap
 *
 * @returns false when the list could not grow
 */
static bool fds_add(int **fds, size_t *n, size_t *cap, int fd)
{
    if (*n == *cap) {
        const size_t room = *cap != 0 ? *cap * 2 : 64;
        int *grown = realloc(*fds, room * sizeof(**fds));

        if (grown == NULL) {
            return false;
        }

        *fds = grown;
        *cap = room;
    }

    (*fds)[(*n)++] = fd;
    return true;
}

/*!
 * @brief Order two descriptors for qsort() and bsearch()
 *
 * @returns -1, 0 or 1 as *a is below, equal to or above *b
 */
static int fd_cmp(const void *a, const void *b)
{
    const int x = *(const int *)a;
    const int y = *(const int *)b;
    return (x > y) - (x < y);
}

/*!
 * @brief List the descriptors the process has open, ascending
 *
 * Reads /proc/self/fd where procfs lists every descriptor; otherwise scans
 * the descriptors below the limit as count_fds_polled() does.
 *
 * @param[out] len  number of descriptors listed
 *
 * @returns a malloc()ed list, or NULL with errno set
 */
static int *open_fds(size_t *len)
{
    const int max = getdtablesize();
    int *fds = NULL;
    size_t cap = 0;
    size_t n = 0;
    bool listed = false;
#if defined(__linux__) || defined(__sun)
    DIR *dp = opendir("/proc/self/fd");

    if (dp != NULL) {
        const int self = dirfd(dp);
        const struct dirent *de;
        listed = true;

        while (listed && (de = readdir(dp)) != NULL) {
            const int fd = atoi(de->d_name);
            listed = de->d_name[0] == '.' || fd == self
                     || fds_add(&fds, &n, &cap, fd);
        }

        closedir(dp);

        if (!listed) {
            free(fds);
            return NULL;
        }

        if (n > 1) {
            qsort(fds, n, sizeof(*fds), fd_cmp);
        }
    }

#endif

    for (int base = 0; !listed && base < max; base += FD_POLL_CHUNK) {
        struct pollfd pfd[FD_POLL_CHUNK];
        const int count = max - base < FD_POLL_CHUNK ? max - base : FD_POLL_CHUNK;
        bool polled = false;

        for (int i = 0; i < count; i++) {
            pfd[i].fd = base + i;
            pfd[i].events = 0;
            pfd[i].revents = 0;
        }

#if !defined(__APPLE__) && !defined(__DragonFly__)
        polled = poll(pfd, (nfds_t)count, 0) >= 0;
#endif

        for (int i = 0; i < count; i++) {
            if ((polled ? !(pfd[i].revents & POLLNVAL)
                    : fcntl(base + i, F_GETFD) != -1)
                    && !fds_add(&fds, &n, &cap, base + i)) {
                free(fds);
                return NULL;
            }
        }
    }

    *len = n;
    /* a process with no descriptor gets an empty list, not NULL */
    return fds != NULL ? fds : calloc(1, sizeof(*fds));
}

/* the descriptors open at fd_snapshot(), ascending */
static int *fd_kept;
static size_t fd_kept_len;

/*!
 * @brief Record the open descriptors, which fd_neuter_new() leaves alone
 *
 * @returns 0, or -1 with errno set
 */
int fd_snapshot(void)
{
    size_t len = 0;
    int *fds = open_fds(&len);

    if (fds == NULL) {
        return -1;
    }

    free(fd_kept);
    fd_kept = fds;
    fd_kept_len = len;
    return 0;
}

/*!
 * @brief Put /dev/null on each descriptor opened since fd_snapshot(), but one
 *
 * Code that holds such a descriptor reaches nothing through it, and its
 * number stays taken, so no later open lands where that code still writes.
 *
 * @param[in] keep  a descriptor to leave as it is, or -1
 * @returns 0, or -1 with errno set, EINVAL when no snapshot was taken
 */
int fd_neuter_new(int keep)
{
    size_t len = 0;
    int *fds;
    int null;
    int ret = 0;

    if (fd_kept == NULL) {
        errno = EINVAL;
        return -1;
    }

    if ((fds = open_fds(&len)) == NULL) {
        return -1;
    }

    if ((null = open("/dev/null", O_RDWR | O_CLOEXEC)) < 0) {
        free(fds);
        return -1;
    }

    for (size_t i = 0; i < len && ret == 0; i++) {
        if (fds[i] != null && fds[i] != keep
                && bsearch(&fds[i], fd_kept, fd_kept_len, sizeof(*fd_kept),
                           fd_cmp) == NULL
                && dup2(null, fds[i]) < 0) {
            ret = -1;
        }
    }

    close(null);
    free(fds);
    free(fd_kept);
    fd_kept = NULL;
    fd_kept_len = 0;
    return ret;
}

/*!
 * @brief Log a failed PAM step with the errno it left and the fds in use
 *
 * The descriptor count tells a module that cannot open its files from a
 * wrong password.  Takes pam_strerror() text, never a handle, which a
 * failed pam_start() leaves undefined.  Both afpd and papd load the PAM
 * UAMs.
 *
 * @param[in] level    log level of the line
 * @param[in] uam      UAM name that leads the log line
 * @param[in] user     user being authenticated
 * @param[in] step     PAM function that failed
 * @param[in] errtext  pam_strerror() text for @p code
 * @param[in] code     PAM return code
 * @param[in] err      errno as the failed step left it
 */
void uam_log_pam_failure(enum loglevels level, const char *uam,
                         const char *user, const char *step,
                         const char *errtext, int code, int err)
{
    int fdlimit;
    int fds;

    /* LOG()'s own level test, so a filtered line costs no count */
    if (level > type_configs[logtype_uams].level) {
        return;
    }

    fds = count_open_fds(&fdlimit);
    LOG(level, logtype_uams,
        "%s: PAM_Error: %s for %s: %s (PAM %d, errno %d: %s), fds %d open of %d",
        uam, step, user ? user : "?", errtext, code, err, strerror(err), fds,
        fdlimit);
}

static const int usage_warn_pct[] = { 50, 75, 90 };
#define USAGE_LEVELS ((int)(sizeof(usage_warn_pct) / sizeof(usage_warn_pct[0])))

/*!
 * @brief Count an event, reporting its 1st, 2nd, 4th, 8th... occurrence
 *
 * @param[in,out] count  occurrences so far
 *
 * @returns true when this occurrence should be logged
 */
bool log_backoff(unsigned int *count)
{
    unsigned int n = ++*count;
    return (n & (n - 1)) == 0;
}

/*!
 * @brief Write len bytes in full at the descriptor's file position, going on
 *        after EINTR and after a write that stops short
 *
 * @param[in] fd   descriptor to write to
 * @param[in] buf  bytes to write
 * @param[in] len  their count
 *
 * @returns 0, or -1 with errno set, EIO for a write that makes no progress
 */
int write_full(int fd, const void *buf, size_t len)
{
    size_t done = 0;

    while (done < len) {
        ssize_t cc = write(fd, (const char *)buf + done, len - done);

        if (cc < 0) {
            if (errno == EINTR) {
                continue;
            }

            return -1;
        }

        if (cc == 0) {
            errno = EIO;
            return -1;
        }

        done += (size_t)cc;
    }

    return 0;
}

/*!
 * @brief Track usage against the 50, 75 and 90 percent warning thresholds
 *
 * Raises @p level past each threshold @p used has reached, and lowers it
 * once @p used is ten points below the highest one reached, so a threshold
 * is reported once per climb rather than on every crossing.
 *
 * @param[in,out] level  thresholds reached so far, 0 to 3
 * @param[in]     used   current usage
 * @param[in]     limit  capacity the thresholds are percentages of
 *
 * @returns true when @p level rose
 */
bool usage_level_update(int *level, int64_t used, int64_t limit)
{
    bool rose = false;

    if (limit <= 0) {
        return false;
    }

    while (*level < USAGE_LEVELS
            && used * 100 >= usage_warn_pct[*level] * limit) {
        (*level)++;
        rose = true;
    }

    if (!rose && *level > 0
            && used * 100 < (usage_warn_pct[*level - 1] - 10) * limit) {
        (*level)--;
    }

    return rose;
}

/*!
 * @brief Threshold, in percent, that @p level has reached
 *
 * @param[in] level  a level raised by usage_level_update(), 1 to 3
 *
 * @returns the threshold in percent
 */
int usage_level_pct(int level)
{
    return usage_warn_pct[level - 1];
}

/* the supplementary groups become_owner() replaces, which unbecome_owner()
 * gives back */
static gid_t *owner_saved_groups;
static int owner_saved_ngroups;

/*!
 * @brief Act as an account for one step, with its groups, egid and euid
 *
 * For a process whose euid is 0. unbecome_owner() takes euid 0, the egid and
 * the process's supplementary groups back.
 *
 * @param[in]  uid   the account
 * @param[out] egid  the gid to hand unbecome_owner()
 * @returns 0, or -1 with errno set and the ids as they were
 */
int become_owner(uid_t uid, gid_t *egid)
{
    const struct passwd *owner;
    gid_t *groups;
    int ngroups;
    *egid = getegid();
    errno = 0;

    /* getpwuid() leaves errno 0 for a uid it does not know */
    if ((owner = getpwuid(uid)) == NULL) {
        if (errno == 0) {
            errno = ENOENT;
        }

        return -1;
    }

    if ((ngroups = getgroups(0, NULL)) < 0) {
        return -1;
    }

    if ((groups = realloc(owner_saved_groups,
                          (size_t)(ngroups + 1) * sizeof(gid_t))) == NULL) {
        return -1;
    }

    owner_saved_groups = groups;

    if ((owner_saved_ngroups = getgroups(ngroups, groups)) < 0) {
        return -1;
    }

    if (initgroups(owner->pw_name, owner->pw_gid) != 0
            || setegid(owner->pw_gid) != 0 || seteuid(uid) != 0) {
        int saved_errno = errno;

        if (setegid(*egid) != 0
                || setgroups(owner_saved_ngroups, owner_saved_groups) != 0) {
            AFP_PANIC("become_owner: can't restore the ids");
        }

        errno = saved_errno;
        return -1;
    }

    return 0;
}

/*!
 * @brief Take euid 0, the egid and the supplementary groups back after
 *        become_owner()
 *
 * @param[in] egid  the gid become_owner() gave
 */
void unbecome_owner(gid_t egid)
{
    if (seteuid(0) != 0 || setegid(egid) != 0
            || setgroups(owner_saved_ngroups, owner_saved_groups) != 0) {
        AFP_PANIC("unbecome_owner: can't return to root");
    }
}

/*!
 * @brief Drop trailing slashes, which make lstat and an O_NOFOLLOW open follow
 * a final symbolic link
 *
 * A lone "/" stays.
 *
 * @param[in,out] path  path to trim
 */
void strip_trailing_slashes(char *path)
{
    size_t len = strlen(path);

    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
}

/*!
 * @brief Quote a string as one word of a POSIX shell command
 *
 * The word is the string between single quotes, with each single quote in it
 * written as '\''.
 *
 * @param[in] s  string to quote
 * @returns the word, which the caller frees, or NULL when out of memory
 */
char *shell_quote(const char *s)
{
    size_t len = 3;
    char *word;
    char *d;

    for (const char *p = s; *p; p++) {
        len += *p == '\'' ? 4 : 1;
    }

    if ((word = malloc(len)) == NULL) {
        return NULL;
    }

    d = word;
    *d++ = '\'';

    for (; *s; s++) {
        if (*s == '\'') {
            memcpy(d, "'\\''", 4);
            d += 4;
        } else {
            *d++ = *s;
        }
    }

    *d++ = '\'';
    *d = '\0';
    return word;
}

/*!
 * @brief get cwd in static buffer
 *
 * @returns pointer to path or pointer to error messages on error
 */
const char *getcwdpath(void)
{
    static char cwd[MAXPATHLEN + 1];
    char *p;

    if ((p = getcwd(cwd, MAXPATHLEN)) != NULL) {
        return p;
    } else {
        return strerror(errno);
    }
}

/*!
 * @brief Return the absolute path of a name
 *
 * A relative name joins the current directory in a static buffer, which the
 * next call overwrites. A failed getcwd leaves the name relative.
 *
 * @param[in] name  file name
 * @returns name itself when it is absolute, or the static buffer
 */
const char *fullpathname(const char *name)
{
    static char wd[MAXPATHLEN + 1];

    if (name[0] == '/') {
        return name;
    }

    if (getcwd(wd, MAXPATHLEN)) {
        strlcat(wd, "/", MAXPATHLEN);
        strlcat(wd, name, MAXPATHLEN);
    } else {
        strlcpy(wd, name, MAXPATHLEN);
    }

    return wd;
}

/*!
 * @brief Takes a buffer with a path, strips slashs, returns basename
 *
 * @param p (rw) path
 *
 * path may be
 * @code
 *   "[/][dir/[...]]file"
 * @endcode
 * or
 * @code
 *   "[/][dir/[...]]dir/[/]"
 * @endcode
 * Result is "file" or "dir"
 *
 * @returns pointer to basename in path buffer, buffer is possibly modified
 */
char *stripped_slashes_basename(char *p)
{
    int i = strlen(p) - 1;

    while (i > 0 && p[i] == '/') {
        p[i--] = 0;
    }

    return strrchr(p, '/') ? strrchr(p, '/') + 1 : p;
}

/*!
 * @brief Return a private temporary directory for the process, netatalk-PID
 * under TMPDIR or /tmp
 *
 * The call creates the directory with mode 0700. It sets the mode of an
 * existing one back to 0700, and that one has to be a directory that the
 * real uid owns. Any failure returns the system directory instead. The
 * result lives in a static buffer, which the next call overwrites.
 *
 * @returns the directory path
 */
const char *tmpdir(void)
{
    static char netatalk_tmpdir[MAXPATHLEN + 1];
    char *systmp;
    struct stat st;
    mode_t oldmask;
    int tmpfd, dirfd;
    char dirname[64];

    if ((systmp = getenv("TMPDIR")))
        ;
    else {
        systmp = "/tmp";
    }

    if ((tmpfd = open(systmp, O_RDONLY | O_DIRECTORY)) == -1) {
        LOG(log_error, logtype_default, "tmpdir: cannot open %s: %s",
            systmp, strerror(errno));
        return systmp;
    }

    snprintf(dirname, sizeof(dirname), "netatalk-%u", getpid());
    snprintf(netatalk_tmpdir, MAXPATHLEN, "%s/%s", systmp, dirname);
    oldmask = umask(0077); //NOSONAR: Restrict temporary directory access to its owner; restore umask below.

    if (mkdirat(tmpfd, dirname, 0700) != 0) {
        if (errno != EEXIST) {
            LOG(log_error, logtype_default, "tmpdir: failed to create %s: %s",
                netatalk_tmpdir, strerror(errno));
            umask(oldmask);
            close(tmpfd);
            return systmp;
        }
    } else {
        LOG(log_debug, logtype_default, "tmpdir: created directory %s",
            netatalk_tmpdir);
        umask(oldmask);
        close(tmpfd);
        return netatalk_tmpdir;
    }

    if (fstatat(tmpfd, dirname, &st, 0) != 0) {
        LOG(log_error, logtype_default, "tmpdir: error accessing %s: %s",
            netatalk_tmpdir, strerror(errno));
        umask(oldmask);
        close(tmpfd);
        return systmp;
    }

    umask(oldmask);

    if ((dirfd = openat(tmpfd, dirname, O_RDONLY | O_DIRECTORY)) == -1) {
        LOG(log_error, logtype_default, "tmpdir: cannot open %s: %s",
            netatalk_tmpdir, strerror(errno));
        close(tmpfd);
        return systmp;
    }

    if (fstat(dirfd, &st) != 0) {
        LOG(log_error, logtype_default, "tmpdir: fstat failed on %s: %s",
            netatalk_tmpdir, strerror(errno));
        close(dirfd);
        close(tmpfd);
        return systmp;
    }

    if (!S_ISDIR(st.st_mode)) {
        LOG(log_error, logtype_default, "tmpdir: %s exists but is not a directory",
            netatalk_tmpdir);
        close(dirfd);
        close(tmpfd);
        return systmp;
    }

    if ((st.st_mode & 0777) != 0700) {
        LOG(log_warning, logtype_default, "tmpdir: fixing permissions on %s",
            netatalk_tmpdir);

        if (fchmod(dirfd, 0700) != 0) {
            LOG(log_error, logtype_default, "tmpdir: failed to chmod %s: %s",
                netatalk_tmpdir, strerror(errno));
        }
    }

    if (st.st_uid != getuid()) {
        LOG(log_warning, logtype_default, "tmpdir: %s not owned by current user",
            netatalk_tmpdir);
        close(dirfd);
        close(tmpfd);
        return systmp;
    }

    close(dirfd);
    close(tmpfd);
    return netatalk_tmpdir;
}

#if defined(CLOCK_REALTIME_COARSE)
#define COARSE_CLOCK CLOCK_REALTIME_COARSE
#elif defined(CLOCK_REALTIME_FAST)
#define COARSE_CLOCK CLOCK_REALTIME_FAST
#else
#define COARSE_CLOCK CLOCK_REALTIME
#endif

/*!
 * @brief The current second, from the cheapest clock the platform has
 *
 * The coarse or fast realtime clock, where the platform names one, comes
 * from memory the kernel shares; CLOCK_REALTIME otherwise costs no more
 * than time(), and on illumos avoids the system call time() makes.
 *
 * @returns seconds since the epoch
 */
time_t coarse_time(void)
{
    struct timespec ts;

    if (clock_gettime(COARSE_CLOCK, &ts) != 0) {
        return time(NULL);
    }

    return ts.tv_sec;
}

/*!
 * @brief Read the monotonic clock
 *
 * @returns milliseconds since an arbitrary start
 */
long long monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*********************************************************************************
 * chdir(), chmod(), chown(), stat() wrappers taking an additional option.
 * Currently the only used options are O_NOFOLLOW, used to switch between symlink
 * behaviour, and O_NETATALK_ACL for ochmod() indicating chmod_acl() shall be
 * called which does special ACL handling depending on the filesytem
 *********************************************************************************/

/*!
 * @brief Run lstat with O_NOFOLLOW in options, stat otherwise
 *
 * @param[in]  path     path
 * @param[out] buf      receives the stat data
 * @param[in]  options  O_NOFOLLOW or 0
 * @returns the result of lstat or stat
 */
int ostat(const char *path, struct stat *buf, int options)
{
    if (options & O_NOFOLLOW) {
        return lstat(path, buf);
    } else {
        return stat(path, buf);
    }
}

/*!
 * @brief Run lchown with O_NOFOLLOW in options, chown otherwise
 *
 * @param[in] path     path
 * @param[in] owner    new owner
 * @param[in] group    new group
 * @param[in] options  O_NOFOLLOW or 0
 * @returns the result of lchown or chown
 */
int ochown(const char *path, uid_t owner, gid_t group, int options)
{
    if (options & O_NOFOLLOW) {
        return lchown(path, owner, group);
    } else {
        return chown(path, owner, group);
    }
}

/*!
 * @brief Change the mode of a path, with options for symlinks and ACLs
 *
 * O_IGNORE skips the change. With O_NOFOLLOW the call leaves a symlink alone.
 * O_NETATALK_ACL runs chmod_acl instead of chmod. Without st the call runs
 * lstat itself.
 *
 * @param[in] path     path
 * @param[in] mode     requested mode
 * @param[in] st       lstat data of path, or NULL
 * @param[in] options  O_NOFOLLOW, O_NETATALK_ACL, and O_IGNORE bits
 * @returns 0 for a skipped change, or the result of chmod_acl, chmod, or a
 *          failed lstat
 */
int ochmod(char *path, mode_t mode, const struct stat *st, int options)
{
    struct stat sb;

    if (options & O_IGNORE) {
        return 0;
    }

    if (!st) {
        if (lstat(path, &sb) != 0) {
            return -1;
        }

        st = &sb;
    }

    if (options & O_NOFOLLOW)
        if (S_ISLNK(st->st_mode)) {
            return 0;
        }

    if (options & O_NETATALK_ACL) {
        return chmod_acl(path, mode);
    } else {
        return chmod(path, mode);
    }
}

/*!
 * @brief Change the mode of an open file, with ochmod()'s ACL options
 *
 * @param[in] fd       descriptor
 * @param[in] mode     requested mode
 * @param[in] options  O_NETATALK_ACL and O_IGNORE bits
 * @returns 0 for a skipped change, or the result of fchmod_acl or fchmod
 */
int ofchmod(int fd, mode_t mode, int options)
{
    if (options & O_IGNORE) {
        return 0;
    }

    return (options & O_NETATALK_ACL) ? fchmod_acl(fd, mode) : fchmod(fd, mode);
}

/*!
 * @brief Run fstatat relative to a directory descriptor, without following a
 * final symlink for O_NOFOLLOW
 *
 * @param[in]  dirfd    directory descriptor, or -1 for the current directory
 * @param[in]  path     path
 * @param[out] st       receives the stat data
 * @param[in]  options  O_NOFOLLOW or 0
 * @returns the result of fstatat
 */
int ostatat(int dirfd, const char *path, struct stat *st, int options)
{
    if (dirfd == -1) {
        dirfd = AT_FDCWD;
    }

    return fstatat(dirfd, path, st,
                   (options & O_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0);
}

/*!
 * @brief chdir() to dir, then report a symlink on its path, which a getcwd()
 *        that differs from dir shows
 *
 * dir has to be a canonical path, and a trailing slash is fine. On a return
 * of 1 the process is already in the symlink target.
 *
 * @param[in] dir  absolute directory, or one relative to the current
 *                 directory
 * @returns 0, 1 when the path held a symlink or getcwd() failed after the
 *          change, or -1 when chdir() or the first getcwd() fails
 */
static int chdir_getcwd(const char *dir)
{
    char buf[MAXPATHLEN + 1];
    char cwd[MAXPATHLEN + 1];
    char *test;
    int  i;
    /*
     dir is a canonical path (without "../" "./" "//" )
     but may end with a /
    */
    *cwd = 0;

    if (*dir != '/') {
        if (getcwd(cwd, MAXPATHLEN) == NULL) {
            return -1;
        }
    }

    if (chdir(dir) != 0) {
        return -1;
    }

    /*
     * Cases:
     * chdir request   | realpath result | ret
     * (after getwcwd) |                 |
     * =======================================
     * /a/b/.          | /a/b            | 0
     * /a/b/.          | /c              | 1
     * /a/b/.          | /c/d/e/f        | 1
     */
    if (getcwd(buf, MAXPATHLEN) == NULL) {
        return 1;
    }

    i = 0;

    if (*cwd) {
        /* relative path requested,
         * Same directory?
        */
        for (; cwd[i]; i++) {
            if (buf[i] != cwd[i]) {
                return 1;
            }
        }

        if (buf[i]) {
            if (buf[i] != '/') {
                return 1;
            }

            i++;
        }
    }

    test = &buf[i];

    for (i = 0; test[i]; i++) {
        if (test[i] != dir[i]) {
            return 1;
        }
    }

    /* trailing '/' ? */
    if (!dir[i]) {
        return 0;
    }

    if (dir[i] != '/') {
        return 1;
    }

    i++;

    if (dir[i]) {
        return 1;
    }

    return 0;
}

/*!
 * @brief Whether a component of a slash-separated path is "..", or with dot
 *        set also "."
 *
 * @param[in] path  the path
 * @param[in] dot   nonzero to count a "." component too
 * @returns 1 when such a component is there, else 0
 */
int path_has_dot_component(const char *path, int dot)
{
    for (const char *p = path; *p != '\0'; p++) {
        if (*p != '.' || (p != path && p[-1] != '/')) {
            continue;
        }

        const char *end = p[1] == '.' ? p + 2 : p + 1;

        if ((*end == '\0' || *end == '/') && (dot || end == p + 2)) {
            return 1;
        }
    }

    return 0;
}

/*!
 * @brief Whether an absolute path is a directory or lies below it
 *
 * The prefix must end at a slash or at the end of path, so "/vol2" does not
 * lie below "/vol". The directory "/" holds every absolute path.
 *
 * @param[in] path  resolved absolute path
 * @param[in] dir   resolved absolute directory, without a trailing slash
 *                  unless it is "/"
 * @returns 1 when path is dir or lies below it, else 0
 */
int path_at_or_below(const char *path, const char *dir)
{
    size_t len = strlen(dir);

    if (len == 1 && dir[0] == '/') {
        return path[0] == '/';
    }

    return strncmp(path, dir, len) == 0
           && (path[len] == '\0' || path[len] == '/');
}

/* where getcwd() rebuilds the path from the filesystem (not Linux's dentry
 * chain) and O_SEARCH opens a folder for search alone (not NetBSD's, which
 * opens for reading; OpenBSD and DragonFly have none); FreeBSD from 15.1,
 * for the case-insensitive ZFS datasets ochdir_root() finds */
#if defined(O_SEARCH) && !defined(__linux__) && !defined(__NetBSD__) \
    && (!defined(__FreeBSD__) || defined(_PC_CASE_INSENSITIVE))
#define OCHDIR_WALK 1

/*!
 * @brief Open rel, below the folder rootfd is open on, for search following
 *        no symlink
 *
 * Each component opens from the one before it with O_NOFOLLOW, so the kernel
 * checks search permission at every step; macOS opens rel at once with
 * O_NOFOLLOW_ANY.
 *
 * @param[in] rootfd  descriptor of the folder rel starts from
 * @param[in] rel     relative path below that folder, not empty
 * @returns the descriptor, or -1 when a component is missing, barred, no
 *          folder or a symlink, or no descriptor is free
 */
static int open_below(int rootfd, const char *rel)
{
#ifdef O_NOFOLLOW_ANY
    return openat(rootfd, rel,
                  O_SEARCH | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
#else
    char path[MAXPATHLEN + 1];
    char *name;
    char *end;
    int fd = rootfd;
    int next;
    /* chdir_below() passes a rel shorter than MAXPATHLEN */
    strlcpy(path, rel, sizeof(path));

    for (name = path; *name != '\0'; name = end) {
        end = name + strcspn(name, "/");

        if (*end == '/') {
            *end++ = '\0';
        }

        if (*name == '\0') {
            continue;
        }

        next = openat(fd, name,
                      O_SEARCH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

        if (fd != rootfd) {
            close(fd);
        }

        if (next < 0) {
            return -1;
        }

        fd = next;
    }

    /* rel names at least one component, so fd is no longer rootfd */
    return fd;
#endif
}

/*!
 * @brief chdir() to dir by a walk from the folder rootfd is open on, and
 *        report a symlink on the way
 *
 * Every path the walk refuses or cannot take goes to chdir_getcwd(dir),
 * which answers for it as for any other path: a "." or ".." component,
 * which the walk would follow, a dir of MAXPATHLEN bytes or more, a
 * symlink, a component missing, barred or no folder, a walk with no
 * descriptor free, and a held folder that went stale.
 *
 * @param[in] rootfd  descriptor of the folder the walk starts from
 * @param[in] rel     dir's path below that folder, empty for the folder
 * @param[in] dir     the same directory's full path
 * @returns 0, 1 where chdir_getcwd() returns it, or -1 with errno set as
 *          chdir() sets it
 */
static int chdir_below(int rootfd, const char *rel, const char *dir)
{
    int fd;
    int ret;
    int err;

    if (*rel == '\0') {
        return fchdir(rootfd) == 0 ? 0 : chdir_getcwd(dir);
    }

    if (path_has_dot_component(rel, 1) || strlen(dir) >= MAXPATHLEN
            || (fd = open_below(rootfd, rel)) < 0) {
        return chdir_getcwd(dir);
    }

    ret = fchdir(fd);
    err = errno;
    close(fd);
    errno = err;
    return ret;
}
#endif /* OCHDIR_WALK */

/*!
 * @brief Change the current directory and report a symlink on the way for
 *        O_NOFOLLOW
 *
 * Without O_NOFOLLOW the call is a plain chdir(). With it, dir has to be a
 * canonical path, and a trailing slash is fine: given rootfd from
 * ochdir_root(root), a dir below root is entered by chdir_below() without
 * getcwd(), any other by chdir_getcwd().
 *
 * @param[in] dir      absolute directory, or one relative to the current
 *                     directory
 * @param[in] options  O_NOFOLLOW or 0
 * @param[in] rootfd   ochdir_root(root), or -1
 * @param[in] root     the folder rootfd is open on, unused when rootfd is -1
 * @returns 0, 1 when the path held a symlink or getcwd() failed after the
 *          change, or -1 when the change fails
 */
int ochdir(const char *dir, int options, int rootfd, const char *root)
{
    if (!(options & O_NOFOLLOW)) {
        return chdir(dir);
    }

#ifdef OCHDIR_WALK

    if (rootfd >= 0 && path_at_or_below(dir, root)) {
        size_t len = strlen(root);
        return chdir_below(rootfd, dir + len + strspn(dir + len, "/"), dir);
    }

#else
    (void)rootfd;
    (void)root;
#endif
    return chdir_getcwd(dir);
}

/*!
 * @brief A character in lower case if it is an ASCII capital, whatever the
 *        locale
 *
 * @param[in] c  the character, as an unsigned char
 * @returns c, with A to Z taken to a to z
 */
int ascii_tolower(int c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

/*!
 * @brief Whether a name in dir, looked up with one letter's case swapped,
 *        finds the same object
 *
 * The probe takes the first entry that is no folder, has one link and holds
 * an ASCII letter in its name: no second link can answer for it, and a
 * folder looked up by another name keeps that name in FreeBSD's and
 * NetBSD's namecaches, where getcwd() then finds it.
 *
 * @param[in] dir  folder to probe
 * @returns 1 where the lookup ignores case, 0 where it matches case, -1
 *          where dir cannot be read or holds no such entry
 */
int path_probe_case(const char *dir)
{
    static const char letters[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    char name[MAXPATHLEN + 1];
    const struct dirent *de;
    struct stat st;
    struct stat other;
    DIR *dp;
    int fd;
    int ret = -1;

    if ((dp = opendir(dir)) == NULL) {
        return -1;
    }

    fd = dirfd(dp);

    while (fd >= 0 && (de = readdir(dp)) != NULL) {
        size_t at = strcspn(de->d_name, letters);
#ifdef DT_DIR

        /* a folder readdir() tells needs no stat to be passed over */
        if (de->d_type == DT_DIR) {
            continue;
        }

#endif

        if (de->d_name[at] == '\0'
                || fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0
                || S_ISDIR(st.st_mode) || st.st_nlink != 1) {
            continue;
        }

        strlcpy(name, de->d_name, sizeof(name));
        /* an ASCII letter's two cases differ in one bit */
        name[at] ^= 0x20;
        ret = fstatat(fd, name, &other, AT_SYMLINK_NOFOLLOW) == 0
              && other.st_dev == st.st_dev && other.st_ino == st.st_ino;
        break;
    }

    closedir(dp);
    return ret;
}

/*!
 * @brief Whether the filesystem holding path matches names in either case
 *
 * pathconf() answers where the system names the question; elsewhere, or
 * where it has no answer, path_probe_case() looks, and a folder it cannot
 * tell about counts as ignoring case, so veto entries match in either case.
 *
 * @param[in] path  a folder on the filesystem
 * @returns 1 where pathconf() reports or the probe finds that the
 *          filesystem ignores case, or the probe cannot tell; else 0
 */
int path_ignores_case(const char *path)
{
#if defined(_PC_CASE_INSENSITIVE)
    long answer = pathconf(path, _PC_CASE_INSENSITIVE);

    if (answer != -1) {
        return answer == 1;
    }

#elif defined(_PC_CASE_SENSITIVE)
    long answer = pathconf(path, _PC_CASE_SENSITIVE);

    if (answer != -1) {
        return answer == 0;
    }

#elif defined(_PC_CASE_BEHAVIOR)
    /* a mixed ZFS dataset reports both, and matches case for open() */
    long answer = pathconf(path, _PC_CASE_BEHAVIOR);

    if (answer != -1) {
        return (answer & (_CASE_SENSITIVE | _CASE_INSENSITIVE))
               == _CASE_INSENSITIVE;
    }

#endif
    return path_probe_case(path) != 0;
}

/*!
 * @brief The descriptor ochdir() walks from below a volume root
 *
 * The root is open for reading: a lookup through a descriptor open for
 * search skips the search check of its folder, which chdir() makes on every
 * request. The caller closes the descriptor.
 *
 * @param[in] root  the volume root's path
 * @returns root open where ochdir() enters the folders below it without
 *          getcwd(), else -1
 */
int ochdir_root(const char *root)
{
#ifdef OCHDIR_WALK
#ifdef __FreeBSD__
    struct statfs sfs;

    /* ZFS keeps case-insensitive names out of the namecache, which getcwd()
     * then rebuilds by scanning; pathconf() tells case-insensitivity only */
    if (statfs(root, &sfs) != 0 || strcmp(sfs.f_fstypename, "zfs") != 0
            || !path_ignores_case(root)) {
        return -1;
    }

#endif
    return open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#else
    (void)root;
    return -1;
#endif
}

/*!
 * @brief Fill a buffer with random bytes from /dev/urandom
 *
 * Without /dev/urandom, or after a short read, the call falls back to random
 * seeded with the microseconds of the current time.
 *
 * @param[out] buf  buffer
 * @param[in]  n    number of bytes
 */
void randombytes(void *buf, int n)
{
    char *p = (char *)buf;
    int fd, i;
    struct timeval tv;

    if ((fd = open("/dev/urandom", O_RDONLY)) != -1) {
        /* generate from /dev/urandom */
        if (read(fd, buf, n) != n) {
            close(fd);
            fd = -1;
        } else {
            close(fd);
            /* fd now != -1, so srandom wont be called below */
        }
    }

    if (fd == -1) {
        gettimeofday(&tv, NULL);
        srandom((unsigned int)tv.tv_usec);

        for (i = 0; i < n; i++) {
            p[i] = random() & 0xFF;
        }
    }

    return;
}

/*!
 * @brief Tell whether a group ID is in a group list
 *
 * @param[in] gid      group ID
 * @param[in] ngroups  number of entries in groups
 * @param[in] groups   group list
 * @returns 1 when the list holds gid, 0 otherwise
 */
int gmem(gid_t gid, int ngroups, gid_t *groups)
{
    int		i;

    for (i = 0; i < ngroups; i++) {
        if (groups[i] == gid) {
            return 1;
        }
    }

    return 0;
}

/*!
 * @brief Resolve a path with realpath into a new buffer
 *
 * A path that does not resolve logs a warning.
 *
 * @param[in] path  path to resolve
 * @returns the resolved path, which the caller frees, or NULL on failure
 */
char *realpath_safe(const char *path)
{
    char *resolved_path;
#ifdef REALPATH_TAKES_NULL

    if ((resolved_path = realpath(path, NULL)) == NULL) {
        LOG(log_warning, logtype_afpd, "realpath() cannot resolve path \"%s\"", path);
        return NULL;
    }

    return resolved_path;
#else

    if ((resolved_path = malloc(MAXPATHLEN + 1)) == NULL) {
        return NULL;
    }

    if (realpath(path, resolved_path) == NULL) {
        free(resolved_path);
        LOG(log_warning, logtype_afpd, "realpath() cannot resolve path \"%s\"", path);
        return NULL;
    }

    /* Safe some memory */
    char *tmp;

    if ((tmp = strdup(resolved_path)) == NULL) {
        free(resolved_path);
        return NULL;
    }

    free(resolved_path);
    resolved_path = tmp;
    return resolved_path;
#endif
}

/*!
 * @brief Return the basename of a path without changing the path
 *
 * The call runs basename on the path in a static buffer, which the next call
 * overwrites.
 *
 * @param[in] path  path
 * @returns the basename, within the static buffer or from basename itself
 */
const char *basename_safe(const char *path)
{
    static char buf[MAXPATHLEN + 1];
    strlcpy(buf, path, MAXPATHLEN);
    return basename(buf);
}

/*!
 * @brief Split a string like strtok, with tokens in double quotes kept whole
 *
 * A token that starts with a double quote runs to the next double quote,
 * delimiters included, and drops both quotes. An unclosed quote runs to the
 * end of the string. The position lives in a static variable, so one string
 * splits at a time. The code derives from strtok.c of glibc 2.0.6.
 *
 * @param[in,out] s      string to split, or NULL to go on with the last one
 * @param[in]     delim  delimiter characters
 * @returns the next token, or NULL at the end
 */
char *strtok_quote(char *s, const char *delim)
{
    static char *olds = NULL;
    char *token;

    if (s == NULL) {
        s = olds;
    }

    /* Return NULL if no string to parse */
    if (s == NULL) {
        return NULL;
    }

    /* Scan leading delimiters.  */
    s += strspn(s, delim);

    if (*s == '\0') {
        olds = NULL;
        return NULL;
    }

    /* Find the end of the token.  */
    token = s;

    if (token[0] == '\"') {
        token++;
        s = strpbrk(token, "\"");
    } else {
        s = strpbrk(token, delim);
    }

    if (s == NULL) {
        /* This token finishes the string.  */
        olds = strchr(token, '\0');
    } else {
        /* Terminate the token and make OLDS point past it.  */
        *s = '\0';
        olds = s + 1;
    }

    return token;
}

/*!
 * @brief Load the supplementary groups of a user into the process and into obj
 *
 * Only root runs initgroups, and then adds the sessions' group, which opens
 * the shared volumes' state.
 *
 * @param[in,out] obj  AFP object, receives the group list
 * @param[in]     pwd  user entry
 * @returns 0, or -1 when initgroups, getgroups or calloc fails
 */
int set_groups(AFPObj *obj, struct passwd *pwd)
{
    const gid_t sessions = obj->options.netatalk_gid;

    /* only root may set the group list; a server started by its user
     * already carries that user's groups */
    if (getuid() == 0 && initgroups(pwd->pw_name, pwd->pw_gid) < 0) {
        LOG(log_error, logtype_afpd, "initgroups(%s, %d): %s", pwd->pw_name,
            pwd->pw_gid, strerror(errno));
        return -1;
    }

    if ((obj->ngroups = getgroups(0, NULL)) < 0) {
        LOG(log_error, logtype_afpd, "login: %s getgroups: %s", pwd->pw_name,
            strerror(errno));
        return -1;
    }

    if (obj->groups) {
        free(obj->groups);
    }

    /* one more for the sessions' group */
    if (NULL == (obj->groups = calloc(obj->ngroups + 1, sizeof(gid_t)))) {
        LOG(log_error, logtype_afpd, "login: calloc(%d) failed", obj->ngroups);
        return -1;
    }

    if ((obj->ngroups = getgroups(obj->ngroups, obj->groups)) < 0) {
        LOG(log_error, logtype_afpd, "login: %s getgroups: %s", pwd->pw_name,
            strerror(errno));
        return -1;
    }

    if (getuid() != 0 || sessions == (gid_t) -1
            || gmem(sessions, obj->ngroups, obj->groups)) {
        return 0;
    }

    obj->groups[obj->ngroups] = sessions; //NOSONAR c:S3519: obj->groups holds ngroups + 1 entries

    if (setgroups(obj->ngroups + 1, obj->groups) == 0) {
        obj->ngroups++;
    } else if (errno == EINVAL) {
        LOG(log_error, logtype_afpd,
            "login: %s: in %d groups, the most the system allows, so group "
            "'%s' is not added and shared volumes stay closed to the session: "
            "take the user out of a group", pwd->pw_name, obj->ngroups,
            NETATALK_GROUP);
    } else {
        LOG(log_warning, logtype_afpd,
            "login: %s: group '%s' not added: %s; shared volumes stay closed "
            "to the session", pwd->pw_name, NETATALK_GROUP, strerror(errno));
    }

    return 0;
}

#define GROUPSTR_BUFSIZE 1024
/*!
 * @brief Format a group list for a log message
 *
 * Each group ID follows a space, in a static buffer of GROUPSTR_BUFSIZE
 * bytes, which the next call overwrites.
 *
 * @param[in] ngroups  number of entries in groups
 * @param[in] groups   group list
 * @returns the list, or "-" for an empty one
 */
const char *print_groups(int ngroups, gid_t *groups)
{
    static char groupsstr[GROUPSTR_BUFSIZE];
    int i;
    char *s = groupsstr;

    if (ngroups == 0) {
        return "-";
    }

    for (i = 0; (i < ngroups) && (s < &groupsstr[GROUPSTR_BUFSIZE]); i++) {
        s += snprintf(s, &groupsstr[GROUPSTR_BUFSIZE] - s, " %u", groups[i]);
    }

    return groupsstr;
}
