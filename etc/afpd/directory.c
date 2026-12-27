/*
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
 * @brief Directory resolution by CNID and path, the AFP directory commands,
 * FPMapID, and FPMapName
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include <bstrlib.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/afp_util.h>
#include <atalk/cnid.h>
#include <atalk/errchk.h>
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
#include <atalk/uuid.h>
#include <atalk/vfs.h>

#include "desktop.h"
#include "dircache.h"
#include "pfd_cache.h"
#include "ad_cache.h"
#include "directory.h"
#include "idle_worker.h"
#include "file.h"
#include "filedir.h"
#include "fork.h"
#include "hash.h"
#include "mangle.h"
#include "tickle_worker.h"
#include "unix.h"
#include "virtual_icon.h"
#include "volume.h"

/*
 * FIXMEs, loose ends after the dircache rewrite:
 * o merge dircache_search_by_name and dir_add ??
 * o case-insensitivity is gone from cname
 */


/*******************************************************************************************
 * Globals
 ******************************************************************************************/

int         afp_errno;
/* As long as directory.c hasn't got its own init call, this get initialized in dircache_init */
struct dir rootParent = {
    /* d_did set at runtime in dircache_init() — DIRDID_ROOT_PARENT uses htonl() which
     * is not a compile-time constant on all platforms */
    .dcache_mode = S_IFDIR | 0755,
    /* rootParent.d_rights_cache init to 0xffffffff ('access rights not set/unknown') */
    .d_rights_cache = 0xffffffff,
    /* dcache_rlen init to AD_RLEN_UNKNOWN ('not yet loaded') */
    .dcache_rlen = AD_RLEN_UNKNOWN,
    /* All other fields zero-initialized by C11 designated init rules */
};
struct dir  *curdir = &rootParent;
struct path Cur_Path = {
    .m_name = "",  /* mac name */
    .u_name = ".", /* unix name */
};

/*
 * dir_remove queues struct dirs to be freed here. We can't just delete them immediately
 * e.g. in dircache_search_by_id, because a caller somewhere up the stack might be
 * referencing it.
 * So instead:
 * - we mark it as invalid by setting d_did to CNID_INVALID (ie 0)
 * - queue it in "invalid_dircache_entries" queue
 * - which is finally freed at the end of every AFP func in afp_dsi.c,
 *   or by the idle worker thread during poll() idle periods.
 *
 * THREAD SAFETY CONTRACT:
 * This queue is accessed by both the main thread and the idle worker thread,
 * but NEVER concurrently. Temporal separation is enforced by:
 *   - Main thread: accesses during AFP command processing (worker dormant)
 *   - Worker thread: accesses only within its iw_is_working==1 window,
 *     entered only under an iw_can_work grant (main blocked in poll())
 *   - iw_revoke()'s wait-for-release guarantees the transition
 *
 * The queue implementation (queue.c) is NOT thread-safe. Do NOT add
 * concurrent access without adding synchronization.
 */
q_t *invalid_dircache_entries;


/*******************************************************************************************
 * Locals
 ******************************************************************************************/


/*!
 * @brief Create a directory and map the mkdir error to an AFP result code
 *
 * With AFPVOL_UNIX_PRIV the mode is 0777 minus the volume umask. Otherwise
 * ad_mkdir derives the mode from the parent directory and sets the owner.
 *
 * @param[in] vol   volume of the directory
 * @param[in] name  directory to create, relative to the working directory
 * @returns AFP_OK, AFPERR_MISC, AFPERR_NOOBJ, AFPERR_VLOCK, AFPERR_ACCESS,
 *          AFPERR_EXIST, AFPERR_DFULL, or AFPERR_PARAM
 */
static int netatalk_mkdir(const struct vol *vol, const char *name)
{
    int ret;
    struct stat st;

    if (vol->v_flags & AFPVOL_UNIX_PRIV) {
        if (lstat(".", &st) < 0) {
            return AFPERR_MISC;
        }

        int mode = (DIRBITS & (~S_ISGID & st.st_mode)) | (0777 & ~vol_umask(vol));
        LOG(log_maxdebug, logtype_afpd,
            "netatalk_mkdir(\"%s\") {parent mode: %04o, vol umask: %04o}",
            name, st.st_mode, vol_umask(vol));
        ret = mkdir(name, mode);
    } else {
        ret = ad_mkdir(name, DIRBITS | 0777);
    }

    if (ret < 0) {
        switch (errno) {
        case ENOENT :
            return AFPERR_NOOBJ;

        case EROFS :
            return AFPERR_VLOCK;

        case EPERM:
        case EACCES :
            return AFPERR_ACCESS;

        case EEXIST :
            return AFPERR_EXIST;

        case ENOSPC :
        case EDQUOT :
            return AFPERR_DFULL;

        default :
            return AFPERR_PARAM;
        }
    }

    return AFP_OK;
}

/*!
 * @brief Delete directory dir and everything below it
 *
 * The cross-device rename path uses it after copydir, and to undo a failed
 * copydir. The walk deletes files with netatalk_unlinkat, recurses into
 * subdirectories, and stops at the first error. It skips entries whose stat
 * fails, and a directory that fails to open counts as already gone.
 *
 * @param[in] vol    volume of the directory
 * @param[in] dirfd  directory that dir is relative to, or -1 for the working
 *                   directory
 * @param[in] dir    directory to delete
 * @returns AFP_OK, AFPERR_PARAM for a path beyond MAXPATHLEN, or the AFP error
 *          of the first failed delete
 */
static int deletedir(const struct vol *vol, int dirfd, char *dir)
{
    char path[MAXPATHLEN + 1];
    DIR *dp;
    struct dirent   *de;
    struct stat st;
    size_t len;
    int err = AFP_OK;
    size_t remain;

    if ((len = strlen(dir)) + 2 > sizeof(path)) {
        return AFPERR_PARAM;
    }

    /* already gone */
    if ((dp = opendirat(dirfd, dir)) == NULL) {
        return AFP_OK;
    }

    snprintf(path, MAXPATHLEN, "%s/", dir);
    len++;
    remain = sizeof(path) - len - 1;

    while ((de = readdir(dp)) && err == AFP_OK) {
        /* skip this and previous directory */
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }

        if (strlen(de->d_name) > remain) {
            err = AFPERR_PARAM;
            break;
        }

        strcpy(path + len, de->d_name);

        if (ostatat(dirfd, path, &st, vol_syml_opt(vol))) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            err = deletedir(vol, dirfd, path);
        } else {
            err = netatalk_unlinkat(dirfd, path);
        }
    }

    closedir(dp);

    /* okay. the directory is empty. delete it. note: we already got rid
       of .AppleDouble.  */
    if (err == AFP_OK) {
        err = netatalk_rmdir(dirfd, dir);
    }

    return err;
}

/*!
 * @brief Duplicate the directory tree src as dst for a cross-device rename
 *
 * The netatalk_mkdir call creates dst. Subdirectories recurse, files go
 * through copyfile, and each new file and directory keeps the modification
 * time of its source. The walk skips entries whose stat fails and stops at the
 * first error.
 *
 * @param[in] vol    volume of both trees
 * @param[in] ddir   destination parent directory, passed to copyfile
 * @param[in] dirfd  directory that src is relative to, or -1 for the working
 *                   directory
 * @param[in] src    source directory
 * @param[in] dst    destination directory, relative to the working directory
 * @returns AFP_OK, AFPERR_PARAM for a missing source or a path beyond
 *          MAXPATHLEN, or the AFP error of the first failure
 */
static int copydir(struct vol *vol, struct dir *ddir, int dirfd, char *src,
                   char *dst)
{
    char spath[MAXPATHLEN + 1], dpath[MAXPATHLEN + 1];
    DIR *dp;
    struct dirent   *de;
    struct stat st;
    struct utimbuf      ut;
    size_t slen, dlen;
    size_t srem, drem;
    int err;

    /* doesn't exist or the path is too long. */
    if (((slen = strlen(src)) > sizeof(spath) - 2) ||
            ((dlen = strlen(dst)) > sizeof(dpath) - 2) ||
            ((dp = opendirat(dirfd, src)) == NULL)) {
        return AFPERR_PARAM;
    }

    /* try to create the destination directory */
    if (AFP_OK != (err = netatalk_mkdir(vol, dst))) {
        closedir(dp);
        return err;
    }

    /* set things up to copy */
    snprintf(spath, MAXPATHLEN, "%s/", src);
    slen++;
    srem = sizeof(spath) - slen - 1;
    snprintf(dpath, MAXPATHLEN, "%s/", dst);
    dlen++;
    drem = sizeof(dpath) - dlen - 1;
    err = AFP_OK;

    while ((de = readdir(dp))) {
        /* skip this and previous directory */
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }

        if (strlen(de->d_name) > srem) {
            err = AFPERR_PARAM;
            break;
        }

        strcpy(spath + slen, de->d_name);

        if (ostatat(dirfd, spath, &st, vol_syml_opt(vol)) == 0) {
            if (strlen(de->d_name) > drem) {
                err = AFPERR_PARAM;
                break;
            }

            strcpy(dpath + dlen, de->d_name);

            if (S_ISDIR(st.st_mode)) {
                if (AFP_OK != (err = copydir(vol, ddir, dirfd, spath, dpath))) {
                    goto copydir_done;
                }
            } else if (AFP_OK != (err = copyfile(vol, vol, ddir, dirfd, spath, dpath, NULL,
                                                 NULL, 0))) {
                goto copydir_done;
            } else {
                /* keep the same time stamp. */
                ut.actime = ut.modtime = st.st_mtime;
                utime(dpath, &ut);
            }
        }
    }

    /* keep the same time stamp. */
    if (ostatat(dirfd, src, &st, vol_syml_opt(vol)) == 0) {
        ut.actime = ut.modtime = st.st_mtime;
        utime(dst, &ut);
    }

copydir_done:
    closedir(dp);
    return err;
}

/*!
 * @brief Whether the cached offspring count of dir is still valid
 *
 * @param[in] dir  directory with a cached offspring count
 * @param[in] st   fresh stat of the directory
 * @returns 1 when the ctime matches the cached one, 0 otherwise
 */
static int diroffcnt(struct dir *dir, struct stat *st)
{
    return st->st_ctime == dir->d_ctime;
}

/*!
 * @brief Whether name is a dot file that the volume flags as invisible to the
 * Finder
 *
 * @param[in] vol   volume
 * @param[in] name  directory entry name
 * @returns 1 for a dot name other than . and .. on a volume with
 *          AFPVOL_INV_DOTS, 0 otherwise
 */
static int invisible_dots(const struct vol *vol, const char *name)
{
    return vol_inv_dots(vol) && *name  == '.' && strcmp(name, ".")
           && strcmp(name, "..");
}

/*!
 * @brief Map an errno from a directory parameter change to an AFP result code
 *
 * EPERM and EACCES map to AFPERR_ACCESS, and EROFS maps to AFPERR_VLOCK. Any
 * other error logs the failing step and maps to AFPERR_PARAM.
 *
 * @param[in] path   directory whose parameters changed
 * @param[in] where  name of the failing step, for the log line
 * @param[in] err    errno value
 * @returns AFPERR_ACCESS, AFPERR_VLOCK, or AFPERR_PARAM
 */
static int set_dir_errors(struct path *path, const char *where, int err)
{
    switch (err) {
    case EPERM :
    case EACCES :
        return AFPERR_ACCESS;

    case EROFS :
        return AFPERR_VLOCK;
    }

    LOG(log_error, logtype_afpd, "setdirparam(%s): %s: %s",
        fullpathname(path->u_name), where, strerror(err));
    return AFPERR_PARAM;
}

/*!
 * @brief Convert the client name in ret->m_name to the server name in
 * ret->u_name
 *
 * Only cname calls it. From AFP 3.0 on, a type 2 path name converts to UTF-8
 * first. Below DID 1 a match with the legacy volume name becomes the UTF-8
 * volume name. A name that demangle_osx recognizes as mangled resolves to the
 * real name, and m_name receives the client view of it. Any other name goes
 * through mtoupath.
 *
 * @param[in]     vol     volume of the name
 * @param[in]     dir     directory that holds the name
 * @param[in,out] ret     path whose m_name to convert and whose u_name to set
 * @param[in]     toUTF8  nonzero for a type 2 path on AFP 3.0 or later
 * @returns 0, or -1 with afp_errno set
 */
static int cname_mtouname(const struct vol *vol, struct dir *dir,
                          struct path *ret, int toUTF8)
{
    static char temp[MAXPATHLEN + 1];
    char *t;
    cnid_t fileid = 0;
    cnid_t did = dir->d_did;

    if (vol->v_obj->afp_version >= 30) {
        char *utf8name = ret->m_name;
        const char *macname = NULL;

        if (toUTF8) {
            if (dir->d_did == DIRDID_ROOT_PARENT) {
                /*
                 * With uft8 volume name is utf8-mac, but requested path may be a mangled longname. See #2611981.
                 * So we compare it with the longname from the current volume and if they match
                 * we overwrite the requested path with the utf8 volume name so that the following
                 * strcmp can match.
                 */
                if (vol_macname(vol, temp) != (size_t) -1
                        && strcasecmp(ret->m_name, temp) == 0) {
                    ucs2_to_charset(CH_UTF8_MAC, vol->v_u8mname, ret->m_name, AFPVOL_U8MNAMELEN);
                }
            } else {
                /* toUTF8 */
                if (mtoUTF8(vol, ret->m_name, strlen(ret->m_name), temp,
                            MAXPATHLEN) == (size_t) -1) {
                    afp_errno = AFPERR_PARAM;
                    return -1;
                }

                utf8name = temp;
                macname = ret->m_name;
            }
        }

        /* check for OS X mangled filename :( */
        t = demangle_osx(vol, utf8name, dir->d_did, macname, &fileid);

        if (macname != NULL) {
            strlcpy(ret->m_name, utf8name, MAXPATHLEN + 1);
        }

        /* demangle_osx() includes demangle()'s exact check */
        did = CNID_INVALID;
        LOG(log_maxdebug, logtype_afpd,
            "cname_mtouname('%s',did:%u) {demangled:'%s', fileid:%u}",
            ret->m_name, ntohl(dir->d_did), t, ntohl(fileid));

        if (t != utf8name) {
            ret->u_name = t;

            /* a client may send a variant demangle_checks() accepts */
            if ((t = utompath(vol, ret->u_name, fileid, utf8_encoding(vol->v_obj)))) {
                /* at last got our view of mac name */
                strlcpy(ret->m_name, t, MAXPATHLEN + 1);
            }
        }
    } /* afp_version >= 30 */

