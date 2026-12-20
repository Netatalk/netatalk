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
 * Copyright (C) 1997 Adrian Sun (asun@cobalt.com)
 * Copyright (C) 2013 Frank Lahm <franklahm@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 */

/*!
 * @file
 * @brief functions to handle child processes
 *
 * handle inserting, removing, and freeing of children.
 * this does it via a hash table. it incurs some overhead over
 * a linear append/remove in total removal and kills, but it makes
 * single-entry removals a fast operation. as total removals occur during
 * child initialization and kills during server shutdown, this is
 * probably a win for a lot of connections and unimportant for a small
 * number of connections.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atalk/compat.h>
#include <atalk/constant_time.h>
#include <atalk/errchk.h>
#include <atalk/logger.h>
#include <atalk/server_child.h>
#include <atalk/server_ipc.h>
#include <atalk/util.h>

#ifndef WEXITSTATUS
#define WEXITSTATUS(stat_val) ((unsigned)(stat_val) >> 8)
#endif /* ! WEXITSTATUS */
#ifndef WIFEXITED
#define WIFEXITED(stat_val) (((stat_val) & 255) == 0)
#endif /* ! WIFEXITED */
#ifndef WIFSTOPPED
#define WIFSTOPPED(status) (((status) & 0xff) == 0x7f)
#endif
#ifndef WIFSIGNALED
#define WIFSIGNALED(status) (!WIFSTOPPED(status) && !WIFEXITED(status))
#endif
#ifndef WTERMSIG
#define WTERMSIG(status)      ((status) & 0x7f)
#endif

/* hash/child functions: hash OR's pid */
#define HASH(i) ((((i) >> 8) ^ (i)) & (CHILD_HASHSIZE - 1))

/*!
 * @brief Link a child at the head of its hash chain, keyed by pid
 *
 * @param[in,out] htable  hash table of the children
 * @param[in,out] child   child to link
 */
static inline void hash_child(afp_child_t **htable, afp_child_t *child)
{
    afp_child_t **table;
    table = &htable[HASH(child->afpch_pid)];

    if ((child->afpch_next = *table) != NULL) {
        (*table)->afpch_prevp = &child->afpch_next;
    }

    *table = child;
    child->afpch_prevp = table;
}

/*!
 * @brief Unlink a child from its hash chain, when it is in one
 *
 * @param[in,out] child  child to unlink
 */
static inline void unhash_child(afp_child_t *child)
{
    if (child->afpch_prevp) {
        if (child->afpch_next) {
            child->afpch_next->afpch_prevp = child->afpch_prevp;
        }

        *(child->afpch_prevp) = child->afpch_next;
    }
}

/*!
 * @brief Find the child entry of a session process by pid
 *
 * @param[in] childs  child table
 * @param[in] pid     process ID of the session
 * @returns the child, or NULL for an unknown pid
 */
afp_child_t *server_child_resolve(server_child_t *childs, id_t pid)
{
    afp_child_t *child;

    for (child = childs->servch_table[HASH(pid)]; child;
            child = child->afpch_next) {
        if (child->afpch_pid == pid) {
            break;
        }
    }

    return child;
}

/*!
 * @brief Allocate an empty child table with a session limit
 *
 * @param[in] connections  maximum number of sessions
 * @returns the table, or NULL when calloc fails
 */
server_child_t *server_child_alloc(int connections)
{
    server_child_t *children;

    if (!(children = (server_child_t *)calloc(1, sizeof(server_child_t)))) {
        return NULL;
    }

    children->servch_nsessions = connections;
    return children;
}

/*!
 * @brief Add a session process to the child table
 *
 * The call refuses a new child at the session limit and a process that
 * already exited. A pid already in the table returns its entry, which keeps
 * its descriptors.
 *
 * @param[in,out] children  child table
 * @param[in]     pid       process ID of the session
 * @param[in]     ipc_fd    read end of the session's IPC pipe
 * @param[in]     pass_fd   the master's end of the descriptor socket, or -1
 * @param[in]     hint_fd   write end of the hint pipe of the session, or -1
 * @returns the child, or NULL at the session limit, for a missing process, or
 *          when calloc fails
 */
