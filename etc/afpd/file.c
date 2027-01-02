/*
 * Copyright (C) 2023-2026 Daniel Markstedt <daniel@mindani.net>
 * Copyright (C) 2025-2026 Andy Lemin (andylemin)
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
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief File parameters and the AFP file commands: FPCreateFile, FPCopyFile,
 * FPExchangeFiles, and the file ID commands
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <utime.h>

#include <atalk/adouble.h>
#include <atalk/acl.h>
#include <atalk/afp.h>
#include <atalk/afp_util.h>
#include <atalk/cnid.h>
#include <atalk/dsi.h>
#include <atalk/ea.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/server_ipc.h>

#ifdef WITH_SPOTLIGHT
#include <atalk/spotlight.h>
#endif

#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>

#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "file.h"
#include "filedir.h"
#include "ad_cache.h"
#include "fork.h"
#include "tickle_worker.h"
#include "unix.h"
#include "volume.h"

/*!
 * @code
 * the format for the finderinfo fields (from IM: Toolbox Essentials):
 * field         bytes        subfield    bytes
 *
 * files:
 * ioFlFndrInfo  16      ->       type    4  type field
 *                             creator    4  creator field
 *                               flags    2  finder flags:
 *					     alias, bundle, etc.
 *                            location    4  location in window
 *                              folder    2  window that contains file
 *
 * ioFlXFndrInfo 16      ->     iconID    2  icon id
 *                              unused    6  reserved
 *                              script    1  script system
 *                              xflags    1  reserved
 *                           commentID    2  comment id
 *                           putawayID    4  home directory id
 * @endcode
 */

const uint8_t ufinderi[ADEDLEN_FINDERI] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0
};

static const uint8_t old_ufinderi[] = {
    'T', 'E', 'X', 'T', 'U', 'N', 'I', 'X'
};

/*!
 * @brief Dircache entry of a file path, looked up once per request
 *
 * A hit in path->d_cached skips the name length scan and the hash walk.
 * Otherwise dircache_search_by_name runs, and its result lands in d_cached
 * for later consumers of the same request.
 *
 * @param[in]     vol   volume of the file
 * @param[in]     dir   directory that holds the file
 * @param[in,out] path  path of the file, its d_cached memo updated
 * @returns the dircache entry, or NULL when the file has none
 */
struct dir *path_resolve_cached_file(const struct vol *vol,
                                     const struct dir *dir, struct path *path)
{
    struct dir *cached = path_cached_file(path);

    if (cached == NULL && path->u_name != NULL) {
        cached = dircache_search_by_name(vol, dir, path->u_name,
                                         strnlen(path->u_name,
                                                 CNID_MAX_PATH_LEN));
        path->d_cached = cached;
    }

    return cached;
}

/*!
 * @brief The dircache entry a request's path names
 *
 * A directory's entry is path->d_dir. A file's comes from the memoized
 * lookup of path_resolve_cached_file().
 *
 * @param[in]     vol   volume of the object
 * @param[in]     dir   directory that holds a file
 * @param[in,out] path  path of the object, its d_cached memo updated for a
 *                      file
 * @returns the dircache entry, or NULL when a file has none
 */
struct dir *path_entry(const struct vol *vol, const struct dir *dir,
                       struct path *path)
{
    return path_isadir(path) ? path->d_dir
           : path_resolve_cached_file(vol, dir, path);
}

/*!
 * @brief Whether a client-supplied symlink target stays inside the volume
 *
 * The setfilparams call asks it before it turns a file into a symlink.
 * Absolute targets and targets with a .. component fail at once. The target
 * counts from the directory of link_path. It must resolve through realpath to
 * a path inside the volume, on the device of the volume root.
 *
 * @param[in] vol        volume of the link
 * @param[in] link_path  path of the file that becomes the symlink
 * @param[in] target     requested link target
 * @returns 1 when the target is safe, 0 otherwise
 */
static int symlink_target_safe(const struct vol *vol,
                               const char *link_path,
                               const char *target)
{
    char target_path[MAXPATHLEN + 1];
    char link_dir[MAXPATHLEN + 1];
    char *slash;
    char *resolved_target = NULL;
    int safe = 0;

    if (target[0] == '/' || path_has_dot_component(target, 0)) {
        return 0;
    }

    if (strlcpy(link_dir, link_path, sizeof(link_dir)) >= sizeof(link_dir)) {
        return 0;
    }

    slash = strrchr(link_dir, '/');

    if (slash == link_dir) {
        slash[1] = '\0';
    } else if (slash) {
        *slash = '\0';
    } else {
        strlcpy(link_dir, ".", sizeof(link_dir));
    }

    if (snprintf(target_path, sizeof(target_path), "%s/%s", link_dir, target)
            >= sizeof(target_path)) {
        return 0;
    }

    resolved_target = realpath_safe(target_path);

    if (resolved_target) {
        if (path_at_or_below(resolved_target, vol->v_path)) {
            struct stat vol_st, target_st;

            if (stat(vol->v_path, &vol_st) == 0 &&
                    stat(resolved_target, &target_st) == 0 &&
                    vol_st.st_dev == target_st.st_dev) {
                safe = 1;
            }
        }

        free(resolved_target);
    }

    return safe;
}

/*!
 * @brief Whether a metadata read may also probe the forks other processes hold
 *
 * ADFLAGS_CHECK_OF opens the data fork. A FIFO, socket, or device node has no
 * fork bands to probe, and ad_open refuses such a probe, so a read of its
 * metadata skips the probe. A symlink passes: ad_open emulates it under
 * O_NOFOLLOW, and with followed symlinks the stat already names the target.
 * Without a valid stat the probe runs and ad_open checks the type itself.
 *
 * @param[in] path  file whose metadata is read
 * @returns true when ADFLAGS_CHECK_OF may be passed for path
 */
static bool can_probe_forks(const struct path *path)
{
    if (!path->st_valid || path->st_errno != 0) {
        return true;
    }

    return S_ISREG(path->st.st_mode) || S_ISLNK(path->st.st_mode);
}

/*!
 * @brief Check whether AFP DeleteInhibit forbids a destructive operation.
 *
 * Read the in-core header when a fork with loaded metadata is held. A held fork
 * with a data descriptor reads the metadata through its own adouble, whose
 * descriptors serve the read, because closing a second descriptor of the file
 * would drop the fork's locks. Otherwise use a private ad_metadata(). Metadata
 * read errors fail closed.
 *
 * @param[in]     vol    volume containing the file
 * @param[in]     dirfd  parent directory fd, or -1 for the current directory
 * @param[in,out] path   file to check, its stat filled when missing
 *
 * @returns AFP_OK when replacement is allowed, AFPERR_OLOCK when DeleteInhibit
 *          is set, or AFPERR_ACCESS when the metadata cannot be read safely
 */
int check_delete_inhibit(const struct vol *vol, int dirfd, struct path *path)
{
    const struct ofork *ofm;
    uint16_t attr = 0;
    ofm = of_findnameat(vol, dirfd, path);

    if (ofm != NULL && ad_meta_open(ofm->of_ad)) {
        ad_getattr(ofm->of_ad, &attr);
    } else {
        struct adouble admeta;
        struct adouble *adp = &admeta;
        /* ADFLAGS_CHECK_OF opens the data fork, allowing ad_metadata() to retry
         * an EACCES read as root.  Without it, an EA path read can mask EACCES
         * as ENOENT and miss NODELETE.  A special file skips the probe, which
         * ad_open would refuse and this check would then fail closed. */
        int flags = can_probe_forks(path) ? ADFLAGS_CHECK_OF : 0;

        if (ofm != NULL && ad_data_fileno(ofm->of_ad) >= 0) {
            adp = ofm->of_ad;
            flags = 0;
        } else {
            ad_init(&admeta, vol);
        }

        const off_t rlen = adp->ad_rlen;
        const int rc = ad_metadataat(dirfd, path->u_name, flags, adp);
        /* the read measures the resource fork by the name; a held fork keeps
         * the length of its own, whatever the read returned */
        adp->ad_rlen = rlen;

        if (rc == 0) {
            ad_getattr(adp, &attr);
            ad_close(adp, ADFLAGS_HF | flags);
        } else if (!can_probe_forks(path)
                   && (errno == EOPNOTSUPP || errno == ENOTSUP)) {
            /* a filesystem without EAs on special files, as ZFS on FreeBSD,
             * holds no DeleteInhibit for one */
            LOG(log_debug, logtype_afpd,
                "check_delete_inhibit('%s'): special file without metadata",
                path->u_name);
        } else if (errno != ENOENT) {
            LOG(log_error, logtype_afpd,
                "check_delete_inhibit('%s'): metadata read failed (%s); "
                "refusing destructive operation with AFPERR_ACCESS",
                path->u_name, strerror(errno));
            return AFPERR_ACCESS;
        }
    }

    if (!(vol->v_ignattr & ATTRBIT_NODELETE)
            && (attr & htons(ATTRBIT_NODELETE))) {
        return AFPERR_OLOCK;
    }

    return AFP_OK;
}

/*!
 * @brief Whether a deny mode or a byte-range lock on a file refuses its
 *        replacement, as they refuse FPDelete
 *
 * The session's own forks answer from its lock bookkeeping, other processes'
 * from the file's locks, which of_get_locks() reads through a held fork's
 * descriptor; an open alone refuses nothing.
 *
 * @param[in]     vol   volume of the file
 * @param[in,out] path  the file in the working directory, with its stat
 * @returns AFP_OK, AFPERR_BUSY for a deny mode or a lock, AFPERR_NOOBJ when
 *          the file has gone, or AFPERR_ACCESS when its locks cannot be read
 */
static int replace_blocked(const struct vol *vol, struct path *path)
{
    const struct ofork *of = of_findname(vol, path);
    int df_locked;
    int rf_locked;
    uint16_t band_held;

    if (of != NULL && of_delete_blocked(of, NULL, NULL)) {
        return AFPERR_BUSY;
    }

    switch (of_get_locks(vol, -1, path, 1, 0, 0, 1, 0, 0, ALL_BAND_BITS, 1,
                         &df_locked, &rf_locked, &band_held)) {
    case OF_LOCKS_OK:
        return df_locked || rf_locked
               || (band_held & DELETE_BLOCKING_BAND_BITS)
               ? AFPERR_BUSY : AFP_OK;

    case OF_LOCKS_NOENT:
        return AFPERR_NOOBJ;

    default:
        return AFPERR_ACCESS;
    }
}

/*!
 * @brief Whether FPDelete's delete-inhibit and lock checks refuse a replace
 *
 * @param[in]     vol   volume of the file
 * @param[in,out] path  the file in the working directory, with its stat
 * @returns AFP_OK, or the refusal's answer: AFPERR_OLOCK, AFPERR_BUSY,
 *          AFPERR_NOOBJ or AFPERR_ACCESS
 */
static int replace_refused(const struct vol *vol, struct path *path)
{
    const int err = check_delete_inhibit(vol, -1, path);
    return err != AFP_OK ? err : replace_blocked(vol, path);
}

/*!
 * @brief Stage a symbolic link beside a file, under a name of its own
 *
 * symlink() supplies O_EXCL-like collision handling, so an existing name is
 * never overwritten. The name is VFS_SYMLINK_STAGE, the process ID, a dash
 * and a serial, a form that listings leave out and requests may not name.
 *
 * @param[in]  path     the file the link is to replace, relative to the
 *                      working directory
 * @param[in]  target   symbolic link target
 * @param[out] tmppath  receives the staged link's path, MAXPATHLEN + 1 bytes
 * @param[out] lst      receives the staged link's lstat()
 *
 * @returns 0, or -1 with errno set and no link left, unless the link's
 *          unlink failed too, which the log names
 */
static int stage_symlink(const char *path, const char *target, char *tmppath,
                         struct stat *lst)
{
    static unsigned int serial;
    const char *slash = strrchr(path, '/');
    size_t dirlen = slash ? (size_t)(slash - path + 1) : 0;
    int saved_errno;

    for (unsigned int attempt = 0; attempt < 128; attempt++) {
        int len = snprintf(tmppath, MAXPATHLEN + 1,
                           "%.*s" VFS_SYMLINK_STAGE "%ld-%u",
                           (int)dirlen, path, (long)getpid(), serial++);

        if (len < 0 || len > MAXPATHLEN) {
            errno = ENAMETOOLONG;
            return -1;
        }

        if (symlink(target, tmppath) == 0) {
            if (lstat(tmppath, lst) == 0) {
                return 0;
            }

            saved_errno = errno;

            if (netatalk_unlink(tmppath) != AFP_OK) {
                LOG(log_error, logtype_afpd,
                    "stage_symlink(\"%s\"): the staged link %s/%s stays: %s",
                    path, cfrombstr(curdir->d_fullpath), tmppath,
                    strerror(errno));
            }

            errno = saved_errno;
            return -1;
        }

        if (errno != EEXIST) {
            return -1;
        }
    }

    errno = EEXIST;
    return -1;
}

/*! A staged link and the file it replaces */
struct staged_link {
    const struct vol *vol;
    struct path *file;  /*!< the file, named in the working directory, with
                         *   the stat the request's checks read */
    const char *tmppath;
    int refused;        /*!< the answer to a rename whose checks failed */
    bool renamed;       /*!< the link took the file's name */
};

/*!
 * @brief Whether a conversion's name still holds the file's device and inode
 *
 * @param[in]  link  the staged link
 * @param[out] st    the name's stat
 * @returns AFP_OK when it does, AFPERR_NOOBJ when the name holds another
 *          object, or the failed stat's answer
 */
static int name_holds_file(const struct staged_link *link, struct stat *st)
{
    if (ostat(link->file->u_name, st, vol_syml_opt(link->vol)) != 0) {
        return stat_answer(errno);
    }

    return st->st_dev == link->file->st.st_dev
           && st->st_ino == link->file->st.st_ino ? AFP_OK : AFPERR_NOOBJ;
}

/*!
 * @brief Rename a staged link over its file if the request's checks pass again
 *
 * Another session can lock, delete or replace the file while the backend
 * waits to hold its row. The name must hold the file as the request read it
 * before the refusal checks, as closing their probes drops this process's
 * locks on whatever the name holds, and after them with the same ctime: a
 * new file can take the freed inode, and a changed one leaves the link's
 * target, read from it, stale. A change within one ctime tick passes.
 *
 * @param[in,out] arg  the staged link
 * @returns 0, or -1 with errno set
 */
static int rename_staged_link(void *arg)
{
    struct staged_link *link = arg;
    const struct timespec was = atalk_stat_ctime_timespec(&link->file->st);
    struct timespec now;
    struct stat st;

    if ((link->refused = name_holds_file(link, &st)) == AFP_OK) {
        link->refused = replace_refused(link->vol, link->file);
    }

    if (link->refused == AFP_OK
            && (link->refused = name_holds_file(link, &st)) == AFP_OK) {
        now = atalk_stat_ctime_timespec(&st);

        if (!atalk_timespec_eq(&was, &now)) {
            link->refused = AFPERR_MISC;
        }
    }

    if (link->refused != AFP_OK) {
        errno = EBUSY;
        return -1;
    }

    if (rename(link->tmppath, link->file->u_name) != 0) {
        return -1;
    }

    link->renamed = true;
    return 0;
}

/*!
 * @brief Replace a file with a symlink that keeps the file's CNID
 *
 * The link keeps the CNID only while its row records the file's device and
 * inode: a row another object left at the name stays that object's. Where it
 * keeps the CNID, the backend renames the link over the file inside its hold
 * of the row and gives the row the link's device and inode, so another
 * session's lookup or listing that meets the link waits for the hold to end.
 * On MySQL, a user who may not lock a table that the open did not read as
 * InnoDB gets no hold: a row change after the backend's check then leaves
 * the link without the CNID. A row another session moved or rewrote before
 * the check leaves the file in place. An update that fails after the rename
 * runs once more while the row still records the file. A row dropped before
 * the check, or after such an update, leaves the link to take a CNID of its
 * own.
 *
 * @param[in]     vol     volume of the file
 * @param[in,out] path    the file, named in the working directory, which
 *                        takes the link's stat
 * @param[in]     target  the link's target
 * @param[out]    id      the CNID the link keeps, CNID_INVALID when it keeps
 *                        none, or after a failure the CNID read for the name
 *                        or CNID_INVALID
 * @returns AFP_OK, the refusal's answer of a check at the rename, or
 *          AFPERR_MISC when the link could not be staged, the backend could
 *          not answer, another session moved or rewrote the row or changed
 *          the file, the replace failed, the link had no stat after it, or
 *          the row could not take the link
 */
static int symlink_keeps_cnid(const struct vol *vol, struct path *path,
                              const char *target, cnid_t *id)
{
    static char buf[CNID_PATH_OVERHEAD + MAXPATHLEN + 1];
    char rowname[MAXPATHLEN + 1];
    char tmppath[MAXPATHLEN + 1];
    const size_t len = strnlen(path->u_name, CNID_MAX_PATH_LEN);
    struct staged_link link = { vol, path, tmppath, AFP_OK, false };
    struct dir *stale;
    struct stat lst;
    uint64_t dev = 0;
    uint64_t ino = 0;
    int changed = 0;
    AFP_CNID_START("cnid_get");
    *id = cnid_get(vol->v_cdb, curdir->d_did, path->u_name, len);
    AFP_CNID_DONE();

    if (*id == CNID_INVALID && CNID_ERRNO_IS_BACKEND_FAILURE()) {
        return AFPERR_MISC;
    }

    if (*id != CNID_INVALID) {
        cnid_t row = *id;
        const char *name;
        AFP_CNID_START("cnid_resolve");
        name = cnid_resolve_row(vol->v_cdb, &row, buf, sizeof(buf), &dev,
                                &ino);
        AFP_CNID_DONE();

        if (name == NULL && CNID_ERRNO_IS_BACKEND_FAILURE()) {
            return AFPERR_MISC;
        }

        if (name == NULL || !cnid_row_holds(vol->v_cdb, dev, ino, &path->st)) {
            *id = CNID_INVALID;
        } else {
            /* the update's condition is the row's name as it reads back */
            strlcpy(rowname, name, sizeof(rowname));
        }
    }

    /* the file's entry records the file's inode, not the link's */
    if ((stale = dircache_search_by_name(vol, curdir, path->u_name, len))
            != NULL) {
        dir_remove(vol, stale, 0);
    }

    if (stage_symlink(path->u_name, target, tmppath, &lst) != 0) {
        return AFPERR_MISC;
    }

    if (*id == CNID_INVALID) {
        (void)rename_staged_link(&link);
    } else {
        AFP_CNID_START("cnid_update_row");
        changed = cnid_update_row(vol->v_cdb, *id, curdir->d_did, rowname,
                                  strlen(rowname), dev, ino, &lst,
                                  rename_staged_link, &link);
        AFP_CNID_DONE();
    }

    /* a second read tells a dropped row from a changed one and, after the
     * rename, whether the row took the link or still records the file */
    if (*id != CNID_INVALID && changed != 1
            && (changed == 0 || link.renamed)) {
        cnid_t row = *id;
        uint64_t now_dev = 0;
        uint64_t now_ino = 0;
        const char *now;
        AFP_CNID_START("cnid_resolve");
        now = cnid_resolve_row(vol->v_cdb, &row, buf, sizeof(buf), &now_dev,
                               &now_ino);
        AFP_CNID_DONE();

        if (now == NULL && !CNID_ERRNO_IS_BACKEND_FAILURE()) {
            *id = CNID_INVALID;

            if (!link.renamed) {
                (void)rename_staged_link(&link);
            }
        } else if (now != NULL && link.renamed && row == curdir->d_did
                   && strcmp(now, rowname) == 0) {
            if (cnid_row_holds(vol->v_cdb, now_dev, now_ino, &lst)) {
                changed = 1;
            } else if (now_dev == dev && now_ino == ino) {
                AFP_CNID_START("cnid_update_row");
                changed = cnid_update_row(vol->v_cdb, *id, curdir->d_did,
                                          rowname, strlen(rowname), dev, ino,
                                          &lst, NULL, NULL);
                AFP_CNID_DONE();
            }
        }
    }

    if (!link.renamed) {
        if (netatalk_unlink(tmppath) != AFP_OK) {
            LOG(log_error, logtype_afpd,
                "symlink_keeps_cnid(\"%s\"): the staged link %s/%s stays: %s",
                path->u_name, cfrombstr(curdir->d_fullpath), tmppath,
                strerror(errno));
        }

        return link.refused != AFP_OK ? link.refused : AFPERR_MISC;
    }

    /* the metadata written next needs the link's stat */
    if (of_stat(vol, path) != 0) {
        return AFPERR_MISC;
    }

    if (*id != CNID_INVALID && changed != 1) {
        LOG(log_error, logtype_afpd,
            "symlink_keeps_cnid(\"%s\"): the link could not take CNID %u",
            path->u_name, ntohl(*id));
        return AFPERR_MISC;
    }

    return AFP_OK;
}

