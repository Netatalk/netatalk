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
 * @brief Unit tests of the dbd volume scan under the afpd fault injector
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/cnid.h>
#include <atalk/compat.h>
#include <atalk/logger.h>
#include <atalk/unicode.h>
#include <atalk/util.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

#include "cmd_dbd.h"
#include "faultinject.h"

/* The scan reads this between directory entries, as the dbd signal handlers
 * set it */
volatile sig_atomic_t dbd_scanvol_test_alarmed;

static int tests_run;
static int tests_failed;
/* "CNID mismatch" lines that the scan logged */
static int mismatches;

/* Scratch volume: the share and the CNID database in two subdirectories of
 * one mkdtemp directory, so the scan never meets the database file */
struct dbd_scratch {
    char base[MAXPATHLEN];
    char share[MAXPATHLEN];
    char dbdir[MAXPATHLEN];
    char dbfile[MAXPATHLEN];
    char uuid[37];
    struct vol vol;
};

/* a loaded volume's server object; the runner's group stands in for the
 * sessions' group, which a test host may lack */
static AFPObj scratch_obj;

/*! @brief Print one TAP result line */
static void report(int passed, const char *name)
{
    tests_run++;
    printf("%s %d - %s\n", passed ? "ok" : "not ok", tests_run, name);

    if (!passed) {
        tests_failed++;
    }
}

/*! @brief Print the TAP line of a case that cannot run here */
static void skip(const char *name, const char *why)
{
    tests_run++;
    printf("ok %d - %s # SKIP %s\n", tests_run, name, why);
}

/*!
 * @brief Print a dbd log line as a TAP diagnostic
 *
 * The test build stands in for the dbd program, whose dbd_log prints to
 * stdout.
 */
void dbd_scanvol_test_log(enum logtype lt, const char *fmt, ...)
{
    va_list args;

    if (lt != LOGSTD) {
        return;
    }

    if (strstr(fmt, "CNID mismatch") != NULL) {
        mismatches++;
    }

    printf("# ");
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}

/*!
 * @brief Create the scratch volume with an empty SQLite CNID database
 *
 * @returns 0, or -1 when a directory or the database cannot be made
 */
static int scratch_setup(struct dbd_scratch *s)
{
    char made[MAXPATHLEN];
    int len = snprintf(made, sizeof(made), "%s/netatalk-dbd-XXXXXX",
                       tmpdir());
    memset(s, 0, sizeof(*s));

    if (len <= 0 || (size_t)len >= sizeof(made) || mkdtemp(made) == NULL) {
        return -1;
    }

    /* canonical like a loaded volume's path, which the backend compares
     * with its resolved database directory */
    if (realpath(made, s->base) == NULL) {
        rmdir(made);
        return -1;
    }

    snprintf(s->share, sizeof(s->share), "%s/share", s->base);
    snprintf(s->dbdir, sizeof(s->dbdir), "%s/db", s->base);

    if (mkdir(s->share, 0700) != 0 || mkdir(s->dbdir, 0700) != 0) {
        return -1;
    }

    snprintf(s->uuid, sizeof(s->uuid), "%s",
             "9B1D7E6A-5C3F-4A2B-8D0E-1F2A3B4C5D6E");
    scratch_obj.options.netatalk_gid = getegid();
    s->vol.v_obj = &scratch_obj;

    /* only root keeps a shared volume's state */
    if (geteuid() != 0) {
        s->vol.v_flags |= AFPVOL_PRIVATE;
        s->vol.v_private_uid = geteuid();
    }

    s->vol.v_path = s->share;
    s->vol.v_dbpath = s->dbdir;
    s->vol.v_localname = "dbdtest";
    s->vol.v_uuid = s->uuid;
    s->vol.v_adouble = AD_VERSION2;
    s->vol.v_vfs_ea = AFPVOL_EA_AD;
    s->vol.v_volcharset = CH_UTF8;
    s->vol.v_maccharset = CH_MAC;
    s->vol.v_volcodepage = "UTF8";
    snprintf(s->dbfile, sizeof(s->dbfile), "%s/%s.sqlite", s->dbdir,
             s->vol.v_localname);
    initvol_vfs(&s->vol);
    s->vol.v_cdb = cnid_open(&s->vol, "sqlite", 0);
    return s->vol.v_cdb != NULL ? 0 : -1;
}