afp_child_t *server_child_add(server_child_t *children, pid_t pid, int ipc_fd,
                              int pass_fd, int hint_fd)
{
    afp_child_t *child = NULL;

    /* Enforce configured session limit */
    if (children->servch_count >= children->servch_nsessions) {
        LOG(log_error, logtype_default,
            "server_child_add: at max users capacity (%d/%d), rejecting pid [%d]",
            children->servch_count, children->servch_nsessions, pid);
        goto exit;
    }

    /* it's possible that the child could have already died before the
     * pthread_sigmask. we need to check for this. */
    if (kill(pid, 0) < 0) {
        LOG(log_error, logtype_default, "server_child_add: no such process pid [%d]",
            pid);
        goto exit;
    }

    /* if we already have an entry. just return. */
    if ((child = server_child_resolve(children, pid))) {
        goto exit;
    }

    if ((child = calloc(1, sizeof(afp_child_t))) == NULL) {
        goto exit;
    }

    child->afpch_pid = pid;
    child->afpch_ipc_fd = ipc_fd;
    child->afpch_pass_fd = pass_fd;
    child->afpch_hint_fd = hint_fd;
    child->afpch_pwfd = -1;
    child->afpch_handfd = -1;
    child->afpch_logintime = time(NULL);
    hash_child(children->servch_table, child);
    children->servch_count++;
exit:
    return child;
}

/*!
 * @brief Close an entry's descriptors and free it, wiped
 *
 * The wipe clears the entries a new session inherits from the master.
 *
 * @param[in,out] child  entry, already out of the hash table
 */
static void child_release(afp_child_t *child)
{
    char *const strings[] = { child->afpch_hostname, child->afpch_volumes };
    const int fds[] = {
        child->afpch_ipc_fd, child->afpch_pass_fd, child->afpch_hint_fd,
        child->afpch_pwfd, child->afpch_handfd
    };

    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }

    if (child->afpch_clientid) {
        explicit_bzero(child->afpch_clientid, child->afpch_idlen);
        free(child->afpch_clientid);
    }

    if (child->afpch_sessiontoken) {
        explicit_bzero(child->afpch_sessiontoken,
                       child->afpch_sessiontoken_len);
        free(child->afpch_sessiontoken);
    }

    for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
        if (strings[i] != NULL) {
            explicit_bzero(strings[i], strlen(strings[i]));
            free(strings[i]);
        }
    }

    explicit_bzero(child, sizeof(*child));
    free(child);
}

/*!
 * @brief Remove a session process from the child table and free its entry
 *
 * The call closes the session's channels.
 *
 * @param[in,out] children  child table
 * @param[in]     pid       process ID of the session
 * @returns the closed IPC descriptor, or -1 for an unknown pid or for a
 *          session whose IPC pipe the master closed before
 */
int server_child_remove(server_child_t *children, pid_t pid)
{
    int fd;
    afp_child_t *child;

    if (!(child = server_child_resolve(children, pid))) {
        return -1;
    }

    unhash_child(child);

    /* a password helper serves its session and ends with it, stopped or not */
    if (child->afpch_pwhelper > 0) {
        kill(child->afpch_pwhelper, SIGKILL);
    }

    /* In main:child_handler() we need the fd in order to remove it from the pollfd set */
    fd = child->afpch_ipc_fd;
    child_release(child);
    children->servch_count--;
    return fd;
}

/*!
 * @brief Find the session whose password helper is pid
 *
 * @param[in] children  child table
 * @param[in] pid       a child of the master
 * @returns the session, or NULL
 */
static afp_child_t *helper_session(const server_child_t *children, pid_t pid)
{
    for (int i = 0; i < CHILD_HASHSIZE; i++) {
        for (afp_child_t *child = children->servch_table[i]; child;
                child = child->afpch_next) {
            if (child->afpch_pwhelper == pid) {
                return child;
            }
        }
    }

    return NULL;
}

