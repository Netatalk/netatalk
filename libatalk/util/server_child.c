/*
 * Copyright (C) 2025-2026 Andy Lemin (andylemin)
 *
 * This program is free software; you can redistribute and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation version 2 of the License or later
 * version if explicitly stated by any of above copyright holders.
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
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atalk/compat.h>
#include <atalk/constant_time.h>
#include <atalk/errchk.h>
#include <atalk/logger.h>
#include <atalk/server_child.h>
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
 * @param[in]     ipc_fd    IPC socket of the session
 * @param[in]     hint_fd   write end of the hint pipe of the session, or -1
 * @returns the child, or NULL at the session limit, for a missing process, or
 *          when calloc fails
 */
afp_child_t *server_child_add(server_child_t *children, pid_t pid, int ipc_fd,
                              int hint_fd)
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
    child->afpch_hint_fd = hint_fd;
    child->afpch_logintime = time(NULL);
    hash_child(children->servch_table, child);
    children->servch_count++;
exit:
    return child;
}

/*!
 * @brief Remove a session process from the child table and free its entry
 *
 * The call closes the IPC socket and the hint pipe of the session. It returns
 * the closed IPC descriptor, so child_handler can drop it from the poll set.
 *
 * @param[in,out] children  child table
 * @param[in]     pid       process ID of the session
 * @returns the closed IPC descriptor, or -1 for an unknown pid
 */
int server_child_remove(server_child_t *children, pid_t pid)
{
    int fd;
    afp_child_t *child;

    if (!(child = server_child_resolve(children, pid))) {
        return -1;
    }

    unhash_child(child);

    if (child->afpch_clientid) {
        free(child->afpch_clientid);
        child->afpch_clientid = NULL;
    }

    if (child->afpch_sessiontoken) {
        explicit_bzero(child->afpch_sessiontoken,
                       child->afpch_sessiontoken_len);
        free(child->afpch_sessiontoken);
        child->afpch_sessiontoken = NULL;
    }

    if (child->afpch_hostname) {
        free(child->afpch_hostname);
        child->afpch_hostname = NULL;
    }

    /* In main:child_handler() we need the fd in order to remove it from the pollfd set */
    fd = child->afpch_ipc_fd;

    if (fd != -1) {
        close(fd);
    }

    if (child->afpch_hint_fd >= 0) {
        close(child->afpch_hint_fd);
    }

    free(child);
    children->servch_count--;
    return fd;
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
            close(child->afpch_ipc_fd);

            if (child->afpch_hint_fd >= 0) {
                close(child->afpch_hint_fd);
            }

            if (child->afpch_clientid) {
                free(child->afpch_clientid);
            }

            if (child->afpch_sessiontoken) {
                explicit_bzero(child->afpch_sessiontoken,
                               child->afpch_sessiontoken_len);
                free(child->afpch_sessiontoken);
            }

            if (child->afpch_hostname) {
                free(child->afpch_hostname);
            }

            if (child->afpch_volumes) {
                free(child->afpch_volumes);
            }

            free(child);
            child = tmp;
        }
    }

    free(children);
}

/*!
 * @brief Send a signal to every session process in the child table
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
            child = tmp;
        }
    }
}

/*!
 * @brief Send SIGTERM to a session process, or SIGKILL when an earlier call
 * sent SIGTERM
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
        kill(child->afpch_pid, SIGKILL);
    }

    return 1;
}

/*!
 * @brief Store the reconnect token of a session in a new buffer
 *
 * The token replaces an older one, which the call wipes first. The call
 * refuses a token whose uid differs from the uid of the session.
 *
 * @param[in,out] children   child table
 * @param[in]     pid        process ID of the session
 * @param[in]     uid        user ID that the session reports
 * @param[in]     token      opaque token
 * @param[in]     token_len  length of token
 * @returns 0, or -1 for an empty token, an unknown pid, another user, or a
 *          failed malloc
 */
int server_child_set_session_token(server_child_t *children, pid_t pid,
                                   uid_t uid, const void *token,
                                   size_t token_len)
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

    if (child->afpch_uid != uid) {
        LOG(log_error, logtype_default,
            "Reconnect: token update from child[%u] has wrong user", pid);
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
 * @brief Pass the socket of a reconnecting client to the session that holds its
 * token
 *
 * Each token comparison runs in constant time. The old session has to be
 * logged in as the same user. The call sends the DSI request ID and the
 * socket over the IPC socket of that session, and then SIGURG.
 *
 * @param[in] children       child table
 * @param[in] uid            user ID of the new session
 * @param[in] token          reconnect token from the client
 * @param[in] token_len      length of token
 * @param[in] afp_socket     client socket to pass
 * @param[in] DSI_requestID  request ID of the reconnect request
 * @returns 1 after a transfer, 0 without a usable session, or -1 when the
 *          transfer fails
 */
int server_child_transfer_session(server_child_t *children,
                                  uid_t uid,
                                  const void *token,
                                  size_t token_len,
                                  int afp_socket,
                                  uint16_t DSI_requestID)
{
    EC_INIT;
    afp_child_t *child = NULL;

    if (token_len == 0 || token == NULL) {
        return 0;
    }

    for (int i = 0; i < CHILD_HASHSIZE; i++) {
        for (child = children->servch_table[i]; child; child = child->afpch_next) {
            if (child->afpch_sessiontoken_len == token_len
                    && child->afpch_sessiontoken != NULL
                    && atalk_ct_memcmp(child->afpch_sessiontoken, token, token_len) == 0) {
                goto found;
            }
        }
    }

    LOG(log_note, logtype_default, "Reconnect: no matching session token");
    EC_STATUS(0);
    goto EC_CLEANUP;
found:

    if (!child->afpch_valid) {
        /* hmm, client 'guess' the pid, rogue? */
        LOG(log_error, logtype_default, "Reconnect: invalidated child[%u]",
            child->afpch_pid);
        EC_STATUS(0);
        goto EC_CLEANUP;
    } else if (child->afpch_uid != uid) {
        LOG(log_error, logtype_default, "Reconnect: child[%u] not the same user",
            child->afpch_pid);
        EC_STATUS(0);
        goto EC_CLEANUP;
    }

    LOG(log_note, logtype_default, "Reconnect: transferring session to child[%u]",
        child->afpch_pid);

    if (writet(child->afpch_ipc_fd, &DSI_requestID, 2, 0, 2) != 2) {
        LOG(log_error, logtype_default, "Reconnect: error sending DSI id to child[%u]",
            child->afpch_pid);
        EC_STATUS(-1);
        goto EC_CLEANUP;
    }

    EC_ZERO_LOG(send_fd(child->afpch_ipc_fd, afp_socket));
    EC_ZERO_LOG(kill(child->afpch_pid, SIGURG));
    EC_STATUS(1);
EC_CLEANUP:
    EC_EXIT;
}


/*!
 * @brief Record the client ID of a session, and end the sessions of the same
 * client from before a reboot
 *
 * Another session with the same client ID and another boot time belongs to a
 * client that rebooted. The call ends it through kill_child when it has the
 * same user. The entry of pid takes ownership of id and records the boot
 * time and the user.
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
                    free(child->afpch_clientid);
                }

                LOG(log_debug, logtype_default, "Setting client ID for %u", child->afpch_pid);
                child->afpch_uid = uid;
                child->afpch_valid = 1;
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
    sigaction(SIGUSR1, &sv, NULL);
    sigaction(SIGCHLD, &sv, NULL);
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGALRM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGUSR1);
    sigaddset(&sigs, SIGCHLD);
    pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
}
