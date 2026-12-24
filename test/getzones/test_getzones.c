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
 * @brief Tests of getzones' handling of a zone list reply
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define main getzones_main
#define atp_close getzones_test_atp_close
#define atp_open getzones_test_atp_open
#define atp_rresp getzones_test_atp_rresp
#define atp_sreq getzones_test_atp_sreq
#include "../../bin/getzones/getzones.c"
#undef main
#undef atp_close
#undef atp_open
#undef atp_rresp
#undef atp_sreq

/*! A reply for the atp_rresp() stand-in, and the bytes after it in the
 *  reply buffer */
struct reply_case {
    const char *reply;
    size_t reply_len;
    const char *after;
    size_t after_len;
};

/* The last reply, which its one zone fills */
static const char full_reply[] = "\001\000\000\001\004Zone";
static const char full_after[] = "\003Bay";
/* The last reply, with a count of two: Zone, then a zone cut short */
static const char counted_reply[] = "\001\000\000\002\004Zone\005St";
static const char counted_after[] = "ray";
/* Two bytes, then the bytes of a reply that holds Zone */
static const char short_reply[] = "\001\000";
static const char short_after[] = "\000\001\004Zone";

static const struct reply_case full = {
    full_reply, sizeof(full_reply) - 1,
    full_after, sizeof(full_after) - 1,
};
static const struct reply_case counted = {
    counted_reply, sizeof(counted_reply) - 1,
    counted_after, sizeof(counted_after) - 1,
};
static const struct reply_case short_one = {
    short_reply, sizeof(short_reply) - 1,
    short_after, sizeof(short_after) - 1,
};
static const struct reply_case *current;
static struct atp_handle handle;

/* Stand-ins for the ATP calls of do_atp_lookup() */
ATP getzones_test_atp_open(uint8_t port, const struct at_addr *saddr)
{
    (void)port;
    (void)saddr;
    return &handle;
}

int getzones_test_atp_close(ATP ah)
{
    (void)ah;
    return 0;
}

int getzones_test_atp_sreq(ATP ah, struct atp_block *atpb, int respcount,
                           uint8_t flags)
{
    (void)ah;
    (void)atpb;
    (void)respcount;
    (void)flags;
    return 0;
}

int getzones_test_atp_rresp(ATP ah, struct atp_block *atpb)
{
    char *buf = atpb->atp_rresiov[0].iov_base;
    (void)ah;
    memset(buf, 0, atpb->atp_rresiov[0].iov_len);
    memcpy(buf, current->reply, current->reply_len);
    memcpy(buf + current->reply_len, current->after, current->after_len);
    atpb->atp_rresiov[0].iov_len = current->reply_len;
    atpb->atp_rresiovcnt = 1;
    return 0;
}

/*!
 * @brief Run a GetZoneList lookup of one reply in a child process
 *
 * @param[in]  c       the reply
 * @param[out] out     receives what the lookup prints, NUL-terminated
 * @param[in]  outlen  size of out
 * @returns the child's exit status, or -1 when it did not run to an exit
 */
static int lookup(const struct reply_case *c, char *out, size_t outlen)
{
    struct sockaddr_at router = { 0 };
    size_t got = 0;
    ssize_t n;
    int fds[2];
    int status;
    pid_t pid;

    if (pipe(fds) != 0) {
        perror("pipe");
        return -1;
    }

    current = c;

    if ((pid = fork()) < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        set_charset_name(CH_UNIX, "UTF8");
        set_charset_name(CH_MAC, MACCHARSET);
        do_atp_lookup(&router, ZIPOP_GETZONELIST, CH_MAC);
        _exit(2);
    }

    close(fds[1]);

    while (got < outlen - 1
            && (n = read(fds[0], out + got, outlen - 1 - got)) > 0) {
        got += (size_t)n;
    }

    out[got] = '\0'; //NOSONAR csecurity:S9340: the read loop keeps got below outlen
    close(fds[0]);

    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }

    return WEXITSTATUS(status);
}

/*!
 * @brief List the zones of a full reply, of one whose count names more zones
 *        than it holds, and of one shorter than its header
 *
 * @returns EXIT_SUCCESS when getzones prints the one zone of the first two and
 *          none of the third, and ends with 0, 1 and 1, else EXIT_FAILURE
 */
int main(void)
{
    char out[64];
    int status;

    if ((status = lookup(&full, out, sizeof(out))) != 0
            || strcmp(out, "Zone\n") != 0) {
        fprintf(stderr, "getzones answered %d to one zone, printed \"%s\"\n",
                status, out);
        return EXIT_FAILURE;
    }

    if ((status = lookup(&counted, out, sizeof(out))) != 1
            || strcmp(out, "Zone\n") != 0) {
        fprintf(stderr, "getzones answered %d, printed \"%s\"\n", status, out);
        return EXIT_FAILURE;
    }

    if ((status = lookup(&short_one, out, sizeof(out))) != 1
            || out[0] != '\0') {
        fprintf(stderr, "getzones answered %d to two bytes, printed \"%s\"\n",
                status, out);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
