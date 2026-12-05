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

STATIC void test180()
{
    int  dir;
    char *name = "t180 test Map name";
    int  ofs =  3 * sizeof(uint16_t);
    struct afp_filedir_parms filedir = { 0 };
    uint16_t bitmap = (1 << DIRPBIT_CDATE) | (1 << DIRPBIT_BDATE) |
                      (1 << DIRPBIT_MDATE)
                      | (1 << DIRPBIT_ACCESS) | (1 << DIRPBIT_FINFO) | (1 << DIRPBIT_UID) |
                      (1 << DIRPBIT_GID);
    unsigned int ret;
    uint16_t vol = VolID;
    DSI *dsi = &Conn->dsi;
    char *grp = NULL;
    char *usr = NULL;
    ENTER_TEST

    if (!(dir = FPCreateDir(Conn, vol, DIRDID_ROOT, name))) {
        test_nottested();
        goto test_exit;
    }

    FAIL(FPGetFileDirParams(Conn, vol, DIRDID_ROOT, name, 0, bitmap))
    filedir.isdir = 1;
    afp_filedir_unpack(Conn, &filedir, dsi->data + ofs, 0, bitmap);
    FAIL(FPMapID(Conn, 1, 0))   /* user to Mac roman */
    ret = FPMapID(Conn, 1, filedir.uid);  /* user to Mac roman */

    if (ret) {
        test_failed();
    } else {
        usr = strp2cdup(dsi->commands);
    }

    ret = FPMapID(Conn, 1, -filedir.uid);  /* user to Mac roman */

    if (not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    ret = FPMapID(Conn, 2, -filedir.gid);  /* group to Mac roman */

    /* sometime -filedir.gid is there */
    if (ret && not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    ret = FPMapID(Conn, 2, filedir.gid);  /* group to Mac roman */

    if (ret) {
        test_failed();
    } else {
        grp = strp2cdup(dsi->commands);
    }

    ret = FPMapID(Conn, 3, filedir.uid); /* user to UTF8 */

    if (Conn->afp_version >= 30 && ret) {
        test_failed();
    }

    ret = FPMapID(Conn, 4, filedir.gid); /* group to UTF8 */

    if (Conn->afp_version >= 30 && ret) {
        test_failed();
    }

    FAIL((htonl(AFPERR_NOITEM) != FPMapID(Conn, 5, filedir.gid)))
    /* ---------------------
    	MapName subfunction
    	1 Unicode to User ID
    	2 Unicode to Group ID
    	3 Mac roman to UID
    	4 Mac roman to GID
    */
    FAIL(htonl(AFPERR_NOITEM) != FPMapName(Conn, 5, "toto"))
#if 0
    /* fail with OSX and new netatalk */
    ret = FPMapName(Conn, 3, "");

    if (ret && not_valid_bitmap(ret, BITERR_NOOBJ, AFPERR_PARAM)) {
        test_failed();
    }

#endif
    ret = FPMapName(Conn, 3, "toto");

    if (not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    ret = FPMapName(Conn, 4, "toto");

    if (not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    }

    ret =  FPMapName(Conn, 1, "toto");

    if (Conn->afp_version >= 30
            && not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    } else if (Conn->afp_version < 30 && ret != htonl(AFPERR_PARAM)) {
        test_failed();
    }

    /* ------------------ */
    ret = FPMapName(Conn, 2, "toto");

    if (Conn->afp_version >= 30
            && not_valid_bitmap(ret, BITERR_NOOBJ | BITERR_NOITEM, AFPERR_NOITEM)) {
        test_failed();
    } else if (Conn->afp_version < 30 && ret != htonl(AFPERR_PARAM)) {
        test_failed();
    }

    /* usr */
    if (usr) {
        ret = FPMapName(Conn, 1, usr);

        if (Conn->afp_version >= 30 && ret) {
            test_failed();
        }

        FAIL(FPMapName(Conn, 3, usr))
        free(usr);
    }

    /* group */
    if (grp) {
        ret = FPMapName(Conn, 2, grp);

        if (Conn->afp_version >= 30 && ret) {
            test_failed();
        }

        FAIL(FPMapName(Conn, 4, grp))
        free(grp);
    }

    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPMapName:test180: test Map Name");
}

/* ----------- */
void FPMapName_test()
{
    ENTER_TESTSET
#if 0
    test180();
#endif
}
