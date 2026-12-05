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

static char temp[MAXPATHLEN];

/* -------------------------- */
STATIC void test60()
{
    char *name = "test60 illegal fork";
    DSI *dsi;
    dsi = &Conn->dsi;
    ENTER_TEST
    illegal_fork(dsi, AFP_BYTELOCK, name);
    exit_test("FPByteRangeLock:test60: illegal fork");
}

/* ------------------------- */
static void test_bytelock(uint16_t vol, char *name, int type)
{
    int fork;
    int fork1;
    uint16_t bitmap = 0;
    int len = (type == OPENFORK_RSCS) ? (1 << FILPBIT_RFLEN) : (1 << FILPBIT_DFLEN);

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        return;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FPDelete(Conn, vol, DIRDID_ROOT, name);
        return;
    }

    if (FPByteLock(Conn, fork, 0, 0 /* set */, 0, 100)) {
        test_failed();
    } else if (FPByteLock(Conn, fork, 0, 1 /* clear */, 0, 100)) {
        test_failed();
    }

    FAIL(FPByteLock(Conn, fork, 0, 0 /* set */, 0, 100))
    /* some Mac OS do nothing here */
    FAIL(htonl(AFPERR_PARAM) != FPByteLock(Conn, fork, 0, 0, -1, 75))
    FAIL(htonl(AFPERR_NORANGE) != FPByteLock(Conn, fork, 0, 1 /* clear */, 0, 75))
    FAIL(htonl(AFPERR_RANGEOVR) != FPByteLock(Conn, fork, 0, 0 /* set */, 80, 100))
    fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_failed();
    } else {
        FAIL(htonl(AFPERR_LOCK) != FPByteLock(Conn, fork1, 0, 0 /* set */, 20, 60))
        FAIL(FPSetForkParam(Conn, fork, len, 50))
        FAIL(FPSetForkParam(Conn, fork1, len, 60))
        FAIL(htonl(AFPERR_LOCK) != FPRead(Conn, fork1, 0, 40, Data))
        FAIL(htonl(AFPERR_LOCK) != FPWrite(Conn, fork1, 10, 40, Data, 0))
        FAIL(FPCloseFork(Conn, fork1))
    }

    /* end */
    /* Netatalk 2 doesn't drop locks when a fork is closed, 3 does */
    FPByteLock(Conn, fork, 0, 1 /* clear */, 0, 100);
    FAIL(htonl(AFPERR_NORANGE) != FPByteLock(Conn, fork, 0, 1 /* clear */, 0, 50))
    FAIL(FPSetForkParam(Conn, fork, len, 200))

    if (FPByteLock(Conn, fork, 1 /* end */, 0 /* set */, 0, 100)) {
        test_failed();
    } else if (FPByteLock(Conn, fork, 0, 1 /* clear */, 200, 100)) {
        test_failed();
    }

    /* RANGEOVR */
    if (FPByteLock(Conn, fork, 0 /* end */, 0 /* set */, 0, -1)) {
        test_failed();
    } else if (FPByteLock(Conn, fork, 0, 1 /* clear */, 0, -1)) {
        test_failed();
    }

    FAIL(htonl(AFPERR_PARAM) != FPByteLock(Conn, fork, 0 /* start */, 0 /* set */,
                                           0, 0))
    /* some Mac OS do nothing here */
    FAIL(htonl(AFPERR_PARAM) != FPByteLock(Conn, fork, 0 /* start */, 0 /* set */,
                                           0, -2))

    if (FPCloseFork(Conn, fork)) {
        test_nottested();
    }

    FAIL(htonl(AFPERR_PARAM) != FPByteLock(Conn, fork, 0, 0 /* set */, 0, 100))

    if (FPDelete(Conn, vol, DIRDID_ROOT, name)) {
        test_nottested();
    }
}
/* -----------
 * Requires "strict locking = yes" (OPTION_STRICT_LOCKING): test_bytelock()
 * asserts AFPERR_LOCK on a second fork's FPRead/FPWrite over a range locked by
 * the first fork, which afpd only enforces when that option is enabled. The
 * option is off by default (AFP-spec behaviour, traded off against UNIX
 * semantics and performance), so without it the conflict checks pass through to
 * success. Skipped via the Locking guard unless the option is on. */
STATIC void test63()
{
    char *name = "test63 FPByteLock DF";
    ENTER_TEST

    if (!Locking) {
        test_skipped(T_LOCKING);
        goto test_exit;
    }

    test_bytelock(VolID, name, OPENFORK_DATA);
test_exit:
    exit_test("FPByteRangeLock:test63: FPByteLock Data Fork");
}

/* -----------
 * Requires "strict locking = yes"; see test63. */
