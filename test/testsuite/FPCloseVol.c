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

/* ----------- */
STATIC void test204()
{
    uint16_t vol = VolID;
    int ret;
    ENTER_TEST
    FAIL(FPCloseVol(Conn, vol))
    /* double close */
    ret = FPCloseVol(Conn, vol);

    if (not_valid_bitmap(ret, BITERR_ACCESS | BITERR_PARAM, AFPERR_PARAM)) {
        test_failed();
    }

    FAIL(htonl(AFPERR_PARAM) != FPCloseVol(Conn, vol + 1))
    vol = VolID = FPOpenVol(Conn, Vol);

    if (vol == 0xffff) {
        test_failed();
    }

    exit_test("FPCloseVol:test204: Close Volume call");
}

/* ----------- */
void FPCloseVol_test()
{
    ENTER_TESTSET
    test204();
}
