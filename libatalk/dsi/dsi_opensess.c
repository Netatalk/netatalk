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
 * @brief Answering DSIOpenSession and recording the client options
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include <atalk/dsi.h>
#include <atalk/logger.h>
#include <atalk/util.h>

/*!
 * @brief Answer a DSIOpenSession request and record the client options
 *
 * The socket becomes nonblocking first, and a failure there aborts the
 * process. The option list in the command buffer may carry DSIOPT_ATTNQUANT,
 * and that sets the attention quantum. Other options pass unread, and a
 * malformed option length ends the process with EXITERR_CLNT. The reply
 * announces the server quantum and the replay cache size as DSIOPT_SERVQUANT
 * and DSIOPT_REPLCSIZE options.
 *
 * @param[in,out] dsi  DSI session with the request in its command buffer
 */
void dsi_opensession(DSI *dsi)
{
    size_t i = 0;
    uint32_t servquant;
    uint32_t replcsize;
    int offs;
    uint8_t cmd;
    size_t option_len;

    if (setnonblock(dsi->socket, 1) < 0) {
        LOG(log_error, logtype_dsi, "dsi_opensession: setnonblock: %s",
            strerror(errno));
        AFP_PANIC("setnonblock error");
    }

    /* parse options */
    while (i + 1 < dsi->cmdlen) {
        cmd = dsi->commands[i++];
        option_len = dsi->commands[i++];

        if (i + option_len > dsi->cmdlen) {
            LOG(log_error, logtype_dsi, "option %"PRIu8" too large: %zu",
                cmd, option_len);
            exit(EXITERR_CLNT);
        }

        switch (cmd) {
        case DSIOPT_ATTNQUANT:
            if (option_len != sizeof(dsi->attn_quantum)) {
                LOG(log_error, logtype_dsi, "option %"PRIu8" bad length: %zu",
                    cmd, option_len);
                exit(EXITERR_CLNT);
            }

            memcpy(&dsi->attn_quantum, &dsi->commands[i], option_len);
            dsi->attn_quantum = ntohl(dsi->attn_quantum);
            break;

        case DSIOPT_SERVQUANT:

        /* just ignore these */
        default:
            break;
        }

        i += option_len;
    }

    /* let the client know the server quantum */
    dsi->header.dsi_flags = DSIFL_REPLY;
    dsi->header.dsi_data.dsi_code = 0;
    /* length of data. dsi_send uses it. */
    dsi->cmdlen = 2 * (2 + sizeof(uint32_t));
    /* DSI Option Server Request Quantum */
    dsi->commands[0] = DSIOPT_SERVQUANT;
    dsi->commands[1] = sizeof(servquant);
    servquant = htonl(dsi->server_quantum);
    memcpy(dsi->commands + 2, &servquant, sizeof(servquant));
    /* AFP replaycache size option */
    offs = 2 + sizeof(replcsize);
    dsi->commands[offs] = DSIOPT_REPLCSIZE;
    dsi->commands[offs + 1] = sizeof(replcsize);
    replcsize = htonl(REPLAYCACHE_SIZE);
    memcpy(dsi->commands + offs + 2, &replcsize, sizeof(replcsize));
    dsi_send(dsi);
}
