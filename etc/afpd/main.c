/*
 * Copyright (C) 2025-2026 Andy Lemin (andylemin)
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
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief The master afpd: startup, listeners, session children, and shutdown
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/atp.h>
#include <atalk/asp.h>
#include <atalk/cnid.h>
#include <atalk/compat.h>
#include <atalk/dsi.h>
#include <atalk/errchk.h>
#include <atalk/globals.h>
#include <atalk/iniparser_util.h>
#include <atalk/logger.h>
#include <atalk/nbp.h>
#include <atalk/netatalk_conf.h>
#include <atalk/server_child.h>
#include <atalk/server_ipc.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "afp_config.h"
#include "afpstats.h"
#include "fork.h"
#ifdef HAVE_PAM
#include "passwd_service.h"
#endif
#include "status.h"
#include "uam_auth.h"
#ifdef SPOTLIGHT_BACKEND_XAPIAN
#include "etc/spotlight/sl_backends.h"
#endif

#define ASEV_THRESHHOLD 10

unsigned char nologin = 0;

static AFPObj dsi_obj;
static AFPObj asp_obj;
static server_child_t *server_children;
static sig_atomic_t reloadconfig = 0;
static sig_atomic_t gotsigchld = 0;
static struct asev *asev;
static int afpstats_listen_fd = -1;

static afp_child_t *dsi_start(AFPObj *obj, DSI *dsi,
                              server_child_t *server_children);
static afp_child_t *asp_start(AFPObj *obj, server_child_t *server_children);
static void asp_cleanup(const AFPObj *obj);

/*!
 * @brief Exit the master afpd
 *
 * @param[in] ret  exit status
 */
static void afp_exit(int ret)
{
    exit(ret);
}

#ifdef SPOTLIGHT_BACKEND_XAPIAN
/*!
 * @brief Whether an afp.conf section names the xapian Spotlight backend
 *
 * @param[in] config  the parsed afp.conf
 * @returns true when one does
 */
static bool names_xapian(INIPARSER_DICTIONARY *config)
{
    for (int i = 0; i < iniparser_getnsec(config); i++) {
        const char *backend = INIPARSER_GETSTR(config,
                                               iniparser_getsecname(config, i),
                                               "spotlight backend", NULL);

        if (backend != NULL && strcasecmp(backend, "xapian") == 0) {
            return true;
        }
    }

    return false;
}
#endif

#ifdef HAVE_PAM
/*!
 * @brief Offer sessions the password service when 'set password' is on
 *
 * The parse turns set password off under force user.
 *
 * @param[in] obj  the master's DSI object
 */
static void offer_password_service(const AFPObj *obj)
{
    server_children->servch_changepw = (obj->options.passwdbits & PASSWD_SET)
                                       ? pwsrv_start : NULL; //NOSONAR c:S936: a function's name is its address
}
#endif

/*!
 * @brief Make the shared state that sessions, with a user's ids, cannot make
 *
 * The volume load changes the flags and the dircache validation frequency;
 * both go back once the volumes unload, and each session loads its own.
 *
 * @param[in,out] obj  the master's DSI object
 */
