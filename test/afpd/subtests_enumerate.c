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
 * @brief Listing, conversion and movecwd() walk tests against the afpd_test
 *        volume
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef SPOTLIGHT_BACKEND_CNID
#include <talloc.h>
#endif /* SPOTLIGHT_BACKEND_CNID */

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/cnid.h>
#include <atalk/compat.h>
#include <atalk/directory.h>
#include <atalk/ea.h>
#include <atalk/globals.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "acls.h"
#include "afpfunc_helpers.h"
#include "dircache.h"
#include "directory.h"
#ifdef SPOTLIGHT_BACKEND_CNID
#include "etc/spotlight/sl_backends.h"
#endif /* SPOTLIGHT_BACKEND_CNID */
#include "faultinject.h"
#include "file.h"
#include "fork.h"
#include "peer_lock.h"
#include "subtests_conf.h"
#include "subtests_enumerate.h"
#include "test.h"
#include "test_capabilities.h"
#include "virtual_icon.h"

/* 120 files list in three batches of 40; their saved names outgrow the
 * listing buffer's 2048-byte start */
#define ENUM_FILES 120
#define ENUM_BATCH 40
#define ENUM_FILE  "listing-entry-%03d"
/* more directories than afpd keeps listings for */
#define ENUM_DIRS  9

static const char *const dir_names[ENUM_DIRS] = {
    "A", "B", "C", "D", "E", "F", "G", "H", "I"
};
static const int dir_files[ENUM_DIRS] = {
    ENUM_FILES, ENUM_FILES, 1, 1, 1, 1, 1, 1, 1
};

/*!
 * @brief A directory at the volume root holding nfiles files
 *
 * Built through the requests a client sends; afp_createdir() leaves curdir
 * in it.
 */
static int make_dir(AFPObj *obj, uint16_t vid, const char *name, int nfiles,
                    cnid_t *did)
{
    char path[32];

    if (createdir(obj, vid, DIRDID_ROOT, name) != AFP_OK) {
        return -1;
    }

    *did = curdir->d_did;

    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof(path), ENUM_FILE, i);

        if (createfile(obj, vid, *did, path) != AFP_OK) {
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief Delete make_dir()'s files and directory; nothing for a did of 0
 */
static void remove_dir(AFPObj *obj, uint16_t vid, const char *name,
                       int nfiles, cnid_t did)
{
    char path[32];

    if (did == 0) {
        return;
    }

    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof(path), ENUM_FILE, i);
        delete (obj, vid, did, path);
    }

    delete (obj, vid, DIRDID_ROOT, name);
}

/*!
 * @brief The ENUM_DIRS directories; did[] holds 0 for one not created
 */
static int enum_setup(AFPObj *obj, uint16_t vid, cnid_t did[ENUM_DIRS])
{
    for (int i = 0; i < ENUM_DIRS; i++) {
        if (make_dir(obj, vid, dir_names[i], dir_files[i], &did[i]) != 0) {
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief Remove what enum_setup() created
 */
static void enum_teardown(AFPObj *obj, uint16_t vid, cnid_t did[ENUM_DIRS])
{
    for (int i = 0; i < ENUM_DIRS; i++) {
        remove_dir(obj, vid, dir_names[i], dir_files[i], did[i]);
    }
}

/*!
 * @brief One batch of ENUM_BATCH file ids from sindex; the AFP result
 */
static int enum_batch(AFPObj *obj, uint16_t vid, cnid_t did, uint32_t sindex)
{
    return enumerate_range(obj, vid, did, 1 << FILPBIT_FNUM, 0, sindex,
                           ENUM_BATCH);
}

/*!
 * @brief Listing reads, continuation rereads and names read are counted
 */
int utest_enumerate_rereads_counted(AFPObj *obj, uint16_t vid)
{
    struct enumerate_stats before;
    struct enumerate_stats after;
    cnid_t did[ENUM_DIRS] = { 0 };
    int ret = -1;

    if (enum_setup(obj, vid, did) != 0) {
        goto out;
    }

    enumerate_stats_get(&before);

    /* every directory's first batch, then A's second, which finds A's
     * listing evicted */
    for (int i = 0; i < ENUM_DIRS; i++) {
        if (enum_batch(obj, vid, did[i], 1) != AFP_OK) {
            goto out;
        }
    }

    if (enum_batch(obj, vid, did[0], 1 + ENUM_BATCH) != AFP_OK) {
        goto out;
    }

    enumerate_stats_get(&after);

    /* the names of A and B, one in each of the seven others, A's again */
    if (after.reads - before.reads != ENUM_DIRS + 1
            || after.rereads - before.rereads != 1
            || after.names - before.names != 3 * ENUM_FILES + ENUM_DIRS - 2) {
        goto out;
    }

    ret = 0;
out:
    enum_teardown(obj, vid, did);
    return ret;
}

/*!
 * @brief A name longer than 255 bytes stays out of its folder's listing
 */
int utest_enumerate_long_name_skipped(AFPObj *obj, uint16_t vid)
{
    /* 86 hiragana letters: 258 bytes of UTF-8, 86 UTF-16 units */
    char name[3 * 86 + 1];
    char path[MAXPATHLEN + 1];
    cnid_t did = 0;
    int fd;
    int ret = -1;

    for (int i = 0; i < 86; i++) {
        memcpy(name + 3 * i, "\xe3\x81\x82", 3);
    }

    name[3 * 86] = '\0';

    if (make_dir(obj, vid, dir_names[0], 1, &did) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/%s", cfrombstr(curdir->d_fullpath), name);

    /* most local filesystems cap a name at 255 bytes */
    if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
        ret = errno == ENAMETOOLONG ? TEST_SKIP : -1;
        goto out;
    }

    close(fd);

    /* the folder lists its one other file, then ends, and counts one
     * offspring */
    if (enum_batch(obj, vid, did, 1) == AFP_OK
            && enum_batch(obj, vid, did, 2) == AFPERR_NOOBJ
            && curdir->d_offcnt == 1) {
        ret = 0;
    }

    unlink(path);
out:
    remove_dir(obj, vid, dir_names[0], 1, did);
    return ret;
}

/*!
 * @brief The three batches of n 120-file listings, the listings taking
 *        turns; 0 when each batch returns AFP_OK
 */
static int enum_list(AFPObj *obj, uint16_t vid, const cnid_t *did, int n)
{
    for (uint32_t sindex = 1; sindex <= 1 + 2 * ENUM_BATCH;
            sindex += ENUM_BATCH) {
        for (int i = 0; i < n; i++) {
            if (enum_batch(obj, vid, did[i], sindex) != AFP_OK) {
                return -1;
            }
        }
    }

    return 0;
}

/*!
 * @brief A 120-file listing to its end, then one batch past its last file;
 *        0 when they return AFP_OK and then AFPERR_NOOBJ
 */
static int enum_through(AFPObj *obj, uint16_t vid, cnid_t did)
{
    if (enum_list(obj, vid, &did, 1) != 0
            || enum_batch(obj, vid, did, 1 + 3 * ENUM_BATCH) != AFPERR_NOOBJ) {
        return -1;
    }

    return 0;
}

/*!
 * @brief A listing attempts a file's conversion only while its folder has
 *        a .AppleDouble, and a cached folder's once until its ctime changes
 */
int utest_enumerate_conversion_attempts(AFPObj *obj, struct vol *vol)
{
    char adpath[MAXPATHLEN + 1];
    char folder[MAXPATHLEN + 1];
    uint16_t vid = vol->v_vid;
    int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    const int freq = obj->options.dircache_validation_freq;
    cnid_t did = 0;
    int ret = -1;

    /* ad_convert() converts adouble:ea volumes only; a volume on a
     * filesystem without user xattrs is adouble:v2 */
    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)
            || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    snprintf(adpath, sizeof(adpath), "%s/%s/.AppleDouble", vol->v_path,
             dir_names[0]);
    snprintf(folder, sizeof(folder), "%s/%s/folder-0", vol->v_path,
             dir_names[0]);

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0
            || createdir(obj, vid, did, "folder-0") != AFP_OK
            || createdir(obj, vid, did, "folder-1") != AFP_OK) {
        goto out;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    fault_inject_reset();
    /* count the opens a version 2 header takes, read-write and
     * non-blocking, failing none */
    fi.open_armed = 1;
    fi.open_fail_after = -1;
    fi.open_fail_flags = O_RDWR | O_NONBLOCK;

    /* the interposer must see this file's own call, else the test skips */
    if (open(adpath, O_RDWR | O_NONBLOCK) >= 0 || fi.open_calls != 1) {
        ret = TEST_SKIP;
        goto out;
    }

    /* no .AppleDouble: each cached folder converts once, one open of its
     * absent .Parent header and no unlink(), and no file is attempted */
    fi.open_calls = 0;
    fi.unlink.armed = 1;
    fi.unlink.fail_after = -1;

    if (enum_through(obj, vid, did) != 0 || fi.open_calls != 2
            || fi.unlink.calls != 0) {
        goto out;
    }

    fi.open_calls = 0;

    if (enum_through(obj, vid, did) != 0 || fi.open_calls != 0) {
        goto out;
    }

    /* with a .AppleDouble every file is attempted, one open of its absent
     * header apiece, and the .AppleDouble itself, which an adouble:ea
     * listing shows as a folder; the listing's end removes the empty
     * directory, so the next listing attempts no file */
    fi.open_calls = 0;

    if (mkdir(adpath, 0700) != 0 || enum_through(obj, vid, did) != 0
            || fi.open_calls != ENUM_FILES + 1) {
        goto out;
    }

    fi.open_calls = 0;

    if (enum_through(obj, vid, did) != 0 || fi.open_calls != 0) {
        goto out;
    }

    /* a folder whose ctime changed is attempted once more, here where
     * every dircache lookup checks the entry's stat */
    obj->options.dircache_validation_freq = 1;
    fi.open_calls = 0;

    if (next_second(folder) == 0 && enum_through(obj, vid, did) == 0
            && fi.open_calls == 1) {
        ret = 0;
    }

out:
    obj->options.dircache_validation_freq = freq;
    fault_inject_reset();
    vol->v_flags |= noconv;
    rmdir(adpath);

    if (did != 0) {
        delete (obj, vid, did, "folder-0");
        delete (obj, vid, did, "folder-1");
    }

    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A cached file whose hex-encoded name a listing converts keeps its
 *        CNID, and a batch that comes back to a converted entry lists it
 */
int utest_enumerate_dehex_keeps_cnid(AFPObj *obj, struct vol *vol)
{
    /* names netatalk 2 hex-encoded, which the conversion renames */
    static char hexed[2][6] = { "x:2ey", "z:2ew" };
    static char plain[2][4] = { "x.y", "z.w" };
    char path[MAXPATHLEN + 1];
    uint16_t vid = vol->v_vid;
    int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    struct dir *folder = NULL;
    const struct dir *entry;
    cnid_t did = 0;
    cnid_t id;
    int fd;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA
            || make_dir(obj, vid, dir_names[0], 0, &did) != 0) {
        ret = vol->v_adouble != AD_VERSION_EA ? TEST_SKIP : -1;
        goto out;
    }

    folder = curdir;

    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 hexed[i]);

        if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
            goto out;
        }

        close(fd);
    }

    /* a listing with conversion off caches the files and gives them CNIDs */
    if (enum_batch(obj, vid, did, 1) != AFP_OK
            || (entry = dircache_search_by_name(vol, folder, hexed[0], 5))
            == NULL) {
        goto out;
    }

    id = entry->d_did;
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    /* the converting listing, then its second entry asked for again */
    if (enum_batch(obj, vid, did, 1) == AFP_OK
            && cnid_get(vol->v_cdb, did, plain[0], 3) == id
            && enum_batch(obj, vid, did, 2) == AFP_OK) {
        ret = 0;
    }

out:
    vol->v_flags |= noconv;

    for (int i = 0; folder != NULL && i < 2; i++) {
        delete (obj, vid, did, plain[i]);
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 hexed[i]);
        unlink(path);
    }

    remove_dir(obj, vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief A cached file whose hex-encoded name decodes to one no rename can
 *        take keeps its name and its CNID, and its folder keeps its own
 */
int utest_enumerate_unrenamed_keeps_cnid(AFPObj *obj, struct vol *vol)
{
    /* ":2e" decodes to the folder itself and "x:2ey" to the folder x.y */
    static char hexed[2][6] = { ":2e", "x:2ey" };
    char path[MAXPATHLEN + 1];
    uint16_t vid = vol->v_vid;
    int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    struct dir *folder = NULL;
    const struct dir *entry;
    cnid_t did = 0;
    cnid_t id[2] = { CNID_INVALID, CNID_INVALID };
    int fd;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA
            || make_dir(obj, vid, dir_names[0], 0, &did) != 0) {
        ret = vol->v_adouble != AD_VERSION_EA ? TEST_SKIP : -1;
        goto out;
    }

    folder = curdir;
    snprintf(path, sizeof(path), "%s/x.y", cfrombstr(folder->d_fullpath));

    if (mkdir(path, 0700) != 0) {
        goto out;
    }

    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 hexed[i]);

        if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
            goto out;
        }

        close(fd);
    }

    /* a listing with conversion off caches the files and gives them CNIDs */
    if (enum_batch(obj, vid, did, 1) != AFP_OK) {
        goto out;
    }

    for (int i = 0; i < 2; i++) {
        if ((entry = dircache_search_by_name(vol, folder, hexed[i],
                                             strlen(hexed[i]))) == NULL) {
            goto out;
        }

        id[i] = entry->d_did;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    snprintf(path, sizeof(path), "%s", dir_names[0]);

    if (enum_batch(obj, vid, did, 1) == AFP_OK
            && cnid_get(vol->v_cdb, did, hexed[0], 3) == id[0]
            && cnid_get(vol->v_cdb, did, hexed[1], 5) == id[1]
            && cnid_get(vol->v_cdb, DIRDID_ROOT, path, 1) == did) {
        ret = 0;
    }

out:
    vol->v_flags |= noconv;

    for (int i = 0; folder != NULL && i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 hexed[i]);
        unlink(path);

        if (id[i] != CNID_INVALID) {
            cnid_delete(vol->v_cdb, id[i]);
        }
    }

    if (folder != NULL) {
        delete (obj, vid, did, "x.y");
    }

    remove_dir(obj, vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief A cached folder whose decoded name a file holds is renamed by a
 *        later listing once the name is free
 */
int utest_enumerate_folder_rename_retried(AFPObj *obj, struct vol *vol)
{
    /* the folder's hex-encoded name, and the decoded one a file holds */
    static char hexed[] = "w:2ev";
    static char plain[] = "w.v";
    uint16_t vid = vol->v_vid;
    int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    const struct dir *entry;
    struct stat st;
    cnid_t did = 0;
    cnid_t id = CNID_INVALID;
    int dfd = -1;
    int fd;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA
            || make_dir(obj, vid, dir_names[0], 0, &did) != 0) {
        ret = vol->v_adouble != AD_VERSION_EA ? TEST_SKIP : -1;
        goto out;
    }

    if ((dfd = open(cfrombstr(curdir->d_fullpath), O_RDONLY | O_DIRECTORY)) < 0
            || mkdirat(dfd, hexed, 0700) != 0
            || (fd = openat(dfd, plain, O_WRONLY | O_CREAT | O_EXCL,
                            0600)) < 0) {
        goto out;
    }

    close(fd);

    /* a listing with conversion off caches the folder */
    if (enumerate_range(obj, vid, did, 1 << FILPBIT_FNUM, 1 << DIRPBIT_DID, 1,
                        ENUM_BATCH) != AFP_OK
            || (entry = dircache_search_by_name(vol, curdir, hexed,
                                                strlen(hexed))) == NULL) {
        goto out;
    }

    id = entry->d_did;
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    /* the file holds w.v through the first converting listing; the one
     * after it goes renames the folder */
    if (enumerate_range(obj, vid, did, 1 << FILPBIT_FNUM, 1 << DIRPBIT_DID, 1,
                        ENUM_BATCH) == AFP_OK
            && unlinkat(dfd, plain, 0) == 0
            && enumerate_range(obj, vid, did, 1 << FILPBIT_FNUM,
                               1 << DIRPBIT_DID, 1, ENUM_BATCH) == AFP_OK
            && fstatat(dfd, plain, &st, 0) == 0 && S_ISDIR(st.st_mode)) {
        ret = 0;
    }

out:
    vol->v_flags |= noconv;

    if (dfd >= 0) {
        unlinkat(dfd, plain, 0);
        unlinkat(dfd, plain, AT_REMOVEDIR);
        unlinkat(dfd, hexed, AT_REMOVEDIR);
        close(dfd);
    }

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    remove_dir(obj, vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief One file id from sindex; the AFP result
 */
static int enum_one(AFPObj *obj, uint16_t vid, cnid_t did, uint32_t sindex)
{
    return enumerate_range(obj, vid, did, 1 << FILPBIT_FNUM, 0, sindex, 1);
}

/*!
 * @brief Indexes 2 to 4 of a three-file listing, one per batch: 0 when 2
 *        and 3 return AFP_OK and 4 returns AFPERR_NOOBJ
 */
static int enum_rest(AFPObj *obj, uint16_t vid, cnid_t did)
{
    if (enum_one(obj, vid, did, 2) != AFP_OK
            || enum_one(obj, vid, did, 3) != AFP_OK
            || enum_one(obj, vid, did, 4) != AFPERR_NOOBJ) {
        return -1;
    }

    return 0;
}

/*!
 * @brief A batch that fails part-way leaves the next one at its index
 */
int utest_enumerate_failed_batch_keeps_index(AFPObj *obj, uint16_t vid)
{
    cnid_t did = 0;
    int ret = -1;

    /* a settled folder keeps its listing from batch to batch */
    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0
            || settle(cfrombstr(curdir->d_fullpath)) != 0
            || enum_one(obj, vid, did, 1) != AFP_OK) {
        goto out;
    }

    /* getfilparams() refuses file bitmap bit 12 on the batch's first file */
    if (enumerate_range(obj, vid, did, 1 << 12, 0, 2, 1) != AFPERR_BITMAP
            || enum_rest(obj, vid, did) != 0) {
        goto out;
    }

    ret = 0;
out:
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief A listing whose read fails is read again by its next batch
 */
int utest_enumerate_failed_read_rereads(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct rlimit rl;
    struct rlimit low;
    cnid_t did = 0;
    int fd;
    int rc;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0
            || enum_one(obj, vid, did, 1) != AFP_OK
            || getrlimit(RLIMIT_NOFILE, &rl) != 0
            || (fd = open("/dev/null", O_RDONLY)) < 0) {
        goto out;
    }

    /* fd is the lowest free descriptor: with the soft limit there, the
     * restarted listing's opendir() fails, for root as well. A volume that
     * follows symlinks enters the directory with chdir() alone, which takes
     * no descriptor. A change of the folder's times has the restarted
     * listing read the folder. */
    close(fd);
    low = rl;
    low.rlim_cur = (rlim_t)fd;
    vol->v_flags |= AFPVOL_FOLLOWSYM;

    if (utimensat(AT_FDCWD, cfrombstr(curdir->d_fullpath), NULL, 0) != 0) {
        goto out;
    }

    enumerate_stats_get(&before);

    if (setrlimit(RLIMIT_NOFILE, &low) != 0) {
        goto out;
    }

    rc = enum_one(obj, vid, did, 1);

    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        goto out;
    }

    enumerate_stats_get(&after);

    /* the request reached the read, which failed */
    if (rc != AFPERR_MISC || after.reads - before.reads != 1
            || enum_rest(obj, vid, did) != 0) {
        goto out;
    }

    ret = 0;
out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief A read whose readdir() fails part-way fails, and the next batch
 *        reads the directory again
 */
int utest_enumerate_read_error_fails(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    struct enumerate_stats before;
    struct enumerate_stats after;
    DIR *dp = NULL;
    cnid_t did = 0;
    int rc;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0
            || (dp = opendir(vol->v_path)) == NULL) {
        goto out;
    }

    fault_inject_reset();
    fi.readdir.armed = 1;
    fi.readdir.errnum = EIO;

    /* the interposer must see this file's own call, else the test skips */
    if (readdir(dp) != NULL || fi.readdir.calls != 1) {
        ret = TEST_SKIP;
        goto out;
    }

    /* the listing's read takes one name, then fails with an error that has
     * no AFP result of its own */
    fi.readdir.fail_after = 1;
    enumerate_stats_get(&before);
    rc = enum_one(obj, vid, did, 1);
    fault_inject_reset();
    enumerate_stats_get(&after);

    if (rc == AFPERR_NODIR && after.reads - before.reads == 1
            && enum_rest(obj, vid, did) == 0) {
        ret = 0;
    }

out:
    fault_inject_reset();

    if (dp != NULL) {
        closedir(dp);
    }

    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief Let the volume root's first n folders of dir_names settle
 *
 * A stat fixes the ctime a filesystem sets lazily; the folder made last
 * settles last.
 *
 * @returns 0, -1 when a stat fails or the last folder does not settle
 */
static int enum_settle(const struct vol *vol, int n)
{
    char path[MAXPATHLEN + 1] = "";
    struct stat st;

    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s/%s", vol->v_path, dir_names[i]);

        if (stat(path, &st) != 0) {
            return -1;
        }
    }

    return settle(path);
}

