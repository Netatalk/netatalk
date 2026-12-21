/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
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
 * @brief The nad command: entry point and subcommand dispatch
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <atalk/cnid.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/util.h>

#include "nad.h"

/* Workaround for mismatched gid_t type and getgrouplist() prototype on macOS */
#ifdef __APPLE__
#define my_gid_type int
#else
#define my_gid_type gid_t
#endif

static AFPObj obj;

typedef enum {
    CMD_UNKNOWN = -1,
    CMD_LS,
    CMD_CP,
    CMD_RM,
    CMD_MV,
    CMD_SET,
    CMD_FIND,
    CMD_MKDIR,
    CMD_RMDIR,
    CMD_BIN,
    CMD_HEX,
    CMD_UNBIN,
    CMD_UNHEX,
#ifdef HAVE_STUFFIT
    CMD_SIT,
    CMD_UNSIT,
#endif
    CMD_VERSION
} nad_command_t;

/*!
 * @brief Map a nad subcommand name to its command code
 *
 * The names sit and unsit exist only with StuffIt support, and -v and
 * --version map to CMD_VERSION.
 *
 * @param[in] cmd  subcommand name
 * @returns the command code, or CMD_UNKNOWN
 */
static nad_command_t get_command(const char *cmd)
{
    if (STRCMP(cmd, ==, "ls")) {
        return CMD_LS;
    }

    if (STRCMP(cmd, ==, "cp")) {
        return CMD_CP;
    }

    if (STRCMP(cmd, ==, "rm")) {
        return CMD_RM;
    }

    if (STRCMP(cmd, ==, "mv")) {
        return CMD_MV;
    }

    if (STRCMP(cmd, ==, "set")) {
        return CMD_SET;
    }

    if (STRCMP(cmd, ==, "find")) {
        return CMD_FIND;
    }

    if (STRCMP(cmd, ==, "mkdir")) {
        return CMD_MKDIR;
    }

    if (STRCMP(cmd, ==, "rmdir")) {
        return CMD_RMDIR;
    }

    if (STRCMP(cmd, ==, "bin")) {
        return CMD_BIN;
    }

    if (STRCMP(cmd, ==, "hex")) {
        return CMD_HEX;
    }

    if (STRCMP(cmd, ==, "unbin")) {
        return CMD_UNBIN;
    }

    if (STRCMP(cmd, ==, "unhex")) {
        return CMD_UNHEX;
    }

#ifdef HAVE_STUFFIT

    if (STRCMP(cmd, ==, "sit")) {
        return CMD_SIT;
    }

    if (STRCMP(cmd, ==, "unsit")) {
        return CMD_UNSIT;
    }

#endif

    if (STRCMP(cmd, ==, "-v") || STRCMP(cmd, ==, "--version")) {
        return CMD_VERSION;
    }

    return CMD_UNKNOWN;
}

/*!
 * @brief Print the usage of nad and its subcommands to stdout
 */
static void usage_main(void)
{
#ifdef HAVE_STUFFIT
    printf("Usage: nad [-F configfile] [--force] ls|cp|rm|mv|mkdir|rmdir|set|find|bin|unbin|hex|unhex|sit|unsit [file|dir, ...]\n");
#else
    printf("Usage: nad [-F configfile] [--force] ls|cp|rm|mv|mkdir|rmdir|set|find|bin|unbin|hex|unhex [file|dir, ...]\n");
#endif
    printf("       nad -v|--version\n");
}

/*!
 * @brief Print the netatalk version of nad to stdout
 */
static void show_version(void)
{
    printf("nad (Netatalk %s)\n", VERSION);
}

/*!
 * @brief Release volume and configuration state on normal and fatal exits
 */
static void nad_cleanup(void)
{
    for (struct vol *vol = getvolumes(); vol; vol = vol->v_next) {
        if (vol->v_cdb) {
            cnid_close(vol->v_cdb);
        }
    }

    unload_volumes(&obj);
    afp_config_free(&obj);
    free(obj.groups);
}

/*!
 * @brief Parse the global options of nad, load afp.conf, and run a subcommand
 *
 * The -F option names the afp.conf file, and --force lets the commands work
 * outside AFP volumes. The tool runs with the real user ID and its groups
 * and logs as afp.conf sets. It loads the volumes and then passes the
 * remaining arguments to the subcommand.
 *
 * @param[in] argc  argument count
 * @param[in] argv  argument vector
 * @returns the exit status of the subcommand, or 1 for a usage or configuration
 *          error
 */
int main(int argc, char **argv)
{
    int arg_idx = 1;

    if (argc < 2) {
        usage_main();
        return 1;
    }

    while (arg_idx < argc) {
        if (strcmp(argv[arg_idx], "-F") == 0) {
            if (++arg_idx >= argc) {
                usage_main();
                return 1;
            }

            obj.cmdlineconfigfile = argv[arg_idx++];
        } else if (strcmp(argv[arg_idx], "--force") == 0) {
            forceflag = 1;
            arg_idx++;
        } else {
            break;
        }
    }

    if (atexit(nad_cleanup) != 0) {
        fputs("nad: cannot register configuration cleanup\n", stderr);
        return 1;
    }

    if (afp_config_parse(&obj, "nad") != 0) {
        return 1;
    }

    obj.uid = getuid();
    const struct passwd *pwd = getpwuid(obj.uid);

    if (pwd) {
        int ngroups = 0;
        my_gid_type *groups = NULL;
        getgrouplist(pwd->pw_name, pwd->pw_gid, NULL, &ngroups);
        groups = malloc(sizeof(my_gid_type) * ngroups);

        if (groups) {
            if (getgrouplist(pwd->pw_name, pwd->pw_gid, groups, &ngroups) >= 0) {
                obj.groups = malloc(sizeof(my_gid_type) * ngroups);

                if (obj.groups) {
                    memcpy(obj.groups, groups, sizeof(my_gid_type) * ngroups);
                    obj.ngroups = ngroups;
                }
            }

            free(groups);
        }
    }

    setuplog(obj.options.logconfig, obj.options.logfile,
             obj.options.log_us_timestamp);

    if (load_afp_conf_vols(&obj, LV_DEFAULT) != 0) {
        return 1;
    }

    if (arg_idx >= argc) {
        usage_main();
        return 1;
    }

    nad_command_t cmd = get_command(argv[arg_idx]);

    switch (cmd) {
    case CMD_LS:
        return nad_ls(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_CP:
        return nad_cp(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_RM:
        return nad_rm(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_MV:
        return nad_mv(argc - arg_idx + 1, argv + arg_idx - 1, &obj);

    case CMD_SET:
        return nad_set(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_FIND:
        return nad_find(argc - arg_idx + 1, argv + arg_idx - 1, &obj);

    case CMD_MKDIR:
        return nad_mkdir(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_RMDIR:
        return nad_rmdir(argc - arg_idx, argv + arg_idx, &obj);

    case CMD_BIN:
    case CMD_HEX:
    case CMD_UNBIN:
    case CMD_UNHEX:
        return nad_archive(argc - arg_idx, argv + arg_idx, &obj);
#ifdef HAVE_STUFFIT

    case CMD_SIT:
    case CMD_UNSIT:
        return nad_stuffit(argc - arg_idx, argv + arg_idx, &obj);
#endif

    case CMD_VERSION:
        show_version();
        return 0;

    case CMD_UNKNOWN:
    default:
        usage_main();
        return 1;
    }
}