    /* If we haven't got it by now, get it */
    if (ret->u_name == NULL) {
        if ((ret->u_name = mtoupath(vol, ret->m_name, did,
                                    utf8_encoding(vol->v_obj))) == NULL) {
            afp_errno = AFPERR_PARAM;
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief The AFP error for a failed stat's errno
 *
 * @param[in] err  the stat's errno
 * @returns AFPERR_NOOBJ where no object is at the path, AFPERR_ACCESS where
 *          its user may not take the stat, else AFPERR_MISC
 */
int stat_answer(int err)
{
    switch (err) {
    case ENOENT:
    case ENOTDIR:
        return AFPERR_NOOBJ;

    case EACCES:
    case EPERM:
        return AFPERR_ACCESS;

    default:
        return AFPERR_MISC;
    }
}

/*!
 * @brief Build a path result from an entry that cname could not enter
 *
 * The call changes into the parent of dir and fills ret with the names of dir.
 * A folder that denies entry, AFPERR_ACCESS, becomes ret->d_dir; with
 * AFPERR_NOOBJ ret gets no folder and dir leaves the cache. A file entry gives
 * ret the file's stat and d_cached the entry: a file that left its name
 * answers AFPERR_NOOBJ and leaves the cache, another failed stat answers
 * AFPERR_ACCESS or AFPERR_MISC and keeps the entry, and a FIFO, a socket or a
 * device node answers AFPERR_NODIR, as cname refuses it by name. An entry
 * movecwd()'s self-heal removed, the volume root and its parent get no
 * result.
 *
 * @param[in]     vol  volume of dir
 * @param[in,out] dir  directory or file entry that cname could not enter
 * @param[out]    ret  path result to fill, which cname cleared
 * @returns ret, or NULL with afp_errno set
 */
static struct path *path_from_dir(struct vol *vol, struct dir *dir,
                                  struct path *ret)
{
    const int err = afp_errno;
    const bool file = (dir->d_flags & DIRF_ISFILE) != 0;
    struct dir *pdir;

    if (dir->d_did == CNID_INVALID || dir->d_did == DIRDID_ROOT_PARENT
            || dir->d_did == DIRDID_ROOT
            || (err != AFPERR_NOOBJ && err != AFPERR_ACCESS)) {
        return NULL;
    }

    if ((pdir = dirlookup(vol, dir->d_pdid)) == NULL
            || movecwd(vol, pdir) < 0) {
        return NULL;
    }

    memcpy(ret->m_name, cfrombstr(dir->d_m_name),
           blength(dir->d_m_name) + 1);

    if (dir->d_m_name == dir->d_u_name) {
        ret->u_name = ret->m_name;
    } else {
        ret->u_name = ret->m_name + blength(dir->d_m_name) + 1;
        memcpy(ret->u_name, cfrombstr(dir->d_u_name),
               blength(dir->d_u_name) + 1);
    }

    if (file) {
        /* the name must still hold the object the lookup matched to the row */
        if (of_stat(vol, ret) != 0) {
            if ((afp_errno = stat_answer(ret->st_errno)) == AFPERR_NOOBJ) {
                dir_remove(vol, dir, 0);
            }

            return NULL;
        }

        if (ret->st.st_ino != dir->dcache_ino) {
            dir_remove(vol, dir, 0);
            afp_errno = AFPERR_NOOBJ;
            return NULL;
        }

        if (!S_ISREG(ret->st.st_mode) && !S_ISLNK(ret->st.st_mode)) {
            LOG(log_info, logtype_afpd, "cname: special file: '%s'",
                ret->u_name);
            afp_errno = AFPERR_NODIR;
            return NULL;
        }

        ret->d_cached = dir;
        return ret;
    }

    if (err == AFPERR_ACCESS) {
        ret->d_dir = dir;
        LOG(log_debug, logtype_afpd,
            "cname('%s') {path-from-dir: AFPERR_ACCESS. curdir:'%s', path:'%s'}",
            cfrombstr(dir->d_fullpath),
            cfrombstr(curdir->d_fullpath),
            ret->u_name);
        return ret;
    }

    /* Proactive cleanup, not invalid on use */
    dir_remove_tree(vol, dir, 0);
    return ret;
}


/*********************************************************************************************
 * Interface
 ********************************************************************************************/

/*!
 * @brief AFP error that the last path resolution left, with AFPERR_DID1
 * replaced by param
 *
 * @param[in] param  AFP error to report when the resolution ended at DID 1
 * @returns afp_errno, or param when afp_errno is AFPERR_DID1
 */
int get_afp_errno(const int param)
{
    if (afp_errno != AFPERR_DID1) {
        return afp_errno;
    }

    return param;
}

/*!
 * @brief Whether a failed lookup's error leaves open that the object exists
 *
 * AFPERR_MISC is a backend, stat or allocation failure, AFPERR_ACCESS a
 * denied stat; callers pass either on rather than answer that it is gone.
 *
 * @param[in] err  afp_errno after dirlookup() or dirlookup_strict() failed
 * @returns true for AFPERR_MISC and AFPERR_ACCESS
 */
bool lookup_inconclusive(int err)
{
    return err == AFPERR_MISC || err == AFPERR_ACCESS;
}

/*!
 * @brief Bring an entry a request reached to the stat the request took at
 *        its path
 *
 * An entry the stat removes or moves to another object is staleness found on
 * use, which the statistics count.
 *
 * @param[in]     vol  the volume
 * @param[in,out] dir  the entry
 * @param[in]     st   the stat taken at the entry's path
 * @returns true when the entry holds the stat under its DID, else false, also
 *          for an entry already removed
 */
bool dir_takes_stat(const struct vol *vol, struct dir *dir, struct stat *st)
{
    const cnid_t did = dir->d_did;
    const ino_t ino = dir->dcache_ino;

    if (did == CNID_INVALID) {
        return false;
    }

    if (dir_stat_differs(dir, st)) {
        dircache_refresh(vol, dir, st);

        if (dir->d_did != did || dir->dcache_ino != ino) {
            dircache_report_invalid_entry(dir);
        }
    }

    return dir->d_did == did && dir->dcache_ino == st->st_ino;
}

/*!
 * @brief Bring a strict lookup's entry to a stat of its path that shows
 *        another inode
 *
 * The entry takes the stat as dir_modify() gives it. An entry that keeps its
 * old inode under its DID leaves the cache with its children too.
 *
 * @param[in]     vol  the volume
 * @param[in,out] dir  the entry
 * @param[in]     st   the stat taken at the entry's path
 * @returns true when the entry holds the stat under its DID, false when the
 *          lookup resolves the DID through its row
 */
static bool strict_refresh(const struct vol *vol, struct dir *dir,
                           struct stat *st)
{
    const cnid_t did = dir->d_did;

    if (dir_takes_stat(vol, dir, st)) {
        return true;
    }

    if (dir->d_did == did) {
        dir_remove_tree(vol, dir, 1);
    }

    return false;
}

/*!
 * @brief Whether a row records the symlink at path itself, not its target
 *
 * Writers that lstat() record the link's device and inode, where the lookup's
 * stat shows the target's; both name the object at the row's name.
 *
 * @param[in] vol   the volume
 * @param[in] path  the row's path
 * @param[in] dev   the row's device
 * @param[in] ino   the row's inode
 * @returns 1 when the volume follows symlinks and the row records the
 *          symlink at path, 0 when it does not, or -1 with errno when the
 *          lstat() fails
 */
static int row_holds_link(const struct vol *vol, const char *path,
                          uint64_t dev, uint64_t ino)
{
    struct stat lst;

    if (!(vol->v_flags & AFPVOL_FOLLOWSYM)) {
        return 0;
    }

    if (lstat(path, &lst) != 0) {
        return -1;
    }

    return S_ISLNK(lst.st_mode) && cnid_row_holds(vol->v_cdb, dev, ino, &lst);
}

/*!
 * @brief Retire a DID's row unless it records the object at its name
 *
 * The delete takes the row only while it records the parent, name, device
 * and inode the resolve read. A row another session moved, or rewrote as a
 * symlink conversion or FPExchangeFiles does, stays, and a second resolve
 * tells whether it records the object at its name.
 *
 * @param[in] vol    the volume
 * @param[in] did    the row's CNID
 * @param[in] pdid   the parent the resolve read
 * @param[in] upath  the name the resolve read
 * @param[in] path   the row's path
 * @param[in] st     the stat of the object at that path
 * @param[in] dev    the device the resolve read
 * @param[in] ino    the inode the resolve read
 * @returns AFP_OK when the row holds the object at its name, AFPERR_NOOBJ
 *          when the object is not the row's, a failed stat's answer for a
 *          followed link that cannot be read, or AFPERR_MISC when the
 *          backend could not tell
 */
static int retire_row(const struct vol *vol, cnid_t did, cnid_t pdid,
                      const char *upath, const char *path,
                      const struct stat *st, uint64_t dev, uint64_t ino)
{
    static char buf[CNID_PATH_OVERHEAD + MAXPATHLEN + 1];
    cnid_t id = did;
    uint64_t now_dev = 0;
    uint64_t now_ino = 0;
    const char *name;
    int holds;
    int gone;

    if ((holds = row_holds_link(vol, path, dev, ino)) != 0) {
        return holds > 0 ? AFP_OK : stat_answer(errno);
    }

    AFP_CNID_START("cnid_delete_row");
    gone = cnid_delete_row(vol->v_cdb, did, pdid, upath,
                           strnlen(upath, CNID_MAX_PATH_LEN), dev, ino);
    AFP_CNID_DONE();

    if (gone < 0) {
        return AFPERR_MISC;
    }

    if (gone == 0) {
        AFP_CNID_START("cnid_resolve");
        name = cnid_resolve_row(vol->v_cdb, &id, buf, sizeof(buf), &now_dev,
                                &now_ino);
        AFP_CNID_DONE();

        if (name == NULL && CNID_ERRNO_IS_BACKEND_FAILURE()) {
            return AFPERR_MISC;
        }

        if (name != NULL && id == pdid && strcmp(name, upath) == 0) {
            if (cnid_row_holds(vol->v_cdb, now_dev, now_ino, st)) {
                return AFP_OK;
            }

            if ((holds = row_holds_link(vol, path, now_dev, now_ino)) != 0) {
                return holds > 0 ? AFP_OK : stat_answer(errno);
            }
        }
    }

    return AFPERR_NOOBJ;
}

/* Forward declaration for retry helper */
static struct dir *dirlookup_internal(const struct vol *vol, cnid_t did,
                                      int retry, int strict);

/*!
 * @brief Retry helper for dirlookup_internal on a missing object
 *
 * When stat() fails with ENOENT or ENOTDIR, this function cleans stale cache
 * entries and retries the lookup via CNID database. This handles race
 * conditions where directories are renamed/moved by external processes
 * between cache and stat.
 *
 * @param[in] vol         Volume
 * @param[in] did         Target DID that failed stat
 * @param[in] strict      Validation mode (0=initial target, 1=parent recursion)
 * @param[in,out] fullpath_ptr  Pointer to fullpath to cleanup
 * @param[in,out] upath_ptr     Pointer to upath to cleanup
 *
 * @returns Retried struct dir from CNID, or NULL on failure
 */
static struct dir *dirlookup_internal_retry(const struct vol *vol,
                                            cnid_t did,
                                            int strict,
                                            bstring *fullpath_ptr,
                                            char **upath_ptr)
{
    LOG(log_debug, logtype_afpd,
        "dirlookup_internal(did:%u): stat failed, cleaning stale entries, retrying via CNID",
        ntohl(did));
    /* Clean cached stale target if present */
    struct dir *stale_child = dircache_search_by_did(vol, did);

    if (stale_child) {
        LOG(log_debug, logtype_afpd,
            "dirlookup_internal(did:%u): cleaning stale target entry",
            ntohl(did));
        dir_remove_tree(vol, stale_child, 0);  /* Proactive cleanup */
    }

    /* Cleanup current failed attempt */
    if (*fullpath_ptr) {
        bdestroy(*fullpath_ptr);
        *fullpath_ptr = NULL;
    }

    if (*upath_ptr) {
        free(*upath_ptr);
        *upath_ptr = NULL;
    }

    /* Retry with cleaned cache (cache miss → CNID lookup) */
    return dirlookup_internal(vol, did, 0, strict);
}

/*!
 * @brief Internal CNID (Directory ID) resolution with retry control
 *
 * Resolve a CNID (Directory ID), allocate a struct dir for it.
 *
 * Algorithm:
 * 1. Check for special DIDs 0 (invalid), 1 (root parent), and 2 (root).
 * 2. Search dircache:
 *    - If found and valid, return cached entry
 *    - If strict mode, validate inode before use
 * 3. On cache miss, query CNID database for path component, device and inode
 * 4. Recurse to build parent chain (terminates at root or cache hit)
 * 5. Build fullpath and stat it; retire_row() decides a row whose device
 *    and inode the stat does not show
 * 6. Create new struct dir and populate
 * 7. Add new entry to cache
 *
 * On ENOENT or ENOTDIR during stat (step 5), if retry=1:
 * - Clean stale cache entries
 * - Retry once via CNID (prevents TOCTOU issues)
 *
 * @param[in] vol    pointer to struct vol
 * @param[in] did    CNID to resolve
 * @param[in] retry  1 = allow one retry where the stat finds no object,
 *                   0 = no retry
 * @param[in] strict 1 = strict dircache lookup (validate with stat+inode), 0 = optimistic
 *
 * @returns pointer to struct dir, or NULL with afp_errno set
 */
static struct dir *dirlookup_internal(const struct vol *vol, cnid_t did,
                                      int retry, int strict)
{
#define DIRLOOKUP_LOG_FMT "dirlookup_internal(did:%u)"
    static char  buffer[CNID_PATH_OVERHEAD + MAXPATHLEN + 1];
    struct stat  st;
    struct dir   *ret = NULL, *pdir;
    bstring      fullpath = NULL;
    char         *upath = NULL, *mpath;
    cnid_t       cnid, pdid;
    uint64_t     rowdev = 0;
    uint64_t     rowino = 0;
    int          buflen = CNID_PATH_OVERHEAD + MAXPATHLEN + 1;
    int          utf8;
    int          err = 0;
    LOG(log_debug, logtype_afpd,
        DIRLOOKUP_LOG_FMT ": (retry: %d, strict: %d): START",
        ntohl(did), retry, strict);

    /* check for did 0, 1 and 2 */
    if (did == 0 || vol == NULL) { /* 1 */
        afp_errno = AFPERR_PARAM;
        ret = NULL;
        goto exit;
    } else if (did == DIRDID_ROOT_PARENT) {
        rootParent.d_vid = vol->v_vid;
        rootParent.d_did = DIRDID_ROOT_PARENT;
        ret = &rootParent;
        goto exit;
    } else if (did == DIRDID_ROOT) {
        ret = vol->v_root;
        goto exit;
    }

    /* Search the cache first */
    if ((ret = dircache_search_by_did(vol, did)) != NULL) { /* 2a */
        /* Cache HIT */

        /* Strict validation (parent recursion) */
        if (strict || (ret->d_flags & DIRF_RECHECK)) { /* 2b */
            struct stat validate_st;
            ret->d_flags &= ~DIRF_RECHECK;

            if (ostat(cfrombstr(ret->d_fullpath), &validate_st,
                      vol_syml_opt(vol)) != 0) {
                /* Cache is stale, clean and fall through to CNID lookup */
                LOG(log_debug, logtype_afpd, DIRLOOKUP_LOG_FMT ": cache stale, cleaning",
                    ntohl(did));
                dir_remove_tree(vol, ret, 0);  /* Cleanup during strict validation */
                ret = NULL;
            } else if (validate_st.st_ino == ret->dcache_ino
                       || strict_refresh(vol, ret, &validate_st)) {
                /* Validated, safe to use */
                goto exit;
            } else {
                /* the CNID lookup below answers for the DID */
                ret = NULL;
            }
        } else {
            /* Optimistic lookup: dircache_search_by_did() validation based on the probabilistic
             * model (should_validate_cache_entry). If invalid, caught during use and repaired on the fly */
            goto exit;
        }
    }

    /* Cache MISS - Search the CNID database */
    cnid = did;
    LOG(log_debug, logtype_afpd, "dirlookup(did: %u): querying CNID database",
        ntohl(did));
    AFP_CNID_START("cnid_resolve");
    upath = cnid_resolve_row(vol->v_cdb, &cnid, buffer, buflen, &rowdev,
                             &rowino); /* 3 */
    AFP_CNID_DONE();

    /* CNID stores relative parent-child relationships. Input: cnid = did (DID to resolve),
     * Outputs: upath = basename only ("mydir") + cnid modified to parent DID
     * So we need to build the rest of the fullpath */
    if (upath == NULL) {
        /* AFPERR_NOOBJ is permanent; a backend that could not answer has not
         * said the directory is gone */
        if (CNID_ERRNO_IS_BACKEND_FAILURE()) {
            LOG(log_warning, logtype_afpd,
                DIRLOOKUP_LOG_FMT ": CNID backend error, errno=0x%x",
                ntohl(did), CNID_ERRNO());
            afp_errno = AFPERR_MISC;
        } else {
            afp_errno = AFPERR_NOOBJ;
        }

        err = 1;
        goto exit;
    }

    if ((upath = strdup(upath)) == NULL) {
        afp_errno = AFPERR_MISC;
        err = 1;
        goto exit;
    }

    /* Strict recurse parent (rebuild parent-chain), returns when either:
     * DIRDID_ROOT is hit OR a valid cache entry found. retry once at each level */
    pdid = cnid;

    if ((pdir = dirlookup_internal(vol, pdid, 1, 1)) == NULL) { /* 4 */
        err = 1;
        goto exit;
    }

    /* Build the fullpath from cached parent-chain + CNID's upath */
    if ((fullpath = fullpath_join(pdir->d_fullpath, upath)) == NULL) { /* 5 */
        afp_errno = AFPERR_MISC;
        err = 1;
        goto exit;
    }

    /* Stat derived fullpath */
    LOG(log_debug, logtype_afpd, "dirlookup(did: %u): stating \"%s\"",
        ntohl(did), cfrombstr(fullpath));

    if (ostat(cfrombstr(fullpath), &st, vol_syml_opt(vol)) != 0) { /* 5a */
        /* File system object at fullpath not found (possible external system change) */
        afp_errno = stat_answer(errno);

        if (afp_errno == AFPERR_NOOBJ && retry) {
            ret = dirlookup_internal_retry(vol, did, strict, &fullpath, &upath);
            goto exit;
        }

        err = 1;
        goto exit;
    }

    if (!cnid_row_holds(vol->v_cdb, rowdev, rowino, &st)) {
        const int refusal = retire_row(vol, did, pdid, upath,
                                       cfrombstr(fullpath), &st, rowdev,
                                       rowino);

        if (refusal != AFP_OK) {
            LOG(log_info, logtype_afpd,
                DIRLOOKUP_LOG_FMT ": \"%s\" (dev %llu, ino %llu) is not the "
                "row's object (dev %llu, ino %llu): %s", ntohl(did),
                cfrombstr(fullpath),
                (unsigned long long)cnid_row_dev(vol->v_cdb, &st),
                (unsigned long long)st.st_ino, (unsigned long long)rowdev,
                (unsigned long long)rowino, AfpErr2name(refusal));
            afp_errno = refusal;
            err = 1;
            goto exit;
        }
    }

    /* Get macname from unix name */
    utf8 = utf8_encoding(vol->v_obj);

    if ((mpath = utompath(vol, upath, did, utf8)) == NULL) {
        afp_errno = AFPERR_NOOBJ;
        err = 1;
        goto exit;
    }

    /* Create new struct for dircache */
    if ((ret = dir_new(mpath, upath, vol, pdid, did, fullpath, &st)) == NULL) { /* 6 */
        LOG(log_error, logtype_afpd, DIRLOOKUP_LOG_FMT ": {%s, %s}: %s", ntohl(did),
            mpath, upath, strerror(errno));
        afp_errno = AFPERR_MISC;
        err = 1;
        goto exit;
    }

    /* dir_new took ownership; dir_free(ret) is the sole owner of it now */
    fullpath = NULL;

    /* Add new struct to the cache */
    if (dircache_add(vol, ret) != 0) { /* 7 */
        afp_errno = AFPERR_MISC;
        err = 1;
        goto exit;
    }

exit:

    /* Log result and cleanup */
    if (ret && !err) {
        LOG(log_debug, logtype_afpd,
            DIRLOOKUP_LOG_FMT ": SUCCESS - pdid: %u, path: \"%s\"",
            ntohl(ret->d_did), ntohl(ret->d_pdid), cfrombstr(ret->d_fullpath));
    } else if (err) {
        LOG(log_debug, logtype_afpd,
            DIRLOOKUP_LOG_FMT ": FAILED - %s",
            ntohl(did), AfpErr2name(afp_errno));
    }

    if (err) {
        /* Non-NULL only before dir_new took ownership */
        if (fullpath) {
            bdestroy(fullpath);
        }

        if (ret) {
            dir_free(ret);
            ret = NULL;
        }
    }

    if (upath) {
        free(upath);
    }

#undef DIRLOOKUP_LOG_FMT
    return ret;
}


/*!
 * @brief Optimistic CNID resolution for read/safe code paths
 *
 * Resolves a CNID to its cached entry using probabilistic validation.
 * Safe for read operations (enumerate, getparams, opendir, openfork)
 * because stale entries are detected on use and recovered via movecwd().
 * While a purge is pending, and for a marked working folder, a hit is
 * strict: until the purge, a new object at an old path passes for it.
 *
 * @param[in] vol   pointer to struct vol
 * @param[in] did   DID to resolve
 *
 * @returns pointer to struct dir (may have DIRF_ISFILE flag for files)
 */
struct dir *dirlookup(const struct vol *vol, cnid_t did)
{
    return dirlookup_internal(vol, did, 1, dircache_has_deferred_work());
}

/*!
 * @brief Validated DID resolution for write/change code paths
 *
 * Like dirlookup(), but performs stat()+inode validation to ensure the cached
 * entry matches the current filesystem state. Gurantees operating on valid entry.
 * Use for all write/change operations: delete, setdirparams, setfilparams,
 * setfildirparams, setacl, copyfile (dest), exchangefiles, createdir, createfile
 *
 * @param[in] vol   pointer to struct vol
 * @param[in] did   DID to resolve
 *
 * @returns pointer to validated struct dir, or NULL with afp_errno set
 */
struct dir *dirlookup_strict(const struct vol *vol, cnid_t did)
{
    struct dir *dir;
    struct stat validate_st;
    /* First do normal lookup via public interface */
    dir = dirlookup(vol, did);

    if (dir == NULL) {
        return NULL;
    }

    /* Skip validation for special directories */
    if (dir->d_did == DIRDID_ROOT || dir->d_did == DIRDID_ROOT_PARENT) {
        return dir;
    }

    /* Validate with stat and inode compare to detect rename/move race or
    changes by other users or external systems */
    if (ostat(cfrombstr(dir->d_fullpath), &validate_st, vol_syml_opt(vol)) != 0) {
        LOG(log_info, logtype_afpd,
            "dirlookup_strict(did:%u): path '%s' no longer exists, cleaning cache",
            ntohl(did), cfrombstr(dir->d_fullpath));
        goto stale;
    }

    if (validate_st.st_ino != dir->dcache_ino) {
        LOG(log_info, logtype_afpd,
            "dirlookup_strict(did:%u): inode mismatch (cached:%llu, actual:%llu), path '%s' was renamed/moved",
            ntohl(did), (unsigned long long)dir->dcache_ino,
            (unsigned long long)validate_st.st_ino, cfrombstr(dir->d_fullpath));

        if (!strict_refresh(vol, dir, &validate_st)) {
            return dirlookup(vol, did);
        }
    }

    /* Validation passed */
    return dir;
stale:
    /* Clean stale entries and retry via CNID */
    dir_remove_tree(vol, dir, 0);  /* Proactive cleanup before retry */
    /* Retry - will now miss cache and query CNID */
    dir = dirlookup(vol, did);

    if (dir == NULL) {
        LOG(log_debug, logtype_afpd,
            "dirlookup_strict(did:%u): CNID retry failed", ntohl(did));
    }

    return dir;
}

/*!
 * @brief Construct struct dir
 *
 * Construct struct dir from parameters.
 *
 * @param[in] m_name   directory name in UTF8-dec
 * @param[in] u_name   directory name in server side encoding
 * @param[in] vol      pointer to struct vol
 * @param[in] pdid     Parent CNID
 * @param[in] did      CNID
 * @param[in] path     Full unix path to object
 * @param[in] st       struct stat of object
 *
 * @returns pointer to new struct dir or NULL on error
 *
 * @note Most of the time mac name and unix name are the same.
 */
struct dir *dir_new(const char *m_name,
                    const char *u_name,
                    const struct vol *vol,
                    cnid_t pdid,
                    cnid_t did,
                    bstring path,
                    struct stat *st)
{
    struct dir *dir;
    dir = (struct dir *) calloc(1, sizeof(struct dir));

    if (!dir) {
        return NULL;
    }

    if ((dir->d_m_name = bfromcstr(m_name)) == NULL) {
        free(dir);
        return NULL;
    }

    if (m_name == u_name || !strcmp(m_name, u_name)) {
        dir->d_u_name = dir->d_m_name;
    } else if ((dir->d_u_name = bfromcstr(u_name)) == NULL) {
        bdestroy(dir->d_m_name);
        free(dir);
        return NULL;
    }

    dir->d_did = did;
    dir->d_pdid = pdid;
    dir->d_vid = vol->v_vid;
    dir->d_fullpath = path;
    dir->dcache_ctime = st->st_ctime;
    dir->dcache_ino = st->st_ino;
    /* Populate additional stat fields for enumerate optimization */
    dir->dcache_mode = st->st_mode;
    dir->dcache_mtime = st->st_mtime;
    dir->dcache_uid = st->st_uid;
    dir->dcache_gid = st->st_gid;
    dir->dcache_size = st->st_size;
    /* Not yet loaded — triggers ad_metadata() on first access */
    dir->dcache_rlen = AD_RLEN_UNKNOWN;

    if (!S_ISDIR(st->st_mode)) {
        dir->d_flags = DIRF_ISFILE;
    }

    dir->d_rights_cache = 0xffffffff;
    dir->arc_list = 0;  /* ARC_NONE (= 0, defined in dircache.c), safe with calloc zero-init */
    /* calloc already zeros these, but be explicit for clarity: */
    dir->dcache_rfork_buf = NULL;
    dir->rfork_lru_node = NULL;
    return dir;
}

/*!
 * @brief Build "parent/name" as a new bstring from a length-known leaf
 *
 * One sized allocation, no growth reallocs: bcatblk's grow check
 * (mlen <= slen + len) stays false at the sized fit, and the extra byte
 * keeps bconchar's balloc(slen + 2) below mlen even for nlen == 0.
 *
 * @param[in] parent  parent directory fullpath (required)
 * @param[in] name    leaf name in server side encoding (required)
 * @param[in] nlen    strlen of name
 *
 * @returns new bstring (caller owns), NULL on allocation failure —
 *          never a partial join
 */
bstring fullpath_join_blk(const bstring parent, const char *name, int nlen)
{
    bstring path = bfromcstralloc(blength(parent) + 1 + nlen + 2, "");

    if (path == NULL
            || bcatblk(path, bdata(parent), blength(parent)) != BSTR_OK
            || bconchar(path, '/') != BSTR_OK
            || bcatblk(path, name, nlen) != BSTR_OK) {
        bdestroy(path);
        return NULL;
    }

    return path;
}

/*!
 * @brief Build "parent/name" as a new bstring
 *
 * @param[in] parent  parent directory fullpath (required)
 * @param[in] name    leaf name in server side encoding (required)
 *
 * @returns new bstring (caller owns), NULL on allocation failure —
 *          never a partial join
 */
bstring fullpath_join(const bstring parent, const char *name)
{
    return fullpath_join_blk(parent, name, (int)strlen(name));
}

/*!
 * @brief Free a struct dir and all its members
 *
 * @param dir (rw) pointer to struct dir
 */
void dir_free(struct dir *dir)
{
    /* A still-linked entry would leave the hash pointing at freed memory */
    if ((dir->d_flags & DIRF_INDEXED) || dir->d_index_node
            || dir->d_didname_node) {
        LOG(log_error, logtype_afpd,
            "dir_free: did:%u pdid:%u name:\"%s\" path:\"%s\" flags:0x%x "
            "is still indexed",
            ntohl(dir->d_did), ntohl(dir->d_pdid),
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)",
            dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)",
            (unsigned)dir->d_flags);
        AFP_PANIC("dir_free on an indexed dircache entry");
    }

    /* Free Tier 2 rfork buffer before deallocating the entry.
     * rfork_cache_free() handles budget accounting and LRU removal. */
    if (dir->dcache_rfork_buf) {
        rfork_cache_free(dir);
    }

    ea_cache_free(dir);

    if (dir->d_u_name != dir->d_m_name) {
        bdestroy(dir->d_u_name);
    }

    bdestroy(dir->d_m_name);
    bdestroy(dir->d_fullpath);
    free(dir);
}

/*!
 * @brief Tell whether an entry's path is its parent's path and its name
 *
 * @param[in] entry   the entry
 * @param[in] parent  the entry's parent
 * @returns true when the paths agree
 */
bool dir_path_follows(const struct dir *entry, const struct dir *parent)
{
    int plen = blength(parent->d_fullpath);
    const char *ep = bdata(entry->d_fullpath);
    const char *pp = bdata(parent->d_fullpath);
    return ep != NULL && pp != NULL
           && blength(entry->d_fullpath) == plen + 1 + blength(entry->d_u_name)
           && ep[plen] == '/'
           && memcmp(ep, pp, (size_t)plen) == 0;
}

/*!
 * @brief Tell whether a stat that finds another inode at an entry's path can
 *        describe the entry's object
 *
 * A rename moves a folder's descendants, whose cached paths name the old
 * place until this session's deferred scan or another session's hint removes
 * them. The path stays the entry's place while it follows the parent's and
 * the parent's own inode is still at the parent's path; another inode there
 * is a new object, which the CNID lookup tells from one the entry's own row
 * moved away. Another inode at a path the cache cannot vouch for that way is
 * another object's.
 *
 * @param[in] vol  the volume
 * @param[in] dir  the entry
 * @returns false for a path that may be stale
 */
static bool dir_stat_usable(const struct vol *vol, const struct dir *dir)
{
    const struct dir *parent;
    struct stat pst;

    if (dir->d_did == DIRDID_ROOT) {
        return true;
    }

    if ((parent = dircache_lookup_parent(vol, dir->d_pdid)) == NULL
            || !dir_path_follows(dir, parent)) {
        return false;
    }

    return parent->d_did == DIRDID_ROOT
           || (ostat(cfrombstr(parent->d_fullpath), &pst,
                     vol_syml_opt(vol)) == 0
               && pst.st_ino == parent->dcache_ino);
}

/*!
 * @brief Give the object a stat describes at a held entry's path its CNID
 *
 * The lookup found no row for the object, and a row that matches the name
 * with another inode goes in the lookup or in the add's own. The object gets
 * its row as dir_add() gives a new entry its own, offered the CNID its
 * AppleDouble metadata records for its own inode, unless the parent has no
 * row. An add that resets the CNID table ends the session, as get_id() ends
 * it.
 *
 * @param[in] vol  the volume
 * @param[in] dir  the entry, whose parent and name are the object's
 * @param[in] st   the stat taken at the entry's path
 * @returns the CNID, or CNID_INVALID with errno the database's answer
 */
static cnid_t object_cnid(const struct vol *vol, const struct dir *dir,
                          const struct stat *st)
{
    static char buf[CNID_PATH_OVERHEAD + MAXPATHLEN + 1];
    struct adouble ad;
    cnid_t pdid = dir->d_pdid;
    cnid_t hint = CNID_INVALID;
    cnid_t id;

    /* a lookup may have removed the parent's row, which takes no child */
    if (pdid != DIRDID_ROOT) {
        AFP_CNID_START("cnid_resolve");
        const char *ppath = cnid_resolve(vol->v_cdb, &pdid, buf, sizeof(buf));
        AFP_CNID_DONE();

        if (ppath == NULL) {
            return CNID_INVALID;
        }
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, cfrombstr(dir->d_fullpath),
                ADFLAGS_HF | ADFLAGS_RDONLY
                | ((dir->d_flags & DIRF_ISFILE) ? 0 : ADFLAGS_DIR)) == 0) {
        hint = ad_getid(&ad, st->st_dev, st->st_ino, 0, vol->v_stamp);
        ad_close(&ad, ADFLAGS_HF);
    }

