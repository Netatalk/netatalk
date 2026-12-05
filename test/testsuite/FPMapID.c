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

STATIC void test208()
{
    int  dir;
    char *name = "t208 test Map ID";
    int  ofs =  3 * sizeof(uint16_t);
    struct afp_filedir_parms filedir = { 0 };
    uint16_t bitmap = (1 << DIRPBIT_CDATE) | (1 << DIRPBIT_BDATE) |
                      (1 << DIRPBIT_MDATE)
                      | (1 << DIRPBIT_ACCESS) | (1 << DIRPBIT_FINFO) | (1 << DIRPBIT_UID) |
                      (1 << DIRPBIT_GID);
    unsigned int ret;
    uint16_t vol = VolID;
    const DSI *dsi = &Conn->dsi;
    ENTER_TEST

    if (!(dir = FPCreateDir(Conn, vol, DIRDID_ROOT, name))) {
        test_nottested();
        goto test_exit;
    }

    FAIL(FPGetFileDirParams(Conn, vol, DIRDID_ROOT, name, 0, bitmap))
    filedir.isdir = 1;
    afp_filedir_unpack(Conn, &filedir, dsi->data + ofs, 0, bitmap);
    /* user to Mac roman */
    FAIL(FPMapID(Conn, 1, 0))
    /* user to Mac roman */
    FAIL(FPMapID(Conn, 1, filedir.uid))
    /* user to Mac roman */
    ret = FPMapID(Conn, 1, -filedir.uid);

    if (not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    /* group to Mac roman */
    ret = FPMapID(Conn, 2, -filedir.gid);

    /* sometime -filedir.gid is there */
    if (ret && not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    /* group to Mac roman */
    FAIL(FPMapID(Conn, 2, filedir.gid))
    /* user to UTF8 */
    ret = FPMapID(Conn, 3, filedir.uid);

    if (Conn->afp_version >= 30 && ret) {
        test_failed();
    } else if (Conn->afp_version < 30 && ret != htonl(AFPERR_PARAM)) {
        test_failed();
    }

    /* group to UTF8 */
    ret = FPMapID(Conn, 4, filedir.gid);

    if (Conn->afp_version >= 30 && ret) {
        test_failed();
    } else if (Conn->afp_version < 30 && ret != htonl(AFPERR_PARAM)) {
        test_failed();
    }

    /* Older AFP versions only have 4 subfunctions */
    if (Conn->afp_version > 31) {
        FAIL((htonl(AFPERR_NOITEM) != FPMapID(Conn, 5, filedir.gid)))
    }

    /* --------------------- */
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPMapID:test208: test Map ID call");
}

/* ----------- */
void FPMapID_test()
{
    ENTER_TESTSET
    test208();
}