static void prepare_volume_state(AFPObj *obj)
{
    const int flags = obj->options.flags;
    const int validation_freq = obj->options.dircache_validation_freq;

    if (geteuid() != 0) {
        /* a single-user server serves private volumes alone */
        if (!(flags & OPTION_SINGLEUSER)) {
            LOG(log_warning, logtype_afpd,
                "afpd runs without root, which a shared volume's state needs; "
                "sessions refuse every shared volume: start afpd as root, or "
                "set 'private' and 'volume uuid' on each volume");
        }

        return;
    }

    if (load_afp_conf_vols(obj, LV_ALL | LV_PARSED) == 0) {
        for (const struct vol *vol = getvolumes(); vol; vol = vol->v_next) {
            (void)cnid_prepare(vol);
        }
    }

    uuid_file_prepare(obj);
#ifdef SPOTLIGHT_BACKEND_XAPIAN
    char errbuf[512];

    if (names_xapian(obj->iniconfig)
            && sl_xapian_state_dirs(SL_XAPIAN_STATE_ROOT, true,
                                    obj->options.netatalk_gid, errbuf,
                                    sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: can't prepare the state directory: %s", errbuf);
    }

#endif
    unload_volumes(obj);
    obj->options.flags = flags;
    obj->options.dircache_validation_freq = validation_freq;
}

/*!
 * @brief Allocate the event set of the master afpd and add the listening
 * sockets
 *
 * Each call allocates a new set that keeps the entries of the set it
 * replaces, on a reload the sessions' IPC pipes and the stats socket, with
 * room for the connection limit, every DSI listener, and ASEV_THRESHHOLD more
 * descriptors.
 *
 * @param[in] dsiconfig  server object with the DSI listeners
 * @param[in] aspconfig  server object with the ASP socket
 * @returns true, or false when the allocation or an add fails
 */
static bool init_listening_sockets(const AFPObj *dsiconfig,
                                   const AFPObj *aspconfig)
{
    struct asev *renewed;
    DSI *dsi;
    int numlisteners;

    for (numlisteners = 0, dsi = dsiconfig->dsi; dsi; dsi = dsi->next) {
        numlisteners++;
    }

    renewed = asev_renew(asev, dsiconfig->options.connections + numlisteners +
                         ASEV_THRESHHOLD);

    if (renewed == NULL) {
        return false;
    }

    asev = renewed;

    for (dsi = dsiconfig->dsi; dsi; dsi = dsi->next) {
        if (!(asev_add_fd(asev, dsi->serversock, LISTEN_FD, dsi, AFPPROTO_DSI))) {
            return false;
        }
    }

#ifndef NO_DDP

    if (!(asev_add_fd(asev, aspconfig->fd, LISTEN_FD, 0, AFPPROTO_ASP))) {
        return false;
    }

#endif /* no afp/asp */
    return true;
}

/*!
 * @brief Remove the listening sockets from the event set of the master afpd
 *
 * A configuration reload calls it before the listeners close. The ASP socket
 * leaves only when aspconfig has one.
 *
 * @param[in] dsiconfig  server object with the DSI listeners
 * @param[in] aspconfig  server object with the ASP socket
 * @returns true, or false when a removal fails
 */
static bool reset_listening_sockets(const AFPObj *dsiconfig,
                                    const AFPObj *aspconfig)
{
    const DSI *dsi;

    for (dsi = dsiconfig->dsi; dsi; dsi = dsi->next) {
        if (!(asev_del_fd(asev, dsi->serversock))) {
            return false;
        }
    }

#ifndef NO_DDP

    /* only attempt to reset asp socket if we have one */
    if (aspconfig->fd) {
        if (!(asev_del_fd(asev, aspconfig->fd))) {
            return false;
        }
    }

#endif /* no afp/asp */
    return true;
}

/*!
 * @brief End the master's sessions and remove its stats socket before it exits
 */
static void afp_end_sessions(void)
{
    if (server_children) {
        server_child_kill(server_children, SIGTERM);
    }

#ifndef NO_DDP

    if (asp_obj.handle) {
        asp_cleanup(&asp_obj);
    }

#endif /* ! NO_DDP */

    if (afpstats_listen_fd >= 0) {
        unlink(_PATH_STATEDIR "afpstats.sock");
    }
}

/*!
 * @brief Signal handler of the master afpd
 *
 * SIGTERM and SIGQUIT end every session, AppleTalk's too, and exit. SIGHUP
 * and SIGCHLD only set flags for the main loop.
 *
 * @param[in] sig  signal number
 */
static void afp_goaway(int sig)
{
    switch (sig) {
    case SIGTERM:
    case SIGQUIT:
        LOG(log_note, logtype_afpd, "AFP Server shutting down");
        afp_end_sessions();
        _exit(0);

    case SIGUSR1 :
        nologin++;
        auth_unload();
        LOG(log_info, logtype_afpd, "disallowing logins");

        if (server_children) {
            server_child_kill(server_children, sig);
        }

        break;

    case SIGHUP :
        /* w/ a configuration file, we can force a re-read if we want */
        reloadconfig = 1;
        break;

    case SIGCHLD:
        /* w/ a configuration file, we can force a re-read if we want */
        gotsigchld = 1;
        break;

    default :
        LOG(log_error, logtype_afpd, "afp_goaway: bad signal");
    }

    return;
}

/* the child preparing the latest reload's state, or 0 */
static pid_t preparing;

/*!
 * @brief Prepare a reload's shared state in a child of the master
 *
 * A stalled volume root holds the child, not the master's loop. The sessions
 * get SIGHUP once the child ends; see child_handler().
 *
 * @param[in] obj  the master's DSI object, with the reloaded parse
 */
static void prepare_reload_state(AFPObj *obj)
{
    static const int caught[] = {
        SIGALRM, SIGCHLD, SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGUSR1
    };
    const pid_t pid = fork();
    sigset_t none;

    if (pid == 0) {
        for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); i++) {
            signal(caught[i], SIG_DFL);
        }

        sigemptyset(&none);
        pthread_sigmask(SIG_SETMASK, &none, NULL);
        /* a child that stalls keeps no session's channel, nor a listener a
         * restarted master would bind */
        server_child_free(server_children);
        server_children = NULL;

        for (DSI *dsi = dsi_obj.dsi; dsi != NULL; dsi = dsi->next) {
            if (dsi->serversock >= 0) {
                close(dsi->serversock);
            }
        }

        if (afpstats_listen_fd >= 0) {
            close(afpstats_listen_fd);
        }

#ifndef NO_DDP

        if (asp_obj.handle) {
            configfree(&asp_obj, NULL);
        }

#endif
        prepare_volume_state(obj);
        _exit(0);
    }

    if (pid > 0) {
        preparing = pid;
        return;
    }

    LOG(log_error, logtype_afpd, "reload: fork: %s; the master prepares the "
                                 "volumes' state itself", strerror(errno));
    prepare_volume_state(obj);

    if (server_children) {
        server_child_kill(server_children, SIGHUP);
    }
}

