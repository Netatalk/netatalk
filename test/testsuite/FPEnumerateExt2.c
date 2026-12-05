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
STATIC void test25()
{
    char *name = "t25 dir";
    char *name1 = "t25 subdir";
    char *name2 = "t25 file";
    int  dir, dir1;
    uint16_t vol = VolID;
    ENTER_TEST

    if (Conn->afp_version < 31) {
        test_skipped(T_AFP31);
        goto test_exit;
    }

    dir  = FPCreateDir(Conn, vol, DIRDID_ROOT, name);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    FPEnumerate_ext2(Conn, vol, DIRDID_ROOT, "",
                     (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                     | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN),
                     (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)
                    );
    dir1 = FPCreateDir(Conn, vol, dir, name1);

    if (!dir1) {
        test_failed();
        goto fin;
    }

    FAIL(FPGetFileDirParams(Conn, vol, dir, name1, 0,
                            (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)))
    FAIL(FPCreateFile(Conn, vol, 0, dir1, name2))
    FAIL(FPGetFileDirParams(Conn, vol, dir, name1, 0,
                            (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)))

    if (FPEnumerate_ext2(Conn, vol, dir1, "",
                         (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                         | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN),
                         (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT))) {
        test_failed();
    }

    if (FPEnumerate_ext2(Conn, vol, dir, "",
                         (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                         | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN) | (1 << FILPBIT_LNAME),
                         (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT) | (1 << DIRPBIT_LNAME))) {
        test_failed();
    }

    FAIL(FPDelete(Conn, vol, dir1, name2))
    FAIL(FPDelete(Conn, vol, dir, name1))
fin:
    FPDelete(Conn, vol, DIRDID_ROOT, name);
test_exit:
    exit_test("FPEnumerateExt2:test25: FPEnumerate ext2");
}

/* ------------------------- */
STATIC void test211()
{
    char *name = "t211 dir";
    char *name1 = "t211 subdir";
    char *name2 = "t211 file";
    int  dir, dir1;
    uint16_t vol = VolID;
    ENTER_TEST
    dir  = FPCreateDir(Conn, vol, DIRDID_ROOT, name);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    if (Conn->afp_version < 31) {
        if (ntohl(AFPERR_NOOP) != FPEnumerate_ext2(Conn, vol, DIRDID_ROOT, "",
                                                   (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                                                   | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN), 0xffff)) {
            test_failed();
        }

        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        goto test_exit;
    }

    FAIL(FPGetSrvrInfo(Conn))
    dir1 = FPCreateDir(Conn, vol, dir, name1);

    if (dir1) {
        FAIL(FPGetFileDirParams(Conn, vol, dir, name1, 0,
                                (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)))
        FAIL(FPCreateFile(Conn, vol, 0, dir1, name2))
        FAIL(FPGetFileDirParams(Conn, vol, dir, name1, 0,
                                (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)))

        if (FPEnumerate_ext2(Conn, vol, dir1, "",
                             (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                             | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN),
                             (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT)
                            )) {
            test_failed();
        }

        if (FPEnumerate_ext2(Conn, vol, dir, "",
                             (1 << FILPBIT_PDINFO) | (1 << FILPBIT_EXTDFLEN) | (1 << FILPBIT_EXTRFLEN)
                             | (1 << FILPBIT_DFLEN) | (1 << FILPBIT_RFLEN) | (1 << FILPBIT_LNAME),
                             (1 << DIRPBIT_PDINFO) | (1 << DIRPBIT_OFFCNT) | (1 << DIRPBIT_LNAME)
                            )) {
            test_failed();
        }

        FAIL(FPDelete(Conn, vol, dir1, name2))
    } else {
        test_failed();
    }

    if (dir) {
        FAIL(FPDelete(Conn, vol, dir, name1))
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
    }

test_exit:
    exit_test("FPEnumerateExt2:test211: AFP 3.1 FPEnumerate ext2");
}

/* ----------- */
void FPEnumerateExt2_test()
{
    ENTER_TESTSET
    test25();
    test211();
}
