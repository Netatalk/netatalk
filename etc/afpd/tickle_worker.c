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
 * @brief Tickle thread that tickles the client while a slow disk operation
 * holds the session loop
 *
 * The session loop takes the tickle timer's tick only between commands.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include <atalk/dsi.h>
#include <atalk/logger.h>
#include <atalk/util.h>

#include "tickle_worker.h"

/* seconds between looks: with the settle, a tickle every 20 s, three inside a
 * Mac's 60 s timer */
#define TW_LOOK 18
/* seconds the flag stays on before a tickle, so a short operation gets none */
#define TW_SETTLE 2

/* main touches the socket, write_count, serverID or tw_cut only after it
 * stores tw_busy_tickle = 0, then sees tw_sending = 0; both need seq_cst */
static atomic_int tw_busy_tickle; /*!< main's: 1 while a slow operation runs */
static atomic_int tw_sending;     /*!< the thread's: 1 while it may send */
static ssize_t tw_cut;            /*!< the bytes a cut tickle's first send took */

static DSI *tw_dsi;               /*!< main's: set once the thread runs */

/*!
 * @brief Sleep for seconds, sleeping the rest after a signal
 *
 * @param[in] seconds  how long
 */
static void tw_sleep(int seconds)
{
    struct timespec left = { .tv_sec = seconds };

    while (nanosleep(&left, &left) != 0 && errno == EINTR) {
        /* libc's id-change signal reaches this thread too */
    }
}

/*!
 * @brief Send one DSITickle, if the session socket has room
 *
 * Once part of the frame is out, the rest waits for room as long as the
 * connection lasts: the client finds each frame from the one before it.
 *
 * @param[in,out] dsi  the session
 */
static void tw_send_tickle(DSI *dsi)
{
    struct pollfd room = { .fd = dsi->socket, .events = POLLOUT };
    char block[DSI_BLOCKSIZ];
    size_t sent = 0;
    ssize_t len;

    if (poll(&room, 1, 0) != 1 || !(room.revents & POLLOUT)) {
        return;
    }

    dsi_tickle_frame(dsi, block);

    while (sent < sizeof(block)) {
        len = send(dsi->socket, block + sent, sizeof(block) - sent, 0);

        if (len > 0) {
            if (sent == 0 && (size_t)len < sizeof(block)) {
                tw_cut = len;
            }

            sent += (size_t)len;
        } else if (sent == 0 || (errno != EAGAIN && errno != EINTR)) {
            break;
        } else {
            (void)poll(&room, 1, -1);
        }
    }

    dsi->write_count += sent;
}

/*!
 * @brief Run the tickle thread
 *
 * @param[in,out] arg  the session's DSI
 * @returns never
 */
static void *tw_main(void *arg)
{
    DSI *dsi = arg;
    fault_setup_thread();

    for (;;) {
        tw_sleep(TW_LOOK);

        if (!atomic_load(&tw_busy_tickle)) {
            continue;
        }

        tw_sleep(TW_SETTLE);
        atomic_store(&tw_sending, 1);

        if (atomic_load(&tw_busy_tickle)) {
            tw_send_tickle(dsi);
        }

        atomic_store(&tw_sending, 0);
    }

    return NULL;
}

/*!
 * @brief Start the session's tickle thread
 *
 * @param[in,out] dsi  the session, which the thread sends on
 */
void tw_init(DSI *dsi)
{
    sigset_t sigs;
    sigset_t old;
    pthread_t tid;
    int ret;
    /* the thread starts with the main thread's asynchronous signals blocked:
     * NetBSD can hand one to a new thread, which would block it unhandled */
    sigfillset(&sigs);
    sigdelset(&sigs, SIGSEGV);
    sigdelset(&sigs, SIGBUS);
    pthread_sigmask(SIG_BLOCK, &sigs, &old);
    ret = pthread_create(&tid, NULL, tw_main, dsi);
    pthread_sigmask(SIG_SETMASK, &old, NULL);

    if (ret != 0) {
        LOG(log_error, logtype_afpd, "tw_init: pthread_create: %s",
            strerror(ret));
        return;
    }

    pthread_detach(tid);
    tw_dsi = dsi;
}

/*!
 * @brief Turn the tickle on for a slow operation, unless the session sleeps
 *
 * Main thread only.
 */
void tw_busy_tickle_on(void)
{
    if (tw_dsi != NULL && !(tw_dsi->flags & DSI_SLEEPING)) {
        atomic_store(&tw_busy_tickle, 1);
    }
}

/*!
 * @brief Turn the tickle off, and return once no tickle is leaving
 *
 * Main thread only, before its next stream write; it logs a cut tickle.
 */
void tw_busy_tickle_off(void)
{
    atomic_store(&tw_busy_tickle, 0);

    while (atomic_load(&tw_sending)) {
        sched_yield();
    }

    /* the logger is the main thread's */
    if (tw_cut != 0) {
        LOG(log_warning, logtype_dsi,
            "Tickle delayed by TCP memory pressure: %zd of %d bytes sent at first. Increase TCP memory",
            tw_cut, DSI_BLOCKSIZ);
        tw_cut = 0;
    }
}