/*!
 * @brief A listing of the volume root takes no slot: each request for the
 *        root reads it, and the eight folders' listings that fill the slots
 *        all serve again after it
 */
int utest_enumerate_root_kept_nowhere(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    struct enumerate_stats before;
    struct enumerate_stats mid;
    struct enumerate_stats after;
    cnid_t did[ENUM_DIRS] = { 0 };
    int ret = -1;

    /* the root settles too, so a listing of it kept anywhere would serve */
    if (enum_setup(obj, vid, did) != 0
            || enum_settle(vol, ENUM_DIRS - 1) != 0
            || settle(vol->v_path) != 0) {
        goto out;
    }

    /* A to H, settled, fill the session's eight slots */
    for (int i = 0; i < ENUM_DIRS - 1; i++) {
        if (enum_batch(obj, vid, did[i], 1) != AFP_OK) {
            goto out;
        }
    }

    enumerate_stats_get(&before);

    if (enumerate_range(obj, vid, DIRDID_ROOT, 1 << FILPBIT_FNUM,
                        1 << DIRPBIT_DID, 1, ENUM_BATCH) != AFP_OK
            || enumerate_range(obj, vid, DIRDID_ROOT, 1 << FILPBIT_FNUM,
                               1 << DIRPBIT_DID, 1, ENUM_BATCH) != AFP_OK) {
        goto out;
    }

    enumerate_stats_get(&mid);

    for (int i = 0; i < ENUM_DIRS - 1; i++) {
        if (enum_batch(obj, vid, did[i], 1) != AFP_OK) {
            goto out;
        }
    }

    enumerate_stats_get(&after);
    ret = mid.reads - before.reads == 2 && after.reads == mid.reads ? 0 : -1;
out:
    enum_teardown(obj, vid, did);
    return ret;
}

/*!
 * @brief Eight listings stay saved: two in interleaved batches read their
 *        directories once each, and six more leave the first one saved
 */
int utest_enumerate_interleaved_reads_once(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    struct enumerate_stats before;
    struct enumerate_stats mid;
    struct enumerate_stats after;
    cnid_t did[ENUM_DIRS] = { 0 };
    int ret = -1;

    /* a listing read within a granule of its folder's last change reads it
     * again at its next batch, so A and B settle first */
    if (enum_setup(obj, vid, did) != 0 || enum_settle(vol, 2) != 0) {
        goto out;
    }

    enumerate_stats_get(&before);

    /* A and B interleaved to their last batches: one read each */
    if (enum_list(obj, vid, did, 2) != 0) {
        goto out;
    }

    enumerate_stats_get(&mid);

    /* C to H make eight listings with A and B */
    for (int i = 2; i < ENUM_DIRS - 1; i++) {
        if (enum_batch(obj, vid, did[i], 1) != AFP_OK) {
            goto out;
        }
    }

    /* A's names are still saved: the batch past their end reads nothing */
    if (enum_batch(obj, vid, did[0], 1 + 3 * ENUM_BATCH) != AFPERR_NOOBJ) {
        goto out;
    }

    enumerate_stats_get(&after);

    if (mid.reads - before.reads != 2
            || after.reads - mid.reads != ENUM_DIRS - 3
            || after.rereads - before.rereads != 0) {
        goto out;
    }

    ret = 0;
out:
    enum_teardown(obj, vid, did);
    return ret;
}

/*!
 * @brief One entry from sindex, bitmap[] the file and folder bitmaps; the
 *        AFP result
 */
static int enum_at(AFPObj *obj, uint16_t vid, cnid_t did,
                   const uint16_t bitmap[2], uint32_t sindex)
{
    return enumerate_range(obj, vid, did, bitmap[0], bitmap[1], sindex, 1);
}

/*!
 * @brief A listing of one kind keeps its index when it is read again
 */
int utest_enumerate_one_kind_keeps_index(AFPObj *obj, uint16_t vid)
{
    /* the bitmaps of a files-only and of a folders-only listing */
    static const uint16_t kinds[2][2] = {
        { 1 << FILPBIT_FNUM, 0 },
        { 0, 1 << DIRPBIT_DID }
    };
    char folder[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 2, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));

    if (createdir(obj, vid, did, "folder-0") != AFP_OK
            || createdir(obj, vid, did, "folder-1") != AFP_OK) {
        goto out;
    }

    /* two entries of each kind: once the batch at index 3 ends the listing,
     * a change of the folder's times has index 2 asked again read the
     * folder anew and walk over its first name, a file or a folder */
    for (int i = 0; i < 2; i++) {
        const uint16_t *k = kinds[i];

        if (enum_at(obj, vid, did, k, 1) != AFP_OK
                || enum_at(obj, vid, did, k, 2) != AFP_OK
                || enum_at(obj, vid, did, k, 3) != AFPERR_NOOBJ
                || utimensat(AT_FDCWD, folder, NULL, 0) != 0
                || enum_at(obj, vid, did, k, 2) != AFP_OK
                || enum_at(obj, vid, did, k, 3) != AFPERR_NOOBJ) {
            goto out;
        }
    }

    ret = 0;
out:

    if (did != 0) {
        delete (obj, vid, did, "folder-0");
        delete (obj, vid, did, "folder-1");
    }

    remove_dir(obj, vid, dir_names[0], 2, did);
    return ret;
}

/*!
 * @brief A batch of the other kind at the saved index counts its own kind
 *        from the listing's first name
 */
int utest_enumerate_kind_change_rewinds(AFPObj *obj, uint16_t vid)
{
    static const uint16_t files[2] = { 1 << FILPBIT_FNUM, 0 };
    static const uint16_t folders[2] = { 0, 1 << DIRPBIT_DID };
    char folder[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 1, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));

    /* a settled folder keeps its listing from batch to batch */
    if (createdir(obj, vid, did, "folder-0") != AFP_OK
            || settle(folder) != 0) {
        goto out;
    }

    /* one file and one folder: each kind ends at index 2, which follows
     * the other kind's first batch */
    if (enum_at(obj, vid, did, files, 1) == AFP_OK
            && enum_at(obj, vid, did, folders, 2) == AFPERR_NOOBJ
            && enum_at(obj, vid, did, folders, 1) == AFP_OK
            && enum_at(obj, vid, did, files, 2) == AFPERR_NOOBJ) {
        ret = 0;
    }

out:

    if (did != 0) {
        delete (obj, vid, did, "folder-0");
    }

    remove_dir(obj, vid, dir_names[0], 1, did);
    return ret;
}

/*!
 * @brief Whether readdir() gives a name in a folder as a regular file
 */
static int readdir_gives_file(const char *path, const char *name)
{
    int file = 0;
#ifdef DT_REG
    const struct dirent *de;
    DIR *dp;

    if ((dp = opendir(path)) == NULL) {
        return 0;
    }

    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, name) == 0) {
            file = de->d_type == DT_REG;
            break;
        }
    }

    closedir(dp);
#else
    (void)path;
    (void)name;
#endif
    return file;
}

/*!
 * @brief A listing of files lists a name that readdir() gives as a file,
 *        whose cached entry is the folder's that held the name before;
 *        skipped where readdir() gives no kind
 */
int utest_enumerate_other_kind_entry_stats(AFPObj *obj, uint16_t vid)
{
    char folder[MAXPATHLEN + 1];
    char aside[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1] = "";
    char name[32];
    char moved[32];
    cnid_t did = 0;
    int ret = -1;
    snprintf(name, sizeof(name), ENUM_FILE, 3);
    snprintf(moved, sizeof(moved), "%s-aside", dir_names[0]);

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    snprintf(aside, sizeof(aside), "%s-aside", folder);

    /* a folder made through a request is cached, and a file takes its name
     * behind afpd once the folder moves out of the listing; the settled
     * folder keeps its listing for every batch */
    if (createdir(obj, vid, did, name) != AFP_OK || rename(path, aside) != 0
            || create_disk_file(path) != 0 || settle(folder) != 0) {
        goto out;
    }

    if (!readdir_gives_file(folder, name)) {
        ret = TEST_SKIP;
        goto out;
    }

    /* the four files take indexes 1 to 4 */
    if (enum_one(obj, vid, did, 1) == AFP_OK
            && enum_one(obj, vid, did, 2) == AFP_OK
            && enum_one(obj, vid, did, 3) == AFP_OK
            && enum_one(obj, vid, did, 4) == AFP_OK
            && enum_one(obj, vid, did, 5) == AFPERR_NOOBJ) {
        ret = 0;
    }

out:

    /* a folder entry left on the file's name refuses the delete */
    if (did != 0) {
        delete (obj, vid, did, name);
        unlink(path);
        delete (obj, vid, DIRDID_ROOT, moved);
    }

    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief The name at a position of a folder's listing, which afpd reads in
 *        readdir() order
 *
 * @param[in]  path  the folder
 * @param[in]  n     the position among its listing-entry names, from 0
 * @param[out] name  the name, empty when the folder holds fewer
 */
static void listed_name(const char *path, int n, char name[MAXPATHLEN + 1])
{
    struct dirent *de;
    DIR *dp;
    *name = '\0';

    if ((dp = opendir(path)) == NULL) {
        return;
    }

    while ((de = readdir(dp)) != NULL) {
        if (strncmp(de->d_name, "listing-entry-", 14) == 0 && n-- == 0) {
            snprintf(name, MAXPATHLEN + 1, "%s", de->d_name);
            break;
        }
    }

    closedir(dp);
}

/*!
 * @brief A name deleted after a batch returned it leaves the numbering: the
 *        next batch reads the folder again
 */
int utest_enumerate_deleted_name_rereads(AFPObj *obj, uint16_t vid)
{
    char first[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    listed_name(cfrombstr(curdir->d_fullpath), 0, first);

    /* one file per batch, then the first deleted: index 3 is past the two
     * names left, and index 2 lists the last of them */
    if (first[0] != '\0'
            && enum_one(obj, vid, did, 1) == AFP_OK
            && enum_one(obj, vid, did, 2) == AFP_OK
            && enum_one(obj, vid, did, 3) == AFP_OK
            && delete (obj, vid, did, first) == AFP_OK
            && enum_one(obj, vid, did, 3) == AFPERR_NOOBJ
            && enum_one(obj, vid, did, 2) == AFP_OK) {
        ret = 0;
    }

out:
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief A listing of the volume root, read at every request, lists each
 *        name once when a name readdir() gives as a file fails its stat at
 *        every call, as on a stale mount, and has the root's offspring
 *        counted again; skipped without the stat interposer or where
 *        readdir() gives no kind
 */
int utest_enumerate_root_failed_stat_once(AFPObj *obj, struct vol *vol)
{
    char lnames[1][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    char seen[64][MACFILELEN + 1];
    char path[MAXPATHLEN + 1];
    char mute[MAXPATHLEN + 1];
    char name[32];
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct stat st;
    uint32_t n = 0;
    int ours = 0;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/" ENUM_FILE, vol->v_path, 900 + i);

        if (create_disk_file(path) != 0) {
            goto out;
        }
    }

    /* the first of the three in readdir() order fails, two names after it */
    listed_name(vol->v_path, 0, mute);
    fault_inject_reset();
    fi.stat_name = mute;
    fi.stat_errno = EIO;

    /* the probe makes the call afpd makes for a listed name */
    if (!readdir_gives_file(vol->v_path, mute)
            || ostat(mute, &st, vol_syml_opt(vol)) == 0 || errno != EIO
            || fi.stat_calls != 1) {
        ret = TEST_SKIP;
        goto out;
    }

    enumerate_stats_get(&before);

    /* one name per batch to the end of the listing */
    while (n < 64 && enumerate_names_from(obj, vol->v_vid, DIRDID_ROOT,
                                          n + 1, lnames, unames, 1) == 1) {
        for (uint32_t i = 0; i < n; i++) {
            if (strcmp(seen[i], lnames[0]) == 0) {
                goto out;
            }
        }

        ours += strncmp(lnames[0], "listing-entry-9", 15) == 0;
        snprintf(seen[n++], sizeof(seen[0]), "%s", lnames[0]);
    }

    /* past the probe and the batch that left the name out, each later
     * request stats it again on its way to its index; no read of the root
     * counts as a continuation reread, and the name each request left out
     * has the root's offspring counted again */
    enumerate_stats_get(&after);
    ret = n < 64 && ours == 2 && fi.stat_calls > 2
          && after.rereads == before.rereads && vol->v_root->d_ctime == 0
          ? 0 : -1;
out:
    fault_inject_reset();

    for (int i = 0; i < 3; i++) {
        snprintf(name, sizeof(name), ENUM_FILE, 900 + i);
        delete (obj, vol->v_vid, DIRDID_ROOT, name);
    }

    return ret;
}

/*!
 * @brief A folder's listing that each batch reads again, as in the granule
 *        of the folder's last change, lists each name once when a name
 *        readdir() gives as a file fails its stat at every call; skipped
 *        without the stat or clock interposer or where readdir() gives no
 *        kind
 */
int utest_enumerate_reread_failed_stat_once(AFPObj *obj, struct vol *vol)
{
    char lnames[1][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    char seen[3][MACFILELEN + 1];
    char folder[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    char mute[MAXPATHLEN + 1];
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct timespec now;
    struct stat st;
    cnid_t did = 0;
    uint32_t n = 0;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, dir_names[0], 0, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s/%s", vol->v_path, dir_names[0]);

    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/" ENUM_FILE, folder, i);

        if (create_disk_file(path) != 0) {
            goto out;
        }
    }

    /* the first of the three in readdir() order fails, and the clock stays
     * in the second of the folder's ctime, so every batch reads it again */
    listed_name(folder, 0, mute);

    if (stat(folder, &st) != 0) {
        goto out;
    }

    fault_inject_reset();
    fi.stat_name = mute;
    fi.stat_errno = EIO;
    fi.clock_fake = 1;
    fi.clock_sec = st.st_ctime;

    /* the probes make the calls afpd makes */
    if (!readdir_gives_file(folder, mute)
            || ostat(mute, &st, vol_syml_opt(vol)) == 0 || errno != EIO
            || clock_gettime(CLOCK_REALTIME, &now) != 0
            || now.tv_sec != fi.clock_sec) {
        ret = TEST_SKIP;
        goto out;
    }

    enumerate_stats_get(&before);

    /* one name per batch to the end of the listing */
    while (n < 3 && enumerate_names_from(obj, vol->v_vid, did, n + 1, lnames,
                                         unames, 1) == 1) {
        for (uint32_t i = 0; i < n; i++) {
            if (strcmp(seen[i], lnames[0]) == 0) {
                goto out;
            }
        }

        snprintf(seen[n++], sizeof(seen[0]), "%s", lnames[0]);
    }

    /* the batch past the end read the folder too */
    enumerate_stats_get(&after);
    ret = n == 2 && after.reads - before.reads == 3 ? 0 : -1;
out:
    fault_inject_reset();
    remove_dir(obj, vol->v_vid, dir_names[0], 3, did);
    return ret;
}

/* the name at the volume root a dangling symlink in folder A points to */
#define ENUM_TARGET "listing-target"

/* folder A, its three files and a dangling symlink after them, and the
 * follow flag the volume had before dangling_setup() set it */
struct dangling {
    cnid_t did;
    int follow;
    char folder[MAXPATHLEN + 1];
    char link[MAXPATHLEN + 1];
};

/*!
 * @brief Folder A with three files and a symlink to ENUM_TARGET, which the
 *        volume root does not hold, on a volume that now follows symlinks,
 *        so the link's stat fails
 *
 * @returns 0, -1 when the setup fails
 */
static int dangling_setup(AFPObj *obj, struct vol *vol, struct dangling *dl)
{
    memset(dl, 0, sizeof(*dl));
    dl->follow = vol->v_flags & AFPVOL_FOLLOWSYM;

    if (make_dir(obj, vol->v_vid, dir_names[0], 3, &dl->did) != 0) {
        return -1;
    }

    snprintf(dl->folder, sizeof(dl->folder), "%s",
             cfrombstr(curdir->d_fullpath));
    snprintf(dl->link, sizeof(dl->link), "%s/" ENUM_FILE, dl->folder, 3);
    vol->v_flags |= AFPVOL_FOLLOWSYM;
    return symlink("../" ENUM_TARGET, dl->link);
}

/*!
 * @brief Remove what dangling_setup() made and give the volume its follow
 *        flag back
 */
static void dangling_teardown(AFPObj *obj, struct vol *vol,
                              const struct dangling *dl)
{
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | dl->follow;
    unlink(dl->link);
    remove_dir(obj, vol->v_vid, dir_names[0], 3, dl->did);
}

/*!
 * @brief A name whose stat fails, a dangling symlink on a volume that
 *        follows symlinks, leaves the numbering, for a batch asked again for
 *        an earlier index too, and has the folder's offspring counted again
 */
int utest_enumerate_failed_stat_leaves_index(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    struct dangling dl;
    int ret = -1;

    /* the folder settled, its listing serves every batch: the three files
     * take indexes 1 to 3 wherever readdir puts the link, index 3 asked
     * again too */
    if (dangling_setup(obj, vol, &dl) == 0 && settle(dl.folder) == 0
            && enum_one(obj, vid, dl.did, 1) == AFP_OK
            && enum_one(obj, vid, dl.did, 2) == AFP_OK
            && enum_one(obj, vid, dl.did, 3) == AFP_OK
            && enum_one(obj, vid, dl.did, 3) == AFP_OK
            && enum_one(obj, vid, dl.did, 4) == AFPERR_NOOBJ
            && curdir->d_did == dl.did && curdir->d_ctime == 0) {
        ret = 0;
    }

    dangling_teardown(obj, vol, &dl);
    return ret;
}

/*!
 * @brief A new pass of a listing that left a name out reads the folder
 *        again: a symlink whose target appeared is listed, although the
 *        folder kept its stamp
 */
int utest_enumerate_new_pass_restats(AFPObj *obj, struct vol *vol)
{
    uint16_t vid = vol->v_vid;
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct dangling dl;
    char target[MAXPATHLEN + 1];
    char name[32];
    int ret = -1;
    snprintf(target, sizeof(target), "%s/" ENUM_TARGET, vol->v_path);
    snprintf(name, sizeof(name), ENUM_FILE, 3);

    /* the first pass lists the three files and leaves the link out; its
     * target then appears outside the folder */
    if (dangling_setup(obj, vol, &dl) != 0 || settle(dl.folder) != 0
            || enum_one(obj, vid, dl.did, 1) != AFP_OK
            || enum_one(obj, vid, dl.did, 4) != AFPERR_NOOBJ
            || create_disk_file(target) != 0) {
        goto out;
    }

    enumerate_stats_get(&before);

    if (enum_one(obj, vid, dl.did, 1) == AFP_OK
            && enum_one(obj, vid, dl.did, 4) == AFP_OK) {
        enumerate_stats_get(&after);
        ret = after.reads - before.reads == 1 ? 0 : -1;
    }

out:
    /* the link goes through afpd, with the row its listing made, while its
     * target still makes it a file */
    delete (obj, vid, dl.did, name);
    unlink(target);
    dangling_teardown(obj, vol, &dl);
    return ret;
}

/*!
 * @brief A settled folder's listing serves every pass: a pass begun again,
 *        an index past the end asked twice, a batch that finds the end, and
 *        the passes after them read nothing
 */
int utest_enumerate_listing_serves_passes(AFPObj *obj, uint16_t vid)
{
    struct enumerate_stats before;
    struct enumerate_stats after;
    char folder[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));

    if (settle(folder) != 0 || enum_one(obj, vid, did, 1) != AFP_OK) {
        goto out;
    }

    enumerate_stats_get(&before);

    if (enum_one(obj, vid, did, 2) == AFP_OK
            && enum_one(obj, vid, did, 1) == AFP_OK
            && enum_one(obj, vid, did, 5) == AFPERR_NOOBJ
            && enum_one(obj, vid, did, 5) == AFPERR_NOOBJ
            && enum_one(obj, vid, did, 1) == AFP_OK
            && enum_one(obj, vid, did, 3) == AFP_OK
            && enum_one(obj, vid, did, 4) == AFPERR_NOOBJ
            && enum_one(obj, vid, did, 1) == AFP_OK) {
        enumerate_stats_get(&after);
        ret = after.reads == before.reads ? 0 : -1;
    }

out:
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief The entries a files-only listing of the volume root returns, one
 *        per batch
 */
static uint32_t root_files(AFPObj *obj, uint16_t vid)
{
    static const uint16_t files[2] = { 1 << FILPBIT_FNUM, 0 };
    uint32_t n = 0;

    while (enum_at(obj, vid, DIRDID_ROOT, files, n + 1) == AFP_OK) {
        n++;
    }

    return n;
}

/*!
 * @brief The virtual Icon ends a files-only listing of a volume root that
 *        holds a folder
 */
int utest_enumerate_icon_ends_files(AFPObj *obj, struct vol *vol)
{
    struct vi_lent lent;
    uint32_t plain;
    cnid_t did = 0;
    int ret = -1;

    if (vol->v_icon_rfork != NULL || real_icon_exists(vol)) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, dir_names[0], 0, &did) != 0) {
        goto out;
    }

    plain = root_files(obj, vol->v_vid);

    if (vi_lend(vol, &lent) == 0
            && root_files(obj, vol->v_vid) == plain + 1) {
        ret = 0;
    }

    vi_return(vol, &lent);
out:
    remove_dir(obj, vol->v_vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief The index of the virtual Icon in a listing of the volume root, one
 *        entry per batch
 *
 * @returns the index, 0 when the listing ends without the Icon
 */
static uint32_t icon_index(AFPObj *obj, uint16_t vid)
{
    char lnames[1][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    uint32_t n = 1;

    while (enumerate_names_from(obj, vid, DIRDID_ROOT, n, lnames, unames, 1)
            == 1) {
        if (strcmp(lnames[0], VIRTUAL_ICON_NAME) == 0) {
            return n;
        }

        n++;
    }

    return 0;
}

/*!
 * @brief A real Icon file made at the volume root after its listing reached
 *        the virtual Icon replaces it: a listing of the root lists the real
 *        file, which a dircache entry then holds, and no second Icon
 */
int utest_enumerate_real_icon_replaces(AFPObj *obj, struct vol *vol)
{
    char lnames[1][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    char path[MAXPATHLEN + 1];
    char icon[] = VIRTUAL_ICON_NAME;
    struct vi_lent lent;
    struct stat st;
    struct dir *entry;
    uint32_t icons = 0;
    uint32_t count = 0;
    uint32_t n;
    int ret = -1;

    if (vol->v_icon_rfork != NULL || real_icon_exists(vol)) {
        return TEST_SKIP;
    }

    if (vi_lend(vol, &lent) != 0) {
        vi_return(vol, &lent);
        return -1;
    }

    snprintf(path, sizeof(path), "%s/" VIRTUAL_ICON_NAME, vol->v_path);

    /* an entry an earlier test left under the name would stand in for the
     * real file's stat */
    if ((entry = dircache_search_by_name(vol, vol->v_root, icon,
                                         strlen(icon))) != NULL) {
        dir_remove(vol, entry, 0);
    }

    /* the root's n names, the virtual Icon last, then the real file in its
     * place among them */
    if ((n = icon_index(obj, vol->v_vid)) != 0
            && create_disk_file(path) == 0 && stat(path, &st) == 0) {
        while (enumerate_names_from(obj, vol->v_vid, DIRDID_ROOT, count + 1,
                                    lnames, unames, 1) == 1) {
            icons += strcmp(lnames[0], VIRTUAL_ICON_NAME) == 0;
            count++;
        }

        ret = count == n && icons == 1
              && (entry = dircache_search_by_name(vol, vol->v_root, icon,
                                                  strlen(icon))) != NULL
              && entry->dcache_ino == st.st_ino ? 0 : -1;
    }

    /* FPDelete takes the real file's entry and row with it */
    delete (obj, vol->v_vid, DIRDID_ROOT, icon);
    unlink(path);
    vi_return(vol, &lent);
    return ret;
}

/*!
 * @brief A file whose hex-encoded name decodes to a vetoed one leaves the
 *        listing that converts it
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when a batch listed the decoded name, -1 when the setup
 *          failed, TEST_SKIP on a volume without the conversion
 */
int utest_enumerate_dehex_vetoed_leaves(AFPObj *obj, struct vol *vol)
{
    /* "t:2ev" decodes to the vetoed "t.v" */
    static char names[3][6] = { "t:2ev", "other", "t.v" };
    static char veto[] = "t.v/";
    char lnames[3][MACFILELEN + 1];
    char unames[3][UTF8FILELEN_EARLY + 1];
    char path[MAXPATHLEN + 1];
    uint16_t vid = vol->v_vid;
    int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    char *saved_veto = vol->v_veto;
    const struct dir *folder = NULL;
    cnid_t did = 0;
    int fd;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA
            || make_dir(obj, vid, dir_names[0], 0, &did) != 0) {
        ret = vol->v_adouble != AD_VERSION_EA ? TEST_SKIP : -1;
        goto out;
    }

    folder = curdir;

    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 names[i]);

        if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
            goto out;
        }

        close(fd);
    }

    vol->v_veto = veto;
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    /* the converting batch lists the other file alone, and none follows */
    ret = enumerate_names(obj, vid, did, lnames, unames, 3) == 1
          && strcmp(unames[0], names[1]) == 0
          && enum_batch(obj, vid, did, 2) == AFPERR_NOOBJ ? 0 : 1;
out:
    vol->v_veto = saved_veto;
    vol->v_flags |= noconv;

    for (int i = 0; folder != NULL && i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 names[i]);
        unlink(path);
    }

    remove_dir(obj, vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief A cached link whose decoded name fails its stat leaves the listing
 *        that renames it, and its CNID row keeps its old name
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the link was listed or its row changed, -1 when the
 *          setup failed, TEST_SKIP on a volume without the conversion
 */
int utest_enumerate_dehex_gone_leaves(AFPObj *obj, struct vol *vol)
{
    /* "x:2ey" decodes to "x.y" */
    static char names[2][6] = { "x:2ey", "x.y" };
    char path[MAXPATHLEN + 1];
    uint16_t vid = vol->v_vid;
    int flags = vol->v_flags & (AFPVOL_NOV2TOEACONV | AFPVOL_FOLLOWSYM);
    const struct dir *folder = NULL;
    const struct dir *entry;
    cnid_t did = 0;
    cnid_t id;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA
            || make_dir(obj, vid, dir_names[0], 0, &did) != 0) {
        ret = vol->v_adouble != AD_VERSION_EA ? TEST_SKIP : -1;
        goto out;
    }

    folder = curdir;
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
             names[0]);
    /* a dangling link, listed and cached as a file while the volume
     * neither converts nor follows links */
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | AFPVOL_NOV2TOEACONV;

    if (symlink("nowhere", path) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK
            || (entry = dircache_search_by_name(vol, folder, names[0], 5))
            == NULL) {
        goto out;
    }

    id = entry->d_did;
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | AFPVOL_FOLLOWSYM;
    ret = enum_batch(obj, vid, did, 1) == AFPERR_NOOBJ
          && cnid_get(vol->v_cdb, did, names[0], 5) == id ? 0 : 1;
out:
    vol->v_flags = (vol->v_flags & ~(AFPVOL_NOV2TOEACONV | AFPVOL_FOLLOWSYM))
                   | flags;

    for (int i = 0; folder != NULL && i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath),
                 names[i]);
        unlink(path);
    }

    remove_dir(obj, vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief movecwd() enters a walking volume's root, and a folder below it,
 *        without getcwd()
 */
int utest_movecwd_skips_getcwd(AFPObj *obj, struct vol *vol)
{
    char buf[MAXPATHLEN + 1];
    struct dir *sub;
    cnid_t did = 0;
    int ret = -1;

    /* a volume walks when afp_openvol() opened its root */
    if (vol->v_rootfd < 0 || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, dir_names[0], 0, &did) != 0) {
        goto out;
    }

    sub = curdir;
    fault_inject_reset();
    /* count every getcwd(), failing none */
    fi.getcwd.armed = 1;
    fi.getcwd.fail_after = -1;

    /* the interposer must see this file's own call, else the test skips */
    if (getcwd(buf, sizeof(buf)) == NULL || fi.getcwd.calls != 1) {
        ret = TEST_SKIP;
        goto out;
    }

    fi.getcwd.calls = 0;

    if (movecwd(vol, vol->v_root) == 0 && movecwd(vol, sub) == 0
            && fi.getcwd.calls == 0) {
        ret = 0;
    }

out:
    fault_inject_reset();
    remove_dir(obj, vol->v_vid, dir_names[0], 0, did);
    return ret;
}

