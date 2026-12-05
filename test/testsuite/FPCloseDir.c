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
STATIC void test199()
{
    int dir;
    char *name = "t199 dir";
    uint16_t vol = VolID;
    int ret;
    DSI *dsi;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    dsi = &Conn->dsi;

    if (!(dir = FPCreateDir(Conn, vol, DIRDID_ROOT, name))) {
        test_nottested();
        goto test_exit;
    }

    dir = FPOpenDir(Conn, vol, DIRDID_ROOT, name);

    if (!dir) {
        test_nottested();
        goto fin;
    }

    FAIL(FPCloseDir(Conn, vol, DIRDID_ROOT_PARENT))
    FAIL(FPCloseDir(Conn, vol, DIRDID_ROOT))
    ret = FPCloseDir(Conn, vol + 1, dir);

    if (not_valid(ret, /* MAC */AFPERR_PARAM, 0)) {
        test_failed();
    }

    FAIL(FPCloseDir(Conn, vol, dir))
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPCloseDir:test199: FPCloseDir call");
}

/* ----------- */
void FPCloseDir_test()
{
    ENTER_TESTSET
    test199();
}