    AFP_CNID_START("cnid_add");
    id = cnid_add(vol->v_cdb, st, dir->d_pdid, cfrombstr(dir->d_u_name),
                  blength(dir->d_u_name), hint);
    AFP_CNID_DONE();

    /* the add that empties a full table reports the reset once */
    if (id == CNID_INVALID && CNID_ERRNO() == CNID_ERR_RESET) {
        const int err = errno;
        cnid_volume_reset(vol);
        errno = err;
    }

    return id;
}

/*!
 * @brief Update a cached entry in-place with selective field updates
 *
 * Modifies specified field groups on an existing cache entry while
 * maintaining hash table consistency. The DCMOD_* bitmask in
 * args->flags controls which fields are updated — unset groups
 * are not touched.
 *
 * When DCMOD_PATH is set and new_uname or new_pdid differs from current
 * values, the DID/name index is automatically reindexed, and the CNID index
 * (d_vid, d_did) stays.
 *
 * Always promotes the entry in ARC (signals recency to eviction algorithm).
 *
 * Common call patterns:
 *   Rename:             DCMOD_PATH | DCMOD_STAT
 *   After setfilparams: DCMOD_STAT | DCMOD_AD
 *   Stat-only refresh:  DCMOD_STAT
 *
 * A stat showing another inode drops the AppleDouble, resource fork and EA
 * caches and asks the database for the object at the path. The entry then
 * holds the object: its offspring count, listing table and children go, and
 * a row other than the entry's re-keys it. When no row names the object, an
 * entry other than curdir goes with its children, and curdir stays: the
 * object gets its row as dir_add() gives a new entry its own, unless the
 * parent has no row. A database that could not answer ends an entry other
 * than curdir, and curdir, given no row, keeps its old inode, to be asked
 * again. The volume root keeps DID 2, its children, its offspring count and
 * its listing table. An entry of the other kind than the object at its path
 * goes with its children, and with the path's row while that row holds the
 * entry's DID and the object has another inode. A stat that shows another
 * inode at a path a rename left stale is not taken: the entry keeps its stat
 * fields and row, and its caches unless DCMOD_AD_INV clears them, and takes
 * no DCMOD_AD metadata with it.
 *
 * @param[in]     vol   Volume (required)
 * @param[in,out] dir   Cache entry to update (required)
 * @param[in]     args  Parameter struct with DCMOD_* flags and field values
 *
 * @returns 0, also for an entry the stat removed, or -1 on error (hash
 *          re-insert failure); an entry the call removed, on either path,
 *          has d_did CNID_INVALID
 */