/*!
 * @brief Whether Finder info carries no real type and creator
 *
 * @param[in] finder  Finder info
 * @returns 1 when type and creator are all zero or the old TEXTUNIX default, 0
 *          otherwise
 */
static int default_type(void *finder)
{
    if (!memcmp(finder, ufinderi, 8) || !memcmp(finder, old_ufinderi, 8)) {
        return 1;
    }

    return 0;
}

/*!
 * @brief Fill data with the Finder info of a file
 *
 * The AppleDouble FinderInfo entry serves first. Without one, data starts as
 * the default Finder info, and a dot file on a volume with AFPVOL_INV_DOTS
 * gets the invisible flag. On macOS an ea volume then consults the native
 * Finder info EA. When the caller passes islink and the volume follows
 * symlinks, the info marks an alias of type slnk and creator rhap. When the
 * type stays the default, the extension map supplies type and creator.
 *
 * @param[in]  vol     volume of the file
 * @param[in]  upath   Unix name of the file
 * @param[in]  adp     AppleDouble with metadata, or NULL
 * @param[out] data    receives ADEDLEN_FINDERI bytes
 * @param[in]  islink  nonzero when the file is a symlink
 * @returns data
 */
void *get_finderinfo(const struct vol *vol, const char *upath,
                     struct adouble *adp, void *data, int islink)
{
    struct extmap       *em;
    void                *ad_finder = NULL;
    int                 chk_ext = 0;

    if (adp) {
        ad_finder = ad_entry(adp, ADEID_FINDERI);
    }

    if (ad_finder) {
        memcpy(data, ad_finder, ADEDLEN_FINDERI);

        /* default type ? */
        if (default_type(ad_finder)) {
            chk_ext = 1;
        }
    } else {
        memcpy(data, ufinderi, ADEDLEN_FINDERI);
        chk_ext = 1;

        if (upath && vol_inv_dots(vol) && *upath == '.') { /* make it invisible */
            uint16_t ashort;
            ashort = htons(FINDERINFO_INVISIBLE);
            memcpy((char *)data + FINDERINFO_FRFLAGOFF, &ashort, sizeof(ashort));
        }
    }

#ifdef __APPLE__

    /* If no adouble finder information was found, check for native macOS info */
    if (chk_ext && (vol->v_adouble == AD_VERSION_EA)) {
        char NativeFinderInfo[ADEDLEN_FINDERI] = {'\0'};

        if (ad_open_native_finderinfo(upath, NativeFinderInfo)) {
            memcpy(data, NativeFinderInfo, ADEDLEN_FINDERI);

            /* default type ? */
            if (!(default_type(data))) {
                chk_ext = 0;
            }
        }
    }

#endif

    if (islink && !vol_syml_opt(vol)) {
        uint16_t linkflag;
        memcpy(&linkflag, (char *)data + FINDERINFO_FRFLAGOFF, 2);
        linkflag |= htons(FINDERINFO_ISALIAS);
        memcpy((char *)data + FINDERINFO_FRFLAGOFF, &linkflag, 2);
        memcpy((char *)data + FINDERINFO_FRTYPEOFF, "slnk", 4);
        memcpy((char *)data + FINDERINFO_FRCREATOFF, "rhap", 4);
    }

    /* Only enter if no appledouble information and no finder information found. */
    if (chk_ext && (em = getextmap(upath))) {
        memcpy(data, em->em_type, sizeof(em->em_type));
        memcpy((char *)data + 4, em->em_creator, sizeof(em->em_creator));
    }

    return data;
}

/*!
 * @brief Append a name in AFP wire format to data
 *
 * A Mac name is a Pascal string of up to 31 bytes, the MACFILELEN limit. A
 * Mac name request on a session with UTF-8 names converts the Unix name to
 * the Mac charset. A UTF-8 name carries the text encoding hint of the volume
 * and a two-byte length, limited to 255 bytes.
 *
 * @param[in]  vol    volume of the name
 * @param[out] data   buffer position to append at
 * @param[in]  name   name to append, in the session's encoding
 * @param[in]  uname  Unix name of the object
 * @param[in]  id     CNID, for the name conversion
 * @param[in]  utf8   true for the UTF-8 format, false for a Mac name
 * @returns the buffer position after the name
 */
char *set_name(const struct vol *vol, char *data, char *name, char *uname,
               cnid_t id, bool utf8)
{
    uint32_t aint = (uint32_t)strlen(name);
    char *src = name;

    if (!utf8) {
        /* want mac name */
        if (utf8_encoding(vol->v_obj)) {
            /* but name is an utf8 mac name */
            char *m = utompath(vol, uname, id, 0);

            if (m == NULL) {
                aint = 0;
            } else {
                src = m;
                aint = (uint32_t)strlen(src);
            }
        }

        if (aint > MACFILELEN) {
            aint = MACFILELEN;
        }

        *data++ = aint;
    } else {
        uint32_t encoding_hint;
        uint16_t temp;

        /* FIXME safeguard, anyway if no ascii char it's game over */
        if (aint > UTF8FILELEN_EARLY) {
            aint = UTF8FILELEN_EARLY;
        }

        encoding_hint = vol->v_kTextEncoding;
        memcpy(data, &encoding_hint, sizeof(encoding_hint));
        data += sizeof(encoding_hint);
        temp = htons(aint);
        memcpy(data, &temp, sizeof(temp));
        data += sizeof(temp);
    }

    memcpy(data, src, aint);
    return data + aint;
}

/*
 * FIXME: PDINFO is UTF8 and doesn't need adp
*/
#define PARAM_NEED_ADP(b) ((b) & ((1 << FILPBIT_ATTR)  |\
				  (1 << FILPBIT_CDATE) |\
				  (1 << FILPBIT_MDATE) |\
				  (1 << FILPBIT_BDATE) |\
				  (1 << FILPBIT_FINFO) |\
				  (1 << FILPBIT_RFLEN) |\
				  (1 << FILPBIT_EXTRFLEN) |\
				  (1 << FILPBIT_PDINFO) |\
				  (1 << FILPBIT_FNUM) |\
				  (1 << FILPBIT_UNIXPR)))

/*!
 * @brief CNID of a file or directory, from the CNID database and the
 * AppleDouble header
 *
 * The AppleDouble header supplies the CNID it remembers, and cnid_add looks up
 * or creates the database record with that hint. When the two differ, the
 * header gets the database CNID. A failed cnid_add sets afp_errno, and a table
 * reset also triggers cnid_volume_reset. A broken database connection ends the
 * process.
 *
 * @param[in,out] vol    volume of the object
 * @param[in,out] adp    AppleDouble of the object, or NULL
 * @param[in]     st     stat of the object
 * @param[in]     did    parent DID
 * @param[in]     upath  Unix name of the object
 * @param[in]     len    length of upath
 * @returns the CNID in network byte order, or CNID_INVALID without a CNID
 *          database or on failure
 */
uint32_t get_id(struct vol *vol,
                struct adouble *adp,
                const struct stat *st,
                const cnid_t did,
                const char *upath,
                const int len)
{
    uint32_t adcnid;
    uint32_t dbcnid = CNID_INVALID;

    if (vol->v_cdb != NULL) {
        /* prime aint with what we think is the cnid, set did to zero for
           catching moved files */
        adcnid = ad_getid(adp, st->st_dev, st->st_ino, 0, vol->v_stamp); /* (1) */
        AFP_CNID_START("cnid_add");
        dbcnid = cnid_add(vol->v_cdb, st, did, upath, len, adcnid); /* (2) */
        AFP_CNID_DONE();

        /* Throw errors if cnid_add fails. */
        if (dbcnid == CNID_INVALID) {
            /* Callers distinguish a reset by errno, and the logging and IPC
             * send below clobber it (cnid_volume_reset()'s poll leaves EAGAIN) */
            const int cnid_errno = errno;

            switch (cnid_errno) {
            case CNID_ERR_CLOSE: /* the db is closed */
                /* Callers reply with afp_errno after a CNID_INVALID result */
                LOG(log_error, logtype_afpd,
                    "get_id: CNID database is not open for \"%s\"", upath);
                afp_errno = AFPERR_MISC;
                break;

            case CNID_ERR_RESET:
                cnid_volume_reset(vol);
                afp_errno = AFPERR_MISC;
                break;

            case CNID_ERR_BUSY:
                /* Contention, not a broken backend: retryable, unlike the
                 * CNID_ERR_DB arm below */
                LOG(log_warning, logtype_afpd,
                    "get_id: CNID backend busy for \"%s\"", upath);
                afp_errno = AFPERR_MISC;
                break;

            case CNID_ERR_CORRUPT:
                LOG(log_error, logtype_afpd,
                    "get_id: CNID backend returned unusable data for \"%s\"; "
                    "the CNID database for this volume should be rebuilt", upath);
                afp_errno = AFPERR_MISC;
                break;

            case CNID_ERR_DB:
                LOG(log_error, logtype_afpd,
                    "get_id: Connection to the CNID backend DB failed. "
                    "This is now treated as a fatal error. "
                    "Please escalate to the upstream project "
                    "if you suspect this is a bug");
                exit(EXITERR_SYS);

            case CNID_ERR_PARAM:
                LOG(log_error, logtype_afpd, "get_id: Incorrect parameters passed to cnid_add");
                afp_errno = AFPERR_PARAM;
                break;

            case CNID_ERR_PATH:
                afp_errno = AFPERR_PARAM;
                break;

            default:
                afp_errno = AFPERR_MISC;
                break;
            }

            errno = cnid_errno;
        } else if (adp && adcnid && (adcnid != dbcnid)) { /* (3) */
            /* Update the resource fork. For a folder adp is always null */
            LOG(log_debug, logtype_afpd,
                "get_id(%s/%s): calling ad_setid(old: %u, new: %u)",
                getcwdpath(), upath, htonl(adcnid), htonl(dbcnid));

            if (ad_setid(adp, st->st_dev, st->st_ino, dbcnid, did, vol->v_stamp)) {
                if (ad_flush(adp) != 0) {
                    LOG(log_error, logtype_afpd, "get_id(\"%s\"): can't flush",
                        fullpathname(upath));
                }
            }
        }
    }

    return dbcnid;
}

/*!
 * @brief Pack the file parameters that bitmap selects into buf
 *
 * The parameters follow the bit order of the AFP file bitmap. A request for
 * the file number or a name first settles the CNID. A dircache entry whose
 * inode matches provides it. Otherwise get_id assigns one, and a new dircache
 * entry records the file. With a stat from an open fork, the identity follows
 * the held object, even when its name now holds another file.
 *
 * Attributes, dates, Finder info, and the resource fork length come from adp
 * when the caller passes one. Before AFP 2.0 the no-rename and no-delete
 * attributes also set the no-write attribute. A request with FILPBIT_PDINFO
 * before AFP 3.0 comes from a ProDOS client and gets dates in local time.
 *
 * @param[in]     obj     session object
 * @param[in]     vol     volume of the file
 * @param[in]     bitmap  AFP file bitmap, FILPBIT_* bits
 * @param[in,out] path    path of the file with its stat, its id and d_cached
 *                        updated
 * @param[in]     dir     directory that holds the file
 * @param[out]    buf     reply buffer receiving the parameters
 * @param[out]    buflen  receives the bytes written
 * @param[in]     adp     AppleDouble with the metadata of the file, or NULL
 * @returns AFP_OK, AFPERR_BITMAP for an unknown bit, AFPERR_NOOBJ, AFPERR_MISC,
 *          or the afp_errno of get_id
 */