STATIC void test64()
{
    char *name = "test64 FPByteLock RF";
    ENTER_TEST

    if (!Locking) {
        test_skipped(T_LOCKING);
        goto test_exit;
    }

    test_bytelock(VolID, name, OPENFORK_RSCS);
test_exit:
    exit_test("FPByteRangeLock:test64: FPByteLock Resource Fork");
}

/* -------------------------- */
static void test_bytelock3(char *name, int type)
{
    int fork;
    int fork1;
    uint16_t vol = VolID;
    uint16_t bitmap = 0;
    uint16_t vol2;
    int len = (type == OPENFORK_RSCS) ? (1 << FILPBIT_RFLEN) : (1 << FILPBIT_DFLEN);
    DSI *dsi2;

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        return;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        return;
    }

    FAIL(FPSetForkParam(Conn, fork, len, 50))
    FAIL(FPByteLock(Conn, fork, 0, 0, 0, 100))
    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        goto fin;
    }

    fork1 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_failed();
    } else {
        FAIL(htonl(AFPERR_LOCK) != FPRead(Conn2, fork1, 0, 40, Data))
        FAIL(htonl(AFPERR_LOCK) != FPWrite(Conn2, fork1, 10, 40, Data, 0))
        FAIL(htonl(AFPERR_LOCK) != FPWrite(Conn2, fork1, 55, 40, Data, 0))
        FAIL(FPSetForkParam(Conn2, fork1, len, 60))
        FAIL(FPWrite(Conn, fork, 55, 40, Data, 0))
        FAIL(htonl(AFPERR_LOCK) != FPSetForkParam(Conn2, fork1, len, 60))
        FAIL(htonl(AFPERR_LOCK) != FPByteLock(Conn2, fork1, 0, 0 /* set */, 20, 60))
        FAIL(FPSetForkParam(Conn, fork, len, 200))
        FAIL(FPSetForkParam(Conn2, fork1, len, 120))
    }

    FAIL(FPCloseFork(Conn, fork))

    if (fork1) {
        FPCloseFork(Conn2, fork1);
    }

    FAIL(FPCloseVol(Conn2, vol2))
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
}

/* ---------------
 * Requires "strict locking = yes"; see test63. test_bytelock3() asserts a
 * second user's FPRead/FPWrite over the first user's locked range returns
 * AFPERR_LOCK, which afpd only enforces with that option enabled. */
STATIC void test65()
{
    char *name = "t65 DF FPByteLock 2 users";
    ENTER_TEST

    if (!Locking) {
        test_skipped(T_LOCKING);
        goto test_exit;
    }

    if (!Quiet) {
        fprintf(stdout, "FPByteRangeLock:test65: FPByteLock 2users DATA FORK\n");
    }

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    test_bytelock3(name, OPENFORK_DATA);
    name = "t65 RF FPByteLock 2 users";

    if (!Quiet) {
        fprintf(stdout, "FPByteRangeLock:test65: FPByteLock 2users Resource FORK\n");
    }

    test_bytelock3(name, OPENFORK_RSCS);
test_exit:
    exit_test("FPByteRangeLock:test65: FPByteLock 2users");
}

/* ---------------------------- */
static void test_bytelock2(char *name, int type)
{
    int fork;
    int fork1;
    uint16_t bitmap = 0;
    uint16_t vol = VolID;
    DSI *dsi2;

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        return;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_failed();
        goto fin;
    }

    /* fin */
    if (FPByteLock(Conn, fork, 0 /* end */, 0 /* set */, 0, -1)) {
        test_failed();
        goto fin;
    }

    if (Conn->afp_version >= 30) {
        fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                           OPENACC_WR | OPENACC_RD);

        if (!fork1) {
            test_failed();
            goto fin;
        }

        FAIL(htonl(AFPERR_LOCK) != FPByteLock_ext(Conn, fork1, 0, 0, 20, 60));

        if (htonl(AFPERR_LOCK) != FPByteLock_ext(Conn, fork1, 0, 0,
                                                 ((off_t)1 << 32) + 2,
                                                 60)) {
            test_failed();
            FAIL(FPByteLock_ext(Conn, fork1, 0, 1, ((off_t)1 << 32) + 2, 60));
        }

        FPCloseFork(Conn, fork1);
    }

    if (Conn2) {
        uint16_t vol2;
        dsi2 = &Conn2->dsi;
        vol2  = FPOpenVol(Conn2, Vol);

        if (vol2 == 0xffff) {
            test_nottested();
            goto fin;
        }

        fork1 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                           OPENACC_WR | OPENACC_RD);

        if (!fork1) {
            test_failed();
            goto fin2;
        }

#if 0

        if (htonl(AFPERR_LOCK) != FPByteLock_ext(Conn2, fork1, 0, 0,
                                                 ((off_t)1 << 32) + 2, 60)) {
            test_failed();
            FPByteLock_ext(Conn2, fork1, 0, 1, ((off_t)1 << 32) + 2, 60);
        }