int dir_modify(const struct vol *vol, struct dir *dir,
               const struct dir_modify_args *args)
{
    if (!vol) {
        LOG(log_error, logtype_afpd,
            "dir_modify: called with NULL vol, skipping");
        return -1;
    }

    if (!dir) {
        LOG(log_error, logtype_afpd,
            "dir_modify: called with NULL dir, skipping");
        return -1;
    }

    AFP_ASSERT(args);

    /* If entry was evicted (d_did set to CNID_INVALID by dir_remove),
     * return gracefully — the caller's cached pointer is stale. */
    if (dir->d_did == CNID_INVALID) {
        LOG(log_debug, logtype_afpd,
            "dir_modify: entry already evicted (d_did=CNID_INVALID), skipping");
        return 0;
    }

    /* DCMOD_AD and DCMOD_AD_INV are mutually exclusive */
    AFP_ASSERT(!(args->flags & DCMOD_AD) || !(args->flags & DCMOD_AD_INV));
    int needs_reindex = 0;

    /* Self-healing: if entry is not in the cache, add it.
     * dir_modify() should always result in an up-to-date cached entry.
     * Skip reserved CNIDs (root_parent, root) */
    if (dir->qidx_node == NULL && ntohl(dir->d_did) >= CNID_START) {
        AFP_ASSERT(dir->d_u_name != NULL);    /* Must be initialized */
        AFP_ASSERT(dir->d_fullpath != NULL);  /* Must be initialized */
        LOG(log_warning, logtype_afpd,
            "dir_modify(did:%u): entry not in cache, adding", ntohl(dir->d_did));

        if (dircache_add(vol, dir) != 0) {
            LOG(log_error, logtype_afpd,
                "dir_modify(did:%u): failed to add to cache", ntohl(dir->d_did));
            return -1;
        }
    }

    LOG(log_debug, logtype_afpd,
        "dir_modify: did:%u flags:0x%x(%s%s%s%s) '%s'",
        ntohl(dir->d_did), args->flags,
        (args->flags & DCMOD_PATH) ? "PATH" : "",
        (args->flags & DCMOD_STAT) ? "|STAT" : "",
        (args->flags & DCMOD_AD) ? "|AD" : "",
        (args->flags & DCMOD_AD_INV) ? "|AD_INV" : "",
        dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");

    /* --- DCMOD_PATH: Update path/name/parent --- */
    if (args->flags & DCMOD_PATH) {
        if (args->new_pdid != 0 && args->new_pdid != dir->d_pdid) {
            needs_reindex = 1;
        }

        if (args->new_uname != NULL
                && strcmp(args->new_uname, cfrombstr(dir->d_u_name)) != 0) {
            needs_reindex = 1;
        }

        LOG(log_debug, logtype_afpd,
            "dir_modify: PATH old pdid:%u uname:'%s' path:'%s' -> "
            "new pdid:%u uname:'%s' reindex:%d",
            ntohl(dir->d_pdid),
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)",
            dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)",
            args->new_pdid ? ntohl(args->new_pdid) : ntohl(dir->d_pdid),
            args->new_uname ? args->new_uname
            : (dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)"),
            needs_reindex);
        /* The only fallible step: join the new path before any mutation,
         * so failure leaves the entry untouched and fully indexed. A
         * truncated d_fullpath would validate against the wrong object. */
        bstring newpath = NULL;

        if (args->new_pdir_path != NULL) {
            const char *uname = args->new_uname ? args->new_uname : cfrombstr(
                                    dir->d_u_name);
            newpath = fullpath_join(args->new_pdir_path, uname);

            if (newpath == NULL) {
                LOG(log_error, logtype_afpd,
                    "dir_modify: path join failed, entry unchanged did:%u",
                    ntohl(dir->d_did));
                return -1;
            }
        }

        /* Re-keying while still indexed under the old key would leave two
         * nodes for this entry */
        if (needs_reindex) {
            dircache_remove(vol, dir, DIDNAME_INDEX);
        }

        if (args->new_pdid != 0) {
            dir->d_pdid = args->new_pdid;
        }

        if (args->new_uname != NULL) {
            const char *mname = args->new_mname ? args->new_mname : args->new_uname;

            if (dir->d_u_name != dir->d_m_name) {
                bdestroy(dir->d_u_name);
            }

            bdestroy(dir->d_m_name);
            dir->d_m_name = bfromcstr(mname);
            dir->d_u_name = (strcmp(mname, args->new_uname) == 0)
                            ? dir->d_m_name : bfromcstr(args->new_uname);
        }

        if (newpath != NULL) {
            bdestroy(dir->d_fullpath);
            dir->d_fullpath = newpath;
        }

        /* Re-insert into DID/name index if key changed.
         * On failure, remove the entry entirely to avoid orphans
         * (entry would be in CNID index + queue but not in DIDNAME index). */
        if (needs_reindex) {
            if (dircache_reindex_didname(vol, dir) != 0) {
                LOG(log_error, logtype_afpd,
                    "dir_modify: reindex failed, removing entry did:%u",
                    ntohl(dir->d_did));
                dir_remove_tree(vol, dir, 0);  /* Clean removal from ALL indexes */
                return -1;
            }

            LOG(log_debug, logtype_afpd,
                "dir_modify: PATH reindexed did:%u -> '%s'",
                ntohl(dir->d_did),
                dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");
        }
    }

    /* Detect external changes before updating cached stat fields */
    const bool ino_changed = args->st && dir->dcache_ino != 0
                             && dir->dcache_ino != args->st->st_ino;
    const bool take_stat = (args->flags & DCMOD_STAT) && args->st
                           && (!ino_changed || dir_stat_usable(vol, dir));

    /* --- DCMOD_STAT: Refresh stat fields --- */
    if (take_stat) {
        bool ctime_changed = (dir->dcache_ctime != 0 &&
                              dir->dcache_ctime != args->st->st_ctime);
        bool keep_old_ino = false;
        bool replaced = false;

        /* the AppleDouble state goes with any change of the object, also
         * from an entry the kind check lets go, which a caller can still
         * hold: rfork_cache_free() reads dcache_rlen for the budget, so the
         * metadata is marked unknown after it; DCMOD_AD stores fresh
         * metadata below */
        if (ino_changed || ctime_changed) {
            if (dir->dcache_rfork_buf) {
                rfork_cache_free(dir);
                rfork_stat_invalidated++;
            }

            ea_cache_free(dir);
            dir->dcache_rlen = AD_RLEN_UNKNOWN;
            LOG(log_debug, logtype_afpd,
                "dir_modify: inode or ctime change — dropping the AD, rfork "
                "and EA caches did:%u (ctime:%ld->%ld)",
                ntohl(dir->d_did),
                (long)dir->dcache_ctime, (long)args->st->st_ctime);
        }

        if ((dir->d_flags & DIRF_ISFILE) ? S_ISDIR(args->st->st_mode)
                : !S_ISDIR(args->st->st_mode)) {
            char *name = cfrombstr(dir->d_u_name);
            const size_t len = blength(dir->d_u_name);
            /* the path's row goes while it holds the entry's DID, so that
             * the DID no longer resolves to the object of the other kind; a
             * row a rename moved is not at the path, a row of the new object
             * holds its own CNID, and the database takes a new object at the
             * old inode for the old one, whose row it then answers with */
            AFP_CNID_START("cnid_get");
            const cnid_t id = cnid_get(vol->v_cdb, dir->d_pdid, name, len);
            AFP_CNID_DONE();

            if (id == dir->d_did && ino_changed) {
                AFP_CNID_START("cnid_delete");
                cnid_delete(vol->v_cdb, dir->d_did);
                AFP_CNID_DONE();
            }

            dir_remove_tree(vol, dir, 0);
            return 0;
        }

        if (ino_changed) {
            /* Object replaced — a cached parent fd would pin the old
             * object. Needed here because the entry survives in place
             * when the CNID is unchanged (no dircache_remove runs). */
            pfd_purge(vol->v_vid, dir->d_did);

            if (dir->d_did == DIRDID_ROOT) {
                /* the volume root, named by no row, keeps DID 2 */
                LOG(log_info, logtype_afpd,
                    "dir_modify: the volume root's inode changed "
                    "(ino:%llu->%llu)", (unsigned long long)dir->dcache_ino,
                    (unsigned long long)args->st->st_ino);
            } else {
                /* curdir stays, so the object at its path needs a CNID */
                const bool held = dir == curdir;
                AFP_CNID_START("cnid_lookup");
                cnid_t new_cnid = cnid_lookup(vol->v_cdb, args->st,
                                              dir->d_pdid,
                                              cfrombstr(dir->d_u_name),
                                              blength(dir->d_u_name));
                AFP_CNID_DONE();

                if (new_cnid == CNID_INVALID && held
                        && CNID_ERRNO() == CNID_ERR_NOTFOUND) {
                    new_cnid = object_cnid(vol, dir, args->st);
                }

                if (new_cnid == CNID_INVALID) {
                    if (!held) {
                        /* The next access misses the cache, stats and asks
                         * the database again */
                        LOG(log_debug, logtype_afpd,
                            "dir_modify: no CNID for the object at did:%u "
                            "(errno 0x%x), removing the entry",
                            ntohl(dir->d_did), CNID_ERRNO());
                        dir_remove_tree(vol, dir, 0);
                        return 0;
                    }

                    /* the old inode brings the next refresh back here; the
                     * stat below keeps the served metadata current */
                    keep_old_ino = true;
                    LOG(log_debug, logtype_afpd,
                        "dir_modify: no CNID for the object at held did:%u "
                        "(errno 0x%x), keeping the entry",
                        ntohl(dir->d_did), CNID_ERRNO());
                } else {
                    /* the offspring count, the listing table and the
                     * children were the old object's; the children go once
                     * the entry is at the stat */
                    replaced = true;
                    dir->d_ctime = 0;
                    dir->d_flags &= ~DIRF_CNID;
                    cnid_dir_forget(vol->v_cdb, dir->d_did);

                    if (new_cnid != dir->d_did) {
                        LOG(log_debug, logtype_afpd,
                            "dir_modify: inode change — CNID refreshed "
                            "did:%u->%u (ino:%llu->%llu)",
                            ntohl(dir->d_did), ntohl(new_cnid),
                            (unsigned long long)dir->dcache_ino,
                            (unsigned long long)args->st->st_ino);
                        /* Remove from all indexes, update DID, re-add */
                        dircache_remove(vol, dir,
                                        DIRCACHE | DIDNAME_INDEX | QUEUE_INDEX);
                        dir->d_did = new_cnid;

                        if (dircache_add(vol, dir) != 0) {
                            LOG(log_error, logtype_afpd,
                                "dir_modify: DID re-index failed for did:%u",
                                ntohl(new_cnid));
                        }
                    }
                }
            }
        }

        if (ino_changed || ctime_changed || (args->flags & DCMOD_AD_INV)) {
            /* the cached rights were computed under the stat being replaced,
             * or a sibling announced a change the ctime does not show */
            dir->d_rights_cache = 0xffffffff;
            /* the change may have brought the folder a v2 header */
            dir->d_flags &= ~DIRF_CONVERTED;
        }

        dir->dcache_ctime = args->st->st_ctime;

        if (!keep_old_ino) {
            dir->dcache_ino = args->st->st_ino;
        }

        dir->dcache_mode = args->st->st_mode;
        dir->dcache_mtime = args->st->st_mtime;
        dir->dcache_uid = args->st->st_uid;
        dir->dcache_gid = args->st->st_gid;
        dir->dcache_size = args->st->st_size;
        LOG(log_debug, logtype_afpd,
            "dir_modify: STAT did:%u ino:%llu mode:0%o size:%lld",
            ntohl(dir->d_did),
            (unsigned long long)dir->dcache_ino,
            (unsigned int)dir->dcache_mode,
            (long long)dir->dcache_size);

        /* a scan that runs at once finds the entry whole here */
        if (replaced) {
            dircache_remove_children_defer(vol, dir);
        }
    }

    /* --- DCMOD_AD: Refresh AD fields from adouble --- */
    /* metadata that came with a stat the entry did not take is another
     * object's */
    if ((args->flags & DCMOD_AD) && args->adp
            && (take_stat || !(args->flags & DCMOD_STAT) || !args->st)) {
        /* Free stale rfork buffer — content was modified.
         * AD metadata (rlen, FinderInfo, etc) will be refreshed by ad_store_to_cache().
         * Must free BEFORE ad_store_to_cache() which may change dcache_rlen.
         * rfork_cache_free() uses dcache_rlen for budget accounting. */
        if (dir->dcache_rfork_buf) {
            rfork_cache_free(dir);
            rfork_stat_invalidated++;
        }

        /* ad_store_to_cache() overwrites dcache_filedatesi and recomputes
         * served mdate = max(ad_mdate, dcache_mtime) using the just-updated
         * dcache_mtime from DCMOD_STAT above. */
        ad_store_to_cache(args->adp, dir);
    }

    /* Auto-recompute mdate ONLY if DCMOD_AD was NOT also set
     * (ad_store_to_cache already recomputed mdate from fresh AD + stat).
     * This avoids duplicate mdate computation when both flags are set. */
    if (take_stat && !(args->flags & DCMOD_AD) && dir->dcache_rlen >= 0) {
        /* Maintains invariant: dcache_filedatesi[AD_DATE_MODIFY]
         * always contains max(ad_mdate, dcache_mtime) in network byte order. */
        uint32_t ad_mdate;
        memcpy(&ad_mdate, dir->dcache_filedatesi + AD_DATE_MODIFY,
               sizeof(ad_mdate));
        time_t ad_mtime = AD_DATE_TO_UNIX(ad_mdate);

        if (args->st->st_mtime > ad_mtime) {
            uint32_t st_mdate = AD_DATE_FROM_UNIX(args->st->st_mtime);
            memcpy(dir->dcache_filedatesi + AD_DATE_MODIFY,
                   &st_mdate, sizeof(st_mdate));
        }
    }

    /* --- DCMOD_AD_INV: Invalidate AD cache --- */
    if (args->flags & DCMOD_AD_INV) {
        /* Free rfork buffer first — rfork_cache_free() uses dcache_rlen for budget.
         * Setting rlen = -1 before freeing would corrupt rfork_cache_used tracking. */
        if (dir->dcache_rfork_buf) {
            rfork_cache_free(dir);
            rfork_stat_invalidated++;
        }

        ea_cache_free(dir);
        dir->dcache_rlen = AD_RLEN_UNKNOWN;
        memset(dir->dcache_finderinfo, 0, 32);
        memset(dir->dcache_filedatesi, 0, 16);
        memset(dir->dcache_afpfilei, 0, 4);
    }

    /* Promote in ARC — entry is actively being used.
     * DCMOD_NO_PROMOTE skips promotion for cross-process hints so that
     * User1's write activity does not promote entries in User2's cache.
     * LRU mode: no-op (LRU is FIFO by design). */
    if (!(args->flags & DCMOD_NO_PROMOTE)) {
        dircache_promote(dir);
    }

    LOG(log_debug, logtype_afpd,
        "dir_modify: OK did:%u -> '%s'",
        ntohl(dir->d_did),
        dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");
    return 0;
}

/*!
 * @brief Create struct dir from struct path
 *
 * Create a new struct dir from struct path. Then add it to the cache.
 *
 * 1. Open adouble file, get CNID from it.
 * 2. Search the database, hinting with the CNID from (1).
 * 3. Build fullpath and create struct dir; with fill, the entry holds the
 *    metadata of (1), or the mark of a folder without metadata.
 * 4. Add it to the cache.
 *
 * @param[in] vol       pointer to struct vol, possibly modified in callee
 * @param[in] dir       pointer to parent directory
 * @param[in,out] path  pointer to struct path with valid path->u_name
 * @param[in] len       strlen of path->u_name
 * @param[in] fill      the caller reads the folder's metadata parameters next
 *
 * @returns Pointer to new struct dir or NULL on error.
 *
 * @note Function also assigns path->m_name from path->u_name.
 */
struct dir *dir_add_fill(struct vol *vol, const struct dir *dir,
                         struct path *path, int len, bool fill)
{
    int err = 0;
    off_t rlen = AD_RLEN_UNKNOWN;
    struct dir  *cdir = NULL;
    cnid_t      id;
    struct adouble  ad;
    struct adouble *adp = NULL;
    bstring fullpath = NULL;
    AFP_ASSERT(vol);
    AFP_ASSERT(dir);
    AFP_ASSERT(path);
    AFP_ASSERT(len > 0);
    cdir = NULL;

    if (path->u_name != NULL) {
        size_t uname_len = strnlen(path->u_name, CNID_MAX_PATH_LEN);
        cdir = dircache_search_by_name(vol, dir, path->u_name, uname_len);
    }

    if (cdir != NULL) {
        /* there's a stray entry in the dircache */
        LOG(log_debug, logtype_afpd,
            "dir_add_fill(did:%u,'%s/%s'): {stray cache entry: did:%u,'%s', "
            "removing}",
            ntohl(dir->d_did), cfrombstr(dir->d_fullpath), path->u_name,
            ntohl(cdir->d_did), cfrombstr(cdir->d_fullpath));
        dir_remove_tree(vol, cdir, 0);  /* Proactive cleanup of stray */
        /* dir_remove() queued the stray on invalid_dircache_entries; the
         * exit block below must not free it a second time */
        cdir = NULL;
    }

    /* get_id needs adp for reading CNID from adouble file */
    ad_init(&ad, vol);

    if ((ad_open(&ad, path->u_name,
                 ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_RDONLY)) == 0) { /* 1 */
        adp = &ad;
    } else if (errno == ENOENT) {
        /* a folder without metadata: its entry says so */
        rlen = AD_RLEN_NO_AD;
    }

    /* Get CNID */
    if ((id = get_id(vol, adp, &path->st, dir->d_did, path->u_name,
                     len)) == CNID_INVALID) { /* 2 */
        err = 1;
        goto exit;
    }

    /* Get macname from unixname */
    if (path->m_name == NULL) {
        if ((path->m_name = utompath(vol, path->u_name, id,
                                     utf8_encoding(vol->v_obj))) == NULL) {
            LOG(log_error, logtype_afpd,
                "dir_add_fill(\"%s\"): can't assign macname", path->u_name);
            err = 2;
            goto exit;
        }
    }

    /* Build fullpath */
    if ((fullpath = fullpath_join(dir->d_fullpath, path->u_name)) == NULL) { /* 3 */
        LOG(log_error, logtype_afpd, "dir_add: fullpath: %s", strerror(errno));
        err = 3;
        goto exit;
    }

    /* Allocate and initialize struct dir */
    if ((cdir = dir_new(path->m_name,
                        path->u_name,
                        vol,
                        dir->d_did,
                        id,
                        fullpath,
                        &path->st)) == NULL) { /* 3 */
        err = 4;
        goto exit;
    }

    /* the caller's folder parameters read what the id lookup read */
    if (fill) {
        if (adp) {
            ad_store_to_cache(adp, cdir);
        } else {
            cdir->dcache_rlen = rlen;
        }
    }

    if ((dircache_add(vol, cdir)) != 0) { /* 4 */
        LOG(log_error, logtype_afpd, "dir_add: fatal dircache error: %s",
            cfrombstr(fullpath));
        exit(EXITERR_SYS);
    }

exit:

    if (adp) {
        ad_close(adp, ADFLAGS_HF);
    }

    if (err != 0) {
        LOG(log_debug, logtype_afpd, "dir_add_fill('%s/%s'): error: %u",
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)", path->u_name, err);

        if (!cdir && fullpath) {
            bdestroy(fullpath);
        }

        if (cdir) {
            dir_free(cdir);
        }

        cdir = NULL;
    } else {
        /* no error */
        LOG(log_debug, logtype_afpd,
            "dir_add_fill(did:%u,'%s/%s'): {cached: %u,'%s'}",
            ntohl(dir->d_did), cfrombstr(dir->d_fullpath), path->u_name,
            ntohl(cdir->d_did), cfrombstr(cdir->d_fullpath));
    }

    return cdir;
}

/*!
 * @brief dir_add_fill() leaving the new entry's metadata state unknown
 *
 * @param[in] vol       pointer to struct vol, possibly modified in callee
 * @param[in] dir       pointer to parent directory
 * @param[in,out] path  pointer to struct path with valid path->u_name
 * @param[in] len       strlen of path->u_name
 * @returns the new struct dir, or NULL on error
 */
struct dir *dir_add(struct vol *vol, const struct dir *dir, struct path *path,
                    int len)
{
    return dir_add_fill(vol, dir, path, len, false);
}

/*!
 * @brief Free the queue with invalid struct dirs
 *
 * @note This gets called at the end of every AFP func.
 */
void dir_free_invalid_q(void)
{
    struct dir *dir;

    while ((dir = (struct dir *)dequeue(invalid_dircache_entries))) {
        dir_free(dir);
    }
}

/*!
 * @brief Remove a dircache entry and free it at once
 *
 * Unlike dir_remove the call frees the entry immediately instead of deferring
 * the free. It never touches curdir or recovers it through dirlookup, and the
 * caller guarantees that dir is not curdir. DIRCACHE_NOSHRINK keeps the hash
 * tables at their size while a scan runs.
 *
 * The idle worker uses it, and so does dircache_flush_deferred_for_vol while a
 * volume closes. The volume root, its parent, and entries that are already
 * invalid stay untouched.
 *
 * @param[in] vol  volume of the entry
 * @param[in] dir  entry to free, invalid afterwards
 */
void dir_remove_and_free(const struct vol *vol, struct dir *dir)
{
    AFP_ASSERT(vol);
    AFP_ASSERT(dir);
    AFP_ASSERT(dir != curdir);

    if (dir->d_did == DIRDID_ROOT_PARENT || dir->d_did == DIRDID_ROOT
            || dir->d_did == CNID_INVALID) {
        return;
    }

    dircache_remove(vol, dir,
                    DIRCACHE | DIDNAME_INDEX | QUEUE_INDEX |
                    DIRCACHE_NOSHRINK);
    dir->d_did = CNID_INVALID;
    dir_free(dir);
}

/*!
 * @brief Remove a file/directory from dircache with automatic curdir recovery
 *
 * This function centralizes global curdir safety for all callers.
 * When removing a cache entry that is curdir, it attempts curdir recovery via
 * CNID database and falls back to volume root if recovery fails.
 *
 * 1. Check the dir
 * 2. Detect if removing curdir and save DID
 * 3. Remove from cache and queue for deallocation
 * 4. Set curdir=NULL if removing curdir (safer than dangling pointer)
 * 5. Attempt recovery via dirlookup(saved_did)
 * 6. If recovery fails, fallback to vol->v_root or rootParent
 * 7. Mark entry invalid
 *
 * @param[in] vol            volume pointer
 * @param[in,out] dir        directory/file entry to remove from cache
 * @param[in] report_invalid 1 = report as invalid_on_use (entry was used and found stale),
 *                           0 = don't report (proactive cleanup, user deletion, etc.)
 * @returns 0 on success, -1 if curdir was removed and recovery failed
 *          (curdir guaranteed non-NULL on return)
 */
int dir_remove(const struct vol *vol, struct dir *dir, int report_invalid)
{
    AFP_ASSERT(vol);
    AFP_ASSERT(dir);

    if (dir->d_did == DIRDID_ROOT_PARENT || dir->d_did == DIRDID_ROOT
            || dir->d_did == CNID_INVALID) { /* 1 */
        return 0;
    }

    LOG(log_debug, logtype_afpd,
        "dir_remove(did:%u,'%s'): {removing from cache, report_invalid=%d}",
        ntohl(dir->d_did),
        dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)",
        report_invalid);
    /* Save curdir DID BEFORE removal - needed for recovery if dir==curdir */
    cnid_t saved_curdir_did = CNID_INVALID;
    bool removing_curdir = false;

    if (curdir == dir && !(dir->d_flags & DIRF_ISFILE)) {
        /* We're about to null curdir - save DID for recovery attempt */
        saved_curdir_did = curdir->d_did;
        removing_curdir = true;
    }

    /* Report invalid_on_use ONLY if this entry was returned to caller and found stale during use */
    if (report_invalid) {
        dircache_report_invalid_entry(dir);
    }

    /* Remove the dircache entry (also purges the entry's pfd slot) */
    dircache_remove(vol, dir,
                    DIRCACHE | DIDNAME_INDEX | QUEUE_INDEX); /* 2 */
    /* Queue pruned entry for memory deallocation */
    enqueue(invalid_dircache_entries, dir); /* 3 */
    iw_note_work();

    /* Only null out curdir if we're removing a directory */
    if (curdir == dir && !(dir->d_flags & DIRF_ISFILE)) { /* 4 */
        curdir = NULL;
    }

    /* Mark invalid */
    dir->d_did = CNID_INVALID;              /* 5 */

    /* Attempt curdir recovery if we just removed it.
     * Returns error if recovery fails so caller knows curdir is invalid. */
    if (removing_curdir && !curdir) {
        LOG(log_debug, logtype_afpd,
            "dir_remove(did:%u): curdir was removed, attempting recovery",
            ntohl(saved_curdir_did));
        /* Try to recover via CNID - succeeds if directory still exists; a
         * file the DID's row now leads to cannot be curdir */
        struct dir *recovered = dirlookup(vol, saved_curdir_did);

        if (recovered && !(recovered->d_flags & DIRF_ISFILE)) {
            curdir = recovered;
            LOG(log_debug, logtype_afpd,
                "dir_remove: curdir recovery SUCCESS (did:%u), path: \"%s\"",
                ntohl(saved_curdir_did),
                curdir->d_fullpath ? cfrombstr(curdir->d_fullpath) : "(null)");
            /* Success - curdir recovered */
            return 0;
        }

        /* Recovery via CNID failed - check why */
        if (afp_errno == AFPERR_NOOBJ) {
            /* Directory was deleted - this is normal during cleanup, not an error */
            LOG(log_debug, logtype_afpd,
                "dir_remove: curdir (did:%u) was deleted, trying parent fallback",
                ntohl(saved_curdir_did));
        } else {
            /* Other error during recovery */
            LOG(log_debug, logtype_afpd,
                "dir_remove: curdir recovery failed (did:%u), afp_errno=%d (%s)",
                ntohl(saved_curdir_did), afp_errno, AfpErr2name(afp_errno));
        }

        /* Fallback hierarchy: Try parent first, otherwise volume root */
        struct dir *fallback = dirlookup_strict(vol, dir->d_pdid);

        if (fallback && fallback != dir
                && !(fallback->d_flags & DIRF_ISFILE)) {
            /* Parent exists - use it */
            curdir = fallback;
            LOG(log_debug, logtype_afpd,
                "dir_remove: fallback to validated parent (did:%u)",
                ntohl(curdir->d_did));
            return 0;
        }

        /* Last resort, use volume root */
        AFP_ASSERT(vol->v_root);
        curdir = vol->v_root;
        LOG(log_debug, logtype_afpd,
            "dir_remove: fallback to volume root (did:%u)",
            ntohl(curdir->d_did));
        return 0;  /* Fallback successful, not an error */
    }

    /* Success - curdir unchanged or not affected */
    return 0;
}

/*!
 * @brief Remove an entry from the cache, a folder's with its children
 *
 * The volume root and its parent stay with their children, as dir_remove()
 * keeps them, and an entry already removed is left as it is. curdir stays
 * valid: dir_remove() recovers it, and the children scan keeps it or looks it
 * up again.
 *
 * @param[in]     vol             volume pointer
 * @param[in,out] dir             entry to remove
 * @param[in]     report_invalid  as for dir_remove()
 */