/*!
 * @brief movecwd() into a folder below a walking volume's root succeeds
 *        with no descriptor free
 */
int utest_movecwd_at_descriptor_limit(AFPObj *obj, struct vol *vol)
{
#ifdef __APPLE__
    /* macOS's getcwd() takes a descriptor */
    (void)obj;
    (void)vol;
    return TEST_SKIP;
#else
    struct rlimit rl;
    struct rlimit low;
    struct dir *sub;
    cnid_t did = 0;
    int fd;
    int rc;
    int ret = -1;

    if (vol->v_rootfd < 0) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, dir_names[0], 0, &did) != 0
            || getrlimit(RLIMIT_NOFILE, &rl) != 0
            || (fd = open("/dev/null", O_RDONLY)) < 0) {
        goto out;
    }

    sub = curdir;
    /* fd is the lowest free descriptor: with the soft limit there, the walk
     * cannot open the folder and falls back to chdir() and getcwd() */
    close(fd);
    low = rl;
    low.rlim_cur = (rlim_t)fd;

    if (setrlimit(RLIMIT_NOFILE, &low) != 0) {
        goto out;
    }

    rc = movecwd(vol, vol->v_root) == 0 && movecwd(vol, sub) == 0;

    if (setrlimit(RLIMIT_NOFILE, &rl) == 0 && rc) {
        ret = 0;
    }

out:
    remove_dir(obj, vol->v_vid, dir_names[0], 0, did);
    return ret;
#endif
}

/*!
 * @brief On macOS, illumos and Solaris every volume that refuses symlinks
 *        walks, so afp_openvol() holds the test volume's root
 *
 * @returns 0, 1 without the root, or TEST_SKIP where a volume may not walk
 */
int utest_movecwd_volume_walks(const struct vol *vol)
{
    /* the walk needs O_SEARCH, which macOS SDKs before 13 lack */
#if (defined(__APPLE__) || defined(__sun)) && defined(O_SEARCH)
    return vol->v_rootfd >= 0 ? 0 : 1;
#else
    (void)vol;
    return TEST_SKIP;
#endif
}

/*!
 * @brief movecwd() refuses a folder below a volume root made unsearchable
 *        after the volume opened
 *
 * @returns 0, -1 when the change succeeded or the setup failed, TEST_SKIP
 *          for root where no other user can be taken on
 */
int utest_movecwd_rechecks_root(AFPObj *obj, struct vol *vol)
{
    struct stat st;
    struct dir *sub;
    uid_t euid = geteuid();
    cnid_t did = 0;
    int rc = 0;
    int ret = -1;

    if (make_dir(obj, vol->v_vid, dir_names[0], 0, &did) != 0
            || stat(vol->v_path, &st) != 0) {
        goto out;
    }

    sub = curdir;

    if (chmod(vol->v_path, 0) != 0) {
        goto out;
    }

    /* no permission bit refuses root, so root changes directory as uid 1 */
    if (euid == 0 && seteuid(1) != 0) {
        ret = TEST_SKIP;
    } else {
        errno = 0;
        rc = movecwd(vol, sub) == -1 && errno == EACCES;

        if (euid == 0 && seteuid(0) != 0) {
            rc = 0;
        }
    }

    chmod(vol->v_path, st.st_mode & 07777);

    if (rc) {
        ret = 0;
    }

out:
    remove_dir(obj, vol->v_vid, dir_names[0], 0, did);
    return ret;
}

/* whether the EA layout keeps the resource fork as an EA of the file, with no
 * ._ fork file */
#ifdef HAVE_EAFD
#define CONV_FORK_IS_EA true
#else
#define CONV_FORK_IS_EA false
#endif

/*!
 * @brief Make a file with a version 2 AppleDouble file behind the server's back
 *
 * @param[in] vol     volume of the file
 * @param[in] path    file to make
 * @param[in] finder  give its header the type and creator TEXTttxt
 * @param[in] fork    give it a resource fork of four bytes
 * @returns 0, or -1 when a step failed
 */
static int conv_make_v2(struct vol *vol, const char *path, bool finder,
                        bool fork)
{
    const int saved_adouble = vol->v_adouble;
    struct adouble ad;
    char *finfo;
    int ret = -1;
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);
    ad_init(&ad, vol);

    if (create_disk_file(path) != 0
            || ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RF | ADFLAGS_RDWR
                       | ADFLAGS_CREATE, 0666) != 0) {
        goto out;
    }

    finfo = ad_entry(&ad, ADEID_FINDERI);

    if ((!finder || finfo != NULL)
            && (!fork || ad_write(&ad, ADEID_RFORK, 0, 0, "fork", 4) == 4)) {
        if (finder) {
            memcpy(finfo, "TEXTttxt", 8);
        }

        ret = ad_flush(&ad) == 0 ? 0 : -1;
    }

    ad_close(&ad, ADFLAGS_HF | ADFLAGS_RF);
out:
    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    return ret;
}

/*!
 * @brief A failed conversion write keeps the version 2 file and its hex name
 *
 * A version 2 header replaces a metadata EA of defaults, from a write open or
 * the conversion's own open of a dot file on a volume with invisible dots.
 *
 * @returns 0, 1 when version 2 data went, a name changed or defaults stayed,
 *          -1 on a failed setup, TEST_SKIP off the EA layout or the injector,
 *          or where EAs go through another call than fsetxattr(), as
 *          FreeBSD's extattr_set_fd()
 */
int utest_enumerate_conversion_keeps_v2_data(struct vol *vol)
{
    /* the last name is the first one decoded, which a rename would give */
    const char *names[] = {
        "conv:2efork", "convmeta", "convplain", ".convdot", "conv.fork"
    };
    const int n = sizeof(names) / sizeof(names[0]);
    const int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    const int options = vol->v_ad_options;
    char dir[MAXPATHLEN + 16];
    char addir[MAXPATHLEN + 32];
    char path[5][MAXPATHLEN + 32];
    char adfile[5][MAXPATHLEN + 48];
    char sidecar[MAXPATHLEN + 48];
    char finfo[2][8] = { { 0 } };
    struct adouble ad;
    struct stat st;
    bool kept[2] = { false, false };
    bool gone[2] = { false, false };
    bool named = false;
    int cwd = -1;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)
            || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    snprintf(dir, sizeof(dir), "%s/convkeep", vol->v_path);
    snprintf(addir, sizeof(addir), "%s/.AppleDouble", dir);

    for (int i = 0; i < n; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/%s", dir, names[i]);
        snprintf(adfile[i], sizeof(adfile[i]), "%s/%s", addir, names[i]);
    }

    if (mkdir(dir, 0755) != 0 || conv_make_v2(vol, path[0], false, true) != 0 //NOSONAR c:S2612: the test needs this mode
            || conv_make_v2(vol, path[1], true, false) != 0
            || conv_make_v2(vol, path[2], true, false) != 0
            || conv_make_v2(vol, path[3], true, false) != 0) {
        goto out;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path[2], ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        goto out;
    }

    ad_close(&ad, ADFLAGS_HF);
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    /* a user at quota: every write of the fork, then of the metadata, fails */
    for (int i = 0; i < 2; i++) {
        struct fi_call *call = i == 0 ? &fi.pwrite : &fi.fsetxattr;
        fault_inject_reset();
        call->armed = 1;
        call->errnum = EDQUOT;
        call->fail_more = 100;

        if (stat(path[i], &st) == 0) {
            (void)ad_convert(path[i], &st, vol, NULL);
        }

        const int seen = call->calls;
        fault_inject_reset();
        kept[i] = stat(adfile[i], &st) == 0;

        if (seen == 0) {
            ret = TEST_SKIP;
            goto out;
        }
    }

    named = stat(path[0], &st) == 0;

    if (stat(path[2], &st) == 0) {
        (void)ad_convert(path[2], &st, vol, NULL);
    }

    /* a listing converts a name in its folder */
    vol->v_ad_options |= ADVOL_INVDOTS;

    if ((cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0
            || chdir(dir) != 0) { //NOSONAR c:S5847: the test's own fixture
        goto out;
    }

    if (stat(names[3], &st) == 0) {
        (void)ad_convert(names[3], &st, vol, NULL);
    }

    if (fchdir(cwd) != 0) {
        goto out;
    }

    vol->v_ad_options = options;

    for (int i = 0; i < 2; i++) {
        const int k = 2 + i;
        gone[i] = stat(adfile[k], &st) != 0 && errno == ENOENT;
        ad_init(&ad, vol);

        if (ad_metadata(path[k], 0, &ad) == 0) {
            if (ad_entry(&ad, ADEID_FINDERI) != NULL) {
                memcpy(finfo[i], ad_entry(&ad, ADEID_FINDERI), 8);
            }

            ad_close(&ad, ADFLAGS_HF);
        }
    }

    ret = kept[0] && kept[1] && named && gone[0] && gone[1]
          && memcmp(finfo[0], "TEXTttxt", 8) == 0
          && memcmp(finfo[1], "TEXTttxt", 8) == 0 ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "version 2 conversion: kept after a failed fork "
                        "write %d, its name %d, after a failed metadata write %d; "
                        "over defaults the version 2 file gone %d, type %.4s; over "
                        "a new dot file EA gone %d, type %.4s\n", kept[0], named,
                kept[1], gone[0], finfo[0], gone[1], finfo[1]);
    }

out:

    if (cwd >= 0) {
        if (fchdir(cwd) != 0) {
            fprintf(stderr, "version 2 conversion: cannot return to the "
                            "working directory\n");
        }

        close(cwd);
    }

    vol->v_ad_options = options;
    fault_inject_reset();
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;

    for (int i = 0; i < n; i++) {
        snprintf(sidecar, sizeof(sidecar), "%s/._%s", dir, names[i]);
        unlink(sidecar);
        unlink(adfile[i]);
        unlink(path[i]);
    }

    rmdir(addir);
    rmdir(dir);
    return ret;
}

/*!
 * @brief Give a file's version 2 header a comment, behind the server's back
 *
 * @param[in] vol   volume of the file
 * @param[in] path  file with a version 2 file
 * @param[in] text  the comment
 * @returns 0, or -1 when a step failed
 */
static int conv_v2_comment(struct vol *vol, const char *path,
                           const char *text)
{
    const int saved_adouble = vol->v_adouble;
    const size_t len = strlen(text);
    struct adouble ad;
    char *entry;
    int ret = -1;
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR) == 0) {
        if ((entry = ad_entry(&ad, ADEID_COMMENT)) != NULL) {
            ad_setentrylen(&ad, ADEID_COMMENT, len);
            memcpy(entry, text, len);
            ret = ad_flush(&ad) == 0 ? 0 : -1;
        }

        ad_close(&ad, ADFLAGS_HF);
    }

    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    return ret;
}

/*!
 * @brief The comment of a file without a metadata EA survives its conversion
 *
 * @param[in] vol     volume that converts
 * @param[in] path    file to make, and to remove
 * @param[in] adfile  its version 2 file
 * @returns 0, 1 when the comment went or the version 2 file stayed, -1 when
 *          the setup failed
 */
static int conv_bare_comment(struct vol *vol, const char *path,
                             const char *adfile)
{
    static const char note[] = "a note from long ago";
    const size_t len = strlen(note);
    struct adouble ad;
    struct stat st;
    const char *entry;
    bool kept = false;
    bool gone;

    if (conv_make_v2(vol, path, true, false) != 0
            || conv_v2_comment(vol, path, note) != 0 || stat(path, &st) != 0) {
        return -1;
    }

    (void)ad_convert(path, &st, vol, NULL);
    gone = stat(adfile, &st) != 0 && errno == ENOENT;
    ad_init(&ad, vol);

    if (ad_metadata(path, 0, &ad) == 0) {
        kept = ad_getentrylen(&ad, ADEID_COMMENT) == (ssize_t)len
               && (entry = ad_entry(&ad, ADEID_COMMENT)) != NULL
               && memcmp(entry, note, len) == 0;
        ad_close(&ad, ADFLAGS_HF);
    }

    unlink(path);

    if (!gone || !kept) {
        fprintf(stderr, "version 2 conversion of a comment: the version 2 file "
                        "gone %d, the comment kept %d\n", gone, kept);
        return 1;
    }

    return 0;
}

/*!
 * @brief Convert a file with the version 2 fork "fork" beside a fork that holds
 *        two bytes
 *
 * @param[in] vol     volume that converts
 * @param[in] path    file to make, and to remove
 * @param[in] adfile  its version 2 file
 * @param[in] held    the two bytes the EA-form fork holds
 * @param[in] want    what that fork holds after the conversion
 * @returns 0, 1 when it holds something else or the version 2 file stayed, -1
 *          when the setup failed
 */
