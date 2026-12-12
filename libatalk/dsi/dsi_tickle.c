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
 * @brief DSITickle requests
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <signal.h>
#include <stdio.h>
#include <sys/types.h>

#include <atalk/dsi.h>

/*!
 * @brief Send a DSITickle request to the client
 *
 * Its callers run in the main loop, so it blocks no signals. A sleeping
 * session or one in the middle of a reply skips the tickle and yields 1.
 * Otherwise the result is that of dsi_stream_write, the bytes sent or -1.
 *
 * @param[in,out] dsi  DSI session
 */
int dsi_tickle(DSI *dsi)
{
    char block[DSI_BLOCKSIZ];

    if ((dsi->flags & DSI_SLEEPING) || dsi->in_write) {
        return 1;
    }

    dsi_tickle_frame(dsi, block);
    return dsi_stream_write(dsi, block, DSI_BLOCKSIZ, DSI_NOWAIT);
}