int getmetadata(const AFPObj *obj,
                struct vol *vol,
                uint16_t bitmap,
                struct path *path, struct dir *dir,
                char *buf, size_t *buflen, struct adouble *adp)
{
    char		*data, *l_nameoff = NULL, *upath;
    char                *utf_nameoff = NULL;
    char		*ade = NULL;
    int			bit = 0;
    uint32_t		aint;
    cnid_t              id = 0;
    uint16_t		ashort;
    uint8_t              achar, fdType[4];
    struct stat         *st;
    struct maccess	ma;
    int                 timeoffset = 0;
    LOG(log_debug, logtype_afpd, "getmetadata(\"%s\")", path->u_name);
    upath = path->u_name;
    st = &path->st;
    data = buf;

    if (((bitmap & ((1 << FILPBIT_FINFO) | (1 << FILPBIT_LNAME) |
                    (1 << FILPBIT_PDINFO))) && !path->m_name)
            || (bitmap & (1 << FILPBIT_LNAME)
                && utf8_encoding(obj)) /* FIXME should be m_name utf8 filename */
            || (bitmap & (1 << FILPBIT_FNUM))) {
        if (!path->id) {
            bstring fullpath = NULL;
            struct dir *cachedfile;
            int path_live = 1;
            int len = upath ? (int)strnlen(upath, CNID_MAX_PATH_LEN) : 0;

            if ((cachedfile = path_resolve_cached_file(vol, dir, path)) != NULL) {
                /* Compare fresh stat inode matches dircache entry — only
                 * when the caller actually filled the stat: an unfilled
                 * path->st is not evidence of external replacement */
                if (!path->st_valid || cachedfile->dcache_ino == st->st_ino) {
                    id = cachedfile->d_did;
                } else if (path->st_fd) {
                    /* fd-derived stat: the held object no longer matches
                     * what the path names. The entry may be right for the
                     * path — leave it; identity for THIS request must come
                     * from the held object, below. */
                    cachedfile = NULL;
                } else {
                    /* File replaced externally - invalidate dircache */
                    LOG(log_debug, logtype_afpd,
                        "getmetadata: inode mismatch (cached:%llu vs current:%llu), file replaced, invalidating cache",
                        (unsigned long long)cachedfile->dcache_ino, (unsigned long long)st->st_ino);
                    dir_remove_tree(vol, cachedfile, 1);  /* Invalid: inode mismatch detected */
                    cachedfile = NULL;
                }
            }

            if (cachedfile == NULL) {
                /* The pre-stat, liveness probe and dir_new all consume the
                 * entry's path */
                if ((fullpath = fullpath_join(dir->d_fullpath, upath)) == NULL) {
                    LOG(log_error, logtype_afpd, "getmetadata: fullpath: %s",
                        strerror(errno));
                    return AFPERR_MISC;
                }

                /* get_id() and dir_new() below mint identity from *st:
                 * with an unfilled stat (name-only bitmaps) that would
                 * store zero ino/size/dates in the CNID DB and dircache.
                 * Fill it here. */
                int name_unoccupied = 0;

                if (!path->st_valid) {
                    if (ostat(cfrombstr(fullpath), st, vol_syml_opt(vol)) == 0) {
                        path->st_valid = 1;
                        path->st_errno = 0;
                    } else if (adp != NULL && errno == ENOENT) {
                        /* Only a held fork's request reaches here without
                         * a stat (name-only bitmaps, no object fd — e.g. a
                         * v2 resource-fork-only open): the fork outlived
                         * its path. adp's header was bound to the held
                         * object when the fork was opened. */
                        path_live = 0;
                        name_unoccupied = 1;
                    } else {
                        bdestroy(fullpath);
                        return AFPERR_NOOBJ;
                    }
                } else if (path->st_fd) {
                    /* fd-derived stat: an open fork can outlive its path
                     * (renamed/deleted by another session). Only a path
                     * that still names the held object may be minted. */
                    struct stat pst;

                    if (ostat(cfrombstr(fullpath), &pst, vol_syml_opt(vol)) != 0) {
                        path_live = 0;
                        name_unoccupied = (errno == ENOENT);
                    } else if (pst.st_dev != st->st_dev
                               || pst.st_ino != st->st_ino) {
                        /* The name is occupied by a DIFFERENT object */
                        path_live = 0;
                    }
                }

                if (!path_live) {
                    /* The held object's path is gone. Its CNID may only be
                     * read: get_id/cnid_add here would rebind the object's
                     * live DB record to the dead location (and cnid_lookup
                     * deletes/rewrites on a dev/ino match at another name —
                     * not a read). The dead path must enter neither the
                     * dircache nor the DB. */
                    bdestroy(fullpath);
                    fullpath = NULL;

                    /* Adouble header id, dev/ino-verified when we have the
                     * object's stat; header-trusted otherwise (bound at
                     * fork open) */
                    if (adp == NULL) {
                        id = CNID_INVALID;
                    } else if (path->st_valid) {
                        id = ad_getid(adp, st->st_dev, st->st_ino, 0,
                                      vol->v_stamp);
                    } else {
                        id = ad_forcegetid(adp);
                    }

                    if ((id == CNID_INVALID || ntohl(id) < CNID_START)
                            && name_unoccupied && vol->v_cdb != NULL) {
                        /* Nothing lives at the name, so a record still
                         * registered there can only be the held object's.
                         * With the name occupied by another object this
                         * read would return the replacement's identity —
                         * refuse instead. */
                        AFP_CNID_START("cnid_get");
                        id = cnid_get(vol->v_cdb, dir->d_did, upath, len);
                        AFP_CNID_DONE();

                        /* The AFPERR_NOOBJ below is permanent; a backend that
                         * could not answer has not said the object is gone */
                        if (id == CNID_INVALID && CNID_ERRNO_IS_BACKEND_FAILURE()) {
                            LOG(log_warning, logtype_afpd,
                                "getmetadata(\"%s\"): CNID backend error, errno=0x%x",
                                upath, CNID_ERRNO());
                            return AFPERR_MISC;
                        }
                    }

                    if (id == CNID_INVALID || ntohl(id) < CNID_START) {
                        return AFPERR_NOOBJ;
                    }
                } else {
                    id = get_id(vol, adp, st, dir->d_did, upath, len);

                    /* get_id returns a CNID in network byte order, as does the
                     * ad_getid()/cnid_get() branch above */
                    if (ntohl(id) < CNID_START) {
                        LOG(log_error, logtype_afpd,
                            "getmetadata: get_id failed for \"%s\", invalid id %u, afp_errno=%d (%s)",
                            upath, id, afp_errno, AfpErr2name(afp_errno));
                        bdestroy(fullpath);
                        return afp_errno;
                    }
                }

                /* Get macname from unixname first */
                if (path->m_name == NULL) {
                    if ((path->m_name = utompath(vol, upath, id, utf8_encoding(obj))) == NULL) {
                        LOG(log_error, logtype_afpd, "getmetadata: utompath error");
                        bdestroy(fullpath);
                        return AFPERR_MISC;
                    }
                }

                if (path_live) {
                    /* Add it to the cache */
                    LOG(log_debug, logtype_afpd,
                        "getmetadata: caching: did:%u, \"%s\", cnid:%u",
                        ntohl(dir->d_did), upath, ntohl(id));

                    /* dir_new takes ownership of fullpath */
                    if ((cachedfile = dir_new(path->m_name, upath, vol, dir->d_did, id, fullpath,
                                              st)) == NULL) {
                        LOG(log_error, logtype_afpd, "getmetadata: error from dir_new");
                        bdestroy(fullpath);
                        return AFPERR_MISC;
                    }

                    if ((dircache_add(vol, cachedfile)) != 0) {
                        LOG(log_error, logtype_afpd, "getmetadata: fatal dircache error");
                        dir_free(cachedfile);
                        return AFPERR_MISC;
                    }

                    /* Proactively populate AD cache from adp that was just read
                     * from disk — entry was just created so has no AD data yet */
                    if (adp && adp->ad_rlen >= 0) {
                        ad_store_to_cache(adp, cachedfile);
                    }

                    /* Memoize for later consumers in this request */
                    path->d_cached = cachedfile;
                }
            }
        } else {
            id = path->id;
        }

        if (id == CNID_INVALID) {
            return afp_errno;
        }

        if (!path->m_name) {
            path->m_name = utompath(vol, upath, id, utf8_encoding(vol->v_obj));
        }
    }

    /* If this is a ProDOS client, adjust date-time values to match local time */
    if (obj->afp_version < 30 && (bitmap & 1 << FILPBIT_PDINFO)) {
        timeoffset = 1;
    }

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case FILPBIT_ATTR :
            if (adp) {
                ad_getattr(adp, &ashort);
            } else if (upath && vol_inv_dots(vol) && *upath == '.') {
                ashort = htons(ATTRBIT_INVISIBLE);
            } else {
                ashort = 0;
            }

            ashort &= ~htons(vol->v_ignattr);

            /*
             * If this is an AFP 1.1 client we need to set the WriteInhibit
             * flag if RenameInhibit and/or DeleteInhibit flags are set.
             */
            if (obj->afp_version < 20 && (ashort & htons(ATTRBIT_NORENAME)
                                          || ashort & htons(ATTRBIT_NODELETE))) {
                ashort |= htons(ATTRBIT_NOWRITE);
            }

            memcpy(data, &ashort, sizeof(ashort));
            data += sizeof(ashort);
            LOG(log_debug, logtype_afpd, "metadata('%s'): AFP Attributes: %04x",
                path->u_name, ntohs(ashort));
            break;

        case FILPBIT_PDID :
            memcpy(data, &dir->d_did, sizeof(uint32_t));
            data += sizeof(uint32_t);
            LOG(log_debug, logtype_afpd, "metadata('%s'):     Parent DID: %u",
                path->u_name, ntohl(dir->d_did));
            break;

        case FILPBIT_CDATE :
            if (!adp || (ad_getdate(adp, AD_DATE_CREATE, &aint) < 0)) {
                aint = AD_DATE_FROM_UNIX(st->st_mtime);
            }

            if (timeoffset == 1) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case FILPBIT_MDATE :
            if (adp && (ad_getdate(adp, AD_DATE_MODIFY, &aint) == 0)) {
                if (st->st_mtime > AD_DATE_TO_UNIX(aint)) {
                    aint = AD_DATE_FROM_UNIX(st->st_mtime);
                }
            } else {
                aint = AD_DATE_FROM_UNIX(st->st_mtime);
            }

            if (timeoffset == 1) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(int));
            data += sizeof(int);
            break;

        case FILPBIT_BDATE :
            if (!adp || (ad_getdate(adp, AD_DATE_BACKUP, &aint) < 0)) {
                aint = AD_DATE_START;
            }

            if (timeoffset == 1 && aint != AD_DATE_START) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(int));
            data += sizeof(int);
            break;

        case FILPBIT_FINFO :
            get_finderinfo(vol, upath, adp, (char *)data, S_ISLNK(st->st_mode));
            data += ADEDLEN_FINDERI;
            break;

        case FILPBIT_LNAME :
            l_nameoff = data;
            data += sizeof(uint16_t);
            break;

        case FILPBIT_SNAME :
            memset(data, 0, sizeof(uint16_t));
            data += sizeof(uint16_t);
            break;

        case FILPBIT_FNUM :
            memcpy(data, &id, sizeof(id));
            data += sizeof(id);
            LOG(log_debug, logtype_afpd, "metadata('%s'):           CNID: %u",
                path->u_name, ntohl(id));
            break;

        case FILPBIT_DFLEN :
            if (st->st_size > 0xffffffff) {
                aint = 0xffffffff;
            } else {
                aint = htonl(st->st_size);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case FILPBIT_RFLEN: {
            off_t rlen;

            if (adp) {
                if (adp->ad_rlen > 0xffffffff) {
                    aint = 0xffffffff;
                } else {
                    aint = htonl(adp->ad_rlen);
                }
            } else {
                /* Only NO_AD may answer rlen = 0 without a probe;
                 * UNKNOWN and RFORK_ONLY keep the on-disk fallback. */
                const struct dir *cachedfile = path_cached_file(path);

                if (cachedfile && cachedfile->dcache_rlen == AD_RLEN_NO_AD) {
                    rlen = 0;
                } else {
                    rlen = ad_reso_size(path->u_name, 0, NULL);
                }

                if (rlen > 0xffffffff) {
                    rlen = 0xffffffff;
                }

                aint = htonl(rlen);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;
        }

        /* Current client needs ProDOS info block for this file.
           Use simple heuristic and let the Mac "type" string tell
           us what the PD file code should be.  Everything gets a
           subtype of 0x0000 unless the original value was hashed
           to "pXYZ" when we created it.  See IA, Ver 2.
           <shirsch@adelphia.net> */
        case FILPBIT_PDINFO :
            if (obj->afp_version >= 30) { /* UTF8 name */
                utf_nameoff = data;
                data += sizeof(uint16_t);
                aint = 0;
                memcpy(data, &aint, sizeof(aint));
                data += sizeof(aint);
            } else {
                if (adp && (ade = ad_entry(adp, ADEID_FINDERI)) != NULL) {
                    memcpy(fdType, ade, 4);

                    if (memcmp(fdType, "TEXT", 4) == 0) {
                        achar = '\x04';
                        ashort = 0x0000;
                    } else if (memcmp(fdType, "PSYS", 4) == 0) {
                        achar = '\xff';
                        ashort = 0x0000;
                    } else if (memcmp(fdType, "PS16", 4) == 0) {
                        achar = '\xb3';
                        ashort = 0x0000;
                    } else if (memcmp(fdType, "BINA", 4) == 0) {
                        achar = '\x00';
                        ashort = 0x0000;
                    } else if (fdType[0] == 'p') {
                        achar = fdType[1];
                        ashort = htons((fdType[3] * 256) + fdType[2]);
                    } else {
                        achar = '\x00';
                        ashort = 0x0000;
                    }
                } else {
                    achar = '\x00';
                    ashort = 0x0000;
                }

                *data++ = achar;
                *data++ = 0;
                memcpy(data, &ashort, sizeof(ashort));
                data += sizeof(ashort);
                memset(data, 0, sizeof(ashort));
                data += sizeof(ashort);
            }

            break;

        case FILPBIT_EXTDFLEN:
            aint = htonl((uint64_t)st->st_size >> 32);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            aint = htonl(st->st_size);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case FILPBIT_EXTRFLEN:
            if (adp) {
                aint = htonl((uint64_t)adp->ad_rlen >> 32);
                memcpy(data, &aint, sizeof(aint));
                data += sizeof(aint);
                aint = htonl(adp->ad_rlen);
                memcpy(data, &aint, sizeof(aint));
                data += sizeof(aint);
            } else {
                const struct dir *cachedfile = path_cached_file(path);
                off_t r;

                if (cachedfile && cachedfile->dcache_rlen == AD_RLEN_NO_AD) {
                    r = 0;
                } else {
                    r = ad_reso_size(path->u_name, 0, NULL);
                }

                int64_t rlen = hton64(r);
                memcpy(data, &rlen, sizeof(rlen));
                data += sizeof(rlen);
            }

            break;

        case FILPBIT_UNIXPR :
            /* accessmode may change st_mode with ACLs */
            accessmode(obj, vol, upath, &ma, dir, st);
            aint = htonl(st->st_uid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            aint = htonl(st->st_gid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            /* FIXME: ugly hack
                   type == slnk indicates an OSX style symlink,
                   we have to add S_IFLNK to the mode, otherwise
                   10.3 clients freak out. */
            aint = st->st_mode;

            /*
             * ad_open() does not initialize adouble header
             * for symlinks. Hence this should be skipped to
             * avoid AFP_ASSERT here. Decision was made to
             * not alter ad_open() behavior so that
             * improper ops on symlink adoubles will be
             * more visible (assert).
             */
            if (adp && (ad_meta_fileno(adp) != AD_SYMLINK)
                    && (ade = ad_entry(adp, ADEID_FINDERI)) != NULL) {
                memcpy(fdType, ade, 4);

                if (memcmp(fdType, "slnk", 4) == 0) {
                    aint |= S_IFLNK;
                }
            }

            aint = htonl(aint);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            *data++ = ma.ma_user;
            *data++ = ma.ma_world;
            *data++ = ma.ma_group;
            *data++ = ma.ma_owner;
            break;

        default :
            return AFPERR_BITMAP;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

    if (l_nameoff) {
        ashort = htons(data - buf);
        memcpy(l_nameoff, &ashort, sizeof(ashort));
        data = set_name(vol, data, path->m_name, upath, id, false);
    }

    if (utf_nameoff) {
        ashort = htons(data - buf);
        memcpy(utf_nameoff, &ashort, sizeof(ashort));
        data = set_name(vol, data, path->m_name, upath, id, true);
    }

    *buflen = data - buf;
    return AFP_OK;
}

/*!
 * @brief Pack the file parameters that bitmap selects and open the metadata
 * they need
 *
 * Bits that need the AppleDouble use the metadata of an open fork when there
 * is one, and the dircache-backed ad_metadata_cached otherwise. Attribute
 * requests also look for open forks of other processes on a metadata read;
 * a cache hit skips that probe. skip_fork_check spares those syscalls during
 * an enumeration. A metadata EACCES fails the call, and any other metadata
 * error leaves the file without AppleDouble data. The getmetadata call then
 * packs the parameters.
 *
 * @param[in]     obj              session object
 * @param[in]     vol              volume of the file
 * @param[in]     bitmap           AFP file bitmap, FILPBIT_* bits
 * @param[in,out] path             path of the file with its stat
 * @param[in]     dir              directory that holds the file
 * @param[out]    buf              reply buffer receiving the parameters
 * @param[out]    buflen           receives the bytes written
 * @param[in]     skip_fork_check  nonzero to skip the open fork test, as
 *                                 enumerate does
 * @returns AFP_OK, AFPERR_ACCESS when the metadata is unreadable, or the result
 *          of getmetadata
 */
int getfilparams(const AFPObj *obj, struct vol *vol, uint16_t bitmap,
                 struct path *path,
                 struct dir *dir, char *buf, size_t *buflen, int skip_fork_check)
{
    struct adouble	ad, *adp;
    int rc = AFP_OK;
    int flags = 0;
    LOG(log_debug, logtype_afpd, "getfilparams(\"%s\")", path->u_name);
    adp = NULL;

    if (PARAM_NEED_ADP(bitmap)) {
        char *upath;
        /* Enumeration skips the open-fork probe to save syscalls. A metadata
         * cache hit also skips it, even in a dedicated file-parameter reply. */
        flags = (!skip_fork_check && (bitmap & (1 << FILPBIT_ATTR))
                 && can_probe_forks(path)) ? ADFLAGS_CHECK_OF : 0;
        adp = of_ad(vol, path, &ad);
        upath = path->u_name;

        if (adp != &ad) {
            /* Fork-owned adouble — use directly, skip cache.
             * Opportunistically populate cache if not yet loaded.
             * ad_meta_loaded(): a fork open without metadata leaves the
             * adouble's header zeroed — storing it would flip a negative
             * sentinel to a bogus positive entry. */
            struct dir *cachedfile = path_resolve_cached_file(vol, dir, path);

            if (cachedfile && cachedfile->dcache_rlen < 0
                    && ad_meta_loaded(adp)) {
                ad_store_to_cache(adp, cachedfile);
            }
        } else {
            /* No open fork — use ad_metadata_cached() */
            struct dir *cachedfile = path_resolve_cached_file(vol, dir, path);
            ad_init(&ad, vol);

            if (ad_metadata_cached(upath, flags, &ad, vol, cachedfile, false,
                                   (path->st_errno == 0) ? &path->st : NULL) < 0) {
                switch (errno) {
                case EACCES:
                    LOG(log_error, logtype_afpd,
                        "getfilparams(%s): %s: check resource fork permission?",
                        upath, strerror(errno));
                    return AFPERR_ACCESS;

                case EIO:
                    LOG(log_error, logtype_afpd, "getfilparams(%s): bad resource fork", upath);

                /* fall through */

                case ENOENT:
                default:
                    adp = NULL;
                    break;
                }
            }

            /* The ad_metadata_cached function handles ad_close() internally */
        }
    }

    rc = getmetadata(obj, vol, bitmap, path, dir, buf, buflen, adp);
    /* No ad_close() needed — handled internally or fork owns lifetime */
    return rc;
}

/*!
 * @brief Tell whether the file a link names is an entry of a folder
 *
 * @param[in] upath   name of a link in the current folder
 * @param[in] folder  stat of the folder
 * @returns true when the link's target sits in the folder
 */
static bool link_target_in(const char *upath, const struct stat *folder)
{
    char *target = realpath_safe(upath);
    struct stat st;
    bool in = false;

    if (target != NULL) {
        char *slash = strrchr(target, '/');

        if (slash != NULL) {
            /* the target's parent; a target in / keeps the slash */
            if (slash == target) {
                slash++;
            }

            *slash = '\0';
            in = stat(target, &st) == 0 && st.st_dev == folder->st_dev
                 && st.st_ino == folder->st_ino;
        }

        free(target);
    }

    return in;
}

#ifndef HAVE_EAFD
/*!
 * @brief Whether a process other than this one may hold a lock on a ._ file
 *
 * The test reads the locks through the descriptor of a fork this session
 * holds on the file, as another descriptor's close would drop that fork's
 * locks, and otherwise through a read-only descriptor of its own. A name that
 * holds no file, and a file that takes no locks, hold none; a file whose locks
 * cannot be read counts as locked, as a delete's lock read fails closed.
 *
 * @param[in] vol   volume of the working directory
 * @param[in] name  the ._ file, in the working directory
 * @returns 1 when another process holds a lock on it or its locks cannot be
 *          read, 0 otherwise
 */
static int sidecar_locked(const struct vol *vol, const char *name)
{
    struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    int fd = of_sidecar_fd(vol, name);
    const int own = fd < 0;

    if (own && (fd = open(name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW)) < 0) {
        return errno != ENOENT && errno != ENAMETOOLONG;
    }

    if (fcntl(fd, F_GETLK, &lock) != 0) {
        lock.l_type = errno == EINVAL ? F_UNLCK : F_WRLCK;
    }

    if (own) {
        close(fd);
    }

    return lock.l_type != F_UNLCK;
}
#endif /* !HAVE_EAFD */

/*!
 * @brief Open fresh metadata for a file that a create makes or empties
 *
 * The open truncates version 2's metadata file, with the resource fork it
 * holds, and makes the ea layout's EA afresh, and reads no header from
 * either, so the file takes none that a metadata file left under its name
 * holds, nor fails on one that will not parse. The ea layout's resource fork
 * goes first, as a delete removes it, unopened: a ._ file's open would
 * convert a macOS one into the metadata, a ._ name too long for the file
 * system holds none, and on Solaris the resource fork EA goes through the
 * create's own descriptor, as one opened by name and closed would drop the
 * create's lock. A ._ file that another process holds a lock on refuses the
 * create with EBUSY, as a lock on the resource fork refuses a delete, and so
 * does one whose locks cannot be read.
 *
 * @param[in]     vol   volume of the file
 * @param[in,out] ad    AppleDouble of the create, its data fork open
 * @param[in]     path  the file, in the working directory
 * @returns 0, or -1 with errno set
 */
static int createfile_meta(const struct vol *vol, struct adouble *ad,
                           const char *path)
{
    if (ad->ad_vers == AD_VERSION_EA && ad_data_fileno(ad) >= 0) {
#ifdef HAVE_EAFD
        (void)vol;
        const int gone = sys_fremovexattr(ad_data_fileno(ad), path,
                                          AD_EA_RESO) == 0
                         || errno == ENOATTR || errno == ENOENT;
#else
        const char *rpath = ad->ad_ops->ad_path(path, 0);

        if (sidecar_locked(vol, rpath)) {
            errno = EBUSY;
            return -1;
        }

        const int gone = unlink(rpath) == 0 || errno == ENOENT
                         || errno == ENAMETOOLONG;
#endif

        if (!gone) {
            return -1;
        }
    }

    return ad_open(ad, path, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE
                   | ADFLAGS_TRUNC, 0666);
}

/*!
 * @brief Empty an existing file for a hard create, under a write lock over the
 *        whole file on the create's own data descriptor
 *
 * The lock fails while another process holds a lock on the file: another afpd
 * session's fork holds share-mode locks on it, and a process outside afpd can
 * hold a byte-range lock on its data. As the descriptor that truncates holds
 * the lock from before the truncation to after it, no fork opens in between.
 * Both forks empty and the metadata starts over, as the AFP specification has
 * a hard create delete and recreate the file: under the lock the metadata
 * opens fresh through createfile_meta(), whose refusal leaves the data as it
 * was, the data then empties, and the fresh header takes the emptied file's
 * dates; a truncation that fails after it leaves the fresh metadata. The
 * release clears every lock this process holds on the file; the caller holds
 * no fork of it.
 *
 * @param[in]     vol   volume of the file
 * @param[in,out] ad    AppleDouble of the create, its data fork open alone
 * @param[in]     path  the file, in the working directory
 * @returns AFP_OK, AFPERR_BUSY while another process holds a lock on the file
 *          or on its ._ file, or the ._ file's locks cannot be read,
 *          AFPERR_DFULL, or AFPERR_ACCESS
 */
static int createfile_truncate(const struct vol *vol, struct adouble *ad,
                               const char *path)
{
    struct stat st;
    int ret = AFP_OK;

    if (ad_tmplock(ad, ADEID_DFORK, ADLOCK_WR, 0, 0, 0) != 0) {
        return errno == EACCES || errno == EAGAIN ? AFPERR_BUSY : AFPERR_ACCESS;
    }

    if (createfile_meta(vol, ad, path) != 0 || ad_dtruncate(ad, 0) != 0
            || fstat(ad_data_fileno(ad), &st) != 0) {
        switch (errno) {
        case EBUSY:
            ret = AFPERR_BUSY;
            break;

        case EDQUOT:
        case ENOSPC:
            ret = AFPERR_DFULL;
            break;

        default:
            ret = AFPERR_ACCESS;
            break;
        }
    } else {
        /* the header took its dates from the data before it emptied */
        ad_setdate(ad, AD_DATE_CREATE | AD_DATE_UNIX, (uint32_t)st.st_mtime);
        ad_setdate(ad, AD_DATE_MODIFY | AD_DATE_UNIX, (uint32_t)st.st_mtime);
        ad_setdate(ad, AD_DATE_ACCESS | AD_DATE_UNIX, (uint32_t)st.st_mtime);
    }

    (void)ad_tmplock(ad, ADEID_DFORK, ADLOCK_CLR, 0, 0, 0);
    return ret;
}

/*!
 * @brief FPCreateFile: create a file with its AppleDouble metadata
 *
 * A hard create, any nonzero flag byte, empties both forks of a file that
 * holds the name and gives it fresh metadata through createfile_truncate(),
 * so it fails with AFPERR_BUSY while another afpd session holds the file open
 * or another process holds a lock on it. A soft create fails with
 * AFPERR_EXIST when the name exists. A file that this session holds open
 * fails with AFPERR_BUSY for a hard create, also one that took the name after
 * the lookup, and AFPERR_EXIST for a soft one. A file the call makes takes
 * fresh metadata through createfile_meta(), whatever a metadata file left
 * under the name holds, and goes again when that fails; a metadata open that
 * fails leaves an existing file as it was. The call writes the Mac name and
 * the CNID into the metadata and records the file in the dircache, whose
 * entry for a file it emptied takes the file's new stat and metadata. FCE and
 * Spotlight learn about the new file, and sibling afpd processes get a
 * refresh hint for the parent, and for a file a hard create found there.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_EXIST, AFPERR_BUSY, AFPERR_VLOCK, AFPERR_ACCESS,
 *          AFPERR_DFULL, AFPERR_BADTYPE for a directory path, AFPERR_PARAM
 *          for a name that check_newname() refuses, or another AFPERR_* code
 */
int afp_createfile(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf _U_,
                   size_t *rbuflen)
{
    struct adouble	ad;
    struct vol		*vol;
    struct dir		*dir;
    struct ofork        *of = NULL;
    char		*path, *upath;
    int			creatf, did, rc, retvalue = AFP_OK;
    int			existing = 0;
    uint16_t		vid;
    struct path		*s_path;
    *rbuflen = 0;
    ibuf++;
    creatf = (unsigned char) * ibuf++;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (dir = dirlookup_strict(vol, did))) {
        LOG(log_error, logtype_afpd,
            "afp_createfile: dirlookup failed for did:%u, returning afp_errno=%d",
            ntohl(did), afp_errno);
        return afp_errno;
    }

    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        LOG(log_error, logtype_afpd,
            "afp_createfile: cname failed, returning error");
        return get_afp_errno(AFPERR_PARAM);
    }

    if (*s_path->m_name == '\0') {
        return AFPERR_BADTYPE;
    }

    upath = s_path->u_name;

    if (check_newname(vol, upath) != AFP_OK) {
        return AFPERR_PARAM;
    }

    ad_init(&ad, vol);

    /* if upath is deleted we already in trouble anyway */
    if ((of = of_findname(vol, s_path))) {
        if (creatf) {
            return AFPERR_BUSY;
        } else {
            return AFPERR_EXIST;
        }
    }

    /* a create makes the file, and a hard create that finds the name taken
     * opens the file there; the metadata opens after the data */
    rc = ad_open(&ad, upath, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE
                 | ADFLAGS_EXCL, 0666);

    if (rc < 0 && errno == EEXIST && creatf) {
        existing = 1;
        rc = ad_open(&ad, upath, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                     0666);
    }

    if (rc == 0 && existing && ad_data_fileno(&ad) != AD_SYMLINK) {
        /* the name may hold another file than the lookup found, one this
         * session holds among them; the lookup's stat stays for the count */
        struct path now = { .u_name = upath, .st_valid = 1, .st_fd = 1 };
        now.st_errno = fstat(ad_data_fileno(&ad), &now.st) ? errno : 0;
        /* a file whose stat fails may be one this session holds */
        retvalue = now.st_errno ? AFPERR_ACCESS
                   : of_findname(vol, &now) ? AFPERR_BUSY
                   : createfile_truncate(vol, &ad, upath);

        if (retvalue != AFP_OK) {
            ad_close(&ad, ADFLAGS_DF | ADFLAGS_HF);
            return retvalue;
        }
    } else if (rc == 0 && createfile_meta(vol, &ad, upath) != 0) {
        const int err = errno;

        /* the data file the create made goes */
        if (!existing) {
            netatalk_unlink(upath);
        }

        ad_close(&ad, ADFLAGS_DF);
        errno = err;
        rc = -1;
    }

    if (rc < 0) {
        switch (errno) {
        case EROFS:
            return AFPERR_VLOCK;

        case ENOENT : /* we were already in 'did folder' so chdir() didn't fail */
            return AFPERR_NOOBJ;

        case EEXIST : {
            /* DragonflyBSD remaps EACCES->EEXIST for a denied O_CREAT|O_EXCL
             * create. Only report AFPERR_EXIST when we can confirm the target
             * really exists; if lstat() fails for any reason (ENOENT means it
             * was a remapped denial, EACCES or other means we cannot confirm
             * existence) treat it as an access denial instead of masking it. */
            struct stat est;

            if (lstat(upath, &est) != 0) {
                return AFPERR_ACCESS;
            }

            return AFPERR_EXIST;
        }

        case EBUSY:
            return AFPERR_BUSY;

        case EACCES :
            return AFPERR_ACCESS;

        case EDQUOT:
        case ENOSPC :
            LOG(log_info, logtype_afpd, "afp_createfile: DISK FULL");
            return AFPERR_DFULL;

        default :
            return AFPERR_PARAM;
        }
    }

    if (ad_meta_fileno(&ad) == -1) {     /* Hard META / HF */
        /* version 2 opens no metadata for an emulated symlink */
        ad_close(&ad, ADFLAGS_DF);
        return AFPERR_ACCESS;
    }

    path = s_path->m_name;
    ad_setname(&ad, path);
    struct stat st;

    if (lstat(upath, &st) != 0) {
        LOG(log_error, logtype_afpd, "afp_createfile(\"%s\"): stat: %s",
            upath, strerror(errno));
        ad_close(&ad, ADFLAGS_DF | ADFLAGS_HF);
        return AFPERR_MISC;
    }

    cnid_t id;
    size_t upath_len = upath ? strnlen(upath, CNID_MAX_PATH_LEN) : 0;

    /* curdir is the path's last folder, which holds the file */
    if ((id = get_id(vol, &ad, &st, curdir->d_did, upath,
                     (int)upath_len)) == CNID_INVALID) {
        LOG(log_error, logtype_afpd, "afp_createfile(\"%s\"): CNID error", upath);
        goto createfile_iderr;
    }

    (void)ad_setid(&ad, st.st_dev, st.st_ino, id, curdir->d_did,
                   vol->v_stamp);
createfile_iderr:
    ad_flush(&ad);
    /* Eagerly create dircache entry with AD metadata pre-populated.
     * Eliminates per-file getxattr on first enumerate after creation. */
    {
        struct dir *cachedfile = dircache_search_by_name(vol, curdir,
                                                         upath, (int)upath_len);

        if (!cachedfile && id != CNID_INVALID) {
            bstring fullpath = fullpath_join(curdir->d_fullpath, upath);

            if (fullpath) {
                cachedfile = dir_new(path, upath, vol, curdir->d_did,
                                     id, fullpath, &st);

                if (cachedfile) {
                    if (dircache_add(vol, cachedfile) != 0) {
                        LOG(log_warning, logtype_afpd,
                            "afp_createfile: dircache_add failed for \"%s\"",
                            upath);
                        dir_free(cachedfile);
                        cachedfile = NULL;
                    }
                } else {
                    /* dir_new failed — did not take ownership of fullpath, free it */
                    bdestroy(fullpath);
                }
            }
        }

        /* an entry from before a hard create takes the emptied file's stat */
        if (cachedfile) {
            (void)dir_modify(vol, cachedfile, &(struct dir_modify_args) {
                .flags = DCMOD_STAT | DCMOD_AD,
                .st = &st,
                .adp = &ad,
            });
        }
    }
    ad_close(&ad, ADFLAGS_DF | ADFLAGS_HF);
#if defined(WITH_FCE) || defined(WITH_SPOTLIGHT)
    /* upath is a bare filename and curdir is its parent. */
    char event_path[MAXPATHLEN + 1];
    const char *created_path = dir_event_path(event_path, sizeof(event_path),
                                              curdir, upath);
#endif
#ifdef WITH_FCE
    fce_register(obj, FCE_FILE_CREATE, created_path, NULL);
#endif /* WITH_FCE */
#ifdef WITH_SPOTLIGHT
    sl_index_event(obj, vol, SL_INDEX_FILE_CREATE, created_path, NULL);
#endif /* WITH_SPOTLIGHT */
    /* Send hint to afpd siblings — parent dir ctime changed due to new file creation */
    ipc_send_cache_hint(obj, vol->v_vid, curdir->d_did, CACHE_HINT_REFRESH);

    /* and of a file a hard create found there, as their entries hold it */
    if (existing && id != CNID_INVALID) {
        ipc_send_cache_hint(obj, vol->v_vid, id, CACHE_HINT_REFRESH);
    }

    /* st_errno is the pre-create stat: an existing name adds nothing; a
     * dangling link adds its target's entry, wherever the target lies */
    bool root = false;

    if (s_path->st_errno != 0) {
        if (S_ISLNK(st.st_mode)) {
            struct stat dst;
            struct stat rst;

            if (lstat(".", &dst) == 0) {
                dir_stat_refresh(vol, curdir, &dst);
            }

            root = stat(vol->v_path, &rst) == 0
                   && link_target_in(upath, &rst);
        } else {
            curdir->d_offcnt++;
            root = curdir->d_did == DIRDID_ROOT;
        }
    }

    setvoltime_entry(obj, vol, root);
    return retvalue;
}

/*!
 * @brief FPSetFileParms: set the parameters of a file
 *
 * A directory path fails with AFPERR_BADTYPE and a missing file with
 * AFPERR_NOOBJ. A dircache entry whose inode no longer matches means that
 * something outside this afpd replaced the file. The call then drops the
 * entry and fails with AFPERR_NOOBJ. The parameters start at the next even
 * offset of the request, and success updates the volume modification time.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_VLOCK for a read-only volume, or another AFPERR_*
 *          code
 */
int afp_setfilparams(AFPObj *obj, char *ibuf, size_t ibuflen _U_,
                     char *rbuf _U_, size_t *rbuflen)
{
    struct vol	*vol;
    struct dir	*dir;
    struct path *s_path;
    int		did, rc;
    uint16_t	vid, bitmap;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    /* Use strict lookup for parent directory validation (like afp_delete) */
    if (NULL == (dir = dirlookup_strict(vol, did))) {
        return afp_errno;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_PARAM);
    }

    if (path_isadir(s_path)) {
        /* it's a directory */
        return AFPERR_BADTYPE;
    }

    if (s_path->st_errno != 0) {
        return AFPERR_NOOBJ;
    }

    /* Validate target FILE inode to detect external replacement (like afp_delete) */
    struct dir *cachedfile = NULL;

    if (s_path->u_name != NULL) {
        size_t uname_len = strnlen(s_path->u_name, CNID_MAX_PATH_LEN);
        cachedfile = dircache_search_by_name(vol, curdir, s_path->u_name, uname_len);

        if (cachedfile != NULL && cachedfile->dcache_ino != s_path->st.st_ino) {
            /* File was replaced externally - inode mismatch */
            LOG(log_warning, logtype_afpd,
                "afp_setfilparams: inode mismatch for \"%s\" (cached:%llu vs current:%llu), file replaced externally",
                s_path->u_name, (unsigned long long)cachedfile->dcache_ino,
                (unsigned long long)s_path->st.st_ino);
            /* Invalidate stale cache entry */
            dir_remove(vol, cachedfile, 1);  /* Invalid: inode mismatch, file replaced */
            /* Return error - the file the client knew about no longer exists */
            return AFPERR_NOOBJ;
        }
    }

    if ((intptr_t)ibuf & 1) {
        ibuf++;
    }

    if (AFP_OK == (rc = setfilparams(obj, vol, s_path, bitmap, ibuf))) {
        setvoltime(obj, vol);
    }

    return rc;
}

