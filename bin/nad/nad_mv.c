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
 * @brief The nad mv command: move entries with their CNIDs and metadata
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/bstrlib_compat.h>
#include <atalk/queue.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

#include "nad.h"

#define STRIP_TRAILING_SLASH(p) {                                   \
        while ((p).p_end > (p).p_path + 1 && (p).p_end[-1] == '/')  \
            *--(p).p_end = 0;                                       \
    }

static int fflg, iflg, nflg, vflg;

static AFPObj *afp_obj;
static afpvol_t svolume, dvolume;
static cnid_t did, pdid;
static int copy(char *, char *);
static int do_move(char *, char *);

/*!
 * @brief Print the usage and the options of nad mv, then exit with EXIT_FAILURE
 */
static void usage_mv(void)
{
    printf(
        "Usage: nad mv [-f | -i | -n] [-v] source target\n"
        "       nad mv [-f | -i | -n] [-v] source ... directory\n\n"
        "The mv utility moves files and directories in an AFP volume.\n"
        "The corresponding CNIDs are updated in the volume's database,\n"
        "and AppleDouble metadata is moved accordingly.\n"
        "If source and destination are on different volumes,\n"
        "the files are copied and removed from the source.\n\n"
        "The following options are available:\n\n"
        "   -f   Do not prompt for confirmation before overwriting the destination\n"
        "        path.  (The -f option overrides any previous -i or -n options.)\n"
        "   -i   Cause mv to write a prompt to standard error before moving a file\n"
        "        that would overwrite an existing file.  If the response from the\n"
        "        standard input begins with the character `y' or `Y', the move is\n"
        "        attempted.  (The -i option overrides any previous -f or -n\n"
        "        options.)\n"
        "   -n   Do not overwrite an existing file.  (The -n option overrides any\n"
        "        previous -f or -i options.)\n"
        "   -v   Cause mv to be verbose, showing files after they are moved.\n"
    );
    exit(EXIT_FAILURE);
}

/*!
 * @brief Run the nad mv command, which moves entries with their metadata
 *
 * The options are -f, -i, -n, and -v. With two arguments and a target that
 * is not a directory, the call moves the source to the target. Otherwise
 * the last argument names a directory, and each source moves into it under
 * its base name. Within one volume an entry keeps its CNID.
 *
 * @param[in] argc  argument count, starting one word before mv
 * @param[in] argv  argument vector, starting one word before mv
 * @param[in] obj   AFP configuration with the volumes
 * @returns 0, or 1 when a source fails, while usage errors exit
 */
