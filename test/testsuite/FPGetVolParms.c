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
STATIC void test56()
{
    uint16_t bitmap;
    uint16_t vol = VolID;
    ENTER_TEST
    bitmap = (1 << VOLPBIT_ATTR)
             | (1 << VOLPBIT_SIG)
             | (1 << VOLPBIT_CDATE)
             | (1 << VOLPBIT_MDATE)
             | (1 << VOLPBIT_BDATE)
             | (1 << VOLPBIT_VID)
             | (1 << VOLPBIT_BFREE)
             | (1 << VOLPBIT_BTOTAL)
             | (1 << VOLPBIT_NAME);
#if 0
    | (1 << VOLPBIT_XBFREE)
    | (1 << VOLPBIT_XBTOTAL)
    | (1 << VOLPBIT_BSIZE);
#endif
    FAIL(FPGetVolParam(Conn, vol, bitmap))
    FAIL(htonl(AFPERR_PARAM) != FPGetVolParam(Conn, vol + 1, bitmap))
    FAIL(htonl(AFPERR_BITMAP) != FPGetVolParam(Conn, vol, 0xffff))
    exit_test("FPGetVolParms:test56: Volume parameters");
}

/* ----------- */
void FPGetVolParms_test()
{
    ENTER_TESTSET
    test56();
}