/*!
 * @brief Reap every exited child of the master afpd
 *
 * The master ends a stopped password helper, and sends the sessions SIGHUP
 * once the latest reload's preparing child ends.
 */
static void child_handler(void)
{
    int fd;
    int status;
    pid_t pid;
#ifndef WAIT_ANY
#define WAIT_ANY (-1)
#endif /* ! WAIT_ANY */

    while ((pid = waitpid(WAIT_ANY, &status, WNOHANG | WUNTRACED)) > 0) {
        if (WIFSTOPPED(status)) {
            if (server_children) {
                server_child_helper_stopped(server_children, pid);
            }

            continue;
        }

        if (pid == preparing) {
            preparing = 0;

            if (server_children) {
                server_child_kill(server_children, SIGHUP);
            }
        }

        if (WIFEXITED(status)) {
            if (WEXITSTATUS(status)) {
                LOG(log_info, logtype_afpd, "child[%d]: exited %d", pid, WEXITSTATUS(status));
            } else {
                LOG(log_info, logtype_afpd, "child[%d]: done", pid);
            }
        } else {
            if (WIFSIGNALED(status)) {
                LOG(log_info, logtype_afpd, "child[%d]: killed by signal %d", pid,
                    WTERMSIG(status));
            } else {
                LOG(log_info, logtype_afpd, "child[%d]: died", pid);
            }
        }

        fd = server_child_remove(server_children, pid);

        if (fd == -1) {
            server_child_helper_done(server_children, pid);
            continue;
        }

        if (!(asev_del_fd(asev, fd))) {
            LOG(log_error, logtype_afpd, "child[%d]: asev_del_fd: %d", pid, fd);
        }
    }
}

/*!
 * @brief Raise RLIMIT_NOFILE toward a target, probing down on rejection
 *
 * Requests @p target and, if the kernel refuses it with EINVAL/EPERM,
 * binary-searches for the largest acceptable value. The realised soft limit is
 * delivered via @p out (not the return value) so RLIM_INFINITY is never
 * confused with the -1 error sentinel. The caller guarantees the current soft
 * limit is finite and below @p target.
 *
 * @param[in] who      caller label for log messages
 * @param[in] target   desired soft (and, if lower, hard) limit
 * @param[out] out      realised soft limit after the attempt
 * @return 0 on success, -1 only if the current limit cannot be read
 */