#endif
        FAIL(htonl(AFPERR_LOCK)  != FPWrite_ext(Conn2, fork1, ((off_t)1 << 32) + 2, 40,
                                                Data, 0));
        FAIL(FPCloseFork(Conn2, fork1));
fin2:
        FAIL(FPCloseVol(Conn2, vol2));
    }

    FAIL(FPByteLock(Conn, fork, 0, 1 /* clear */, 0, -1));
    FAIL(FPCloseFork(Conn, fork));
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
}

/* --------------------------
 * Requires "strict locking = yes" (the FPWrite_ext-over-lock assertion in
 * test_bytelock2() is only enforced with that option; see test63).
 *
 * test_bytelock2() takes a to-EOF lock [0,-1] on one fork, closes a sibling fork
 * on the same file, then expects a conflicting FPWrite_ext from a second user to
 * return AFPERR_LOCK - i.e. the holder's lock must survive the sibling close. */
void test78()
{
    char *name = "t78 FPByteLock RF size -1";
    ENTER_TEST

    if (!Locking) {
        test_skipped(T_LOCKING);
        goto test_exit;
    }

    if (!Quiet) {
        fprintf(stdout,
                "FPByteRangeLock:test78: test Byte Lock size -1 with no large file support\n");
    }

    test_bytelock2(name, OPENFORK_RSCS);

    if (!Quiet) {
        fprintf(stdout,
                "FPByteRangeLock:test78: test Byte Lock size -1 with no large file support, DATA fork\n");
    }

    name = "t78 FPByteLock DF size -1";
    test_bytelock2(name, OPENFORK_DATA);
test_exit:
    exit_test("FPByteRangeLock:test78: test Byte Lock size -1");
}

/* -----------
 * Requires "strict locking = yes" (OPTION_STRICT_LOCKING): asserts a second
 * fork's FPRead over a range locked by the first fork returns AFPERR_LOCK,
 * which afpd only enforces with that option enabled. See test63. */
STATIC void test79()
{
    int fork;
    int fork1;
    uint16_t bitmap = 0;
    uint16_t vol = VolID;
    int type = OPENFORK_DATA;
    char *name = "t79 FPByteLock Read";
    int len = (type == OPENFORK_RSCS) ? (1 << FILPBIT_RFLEN) : (1 << FILPBIT_DFLEN);
    ENTER_TEST

    if (!Locking) {
        test_skipped(T_LOCKING);
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FPDelete(Conn, vol, DIRDID_ROOT, name);
        goto test_exit;
    }

    if (FPSetForkParam(Conn, fork, len, 60)) {
        test_nottested();
    }

    FAIL(FPByteLock(Conn, fork, 0, 0, 0, 100))
    fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_failed();
    } else {
        FAIL(htonl(AFPERR_LOCK) != FPRead(Conn, fork1, 0, 40, Data))
        FPCloseFork(Conn, fork1);
    }

    FAIL(FPCloseFork(Conn, fork))

    if (FPDelete(Conn, vol, DIRDID_ROOT, name)) {
        test_nottested();
    }

test_exit:
    exit_test("FPByteRangeLock:test79: test Byte Lock and read conflict");
}

/* -------------------------- */
static void test_bytelock5(uint16_t vol, char *name, int type)
{
    int fork;
    uint16_t bitmap = 0;
    int len = (type == OPENFORK_RSCS) ? (1 << FILPBIT_RFLEN) : (1 << FILPBIT_DFLEN);

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        return;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_failed();
        FPDelete(Conn, vol, DIRDID_ROOT, name);
        return;
    }

    FAIL(FPSetForkParam(Conn, fork, len, 50))
    FAIL(FPByteLock(Conn, fork, 0, 0, 0, 100))
    FAIL(FPRead(Conn, fork, 0, 40, Data))
    FAIL(FPWrite(Conn, fork, 10, 120, Data, 0))
    FAIL(FPByteLock(Conn, fork, 0, 1, 0, 100))
    FAIL(FPCloseFork(Conn, fork))

    if (FPDelete(Conn, vol, DIRDID_ROOT, name)) {
        test_nottested();
    }
}

/* -------------------------- */
STATIC void test80()
{
    char *name = "t80 RF FPByteLock Read write";
    ENTER_TEST

    if (!Quiet) {
        fprintf(stdout,
                "FPByteRangeLock:test80: Resource Fork test Byte Lock and read write same user(file)\n");
    }

    test_bytelock5(VolID, name, OPENFORK_RSCS);

    if (!Quiet) {
        fprintf(stdout,
                "FPByteRangeLock:test80: Data Fork test Byte Lock and read write same user(file)\n");
    }

    name = "t80 DF FPByteLock Read write";
    test_bytelock5(VolID, name, OPENFORK_DATA);
    exit_test("FPByteRangeLock:test80: Resource Fork FPByteLock Read write");
}

