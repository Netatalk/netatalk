/*
 * Copyright (C) 2012 Frank Lahm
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
 * @brief Converting AppleDouble metadata and resource forks to the EA layout
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include <bstrlib.h>

#include <atalk/adouble.h>
#include <atalk/compat.h>
#include <atalk/dsi.h>
#include <atalk/ea.h>
#include <atalk/errchk.h>
#include <atalk/logger.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

static char emptyfilad[32] = {0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 0, 0
                             };

static char emptydirad[32] = {0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 1, 0,
                              0, 0, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 0, 0
                             };

/*!
 * @brief Whether a header holds Finder data beyond the defaults
 *
 * An empty FinderInfo is the file or folder template, or a new header's zeros;
 * a new header's comment spans all its room, which FPGetComment reads as none.
 *
 * @param[in] ad       header that was read
 * @param[in] emptyad  the empty FinderInfo of a file or of a folder
 * @returns true, or false for a header of defaults, dates aside
 */
static bool ad_conv_finder_data(struct adouble *ad, const char *emptyad)
{
    static const char zeros[ADEDLEN_FINDERI];
    const uint32_t afpinfo = 0;
    const ssize_t comment = ad_getentrylen(ad, ADEID_COMMENT);

    if (comment > 0 && comment < ADEDLEN_COMMENT) {
        return true;
    }

    if (ad_getentryoff(ad, ADEID_FINDERI)
            && ad_getentrylen(ad, ADEID_FINDERI) == ADEDLEN_FINDERI
            && ad_entry(ad, ADEID_FINDERI) != NULL
            && memcmp(ad_entry(ad, ADEID_FINDERI), emptyad,
                      ADEDLEN_FINDERI) != 0
            && memcmp(ad_entry(ad, ADEID_FINDERI), zeros,
                      ADEDLEN_FINDERI) != 0) {
        return true;
    }

    return ad_getentryoff(ad, ADEID_AFPFILEI)
           && ad_entry(ad, ADEID_AFPFILEI) != NULL
           && memcmp(ad_entry(ad, ADEID_AFPFILEI), &afpinfo,
                     ADEDLEN_AFPFILEI) != 0;
}

/*!
 * @brief Give a metadata EA the version 2 comment, type and creator it lacks
 *
 * A write before the conversion leaves no comment, whose length is then all its
 * room or, from Samba, 0, and zeros for a type and creator that the extension
 * map supplies.
 *
 * @param[in,out] adea  the metadata EA
 * @param[in]     adv2  the version 2 header
 * @returns true when adea changed
 */
static bool ad_conv_fill(struct adouble *adea, const struct adouble *adv2)
{
    static const char notype[8];
    const ssize_t len = ad_getentrylen(adv2, ADEID_COMMENT);
    const ssize_t ealen = ad_getentrylen(adea, ADEID_COMMENT);
    const char *comment = ad_entry(adv2, ADEID_COMMENT);
    char *eacomment = ad_entry(adea, ADEID_COMMENT);
    char *finfo = ad_entry(adea, ADEID_FINDERI);
    const char *v2finfo = ad_entry(adv2, ADEID_FINDERI);
    bool filled = false;

    if ((ealen <= 0 || ealen >= ADEDLEN_COMMENT) && len > 0
            && len < ADEDLEN_COMMENT && comment != NULL && eacomment != NULL) {
        ad_setentrylen(adea, ADEID_COMMENT, len);
        memcpy(eacomment, comment, (size_t)len);
        filled = true;
    }

    if (finfo != NULL && v2finfo != NULL
            && memcmp(finfo, notype, sizeof(notype)) == 0
            && memcmp(v2finfo, notype, sizeof(notype)) != 0) {
        memcpy(finfo, v2finfo, sizeof(notype));
        filled = true;
    }

    return filled;
}

/*!
 * @brief Log that a file's version 2 file stays, with the remedy for the cause
 *
 * @param[in] path   the file being converted
 * @param[in] what   the file that is not the file's own
 * @param[in] links  its link count
 */
