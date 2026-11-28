/*
 * Copyright (C) 2010 Frank Lahm <franklahm@googlemail.com>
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
 * @brief The nad rm command: delete entries with their CNIDs and metadata
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <bstrlib.h>

#include <atalk/adouble.h>
#include <atalk/queue.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

#include "nad.h"
#include "ftw.h"

#define STRIP_TRAILING_SLASH(p) {                                   \
        while ((p).p_end > (p).p_path + 1 && (p).p_end[-1] == '/')  \
            *--(p).p_end = 0;                                       \
    }

static afpvol_t volume;

static cnid_t did, pdid;
static int Rflag;
static int badrm, rval;

static char           *netatalk_dirs[] = {
    ".AppleDB",
    ".AppleDesktop",
    NULL
};

/* Forward declarations */
static int rm(const char *fpath, const struct stat *sb, int tflag,
              struct FTW *ftwbuf);

/*!
 * @brief Tell whether a name is one of the netatalk folders .AppleDB and
 * .AppleDesktop
 *
 * @param[in] name  entry name
 * @returns the matching table entry, or NULL
 */
static const char *check_netatalk_dirs(const char *name)
{
    const int max_dirs = 2;

    for (int c = 0; c < max_dirs && netatalk_dirs[c]; c++) {
        if ((strcmp(name, netatalk_dirs[c])) == 0) {
            return netatalk_dirs[c];
        }
    }

    return NULL;
}

/*!
 * @brief Step the directory ID of the walk back to the parent after nftw leaves
 * a directory
 */
static void upfunc(void)
{
    did = pdid;
}

/*!
 * @brief Print the usage of nad rm and exit with EXIT_FAILURE
 */
static void usage_rm(void)
{
    printf(
        "Usage: nad rm [-vR] <file|dir> [<file|dir> ...]\n\n"
        "The rm utility attempts to remove non-directory type files on an AFP volume.\n"
        "The corresponding CNIDs are deleted from the volumes database,\n"
        "and AppleDouble metadata is removed from the file system if present.\n\n"
        "The options are as follows:\n\n"
        "   -R   Attempt to remove the file hierarchy rooted in each file argument.\n"
        "   -v   Be verbose when deleting files, showing them as they are removed.\n"
    );
    exit(EXIT_FAILURE);
}

/*!
 * @brief Run the nad rm command, which deletes entries with their CNIDs and
 * AppleDouble data
 *
 * The -R option deletes directory trees, and -v prints each deleted entry.
 * Each argument gets a fresh volume state and a depth-first walk. A shell
 * glob can name a data file and its `._` file on adouble:ea, so a `._`
 * argument that vanished with its data file passes quietly.
 *
 * @param[in] argc  argument count, from the rm command on
 * @param[in] argv  argument vector, from the rm command on
 * @param[in] obj   AFP configuration with the volumes
 * @returns 0, or 1 when an entry fails, while usage errors exit
 */
