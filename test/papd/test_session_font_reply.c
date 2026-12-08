/*
 * Regression tests for oversized PAP font-query replies
 *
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
 * @brief Regression test for oversized PAP font-query replies
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atalk/atp.h>
#include <atalk/logger.h>
#include <atalk/pap.h>

#include "etc/papd/file.h"
#include "etc/papd/lp.h"
#include "etc/papd/session.h"

#define REPLY_LENGTH 20001

/* The Meson target binds the PAP sources to these namespaced test doubles. */
int papd_font_reply_ps(struct papfile *infile, struct papfile *outfile,
                       struct sockaddr_at *address);

/* Session parameters normally supplied by papd's main program. */
unsigned char papd_font_reply_connid = 7;
unsigned char papd_font_reply_quantum = 1;
unsigned char papd_font_reply_oquantum = 1;

logtype_conf_t papd_font_reply_type_configs[logtype_end_of_list_marker] = {
    [logtype_papd] = { .level = log_maxdebug },
};

static char received[REPLY_LENGTH];
static size_t received_len;
static unsigned int read_seq = 1;
static int responses;

/*! @brief Fail the test with the unexpected PAP session log message */
__attribute__((format(printf, 6, 7)))
void papd_font_reply_make_log_entry(enum loglevels level _U_,
                                    enum logtypes type _U_, const char *file,
                                    bool timestamp _U_, int line,
                                    char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "%s:%d: unexpected PAP session log: ", file, line);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    abort();
}

int papd_font_reply_atp_sreq(ATP atp, struct atp_block *block, int count,
                             uint8_t flags)
{
    (void)atp;
    (void)block;
    (void)count;
    (void)flags;
    return 0;
}

int papd_font_reply_atp_rsel(ATP atp, struct sockaddr_at *address, int mask)
{
    (void)atp;
    (void)address;
    (void)mask;
    static int first = 1;

    if (first) {
        first = 0;
        return ATP_TRESP;
    }

    return ATP_TREQ;
}

int papd_font_reply_atp_rresp(ATP atp, struct atp_block *block)
{
    (void)atp;
    char *packet = block->atp_rresiov[0].iov_base;
    packet[0] = (char)papd_font_reply_connid;
    packet[1] = PAP_DATA;
    packet[2] = 1;
    packet[3] = 0;
    block->atp_rresiov[0].iov_len = 4;
    block->atp_rresiovcnt = 1;
    return 0;
}

int papd_font_reply_atp_rreq(ATP atp, struct atp_block *block)
{
    (void)atp;
    char *request = block->atp_rreqdata;
    uint16_t seq = htons((uint16_t)read_seq++);
    request[0] = (char)papd_font_reply_connid;
    request[1] = received_len == REPLY_LENGTH ? PAP_CLOSE : PAP_READ;
    memcpy(request + 2, &seq, sizeof(seq));
    return 0;
}

int papd_font_reply_atp_sresp(ATP atp, struct atp_block *block)
{
    (void)atp;
    const struct iovec *packet = block->atp_sresiov;
    const unsigned char *data = packet[0].iov_base;

    if (data[1] == PAP_CLOSEREPLY) {
        return 0;
    }

    if (block->atp_sresiovcnt != 1 || data[1] != PAP_DATA ||
            packet[0].iov_len < 4 || packet[0].iov_len > 4 + PAP_MAXDATA) {
        abort();
    }

    size_t length = packet[0].iov_len - 4;

    if (received_len + length > sizeof(received) ||
            !!data[2] != (received_len + length == sizeof(received))) {
        abort();
    }

    memcpy(received + received_len, data + 4, length);
    received_len += length;
    responses++;
    return 0;
}

int papd_font_reply_ps(struct papfile *infile, struct papfile *outfile,
                       struct sockaddr_at *address)
{
    (void)infile;
    (void)address;
    outfile->pf_buf = malloc(REPLY_LENGTH);

    if (outfile->pf_buf == NULL) {
        abort();
    }

    memset(outfile->pf_buf, 'A', REPLY_LENGTH - 1);
    outfile->pf_buf[REPLY_LENGTH - 1] = '\n';
    outfile->pf_bufsize = REPLY_LENGTH;
    outfile->pf_data = outfile->pf_buf;
    outfile->pf_datalen = REPLY_LENGTH;
    outfile->pf_state = PF_FONT_QUERY | PF_EOF;
    return 0;
}

int papd_font_reply_lp_cancel(void)
{
    abort();
}

int papd_font_reply_lp_print(void)
{
    return 0;
}

int main(void)
{
    int pipefd[2];

    if (pipe(pipefd) < 0) {
        perror("pipe");
        return EXIT_FAILURE;
    }

    /* Leave a byte unread so select() stays ready while ATP is stubbed. */
    int result = -1;

    if (pipefd[0] >= FD_SETSIZE) {
        fputs("PAP test pipe is outside the select() descriptor range\n", stderr);
    } else if (write(pipefd[1], "x", 1) != 1) {
        perror("write to PAP test pipe");
    } else {
        struct atp_handle atp = { .atph_socket = pipefd[0] };
        struct sockaddr_at address = {0};
        result = session(&atp, &address);
    }

    close(pipefd[0]);
    close(pipefd[1]);

    if (result != 0 || received_len != REPLY_LENGTH ||
            responses != (REPLY_LENGTH + PAP_MAXDATA - 1) / PAP_MAXDATA) {
        return 1;
    }

    for (size_t i = 0; i < REPLY_LENGTH - 1; i++) {
        if (received[i] != 'A') {
            return 1;
        }
    }

    return received[REPLY_LENGTH - 1] == '\n' ? 0 : 1;
}
