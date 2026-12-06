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
 * @brief Exercise Avahi registration and client state transitions without a daemon
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The included implementation makes its static callbacks available here. */
#include "../../etc/netatalk/afp_avahi.c"

struct AvahiClient {
    int error;
};

struct AvahiEntryGroup {
    int empty;
};

struct AvahiThreadedPoll {
    int unused;
};

static struct {
    struct AvahiClient clients[2];
    struct AvahiEntryGroup group;
    struct AvahiThreadedPoll poll;
    struct vol *volumes;
    int group_news;
    int resets;
    int commits;
    int afp_adds;
    int adisk_adds;
    int device_adds;
    int client_news;
    int client_frees;
    int poll_news;
    int poll_starts;
    int poll_stops;
    int poll_frees;
    int poll_quits;
    int fail_group_new;
    int fail_add;
    const char *fail_service_type;
    int fail_commit;
    int fail_client_new;
    int fail_poll_new;
    int fail_poll_start;
    int fail_conversion;
    char name[64];
    int port;
    char txt[8][256];
    int txt_count;
} mock;

static AFPObj config;
static ucs2_t ordinary_name[] = {'O', 'r', 'd', 'i', 'n', 'a', 'r', 'y', 0};
static ucs2_t backup_name[] = {'B', 'a', 'c', 'k', 'u', 'p', 0};
static ucs2_t other_name[] = {'O', 't', 'h', 'e', 'r', 0};
static int tests_run;
static int tests_failed;

static void check(int passed, const char *name)
{
    tests_run++;
    printf("%s %d - %s\n", passed ? "ok" : "not ok", tests_run, name);

    if (!passed) {
        tests_failed++;
    }
}

static void reset_mock(void)
{
    if (ctx != NULL) {
        free(ctx);
        ctx = NULL;
    }

    memset(&mock, 0, sizeof(mock));
    memset(&config, 0, sizeof(config));
    mock.group.empty = 1;
    config.options.hostname = "host";
    config.options.port = "548";
    config.options.unixcharset = CH_UTF8;
}

static void prepare_callback(void)
{
    ctx = calloc(1, sizeof(*ctx));
    ctx->client = &mock.clients[0];
    ctx->threaded_poll = &mock.poll;
    ctx->obj = &config;
}

/* Provide the few Netatalk dependencies used by the included implementation. */
logtype_conf_t type_configs[logtype_end_of_list_marker];

void make_log_entry(enum loglevels level _U_, enum logtypes type _U_,
                    const char *file _U_, const bool timestamp _U_,
                    int line _U_, char *message _U_, ...)
{
}

struct vol *getvolumes(void)
{
    return mock.volumes;
}

size_t convert_string(charset_t from, charset_t to _U_,
                      const void *input, size_t input_len _U_,
                      void *output, size_t output_len)
{
    size_t length = 0;

    if (mock.fail_conversion) {
        return 0;
    }

    if (from == CH_UCS2) {
        const ucs2_t *wide = input;

        while (wide[length] != 0) {
            if (length + 1 >= output_len || wide[length] > 0x7f) {
                return 0;
            }

            ((char *)output)[length] = (char)wide[length];
            length++;
        }

        ((char *)output)[length] = '\0';
    } else {
        const char *text = input;
        length = strlen(text);

        if (length >= output_len) {
            return 0;
        }

        memcpy(output, text, length + 1);
    }

    return length;
}

/* Avahi doubles keep the group object after reset, as the real API does. */
AvahiEntryGroup *avahi_entry_group_new(AvahiClient *client _U_,
                                       AvahiEntryGroupCallback callback _U_,
                                       void *userdata _U_)
{
    mock.group_news++;
    return mock.fail_group_new ? NULL : &mock.group;
}

int avahi_entry_group_is_empty(AvahiEntryGroup *group)
{
    return group->empty;
}

