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
#undef LOG
#define LOG(...) abort()

static int ready(int, fd_set *, fd_set *, fd_set *, struct timeval *);
#define select ready
#include "../../etc/papd/session.c"
#undef select
#include "../../etc/papd/file.c"

#define REPLY_LENGTH 20001

unsigned char connid = 7, quantum = 1, oquantum = 1;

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

int atp_sreq(ATP atp, struct atp_block *block, int count, uint8_t flags)
{
    (void)atp;
    (void)block;
    (void)count;
    (void)flags;
    return 0;
}

int atp_rsel(ATP atp, struct sockaddr_at *address, int mask)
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

int atp_rresp(ATP atp, struct atp_block *block)
{
    (void)atp;
    char *packet = block->atp_rresiov[0].iov_base;
    packet[0] = connid;
    packet[1] = PAP_DATA;
    packet[2] = 1;
    packet[3] = 0;
    block->atp_rresiov[0].iov_len = 4;
    block->atp_rresiovcnt = 1;
    return 0;
}

int atp_rreq(ATP atp, struct atp_block *block)
{
    (void)atp;
    char *request = block->atp_rreqdata;
    uint16_t seq = htons(read_seq++);
    request[0] = connid;
    request[1] = received_len == REPLY_LENGTH ? PAP_CLOSE : PAP_READ;
    memcpy(request + 2, &seq, sizeof(seq));
    return 0;
}

int atp_sresp(ATP atp, struct atp_block *block)
{
    (void)atp;
    struct iovec *packet = block->atp_sresiov;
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

int ps(struct papfile *infile, struct papfile *outfile,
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

int lp_cancel(void)
{
    abort();
}

int lp_print(void)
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