/*
 * cf AFP3.0.pdf page 252 for change_mdate and change_parent_mdate logic
 *
*/
extern struct path Cur_Path;

/*!
 * @brief Apply the file parameters that f_bitmap selects from buf
 *
 * Without UNIX privileges the user needs write access to the parent
 * directory. A first pass applies the owner and the UNIX privileges and
 * converts a file into a symlink before the metadata open; a mode without the
 * owner's write bit waits for the second pass, which with the metadata open
 * sets attributes, dates, Finder info, and ProDOS info. A symlink that a fork
 * of the session's emulates opens its metadata through an AppleDouble of the
 * call's own, as one no fork holds does, since the fork's opens none: version
 * 2 sets it in the link's metadata file, and on the ea layout, which keeps no
 * metadata for a symlink, the call sets what needs none. So does the link
 * that the conversion of a held file makes where the fork's or the call's
 * layout is ea, as the fork's metadata then is not the link's: on the ea
 * layout it is the replaced file's, which another name of it may still show.
 * Ownership and mode changes requested through UNIX privileges are best effort.
 *
 * On a volume that does not follow symlinks, Finder info of type slnk and
 * creator rhap turns a regular file into a symlink. The link target is the
 * path that the file contains, read through a held fork's own descriptor when
 * the session holds one, and symlink_target_safe guards it. A deny mode or a
 * byte-range lock on the file refuses the conversion with AFPERR_BUSY, as it
 * refuses FPDelete. Date and Finder info changes update the file modification
 * time, except in a refused conversion; a symlink takes the time itself, as
 * its lookups report its own times, not its target's, and its dircache entry
 * goes. Privilege changes and a changed invisible attribute also update the
 * parent. Sibling afpd processes get a refresh hint.
 *
 * @param[in]     obj       session object
 * @param[in]     vol       volume of the file
 * @param[in,out] path      file, restated after a symlink conversion
 * @param[in]     f_bitmap  AFP file bitmap, FILPBIT_* bits
 * @param[in]     buf       parameter block in bitmap order
 * @returns AFP_OK, AFPERR_ACCESS, AFPERR_BITMAP, AFPERR_BUSY, AFPERR_MISC, or
 *          another AFPERR_* code
 */
int setfilparams(const AFPObj *obj, struct vol *vol,
                 struct path *path, uint16_t f_bitmap, char *buf)
{
    struct adouble	ad, *adp;
    struct extmap	*em;
    int			bit, isad = 0, err = AFP_OK;
    char                *upath;
    char		*ade = NULL;
    uint8_t              achar, xyy[4];
    const uint8_t        *fdType = NULL;
    uint16_t		ashort = 0;
    uint16_t		bshort;
    uint16_t		oshort;
    uint32_t		aint;
    uint32_t		upriv = 0;
    uint16_t           upriv_bit = 0;
    int                 change_mdate = 0;
    int                 change_parent_mdate = 0;
    uint32_t                 newdate = 0;
    struct timeval      tv;
    uid_t		f_uid;
    gid_t		f_gid;
    uint16_t           bitmap = f_bitmap;
    uint32_t           cdate, bdate;
    uint8_t              finder_buf[32];
    int symlinked = S_ISLNK(path->st.st_mode);
    int fp;
    ssize_t len;
    char symbuf[MAXPATHLEN + 1];
    int                 timeoffset = 0;
    struct dir          *cached = NULL;
    cnid_t              link_id = CNID_INVALID;
    LOG(log_debug9, logtype_afpd, "begin setfilparams:");

    if (path == NULL) {
        return AFPERR_PARAM;
    }

    adp = of_ad(vol, path, &ad);
    upath = path->u_name;

    if (!vol_unix_priv(vol) && check_access(obj, vol, upath, OPENACC_WR) < 0) {
        return AFPERR_ACCESS;
    }

    /* with unix priv maybe we have to change adouble file priv first */
    bit = 0;

    /* If this is a ProDOS client, adjust date-time values to match UTC time */
    if (obj->afp_version < 30 && (bitmap & 1 << FILPBIT_PDINFO)) {
        timeoffset = 1;
    }

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case FILPBIT_ATTR :

            /* Preserve file dates during a GS/OS folder copy */
            if (obj->afp_version >= 30) {
                change_mdate = 1;
            }

            memcpy(&ashort, buf, sizeof(ashort));
            buf += sizeof(ashort);
            break;

        case FILPBIT_CDATE :
            change_mdate = 1;
            memcpy(&cdate, buf, sizeof(cdate));
            buf += sizeof(cdate);

            if (timeoffset == 1) {
                set_utc_offset(&cdate, TO_UTC);
            }

            break;

        case FILPBIT_MDATE :
            memcpy(&newdate, buf, sizeof(newdate));
            buf += sizeof(newdate);

            if (timeoffset == 1) {
                set_utc_offset(&newdate, TO_UTC);
            }

            break;

        case FILPBIT_BDATE :
            change_mdate = 1;
            memcpy(&bdate, buf, sizeof(bdate));
            buf += sizeof(bdate);

            if (timeoffset == 1 && bdate != AD_DATE_START) {
                set_utc_offset(&bdate, TO_UTC);
            }

            break;

        case FILPBIT_FINFO :
            change_mdate = 1;

            if (memcmp(buf, "slnkrhap", 8) == 0
                    && !(S_ISLNK(path->st.st_mode))
                    && !(vol->v_flags & AFPVOL_FOLLOWSYM)) {
                /* a symlink request: the target is read through a held fork's
                 * descriptor, as another descriptor's close drops its locks */
                if (ad_data_fileno(adp) >= 0) {
                    /* the descriptor reads only what the user may still read */
                    if (file_access(obj, vol, path, OPENACC_RD) < 0) {
                        err = AFPERR_MISC;
                        goto setfilparam_refused;
                    }

                    len = ad_read(adp, ADEID_DFORK, 0, symbuf, MAXPATHLEN);
                } else {
                    if ((fp = open(path->u_name, O_RDONLY)) == -1) {
                        err = AFPERR_MISC;
                        goto setfilparam_refused;
                    }

                    len = read(fp, symbuf, MAXPATHLEN);
                    close(fp);
                }

                if (!(len > 0)) {
                    err = AFPERR_MISC;
                    goto setfilparam_refused;
                }

                symbuf[len] = 0;

                if (!symlink_target_safe(vol, path->u_name, symbuf)) {
                    err = AFPERR_ACCESS;
                    goto setfilparam_refused;
                }

                if ((err = replace_refused(vol, path)) != AFP_OK) {
                    goto setfilparam_refused;
                }

                if ((err = symlink_keeps_cnid(vol, path, symbuf, &link_id))
                        != AFP_OK) {
                    goto setfilparam_refused;
                }

                symlinked = 1;
            }