/* --------------- */
STATIC void test329()
{
    char *name = "t329 DF FPByteLock 2 users";
    int fork;
    int fork1 = 0;
    int fork2 = 0;
    uint16_t vol = VolID;
    uint16_t bitmap = 0;
    uint16_t vol2;
    DSI *dsi2;
    int type = OPENFORK_DATA;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        goto test_exit;
    }

    fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_nottested();
        FAIL(FPCloseFork(Conn, fork))
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        goto test_exit;
    }

    fork2 = FPOpenFork(Conn, vol, OPENFORK_RSCS, bitmap, DIRDID_ROOT, name, 0x33);

    if (!fork2) {
        test_failed();
    }

    FAIL(FPCloseFork(Conn, fork2))
    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        goto fin;
    }

    if (FPGetFileDirParams(Conn2, vol2,  DIRDID_ROOT, name, (1 << FILPBIT_ATTR),
                           0)) {
        test_nottested();
        goto fin;
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_DWR | OPENACC_RD);

    if (fork2) {
        FPCloseFork(Conn2, fork2);
        test_failed();
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_DWR | OPENACC_RD);

    if (fork2) {
        FPCloseFork(Conn2, fork2);
        test_failed();
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_RD);

    if (!fork2) {
        test_failed();
    }

    FAIL(FPCloseFork(Conn, fork))

    if (fork1) {
        FPCloseFork(Conn, fork1);
    }

    if (fork2) {
        FPCloseFork(Conn2, fork2);
    }

    FAIL(FPCloseVol(Conn2, vol2))
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPByteRangeLock:test329: FPByteLock 2users DATA FORK");
}

/* --------------- */
STATIC void test410()
{
    char *name = "t410 DF FPByteLock 2 users";
    uint16_t fork;
    uint16_t fork1 = 0;
    uint16_t vol = VolID;
    uint16_t bitmap = 0;
    uint16_t vol2;
    const DSI *dsi2;
    int type = OPENFORK_DATA;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        goto fin;
    }

    if (FPByteLock(Conn, fork, 0, 0 /* set */, 0, 100)) {
        test_failed();
        FAIL(FPCloseFork(Conn, fork))
        goto fin;
    }

    fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_failed();
        FPCloseFork(Conn, fork);
        goto fin;
    }

    if (FPCloseFork(Conn, fork1)) { /* sibling close must NOT drop fork's lock */
        test_failed();
        FPCloseFork(Conn, fork);
        goto fin;
    }

    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        FPCloseFork(Conn, fork);
        goto fin;
    }

    fork1 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_failed();
        FPCloseFork(Conn, fork);
        goto fin2;
    }

    /* fork still holds [0,100): the sibling close did not drop it, so a
     * different session's acquire of the same range must be refused. */
    if (htonl(AFPERR_LOCK) != FPByteLock(Conn2, fork1, 0, 0 /* set */, 0, 100)) {
        test_failed();
    }

    FAIL(FPCloseFork(Conn, fork))
    FAIL(FPCloseFork(Conn2, fork1))
fin2:
    FAIL(FPCloseVol(Conn2, vol2))
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPByteRangeLock:test410: FPByteLock 2users DATA FORK");
}

/* ------------------- */
static int create_trash(CONN *conn, uint16_t vol)
{
    char *trash = "Network Trash Folder";
    int  ofs =  3 * sizeof(uint16_t);
    uint16_t bitmap = DIRPBIT_ATTR | (1 << DIRPBIT_FINFO) | (1 << DIRPBIT_CDATE) |
                      (1 << DIRPBIT_BDATE) | (1 << DIRPBIT_MDATE) | (1 << DIRPBIT_UID) |
                      (1 << DIRPBIT_GID) | (1 << DIRPBIT_ACCESS);
    const DSI *dsi = &conn->dsi;
    int dir;
    struct afp_filedir_parms filedir = { 0 };
    dir  = FPCreateDir(conn, vol, DIRDID_ROOT, trash);

    if (!dir) {
        return dir;
    }

    if (FPGetFileDirParams(conn, vol, DIRDID_ROOT, trash, 0, bitmap)) {
        FPDelete(Conn, vol, dir, "");
        return 0;
    }

    filedir.isdir = 1;
    afp_filedir_unpack(conn, &filedir, dsi->data + ofs, 0, bitmap);
    filedir.access[0] = 0;
    filedir.access[1] = 7;
    filedir.access[2] = 7;
    filedir.access[3] = 7;

    if (FPSetDirParms(conn, vol, dir, "", (1 << DIRPBIT_ACCESS),  &filedir)) {
        FPDelete(conn, vol, dir, "");
        return 0;
    }

    filedir.attr = ATTRBIT_INVISIBLE | ATTRBIT_SETCLR;

    if (FPSetDirParms(conn, vol, DIRDID_ROOT, trash, (1 << DIRPBIT_ATTR),
                      &filedir)) {
        FPDelete(conn, vol, dir, "");
        return 0;
    }

    return dir;
}

