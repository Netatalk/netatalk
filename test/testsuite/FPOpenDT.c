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

/* -------------------------- */
STATIC void test200()
{
    uint16_t  dir;
    uint16_t vol = VolID;
    DSI *dsi;
    ENTER_TEST
    dsi = &Conn->dsi;
    dir = FPOpenDT(Conn, vol);

    if (dir == 0xffff) {
        test_failed();
    }

    dir = FPOpenDT(Conn, vol + 1);

    if (dir != 0xffff || ntohl(AFPERR_PARAM) != dsi->header.dsi_code) {
        test_failed();
    }

    exit_test("FPOpenDT:test200: OpenDT call");
}

/* ----------- */
void FPOpenDT_test()
{
    ENTER_TESTSET
    test200();
}
