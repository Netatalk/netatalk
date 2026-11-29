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
 * @brief DSIGetStatus replies with the cached server status block
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include <atalk/dsi.h>

/*!
 * @brief Reply to a DSIGetStatus request with the cached server status block
 *
 * The reply reuses the request header and sends the statuslen bytes of status
 * through the command buffer.
 *
 * @param[in,out] dsi  DSI session holding the status block
 */
void dsi_getstatus(DSI *dsi)
{
    dsi->header.dsi_flags = DSIFL_REPLY;
#if 0
    dsi->header.dsi_command = DSIFUNC_STAT;
#endif
    dsi->header.dsi_data.dsi_code = dsi->header.dsi_reserved = 0;
    memcpy(dsi->commands, dsi->status, dsi->statuslen);
    dsi->cmdlen = dsi->statuslen;
    dsi_send(dsi);
}
