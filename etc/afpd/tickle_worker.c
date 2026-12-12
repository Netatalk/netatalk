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
 * @brief Tickle worker thread that tickles the client while one AFP command
 * holds the session's loop
 *
 * The loop runs the tickle timer only between commands.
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
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include <atalk/afp.h>
#include <atalk/dsi.h>
#include <atalk/logger.h>
#include <atalk/util.h>

#include "tickle_worker.h"

/* Dekker pair (seq_cst): main writes the socket or write_count only after it
 * stores tw_quiet = 0 and then sees tw_busy = 0 */
static atomic_uint tw_seq;   /*!< main's count of marked commands */
static atomic_int  tw_quiet; /*!< main's: 1 while a command is marked */
static atomic_int  tw_busy;  /*!< the worker's: 1 while it may write */

static DSI *tw_dsi;
static unsigned int tw_period;     /*!< seconds between looks */
static bool tw_started;
static bool tw_set;                /*!< main's plain copy of tw_quiet */
static bool tw_held;               /*!< an attention waits for the end */
static AFPUserBytes tw_held_flags;

/*!
 * @brief Tell whether a command reads, writes or closes the stream itself
 *
 * FPWrite, FPWriteExt and FPAddIcon come in a DSIWrite, which is never marked.
 *
 * @param[in] function  AFP command code
 * @returns true when it does
 */
static bool tw_touches_stream(uint8_t function)
{
    switch (function) {
    case AFP_READ:
    case AFP_READ_EXT:
    case AFP_LOGIN:
    case AFP_LOGINCONT:
    case AFP_LOGIN_EXT:
    case AFP_DISCTOLDSESS:
        return true;

    default:
        return false;
    }
}

/*!
 * @brief Send one DSITickle, if the session socket has room
 *
 * A writable socket takes all 16 bytes, so no tickle goes out in part.
 */
static void tw_send_tickle(void)
{
    struct pollfd room = { .fd = tw_dsi->socket, .events = POLLOUT };
    char block[DSI_BLOCKSIZ];
    ssize_t len;

    if (poll(&room, 1, 0) != 1 || !(room.revents & POLLOUT)) {
        return;
    }

    dsi_tickle_frame(tw_dsi, block);
    len = send(tw_dsi->socket, block, sizeof(block), 0);

    if (len > 0) {
        tw_dsi->write_count += len;
    }
}

/*!
 * @brief Run the tickle worker: tickle a marked command seen at two looks
 *
 * @param[in] arg  unused
 * @returns never
 */
static void *tw_main(void *arg _U_)
{
    sigset_t sigs;
    unsigned int last = 0;
    /* the asynchronous signals are the main thread's */
    sigfillset(&sigs);
    sigdelset(&sigs, SIGSEGV);
    sigdelset(&sigs, SIGBUS);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);
    fault_setup_thread();

    for (;;) {
        struct timespec left = { .tv_sec = tw_period };
        unsigned int seq;

        while (nanosleep(&left, &left) != 0 && errno == EINTR) {
            /* libc's id-change signal reaches this thread too */
        }

        seq = atomic_load_explicit(&tw_seq, memory_order_relaxed);

        /* the same marked command as at the previous look */
        if (seq == last
                && atomic_load_explicit(&tw_quiet, memory_order_acquire)) {
            atomic_store(&tw_busy, 1);

            if (atomic_load(&tw_quiet)
                    && atomic_load_explicit(&tw_seq,
                                            memory_order_relaxed) == seq) {
                tw_send_tickle();
            }

            atomic_store(&tw_busy, 0);
        }

        last = seq;
    }

    return NULL;
}

/*!
 * @brief Start the session's tickle worker
 *
 * @param[in] dsi        the session
 * @param[in] tickleval  seconds between the session timer's ticks
 */
void tw_init(DSI *dsi, int tickleval)
{
    pthread_t tid;
    int ret;
    tw_dsi = dsi;
    tw_period = tickleval >= 2 ? (unsigned int)tickleval * 2 / 3 : 1;
    ret = pthread_create(&tid, NULL, tw_main, NULL);

    if (ret != 0) {
        LOG(log_error, logtype_afpd, "tw_init: pthread_create: %s",
            strerror(ret));
        return;
    }

    pthread_detach(tid);
    tw_started = true;
}

/*!
 * @brief Mark the start of an AFP command for the tickle worker
 *
 * Main thread only.
 *
 * @param[in] function  AFP command code
 */
void tw_command_start(uint8_t function)
{
    unsigned int seq;

    if (!tw_started || tw_touches_stream(function)
            || (tw_dsi->flags & DSI_SLEEPING)) {
        return;
    }

    tw_set = true;
    seq = atomic_load_explicit(&tw_seq, memory_order_relaxed);
    atomic_store_explicit(&tw_seq, seq + 1, memory_order_relaxed);
    atomic_store_explicit(&tw_quiet, 1, memory_order_release);
}

/*!
 * @brief The session's attention hook: send an attention, or hold it to the
 *        end of a marked command, while only the worker may write the socket
 *
 * @param[in,out] dsi    the session's DSI
 * @param[in]     flags  AFP attention user bytes
 * @returns 1 for an attention held, else what dsi_attention() returns
 */
int tw_attention(void *dsi, AFPUserBytes flags)
{
    if (tw_set) {
        tw_held = true;
        tw_held_flags = flags;
        return 1;
    }

    return dsi_attention(dsi, flags);
}

/*!
 * @brief Mark the end of an AFP command and send the attention it held
 *
 * Main thread only, before its next stream read or write.
 */
void tw_command_end(void)
{
    if (!tw_set) {
        return;
    }

    tw_set = false;
    atomic_store(&tw_quiet, 0);

    while (atomic_load(&tw_busy)) {
        sched_yield();
    }

    if (tw_held) {
        tw_held = false;
        (void)dsi_attention(tw_dsi, tw_held_flags);
    }
}