int nad_rm(int argc, char *argv[], AFPObj *obj)
{
    int ch;
    pdid = htonl(1);
    did = htonl(2);

    while ((ch = getopt(argc, argv, "vR")) != -1)
        switch (ch) {
        case 'R':
            Rflag = 1;
            break;

        case 'v':
            vflag = 1;
            break;

        default:
            usage_rm();
            break;
        }

    argc -= optind;
    argv += optind;

    if (argc < 1) {
        usage_rm();
    }

    set_signal();
    cnid_init();
    /* Set end of argument list */
    argv[argc] = NULL;
    /* A glob can name both a data file and its sidecar. Remember existing
     * sidecars before deleting any data files, which also removes metadata. */
    unsigned char *sidecars = calloc(argc, sizeof(*sidecars));

    if (sidecars == NULL) {
        NAD_FATAL("Cannot allocate sidecar list: %s", strerror(errno));
    }

    for (int i = 0; i < argc; i++) {
        const char *name = strrchr(argv[i], '/');
        name = name ? name + 1 : argv[i];
        sidecars[i] = strncmp(name, "._", 2) == 0
                      && ad_valid_header_osx(argv[i], -1) == 0;
    }

    for (int i = 0; argv[i] != NULL; i++) {
        /* Load .volinfo file for source */
        if (openvol_optional(obj, argv[i], &volume) != 0) {
            badrm = rval = 1;
            continue;
        }

        /* Reject directories before the depth-first walk can unlink children. */
        struct stat st;

        if (sidecars[i] && volume.vol->v_path
                && volume.vol->v_adouble == AD_VERSION_EA
                && lstat(argv[i], &st) != 0 && errno == ENOENT) {
            closevol(&volume);
            continue;
        }

        if (!Rflag && lstat(argv[i], &st) == 0 && S_ISDIR(st.st_mode)) {
            NAD_INFO("%s is a directory", argv[i]);
            badrm = rval = 1;
            closevol(&volume);
            continue;
        }

        if (nftw(argv[i], rm, upfunc, 20, FTW_DEPTH | FTW_PHYS) != 0) {
            badrm = rval = 1;

            if (alarmed) {
                NAD_INFO("...break");
            } else {
                NAD_INFO("Error: %s", argv[i]);
            }
        }

        closevol(&volume);
    }

    free(sidecars);
    return rval;
}

/*!
 * @brief Delete one entry during the depth-first nftw walk of nad rm
 *
 * Inside a volume the call deletes the CNID of the entry before it unlinks
 * the entry. For a file it also deletes the AppleDouble data. Entries
 * inside .AppleDouble on adouble:v2 skip the CNID step. A `._` file with a
 * valid header on adouble:ea goes away as plain metadata. A directory needs
 * -R, and devices, sockets, and FIFOs stay as errors.
 *
 * For .AppleDB and .AppleDesktop the call returns FTW_SKIP_SUBTREE. Since
 * nad rm walks without FTW_ACTIONRETVAL, that value ends the walk.
 *
 * @param[in] path   entry path
 * @param[in] statp  lstat result of the entry
 * @param[in] tflag  nftw type flag
 * @param[in] ftw    walk position, unused
 * @returns 0 to go on, or a nonzero value that ends the walk
 */
static int rm(const char *path,
              const struct stat *statp,
              int tflag,
              struct FTW *ftw _U_)
{
    cnid_t cnid;

    if (alarmed) {
        return -1;
    }

    if (volume.vol == NULL) {
        NAD_INFO("Error: could not open volume for %s (not removed)", path);
        badrm = rval = 1;
        return -1;
    }

    const char *dir = strrchr(path, '/');

    if (dir == NULL) {
        dir = path;
    } else {
        dir++;
    }

    if (check_netatalk_dirs(dir) != NULL) {
        return FTW_SKIP_SUBTREE;
    }

    /* ._ resource sidecars have no CNID of their own. They may already have
     * been removed by vfs_deletefile() while walking a sibling data file. */
    if (volume.vol->v_path && volume.vol->v_adouble == AD_VERSION_EA
            && strncmp(dir, "._", 2) == 0) {
        if (tflag == FTW_NS && errno == ENOENT) {
            return 0;
        }

        if (tflag != FTW_NS && S_ISREG(statp->st_mode)
                && ad_valid_header_osx(path, -1) == 0) {
            if (unlink(path) != 0 && errno != ENOENT) {
                NAD_INFO("unlink: %s: %s", path, strerror(errno));
                badrm = rval = 1;
                return -1;
            }

            return 0;
        }
    }

    if (tflag == FTW_NS || tflag == FTW_DNR) {
        NAD_INFO("Cannot access %s: %s", path, strerror(errno));
        badrm = rval = 1;
        return -1;
    }

