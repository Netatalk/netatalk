/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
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
STATIC void test2()
{
    uint16_t vol = VolID;
    const DSI *dsi = &Conn->dsi;
    char *name = "t2 sync dir";
    int  ofs =  3 * sizeof(uint16_t);
    struct afp_filedir_parms filedir = { 0 };
    ENTER_TEST

    if (FPSyncDir(Conn, vol, DIRDID_ROOT)) {
        test_failed();
        goto test_exit;
    }

    if (!(FPCreateDir(Conn, vol, DIRDID_ROOT, name))) {
        test_nottested();
        goto test_exit;
    }

    if (FPGetFileDirParams(Conn, vol, DIRDID_ROOT, name, 0, (1 << DIRPBIT_DID))) {
        test_failed();
        goto fin;
    }

    filedir.isdir = 1;
    afp_filedir_unpack(Conn, &filedir, dsi->data + ofs, 0, (1 << DIRPBIT_DID));

    if (FPSyncDir(Conn, vol, filedir.did)) {
        test_failed();
    }

fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPSyncDir:test2: sync dir");
}

/* ----------- */
void FPSync_test()
{
    ENTER_TESTSET
#if 0
    test2();
#endif
}
