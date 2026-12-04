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

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

#include <atalk/logger.h>

/* No error path should log during this test. */
#ifdef LOG
#undef LOG
#define LOG(...) abort()
#endif

static int ready(int, fd_set *, fd_set *, fd_set *, struct timeval *);
static unsigned char papd_font_reply_connid = 7;
static unsigned char papd_font_reply_quantum = 1;
static unsigned char papd_font_reply_oquantum = 1;

/* Give the included production code test-local substitutes. */
#define connid papd_font_reply_connid
#define quantum papd_font_reply_quantum
#define oquantum papd_font_reply_oquantum
#define atp_rresp papd_font_reply_atp_rresp
#define atp_rreq papd_font_reply_atp_rreq
#define atp_rsel papd_font_reply_atp_rsel
#define atp_sreq papd_font_reply_atp_sreq
#define atp_sresp papd_font_reply_atp_sresp
#define lp_cancel papd_font_reply_lp_cancel
#define lp_print papd_font_reply_lp_print
#define ps papd_font_reply_ps
#define select ready
#include "../../etc/papd/session.c"
#include "../../etc/papd/file.c"
#undef atp_rresp
#undef atp_rreq
#undef atp_rsel
#undef atp_sreq
#undef atp_sresp
#undef lp_cancel
#undef lp_print
#undef ps
#undef select
#undef connid
#undef quantum
#undef oquantum

#define REPLY_LENGTH 20001

static char received[REPLY_LENGTH];
static size_t received_len;
static unsigned int read_seq = 1;
static int responses;

static int ready(int nfds, fd_set *readfds, fd_set *writefds,
                 fd_set *exceptfds, struct timeval *timeout)
{
    (void)nfds;
    (void)readfds;
    (void)writefds;
    (void)exceptfds;
    (void)timeout;
    return 1;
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
    packet[0] = papd_font_reply_connid;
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
    request[0] = papd_font_reply_connid;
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
    struct atp_handle atp = { .atph_socket = 0 };
    struct sockaddr_at address = {0};

    if (session(&atp, &address) != 0 || received_len != REPLY_LENGTH ||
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
