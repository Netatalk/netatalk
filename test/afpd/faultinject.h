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
 * @brief Fault injection controls for component test system calls
 */

#ifndef FAULTINJECT_H
#define FAULTINJECT_H

#include <sys/types.h>   /* off_t */

/*
 * Test-only fault-injection control block (see faultinject.c).
 *
 * Usage in a test (LD_PRELOAD interposition is global, so arm narrowly):
 *   fault_inject_reset();
 *   fi.open_armed = 1; fi.open_fail_after = 1; fi.open_errno = EMFILE;
 *   ... run only the operation under test ...
 *   fault_inject_reset();
 *
 * fail_after = N: the next N armed calls succeed, call N+1 fails once.
 * open_fail_flags = F: only opens whose flags include F count and can fail.
 * open_hook = fn: fn runs once, ahead of the next open whose flags include
 * open_hook_flags, as another process's step landing just before it.
 * chdir_hook = fn: fn runs once, ahead of the next chdir() of a relative
 * path, the same way.
 * chdir_fail_abs_but = P: while set, chdir() of an absolute path other than P
 * fails with EACCES.
 * stat_dev.path = P with stat_dev.dev = D: a stat() or lstat() of P reports
 * D as the device, as a mount point's would.
 * openat_watch = 1 with openat_fd = D: openat() calls from D are counted.
 * cork_watch = 1 with cork_fd = D: D's cork (TCP_CORK, or TCP_NOPUSH on
 * FreeBSD) and its send() (Linux) and sendfile() calls are recorded.
 * write_hook = fn: fn sees every write(), and the first buffer of every
 * sendmsg(), first; one it answers 1 sends nothing.
 * rename_hook.fn = fn with rename_hook.to = P: fn runs once, right after the
 * next rename() to P succeeds, as another session's step landing just after
 * it.
 * chown_hook = fn: fn runs once, ahead of the next fchown() or lchown().
 * fchown.armed with fchown_ino = I: an fchown() of the file of inode I fails
 * as the fi_call says.
 * sql.hook = fn with sql.prefix = P: fn runs once, with the connection, ahead
 * of the next statement starting with P that sqlite3_exec(), sqlite3_step(),
 * mysql_query() or mysql_stmt_execute() runs; sql.exec runs a statement on
 * that connection through the real call. sql.fail = 1 as well: mysql_query()
 * then fails that statement without running it, and mysql_errno() keeps
 * the value it had.
 */

/*! A one-shot hook ahead of a backend's SQL statement */
struct fi_sql {
    void (*hook)(void *con);     /*!< runs once ahead of the statement */
    const char *prefix;          /*!< the statement's start */
    int (*exec)(void *con, const char *sql); /*!< runs sql, 0 on success */
    int fail;                    /*!< mysql_query() fails the statement */
};

/*! A one-shot hook right after a rename() to one name */
struct fi_rename_hook {
    void (*fn)(void);            /*!< runs once after the rename */
    const char *to;              /*!< the rename's new name */
};

/*! A one-shot hook ahead of a readdir() of one directory */
struct fi_readdir_hook {
    void (*fn)(void);            /*!< runs once ahead of the read */
    dev_t dev;                   /*!< the directory's device */
    ino_t ino;                   /*!< the directory's inode */
};

/*! A path whose stat() reports another device */
struct fi_stat_dev {
    const char *path;            /*!< the path of the stat() or lstat() */
    dev_t dev;                   /*!< the device that call reports */
};

/*! The countdown of one interposed call, with its count of armed calls */
struct fi_call {
    int armed;
    int fail_after;
    int errnum;
    int calls;              /*!< count of armed calls seen */
    int fail_more;          /*!< armed calls that fail after the first */
};

/*! One watched lock fcntl: its command and the range it named */
struct fi_lock {
    int   cmd;
    int   type;             /*!< l_type */
    off_t start;            /*!< l_start */
    off_t len;              /*!< l_len */
};

#define FI_LOCK_CALLS 8     /*!< watched lock fcntls kept, in order */

