/*
 * The Netatalk Test-Suite
 * Copyright (C) 2004 Didier Gautheron <dgautheron@magic.fr>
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

#include "adoublehelper.h"
#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"

/* ------------------------- */
STATIC void test373()
{
    char *name  = "t373 old file name";
    char *name1 = "t373 new file name";
    uint16_t vol = VolID;
    int tp, tp1;
    int  ofs =  3 * sizeof(uint16_t);
    struct afp_filedir_parms filedir = { 0 };
    const DSI *dsi = &Conn->dsi;
    uint16_t bitmap;
    uint32_t mdate = 0;
    ENTER_TEST

    if (Path[0] == '\0') {
        test_skipped(T_PATH);
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto fin;
    }

    if (delete_unix_md(Path, "", name)) {
        test_nottested();
        goto fin;
    }

    if (!Quiet) {
        fprintf(stdout, "sleep(2)\n");
    }

    sleep(2);
    tp = get_fid(Conn, vol, DIRDID_ROOT, name);

    if (!tp) {
        test_nottested();
        goto fin;
    }

    bitmap = (1 << DIRPBIT_MDATE);

    if (FPGetFileDirParams(Conn, vol, DIRDID_ROOT, name, bitmap, 0)) {
        test_failed();
    } else {
        filedir.isdir = 0;
        afp_filedir_unpack(Conn, &filedir, dsi->data + ofs, bitmap, 0);
        mdate = filedir.mdate;
    }

    FAIL(FPCopyFile(Conn, vol, DIRDID_ROOT, vol, DIRDID_ROOT, name, "", name1))

    if (FPGetFileDirParams(Conn, vol, DIRDID_ROOT, name1, bitmap, 0)) {
        test_failed();
    } else {
        filedir.isdir = 0;
        afp_filedir_unpack(Conn, &filedir, dsi->data + ofs, bitmap, 0);

        if (mdate != filedir.mdate)  {
            if (!Quiet) {
                fprintf(stdout, "\tFAILED modification date differ\n");
            }

            test_failed();
            goto fin;
        }
    }

    tp1 = get_fid(Conn, vol, DIRDID_ROOT, name1);

    if (!tp1) {
        test_nottested();
        goto fin;
    }

    if (tp == tp1) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED both files have same ID\n");
        }

        test_failed();
    }

fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name1))
test_exit:
    exit_test("FPCopyFile:test373: copyFile check meta data, file without resource fork");
}

/* ----------- */
void T2FPCopyFile_test()
{
    ENTER_TESTSET
    test373();
}
