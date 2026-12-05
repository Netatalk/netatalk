/*
 * The Netatalk Test-Suite
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
 * Copyright (C) 2003 Didier Gautheron <dgautheron@magic.fr>
 * Copyright (C) 2024-2026 Daniel Markstedt <daniel@mindani.net>
 * Copyright (C) 2026 Andy Lemin (andylemin)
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

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <atalk/compat.h>

#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"
#include "testreport.h"
#include "afpclient.h"
#include "afphelper.h"
#include "testhelper.h"

static int CurTestResult;
static char *Why;
#define SKIPPED_MSG_BUFSIZE 256
static char skipped_msg_buf[SKIPPED_MSG_BUFSIZE];
static char failure_location[256];
static char skip_reason[SKIPPED_MSG_BUFSIZE];

/*!
 * @brief Format a complete test string without accepting truncation.
 *
 * @param[out] dst  Destination buffer; may be NULL when size is zero
 * @param[in] size  Buffer capacity in bytes, including the terminating NUL
 * @param[in] fmt   printf-style format string
 *
 * @returns 0 on success, -1 on formatting error or insufficient capacity
 *
 * On failure, clear dst when size is nonzero. Set errno to ENAMETOOLONG
 * for insufficient capacity; otherwise preserve the error from vsnprintf.
 */
int test_format(char *dst, size_t size, const char *fmt, ...)
{
    va_list args;
    int len;
    va_start(args, fmt);
    len = vsnprintf(dst, size, fmt, args);
    va_end(args);

    if (len < 0 || (size_t)len >= size) {
        if (size) {
            dst[0] = '\0';
        }

        if (len >= 0) {
            errno = ENAMETOOLONG;
        }

        return -1;
    }

    return 0;
}

/* ------------------------- */
void test_skipped(int why)
{
    char *s;

    switch (why) {
    case T_CONN2:
        s = "second user";
        break;

    case T_PATH:
        s = "has to be run on localhost with -c volume path";
        break;

    case T_LOCKING:
        s = "server option 'strict locking = yes' and -L";
        break;

    case T_AFP2:
        s = "AFP 2.x";
        break;

    case T_AFP3:
        s = "AFP 3.x";
        break;

    case T_AFP30:
        s = "AFP 3.0 only";
        break;

    case T_AFP31:
        s = "AFP 3.1 or higher";
        break;

    case T_AFP32:
        s = "AFP 3.2 or higher";
        break;

    case T_UNIX_PREV:
        s = "volume with UNIX privileges";
        break;

    case T_NO_UNIX_PREV:
        s = "volume without UNIX privileges";
        break;

    case T_UNIX_GROUP:
        s = "server and client same groups mapping";
        break;

    case T_UTF8:
        s = "volume with UTF8 encoding";
        break;

    case T_VOL2:
        s = "a second volume";
        break;

    case T_VOL_SMALL:
        s = "a bigger volume";
        break;

    case T_ID:
        s = "AFP FileID calls";
        break;

    case T_MAC:
        s = "not compatible with AppleShare AFP server";
        break;

    case T_ACL:
        s = "volume with ACL support";
        break;

    case T_EA:
        s = "volume with filesystem Extended Attributes support";
        break;

    case T_ADEA:
        s = "volume must not use AppleDouble metadata";
        break;

    case T_ADV2:
        s = "volume must use AppleDouble metadata";
        break;

    case T_NOSYML:
        s = "volume without option 'follow symlinks'";
        break;

    case T_SINGLE:
        s = "run individually with -f";
        break;

    case T_VOL_BIG:
        s = "a smaller volume";
        break;

    case T_MANUAL:
        s = "Interactive mode";
        break;

    case T_NONDETERM:
        s = "nondeterministic behavior";
        break;

    case T_NOROOT:
        s = "server without root privileges";
        break;

    case T_CRED:
        s = "username/password for the AFP server";
        break;

    case T_V2CONV:
        s = "AppleDouble v2 to EA conversion enabled (convert appledouble = yes)";
        break;

    case T_EXTMAP:
        s = "extmap.conf type/creator mapping";
        break;

    case T_UAM:
        s = "required UAM support on the AFP server";
        break;

    case T_AFP22_31:
        s = "AFP 2.2 to 3.1";
        break;

    default:
        s = "UNKNOWN REASON - this is a bug";
        break;
    }

    if (Color) {
        snprintf(skipped_msg_buf, sizeof(skipped_msg_buf),
                 ANSI_BBLUE "SKIPPED (%s)" ANSI_NORMAL, s);
    } else {
        snprintf(skipped_msg_buf, sizeof(skipped_msg_buf), "SKIPPED (%s)", s);
    }

    strlcpy(skip_reason, s, sizeof(skip_reason));
    CurTestResult = 3;
}

/* ------------------------- */
void test_failed_at(const char *file, int line)
{
    fprintf(stderr, "\n*** ERROR: test_failed() called at %s:%d ***\n", file, line);

    if (!Quiet) {
        fprintf(stderr, "\tFAILED\n");
    }

    ExitCode = 1;
    CurTestResult = 1;
    snprintf(failure_location, sizeof(failure_location), "%s:%d", file, line);
}

/* ------------------------- */
void test_nottested(void)
{
    if (!Quiet) {
        fprintf(stderr, "\tNOT TESTED\n");
    }

    if (!ExitCode) {
        ExitCode = 2;
    }

    CurTestResult = 2;
}

/* ------------------------- */
void enter_test(void)
{
    testreport_begin_case();

    if (EmptyVol) {
        clear_volume(VolID, Conn);

        if (Conn2) {
            clear_volume(VolID, Conn2);
        }
    }

    CurTestResult = 0;
    Why = "";
    failure_location[0] = '\0';
    skip_reason[0] = '\0';
}

/* ------------------------- */
void exit_test(char *name)
{
    char *s;
    char unknown_result[64];

    switch (CurTestResult) {
    case 0:
        PassCount++;

        if (Color) {
            s = ANSI_BGREEN "PASSED" ANSI_NORMAL;
        } else {
            s = "PASSED";
        }

        break;

    case 1:
        strlcpy(FailedTests[FailCount], name, 255);
        FailedTests[FailCount][255] = '\0';
        FailCount++;

        if (Color) {
            s = ANSI_BRED "FAILED" ANSI_NORMAL;
        } else {
            s = "FAILED";
        }

        break;

    case 2:
        strlcpy(NotTestedTests[NotTestedCount], name, 255);
        NotTestedTests[NotTestedCount][255] = '\0';
        NotTestedCount++;

        if (Color) {
            s = ANSI_BYELLOW "NOT TESTED" ANSI_NORMAL;
        } else {
            s = "NOT TESTED";
        }

        break;

    case 3:
        strlcpy(SkippedTests[SkipCount], name, 255);
        SkippedTests[SkipCount][255] = '\0';
        SkipCount++;
        s = skipped_msg_buf;
        break;

    default:
        snprintf(unknown_result, sizeof(unknown_result), "UNKNOWN RESULT (%d)",
                 CurTestResult);
        s = unknown_result;
        break;
    }

    fprintf(stdout, "%s - ", name);
    fprintf(stdout, "%s%s\n", s, Why);
    fflush(stdout);
    testreport_end_case(name, CurTestResult, failure_location, skip_reason);
}