struct fault_inject {
    int open_armed;
    int open_fail_after;    /*!< succeed this many armed opens, then fail once */
    int open_errno;
    int open_calls;         /*!< count of armed open() calls seen */
    int open_last_flags;    /*!< flags arg of the most recent armed open() */
    int open_fail_flags;    /*!< opens without these flags pass through */
    void (*open_hook)(void); /*!< runs once ahead of an open with the flags */
    int open_hook_flags;    /*!< the flags that open must include */
    struct fi_call close;   /*!< a failed close() closes the descriptor too */
    struct fi_call read;    /*!< read() and pread() alike */
    int read_max;           /*!< read() and pread() read at most this */
    int pread_calls;        /*!< pread() calls, armed or not */
    int write_max;          /*!< a write() writes at most this many bytes */
    int write_zero;         /*!< the next write_zero write()s write nothing */
    int (*write_hook)(int, const void *, size_t); /*!< 1 skips the write */
    struct fi_call pwrite;
    struct fi_call lseek;
    struct fi_call asp_wrtcont;
    int asp_wrtcont_fill;   /*!< asp_wrtcont() hands back the bytes asked for */
    int fcntl_armed;
    int fcntl_fail_after;
    int fcntl_errno;
    /* Observe the lock calls a probe issues, so a test can assert HOW it probed
     * (count, range, type), not just the result.  Updated on every F_GETLK/F_SETLK
     * fcntl when fcntl_watch is set; reset by fault_inject_reset(). */
    int   fcntl_watch;       /*!< record lock-fcntl calls into the fields below */
    int   getlk_calls;       /*!< count of F_GETLK calls seen while watching */
    int   setlk_calls;       /*!< count of F_SETLK/F_SETLKW calls seen */
    int   lock_last_type;    /*!< l_type of the most recent watched lock fcntl */
    int   lock_last_cmd;     /*!< cmd of the most recent watched lock fcntl */
    off_t lock_last_start;   /*!< l_start of the most recent watched lock fcntl */
    off_t lock_last_len;     /*!< l_len   of the most recent watched lock fcntl */
    int   lock_calls;        /*!< watched lock fcntls, the first FI_LOCK_CALLS
                                  of them kept in lock_call[] */
    struct fi_lock lock_call[FI_LOCK_CALLS];
    int   shrink_armed;      /*!< the next lock fcntl first cuts shrink_fd */
    int   shrink_fd;
    off_t shrink_to;         /*!< the length that cut leaves the file */
    int   rename_armed;      /*!< the next F_SETLK first renames rename_from */
    const char *rename_from;
    const char *rename_to;   /*!< the name rename_from takes */
    int fchdir_armed;
    int fchdir_fail_after;
    int fchdir_errno;
    int dirfd_armed;
    int dirfd_fail_after;
    int dirfd_errno;
    int dirfd_calls;
    int dirfd_failed_fd;  /*!< descriptor from the injected call */
    struct fi_call splice_sock;
    struct fi_call splice_file;
    int pipe_size_limit;    /*!< F_SETPIPE_SZ above this fails with EPERM */
    int poll_urgent;        /*!< a wait for POLLPRI gets POLLPRI alone */
    int poll_waits;         /*!< count of 1-fd waits under poll_urgent */
    int poll_urgent_wakeups; /*!< count of POLLPRI waits answered */
    int poll_full;          /*!< poll() finds no room to write */
    int pipe_budget_spent;  /*!< pipes stay at two pages and grow no more */
    struct fi_call pipe2;
    struct fi_call send;
    int send_max;           /*!< a send() sends at most this many bytes */
    struct fi_call sendfile;
    int sendfile_fake;      /*!< a sendfile() reports its count, moving none */
    int sendfile_eof_einval; /*!< a sendfile() at the file's end: EINVAL */
    int cork_watch;         /*!< watch cork_fd's cork and its send calls */
    int cork_fd;
    int cork_on;            /*!< the cork cork_fd took last */
    int cork_sets;          /*!< corks cork_fd took, set or cleared */
    int cork_calls;         /*!< send() (Linux) and sendfile() calls seen */
    int cork_held;          /*!< those calls made under the cork */
    int fstat_watch;        /*!< count the fstat() calls on fstat_fd */
    int fstat_fd;           /*!< descriptor whose fstat() calls count, -1
                             * for every descriptor */
    int fstat_calls;        /*!< fstat() calls on fstat_fd while watching */
    int time_watch;         /*!< count the time() calls */
    int time_calls;         /*!< time() calls seen while watching */
    int statvfs_rdonly;
    int access_armed;
    int access_fail_after;
    int access_errno;
    int utime_watch;
    int utime_calls;
    struct fi_call utime;   /*!< an armed utime() or utimensat() fails */
    int utime_lag_ms;       /*!< a time-less utimensat() stamps this far back */
    int acl_get_file_watch;
    int acl_get_file_calls;
    int clock_fake;         /*!< the wall clock reads clock_sec */
    int clock_calls;        /*!< wall clock reads clock_fake answered */
    time_t clock_sec;
    struct fi_call unlink;
    struct fi_call chmod;
    const char *chmod_path;
    struct fi_call fchown;  /*!< an armed fchown() of fchown_ino's file fails */
    ino_t fchown_ino;
    struct fi_call renameat; /*!< an armed renameat() fails */
    const char *renameat_to; /*!< renameat() to other names passes by */
    struct fi_rename_hook rename_hook;
    void (*chown_hook)(void); /*!< runs once ahead of fchown() or lchown() */
    struct fi_call initgroups; /*!< an armed initgroups() fails (not macOS) */
    struct fi_call ad_copy_header; /*!< an armed ad_copy_header() fails */
    const char *stat_name;  /*!< its stat() and lstat() fail past stat_pass */
    int stat_errno;         /*!< the errno those calls fail with */
    int stat_calls;         /*!< stat() and lstat() calls of stat_name */
    int stat_pass;          /*!< calls of stat_name that pass first */
    struct fi_stat_dev stat_dev;
    struct fi_call readdir;
    struct fi_readdir_hook readdir_hook;
    struct fi_call chdir;
    int chdir_abs_calls;    /*!< armed chdir() calls of an absolute path */
    void (*chdir_hook)(void); /*!< runs once ahead of a relative chdir() */
    const char *chdir_fail_abs_but; /*!< other absolute chdir()s fail */
    int openat_watch;       /*!< count the openat() calls from openat_fd */
    int openat_fd;
    int openat_fd_calls;    /*!< those calls while watching */
    struct fi_call getcwd;
    struct fi_call fsetxattr; /*!< an armed fsetxattr() fails (Linux) */
    int xattr_watch;      /*!< count the xattr reads below (Linux) */
    int getxattr_calls;   /*!< getxattr/lgetxattr/fgetxattr while watching */
    int listxattr_calls;  /*!< listxattr/llistxattr while watching */
    const char *stat_suffix; /*!< count stat()/lstat() of paths ending in it */
    int stat_suffix_calls;   /*!< those calls on stat_suffix's paths */
    struct fi_sql sql;
    int (*sleep_hook)(void); /*!< runs ahead of a nanosleep() of sleep_min s;
                                  nonzero skips the sleep */
    time_t sleep_min;        /*!< the shortest sleep sleep_hook sees, s */
};

extern struct fault_inject fi;

void fault_inject_reset(void);

int faultinject_open_works(const char *scratch_path);

#endif /* FAULTINJECT_H */
