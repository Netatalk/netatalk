/*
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
 * @brief Forked-peer lock helpers for Xapian Spotlight component tests
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <xapian.h>

#include "etc/spotlight/xapian/sl_xapian_lock.h"
#include "xapian_peer_helper.h"

/*!
 * @brief Fork a peer that holds a Xapian WritableDatabase lock until released
 *
 * Modeled on peer_hold_lock() in test/afpd/peer_lock.c. The child opens
 * db_path with DB_CREATE_OR_OPEN, notifies the parent once the write lock is
 * held, and parks for up to 15 seconds until the parent sends a release byte.
 *
 * @param[out] p        filled with the peer's pid and control pipes
 * @param[in]  db_path  path to the Xapian database directory
 * @returns 0 once the peer holds the writer lock, or -1 on failure
 */
extern "C" int xapian_peer_hold_writer(struct xapian_peer *p,
                                       const char *db_path)
{
    int up[2];
    int down[2];
    char b = 0;

    if (p == nullptr || db_path == nullptr) {
        return -1;
    }

    if (pipe(up) < 0) {
        return -1;
    }

    if (pipe(down) < 0) {
        close(up[0]);
        close(up[1]);
        return -1;
    }

    p->pid = fork();

    if (p->pid < 0) {
        close(up[0]);
        close(up[1]);
        close(down[0]);
        close(down[1]);
        return -1;
    }

    if (p->pid == 0) {
        struct pollfd pfd = { .fd = down[0], .events = POLLIN };
        close(up[0]);
        close(down[1]);

        try {
            Xapian::WritableDatabase db(db_path, Xapian::DB_CREATE_OR_OPEN);
            b = 1;

            if (write(up[1], &b, 1) != 1) {
                _exit(3);
            }

            (void)poll(&pfd, 1, 15000);
        } catch (...) {
            _exit(2);
        }

        _exit(0);
    }

    close(up[1]);
    close(down[0]);
    p->to_child = down[1];
    p->from_child = up[0];

    if (read(p->from_child, &b, 1) != 1 || b != 1) {
        int status = 0;
        close(p->to_child);
        close(p->from_child);
        (void)waitpid(p->pid, &status, 0);
        p->pid = -1;
        return -1;
    }

    return 0;
}

/*!
 * @brief Fork a peer that holds the Netatalk Xapian maintenance lock until
 *        released
 *
 * @param[out] p              filled with the peer's pid and control pipes
 * @param[in]  vol_state_dir  per-volume state directory
 * @returns 0 once the peer holds the maintenance lock, or -1 on failure
 */
extern "C" int xapian_peer_hold_maint_lock(struct xapian_peer *p,
                                           const char *vol_state_dir)
{
    int up[2];
    int down[2];
    char b = 0;

    if (p == nullptr || vol_state_dir == nullptr) {
        return -1;
    }

    if (pipe(up) < 0) {
        return -1;
    }

    if (pipe(down) < 0) {
        close(up[0]);
        close(up[1]);
        return -1;
    }

    p->pid = fork();

    if (p->pid < 0) {
        close(up[0]);
        close(up[1]);
        close(down[0]);
        close(down[1]);
        return -1;
    }

    if (p->pid == 0) {
        struct pollfd pfd = { .fd = down[0], .events = POLLIN };
        sl_xapian_lock_t lock = SL_XAPIAN_LOCK_INIT;
        char errbuf[256] = {0};
        close(up[0]);
        close(down[1]);

        if (sl_xapian_lock_try(vol_state_dir, &lock, errbuf,
                               sizeof(errbuf)) != SL_XAPIAN_OK) {
            _exit(2);
        }

        b = 1;

        if (write(up[1], &b, 1) != 1) {
            sl_xapian_lock_release(&lock);
            _exit(3);
        }

        (void)poll(&pfd, 1, 15000);
        sl_xapian_lock_release(&lock);
        _exit(0);
    }

    close(up[1]);
    close(down[0]);
    p->to_child = down[1];
    p->from_child = up[0];

    if (read(p->from_child, &b, 1) != 1 || b != 1) {
        int status = 0;
        close(p->to_child);
        close(p->from_child);
        (void)waitpid(p->pid, &status, 0);
        p->pid = -1;
        return -1;
    }

    return 0;
}

/*!
 * @brief Probe from a forked child whether the maintenance lock is currently
 *        free (1), contended (0), or errored (-1)
 *
 * @param[in] vol_state_dir  per-volume state directory
 * @returns 1 if free, 0 if held by another process, -1 on error
 */
extern "C" int xapian_peer_try_maint_lock(const char *vol_state_dir)
{
    int pfd[2];
    pid_t pid;
    int status = 0;
    char res = -1;

    if (vol_state_dir == nullptr || pipe(pfd) < 0) {
        return -1;
    }

    pid = fork();

    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    if (pid == 0) {
        sl_xapian_lock_t lock = SL_XAPIAN_LOCK_INIT;
        char errbuf[256] = {0};
        sl_xapian_status_t st;
        close(pfd[0]);
        st = sl_xapian_lock_try(vol_state_dir, &lock, errbuf, sizeof(errbuf));

        if (st == SL_XAPIAN_OK) {
            res = 1;
            sl_xapian_lock_release(&lock);
        } else if (st == SL_XAPIAN_BUSY) {
            res = 0;
        } else {
            res = -1;
        }

        (void)write(pfd[1], &res, 1);
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);

    if (read(pfd[0], &res, 1) != 1) {
        res = -1;
    }

    close(pfd[0]);
    (void)waitpid(pid, &status, 0);
    return (int)res;
}

/*!
 * @brief Release a held peer lock and reap the peer process
 *
 * @param[in,out] p  peer handle returned by xapian_peer_hold_writer()
 */
extern "C" void xapian_peer_release(struct xapian_peer *p)
{
    char b = 1;
    int status = 0;

    if (p == nullptr || p->pid <= 0) {
        return;
    }

    (void)write(p->to_child, &b, 1);
    close(p->to_child);
    close(p->from_child);
    (void)waitpid(p->pid, &status, 0);
    p->pid = -1;
}
