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
 * @brief Tests of macipgw's handling of an NBP lookup reply
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int copies;
static int full_copies;

/*!
 * @brief bcopy() into an array, counting each copy and each that leaves the
 *        array no room for the NUL its caller writes after it
 */
static void counting_bcopy(const void *src, void *dst, size_t n, size_t size)
{
    copies++;
    full_copies += n >= size;
    memmove(dst, src, n); //NOSONAR c:S3519: arp_input() copies at most NBPSTRLEN bytes into NBPSTRLEN + 1
}

#undef bcopy //NOSONAR c:S959: a macro in the fortified headers of the BSDs and macOS
#define bcopy(src, dst, n) \
    counting_bcopy((src), (dst), (n), sizeof(__typeof__(dst)))
#include "../../contrib/macipgw/macip.c"
#undef bcopy

/*!
 * @brief Read an NBP lookup reply whose one entry has an object name of
 *        NBPSTRLEN bytes and the MacIP type
 *
 * @returns EXIT_SUCCESS when arp_input() copies the name once, leaving room
 *          for its NUL, else EXIT_FAILURE
 */
int main(void)
{
    char reply[64];
    char *p = reply;
    struct sockaddr_at from = { 0 };
    /* DDP type, NBP header (LkUp-Reply, one tuple), the entity address */
    *p++ = DDPTYPE_NBP;
    *p++ = (char)(NBPOP_LKUPREPLY << 4 | 1);
    *p++ = 0;
    memset(p, 0, SZ_NBPTUPLE);
    p += SZ_NBPTUPLE;
    *p++ = NBPSTRLEN;
    memset(p, 'x', NBPSTRLEN);
    p += NBPSTRLEN;
    *p++ = MACIP_NODETYPE_LEN;
    memcpy(p, MACIP_NODETYPE, MACIP_NODETYPE_LEN);
    p += MACIP_NODETYPE_LEN;
    *p++ = 1;
    *p++ = '*';
    arp_input(&from, reply, (int)(p - reply));

    if (copies != 1 || full_copies != 0) {
        fprintf(stderr, "%d copies, %d of them leaving no room for a NUL\n",
                copies, full_copies);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
