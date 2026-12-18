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

/*
 * Self-pipe for waking a poll() loop from a signal handler.
 *
 * A handler records what happened in a volatile sig_atomic_t and calls
 * atalk_sigpipe_notify(); the loop keeps the read end in its poll() set, so the
 * wake-up does not depend on whether the platform restarts poll() for a handler
 * installed with SA_RESTART. POSIX says poll() is not affected by SA_RESTART,
 * but some platforms have historically restarted it.
 *
 * This only works for a loop whose only blocking point is poll(). A loop that
 * blocks in a read the pipe is not part of will not be woken.
 */

/*!
 * @file
 * @brief Self-pipe that wakes a poll loop from signal handlers
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <atalk/util.h>

static int sigpipe_fd[2] = { -1, -1 };

/*!
 * @brief Create the self-pipe that wakes a poll loop from a signal handler
 *
 * A second call keeps the existing pipe. Both ends are non-blocking and
 * close-on-exec. A failed setup closes both ends, so no half-configured pipe
 * stays.
 *
 * @returns 0, or -1 with errno set
 */
int atalk_sigpipe_init(void)
{
    if (sigpipe_fd[0] >= 0) {
        return 0;                       /* already set up for this process */
    }

    if (pipe(sigpipe_fd) == -1) {
        sigpipe_fd[0] = sigpipe_fd[1] = -1;
        return -1;
    }

    /* Write end non-blocking so a handler never stalls, read end so the drain
     * never blocks. A full pipe means a wake-up is already pending, which is
     * all the loop needs to know. Leaving a half-configured pipe in place would
     * be worse than none: a blocking write end stalls inside a handler, and a
     * blocking read end makes the drain wait for a signal that never comes. */
    for (int i = 0; i < 2; i++) {
        if (setnonblock(sigpipe_fd[i], 1) != 0
                || fcntl(sigpipe_fd[i], F_SETFD, FD_CLOEXEC) == -1) {
            int saved_errno = errno;
            close(sigpipe_fd[0]);
            close(sigpipe_fd[1]);
            sigpipe_fd[0] = sigpipe_fd[1] = -1;
            errno = saved_errno;
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief Return the read end of the self-pipe for the poll set
 *
 * @returns the descriptor, or -1 before atalk_sigpipe_init
 */
int atalk_sigpipe_readfd(void)
{
    return sigpipe_fd[0];
}

/*!
 * @brief Wake the poll loop from a signal handler with 1 byte on the self-pipe
 *
 * The call uses only write and restores errno, so a signal handler can call
 * it. A full pipe drops the byte, since a wake-up is pending already.
 */
void atalk_sigpipe_notify(void)
{
    int saved_errno = errno;
    char c = 1;
    (void) write(sigpipe_fd[1], &c, 1);
    errno = saved_errno;
}

/*!
 * @brief Read every pending byte from the self-pipe
 *
 * EOF must be detected by read(): socket-backed pipes can report only POLLIN
 * when their writer closes, without POLLHUP.
 *
 * @returns 0 when drained (EAGAIN/EWOULDBLOCK), or -1 with errno set on a
 *          read error or EOF (EPIPE). Interrupted reads are retried.
 */
int atalk_sigpipe_drain(void)
{
    char buf[64];

    for (;;) {
        ssize_t n = read(sigpipe_fd[0], buf, sizeof(buf));

        if (n > 0 || (n < 0 && errno == EINTR)) {
            continue;
        }

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        }

        if (n == 0) {
            errno = EPIPE;
        }

        return -1;
    }
}

/*!
 * @brief Wait until fd is readable or closed, or the end flag is set
 *
 * The flag's handler wakes the self-pipe. The drain loses no signal: the
 * caller's loop acts on its handlers' flags.
 *
 * @param[in] fd      descriptor to wait for
 * @param[in] ending  the end flag, or NULL
 * @returns 0 when fd is readable or closed, -1 when the flag is set or the
 *          wait fails
 */
int atalk_sigpipe_wait(int fd, const volatile sig_atomic_t *ending)
{
    struct pollfd p[2] = {
        { .fd = fd, .events = POLLIN },
        { .fd = sigpipe_fd[0], .events = POLLIN },
    };
    int ret;

    for (;;) {
        if (ending != NULL && *ending) {
            return -1;
        }

        if ((ret = poll(p, 2, -1)) < 0 && errno != EINTR) {
            return -1;
        }

        if (ret > 0 && p[0].revents != 0) {
            return 0;
        }

        if (ret > 0) {
            (void)atalk_sigpipe_drain();
        }
    }
}