static int conv_fork_leg(struct vol *vol, const char *path, const char *adfile,
                         const char *held, const char *want)
{
    const int rflags = ADFLAGS_RF | ADFLAGS_RDWR | ADFLAGS_SETSHRMD;
    struct adouble ad;
    struct stat st;
    char sidecar[MAXPATHLEN + 48];
    char data[16] = { 0 };
    ssize_t got = -1;
    bool gone;
    int made;

    if (conv_make_v2(vol, path, true, true) != 0) {
        return -1;
    }

    snprintf(sidecar, sizeof(sidecar), "%s", vol->ad_path(path, 0));
    ad_init(&ad, vol);

    if (ad_open(&ad, path, rflags | ADFLAGS_CREATE, 0666) != 0) {
        return -1;
    }

    made = ad_write(&ad, ADEID_RFORK, 0, 0, held, 2) == 2
           && ad_flush(&ad) == 0;
    ad_close(&ad, ADFLAGS_HF | ADFLAGS_RF);

    if (!made || stat(path, &st) != 0) {
        return -1;
    }

    (void)ad_convert(path, &st, vol, NULL);
    gone = stat(adfile, &st) != 0 && errno == ENOENT;
    ad_init(&ad, vol);

    if (ad_open(&ad, path, rflags) == 0) {
        got = ad_read(&ad, ADEID_RFORK, 0, data, sizeof(data) - 1);
        ad_close(&ad, ADFLAGS_HF | ADFLAGS_RF);
    }

    if (!CONV_FORK_IS_EA) {
        unlink(sidecar);
    }

    unlink(path);

    if (!gone || got != (ssize_t)strlen(want) || strcmp(data, want) != 0) {
        fprintf(stderr, "version 2 conversion beside a fork \"%s\": the "
                        "version 2 file gone %d, the fork \"%s\"\n", held, gone,
                data);
        return 1;
    }

    return 0;
}

/*!
 * @brief A labelled EA of defaults takes version 2's comment, type and creator
 *
 * It keeps its label, which a session's write left before the conversion. A
 * file without a metadata EA keeps its comment, and a fork that an unfinished
 * conversion left ends whole.
 *
 * @returns 0, 1 when the comment, type, label or fork is wrong or the version 2
 *          file stayed, -1 when the setup failed, TEST_SKIP off the EA layout
 */
int utest_enumerate_conversion_fills_defaults(struct vol *vol)
{
    static const char note[] = "the owner's note";
    const int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    char dir[MAXPATHLEN + 16];
    char path[MAXPATHLEN + 32];
    char adfile[MAXPATHLEN + 48];
    char addir[MAXPATHLEN + 32];
    char type[8] = { 0 };
    char comment[sizeof(note)] = { 0 };
    int label = 0;
    struct adouble ad;
    struct stat st;
    char *entry;
    bool gone;
    int ret = -1;

    if (vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    snprintf(dir, sizeof(dir), "%s/convfill", vol->v_path);
    snprintf(path, sizeof(path), "%s/doc", dir);
    snprintf(addir, sizeof(addir), "%s/.AppleDouble", dir);
    snprintf(adfile, sizeof(adfile), "%s/doc", addir);

    if (mkdir(dir, 0755) != 0 || conv_make_v2(vol, path, true, false) != 0 //NOSONAR c:S2612: the test needs this mode
            || conv_v2_comment(vol, path, note) != 0) {
        goto out;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        goto out;
    }

    /* a session saw the defaults and gave the file a label */
    if ((entry = ad_entry(&ad, ADEID_FINDERI)) != NULL) {
        memset(entry, 0, 8);
        entry[FINDERINFO_FRFLAGOFF] = 0x01;
        entry[FINDERINFO_FRFLAGOFF + 1] = 0x04;
    }

    if (entry == NULL || ad_flush(&ad) != 0) {
        ad_close(&ad, ADFLAGS_HF);
        goto out;
    }

    ad_close(&ad, ADFLAGS_HF);
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    if (stat(path, &st) != 0) {
        goto out;
    }

    (void)ad_convert(path, &st, vol, NULL);
    gone = stat(adfile, &st) != 0 && errno == ENOENT;
    ad_init(&ad, vol);

    if (ad_metadata(path, 0, &ad) == 0) {
        if ((entry = ad_entry(&ad, ADEID_FINDERI)) != NULL) {
            memcpy(type, entry, sizeof(type));
            label = entry[FINDERINFO_FRFLAGOFF + 1] & FINDERINFO_COLOR;
        }

        if (ad_getentrylen(&ad, ADEID_COMMENT) == (ssize_t)strlen(note)
                && (entry = ad_entry(&ad, ADEID_COMMENT)) != NULL) {
            memcpy(comment, entry, strlen(note));
        }

        ad_close(&ad, ADFLAGS_HF);
    }

    ret = gone && memcmp(type, "TEXTttxt", 8) == 0 && strcmp(comment, note) == 0
          && label == 0x04 ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "version 2 conversion over a labelled EA: the version "
                        "2 file gone %d, type %.4s, comment \"%s\", label %d\n",
                gone, type, comment, label >> 1);
        goto out;
    }

    unlink(path);
    ret = conv_bare_comment(vol, path, adfile);

    /* "fork" cut in two is an unfinished conversion's, other bytes are not */
    if (ret == 0) {
        ret = conv_fork_leg(vol, path, adfile, "fo", "fork");
    }

    if (ret == 0) {
        ret = conv_fork_leg(vol, path, adfile, "xy", "xy");
    }

out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    unlink(adfile);
    unlink(path);
    rmdir(addir);
    rmdir(dir);
    return ret;
}

/*!
 * @brief Whether a listing keeps the locks of a file the session holds open
 *
 * @param[in]     obj     session
 * @param[in,out] vol     test volume, whose conversion flag the call restores
 * @param[in]     folder  name of the folder the call makes and removes
 * @param[in]     seen    list the folder before the open, so that the
 *                        dircache knows the file
 * @returns 0, 1 when the open fork's lock went, -1 when the setup failed
 */
static int listing_keeps_held_locks(AFPObj *obj, struct vol *vol,
                                    const char *folder, bool seen)
{
    const int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    const uint16_t vid = vol->v_vid;
    char path[MAXPATHLEN + 32];
    char adfile[MAXPATHLEN + 48];
    char addir[MAXPATHLEN + 32];
    uint16_t refnum = 0;
    cnid_t did = 0;
    int before;
    int after;
    int ret = -1;
    snprintf(path, sizeof(path), "%s/%s/held", vol->v_path, folder);
    snprintf(addir, sizeof(addir), "%s/%s/.AppleDouble", vol->v_path, folder);
    snprintf(adfile, sizeof(adfile), "%s/held", addir);

    if (make_dir(obj, vid, folder, 0, &did) != 0
            || conv_make_v2(vol, path, true, true) != 0) {
        goto out;
    }

    if (seen) {
        vol->v_flags |= AFPVOL_NOV2TOEACONV;
        (void)enum_batch(obj, vid, did, 1);
        vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    }

    if (openfork(obj, vid, did, "held", OPENFORK_DATA,
                 OPENACC_RD | OPENACC_WR, &refnum) != AFP_OK) {
        goto out;
    }

    /* a peer meets the open fork's lock, which no listing may drop */
    before = peer_try_lock(path, F_WRLCK, AD_FILELOCK_OPEN_WR, 1);
    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    (void)enum_batch(obj, vid, did, 1);
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    after = peer_try_lock(path, F_WRLCK, AD_FILELOCK_OPEN_WR, 1);
    ret = before == 0 && after == 0 ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "listing a held file%s: its lock held before %d, "
                        "after %d\n", seen ? " the dircache knows" : "",
                before == 0, after == 0);
    }

out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;

    if (refnum != 0) {
        closefork(obj, refnum);
    }

    unlink(adfile);
    rmdir(addir);

    if (did != 0) {
        delete (obj, vid, did, "held");
    }

    remove_dir(obj, vid, folder, 0, did);
    return ret;
}

/*!
 * @brief A listing converts no file the session holds open, whether or not
 *        the dircache knows the file
 *
 * The conversion's close of its own descriptor would drop the session's locks.
 *
 * @returns 0, 1 when the open fork's lock went, -1 when the setup failed,
 *          TEST_SKIP off the EA layout
 */
int utest_enumerate_conversion_keeps_held_locks(AFPObj *obj, struct vol *vol)
{
    int ret;

    if (vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    ret = listing_keeps_held_locks(obj, vol, "convheld", false);
    return ret == 0 ? listing_keeps_held_locks(obj, vol, "convseen", true)
           : ret;
}

/*!
 * @brief A conversion cut short after its open made the metadata EA is done
 *        again in full
 *
 * The EA the cut attempt made holds a new header, with a dot file's invisible
 * flag on a volume with invisible dots, which the retry must not keep as the
 * user's own Finder data.
 *
 * @returns 0, 1 when the retry kept the cut attempt's header, -1 on a failed
 *          setup, TEST_SKIP off the EA layout or the injector, or where EAs go
 *          through another call than fsetxattr()
 */
int utest_enumerate_conversion_retried_whole(struct vol *vol)
{
    static const char name[] = ".convhalf";
    const uint32_t made = 1000000000;
    const int noconv = vol->v_flags & AFPVOL_NOV2TOEACONV;
    const int options = vol->v_ad_options;
    const int saved_adouble = vol->v_adouble;
    char dir[MAXPATHLEN + 16];
    char path[MAXPATHLEN + 32];
    char addir[MAXPATHLEN + 32];
    char adfile[MAXPATHLEN + 48];
    struct adouble ad;
    struct stat st;
    uint32_t date = 0;
    int cwd = -1;
    int seen;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)
            || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    snprintf(dir, sizeof(dir), "%s/convhalf", vol->v_path);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    snprintf(addir, sizeof(addir), "%s/.AppleDouble", dir);
    snprintf(adfile, sizeof(adfile), "%s/%s", addir, name);

    if (mkdir(dir, 0755) != 0 || conv_make_v2(vol, path, true, false) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    /* a creation date of the version 2 header's own, which only a whole
     * conversion carries over */
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);
    ad_init(&ad, vol);
    const int opened = ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR);

    if (opened == 0) {
        ad_setdate(&ad, AD_DATE_CREATE | AD_DATE_UNIX, made);
        (void)ad_flush(&ad);
        ad_close(&ad, ADFLAGS_HF);
    }

    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);

    if (opened != 0) {
        goto out;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    vol->v_ad_options |= ADVOL_INVDOTS;

    if ((cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0
            || chdir(dir) != 0) { //NOSONAR c:S5847: the test's own fixture
        goto out;
    }

    /* the open's write of the new header passes, the header's copy fails */
    fault_inject_reset();
    fi.fsetxattr.armed = 1;
    fi.fsetxattr.fail_after = 1;
    fi.fsetxattr.errnum = EDQUOT;

    if (stat(name, &st) == 0) {
        (void)ad_convert(name, &st, vol, NULL);
    }

    seen = fi.fsetxattr.calls;
    fault_inject_reset();

    if (seen < 2) {
        ret = TEST_SKIP;
        goto out;
    }

    if (stat(name, &st) == 0) {
        (void)ad_convert(name, &st, vol, NULL);
    }

    ad_init(&ad, vol);

    if (ad_metadata(name, 0, &ad) == 0) {
        (void)ad_getdate(&ad, AD_DATE_CREATE | AD_DATE_UNIX, &date);
        ad_close(&ad, ADFLAGS_HF);
    }

    ret = date == made ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "conversion retried after a cut one: creation date "
                        "%u, not %u\n", (unsigned int)date, (unsigned int)made);
    }

out:

    if (cwd >= 0) {
        (void)fchdir(cwd);
        close(cwd);
    }

    fault_inject_reset();
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    vol->v_ad_options = options;
    unlink(adfile);
    rmdir(addir);
    unlink(path);
    rmdir(dir);
    return ret;
}

/*!
 * @brief A user's conversion quietly passes over a file it may not write
 *
 * The fork and version 2 files must be the owner's, of one link and no
 * symlink; a fork that cannot take the file's group gets no group bits.
 *
 * @param[in,out] obj  the test session
 * @param[in,out] vol  a volume of the EA layout
 * @returns 0, 1 when a conversion went wrong, -1 when the setup failed,
 *          TEST_SKIP off the EA layout, without root or a volume, or where
 *          the resource fork is an EA of the file (HAVE_EAFD), with no fork
 *          file to own
 */