int nad_mv(int argc, char *argv[], AFPObj *obj)
{
    size_t baselen;
    size_t len;
    int rval;
    char *endp;
    struct stat sb;
    int ch;
    char path[MAXPATHLEN];
    pdid = htonl(1);
    did = htonl(2);
    argc--;
    argv++;

    while ((ch = getopt(argc, argv, "finv")) != -1)
        switch (ch) {
        case 'i':
            iflg = 1;
            fflg = nflg = 0;
            break;

        case 'f':
            fflg = 1;
            iflg = nflg = 0;
            break;

        case 'n':
            nflg = 1;
            fflg = iflg = 0;
            break;

        case 'v':
            vflg = 1;
            break;

        default:
            usage_mv();
        }

    argc -= optind;
    argv += optind;

    if (argc < 2) {
        usage_mv();
    }

    set_signal();
    cnid_init();
    afp_obj = obj;

    if (openvol_optional(obj, argv[argc - 1], &dvolume) != 0) {
        return 1;
    }

    /*
     * If the stat on the target fails or the target isn't a directory,
     * try the move.  More than 2 arguments is an error in this case.
     */
    if (stat(argv[argc - 1], &sb) || !S_ISDIR(sb.st_mode)) {
        if (argc > 2) {
            usage_mv();
        }

        if (openvol_optional(obj, argv[0], &svolume) != 0) {
            return 1;
        }

        rval = do_move(argv[0], argv[1]);
        closevol(&svolume);
        closevol(&dvolume);
        return rval;
    }

    /* It's a directory, move each file into it. */
    if (strlen(argv[argc - 1]) >= sizeof(path)) {
        NAD_INFO("%s: destination pathname too long", argv[argc - 1]);
        return 1;
    }

    size_t copied = strlcpy(path, argv[argc - 1], sizeof(path));

    if (copied >= sizeof(path)) {
        NAD_INFO("%s: destination pathname too long", argv[argc - 1]);
        return 1;
    }

    baselen = strlen(path);
    endp = &path[baselen];

    if (!baselen || *(endp - 1) != '/') {
        *endp++ = '/';
        ++baselen;
    }

    rval = 0;

    for (int i = 0; i < argc - 1; i++) {
        /*
         * Find the last component of the source pathname using basename
         */
        char *src_copy = strdup(argv[i]);

        if (src_copy == NULL) {
            NAD_INFO("Memory allocation error");
            rval = 1;
            continue;
        }

        const char *base_name = basename(src_copy);
        len = strnlen(base_name, PATH_MAX);

        if ((baselen + len) >= PATH_MAX) {
            NAD_INFO("%s: destination pathname too long", argv[i]);
            free(src_copy);
            rval = 1;
            continue;
        }

        /* Copy safely with bounds checking */
        if (strlcpy(endp, base_name, PATH_MAX - baselen) >= (PATH_MAX - baselen)) {
            NAD_INFO("%s: destination pathname too long", argv[i]);
            free(src_copy);
            rval = 1;
            continue;
        }

        if (openvol_optional(obj, argv[i], &svolume) != 0) {
            rval = 1;
        } else {
            if (do_move(argv[i], path)) {
                rval = 1;
            }

            closevol(&svolume);
        }

        free(src_copy);
    }

    closevol(&dvolume);
    return rval;
}

/*!
 * @brief Move one source to a target path
 *
 * Without -f an existing target stays under -n, and -i asks before the move.
 * A target without write access asks too, and an answer other than yes
 * keeps the target.
 *
 * Outside AFP volumes the call renames the entry. Within one volume it also
 * moves the AppleDouble file of a regular file. It then updates the CNID
 * record with the new parent and name and stores the CNID in the target
 * metadata. Across volumes or devices it runs nad cp -R -p and then deletes
 * the source.
 *
 * @param[in] from  source path
 * @param[in] to    target path
 * @returns 0, or 1 or -1 for an error
 */
