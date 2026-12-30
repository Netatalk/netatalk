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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1997 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 *
 * modified from main.c. this handles afp options.
 */

/*!
 * @file
 * @brief Command line parsing and version output of afpd
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */


#include <arpa/inet.h>
#include <ctype.h>
#include <grp.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atalk/compat.h>
#include <atalk/errchk.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/util.h>

#include "status.h"
#include "auth.h"
#include "dircache.h"

#define LENGTH 512

/*!
 * @brief Show version information about afpd.
 *
 * Used by "afpd -v".
 */
static void show_version(void)
{
    int num, i;
    printf("afpd %s - Apple Filing Protocol (AFP) daemon of Netatalk\n\n", VERSION);
    puts("This program is free software; you can redistribute it and/or modify it under");
    puts("the terms of the GNU General Public License as published by the Free Software");
    puts("Foundation; either version 2 of the License, or (at your option) any later");
    puts("version. Please see the file COPYING for further information and details.\n");
    puts("afpd has been compiled with support for these features:\n");
    num = sizeof(afp_versions) / sizeof(afp_versions[0]);
    printf("               AFP versions:\t");

    for (i = 0; i < num; i++) {
        printf("%d.%d ", afp_versions[i].av_number / 10,
               afp_versions[i].av_number % 10);
    }

    puts("");
    printf("           Transport layers:\t");
#ifdef NO_DDP
    puts("TCP/IP");
#else
    puts("TCP/IP AppleTalk");
#endif
    printf("              CNID backends:\t");
#ifdef CNID_BACKEND_MYSQL
    printf("mysql ");
#endif
    printf("sqlite ");
    puts("");
    printf("       Default CNID backend:\t");
    puts(DEFAULT_CNID_SCHEME);
}

/*!
 * @brief Show extended version information about afpd and Netatalk.
 *
 * Used by "afpd -V".
 */
static void show_version_extended(void)
{
    printf("                 Build type:\t");
    puts(BUILD_TYPE);
    printf("              Verbose debug:\t");
#ifdef DEBUG
    puts("Yes");
#else
    puts("No");
#endif
    printf(" Debugging (no ALRM/TICKLE):\t");
#ifdef DEBUGGING
    puts("Yes");
#else
    puts("No");
#endif
    printf("           Zeroconf backend:\t");
#if defined (HAVE_MDNS)
    puts("mDNSResponder");
#elif defined (HAVE_AVAHI)
    puts("Avahi");
#else
    puts("No");
#endif
    printf("       TCP wrappers support:\t");
#ifdef TCPWRAP
    puts("Yes");
#else
    puts("No");
#endif
    printf("              Quota support:\t");
#ifndef NO_QUOTA_SUPPORT
    puts("Yes");
#else
    puts("No");
#endif
    printf("           cracklib support:\t");
#ifdef USE_CRACKLIB
    puts("Yes");
#else
    puts("No");
#endif
    printf("                 EA support:\t");
    puts(EA_MODULES);
    printf("                ACL support:\t");
#ifdef HAVE_ACLS
    puts("Yes");
#else
    puts("No");
#endif
    printf("               LDAP support:\t");
#ifdef HAVE_LDAP
    puts("Yes");
#else
    puts("No");
#endif
    printf("  Spotlight search backends:\t");
#ifdef WITH_SPOTLIGHT
    puts(SPOTLIGHT_BACKENDS);
#else
    puts("None");
#endif
    printf("              DTrace probes:\t");
#ifdef WITH_DTRACE
    puts("Yes");
#else
    puts("No");
#endif
    printf("                FCE support:\t");
#ifdef WITH_FCE
    puts("Yes");
#else
    puts("No");
#endif
    printf("           recvfile support:\t");
#ifdef WITH_RECVFILE
    puts("Yes");
#else
    puts("No");
#endif
    printf("           sendfile support:\t");
#ifdef WITH_SENDFILE
    puts("Yes");
#else
    puts("No");
#endif
}

/*!
 * Display compiled-in default paths and the account for the server's own files
 */
static void show_paths(void)
{
    printf("                   afp.conf:\t%s\n", _PATH_CONFDIR "afp.conf");
    printf("                extmap.conf:\t%s\n", _PATH_CONFDIR "extmap.conf");
    printf("            state directory:\t%s\n", _PATH_STATEDIR);
    printf("         afp_signature.conf:\t%s\n",
           _PATH_STATEDIR "afp_signature.conf");
    printf("           afp_voluuid.conf:\t%s\n", _PATH_STATEDIR "afp_voluuid.conf");
    printf("            UAM search path:\t%s\n", _PATH_AFPDUAMPATH);
    printf("       Server messages path:\t%s\n", SERVERTEXT);
    printf("             server account:\t%s\n", NETATALK_USER);
}

/*!
 * Display usage information about afpd.
 */
static void show_usage(void)
{
    fprintf(stderr, "Usage:\tafpd [-du] [-F configfile]\n");
    fprintf(stderr, "\tafpd -h|-v|-V\n");
}

/*!
 * @brief Parse the afpd command line into the command line fields of a server
 * object
 *
 * The -d option sets OPTION_DEBUG, -u sets OPTION_SINGLEUSER, and -F stores
 * the configuration file path. The -v, -V, and -h options print and exit 0.
 * An unknown option or an extra argument prints the usage and exits with
 * status 2. Resetting optind lets each server object parse the arguments.
 *
 * @param[in,out] obj  server object
 * @param[in]     ac   argument count
 * @param[in]     av   argument vector
 */
void afp_options_parse_cmdline(AFPObj *obj, int ac, char **av)
{
    int c, err = 0;
    optind = 1;

    while (EOF != (c = getopt(ac, av, "duF:vVh"))) {
        switch (c) {
        case 'd':
            obj->cmdlineflags |= OPTION_DEBUG;
            break;

        case 'u':
            obj->cmdlineflags |= OPTION_SINGLEUSER;
            break;

        case 'F':
            obj->cmdlineconfigfile = strdup(optarg);
            break;

        case 'v':	/* version */
            show_version();
            puts("");
            show_paths();
            puts("");
            exit(0);

        case 'V':	/* extended version */
            show_version();
            show_version_extended();
            puts("");
            show_paths();
            puts("");
            exit(0);

        case 'h':	/* usage */
            show_usage();
            exit(0);

        default :
            err++;
        }
    }

    if (err || optind != ac) {
        show_usage();
        exit(2);
    }

    return;
}
