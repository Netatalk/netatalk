/*
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief libafpclient sessions for afp_logintest's UAM tests
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "uamtest_libafpclient.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <afp.h>
#include <libafpclient.h>
#include <uams_def.h>

#include "testhelper.h"

struct uamtest_session {
    struct afp_server *server;
};

/* the wait for the library's loop thread, as long as the library's own for
 * a server's status */
#define LOOP_START_SECONDS 60

static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t loop_running_cond = PTHREAD_COND_INITIALIZER;
static int initialized;
static bool loop_running;
static struct timespec loop_deadline;
static pthread_t loop_thread;

static void uamtest_libafpclient_log(void *priv, enum logtypes logtype,
                                     int loglevel, const char *message)
{
    (void)priv;
    (void)logtype;

    if (Quiet) {
        return;
    }

    if (!Verbose && loglevel > LOG_INFO) {
        return;
    }

    fprintf(stdout, "%s\n", message ? message : "(null)");
}

/*! @brief libafpclient's loop_started hook: its loop thread is ready */
static void uamtest_libafpclient_loop_started(void)
{
    pthread_mutex_lock(&init_lock);
    loop_running = true;
    pthread_cond_signal(&loop_running_cond);
    pthread_mutex_unlock(&init_lock);
}

static struct libafpclient uamtest_libafpclient = {
    .unmount_volume = NULL,
    .log_for_client = uamtest_libafpclient_log,
    .forced_ending_hook = NULL,
    .scan_extra_fds = NULL,
    .loop_started = uamtest_libafpclient_loop_started,
};

static void fill_request(struct afp_connection_request *req,
                         const char *host, int port, int afp_version,
                         const char *user, const char *password,
                         unsigned int uam_mask)
{
    memset(req, 0, sizeof(*req));
    afp_default_url(&req->url);
    snprintf(req->url.servername, sizeof(req->url.servername), "%s", host);
    snprintf(req->url.username, sizeof(req->url.username), "%s", user ? user : "");
    snprintf(req->url.password, sizeof(req->url.password), "%s",
             password ? password : "");
    req->url.port = port;
    req->url.requested_version = afp_version;
    req->uam_mask = uam_mask;
}

/*!
 * @brief Start libafpclient's loop thread once and wait until it is ready
 *
 * @returns 0, or -1 when the thread is not ready within LOOP_START_SECONDS
 */
int uamtest_libafpclient_init(void)
{
    int ret;
    pthread_mutex_lock(&init_lock);

    if (!initialized) {
        libafpclient_register(&uamtest_libafpclient);
        init_uams();
        afp_main_quick_startup(&loop_thread);
        clock_gettime(CLOCK_REALTIME, &loop_deadline);
        loop_deadline.tv_sec += LOOP_START_SECONDS;
        initialized = 1;
    }

    /* A connection made before the loop thread cleared its descriptor set
     * and blocked its wake-up signal is never read, or ends the process. */
    while (!loop_running
            && pthread_cond_timedwait(&loop_running_cond, &init_lock,
                                      &loop_deadline) == 0) {
        /* spurious wake-up */
    }

    ret = loop_running ? 0 : -1;
    pthread_mutex_unlock(&init_lock);
    return ret;
}

unsigned int uamtest_libafpclient_uam_mask(const char *uam)
{
    if (!uam || !*uam) {
        return 0;
    }

    return find_uam_by_name(uam);
}

const char *uamtest_libafpclient_resolve_uam(const char *uam)
{
    if (!uam || !*uam) {
        return NULL;
    }

    return resolve_uam_shorthand(uam);
}

unsigned int uamtest_libafpclient_discover_uams(const char *host, int port,
                                                int afp_version,
                                                const char *user,
                                                const char *password,
                                                bool *known)
{
    struct afp_connection_request req;
    struct afp_server *server;
    unsigned int supported = 0;

    if (known) {
        *known = false;
    }

    (void)user;
    (void)password;

    if (uamtest_libafpclient_init() != 0) {
        return 0;
    }

    /* Discovery only needs the server's advertised UAM bitmap.  Use guest auth
     * so this probe does not silently exercise an encrypted UAM before the
     * per-UAM tests can report which selector is running. */
    fill_request(&req, host, port, afp_version, "", "", UAM_NOUSERAUTHENT);
    server = afp_server_full_connect(NULL, &req);

    if (!server) {
        return 0;
    }

    supported = server->supported_uams;

    if (known) {
        *known = true;
    }

    afp_logout(server, 1);
    afp_server_remove(server);
    return supported;
}

int uamtest_libafpclient_connect(struct uamtest_session **session,
                                 const char *host, int port,
                                 int afp_version, const char *uam,
                                 const char *user, const char *password)
{
    struct afp_connection_request req;
    struct afp_server *server;
    unsigned int uam_mask;

    if (!session || !host || !uam) {
        return -1;
    }

    *session = NULL;

    if (uamtest_libafpclient_init() != 0) {
        return -1;
    }

    uam_mask = find_uam_by_name(uam);

    if (uam_mask == 0) {
        return -1;
    }

    fill_request(&req, host, port, afp_version, user, password, uam_mask);
    server = afp_server_full_connect(NULL, &req);

    if (!server) {
        return -1;
    }

    *session = calloc(1, sizeof(**session));

    if (!*session) {
        afp_logout(server, 1);
        afp_server_remove(server);
        return -1;
    }

    (*session)->server = server;
    return 0;
}

unsigned int uamtest_libafpclient_supported_uams(
    const struct uamtest_session *session)
{
    if (!session || !session->server) {
        return 0;
    }

    return session->server->supported_uams;
}

unsigned int uamtest_libafpclient_using_uam(
    const struct uamtest_session *session)
{
    if (!session || !session->server) {
        return 0;
    }

    return session->server->using_uam;
}

int uamtest_libafpclient_using_version(
    const struct uamtest_session *session)
{
    if (!session || !session->server || !session->server->using_version) {
        return 0;
    }

    return session->server->using_version->av_number;
}

int uamtest_libafpclient_smoke(struct uamtest_session *session)
{
    if (!session || !session->server) {
        return -1;
    }

    return afp_getsrvrparms(session->server);
}

void uamtest_libafpclient_close(struct uamtest_session **session)
{
    if (!session || !*session) {
        return;
    }

    if ((*session)->server) {
        afp_logout((*session)->server, 1);
        afp_server_remove((*session)->server);
    }

    free(*session);
    *session = NULL;
}
