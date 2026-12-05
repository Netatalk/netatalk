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


/* ------------------------- */
STATIC void test216()
{
    uint16_t bitmap = 0;
    int fork;
    char *name = "t216 file.txt";
    uint16_t vol = VolID;
    int size;
    DSI *dsi;
    dsi = &Conn->dsi;
    ENTER_TEST
    size = min(0x20000, dsi->server_quantum);

    if (size < 0x20000) {
        if (!Quiet) {
            fprintf(stdout, "\t server quantum (%d) too small\n", size);
        }

        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, OPENFORK_DATA, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_failed();
        goto fin;
    }

    memset(Data, 0xff, 0x20000);

    if (htonl(AFPERR_DFULL) != FPWrite(Conn, fork, 0x7fffffffL - 20, 15000, Data,
                                       0)) {
        test_failed();
        goto fin;
    }

    if (htonl(AFPERR_DFULL) != FPWrite(Conn, fork, 0x7fffffffL - 12000, 15000, Data,
                                       0)) {
        test_failed();
        goto fin;
    }

    if (htonl(AFPERR_DFULL) != FPWrite(Conn, fork, 0x7ffe0000L, size, Data, 0)) {
        test_failed();
        goto fin;
    }

fin:
    FAIL(fork && FPCloseFork(Conn, fork))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPWrite:test216: read/write data fork");
}

/* ------------------------- */
/* the free space once the server's quota answer, which serves ten
 * seconds, has gone stale */
static int fresh_bfree(uint16_t vol, struct afp_volume_parms *parms)
{
    sleep(11);

    if (FPGetVolParam(Conn, vol, (1 << VOLPBIT_BFREE))) {
        return -1;
    }

    afp_volume_unpack(parms, Conn->dsi.commands + sizeof(uint16_t),
                      (1 << VOLPBIT_BFREE));
    return 0;
}

/* ------------------------- */
STATIC void test226()
{
    uint16_t bitmap = 0;
    int fork;
    char *name = "t226 file.txt";
    uint16_t vol = VolID;
    int size;
    struct afp_volume_parms parms;
    DSI *dsi;
    int i, j;
    dsi = &Conn->dsi;
    ENTER_TEST
    size = min(0x20000, dsi->server_quantum); /* 128 k */

    if (size < 0x20000) {
        if (!Quiet) {
            fprintf(stdout, "\t server quantum (%d) too small\n", size);
        }

        test_nottested();
        goto test_exit;
    }

    if (FPGetVolParam(Conn, vol, (1 << VOLPBIT_BFREE))) {
        test_nottested();
        goto test_exit;
    }

    afp_volume_unpack(&parms, dsi->commands + sizeof(uint16_t),
                      (1 << VOLPBIT_BFREE));

    if (parms.bfree > 2 * 1024 * 1024) {
        test_skipped(T_VOL_BIG);
        /* FIXME */
        goto test_exit;
    }

    if (fresh_bfree(vol, &parms)) {
        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, OPENFORK_DATA, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_failed();
        goto fin;
    }

    memset(Data, 0xff, 0x20000);
    i = parms.bfree / size;

    for (j = 0; j < i; j++) {
        if (FPWrite(Conn, fork, 0, size, Data, 0x80)) {
            test_failed();
            goto fin;
        }
    }

    if (htonl(AFPERR_DFULL) != FPWrite(Conn, fork, 0, size, Data, 0x80)) {
        test_failed();
        goto fin;
    }

    if (fresh_bfree(vol, &parms)) {
        test_nottested();
        goto fin;
    }

    if (parms.bfree > 7000) {
        if (FPWrite(Conn, fork, 0, parms.bfree - 7000, Data, 0x80)) {
            test_failed();
            goto fin;
        }
    }

    if (htonl(AFPERR_DFULL) != FPWrite(Conn, fork, 0, 8000, Data, 0x80)) {
        test_failed();
    }

fin:
    FAIL(fork && FPCloseFork(Conn, fork))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPWrite:test226: disk full error");
}

/* ------------------------- */
STATIC void test303()
{
    uint16_t bitmap = 0;
    int fork;
    char *name = "t303 file.txt";
    uint16_t vol = VolID;
    DSI *dsi;
    dsi = &Conn->dsi;
    ENTER_TEST

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, OPENFORK_DATA, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_failed();
        goto fin;
    }

    FAIL(FPSetForkParam(Conn, fork, (1 << FILPBIT_DFLEN), 1024))
    FAIL(FPWrite(Conn, fork, 1024, 0, Data, 0))
fin:
    FAIL(fork && FPCloseFork(Conn, fork))
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPWrite:test303: Write 0 byte to data fork");
}

/* ----------- */
void FPWrite_test()
{
    ENTER_TESTSET
    test216();
    test226();
    test303();
}