            memcpy(finder_buf, buf, 32);
            buf += 32;
            break;

        case FILPBIT_UNIXPR :
            if (!vol_unix_priv(vol)) {
                /* this volume doesn't use unix priv */
                err = AFPERR_BITMAP;
                bitmap = 0;
                break;
            }

            change_mdate = 1;
            change_parent_mdate = 1;
            memcpy(&aint, buf, sizeof(aint));
            f_uid = ntohl(aint);
            buf += sizeof(aint);
            memcpy(&aint, buf, sizeof(aint));
            f_gid = ntohl(aint);
            buf += sizeof(aint);
            setfilowner(vol, f_uid, f_gid, path, false);
            memcpy(&upriv, buf, sizeof(upriv));
            buf += sizeof(upriv);
            upriv = ntohl(upriv);

            if (upriv & S_IWUSR) {
                setfilunixmode(vol, path, upriv, false);
            } else {
                /* do it later */
                upriv_bit = 1;
            }

            break;

        case FILPBIT_PDINFO :
            if (obj->afp_version < 30) { /* else it's UTF8 name */
                achar = *buf;
                buf += 2;

                /* Keep special case to support crlf translations */
                if ((unsigned int) achar == 0x04) {
                    fdType = (uint8_t *)"TEXT";
                    buf += 2;
                } else {
                    xyy[0] = (uint8_t) 'p';
                    xyy[1] = achar;
                    xyy[3] = *buf++;
                    xyy[2] = *buf++;
                    fdType = xyy;
                }

                break;
            }

        /* fallthrough */
        default :
            err = AFPERR_BITMAP;
            /* break while loop */
            bitmap = 0;
            break;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

    /* a held fork's emulated symlink opens no metadata, and a held file the
     * conversion replaced keeps the fork's metadata where either layout is
     * ea, so the call opens its own, as for a symlink no fork holds */
    if (adp != &ad
            && (ad_data_fileno(adp) == AD_SYMLINK
                || (symlinked && (adp->ad_vers == AD_VERSION_EA
                                  || vol->v_adouble == AD_VERSION_EA)))) {
        ad_init(&ad, vol);
        adp = &ad;
    }

    /* second try with adouble open; isad stays 0 until it works, as a
     * refusal before it must not close a held fork's metadata */
    isad = ad_open(adp, upath, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                   0666) == 0;

    if (!isad) {
        LOG(log_debug, logtype_afpd, "setfilparams: ad_open_metadata error: %s",
            strerror(errno));

        /*
         * For some things, we don't need an adouble header:
         * - change of modification date
         * - UNIX privs (Bug-ID #2863424)
         */
        if (!symlinked && f_bitmap & ~(1 << FILPBIT_MDATE | 1 << FILPBIT_UNIXPR)) {
            LOG(log_debug, logtype_afpd, "setfilparams: need adouble access");
            return AFPERR_ACCESS;
        }

        LOG(log_debug, logtype_afpd,
            "setfilparams: no adouble perms, but only FILPBIT_MDATE and/or FILPBIT_UNIXPR");
    } else if (ad_get_MD_flags(adp) & O_CREAT) {
        ad_setname(adp, path->m_name);
        cnid_t id;
        size_t upath_len = upath ? strnlen(upath, CNID_MAX_PATH_LEN) : 0;

        if ((id = get_id(vol, adp, &path->st, curdir->d_did, upath,
                         (int)upath_len)) == CNID_INVALID) {
            LOG(log_error, logtype_afpd, "setfilparams(\"%s\"): CNID error",
                upath);
            ad_close(adp, ADFLAGS_HF);
            return AFPERR_MISC;
        }

        (void)ad_setid(adp, path->st.st_dev, path->st.st_ino, id, curdir->d_did,
                       vol->v_stamp);
    }

    bit = 0;
    bitmap = f_bitmap;

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case FILPBIT_ATTR :
            if (isad == 0) {
                break;
            }

            ad_getattr(adp, &bshort);
            oshort = bshort;

            /*
             * AFP 1.1 clients need to also set or clear RenameInhibit
             * and DeleteInhibit bits alongside WriteInhibit.
             */
            if (obj->afp_version < 20 && (ntohs(ashort) & ATTRBIT_NOWRITE)) {
                ashort |= htons(ATTRBIT_NORENAME | ATTRBIT_NODELETE);
            }

            if (ntohs(ashort) & ATTRBIT_SETCLR) {
                ashort &= ~htons(vol->v_ignattr);
                bshort |= htons(ntohs(ashort) & ~ATTRBIT_SETCLR);
            } else {
                bshort &= ~ashort;
            }

            if ((bshort & htons(ATTRBIT_INVISIBLE)) != (oshort & htons(
                                                            ATTRBIT_INVISIBLE))) {
                change_parent_mdate = 1;
            }

            ad_setattr(adp, bshort);
            break;

        case FILPBIT_CDATE :
            if (isad == 0) {
                break;
            }

            ad_setdate(adp, AD_DATE_CREATE, cdate);
            break;

        case FILPBIT_MDATE :
            break;

        case FILPBIT_BDATE :
            if (isad == 0) {
                break;
            }

            ad_setdate(adp, AD_DATE_BACKUP, bdate);
            break;

        case FILPBIT_FINFO :
            if (isad == 0) {
                break;
            }

            ade = ad_entry(adp, ADEID_FINDERI);

            if (ade == NULL) {
                LOG(log_debug, logtype_afpd, "setfilparams(\"%s\"): invalid FinderInfo",
                    path->u_name);
                break;
            }

            if (default_type(ade)
                    && (
                        ((em = getextmap(path->m_name)) &&
                         !memcmp(finder_buf, em->em_type, sizeof(em->em_type)) &&
                         !memcmp(finder_buf + 4, em->em_creator, sizeof(em->em_creator)))
                        || ((em = getdefextmap()) &&
                            !memcmp(finder_buf, em->em_type, sizeof(em->em_type)) &&
                            !memcmp(finder_buf + 4, em->em_creator, sizeof(em->em_creator)))
                    )) {
                memcpy(finder_buf, ufinderi, 8);
            }

            memcpy(ade, finder_buf, 32);
            break;

        case FILPBIT_UNIXPR :
            if (upriv_bit) {
                setfilunixmode(vol, path, upriv, false);
            }

            break;

        case FILPBIT_PDINFO :
            if (isad == 0) {
                break;
            }

            if (obj->afp_version < 30) { /* else it's UTF8 name */
                if ((ade = ad_entry(adp, ADEID_FINDERI)) != NULL) {
                    memcpy(ade, fdType, 4);
                    memcpy(ade + 4, "pdos", 4);
                }

                break;
            }

        /* fallthrough */
        default :
            err = AFPERR_BITMAP;
            goto setfilparam_done;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

setfilparam_done:

    if (change_mdate && newdate == 0 && gettimeofday(&tv, NULL) == 0) {
        newdate = AD_DATE_FROM_UNIX(tv.tv_sec);
    }

    if (newdate) {
        if (isad) {
            ad_setdate(adp, AD_DATE_MODIFY, newdate);
        }

        if (upath) {
            /* a symlink's own times, which its lookups report, where the
             * volume does not follow symlinks */
            const struct timespec ts[2] = {
                { .tv_sec = AD_DATE_TO_UNIX(newdate) },
                { .tv_sec = AD_DATE_TO_UNIX(newdate) }
            };
            (void)utimensat(AT_FDCWD, upath, ts,
                            vol_syml_opt(vol) ? AT_SYMLINK_NOFOLLOW : 0);
        }

        if (upath && symlinked) {
            /* the link's entry holds the old date; a lookup refills it */
            const size_t n = strnlen(upath, CNID_MAX_PATH_LEN);
            struct dir *stale = dircache_search_by_name(vol, curdir, upath, n);

            if (stale) {
                dir_remove(vol, stale, 0);
            }
        }
    }

    /* a refused symlink conversion leaves the file's dates as they were */
setfilparam_refused:

    /* Acquire cache pointer BEFORE ad_flush to avoid ctime race.
     * Skip for symlinks — file-to-symlink conversion invalidates AD. */
    if (!symlinked && upath) {
        cached = dircache_search_by_name(vol, curdir, upath, strnlen(upath,
            CNID_MAX_PATH_LEN));
    }

    if (isad) {
        ad_flush(adp);

        /* Refresh AD cache after writing metadata */
        if (cached) {
            struct stat post_st;

            if (ostat(upath, &post_st, 0) == 0) {
                dir_modify(vol, cached, &(struct dir_modify_args) {
                    .flags = DCMOD_STAT | DCMOD_AD,
                    .st = &post_st,
                    .adp = adp,
                });
            }
        }

        ad_close(adp, ADFLAGS_HF);
    }

    if (change_parent_mdate && gettimeofday(&tv, NULL) == 0) {
        newdate = AD_DATE_FROM_UNIX(tv.tv_sec);
        bitmap = 1 << FILPBIT_MDATE;
        setdirparams(vol, &Cur_Path, bitmap, (char *)&newdate);
    }

    /* Send hint to afpd siblings — file metadata changed (FinderInfo, dates, attributes).
     * Fallback to cnid_get() when object isn't in our local dircache -
     * may still be cached by sibling processes even if we never enumerated it. */
    if (vol) {
        cnid_t hint_cnid = cached ? cached->d_did : link_id;

        if (hint_cnid == CNID_INVALID && upath && curdir) {
            size_t ulen = strnlen(upath, CNID_MAX_PATH_LEN);
            hint_cnid = cnid_get(vol->v_cdb, curdir->d_did, upath, ulen);
        }

        if (hint_cnid != CNID_INVALID) {
            ipc_send_cache_hint(obj, vol->v_vid, hint_cnid, CACHE_HINT_REFRESH);
        }
    }

    LOG(log_debug9, logtype_afpd, "end setfilparams:");
    return err;
}

/*!
 * @brief Rename a file together with its metadata and Mac name
 *
 * The caller cleans the cache. EXDEV makes the call duplicate the file with
 * copyfile and delete the source. A file with open forks refuses that path
 * with AFPERR_OLOCK. When the VFS modules fail to follow the rename, the data
 * fork rename goes back. The metadata then gets the new Mac name, and a
 * metadata file that fails to open needs nothing.
 *
 * @param[in]     vol      volume of the file
 * @param[in]     ddir     destination directory
 * @param[in]     sdir_fd  directory that src is relative to, or -1 when src is
 *                         a full path
 * @param[in]     src      current Unix path
 * @param[in]     dst      new Unix name in the working directory
 * @param[in]     newname  new Mac name
 * @param[in,out] adp      AppleDouble of the source from its open fork, or a
 *                         zeroed one
 * @returns AFP_OK, AFPERR_NOOBJ, AFPERR_ACCESS, AFPERR_VLOCK, AFPERR_OLOCK,
 *          AFPERR_PARAM, or the error of copyfile or deletefile
 */
int renamefile(struct vol *vol, struct dir *ddir, int sdir_fd, char *src,
               char *dst, char *newname, struct adouble *adp)
{
    int		rc;
    LOG(log_debug, logtype_afpd,
        "renamefile: src[%d, \"%s\"] -> dst[\"%s\"]", sdir_fd, src, dst);
    /* Cache cleanup is handled by the caller (moveandrename) via dir_modify() */

    if (unix_rename(sdir_fd, src, -1, dst) < 0) {
        switch (errno) {
        case ENOENT :
            return AFPERR_NOOBJ;

        case EPERM:
        case EACCES :
            return AFPERR_ACCESS;

        case EROFS:
            return AFPERR_VLOCK;

        case EXDEV :			/* Cross device move -- try copy */

            /* NOTE: with open file it's an error because after the copy we will
             * get two files, it's fixable for our process (eg reopen the new file, get the
             * locks, and so on. But it doesn't solve the case with a second process
             */
            if (ad_forks_open(adp)) {
                /* FIXME  warning in syslog so admin'd know there's a conflict ?*/
                return AFPERR_OLOCK; /* little lie */
            }

            tw_busy_tickle_on();

            /* on error copyfile delete dest */
            if (AFP_OK == (rc = copyfile(vol, vol, ddir, sdir_fd, src, dst,
                                         newname, NULL, 0))) {
                rc = deletefile(vol, sdir_fd, src, 0, NULL);
            }

            tw_busy_tickle_off();
            return rc;

        default :
            return AFPERR_PARAM;
        }
    }

    if (vol->vfs->vfs_renamefile(vol, sdir_fd, src, dst) < 0) {
        int err;
        err = errno;

        /* try to undo the data fork rename,
         * we know we are on the same device
         */
        if (err) {
            unix_rename(-1, dst, sdir_fd, src);

            /* return the first error */
            switch (err) {
            case ENOENT :
                return AFPERR_NOOBJ;

            case EPERM:
            case EACCES :
                return AFPERR_ACCESS;

            case EROFS:
                return AFPERR_VLOCK;

            default :
                return AFPERR_PARAM;
            }
        }
    }

    /* don't care if we can't open the newly renamed resource fork */
    if (ad_open(adp, dst, ADFLAGS_HF | ADFLAGS_RDWR) == 0) {
        ad_setname(adp, newname);
        ad_flush(adp);
        ad_close(adp, ADFLAGS_HF);
    }

    return AFP_OK;
}

/*!
 * @brief Convert a Mac charset name to decomposed UTF-8
 *
 * The Mac charset is the one that the volume configures.
 *
 * @param[in]  vol      volume supplying the Mac charset
 * @param[in]  src      name in the Mac charset
 * @param[in]  srclen   bytes in src
 * @param[out] dest     receives the UTF-8 name
 * @param[in]  destlen  capacity of dest
 * @returns the length of the UTF-8 name, or (size_t)-1 when the conversion
 *          failed
 */
size_t mtoUTF8(const struct vol *vol, const char *src, size_t srclen,
               char *dest, size_t destlen)
{
    size_t    outlen;

    if ((size_t) -1 == (outlen = convert_string(vol->v_maccharset, CH_UTF8_MAC, src,
                                                srclen, dest, destlen))) {
        return -1;
    }

    return outlen;
}

/*!
 * @brief Extract a new file name from an AFP path field
 *
 * Type 2 carries a Pascal string in the Mac charset, converted to UTF-8 from
 * AFP 3.0 on. Type 3 carries a hint and a UTF-8 name and needs AFP 3.0. A name
 * with an embedded NUL is a path, not a file name, and fails.
 *
 * @param[in]  vol      volume of the request
 * @param[out] newname  receives the name, with room for AFPOBJ_TMPSIZ bytes
 * @param[in]  ibuf     request cursor at the path type byte
 * @returns the name length, 0 for an empty name, or -1 on failure
 */
int copy_path_name(const struct vol *vol, char *newname, char *ibuf)
{
    char        type = *ibuf;
    size_t      plen = 0;
    uint16_t   len16;
    uint32_t   hint;

    if (type != 2 && !(vol->v_obj->afp_version >= 30 && type == 3)) {
        return -1;
    }

    ibuf++;

    switch (type) {
    case 2:
        if ((plen = (unsigned char) * ibuf++) != 0) {
            if (vol->v_obj->afp_version >= 30) {
                /* convert it to UTF8
                */
                if ((plen = mtoUTF8(vol, ibuf, plen, newname, AFPOBJ_TMPSIZ)) == (size_t) -1) {
                    return -1;
                }
            } else {
                strncpy(newname, ibuf, plen);
                newname[plen] = '\0';
            }

            if (strlen(newname) != plen) {
                /* there's \0 in newname, e.g. it's a pathname not
                 * only a filename.
                */
                return -1;
            }
        }

        break;

    case 3:
        memcpy(&hint, ibuf, sizeof(hint));
        ibuf += sizeof(hint);
        memcpy(&len16, ibuf, sizeof(len16));
        ibuf += sizeof(len16);
        plen = ntohs(len16);

        if (plen) {
            if (plen > AFPOBJ_TMPSIZ) {
                return -1;
            }

            strncpy(newname, ibuf, plen);
            newname[plen] = '\0';

            if (strlen(newname) != plen) {
                return -1;
            }
        }

        break;
    }

    return plen;
}

/*!
 * @brief FPCopyFile: duplicate a file, possibly onto another volume
 *
 * The request names the source by volume, DID, and path, then the destination
 * directory by volume, DID, and path, and the new name. A source open with a
 * deny-read mode, or one this session cannot open read-only with share modes,
 * fails with AFPERR_DENYCONF. A source fork that this session holds keeps its
 * descriptors, so its locks survive. The new name passes check_newname(), as
 * a renamed one does. The copyfile call creates the new file. FCE, Spotlight,
 * and sibling afpd processes then learn about it.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_DENYCONF, AFPERR_VLOCK for a read-only destination
 *          volume, AFPERR_EXIST for a name check_newname() refuses,
 *          AFPERR_PARAM, or another AFPERR_* code
 */