/*!
 * @brief Free the slot of the session whose password helper ended
 *
 * @param[in,out] children  child table
 * @param[in]     pid       an ended process that is no session
 */
void server_child_helper_done(server_child_t *children, pid_t pid)
{
    afp_child_t *child = helper_session(children, pid);

    if (child != NULL) {
        server_child_helper_clear(child);
    }
}

/*!
 * @brief Free a session's password helper slot and close the master's end
 *
 * @param[in,out] child  the session, whose helper ended
 */
void server_child_helper_clear(afp_child_t *child)
{
    child->afpch_pwhelper = 0;

    if (child->afpch_pwfd >= 0) {
        close(child->afpch_pwfd);
        child->afpch_pwfd = -1;
    }
}

/*!
 * @brief End a password helper that stopped
 *
 * @param[in] children  child table
 * @param[in] pid       a stopped child of the master
 */
void server_child_helper_stopped(const server_child_t *children, pid_t pid)
{
    if (helper_session(children, pid) != NULL) {
        kill(pid, SIGKILL);
    }
}

/*!
 * @brief Free the child table with its entries, and close their descriptors
 *
 * The walk visits all CHILD_HASHSIZE slots of the hash table.
 *
 * @param[in] children  child table
 */
void server_child_free(server_child_t *children)
{
    afp_child_t *child, *tmp;
    int j;

    for (j = 0; j < CHILD_HASHSIZE; j++) {
        child = children->servch_table[j]; /* start at the beginning */

        while (child) {
            tmp = child->afpch_next;
            child_release(child);
            child = tmp;
        }
    }

    free(children);
}

/*!
 * @brief Send a signal to every session process in the child table
 *
 * With SIGTERM each password helper gets SIGKILL: it would outlive the master.
 *
 * @param[in] children  child table
 * @param[in] sig       signal number
 */
void server_child_kill(server_child_t *children, int sig)
{
    afp_child_t *child, *tmp;
    int i;

    for (i = 0; i < CHILD_HASHSIZE; i++) {
        child = children->servch_table[i];

        while (child) {
            tmp = child->afpch_next;
            kill(child->afpch_pid, sig);

            if (sig == SIGTERM && child->afpch_pwhelper > 0) {
                kill(child->afpch_pwhelper, SIGKILL);
            }

            child = tmp;
        }
    }
}

/*!
 * @brief Send SIGTERM to a session process, or SIGKILL when an earlier call
 * sent SIGTERM
 *
 * The SIGKILL goes to the session's process group, which takes its worker
 * too where the system has no parent death signal.
 *
 * @param[in,out] child  child entry, marked after the SIGTERM
 * @returns 1
 */
static int kill_child(afp_child_t *child)
{
    if (!child->afpch_killed) {
        kill(child->afpch_pid, SIGTERM);
        /* we don't wait because there's no guarantee that we can really kill it */
        child->afpch_killed = 1;
        return 1;
    } else {
        LOG(log_info, logtype_default, "Unresponsive child[%d], sending SIGKILL",
            child->afpch_pid);

        if (kill(-child->afpch_pid, SIGKILL) != 0) {
            kill(child->afpch_pid, SIGKILL);
        }
    }

    return 1;
}

/*!
 * @brief Store the reconnect token of a session in a new buffer
 *
 * The token replaces an older one, which the call wipes first.
 *
 * @param[in,out] children   child table
 * @param[in]     pid        process ID of the session
 * @param[in]     token      opaque token
 * @param[in]     token_len  length of token
 * @returns 0, or -1 for an empty token, an unknown pid or a failed malloc
 */