static void ad_conv_stays(const char *path, const char *what, nlink_t links)
{
    /* dbd -c shows its log from note up */
    LOG((geteuid() == 0 ? log_note : log_info), logtype_ad,
        "ad_conv(\"%s\"): %s %s; the version 2 file stays: if it is the "
        "file's own, %s and run dbd -c again", fullpathname(path), what,
        links > 1 ? "has another link" : "is another user's",
        links > 1 ? "replace it with a copy (cp -p, then mv)"
        : "give it the file's owner");
}

/*!
 * @brief Whether an open version 2 file is the owner's or root's, of one link
 *
 * Root's conversion judges as a session does.
 *
 * @param[in] adv2  the open version 2 file
 * @param[in] path  the file it describes
 * @param[in] sp    stat of path
 * @returns true for such a regular file
 */
static bool ad_conv_v2_own(const struct adouble *adv2, const char *path,
                           const struct stat *sp)
{
    struct stat st;
    const bool known = fstat(ad_meta_fileno(adv2), &st) == 0
                       && S_ISREG(st.st_mode);

    if (known && st.st_nlink == 1
            && (st.st_uid == sp->st_uid || st.st_uid == 0)) {
        return true;
    }

    ad_conv_stays(path, "its version 2 file", known ? st.st_nlink : 1);
    return false;
}

/*!
 * @brief Whether the user may write the folders a conversion changes
 *
 * Else each listing would start a conversion it cannot end.
 *
 * @param[in] path     file or directory to convert, with a version 2 file
 * @param[in] adflags  ADFLAGS_DIR for a directory
 * @returns true when the version 2 file can be deleted and, for a file, a ._
 *          file made
 */
static bool ad_conv_folders(const char *path, int adflags)
{
    return faccessat(AT_FDCWD, ad_dir(ad_path(path, adflags)), W_OK | X_OK,
                     AT_EACCESS) == 0
           && ((adflags & ADFLAGS_DIR)
               || faccessat(AT_FDCWD, ad_dir(path), W_OK | X_OK,
                            AT_EACCESS) == 0);
}

/*!
 * @brief Whether a fork holds only what an unfinished conversion wrote
 *
 * @param[in] adea  the EA-form resource fork
 * @param[in] adv2  the version 2 file
 * @returns 1 for the version 2 fork or its beginning, no data included, 0 for
 *          other data, -1 when a read fails
 */
static int ad_conv_fork_unfinished(struct adouble *adea, struct adouble *adv2)
{
    char eabuf[8192];
    char v2buf[8192];
    off_t off = 0;

    if (adea->ad_rlen > adv2->ad_rlen) {
        return 0;
    }

    while (off < adea->ad_rlen) {
        const size_t len = (size_t)MIN((off_t)sizeof(eabuf),
                                       adea->ad_rlen - off);
        const ssize_t n = ad_read(adea, ADEID_RFORK, off, eabuf, len);

        if (n <= 0 || ad_read(adv2, ADEID_RFORK, off, v2buf, (size_t)n) != n) {
            return -1;
        }

        if (memcmp(eabuf, v2buf, (size_t)n) != 0) {
            return 0;
        }

        off += n;
    }

    return 1;
}

/*!
 * @brief Convert the metadata of a version 2 AppleDouble file to the EA form
 *
 * Regular files and directories only. ad_conv_v22ea_hf opens and locks the
 * version 2 file and reads its header. A header with nothing beyond the
 * defaults needs no EA. The defaults are no comment, an empty FinderInfo, dates
 * equal to the file's mtime, and no AFP file info. Otherwise it creates the
 * metadata EA, on macOS also the native FinderInfo EA, and transfers the
 * header. A metadata EA that already holds Finder data keeps it and takes only
 * the comment, type and creator it lacks.
 *
 * @param[in] path  file or directory to convert
 * @param[in] sp    stat of path
 * @param[in] vol   volume the file belongs to
 * @returns 0 on success or when the header needs no EA, 1 when path has no
 *          version 2 file, -1 on error
 */
