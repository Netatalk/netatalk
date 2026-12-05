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
STATIC void test186()
{
    int fork;
    uint16_t bitmap = 0;
    uint16_t vol = VolID;
    int type = OPENFORK_DATA;
    char *name = "t186 FPCloseFork";
    ENTER_TEST

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FPDelete(Conn, vol, DIRDID_ROOT, name);
        goto test_exit;
    }

    /* an unmatched close must leave real forks intact */
    FAIL(htonl(AFPERR_PARAM) != FPCloseFork(Conn, 0))
    FAIL(FPGetForkParam(Conn, fork, 1 << FILPBIT_DFLEN))
    FAIL(FPCloseFork(Conn, fork))
    /* double close */
    FAIL(htonl(AFPERR_PARAM) != FPCloseFork(Conn, fork))
    FAIL(htonl(AFPERR_PARAM) != FPCloseFork(Conn, 0))
    /* FAIL, not test_nottested(): the latter would overwrite a FAILED
     * verdict from the assertions above with NOT TESTED */
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPCloseFork:test186: FPCloseFork");
}

/* -------------------------- */
STATIC void test187()
{
    char *name = "t187 illegal fork";
    DSI *dsi;
    dsi = &Conn->dsi;
    ENTER_TEST
    illegal_fork(dsi, AFP_CLOSEFORK, name);
    exit_test("FPCloseFork:test187: illegal fork");
}

/* ----------- */
void FPCloseFork_test()
{
    ENTER_TESTSET
    test186();
    test187();
}
