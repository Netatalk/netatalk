/*
 * The Netatalk Test-Suite
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
 * Copyright (C) 2003 Didier Gautheron <dgautheron@magic.fr>
 * Copyright (C) 2024-2026 Daniel Markstedt <daniel@mindani.net>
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

#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"

extern char icon0_256[];

/* -------------------------- */
STATIC void test115()
{
    uint16_t vol = VolID;
    uint16_t dt;
    unsigned int ret;
    char   u_null[] = { 0, 0, 0, 0 };
    ENTER_TEST
    dt = FPOpenDT(Conn, vol);
    ret = FPGetIcon(Conn,  dt, "ttxt", "3DMF", 1, 256);

    if (ret == htonl(AFPERR_NOITEM)) {
        FAIL(FPAddIcon(Conn,  dt, "ttxt", "3DMF", 1, 0, 256, icon0_256))
    }

    FAIL(FPGetIcon(Conn,  dt, "ttxt", "3DMF", 1, 256))

    if (!Mac) {
        FAIL(htonl(AFPERR_NOITEM) != FPGetIcon(Conn,  dt, "UNIX", "TEXT",  2, 512))
#if 0
        /* netatalk 2.0.4 and above don't have a default icon */
        ret = FPGetIcon(Conn,  dt, "UNIX", "TEXT", 1, 256);

        if (ret == htonl(AFPERR_NOITEM)) {
            FAIL(FPGetIcon(Conn,  dt, u_null, u_null, 1, 256))
        } else if (ret) {
            test_failed();
        }

#endif
    }

    FPCloseDT(Conn, dt);
test_exit:
    exit_test("FPGetIcon:test115: get Icon call");
}

/* ----------- */
void FPGetIcon_test()
{
    ENTER_TESTSET
    test115();
}
