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
 * @brief Tests of papd's uam_getname(), built with a signed plain char
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int outside;

/*!
 * @brief tolower(), counting each argument that is neither EOF nor an
 *        unsigned char
 */
static int contract_tolower(int c)
{
    if (c != EOF && (c < 0 || c > UCHAR_MAX)) {
        outside++;
        return c;
    }

    return tolower(c);
}

#undef tolower //NOSONAR c:S959: a macro in glibc's <ctype.h> when optimizing
#define tolower(c) contract_tolower(c)
#define auth_register uam_getname_test_auth_register
#define auth_uamfind uam_getname_test_auth_uamfind
#include "../../etc/papd/uam.c"
#undef tolower
#undef auth_register
#undef auth_uamfind

/* Stand-ins for papd's UAM list, which the name lookup does not use */
int uam_getname_test_auth_register(const int type, struct uam_obj *uam)
{
    (void)type;
    (void)uam;
    return -1;
}

struct uam_obj *uam_getname_test_auth_uamfind(const int type,
                                              const char *name, const int len)
{
    (void)type;
    (void)name;
    (void)len;
    return NULL;
}

/*!
 * @brief Look up a login name whose first byte is above 0x7f
 *
 * @returns EXIT_SUCCESS when every byte reaches tolower() as an unsigned
 *          char, else EXIT_FAILURE
 */
int main(void)
{
    char name[] = "\xc4" "netatalk-test";
    (void)uam_getname(NULL, name, (int)strlen(name));

    if (outside != 0) {
        fprintf(stderr, "tolower() got %d negative argument(s)\n", outside);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
