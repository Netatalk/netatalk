/*
 * Copyright (C) 1997 Adrian Sun (asun@cobalt.com)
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
 * @brief AFP child process state and session management interface
 */

#ifndef _ATALK_SERVER_CHILD_H
#define _ATALK_SERVER_CHILD_H 1

#include <arpa/inet.h>
#include <stddef.h>
#include <sys/types.h>

#define CHILD_HASHSIZE 32

/* The other afpch_state values are the DSI_* flags from dsi.h */
#define ASP_RUNNING          (1 << 10)

/* One AFP session child process */
typedef struct afp_child {
    pid_t     afpch_pid;       /*!< the session's pid: the process the master forked */
    uid_t     afpch_uid;       /*!< user id of connected client (from the worker afpd process) */
    int       afpch_valid;     /*!< 1 once the first login report set afpch_uid */
    int       afpch_killed;    /*!< 1 if we already tried to kill the client */
    uint32_t  afpch_boottime;  /*!< client boot time (from the mac client) */
    time_t    afpch_logintime; /*!< time the child was added */
    uint32_t  afpch_idlen;     /*!< clientid len (from the Mac client) */
    char     *afpch_clientid;  /*!< clientid (from the Mac client) */
    size_t    afpch_sessiontoken_len; /*!< reconnect token length */
    char     *afpch_sessiontoken; /*!< opaque reconnect token */
    int       afpch_ipc_fd;    /*!< pipe read/parent end for the child's IPC messages */
    int       afpch_pass_fd;   /*!< parent end of the socket that passes the child descriptors */
    int       afpch_hint_fd;   /*!< pipe write/parent end for sending cache hints to child */
    char     *afpch_hostname;  /*!< hostname or address of the connected client */
    int16_t   afpch_state;     /*!< state of AFP session (eg active, sleeping, disconnected) */
    char     *afpch_volumes;   /*!< mounted volumes */
    pid_t     afpch_pwhelper;  /*!< password change helper, or 0 */
    int       afpch_pwfd;      /*!< the master's copy of the helper socket end
                                * the session got, or -1 */
    int       afpch_handfd;    /*!< the master's copy of the reconnect pair end
                                * the session got, or -1 */
    struct afp_child **afpch_prevp;
    struct afp_child *afpch_next;
} afp_child_t;

/* Info and table with all AFP session child processes */
typedef struct {
    int             servch_count;     /*!< Current count of active AFP sessions */
    int             servch_nsessions; /*!< Number of allowed AFP sessions */
    afp_child_t    *servch_table[CHILD_HASHSIZE]; /*!< Hashtable with data
                                                   * of AFP sesssions */
    void (*servch_changepw)(afp_child_t *child); /*!< IPC_CHANGEPW's server,
                                                  * or NULL to refuse */
} server_child_t;

/* server_child.c */
extern server_child_t *server_child_alloc(int);
extern afp_child_t *server_child_add(server_child_t *, pid_t, int ipc_fd,
                                     int pass_fd, int hint_fd);
extern int  server_child_remove(server_child_t *, pid_t);
extern void server_child_helper_done(server_child_t *children, pid_t pid);
extern void server_child_helper_clear(afp_child_t *child);
extern void server_child_helper_stopped(const server_child_t *children,
                                        pid_t pid);
extern void server_child_free(server_child_t *);
extern afp_child_t *server_child_resolve(server_child_t *childs, id_t pid);
extern void server_child_kill(server_child_t *, int);
extern void server_child_kill_one_by_id(server_child_t *children, pid_t pid,
                                        uid_t, uint32_t len, char *id,
                                        uint32_t boottime);
extern int  server_child_set_session_token(server_child_t *children, pid_t pid,
                                           const void *token, size_t token_len);
extern void server_child_transfer_session(server_child_t *children,
                                          afp_child_t *child,
                                          const void *token, size_t token_len,
                                          uint16_t DSI_requestID);
extern void server_child_handler(server_child_t *);
extern void server_child_login_done(server_child_t *children, pid_t pid,
                                    uid_t, const char *client_address);
extern void server_reset_signal(void);

#endif
