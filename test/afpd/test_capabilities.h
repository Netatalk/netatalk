/*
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

/*!
 * @file
 * @brief Component test capability identifiers and availability checks
 */

#ifndef TEST_CAPABILITIES_H
#define TEST_CAPABILITIES_H

#include <atalk/volume.h>

enum test_capability {
    TEST_CAP_FAULT_INJECT,   /* LD_PRELOAD libc interposition reaches libatalk */
    TEST_CAP_EA_SYS,         /* the test filesystem supports user xattrs (ea=sys) */
    TEST_CAP_SOCKET_SPLICE,  /* splice() from an AF_UNIX socket into a pipe */
    TEST_CAP_ACL_SET,        /* the test filesystem stores an ACL set on it */
    TEST_CAP_XATTR_WATCH,    /* the preload counts libatalk's xattr reads */
    TEST_CAP_STAT_WATCH,     /* the preload counts libatalk's stat() calls */
    TEST_CAP_FSTAT_WATCH,    /* the preload counts every fstat() */
    TEST_CAP_CLOSE_WATCH,    /* the preload counts close() calls */
    TEST_CAP_PREAD_WATCH,    /* the preload counts pread() calls */
    TEST_CAP_CHDIR_WATCH,    /* the preload counts chdir() calls */
    TEST_CAP_OPENAT_WATCH,   /* the preload counts openat() calls */
    TEST_CAP_SLEEP_HOOK,     /* the preload runs a hook ahead of nanosleep() */
    TEST_CAP_POLL_FULL,      /* the preload's poll() can find no room to write */
    TEST_CAP_READDIR_HOOK,   /* the preload runs a hook ahead of readdir() */
};

int test_capability(enum test_capability cap, const struct vol *vol);

const char *test_capability_name(enum test_capability cap);

#endif /* TEST_CAPABILITIES_H */