int utest_enumerate_conversion_needs_own_fork(AFPObj *obj, struct vol *vol)
{
    static const char *const names[] = {
        "ro", "seeded", "group", "dangling", "linked", "foreign"
    };
    const int noconv = vol ? vol->v_flags & AFPVOL_NOV2TOEACONV : 0;
    const int adopts = vol ? vol->v_ad_options : 0;
    char dir[MAXPATHLEN + 16];
    char adpath[MAXPATHLEN + 32] = "";
    char target[MAXPATHLEN + 32] = "";
    char extra[MAXPATHLEN + 32] = "";
    char path[6][MAXPATHLEN + 32];
    char adfile[6][MAXPATHLEN + 48];
    char sidecar[6][MAXPATHLEN + 48];
    char logpath[64] = "";
    struct adouble ad;
    struct stat root;
    struct stat st[6];
    struct stat seeded;
    bool ro_logged = true;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || vol->v_adouble != AD_VERSION_EA
            || CONV_FORK_IS_EA) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0 || conf_mklog(logpath, sizeof(logpath))
            != 0) {
        return -1;
    }

    snprintf(dir, sizeof(dir), "%s/convfork", vol->v_path);
    snprintf(target, sizeof(target), "%s/target", dir);
    snprintf(extra, sizeof(extra), "%s/extra", dir);

    for (int i = 0; i < 6; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/%s", dir, names[i]);
        snprintf(adfile[i], sizeof(adfile[i]), "%s/.AppleDouble/%s", dir,
                 names[i]);
        snprintf(sidecar[i], sizeof(sidecar[i]), "%s/._%s", dir, names[i]);
    }

    /* uid 1's files: read-only, uid 2's fork file, a group of no member, a
     * dangling fork link, a second version 2 link, uid 2's version 2 file */
    if (chmod(vol->v_path, 0755) != 0 || mkdir(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(dir, 0777) != 0) { //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
        goto out;
    }

    for (int i = 0; i < 6; i++) {
        if (conv_make_v2(vol, path[i], true, true) != 0
                || chown(path[i], 1, i == 2 ? 65534 : 1) != 0
                || chmod(path[i], i == 0 ? 0444 : i == 2 ? 0640 : 0644) != 0
                || chmod(adfile[i], 0666) != 0) { //NOSONAR c:S2612: the test needs this mode
            goto out;
        }
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path[1], ADFLAGS_RF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        goto out;
    }

    ad_close(&ad, ADFLAGS_RF);
    snprintf(adpath, sizeof(adpath), "%s/.AppleDouble", dir);

    if (chown(sidecar[1], 2, 2) != 0 || chmod(sidecar[1], 0666) != 0 //NOSONAR c:S2612: the test needs this mode
            || stat(sidecar[1], &seeded) != 0 || chmod(adpath, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || symlink(target, sidecar[3]) != 0 || link(adfile[4], extra) != 0
            || chown(adfile[5], 2, 2) != 0) {
        goto out;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;
    vol->v_ad_options |= ADVOL_FOLLO_SYML;
    setuplog("default:info", logpath, true);

    if (act_as(obj, 1) != 0) {
        setuplog("default:note", "/dev/stderr", true);
        goto out;
    }

    for (int i = 0; i < 6; i++) {
        if (stat(path[i], &st[i]) == 0) {
            (void)ad_convert(path[i], &st[i], vol, NULL);
        }
    }

    if (act_as(obj, 0) != 0) {
        setuplog("default:note", "/dev/stderr", true);
        goto out;
    }

    setuplog("default:note", "/dev/stderr", true);
    ro_logged = conf_log_contains(logpath, "error creating metadata EA") != 0;
    ret = 0;

    /* the read-only file's version 2 file stays, with no error */
    if (stat(adfile[0], &st[0]) != 0 || ro_logged) {
        fprintf(stderr, "conversion of a read-only file: version 2 file %s, "
                        "error logged %d\n", stat(adfile[0], &st[0]) == 0 ? "kept"
                : "gone", ro_logged);
        ret = 1;
    }

    /* uid 2's fork file holds no data of the owner's */
    if (stat(adfile[1], &st[1]) != 0 || stat(sidecar[1], &st[1]) != 0
            || st[1].st_size != seeded.st_size) {
        fprintf(stderr, "conversion into another user's fork file: version 2 "
                        "file or fork file not as seeded\n");
        ret = 1;
    }

    /* the fork that keeps another group has no group bits */
    if (stat(sidecar[2], &st[2]) != 0 || (st[2].st_mode & 0777) != 0600) {
        fprintf(stderr, "conversion in a group of no member: fork mode "
                        "%04o\n", (unsigned int)(st[2].st_mode & 07777));
        ret = 1;
    }

    /* no fork file came through the link, and the version 2 file stays */
    if (lstat(target, &st[3]) == 0 || stat(adfile[3], &st[3]) != 0) {
        fprintf(stderr, "conversion through a link at a fork file's name: "
                        "the link's target %s\n", lstat(target, &st[3]) == 0
                ? "was made" : "is missing, and so is the version 2 file");
        ret = 1;
    }

    /* the two-link and uid 2's version 2 files stay, copied to no EA */
    for (int i = 4; i < 6; i++) {
        if (stat(adfile[i], &st[i]) != 0 || lstat(sidecar[i], &st[i]) == 0
                || sys_getxattr(path[i], AD_EA_META, NULL, 0) >= 0) {
            fprintf(stderr, "conversion of the version 2 file of %s: it %s\n",
                    names[i], stat(adfile[i], &st[i]) != 0 ? "went"
                    : lstat(sidecar[i], &st[i]) == 0 ? "made a fork file"
                    : "gave its header");
            ret = 1;
        }
    }

out:

    if (ret == -1) {
        fprintf(stderr, "conversion of files a user may not write: the setup "
                        "failed: %s\n", strerror(errno));
    }

    if (geteuid() != 0) {
        (void)act_as(obj, 0);
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    vol->v_ad_options = adopts;
    chmod(vol->v_path, root.st_mode & 07777);

    for (int i = 0; i < 6; i++) {
        unlink(sidecar[i]);
        unlink(adfile[i]);
        unlink(path[i]);
    }

    unlink(target);
    unlink(extra);
    rmdir(adpath);
    rmdir(dir);
    unlink(logpath);
    return ret;
}

/*!
 * @brief Root's conversion, as dbd -c runs it, keeps the files' owner rule
 *
 * A fork file or version 2 file not the file owner's stays as it is.
 *
 * @returns 0, 1 when root took a file not the owner's, -1 on a failed setup,
 *          TEST_SKIP off the EA layout, without root or a volume, or where
 *          the resource fork is an EA of the file (HAVE_EAFD), with no fork
 *          file to own
 */
int utest_enumerate_root_conversion_owner_rule(struct vol *vol)
{
    static const char *const names[] = { "seeded", "foreign" };
    const int noconv = vol ? vol->v_flags & AFPVOL_NOV2TOEACONV : 0;
    char dir[MAXPATHLEN + 16];
    char adpath[MAXPATHLEN + 32] = "";
    char path[2][MAXPATHLEN + 32];
    char adfile[2][MAXPATHLEN + 48];
    char sidecar[2][MAXPATHLEN + 48];
    struct adouble ad;
    struct stat root;
    struct stat st;
    struct stat seeded;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || vol->v_adouble != AD_VERSION_EA
            || CONV_FORK_IS_EA) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0) {
        return -1;
    }

    snprintf(dir, sizeof(dir), "%s/convroot", vol->v_path);
    snprintf(adpath, sizeof(adpath), "%s/.AppleDouble", dir);

    for (int i = 0; i < 2; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/%s", dir, names[i]);
        snprintf(adfile[i], sizeof(adfile[i]), "%s/%s", adpath, names[i]);
        snprintf(sidecar[i], sizeof(sidecar[i]), "%s/._%s", dir, names[i]);
    }

    /* uid 1's files with version 2 data and a fork: one with an empty fork
     * file of uid 2's at its name, one with a version 2 file of uid 2's */
    if (chmod(vol->v_path, 0755) != 0 || mkdir(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(dir, 0777) != 0) { //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
        goto out;
    }

    for (int i = 0; i < 2; i++) {
        if (conv_make_v2(vol, path[i], true, true) != 0
                || chown(path[i], 1, 1) != 0 || chmod(path[i], 0644) != 0 //NOSONAR c:S2612: the test needs this mode
                || chmod(adfile[i], 0666) != 0) { //NOSONAR c:S2612: the test needs this mode
            goto out;
        }
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path[0], ADFLAGS_RF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        goto out;
    }

    ad_close(&ad, ADFLAGS_RF);

    if (chown(sidecar[0], 2, 2) != 0 || stat(sidecar[0], &seeded) != 0
            || chown(adfile[1], 2, 2) != 0) {
        goto out;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    for (int i = 0; i < 2; i++) {
        if (stat(path[i], &st) == 0) {
            (void)ad_convert(path[i], &st, vol, NULL);
        }
    }

    ret = 0;

    /* uid 2's fork file holds no data of the owner's */
    if (stat(adfile[0], &st) != 0 || stat(sidecar[0], &st) != 0
            || st.st_size != seeded.st_size || st.st_uid != 2) {
        fprintf(stderr, "root's conversion into another user's fork file: "
                        "version 2 file or fork file not as seeded\n");
        ret = 1;
    }

    /* uid 2's version 2 file stays, its header in no EA */
    if (stat(adfile[1], &st) != 0 || lstat(sidecar[1], &st) == 0
            || sys_getxattr(path[1], AD_EA_META, NULL, 0) >= 0) {
        fprintf(stderr, "root's conversion of another user's version 2 file: "
                        "it %s\n", stat(adfile[1], &st) != 0 ? "went"
                : lstat(sidecar[1], &st) == 0 ? "made a fork file"
                : "gave its header");
        ret = 1;
    }

out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    chmod(vol->v_path, root.st_mode & 07777);

    for (int i = 0; i < 2; i++) {
        unlink(sidecar[i]);
        unlink(adfile[i]);
        unlink(path[i]);
    }

    rmdir(adpath);
    rmdir(dir);
    return ret;
}

/*!
 * @brief A user's conversion leaves the user's file alone where root alone
 *        writes one of its folders
 *
 * @param[in,out] obj     session, whose uid the call sets and restores
 * @param[in]     vol     volume that converts, its folder open to every user
 * @param[in]     dmode   mode of root's folder that holds the file
 * @param[in]     admode  mode of root's .AppleDouble folder there
 * @returns 0, 1 when the conversion made an EA or took the version 2 file, -1
 *          on a failed setup
 */
static int conv_closed_folder(AFPObj *obj, struct vol *vol, mode_t dmode,
                              mode_t admode)
{
    char dir[MAXPATHLEN + 16];
    char addir[MAXPATHLEN + 32];
    char path[MAXPATHLEN + 32];
    char adfile[MAXPATHLEN + 48];
    struct adouble ad;
    struct stat st;
    bool made = true;
    int ret = -1;
    snprintf(dir, sizeof(dir), "%s/convclosed", vol->v_path);
    snprintf(addir, sizeof(addir), "%s/.AppleDouble", dir);
    snprintf(path, sizeof(path), "%s/mine", dir);
    snprintf(adfile, sizeof(adfile), "%s/mine", addir);

    if (mkdir(dir, 0755) != 0 || conv_make_v2(vol, path, true, false) != 0
            || chown(path, 1, (gid_t) -1) != 0 || chown(adfile, 1, (gid_t) -1) != 0
            || chmod(path, 0644) != 0 || chmod(adfile, 0644) != 0
            || chmod(dir, dmode) != 0 || chmod(addir, admode) != 0
            || stat(path, &st) != 0 || act_as(obj, 1) != 0) {
        goto out;
    }

    (void)ad_convert(path, &st, vol, NULL);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ad_init(&ad, vol);

    if (ad_metadata(path, 0, &ad) == 0) {
        ad_close(&ad, ADFLAGS_HF);
    } else if (errno == ENOENT) {
        made = false;
    }

    ret = stat(adfile, &st) == 0 && !made ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "conversion in folders of mode %o and %o: metadata EA "
                        "made %d, or the version 2 file went\n",
                (unsigned int)dmode, (unsigned int)admode, made);
    }

out:
    unlink(adfile);
    unlink(path);
    rmdir(addir);
    rmdir(dir);
    return ret;
}

/*!
 * @brief A user's conversion leaves a writable file it does not own unconverted,
 *        and the user's own where the user may not write its folders
 *
 * @returns 0, 1 when the conversion made an EA or took the version 2 file, -1
 *          on a failed setup, TEST_SKIP without the EA layout, root or a volume
 */
int utest_enumerate_conversion_owner_only(AFPObj *obj, struct vol *vol)
{
    const int noconv = vol ? vol->v_flags & AFPVOL_NOV2TOEACONV : 0;
    char dir[MAXPATHLEN + 16];
    char addir[MAXPATHLEN + 32];
    char path[MAXPATHLEN + 32];
    char adfile[MAXPATHLEN + 48];
    char sidecar[MAXPATHLEN + 48];
    struct adouble ad;
    struct stat root;
    struct stat st;
    bool kept = false;
    bool made = true;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0) {
        return -1;
    }

    snprintf(dir, sizeof(dir), "%s/convowner", vol->v_path);
    snprintf(addir, sizeof(addir), "%s/.AppleDouble", dir);
    snprintf(path, sizeof(path), "%s/theirs", dir);
    snprintf(adfile, sizeof(adfile), "%s/theirs", addir);
    snprintf(sidecar, sizeof(sidecar), "%s/._theirs", dir);

    /* root's file and metadata, open to every user's writes */
    if (chmod(vol->v_path, 0755) != 0 || mkdir(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(dir, 0777) != 0 || conv_make_v2(vol, path, true, false) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || chmod(path, 0666) != 0 || chmod(addir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(adfile, 0666) != 0 || stat(path, &st) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    vol->v_flags &= ~AFPVOL_NOV2TOEACONV;

    if (act_as(obj, 1) != 0) {
        goto out;
    }

    (void)ad_convert(path, &st, vol, NULL);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    kept = stat(adfile, &st) == 0;
    ad_init(&ad, vol);

    /* a metadata EA here would be the user's conversion's */
    if (ad_metadata(path, 0, &ad) == 0) {
        ad_close(&ad, ADFLAGS_HF);
    } else if (errno == ENOENT) {
        made = false;
    }

    ret = kept && !made ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "conversion of another user's file: version 2 file "
                        "kept %d, metadata EA made %d\n", kept, made);
        goto out;
    }

    if ((ret = conv_closed_folder(obj, vol, 0777, 0755)) == 0) {
        ret = conv_closed_folder(obj, vol, 0755, 0777);
    }

out:

    if (geteuid() != 0) {
        (void)act_as(obj, 0);
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    chmod(vol->v_path, root.st_mode & 07777);
    unlink(sidecar);
    unlink(adfile);
    unlink(path);
    rmdir(addir);
    rmdir(dir);
    return ret;
}

/*!
 * @brief A user's dehex rename replaces nothing, renaming only the user's names
 *
 * @returns 0, 1 when a rename went wrong, -1 when the setup failed,
 *          TEST_SKIP off the EA layout, without root or a volume
 */
int utest_enumerate_dehex_replaces_nothing(AFPObj *obj, struct vol *vol)
{
    /* uid 1's name whose decoded name uid 2's file holds, uid 2's name, and
     * uid 1's name with a free decoded name */
    static const char *const hexed[] = {
        "taken:2edoc", "theirs:2edoc", "own:2edoc"
    };
    static const char *const plain[] = { "taken.doc", "theirs.doc", "own.doc" };
    static const uid_t owner[] = { 1, 2, 1 };
    const int noconv = vol ? vol->v_flags & AFPVOL_NOV2TOEACONV : 0;
    char dir[MAXPATHLEN + 16];
    char from[3][MAXPATHLEN + 32];
    char to[3][MAXPATHLEN + 32];
    struct stat root;
    struct stat st;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0) {
        return -1;
    }

    snprintf(dir, sizeof(dir), "%s/convhex", vol->v_path);

    for (int i = 0; i < 3; i++) {
        snprintf(from[i], sizeof(from[i]), "%s/%s", dir, hexed[i]);
        snprintf(to[i], sizeof(to[i]), "%s/%s", dir, plain[i]);
    }

    if (chmod(vol->v_path, 0755) != 0 || mkdir(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(dir, 0777) != 0 || write_disk_file(to[0], "theirs", 6) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || chown(to[0], 2, 2) != 0) {
        goto out;
    }

    for (int i = 0; i < 3; i++) {
        if (create_disk_file(from[i]) != 0
                || chown(from[i], owner[i], owner[i]) != 0) {
            goto out;
        }
    }

    /* the rename alone, which runs on the EA layout whatever the setting */
    vol->v_flags |= AFPVOL_NOV2TOEACONV;

    if (act_as(obj, 1) != 0) {
        goto out;
    }

    for (int i = 0; i < 3; i++) {
        if (lstat(from[i], &st) == 0) {
            (void)ad_convert(from[i], &st, vol, NULL);
        }
    }

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = 0;

    if (stat(to[0], &st) != 0 || st.st_uid != 2 || st.st_size != 6
            || lstat(from[0], &st) != 0) {
        fprintf(stderr, "dehex: a rename replaced %s\n", to[0]);
        ret = 1;
    }

    if (lstat(from[1], &st) != 0 || lstat(to[1], &st) == 0) {
        fprintf(stderr, "dehex: another user's %s was renamed\n", from[1]);
        ret = 1;
    }

    if (lstat(to[2], &st) != 0 || lstat(from[2], &st) == 0) {
        fprintf(stderr, "dehex: the user's %s was not renamed\n", from[2]);
        ret = 1;
    }

out:

    if (geteuid() != 0) {
        (void)act_as(obj, 0);
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_NOV2TOEACONV) | noconv;
    chmod(vol->v_path, root.st_mode & 07777);

    for (int i = 0; i < 3; i++) {
        unlink(from[i]);
        unlink(to[i]);
    }

    rmdir(dir);
    return ret;
}

/*!
 * @brief The files a catalog search by long name finds
 *
 * @param[in] obj   session
 * @param[in] vid   volume
 * @param[in] name  name to search for
 * @returns the count, or -1 when the search failed
 */
static int search_name(AFPObj *obj, uint16_t vid, const char *name)
{
    unsigned char spec[3 + MACFILELEN];
    char lname[MACFILELEN + 1];
    const size_t len = strnlen(name, MACFILELEN);
    uint32_t nrecs = 0;
    int rc;
    /* the name's offset past the fixed part, then its length and bytes */
    spec[0] = 0;
    spec[1] = 2;
    spec[2] = (unsigned char)len;
    memcpy(spec + 3, name, len);
    rc = catsearch_ext(obj, vid, 0, 1U << FILPBIT_LNAME, spec, spec,
                       (uint16_t)(3 + len), &nrecs, lname);
    return rc == AFP_OK || rc == AFPERR_EOF ? (int)nrecs : -1;
}

/*!
 * @brief The files a Spotlight query of the CNID database finds by name
 *
 * @param[in] obj   session
 * @param[in] vol   volume
 * @param[in] name  name to search for
 * @returns the count, or -1 when the query failed or the build has no CNID
 *          search backend
 */
static int spotlight_name(AFPObj *obj _U_, const struct vol *vol _U_,
                          const char *name _U_)
{
    int found = -1;
#ifdef SPOTLIGHT_BACKEND_CNID
    slq_t *slq = talloc_zero(NULL, slq_t);
    struct sl_rslts *results = talloc_zero(slq, struct sl_rslts);

    if (slq == NULL || results == NULL) {
        talloc_free(slq);
        return -1;
    }

    slq->slq_obj = obj;
    slq->slq_vol = vol;
    slq->slq_scope = vol->v_path;
    slq->slq_qstring = talloc_asprintf(slq, "kMDItemFSName==\"%s\"c", name);
    slq->slq_reqinfo = talloc_zero(slq, sl_array_t);
    results->fm_array = talloc_zero(results, sl_array_t);
    results->cnids = talloc_zero(results, sl_cnids_t);
    results->cnids->ca_cnids = talloc_zero(results, DALLOC_CTX);
    slq->query_results = results;

    if (sl_cnid_ops.sbo_open_query(slq) == 0) {
        found = results->num_results;
    }

    sl_cnid_ops.sbo_close_query(slq);
    talloc_free(slq);
#endif /* SPOTLIGHT_BACKEND_CNID */
    return found;
}

/*!
 * @brief A listing without metadata leaves out a file its user cannot read
 *
 * On any EA backend each call on it answers AFPERR_ACCESS, as a write-only
 * open of a write-only file does; a search misses it, a readable file stays.
 *
 * @returns 0, 1 when the unreadable file showed, moved or went, -1 when the
 *          setup failed, TEST_SKIP for a user other than root or no volume
 */
int utest_enumerate_hides_unreadable(AFPObj *obj, struct vol *vol)
{
    char lnames[3][MACFILELEN + 1];
    char dir[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    struct stat root;
    cnid_t did;
    cnid_t fid = 0;
    cnid_t other = 0;
    int listed = -1;
    int params = AFP_OK;
    int idmade = AFP_OK;
    int idresolved = AFP_OK;
    int iddeleted = AFP_OK;
    int renamed = AFP_OK;
    int deleted = AFP_OK;
    int found = -1;
    int control = -1;
    int spotted = -1;
    int spotcontrol = -1;
    int copied = AFP_OK;
    int written = AFP_OK;
    int commented = AFP_OK;
#ifdef HAVE_ACLS
    const int calls = 7;
#else
    const int calls = 4;
#endif
#ifdef SPOTLIGHT_BACKEND_CNID
    const int spotlight = 1;
#else
    const int spotlight = 0;
#endif
    int eas[7] = { AFP_OK, AFP_OK, AFP_OK, AFP_OK, AFP_OK, AFP_OK, AFP_OK };
    int appls[2] = { AFP_OK, AFP_OK };
    int easrefused = 0;
    char eareply[256];
    size_t ealen = 0;
    uint16_t refnum = 0;
    int ret = -1;

    /* root reads every file, so the listing's user is uid 1 */
    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, "unreadable") != AFP_OK) {
        return -1;
    }

    did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/unreadable", vol->v_path);
    snprintf(path, sizeof(path), "%s/hidden", dir);

    /* uid 1 reaches and may write the folder; files made behind the server's
     * back have no dircache entry, so the listing stats them */
    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || create_disk_file(path) != 0 || chmod(path, 0600) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/shown", dir);

    if (create_disk_file(path) != 0 || chmod(path, 0644) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    snprintf(path, sizeof(path), "%s/writeonly", dir);

    /* a file uid 1 may write and not read */
    if (create_disk_file(path) != 0 || chmod(path, 0602) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    /* root, who reads the file, gives it its ID */
    idmade = createid(obj, vol->v_vid, did, "hidden", &fid);

    if ((idmade != AFP_OK && idmade != AFPERR_EXISTID) || act_as(obj, 1) != 0) {
        goto out;
    }

    listed = enumerate_lnames(obj, vol->v_vid, did, lnames, 3);
    params = getfiledirparms_bitmap(obj, vol->v_vid, did, "hidden",
                                    1 << FILPBIT_DFLEN, 0);
    idmade = createid(obj, vol->v_vid, did, "hidden", &other);
    idresolved = resolveid(obj, vol->v_vid, fid);
    iddeleted = deleteid(obj, vol->v_vid, fid);
    renamed = renameobj(obj, vol->v_vid, did, "hidden", "moved");
    deleted = delete (obj, vol->v_vid, did, "hidden");
    /* the listing gave the readable file its ID, which the searches find */
    found = search_name(obj, vol->v_vid, "hidden");
    control = search_name(obj, vol->v_vid, "shown");
    spotted = spotlight_name(obj, vol, "hidden");
    spotcontrol = spotlight_name(obj, vol, "shown");
    copied = copyfileobj(obj, vol->v_vid, did, "hidden", did, "copy");
    written = openfork(obj, vol->v_vid, did, "writeonly", OPENFORK_DATA,
                       OPENACC_WR, &refnum);

    if (written == AFP_OK) {
        closefork(obj, refnum);
    }

    commented = getcomment(obj, vol->v_vid, did, "hidden");
    eas[0] = listextattr(obj, vol->v_vid, did, "hidden", sizeof(eareply),
                         eareply, &ealen);
    eas[1] = getextattr(obj, vol->v_vid, did, "hidden", "rq_ea",
                        sizeof(eareply), eareply, &ealen);
    eas[2] = setextattr(obj, vol->v_vid, did, "hidden", "rq_ea", "x", 1);
    eas[3] = remextattr(obj, vol->v_vid, did, "hidden", "rq_ea");
#ifdef HAVE_ACLS
    /* the folder's mode lets the user delete the file */
    eas[4] = checkaccess(obj, vol->v_vid, did, "hidden", DARWIN_ACE_DELETE);
    eas[5] = getacl(obj, vol->v_vid, did, "hidden", kFileSec_ACL);
    eas[6] = setacl(obj, vol->v_vid, did, "hidden", 0, NULL, 0);
#endif
    appls[0] = applcall(obj, vol->v_vid, did, "hidden", false);
    appls[1] = applcall(obj, vol->v_vid, did, "hidden", true);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    for (int i = 0; i < calls; i++) {
        easrefused += eas[i] == AFPERR_ACCESS;
    }

    ret = listed == 1 && strcmp(lnames[0], "shown") == 0
          && params == AFPERR_ACCESS && idmade == AFPERR_ACCESS
          && idresolved == AFPERR_ACCESS && iddeleted == AFPERR_ACCESS
          && renamed == AFPERR_ACCESS && deleted == AFPERR_ACCESS
          && found == 0 && control == 1
          && (!spotlight || (spotted == 0 && spotcontrol == 1))
          && copied == AFPERR_ACCESS && written == AFPERR_ACCESS
          && commented == AFPERR_ACCESS && easrefused == calls
          && appls[0] == AFPERR_ACCESS && appls[1] == AFPERR_ACCESS ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "unreadable file: %d listed, first %s, "
                        "parameters %d, IDs %d %d %d, rename %d, delete %d, "
                        "search %d (readable %d), Spotlight %d (readable %d), "
                        "copy %d, write-only open %d, "
                        "comment %d, EA and ACL calls %d %d %d %d %d %d %d, "
                        "application added %d, removed %d\n",
                listed, listed > 0 ? lnames[0] : "-", params, idmade,
                idresolved, iddeleted, renamed, deleted, found, control,
                spotted, spotcontrol, copied, written, commented, eas[0],
                eas[1], eas[2], eas[3], eas[4], eas[5], eas[6], appls[0],
                appls[1]);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    delete (obj, vol->v_vid, did, "moved");
    delete (obj, vol->v_vid, did, "copy");
    delete (obj, vol->v_vid, did, "hidden");
    delete (obj, vol->v_vid, did, "shown");
    delete (obj, vol->v_vid, did, "writeonly");
    delete (obj, vol->v_vid, DIRDID_ROOT, "unreadable");
    return ret;
}

/*!
 * @brief On version 2 a rename or EA listing needs a readable file and metadata
 *
 * A writable folder is not enough; read-only metadata still moves, as does
 * unreadable metadata where the volume ignores the rename inhibit. A symbolic
 * link has metadata of its own. A write-only file takes no comment and loses
 * none.
 *
 * @returns 0, 1 when a rename, the listing or a comment call answered wrongly,
 *          -1 when the setup failed, TEST_SKIP without root or a volume
 */
int utest_enumerate_v2_rename_refused(AFPObj *obj, struct vol *vol)
{
    const char *names[] = {
        "dark", "dark2", "seen", "seen2", "wonly", "lit", "lit2", "link", "link2"
    };
    const uint32_t saved_ignattr = vol != NULL ? vol->v_ignattr : 0;
    char dir[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    char eareply[256];
    struct adouble ad;
    struct stat root;
    cnid_t did = 0;
    size_t ealen = 0;
    int saved_adouble;
    int dark = AFP_OK;
    int listed = AFP_OK;
    int seen = AFPERR_MISC;
    int lit = AFP_OK;
    int linked = AFP_OK;
    int ignored = AFPERR_MISC;
    int added = AFP_OK;
    int removed = AFP_OK;
    int ret = -1;

    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0) {
        return -1;
    }

    saved_adouble = vol->v_adouble;
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);

    if (createdir(obj, vol->v_vid, DIRDID_ROOT, "v2rename") != AFP_OK) {
        goto out;
    }

    did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/v2rename", vol->v_path);
    snprintf(path, sizeof(path), "%s/dark", dir);

    /* both made behind the server's back, so no cache answers for them */
    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || create_disk_file(path) != 0 || chmod(path, 0600) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/seen", dir);
    ad_init(&ad, vol);

    /* metadata the user may read and not write */
    if (create_disk_file(path) != 0 || chmod(path, 0644) != 0 //NOSONAR c:S2612: the test needs this mode
            || ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                       0644) != 0) {
        goto out;
    }

    ad_flush(&ad);
    ad_close(&ad, ADFLAGS_HF);
    snprintf(path, sizeof(path), "%s/.AppleDouble", dir);

    if (chmod(path, 0777) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    snprintf(path, sizeof(path), "%s/.AppleDouble/seen", dir);

    if (chmod(path, 0644) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    /* a readable file and a link, each with metadata only root reads */
    snprintf(path, sizeof(path), "%s/lit", dir);

    if (create_disk_file(path) != 0 || chmod(path, 0644) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    snprintf(path, sizeof(path), "%s/link", dir);

    if (symlink("lit", path) != 0) { //NOSONAR c:S5847: the test's own fixture
        goto out;
    }

    snprintf(path, sizeof(path), "%s/.AppleDouble/lit", dir);

    if (create_disk_file(path) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/.AppleDouble/link", dir);

    if (create_disk_file(path) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/wonly", dir);

    /* a file the user may write, not read, with metadata the user may make */
    if (create_disk_file(path) != 0 || chmod(path, 0602) != 0 //NOSONAR c:S2612: the test needs this mode
            || act_as(obj, 1) != 0) {
        goto out;
    }

    dark = renameobj(obj, vol->v_vid, did, "dark", "dark2");
    listed = listextattr(obj, vol->v_vid, did, "dark", sizeof(eareply),
                         eareply, &ealen);
    seen = renameobj(obj, vol->v_vid, did, "seen", "seen2");
    linked = renameobj(obj, vol->v_vid, did, "link", "link2");
    lit = renameobj(obj, vol->v_vid, did, "lit", "lit2");
    vol->v_ignattr |= ATTRBIT_NORENAME;
    ignored = renameobj(obj, vol->v_vid, did, "lit", "lit2");
    vol->v_ignattr = saved_ignattr;
    added = addcomment(obj, vol->v_vid, did, "wonly");
    removed = rmvcomment(obj, vol->v_vid, did, "wonly");

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = dark == AFPERR_ACCESS && listed == AFPERR_ACCESS && seen == AFP_OK
          && lit == AFPERR_ACCESS && linked == AFPERR_ACCESS
          && ignored == AFP_OK && added == AFPERR_ACCESS
          && removed == AFPERR_ACCESS ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "version 2 rename: unreadable file %d, its EA list "
                        "%d, metadata read only %d, unreadable metadata %d, a "
                        "link's %d, inhibit ignored %d; write-only file's "
                        "comment set %d, removed %d\n", dark, listed, seen,
                lit, linked, ignored, added, removed);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);

    if (did != 0) {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            delete (obj, vol->v_vid, did, names[i]);
        }

        delete (obj, vol->v_vid, DIRDID_ROOT, "v2rename");
    }

    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    return ret;
}

/*!
 * @brief In a sticky folder an owner deletes a file beside another user's entry
 *        at its ._ name, and not beside a ._ file of the owner's that only
 *        root can read
 *
 * @returns 0, 1 when a delete answered otherwise, -1 when the setup failed,
 *          TEST_SKIP off the EA layout or without root
 */
int utest_enumerate_sticky_fork_deletes(AFPObj *obj, struct vol *vol)
{
    /* what is at the ._ name; with native resource forks nothing reads it */
    enum { FOREIGN_FILE, FOREIGN_LINK, OWN_FILE };
#ifdef HAVE_EAFD
    const int kinds = OWN_FILE;
#else
    const int kinds = OWN_FILE + 1;
#endif
    char dir[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 16];
    char sidecar[MAXPATHLEN + 16];
    struct stat root;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, "seededfork")
            != AFP_OK) {
        return -1;
    }

    const cnid_t did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/seededfork", vol->v_path);
    snprintf(path, sizeof(path), "%s/plan.txt", dir);
    snprintf(sidecar, sizeof(sidecar), "%s/._plan.txt", dir);

    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 01777) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    for (int kind = 0; kind < kinds; kind++) {
        const uid_t owner = kind == OWN_FILE ? 1 : 2;
        const int want = kind == OWN_FILE ? AFPERR_ACCESS : AFP_OK;
        const int seeded = kind == FOREIGN_LINK ? symlink("missing", sidecar) //NOSONAR c:S5847: the test's own fixture
                           : create_disk_file(sidecar);
        int deleted;
        ret = -1;

        if (create_disk_file(path) != 0 || chown(path, 1, 1) != 0
                || seeded != 0 || lchown(sidecar, owner, owner) != 0
                || (kind != FOREIGN_LINK && chmod(sidecar, 0) != 0)
                || act_as(obj, 1) != 0) {
            goto out;
        }

        deleted = delete (obj, vol->v_vid, did, "plan.txt");

        if (act_as(obj, 0) != 0) {
            goto out;
        }

        ret = deleted == want
              && (access(path, F_OK) == 0) == (want != AFP_OK) ? 0 : 1;

        if (ret == 1) {
            fprintf(stderr, "delete beside %s: %d\n",
                    kind == FOREIGN_FILE ? "another user's file"
                    : kind == FOREIGN_LINK ? "another user's link"
                    : "an unreadable fork file", deleted);
            goto out;
        }

        unlink(sidecar);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    unlink(sidecar);
    unlink(path);
    delete (obj, vol->v_vid, DIRDID_ROOT, "seededfork");
    return ret;
}