static int do_move(char *from, char *to)
{
    struct stat sb;
    int ask, ch, first;

    /*
     * Check access.  If interactive and file exists, ask user if it
     * should be replaced.  Otherwise if file exists but isn't writable
     * make sure the user wants to clobber it.
     */
    if (!fflg && !access(to, F_OK)) {
        /* prompt only if source exist */
        if (lstat(from, &sb) == -1) {
            NAD_INFO("%s: %s", from, strerror(errno));
            return 1;
        }

        ask = 0;

        if (nflg) {
            if (vflg) {
                printf("%s not overwritten\n", to);
            }

            return 0;
        } else if (iflg) {
            (void)fprintf(stderr, "overwrite %s? (y/n [n]) ", to);
            ask = 1;
        } else if (access(to, W_OK) && !stat(to, &sb)) {
            (void)fprintf(stderr, "override for %s? (y/n [n]) ", to);
            ask = 1;
        }

        if (ask) {
            first = ch = getchar();

            while (ch != '\n' && ch != EOF) {
                ch = getchar();
            }

            if (first != 'y' && first != 'Y') {
                (void)fprintf(stderr, "not overwritten\n");
                return 0;
            }
        }
    }

    int mustcopy = 0;

    if (!svolume.vol->v_path && !dvolume.vol->v_path) {
        if (renameat(AT_FDCWD, from, AT_FDCWD, to) == 0) {
            if (vflg) {
                printf("%s -> %s\n", from, to);
            }

            return 0;
        }

        if (errno != EXDEV) {
            NAD_INFO("rename %s to %s: %s", from, to, strerror(errno));
            return 1;
        }

        mustcopy = 1;
        goto docopy;
    }

    /*
     * Besides the usual EXDEV we copy instead of moving if
     * 1) source AFP volume != dest AFP volume
     * 2) either source or dest isn't even an AFP volume
     */
    if (!svolume.vol->v_path
            || !dvolume.vol->v_path
            || strcmp(svolume.vol->v_path, dvolume.vol->v_path) != 0) {
        mustcopy = 1;
    }

    cnid_t cnid = 0;

    if (!mustcopy) {
        if ((cnid = cnid_for_path(svolume.vol->v_cdb, svolume.vol->v_path, from,
                                  &did)) == CNID_INVALID) {
            nad_report_cnid_reset(svolume.vol->v_path);
            NAD_INFO("Couldn't resolve CNID for %s", from);
            return -1;
        }

        int srcfd = open(from, O_RDONLY);

        if (srcfd == -1) {
            NAD_INFO("Can't open %s: %s", from, strerror(errno));
            return -1;
        }

        if (fstat(srcfd, &sb) != 0) {
            close(srcfd);
            NAD_INFO("Can't fstat %s: %s", from, strerror(errno));
            return -1;
        }

        /* Create missing metadata, or reject an unreadable header, before
         * renaming the data fork. The VFS move then carries it to the target. */
        struct adouble source_ad;
        int source_flags = ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE;

        if (S_ISDIR(sb.st_mode)) {
            source_flags |= ADFLAGS_DIR;
        }

        ad_init(&source_ad, svolume.vol);

        if (ad_open(&source_ad, from, source_flags, 0666) != 0) {
            NAD_INFO("Error opening adouble for: %s", from);
            close(srcfd);
            return 1;
        }

        if (ad_close(&source_ad, ADFLAGS_HF) != 0) {
            NAD_INFO("Error closing adouble for: %s", from);
            close(srcfd);
            return 1;
        }

        if (renameat(AT_FDCWD, from, AT_FDCWD, to) != 0) {
            close(srcfd);

            if (errno == EXDEV) {
                char path[MAXPATHLEN];

                /*
                 * If the source is a symbolic link and is on another
                 * filesystem, it can be recreated at the destination.
                 */
                if (lstat(from, &sb) == -1) {
                    NAD_INFO("%s: %s", from, strerror(errno));
                    return -1;
                }

                /* Can't mv(1) a mount point. */
                if (!S_ISLNK(sb.st_mode) && realpath(from, path) == NULL) {
                    NAD_INFO("cannot resolve %s: %s: %s", from, path, strerror(errno));
                    return 1;
                }

                /* Cross-device: fall through to copy-and-remove */
                mustcopy = 1;
                goto docopy;
            } else { /* != EXDEV */
                NAD_INFO("rename %s to %s: %s", from, to, strerror(errno));
                return 1;
            }
        } /* rename != 0*/

        close(srcfd);

        switch (sb.st_mode & S_IFMT) {
        case S_IFREG:
            if (dvolume.vol->vfs->vfs_renamefile(dvolume.vol, -1, from, to) != 0) {
                NAD_INFO("Error moving adouble file for %s", from);
                return -1;
            }

            break;

        case S_IFDIR:
            break;

        default:
            NAD_INFO("Not a file or dir: %s", from);
            return -1;
        }

        /* get CNID of new parent dir */
        cnid_t newpdid, newdid;

        if ((newdid = cnid_for_paths_parent(&dvolume, to, &newpdid)) == CNID_INVALID) {
            NAD_INFO("Couldn't resolve CNID for parent of %s", to);
            return -1;
        }

        if (stat(to, &sb) != 0) {
            NAD_INFO("Can't stat %s: %s", to, strerror(errno));
            return 1;
        }

        char *p = strdup(to);
        char *name = basename(p);

        if (cnid_update(dvolume.vol->v_cdb, cnid, &sb, newdid, name,
                        strlen(name)) != 0) {
            NAD_INFO("Can't update CNID for: %s", to);
            free(p);
            return 1;
        }

        free(p);
        struct adouble ad;
        ad_init(&ad, dvolume.vol);
        int adflags = ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE;

        if (S_ISDIR(sb.st_mode)) {
            adflags |= ADFLAGS_DIR;
        }

        if (ad_open(&ad, to, adflags, 0666) != 0) {
            NAD_INFO("Error opening adouble for: %s", to);
            return 1;
        }

        ad_setid(&ad, sb.st_dev, sb.st_ino, cnid, newdid, dvolume.db_stamp);
        int metadata_error = ad_flush(&ad);

        if (ad_close(&ad, ADFLAGS_HF) != 0 || metadata_error != 0) {
            NAD_INFO("Error saving adouble for: %s", to);
            return 1;
        }

        if (vflg) {
            printf("%s -> %s\n", from, to);
        }

        return 0;
    }

docopy:

    if (mustcopy) {
        return copy(from, to);
    }

    /* If we get here it's an error */
    return -1;
}