/*!
 * @brief Close the scratch volume's CNID database and remove its files
 */
static void scratch_remove_db(struct dbd_scratch *s)
{
    const char *suffixes[] = { "-wal", "-shm", "-journal" };
    char path[MAXPATHLEN];

    if (s->vol.v_cdb != NULL) {
        cnid_close(s->vol.v_cdb);
        s->vol.v_cdb = NULL;
    }

    if (s->base[0] == '\0') {
        return;
    }

    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", s->dbfile, suffixes[i]);
        unlink(path);
    }

    unlink(s->dbfile);
}

/*!
 * @brief Close the scratch volume and remove what the test and the scan made
 */
static void scratch_cleanup(struct dbd_scratch *s)
{
    char path[MAXPATHLEN];
    scratch_remove_db(s);

    if (s->base[0] == '\0') {
        return;
    }

    rmdir(s->dbdir);
    snprintf(path, sizeof(path), "%s/%s/sample", s->share, ADv2_DIRNAME);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sample", s->share);
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s/.Parent", s->share, ADv2_DIRNAME);
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s", s->share, ADv2_DIRNAME);
    rmdir(path);
    rmdir(s->share);
    rmdir(s->base);
}

/*!
 * @brief A repair whose new .AppleDouble cannot be opened again fails
 *
 * On a directory without .AppleDouble the scan opens that name twice with
 * O_DIRECTORY. The first open finds it missing, and the second reopens it
 * after ad_open created it. The injector fails the second open with EACCES.
 * The created .Parent proves that the failure hit the reopen, and the scan
 * has to report an error.
 */
static void test_new_addir_reopen_failure(void)
{
    const char *name = "a repair that cannot reopen its new .AppleDouble fails";
    struct dbd_scratch s;
    char path[MAXPATHLEN];
    char origcwd[MAXPATHLEN];
    struct stat st;
    int ret;
    int fired;
    int calls;
    int created;

    if (scratch_setup(&s) < 0 || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create the scratch volume: %s\n",
               strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    snprintf(path, sizeof(path), "%s/probe", s.base);

    if (!faultinject_open_works(path)) {
        scratch_cleanup(&s);
        skip(name, "fault injection inactive");
        return;
    }

    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_flags = O_DIRECTORY;
    fi.open_fail_after = 1;
    fi.open_errno = EACCES;
    ret = cmd_dbd_scanvol(&s.vol, 0);
    fired = (fi.open_fail_after == -1);
    calls = fi.open_calls;
    fault_inject_reset();
    /* the scan moved into the share */
    (void)chdir(origcwd);
    snprintf(path, sizeof(path), "%s/%s/.Parent", s.share, ADv2_DIRNAME);
    created = (stat(path, &st) == 0);
    scratch_cleanup(&s);

    if (!fired) {
        printf("# the injected open() never fired, %d directory opens seen\n",
               calls);
    } else if (!created) {
        printf("# .AppleDouble/.Parent is missing: the failure hit the first "
               "open, not the reopen\n");
    } else if (ret != -1) {
        printf("# cmd_dbd_scanvol returned %d after the failed reopen\n", ret);
    }

    report(fired && created && ret == -1, name);
}

/*!
 * @brief Create an empty file in the scratch share
 *
 * @param[in]  s     scratch volume
 * @param[in]  name  file name
 * @param[out] path  receives the file's path, MAXPATHLEN bytes
 * @param[out] st    receives the file's stat
 * @returns 0, or -1 when the file cannot be made
 */
static int scratch_file(const struct dbd_scratch *s, const char *name,
                        char *path, struct stat *st)
{
    int fd;
    int ret;
    snprintf(path, MAXPATHLEN, "%s/%s", s->share, name);
    fd = open(path, O_CREAT | O_RDWR | O_EXCL, 0600);

    if (fd < 0) {
        return -1;
    }

    ret = fstat(fd, st);
    close(fd);
    return ret;
}

/*!
 * @brief Create a data file and valid v2 metadata with a known CNID hint
 *
 * @param[in] s  scratch volume
 * @returns 0, or -1 when the file or its metadata cannot be made
 */
static int scratch_metadata(struct dbd_scratch *s)
{
    struct adouble ad;
    struct stat st;
    char path[MAXPATHLEN];
    /* SQLite returns a string; ad_setid copies the full fixed-width field. */
    char stamp[ADEDLEN_PRIVSYN] = {0};
    int ret;
    ad_init(&ad, &s->vol);

    if (ad_open(&ad, s->share, ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_RDWR
                | ADFLAGS_CREATE, 0700) != 0) {
        return -1;
    }

    ad_close(&ad, ADFLAGS_HF);

    if (scratch_file(s, "sample", path, &st) != 0
            || cnid_getstamp(s->vol.v_cdb, stamp, sizeof(stamp)) != 0) {
        return -1;
    }

    ad_init(&ad, &s->vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0600) != 0) {
        return -1;
    }

    ret = ad_setid(&ad, st.st_dev, st.st_ino, htonl(1000), htonl(2), stamp);

    if (ret == 1) {
        ret = ad_flush(&ad);
    } else {
        errno = EINVAL;
        ret = -1;
    }

    ad_close(&ad, ADFLAGS_HF);
    return ret;
}