/*!
 * @brief On version 2, a FIFO at a file's metadata name hangs no listing
 *
 * @returns 0, 1 when the listing failed, -1 when the setup failed,
 *          TEST_SKIP for a user other than root or no volume
 */
int utest_enumerate_v2_fifo_metadata_lists(AFPObj *obj, struct vol *vol)
{
    char dir[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 16];
    char adir[MAXPATHLEN + 16];
    char fifo[MAXPATHLEN + 32];
    struct stat root;
    int listed = AFPERR_MISC;
    int saved_adouble;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || stat(vol->v_path, &root) != 0) {
        return TEST_SKIP;
    }

    snprintf(dir, sizeof(dir), "%s/v2fifo", vol->v_path);
    snprintf(path, sizeof(path), "%s/piped", dir);
    snprintf(adir, sizeof(adir), "%s/.AppleDouble", dir);
    snprintf(fifo, sizeof(fifo), "%s/piped", adir);
    saved_adouble = vol->v_adouble;
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);

    if (createdir(obj, vol->v_vid, DIRDID_ROOT, "v2fifo") != AFP_OK) {
        goto out;
    }

    const cnid_t did = curdir->d_did;

    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || create_disk_file(path) != 0 || chmod(path, 0644) != 0 //NOSONAR c:S2612: the test needs this mode
            || (mkdir(adir, 0777) != 0 && errno != EEXIST) //NOSONAR c:S2612: the test needs this mode
            || chmod(adir, 0777) != 0 || mkfifo(fifo, 0444) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || lchown(fifo, 2, 2) != 0 || act_as(obj, 1) != 0) {
        goto out;
    }

    listed = enumerate(obj, vol->v_vid, did);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = listed == AFP_OK ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "a listing beside a FIFO at a metadata name: %d\n",
                listed);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    unlink(fifo);
    unlink(path);
    rmdir(adir);
    delete (obj, vol->v_vid, DIRDID_ROOT, "v2fifo");
    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    return ret;
}

/*!
 * @brief A symbolic link to a file its user cannot read is renamed and lists
 *        its own EAs
 *
 * @returns 0, 1 when a call was refused, -1 when the setup failed, TEST_SKIP
 *          without root or a volume that takes links as they are
 */
int utest_enumerate_link_to_unreadable_moves(AFPObj *obj, struct vol *vol)
{
    char dir[MAXPATHLEN + 1];
    char target[MAXPATHLEN + 16];
    char tight[MAXPATHLEN + 16];
    char loose[MAXPATHLEN + 16];
    char moved[MAXPATHLEN + 16];
    char eareply[256];
    struct stat root;
    size_t ealen = 0;
    mode_t mask;
    int made;
    int renamed = AFPERR_MISC;
    int listed = AFPERR_MISC;
    int ret = -1;

    if (vol == NULL || geteuid() != 0 || (vol->v_flags & AFPVOL_FOLLOWSYM)) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, "linked") != AFP_OK) {
        return -1;
    }

    const cnid_t did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/linked", vol->v_path);
    snprintf(target, sizeof(target), "%s/target", dir);
    snprintf(tight, sizeof(tight), "%s/tight", dir);
    snprintf(loose, sizeof(loose), "%s/loose", dir);
    snprintf(moved, sizeof(moved), "%s/moved", dir);
    /* on the BSDs and macOS a link has a mode of its own, from the umask */
    mask = umask(077); //NOSONAR c:S5849: the test sets a link's mode, then restores the mask
    made = symlink("target", tight) == 0;
    umask(022); //NOSONAR c:S2612 c:S5849: the test sets a link's mode, then restores the mask
    made = symlink("target", loose) == 0 && made;
    umask(mask);

    if (!made || chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || create_disk_file(target) != 0 || chmod(target, 0600) != 0
            || act_as(obj, 1) != 0) {
        goto out;
    }

    renamed = renameobj(obj, vol->v_vid, did, "tight", "moved");
    listed = listextattr_bitmap(obj, vol->v_vid, did, "loose", kXAttrNoFollow,
                                sizeof(eareply), eareply, &ealen);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = renamed == AFP_OK && listed == AFP_OK ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "links to an unreadable file: rename %d, EA list %d\n",
                renamed, listed);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    unlink(tight);
    unlink(moved);
    unlink(loose);
    unlink(target);
    delete (obj, vol->v_vid, DIRDID_ROOT, "linked");
    return ret;
}

/*!
 * @brief A user adds a file to another user's folder of mode 0733 and works
 *        with it, and the folder answers without the metadata the user cannot
 *        read
 *
 * @returns 0, 1 when a call was refused, -1 when the setup failed, TEST_SKIP
 *          without root or a volume
 */
int utest_enumerate_drop_folder_works(AFPObj *obj, struct vol *vol)
{
    static char name[] = "dropbox";
    char dir[MAXPATHLEN + 1];
    char eareply[256];
    struct stat root;
    size_t ealen = 0;
    uint16_t refnum = 0;
    int created = AFPERR_MISC;
    int opened = AFPERR_MISC;
    int written = AFPERR_MISC;
    int params = AFPERR_MISC;
    int listed = AFP_OK;
    int ret = -1;

    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, name) != AFP_OK) {
        return -1;
    }

    const cnid_t did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/%s", vol->v_path, name);

    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 0733) != 0 //NOSONAR c:S2612: the test needs this mode
            || movecwd(vol, vol->v_root) != 0) {
        goto out;
    }

    /* its metadata is read from the disk */
    drop_entry(vol, DIRDID_ROOT, name);

    if (act_as(obj, 1) != 0) {
        goto out;
    }

    created = createfile(obj, vol->v_vid, did, "gift");
    opened = openfork(obj, vol->v_vid, did, "gift", OPENFORK_DATA,
                      OPENACC_RD | OPENACC_WR, &refnum);

    if (opened == AFP_OK) {
        written = setforkparams(obj, refnum, 4);
        closefork(obj, refnum);
    }

    params = getfiledirparms_bitmap(obj, vol->v_vid, DIRDID_ROOT, name, 0,
                                    1 << DIRPBIT_FINFO);
#ifdef __linux__
    /* elsewhere the kernel asks for read access to list a folder's EAs */
    listed = listextattr(obj, vol->v_vid, DIRDID_ROOT, name, sizeof(eareply),
                         eareply, &ealen);
#else
    (void)eareply;
    (void)ealen;
#endif

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = created == AFP_OK && opened == AFP_OK && written == AFP_OK
          && params == AFP_OK && listed == AFP_OK ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "drop folder: file created %d, opened %d, extended %d; "
                        "folder's parameters %d, EA list %d\n", created,
                opened, written, params, listed);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    delete (obj, vol->v_vid, did, "gift");
    delete (obj, vol->v_vid, DIRDID_ROOT, name);
    return ret;
}

/*!
 * @brief A user can neither rename nor delete an empty folder whose metadata,
 *        which holds a delete inhibit, the user cannot read
 *
 * @returns 0, 1 when a call answered otherwise or the folder went, -1 when
 *          the setup failed, TEST_SKIP without root or a volume
 */
int utest_enumerate_locked_folder_kept(AFPObj *obj, struct vol *vol)
{
    static char name[] = "kept";
    static char other[] = "moved";
    const uint16_t inhibit = htons(ATTRBIT_SETCLR | ATTRBIT_NODELETE);
    char dir[MAXPATHLEN + 1];
    char kept[MAXPATHLEN + 16];
    char moved[MAXPATHLEN + 16];
    struct stat root;
    int renamed = AFP_OK;
    int deleted = AFP_OK;
    int ret = -1;

    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, "locker") != AFP_OK) {
        return -1;
    }

    const cnid_t did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/locker", vol->v_path);
    snprintf(kept, sizeof(kept), "%s/%s", dir, name);
    snprintf(moved, sizeof(moved), "%s/%s", dir, other);

    if (createdir(obj, vol->v_vid, did, name) != AFP_OK
            || setdirparms(obj, vol->v_vid, did, name, 1 << DIRPBIT_ATTR,
                           &inhibit, sizeof(inhibit)) != AFP_OK
            || chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0 //NOSONAR c:S2612: the test needs this mode
            || chmod(kept, 0711) != 0 //NOSONAR c:S2612: the test needs this mode
            || movecwd(vol, vol->v_root) != 0) {
        goto out;
    }

    /* both calls read the disk, not the inhibit the entry holds */
    drop_entry(vol, did, name);

    if (act_as(obj, 1) != 0) {
        goto out;
    }

    renamed = renameobj(obj, vol->v_vid, did, name, other);
    deleted = delete (obj, vol->v_vid, did, name);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = renamed == AFPERR_ACCESS && deleted == AFPERR_ACCESS
          && access(kept, F_OK) == 0 ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "folder with unreadable metadata: rename %d, delete "
                        "%d\n", renamed, deleted);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);
    (void)movecwd(vol, vol->v_root);
    /* the inhibit refuses root's FPDelete too */
    rmdir(kept);
    rmdir(moved);
    drop_entry(vol, did, name);
    drop_entry(vol, did, other);
    delete (obj, vol->v_vid, DIRDID_ROOT, "locker");
    return ret;
}

/*!
 * @brief Listing the volume root one entry a batch gives each name once
 *
 * The unreadable file is left out; the root takes a fresh read at each
 * request, and the walk to a batch's index counts what the batches list.
 *
 * @returns 0, 1 when a name repeated or went or the hidden one showed, -1 on a
 *          failed setup, TEST_SKIP without root or a volume
 */
int utest_enumerate_root_batches_skip_unreadable(AFPObj *obj,
                                                 struct vol *vol)
{
    static const char *const files[] = {
        "batch-hidden", "batch-shown1", "batch-shown2", "batch-shown3"
    };
    const int nfiles = (int)(sizeof(files) / sizeof(files[0]));
    char names[512][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    char path[MAXPATHLEN + 1];
    struct stat root;
    int n = 0;
    int ret = -1;

    /* root reads every file, so the listing's user is uid 1 */
    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0) {
        return -1;
    }

    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof(path), "%s/%s", vol->v_path, files[i]);

        if (create_disk_file(path) != 0
                || chmod(path, i == 0 ? 0600 : 0644) != 0) {
            goto out;
        }
    }

    if (chmod(vol->v_path, 0755) != 0 || act_as(obj, 1) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    while (n < 512
            && enumerate_names_from(obj, vol->v_vid, DIRDID_ROOT,
                                    (uint32_t)n + 1, &names[n], unames,
                                    1) == 1) {
        n++;
    }

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = 0;

    for (int i = 0; ret == 0 && i < n; i++) {
        ret = strcmp(names[i], files[0]) == 0;

        for (int j = i + 1; ret == 0 && j < n; j++) {
            ret = strcmp(names[i], names[j]) == 0;
        }
    }

    for (int i = 1; ret == 0 && i < nfiles; i++) {
        int found = 0;

        for (int j = 0; j < n; j++) {
            found += strcmp(names[j], files[i]) == 0;
        }

        ret = found != 1;
    }

    if (ret == 1) {
        fprintf(stderr, "volume root in batches of one: %d names\n", n);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);

    for (int i = 0; i < nfiles; i++) {
        delete (obj, vol->v_vid, DIRDID_ROOT, files[i]);
    }

    return ret;
}

/*!
 * @brief A saved listing's next pass hides a file that its user may no longer
 *        read, and the one after shows it again
 *
 * The folder is not read again, as a mode change leaves its stamp. Until the
 * next pass the names after the file keep their index.
 *
 * @returns 0, 1 when a pass or an index answered otherwise or the folder was
 *          read again, -1 when the setup failed, TEST_SKIP without root or a
 *          volume
 */
int utest_enumerate_readable_file_shows(AFPObj *obj, struct vol *vol)
{
    static const char *const files[] = { "one", "two", "three" };
    char lnames[4][MACFILELEN + 1] = { "" };
    char again[4][MACFILELEN + 1];
    char unames[1][UTF8FILELEN_EARLY + 1];
    char dir[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct stat root;
    cnid_t did;
    int listed[3] = { -1, -1, -1 };
    int moved = 0;
    int ret = -1;

    /* root reads every file, so the listing's user is uid 1 */
    if (vol == NULL || geteuid() != 0) {
        return TEST_SKIP;
    }

    if (stat(vol->v_path, &root) != 0
            || createdir(obj, vol->v_vid, DIRDID_ROOT, "readable") != AFP_OK) {
        return -1;
    }

    did = curdir->d_did;
    snprintf(dir, sizeof(dir), "%s/readable", vol->v_path);

    if (chmod(vol->v_path, 0755) != 0 || chmod(dir, 0777) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);

        if (create_disk_file(path) != 0 || chmod(path, 0644) != 0) { //NOSONAR c:S2612: the test needs this mode
            goto out;
        }
    }

    if (settle(dir) != 0 || act_as(obj, 1) != 0) {
        goto out;
    }

    listed[0] = enumerate_lnames(obj, vol->v_vid, did, lnames, 4);
    enumerate_stats_get(&before);
    /* the first name of the listing, unreadable and then readable */
    snprintf(path, sizeof(path), "%s/%s", dir, lnames[0]);

    for (int i = 1; listed[0] == 3 && i < 3; i++) {
        if (act_as(obj, 0) != 0 || chmod(path, i == 1 ? 0600 : 0644) != 0
                || act_as(obj, 1) != 0) {
            goto out;
        }

        /* the listing cached the file with the mode it had */
        drop_entry(vol, did, lnames[0]);
        /* the pass before gave this name index 2 */
        moved += enumerate_names_from(obj, vol->v_vid, did, 2, again, unames,
                                      1) != 1
                 || strcmp(again[0], lnames[i]) != 0;
        listed[i] = enumerate_lnames(obj, vol->v_vid, did, again, 4);
    }

    enumerate_stats_get(&after);

    if (act_as(obj, 0) != 0) {
        goto out;
    }

    ret = listed[0] == 3 && listed[1] == 2 && listed[2] == 3 && moved == 0
          && after.reads == before.reads ? 0 : 1;

    if (ret == 1) {
        fprintf(stderr, "file readable, unreadable and readable: %d, %d and "
                        "%d listed, %d names moved, %llu reads\n", listed[0],
                listed[1], listed[2], moved, after.reads - before.reads);
    }

out:
    chmod(vol->v_path, root.st_mode & 07777);

    for (int i = 0; i < 3; i++) {
        delete (obj, vol->v_vid, did, files[i]);
    }

    delete (obj, vol->v_vid, DIRDID_ROOT, "readable");
    return ret;
}

/*!
 * @brief movecwd() enters a cached folder whose name on disk changed case,
 *        on a walking volume whose filesystem ignores case
 *
 * The walk opens the cached name; the getcwd() compare sees the name on
 * disk and refuses it.
 *
 * @returns 0, -1 when the change failed or the setup failed, TEST_SKIP where
 *          the volume does not walk or tells case apart
 */
int utest_movecwd_walk_ignores_case(AFPObj *obj, struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    char upper[MAXPATHLEN + 1];
    struct stat st;
    struct dir *sub;
    cnid_t did = 0;
    int ret = -1;

    if (vol->v_rootfd < 0) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, "case-folder", 0, &did) != 0) {
        goto out;
    }

    sub = curdir;
    snprintf(path, sizeof(path), "%s/case-folder", vol->v_path);
    snprintf(upper, sizeof(upper), "%s/CASE-FOLDER", vol->v_path);

    if (rename(path, upper) != 0) {
        goto out;
    }

    /* where the filesystem tells case apart the cached name is gone */
    if (stat(path, &st) != 0) {
        ret = TEST_SKIP;
    } else if (movecwd(vol, sub) == 0) {
        ret = 0;
    }

    rename(upper, path);
out:
    remove_dir(obj, vol->v_vid, "case-folder", 0, did);
    return ret;
}

/*!
 * @brief movecwd() enters the volume root by its path once the held root's
 *        descriptor stops naming a folder
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, -1 when the change failed or the setup failed, TEST_SKIP where
 *          the volume does not walk
 */
int utest_movecwd_stale_root(AFPObj *obj, struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    cnid_t did = 0;
    int held = -1;
    int fd;
    int ret = -1;

    if (vol->v_rootfd < 0) {
        return TEST_SKIP;
    }

    /* the folder's file leaves curdir in the folder, away from the root */
    if (make_dir(obj, vol->v_vid, dir_names[0], 1, &did) != 0
            || (held = dup(vol->v_rootfd)) < 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/%s/" ENUM_FILE, vol->v_path,
             dir_names[0], 0);

    /* the held root's descriptor names a file now, as a reclaimed vnode
     * stops naming a folder */
    if ((fd = open(path, O_RDONLY)) >= 0) {
        if (dup2(fd, vol->v_rootfd) >= 0 && movecwd(vol, vol->v_root) == 0) {
            ret = 0;
        }

        close(fd);
    }

    dup2(held, vol->v_rootfd);
out:

    if (held >= 0) {
        close(held);
    }

    remove_dir(obj, vol->v_vid, dir_names[0], 1, did);
    return ret;
}

/* the folders of the cname() step tests: a, a/b and a/b/c */
enum { STEP_A, STEP_B, STEP_C, STEP_DIRS };

struct step_tree {
    char path[STEP_DIRS][40];
    struct dir *dir[STEP_DIRS];
};

/*!
 * @brief Make the step folders, named for tag, below the volume root
 *
 * @param[in]  obj  the test session
 * @param[in]  vol  the volume
 * @param[in]  tag  prefix of the names
 * @param[out] t    the folders' paths and entries
 * @returns 0, or -1 when a folder could not be made
 */