/*!
 * @brief Delete a path outside a volume, and for a directory everything below
 * it
 *
 * The call does not follow symbolic links. The first failure ends it.
 *
 * @param[in] path  path to delete
 * @returns 0, or -1 with errno for an error
 */
static int remove_path(const char *path)
{
    struct stat sb;

    if (lstat(path, &sb) != 0) {
        return -1;
    }

    if (S_ISDIR(sb.st_mode)) {
        DIR *d = opendir(path);

        if (d == NULL) {
            return -1;
        }

        struct dirent *ent;

        char child[MAXPATHLEN];

        while ((ent = readdir(d)) != NULL) {
            if (DIR_DOT_OR_DOTDOT(ent->d_name)) {
                continue;
            }

            snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);

            if (remove_path(child) != 0) {
                closedir(d);
                return -1;
            }
        }

        closedir(d);
        return rmdir(path);
    }

    return unlink(path);
}

/*!
 * @brief Move an entry across volumes or devices by running nad cp and then
 * deleting the source
 *
 * The call first deletes an existing target, which works only for a file or
 * an empty directory. It then runs nad cp -R -p, with -v under -v. Inside a
 * volume nad rm -R deletes the source, and outside one remove_path does.
 *
 * @param[in] from  source path
 * @param[in] to    target path
 * @returns 0, or 1 for an error
 */
static int copy(char *from, char *to)
{
    struct stat sb;

    if (lstat(to, &sb) == 0) {
        /* Destination path exists. */
        if (S_ISDIR(sb.st_mode)) {
            if (rmdir(to) != 0) {
                NAD_INFO("rmdir %s: %s", to, strerror(errno));
                return 1;
            }
        } else {
            if (unlink(to) != 0) {
                NAD_INFO("unlink %s: %s", to, strerror(errno));
                return 1;
            }
        }
    } else if (errno != ENOENT) {
        NAD_INFO("%s: %s", to, strerror(errno));
        return 1;
    }

    /* Copy source to destination. */
    {
        char *cp_argv[] = {
            "cp", vflg ? "-Rpv" : "-Rp", from, to, NULL
        };
        optind = 1;

        if (nad_cp(4, cp_argv, afp_obj) != 0) {
            NAD_INFO("cp -R %s %s: failed", from, to);
            return 1;
        }
    }

    /* Delete the source. */
    if (svolume.vol->v_path) {
        char *rm_argv[] = { "rm", "-R", from, NULL };
        optind = 1;

        if (nad_rm(3, rm_argv, afp_obj) != 0) {
            NAD_INFO("rm -R %s: failed", from);
            return 1;
        }
    } else {
        if (remove_path(from) != 0) {
            NAD_INFO("remove %s: %s", from, strerror(errno));
            return 1;
        }
    }

    return 0;
}