static int ad_conv_v22ea_hf(const char *path, const struct stat *sp,
                            const struct vol *vol)
{
    EC_INIT;
    struct adouble adv2;
    struct adouble adea;
    int adflags;
    uint32_t ctime, mtime;
    char *emptyad;
    /* whether this attempt's open made the metadata EA */
    bool made = false;
    LOG(log_debug, logtype_ad, "ad_conv_v22ea_hf(\"%s\"): BEGIN",
        fullpathname(path));

    switch (S_IFMT & sp->st_mode) {
    case S_IFREG:
    case S_IFDIR:
        break;

    default:
        return 1;
    }

    ad_init(&adea, vol);
    ad_init_old(&adv2, AD_VERSION2, adea.ad_options);
    adflags = S_ISDIR(sp->st_mode) ? ADFLAGS_DIR : 0;

    /* a file without a version 2 header has nothing to convert */
    if (ad_open(&adv2, path, adflags | ADFLAGS_HF | ADFLAGS_RDWR) != 0) {
        return errno == ENOENT ? 1 : -1;
    }

    if (!ad_conv_v2_own(&adv2, path, sp) || !ad_conv_folders(path, adflags)) {
        EC_FAIL;
    }

    EC_NEG1_LOG(ad_tmplock(&adv2, ADEID_RFORK, ADLOCK_WR | ADLOCK_FILELOCK, 0, 0,
                           0));
    EC_NEG1_LOG(adv2.ad_ops->ad_header_read(path, &adv2, sp));

    /* Check if it's a non-empty header */
    if (S_ISREG(sp->st_mode)) {
        emptyad = &emptyfilad[0];
    } else {
        emptyad = &emptydirad[0];
    }

    if (ad_conv_finder_data(&adv2, emptyad)) {
        goto copy;
    }

    if (ad_getentryoff(&adv2, ADEID_FILEDATESI)) {
        EC_ZERO_LOG(ad_getdate(&adv2, AD_DATE_CREATE | AD_DATE_UNIX, &ctime));
        EC_ZERO_LOG(ad_getdate(&adv2, AD_DATE_MODIFY | AD_DATE_UNIX, &mtime));

        if ((ctime != mtime) || (mtime != sp->st_mtime)) {
            goto copy;
        }
    }

    LOG(log_debug, logtype_ad, "ad_conv_v22ea_hf(\"%s\"): default adouble",
        fullpathname(path), ret);
    goto EC_CLEANUP;
copy:
    /* Create a adouble:ea meta EA */
    LOG(log_debug, logtype_ad, "ad_conv_v22ea_hf(\"%s\"): copying adouble",
        fullpathname(path), ret);
    EC_ZERO_LOGSTR(ad_open(&adea, path,
                           adflags | ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                           0666),
                   "ad_conv_v22ea_hf(\"%s\"): error creating metadata EA: %s",
                   fullpathname(path), strerror(errno));
    /* an EA this open made holds a new header, a dot file's invisible flag or
     * macOS's own FinderInfo, which the version 2 header outranks */
    made = (ad_get_MD_flags(&adea) & O_CREAT) != 0;
    /* a write the quota refused can leave no EA behind the open */
    EC_ZERO_LOG(ad_refresh(path, &adea));

    if (!made && ad_conv_finder_data(&adea, emptyad)) {
        if (ad_conv_fill(&adea, &adv2)) {
            EC_ZERO_LOG(ad_flush(&adea));
        }

        goto EC_CLEANUP;
    }

#ifdef __APPLE__
    /* Create macOS native FinderInfo EA */
    char *FinderInfo;
    char NativeFinderInfo[ADEDLEN_FINDERI] = {'\0'};
    FinderInfo = ad_entry(&adv2, ADEID_FINDERI);
    memcpy(NativeFinderInfo, FinderInfo, ADEDLEN_FINDERI);
    EC_ZERO_LOG(sys_setxattr(path, EA_FINFO, NativeFinderInfo, ADEDLEN_FINDERI, 0));
#endif
    EC_ZERO_LOG(ad_copy_header(&adea, &adv2));
    /* the comment, which ad_copy_header() leaves out */
    (void)ad_conv_fill(&adea, &adv2);
    EC_ZERO_LOG(ad_flush(&adea));
EC_CLEANUP:
    EC_ZERO_LOG(ad_close(&adv2, ADFLAGS_HF | ADFLAGS_SETSHRMD));
    EC_ZERO_LOG(ad_close(&adea, ADFLAGS_HF | ADFLAGS_SETSHRMD));

    /* a cut attempt takes back the EA it made, which the next one would keep
     * as the user's Finder data */
    if (ret != 0 && made) {
        (void)sys_removexattr(path, AD_EA_META);
    }

    LOG(log_debug, logtype_ad, "ad_conv_v22ea_hf(\"%s\"): END: %d",
        fullpathname(path), ret);
    EC_EXIT;
}