/* ------------------- */
static int create_map(CONN *conn, uint16_t vol, int dir, char *name)
{
    const DSI *dsi = &conn->dsi;
    struct afp_filedir_parms filedir = { 0 };
    int  ofs =  3 * sizeof(uint16_t);
    int fork;

    if (FPCreateFile(conn, vol, 0, dir, name)) {
        return 0;
    }

    if (FPGetFileDirParams(conn, vol, dir, name, 0x73f, 0x133f)) {
        return 0;
    }

    filedir.isdir = 0;
    afp_filedir_unpack(conn, &filedir, dsi->data + ofs, 0x73f, 0);
    filedir.attr = ATTRBIT_INVISIBLE | ATTRBIT_SETCLR;

    if (FPSetFilDirParam(conn, vol, dir, name, (1 << DIRPBIT_ATTR), &filedir)) {
        return 0;
    }

    fork = FPOpenFork(conn, vol, OPENFORK_DATA, 0x342, dir, name,
                      OPENACC_DWR | OPENACC_RD);
    return fork;
}

/* ------------------- */
static int set_perm(CONN *conn, uint16_t vol, int dir)
{
    int  ofs =  3 * sizeof(uint16_t);
    uint16_t bitmap = DIRPBIT_ATTR | (1 << DIRPBIT_FINFO) | (1 << DIRPBIT_CDATE) |
                      (1 << DIRPBIT_BDATE) | (1 << DIRPBIT_MDATE) | (1 << DIRPBIT_UID) |
                      (1 << DIRPBIT_GID) | (1 << DIRPBIT_ACCESS);
    const DSI *dsi = &conn->dsi;
    struct afp_filedir_parms filedir = { 0 };

    if (FPGetFileDirParams(conn, vol, dir, "", 0, bitmap)) {
        return 0;
    }

    filedir.isdir = 1;
    afp_filedir_unpack(conn, &filedir, dsi->data + ofs, 0, bitmap);
    filedir.access[0] = 0;
    filedir.access[1] = 0;
    filedir.access[2] = 0;
    filedir.access[3] = 7;

    if (FPSetDirParms(conn, vol, dir, "", (1 << DIRPBIT_ACCESS),  &filedir)) {
        return 0;
    }

    filedir.attr = ATTRBIT_INVISIBLE | ATTRBIT_SETCLR;

    if (FPSetDirParms(conn, vol, dir, "", (1 << DIRPBIT_ATTR), &filedir)) {
        return 0;
    }

    return 1;
}

/* ------------------- */
static int write_access(CONN *conn, uint16_t  vol, int dir)
{
    int  ofs =  3 * sizeof(uint16_t);
    uint16_t bitmap = DIRPBIT_ATTR | (1 << DIRPBIT_FINFO) | (1 << DIRPBIT_CDATE) |
                      (1 << DIRPBIT_BDATE) | (1 << DIRPBIT_MDATE) | (1 << DIRPBIT_UID) |
                      (1 << DIRPBIT_GID) | (1 << DIRPBIT_ACCESS);
    const DSI *dsi = &conn->dsi;
    struct afp_filedir_parms filedir = { 0 };

    if (FPGetFileDirParams(conn, vol, dir, "", 0, bitmap)) {
        return 0;
    }

    filedir.isdir = 1;
    afp_filedir_unpack(conn, &filedir, dsi->data + ofs, 0, bitmap);

    if ((filedir.access[0] & 7) == 7) {
        return 1;
    }

    return 0;
}

/* --------------- */
static int init_trash(CONN *conn, uint16_t vol, int *result)
{
    char *trash = "Network Trash Folder";
    char *map = "Trash Can Usage Map";
    int ret;
    int dir;
    int dir2;
    int fork = 0;
    DSI *dsi;
    int indice = 1;
    dsi = &conn->dsi;
    *result = 0;
    /* ---------- check/create 'Network Trash Folder' -------- */
    ret = FPGetFileDirParams(conn, vol, DIRDID_ROOT, trash, 0x73f, 0x133f);

    if (ret == ntohl(AFPERR_NOOBJ)) {
        dir = create_trash(conn, vol);

        if (!dir) {
            test_nottested();
            return 0;
        }
    } else if (ret) {
        test_nottested();
        return 0;
    }

    dir = get_did(conn, vol, DIRDID_ROOT, trash);

    if (!dir) {
        test_nottested();
        return 0;
    }

    /* --------- check/create 'Trash Can Usage Map' -------- */
    fork = FPOpenFork(conn, vol, OPENFORK_DATA, 0x342, dir, map,
                      OPENACC_DWR | OPENACC_RD);

    if (!fork && ntohl(AFPERR_NOOBJ) != dsi->header.dsi_code) {
        test_nottested();
        return 0;
    }

    if (!fork) {
        fork = create_map(conn, vol, dir, map);
    }

    if (!fork) {
        test_nottested();
        return 0;
    }

    if (FPGetForkParam(conn, fork, 0x242)) {
        test_nottested();
        return 0;
    }

    /* */
    while (1) {
        indice++;

        if (FPByteLock(conn, fork, 0, 0 /* set */, indice, 1)) {
            continue;
        }

        if (test_format(temp, sizeof(temp), "Trash Can #%d", indice)) {
            test_failed();
            FAIL(FPByteLock(conn, fork, 0, 1 /* clear */, indice, 1))
            FAIL(FPCloseFork(conn, fork))
            return 0;
        }

        dir2 = FPCreateDir(conn, vol, dir, temp);

        if (dir2) {
            if (!set_perm(conn, vol, dir2)) {
                test_nottested();
                return 0;
            }

            break;
        } else {
            dir2 = get_did(conn, vol, dir, temp);

            if (!dir2) {
                return 0;
            }

            if (dir2 && write_access(conn, vol, dir2)) {
                break;
            }
        }

        if (FPByteLock(conn, fork, 0, 1 /* clear */, indice, 1)) {
            test_nottested();
            return 0;
        }
    }

    *result = dir2;
    return fork;
}

