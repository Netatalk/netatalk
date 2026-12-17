/*
 * Unix SMB/CIFS implementation, modified for Netatalk
 * run a command as a specified user
 * Copyright (C) 1992-1998 Andrew Tridgell
 * Copyright (C) 2004 Didier Gautheron <dgautheron@magic.fr>
 * Copyright (C) 2024-2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief Shell command execution as the session user for preexec, postexec, and
 * the FCE notify script
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atalk/logger.h>
#include <atalk/util.h>

#include "afprun.h"

/* the worker's end of the socket to its watching parent, or -1, and the
 * session's end flag, which ends a wait for an answer */
static int watcher = -1;
static const volatile sig_atomic_t *watcher_ending;

/*!
 * @brief Have the watching parent run the session's commands
 *
 * @param[in] fd      the worker's end of the socket to its watching parent
 * @param[in] ending  the session's end flag, or NULL
 */
void afprun_via(int fd, const volatile sig_atomic_t *ending)
{
    watcher = fd;
    watcher_ending = ending;
}

/*!
 * @brief Hand a command to the watching parent
 *
 * A wait for the exit status ends with the session.
 *
 * @param[in] cmd   shell command line
 * @param[in] wait  wait for its exit status
 * @returns the exit status as afprun() gives it, 0 for a command not waited
 *          for, or -1 when the request or its answer did not go through
 */
static int afprun_ask(char *cmd, bool wait)
{
    const size_t len = strlen(cmd);
    struct afprun_request req = { (uint32_t)len, wait };
    int32_t status = -1;

    if (len == 0 || len > AFPRUN_CMD_MAX
            || writet(watcher, &req, sizeof(req), 0, 0) != (ssize_t)sizeof(req)
            || writet(watcher, cmd, len, 0, 0) != (ssize_t)len
            || (wait && (atalk_sigpipe_wait(watcher, watcher_ending) != 0
                         || readt(watcher, &status, sizeof(status), 0, 0)
                         != (ssize_t)sizeof(status)))) {
        LOG(log_error, logtype_afpd, "afprun(\"%s\"): %s", cmd,
            watcher_ending != NULL && *watcher_ending
            ? "the session ends before its status came"
            : "the session's parent did not run it");
        return -1;
    }

    return wait ? status : 0;
}

/*!
 * @brief Run cmd through /bin/sh in the forked child; never returns
 *
 * It sets no ids: its caller dropped root, hook_exec() in a child of the root
 * parent, else login(). A failure before the shell runs exits 81 or 83, and 82
 * when the shell does not start.
 *
 * @param[in] cmd  shell command line
 */
void afprun_exec(const char *cmd)
{
    if (chdir("/") < 0) {
        LOG(log_error, logtype_afpd, "afprun: can't change directory to \"/\" %s",
            strerror(errno));
        exit(83);
    }

    if (geteuid() == 0 || getuid() != geteuid() || getgid() != getegid()) {
        exit(81);
    }

    /* 0 to 2 are the session's: /dev/null on 0, and on 1 and 2 the master's
     * log files, /dev/null, or a terminal opened again write-only */
    closeall(3);
    execl("/bin/sh", "sh", "-c", cmd, NULL); //NOSONAR: shell command is sanitized
    exit(82);
}

/*!
 * @brief Create an unlinked temporary file for the output of an afprun command
 *
 * The file lives in tmpdir and has no name after the call, so it disappears
 * with its last descriptor.
 *
 * @returns the descriptor, or -1 when mkstemp fails
 */
static int setup_out_fd(void)
{
    int fd;
    char path[MAXPATHLEN + 1];
    snprintf(path, sizeof(path) - 1, "%s/afp.XXXXXX", tmpdir());
    fd = mkstemp(path);

    if (fd == -1) {
        LOG(log_error, logtype_afpd, "setup_out_fd: Failed to create file %s. (%s)",
            path, strerror(errno));
        return -1;
    }

    /* Ensure file only kept around by open fd. */
    unlink(path);
    return fd;
}