    switch (statp->st_mode & S_IFMT) {
    case S_IFLNK:
        if (volume.vol->v_path) {
            if ((volume.vol->v_adouble == AD_VERSION2)
                    && (strstr(path, ".AppleDouble") != NULL)) {
                /* symlink inside adouble dir */
                if (unlink(path) != 0) {
                    badrm = rval = 1;
                }

                break;
            }

            /* Get CNID of Parent and add new childir to CNID database */
            pdid = did;

            if ((cnid = cnid_for_path(volume.vol->v_cdb, volume.vol->v_path, path,
                                      &did)) == CNID_INVALID) {
                nad_report_cnid_reset(volume.vol->v_path);
                NAD_INFO("Error resolving CNID for %s", path);
                return -1;
            }

            if (cnid_delete(volume.vol->v_cdb, cnid) != 0) {
                NAD_INFO("Error removing CNID %u for %s", ntohl(cnid), path);
                return -1;
            }
        }

        if (unlink(path) != 0) {
            badrm = rval = 1;
            break;
        }

        break;

    case S_IFDIR:
        if (!Rflag) {
            NAD_INFO("%s is a directory", path);
            badrm = rval = 1;
            return -1;
        }

        if (volume.vol->v_path) {
            if ((volume.vol->v_adouble == AD_VERSION2)
                    && (strstr(path, ".AppleDouble") != NULL)) {
                /* should be adouble dir itself */
                if (rmdir(path) != 0) {
                    NAD_INFO("Error removing dir \"%s\": %s", path, strerror(errno));
                    badrm = rval = 1;
                    return -1;
                }

                break;
            }

            /* Get CNID of Parent and add new childir to CNID database */
            if ((did = cnid_for_path(volume.vol->v_cdb, volume.vol->v_path, path,
                                     &pdid)) == CNID_INVALID) {
                nad_report_cnid_reset(volume.vol->v_path);
                NAD_INFO("Error resolving CNID for %s", path);
                return -1;
            }

            if (cnid_delete(volume.vol->v_cdb, did) != 0) {
                NAD_INFO("Error removing CNID %u for %s", ntohl(did), path);
                return -1;
            }
        }

        if (rmdir(path) != 0) {
            NAD_INFO("Error removing dir \"%s\": %s", path, strerror(errno));
            badrm = rval = 1;
            return -1;
        }

        break;

    case S_IFBLK:
    case S_IFCHR:
        NAD_INFO("%s is a device file.", path);
        badrm = rval = 1;
        break;

    case S_IFSOCK:
        NAD_INFO("%s is a socket.", path);
        badrm = rval = 1;
        break;

    case S_IFIFO:
        NAD_INFO("%s is a FIFO.", path);
        badrm = rval = 1;
        break;

    default:
        if (volume.vol->v_path) {
            if ((volume.vol->v_adouble == AD_VERSION2)
                    && (strstr(path, ".AppleDouble") != NULL)) {
                /* file in adouble dir */
                if (unlink(path) != 0) {
                    badrm = rval = 1;
                }

                break;
            }

            /* Get CNID of Parent and add new childir to CNID database */
            pdid = did;

            if ((cnid = cnid_for_path(volume.vol->v_cdb, volume.vol->v_path, path,
                                      &did)) == CNID_INVALID) {
                nad_report_cnid_reset(volume.vol->v_path);
                NAD_INFO("Error resolving CNID for %s", path);
                return -1;
            }

            if (cnid_delete(volume.vol->v_cdb, cnid) != 0) {
                NAD_INFO("Error removing CNID %u for %s", ntohl(cnid), path);
                return -1;
            }

            /* Ignore errors, because with -R adouble stuff is always alread gone */
            volume.vol->vfs->vfs_deletefile(volume.vol, -1, path);
        }

        if (unlink(path) != 0) {
            badrm = rval = 1;
            break;
        }

        break;
    }

    if (vflag && !badrm) {
        (void)printf("%s\n", path);
    }

    return 0;
}