int afp_copyfile(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf _U_,
                 size_t *rbuflen)
{
    struct vol	*s_vol, *d_vol;
    struct dir	*dir;
    char	*newname;
    char	*p;
    char	*upath = NULL;
    struct path *s_path;
    uint32_t	sdid, ddid;
    int         err = AFP_OK;
    int         retvalue = AFP_OK;
    uint16_t	svid, dvid;
    struct adouble ad, *adp;
    int denyreadset;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&svid, ibuf, sizeof(svid));
    ibuf += sizeof(svid);

    if (NULL == (s_vol = getvolbyvid(svid))) {
        return AFPERR_PARAM;
    }

    memcpy(&sdid, ibuf, sizeof(sdid));
    ibuf += sizeof(sdid);

    if (NULL == (dir = dirlookup(s_vol, sdid))) {
        return afp_errno;
    }

    memcpy(&dvid, ibuf, sizeof(dvid));
    ibuf += sizeof(dvid);
    memcpy(&ddid, ibuf, sizeof(ddid));
    ibuf += sizeof(ddid);

    if (NULL == (d_vol = getvolbyvid(dvid))) {
        return AFPERR_PARAM;
    }

    if (NULL == (s_path = cname(s_vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_PARAM);
    }

    if (path_isadir(s_path)) {
        return AFPERR_BADTYPE;
    }

    /* A held source must reuse its fds: never ad_open/ad_close a second handle
     * onto the live of->of_ad.  A transient close can strand the holder's
     * process-owned POSIX locks and perturbs the shared refcount; of_get_locks
     * follows the same rule.  A not-held adp is a private throwaway. */
    const struct ofork *of = of_findname(s_vol, s_path);
    int held = (of != NULL);
    adp = of_ad(s_vol, s_path, &ad);

    if (!held) {
        if (ad_open(adp, s_path->u_name,
                    ADFLAGS_DF | ADFLAGS_HF | ADFLAGS_NOHF | ADFLAGS_RDONLY
                    | ADFLAGS_SETSHRMD) < 0) {
            return AFPERR_DENYCONF;
        }
    } else if (!(ad_data_fileno(adp) >= 0 || ad_data_fileno(adp) == AD_SYMLINK)) {
        /* held with no usable data fd: copy_fork reads it, and a transient open
         * would strand the holder's locks - refuse.  Test the fd directly (like
         * of_get_locks), not ad_data_open(): on EA the base fd is valid with
         * ad_data_refcount == 0. */
        return AFPERR_DENYCONF;
    }

#ifdef HAVE_FSHARE_T

    /* Only for a freshly-opened source: on a held fd this would plant an
     * uninitialized-f_id reservation (released only by the !held close below)
     * over the holder's own fork_setmode reservation. */
    if (!held) {
        fshare_t shmd;
        shmd.f_access = F_RDACC;
        shmd.f_deny = F_NODNY;

        if (fcntl(ad_data_fileno(adp), F_SHARE, &shmd) != 0) {
            retvalue = AFPERR_DENYCONF;
            goto copy_exit;
        }

        if (ad_rsrc_open(adp) && fcntl(ad_reso_fileno(adp), F_SHARE, &shmd) != 0) {
            retvalue = AFPERR_DENYCONF;
            goto copy_exit;
        }
    }

#endif
    denyreadset = (ad_testlock(adp, ADEID_DFORK, AD_FILELOCK_DENY_RD) != 0 ||
                   ad_testlock(adp, ADEID_RFORK, AD_FILELOCK_DENY_RD) != 0);

    if (denyreadset) {
        retvalue = AFPERR_DENYCONF;
        goto copy_exit;
    }

    newname = obj->newtmp;
    strlcpy(newname, s_path->m_name, AFPOBJ_TMPSIZ + 1);
    p = ctoupath(s_vol, curdir, newname);

    if (!p) {
        retvalue = AFPERR_PARAM;
        goto copy_exit;
    }

    if (d_vol->v_flags & AFPVOL_RO) {
        retvalue = AFPERR_VLOCK;
        goto copy_exit;
    }

    /* Strict validate dest parent to ensure copy to correct location */
    if (NULL == (dir = dirlookup_strict(d_vol, ddid))) {
        retvalue = afp_errno;
        goto copy_exit;
    }

    if ((s_path = cname(d_vol, dir, &ibuf)) == NULL) {
        retvalue = get_afp_errno(AFPERR_NOOBJ);
        goto copy_exit;
    }

    if (*s_path->m_name != '\0') {
        retvalue = path_error(s_path, AFPERR_NOOBJ);
        goto copy_exit;
    }

    /* one of the handful of places that knows about the path type */
    if (copy_path_name(d_vol, newname, ibuf) < 0) {
        retvalue = AFPERR_PARAM;
        goto copy_exit;
    }

    /* Defensive check: curdir may be corrupted by race conditions or cname() failures */
    if (curdir == NULL) {
        LOG(log_error, logtype_afpd,
            "afp_copyfile: curdir is NULL after cname(), likely due to concurrent deletion");
        retvalue = AFPERR_MISC;
        goto copy_exit;
    }

    /* newname is always only a filename so curdir *is* its
     * parent folder
     */
    if (NULL == (upath = mtoupath(d_vol, newname, curdir->d_did,
                                  utf8_encoding(d_vol->v_obj)))) {
        retvalue = AFPERR_PARAM;
        goto copy_exit;
    }

    if ((err = check_newname(d_vol, upath)) != AFP_OK) {
        retvalue = err;
        goto copy_exit;
    }

    tw_busy_tickle_on();
    err = copyfile(s_vol, d_vol, curdir, -1, p, upath, newname, adp, held);
    tw_busy_tickle_off();

    if (err < 0) {
        retvalue = err;
        goto copy_exit;
    }

    curdir->d_offcnt++;
    setvoltime_entry(obj, d_vol, curdir->d_did == DIRDID_ROOT);
copy_exit:

    if (upath && err == AFP_OK) {
#if defined(WITH_FCE) || defined(WITH_SPOTLIGHT)
        /* upath is a bare filename and curdir is its parent. */
        char event_path[MAXPATHLEN + 1];
        const char *dstpath = dir_event_path(event_path, sizeof(event_path),
                                             curdir, upath);
#endif
#ifdef WITH_FCE
        fce_register(obj, FCE_FILE_CREATE, dstpath, NULL);
#endif /* WITH_FCE */
#ifdef WITH_SPOTLIGHT
        sl_index_event(obj, d_vol, SL_INDEX_FILE_CREATE, dstpath, NULL);
#endif /* WITH_SPOTLIGHT */
        /* Send hint to afpd siblings — dest parent dir ctime changed due to copy */
        ipc_send_cache_hint(obj, d_vol->v_vid, curdir->d_did, CACHE_HINT_REFRESH);
    }

    if (!held) {
        ad_close(adp, ADFLAGS_DF | ADFLAGS_HF | ADFLAGS_SETSHRMD);
    }

    return retvalue;
}

/*!
 * @brief Duplicate a file with its metadata and resource fork at a new path
 *
 * The AppleDouble layer transfers the data fork. The destination volume's VFS
 * transfers the resource fork and the extended attributes. Flush the
 * destination metadata before applying the POSIX access ACL, which can
 * remove write access. On builds with POSIX ACL support, copy the ACL of a
 * non-symlink source using the already-open data forks to preserve source
 * locks. A metadata flush or ACL copy failure triggers an attempt to remove
 * the partial destination.
 *
 * @param[in]     s_vol    source volume
 * @param[in]     d_vol    destination volume
 * @param[in]     d_dir    destination directory
 * @param[in]     sfd      directory descriptor src is relative to, or -1
 * @param[in]     src      source path
 * @param[in]     dst      destination path
 * @param[in]     newname  Mac name of the new file for logging, or NULL
 * @param[in,out] adp      source AppleDouble handle, or NULL to open a private one
 * @param[in]     held     adp belongs to an open fork and must stay open
 * @returns AFP_OK, AFPERR_EXIST when dst exists, or another AFPERR_* code
 */
int copyfile(struct vol *s_vol,
             struct vol *d_vol,
             struct dir *d_dir,
             int sfd,
             char *src,
             char *dst,
             char *newname,
             struct adouble *adp,
             int held)
{
    struct adouble	ads, add;
    int			err = 0;
    int                 adflags;
    int                 stat_result;
    struct stat         st;
    LOG(log_debug, logtype_afpd, "copyfile(sfd:%d,s:'%s',d:'%s',n:'%s')",
        sfd, src, dst, newname);

    if (adp == NULL) {
        ad_init(&ads, s_vol);
        adp = &ads;
    }

    /* The rfork is copied entirely by vfs_copyfile() below (the rfork EA via
     * the EA loop, or the ._/.AppleDouble sidecar via copy_file), which does
     * its own ENOENT-tolerated source probe.  Opening the rfork on the ad
     * handles here would only duplicate that probe and pre-create an empty
     * dest rfork for the vfs copy to overwrite, so the ad handles carry just
     * the data fork and metadata. */
    adflags = ADFLAGS_DF | ADFLAGS_HF | ADFLAGS_NOHF;

    /* not held: private handle, so ad_open/close is safe.  A held source
     * reuses its fds instead — never ad_open/close onto of->of_ad. */
    if (!held && ad_openat(adp, sfd, src, adflags | ADFLAGS_RDONLY) < 0) {
        err = errno;
        goto done;
    }

    if (!ad_meta_open(adp)) {
        adflags &= ~ADFLAGS_HF;
    }

    /* saving stat exit code, thus saving us on one more stat later on */
    stat_result = fstat(ad_data_fileno(adp), &st);

    if (stat_result < 0) {
        /* unlikely but if fstat fails, the default file mode will be 0666. */
        st.st_mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
    }

    ad_init(&add, d_vol);

    if (ad_open(&add, dst, adflags | ADFLAGS_RDWR | ADFLAGS_CREATE | ADFLAGS_EXCL,
                st.st_mode | S_IRUSR | S_IWUSR) < 0) {
        err = errno;

        if (!held) {
            ad_close(adp, adflags);
        }

        if (EEXIST != err) {
            /* dst ownership is not certain here (the create failed for a
             * non-EEXIST reason, or dst appeared via a race), so the conflict
             * check governs the cleanup unlink: if it reports the object as
             * held or unreadable, do not remove it — log and leave it. */
            int dret = deletefile(d_vol, -1, dst, 0, NULL);

            if (dret != AFP_OK && dret != AFPERR_NOOBJ) {
                LOG(log_error, logtype_afpd,
                    "copyfile('%s'): could not remove partial destination: %d",
                    dst, dret);
            }

            goto done;
        }

        return AFPERR_EXIST;
    }

    size_t copybuf_len = 0;
    uint8_t *copybuf = NULL;

    if (s_vol->v_obj->proto == AFPPROTO_DSI) {
        copybuf = s_vol->v_obj->dsi->commands;
        copybuf_len = s_vol->v_obj->dsi->server_quantum;
    }

    if (copy_fork(ADEID_DFORK, &add, adp,
                  copybuf,
                  copybuf_len) != 0) {
        err = errno;
        LOG(log_error, logtype_afpd, "copyfile('%s'): copy_fork: %s", src,
            strerror(errno));
    } else if (d_vol->vfs->vfs_copyfile(d_vol, sfd, src, dst) != AFP_OK) {
        err = errno;
        LOG(log_error, logtype_afpd, "copyfile('%s'): vfs_copyfile: %s", src,
            strerror(errno));
    }

    if (err != 0) {
        goto error;
    }

    if (ad_meta_open(&add)) {
        if (ad_meta_open(adp) && ad_copy_header(&add, adp) != 0) {
            err = EIO;
            goto error;
        }

        ad_setname(&add, dst);
        cnid_t id;
        struct stat stdest;

        if (fstat(ad_meta_fileno(&add), &stdest) != 0) {
            err = errno;
            goto error;
        }

        if ((id = get_id(d_vol, &add, &stdest, d_dir->d_did, dst,
                         strlen(dst))) == CNID_INVALID) {
            err = EINVAL;
            goto error;
        }

        (void)ad_setid(&add, stdest.st_dev, stdest.st_ino, id, d_dir->d_did,
                       d_vol->v_stamp);

        if (ad_flush(&add) != 0) {
            err = errno;
            LOG(log_error, logtype_afpd,
                "copyfile('%s'): flushing metadata: %s", dst, strerror(err));
            goto error;
        }
    }

#ifdef HAVE_POSIX_ACLS

    /* The access ACL can remove the write permission needed to flush EAs. */
    if (ad_data_fileno(adp) != AD_SYMLINK
            && copy_posix_acl(ad_data_fileno(adp), ad_data_fileno(&add)) < 0) {
        err = errno;
        LOG(log_error, logtype_afpd, "copyfile('%s'): copying access ACL: %s",
            src, strerror(err));
    }

#endif
error:

    if (!held) {
        ad_close(adp, adflags);
    }

    if (ad_close(&add, adflags) < 0 && err == 0) {
        err = errno;
    }

    if (err) {
        /* dst is the server's own freshly-created file (the CREATE|EXCL open
         * above succeeded, so nothing pre-existed).  Log if the conflict check
         * refuses (e.g. a peer raced an open on it), so a stranded temp file is
         * diagnosable rather than silent. */
        int dret = deletefile(d_vol, -1, dst, 0, NULL);

        if (dret != AFP_OK && dret != AFPERR_NOOBJ) {
            LOG(log_error, logtype_afpd,
                "copyfile('%s'): could not remove failed-copy destination: %d",
                dst, dret);
        }
    } else if (stat_result == 0) {
        /* set dest modification date to src date */
        struct utimbuf	ut;
        ut.actime = ut.modtime = st.st_mtime;
        utime(dst, &ut);
        /* FIXME netatalk doesn't use resource fork file date
         * but maybe we should set its modtime too.
        */
    }

done:

    switch (err) {
    case 0:
        return AFP_OK;

    case EDQUOT:
    case EFBIG:
    case ENOSPC:
        LOG(log_info, logtype_afpd, "copyfile: DISK FULL");
        return AFPERR_DFULL;

    case ENOENT:
        return AFPERR_NOOBJ;

    case EACCES:
        return AFPERR_ACCESS;

    case EROFS:
        return AFPERR_VLOCK;

    case EIO:
        return AFPERR_MISC;
    }

    return AFPERR_PARAM;
}


/* -----------------------------------
   vol: not NULL delete cnid entry. then we are in curdir and file is a only filename
   checkAttrib:   1 check kFPDeleteInhibitBit (deletefile called by afp_delete)
   idp:           in: caller-resolved CNID (must come from an inode-validated
                  dircache entry) or CNID_INVALID to resolve here after the
                  unlink; out: the CNID that was deleted. NULL when the caller
                  has neither.

   NODELETE check -> one conflict GET -> policy -> unlink -> CNID cleanup
   (afp_delete only).

   The conflict read goes through of_get_locks(), which reuses a held fork's fd
   instead of opening+closing a transient one, so it never drops a lock this child
   holds on the target inode.  The unlink itself needs no fd.
*/

/*!
 * @brief Delete a file and its AppleDouble metadata
 *
 * Refuses while another process holds a deny mode or a byte-range lock on the
 * file. The data file goes first, so a refused unlink leaves the AppleDouble
 * file in place; a failed AppleDouble removal after it is only logged. With
 * checkAttrib set, deletefile honors the delete-inhibit attribute and deletes
 * the CNID of the file afterwards.
 *
 * @param[in]     vol          volume the file belongs to
 * @param[in]     dirfd        directory descriptor file is relative to, or -1
 * @param[in]     file         file name
 * @param[in]     checkAttrib  honor kFPDeleteInhibitBit and delete the CNID, as
 *                             afp_delete does
 * @param[in,out] idp          known CNID of the file or CNID_INVALID, receives
 *                             the CNID deleted, may be NULL
 * @returns AFP_OK, AFPERR_NOOBJ, AFPERR_BUSY, AFPERR_ACCESS, or another
 *          AFPERR_* code
 */
int deletefile(const struct vol *vol, int dirfd, char *file, int checkAttrib,
               cnid_t *idp)
{
    struct path  dpath = {0};
    int          df_locked = 0, rf_locked = 0;
    uint16_t     band_held = 0;
    int          err = AFP_OK;

    if (file == NULL) {
        LOG(log_error, logtype_afpd, "deletefile: file parameter is NULL");
        return AFPERR_PARAM;
    }

    LOG(log_debug, logtype_afpd, "deletefile('%s')", file);
    /* check_delete_inhibit() or of_get_locks() stats this once (of_findnameat),
     * resolving "do we hold a fork on this inode?" and reporting a missing
     * target as OF_LOCKS_NOENT. */
    dpath.u_name = file;

    /* --- NODELETE / kFPDeleteInhibitBit (afp_delete only) --- */
    if (checkAttrib) {
        err = check_delete_inhibit(vol, dirfd, &dpath);

        if (err != AFP_OK) {
            return err;
        }
    }

    /* --- one conflict GET: data + rfork content + full band ---
     * try_root = 1 always: the band is the server's own bookkeeping, so even the
     * checkAttrib==0 overwrite callers read it as root (the unlink still runs as
     * the user).  Fail closed on an indeterminate read. */
    switch (of_get_locks(vol, dirfd, &dpath,
                         1, 0, 0,        /* data content: whole data zone */
                         1, 0, 0,        /* rfork content: whole rfork zone */
                         ALL_BAND_BITS, 1,
                         &df_locked, &rf_locked, &band_held)) {
    case OF_LOCKS_NOENT:
        return AFPERR_NOOBJ;

    case OF_LOCKS_ERROR:
        /* indeterminate lock state -> refuse, never unlink.  AFPERR_ACCESS is the
         * client-visible code for the dominant EACCES cause; the log keeps the
         * rarer causes (a hard F_GETLK error, a held ofork with no data fd)
         * diagnosable. */
        LOG(log_error, logtype_afpd,
            "deletefile('%s'): conflict GET indeterminate (could not read lock "
            "state); refusing delete with AFPERR_ACCESS", file);
        return AFPERR_ACCESS;

    default:                       /* OF_LOCKS_OK */
        break;
    }

    /* Delete-blocking policy: an open is just an open — no OPEN_* marker
     * blocks, whatever its access mode or holder.  Only declared claims
     * refuse: deny modes (DELETE_BLOCKING_BAND_BITS) and content byte-range
     * locks.  Matches SMB/Samba share-mode semantics, where an existing
     * handle's READ/WRITE access never blocks a delete.
     *
     * Deleting under a peer's open is safe: the peer child's fds stay valid
     * on the unlinked inode (POSIX semantics — reads/writes complete, close
     * works), its oforks and refnums are untouched, and only the directory
     * entry is gone.  Nothing is invalidated in the holder's session. */
    if (df_locked || rf_locked || (band_held & DELETE_BLOCKING_BAND_BITS)) {
        /* F_GETLK never reports this process's own locks, so the holder is
         * another process: a peer session's child or a foreign locker. */
        LOG(log_note, logtype_afpd,
            "deletefile('%s'): refused (AFPERR_BUSY): cross-process claim:"
            "%s%s band 0x%03x (blocking 0x%03x)", file,
            df_locked ? " [data lock]" : "",
            rf_locked ? " [rsrc lock]" : "",
            band_held, band_held & DELETE_BLOCKING_BAND_BITS);
        return AFPERR_BUSY;
    }

    /* the data file first: a file the user may not unlink keeps its
     * AppleDouble file */
    if ((err = netatalk_unlinkat(dirfd, file)) != AFP_OK) {
        return err;
    }

    if (vol->vfs->vfs_deletefile(vol, dirfd, file) != AFP_OK) {
        LOG(log_warning, logtype_afpd,
            "deletefile('%s'): the file is gone, its AppleDouble data stays",
            file);
    }

    if (checkAttrib) {
        cnid_t      id = idp ? *idp : CNID_INVALID;

        if (id == CNID_INVALID) {
            AFP_CNID_START("cnid_get");
            id = cnid_get(vol->v_cdb, curdir->d_did, file, strlen(file));
            AFP_CNID_DONE();
        }

        if (id) {
            AFP_CNID_START("cnid_delete");
            cnid_delete(vol->v_cdb, id);
            AFP_CNID_DONE();
        }

        if (idp) {
            *idp = id;
        }
    }

    return err;
}

/*!
 * @brief FPCreateID: return a file's CNID as its file ID
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, receives the file ID
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK with the new file ID in rbuf, AFPERR_EXISTID with the
 *          existing ID in rbuf, or another AFPERR_* code
 */
int afp_createid(AFPObj *obj _U_, char *ibuf, size_t ibuflen _U_, char *rbuf,
                 size_t *rbuflen)
{
    struct stat         *st;
    struct vol		*vol;
    struct dir		*dir;
    char		*upath;
    int                 len;
    cnid_t		did, id;
    u_short		vid;
    struct path         *s_path;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_cdb == NULL || !(vol->v_cdb->cnid_db_flags & CNID_FLAG_PERSISTENT)) {
        return AFPERR_NOOP;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (dir = dirlookup(vol, did))) {
        return afp_errno;
    }

    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_NOOBJ);
    }

    if (path_isadir(s_path)) {
        return AFPERR_BADTYPE;
    }

    /* a folder that cname() could not enter comes back unstat'ed, and a
     * lookup of device and inode 0 would take its row */
    if (!s_path->st_valid) {
        of_stat(vol, s_path);
    }

    upath = s_path->u_name;

    switch (s_path->st_errno) {
    case 0:
        /* success */
        break;

    case EPERM:
    case EACCES:
        return AFPERR_ACCESS;

    case ENOENT:
        return AFPERR_NOOBJ;

    default:
        return AFPERR_PARAM;
    }

    st = &s_path->st;
    len = upath ? (int)strnlen(upath, CNID_MAX_PATH_LEN) : 0;
    AFP_CNID_START("cnid_lookup");
    id = cnid_lookup(vol->v_cdb, st, curdir->d_did, upath, len);
    AFP_CNID_DONE();

    if (id) {
        memcpy(rbuf, &id, sizeof(id));
        *rbuflen = sizeof(id);
        return AFPERR_EXISTID;
    }

    if ((id = get_id(vol, NULL, st, curdir->d_did, upath,
                     len)) != CNID_INVALID) {
        memcpy(rbuf, &id, sizeof(id));
        *rbuflen = sizeof(id);
        return AFP_OK;
    }

    return afp_errno;
}