void dir_remove_tree(const struct vol *vol, struct dir *dir,
                     int report_invalid)
{
    if (dir->d_did == DIRDID_ROOT || dir->d_did == DIRDID_ROOT_PARENT
            || dir->d_did == CNID_INVALID) {
        return;
    }

    dir_remove(vol, dir, report_invalid);
    dircache_remove_children_defer(vol, dir);
}

/*!
 * @brief Whether the working directory is on the volume's device
 *
 * @param[in] vol  the volume
 * @returns 0 when it is, 1 with errno EXDEV when it is not, or -1 when the
 *          stat fails
 */
static int cwd_on_volume(const struct vol *vol)
{
    struct stat st;

    if (stat(".", &st) != 0) {
        return -1;
    }

    if (st.st_dev != vol->v_dev) {
        errno = EXDEV;
        return 1;
    }

    return 0;
}

/*!
 * @brief Return the working directory and curdir to the volume root after a
 *        refused change of directory
 *
 * @param[in] vol  the volume
 */
static void cwd_back_to_root(const struct vol *vol)
{
    if (chdir(vol->v_path) != 0) {
        LOG(log_error, logtype_afpd, "can't chdir back to \"%s\": %s",
            vol->v_path, strerror(errno));
    }

    curdir = vol->v_root;
}

/*!
 * @brief Enter a child of the working directory by the name cname() just
 *        looked up there
 *
 * dir is one name below curdir, neither "." nor ".." after check_name(), and
 * holds the stat of_stat() took of its name in curdir's folder on the
 * volume's device; any other case, as a nested dataset or a cached path whose
 * last name is not d_u_name, takes the walk. Where the volume follows
 * symlinks, as the walk does, the step is chdir() and the walk's device
 * check; where it follows none, an open refusing a symlink and fchdir().
 *
 * A folder renamed above the working directory during the request goes
 * unseen until the next walk, as after the walk itself. On a filesystem that
 * folds case or normalises names, a step enters a folder by any spelling the
 * filesystem resolves, which the walk's getcwd() compare refuses.
 *
 * @param[in] vol  the volume
 * @param[in] dir  the child, curdir on success
 * @param[in] st   the stat of the child's name, taken in curdir's folder
 * @returns true when the working directory is dir's folder; false leaves
 *          the working directory and curdir unchanged for movecwd(), or,
 *          where the check after the chdir() fails, curdir at the volume
 *          root's entry and the working directory at the root unless the
 *          return there fails, which is logged
 */
static bool cwd_step(const struct vol *vol, struct dir *dir,
                     const struct stat *st)
{
    const char *name;
    const char *uname;

    if (curdir == NULL || curdir == &rootParent
            || dir->d_pdid != curdir->d_did || dir->d_vid != curdir->d_vid
            || st->st_ino != dir->dcache_ino || st->st_dev != vol->v_dev
            || blength(dir->d_fullpath) >= MAXPATHLEN
            || !dir_path_follows(dir, curdir)) {
        return false;
    }

    /* dir_path_follows() matched the last name's length alone */
    name = bdata(dir->d_fullpath) + blength(curdir->d_fullpath) + 1;
    uname = bdata(dir->d_u_name);

    if (uname == NULL || blength(dir->d_u_name) == 0
            || memcmp(name, uname, (size_t)blength(dir->d_u_name)) != 0) {
        return false;
    }

    if (vol_syml_opt(vol) != 0) {
        /* no O_CLOEXEC: the descriptor closes before any fork, and musl sets
         * the flag with a second call */
        int fd = open(name, PFD_OPEN_FLAGS | O_NOFOLLOW);
        bool entered = fd >= 0 && fchdir(fd) == 0;

        if (fd >= 0) {
            close(fd);
        }

        if (!entered) {
            return false;
        }
    } else {
        if (chdir(name) != 0) {
            return false;
        }

        /* back to the root as the walk's refusal does: the walk that follows
         * resets only from its own check */
        if (cwd_on_volume(vol) != 0) {
            cwd_back_to_root(vol);
            return false;
        }
    }

    LOG(log_debug, logtype_afpd, "cwd_step(to: did: %u, \"%s\")",
        ntohl(dir->d_did), cfrombstr(dir->d_fullpath));
    curdir = dir;
    return true;
}

/*!
 * @brief Resolve an AFP path relative to a directory and change into the
 * directory that holds it
 *
 * The path is a type byte followed by a length and the names. Type 2 carries
 * a Pascal string in the client encoding. Type 3 carries a hint and a UTF-8
 * name and needs AFP 3.0 or later. The numbered steps match the markers in the
 * body.
 *
 * 1. Read the path type and length.
 * 2. Change into dir. When that fails for an empty path and movecwd() kept
 *    dir's entry, path_from_dir builds the result from the name of dir, so
 *    callers such as getdirparams still get a path.
 * 3. Walk the path one name at a time.
 * 4. A single NUL separator does nothing.
 * 5. Each further NUL moves up to the parent directory, never above the
 *    volume root.
 * 6. Collect the next name, at most 255 bytes, into the static path buffer.
 * 7. Convert the client name to the server name with cname_mtouname.
 * 8. Below DID 1 the only valid name is the volume name.
 * 9. Stat the name.
 * 10. A missing name must be the last element, as in a create request. The
 *     result then names it in the working directory.
 * 11. A file must be the last element. The result names it in its parent.
 * 12. A symlink counts as a file and stays unresolved.
 * 13. A directory continues the walk.
 * 14. Look the directory up in the dircache.
 * 15. Add a dircache entry when the lookup misses.
 * 16. Change into the directory, by its name from the working directory where
 *     its entry holds the stat of step 9.
 * 17. Clear m_name, so the end of the walk knows that the last element was a
 *     directory.
 *
 * A path that ends in a directory yields "." in that directory, and a walk
 * that ends at DID 1 fails with AFPERR_DID1. Names that check_name rejects,
 * such as .AppleDouble, fail with AFPERR_PARAM and can send a veto message to
 * the client.
 *
 * @param[in]     vol    volume of the path
 * @param[in]     dir    directory that the path starts from
 * @param[in,out] cpath  request cursor at the path, advanced past it
 * @returns the static path result, or NULL with afp_errno set
 */