/*! @brief Read the metadata bytes and stat for before/after comparisons */
static ssize_t metadata_snapshot(const char *path, char *buf, struct stat *st)
{
    int fd = open(path, O_RDONLY);
    ssize_t len = -1;

    if (fd >= 0) {
        if (fstat(fd, st) == 0) {
            len = read(fd, buf, AD_DATASZ2);
        }

        close(fd);
    }

    return len;
}

/*! @brief Compare metadata content and modification times, ignoring read atime */
static int metadata_unchanged(const char *path, const char *before,
                              ssize_t before_len, const struct stat *before_st)
{
    char after[AD_DATASZ2];
    struct stat after_st;
    struct timespec before_mtime, after_mtime;
    ssize_t after_len = metadata_snapshot(path, after, &after_st);

    if (before_len < 0 || after_len != before_len) {
        return 0;
    }

    before_mtime = atalk_stat_mtime_timespec(before_st);
    after_mtime = atalk_stat_mtime_timespec(&after_st);
    return before_st->st_size == after_st.st_size
           && before_st->st_ctime == after_st.st_ctime
           && before_mtime.tv_sec == after_mtime.tv_sec
           && before_mtime.tv_nsec == after_mtime.tv_nsec
           && memcmp(before, after, (size_t)before_len) == 0;
}

/*! @brief Strict reads use O_RDONLY, while ordinary v2 opens retain O_RDWR */
static void test_strict_metadata(void)
{
    const int conflicting[] = {
        ADFLAGS_RDWR, ADFLAGS_CREATE, ADFLAGS_TRUNC, ADFLAGS_EXCL,
        ADFLAGS_SETSHRMD, ADFLAGS_CHECK_OF, ADFLAGS_DF, ADFLAGS_RF,
    };
    struct dbd_scratch s;
    struct adouble ad;
    struct stat st;
    char path[MAXPATHLEN];
    int passed = 1;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    snprintf(path, sizeof(path), "%s/sample", s.share);
    ad_init(&ad, &s.vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY_STRICT) != 0) {
        passed = 0;
    } else {
        passed = (fcntl(ad_meta_fileno(&ad), F_GETFL) & O_ACCMODE) == O_RDONLY;
        /* A strict handle cannot be reused for a write upgrade. */
        passed &= ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDWR) == -1
                  && errno == EINVAL;
        ad_close(&ad, ADFLAGS_HF);
    }

    ad_init(&ad, &s.vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY) != 0) {
        passed = 0;
    } else {
        passed &= (fcntl(ad_meta_fileno(&ad), F_GETFL) & O_ACCMODE) == O_RDWR;
        /* A strict request must not inherit an existing writable handle. */
        passed &= ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY_STRICT) == -1
                  && errno == EINVAL;
        ad_close(&ad, ADFLAGS_HF);
    }

    for (size_t i = 0; i < sizeof(conflicting) / sizeof(conflicting[0]); i++) {
        ad_init(&ad, &s.vol);
        passed &= ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY_STRICT
                          | conflicting[i]) == -1 && errno == EINVAL;
        passed &= ad_meta_fileno(&ad) == -1 && ad.ad_meta_refcount == 0;
    }

    report(passed,
           "strict metadata opens are read-only and preserve ordinary v2 promotion");
    snprintf(path, sizeof(path), "%s/%s/sample", s.share, ADv2_DIRNAME);
    passed = truncate(path, 0) == 0;
    snprintf(path, sizeof(path), "%s/sample", s.share);
    ad_init(&ad, &s.vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY_STRICT) == 0) {
        passed = 0;
        ad_close(&ad, ADFLAGS_HF);
    } else {
        passed &= errno == EIO && ad_meta_fileno(&ad) == -1
                  && ad.ad_meta_refcount == 0 && ad.ad_mdp->adf_refcount == 0;
    }

    snprintf(path, sizeof(path), "%s/%s/sample", s.share, ADv2_DIRNAME);
    passed &= stat(path, &st) == 0 && st.st_size == 0;
    report(passed,
           "strict reads reject empty v2 metadata and close the failed open");
    scratch_cleanup(&s);
}

