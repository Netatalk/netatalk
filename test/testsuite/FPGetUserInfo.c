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

STATIC void test75()
{
    char *name = "t75 test get user info";
    uint32_t uid;
    uint32_t gid;
    int dir;
    int ret;
    int  ofs =  3 * sizeof(uint16_t);
    struct afp_filedir_parms filedir = { 0 };
    uint16_t bitmap = (1 << DIRPBIT_UID) | (1 << DIRPBIT_GID);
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
    FAIL(htonl(AFPERR_PARAM) != FPGetUserInfo(Conn, 0, 0, 1))
    FAIL(htonl(AFPERR_BITMAP) != FPGetUserInfo(Conn, 1, 0, 0xff))
    ret = FPGetUserInfo(Conn, 1, 0, 3);

    if (ret) {
        test_failed();
    } else {
        memcpy(&uid, dsi->commands + sizeof(uint16_t), sizeof(uint32_t));
        memcpy(&gid, dsi->commands + sizeof(uint16_t) + sizeof(uint32_t),
               sizeof(uint32_t));
        uid = ntohl(uid);
        gid = ntohl(gid);
        FAIL(FPMapID(Conn, 1, uid))
        FAIL(FPMapID(Conn, 2, gid))

        if (uid != filedir.uid) {
            if (!Quiet) {
                fprintf(stdout, "\tFAILED uids differ\n");
            }

            test_failed();
        }
    }

    /* user id */
    ret = FPGetUserInfo(Conn, 1, 0, 1);

    if (ret) {
        test_failed();
        goto fin;
    }

    memcpy(&uid, dsi->commands + sizeof(uint16_t), sizeof(uint32_t));
    uid = ntohl(uid);
    /* primary group */
    ret = FPGetUserInfo(Conn, 1, 0, 2);

    if (ret) {
        test_failed();
        goto fin;
    }

    memcpy(&gid, dsi->commands + sizeof(uint16_t), sizeof(uint32_t));
    gid = ntohl(gid);
    FAIL(FPMapID(Conn, 1, uid))
    FAIL(FPMapID(Conn, 2, gid))

    if (uid != filedir.uid) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED uid differ\n");
        }

        test_failed();
    }

fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPGetUserInfo:test75: Get User Info");
}

/* ----------- */
void FPGetUserInfo_test()
{
    ENTER_TESTSET
    test75();
}
