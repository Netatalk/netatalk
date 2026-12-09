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

/* ------------------------- */
STATIC void test169()
{
    uint16_t vol = VolID;
    uint16_t dt;
    char *file = "t169 file";
    int dir;
    ENTER_TEST

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, file)) {
        test_nottested();
        goto test_exit;
    }

    dt = FPOpenDT(Conn, vol);
    FAIL(htonl(AFPERR_NOITEM) != FPGetAppl(Conn,  dt, "ttxt", 1, 0x42))
    FAIL(FPAddAPPL(Conn, dt, DIRDID_ROOT, "ttxt", 0xafb471c0, file))
    FAIL(htonl(AFPERR_BITMAP) != FPGetAppl(Conn,  dt, "ttxt", 1, 0xffff))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, file))
    FAIL(htonl(AFPERR_NOITEM) != FPGetAppl(Conn,  dt, "ttxt", 1, 0x42))

    if (!(dir = FPCreateDir(Conn, vol, DIRDID_ROOT, file))) {
        test_failed();
        goto test_exit;
    }

    FAIL(htonl(AFPERR_NOITEM) != FPGetAppl(Conn,  dt, "ttxt", 1, 0x42))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, file))
    FAIL(FPRemoveAPPL(Conn, dt, DIRDID_ROOT, "ttxt", file))
    FAIL(FPCloseDT(Conn, dt))
test_exit:
    exit_test("FPGetAPPL:test169: test appl");
}

/* A shorter APPL path must not decode hex digits left by the preceding entry. */
STATIC void test176()
{
    uint16_t dt;
    char *decoy = "0123aefAAAAAAAAAAAAAAAA";
    char *short_paths[] = {"lab:", "lab:a"};
    char *creators[] = {"hXc1", "hXc2"};
    size_t i;
    ENTER_TEST
    dt = FPOpenDT(Conn, VolID);

    for (i = 0; i < sizeof(short_paths) / sizeof(short_paths[0]); i++) {
        /* FPAddAPPL prepends entries. Index 2 reads the short path after
         * the longer one has filled the same receive buffer. */
        FAIL(FPAddAPPL(Conn, dt, DIRDID_ROOT, creators[i], 0, short_paths[i]))
        FAIL(FPAddAPPL(Conn, dt, DIRDID_ROOT, creators[i], 0, decoy))
        FAIL(htonl(AFPERR_NOITEM) != FPGetAppl(Conn, dt, creators[i], 2, 0x42))
        FAIL(FPRemoveAPPL(Conn, dt, DIRDID_ROOT, creators[i], decoy))
        FAIL(FPRemoveAPPL(Conn, dt, DIRDID_ROOT, creators[i], short_paths[i]))
    }

    FAIL(FPCloseDT(Conn, dt))
    exit_test("FPGetAPPL:test176: length-delimited hex escapes");
}

/* ----------- */
void FPGetAPPL_test()
{
    ENTER_TESTSET
    test169();
    test176();
}