int server_child_set_session_token(server_child_t *children, pid_t pid,
                                   const void *token, size_t token_len)
{
    EC_INIT;
    afp_child_t *child;
    char *sessiontoken = NULL;

    if (token_len == 0 || token == NULL) {
        return -1;
    }

    if ((sessiontoken = malloc(token_len)) == NULL) {
        return -1;
    }

    memcpy(sessiontoken, token, token_len);

    if ((child = server_child_resolve(children, pid)) == NULL) {
        EC_STATUS(-1);
        goto EC_CLEANUP;
    }

    if (child->afpch_sessiontoken) {
        explicit_bzero(child->afpch_sessiontoken,
                       child->afpch_sessiontoken_len);
        free(child->afpch_sessiontoken);
    }

    child->afpch_sessiontoken = sessiontoken;
    child->afpch_sessiontoken_len = token_len;
    sessiontoken = NULL;
EC_CLEANUP:

    if (sessiontoken) {
        explicit_bzero(sessiontoken, token_len);
        free(sessiontoken);
    }

    EC_EXIT;
}

/*!
 * @brief Keep the master's copy of a reconnect pair end passed to a session
 *
 * The copy closes with the session's next DSI_RUNNING report, or its entry.
 *
 * @param[in,out] child  the session
 * @param[in]     fd     the end, which the entry owns after the call
 */
static void keep_handed_end(afp_child_t *child, int fd)
{
    if (child->afpch_handfd >= 0) {
        close(child->afpch_handfd);
    }

    child->afpch_handfd = fd;
}

/*!
 * @brief Hand a reconnecting client over to the session that holds its token
 *
 * Each token comparison runs in constant time. The old session has to be
 * logged in as the new session's user; the two get the ends of a pair.
 *
 * @param[in] children       child table
 * @param[in] child          the new session
 * @param[in] token          reconnect token from the client
 * @param[in] token_len      length of token
 * @param[in] DSI_requestID  request ID of the reconnect request
 */
void server_child_transfer_session(server_child_t *children,
                                   afp_child_t *child,
                                   const void *token,
                                   size_t token_len,
                                   uint16_t DSI_requestID)
{
    afp_child_t *old = NULL;
    int pair[2] = { -1, -1 };
    int passed = 0;

    for (int i = 0; token != NULL && token_len != 0 && i < CHILD_HASHSIZE
            && old == NULL; i++) {
        for (old = children->servch_table[i]; old; old = old->afpch_next) {
            if (old->afpch_sessiontoken_len == token_len
                    && old->afpch_sessiontoken != NULL
                    && old->afpch_uid == child->afpch_uid
                    && atalk_ct_memcmp(old->afpch_sessiontoken, token,
                                       token_len) == 0) {
                break;
            }
        }
    }

    if (old == NULL) {
        LOG(log_note, logtype_default, "Reconnect: no matching session token");
    } else if (!old->afpch_valid) {
        LOG(log_error, logtype_default, "Reconnect: invalidated child[%u]",
            old->afpch_pid);
    } else if (!child->afpch_valid || old->afpch_uid != child->afpch_uid) {
        LOG(log_error, logtype_default, "Reconnect: child[%u] not the same user",
            old->afpch_pid);
    } else {
        LOG(log_note, logtype_default,
            "Reconnect: transferring session to child[%u]", old->afpch_pid);
        passed = socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0
                 && ipc_pass(old->afpch_pass_fd, IPC_PASS_TAKEOVER,
                             DSI_requestID, pair[0]) == 0
                 && kill(old->afpch_pid, SIGURG) == 0
                 && ipc_pass(child->afpch_pass_fd, IPC_PASS_HANDOFF, 0,
                             pair[1]) == 0;

        if (passed) {
            /* each kept until its session has it: XNU's collector shuts a
             * socket that only a message in flight holds */
            keep_handed_end(old, pair[0]);
            keep_handed_end(child, pair[1]);
            pair[0] = pair[1] = -1;
        } else {
            LOG(log_error, logtype_default,
                "Reconnect: no hand-off to child[%u]: %s", old->afpch_pid,
                strerror(errno));
        }
    }

    /* the new session waits for its end or for this */
    if (!passed) {
        (void)ipc_pass(child->afpch_pass_fd, IPC_PASS_HANDOFF, 0, -1);
    }

    for (int i = 0; i < 2; i++) {
        if (pair[i] >= 0) {
            close(pair[i]);
        }
    }
}