struct path *cname(struct vol *vol, struct dir *dir, char **cpath)
{
    static char        path[MAXPATHLEN + 1];
    static struct path ret;
    struct dir  *cdir;
    char        *data, *p;
    int         len;
    uint32_t   hint;
    uint16_t   len16;
    int         size = 0;
    int         toUTF8 = 0;
    /* Save original len before while loop modifies it */
    int         original_len = 0;
    LOG(log_maxdebug, logtype_afpd, "cname('%s'): {start}",
        dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");
    data = *cpath;
    afp_errno = AFPERR_NOOBJ;
    memset(&ret, 0, sizeof(ret));
    ret.m_type = *data;

    /* 1 */
    switch (ret.m_type) {
    case 2:
        data++;
        len = (unsigned char) * data++;
        size = 2;

        if (vol->v_obj->afp_version >= 30) {
            ret.m_type = 3;
            toUTF8 = 1;
        }

        break;

    case 3:
        if (vol->v_obj->afp_version >= 30) {
            data++;
            memcpy(&hint, data, sizeof(hint));
            hint = ntohl(hint);
            data += sizeof(hint);
            memcpy(&len16, data, sizeof(len16));
            len = ntohs(len16);
            data += 2;
            size = 7;
            break;
        }

    /* else it's an error */
    default:
        afp_errno = AFPERR_PARAM;
        return NULL;
    }

    *cpath += len + size;
    path[0] = 0;
    ret.m_name = path;
    /* Save before while loop modifies it */
    original_len = len;

    if (movecwd(vol, dir) < 0) {
        LOG(log_debug, logtype_afpd, "cname(did:%u): failed to chdir to '%s'",
            ntohl(dir->d_did), dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");

        if (len == 0) {
            return path_from_dir(vol, dir, &ret);
        } else {
            return NULL;
        }
    }

    /* After movecwd(), use curdir for dir. movecwd() may invalidate dir during stale
     * entry cleaning (dir_remove sets d_did=0). movecwd always updates curdir. */
    dir = curdir;

    /* 3 */
    while (len) {
        /* 4 or 5 */
        if (*data == 0) {
            data++;
            len--;

            /* 5 */
            while (len > 0 && *data == 0) {
                /* Check if we're at volume root - can't navigate higher */
                if (dir->d_did == DIRDID_ROOT) {
                    LOG(log_info, logtype_afpd,
                        "cname: rejecting '..' navigation above volume root");
                    afp_errno = AFPERR_PARAM;
                    return NULL;
                }

                /* chdir to parrent dir */
                if ((dir = dirlookup(vol, dir->d_pdid)) == NULL) {
                    return NULL;
                }

                if (movecwd(vol, dir) < 0) {
                    dir_remove_tree(vol, dir, 0);  /* Cleanup after movecwd failure */
                    return NULL;
                }

                /* Update dir after movecwd (may invalidate during stale cleanup) */
                dir = curdir;
                /* the stat taken is the named folder's, not this one's */
                ret.st_valid = 0;
                data++;
                len--;
            }

            continue;
        }

        /* 6 */
        for (p = path; *data != 0 && len > 0; len--) {
            *p++ = *data++;

            /* FIXME safeguard, limit of early Mac OS X */
            if (p > &path[UTF8FILELEN_EARLY]) {
                afp_errno = AFPERR_PARAM;
                return NULL;
            }
        }

        /* Terminate string */
        *p = 0;
        ret.u_name = NULL;

        /* 7 */
        if (cname_mtouname(vol, dir, &ret, toUTF8) != 0) {
            LOG(log_error, logtype_afpd, "cname('%s'): error from cname_mtouname", path);
            return NULL;
        }

        LOG(log_maxdebug, logtype_afpd, "cname('%s'): {node: '%s}",
            dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)", ret.u_name);

        /* Prevent access to our special folders like .AppleDouble; DID 1
         * holds the volume alone, whose name is checked below */
        if (dir->d_did != DIRDID_ROOT_PARENT && check_name(vol, ret.u_name)) {
            /* the name is illegal */
            LOG(log_info, logtype_afpd, "cname: illegal path: '%s'", ret.u_name);
            afp_errno = AFPERR_PARAM;

            if (vol->v_obj->options.flags & OPTION_VETOMSG) {
                bstring message =
                    bformat("Attempt to access vetoed file or directory \"%s\" in directory \"%s\"",
                            ret.u_name, bdata(dir->d_u_name));

                /* Client may make multiple attempts, only send the message the first time */
                if (setmessage(bdata(message)) == 0 && vol->v_obj->pid > 0) {
                    kill(vol->v_obj->pid, SIGUSR2);
                }

                bdestroy(message);
            }

            return NULL;
        }

        /* 8 */
        if (dir->d_did == DIRDID_ROOT_PARENT) {
            /*
             * Special case: CNID 1
             * root parent (did 1) has one child: the volume. Requests for did=1 with
             * some <name> must check against the volume name.
             */
            if ((strcmp(cfrombstr(vol->v_root->d_m_name), ret.m_name)) == 0) {
                cdir = vol->v_root;
            } else {
                return NULL;
            }
        } else {
            /*
             * CNID != 1, e.g. most of the times we take this way.
             * Now check if current path-part is a file or dir:
             * o if it's dir we have to step into it
             * o if it's a file we expect it to be the last part of the requested path
             *   and thus call continue which should terminate the while loop because
             *   len = 0. Ok?
             */
            if (of_stat(vol, &ret) != 0) { /* 9 */
                /*
                 * ret.u_name doesn't exist, might be afp_createfile|dir
                 * that means it should have been the last part
                 */
                if (len > 0) {
                    /* it wasn't the last part, so we have a bogus path request */
                    afp_errno = AFPERR_NOOBJ;
                    return NULL;
                }

                /*
                 * this will terminate clean in while (1) because len == 0,
                 * probably afp_createfile|dir
                 */
                LOG(log_maxdebug, logtype_afpd,
                    "cname('%s'): {leave-cnode ENOENT (probably create request): '%s'}",
                    cfrombstr(dir->d_fullpath), ret.u_name);
                continue; /* 10 */
            }

            switch (ret.st.st_mode & S_IFMT) {
            /* 11 */
            case S_IFREG:
                LOG(log_debug, logtype_afpd, "cname('%s'): {file: '%s'}",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)", ret.u_name);

                if (len > 0) {
                    /* it wasn't the last part, so we have a bogus path request */
                    afp_errno = AFPERR_PARAM;
                    return NULL;
                }

                /* continues while loop */
                continue;

            /* 12 */
            case S_IFLNK:
                LOG(log_debug, logtype_afpd, "cname('%s'): {link: '%s'}",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)", ret.u_name);

                if (len > 0) {
                    LOG(log_warning, logtype_afpd, "cname('%s'): {symlinked dir: '%s'}",
                        dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)", ret.u_name);
                    afp_errno = AFPERR_PARAM;
                    return NULL;
                }

                /* continues while loop */
                continue;

            /* 13 */
            case S_IFDIR:
                break;

            default:
                LOG(log_info, logtype_afpd, "cname: special file: '%s'", ret.u_name);
                afp_errno = AFPERR_NODIR;
                return NULL;
            }

            /* Search the cache */
            size_t unamelen = strnlen(ret.u_name, CNID_MAX_PATH_LEN);
            /* 14 */
            /* the entry takes of_stat()'s stat where it can, which the end
             * of the walk checks */
            cdir = dircache_search_at_stat(vol, dir, ret.u_name, unamelen,
                                           &ret.st);

            if (cdir == NULL) {
                /* Not in cache, create one */
                /* 15 */
                cdir = dir_add(vol, dir, &ret, (int)unamelen);

                if (cdir == NULL) {
                    LOG(log_error, logtype_afpd,
                        "cname(did:%u, name:'%s', cwd:'%s'): failed to add dir",
                        ntohl(dir->d_did), ret.u_name ? ret.u_name : "(null)", getcwdpath());
                    return NULL;
                }
            }
        } /* if/else cnid==1 */

        /* Now chdir to the evaluated dir */
        /* 16 */
        if (!cwd_step(vol, cdir, &ret.st) && movecwd(vol, cdir) < 0) {
            LOG(log_debug, logtype_afpd,
                "cname(cwd:'%s'): failed to chdir to new subdir '%s': %s",
                (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "(null)",
                cdir->d_fullpath ? cfrombstr(cdir->d_fullpath) : "(null)", strerror(errno));

            if (len == 0) {
                return path_from_dir(vol, cdir, &ret);
            } else {
                return NULL;
            }
        }

        /* Use curdir instead of cdir - movecwd() updates curdir (including after self-healing).
         * cdir pointer may be freed during self-healing, so using it after movecwd() is unsafe. */
        dir = curdir;
        /* 17, so we later know last token was a dir */
        ret.m_name[0] = 0;
    } /* while (len) */

    if (curdir->d_did == DIRDID_ROOT_PARENT) {
        afp_errno = AFPERR_DID1;
        return NULL;
    }

    LOG(log_debug, logtype_afpd,
        "cname: end check: ret.m_name[0]=%d, original_len=%d, len=%d",
        (int)ret.m_name[0], original_len, len);

    if (ret.m_name[0] == 0) {
        /* Last part was a dir */
        /* Force "." into a useable static buffer */
        ret.u_name = mtoupath(vol, ret.m_name, CNID_INVALID, 1);
        /* Use curdir (updated by movecwd, handles self-healing) */
        ret.d_dir = curdir;

        /* the stat is the named folder's, which curdir is not where
         * movecwd() found the entry elsewhere */
        if (curdir->dcache_ino != ret.st.st_ino) {
            ret.st_valid = 0;
        }
    } else if (original_len == 0) {
        /* Special case: original_len was 0 from start (statting directory itself via empty path).
         * ret.m_name[0] is not 0 because the assignment in the while loop never executed.
         * But we're in the right directory after movecwd() (which may have self-healed).
         * Set up return structure to stat current directory. */
        /* Mark as directory */
        ret.m_name[0] = 0;
        /* "." */
        ret.u_name = mtoupath(vol, ret.m_name, CNID_INVALID, 1);
        /* Use curdir (updated by movecwd, includes healing) */
        ret.d_dir = curdir;
        LOG(log_info, logtype_afpd,
            "cname: len==0 fix applied, ret.d_dir set to did:%u path:\"%s\"",
            curdir ? ntohl(curdir->d_did) : 0,
            curdir ? (curdir->d_fullpath ? cfrombstr(curdir->d_fullpath) : "(null)") :
            "NULL");
    }

    LOG(log_debug, logtype_afpd, "cname('%s') {end: curdir:'%s', path:'%s'}",
        dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)",
        (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "(null)",
        ret.u_name ? ret.u_name : "(null)");
    return &ret;
}

/*!
 * @brief ochdir() wrapper that rejects chdir across filesystem device boundaries
 *
 * @param[in] dir   path to chdir to
 * @param[in] vol   volume the path must reside on
 *
 * @returns 0 on success, 1 on symlink or device violation, -1 on syserror
 */
static int ochdir_vol(const char *dir, const struct vol *vol)
{
    int ret = ochdir(dir, vol_syml_opt(vol), vol->v_rootfd, vol->v_path);

    if (ret != 0) {
        return ret;
    }

    if (vol_syml_opt(vol) == 0) {
        return cwd_on_volume(vol);
    }

    return 0;
}

/*!
 * @brief chdir() to dir
 *
 * A self-heal replaces a stale dir, so a caller reads curdir afterwards.
 *
 * @param[in] vol   pointer to struct vol
 * @param[in] dir   pointer to struct dir
 *
 * @returns 0 on success, -1 on error with afp_errno set and errno for the
 *          callers that switch on it: ENOTDIR for a file entry, EACCES or EIO
 *          where the self-heal's lookup could not tell, else the chdir's
 */
int movecwd(const struct vol *vol, struct dir *dir)
{
    int ret;
    cnid_t saved_did;

    /* Defensive NULL checks - return error instead of asserting */
    if (vol == NULL || dir == NULL) {
        LOG(log_error, logtype_afpd, "movecwd: NULL parameter (vol:%p, dir:%p)",
            (void *)vol, (void *)dir);
        afp_errno = AFPERR_PARAM;
        /* Callers read errno right after this returns */
        errno = EINVAL;
        return -1;
    }

    LOG(log_maxdebug, logtype_afpd, "movecwd: from: curdir:\"%s\", cwd:\"%s\"",
        (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "INVALID",
        getcwdpath());

    if (dir->d_did == DIRDID_ROOT_PARENT) {
        curdir = &rootParent;
        return 0;
    }

    /* a file entry, which a request names by its CNID, is no directory */
    if (dir->d_flags & DIRF_ISFILE) {
        afp_errno = AFPERR_NOOBJ;
        errno = ENOTDIR;
        return -1;
    }

    /* Save DID before dir_remove() frees dir (if dir stale) */
    saved_did = dir->d_did;
    LOG(log_debug, logtype_afpd, "movecwd(to: did: %u, \"%s\")",
        ntohl(dir->d_did), dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");

    if ((ret = ochdir_vol(cfrombstr(dir->d_fullpath), vol)) != 0) {
        /* The CNID lookups and chdirs in the self-heal below overwrite errno,
         * while the reply must reflect why this chdir failed */
        int chdir_errno = errno;
        /* the self-heal's lookup left open whether the directory exists */
        bool keep_lookup_error = false;
        /* Failed to change directory */
        LOG(log_debug, logtype_afpd, "movecwd(\"%s\"): %s",
            dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)", strerror(errno));

        /* Self-heal stale dircache entries when chdir fails */
        if (ret != 1 && (chdir_errno == ENOENT || chdir_errno == ENOTDIR)) {
            LOG(log_debug, logtype_afpd,
                "movecwd: stale dircache entry, cleaning and retrying via CNID");
            dir_remove_tree(vol, dir, 0);  /* Self-healing cleanup */

            /* Retry via CNID with strict validation */
            if ((dir = dirlookup_strict(vol, saved_did)) != NULL) {
                LOG(log_debug, logtype_afpd,
                    "movecwd: dirlookup_strict returned validated path \"%s\", attempting chdir",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)");

                /* a folder may have taken the file's name since the lookup */
                if (dir->d_flags & DIRF_ISFILE) {
                    ret = -1;
                    errno = ENOTDIR;
                } else {
                    ret = ochdir_vol(cfrombstr(dir->d_fullpath), vol);
                }

                if (ret == 0) {
                    curdir = dir;
                    LOG(log_debug, logtype_afpd,
                        "movecwd: self-healing SUCCESS to did:%u", ntohl(saved_did));
                    return 0;
                }

                chdir_errno = errno;
                LOG(log_info, logtype_afpd,
                    "movecwd: CNID retry chdir to \"%s\" (did:%u) failed: %s",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(null)",
                    ntohl(saved_did), strerror(chdir_errno));
            } else {
                keep_lookup_error = lookup_inconclusive(afp_errno);
                LOG(log_debug, logtype_afpd,
                    "movecwd: dirlookup_strict returned NULL for did:%u (%s)",
                    ntohl(saved_did), AfpErr2name(afp_errno));
            }

            /* Special movecwd requirement: sync process CWD with curdir pointer.
             * If curdir is at fallback, attempt to sync process CWD. */
            if (curdir && curdir->d_fullpath && curdir != &rootParent &&
                    ochdir_vol(cfrombstr(curdir->d_fullpath), vol) == 0) {
                LOG(log_debug, logtype_afpd,
                    "movecwd: synced process CWD to curdir fallback");
            }
        }

        if (ret == 1) {
            /* path is a symlink, crosses a device boundary, or getcwd failed */
            afp_errno = AFPERR_BADTYPE;
            cwd_back_to_root(vol);
            errno = chdir_errno;
            return -1;
        }

        /* callers switch on errno, which has no arm for the CNID_ERR_*
         * values the self-heal may have left there */
        if (keep_lookup_error) {
            errno = afp_errno == AFPERR_ACCESS ? EACCES : EIO;
            return -1;
        }

        switch (chdir_errno) {
        case EACCES:
        case EPERM:
            afp_errno = AFPERR_ACCESS;
            break;

        default:
            afp_errno = AFPERR_NOOBJ;
        }

        errno = chdir_errno;
        return -1;
    }

    curdir = dir;
    return 0;
}

/*!
 * @brief The AFP rights an open mode asks for
 *
 * @param[in] mode  OPENACC_RD, OPENACC_WR, or both
 * @returns AR_UREAD for OPENACC_RD, AR_UWRITE for OPENACC_WR
 */
static uint8_t openacc_rights(int mode)
{
    return ((mode & OPENACC_RD) ? AR_UREAD : 0)
           | ((mode & OPENACC_WR) ? AR_UWRITE : 0);
}

/*!
 * @brief Whether the user may read or write in the parent directory of path
 *
 * The test uses the AFP access rights of the parent directory instead of the
 * file permissions. Unix permissions cannot express the inherited protection
 * modes of AFP, and a user other than the owner cannot change them while
 * moving the file.
 *
 * @param[in] obj   session object
 * @param[in] vol   volume of path
 * @param[in] path  file whose parent directory to test
 * @param[in] mode  OPENACC_RD, OPENACC_WR, or both
 * @returns 0 when the rights allow mode, -1 otherwise
 */
int check_access(const AFPObj *obj, struct vol *vol, char *path, int mode)
{
    const uint8_t rights = openacc_rights(mode);
    struct stat st;
    char *p = ad_dir(path);

    if (!p) {
        return -1;
    }

    if (!rights) {
        return 0;
    }

    if (ostat(p, &st, vol_syml_opt(vol)) != 0) {
        return -1;
    }

    return accessmode_has(obj, vol, p, &st, rights) ? 0 : -1;
}

/*!
 * @brief Whether the user may read or write path, from its AFP access rights
 *
 * @param[in] obj   session object
 * @param[in] vol   volume of path
 * @param[in] path  file with its stat filled in
 * @param[in] mode  OPENACC_RD, OPENACC_WR, or both
 * @returns 0 when the rights allow mode, -1 otherwise
 */
int file_access(const AFPObj *obj, struct vol *vol, struct path *path, int mode)
{
    if (!accessmode_has(obj, vol, path->u_name, &path->st,
                        openacc_rights(mode))) {
        LOG(log_debug, logtype_afpd, "file_access(\"%s\"): access denied",
            path->u_name);
        return -1;
    }

    return 0;
}

static struct offcnt_stats offcnt_stat;

/*!
 * @brief Copy the session's offspring count statistics
 *
 * @param[out] out  receives the counters
 */
void offcnt_stats_get(struct offcnt_stats *out)
{
    *out = offcnt_stat;
}

/*!
 * @brief Log the session's offspring count statistics
 *
 * @param[in] username  the session's user
 */
void offcnt_log_stats(const char *username)
{
    unsigned long long walked = offcnt_stat.first + offcnt_stat.older
                                + offcnt_stat.confirmed + offcnt_stat.changed;
    LOG(log_info, logtype_afpd,
        "dircache statistics (offcnt): (user: %s) requests: %llu, "
        "cached: %llu, walked: %llu (first: %llu, older: %llu, "
        "confirmed: %llu, changed: %llu), failed: %llu, entries: %llu",
        username, offcnt_stat.requests, offcnt_stat.cached, walked,
        offcnt_stat.first, offcnt_stat.older, offcnt_stat.confirmed,
        offcnt_stat.changed, offcnt_stat.failed, offcnt_stat.entries);
}

/*!
 * @brief Bring a dircache entry to a stat taken from disk
 *
 * The refresh's CNID calls leave their answer in errno, which tells a
 * database that could not answer from one that holds no row for the object.
 *
 * @param[in]     vol  the volume
 * @param[in,out] dir  the entry
 * @param[in]     st   the stat taken from disk at the entry's path
 * @returns AFP_OK; AFPERR_MISC where the entry, which kept its DID, lacks
 *          the stat because the database could not answer, which a retry can
 *          change; else AFPERR_NOOBJ when the entry does not hold the stat
 *          under its DID: the DID the caller's request named has no object it
 *          can use
 */
int dir_stat_refresh(const struct vol *vol, struct dir *dir, struct stat *st)
{
    errno = 0;

    if (dir_takes_stat(vol, dir, st)) {
        return AFP_OK;
    }

    return dir->d_did != CNID_INVALID && CNID_ERRNO_IS_BACKEND_FAILURE()
           ? AFPERR_MISC : AFPERR_NOOBJ;
}

/*!
 * @brief Cache the offspring count of a directory together with its ctime
 *
 * The callers have brought the entry to the stat, so the count and the
 * entry agree on the ctime. The cached count stays valid while the
 * directory ctime matches. The call also clears DIRF_CNID, because a plain
 * count does not prove that the CNID database holds every entry.
 *
 * @param[in,out] dir    directory to update
 * @param[in]     st     fresh stat of the directory
 * @param[in]     count  number of visible entries
 */
void setdiroffcnt(struct dir *dir, const struct stat *st, uint32_t count)
{
    dir->d_offcnt = count;
    dir->d_ctime = st->st_ctime;
    dir->d_flags &= ~DIRF_CNID;
}

/*!
 * @brief Serve a folder's offspring count, walking it when the count is stale
 *
 * @param[in]     vol    the volume
 * @param[in,out] dir    the folder's dircache entry, holding the count
 * @param[in]     st     the stat the request holds for the folder
 * @param[in]     upath  the folder's path relative to the working directory
 * @returns the count capped at 0xffff, or 0 when the folder cannot be read
 */
static uint16_t offcnt_serve(const struct vol *vol, struct dir *dir,
                             struct stat *st, char *upath)
{
    offcnt_stat.requests++;

    if (diroffcnt(dir, st)) {
        offcnt_stat.cached++;
    } else {
        int count = for_each_dirent(vol, upath, NULL, NULL);

        if (count < 0) {
            offcnt_stat.failed++;
            return 0;
        }

        if (dir->d_ctime == 0) {
            offcnt_stat.first++;
        } else if (st->st_ctime < dir->d_ctime) {
            offcnt_stat.older++;
        } else if (dir->d_offcnt == (uint32_t)count) {
            offcnt_stat.confirmed++;
        } else {
            offcnt_stat.changed++;
        }

        offcnt_stat.entries += count;
        setdiroffcnt(dir, st, count);
    }

    return (uint16_t)MIN(dir->d_offcnt, 0xffff);
}


/*!
 * @brief Whether the last CNID reenumeration of dir is still current
 *
 * The file ID resolver registers every entry of a directory with the CNID
 * database and then sets DIRF_CNID. That work stays current while the
 * directory ctime matches.
 *
 * @param[in] dir  directory with a cached offspring count
 * @param[in] st   fresh stat of the directory
 * @returns nonzero when the ctime matches and dir carries DIRF_CNID, 0
 *          otherwise
 */
int dirreenumerate(struct dir *dir, struct stat *st)
{
    return st->st_ctime == dir->d_ctime && (dir->d_flags & DIRF_CNID);
}

/*!
 * @brief Pack the directory parameters that bitmap selects into buf
 *
 * Callers pass "." with curdir, or, from enumerate, the name of dir inside
 * curdir. The parameters follow the bit order of the AFP directory bitmap.
 * Attributes, dates, and Finder info come from the AppleDouble metadata when
 * it opens. Dot files can get the invisible flag, and the volume root can get
 * the custom icon flag of the virtual icon.
 *
 * The offspring count reuses the cached value while the ctime matches and
 * scans the directory otherwise. Name fields carry offsets, and the names
 * follow the fixed fields. A request with DIRPBIT_PDINFO before AFP 3.0 comes
 * from a ProDOS client and gets dates in local time.
 *
 * @param[in]  obj     session object
 * @param[in]  vol     volume of the directory
 * @param[in]  bitmap  AFP directory bitmap, DIRPBIT_* bits
 * @param[in]  s_path  path of the directory, with its stat
 * @param[in]  dir     dircache entry of the directory
 * @param[out] buf     reply buffer receiving the parameters
 * @param[out] buflen  receives the bytes written
 * @returns AFP_OK, AFPERR_NOOBJ when the DID names no folder at the path,
 *          AFPERR_MISC when the database could not answer for the folder
 *          there, or AFPERR_BITMAP for an unknown bit
 */
int getdirparams(const AFPObj *obj,
                 const struct vol *vol,
                 uint16_t bitmap, struct path *s_path,
                 struct dir *dir,
                 char *buf, size_t *buflen)
{
    struct maccess  ma;
    struct adouble  ad;
    char        *data, *l_nameoff = NULL, *utf_nameoff = NULL;
    char        *ade = NULL;
    int         bit = 0, ad_available = 0;
    uint32_t           aint;
    uint16_t       ashort;
    cnid_t              pdid;
    struct stat *st = &s_path->st;
    char *upath = s_path->u_name;
    char *uname = cfrombstr(dir->d_u_name);
    char *lname_end;
    int                 timeoffset = 0;

    if (s_path->st_errno == 0) {
        /* a valid stat: the entry follows it before the AppleDouble lookup
         * and the count store; else the DID names no folder at the path,
         * or the database could not answer for the folder there */
        const int err = dir_stat_refresh(vol, dir, st);

        if (err != AFP_OK) {
            return err;
        }
    }

    if (bitmap & DIRPBITS_AD) {
        ad_init(&ad, vol);

        if (!ad_metadata_cached(upath, ADFLAGS_DIR, &ad, vol, dir, false,
                                (s_path->st_errno == 0) ? &s_path->st : NULL)) {
            ad_available = 1;
            /* The ad_metadata_cached function handles ad_close() internally. */
        }
    }

    pdid = dir->d_pdid;
    data = buf;

    /* If this is a ProDOS client, adjust date-time values to match local time */
    if (obj->afp_version < 30 && (bitmap & 1 << DIRPBIT_PDINFO)) {
        timeoffset = 1;
    }

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case DIRPBIT_ATTR :
            if (ad_available) {
                ad_getattr(&ad, &ashort);
            } else if (invisible_dots(vol, cfrombstr(dir->d_u_name))) {
                ashort = htons(ATTRBIT_INVISIBLE);
            } else {
                ashort = 0;
            }

            ashort &= ~htons(vol->v_ignattr);
            memcpy(data, &ashort, sizeof(ashort));
            data += sizeof(ashort);
            break;

        case DIRPBIT_PDID :
            memcpy(data, &pdid, sizeof(pdid));
            data += sizeof(pdid);
            LOG(log_debug, logtype_afpd, "metadata('%s'):     Parent DID: %u",
                s_path->u_name, ntohl(pdid));
            break;

        case DIRPBIT_CDATE :
            if (!ad_available || (ad_getdate(&ad, AD_DATE_CREATE, &aint) < 0)) {
                aint = AD_DATE_FROM_UNIX(st->st_mtime);
            }

            if (timeoffset == 1) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case DIRPBIT_MDATE :
            aint = AD_DATE_FROM_UNIX(st->st_mtime);

            if (timeoffset == 1) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case DIRPBIT_BDATE :
            if (!ad_available || (ad_getdate(&ad, AD_DATE_BACKUP, &aint) < 0)) {
                aint = AD_DATE_START;
            }

            if (timeoffset == 1 && aint != AD_DATE_START) {
                set_utc_offset(&aint, TO_LOCALTIME);
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case DIRPBIT_FINFO :
            if (ad_available && (ade = ad_entry(&ad, ADEID_FINDERI)) != NULL) {
                memcpy(data, ade, 32);
            } else { /* no appledouble */
                memset(data, 0, 32);

                /* dot files are by default visible */
                if (invisible_dots(vol, cfrombstr(dir->d_u_name))) {
                    ashort = htons(FINDERINFO_INVISIBLE);
                    memcpy(data + FINDERINFO_FRFLAGOFF, &ashort, sizeof(ashort));
                }
            }

            /* Set hasCustomIcon on volume root when virtual icon is enabled */
            if (dir->d_did == DIRDID_ROOT
                    && virtual_icon_enabled(vol) && !real_icon_exists(vol)) {
                memcpy(&ashort, data + FINDERINFO_FRFLAGOFF, sizeof(ashort));
                ashort |= htons(FINDERINFO_HASCUSTOMICON);
                memcpy(data + FINDERINFO_FRFLAGOFF, &ashort, sizeof(ashort));
            }

            data += 32;
            break;

        case DIRPBIT_LNAME :

            /* root of parent can have a null name */
            if (dir->d_m_name) {
                l_nameoff = data;
            } else {
                memset(data, 0, sizeof(uint16_t));
            }

            data += sizeof(uint16_t);
            break;

        case DIRPBIT_SNAME :
            memset(data, 0, sizeof(uint16_t));
            data += sizeof(uint16_t);
            break;

        case DIRPBIT_DID :
            memcpy(data, &dir->d_did, sizeof(aint));
            data += sizeof(aint);
            LOG(log_debug, logtype_afpd, "metadata('%s'):            DID: %u",
                s_path->u_name, ntohl(dir->d_did));
            break;

        case DIRPBIT_OFFCNT :
            ashort = offcnt_serve(vol, dir, st, upath);

            /* Account for virtual Icon\r file in volume root offspring count */
            if (dir->d_did == DIRDID_ROOT && virtual_icon_enabled(vol)
                    && !real_icon_exists(vol) && ashort < 0xffff) {
                ashort++;
            }

            ashort = htons(ashort);
            memcpy(data, &ashort, sizeof(ashort));
            data += sizeof(ashort);
            break;

        case DIRPBIT_UID :
            aint = htonl(st->st_uid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case DIRPBIT_GID :
            aint = htonl(st->st_gid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case DIRPBIT_ACCESS :
            accessmode(obj, vol, upath, &ma, dir, st);
            *data++ = ma.ma_user;
            *data++ = ma.ma_world;
            *data++ = ma.ma_group;
            *data++ = ma.ma_owner;
            break;

        /* Client has requested the ProDOS information block.
           Just pass back the same basic block for all
           directories. <shirsch@ibm.net> */
        case DIRPBIT_PDINFO :
            if (obj->afp_version >= 30) {
                /* UTF8 name */
                /* root of parent can have a null name */
                if (dir->d_m_name) {
                    utf_nameoff = data;
                } else {
                    memset(data, 0, sizeof(uint16_t));
                }

                data += sizeof(uint16_t);
                aint = 0;
                memcpy(data, &aint, sizeof(aint));
                data += sizeof(aint);
            } else {
                /* ProDOS Info Block */
                *data++ = 0x0f;
                *data++ = 0;
                ashort = htons(0x0002);
                memcpy(data, &ashort, sizeof(ashort));
                data += sizeof(ashort);
                memset(data, 0, sizeof(ashort));
                data += sizeof(ashort);
            }

            break;

        case DIRPBIT_UNIXPR :
            /* accessmode may change st_mode with ACLs */
            accessmode(obj, vol, upath, &ma, dir, st);
            aint = htonl(st->st_uid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            aint = htonl(st->st_gid);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            aint = st->st_mode;
            /* Remove SGID, OSX doesn't like it ... */
            aint = htonl(aint & ~S_ISGID);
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

        if (dir->d_did == DIRDID_ROOT && utf8_encoding(vol->v_obj)
                && (lname_end = set_vol_macname(vol, data)) != NULL) {
            /* the volume's Mac name, as FPGetVolParms sends it, not the
             * shared directory's; an AFP 2 root entry holds it already */
            data = lname_end;
        } else {
            data = set_name(vol, data, cfrombstr(dir->d_m_name), uname,
                            dir->d_did, false);
        }
    }

    if (utf_nameoff) {
        ashort = htons(data - buf);
        memcpy(utf_nameoff, &ashort, sizeof(ashort));
        data = set_name(vol, data, cfrombstr(dir->d_m_name), uname, dir->d_did,
                        true);
    }

    *buflen = data - buf;
    return AFP_OK;
}

/*!
 * @brief AFP error for a path that cname could not resolve to the expected
 * directory
 *
 * A directory yields afp_errno, the reason cname could not enter it. A path
 * whose stat failed yields error. A path that names a file yields
 * AFPERR_BADTYPE.
 *
 * @param[in] path   path result from cname
 * @param[in] error  AFP error for a missing object
 * @returns afp_errno, error, or AFPERR_BADTYPE
 */
int path_error(struct path *path, int error)
{
    /* - a dir with access error
     * - no error it's a file
     * - file not found
     */
    if (path_isadir(path)) {
        return afp_errno;
    }

    if (path->st_valid && path->st_errno) {
        return error;
    }

    return AFPERR_BADTYPE;
}

/*!
 * @brief FPSetDirParms: set the parameters of a directory
 *
 * A path that cname could not enter fails with the path_error result. Only
 * AFPERR_ACCESS lets the call proceed, so a client can restore the permissions
 * of a directory it cannot enter. The parameters start at the next even offset
 * of the request. The setdirparams call applies them, and success updates the
 * volume modification time.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_VLOCK for a read-only volume, AFPERR_PARAM, or
 *          another AFPERR_* code
 */
int afp_setdirparams(AFPObj *obj, char *ibuf, size_t ibuflen _U_,
                     char *rbuf _U_, size_t *rbuflen)
{
    struct vol  *vol;
    struct dir  *dir;
    struct path *path;
    uint16_t   vid, bitmap;
    uint32_t   did;
    int     rc;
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
    ibuf += sizeof(int);

    if (NULL == (dir = dirlookup_strict(vol, did))) {
        return afp_errno;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if (NULL == (path = cname(vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_NOOBJ);
    }

    if (*path->m_name != '\0') {
        rc = path_error(path, AFPERR_NOOBJ);

        /* maybe we are trying to set perms back */
        if (rc != AFPERR_ACCESS) {
            return rc;
        }
    }

    /*
     * If ibuf is odd, make it even.
     */
    if ((intptr_t)ibuf & 1) {
        ibuf++;
    }

    if (AFP_OK == (rc = setdirparams(vol, path, bitmap, ibuf))) {
        setvoltime(obj, vol);
    }

    return rc;
}

/*!
 * @brief Set a directory's parameters from an FPSetDirParms bitmap and buffer
 *
 * The directory arrives in canonical form: path->u_name is empty and
 * path->d_dir names it.
 *
 * @param[in] vol       volume the directory belongs to
 * @param[in] path      directory in canonical form
 * @param[in] d_bitmap  FPSetDirParms bitmap of the parameters present in buf
 * @param[in] buf       parameter values, in bitmap order
 * @returns AFP_OK, or the AFPERR_* code of the parameter that failed
 */
int setdirparams(struct vol *vol, struct path *path, uint16_t d_bitmap,
                 char *buf)
{
    struct maccess  ma;
    struct adouble  ad;
    struct utimbuf      ut;
    struct timeval      tv;
    char                *upath;
    char                *ade = NULL;
    struct dir          *dir;
    int         bit, isad = 0;
    uint32_t                 cdate, bdate;
    int                 owner, group;
    uint16_t       ashort, bshort, oshort;
    int                 err = AFP_OK;
    int                 change_mdate = 0;
    int                 change_parent_mdate = 0;
    uint32_t                 newdate = 0;
    uint16_t           bitmap = d_bitmap;
    uint8_t              finder_buf[32];
    uint32_t       upriv;
    mode_t              mpriv = 0;
    int                 timeoffset = 0;
    bool                set_upriv = false, set_maccess = false;
    LOG(log_debug, logtype_afpd, "setdirparams(\"%s\", bitmap: %02x)", path->u_name,
        bitmap);
    bit = 0;
    upath = path->u_name;
    dir   = path->d_dir;

    /* If this is a ProDOS client, adjust date-time values to match UTC time */
    if (vol->v_obj->afp_version < 30 && (bitmap & 1 << DIRPBIT_PDINFO)) {
        timeoffset = 1;
    }

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case DIRPBIT_ATTR :
            change_mdate = 1;
            memcpy(&ashort, buf, sizeof(ashort));
            buf += sizeof(ashort);
            break;

        case DIRPBIT_CDATE :
            change_mdate = 1;
            memcpy(&cdate, buf, sizeof(cdate));
            buf += sizeof(cdate);

            if (timeoffset == 1) {
                set_utc_offset(&cdate, TO_UTC);
            }

            break;

        case DIRPBIT_MDATE :
            memcpy(&newdate, buf, sizeof(newdate));
            buf += sizeof(newdate);

            if (timeoffset == 1) {
                set_utc_offset(&newdate, TO_UTC);
            }

            break;

        case DIRPBIT_BDATE :
            change_mdate = 1;
            memcpy(&bdate, buf, sizeof(bdate));
            buf += sizeof(bdate);

            if (timeoffset == 1 && bdate != AD_DATE_START) {
                set_utc_offset(&bdate, TO_UTC);
            }

            break;

        case DIRPBIT_FINFO :
            change_mdate = 1;
            memcpy(finder_buf, buf, 32);
            buf += 32;
            break;

        case DIRPBIT_UID :
            /* What kind of loser mounts as root? */
            memcpy(&owner, buf, sizeof(owner));
            buf += sizeof(owner);
            break;

        case DIRPBIT_GID :
            memcpy(&group, buf, sizeof(group));
            buf += sizeof(group);
            break;

        case DIRPBIT_ACCESS :
            set_maccess = true;
            change_mdate = 1;
            ma.ma_user = *buf++;
            ma.ma_world = *buf++;
            ma.ma_group = *buf++;
            ma.ma_owner = *buf++;
            mpriv = mtoumode(&ma) | vol_dperm(vol);
            break;

        /* Ignore what the client thinks we should do to the
           ProDOS information block.  Skip over the data and
           report nothing amiss. <shirsch@ibm.net> */
        case DIRPBIT_PDINFO :
            if (vol->v_obj->afp_version < 30) {
                buf += 6;
            } else {
                err = AFPERR_BITMAP;
                bitmap = 0;
            }

            break;

        case DIRPBIT_UNIXPR :
            if (vol_unix_priv(vol)) {
                set_upriv = true;
                /* Read owner/group from buffer - used later by setdeskowner/setdirowner */
                memcpy(&owner, buf, sizeof(owner));
                buf += sizeof(owner);
                memcpy(&group, buf, sizeof(group));
                buf += sizeof(group);
                change_mdate = 1;
                memcpy(&upriv, buf, sizeof(upriv));
                buf += sizeof(upriv);
                upriv = ntohl(upriv) | vol_dperm(vol);
                break;
            }

        /* fall through */
        default :
            err = AFPERR_BITMAP;
            bitmap = 0;
            break;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

    if (d_bitmap & ((1 << DIRPBIT_ATTR) | (1 << DIRPBIT_CDATE) |
                    (1 << DIRPBIT_BDATE) | (1 << DIRPBIT_FINFO))) {
        ad_init(&ad, vol);

        if (ad_open(&ad, upath, ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_CREATE |
                    ADFLAGS_RDWR, 0777) != 0) {
            LOG(log_debug, logtype_afpd, "setdirparams(\"%s\", bitmap: %02x): need adouble",
                path->u_name, d_bitmap);
            return AFPERR_ACCESS;
        }

        if (ad_get_MD_flags(&ad) & O_CREAT) {
            ad_setname(&ad, cfrombstr(curdir->d_m_name));
        }

        isad = 1;
    }

    bit = 0;
    bitmap = d_bitmap;

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case DIRPBIT_ATTR :
            if (isad) {
                ad_getattr(&ad, &bshort);
                oshort = bshort;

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

                ad_setattr(&ad, bshort);
            }

            break;

        case DIRPBIT_CDATE :
            if (isad) {
                ad_setdate(&ad, AD_DATE_CREATE, cdate);
            }

            break;

        case DIRPBIT_MDATE :
            break;

        case DIRPBIT_BDATE :
            if (isad) {
                ad_setdate(&ad, AD_DATE_BACKUP, bdate);
            }

            break;

        case DIRPBIT_FINFO :
            if (isad && (ade = ad_entry(&ad, ADEID_FINDERI)) != NULL) {
                /* Fixes #2802236 */
                uint16_t fflags;
                memcpy(&fflags, finder_buf + FINDERINFO_FRFLAGOFF, sizeof(uint16_t));
                fflags &= htons(~FINDERINFO_ISHARED);
                memcpy(finder_buf + FINDERINFO_FRFLAGOFF, &fflags, sizeof(uint16_t));

                /* #2802236 end */

                if (dir->d_did == DIRDID_ROOT) {
                    /*
                     * Alright, we admit it, this is *really* sick!
                     * The 4 bytes that we don't copy, when we're dealing
                     * with the root of a volume, are the directory's
                     * location information. This eliminates that annoying
                     * behavior one sees when mounting above another mount
                     * point.
                     */
                    memcpy(ade, finder_buf, 10);
                    memcpy(ade + 14, finder_buf + 14, 18);
                } else {
                    memcpy(ade, finder_buf, 32);
                }
            }

            break;

        /* What kind of loser mounts as root? */
        case DIRPBIT_UID :
            if ((dir->d_did == DIRDID_ROOT) &&
                    (setdeskowner(vol, ntohl(owner), -1) < 0)) {
                err = set_dir_errors(path, "setdeskowner", errno);

                if (isad && err == AFPERR_PARAM) {
                    err = AFP_OK; /* ??? */
                } else {
                    goto setdirparam_done;
                }
            }

            if (setdirowner(vol, upath, ntohl(owner), -1) < 0) {
                err = set_dir_errors(path, "setdirowner", errno);
                goto setdirparam_done;
            }

            break;

        case DIRPBIT_GID :
            if (dir->d_did == DIRDID_ROOT) {
                setdeskowner(vol, -1, ntohl(group));
            }

            if (setdirowner(vol, upath, -1, ntohl(group)) < 0) {
                err = set_dir_errors(path, "setdirowner", errno);
                goto setdirparam_done;
            }

            break;

        case DIRPBIT_ACCESS :
            break;

        case DIRPBIT_PDINFO :
            if (vol->v_obj->afp_version >= 30) {
                err = AFPERR_BITMAP;
                goto setdirparam_done;
            }

            break;

        case DIRPBIT_UNIXPR :
            if (!vol_unix_priv(vol)) {
                err = AFPERR_BITMAP;
                goto setdirparam_done;
            }

            break;

        default :
            err = AFPERR_BITMAP;
            goto setdirparam_done;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

setdirparam_done:

    if (change_mdate && newdate == 0 && gettimeofday(&tv, NULL) == 0) {
        newdate = AD_DATE_FROM_UNIX(tv.tv_sec);
    }

    if (newdate) {
        if (isad) {
            ad_setdate(&ad, AD_DATE_MODIFY, newdate);
        }

        /* the root's mtime is the volume's change mark, so a date bound for
         * the root, a client's or a child's parent date, marks the volume */
        if (upath && (dir != NULL ? dir : curdir)->d_did == DIRDID_ROOT) {
            setvoltime(vol->v_obj, vol);
        } else if (upath) {
            ut.actime = ut.modtime = AD_DATE_TO_UNIX(newdate);
            utime(upath, &ut);
        }
    }

    if (isad) {
        if (path->st_valid && !path->st_errno) {
            struct stat *st = &path->st;

            if (dir && dir->d_pdid) {
                ad_setid(&ad, st->st_dev, st->st_ino,  dir->d_did, dir->d_pdid, vol->v_stamp);
            }
        }

        if (ad_flush(&ad) != 0) {
            switch (errno) {
            case EACCES:
                err = AFPERR_ACCESS;
                break;

            default:
                err = AFPERR_MISC;
                break;
            }
        }

        /* Refresh AD cache after writing metadata (before close) */
        {
            struct stat post_st;

            if (dir && ostat(upath, &post_st, 0) == 0) {
                dir_modify(vol, dir, &(struct dir_modify_args) {
                    .flags = DCMOD_STAT | DCMOD_AD,
                    .st = &post_st,
                    .adp = &ad,
                });
            }
        }
        ad_close(&ad, ADFLAGS_HF);

        /* Send hint to afpd siblings — dir AD metadata changed (FinderInfo, dates) */
        if (dir && dir->d_did != CNID_INVALID) {
            ipc_send_cache_hint(AFPobj, vol->v_vid, dir->d_did, CACHE_HINT_REFRESH);
        }
    }

    if (err == AFP_OK) {
        if (set_maccess == true) {
            if (dir->d_did == DIRDID_ROOT) {
                setdeskmode(vol, mpriv);

                if (!dir_rx_set(mpriv)) {
                    /* we can't remove read and search for owner on volume root */
                    err = AFPERR_ACCESS;
                    goto setprivdone;
                }
            }

            if (setdirunixmode(vol, upath, mpriv) < 0) {
                LOG(log_info, logtype_afpd, "setdirparams(\"%s\"): setdirunixmode: %s",
                    fullpathname(upath), strerror(errno));
                err = set_dir_errors(path, "setdirmode", errno);
            }
        }

        if ((set_upriv == true) && vol_unix_priv(vol)) {
            if (dir->d_did == DIRDID_ROOT) {
                if (!dir_rx_set(upriv)) {
                    /* we can't remove read and search for owner on volume root */
                    err = AFPERR_ACCESS;
                    goto setprivdone;
                }

                setdeskowner(vol, -1, ntohl(group));
                setdeskmode(vol, upriv);
            }

            if (setdirowner(vol, upath, -1, ntohl(group)) < 0) {
                LOG(log_info, logtype_afpd, "setdirparams(\"%s\"): setdirowner: %s",
                    fullpathname(upath), strerror(errno));
                err = set_dir_errors(path, "setdirowner", errno);
                goto setprivdone;
            }

            if (setdirunixmode(vol, upath, upriv) < 0) {
                LOG(log_info, logtype_afpd, "setdirparams(\"%s\"): setdirunixmode: %s",
                    fullpathname(upath), strerror(errno));
                err = set_dir_errors(path, "setdirunixmode", errno);
            }
        }

        /* Send hint to afpd siblings — dir permissions changed (chmod/chown) */
        if ((set_maccess || set_upriv) && dir && dir->d_did != CNID_INVALID) {
            ipc_send_cache_hint(AFPobj, vol->v_vid, dir->d_did, CACHE_HINT_REFRESH);
        }

        /* Update dircache stat fields after permission changes (mode/uid/gid/ctime) */
        if ((set_maccess || set_upriv) && dir) {
            struct stat st;

            if (ostat(upath, &st, vol_syml_opt(vol)) == 0) {
                dir_modify(vol, dir, &(struct dir_modify_args) {
                    .flags = DCMOD_STAT,
                    .st = &st,
                });

                /* Recalculate rights cache based on new permissions */
                if (dir == curdir) {
                    dir->d_rights_cache = 0xffffffff;
                    extern AFPObj *AFPobj;
                    AFP_ASSERT(AFPobj);
                    struct maccess fresh_ma;
                    accessmode(AFPobj, vol, upath, &fresh_ma, dir, &st);
                }
            }
        }
    }

setprivdone:

    if (change_parent_mdate && dir && dir->d_did != DIRDID_ROOT
            && gettimeofday(&tv, NULL) == 0) {
        if (movecwd(vol, dirlookup(vol, dir->d_pdid)) == 0) {
            newdate = AD_DATE_FROM_UNIX(tv.tv_sec);
            /* be careful with bitmap because now dir is null */
            bitmap = 1 << DIRPBIT_MDATE;
            setdirparams(vol, &Cur_Path, bitmap, (char *)&newdate);
            /* should we reset curdir ?*/
        }
    }

    return err;
}

/*!
 * @brief FPSyncDir: flush a directory and its AppleDouble metadata to stable
 * storage
 *
 * The volume root, DID 2, triggers a full sync, because clients send the
 * command to flush an entire volume. Any other directory gets an fsync of
 * itself where dirfd exists, and of the metadata file that vol->ad_path names
 * for it. A missing metadata file fails with AFPERR_NOOBJ.
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_NOOBJ, AFPERR_ACCESS, or AFPERR_PARAM
 */
int afp_syncdir(AFPObj *obj _U_, char *ibuf, size_t ibuflen _U_, char *rbuf _U_,
                size_t *rbuflen)
{
#ifdef HAVE_DIRFD
    DIR                  *dp;
#endif
    int                  dfd;
    struct vol           *vol;
    struct dir           *dir;
    uint32_t            did;
    uint16_t            vid;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_NOOBJ;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    /*
     * Here's the deal:
     * if it's CNID 2 our only choice to meet the specs is call sync.
     * For any other CNID just sync that dir. To my knowledge the
     * intended use of FPSyncDir is to sync the volume so all we're
     * ever going to see here is probably CNID 2. Anyway, we' prepared.
     */

    if (ntohl(did) == 2) {
        sync();
    } else {
        if (NULL == (dir = dirlookup(vol, did))) {
            return afp_errno;
        }

        if (movecwd(vol, dir) < 0) {
            return AFPERR_NOOBJ;
        }

        /*
         * Assuming only OSens that have dirfd also may require fsyncing directories
         * in order to flush metadata e.g. Linux.
         */
#ifdef HAVE_DIRFD

        if (NULL == (dp = opendir("."))) {
            switch (errno) {
            case ENOENT :
                return AFPERR_NOOBJ;

            case EACCES :
                return AFPERR_ACCESS;

            default :
                return AFPERR_PARAM;
            }
        }

        LOG(log_debug, logtype_afpd, "afp_syncdir: dir: '%s'",
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
        dfd = dirfd(dp);

        if (fsync(dfd) < 0)
            LOG(log_error, logtype_afpd, "afp_syncdir(%s):  %s",
                dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)", strerror(errno));

        /* closes dfd too */
        closedir(dp);
#endif

        if (-1 == (dfd = open(vol->ad_path(".", ADFLAGS_DIR), O_RDWR))) {
            switch (errno) {
            case ENOENT:
                return AFPERR_NOOBJ;

            case EACCES:
                return AFPERR_ACCESS;

            default:
                return AFPERR_PARAM;
            }
        }

        LOG(log_debug, logtype_afpd, "afp_syncdir: ad-file: '%s'",
            vol->ad_path(".", ADFLAGS_DIR));

        if (fsync(dfd) < 0)
            LOG(log_error, logtype_afpd, "afp_syncdir(%s): %s",
                dir->d_u_name ? vol->ad_path(cfrombstr(dir->d_u_name), ADFLAGS_DIR) : "(null)",
                strerror(errno));

        close(dfd);
    }

    return AFP_OK;
}

/*!
 * @brief FPCreateDir: create a directory and return its DID
 *
 * The request names the new directory relative to a parent DID, by a name
 * that check_newname() accepts, else the call fails with AFPERR_PARAM. The call
 * creates it with netatalk_mkdir, adds it to the dircache, and writes its
 * AppleDouble metadata with the Mac name and the CNID. FCE and Spotlight learn
 * about the new directory, and sibling afpd processes get a refresh hint for
 * the parent.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, receives the new DID
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_EXIST, AFPERR_VLOCK for a read-only volume,
 *          AFPERR_ACCESS when the metadata cannot open, or another AFPERR_*
 *          code
 */
int afp_createdir(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                  size_t *rbuflen)
{
    struct adouble  ad;
    struct vol      *vol;
    struct dir      *dir;
    char        *upath;
    struct path         *s_path;
    uint32_t       did;
    uint16_t       vid;
    int                 err;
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

    if (NULL == (dir = dirlookup_strict(vol, did))) {
        return afp_errno;
    }

    /* for concurrent access we need to be sure we are not in the
     * folder we want to create...
     */
    if (movecwd(vol, dir) < 0) {
        /* Return error set by movecwd() */
        return afp_errno;
    }

    /* Use movecwd's result (dir invalidated) */
    dir = curdir;

    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        return get_afp_errno(AFPERR_PARAM);
    }

    /* cname was able to move curdir to it! */
    if (*s_path->m_name == '\0') {
        return AFPERR_EXIST;
    }

    upath = s_path->u_name;

    if (check_newname(vol, upath) != AFP_OK) {
        return AFPERR_PARAM;
    }

    if (AFP_OK != (err = netatalk_mkdir(vol, upath))) {
        return err;
    }

    if (of_stat(vol, s_path) < 0) {
        return AFPERR_MISC;
    }

    curdir->d_offcnt++;

    if (!s_path->u_name) {
        LOG(log_error, logtype_afpd, "afp_createdir: s_path->u_name is NULL");
        return AFPERR_MISC;
    }

    size_t uname_len = strnlen(s_path->u_name, CNID_MAX_PATH_LEN);

    if ((dir = dir_add(vol, curdir, s_path, (int)uname_len)) == NULL) {
        return AFPERR_MISC;
    }

    if (movecwd(vol, dir) < 0) {
        return afp_errno;
    }

    /* movecwd() replaces a stale entry */
    dir = curdir;
    ad_init(&ad, vol);

    if (ad_open(&ad, ".", ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_CREATE | ADFLAGS_RDWR,
                0777) < 0)  {
        return AFPERR_ACCESS;
    }

    ad_setname(&ad, s_path->m_name);
    ad_setid(&ad, s_path->st.st_dev, s_path->st.st_ino, dir->d_did,
             dir->d_pdid, vol->v_stamp);
#ifdef WITH_FCE
    fce_register(obj, FCE_DIR_CREATE, bdata(curdir->d_fullpath), NULL);
#endif /* WITH_FCE */
#ifdef WITH_SPOTLIGHT
    sl_index_event(obj, vol, SL_INDEX_DIR_CREATE, bdata(curdir->d_fullpath), NULL);
#endif /* WITH_SPOTLIGHT */
    ad_flush(&ad);
    /* Eagerly populate AD cache for newly created directory */
    ad_store_to_cache(&ad, dir);
    ad_close(&ad, ADFLAGS_HF);
    /* Send hint to afpd siblings — parent dir ctime changed due to new dir creation */
    ipc_send_cache_hint(obj, vol->v_vid, curdir->d_did, CACHE_HINT_REFRESH);
    memcpy(rbuf, &dir->d_did, sizeof(uint32_t));
    *rbuflen = sizeof(uint32_t);
    setvoltime_entry(obj, vol, dir->d_pdid == DIRDID_ROOT);
    return AFP_OK;
}

/*!
 * @brief Rename a directory, or transfer its tree when the rename crosses
 * devices
 *
 * The caller validates the source and cleans the cache. EXDEV makes the call
 * duplicate the tree with copydir and delete the source with deletedir. The
 * VFS modules then follow the rename, and the AppleDouble metadata gets the
 * new Mac name.
 *
 * @param[in] vol        volume of the directory
 * @param[in] dirfd      directory that src is relative to, or -1 for the
 *                       working directory
 * @param[in] src        current Unix name, not a path
 * @param[in] dst        new Unix name, not a path, relative to the working
 *                       directory
 * @param[in] newparent  destination parent directory, the working directory
 * @param[in] newname    new Mac name
 * @returns AFP_OK, AFPERR_NOOBJ, AFPERR_ACCESS, AFPERR_VLOCK, AFPERR_CANTMOVE
 *          for a move into a subdirectory of itself, AFPERR_PARAM, or the error
 *          of copydir or deletedir
 */
int renamedir(struct vol *vol,
              int dirfd,
              char *src,
              char *dst,
              struct dir *newparent,
              char *newname)
{
    struct adouble  ad;
    int             err;

    /* Source validation and cache cleaning handled by moveandrename */
    if (unix_rename(dirfd, src, -1, dst) < 0) {
        switch (errno) {
        case ENOENT :
            return AFPERR_NOOBJ;

        case EACCES :
            return AFPERR_ACCESS;

        case EROFS:
            return AFPERR_VLOCK;

        case EINVAL:
            /* tried to move directory into a subdirectory of itself */
            return AFPERR_CANTMOVE;

        case EXDEV:
            /* this needs to copy and delete. bleah. that means we have
             * to deal with entire directory hierarchies. */
            tw_busy_tickle_on();

            if ((err = copydir(vol, newparent, dirfd, src, dst)) < 0) {
                deletedir(vol, -1, dst);
            } else {
                err = deletedir(vol, dirfd, src);
            }

            tw_busy_tickle_off();

            if (err < 0) {
                return err;
            }

            break;

        default:
            LOG(log_error, logtype_afpd,
                "renamedir(\"%s\" -> \"%s\"): unexpected errno %d: %s",
                src ? src : "(null)", dst ? dst : "(null)", errno, strerror(errno));
            return AFPERR_PARAM;
        }
    }

    vol->vfs->vfs_renamedir(vol, dirfd, src, dst);
    ad_init(&ad, vol);

    if (ad_open(&ad, dst, ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_RDWR) == 0) {
        ad_setname(&ad, newname);
        ad_flush(&ad);
        ad_close(&ad, ADFLAGS_HF);
    }

    return AFP_OK;
}

/*!
 * @brief Full path of name inside parent, for FCE and Spotlight events
 *
 * The path comes from the cached full path of parent. Without one, or when
 * the result would not fit buf, fullpathname builds the path from the working
 * directory, so an event path never ends clipped.
 *
 * @param[out] buf     buffer for the path
 * @param[in]  buflen  size of buf
 * @param[in]  parent  directory that holds name, or NULL
 * @param[in]  name    entry name
 * @returns buf, or the static buffer of fullpathname
 */
const char *dir_event_path(char *buf, size_t buflen,
                           const struct dir *parent,
                           const char *name)
{
    if (parent == NULL || parent->d_fullpath == NULL) {
        return fullpathname(name);
    }

    int len = snprintf(buf, buflen, "%s/%s",
                       cfrombstr(parent->d_fullpath), name);

    if (len < 0 || (size_t)len >= buflen) {
        /* Never emit a clipped event path; the getcwd-based builder
         * bounds against MAXPATHLEN, matching the kernel's own path
         * limit. */
        return fullpathname(name);
    }

    return buf;
}

/*!
 * @brief Delete the working directory, which must be empty
 *
 * The AppleDouble NODELETE attribute blocks the delete unless the volume
 * ignores it. The VFS modules first delete their metadata, and then the call
 * moves up to the parent and deletes the directory. A directory that holds
 * only vetoed files goes through delete_vetoed_files, and one that is already
 * gone counts as deleted. The call then deletes the CNID, drops the dircache
 * entries of the directory and its children, and tells the sibling afpd
 * processes.
 *
 * @param[in] vol  volume of the working directory
 * @returns AFP_OK, AFPERR_OLOCK for a NODELETE directory, AFPERR_ACCESS,
 *          AFPERR_DIRNEMPT, or another AFP error
 */
int deletecurdir(struct vol *vol)
{
    struct dir  *fdir, *pdir;
    struct adouble  ad;
    uint16_t       ashort;
    int err;

    if ((pdir = dirlookup(vol, curdir->d_pdid)) == NULL) {
        return AFPERR_ACCESS;
    }

    fdir = curdir;
    ad_init(&ad, vol);

    /* we never want to create a resource fork here, we are going to delete it */
    if (ad_metadata_cached(".", ADFLAGS_DIR, &ad, vol, fdir, true, NULL) == 0) {
        ad_getattr(&ad, &ashort);
        /* The ad_metadata_cached function handles ad_close() internally */

        if (!(vol->v_ignattr & ATTRBIT_NODELETE)
                && (ashort & htons(ATTRBIT_NODELETE))) {
            return  AFPERR_OLOCK;
        }
    } else if (!(vol->v_ignattr & ATTRBIT_NODELETE)
               && (errno == EACCES || errno == EPERM)) {
        /* metadata the user cannot read may hold the attribute */
        return AFPERR_ACCESS;
    }

    err = vol->vfs->vfs_deletecurdir(vol);

    if (err) {
        LOG(log_error, logtype_afpd,
            "deletecurdir: error deleting AppleDouble files in \"%s\"",
            (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "(null)");
        return err;
    }

    if (movecwd(vol, pdir) < 0) {
        err = afp_errno;
        goto delete_done;
    }

    LOG(log_debug, logtype_afpd, "deletecurdir: moved to \"%s\"",
        (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "(null)");
    err = netatalk_rmdir_all_errors(-1, cfrombstr(fdir->d_u_name));

    switch (err) {
    case AFP_OK:
    case AFPERR_NOOBJ:
        break;

    case AFPERR_DIRNEMPT:
        if (delete_vetoed_files(vol, bdata(fdir->d_u_name), false) != 0) {
            goto delete_done;
        }

        err = AFP_OK;
        break;

    default:
        LOG(log_error, logtype_afpd,
            "deletecurdir(\"%s\"): netatalk_rmdir_all_errors error",
            (curdir && curdir->d_fullpath) ? cfrombstr(curdir->d_fullpath) : "(null)");
        goto delete_done;
    }

    /* Save DID before dir_remove() frees fdir */
    cnid_t fdir_did = fdir->d_did;
    /* Delete the directory's CNID */
    AFP_CNID_START("cnid_delete");
    cnid_delete(vol->v_cdb, fdir_did);
    AFP_CNID_DONE();
    dir_remove_tree(vol, fdir, 0);  /* User-initiated delete, not invalid on use */
    /* Send hint to afpd siblings — dir deleted, purge children in sibling caches */
    ipc_send_cache_hint(AFPobj, vol->v_vid, fdir_did, CACHE_HINT_DELETE_CHILDREN);
delete_done:
    return err;
}

/*!
 * @brief FPMapID: map a user ID, group ID, or UUID to a name
 *
 * Subfunctions 1 and 2 map a user or group ID to a name in the Mac charset.
 * Subfunctions 3 and 4 map them to a UTF-8 name and need AFP 3.0. ID 0 maps to
 * an empty name. Subfunctions 5 and 6 map a UUID to a user or group name and
 * need AFP 3.2 and the OPTION_UUID server option. Their reply carries the UUID
 * type and the Unix ID ahead of the name.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, receives the name
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_NOITEM for an unknown ID, AFPERR_PARAM, or
 *          AFPERR_MISC
 */
int afp_mapid(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
              size_t *rbuflen)
{
    struct passwd   *pw;
    struct group    *gr;
    char        *name;
    uint32_t           id;
    int         len, sfunc;
    int         utf8 = 0;
    ibuf++;
    sfunc = (unsigned char) * ibuf++;
    *rbuflen = 0;

    if (sfunc >= 3 && sfunc <= 6) {
        if (obj->afp_version < 30) {
            return AFPERR_PARAM;
        }

        utf8 = 1;
    }

    switch (sfunc) {
    case 1 :
    case 3 :/* unicode */
        memcpy(&id, ibuf, sizeof(id));
        id = ntohl(id);

        if (id != 0) {
            if ((pw = getpwuid(id)) == NULL) {
                return AFPERR_NOITEM;
            }

            len = convert_string_allocate(obj->options.unixcharset,
                                          ((!utf8) ? obj->options.maccharset : CH_UTF8_MAC),
                                          pw->pw_name, -1, &name);
        } else {
            len = 0;
            name = NULL;
        }

        break;

    case 2 :
    case 4 : /* unicode */
        memcpy(&id, ibuf, sizeof(id));
        id = ntohl(id);

        if (id != 0) {
            if (NULL == (gr = (struct group *)getgrgid(id))) {
                return AFPERR_NOITEM;
            }

            len = convert_string_allocate(obj->options.unixcharset,
                                          (!utf8) ? obj->options.maccharset : CH_UTF8_MAC,
                                          gr->gr_name, -1, &name);
        } else {
            len = 0;
            name = NULL;
        }

        break;

    case 5 : /* UUID -> username */
    case 6 : /* UUID -> groupname */
        if ((obj->afp_version < 32) || !(obj->options.flags & OPTION_UUID)) {
            return AFPERR_PARAM;
        }

        LOG(log_debug, logtype_afpd, "afp_mapid: valid UUID request");
        uuidtype_t type;
        len = getnamefromuuid((unsigned char *) ibuf, &name, &type);

        if (len != 0) {     /* its a error code, not len */
            return AFPERR_NOITEM;
        }

        switch (type) {
        case UUID_USER:
            if ((pw = getpwnam(name)) == NULL) {
                return AFPERR_NOITEM;
            }

            LOG(log_debug, logtype_afpd, "afp_mapid: name:%s -> uid:%d", name, pw->pw_uid);
            id = htonl(UUID_USER);
            memcpy(rbuf, &id, sizeof(id));
            id = htonl(pw->pw_uid);
            rbuf += sizeof(id);
            memcpy(rbuf, &id, sizeof(id));
            rbuf += sizeof(id);
            *rbuflen = 2 * sizeof(id);
            break;

        case UUID_GROUP:
            if ((gr = getgrnam(name)) == NULL) {
                return AFPERR_NOITEM;
            }

            LOG(log_debug, logtype_afpd, "afp_mapid: group:%s -> gid:%d", name, gr->gr_gid);
            id = htonl(UUID_GROUP);
            memcpy(rbuf, &id, sizeof(id));
            rbuf += sizeof(id);
            id = htonl(gr->gr_gid);
            memcpy(rbuf, &id, sizeof(id));
            rbuf += sizeof(id);
            *rbuflen = 2 * sizeof(id);
            break;

        default:
            return AFPERR_MISC;
        }

        break;

    default :
        return AFPERR_PARAM;
    }

    if (name) {
        len = strlen(name);
    }

    if (utf8) {
        uint16_t tp = htons(len);
        memcpy(rbuf, &tp, sizeof(tp));
        rbuf += sizeof(tp);
        *rbuflen += 2;
    } else {
        *rbuf++ = len;
        *rbuflen += 1;
    }

    if (name && len > 0) {
        memcpy(rbuf, name, len);
    }

    *rbuflen += len;

    if (name) {
        free(name);
    }

    return AFP_OK;
}

/*!
 * @brief FPMapName: map a user or group name to a Unix ID or a UUID
 *
 * Subfunctions 1 and 2 take a UTF-8 user or group name and need AFP 3.0.
 * Subfunctions 3 and 4 take a user or group name as a Pascal string. All four
 * return the Unix ID. Subfunctions 5 and 6 return the UUID of a user or group
 * and need AFP 3.2 and the OPTION_UUID server option.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length
 * @param[out]    rbuf     reply block, receives the ID or UUID
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_NOITEM for an unknown name, or AFPERR_PARAM
 */
int afp_mapname(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                size_t *rbuflen)
{
    struct passwd   *pw;
    struct group    *gr;
    const char      *start = ibuf;
    char            name[256];
    int             len, sfunc;
    uint32_t       id;
    uint16_t       ulen;
    ibuf++;
    sfunc = (unsigned char) * ibuf++;
    *rbuflen = 0;
    LOG(log_debug, logtype_afpd, "afp_mapname: sfunc: %d", sfunc);

    switch (sfunc) {
    case 1 :
    case 2 : /* unicode */
        if (obj->afp_version < 30) {
            return AFPERR_PARAM;
        }

        memcpy(&ulen, ibuf, sizeof(ulen));
        len = ntohs(ulen);
        ibuf += 2;
        LOG(log_debug, logtype_afpd, "afp_mapname: alive");
        break;

    case 3 :
    case 4 :
        len = (unsigned char) * ibuf++;
        break;

    case 5 : /* username -> UUID  */
    case 6 : /* groupname -> UUID */
        if ((obj->afp_version < 32) || !(obj->options.flags & OPTION_UUID)) {
            return AFPERR_PARAM;
        }

        memcpy(&ulen, ibuf, sizeof(ulen));
        len = ntohs(ulen);
        ibuf += 2;
        break;

    default :
        return AFPERR_PARAM;
    }

    if ((size_t)(ibuf - start) + (size_t)len > ibuflen) {
        return AFPERR_PARAM;
    }

    if ((size_t)len >= sizeof(name)) {
        return AFPERR_NOITEM;
    }

    memcpy(name, ibuf, len);
    name[len] = '\0';

    if (len == 0) {
        return AFPERR_PARAM;
    } else {
        switch (sfunc) {
        case 1 : /* unicode */
        case 3 :
            if (NULL == (pw = getpwnam(name))) {
                return AFPERR_NOITEM;
            }

            id = pw->pw_uid;
            id = htonl(id);
            memcpy(rbuf, &id, sizeof(id));
            *rbuflen = sizeof(id);
            break;

        case 2 : /* unicode */
        case 4 :
            LOG(log_debug, logtype_afpd, "afp_mapname: getgrnam for name: %s",
                name);

            if (NULL == (gr = getgrnam(name))) {
                return AFPERR_NOITEM;
            }

            id = gr->gr_gid;
            LOG(log_debug, logtype_afpd, "afp_mapname: getgrnam for name: %s -> id: %d",
                name, id);
            id = htonl(id);
            memcpy(rbuf, &id, sizeof(id));
            *rbuflen = sizeof(id);
            break;

        case 5 :        /* username -> UUID */
            LOG(log_debug, logtype_afpd, "afp_mapname: name: %s", name);

            if (0 != getuuidfromname(name, UUID_USER, (unsigned char *)rbuf)) {
                return AFPERR_NOITEM;
            }

            *rbuflen = UUID_BINSIZE;
            break;

        case 6 :        /* groupname -> UUID */
            LOG(log_debug, logtype_afpd, "afp_mapname: name: %s", name);

            if (0 != getuuidfromname(name, UUID_GROUP, (unsigned char *)rbuf)) {
                return AFPERR_NOITEM;
            }

            *rbuflen = UUID_BINSIZE;
            break;
        }
    }

    return AFP_OK;
}

/*!
 * @brief FPCloseDir: accept the close of a variable DID directory
 *
 * DIDs stay fixed for the life of the process, so the call only looks up the
 * volume.
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, or AFPERR_PARAM for an unknown volume
 */
int afp_closedir(AFPObj *obj _U_, char *ibuf, size_t ibuflen _U_,
                 char *rbuf _U_, size_t *rbuflen)
{
    uint16_t        vid;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));

    if (NULL == getvolbyvid(vid)) {
        return AFPERR_PARAM;
    }

    /* do nothing as dids are static for the life of the process. */
    return AFP_OK;
}

/*!
 * @brief FPOpenDir: return the DID of a directory
 *
 * DIDs never change, so opening only resolves the path. The cname call creates
 * the dircache entry and its DID on the way, and the reply carries the DID of
 * the directory that cname entered. A path that names a file or a missing
 * object fails.
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, receives the DID
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_NOOBJ, AFPERR_PARAM, or another AFPERR_* code from
 *          the path lookup
 */
int afp_opendir(AFPObj *obj _U_, char *ibuf, size_t ibuflen  _U_, char *rbuf,
                size_t *rbuflen)
{
    struct vol      *vol;
    struct dir      *parentdir;
    struct path     *path;
    uint32_t       did;
    uint16_t       vid;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (parentdir = dirlookup(vol, did))) {
        return afp_errno;
    }

    if (NULL == (path = cname(vol, parentdir, &ibuf))) {
        return get_afp_errno(AFPERR_PARAM);
    }

    if (*path->m_name != '\0') {
        return path_error(path, AFPERR_NOOBJ);
    }

    if (!path->st_valid && of_stat(vol, path) < 0) {
        return AFPERR_NOOBJ;
    }

    if (path->st_errno) {
        return AFPERR_NOOBJ;
    }

    memcpy(rbuf, &curdir->d_did, sizeof(curdir->d_did));
    *rbuflen = sizeof(curdir->d_did);
    return AFP_OK;
}