/*!
 * @brief Convert the resource fork of a version 2 AppleDouble file to the EA
 * form
 *
 * Regular files only. When the version 2 resource fork holds data,
 * ad_conv_v22ea_rf locks it and opens the EA resource fork. A fork that holds
 * other data stays. Any other gets the version 2 data, and the mode, owner and,
 * where the user may give it, group of the data file.
 *
 * @param[in] path  file to convert
 * @param[in] sp    stat of path
 * @param[in] vol   volume the file belongs to
 * @returns 0 on success or when nothing needs converting, -1 on error
 */
static int ad_conv_v22ea_rf(const char *path, const struct stat *sp,
                            const struct vol *vol)
{
    EC_INIT;
    struct adouble adv2;
    struct adouble adea;
    struct stat fst;
    LOG(log_debug, logtype_ad, "ad_conv_v22ea_rf(\"%s\"): BEGIN",
        fullpathname(path));

    switch (S_IFMT & sp->st_mode) {
    case S_IFREG:
        break;

    default:
        return 0;
    }

    if (S_ISDIR(sp->st_mode)) {
        return 0;
    }

    ad_init(&adea, vol);
    ad_init_old(&adv2, AD_VERSION2, adea.ad_options);
    size_t copybuf_len = 0;
    uint8_t *copybuf = NULL;

    if (vol->v_obj->proto == AFPPROTO_DSI) {
        copybuf = vol->v_obj->dsi->commands;
        copybuf_len = vol->v_obj->dsi->server_quantum;
    }

    /* a file without a version 2 file has no fork to convert */
    if (ad_open(&adv2, path, ADFLAGS_HF | ADFLAGS_RF | ADFLAGS_RDWR) != 0) {
        return errno == ENOENT ? 0 : -1;
    }

    if (!ad_conv_v2_own(&adv2, path, sp)) {
        EC_FAIL;
    }

    if (adv2.ad_rlen > 0) {
        EC_NEG1_LOG(ad_tmplock(&adv2, ADEID_RFORK, ADLOCK_WR | ADLOCK_FILELOCK, 0, 0,
                               0));
        /* Create a adouble:ea resource fork */
        EC_ZERO_LOG(ad_open(&adea, path,
                            ADFLAGS_RF | ADFLAGS_RDWR | ADFLAGS_CREATE | ADFLAGS_SETSHRMD, 0666));
        /* the fork file must be the file owner's, of one link; root's is the
         * one root's open just made */
        const bool known = fstat(ad_reso_fileno(&adea), &fst) == 0;

        if (!known || (fst.st_uid != sp->st_uid
                       && (fst.st_uid != 0 || geteuid() != 0))
                || fst.st_nlink != 1) {
            ad_conv_stays(path, "its ._ file", known ? fst.st_nlink : 1);
            EC_FAIL;
        }

        /* an EA-form fork that holds other data is newer and stays */
        int unfinished;
        EC_NEG1_LOG(unfinished = ad_conv_fork_unfinished(&adea, &adv2));

        if (!unfinished) {
            goto EC_CLEANUP;
        }

        /* another session may be reading a whole fork */
        const bool whole = adea.ad_rlen == adv2.ad_rlen;
        adea.ad_rlen = adv2.ad_rlen;

        /* a copy the quota cut short is taken back */
        if ((!whole && copy_fork(ADEID_RFORK, &adea, &adv2, copybuf,
                                 copybuf_len) != 0)
                || ad_flush(&adea) != 0) {
            LOG(log_error, logtype_ad, "ad_conv(\"%s\"): copying the fork: %s",
                fullpathname(path), strerror(errno));
            (void)ad_rtruncate(&adea, path, 0);
            EC_FAIL;
        }

        EC_NEG1_LOG(fchmod(ad_reso_fileno(&adea), sp->st_mode & 0666));

        /* the owner may be no member of the file's group; then the fork keeps
         * its own group, without the file's group bits */
        if (fchown(ad_reso_fileno(&adea), sp->st_uid, sp->st_gid) != 0) {
            LOG(log_debug, logtype_ad,
                "ad_conv_v22ea_rf(\"%s\"): fork keeps its group: %s",
                fullpathname(path), strerror(errno));
            EC_NEG1_LOG(fchmod(ad_reso_fileno(&adea), sp->st_mode & 0606));
        }
    }

EC_CLEANUP:
    EC_ZERO_LOG(ad_close(&adv2, ADFLAGS_HF | ADFLAGS_RF));
    EC_ZERO_LOG(ad_close(&adea, ADFLAGS_HF | ADFLAGS_RF));
    LOG(log_debug, logtype_ad, "ad_conv_v22ea_rf(\"%s\"): END: %d",
        fullpathname(path), ret);
    EC_EXIT;
}