/*! @brief Both scan modes preserve writable empty and read-only valid sidecars */
static void test_scan_metadata(int empty, dbd_flags_t flags, const char *name)
{
    struct dbd_scratch s;
    char path[MAXPATHLEN], origcwd[MAXPATHLEN], before[AD_DATASZ2];
    struct stat before_st;
    struct timespec times[2] = {{946684800, 0}, {946684800, 0}};
    ssize_t before_len;
    cnid_t id;
    int ret, passed;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    snprintf(path, sizeof(path), "%s/%s/sample", s.share, ADv2_DIRNAME);

    if ((empty && truncate(path, 0) != 0)
            || utimensat(AT_FDCWD, path, times, 0) != 0
            || chmod(path, empty ? 0600 : 0444) != 0) {
        printf("Bail out! cannot prepare metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    before_len = metadata_snapshot(path, before, &before_st);
    ret = cmd_dbd_scanvol(&s.vol, DBD_FLAGS_SCAN | flags);
    passed = chdir(origcwd) == 0 && ret == 0
             && metadata_unchanged(path, before, before_len, &before_st);
    id = cnid_get(s.vol.v_cdb, htonl(2), "sample", strlen("sample"));

    if (!empty) {
        /* Prove the entry was processed, including its hint when -i is absent. */
        passed &= id != CNID_INVALID
                  && ((flags & DBD_FLAGS_STRIP_AD) || id == htonl(1000));
    }

    scratch_cleanup(&s);
    report(passed, name);
}

/*! @brief Ordinary maintenance repairs empty headers and mismatched CNID hints */
static void test_metadata_repair(int empty)
{
    struct dbd_scratch s;
    struct adouble ad;
    struct stat st = {0};
    char path[MAXPATHLEN], origcwd[MAXPATHLEN], stamp[ADEDLEN_PRIVSYN];
    cnid_t id;
    int passed;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    snprintf(path, sizeof(path), "%s/sample", s.share);
    passed = stat(path, &st) == 0;
    /* The database takes precedence over the fixture's stale hint of 1000. */
    id = cnid_add(s.vol.v_cdb, &st, htonl(2), "sample", strlen("sample"),
                  htonl(2000));
    passed &= id == htonl(2000);
    snprintf(path, sizeof(path), "%s/%s/sample", s.share, ADv2_DIRNAME);
    passed &= !empty || truncate(path, 0) == 0;
    passed &= cmd_dbd_scanvol(&s.vol, 0) == 0;
    passed &= chdir(origcwd) == 0;
    passed &= stat(path, &st) == 0 && st.st_size > 0;
    snprintf(path, sizeof(path), "%s/sample", s.share);
    passed &= stat(path, &st) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "sample", strlen("sample")) == id;
    cnid_getstamp(s.vol.v_cdb, stamp, sizeof(stamp));
    ad_init(&ad, &s.vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY_STRICT) != 0) {
        passed = 0;
    } else {
        passed &= ad_getid(&ad, st.st_dev, st.st_ino, htonl(2), stamp) == id;
        ad_close(&ad, ADFLAGS_HF);
    }

    scratch_cleanup(&s);
    report(passed, empty ? "ordinary maintenance repairs empty v2 metadata"
           : "ordinary maintenance replaces a stale hint with the database CNID");
}