static int raise_nofile_to(const char *who, rlim_t target, rlim_t *out)
{
    struct rlimit rlim;

    if (getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
        LOG(log_warning, logtype_afpd, "%s: getrlimit(RLIMIT_NOFILE): %s",
            who, strerror(errno));
        return -1;
    }

    rlim_t lo = rlim.rlim_cur;             /* known-good floor (finite, < target) */
    struct rlimit t = rlim;
    t.rlim_cur = target;

    if (t.rlim_max != RLIM_INFINITY && t.rlim_max < target) {
        t.rlim_max = target;
    }

    if (setrlimit(RLIMIT_NOFILE, &t) != 0) {
        if (errno == EINVAL || errno == EPERM) {
            /* Kernel refused the target: search the largest acceptable value. */
            rlim_t hi = target;

            while (lo + 1 < hi) {
                rlim_t mid = lo + (hi - lo) / 2;
                t = rlim;
                t.rlim_cur = mid;

                if (t.rlim_max != RLIM_INFINITY && t.rlim_max < mid) {
                    t.rlim_max = mid;
                }

                if (setrlimit(RLIMIT_NOFILE, &t) == 0) {
                    lo = mid;              /* accepted: raise the floor */
                } else if (errno == EINVAL || errno == EPERM) {
                    hi = mid;              /* rejected: lower the ceiling */
                } else {
                    LOG(log_warning, logtype_afpd,
                        "%s: setrlimit(RLIMIT_NOFILE, %ju): %s",
                        who, (uintmax_t)mid, strerror(errno));
                    break;
                }
            }
        } else {
            LOG(log_warning, logtype_afpd, "%s: setrlimit(RLIMIT_NOFILE, %ju): %s",
                who, (uintmax_t)target, strerror(errno));
        }
    }

    /* Re-read the realised value rather than trusting the search. */
    if (getrlimit(RLIMIT_NOFILE, &rlim) == 0) {
        *out = rlim.rlim_cur;
    } else {
        *out = lo;
    }

    return 0;
}

/*!
 * @brief Raise the descriptor limit of the master afpd toward RLIM_MAX
 *
 * An unlimited soft limit, or one at RLIM_MAX already, stays. A result under
 * RLIM_MAX logs a warning, because the fork table then holds half the limit.
 *
 * @returns 0, or -1 when getrlimit fails
 */
static int setlimits(void)
{
    struct rlimit rlim;
    rlim_t got;

    if (getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
        LOG(log_warning, logtype_afpd, "setlimits: getrlimit(RLIMIT_NOFILE): %s",
            strerror(errno));
        return -1;
    }

    /* Already unlimited or at/above target: nothing to raise. */
    if (rlim.rlim_cur == RLIM_INFINITY || rlim.rlim_cur >= (rlim_t)RLIM_MAX) {
        got = rlim.rlim_cur;
    } else if (raise_nofile_to("setlimits", (rlim_t)RLIM_MAX, &got) != 0) {
        return -1;
    }

    LOG(log_info, logtype_afpd,
        "setlimits: RLIMIT_NOFILE realised soft limit %ju (target %d)",
        (uintmax_t)got, RLIM_MAX);

    /* Below target -> of_alloc() sizes the refnum table to got/2. */
    if (got != RLIM_INFINITY && got < (rlim_t)RLIM_MAX) {
        LOG(log_warning, logtype_afpd,
            "setlimits: RLIMIT_NOFILE %ju is below the desired %d; open-fork "
            "capacity is reduced (table sized to ~%ju forks). Raise the "
            "process NOFILE limit (e.g. kern.maxfilesperproc / limits.conf).",
            (uintmax_t)got, RLIM_MAX, (uintmax_t)(got / 2));
    }

    return 0;
}

/*!
 * @brief Run the master afpd: read the configuration, open the listeners, and
 * start a session per connection
 *
 * Startup parses the command line and afp.conf, daemonizes without -d, and
 * ignores SIGPIPE and SIGXFSZ. The afp_goaway handler takes SIGCHLD, SIGUSR1,
 * SIGHUP, SIGTERM, and SIGQUIT. The master then opens the listeners and the
 * afpstats socket and raises the descriptor limit. Each loop pass runs 5
 * steps:
 *
 * 1. Reap exited children after SIGCHLD.
 * 2. Retry poll after EINTR unless a reload is due; leave on another error.
 * 3. Reload the configuration after SIGHUP, and prepare its state in a child.
 * 4. Fork a session for each new connection, read the IPC messages of the
 *    sessions, and answer afpstats clients.
 * 5. Pass buffered cache hints to the sessions once 50 ms passed or the
 *    buffer filled.
 *
 * @param[in] ac  argument count
 * @param[in] av  argument vector
 * @returns 0 after a poll error other than EINTR
 */
