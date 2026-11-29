/*
 * Copyright (C) 1999 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * Copyright (C) 1990,1991 Regents of The University of Michigan.
 * All Rights Reserved. See COPYRIGHT.
 *
 * open a ddp socket and return the port and address assigned. return
 * various address info if requested as well.
 */

/*!
 * @file
 * @brief Opening AppleTalk datagram sockets
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>

#include <netatalk/at.h>
#include <atalk/netddp.h>

/*!
 * @brief Open an AppleTalk datagram socket and bind it to an address when the
 * caller passes one
 *
 * The caller fills in the address, and the call reads back the address that
 * the kernel bound. A build with NO_DDP has no sockets.
 *
 * @param[in,out] addr    address to bind, receives the bound address, or NULL
 *                        for no bind
 * @param[in]     bridge  unused
 * @returns the socket, or -1 for an error
 */
int netddp_open(struct sockaddr_at *addr, struct sockaddr_at *bridge)
{
#ifdef NO_DDP
    return -1;
#else /* !NO_DDP */
    int s;
    socklen_t len;

    if ((s = socket(AF_APPLETALK, SOCK_DGRAM, 0)) < 0) {
        return -1;
    }

    if (!addr) {
        return s;
    }

    addr->sat_family = AF_APPLETALK;

    /* rest of address should be initialized by the caller */
    if (bind(s, (struct sockaddr *) addr, sizeof(struct sockaddr_at)) < 0) {
        close(s);
        return -1;
    }

    /* get the real address from the kernel */
    len = sizeof(struct sockaddr_at);

    if (getsockname(s, (struct sockaddr *) addr, &len) != 0) {
        close(s);
        return -1;
    }

    return s;
#endif /* NO_DDP */
}