/* --------------- */
STATIC void test330()
{
    uint16_t vol = VolID;
    uint16_t vol2;
    int fork = 0;
    int fork2 = 0;
    DSI *dsi2;
    int dir, dir2;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    fork = init_trash(Conn, vol, &dir);

    if (!fork) {
        goto fin;
    }

    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        goto fin;
    }

    fork2 = init_trash(Conn2, vol2, &dir2);

    if (!fork2) {
        goto fin;
    }

    if (dir2 == dir) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED both client are using the same folder for trash\n");
        }

        test_failed();
    }

    if (fork2) {
        FAIL(FPCloseFork(Conn2, fork2))
        FAIL(FPDelete(Conn2, vol2, dir2, ""))
    }

    FAIL(FPCloseVol(Conn2, vol2))
fin:

    if (fork) {
        FAIL(FPCloseFork(Conn, fork))
        FAIL(FPDelete(Conn, vol, dir, ""))
        dir = get_did(Conn, vol, DIRDID_ROOT, "Network Trash Folder");
        FAIL(FPDelete(Conn, vol, dir, "Trash Can Usage Map"))
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, "Network Trash Folder"))
    }

test_exit:
    exit_test("FPByteRangeLock:test330: pre OSX trash folder");
}

/* --------------- */
STATIC void test366()
{
    char *name = "t366 FPByteLock 2 users";
    int fork;
    int fork1 = 0;
    int fork2 = 0;
    uint16_t vol = VolID;
    uint16_t bitmap = 0;
    uint16_t vol2;
    DSI *dsi2;
    int type = OPENFORK_DATA;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    if (!Test) {
        if (!Quiet) {
            fprintf(stdout, "Must be run by itself because it closes the connection.\n");
        }

        test_skipped(T_SINGLE);
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, DIRDID_ROOT, name)) {
        test_nottested();
        goto test_exit;
    }

    fork = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                      OPENACC_WR | OPENACC_RD);

    if (!fork) {
        test_nottested();
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        goto test_exit;
    }

    fork1 = FPOpenFork(Conn, vol, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_WR | OPENACC_RD);

    if (!fork1) {
        test_nottested();
        FAIL(FPCloseFork(Conn, fork))
        FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
        goto test_exit;
    }

    fork2 = FPOpenFork(Conn, vol, OPENFORK_RSCS, bitmap, DIRDID_ROOT, name, 0x33);

    if (!fork2) {
        test_failed();
    }

    FAIL(FPCloseFork(Conn, fork2))
    dsi2 = &Conn2->dsi;
    vol2  = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        goto fin;
    }

    if (FPGetFileDirParams(Conn2, vol2,  DIRDID_ROOT, name, (1 << FILPBIT_ATTR),
                           0)) {
        test_nottested();
        goto fin;
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_DWR | OPENACC_RD);

    if (fork2) {
        FPCloseFork(Conn2, fork2);
        test_failed();
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_DWR | OPENACC_RD);

    if (fork2) {
        FPCloseFork(Conn2, fork2);
        test_failed();
    }

    fork2 = FPOpenFork(Conn2, vol2, type, bitmap, DIRDID_ROOT, name,
                       OPENACC_RD);

    if (!fork2) {
        test_failed();
    }

    FPLogOut(Conn);

    if (fork2) {
        FPCloseFork(Conn2, fork2);
    }

    FAIL(FPDelete(Conn2, vol2,  DIRDID_ROOT, name))
    FAIL(FPCloseVol(Conn2, vol2))
    goto test_exit;
fin:
    FAIL(FPDelete(Conn, vol, DIRDID_ROOT, name))
test_exit:
    exit_test("FPByteRangeLock:test366: Locks released on exit");
}

