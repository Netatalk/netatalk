/*
 * The Netatalk Test-Suite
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

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"

extern char *Vol2;

/* ----------------------- */
STATIC void test320(void)
{
    int ret;
    DSI *dsi = &Conn->dsi;
    int nbe, i;
    int found = 0;
    unsigned char len;
    uint16_t vol2;
    unsigned char *b;
    ENTER_TEST

    if (Path[0] == '\0') {
        test_skipped(T_PATH);
        goto test_exit;
    }

    if (*Vol2 == 0) {
        test_skipped(T_VOL2);
        goto test_exit;
    }

    if (!Interactive) {
        test_skipped(T_MANUAL);
        goto test_exit;
    }

    vol2 = FPOpenVol(Conn, Vol2);

    if (vol2 == 0xffff) {
        test_nottested();
        goto test_exit;
    }

    printf("Modify afp.conf and press enter\n");
    getchar();
    FAIL(FPCloseVol(Conn, vol2))
    ret = FPGetSrvrParms(Conn);

    if (ret) {
        test_failed();
    }

    nbe = *(dsi->data + 4);
    b = dsi->data + 5;

    for (i = 0; i < nbe; i++) {
        b++; /* flags */
        len = *b;
        b++;

        if (!memcmp(b, Vol, len)) {
            found = 1;
        }

        b += len;
    }

    if (!found) {
        test_failed();
    }

    vol2 = FPOpenVol(Conn, Vol2);

    if (vol2 == 0xffff) {
        test_nottested();
        goto test_exit;
    }

    FAIL(FPCloseVol(Conn, vol2))
test_exit:
    exit_test("FPGetSrvrParms:test320: GetSrvrParms after volume config file has been modified");
}

/* ----------- */
void T2FPGetSrvrParms_test()
{
    ENTER_TESTSET
    test320();
}
