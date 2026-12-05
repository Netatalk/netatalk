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

/* ----------------------- */
STATIC void test210(void)
{
    ENTER_TEST
    FAIL(FPGetSrvrMsg(Conn, 0, 0))
    FAIL(FPGetSrvrMsg(Conn, 1, 0))
    exit_test("FPGetSrvrMsg:test210: GetSrvrParms call");
}

/* ----------- */
void FPGetSrvrMsg_test()
{
    ENTER_TESTSET
    test210();
}
