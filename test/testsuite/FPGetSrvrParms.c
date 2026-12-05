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

/* ----------------------- */
STATIC void test209(void)
{
    int ret;
    ENTER_TEST
    ret = FPGetSrvrParms(Conn);

    if (ret) {
        test_failed();
    }

    exit_test("FPGetSrvrParms:test209: GetSrvrParms call");
}

/* ----------------------- */
STATIC void test316(void)
{
    int ret;
    DSI *dsi = &Conn->dsi;
    int nbe, i;
    int found = 0;
    unsigned char len;
    unsigned char *b;
    ENTER_TEST
    FPCloseVol(Conn, VolID);
    ret = FPGetSrvrParms(Conn);

    if (ret) {
        test_failed();
    }

    nbe = *(dsi->data + 4);
    b = dsi->data + 5;

    for (i = 0; i < nbe; i++) {
        b++; /* flags */
        len = *b;
        b++;

        if (!memcmp(b, Vol, len)) {
            found = 1;
        }

        b += len;
    }

    if (!found) {
        test_failed();
    }

    VolID = FPOpenVol(Conn, Vol);

    if (VolID == 0xffff) {
        test_nottested();
    }

    exit_test("FPGetSrvrParms:test316: GetSrvrParms for a volume with option nostat set");
}

/* ----------- */
void FPGetSrvrParms_test()
{
    ENTER_TESTSET
    test209();
    test316();
}