/*!
 * @brief Give the scratch database a row for a file that is gone
 *
 * @param[in] s  scratch volume
 * @returns the row's CNID, or CNID_INVALID when the file or the row cannot
 *          be made
 */
static cnid_t scratch_gone_row(const struct dbd_scratch *s)
{
    struct stat st;
    char path[MAXPATHLEN];
    cnid_t id;

    if (scratch_file(s, "gone", path, &st) != 0) {
        return CNID_INVALID;
    }

    id = cnid_add(s->vol.v_cdb, &st, htonl(2), "gone", strlen("gone"),
                  CNID_INVALID);
    unlink(path);
    return id;
}

/*! @brief -f empties the database, and the scan fills it from the volume */
static void test_force_rebuild(void)
{
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    int passed;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    passed = scratch_gone_row(&s) != CNID_INVALID;
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE) == 0;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "gone", strlen("gone"))
              == CNID_INVALID;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "sample", strlen("sample"))
              == htonl(1000);
    scratch_cleanup(&s);
    report(passed, "-f empties the CNID database before the scan fills it");
}

/*! @brief -f rebuilds a volume that is not UTF-8, its names as on disk */
static void test_force_latin1_volume(void)
{
    static const char name[] = "-f rebuilds a volume that is not UTF-8";
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    char path[MAXPATHLEN];
    struct stat st;
    int passed;

    if (scratch_setup(&s) < 0 || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create the scratch volume: %s\n",
               strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    if ((s.vol.v_volcharset = add_charset("ISO-8859-1")) == (charset_t) -1) {
        scratch_cleanup(&s);
        skip(name, "ISO-8859-1 does not load");
        return;
    }

    passed = scratch_file(&s, "caf\xe9", path, &st) == 0;

    if (!passed && errno == EILSEQ) {
        scratch_cleanup(&s);
        skip(name, "the file system takes UTF-8 names alone");
        return;
    }

    s.vol.v_volcodepage = "ISO-8859-1";
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE) == 0;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "caf\xe9", strlen("caf\xe9"))
              != CNID_INVALID;
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s/caf\xe9", s.share, ADv2_DIRNAME);
    unlink(path);
    scratch_cleanup(&s);
    report(passed, name);
}

/*! @brief A volume root that the scan may not read fails it, before a wipe */
static void test_force_unreadable_root(void)
{
    static const char name[] =
        "-f and -s fail on a volume root they cannot read, the database kept";
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    cnid_t id;
    int passed;

    if (geteuid() == 0) {
        skip(name, "root reads every directory");
        return;
    }

    /* with the root's metadata in place, listing the root is what fails */
    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    id = scratch_gone_row(&s);
    passed = id != CNID_INVALID && chmod(s.share, 0300) == 0;
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE) == -1;
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE | DBD_FLAGS_SCAN) == -1;
    passed &= chmod(s.share, 0700) == 0;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "gone", strlen("gone")) == id;
    scratch_cleanup(&s);
    report(passed, name);
}

/*! @brief A signal before the wipe stops -f and keeps the database */
static void test_force_interrupted(void)
{
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    cnid_t id;
    int ret;
    int passed;

    if (scratch_setup(&s) < 0 || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create the scratch volume: %s\n",
               strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    id = scratch_gone_row(&s);
    alarmed = 1;
    ret = cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE);
    alarmed = 0;
    passed = id != CNID_INVALID && ret == -1;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "gone", strlen("gone")) == id;
    scratch_cleanup(&s);
    report(passed, "-f keeps the CNID database when a signal comes first");
}

/*!
 * @brief Recreate the database with the volume's row under another path
 *
 * The volume is opened once at old, then again at its share under the same
 * name and UUID. The open only inserts a missing row, so the row keeps old
 * and the stamp of the share cannot be read, as after changing a volume's
 * path in afp.conf.
 *
 * @param[in] s    scratch volume
 * @param[in] old  the earlier path, an existing directory
 * @returns 0, or -1 when the database cannot be opened
 */
