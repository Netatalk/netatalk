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
 * @brief Tests of timelord's handling of a time request
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static int timelord_test_gettimeofday(struct timeval *tv, void *tz);
#define main timelord_main
#define atp_open timelord_test_atp_open
#define atp_rreq timelord_test_atp_rreq
#define atp_sresp timelord_test_atp_sresp
#define gettimeofday timelord_test_gettimeofday
#define make_log_entry timelord_test_make_log_entry
#define nbp_rgstr timelord_test_nbp_rgstr
#define nbp_unrgstr timelord_test_nbp_unrgstr
#define syslog_setup timelord_test_syslog_setup
#define type_configs timelord_test_type_configs
#include "../../contrib/timelord/timelord.c"
#undef main
#undef atp_open
#undef atp_rreq
#undef atp_sresp
#undef gettimeofday
#undef make_log_entry
#undef nbp_rgstr
#undef nbp_unrgstr
#undef syslog_setup
#undef type_configs

/* timelord's LOG() calls read this table: info lines reach the stand-in */
logtype_conf_t timelord_test_type_configs[logtype_end_of_list_marker] = {
    [logtype_default] = { .level = log_info },
};

/* Time requests from clients named LongerName and Mac, one without a name,
 * and one that ends within the client's time */
static const struct {
    const char *data;
    size_t len;
} sent[] = {
    { "\0\0\0\0" "\001" "\0\0\0\0" "LongerName", 19 },
    { "\0\0\0\0" "\001" "\0\0\0\0" "Mac", 12 },
    { "\0\0\0\0" "\001" "\0\0\0\0", 9 },
    { "\0\0\0\0" "\001" "\0\0\0", 8 },
};
/* TL_OK and the Mac time of the stand-in clock, both in network order */
#define REPLY "reply 0 0 0 12 124 37 176 129\n"
static const char expected[] =
    "\ngettime from LongerName in chooser was 0\n" REPLY
    "gettime from Mac in chooser was 0\n" REPLY
    "gettime from <unknown> in chooser was 0\n" REPLY
    "gettime\n" REPLY;
static size_t requests;
static struct atp_handle handle;

/* Stand-ins for the ATP, NBP and logging calls of timelord's main() */
ATP timelord_test_atp_open(uint8_t port, const struct at_addr *saddr)
{
    (void)port;
    (void)saddr;
    return &handle;
}

/*!
 * @brief atp_rreq(), handing timelord the table's next request, and ending
 *        the child after the last
 */
int timelord_test_atp_rreq(ATP ah, struct atp_block *atpb)
{
    (void)ah;

    if (requests == sizeof(sent) / sizeof(sent[0])) {
        fflush(stdout);
        _exit(0);
    }

    memcpy(atpb->atp_rreqdata, sent[requests].data, sent[requests].len);
    atpb->atp_rreqdlen = (int)sent[requests].len;
    requests++;
    return 0;
}

/*!
 * @brief atp_sresp(), printing the bytes of the reply
 */
int timelord_test_atp_sresp(ATP ah, struct atp_block *atpb)
{
    const unsigned char *reply = atpb->atp_sresiov[0].iov_base;
    (void)ah;
    printf("reply");

    for (size_t i = 0; i < atpb->atp_sresiov[0].iov_len; i++) {
        printf(" %u", reply[i]);
    }

    putchar('\n');
    return 0;
}

/*!
 * @brief gettimeofday(), giving the second after the Unix epoch
 */
static int timelord_test_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    tv->tv_sec = 1;
    tv->tv_usec = 0;
    return 0;
}

int timelord_test_nbp_rgstr(struct sockaddr_at *sat, const char *obj,
                            const char *type, const char *zone)
{
    (void)sat;
    (void)obj;
    (void)type;
    (void)zone;
    return 0;
}

int timelord_test_nbp_unrgstr(const char *obj, const char *type,
                              const char *zone, const struct at_addr *addr)
{
    (void)obj;
    (void)type;
    (void)zone;
    (void)addr;
    return 0;
}

void timelord_test_syslog_setup(int loglevel, enum logtypes logtype,
                                int display_options, int facility)
{
    (void)loglevel;
    (void)logtype;
    (void)display_options;
    (void)facility;
}

/*!
 * @brief make_log_entry(), printing each message on a line of its own
 */
void timelord_test_make_log_entry(enum loglevels loglevel,
                                  enum logtypes logtype, const char *file,
                                  const bool log_us_timestamp, int line,
                                  char *message, ...)
{
    va_list ap;
    (void)loglevel;
    (void)logtype;
    (void)file;
    (void)log_us_timestamp;
    (void)line;
    va_start(ap, message);
    vprintf(message, ap); //NOSONAR c:S5281: message is one of timelord's own format strings
    va_end(ap);
    putchar('\n');
}

/*!
 * @brief Serve the table's requests to timelord in a child process
 *
 * @returns EXIT_SUCCESS when timelord logs and answers each request as
 *          expected, else EXIT_FAILURE
 */
int main(void)
{
    char *argv[] = { "timelord", "-d", "-n", "test", NULL };
    char out[1024];
    size_t got = 0;
    ssize_t n;
    int fds[2];
    int status = 0;
    pid_t pid;

    if (pipe(fds) != 0) {
        perror("pipe");
        return EXIT_FAILURE;
    }

    if ((pid = fork()) < 0) {
        perror("fork");
        return EXIT_FAILURE;
    }

    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        timelord_main(4, argv);
        _exit(2);
    }

    close(fds[1]);

    while (got < sizeof(out) - 1
            && (n = read(fds[0], out + got, sizeof(out) - 1 - got)) > 0) {
        got += (size_t)n;
    }

    out[got] = '\0'; //NOSONAR csecurity:S9340: the read loop keeps got below sizeof(out)
    close(fds[0]);

    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)
            || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "timelord ended with status %d, logging:\n%s", status,
                out);
        return EXIT_FAILURE;
    }

    if (strstr(out, expected) == NULL) {
        fprintf(stderr, "timelord logged:\n%s", out);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