/*!
 * @brief Run a shell command as the euid of the caller and wait for its exit
 * status
 *
 * A worker's watching parent runs it; see afprun_via(). A child that fails
 * before the command runs exits between 80 and 83.
 *
 * @param[in]  cmd    shell command line
 * @param[out] outfd  receives a rewound temporary file with the command output,
 *                    or NULL, a worker's only choice, to keep afpd's stdout
 * @returns the exit status, the raw wait status of a killed command, the errno
 *          of a failed fork, or -1 if setup_out_fd, waitpid or a request fails
 */
int afprun(char *cmd, int *outfd)
{
    pid_t pid;
    uid_t uid = geteuid();
    struct sigaction dfl;
    struct sigaction saved;

    if (watcher >= 0) {
        if (outfd) {
            *outfd = -1;
            return -1;
        }

        return afprun_ask(cmd, true);
    }

    /* point our stdout at the file we want output to go into */
    if (outfd && ((*outfd = setup_out_fd()) == -1)) {
        return -1;
    }

    LOG(log_debug, logtype_afpd, "running %s as user %d", cmd, uid);
    /* in this method we will exec /bin/sh with the correct
       arguments, after first setting stdout to point at the file */
    /* an afpd session reaps every child as it exits (SA_NOCLDWAIT, else a
     * SIGCHLD handler), which would leave waitpid() nothing to report: keep
     * the default disposition until the command's status is in */
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGCHLD, &dfl, &saved);

    if ((pid = fork()) < 0) {
        LOG(log_error, logtype_afpd, "afprun: fork failed with error %s",
            strerror(errno));
        sigaction(SIGCHLD, &saved, NULL);

        if (outfd) {
            close(*outfd);
            *outfd = -1;
        }

        return errno;
    }

    if (pid) {
        /*
         * Parent.
         */
        int status = 0;
        pid_t wpid;

        /* the parent just waits for the child to exit */
        while ((wpid = waitpid(pid, &status, 0)) < 0) {
            if (errno == EINTR) {
                errno = 0;
                continue;
            }

            break;
        }

        sigaction(SIGCHLD, &saved, NULL);

        if (wpid != pid) {
            LOG(log_error, logtype_afpd, "waitpid(%d) : %s", (int)pid, strerror(errno));

            if (outfd) {
                close(*outfd);
                *outfd = -1;
            }

            return -1;
        }

        /* Reset the seek pointer. */
        if (outfd) {
            lseek(*outfd, 0, SEEK_SET);
        }

#if defined(WIFEXITED) && defined(WEXITSTATUS)

        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }

#endif
        return status;
    }

    /* we are in the child. we exec /bin/sh to do the work for us. we
       don't directly exec the command we want because it may be a
       pipeline or anything else the config file specifies */

    /* point our stdout at the file we want output to go into */
    if (outfd) {
        close(1);

        if (dup2(*outfd, 1) != 1) {
            LOG(log_error, logtype_afpd, "Failed to create stdout file descriptor");
            close(*outfd);
            exit(80);
        }
    }

    afprun_exec(cmd);
    return -1;
}

/*!
 * @brief Start a shell command as the euid of the caller without waiting for it
 *
 * The command runs as afprun() runs it, with afpd's standard output. The
 * session's SIGCHLD disposition, or the watching parent, reaps it.
 *
 * @param[in] cmd  shell command line
 * @returns 0 after the fork or the request, the errno of a failed fork, or -1
 *          when the request to the parent fails
 */
int afprun_bg(char *cmd)
{
    pid_t pid;
    uid_t uid = geteuid();

    if (watcher >= 0) {
        return afprun_ask(cmd, false);
    }

    LOG(log_debug, logtype_afpd, "running %s as user %d", cmd, uid);

    if ((pid = fork()) < 0) {
        LOG(log_error, logtype_afpd, "afprun: fork failed with error %s",
            strerror(errno));
        return errno;
    }

    if (pid)
        /* parent, just return */
    {
        return 0;
    }

    afprun_exec(cmd);
    return -1;
}