static int scratch_moved_volume(struct dbd_scratch *s, char *old)
{
    scratch_remove_db(s);
    s->vol.v_path = old;
    s->vol.v_cdb = cnid_open(&s->vol, "sqlite", 0);
    s->vol.v_path = s->share;

    if (s->vol.v_cdb == NULL) {
        return -1;
    }

    cnid_close(s->vol.v_cdb);
    s->vol.v_cdb = cnid_open(&s->vol, "sqlite", 0);
    return s->vol.v_cdb != NULL ? 0 : -1;
}

/*!
 * @brief Check that a file's v2 metadata carries the given database stamp
 *
 * @param[in] s      scratch volume
 * @param[in] name   file name in the share
 * @param[in] stamp  database stamp of ADEDLEN_PRIVSYN bytes
 * @returns 1 when it does, or 0
 */
static int metadata_has_stamp(struct dbd_scratch *s, const char *name,
                              const char *stamp)
{
    struct adouble ad;
    char path[MAXPATHLEN];
    const char *ade;
    int ret = 0;
    snprintf(path, sizeof(path), "%s/%s", s->share, name);
    ad_init(&ad, &s->vol);

    if (ad_open(&ad, path, ADFLAGS_HF | ADFLAGS_RDONLY) != 0) {
        return 0;
    }

    ade = ad_entry(&ad, ADEID_PRIVSYN);
    ret = ade != NULL
          && ad_getentrylen(&ad, ADEID_PRIVSYN) == ADEDLEN_PRIVSYN
          && memcmp(ade, stamp, ADEDLEN_PRIVSYN) == 0;
    ad_close(&ad, ADFLAGS_HF);
    return ret;
}

/*!
 * @brief -f recovers a volume whose path changed under the same name
 *
 * Without a stamp a plain run refuses before it writes metadata. -f moves the
 * volume's row to the configured path, and the metadata the rebuild writes,
 * -i making each stored CNID differ, carries the database's stamp.
 */
static void test_force_moved_volume(void)
{
    static const char name[] =
        "-f recovers a volume whose path changed under the same name";
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    char old[MAXPATHLEN];
    char stamp[ADEDLEN_PRIVSYN] = {0};
    int passed;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    snprintf(old, sizeof(old), "%s/old", s.base);

    if (mkdir(old, 0700) != 0 || scratch_moved_volume(&s, old) != 0) {
        printf("Bail out! cannot move the scratch volume: %s\n",
               strerror(errno));
        rmdir(old);
        scratch_cleanup(&s);
        exit(1);
    }

    passed = cnid_getstamp(s.vol.v_cdb, stamp, sizeof(stamp)) != 0;
    passed &= cmd_dbd_scanvol(&s.vol, 0) == -1;
    passed &= chdir(origcwd) == 0;
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE | DBD_FLAGS_STRIP_AD)
              == 0;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_getstamp(s.vol.v_cdb, stamp, sizeof(stamp)) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "sample", strlen("sample"))
              != CNID_INVALID;
    passed &= metadata_has_stamp(&s, "sample", stamp);
    rmdir(old);
    scratch_cleanup(&s);
    report(passed, name);
}

static int (*backend_wipe)(struct _cnid_db *cdb);

/*!
 * @brief Wipe through the backend, then raise the flag a signal sets
 *
 * @param[in] cdb  CNID database
 * @returns the backend wipe's result
 */
static int wipe_then_signal(struct _cnid_db *cdb)
{
    int ret = backend_wipe(cdb);
    alarmed = 1;
    return ret;
}

/*! @brief A signal during the scan fails -f after the wipe */
static void test_force_interrupted_scan(void)
{
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    int ret;
    int passed;

    if (scratch_setup(&s) < 0 || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create the scratch volume: %s\n",
               strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    passed = scratch_gone_row(&s) != CNID_INVALID;
    backend_wipe = s.vol.v_cdb->cnid_wipe;
    s.vol.v_cdb->cnid_wipe = wipe_then_signal;
    ret = cmd_dbd_scanvol(&s.vol, DBD_FLAGS_FORCE);
    alarmed = 0;
    s.vol.v_cdb->cnid_wipe = backend_wipe;
    passed &= ret == -1;
    passed &= chdir(origcwd) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), "gone", strlen("gone"))
              == CNID_INVALID;
    scratch_cleanup(&s);
    report(passed, "-f fails when a signal comes during the scan");
}

