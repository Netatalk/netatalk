/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1999 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 *
 * modified from main.c. this handles afp over tcp.
 */

/*!
 * @file
 * @brief AFP sessions over DSI: signal handling, session reconnects, and the
 * request loop
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <poll.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atalk/afp_util.h>
#include <atalk/compat.h>
#include <atalk/dsi.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/server_ipc.h>

#ifdef WITH_SPOTLIGHT
#include <atalk/spotlight.h>
#endif

#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/uuid.h>

#include "auth.h"
#include "dircache.h"
#include "pfd_cache.h"
#include "directory.h"
#include "fork.h"
#include "idle_worker.h"
#include "switch.h"
#include "tickle_worker.h"

#ifndef SOL_TCP
#define SOL_TCP IPPROTO_TCP
#endif

/*!
 * We generally pass this from afp_over_dsi to all afp_* funcs, so it should already be
 * available everywhere. Unfortunately some funcs (eg acltoownermode) need acces to it
 * but are deeply nested in the function chain with the caller already without acces to it.
 * Changing this would require adding a reference to the caller which itself might be
 * called in many places (eg acltoownermode is called from accessmode).
 * The only sane way out is providing a copy of it here:
 */
AFPObj *AFPobj = NULL;

typedef struct {
    uint16_t DSIreqID;
    uint8_t  AFPcommand;
    uint32_t result;
} rc_elem_t;

/*!
 * AFP replay cache:
 * - fix sized array
 * - indexed just by taking DSIreqID mod REPLAYCACHE_SIZE
 */
static rc_elem_t replaycache[REPLAYCACHE_SIZE];

/* requests refused for the frame kind that carried them */
static unsigned int misframed_requests = 0;

/*
 * Pending signal flags — set by async-signal-safe handlers,
 * processed in the main event loop.
 *
 * All signal handlers are kept minimal (set flag only) to avoid
 * calling non-async-signal-safe functions (malloc, syslog, LOG, etc.)
 * from signal context.  See POSIX.1-2017 §2.4.3.
 */
static volatile sig_atomic_t alarm_pending = 0;
static volatile sig_atomic_t transfer_pending = 0;
static volatile sig_atomic_t timedown_pending = 0;
static volatile sig_atomic_t getmesg_pending = 0;
/* Non-static: also checked by afp_disconnect() in auth.c */
volatile sig_atomic_t die_pending = 0;
/* sender of the last SIGTERM/SIGQUIT, 0 when unknown: a timer, or a kernel
 * that does not pass the sender */
static volatile sig_atomic_t die_sender = 0;
/* afp_dsi_die() is acting on a received signal, not an EXITERR_* code */
static bool die_signalled = false;
/* the master that started the session: once it exits the parent is init */
static pid_t session_master = 0;

/* The self-pipe that wakes poll() from a signal handler lives in
 * libatalk/util/sigpipe.c and is shared with the ASP transport. */

/*!
 * @brief Close a DSI session's volumes, log out, and log its statistics,
 * leaving its connection alone
 *
 * The IPC pipe and the descriptor socket close first, so the main process
 * hands the ending session no reconnect. A DSICloseSession closes its volumes
 * before this call: a reconnect handed to it meanwhile is lost.
 *
 * A session with a logout blocks its signals from the logout on, so a signal
 * from PAM cannot interrupt it. The signals a fault or a trap raises stay
 * deliverable: POSIX leaves the effect of a blocked fault signal undefined.
 *
 * @param[in,out] obj  session object
 */
void afp_dsi_end(AFPObj *obj)
{
    const DSI *dsi = obj->dsi;
    sigset_t sigs;
    /* no grant is live here: see iw_revoke_signal_safe() */
    iw_revoke_signal_safe();
    /* Log idle worker stats AFTER stop but BEFORE log_dircache_stat() */
    iw_log_stats();
    close(obj->ipc_fd);
    obj->ipc_fd = -1;
    close(obj->pass_fd);
    obj->pass_fd = -1;

    if (obj->hint_fd >= 0) {
        close(obj->hint_fd);
        obj->hint_fd = -1;
    }

    auth_switch_back(obj);
    close_all_vol(obj);

    if (obj->logout) {
        /* pam_close_session(), or what it calls, may signal its caller */
        sigfillset(&sigs);
        sigdelset(&sigs, SIGSEGV);
        sigdelset(&sigs, SIGBUS);
        sigdelset(&sigs, SIGFPE);
        sigdelset(&sigs, SIGILL);
        sigdelset(&sigs, SIGTRAP);
        pthread_sigmask(SIG_BLOCK, &sigs, NULL);
        auth_logout(obj);
    }

    /* Log TCP buffer sizes at session close (socket may already be closed
     * during disconnect path — check fd validity first) */
    if (dsi->socket >= 0) {
        int close_rcvbuf = 0, close_sndbuf = 0;
        socklen_t optlen = sizeof(int);
        getsockopt(dsi->socket, SOL_SOCKET, SO_RCVBUF, &close_rcvbuf, &optlen);
        optlen = sizeof(int);
        getsockopt(dsi->socket, SOL_SOCKET, SO_SNDBUF, &close_sndbuf, &optlen);
        LOG(log_info, logtype_dsi,
            "Session close TCP buffer sizes for \"%s\": "
            "rcvbuf=%d sndbuf=%d",
            obj->username, close_rcvbuf, close_sndbuf);
    }

    LOG(log_note, logtype_afpd,
        "AFP statistics: %.2f KB read, %.2f KB written via DSI",
        dsi->read_count / 1024.0, dsi->write_count / 1024.0);
    of_log_usage(log_info, "session close");
    log_dircache_stat();
    enumerate_log_stats();
    pfd_log_stats();
    pfd_shutdown();
    dircache_rfork_shutdown();
}

/*!
 * @brief End a DSI session and close its connection
 *
 * @param[in,out] obj  session object
 */
static void afp_dsi_close(AFPObj *obj)
{
    afp_dsi_end(obj);
    dsi_close(obj->dsi);
}

/*!
 * @brief Describe what made afp_dsi_die() run
 *
 * @param[in]  sig  the afp_dsi_die() argument
 * @param[out] buf  destination
 * @param[in]  len  size of @p buf
 *
 * @returns @p buf
 */