/* ------------------------------- */
struct reenum {
    struct vol *vol;
    cnid_t     did;
};

/*!
 * @brief Register one directory entry with the CNID database
 *
 * Errors of cnid_add pass silently, except a table reset. A reset invalidates
 * every CNID of the session, so the call triggers cnid_volume_reset and stops
 * the walk.
 *
 * @param[in] de     directory entry
 * @param[in] mname  unused
 * @param[in] data   struct reenum with the volume and the directory DID
 * @returns 0, or -1 after a table reset
 */
static int reenumerate_loop(struct dirent *de, char *mname _U_, void *data)
{
    struct path   path;
    struct reenum *param = data;
    struct vol    *vol = param->vol;
    cnid_t        did  = param->did;
    cnid_t	  aint;

    if (ostat(de->d_name, &path.st, vol_syml_opt(vol)) < 0) {
        return 0;
    }

    /* update or add to cnid */
    AFP_CNID_START("cnid_add");
    /* Errors ignored, except a table reset: it invalidates every CNID this
     * session holds, so it is reported */
    aint = cnid_add(vol->v_cdb, &path.st, did, de->d_name, strlen(de->d_name), 0);
    AFP_CNID_DONE();

    if (aint == CNID_INVALID && CNID_ERRNO() == CNID_ERR_RESET) {
        cnid_volume_reset(vol);
        /* Continuing would mint reseeded CNIDs — values the client already
         * holds for other objects — into a reply sent before the deferred
         * exit. */
        return -1;
    }

    return 0;
}

/*!
 * @brief Register every entry of a directory with the CNID database after a
 * stale lookup
 *
 * The afp_resolveid handler runs it when a CNID resolves to a name that no
 * longer exists. A directory whose ctime still matches the last reenumeration
 * needs no second pass. That keeps a deleted file from triggering the walk
 * again and again.
 *
 * @param[in]     vol   volume of the directory
 * @param[in]     name  directory path, "." for the working directory
 * @param[in,out] dir   dircache entry of the directory
 * @returns the number of entries; AFPERR_MISC where the database could not
 *          answer for the folder at the path; else -1 without a CNID
 *          database or after a failure
 */
static int
reenumerate_id(struct vol *vol, char *name, struct dir *dir)
{
    int             ret;
    struct reenum   data;
    struct stat     st;

    if (vol->v_cdb == NULL) {
        return -1;
    }

    /* FIXME use of_statdir ? */
    if (ostat(name, &st, vol_syml_opt(vol))) {
        return -1;
    }

    /* the entry follows the stat; else the DID names no folder at the path
     * to register its files under, or the database could not answer for
     * the folder there */
    if ((ret = dir_stat_refresh(vol, dir, &st)) != AFP_OK) {
        return ret == AFPERR_MISC ? ret : -1;
    }

    if (dirreenumerate(dir, &st)) {
        /* we already did it once and the dir haven't been modified */
        return dir->d_offcnt;
    }

    data.vol = vol;
    data.did = dir->d_did;

    if ((ret = for_each_dirent(vol, name, reenumerate_loop, (void *)&data)) >= 0) {
        setdiroffcnt(dir, &st, ret);
        dir->d_flags |= DIRF_CNID;
    }

    return ret;
}

/*!
 * @brief FPResolveID: return the parameters of the file that a file ID names
 *
 * The volume needs a persistent CNID database, otherwise the call fails with
 * AFPERR_NOOP. ID 0 fails at once with AFPERR_NOID, because Mac OS sends such
 * requests in bulk after a catalog search. When the resolved name no longer
 * exists, reenumerate_id refreshes the directory once and the lookup runs
 * again. A directory fails with AFPERR_NOID from AFP 3.0 on and with
 * AFPERR_BADTYPE before. The reply carries the bitmap and the file
 * parameters.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_NOID, AFPERR_NOOP, AFPERR_ACCESS, AFPERR_MISC when
 *          the CNID backend, a stat along the folder's path or the chdir into
 *          the folder failed, or AFPERR_PARAM
 */
int afp_resolveid(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                  size_t *rbuflen)
{
    struct vol		*vol;
    struct dir		*dir;
    char		*upath;
    struct path         path;
    int                 err, retry = 0;
    size_t		buflen;
    cnid_t		id, cnid;
    uint16_t		vid, bitmap;
    static char buffer[12 + MAXPATHLEN + 1];
    int len = 12 + MAXPATHLEN + 1;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_cdb == NULL || !(vol->v_cdb->cnid_db_flags & CNID_FLAG_PERSISTENT)) {
        return AFPERR_NOOP;
    }

    memcpy(&id, ibuf, sizeof(id));
    ibuf += sizeof(id);
    cnid = id;

    if (!id) {
        /* some MacOS versions after a catsearch do a *lot* of afp_resolveid with 0 */
        return AFPERR_NOID;
    }

retry:
    AFP_CNID_START("cnid_resolve");
    upath = cnid_resolve(vol->v_cdb, &id, buffer, len);
    AFP_CNID_DONE();

    if (upath == NULL) {
        /* The AFPERR_NOID below is permanent; a backend that could not answer
         * has not said the id is unknown */
        if (CNID_ERRNO_IS_BACKEND_FAILURE()) {
            LOG(log_warning, logtype_afpd,
                "afp_resolveid(%u): CNID backend error, errno=0x%x", ntohl(cnid),
                CNID_ERRNO());
            return AFPERR_MISC;
        }

        /* was AFPERR_BADID, but help older Macs */
        return AFPERR_NOID;
    }

    if (NULL == (dir = dirlookup(vol, id))) {
        if (lookup_inconclusive(afp_errno)) {
            return afp_errno;
        }

        /* idem AFPERR_PARAM */
        return AFPERR_NOID;
    }

    if (movecwd(vol, dir) < 0) {
        switch (errno) {
        case EACCES:
        case EPERM:
            return AFPERR_ACCESS;

        /* an I/O error, or movecwd()'s self-heal whose lookup could not tell */
        case EIO:
            return AFPERR_MISC;

        case ENOENT:
        case ENOTDIR:
            return AFPERR_NOID;

        default:
            return AFPERR_PARAM;
        }
    }

    memset(&path, 0, sizeof(path));
    path.u_name = upath;

    if (of_stat(vol, &path) < 0) {
#ifdef ESTALE

        /* with nfs and our working directory is deleted */
        if (errno == ESTALE) {
            errno = ENOENT;
        }

#endif

        if (errno == ENOENT && !retry) {
            /* cnid db is out of sync, reenumerate the directory and update
             * ids; movecwd() may have replaced dir with the entry it moved
             * into */
            const int found = reenumerate_id(vol, ".", curdir);

            if (found < 0) {
                /* a reset table would resolve this CNID against refilled
                 * rows, and a DID that names no folder holds none of them */
                return found == AFPERR_MISC ? found : AFPERR_NOID;
            }

            id = cnid;
            retry = 1;
            goto retry;
        }

        switch (errno) {
        case EACCES:
        case EPERM:
            return AFPERR_ACCESS;

        case ENOENT:
            return AFPERR_NOID;

        default:
            return AFPERR_PARAM;
        }
    }

    /* directories are bad */
    if (S_ISDIR(path.st.st_mode)) {
        /* OS9 and OSX don't return the same error code  */
        return (obj->afp_version >= 30) ? AFPERR_NOID : AFPERR_BADTYPE;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);

    if (NULL == (path.m_name = utompath(vol, upath, cnid, utf8_encoding(obj)))) {
        return AFPERR_NOID;
    }

    path.id = cnid;

    if (AFP_OK != (err = getfilparams(obj, vol, bitmap, &path, curdir,
                                      rbuf + sizeof(bitmap), &buflen, 0))) {
        return err;
    }

    *rbuflen = buflen + sizeof(bitmap);
    memcpy(rbuf, ibuf, sizeof(bitmap));
    return AFP_OK;
}

/*!
 * @brief FPDeleteID: delete the CNID record that a file ID names
 *
 * The volume needs a persistent CNID database, and a read-only volume fails
 * with AFPERR_VLOCK. The call also deletes the record of a file ID whose
 * object no longer exists, and then replies AFPERR_NOOBJ. A directory fails
 * with AFPERR_BADTYPE.
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_NOOBJ when only the record remained, AFPERR_NOID,
 *          AFPERR_NOOP, AFPERR_VLOCK, AFPERR_BADTYPE, AFPERR_MISC when the CNID
 *          backend, a stat or a chdir failed, or AFPERR_PARAM
 */
int afp_deleteid(AFPObj *obj _U_, char *ibuf, size_t ibuflen _U_,
                 char *rbuf _U_, size_t *rbuflen)
{
    struct stat         st;
    struct vol		*vol;
    struct dir		*dir;
    char                *upath;
    int                 err;
    cnid_t		id;
    cnid_t		fileid;
    u_short		vid;
    static char buffer[12 + MAXPATHLEN + 1];
    int len = 12 + MAXPATHLEN + 1;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_cdb == NULL || !(vol->v_cdb->cnid_db_flags & CNID_FLAG_PERSISTENT)) {
        return AFPERR_NOOP;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&id, ibuf, sizeof(id));
    ibuf += sizeof(id);
    fileid = id;
    AFP_CNID_START("cnid_resolve");
    upath = cnid_resolve(vol->v_cdb, &id, buffer, len);
    AFP_CNID_DONE();

    if (upath == NULL) {
        /* A backend that could not answer has not said the id is unknown */
        if (CNID_ERRNO_IS_BACKEND_FAILURE()) {
            LOG(log_warning, logtype_afpd,
                "afp_deleteid(%u): CNID backend error, errno=0x%x", ntohl(fileid),
                CNID_ERRNO());
            return AFPERR_MISC;
        }

        return AFPERR_NOID;
    }

    if (NULL == (dir = dirlookup(vol, id))) {
        if (afp_errno == AFPERR_NOOBJ) {
            err = AFPERR_NOOBJ;
            goto delete;
        }

        if (lookup_inconclusive(afp_errno)) {
            return afp_errno;
        }

        return AFPERR_PARAM;
    }

    err = AFP_OK;

    if ((movecwd(vol, dir) < 0) || (ostat(upath, &st, vol_syml_opt(vol)) < 0)) {
        switch (errno) {
        case EACCES:
        case EPERM:
            return AFPERR_ACCESS;

        /* an I/O error, or movecwd()'s self-heal whose lookup could not tell */
        case EIO:
            return AFPERR_MISC;
#ifdef ESTALE

        case ESTALE:
#endif
        case ENOENT:
        case ENOTDIR:
            /* still try to delete the id */
            err = AFPERR_NOOBJ;
            break;

        default:
            return AFPERR_PARAM;
        }
    } else if (S_ISDIR(st.st_mode)) { /* directories are bad */
        return AFPERR_BADTYPE;
    }

delete:
    AFP_CNID_START("cnid_delete");

    if (cnid_delete(vol->v_cdb, fileid)) {
        AFP_CNID_DONE();

        /* The CNID_ERR_* values have no arm in the switch below */
        if (CNID_ERRNO_IS_BACKEND_FAILURE()) {
            LOG(log_warning, logtype_afpd,
                "afp_deleteid(%u): CNID backend error, errno=0x%x", ntohl(fileid),
                CNID_ERRNO());
            return AFPERR_MISC;
        }

        switch (errno) {
        case EROFS:
            return AFPERR_VLOCK;

        case EPERM:
        case EACCES:
            return AFPERR_ACCESS;

        default:
            return AFPERR_PARAM;
        }
    }

    AFP_CNID_DONE();
    return err;
}

/*!
 * @brief Open the metadata of an FPExchangeFiles operand by the file's own
 *        name, making it for a file without any
 *
 * A held fork's descriptor serves the open as it is, and the header swap
 * leaves out a header on a read-only one. Where the ea layout keeps resource
 * forks in ._ files, a macOS one converts first, at a resource fork open, so
 * the metadata that makes keeps the sidecar's FinderInfo, and one that does
 * not open for writing leaves the file without metadata, which would mask the
 * sidecar's FinderInfo. A header
 * the open makes, or one without the file's CNID, as a conversion makes it,
 * takes the file's Mac name and CNID, as one that FPCreateFile or
 * FPSetFileParms makes does. A malformed header stays as it is, and a header
 * the open made, or found empty on version 2, but could not flush or give a
 * CNID is closed again, so neither takes part in the swap.
 *
 * @param[in]     vol   volume of the file
 * @param[in]     path  the file in the working directory, with its stat
 * @param[in,out] adp   AppleDouble of the file, a held fork's or a private one
 * @returns 0, or -1 with the metadata not open
 */
static int exchange_meta_open(struct vol *vol, const struct path *path,
                              struct adouble *adp)
{
    const char *name = path->u_name;
    int stamp;
    cnid_t id;

    if (ad_open(adp, name, ADFLAGS_HF | ADFLAGS_RDWR) != 0) {
        if (errno != ENOENT) {
            return -1;
        }

#ifndef HAVE_EAFD

        if (vol->v_adouble == AD_VERSION_EA) {
            if (ad_open(adp, name, ADFLAGS_RF | ADFLAGS_RDWR | ADFLAGS_NORF)
                    != 0) {
                return -1;
            }

            ad_close(adp, ADFLAGS_RF);
        }

#endif

        if (ad_open(adp, name, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                    0666) != 0) {
            return -1;
        }
    }

    stamp = (ad_get_MD_flags(adp) & O_CREAT)
            || ad_getid(adp, path->st.st_dev, path->st.st_ino, 0,
                        vol->v_stamp) == CNID_INVALID;

    if (stamp) {
        ad_setname(adp, path->m_name);

        if ((id = get_id(vol, adp, &path->st, curdir->d_did, name,
                         (int)strnlen(name, CNID_MAX_PATH_LEN)))
                == CNID_INVALID) {
            ad_close(adp, ADFLAGS_HF);
            return -1;
        }

        (void)ad_setid(adp, path->st.st_dev, path->st.st_ino, id,
                       curdir->d_did, vol->v_stamp);
    }

    if ((stamp || (ad_get_MD_flags(adp) & O_TRUNC)) && ad_flush(adp) != 0) {
        ad_close(adp, ADFLAGS_HF);
        return -1;
    }

    return 0;
}

/*!
 * @brief AppleDouble of an FPExchangeFiles operand after the access tests
 *
 * A failed stat maps to AFPERR_NOID, AFPERR_ACCESS, or AFPERR_PARAM in
 * afp_errno. The user needs read and write access to the file, as the AFP
 * specification demands of both files. A file that this session holds open
 * lends the AppleDouble of its fork, so its locks survive, and the call takes
 * a metadata reference for it when the fork holds none. Otherwise the call
 * opens the metadata read-write. Both opens make the metadata of a file
 * without any, where they can, while the file still has its own name.
 *
 * @param[in]  obj        session object
 * @param[in]  vol        volume of the file
 * @param[in]  path       file with its stat
 * @param[out] of         receives the open fork of the file, or NULL
 * @param[in]  adp        AppleDouble to open when no fork holds the file
 * @param[out] held_meta  set when the call took a metadata reference on the
 *                        fork's AppleDouble, which the caller closes
 * @returns the AppleDouble to use, or NULL with afp_errno set
 */
static struct adouble *find_adouble(const AFPObj *obj, struct vol *vol,
                                    struct path *path, struct ofork **of,
                                    struct adouble *adp, bool *held_meta)
{
    *held_meta = false;

    if (path->st_errno) {
        switch (path->st_errno) {
        case ENOENT:
            afp_errno = AFPERR_NOID;
            break;

        case EPERM:
        case EACCES:
            afp_errno = AFPERR_ACCESS;
            break;

        default:
            afp_errno = AFPERR_PARAM;
            break;
        }

        return NULL;
    }

    /* we use file_access both for legacy Mac perm and
     * for unix privilege, rename will take care of folder perms
    */
    if (file_access(obj, vol, path, OPENACC_RD | OPENACC_WR) < 0) {
        afp_errno = AFPERR_ACCESS;
        return NULL;
    }

    if ((*of = of_findname(vol, path))) {
        /* reuse struct adouble so it won't break locks */
        adp = (*of)->of_ad;
        /* a fork opened before its file had metadata lacks the swap's
         * reference; a symlink has no metadata to take */
        *held_meta = !ad_meta_open(adp) && ad_data_fileno(adp) != AD_SYMLINK
                     && exchange_meta_open(vol, path, adp) == 0;
    } else {
        (void)exchange_meta_open(vol, path, adp);
    }

    return adp;
}

#define APPLETEMP ".AppleTempXXXXXX"

/*!
 * @brief FPExchangeFiles: swap the contents of two files while each name keeps
 * its file ID
 *
 * Both files must be distinct regular files on the same device that the user
 * may write. Three renames through a .AppleTemp file in the destination
 * directory swap the data and metadata. The metadata headers, the CNID
 * records, the AppleDouble IDs, and the permissions then swap back, so each
 * name keeps its FinderInfo, attributes, header dates, file ID and
 * permissions, including the native POSIX access ACL on Linux where supported.
 * The Finder comment stays with its file. A file without metadata gets a
 * header before the renames to take the other's. If either header is
 * unwritable, both headers stay with their files.
 * Ownership, modes, and access ACLs are applied before the header swap. A
 * failure before the final flushes triggers an attempt to undo the renames and
 * restore any rewritten CNID rows. After undoing the renames, the exchange
 * also tries to restore the saved ownership, modes, and access ACLs if it
 * reached those updates. A final flush failure returns AFPERR_MISC and leaves
 * the files exchanged, since metadata writes may already have succeeded.
 * A failed first rename removes the .AppleTemp file. A failed undo rename
 * ends the unwind, as each later one would rename a file onto the name that
 * the other still holds. The user must read both files too, as the AFP
 * specification demands.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_SAMEOBJ, AFPERR_BADTYPE, AFPERR_NOOBJ, AFPERR_ACCESS,
 *          AFPERR_VLOCK, AFPERR_MISC across devices or on a permission,
 *          ACL, or metadata failure, or another AFPERR_* code
 */