/*! @brief -i updates a stored CNID that differs from the database's, once */
static void test_ignored_hint_updated_once(void)
{
    struct dbd_scratch s;
    char origcwd[MAXPATHLEN];
    int first;
    int passed;

    if (scratch_setup(&s) < 0 || scratch_metadata(&s) != 0
            || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create metadata: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    mismatches = 0;
    passed = cmd_dbd_scanvol(&s.vol, DBD_FLAGS_STRIP_AD) == 0;
    passed &= chdir(origcwd) == 0;
    first = mismatches;
    passed &= cmd_dbd_scanvol(&s.vol, DBD_FLAGS_STRIP_AD) == 0;
    passed &= chdir(origcwd) == 0;
    passed &= first == 1 && mismatches == 1;
    scratch_cleanup(&s);
    report(passed, "-i updates a stored CNID that differs, and only once");
}

/*!
 * @brief -c leaves a hex name whose decoded name is taken, with its CNID
 */
static void test_convert_taken_name(void)
{
    struct dbd_scratch s;
    struct stat st;
    struct stat other;
    char path[MAXPATHLEN];
    char taken[MAXPATHLEN];
    char origcwd[MAXPATHLEN];
    cnid_t id = CNID_INVALID;
    int passed;

    if (scratch_setup(&s) < 0 || getcwd(origcwd, sizeof(origcwd)) == NULL) {
        printf("Bail out! cannot create the volume: %s\n", strerror(errno));
        scratch_cleanup(&s);
        exit(1);
    }

    /* the EA layout, where -c converts and decodes names */
    s.vol.v_adouble = AD_VERSION_EA;
    s.vol.v_vfs_ea = AFPVOL_EA_SYS;
    initvol_vfs(&s.vol);
    passed = scratch_file(&s, ":2eplan", path, &st) == 0
             && scratch_file(&s, ".plan", taken, &other) == 0
             && (id = cnid_add(s.vol.v_cdb, &st, htonl(2), ":2eplan",
                               strlen(":2eplan"), CNID_INVALID)) != CNID_INVALID;
    (void)cmd_dbd_scanvol(&s.vol, DBD_FLAGS_V2TOEA);
    passed &= chdir(origcwd) == 0;
    passed &= access(path, F_OK) == 0 && access(taken, F_OK) == 0;
    passed &= cnid_get(s.vol.v_cdb, htonl(2), ":2eplan", strlen(":2eplan"))
              == id;
    unlink(path);
    unlink(taken);
    scratch_cleanup(&s);
    report(passed, "-c leaves a hex name whose decoded name is taken, with its "
                   "CNID");
}

/*!
 * @brief Run the dbd scan tests and print their TAP results
 *
 * The charsets and the CNID backends register as they do in dbd, where
 * afp.conf supplies the charset names, and libatalk errors go to stderr.
 *
 * @returns 0 when every test passes or skips, or 1
 */
int main(void)
{
    printf("TAP version 13\n");
    set_processname("dbdtest");
    setuplog("default:error", "/dev/stderr", false);

    if (set_charset_name(CH_UNIX, "UTF8") != 0
            || set_charset_name(CH_MAC, "MAC_ROMAN") != 0) {
        printf("Bail out! cannot initialize built-in charsets\n");
        return 1;
    }

    cnid_init();
    test_new_addir_reopen_failure();
    test_strict_metadata();
    test_scan_metadata(1, 0, "-s leaves empty v2 metadata unchanged");
    test_scan_metadata(1, DBD_FLAGS_STRIP_AD,
                       "-s -i leaves empty v2 metadata unchanged");
    test_scan_metadata(0, 0,
                       "-s reads a CNID hint from read-only v2 metadata without changing it");
    test_scan_metadata(0, DBD_FLAGS_STRIP_AD,
                       "-s -i leaves valid read-only v2 metadata unchanged");
    test_metadata_repair(1);
    test_metadata_repair(0);
    test_force_rebuild();
    test_force_latin1_volume();
    test_force_unreadable_root();
    test_force_interrupted();
    test_force_moved_volume();
    test_force_interrupted_scan();
    test_ignored_hint_updated_once();
    test_convert_taken_name();
    printf("1..%d\n", tests_run);
    return tests_failed == 0 ? 0 : 1;
}