/* -----------------------------------------------------------------
 * test602  Shared deny-mode survives partial close (black-box).
 *
 * Conn opens the data fork twice with deny-write (DWR). Conn2's write-intent
 * open must fail while EITHER Conn fork is open, and only succeed after BOTH are
 * closed. If closing the first fork wrongly released the shared deny lock,
 * Conn2's open would succeed too early -> failure.
 * ----------------------------------------------------------------- */
STATIC void test602()
{
    char *dname = "t602";
    char *name = "f";
    uint16_t vol = VolID;
    uint16_t vol2;
    uint16_t fork, fork1, fork2;
    int dir;
    int type = OPENFORK_DATA;
    const DSI *dsi2;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    dsi2 = &Conn2->dsi;
    dir = FPCreateDir(Conn, vol, DIRDID_ROOT, dname);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, dir, name)) {
        test_nottested();
        goto cleanup;
    }

    fork = FPOpenFork(Conn, vol, type, 0, dir, name,
                      OPENACC_RD | OPENACC_DWR);

    if (!fork) {
        test_nottested();
        goto cleanup;
    }

    /* second deny-write open in the same session: shares the deny lock */
    fork1 = FPOpenFork(Conn, vol, type, 0, dir, name,
                       OPENACC_RD | OPENACC_DWR);

    if (!fork1) {
        test_nottested();
        FAIL(FPCloseFork(Conn, fork))
        goto cleanup;
    }

    vol2 = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        FPCloseFork(Conn, fork);
        FPCloseFork(Conn, fork1);
        goto cleanup;
    }

    /* Conn2 wants write access: must be denied (kFPDenyConflict) while a sharer
     * holds DWR */
    fork2 = FPOpenFork(Conn2, vol2, type, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

    if (fork2) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: Conn2 write open succeeded despite deny-write\n");
        }

        test_failed();
        FPCloseFork(Conn2, fork2);
    } else {
        FAIL(ntohl(AFPERR_DENYCONF) != dsi2->header.dsi_code)
    }

    /* close the FIRST sharer; deny lock must remain (fork1 still holds it) */
    FAIL(FPCloseFork(Conn, fork))
    fork2 = FPOpenFork(Conn2, vol2, type, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

    if (fork2) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: shared deny-write released after first close "
                    "(over-unlock regression)\n");
        }

        test_failed();
        FPCloseFork(Conn2, fork2);
    } else {
        FAIL(ntohl(AFPERR_DENYCONF) != dsi2->header.dsi_code)
    }

    /* close the SECOND sharer; now Conn2 may open for write */
    FAIL(FPCloseFork(Conn, fork1))
    fork2 = FPOpenFork(Conn2, vol2, type, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

    if (!fork2) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: Conn2 write open still denied after all closes\n");
        }

        test_failed();
    } else {
        FAIL(FPCloseFork(Conn2, fork2))
    }

    FAIL(FPCloseVol(Conn2, vol2))
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, dname);
test_exit:
    exit_test("FPByteRangeLock:test602: shared deny-write survives partial close");
}

/* -----------------------------------------------------------------
 * test606  Fork isolation across two sessions.
 *
 * Two AFP sessions each lock a DISJOINT range on the same file; assert both
 * succeed. Then assert an overlapping-range lock from the other session is
 * refused (AFPERR_LOCK). FPByteLock-vs-FPByteLock conflict is always enforced
 * (independent of "strict locking"), so this runs by default.
 * ----------------------------------------------------------------- */
STATIC void test606()
{
    char *dname = "t606";
    char *name = "f";
    uint16_t vol = VolID;
    uint16_t vol2;
    uint16_t fork, fork1;
    int dir;
    int type = OPENFORK_DATA;
    ENTER_TEST

    if (!Conn2) {
        test_skipped(T_CONN2);
        goto test_exit;
    }

    dir = FPCreateDir(Conn, vol, DIRDID_ROOT, dname);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, dir, name)) {
        test_nottested();
        goto cleanup;
    }

    fork = FPOpenFork(Conn, vol, type, 0, dir, name,
                      OPENACC_RD | OPENACC_WR);

    if (!fork) {
        test_nottested();
        goto cleanup;
    }

    FAIL(FPSetForkParam(Conn, fork, (1 << FILPBIT_DFLEN), 400))
    vol2 = FPOpenVol(Conn2, Vol);

    if (vol2 == 0xffff) {
        test_nottested();
        FPCloseFork(Conn, fork);
        goto cleanup;
    }

    fork1 = FPOpenFork(Conn2, vol2, type, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

    if (!fork1) {
        test_nottested();
        FAIL(FPCloseVol(Conn2, vol2))
        FPCloseFork(Conn, fork);
        goto cleanup;
    }

    /* disjoint ranges: both must succeed */
    FAIL(FPByteLock(Conn, fork, 0, 0 /* set */, 0, 100))
    FAIL(FPByteLock(Conn2, fork1, 0, 0 /* set */, 200, 100))
    /* overlapping range from the other session must be refused */
    FAIL(htonl(AFPERR_LOCK) != FPByteLock(Conn2, fork1, 0, 0 /* set */, 50, 100))
    FAIL(htonl(AFPERR_LOCK) != FPByteLock(Conn, fork, 0, 0 /* set */, 250, 100))
    /* each releases its own range cleanly */
    FAIL(FPByteLock(Conn, fork, 0, 1 /* clear */, 0, 100))
    FAIL(FPByteLock(Conn2, fork1, 0, 1 /* clear */, 200, 100))
    FAIL(FPCloseFork(Conn2, fork1))
    FAIL(FPCloseVol(Conn2, vol2))
    FAIL(FPCloseFork(Conn, fork))
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, dname);
test_exit:
    exit_test("FPByteRangeLock:test606: fork isolation across children");
}