/*!
 * @brief Convert a file's version 2 AppleDouble data to the EA form and delete
 * the version 2 file
 *
 * A session converts only a file it owns and may write, root any file. A part
 * that fails keeps the version 2 file for a later pass; a file without one
 * ends at the header step.
 *
 * @param[in] path  file or directory to convert
 * @param[in] sp    stat of path
 * @param[in] vol   volume the file belongs to
 * @returns 0, or -1 when the AppleDouble path cannot be built
 */
static int ad_conv_v22ea(const char *path, const struct stat *sp,
                         const struct vol *vol)
{
    EC_INIT;
    const char *adpath;
    int adflags = S_ISDIR(sp->st_mode) ? ADFLAGS_DIR : 0;
    const uid_t euid = geteuid();

    /* the converter owns the files it makes, and the kernel takes a file's
     * EAs only from a user who may write it */
    if (euid != 0 && (sp->st_uid != euid || !(sp->st_mode & S_IWUSR))) {
        return 0;
    }

    if ((ret = ad_conv_v22ea_hf(path, sp, vol)) == 1) {
        return 0;
    }

    if (ret != 0 || ad_conv_v22ea_rf(path, sp, vol) != 0) {
        LOG((euid == 0 ? log_note : log_info), logtype_ad,
            "ad_conv(\"%s\"): not converted; the version 2 file stays",
            fullpathname(path));
        return 0;
    }

    EC_NULL(adpath = ad_path(path, adflags));
    LOG(log_debug, logtype_ad,
        "ad_conv_v22ea_hf(\"%s\"): deleting adouble:v2 file: \"%s\"",
        path, fullpathname(adpath));

    if (unlink(adpath) != 0 && errno != ENOENT) {
        LOG(log_debug, logtype_ad, "ad_conv_v22ea(\"%s\"): %s stays: %s", path,
            fullpathname(adpath), strerror(errno));
    }

EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Rename a path whose name carries CAP hex escapes for dot and slash to
 * the decoded name
 *
 * Only the owner's session or root renames, and not while version 2 data
 * waits; the decoded name then comes back whether or not the rename happened.
 *
 * @param[in]  path      path to check
 * @param[in]  sp        stat of path
 * @param[in]  vol       volume the file belongs to
 * @param[out] newpathp  receives the decoded path in a static buffer, or NULL
 *                       when the name carries no escape or may not be renamed
 * @returns 0, or -1 when memory or the AppleDouble path cannot be obtained
 */
static int ad_conv_dehex(const char *path, const struct stat *sp,
                         const struct vol *vol, const char **newpathp)
{
    EC_INIT;
    static char buf[MAXPATHLEN];
    int adflags = S_ISDIR(sp->st_mode) ? ADFLAGS_DIR : 0;
    struct stat v2st;
    bstring newpath = NULL;
    static bstring str2e = NULL;
    static bstring str2f = NULL;
    static bstring strdot = NULL;
    static bstring strcolon = NULL;
    char *newadpath = NULL;
    const char *path_data = NULL;

    if (str2e == NULL) {
        str2e = bfromcstr(":2e");
        str2f = bfromcstr(":2f");
        strdot = bfromcstr(".");
        strcolon = bfromcstr(":");
    }

    LOG(log_debug, logtype_ad, "ad_conv_dehex(\"%s\"): BEGIN", fullpathname(path));
    *newpathp = NULL;

    /* a session renames only its user's names, as it converts only those */
    if ((strstr(path, ":2e") == NULL && strstr(path, ":2f") == NULL)
            || (geteuid() != 0 && sp->st_uid != geteuid())) {
        goto EC_CLEANUP;
    }

    /* a file's version 2 data under the name waits for its conversion, which
     * a new name would orphan */
    if (adflags != ADFLAGS_DIR && !(vol->v_flags & AFPVOL_NOV2TOEACONV)
            && lstat(ad_path(path, 0), &v2st) == 0) {
        goto EC_CLEANUP;
    }

    EC_NULL(newpath = bfromcstr(path));
    EC_ZERO(bfindreplace(newpath, str2e, strdot, 0));
    EC_ZERO(bfindreplace(newpath, str2f, strcolon, 0));

    /* a decoded name taken, which the rename would replace, waits until it
     * is free */
    if (lstat(bdata(newpath), &v2st) != 0 && errno == ENOENT //NOSONAR c:S2637: EC_NULL above leaves newpath set
            && rename(path, bdata(newpath)) == 0 && adflags != ADFLAGS_DIR) {
        EC_NULL(newadpath = strdup(vol->ad_path(bdata(newpath), 0)));
        (void)rename(vol->ad_path(path, 0), newadpath);
    }

    path_data = bdata(newpath);

    if (path_data != NULL) {
        strlcpy(buf, path_data, sizeof(buf));
        *newpathp = buf;
    } else {
        EC_FAIL;
    }

EC_CLEANUP:

    if (newpath) {
        bdestroy(newpath);
    }

    if (newadpath) {
        free(newadpath);
    }

    EC_EXIT;
}

/*!
 * @brief AppleDouble and encoding conversion on the fly
 *
 * @param[in] path       path to file or directory
 * @param[in] sp         stat(path)
 * @param[in] vol        volume handle
 * @param[out] newpath   the decoded name, renamed or not, in a static string,
 *                       or NULL; can be NULL
 *
 * @returns         -1 on internal error, otherwise 0
 */
int ad_convert(const char *path, const struct stat *sp, const struct vol *vol,
               const char **newpath)
{
    EC_INIT;
    const char *p;
    LOG(log_debug, logtype_ad, "ad_convert(\"%s\"): BEGIN", fullpathname(path));

    if (newpath) {
        *newpath = NULL;
    }

    if (vol->v_flags & AFPVOL_RO) {
        EC_EXIT_STATUS(0);
    }

    if ((vol->v_adouble == AD_VERSION_EA)
            && !(vol->v_flags & AFPVOL_NOV2TOEACONV)) {
        EC_ZERO(ad_conv_v22ea(path, sp, vol));
    }

    if (vol->v_adouble == AD_VERSION_EA) {
        EC_ZERO(ad_conv_dehex(path, sp, vol, &p));

        if (p && newpath) {
            *newpath = p;
        }
    }

EC_CLEANUP:
    LOG(log_debug, logtype_ad, "ad_convert(\"%s\"): END: %d", fullpathname(path),
        ret);
    EC_EXIT;
}