static const char *afp_dsi_die_cause(int sig, char *buf, size_t len)
{
    if (die_signalled && die_sender > 0) {
        snprintf(buf, len, "signal %d from pid %d, master %d", sig,
                 (int)die_sender, (int)session_master);
    } else if (die_signalled) {
        snprintf(buf, len, "signal %d, sender unknown, master %d", sig,
                 (int)session_master);
    } else {
        snprintf(buf, len, "exit code %d, euid %u", sig,
                 (unsigned int)geteuid());
    }

    return buf;
}

/*!
 * @brief End the AFP session and exit
 *
 * A disconnected session's close keeps the DSI, which alarm_handler() reads
 * until the exit.
 *
 * @param[in] sig  signal number, EXITERR_* code, or 0 for an end at a reload
 *                 or, from send_reply(), for a refused or failed login
 */
static void afp_dsi_die(int sig)
{
    const DSI *dsi = AFPobj->dsi;

    if (dsi->flags & DSI_DISCONNECTED) {
        char cause[64];
        LOG(log_note, logtype_afpd,
            "Disconnected session terminating: %s, idle %d tickles of %ds",
            afp_dsi_die_cause(sig, cause, sizeof(cause)), dsi->tickle,
            AFPobj->options.tickleval);
        of_log_usage(log_note, "disconnected exit");
        afp_dsi_end(AFPobj);
        exit(0);
    }

    if (dsi->flags & DSI_RECONINPROG) {
        LOG(log_note, logtype_afpd, "Reconnect-state session terminating");
    }

    dsi_attention(AFPobj->dsi, AFPATTN_SHUTDOWN);
    afp_dsi_close(AFPobj);

    if (sig) {
        char cause[64];
        LOG(log_info, logtype_afpd, "Connection terminated: %s",
            afp_dsi_die_cause(sig, cause, sizeof(cause)));
    }

    if (sig == SIGTERM || sig == SIGALRM) {
        exit(0);
    } else {
        exit(sig);
    }
}

/*!
 * @brief SIGURG handler that records a primary reconnect for the main loop
 *
 * @param[in] sig  unused
 */
static void afp_dsi_transfer_handler(int sig _U_)
{
    transfer_pending = 1;
    atalk_sigpipe_notify();
}

/*! @brief Close a reconnect pair's end and end the new session's wait on it */
static void end_takeover(int pair)
{
    /* the main process holds a copy, which a close alone would leave open */
    shutdown(pair, SHUT_RDWR);
    close(pair);
}

/*!
 * @brief Take over the connection of a reconnecting client after SIGURG
 *
 * The main process passes this session the DSI request ID and one end of a
 * pair; the new session, which holds the other end, sends the client's socket
 * over it. The session confirms the socket with a byte, on which the new one
 * ends, and answers the FPDisconnectOldSession on that socket.
 *
 * @param[in,out] obj  session object
 */
static void handle_transfer_session(AFPObj *obj)
{
    struct pollfd more = { .fd = obj->pass_fd, .events = POLLIN };
    uint16_t dsiID;
    char byte;
    int next;
    int pair = -1;
    int socket = -1;
    DSI *dsi = obj->dsi;
    LOG(log_debug, logtype_afpd,
        "handle_transfer_session: got SIGURG, trying to receive session");

    /* a client that reconnects again while the session is busy leaves several
     * takeovers: only the newest is still its connection */
    while ((next = ipc_passed(obj, IPC_PASS_TAKEOVER, &dsiID, false)) != -1) {
        if (pair != -1) {
            end_takeover(pair);
        }

        pair = next;

        if (poll(&more, 1, 0) != 1) {
            break;
        }
    }

    if (pair != -1) {
        /* the wait ends with the new session's send, shutdown or end, or with
         * a termination of this one */
        if (atalk_sigpipe_wait(pair, obj->ending) == 0
                && (socket = recv_fd(pair, &byte, 1, 0)) != -1) {
            /* before the client's answer: without the byte, the new session
             * answers the client itself */
            (void)send(pair, &byte, 1, MSG_DONTWAIT);
        }

        end_takeover(pair);
    }

    if (socket == -1) {
        LOG(log_note, logtype_afpd,
            "handle_transfer_session: no client socket received, session kept");
        /* the main process then closes its copy of an end not received here */
        ipc_child_state(obj, DSI_RUNNING);

        if (dsi->flags & DSI_SLEEPING) {
            ipc_child_state(obj, DSI_SLEEPING);
        }

        return;
    }

    LOG(log_debug, logtype_afpd, "handle_transfer_session: received socket fd: %i",
        socket);
    dsi->proto_close(dsi);
    dsi->socket = socket;
    dsi_cork_check(dsi);
    dsi->flags = DSI_RECONSOCKET;
    dsi->datalen = 0;
    dsi->eof = dsi->start = dsi->buffer;
    dsi->in_write = 0;
    /* ticks counted while the old connection was silent, and one a stalled
     * request left unserved, are not the new one's */
    dsi->tickle = 0;
    alarm_pending = 0;
    dsi->header.dsi_requestID = dsiID;
    dsi->header.dsi_command = DSIFUNC_CMD;

    /*
     * The session transfer happens in the middle of FPDisconnect old session, thus we
     * have to send the reply now.
     */
    if (!dsi_cmdreply(dsi, AFP_OK)) {
        LOG(log_error, logtype_afpd, "dsi_cmdreply: %s", strerror(errno));
        afp_dsi_close(obj);
        exit(EXITERR_CLNT);
    }

    LOG(log_note, logtype_afpd,
        "handle_transfer_session: successful primary reconnect");
    ipc_child_state(obj, DSI_RUNNING);
}

/* Forward declaration — defined after alarm_handler */
static void afp_dsi_die_handler(int sig, siginfo_t *si, void *uc);

/*!
 * @brief SIGUSR1 handler that records a shutdown notice for the main loop
 *
 * @param[in] sig  unused
 */
static void afp_dsi_timedown_handler(int sig _U_)
{
    timedown_pending = 1;
    atalk_sigpipe_notify();
}

