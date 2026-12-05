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

#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"

static char temp[MAXPATHLEN];

/* -------------------------- */
STATIC void test325()
{
    char metadata_path[MAXPATHLEN];
    const char *cleanup_path = temp;
    char *name = "t325 file";
    uint16_t vol = VolID;
    DSI *dsi;
    int ret;
    dsi = &Conn->dsi;
    ENTER_TEST

    if (Path[0] == '\0') {
        test_skipped(T_PATH);
        goto test_exit;
    }

    if (adouble == AD_EA) {
        test_skipped(T_ADV2);
        goto test_exit;
    }

    FAILEXIT(test_format(temp, sizeof(temp), "%s/%s", Path, name), test_exit)
    FAILEXIT(test_format(metadata_path, sizeof(metadata_path), "%s/.AppleDouble/%s",
                         Path, name), test_exit)

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    if (!Quiet) {
        fprintf(stdout, "unlink data fork\n");
    }

    if (unlink(temp) < 0) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED unlink(%s) %s\n", temp, strerror(errno));
        }

        test_failed();
        goto fin;
    }

    cleanup_path = metadata_path;

    if (!Quiet) {
        fprintf(stdout, "chmod 444 resource fork\n");
    }

    if (chmod(metadata_path, 0444) < 0) { //NOSONAR: Intentional permissions for AFP test fixtures.
        if (!Quiet) {
            fprintf(stdout, "\tFAILED chmod(%s) %s\n", metadata_path, strerror(errno));
        }

        test_failed();
        goto fin;
    }

    ret = FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name);

    if (not_valid(ret, /* MAC */0, AFPERR_ACCESS)) {
        test_failed();
    }

    ret = FPDelete(Conn, vol, DIRDID_ROOT, name);

    if (not_valid(ret, /* MAC */0, AFPERR_NOOBJ)) {
        test_failed();
    }

fin:
    FPDelete(Conn, vol, DIRDID_ROOT, name);
    unlink(cleanup_path);
test_exit:
    exit_test("FPCreateFile:test325: recreate a file with dangling symlink and no right");
}

/* ----------- */
void T2FPCreateFile_test()
{
    ENTER_TESTSET
    test325();
}