int avahi_entry_group_reset(AvahiEntryGroup *group)
{
    mock.resets++;
    group->empty = 1;
    return 0;
}

int avahi_entry_group_add_service(AvahiEntryGroup *group,
                                  AvahiIfIndex iface _U_,
                                  AvahiProtocol protocol _U_,
                                  AvahiPublishFlags flags _U_, const char *name,
                                  const char *type, const char *domain _U_,
                                  const char *host _U_, uint16_t port, ...)
{
    if (mock.fail_add || (mock.fail_service_type != NULL
                          && strcmp(type, mock.fail_service_type) == 0)) {
        return -1;
    }

    if (strcmp(type, AFP_DNS_SERVICE_TYPE) == 0) {
        mock.afp_adds++;
        snprintf(mock.name, sizeof(mock.name), "%s", name);
        mock.port = port;
    }

    group->empty = 0;
    return 0;
}

int avahi_entry_group_add_service_strlst(AvahiEntryGroup *group,
                                         AvahiIfIndex iface _U_, AvahiProtocol protocol _U_,
                                         AvahiPublishFlags flags _U_, const char *name _U_, const char *type,
                                         const char *domain _U_, const char *host _U_, uint16_t port,
                                         AvahiStringList *txt _U_)
{
    if (mock.fail_add || (mock.fail_service_type != NULL
                          && strcmp(type, mock.fail_service_type) == 0)) {
        return -1;
    }

    if (strcmp(type, ADISK_SERVICE_TYPE) == 0 && port == 9) {
        mock.adisk_adds++;
    } else if (strcmp(type, DEV_INFO_SERVICE_TYPE) == 0 && port == 0) {
        mock.device_adds++;
    }

    group->empty = 0;
    return 0;
}

int avahi_entry_group_commit(AvahiEntryGroup *group _U_)
{
    mock.commits++;
    return mock.fail_commit ? -1 : 0;
}

AvahiStringList *avahi_string_list_add_printf(AvahiStringList *list,
                                              const char *format, ...)
{
    va_list args;

    if (mock.txt_count < 8) {
        va_start(args, format);
        vsnprintf(mock.txt[mock.txt_count], sizeof(mock.txt[0]), format, args);
        va_end(args);
        mock.txt_count++;
    }

    return list != NULL ? list : (AvahiStringList *)&mock;
}

int avahi_client_errno(AvahiClient *client)
{
    return client->error;
}

void avahi_client_free(AvahiClient *client _U_)
{
    mock.client_frees++;
    mock.group.empty = 1;
}

AvahiClient *avahi_client_new(const AvahiPoll *api _U_,
                              AvahiClientFlags flags _U_,
                              AvahiClientCallback callback _U_,
                              void *userdata _U_, int *error)
{
    mock.client_news++;

    if (mock.fail_client_new) {
        *error = AVAHI_ERR_DISCONNECTED;
        return NULL;
    }

    return &mock.clients[1];
}

const char *avahi_strerror(int error _U_)
{
    return "mock Avahi error";
}

AvahiThreadedPoll *avahi_threaded_poll_new(void)
{
    mock.poll_news++;
    return mock.fail_poll_new ? NULL : &mock.poll;
}

const AvahiPoll *avahi_threaded_poll_get(AvahiThreadedPoll *poll)
{
    return (const AvahiPoll *)poll;
}

int avahi_threaded_poll_start(AvahiThreadedPoll *poll _U_)
{
    mock.poll_starts++;
    return mock.fail_poll_start ? -1 : 0;
}

int avahi_threaded_poll_stop(AvahiThreadedPoll *poll _U_)
{
    mock.poll_stops++;
    return 0;
}

void avahi_threaded_poll_free(AvahiThreadedPoll *poll _U_)
{
    mock.poll_frees++;
}

void avahi_threaded_poll_quit(AvahiThreadedPoll *poll _U_)
{
    mock.poll_quits++;
}

