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
STATIC void test206()
{
    uint16_t bitmap;
    uint16_t vol = VolID;
    uint32_t set;
    struct afp_volume_parms parms;
    DSI *dsi = &Conn->dsi;
    ENTER_TEST
    bitmap = (1 << VOLPBIT_ATTR)
             | (1 << VOLPBIT_SIG)
             | (1 << VOLPBIT_CDATE)
             | (1 << VOLPBIT_MDATE)
             | (1 << VOLPBIT_BDATE)
             | (1 << VOLPBIT_VID)
             | (1 << VOLPBIT_BFREE)
             | (1 << VOLPBIT_BTOTAL)
             | (1 << VOLPBIT_NAME);
    FAIL(FPGetVolParam(Conn, vol, bitmap))
    /* FIXME: I don't understand why this is checking mdate before
       carrying out any modifications? Seems like a spurious test.
       Anyhow, disabling because it's causing a false positive
       when running the entire spectest suite on Debian Testing.
    */
#if 0

    if (parms.bdate == parms.mdate) {
        if (!Quiet) {
            fprintf(stdout, "Backup and modification date are the same!\n");
        }

        test_nottested();
        goto test_exit;
    }

#endif
    afp_volume_unpack(&parms, dsi->commands + sizeof(uint16_t), bitmap);
    bitmap = (1 << VOLPBIT_BDATE);
    FAIL(htonl(AFPERR_PARAM) != FPSetVolParam(Conn, vol + 1, bitmap, &parms))
    FAIL(htonl(AFPERR_BITMAP) != FPSetVolParam(Conn, vol, 0xffff, &parms))
    parms.bdate = parms.mdate;
    set = parms.bdate;
    FAIL(FPSetVolParam(Conn, vol, bitmap, &parms))
    parms.bdate = 0;
    bitmap = (1 << VOLPBIT_BDATE) | (1 << VOLPBIT_MDATE);
    FAIL(FPGetVolParam(Conn, vol, bitmap))
    afp_volume_unpack(&parms, dsi->commands + sizeof(uint16_t), bitmap);

    /* setting the backup date marks the volume, so mdate can move on;
     * AFP dates count signed seconds from 2000 */
    if (parms.bdate != set || (int32_t)parms.mdate < (int32_t)set) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED Backup %x, set %x, modification %x\n",
                    parms.bdate, set, parms.mdate);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSetVolParms:test206: Set Volume parameters");
}

/* ----------- */
void FPSetVolParms_test()
{
    ENTER_TESTSET
    test206();
}