/*!
 * @brief Announce a shutdown in 5 minutes to the DSI client after SIGUSR1
 *
 * The client gets a maintenance message and an attention that forbids a
 * reconnect. An attention that cannot go out now waits as down_request.
 * SIGALRM after 300 seconds then ends the session, and the session ignores
 * further SIGUSR1 signals.
 *
 * @param[in,out] obj  session object
 */
static void handle_timedown(AFPObj *obj)
{
    struct sigaction	sv;
    struct itimerval	it;
    DSI *dsi = obj->dsi;
    dsi->flags |= DSI_DIE;
    /* shutdown and don't reconnect. server going down in 5 minutes. */
    setmessage("The server is going down for maintenance.");

    if (dsi_attention(obj->dsi, AFPATTN_SHUTDOWN | AFPATTN_NORECONNECT |
                      AFPATTN_MESG | AFPATTN_TIME(5)) < 0) {
        dsi->down_request = 1;
    }

    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 0;
    it.it_value.tv_sec = 300;
    it.it_value.tv_usec = 0;

    if (setitimer(ITIMER_REAL, &it, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_timedown: setitimer: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    memset(&sv, 0, sizeof(sv));
    sv.sa_sigaction = afp_dsi_die_handler;
    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGHUP);
    sigaddset(&sv.sa_mask, SIGTERM);
    sv.sa_flags = SA_RESTART | SA_SIGINFO;

    if (sigaction(SIGALRM, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_timedown: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /* ignore myself */
    sv.sa_handler = SIG_IGN;
    sigemptyset(&sv.sa_mask);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR1, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_timedown: sigaction SIGUSR1: %s",
            strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }
}

/*!
 * SIGHUP: the main process reloaded afp.conf — async-signal-safe
 */
static volatile sig_atomic_t reload_request = 0;

/*!
 * @brief SIGHUP handler that asks the session to end once it is idle
 *
 * @param[in] sig  unused
 */
static void afp_dsi_reload(int sig _U_)
{
    reload_request = 1;
    atalk_sigpipe_notify();
}

/*!
 * SIGINT: enable max_debug LOGging — async-signal-safe
 */
static volatile sig_atomic_t debug_request = 0;

/*!
 * @brief SIGINT handler that requests a debug dump and a switch of the log
 * level
 *
 * The main loop then dumps the dircache and the UUID cache and toggles
 * maxdebug logging into a temporary file.
 *
 * @param[in] sig  unused
 */
static void afp_dsi_debug(int sig _U_)
{
    debug_request = 1;
    atalk_sigpipe_notify();
}

/*!
 * @brief SIGUSR2 handler that records a server message for the main loop
 *
 * @param[in] sig  unused
 */
static void afp_dsi_getmesg_handler(int sig _U_)
{
    getmesg_pending = 1;
    atalk_sigpipe_notify();
}

/*!
 * @brief Announce a server message to the DSI client after SIGUSR2
 *
 * The session sends a message attention and sets msg_request, so
 * pending_request loads the message from its file after the next request. A
 * refused attention leaves msg_request at 2, and pending_request sends it
 * again.
 *
 * @param[in,out] obj  session object
 */
static void handle_getmesg(AFPObj *obj)
{
    DSI *dsi = obj->dsi;
    dsi->msg_request = 1;

    if (dsi_attention(obj->dsi, AFPATTN_MESG | AFPATTN_TIME(5)) < 0) {
        dsi->msg_request = 2;
    }
}

/*!
 * @brief SIGTERM and SIGQUIT handler that records the signal and its sender for
 * the main loop
 *
 * The sender pid counts only for a signal from kill or sigqueue. macOS
 * reports kill with si_code 0. Any other source leaves the sender at 0.
 *
 * @param[in] sig  signal number
 * @param[in] si   signal information, or NULL
 * @param[in] uc   unused
 */
static void afp_dsi_die_handler(int sig, siginfo_t *si, void *uc _U_)
{
    /* kill() arrives as SI_USER, sigqueue() as SI_QUEUE, and on macOS kill()
     * as si_code 0 */
    die_sender = (si != NULL && (si->si_code == SI_USER || si->si_code == SI_QUEUE
                                 || si->si_code == 0))
                 ? (sig_atomic_t)si->si_pid : 0;
    die_pending = sig ? sig : -1;
    atalk_sigpipe_notify();
}

/*!
 * @brief SIGALRM handler that rearms the tickle timer and records the tick for
 * the main loop
 *
 * A library call to alarm can replace the interval timer, so each tick sets
 * it again from dsi->timer. The main loop runs handle_alarm for the tick.
 *
 * @param[in] sig  unused
 */
static void alarm_handler(int sig _U_)
{
    const DSI *dsi = AFPobj->dsi;
    /* we have to restart the timer because some libraries may use alarm() */
    setitimer(ITIMER_REAL, &dsi->timer, NULL);
    alarm_pending = 1;
    atalk_sigpipe_notify();
}

/*!
 * @brief Run one tick of the session timers after SIGALRM
 *
 * A tick after client traffic only clears DSI_DATA. Any other tick adds 1 to
 * the tickle count, and the session state picks the next step:
 *
 * - A sleeping session ends once the count passes the sleep option.
 * - A disconnected session without a login ends at once. Any other ends once
 *   the count passes the disconnected option.
 * - A running session disconnects once the count reaches the timeout option.
 * - Otherwise pollvoltime runs, and a tickle goes out unless it sent a
 *   volume change attention. A failed send disconnects the session.
 *
 * A session without a login ends wherever a session with one disconnects.
 *
 * @param[in,out] obj  session object
 */
static void handle_alarm(AFPObj *obj)
{
    int err;
    DSI *dsi = obj->dsi;

    /* we got some traffic from the client since the previous timer tick. */
    if (dsi->flags & DSI_DATA) {
        dsi->flags &= ~DSI_DATA;
        return;
    }

    dsi->tickle++;
    LOG(log_maxdebug, logtype_afpd,
        "alarm: tickles: %u, flags: %s|%s|%s|%s|%s|%s|%s|%s|%s",
        dsi->tickle,
        (dsi->flags & DSI_DATA) ?         "DSI_DATA" : "-",
        (dsi->flags & DSI_RUNNING) ?      "DSI_RUNNING" : "-",
        (dsi->flags & DSI_SLEEPING) ?     "DSI_SLEEPING" : "-",
        (dsi->flags & DSI_EXTSLEEP) ?     "DSI_EXTSLEEP" : "-",
        (dsi->flags & DSI_DISCONNECTED) ? "DSI_DISCONNECTED" : "-",
        (dsi->flags & DSI_DIE) ?          "DSI_DIE" : "-",
        (dsi->flags & DSI_NOREPLY) ?      "DSI_NOREPLY" : "-",
        (dsi->flags & DSI_RECONSOCKET) ?  "DSI_RECONSOCKET" : "-",
        (dsi->flags & DSI_RECONINPROG) ?  "DSI_RECONINPROG" : "-");

    if (dsi->flags & DSI_SLEEPING) {
        if (dsi->tickle > obj->options.sleep) {
            LOG(log_note, logtype_afpd, "afp_alarm: sleep time ended");
            afp_dsi_die(EXITERR_CLNT);
        }

        return;
    }

    if (dsi->flags & DSI_DISCONNECTED) {
        /* login() refuses uid 0 and sets obj->uid on success; euid 0 would
         * miss a server started without root, and the UAM's logout hook is
         * no mark since most UAMs register none */
        if (obj->uid == 0) {
            LOG(log_note, logtype_afpd,
                "afp_alarm: unauthenticated user, connection problem");
            afp_dsi_die(EXITERR_CLNT);
        }

        /* Checked once per tickle, so a disconnected session is reaped up to
         * one tickle interval (tickleval seconds) after its deadline. */
        if (dsi->tickle > obj->options.disconnected) {
            LOG(log_error, logtype_afpd, "afp_alarm: reconnect timer expired, goodbye");
            afp_dsi_die(EXITERR_CLNT);
        }

        return;
    }

    /* if we're in the midst of processing something, don't die. */
    if (dsi->tickle >= obj->options.timeout) {
        LOG(log_error, logtype_afpd,
            "afp_alarm: child timed out, entering disconnected state");

        if (dsi_disconnect(dsi) != 0) {
            afp_dsi_die(EXITERR_CLNT);
        }

        return;
    }

    if ((err = pollvoltime(obj)) == 0) {
        LOG(log_debug, logtype_afpd, "afp_alarm: sending DSI tickle");
        err = dsi_tickle(obj->dsi);
    }

    if (err <= 0) {
        if (obj->uid == 0) {
            LOG(log_note, logtype_afpd,
                "afp_alarm: unauthenticated user, connection problem");
            afp_dsi_die(EXITERR_CLNT);
        }

        LOG(log_error, logtype_afpd,
            "afp_alarm: connection problem, entering disconnected state");

        if (dsi_disconnect(dsi) != 0) {
            afp_dsi_die(EXITERR_CLNT);
        }
    }
}

#ifndef SA_NOCLDWAIT
/*!
 * @brief SIGCHLD handler that reaps one exited child
 *
 * @param[in] sig  unused
 */
static void child_handler(int sig _U_)
{
    wait(NULL);
}
#endif /* SA_NOCLDWAIT */

/*!
 * @brief Run the work of every signal that arrived since the last call
 *
 * Only the main loop calls it, never a signal handler. A termination signal
 * goes first and ends the session through afp_dsi_die, which does not return.
 * A primary reconnect comes next and returns at once. A reload then ends an
 * AFP 3 session that is idle and holds no open fork. The shutdown notice, the
 * server message, and the timer tick follow in that order.
 *
 * @param[in,out] obj  session object
 * @returns 1 after a primary reconnect or a failed one, so the caller restarts
 *          its outer loop, 0 otherwise
 */
static int process_deferred_signals(AFPObj *obj)
{
    /* Highest priority: die (SIGTERM/SIGQUIT/SIGALRM-after-timedown) */
    if (die_pending) {
        int sig = die_pending;
        die_pending = 0;
        die_signalled = true;
        afp_dsi_die(sig);
    }

    /* Primary reconnect (SIGURG) */
    if (transfer_pending) {
        transfer_pending = 0;
        iw_revoke();
        handle_transfer_session(obj);
        return 1;
    }

    /* Reload (SIGHUP): AFP 2 cannot reconnect, and a tick without a request
     * usually outlasts a copy's pause between files */
    struct pollfd request = { .fd = obj->dsi->socket, .events = POLLIN };

    if (reload_request && obj->afp_version >= 30 && !of_any_open()
            && obj->dsi->tickle > 0 && obj->dsi->start == obj->dsi->eof
            && poll(&request, 1, 0) == 0) {
        LOG(log_note, logtype_afpd,
            "afp.conf reloaded: session ends for the new settings");
        afp_dsi_die(0);
    }

    /* Server going down (SIGUSR1) */
    if (timedown_pending) {
        timedown_pending = 0;
        handle_timedown(obj);
    }

    /* Server message (SIGUSR2) */
    if (getmesg_pending) {
        getmesg_pending = 0;
        handle_getmesg(obj);
    }

    /* Tickle / timeout (SIGALRM) */
    if (alarm_pending) {
        alarm_pending = 0;
        handle_alarm(obj);
    }

    return 0;
}

/*!
 * @brief Send the attentions that signal work left pending and load a pending
 * server message
 *
 * The main loop calls it after each request. An attention fails while a reply
 * write is in progress, so handle_getmesg and handle_timedown leave
 * msg_request at 2 or down_request at 1 for this call. The call also loads a
 * pending message from its file through readmessage.
 *
 * @param[in,out] dsi  DSI session
 */
static void pending_request(DSI *dsi)
{
    /* send pending attention */

    /* read msg if any, it could be done in afp_getsrvrmesg */
    if (dsi->msg_request) {
        if (dsi->msg_request == 2) {
            /* didn't send it in signal handler */
            dsi_attention(AFPobj->dsi, AFPATTN_MESG | AFPATTN_TIME(5));
        }

        dsi->msg_request = 0;
        readmessage(AFPobj);
    }

    if (dsi->down_request) {
        dsi->down_request = 0;
        dsi_attention(AFPobj->dsi, AFPATTN_SHUTDOWN | AFPATTN_NORECONNECT |
                      AFPATTN_MESG | AFPATTN_TIME(5));
    }
}

/*!
 * @brief Log why the session is disconnecting and what it keeps meanwhile
 *
 * A disconnected session holds every fork and descriptor until the client
 * reconnects or the disconnect timer expires.
 *
 * @param[in] obj       AFP session
 * @param[in] rx_errno  errno of the failed receive, 0 at end of stream
 * @param[in] already   the session was disconnected before this receive
 */
static void afp_dsi_log_disconnect(const AFPObj *obj, int rx_errno,
                                   bool already)
{
    const char *cause;

    if (already) {
        cause = "already disconnected by a timeout or failed reply";
    } else if (rx_errno != 0 && rx_errno != EAGAIN && rx_errno != EWOULDBLOCK
               && rx_errno != EINTR) {
        /* the read loop retries those three, so one left over is no cause */
        cause = strerror(rx_errno);
    } else {
        cause = "end of stream or empty request";
    }

    LOG(log_note, logtype_afpd,
        "afp_over_dsi: session of \"%s\" disconnected: %s; kept up to %ds "
        "after the last request", obj->username, cause,
        obj->options.disconnected * obj->options.tickleval);
    of_log_usage(log_note, "disconnect");
}

/*!
 * @brief Install the signal handlers and start the tickle timer of a DSI
 * session
 *
 * Each handler runs with every signal blocked and only records its signal for
 * the main loop. The login code calls it again, because a PAM module may reset
 * the handlers or the timer. A failed install ends the session.
 *
 * - SIGHUP ends an AFP 3 session once it is idle and holds no open fork.
 * - SIGURG takes over a reconnecting client.
 * - SIGTERM and SIGQUIT end the session.
 * - SIGUSR1 announces a shutdown, and SIGUSR2 a server message.
 * - SIGINT toggles the debug log.
 * - SIGALRM drives the tickle timer, except in DEBUGGING builds.
 * - SIGCHLD: the kernel reaps children where SA_NOCLDWAIT exists, else a
 *   handler does.
 *
 * @param[in] obj  session object
 */
void afp_over_dsi_sighandlers(AFPObj *obj)
{
    DSI *dsi = (DSI *) obj->dsi;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigfillset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    /* install SIGHUP */
    action.sa_handler = afp_dsi_reload;

    if (sigaction(SIGHUP, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /* install SIGURG */
    action.sa_handler = afp_dsi_transfer_handler;

    if (sigaction(SIGURG, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /* install SIGTERM */
    action.sa_sigaction = afp_dsi_die_handler;
    action.sa_flags = SA_RESTART | SA_SIGINFO;

    if (sigaction(SIGTERM, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /* install SIGQUIT */
    action.sa_sigaction = afp_dsi_die_handler;

    if (sigaction(SIGQUIT, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /* SIGUSR2 - server message support */
    action.sa_flags = SA_RESTART;
    action.sa_handler = afp_dsi_getmesg_handler;

    if (sigaction(SIGUSR2, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /*  SIGUSR1 - set down in 5 minutes  */
    action.sa_handler = afp_dsi_timedown_handler;
    action.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR1, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

    /*  SIGINT - enable max_debug LOGging to /tmp/afpd.PID.XXXXXX */
    action.sa_handler = afp_dsi_debug;

    if (sigaction(SIGINT, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }

#ifndef DEBUGGING
    /* SIGALRM - tickle handler */
    action.sa_handler = alarm_handler;

    if ((sigaction(SIGALRM, &action, NULL) < 0) ||
            (setitimer(ITIMER_REAL, &dsi->timer, NULL) < 0)) {
        afp_dsi_die(EXITERR_SYS);
    }

#endif /* DEBUGGING */
    /* SIGCHLD: the notify scripts run in the background; with SA_NOCLDWAIT a
     * wait() in a handler would block while another script runs */
#ifdef SA_NOCLDWAIT
    action.sa_handler = SIG_DFL;
    action.sa_flags |= SA_NOCLDWAIT;
#else
    action.sa_handler = child_handler;
#endif

    if (sigaction(SIGCHLD, &action, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_over_dsi: sigaction: %s", strerror(errno));
        afp_dsi_die(EXITERR_SYS);
    }
}

/*!
 * @brief Tell whether an AFP command takes a payload, which a DSIWrite frame
 * carries
 *
 * @param[in] function  AFP command code
 * @returns true for FPWrite, FPWriteExt and FPAddIcon
 */
static bool afp_write_command(uint8_t function)
{
    return function == AFP_WRITE || function == AFP_WRITE_EXT
           || function == AFP_ADDICON;
}

/*!
 * @brief Serve the AFP requests of a DSI session until the session ends
 *
 * The call never returns. Setup installs the signal handlers, creates the
 * dircache, and starts the idle worker and, outside DEBUGGING builds, the
 * tickle thread. It then sets the TCP buffer sizes and TCP_NODELAY and opens
 * the signal pipe. Each pass of the loop runs 4 stages:
 *
 * 1. Run the deferred signal work. Buffered input goes straight on, and the
 *    disconnected and dying states after serving the cache hints; otherwise
 *    write the volume roots a marked second left due, then wait in poll for
 *    the client socket, the cache hint pipe, or the signal pipe, at most a
 *    second while a write is due. A request the due write's attention read
 *    ahead skips the wait.
 * 2. Receive a request and apply a pending debug toggle. A failed receive
 *    enters the disconnected state, which serves the deferred signal work and
 *    then waits on the signal pipe until a primary reconnect, a termination, a
 *    reload or the disconnect timer ends it.
 * 3. Run the request. A repeated DSI request ID with the same AFP command
 *    gets the stored result of the replay cache instead of a second run.
 *    DSICloseSession ends the session.
 * 4. Send the attentions that waited, load a pending server message, and send
 *    the queued FCE events.
 *
 * @param[in,out] obj  session object
 */
void afp_over_dsi(AFPObj *obj)
{
    DSI *dsi = (DSI *) obj->dsi;
    int rc_idx;
    int rx_errno;
    uint32_t err, cmd;
    uint8_t function;
    AFPobj = obj;
    session_master = getppid();
    obj->exit = afp_dsi_die;
    obj->reply = (int (*)(void *, int))dsi_cmdreply;
    obj->attention = (int (*)(void *, AFPUserBytes))dsi_attention;
    dsi->tickle = 0;
    /* a reconnect's hand-over ends a wait on the old connection */
    dsi->stop_wait = &transfer_pending;
    /* a termination cuts a reply's wait to a short grace for its client */
    dsi->ending = &die_pending;
    obj->ending = &die_pending;
    afp_over_dsi_sighandlers(obj);

    if (dircache_init(obj->options.dircachesize) != 0) {
        afp_dsi_die(EXITERR_SYS);
    }

    /* Start idle worker thread — failure is non-fatal (synchronous fallback) */
    (void)iw_init();
#ifndef DEBUGGING
    /* the tickle timer is off in DEBUGGING builds too */
    tw_init(dsi);
#endif /* DEBUGGING */

    /* set TCP snd/rcv buf */
    if (obj->options.tcp_rcvbuf) {
        if (setsockopt(dsi->socket,
                       SOL_SOCKET,
                       SO_RCVBUF,
                       &obj->options.tcp_rcvbuf,
                       sizeof(obj->options.tcp_rcvbuf)) != 0) {
            LOG(log_error, logtype_dsi, "afp_over_dsi: setsockopt(SO_RCVBUF): %s",
                strerror(errno));
        }
    }

    if (obj->options.tcp_sndbuf) {
        if (setsockopt(dsi->socket,
                       SOL_SOCKET,
                       SO_SNDBUF,
                       &obj->options.tcp_sndbuf,
                       sizeof(obj->options.tcp_sndbuf)) != 0) {
            LOG(log_error, logtype_dsi, "afp_over_dsi: setsockopt(SO_SNDBUF): %s",
                strerror(errno));
        }
    }

    /* Log TCP buffer sizes: configured vs actual (kernel may adjust) */
    {
        int actual_rcvbuf = 0, actual_sndbuf = 0;
        socklen_t optlen = sizeof(int);
        getsockopt(dsi->socket, SOL_SOCKET, SO_RCVBUF, &actual_rcvbuf, &optlen);
        optlen = sizeof(int);
        getsockopt(dsi->socket, SOL_SOCKET, SO_SNDBUF, &actual_sndbuf, &optlen);
        LOG(log_info, logtype_dsi,
            "Session start TCP buffer sizes: "
            "configured rcvbuf=%u sndbuf=%u, "
            "actual rcvbuf=%d sndbuf=%d",
            obj->options.tcp_rcvbuf, obj->options.tcp_sndbuf,
            actual_rcvbuf, actual_sndbuf);
    }
    dsi_cork_check(dsi);
    /* set TCP_NODELAY */
    int flag = 1;
    setsockopt(dsi->socket, SOL_TCP, TCP_NODELAY, &flag, sizeof(flag));
    ipc_child_state(obj, DSI_RUNNING);

    /* Initialise self-pipe for signal-to-mainloop notification */
    if (atalk_sigpipe_init() != 0) {
        /* Fatal — without the pipe, signals cannot wake poll() reliably */
        LOG(log_error, logtype_afpd, "afp_over_dsi: signal pipe: %s",
            strerror(errno));
        exit(EXITERR_SYS);
    }

    /* get stuck here until the end */
    while (1) {
        while (1) {
            /* [A0] Process deferred signals before any blocking I/O */
            if (process_deferred_signals(obj)) {
                goto restart_outer;
            }

            /* [A] DSI buffer check — skip poll if data buffered */
            if (dsi->start != dsi->eof) {
                break;                          /* NO idle — data ready */
            }

            /* [B] State check — disconnected/die bypass poll; sleeping must
             * still poll so deferred SIGURG reconnects can wake via self-pipe. */
            if (dsi->flags & (DSI_DISCONNECTED | DSI_DIE)) {
                if (obj->hint_fd >= 0) {
                    process_cache_hints(obj);
                }

                break;                          /* NO idle — special state */
            }

            /* [C] Setup poll fds — includes self-pipe for signal wake-up */
            struct pollfd pfds[3];
            int nfds = 0;
            pfds[nfds].fd = dsi->socket;
            pfds[nfds].events = POLLIN;
            nfds++;
            int hint_idx = -1;

            if (obj->hint_fd >= 0) {
                hint_idx = nfds;
                pfds[nfds].fd = obj->hint_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }

            int sigpipe_idx = nfds;
            pfds[nfds].fd = atalk_sigpipe_readfd();
            pfds[nfds].events = POLLIN;
            nfds++;
            /* write the volume roots a marked second left due; the wait
             * ends in time for the next */
            int due_ms = flushvoltime(obj);

            /* sending the due write's attention can read requests ahead */
            if (dsi->start != dsi->eof) {
                break;                          /* NO idle — data ready */
            }

            /* Grant the idle worker the poll window — only if work is
             * pending (iw_has_work); otherwise no grant and the paired
             * iw_revoke() is free. Main-loop context only. */
            iw_grant();
            /* [D] BLOCK IN POLL */
            int ret = poll(pfds, nfds, due_ms);
            /* WARNING: iw_revoke() must be called before ANY
             * break/continue after this point */
            iw_revoke();

            /* [E] poll error handling */
            if (ret < 0) {
                if (errno == EINTR) {
                    continue;
                }

                LOG(log_error, logtype_afpd, "afp_over_dsi: poll error: %s", strerror(errno));
                break;
            }

            /* [E1] Signal pipe — drain it and act on the signals.
             * Nothing can clear a bad self-pipe, and a POLLHUP/POLLNVAL/POLLERR
             * that no read consumes makes poll() return immediately for the rest
             * of the session, so the loop would spin with no way to be woken.
             * Socket-backed pipes can report EOF with POLLIN alone. */
            if ((pfds[sigpipe_idx].revents & (POLLNVAL | POLLERR | POLLHUP))
                    || ((pfds[sigpipe_idx].revents & POLLIN)
                        && atalk_sigpipe_drain() != 0)) {
                LOG(log_error, logtype_afpd,
                    "afp_over_dsi: signal pipe fd %d unusable, ending session",
                    atalk_sigpipe_readfd());
                afp_dsi_die(EXITERR_SYS);
            }

            if (pfds[sigpipe_idx].revents & POLLIN) {
                if (process_deferred_signals(obj)) {
                    goto restart_outer;
                }
            }

            /* [F] Hint pipe handling */
            if (hint_idx >= 0) {
                if (pfds[hint_idx].revents & POLLNVAL) {
                    LOG(log_error, logtype_afpd,
                        "afp_over_dsi: hint pipe fd %d invalid (POLLNVAL)", obj->hint_fd);
                    close(obj->hint_fd);
                    obj->hint_fd = -1;
                } else if (pfds[hint_idx].revents & (POLLIN | POLLHUP | POLLERR)) {
                    process_cache_hints(obj);
                }
            }

            /* [G] Socket error handling */
            if (pfds[0].revents & POLLNVAL) {
                LOG(log_error, logtype_afpd,
                    "afp_over_dsi: client socket fd %d invalid (POLLNVAL)", dsi->socket);
                break;
            }

            if (pfds[0].revents & (POLLHUP | POLLERR)) {
                LOG(log_debug, logtype_afpd,
                    "afp_over_dsi: client socket %s during idle wait",
                    (pfds[0].revents & POLLERR) ? "error" : "hangup");
                break;
            }

            /* [H] Client data ready */
            if (pfds[0].revents & POLLIN) {
                break;
            }

            /* [I] Only hint/signal pipe had data — loop back to poll() */
        }

        /* Blocking read on the network socket (now guaranteed to not block
         * when client data is available from poll()) */
        errno = 0;
        cmd = dsi_stream_receive(dsi);
        rx_errno = errno;

        if (cmd == 0) {
            /* cmd == 0 is the error condition */
            if (dsi->flags & DSI_RECONSOCKET) {
                /* we just got a reconnect so we immediately try again to receive on the new fd */
                dsi->flags &= ~DSI_RECONSOCKET;
                continue;
            }

            /* A deferred SIGURG may have arrived during dsi_stream_receive */
            if (transfer_pending) {
                transfer_pending = 0;
                iw_revoke();
                handle_transfer_session(obj);
                continue;
            }

            /* the client sometimes logs out (afp_logout) but doesn't close the DSI session */
            if (dsi->flags & DSI_AFP_LOGGED_OUT) {
                LOG(log_note, logtype_afpd,
                    "afp_over_dsi: client logged out, terminating DSI session");
                iw_shutdown();
                afp_dsi_close(obj);
                exit(0);
            }

            /* a session whose reconnect failed is kept for its open forks */
            if ((dsi->flags & DSI_RECONINPROG) && !of_any_open()) {
                LOG(log_note, logtype_afpd, "afp_over_dsi: failed reconnect");
                iw_shutdown();
                afp_dsi_close(obj);
                exit(0);
            }

            /* Some error on the client connection, enter disconnected state */
            bool already = (dsi->flags & DSI_DISCONNECTED) != 0;

            if (dsi_disconnect(dsi) != 0) {
                /* a session that never logged in is not kept */
                afp_dsi_die(EXITERR_CLNT);
            }

            afp_dsi_log_disconnect(obj, rx_errno, already);
            ipc_child_state(obj, DSI_DISCONNECTED);
            /* the failed read may have drained the wake-up of a signal
             * recorded while it waited, so the pending work comes first;
             * one recorded later wakes the poll through the pipe */
            struct pollfd wake = {
                .fd = atalk_sigpipe_readfd(), .events = POLLIN
            };

            while (dsi->flags & DSI_DISCONNECTED) {
                if (process_deferred_signals(obj)) {
                    break;
                }

                if (poll(&wake, 1, -1) == 1
                        && ((wake.revents & (POLLERR | POLLHUP | POLLNVAL))
                            || ((wake.revents & POLLIN)
                                && atalk_sigpipe_drain() != 0))) {
                    LOG(log_error, logtype_afpd,
                        "afp_over_dsi: signal pipe fd %d unusable, ending session", wake.fd);
                    afp_dsi_die(EXITERR_SYS);
                }
            }

            ipc_child_state(obj, DSI_RUNNING);
            /* continue receiving until disconnect timer expires
             * or a primary reconnect succeeds  */
            continue;
        }

        if (!(dsi->flags & DSI_EXTSLEEP) && (dsi->flags & DSI_SLEEPING)) {
            LOG(log_debug, logtype_afpd, "afp_over_dsi: got data, ending normal sleep");
            dsi->flags &= ~DSI_SLEEPING;
            dsi->tickle = 0;
            ipc_child_state(obj, DSI_RUNNING);
        }

        /* The first SIGINT enables debugging, the next restores the config */
        if (debug_request) {
            static int debugging = 0;
            debug_request = 0;
            dircache_dump();
            uuidcache_dump();

            if (debugging) {
                if (obj->options.logconfig) {
                    setuplog(obj->options.logconfig, obj->options.logfile,
                             obj->options.log_us_timestamp);
                } else {
                    setuplog("default:note", NULL, true);
                }

                debugging = 0;
            } else {
                char logstr[MAXPATHLEN + 1];
                debugging = 1;
                snprintf(logstr, sizeof(logstr) - 1, "%s/afpd.%u.XXXXXX", tmpdir(), obj->pid);
                log_hold_file();
                setuplog("default:maxdebug", logstr, true);
            }
        }

        dsi->flags |= DSI_DATA;
        dsi->tickle = 0;

        switch (cmd) {
        case DSIFUNC_CLOSE:
            LOG(log_debug, logtype_afpd, "DSI: close session request");
            iw_shutdown();
            /* while the IPC descriptor is open, for the forks' refresh
             * hints, as at an FPLogout */
            close_all_vol(obj);
            afp_dsi_close(obj);
            LOG(log_note, logtype_afpd, "done");
            exit(0);

        case DSIFUNC_TICKLE:
            /* thats no data in the sense we use it in alarm_handler */
            dsi->flags &= ~DSI_DATA;
            LOG(log_debug, logtype_afpd, "DSI: client tickle");

            /* timer is not every 30 seconds anymore, so we don't get killed on the client side. */
            if (dsi->flags & DSI_DIE) {
                dsi_tickle(dsi);
            }

            break;

        case DSIFUNC_CMD:
            function = (uint8_t) dsi->commands[0];
            /* AFP replay cache */
            rc_idx = dsi->clientID % REPLAYCACHE_SIZE;
            LOG(log_maxdebug, logtype_dsi, "DSI request ID: %u", dsi->clientID);

            if (replaycache[rc_idx].DSIreqID == dsi->clientID
                    && replaycache[rc_idx].AFPcommand == function) {
                LOG(log_note, logtype_afpd, "AFP Replay Cache match: id: %u / cmd: %s",
                    dsi->clientID, AfpNum2name(function));
                err = replaycache[rc_idx].result;
                /* the cache holds no reply data */
                dsi->datalen = 0;
                /* AFP replay cache end */
            } else if (afp_write_command(function)
                       && afp_switch[function] != NULL) {
                /* its payload would be the requests after it */
                if (log_backoff(&misframed_requests)) {
                    LOG(log_error, logtype_afpd,
                        "(command) write function %x, refusal %u", function,
                        misframed_requests);
                }

                dsi->datalen = 0;
                err = AFPERR_PARAM;
            } else {
                /* send off an afp command. in a couple cases, we take advantage
                 * of the fact that we're a stream-based protocol. */
                if (afp_switch[function]) {
                    dsi->datalen = DSI_DATASIZ;
                    dsi->flags |= DSI_RUNNING;
                    LOG(log_maxdebug, logtype_afpd, "<== Start AFP command: %s",
                        AfpNum2name(function));
                    AFP_AFPFUNC_START(function, (char *)AfpNum2name(function));
                    err = (*afp_switch[function])(obj,
                                                  (char *)dsi->commands, dsi->cmdlen,
                                                  (char *)&dsi->data, &dsi->datalen);
                    AFP_AFPFUNC_DONE(function, (char *)AfpNum2name(function));
                    LOG(log_maxdebug, logtype_afpd, "==> Finished AFP command: %s -> %s",
                        AfpNum2name(function), AfpErr2name(err));

                    if (!iw_is_active()) {
                        dir_free_invalid_q();
                    }

                    dsi->flags &= ~DSI_RUNNING;
                    /* Add result to the AFP replay cache. A streamed read
                     * takes its slot with command 0, which no request
                     * matches: its replay reads again, and no older entry of
                     * the slot outlives it. */
                    replaycache[rc_idx].DSIreqID = dsi->clientID;

                    if (dsi->flags & DSI_NOREPLY) {
                        replaycache[rc_idx].AFPcommand = 0;
                    } else {
                        replaycache[rc_idx].AFPcommand = function;
                    }

                    replaycache[rc_idx].result = err;
                } else {
                    LOG(log_maxdebug, logtype_afpd, "bad function %X", function);
                    dsi->datalen = 0;
                    err = AFPERR_NOOP;
                }
            }

            /* single shot toggle that gets set by dsi_readinit. */
            if (dsi->flags & DSI_NOREPLY) {
                dsi->flags &= ~DSI_NOREPLY;

                /* a streamed reply that broke off: nothing may follow it on
                 * its connection, which a disconnected session has closed */
                if (dsi->in_write && !(dsi->flags & DSI_DISCONNECTED)) {
                    afp_dsi_die(EXITERR_CLNT);
                }

                break;
            } else if (!dsi_cmdreply(dsi, err)) {
                LOG(log_error, logtype_afpd, "dsi_cmdreply(%d): %s", dsi->socket,
                    strerror(errno));

                if (dsi_disconnect(dsi) != 0) {
                    afp_dsi_die(EXITERR_CLNT);
                }
            }

            break;

        case DSIFUNC_WRITE: /* FPWrite, FPWriteExt and FPAddIcon */
            function = (uint8_t) dsi->commands[0];

            if (afp_write_command(function) && afp_switch[function] != NULL) {
                dsi->datalen = DSI_DATASIZ;
                dsi->flags |= DSI_RUNNING;
                LOG(log_maxdebug, logtype_afpd, "<== Start AFP command: %s",
                    AfpNum2name(function));
                AFP_AFPFUNC_START(function, (char *)AfpNum2name(function));
                err = (*afp_switch[function])(obj,
                                              (char *)dsi->commands, dsi->cmdlen,
                                              (char *)&dsi->data, &dsi->datalen);
                AFP_AFPFUNC_DONE(function, (char *)AfpNum2name(function));
                LOG(log_maxdebug, logtype_afpd, "==> Finished AFP command: %s -> %s",
                    AfpNum2name(function), AfpErr2name(err));
                dsi->flags &= ~DSI_RUNNING;
            } else {
                /* nothing else reads the payload, which goes before the
                 * reply */
                if (log_backoff(&misframed_requests)) {
                    LOG(log_error, logtype_afpd,
                        "(write) bad function %x, refusal %u", function,
                        misframed_requests);
                }

                dsi_writedrain(dsi);
                dsi->datalen = 0;
                err = afp_switch[function] != NULL ? AFPERR_PARAM : AFPERR_NOOP; //NOSONAR csecurity:S9340: function is a uint8_t and every switch table holds 256 entries
            }

            /* a payload whose client fell silent left the session
             * disconnected, with no connection to reply on */
            if (!(dsi->flags & DSI_DISCONNECTED) && !dsi_wrtreply(dsi, err)) {
                LOG(log_error, logtype_afpd, "dsi_wrtreply: %s", strerror(errno));

                if (dsi_disconnect(dsi) != 0) {
                    afp_dsi_die(EXITERR_CLNT);
                }
            }

            break;

        case DSIFUNC_ATTN: /* attention replies */
            break;

        /* error. this usually implies a mismatch of some kind
         * between server and client; dsi_stream_receive() has read the
         * frame's payload with its header, so nothing is left to flush */
        default:
            LOG(log_info, logtype_afpd, "afp_dsi: spurious command %d", cmd);
            break;
        }

        pending_request(dsi);
#ifdef WITH_FCE
        fce_pending_events(obj);
#endif /* WITH_FCE */
restart_outer:
        ;
    }
}
