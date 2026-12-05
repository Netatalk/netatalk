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
STATIC void test53()
{
    int fork;
    char *name  = "t53 dir no access";
    char *name1 = "t53 file.txt";
    char *name3  = "t53 --rwx-- dir";
    int pdir;
    int dir;
    int ret;
    int dt = 0;
    uint16_t vol = VolID;
    uint16_t vol2;
    DSI *dsi2;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    if (!(pdir = no_access_folder(vol, DIRDID_ROOT, name))) {
        goto test_exit;
    }

    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        goto fin;
    }

    if (!(dir = FPCreateDir(Conn2, vol2, DIRDID_ROOT, name3))) {
        test_nottested();
        goto fin;
    }

    dt = FPOpenDT(Conn, vol);

    if (ntohl(AFPERR_NOITEM) != FPGetComment(Conn, vol, DIRDID_ROOT, name)) {
        test_failed();
    }

    FAIL(FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name1))
    ret = FPGetComment(Conn, vol, DIRDID_ROOT, name1);

    if (not_valid(ret, /* MAC */AFPERR_NOITEM, 0)) {
        test_failed();
    }

    ret = FPGetComment(Conn, vol, DIRDID_ROOT, name3);

    if (not_valid(ret, /* MAC */AFPERR_NOITEM, 0)) {
        test_failed();
    }

    fork = FPOpenFork(Conn, vol, OPENFORK_DATA, 0, DIRDID_ROOT, name1, OPENACC_RD);

    if (!fork) {
        test_failed();
        goto fin;
    }

    ret = FPGetComment(Conn, vol, DIRDID_ROOT, name1);

    if (not_valid(ret, /* MAC */AFPERR_NOITEM, 0)) {
        test_failed();
    }

    FAIL(FPCloseFork(Conn, fork))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name1))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name3))
    FAIL(FPCloseVol(Conn2, vol2))
fin:
    delete_folder(vol, DIRDID_ROOT, name);
    FAIL(FPCloseDT(Conn, dt))
test_exit:
    exit_test("FPGetComment:test53: get comment");
}


/* -------------------------- */
STATIC void test394()
{
    char *name = "t394 file.txt";
    int dt;
    int dir;
    int ret;
    uint16_t vol = VolID;
    ENTER_TEST

    if (!(dir = FPCreateDir(Conn, vol, DIRDID_ROOT, name))) {
        test_nottested();
        goto test_exit;
    }

    dt = FPOpenDT(Conn, vol);
    ret = FPGetComment(Conn, vol, DIRDID_ROOT, name);

    if (not_valid(ret, /* MAC */AFPERR_NOITEM, 0)) {
        test_failed();
    }

    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
    FAIL(FPCloseDT(Conn, dt))
test_exit:
    exit_test("FPGetComment:test394: no comment");
}

/* ----------- */
void FPGetComment_test()
{
    ENTER_TESTSET
    test53();
    test394();
}