static int step_tree_make(AFPObj *obj, const struct vol *vol,
                          const char *tag, struct step_tree *t)
{
    memset(t, 0, sizeof(*t));
    snprintf(t->path[STEP_A], sizeof(t->path[STEP_A]), "%s_a", tag);
    snprintf(t->path[STEP_B], sizeof(t->path[STEP_B]), "%s_a/%s_b", tag, tag);
    snprintf(t->path[STEP_C], sizeof(t->path[STEP_C]), "%s_a/%s_b/%s_c", tag,
             tag, tag);

    for (int i = 0; i < STEP_DIRS; i++) {
        if (createdir(obj, vol->v_vid, DIRDID_ROOT, t->path[i]) != AFP_OK) {
            return -1;
        }

        /* afp_createdir() leaves curdir in the folder it made */
        t->dir[i] = curdir;
    }

    return 0;
}

/*!
 * @brief Delete the step folders that step_tree_make() made, children first
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @param[in] t    the folders
 */
static void step_tree_remove(AFPObj *obj, const struct vol *vol,
                             const struct step_tree *t)
{
    for (int i = STEP_DIRS - 1; i >= 0; i--) {
        if (t->dir[i] != NULL) {
            delete (obj, vol->v_vid, DIRDID_ROOT, t->path[i]);
        }
    }
}

/*!
 * @brief Set the volume's symlink option for one leg of a walk count
 *
 * A volume that walks from its root descriptor and follows no symlinks opens
 * from that descriptor on the full walk, and changes into no path, so the
 * count there needs the openat() watch.
 *
 * @param[in,out] vol  the volume
 * @param[in]     leg  0 for following no symlinks, 1 for following them
 * @returns true with the option set, false where no count shows the leg's
 *          full walk
 */
static bool step_leg(struct vol *vol, int leg)
{
    if (leg == 0 && vol->v_rootfd >= 0
            && !test_capability(TEST_CAP_OPENAT_WATCH, vol)) {
        return false;
    }

    vol->v_flags = leg ? vol->v_flags | AFPVOL_FOLLOWSYM
                   : vol->v_flags & ~AFPVOL_FOLLOWSYM;
    return true;
}

/*!
 * @brief Whether the process's working directory is the folder at path
 *
 * @param[in] path  the folder's absolute path
 * @returns true when "." and path are one inode
 */
static bool cwd_is(const char *path)
{
    struct stat here;
    struct stat want;
    return stat(".", &here) == 0 && stat(path, &want) == 0
           && here.st_dev == want.st_dev && here.st_ino == want.st_ino;
}

/*!
 * @brief Count the next request's full walks: chdir() of an absolute path,
 *        and openat() from the root descriptor where the volume holds one
 *
 * @param[in] vol  the volume
 */
static void arm_walk_count(const struct vol *vol)
{
    fault_inject_reset();
    fi.chdir.armed = 1;
    fi.chdir.fail_after = -1;
    fi.openat_watch = vol->v_rootfd >= 0;
    fi.openat_fd = vol->v_rootfd;
}

/*!
 * @brief Retire a lookup's dircache entry and the CNID row it made
 *
 * @param[in] vol   the volume
 * @param[in] did   the parent's DID
 * @param[in] name  the name below it
 */
static void drop_entry_row(const struct vol *vol, cnid_t did, char *name)
{
    cnid_t id;
    drop_entry(vol, did, name);
    id = cnid_get(vol->v_cdb, did, name, strlen(name));

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }
}

/*!
 * @brief A request naming a path of three folders below the volume root
 *        walks to the root alone and steps from name to name into the last
 *        folder, following symlinks or not
 *
 * A full walk changes into an absolute path, or opens from the root
 * descriptor where the volume holds one; a step changes into a name where
 * the volume follows symlinks, and opens one where it does not.
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when a name took the full walk, the request failed or the
 *          working directory is not the last folder, -1 when the setup
 *          failed, TEST_SKIP where no count shows the walks
 */
int utest_cname_steps_down_a_path(AFPObj *obj, struct vol *vol)
{
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct step_tree t;
    char last[MAXPATHLEN];
    int ret;

    if (!test_capability(TEST_CAP_CHDIR_WATCH, vol)) {
        return TEST_SKIP;
    }

    ret = step_tree_make(obj, vol, "stepdown", &t);
    snprintf(last, sizeof(last), "%s/%s", vol->v_path, t.path[STEP_C]);

    for (int leg = 0; leg < 2 && ret == 0; leg++) {
        /* the walk to the request's folder, the root, changes into its path
         * unless it enters the root descriptor */
        const int root_walks = leg == 1 || vol->v_rootfd < 0;
        int names;
        int rc;

        if (!step_leg(vol, leg)) {
            ret = TEST_SKIP;
            break;
        }

        arm_walk_count(vol);
        rc = getfiledirparms(obj, vol->v_vid, DIRDID_ROOT, t.path[STEP_C]);
        names = fi.chdir.calls - fi.chdir_abs_calls;

        if (rc != AFP_OK || fi.chdir_abs_calls != root_walks
                || fi.openat_fd_calls != 0 || names != (leg ? STEP_DIRS : 0)
                || curdir != t.dir[STEP_C] || !cwd_is(last)) {
            fprintf(stderr, "cname steps: leg %d: FPGetFileDirParms %d, "
                            "%d absolute and %d other chdir(), %d openat() "
                            "from the root\n", leg, rc, fi.chdir_abs_calls,
                    names, fi.openat_fd_calls);
            ret = 1;
        }

        fault_inject_reset();
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;
    step_tree_remove(obj, vol, &t);
    curdir = saved_curdir;
    return ret;
}

/*!
 * @brief A cached path that names two folders below the working directory
 *        takes the full walk where the volume follows no symlinks
 *
 * The cached path of stepslash_a/stepslash_b is rewritten to
 * stepslash_a/stepslash/b, a folder of its own: the request walks to the
 * root, steps into stepslash_a and must walk to the rewritten path.
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request stepped into the rewritten path, failed or
 *          left the working directory elsewhere, -1 when the setup failed,
 *          TEST_SKIP where no count shows the walks
 */
int utest_cname_step_takes_one_name(AFPObj *obj, struct vol *vol)
{
    static char bname[] = "stepslash_b";
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct step_tree t;
    char moved[MAXPATHLEN];
    char *path = NULL;
    char *sep = NULL;
    int ret = -1;

    if (!test_capability(TEST_CAP_CHDIR_WATCH, vol) || !step_leg(vol, 0)) {
        return TEST_SKIP;
    }

    if (step_tree_make(obj, vol, "stepslash", &t) == 0
            && createdir(obj, vol->v_vid, DIRDID_ROOT,
                         "stepslash_a/stepslash") == AFP_OK
            && createdir(obj, vol->v_vid, DIRDID_ROOT,
                         "stepslash_a/stepslash/b") == AFP_OK
            && (path = bdata(t.dir[STEP_B]->d_fullpath)) != NULL
            && (sep = strrchr(path, '_')) != NULL) {
        cnid_t adid = t.dir[STEP_A]->d_did;
        int walks;
        int rc;
        *sep = '/';
        snprintf(moved, sizeof(moved), "%s", path);
        arm_walk_count(vol);
        rc = getfiledirparms(obj, vol->v_vid, DIRDID_ROOT, t.path[STEP_B]);
        walks = fi.chdir_abs_calls + fi.openat_fd_calls;
        fault_inject_reset();

        if (rc == AFP_OK && walks == (vol->v_rootfd < 0) + 1
                && cwd_is(moved)) {
            ret = 0;
        } else {
            fprintf(stderr, "cname one name: FPGetFileDirParms %d, %d "
                            "walks\n", rc, walks);
            ret = 1;
        }

        /* the entry keeps the rewritten path: it goes, and the lookups below
         * add it again from its CNID row */
        movecwd(vol, vol->v_root);
        drop_entry(vol, adid, bname);
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;
    delete (obj, vol->v_vid, DIRDID_ROOT, "stepslash_a/stepslash/b");
    delete (obj, vol->v_vid, DIRDID_ROOT, "stepslash_a/stepslash");
    step_tree_remove(obj, vol, &t);
    curdir = saved_curdir;
    return ret;
}

/*!
 * @brief A folder whose stat shows another device than the volume's, as a
 *        nested dataset or mount point does, takes the full walk where the
 *        volume follows no symlinks
 *
 * The stat interposer gives stepmnt_b another device. The request walks to
 * the root, steps into stepmnt_a and must walk to stepmnt_b, which the walk
 * enters: it checks no device where symlinks are not followed.
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request stepped into the folder, failed or left the
 *          working directory elsewhere, -1 when the setup failed, TEST_SKIP
 *          where no count shows the walks or stat() is not interposed
 */
int utest_cname_step_refuses_another_device(AFPObj *obj, struct vol *vol)
{
    static char bname[] = "stepmnt_b";
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct step_tree t;
    char bpath[MAXPATHLEN];
    int ret = -1;

    if (!test_capability(TEST_CAP_CHDIR_WATCH, vol)
            || !test_capability(TEST_CAP_STAT_WATCH, vol)
            || !step_leg(vol, 0)) {
        return TEST_SKIP;
    }

    if (step_tree_make(obj, vol, "stepmnt", &t) == 0) {
        int walks;
        int rc;
        snprintf(bpath, sizeof(bpath), "%s/%s", vol->v_path, t.path[STEP_B]);
        arm_walk_count(vol);
        fi.stat_dev.path = bname;
        fi.stat_dev.dev = vol->v_dev + 1;
        rc = getfiledirparms(obj, vol->v_vid, DIRDID_ROOT, t.path[STEP_B]);
        walks = fi.chdir_abs_calls + fi.openat_fd_calls;
        fault_inject_reset();

        if (rc == AFP_OK && walks == (vol->v_rootfd < 0) + 1
                && cwd_is(bpath)) {
            ret = 0;
        } else {
            fprintf(stderr, "cname other device: FPGetFileDirParms %d, %d "
                            "walks\n", rc, walks);
            ret = 1;
        }
    }

    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;
    step_tree_remove(obj, vol, &t);
    curdir = saved_curdir;
    return ret;
}

/* the folders of the long-path test share one name of this length, so a
 * request's buffer holds it; the array bound holds the deepest chain any
 * volume path leaves room for */
#define LONG_NAME_LEN 200
#define LONG_LEVELS (MAXPATHLEN / (LONG_NAME_LEN + 1) + 2)

/*!
 * @brief A folder whose cached path is MAXPATHLEN bytes or longer takes the
 *        full walk, which no chdir() of the path can make
 *
 * Folders nest below the volume root until the last one's path reaches
 * MAXPATHLEN; each but the last is resolved by its parent's DID, which keeps
 * every request path short. The request for the last folder must answer
 * AFPERR_NOOBJ, the walk's answer to ENAMETOOLONG, and leave curdir and the
 * working directory at the parent, where a step by the name alone would
 * enter the folder.
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request entered the folder or left curdir elsewhere,
 *          -1 when the setup failed
 */
int utest_cname_step_refuses_long_path(AFPObj *obj, struct vol *vol)
{
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    char name[LONG_NAME_LEN + 1];
    char parent[MAXPATHLEN];
    cnid_t did[LONG_LEVELS];
    size_t plen = strlen(vol->v_path);
    int levels = (int)((MAXPATHLEN - plen + LONG_NAME_LEN)
                       / (LONG_NAME_LEN + 1));
    int pfd;
    int made = 0;
    int resolved = 0;
    int n;
    int ret = -1;
    memset(name, 'x', LONG_NAME_LEN);
    name[LONG_NAME_LEN] = '\0';

    if (plen >= MAXPATHLEN || levels < 1 || levels >= LONG_LEVELS
            || (pfd = open(vol->v_path, O_RDONLY | O_DIRECTORY)) < 0) {
        return -1;
    }

    vol->v_flags &= ~AFPVOL_FOLLOWSYM;
    did[0] = DIRDID_ROOT;
    n = snprintf(parent, sizeof(parent), "%s", vol->v_path);

    /* pfd stays the deepest resolved folder, which the last mkdirat() made
     * its folder in */
    for (int i = 1; i <= levels; i++) {
        int next;

        if (mkdirat(pfd, name, 0750) != 0) {
            break;
        }

        made = i;

        if (i == levels
                || (next = openat(pfd, name, O_RDONLY | O_DIRECTORY)) < 0) {
            break;
        }

        if (getfiledirparms(obj, vol->v_vid, did[i - 1], name) != AFP_OK
                || curdir == NULL) {
            close(next);
            break;
        }

        did[i] = curdir->d_did;
        resolved = i;
        n += snprintf(parent + n, sizeof(parent) - (size_t)n, "/%s", name);
        close(pfd);
        pfd = next;
    }

    if (made == levels) {
        int rc = getfiledirparms(obj, vol->v_vid, did[levels - 1], name);

        if (rc == AFPERR_NOOBJ && curdir != NULL
                && curdir->d_did == did[levels - 1] && cwd_is(parent)) {
            ret = 0;
        } else {
            fprintf(stderr, "cname long path: %d levels, FPGetFileDirParms %d, "
                            "curdir did %u\n", levels, rc,
                    curdir ? ntohl(curdir->d_did) : 0);
            ret = 1;
        }

        /* the walk left the folder's row, and the step may have entered it */
        movecwd(vol, vol->v_root);
        drop_entry_row(vol, did[levels - 1], name);
    }

    /* the folder made in pfd and not resolved, then the resolved ones */
    if (made > resolved) {
        unlinkat(pfd, name, AT_REMOVEDIR);
    }

    for (int i = resolved; i >= 1; i--) {
        delete (obj, vol->v_vid, did[i - 1], name);
    }

    close(pfd);
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;
    curdir = saved_curdir;
    return ret;
}

/* the swap test swaps its first folder for a symlink to it ahead of the
 * step */
static int swap_vfd = -1;
static int swap_moved;
static int swap_done;

/*!
 * @brief Move stepswap_a to stepswap_a2 and give its name a symlink to it,
 *        as another process's change landing between the stat and the step
 */
static void swap_to_symlink(void)
{
    swap_moved = renameat(swap_vfd, "stepswap_a", swap_vfd,
                          "stepswap_a2") == 0;
    swap_done = swap_moved
                && symlinkat("stepswap_a2", swap_vfd, "stepswap_a") == 0;
}

/*!
 * @brief A folder name that turns into a symlink to the folder after its
 *        stat is refused where the volume follows no symlinks
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request entered the folder through the symlink or
 *          the swap missed the step, -1 when the setup failed, TEST_SKIP
 *          where open() is not interposed
 */
int utest_cname_step_refuses_swapped_symlink(AFPObj *obj, struct vol *vol)
{
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct step_tree t = { 0 };
    int ret = -1;
    int rc;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    swap_moved = 0;
    swap_done = 0;

    if ((swap_vfd = open(vol->v_path, O_RDONLY | O_DIRECTORY)) < 0
            || step_tree_make(obj, vol, "stepswap", &t) != 0) {
        goto out;
    }

    vol->v_flags &= ~AFPVOL_FOLLOWSYM;
    fault_inject_reset();
    /* the step's open is the request's first that opens a folder */
    fi.open_hook = swap_to_symlink;
    fi.open_hook_flags = O_DIRECTORY;
    rc = getfiledirparms(obj, vol->v_vid, DIRDID_ROOT, t.path[STEP_B]);
    fault_inject_reset();

    if (swap_done && rc == AFPERR_BADTYPE) {
        ret = 0;
    } else {
        fprintf(stderr, "cname swap: swapped %d, FPGetFileDirParms %d\n",
                swap_done, rc);
        ret = 1;
    }

out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;

    if (swap_vfd >= 0) {
        if (swap_done) {
            unlinkat(swap_vfd, "stepswap_a", 0);
        }

        if (swap_moved) {
            renameat(swap_vfd, "stepswap_a2", swap_vfd, "stepswap_a");
        }

        close(swap_vfd);
        swap_vfd = -1;
        step_tree_remove(obj, vol, &t);
    }

    curdir = saved_curdir;
    return ret;
}

/*!
 * @brief A path through a symlink to a folder on another device is refused
 *        where the volume follows symlinks, as the full walk refuses it
 *
 * stepdev_a/stepdev_b points to /dev, on another device than the test volume
 * or the test skips. The name's stat follows the symlink, so the step refuses
 * it before changing into it; where chdir() is counted, the request's one
 * chdir() of a name enters stepdev_a.
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request entered the other device or the step
 *          changed into the name, -1 when the setup failed, TEST_SKIP where
 *          /dev shares the volume's device
 */
int utest_cname_step_keeps_the_device(AFPObj *obj, struct vol *vol)
{
    static char lname[] = "stepdev_a/stepdev_b";
    static char bname[] = "stepdev_b";
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct stat st;
    bool counted;
    cnid_t adid;
    int vfd;
    int linked = 0;
    int names;
    int ret = -1;
    int rc;

    if (stat("/dev", &st) != 0 || st.st_dev == vol->v_dev) {
        return TEST_SKIP;
    }

    counted = test_capability(TEST_CAP_CHDIR_WATCH, vol);

    if (make_dir(obj, vol->v_vid, "stepdev_a", 0, &adid) != 0) {
        return -1;
    }

    if ((vfd = open(vol->v_path, O_RDONLY | O_DIRECTORY)) < 0
            || symlinkat("/dev", vfd, lname) != 0) {
        goto out;
    }

    linked = 1;
    vol->v_flags |= AFPVOL_FOLLOWSYM;
    arm_walk_count(vol);
    rc = getfiledirparms(obj, vol->v_vid, DIRDID_ROOT, lname);
    names = fi.chdir.calls - fi.chdir_abs_calls;
    fault_inject_reset();

    if (rc == AFPERR_BADTYPE && (!counted || names == 1)) {
        ret = 0;
    } else {
        fprintf(stderr, "cname device: FPGetFileDirParms %d through a "
                        "symlink to /dev, %d chdir() of a name\n", rc, names);
        ret = 1;
    }

out:
    vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;

    if (linked) {
        /* the lookup gave the name an entry and a row before the refusal */
        drop_entry_row(vol, adid, bname);
        unlinkat(vfd, lname, 0);
    }

    if (vfd >= 0) {
        close(vfd);
    }

    remove_dir(obj, vol->v_vid, "stepdev_a", 0, adid);
    curdir = saved_curdir;
    return ret;
}

/* the recheck test swaps stepre_b for a symlink to /dev ahead of the step's
 * chdir(), and its second leg makes the walk after the refusal fail */
static int recheck_vfd = -1;
static const char *recheck_fail_but;
static int recheck_moved;
static int recheck_done;

/*!
 * @brief Move stepre_b to stepre_b2 and give its name a symlink to /dev, as
 *        another process's change landing between the stat and the chdir()
 */
static void recheck_swap(void)
{
    recheck_moved = renameat(recheck_vfd, "stepre_b", recheck_vfd,
                             "stepre_b2") == 0;
    recheck_done = recheck_moved
                   && symlinkat("/dev", recheck_vfd, "stepre_b") == 0;
    fi.chdir_fail_abs_but = recheck_fail_but;
}

/*!
 * @brief A folder name that turns into a symlink to another device between
 *        its stat and the step's chdir() is refused where the volume follows
 *        symlinks, and the working directory stays the folder curdir names,
 *        also where the walk after the refusal fails; where the return to
 *        the root fails too, curdir is the root's entry
 *
 * @param[in] obj  the test session
 * @param[in] vol  the volume
 * @returns 0, 1 when the request entered the other device or left curdir
 *          and the working directory apart, -1 when the setup failed,
 *          TEST_SKIP where /dev shares the volume's device or chdir() is not
 *          interposed
 */
int utest_cname_step_rechecks_the_device(AFPObj *obj, struct vol *vol)
{
    const int follow = vol->v_flags & AFPVOL_FOLLOWSYM;
    struct dir *saved_curdir = curdir;
    struct stat st;
    char apath[MAXPATHLEN];
    int ret = 0;

    if (stat("/dev", &st) != 0 || st.st_dev == vol->v_dev
            || !test_capability(TEST_CAP_CHDIR_WATCH, vol)) {
        return TEST_SKIP;
    }

    snprintf(apath, sizeof(apath), "%s/stepre_a", vol->v_path);

    /* leg 0: the walk after the refusal refuses /dev too; leg 1: it fails
     * at its chdir(); leg 2: the step's return to the root fails as well */
    for (int leg = 0; leg < 3 && ret == 0; leg++) {
        const char *fail_but = leg == 1 ? vol->v_path : "/";
        cnid_t adid;
        int rc;

        if (make_dir(obj, vol->v_vid, "stepre_a", 0, &adid) != 0) {
            ret = -1;
            break;
        }

        recheck_moved = 0;
        recheck_done = 0;

        if (createdir(obj, vol->v_vid, adid, "stepre_b") != AFP_OK
                || (recheck_vfd = open(apath, O_RDONLY | O_DIRECTORY)) < 0) {
            ret = -1;
        } else {
            recheck_fail_but = leg ? fail_but : NULL;
            vol->v_flags |= AFPVOL_FOLLOWSYM;
            fault_inject_reset();
            /* the walk to stepre_a, then the step into stepre_b */
            fi.chdir_hook = recheck_swap;
            rc = getfiledirparms(obj, vol->v_vid, adid, "stepre_b");
            fault_inject_reset();

            if (!recheck_done || rc == AFP_OK
                    || (leg == 0 && rc != AFPERR_BADTYPE) || curdir == NULL
                    || (leg == 2 ? curdir != vol->v_root
                        : !cwd_is(cfrombstr(curdir->d_fullpath)))) {
                fprintf(stderr, "cname recheck: leg %d: swapped %d, "
                                "FPGetFileDirParms %d\n", leg, recheck_done,
                        rc);
                ret = 1;
            }

            /* the failed return left the working directory on /dev */
            if (leg == 2 && chdir(vol->v_path) != 0) {
                ret = -1;
            }
        }

        vol->v_flags = (vol->v_flags & ~AFPVOL_FOLLOWSYM) | follow;

        if (recheck_vfd >= 0) {
            if (recheck_done) {
                unlinkat(recheck_vfd, "stepre_b", 0);
            }

            if (recheck_moved) {
                renameat(recheck_vfd, "stepre_b2", recheck_vfd, "stepre_b");
            }

            close(recheck_vfd);
            recheck_vfd = -1;
        }

        delete (obj, vol->v_vid, adid, "stepre_b");
        remove_dir(obj, vol->v_vid, "stepre_a", 0, adid);
    }

    curdir = saved_curdir;
    return ret;
}

static cnid_t (*backend_cnid_add)(struct _cnid_db *cdb, const struct stat *st,
                                  cnid_t did, const char *name, size_t len,
                                  cnid_t hint);
static int backend_adds;

/*!
 * @brief The backend's cnid_add, counted
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name
 * @param[in] hint  CNID that the metadata of the object carries
 * @returns what the backend returns
 */
static cnid_t counted_cnid_add(struct _cnid_db *cdb, const struct stat *st,
                               cnid_t did, const char *name, size_t len,
                               cnid_t hint)
{
    backend_adds++;
    return backend_cnid_add(cdb, st, did, name, len, hint);
}

/*!
 * @brief Drop the dircache entries of folder A's files, keeping their CNIDs,
 *        then wait until time() reads two seconds past the precise clock,
 *        which a file's ctime can lead time() by: a folder table answers
 *        only for objects changed before the second preceding its load
 *
 * @param[in]  vol     the volume
 * @param[in]  folder  folder A
 * @param[out] ids     the files' CNIDs, by file number
 * @returns 0, or -1 when a file was not cached
 */
static int drop_files(const struct vol *vol, const struct dir *folder,
                      cnid_t ids[ENUM_FILES])
{
    char name[32];
    struct dir *entry;
    struct timespec tick = { .tv_nsec = 10 * 1000 * 1000 };
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);

    for (int i = 0; i < ENUM_FILES; i++) {
        snprintf(name, sizeof(name), ENUM_FILE, i);

        if ((entry = dircache_search_by_name(vol, folder, name,
                                             strlen(name))) == NULL) {
            return -1;
        }

        ids[i] = entry->d_did;
        dir_remove(vol, entry, 0);
    }

    dir_free_invalid_q();

    while (time(NULL) < now.tv_sec + 2) {
        nanosleep(&tick, NULL);
    }

    return 0;
}

/*!
 * @brief The CNID a listing cached for a file of folder A
 *
 * @param[in] vol     the volume
 * @param[in] folder  folder A
 * @param[in] name    the file's name
 * @returns the cached entry's CNID, or CNID_INVALID
 */
static cnid_t cached_id(const struct vol *vol, const struct dir *folder,
                        char *name)
{
    const struct dir *entry = dircache_search_by_name(vol, folder, name,
                                                      strlen(name));
    return entry ? entry->d_did : CNID_INVALID;
}

/*!
 * @brief The backend's cnid_add calls of folder A's batches from sindex on
 *
 * @param[in] obj     session object
 * @param[in] vol     the volume
 * @param[in] did     folder A
 * @param[in] sindex  the first batch's index: 1, 41 or 81
 * @returns the count, or -1 when a batch failed
 */
static int backend_adds_from(AFPObj *obj, struct vol *vol, cnid_t did,
                             uint32_t sindex)
{
    int listed = 1;
    backend_cnid_add = vol->v_cdb->cnid_add;
    vol->v_cdb->cnid_add = counted_cnid_add;
    backend_adds = 0;

    for (; listed && sindex <= 1 + 2 * ENUM_BATCH; sindex += ENUM_BATCH) {
        listed = enum_batch(obj, vol->v_vid, did, sindex) == AFP_OK;
    }

    vol->v_cdb->cnid_add = backend_cnid_add;
    return listed ? backend_adds : -1;
}

/*!
 * @brief A listing of names the dircache dropped asks the backend for
 *        CNID_DIRTAB_MISSES of them, the rest coming from one folder
 *        query, and each name keeps its CNID
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the backend saw another count or a name changed CNID,
 *          -1 when the setup failed
 */
int utest_enumerate_cnid_one_query(AFPObj *obj, struct vol *vol)
{
    char name[32];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;

    if (drop_files(vol, folder, ids) != 0) {
        goto out;
    }

    ret = backend_adds_from(obj, vol, did, 1) == CNID_DIRTAB_MISSES ? 0 : 1;

    for (int i = 0; ret == 0 && i < ENUM_FILES; i++) {
        snprintf(name, sizeof(name), ENUM_FILE, i);

        if (cached_id(vol, folder, name) != ids[i]) {
            ret = 1;
        }
    }

out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A file whose row holds another inode takes the backend past its
 *        folder's loaded rows
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the backend saw another count, -1 when the setup failed
 */
int utest_enumerate_cnid_other_inode(AFPObj *obj, struct vol *vol)
{
    char last[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    struct stat st;
    cnid_t did = 0;
    cnid_t id;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;
    listed_name(cfrombstr(folder->d_fullpath), ENUM_FILES - 1, last);
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath), last);

    if (last[0] == '\0' || lstat(path, &st) != 0
            || (id = cnid_get(vol->v_cdb, did, last, strlen(last)))
            == CNID_INVALID) {
        goto out;
    }

    /* an inode no file has */
    st.st_ino = ~st.st_ino;

    if (cnid_update(vol->v_cdb, id, &st, did, last, strlen(last)) != 0
            || drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK) {
        goto out;
    }

    ret = backend_adds_from(obj, vol, did, 1 + ENUM_BATCH) == 1 ? 0 : 1;
out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A file changed since its folder's rows loaded takes the backend
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the backend saw another count, -1 when the setup failed
 */
int utest_enumerate_cnid_changed_file(AFPObj *obj, struct vol *vol)
{
    char last[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;
    listed_name(cfrombstr(folder->d_fullpath), ENUM_FILES - 1, last);
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath), last);

    if (last[0] == '\0' || drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK
            || chmod(path, 0600) != 0) {
        goto out;
    }

    ret = backend_adds_from(obj, vol, did, 1 + ENUM_BATCH) == 1 ? 0 : 1;
out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A file whose metadata names another CNID than its row takes the
 *        backend past its folder's loaded rows
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the backend saw another count, -1 when the setup failed,
 *          TEST_SKIP where the volume keeps no metadata
 */
int utest_enumerate_cnid_other_metadata(AFPObj *obj, struct vol *vol)
{
    char last[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    struct adouble ad;
    struct stat st;
    cnid_t did = 0;
    cnid_t id;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;
    listed_name(cfrombstr(folder->d_fullpath), ENUM_FILES - 1, last);
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath), last);

    if (last[0] == '\0' || lstat(path, &st) != 0
            || (id = cnid_get(vol->v_cdb, did, last, strlen(last)))
            == CNID_INVALID) {
        goto out;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR) != 0) {
        ret = TEST_SKIP;
        goto out;
    }

    ad_setid(&ad, st.st_dev, st.st_ino, htonl(ntohl(id) + 1), did,
             vol->v_stamp);
    ad_flush(&ad);
    ad_close(&ad, ADFLAGS_HF);

    if (drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK) {
        goto out;
    }

    ret = backend_adds_from(obj, vol, did, 1 + ENUM_BATCH) == 1 ? 0 : 1;
out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A CNID write in the session sends a loaded folder's names to the
 *        backend
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the backend saw another count, -1 when the setup failed
 */
int utest_enumerate_cnid_write_unloads(AFPObj *obj, struct vol *vol)
{
    char name[32];
    char path[MAXPATHLEN + 1];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    struct stat st;
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;
    snprintf(name, sizeof(name), ENUM_FILE, 0);
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath), name);

    /* file 0's row written again as it stands */
    if (lstat(path, &st) != 0 || drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK
            || cnid_update(vol->v_cdb, ids[0], &st, did, name,
                           strlen(name)) != 0) {
        goto out;
    }

    ret = backend_adds_from(obj, vol, did, 1 + ENUM_BATCH) == 2 * ENUM_BATCH
          ? 0 : 1;