static void test_registration_and_reset(void)
{
    reset_mock();
    prepare_callback();
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.group_news == 1 && mock.afp_adds == 1 && mock.commits == 1,
          "RUNNING creates and commits the AFP service");
    check(strcmp(mock.name, "host") == 0 && mock.port == 548,
          "default service uses the hostname and configured port");
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 1 && mock.commits == 1,
          "repeated RUNNING does not duplicate a nonempty group");
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_REGISTERING, NULL);
    check(mock.resets == 1 && mock.group.empty,
          "REGISTERING empties the existing group");
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.group_news == 1 && mock.afp_adds == 2 && mock.commits == 2,
          "RUNNING refills the group after REGISTERING");
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_COLLISION, NULL);
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.resets == 2 && mock.afp_adds == 3 && mock.commits == 3,
          "RUNNING refills the group after COLLISION");
    client_callback(&mock.clients[0], AVAHI_CLIENT_CONNECTING, NULL);
    check(mock.resets == 2 && mock.commits == 3,
          "CONNECTING leaves published services alone");
}

static void test_optional_services(void)
{
    struct vol ordinary = {0};
    struct vol backup = {0};
    struct vol no_uuid = {0};
    reset_mock();
    prepare_callback();
    ordinary.v_next = &backup;
    ordinary.v_u8mname = ordinary_name;
    backup.v_next = &no_uuid;
    backup.v_u8mname = backup_name;
    backup.v_localname = "Backup";
    backup.v_flags = AFPVOL_TM;
    backup.v_uuid = "uuid-1";
    no_uuid.v_u8mname = other_name;
    no_uuid.v_localname = "Other";
    no_uuid.v_flags = AFPVOL_TM;
    mock.volumes = &ordinary;
    config.options.servername = "Server";
    config.options.mimicmodel = "MacPro";
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(strcmp(mock.name, "Server") == 0,
          "configured server name overrides hostname");
    check(mock.adisk_adds == 1 && mock.device_adds == 1,
          "Time Machine and device-info services are registered");
    check(mock.txt_count == 4
          && strcmp(mock.txt[0], "sys=waMa=0,adVF=0x100") == 0
          && strcmp(mock.txt[1], "dk0=adVN=Backup,adVF=0xa1,adVU=uuid-1") == 0
          && strcmp(mock.txt[2], "dk1=adVN=Other,adVF=0xa1") == 0
          && strcmp(mock.txt[3], "model=MacPro") == 0,
          "TXT records contain consecutive Time Machine keys and model");
}

static void test_group_callback(void)
{
    reset_mock();
    prepare_callback();
    ctx->group = &mock.group;
    publish_reply(&mock.group, AVAHI_ENTRY_GROUP_ESTABLISHED, NULL);
    publish_reply(&mock.group, AVAHI_ENTRY_GROUP_REGISTERING, NULL);
    publish_reply(&mock.group, AVAHI_ENTRY_GROUP_UNCOMMITED, NULL);
    check(mock.poll_quits == 0, "normal group states leave poll running");
    publish_reply(&mock.group, AVAHI_ENTRY_GROUP_COLLISION, NULL);
    check(mock.poll_quits == 1, "group name collision quits poll");
    publish_reply(&mock.group, AVAHI_ENTRY_GROUP_FAILURE, NULL);
    check(mock.poll_quits == 2, "group registration failure quits poll");
}