/* -----------------------------------------------------------------
 * test630  No quick refnum reuse (FIFO allocator).
 *
 * Open fork A, record its refnum, close it; then open a handful more forks. The
 * just-freed refnum must NOT be the very next one handed back - the free-slot
 * FIFO hands out the oldest-freed slot, so reuse distance is maximal. Black-box:
 * FPOpenFork returns the refnum directly.
 * ----------------------------------------------------------------- */
STATIC void test630()
{
    char *dname = "t630";
    char *name = "f";
    uint16_t vol = VolID;
    uint16_t first, r;
    uint16_t held[8];
    int i, n = 0;
    int dir;
    int reused_immediately = 0;
    ENTER_TEST
    dir = FPCreateDir(Conn, vol, DIRDID_ROOT, dname);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, dir, name)) {
        test_nottested();
        goto cleanup;
    }

    first = FPOpenFork(Conn, vol, OPENFORK_DATA, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

    if (!first) {
        test_nottested();
        goto cleanup;
    }

    FAIL(FPCloseFork(Conn, first))

    /* open several more; none should immediately reuse `first` */
    for (i = 0; i < 8; i++) {
        r = FPOpenFork(Conn, vol, OPENFORK_DATA, 0, dir, name,
                       OPENACC_RD | OPENACC_WR);

        if (!r) {
            break;
        }

        held[n++] = r;

        if (i == 0 && r == first) {
            reused_immediately = 1;
        }
    }

    /* need at least one post-close open to validate the reuse property; if even
     * the first reopen failed (e.g. a fork-constrained server) there is nothing
     * to assert - report not-tested rather than a false pass. */
    if (n == 0) {
        test_nottested();
        goto cleanup;
    }

    if (reused_immediately) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: refnum %u reused on the very next open (LIFO/instant "
                    "reuse) - FIFO allocator expected\n", first);
        }

        test_failed();
    }

    for (i = 0; i < n; i++) {
        FAIL(FPCloseFork(Conn, held[i]))
    }

cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, dname);
test_exit:
    exit_test("FPByteRangeLock:test630: no quick refnum reuse");
}

/* -----------------------------------------------------------------
 * test631  Stale refnum is rejected (of_find collision guard).
 *
 * Open fork (refnum r), close it, then issue a fork op against the stale r. Must
 * return AFPERR_PARAM (no such fork), not silently act on a reused slot. Valid in
 * the normal regime (nforks large); the documented refnum==slot trade-off only
 * narrows this near saturation.
 * ----------------------------------------------------------------- */
STATIC void test631()
{
    char *dname = "t631";
    char *name = "f";
    uint16_t vol = VolID;
    uint16_t r;
    int dir;
    unsigned int ret;
    ENTER_TEST
    dir = FPCreateDir(Conn, vol, DIRDID_ROOT, dname);

    if (!dir) {
        test_nottested();
        goto test_exit;
    }

    if (FPCreateFile(Conn, vol, 0, dir, name)) {
        test_nottested();
        goto cleanup;
    }

    r = FPOpenFork(Conn, vol, OPENFORK_DATA, 0, dir, name,
                   OPENACC_RD | OPENACC_WR);

    if (!r) {
        test_nottested();
        goto cleanup;
    }

    FAIL(FPCloseFork(Conn, r))
    /* stale use of a closed refnum */
    ret = FPByteLock(Conn, r, 0, 0 /* set */, 0, 100);
    FAIL(ntohl(AFPERR_PARAM) != ret)
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, dname);
test_exit:
    exit_test("FPByteRangeLock:test631: stale refnum rejected");
}

/* ----------- */
void FPByteRangeLock_test()
{
    ENTER_TESTSET
    test60();
    test63();
    test64();
    test65();
    test78();
    test79();
    test80();
    test329();
    test330();
    test410();
    test602();
    test606();
    test630();
    test631();
    /* must be the last one */
    test366();
}