int main(int ac, char **av)
{
    struct sigaction	sv;
    sigset_t            sigs;
    int                 ret;
    /* Parse argv args and initialize default options */
    afp_options_parse_cmdline(&dsi_obj, ac, av);

    if (!(dsi_obj.cmdlineflags & OPTION_DEBUG) && (daemonize() != 0)) {
        exit(EXITERR_SYS);
    }

    /* Log SIGBUS/SIGSEGV SBT */
    fault_setup(NULL);

    if (afp_config_parse(&dsi_obj, "afpd") != 0) {
        afp_exit(EXITERR_CONF);
    }

    /* Save the user's current umask */
    dsi_obj.options.save_mask = umask(dsi_obj.options.umask);

    /* install child handler for asp and dsi. we do this before afp_goaway
     * as afp_goaway references stuff from here.
     * XXX: this should really be setup after the initial connections. */
    if (!(server_children = server_child_alloc(dsi_obj.options.connections))) {
        LOG(log_error, logtype_afpd, "main: server_child alloc: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

#ifdef HAVE_PAM
    offer_password_service(&dsi_obj);
#endif
#ifndef NO_DDP

    /* initialize appletalk protocol support if enabled */
    if (dsi_obj.options.flags & OPTION_DDP) {
        afp_options_parse_cmdline(&asp_obj, ac, av);
        asp_obj.proto = AFPPROTO_ASP;

        if (afp_config_parse(&asp_obj, "afpd") != 0) {
            afp_exit(EXITERR_CONF);
        }
    }

#endif /* no afp/asp */
    sigemptyset(&sigs);
    pthread_sigmask(SIG_SETMASK, &sigs, NULL);
    memset(&sv, 0, sizeof(sv));
    /* linux at least up to 2.4.22 send a SIGXFZ for vfat fs,
       even if the file is open with O_LARGEFILE ! */
#ifdef SIGXFSZ
    sv.sa_handler = SIG_IGN;
    sigemptyset(&sv.sa_mask);

    if (sigaction(SIGXFSZ, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

#endif
    sv.sa_handler = SIG_IGN;
    sigemptyset(&sv.sa_mask);

    if (sigaction(SIGPIPE, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    sv.sa_handler = afp_goaway; /* handler for all sigs */
    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGALRM);
    sigaddset(&sv.sa_mask, SIGHUP);
    sigaddset(&sv.sa_mask, SIGTERM);
    sigaddset(&sv.sa_mask, SIGUSR1);
    sigaddset(&sv.sa_mask, SIGQUIT);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGCHLD, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGALRM);
    sigaddset(&sv.sa_mask, SIGTERM);
    sigaddset(&sv.sa_mask, SIGHUP);
    sigaddset(&sv.sa_mask, SIGCHLD);
    sigaddset(&sv.sa_mask, SIGQUIT);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR1, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGALRM);
    sigaddset(&sv.sa_mask, SIGTERM);
    sigaddset(&sv.sa_mask, SIGUSR1);
    sigaddset(&sv.sa_mask, SIGCHLD);
    sigaddset(&sv.sa_mask, SIGQUIT);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGHUP, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGALRM);
    sigaddset(&sv.sa_mask, SIGHUP);
    sigaddset(&sv.sa_mask, SIGUSR1);
    sigaddset(&sv.sa_mask, SIGCHLD);
    sigaddset(&sv.sa_mask, SIGQUIT);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGTERM, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    sigemptyset(&sv.sa_mask);
    sigaddset(&sv.sa_mask, SIGALRM);
    sigaddset(&sv.sa_mask, SIGHUP);
    sigaddset(&sv.sa_mask, SIGUSR1);
    sigaddset(&sv.sa_mask, SIGCHLD);
    sigaddset(&sv.sa_mask, SIGTERM);
    sv.sa_flags = SA_RESTART;

    if (sigaction(SIGQUIT, &sv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "main: sigaction: %s", strerror(errno));
        afp_exit(EXITERR_SYS);
    }

    /* afp.conf:  not in config file: lockfile, configfile
     *            preference: command-line provides defaults.
     *                        config file over-writes defaults.
     *
     * we also need to make sure that killing afpd during startup
     * won't leave any lingering registered names around.
     */
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGALRM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGUSR1);
    sigaddset(&sigs, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);

    if (configinit(&dsi_obj, &asp_obj) != 0) {
        LOG(log_error, logtype_afpd, "main: no servers configured");
        afp_exit(EXITERR_CONF);
    }

    pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
    /* Initialize */
    cnid_init();
    prepare_volume_state(&dsi_obj);

    /* watch atp, dsi sockets and ipc parent/child file descriptor. */
    if (!(init_listening_sockets(&dsi_obj, &asp_obj))) {
        LOG(log_error, logtype_afpd, "main: couldn't initialize socket handler");
        afp_exit(EXITERR_CONF);
    }

    if (dsi_obj.options.flags & OPTION_AFPSTATS) {
        afpstats_listen_fd = afpstats_init(server_children,
                                           _PATH_STATEDIR "afpstats.sock",
                                           dsi_obj.options.afpstats_group,
                                           dsi_obj.options.afpstats_gid);

        if (afpstats_listen_fd >= 0
                && !asev_add_fd(asev, afpstats_listen_fd, STATS_FD, NULL, 0)) {
            LOG(log_error, logtype_afpd,
                "main: failed to register afpstats listen fd with asev");
            close(afpstats_listen_fd);
            unlink(_PATH_STATEDIR "afpstats.sock");
            afpstats_listen_fd = -1;
        }
    }

    /* set limits */
    (void)setlimits();
    /* the limit setlimits() raised is the one the master's warnings rate against */
    dsi_reserve_spare_fd();
    afp_child_t *child;
    int saveerrno;

    /* wait for an appleshare connection. parent remains in the loop
     * while the children get handled by afp_over_{asp,dsi}.  this is
     * currently vulnerable to a denial-of-service attack if a
     * connection is made without an actual login attempt being made
     * afterwards. establishing timeouts for logins is a possible
     * solution. */
    while (1) {
        /* wake when the buffered hints are due, else block */
        int poll_timeout = hint_flush_timeout();
        pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
        ret = poll(asev->fdset, asev->used, poll_timeout);
        pthread_sigmask(SIG_BLOCK, &sigs, NULL);
        saveerrno = errno;

        /* 1. Process SIGCHLD first — remove dead children from table
         *    before hint flush or fd events access it. */
        if (gotsigchld) {
            gotsigchld = 0;
            child_handler();
        }

        /* 2. Error handling — use saveerrno because child_handler()
         *    clobbers errno via waitpid/close/asev_del_fd.
         *    EINTR is the most frequent non-event (every signal during poll),
         *    so short-circuit back to poll unless a reload is due. */
        if (ret < 0 && saveerrno != EINTR) {
            LOG(log_error, logtype_afpd, "main: can't wait for input: %s",
                strerror(saveerrno));
            break;
        }

        if (ret < 0 && !reloadconfig) {
            continue;
        }

        /* 3. Config reload */
        if (reloadconfig) {
            nologin++;

            if (!(reset_listening_sockets(&dsi_obj, &asp_obj))) {
                LOG(log_error, logtype_afpd, "main: reset socket handlers");
                afp_exit(EXITERR_CONF);
            }

            LOG(log_info, logtype_afpd, "re-reading configuration file");
            configfree(&dsi_obj, NULL);
            afp_config_free(&dsi_obj);
#ifndef NO_DDP
            afp_config_free(&asp_obj);

            if (asp_obj.handle) {
                asp_cleanup(&asp_obj);
                configfree(&asp_obj, NULL);
            }

#endif /* no afp/asp */

            if (afp_config_parse(&dsi_obj, "afpd") != 0) {
                afp_exit(EXITERR_CONF);
            }

#ifdef HAVE_PAM
            offer_password_service(&dsi_obj);
#endif
#ifndef NO_DDP

            /* initialize appletalk protocol support if enabled */
            if (dsi_obj.options.flags & OPTION_DDP) {
                afp_options_parse_cmdline(&asp_obj, ac, av);
                asp_obj.proto = AFPPROTO_ASP;

                if (afp_config_parse(&asp_obj, "afpd") != 0) {
                    afp_exit(EXITERR_CONF);
                }
            }

#endif /* no afp/asp */

            if (configinit(&dsi_obj, &asp_obj) != 0) {
                LOG(log_error, logtype_afpd, "config re-read: no servers configured");
                afp_exit(EXITERR_CONF);
            }

            if (!(init_listening_sockets(&dsi_obj, &asp_obj))) {
                LOG(log_error, logtype_afpd, "main: couldn't initialize socket handler");
                afp_exit(EXITERR_CONF);
            }

            prepare_reload_state(&dsi_obj);
            nologin = 0;
            reloadconfig = 0;
            errno = saveerrno;
            continue;
        }

        /* 4. Process fd events — IPC messages fill hint_buf via
         *    ipc_server_read → ipc_relay_cache_hint */
        if (ret > 0) {
            for (int i = 0; i < asev->used; i++) {
                if (asev->fdset[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
                    switch (asev->data[i].fdtype) {
                    case LISTEN_FD:
                        switch (asev->data[i].protocol) {
                        case AFPPROTO_DSI:
                            if ((child = dsi_start(&dsi_obj, (DSI *)(asev->data[i].private),
                                                   server_children))) {
                                if (!(asev_add_fd(asev, child->afpch_ipc_fd, IPC_FD, child, 0))) {
                                    LOG(log_error, logtype_afpd, "out of asev slots");
                                    /*
                                     * Close IPC fd here and mark it as unused
                                     */
                                    close(child->afpch_ipc_fd);
                                    child->afpch_ipc_fd = -1;
                                    /*
                                     * Being unfriendly here, but we really
                                     * want to get rid of it. The 'child'
                                     * handle gets cleaned up in the SIGCLD
                                     * handler.
                                     */
                                    kill(child->afpch_pid, SIGKILL);
                                }
                            }

                            break;
#ifndef NO_DDP

                        case AFPPROTO_ASP:
                            if ((child = asp_start(&asp_obj, server_children))
                                    && !(asev_add_fd(asev, child->afpch_ipc_fd, IPC_FD, child, 0))) {
                                LOG(log_error, logtype_afpd, "out of asev slots");
                                close(child->afpch_ipc_fd);
                                child->afpch_ipc_fd = -1;
                                kill(child->afpch_pid, SIGKILL);
                            }

                            break;
#endif /* no afp/asp */

                        default:
                            LOG(log_debug, logtype_afpd, "main: unknown protocol type");
                            break;
                        }

                        break;

                    case IPC_FD:
                        child = (afp_child_t *)(asev->data[i].private);
                        LOG(log_debug, logtype_afpd, "main: IPC request from child[%u]",
                            child->afpch_pid);

                        if (ipc_server_read(server_children, child) != 0) {
                            if (!(asev_del_fd(asev, child->afpch_ipc_fd))) {
                                LOG(log_error, logtype_afpd,
                                    "child[%u]: no IPC fd", child->afpch_pid);
                            }

                            close(child->afpch_ipc_fd);
                            child->afpch_ipc_fd = -1;
                        }

                        break;

                    case STATS_FD:
                        afpstats_handle_accept(asev->fdset[i].fd);
                        break;

                    default:
                        LOG(log_debug, logtype_afpd, "main: IPC request for unknown type");
                        break;
                    } /* switch */
                }  /* if */
            } /* for (i)*/
        } /* if (ret > 0) */

        /* 5. Flush buffered hints once the batch is due, whether the poll
         *    timed out or found descriptors ready */
        if (hint_flush_timeout() == 0) {
            hint_flush_pending(server_children);
        }
    } /* while (1) */

    return 0;
}

/* seconds of failing sessions for lack of descriptors before the master exits */
#define FDS_STARVED_RESTART 60

/* first and latest such failure of the current episode, 0 when none */
static time_t fds_starved_since = 0;
static time_t fds_starved_last = 0;

/*!
 * @brief Exit for a restart once the master has been out of descriptors too long
 *
 * Failures closer together than FDS_STARVED_RESTART form one episode, which
 * any session that starts ends.  The master ends every session, as at a
 * shutdown, then exits for the supervisor to start a new one: a new master
 * can neither reconnect, hint nor stop sessions it did not start.
 *
 * @param[in] children  the master's session table
 */
static void master_out_of_fds(const server_child_t *children)
{
    time_t now = time(NULL);

    if (fds_starved_since == 0 || now - fds_starved_last > FDS_STARVED_RESTART) {
        fds_starved_since = now;
    }

    fds_starved_last = now;

    if (now - fds_starved_since < FDS_STARVED_RESTART) {
        return;
    }

    int fdlimit;
    int fds = count_open_fds(&fdlimit);
    LOG(log_error, logtype_afpd,
        "out of descriptors for %ld seconds with %d sessions, %d fds open of %d: "
        "ending every session and exiting for the supervisor to restart afpd",
        (long)(now - fds_starved_since), children->servch_count, fds, fdlimit);
    afp_end_sessions();
    afp_exit(EXITERR_SYS);
}

/*!
 * @brief Detach a new session from the master's terminal and listeners
 *
 * setsid() leaves the controlling terminal. A terminal on 1 or 2, which the
 * log writes, opens again write-only, and 0 becomes /dev/null.
 *
 * @param[in] proto  the session's transport
 */
static void session_leave_master(int proto)
{
    (void)setsid();

    for (int fd = 0; fd <= 2; fd++) {
        const bool tty = isatty(fd) != 0;
        const char *name = fd != 0 && tty ? ttyname(fd) : NULL;
        int to;

        if (fd != 0 && !tty) {
            continue;
        }

        if (name == NULL || (to = open(name, O_WRONLY | O_NOCTTY)) < 0) {
            to = open("/dev/null", O_RDWR);
        }

        if (to >= 0 && to != fd) {
            (void)dup2(to, fd);
            close(to);
        }
    }

    if (afpstats_listen_fd >= 0) {
        close(afpstats_listen_fd);
        afpstats_listen_fd = -1;
    }

#ifndef NO_DDP

    if (proto == AFPPROTO_ASP) {
        for (DSI *p = dsi_obj.dsi; p; p = p->next) {
            if (p->serversock >= 0) {
                close(p->serversock);
                p->serversock = -1;
            }
        }
    } else if (asp_obj.handle) {
        configfree(&asp_obj, NULL);
    }

#else
    (void)proto;
#endif /* no afp/asp */
}

/*!
 * @brief Accept a DSI connection and fork its session
 *
 * The child keeps only its DSI from the master configuration and runs
 * afp_over_dsi, which never returns. In the master, a failure for lack of
 * descriptors counts toward the restart in master_out_of_fds, and a started
 * session ends that count.
 *
 * @param[in,out] obj              server object
 * @param[in]     dsi              listener with the pending connection
 * @param[in,out] server_children  session table
 * @returns the new session entry, or NULL when no session started
 */
static afp_child_t *dsi_start(AFPObj *obj, DSI *dsi,
                              server_child_t *server_children)
{
    afp_child_t *child = NULL;

    if (dsi_getsession(dsi, server_children, obj->options.tickleval, &child) != 0) {
        if (errno == EMFILE || errno == ENFILE) {
            master_out_of_fds(server_children);
        } else if (errno) {
            LOG(log_error, logtype_afpd, "dsi_start: session error: %s", strerror(errno));
        }

        return NULL;
    }

    /* we've forked. */
    if (child == NULL) {
        configfree(obj, dsi);
        session_leave_master(AFPPROTO_DSI);
        afp_over_dsi(obj); /* start a session */
        exit(0);
    }

    fds_starved_since = 0;
    fds_starved_last = 0;
    return child;
}
#ifndef NO_DDP
/*!
 * @brief Accept an ASP connection and fork its session
 *
 * The child runs afp_over_asp and exits. A failed asp_getsession exits the
 * master afpd with EXITERR_CLNT.
 *
 * @param[in,out] obj              server object with the ASP listener
 * @param[in,out] active_children  session table
 * @returns the session entry from asp_getsession
 */
static afp_child_t *asp_start(AFPObj *obj, server_child_t *active_children)
{
    ASP asp;
    afp_child_t *child = NULL;

    if (!(asp = asp_getsession(obj->handle, active_children,
                               obj->options.tickleval, &child))) {
        LOG(log_error, logtype_afpd, "main: asp_getsession: %s", strerror(errno));
        exit(EXITERR_CLNT);
    }

    if (asp->child) {
        session_leave_master(AFPPROTO_ASP);
        afp_over_asp(obj);
        exit(0);
    }

    return child;
}

/*!
 * @brief Stop the ASP tickle timer and unregister the NBP name of the server
 *
 * @param[in] obj  server object with the registered name
 */
static void asp_cleanup(const AFPObj *obj)
{
    /* we need to stop tickle handler */
    asp_stop_tickle();
    nbp_unrgstr(obj->Obj, obj->Type, obj->Zone,
                &obj->options.ddpaddr);
}
#endif /* no afp/asp */