/*!
 * @brief Record the client ID of a session, and end the sessions of the same
 * client from before a reboot
 *
 * Another session with the same client ID and another boot time belongs to a
 * client that rebooted. The call ends it through kill_child when it has the
 * same user. The entry of pid takes ownership of id and records the boot
 * time; its user is the one its login report gave.
 *
 * @param[in,out] children  child table
 * @param[in]     pid       process ID of the session
 * @param[in]     uid       user ID of the session
 * @param[in]     idlen     length of id
 * @param[in]     id        client ID, owned by the table afterwards
 * @param[in]     boottime  boot time that the client reports
 */
void server_child_kill_one_by_id(server_child_t *children, pid_t pid,
                                 uid_t uid, uint32_t idlen, char *id, uint32_t boottime)
{
    afp_child_t *child, *tmp;
    int i;

    for (i = 0; i < CHILD_HASHSIZE; i++) {
        child = children->servch_table[i];

        while (child) {
            tmp = child->afpch_next;

            if (child->afpch_pid != pid) {
                if (child->afpch_idlen == idlen
                        && memcmp(child->afpch_clientid, id, idlen) == 0) {
                    if (child->afpch_boottime != boottime) {
                        /* Client rebooted */
                        if (uid == child->afpch_uid) {
                            kill_child(child);
                            LOG(log_warning, logtype_default,
                                "Terminated disconnected child[%u], client rebooted.",
                                child->afpch_pid);
                        } else {
                            LOG(log_warning, logtype_default,
                                "Session with different pid[%u]", child->afpch_pid);
                        }
                    } else {
                        /* One client with multiple sessions */
                        LOG(log_debug, logtype_default,
                            "Found another session[%u] for client[%u]", child->afpch_pid, pid);
                    }
                }
            } else {
                /* update childs own slot */
                child->afpch_boottime = boottime;

                if (child->afpch_clientid) {
                    explicit_bzero(child->afpch_clientid, child->afpch_idlen);
                    free(child->afpch_clientid);
                }

                LOG(log_debug, logtype_default, "Setting client ID for %u", child->afpch_pid);
                child->afpch_idlen = idlen;
                child->afpch_clientid = id;
            }

            child = tmp;
        }
    }
}

/*!
 * @brief Mark the entry of a session as logged in, with its user and client
 * address
 *
 * @param[in,out] children        child table
 * @param[in]     pid             process ID of the session
 * @param[in]     uid             user ID of the session
 * @param[in]     client_address  client address, or NULL
 */
void server_child_login_done(server_child_t *children, pid_t pid,
                             uid_t uid, const char *client_address)
{
    afp_child_t *child;
    afp_child_t *tmp;

    for (int i = 0; i < CHILD_HASHSIZE; i++) {
        child = children->servch_table[i];

        while (child) {
            tmp = child->afpch_next;

            if (child->afpch_pid == pid) {
                /* update childs own slot */
                LOG(log_debug, logtype_default, "Setting client ID for %u", child->afpch_pid);
                child->afpch_uid = uid;
                child->afpch_valid = 1;

                if (child->afpch_hostname) {
                    free(child->afpch_hostname);
                }

                child->afpch_hostname = client_address
                                        ? strdup(client_address)
                                        : NULL;
            }

            child = tmp;
        }
    }
}

/*!
 * reset children signals
 */
void server_reset_signal(void)
{
    struct sigaction    sv;
    sigset_t            sigs;
    const struct itimerval none = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &none, NULL);
    memset(&sv, 0, sizeof(sv));
    sv.sa_handler =  SIG_DFL;
    sigemptyset(&sv.sa_mask);
    sigaction(SIGALRM, &sv, NULL);
    sigaction(SIGHUP,  &sv, NULL);
    sigaction(SIGTERM, &sv, NULL);
    sigaction(SIGQUIT, &sv, NULL);
    sigaction(SIGUSR1, &sv, NULL);
    sigaction(SIGCHLD, &sv, NULL);
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGALRM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGUSR1);
    sigaddset(&sigs, SIGCHLD);
    pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
}