int afp_exchangefiles(AFPObj *obj, char *ibuf, size_t ibuflen _U_,
                      char *rbuf _U_, size_t *rbuflen)
{
    struct stat         srcst, destst, tempst;
    struct vol		*vol;
    struct dir		*dir, *sdir;
    char		*spath, temp[17], *p;
    char                *supath, *upath;
    struct path         *path;
    int                 err;
    int                 fd;
    struct adouble	ads;
    struct adouble	add;
    struct adouble	*adsp = NULL;
    struct adouble	*addp = NULL;
    struct ofork	*s_of = NULL;
    struct ofork	*d_of = NULL;
    int                 crossdev;
    unsigned int        slen;
    unsigned int        dlen;
    uint32_t		sid, did;
    uint16_t		vid;
    bool                renamed = false;
    bool                perms_attempted = false;
    bool                s_held_meta = false;
    bool                d_held_meta = false;
    off_t               srlen = 0;
    off_t               drlen = 0;
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    acl_t               src_acl = NULL;
    acl_t               dest_acl = NULL;
    bool                restore_acls = false;
#endif
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    /* source and destination dids */
    memcpy(&sid, ibuf, sizeof(sid));
    ibuf += sizeof(sid);
    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    /* source file - use strict validation for parent directory */
    if (NULL == (dir = dirlookup_strict(vol, sid))) {
        return afp_errno;
    }

    if (NULL == (path = cname(vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_NOOBJ);
    }

    if (path_isadir(path)) {
        /* it's a dir */
        return AFPERR_BADTYPE;
    }

    /* save some stuff */
    srcst = path->st;
    sdir = curdir;
    spath = obj->oldtmp;
    supath = obj->newtmp;
    strlcpy(spath, path->m_name, AFPOBJ_TMPSIZ + 1);
    /* this is for the cnid changing */
    strlcpy(supath, path->u_name, AFPOBJ_TMPSIZ + 1);
    p = absupath(vol, sdir, supath);

    if (!p) {
        /* pathname too long */
        return AFPERR_PARAM;
    }

    ad_init(&ads, vol);

    if (!(adsp = find_adouble(obj, vol, path, &s_of, &ads, &s_held_meta))) {
        return afp_errno;
    }

    /* Validate source file inode against cache to detect external replacement */
    struct dir *cached_src = NULL;

    if (supath != NULL) {
        size_t supath_len = strnlen(supath, CNID_MAX_PATH_LEN);
        cached_src = dircache_search_by_name(vol, sdir, supath, supath_len);
    }

    if (cached_src && cached_src->dcache_ino != srcst.st_ino) {
        LOG(log_warning, logtype_afpd,
            "afp_exchangefiles: source file inode mismatch (cached:%llu vs current:%llu), file replaced externally",
            (unsigned long long)cached_src->dcache_ino,
            (unsigned long long)srcst.st_ino);
        /* Invalidate stale cache entry */
        dir_remove(vol, cached_src, 1);  /* Invalid: inode mismatch, file replaced */
        err = AFPERR_NOOBJ;
        goto err_exchangefile;
    }

    /* ***** from here we may have resource fork open **** */
    /* look for the source cnid. if it doesn't exist, don't worry about
     * it. */
    slen = supath ? (unsigned int)strnlen(supath, CNID_MAX_PATH_LEN) : 0;
    AFP_CNID_START("cnid_lookup");
    sid = cnid_lookup(vol->v_cdb, &srcst, sdir->d_did, supath, slen);
    AFP_CNID_DONE();

    /* A backend that could not answer is not "no CNID recorded": the id swap
     * below is the point of the call */
    if (sid == CNID_INVALID && CNID_ERRNO_IS_BACKEND_FAILURE()) {
        LOG(log_warning, logtype_afpd,
            "afp_exchangefiles(\"%s\"): CNID backend error, errno=0x%x",
            supath ? supath : "(null)", CNID_ERRNO());
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    /* destination file - use strict validation for parent directory */
    if (NULL == (dir = dirlookup_strict(vol, did))) {
        err = afp_errno;
        goto err_exchangefile;
    }

    if (NULL == (path = cname(vol, dir, &ibuf))) {
        err = get_afp_errno(AFPERR_NOOBJ);
        goto err_exchangefile;
    }

    if (path_isadir(path)) {
        err = AFPERR_BADTYPE;
        goto err_exchangefile;
    }

    /* FPExchangeFiles is the only call that can return the SameObj
     * error */
    if ((curdir == sdir) && strcmp(spath, path->m_name) == 0) {
        err = AFPERR_SAMEOBJ;
        goto err_exchangefile;
    }

    ad_init(&add, vol);

    if (!(addp = find_adouble(obj, vol, path, &d_of, &add, &d_held_meta))) {
        err = afp_errno;
        goto err_exchangefile;
    }

    destst = path->st;
    /* Validate dest file inode against cache to detect external replacement */
    struct dir *cached_dest = NULL;

    if (path->u_name != NULL) {
        size_t dest_uname_len = strnlen(path->u_name, CNID_MAX_PATH_LEN);
        cached_dest = dircache_search_by_name(vol, curdir, path->u_name,
                                              dest_uname_len);
    }

    if (cached_dest && cached_dest->dcache_ino != destst.st_ino) {
        LOG(log_warning, logtype_afpd,
            "afp_exchangefiles: dest file inode mismatch (cached:%llu vs current:%llu), file replaced externally",
            (unsigned long long)cached_dest->dcache_ino,
            (unsigned long long)destst.st_ino);
        /* Invalidate stale cache entry */
        dir_remove(vol, cached_dest, 1);  /* Invalid: inode mismatch, file replaced */
        err = AFPERR_NOOBJ;
        goto err_exchangefile;
    }

    /* they are not on the same device and at least one is open
     * FIXME broken for for crossdev and adouble v2
     * return an error
    */
    crossdev = (srcst.st_dev != destst.st_dev);

    if (/* (d_of || s_of)  && */ crossdev) {
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    /* look for destination id. */
    upath = path->u_name;

    if (!upath) {
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    dlen = (unsigned int)strnlen(upath, CNID_MAX_PATH_LEN);
    AFP_CNID_START("cnid_lookup");
    did = cnid_lookup(vol->v_cdb, &destst, curdir->d_did, upath, dlen);
    AFP_CNID_DONE();

    /* As for the source above: a backend that could not answer is not
     * "no CNID recorded" */
    if (did == CNID_INVALID && CNID_ERRNO_IS_BACKEND_FAILURE()) {
        LOG(log_warning, logtype_afpd,
            "afp_exchangefiles(\"%s\"): CNID backend error, errno=0x%x",
            upath, CNID_ERRNO());
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    /* The inodes move, but each pathname must keep its access ACL. Take both
     * snapshots before any rename so an unreadable ACL cannot leave a partial
     * exchange. Filesystems without POSIX ACL support use the mode path below. */
    src_acl = acl_get_file(p, ACL_TYPE_ACCESS);

    if (src_acl == NULL && errno != ENOTSUP) {
        LOG(log_error, logtype_afpd, "afp_exchangefiles: reading source ACL: %s",
            strerror(errno));
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    if (src_acl != NULL) {
        dest_acl = acl_get_file(upath, ACL_TYPE_ACCESS);

        if (dest_acl == NULL) {
            LOG(log_error, logtype_afpd,
                "afp_exchangefiles: reading destination ACL: %s",
                strerror(errno));
            err = AFPERR_MISC;
            goto err_exchangefile;
        }

        restore_acls = true;
    }

#endif
    /* construct a temp name.
     * NOTE: the temp file will be in the dest file's directory. it
     * will also be inaccessible from AFP. */
    memcpy(temp, APPLETEMP, sizeof(APPLETEMP));

    if ((fd = mkstemp(temp)) == -1) {
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    /* its inode tells the empty file from a source the first rename's undo
     * may have left under its name */
    if (fstat(fd, &tempst) != 0) {
        close(fd);
        unlink(temp);
        err = AFPERR_MISC;
        goto err_exchangefile;
    }

    close(fd);
    /* the renames' metadata opens and the header swap take each side's
     * resource fork length from a name, which is not the one a hard link's
     * held fork reads its resource fork through */
    srlen = adsp->ad_rlen;
    drlen = addp->ad_rlen;
    /* from here the names on disk change, and the caches with them */
    renamed = true;

    /* now, quickly rename the file. we error if we can't. */
    if ((err = renamefile(vol, curdir, -1, p, temp, temp, adsp)) != AFP_OK) {
        struct stat st;

        if (lstat(temp, &st) == 0 && st.st_dev == tempst.st_dev
                && st.st_ino == tempst.st_ino) {
            unlink(temp);
        }

        goto err_exchangefile;
    }

    of_rename(vol, s_of, sdir, supath, curdir, temp, temp);

    /* rename destination to source */
    if ((err = renamefile(vol, curdir, -1, upath, p, spath, addp)) != AFP_OK) {
        goto err_src_to_tmp;
    }

    of_rename(vol, d_of, curdir, upath, sdir, spath, supath);

    /* rename temp to destination */
    if ((err = renamefile(vol, curdir, -1, temp, upath, path->m_name,
                          adsp)) != AFP_OK) {
        goto err_dest_to_src;
    }

    of_rename(vol, s_of, curdir, temp, curdir, path->m_name, upath);
    adsp->ad_rlen = srlen;
    addp->ad_rlen = drlen;

    /*
     * id's need switching. src -> dest and dest -> src.
     * we need to re-stat() if it was a cross device copy.
     */
    if (sid) {
        AFP_CNID_START("cnid_delete");
        cnid_delete(vol->v_cdb, sid);
        AFP_CNID_DONE();
    }

    if (did) {
        AFP_CNID_START("cnid_delete");
        cnid_delete(vol->v_cdb, did);
        AFP_CNID_DONE();
    }

    if ((did && ((crossdev && ostat(upath, &srcst, vol_syml_opt(vol)) < 0) ||
                 cnid_update(vol->v_cdb, did, &srcst, curdir->d_did, upath, dlen) < 0))
            ||
            (sid && ((crossdev && ostat(p, &destst, vol_syml_opt(vol)) < 0) ||
                     cnid_update(vol->v_cdb, sid, &destst, sdir->d_did, supath, slen) < 0))
       ) {
        /* The CNID_ERR_* values have no arm in the switch below, and both rows
         * are already deleted at this point */
        if (CNID_ERRNO_IS_BACKEND_FAILURE()) {
            LOG(log_warning, logtype_afpd,
                "afp_exchangefiles: CNID backend error updating ids, errno=0x%x",
                CNID_ERRNO());
            err = AFPERR_MISC;
            goto err_temp_to_dest;
        }

        switch (errno) {
        case EPERM:
        case EACCES:
            err = AFPERR_ACCESS;
            break;

        default:
            err = AFPERR_PARAM;
        }

        goto err_temp_to_dest;
    }

    /* Each name keeps its original owner, mode and native access ACL. */
    perms_attempted = true;
    become_root();
    err = AFP_OK;
    path->st = srcst;
    path->st_valid = 1;
    path->st_errno = 0;
    path->u_name = upath;

    if (srcst.st_uid != destst.st_uid || srcst.st_gid != destst.st_gid) {
        if (setfilowner(vol, destst.st_uid, destst.st_gid, path, true) < 0) {
            err = AFPERR_MISC;
        }
    }

    if (((srcst.st_mode ^ destst.st_mode) & 07777)
            || srcst.st_uid != destst.st_uid || srcst.st_gid != destst.st_gid) {
        if (setfilunixmode(vol, path, destst.st_mode, true) < 0) {
            err = AFPERR_MISC;
        }
    } else {
        if (vol->vfs->vfs_setfilmode_strict(vol, path->u_name, destst.st_mode,
                                            &path->st) < 0) {
            err = AFPERR_MISC;
        }
    }

    path->st = destst;
    path->st_valid = 1;
    path->st_errno = 0;
    path->u_name = p;

    if (srcst.st_uid != destst.st_uid || srcst.st_gid != destst.st_gid) {
        if (setfilowner(vol, srcst.st_uid, srcst.st_gid, path, true) < 0) {
            err = AFPERR_MISC;
        }
    }

    if (((srcst.st_mode ^ destst.st_mode) & 07777)
            || srcst.st_uid != destst.st_uid || srcst.st_gid != destst.st_gid) {
        if (setfilunixmode(vol, path, srcst.st_mode, true) < 0) {
            err = AFPERR_MISC;
        }
    } else {
        if (vol->vfs->vfs_setfilmode_strict(vol, path->u_name, srcst.st_mode,
                                            &path->st) < 0) {
            err = AFPERR_MISC;
        }
    }

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)

    if (restore_acls) {
        if (acl_set_file(upath, ACL_TYPE_ACCESS, dest_acl) != 0) {
            LOG(log_error, logtype_afpd,
                "afp_exchangefiles: restoring destination ACL: %s", strerror(errno));
            err = AFPERR_MISC;
        }

        if (acl_set_file(p, ACL_TYPE_ACCESS, src_acl) != 0) {
            LOG(log_error, logtype_afpd,
                "afp_exchangefiles: restoring source ACL: %s", strerror(errno));
            err = AFPERR_MISC;
        }
    }

#endif

    if (err != AFP_OK) {
        goto err_exchange_perms;
    }

    /* the headers swap back to the names when both can be written, and
     * otherwise stay with the files. Keep root for the EA writes after
     * restoring permissions. */
    if (ad_meta_open(adsp) && ad_meta_open(addp)
            && (ad_get_MD_flags(adsp) & O_ACCMODE) == O_RDWR
            && (ad_get_MD_flags(addp) & O_ACCMODE) == O_RDWR) {
        struct adouble adtmp;
        int swapped;
        ad_init(&adtmp, vol);
        swapped = ad_copy_header(&adtmp, adsp) == 0
                  && ad_copy_header(adsp, addp) == 0
                  && ad_copy_header(addp, &adtmp) == 0;
        adsp->ad_rlen = srlen;
        addp->ad_rlen = drlen;

        if (!swapped) {
            err = AFPERR_MISC;
            unbecome_root();
            goto err_temp_to_dest;
        }

        /* version 2's name entry names the file, whose header came from the
         * other name */
        ad_setname(adsp, path->m_name);
        ad_setname(addp, spath);

        if (ad_flush(adsp) != 0) {
            err = AFPERR_MISC;
        }

        if (ad_flush(addp) != 0) {
            err = AFPERR_MISC;
        }
    }

    /* FIXME: we should switch resource fork too */

    /* here we need to reopen if crossdev */
    if (sid && ad_setid(addp, destst.st_dev, destst.st_ino,  sid, sdir->d_did,
                        vol->v_stamp) && ad_flush(addp) != 0) {
        err = AFPERR_MISC;
    }

    if (did && ad_setid(adsp, srcst.st_dev, srcst.st_ino,  did, curdir->d_did,
                        vol->v_stamp) && ad_flush(adsp) != 0) {
        err = AFPERR_MISC;
    }

    unbecome_root();

    if (err != AFP_OK) {
        LOG(log_error, logtype_afpd,
            "afp_exchangefiles(\"%s\", \"%s\"): flushing metadata failed", p, upath);
    }

    setvoltime_entry(obj, vol, sdir->d_did == DIRDID_ROOT
                     || curdir->d_did == DIRDID_ROOT);
    goto err_exchangefile;
err_exchange_perms:
    LOG(log_error, logtype_afpd, "afp_exchangefiles: restoring file permissions");
    unbecome_root();
    goto err_temp_to_dest;
    /* all this stuff is so that we can unwind a failed operation
     * properly. */
err_temp_to_dest:

    /* the CNID rows go back with the names */
    if (did) {
        AFP_CNID_START("cnid_update");
        (void)cnid_update(vol->v_cdb, did, &destst, curdir->d_did, upath, dlen);
        AFP_CNID_DONE();
    }

    if (sid) {
        AFP_CNID_START("cnid_update");
        (void)cnid_update(vol->v_cdb, sid, &srcst, sdir->d_did, supath, slen);
        AFP_CNID_DONE();
    }

    /* rename dest to temp */
    if (renamefile(vol, curdir, -1, upath, temp, temp, adsp) != AFP_OK) {
        goto err_unwind;
    }

    of_rename(vol, s_of, curdir, upath, curdir, temp, temp);
err_dest_to_src:

    /* rename source back to dest */
    if (renamefile(vol, curdir, -1, p, upath, path->m_name, addp) != AFP_OK) {
        goto err_unwind;
    }

    of_rename(vol, d_of, sdir, supath, curdir, path->m_name, upath);
err_src_to_tmp:

    /* rename temp back to source */
    if (renamefile(vol, curdir, -1, temp, p, spath, adsp) == AFP_OK) {
        of_rename(vol, s_of, curdir, temp, sdir, spath, supath);

        if (perms_attempted) {
            become_root();
            path->st = srcst;
            path->st_valid = 1;
            path->st_errno = 0;
            path->u_name = p;

            if (setfilowner(vol, srcst.st_uid, srcst.st_gid, path, true) < 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring source ownership after undo: %s",
                    strerror(errno));
            }

            /* Restore the saved data mode without applying volume defaults. */
            if (ochmod(p, srcst.st_mode & 07777, &srcst,
                       vol_syml_opt(vol) | vol_chmod_opt(vol)) < 0
                    || vol->vfs->vfs_setfilmode_strict(vol, p, srcst.st_mode,
                                                       &path->st) < 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring source permissions after undo: %s",
                    strerror(errno));
            }

            path->st = destst;
            path->u_name = upath;

            if (setfilowner(vol, destst.st_uid, destst.st_gid, path, true) < 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring destination ownership after undo: %s",
                    strerror(errno));
            }

            if (ochmod(upath, destst.st_mode & 07777, &destst,
                       vol_syml_opt(vol) | vol_chmod_opt(vol)) < 0
                    || vol->vfs->vfs_setfilmode_strict(vol, upath, destst.st_mode,
                                                       &path->st) < 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring destination permissions after undo: %s",
                    strerror(errno));
            }

            unbecome_root();
        }

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)

        if (restore_acls) {
            become_root();

            if (acl_set_file(p, ACL_TYPE_ACCESS, src_acl) != 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring source ACL after undo: %s",
                    strerror(errno));
            }

            if (acl_set_file(upath, ACL_TYPE_ACCESS, dest_acl) != 0) {
                LOG(log_error, logtype_afpd,
                    "afp_exchangefiles: restoring destination ACL after undo: %s",
                    strerror(errno));
            }

            unbecome_root();
        }

#endif
        goto err_exchangefile;
    }

err_unwind:
    /* the later undos would rename a file onto the name another holds */
    LOG(log_error, logtype_afpd,
        "afp_exchangefiles(\"%s\", \"%s\"): an undo rename failed, the "
        "files stay under \"%s\", \"%s\" and \"%s\"", p, upath, p, upath,
        temp);
err_exchangefile:
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)

    if (src_acl != NULL) {
        acl_free(src_acl);
    }

    if (dest_acl != NULL) {
        acl_free(dest_acl);
    }

#endif

    if (!s_of && adsp && ad_meta_fileno(adsp) != -1) {   /* META */
        ad_close(adsp, ADFLAGS_HF);
    }

    if (!d_of && addp && ad_meta_fileno(addp) != -1) {  /* META */
        ad_close(addp, ADFLAGS_HF);
    }

    /* the references find_adouble() took on held forks' metadata */
    if (s_held_meta) {
        ad_close(adsp, ADFLAGS_HF);
    }

    if (d_held_meta) {
        ad_close(addp, ADFLAGS_HF);
    }

    /* a failure before the renames left the names as they were */
    if (!renamed) {
        return err;
    }

    adsp->ad_rlen = srlen;
    addp->ad_rlen = drlen;
    struct dir *cached;

    if ((cached = dircache_search_by_did(vol, sid)) != NULL) {
        (void)dir_remove(vol, cached, 0);  /* Cleanup after exchange operation */
    }

    if ((cached = dircache_search_by_did(vol, did)) != NULL) {
        (void)dir_remove(vol, cached, 0);  /* Cleanup after exchange operation */
    }

    /* Send hint to afpd siblings — both exchanged files need refresh */
    ipc_send_cache_hint(obj, vol->v_vid, sid, CACHE_HINT_REFRESH);
    ipc_send_cache_hint(obj, vol->v_vid, did, CACHE_HINT_REFRESH);
    return err;
}