out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A file whose row another process deleted after its folder's rows
 *        loaded gets a new CNID from a lookup outside the listing
 *
 * The backend's own delete stands in for the other process, leaving the
 * table loaded; the lookup is the one FPCreateID makes.
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folder A
 * @returns 0, 1 when the lookup gave the deleted CNID, -1 when the setup
 *          failed
 */
int utest_enumerate_cnid_outside_listing(AFPObj *obj, struct vol *vol)
{
    char last[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    struct stat st;
    cnid_t did = 0;
    cnid_t id;
    cnid_t fresh;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], ENUM_FILES, &did) != 0) {
        goto out;
    }

    folder = curdir;
    listed_name(cfrombstr(folder->d_fullpath), ENUM_FILES - 1, last);
    snprintf(path, sizeof(path), "%s/%s", cfrombstr(folder->d_fullpath), last);

    if (last[0] == '\0' || lstat(path, &st) != 0
            || (id = cnid_get(vol->v_cdb, did, last, strlen(last)))
            == CNID_INVALID
            || drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did, 1) != AFP_OK
            || vol->v_cdb->cnid_delete(vol->v_cdb, id) != 0) {
        goto out;
    }

    fresh = cnid_add(vol->v_cdb, &st, did, last, strlen(last), CNID_INVALID);
    ret = fresh != CNID_INVALID && fresh != id ? 0 : 1;
out:
    remove_dir(obj, vid, dir_names[0], ENUM_FILES, did);
    return ret;
}

/*!
 * @brief A listing read again after its slot went takes its CNIDs from the
 *        backend name by name, not from a reload of the folder's rows
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose root takes folders A to I
 * @returns 0, 1 when the backend saw another count, -1 when the setup failed
 */
int utest_enumerate_cnid_reread_unarmed(AFPObj *obj, struct vol *vol)
{
    cnid_t did[ENUM_DIRS] = { 0 };
    cnid_t ids[ENUM_FILES];
    uint16_t vid = vol->v_vid;
    const struct dir *folder;
    int ret = -1;

    if (enum_setup(obj, vid, did) != 0
            || (folder = dirlookup(vol, did[0])) == NULL
            || drop_files(vol, folder, ids) != 0
            || enum_batch(obj, vid, did[0], 1) != AFP_OK) {
        goto out;
    }

    /* eight other listings take every slot, A's too */
    for (int i = 1; i < ENUM_DIRS; i++) {
        if (enum_batch(obj, vid, did[i], 1) != AFP_OK) {
            goto out;
        }
    }

    ret = backend_adds_from(obj, vol, did[0], 1 + ENUM_BATCH)
          == 2 * ENUM_BATCH ? 0 : 1;
out:
    enum_teardown(obj, vid, did);
    return ret;
}

/*!
 * @brief A batch after its folder changed reads the folder again and goes on
 *        at its index in the new read, which holds a name made since and not
 *        one removed since
 */
int utest_enumerate_changed_folder_rereads(AFPObj *obj, uint16_t vid)
{
    struct enumerate_stats before;
    struct enumerate_stats after;
    char lnames[3][MACFILELEN + 1];
    char unames[3][UTF8FILELEN_EARLY + 1];
    char want[2][MAXPATHLEN + 1];
    char folder[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));

    /* a read past the folder's change window keeps its stamp */
    if (settle(folder) != 0
            || enumerate_names(obj, vid, did, lnames, unames, 3) != 3) {
        goto out;
    }

    /* the second goes and a fourth comes */
    snprintf(path, sizeof(path), "%s/%s", folder, unames[1]);

    if (unlink(path) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/" ENUM_FILE, folder, 3);

    if (create_disk_file(path) != 0) {
        goto out;
    }

    /* the new read's names at indexes 2 and 3 */
    listed_name(folder, 1, want[0]);
    listed_name(folder, 2, want[1]);
    enumerate_stats_get(&before);

    if (enumerate_names_from(obj, vid, did, 2, lnames, unames, 3) == 2
            && strcmp(unames[0], want[0]) == 0
            && strcmp(unames[1], want[1]) == 0) {
        enumerate_stats_get(&after);
        ret = after.reads - before.reads == 1
              && after.changed - before.changed == 1 ? 0 : -1;
    }

out:
    remove_dir(obj, vid, dir_names[0], 4, did);
    return ret;
}

/*!
 * @brief A folder's last change can hide another for two seconds, or for
 *        two ticks where the ctime keeps nanoseconds, and up to two seconds
 *        ahead of the clock; a date stored far ahead or long before is old
 */
int utest_enumerate_ctime_window(void)
{
    /* every value fits a 32-bit time_t */
    const struct timespec now = { .tv_sec = 1700000000, .tv_nsec = 500000000 };
    const struct timespec recent[] = {
        { .tv_sec = 1700000000, .tv_nsec = 490 * 1000 * 1000 },
        { .tv_sec = 1699999999, .tv_nsec = 0 },
        { .tv_sec = 1700000001, .tv_nsec = 0 },
        { .tv_sec = 1700000002, .tv_nsec = 500 * 1000 * 1000 }
    };
    const struct timespec old[] = {
        { .tv_sec = 1700000000, .tv_nsec = 470 * 1000 * 1000 },
        { .tv_sec = 1699999998, .tv_nsec = 0 },
        { .tv_sec = 1700000002, .tv_nsec = 510 * 1000 * 1000 },
        { .tv_sec = 1800000000, .tv_nsec = 0 },
        { .tv_sec = -1500000000, .tv_nsec = 0 }
    };
    /* the two ticks' edge, 19 ms in and 21 ms out, and across a second */
    const struct timespec past = { .tv_sec = 1700000001, .tv_nsec = 5000000 };
    const struct timespec edge_in[] = {
        { .tv_sec = 1700000000, .tv_nsec = 481 * 1000 * 1000 },
        { .tv_sec = 1700000000, .tv_nsec = 986 * 1000 * 1000 }
    };
    const struct timespec edge_out[] = {
        { .tv_sec = 1700000000, .tv_nsec = 479 * 1000 * 1000 },
        { .tv_sec = 1700000000, .tv_nsec = 984 * 1000 * 1000 }
    };

    for (size_t i = 0; i < sizeof(recent) / sizeof(recent[0]); i++) {
        if (!enumerate_ctime_recent(&recent[i], &now)) {
            return -1;
        }
    }

    for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++) {
        if (enumerate_ctime_recent(&old[i], &now)) {
            return -1;
        }
    }

    if (!enumerate_ctime_recent(&edge_in[0], &now)
            || !enumerate_ctime_recent(&edge_in[1], &past)
            || enumerate_ctime_recent(&edge_out[0], &now)
            || enumerate_ctime_recent(&edge_out[1], &past)) {
        return -1;
    }

    return 0;
}

/*!
 * @brief The nanoseconds from one instant to a later one
 */
static long long ns_between(const struct timespec *from,
                            const struct timespec *to)
{
    return (long long)(to->tv_sec - from->tv_sec) * 1000000000LL
           + (to->tv_nsec - from->tv_nsec);
}

/*!
 * @brief A listing read within a tick of its folder's last change is read
 *        again by its next batch: a change in that tick can leave the ctime
 *        as it is; skipped where no try reads the folder within 10 ms of the
 *        change
 */
int utest_enumerate_recent_read_rechecked(AFPObj *obj, uint16_t vid)
{
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct timespec made;
    struct timespec read;
    char path[MAXPATHLEN + 1];
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    snprintf(path, sizeof(path), "%s/scratch", cfrombstr(curdir->d_fullpath));
    ret = TEST_SKIP;

    /* a name made and removed puts the folder's last change just before the
     * read; a try whose read comes later than that proves nothing */
    for (int i = 0; ret == TEST_SKIP && i < 10; i++) {
        clock_gettime(CLOCK_REALTIME, &made);

        if (create_disk_file(path) != 0 || unlink(path) != 0
                || enum_one(obj, vid, did, 1) != AFP_OK
                || clock_gettime(CLOCK_REALTIME, &read) != 0) {
            ret = -1;
            break;
        }

        enumerate_stats_get(&before);

        if (enum_one(obj, vid, did, 2) != AFP_OK) {
            ret = -1;
            break;
        }

        enumerate_stats_get(&after);

        if (ns_between(&made, &read) < 10000000LL) {
            ret = after.reads - before.reads == 1
                  && after.changed - before.changed == 1 ? 0 : -1;
        }
    }

out:
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/*!
 * @brief A listing read three ticks after its folder's last change serves
 *        its next batch where the filesystem keeps the ctime's nanoseconds;
 *        skipped where it keeps whole seconds
 */
int utest_enumerate_ticked_read_serves(AFPObj *obj, uint16_t vid)
{
    const struct timespec tick = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct timespec made;
    struct timespec now;
    char folder[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    struct stat st;
    cnid_t did = 0;
    int ret = -1;

    if (make_dir(obj, vid, dir_names[0], 3, &did) != 0) {
        goto out;
    }

    snprintf(folder, sizeof(folder), "%s", cfrombstr(curdir->d_fullpath));
    snprintf(path, sizeof(path), "%s/scratch", folder);

    /* the clock read after the change bounds the change's ctime */
    if (create_disk_file(path) != 0 || unlink(path) != 0
            || stat(folder, &st) != 0
            || clock_gettime(CLOCK_REALTIME, &made) != 0) {
        goto out;
    }

    if (atalk_stat_ctime_timespec(&st).tv_nsec == 0) {
        ret = TEST_SKIP;
        goto out;
    }

    do {
        nanosleep(&tick, NULL);
        clock_gettime(CLOCK_REALTIME, &now);
    } while (ns_between(&made, &now) < 30000000LL);

    enumerate_stats_get(&before);

    if (enum_one(obj, vid, did, 1) == AFP_OK
            && enum_one(obj, vid, did, 2) == AFP_OK) {
        enumerate_stats_get(&after);
        ret = after.reads - before.reads == 1 ? 0 : -1;
    }

out:
    remove_dir(obj, vid, dir_names[0], 3, did);
    return ret;
}

/* the time, in seconds, that slow_resolve() moves the fake clock to, and
 * the backend's resolve that it wraps */
static time_t resolved_sec;
static char *(*backend_resolve)(struct _cnid_db *cdb, cnid_t *id,
                                void *buffer, size_t len, uint64_t *dev,
                                uint64_t *ino);

/*!
 * @brief A cnid_resolve() that takes seconds: the fake clock moves on to
 *        resolved_sec before the backend answers
 */
static char *slow_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                          size_t len, uint64_t *dev, uint64_t *ino)
{
    fi.clock_sec = resolved_sec;
    return backend_resolve(cdb, id, buffer, len, dev, ino);
}

/*!
 * @brief A request whose lookup of its folder takes seconds judges the
 *        listing's stamp by the clock at the read: a read in the second of
 *        the folder's last change has the next batch read the folder again;
 *        skipped without the clock interposer
 */
int utest_enumerate_window_at_read(AFPObj *obj, struct vol *vol)
{
    struct enumerate_stats before;
    struct enumerate_stats after;
    struct timespec now;
    struct dir *entry;
    struct stat st;
    cnid_t did = 0;
    int rc;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_dir(obj, vol->v_vid, dir_names[0], 3, &did) != 0
            || stat(cfrombstr(curdir->d_fullpath), &st) != 0
            || movecwd(vol, vol->v_root) != 0
            || (entry = dircache_lookup_did(vol, did)) == NULL) {
        goto out;
    }

    /* the request begins three seconds before the folder's last change, and
     * its lookup by the folder's DID, the entry gone, resolves until that
     * change's second */
    dir_remove(vol, entry, 0);
    fault_inject_reset();
    fi.clock_fake = 1;
    fi.clock_sec = st.st_ctime - 3;

    /* the probe reads the clock as afpd does */
    if (clock_gettime(CLOCK_REALTIME, &now) != 0
            || now.tv_sec != fi.clock_sec) {
        ret = TEST_SKIP;
        goto out;
    }

    resolved_sec = st.st_ctime;
    backend_resolve = vol->v_cdb->cnid_resolve;
    vol->v_cdb->cnid_resolve = slow_resolve;
    enumerate_stats_get(&before);
    rc = enum_one(obj, vol->v_vid, did, 1);
    vol->v_cdb->cnid_resolve = backend_resolve;

    if (rc == AFP_OK && enum_one(obj, vol->v_vid, did, 2) == AFP_OK) {
        enumerate_stats_get(&after);
        ret = after.reads - before.reads == 2 ? 0 : -1;
    }

out:
    fault_inject_reset();
    remove_dir(obj, vol->v_vid, dir_names[0], 3, did);
    return ret;
}