static void test_registration_failures(void)
{
    struct vol backup = {0};
    reset_mock();
    prepare_callback();
    mock.fail_group_new = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(ctx->group == NULL && mock.commits == 0,
          "group creation failure leaves no group or commit");
    reset_mock();
    prepare_callback();
    mock.fail_conversion = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 0 && mock.commits == 0,
          "name conversion failure prevents publication");
    reset_mock();
    prepare_callback();
    backup.v_u8mname = backup_name;
    backup.v_localname = "Backup";
    backup.v_flags = AFPVOL_TM;
    mock.volumes = &backup;
    mock.fail_conversion = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 0 && mock.commits == 0,
          "volume conversion failure prevents publication");
    reset_mock();
    prepare_callback();
    mock.fail_add = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 0 && mock.commits == 0,
          "service addition failure prevents commit");
    reset_mock();
    prepare_callback();
    mock.volumes = &backup;
    mock.fail_service_type = ADISK_SERVICE_TYPE;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 1 && mock.adisk_adds == 0 && mock.commits == 0,
          "adisk addition failure prevents commit");
    reset_mock();
    prepare_callback();
    config.options.mimicmodel = "MacPro";
    mock.fail_service_type = DEV_INFO_SERVICE_TYPE;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 1 && mock.device_adds == 0 && mock.commits == 0,
          "device-info addition failure prevents commit");
    reset_mock();
    prepare_callback();
    mock.fail_commit = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.afp_adds == 1 && mock.commits == 1,
          "commit failure follows service addition");
}

static void test_client_failures(void)
{
    reset_mock();
    prepare_callback();
    client_callback(&mock.clients[0], AVAHI_CLIENT_S_RUNNING, NULL);
    mock.clients[0].error = AVAHI_ERR_DISCONNECTED;
    client_callback(&mock.clients[0], AVAHI_CLIENT_FAILURE, NULL);
    check(mock.client_frees == 1 && mock.client_news == 1
          && ctx->client == &mock.clients[1] && ctx->group == NULL,
          "disconnect releases old client and creates a new one");
    client_callback(&mock.clients[1], AVAHI_CLIENT_S_RUNNING, NULL);
    check(mock.group_news == 2 && mock.commits == 2,
          "new client registers services after reconnect");
    reset_mock();
    prepare_callback();
    mock.clients[0].error = AVAHI_ERR_DISCONNECTED;
    mock.fail_client_new = 1;
    client_callback(&mock.clients[0], AVAHI_CLIENT_FAILURE, NULL);
    check(ctx->client == NULL && mock.poll_quits == 1,
          "failed reconnect quits the Avahi poll");
    reset_mock();
    prepare_callback();
    mock.clients[0].error = AVAHI_ERR_FAILURE;
    client_callback(&mock.clients[0], AVAHI_CLIENT_FAILURE, NULL);
    check(mock.poll_quits == 1 && mock.client_news == 0,
          "other client failures quit without reconnecting");
}

static void test_lifecycle(void)
{
    reset_mock();
    av_zeroconf_register(&config);
    check(ctx != NULL && ctx->thread_running == 1 && mock.poll_starts == 1,
          "register starts the threaded poll");
    av_zeroconf_unregister();
    check(ctx == NULL && mock.poll_stops == 1 && mock.client_frees == 1
          && mock.poll_frees == 1, "unregister releases poll and client");
    av_zeroconf_unregister();
    check(mock.client_frees == 1 && mock.poll_frees == 1,
          "unregister is safe when already stopped");
    reset_mock();
    mock.fail_poll_new = 1;
    av_zeroconf_register(&config);
    check(ctx == NULL && mock.client_news == 0,
          "poll allocation failure cleans up context");
    reset_mock();
    mock.fail_client_new = 1;
    av_zeroconf_register(&config);
    check(ctx == NULL && mock.poll_frees == 1,
          "client creation failure releases the poll");
    reset_mock();
    mock.fail_poll_start = 1;
    av_zeroconf_register(&config);
    check(ctx == NULL && mock.client_frees == 1 && mock.poll_frees == 1,
          "poll start failure releases client and poll");
}

int main(void)
{
    test_registration_and_reset();
    test_optional_services();
    test_group_callback();
    test_registration_failures();
    test_client_failures();
    test_lifecycle();
    reset_mock();
    printf("1..%d\n", tests_run);
    return tests_failed != 0;
}
