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
 * @brief Component tests of the CNID databases, their name searches and volume identity
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
#include <acl/libacl.h>
#include <sys/acl.h>
#endif

#include <sqlite3.h>

#include <atalk/cnid.h>
#include <atalk/cnid_sqlite_private.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/sl_names.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "afpfunc_helpers.h"
#include "desktop.h"
#ifdef SPOTLIGHT_BACKEND_XAPIAN
#include "etc/spotlight/sl_backends.h"
#endif
#include "faultinject.h"
#include "subtests_cnid.h"
#include "subtests_conf.h"
#include "test.h"
#include "test_capabilities.h"
#include "volume.h"

/*! @brief A loaded volume's server object, with the stand-in sessions' group */
static AFPObj *cnid_test_obj(void)
{
    static AFPObj obj;
    obj.options.netatalk_gid = test_sessions_gid();
    return &obj;
}

/*!
 * @brief Root's preparation refuses a link at any database or companion name
 *
 * @returns 0, or the number of the first failed check, TEST_SKIP without root
 *          or a scratch directory
 */
int utest_cnid_sqlite_symlinks_rejected(void)
{
    char base[MAXPATHLEN];
    char main_dir[MAXPATHLEN];
    char aux_dir[MAXPATHLEN];
    char sentinel[MAXPATHLEN];
    char main_link[MAXPATHLEN];
    char aux_db[MAXPATHLEN];
    char aux_wal[MAXPATHLEN];
    char aux_shm[MAXPATHLEN];
    char aux_journal[MAXPATHLEN];
    char desktop[MAXPATHLEN + 16];
    char uuid_main[] = "11111111-2222-3333-4444-555555555555";
    char uuid_aux[] = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    const char sentinel_data[] = "netatalk-sentinel";
    struct _cnid_db *cdb = NULL;
    struct stat st;
    struct vol vol;
    sqlite3 *seed = NULL;
    int fd = -1;
    int result = 1;
    int len;
    len = snprintf(base, sizeof(base),
                   "%s/netatalk-cnid-symlink-XXXXXX", tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    if (snprintf(main_dir, sizeof(main_dir), "%s/main", base)
            >= sizeof(main_dir)
            || snprintf(aux_dir, sizeof(aux_dir), "%s/aux", base)
            >= sizeof(aux_dir)
            || snprintf(sentinel, sizeof(sentinel), "%s/sentinel", base)
            >= sizeof(sentinel)
            || snprintf(main_link, sizeof(main_link), "%s/main.sqlite", main_dir)
            >= sizeof(main_link)
            || snprintf(aux_db, sizeof(aux_db), "%s/aux.sqlite", aux_dir)
            >= sizeof(aux_db)
            || snprintf(aux_wal, sizeof(aux_wal), "%s-wal", aux_db)
            >= sizeof(aux_wal)
            || snprintf(aux_shm, sizeof(aux_shm), "%s-shm", aux_db)
            >= sizeof(aux_shm)
            || snprintf(aux_journal, sizeof(aux_journal), "%s-journal", aux_db)
            >= sizeof(aux_journal)) {
        result = 2;
        goto cleanup;
    }

    if (mkdir(main_dir, 0700) != 0 || mkdir(aux_dir, 0700) != 0) {
        result = 3;
        goto cleanup;
    }

    fd = open(sentinel, O_RDWR | O_CREAT | O_EXCL, 0600);

    if (fd < 0
            || write(fd, sentinel_data, sizeof(sentinel_data) - 1)
            != sizeof(sentinel_data) - 1
            || fchmod(fd, 0600) != 0) {
        result = 4;
        goto cleanup;
    }

    if (symlink(sentinel, main_link) != 0) {
        result = 5;
        goto cleanup;
    }

    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_dbpath = main_dir;
    vol.v_localname = "main";
    vol.v_path = main_dir;
    vol.v_uuid = uuid_main;
    cdb = cnid_open(&vol, "sqlite", 0);

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
        result = 6;
        goto cleanup;
    }

    if (fstat(fd, &st) != 0 || (st.st_mode & 07777) != 0600
            || st.st_size != sizeof(sentinel_data) - 1) {
        result = 7;
        goto cleanup;
    }

    if (sqlite3_open_v2(aux_db, &seed,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        NULL) != SQLITE_OK) {
        result = 8;
        goto cleanup;
    }

    if (sqlite3_close(seed) != SQLITE_OK) {
        result = 8;
        goto cleanup;
    }

    seed = NULL;

    if (chmod(aux_db, 0666) != 0 || symlink(sentinel, aux_wal) != 0) { //NOSONAR: granting permissions to 'others' is intentional
        result = 9;
        goto cleanup;
    }

    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_dbpath = aux_dir;
    vol.v_localname = "aux";
    vol.v_path = aux_dir;
    vol.v_uuid = uuid_aux;
    cdb = cnid_open(&vol, "sqlite", 0);

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
        result = 10;
        goto cleanup;
    }

    if (fstat(fd, &st) != 0 || (st.st_mode & 07777) != 0600
            || st.st_size != sizeof(sentinel_data) - 1) {
        result = 11;
        goto cleanup;
    }

    if (unlink(aux_wal) != 0 || symlink(sentinel, aux_shm) != 0) {
        result = 12;
        goto cleanup;
    }

    cdb = cnid_open(&vol, "sqlite", 0);

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
        result = 13;
        goto cleanup;
    }

    if (fstat(fd, &st) != 0 || (st.st_mode & 07777) != 0600
            || st.st_size != sizeof(sentinel_data) - 1) {
        result = 14;
        goto cleanup;
    }

    result = 0;
cleanup:

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    if (seed != NULL) {
        sqlite3_close(seed);
    }

    if (fd >= 0) {
        close(fd);
    }

    unlink(main_link);
    unlink(aux_wal);
    unlink(aux_shm);
    unlink(aux_journal);
    unlink(aux_db);
    unlink(sentinel);
    /* cnid_open() as root makes the desktop folder of a shared volume */
    snprintf(desktop, sizeof(desktop), "%s/.AppleDesktop", main_dir);
    rmdir(desktop);
    snprintf(desktop, sizeof(desktop), "%s/.AppleDesktop", aux_dir);
    rmdir(desktop);
    rmdir(main_dir);
    rmdir(aux_dir);
    rmdir(base);
    return result;
}

/* Scratch volume for cnid_open() tests: a mkdtemp directory serving as share
 * and, unless cnid_scratch_separate_db() moves it, as database directory */
struct cnid_scratch {
    char base[MAXPATHLEN];
    char dbdir[MAXPATHLEN];
    char dbfile[MAXPATHLEN];
    char uuid[37];
    struct vol vol;
};

/*!
 * @brief Create the scratch volume; -1 when the directory cannot be made
 */
static int cnid_scratch_setup(struct cnid_scratch *s, const char *tag,
                              char *localname, const char *uuid)
{
    char made[MAXPATHLEN];
    int len = snprintf(made, sizeof(made), "%s/netatalk-cnid-%s-XXXXXX",
                       tmpdir(), tag);

    /* a shared volume's state is root's: without root there is none */
    if (geteuid() != 0) {
        return -1;
    }

    /* a session's user must search it: the preparation widens no directory */
    if (len <= 0 || (size_t)len >= sizeof(made) || mkdtemp(made) == NULL
            || chmod(made, 0755) != 0) { //NOSONAR c:S2612: the test needs this mode
        return -1;
    }

    /* canonical like a loaded volume's path, which the backend compares
     * with its resolved database directory */
    if (realpath(made, s->base) == NULL) {
        rmdir(made);
        return -1;
    }

    s->dbdir[0] = '\0';
    snprintf(s->dbfile, sizeof(s->dbfile), "%s/%s.sqlite", s->base, localname);
    snprintf(s->uuid, sizeof(s->uuid), "%s", uuid);
    memset(&s->vol, 0, sizeof(s->vol));
    s->vol.v_obj = cnid_test_obj();
    s->vol.v_dbpath = s->base;
    s->vol.v_localname = localname;
    s->vol.v_path = s->base;
    s->vol.v_uuid = s->uuid;
    return 0;
}

/*!
 * @brief Keep the scratch volume's database in a subdirectory of its share
 */
static int cnid_scratch_separate_db(struct cnid_scratch *s)
{
    snprintf(s->dbdir, sizeof(s->dbdir), "%s/db", s->base);

    if (mkdir(s->dbdir, 0700) != 0) {
        s->dbdir[0] = '\0';
        return -1;
    }

    snprintf(s->dbfile, sizeof(s->dbfile), "%s/%s.sqlite", s->dbdir,
             s->vol.v_localname);
    s->vol.v_dbpath = s->dbdir;
    return 0;
}

/*!
 * @brief Whether the scratch volume's sqlite database exists
 */
static bool cnid_scratch_db_exists(const struct cnid_scratch *s)
{
    struct stat st;
    return stat(s->dbfile, &st) == 0;
}

/*!
 * @brief Remove the scratch volume with its database and companions
 */
static void cnid_scratch_cleanup(const struct cnid_scratch *s)
{
    const char *suffixes[] = { "-wal", "-shm", "-journal" };
    char companion[MAXPATHLEN];

    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        snprintf(companion, sizeof(companion), "%s%s", s->dbfile, suffixes[i]);
        unlink(companion);
    }

    unlink(s->dbfile);
    /* cnid_open() as root makes the desktop folder of a shared volume */
    snprintf(companion, sizeof(companion), "%s/.AppleDesktop",
             s->vol.v_dbpath);
    rmdir(companion);

    if (s->dbdir[0] != '\0') {
        rmdir(s->dbdir);
    }

    rmdir(s->base);
}

static int cnid_scratch_sql(const struct cnid_scratch *s, const char *fmt);

/*!
 * @brief Whether a shared database file is as cnid_prepare() makes it
 */
static bool cnid_prepared_file(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0
           && st.st_gid == test_sessions_gid() && st.st_size == 0
           && (st.st_mode & 07777) == 0660;
}

/*!
 * @brief cnid_prepare() makes a shared volume's state root's and its group's
 *
 * The scheme may be a 4.6 dbd one. A dotted path, a link or a user's database
 * directory is refused; at each state name only root's entry stays.
 *
 * @returns 0, 1 when a mode, the move or a refusal went wrong, TEST_SKIP
 *          without root or a scratch directory
 */
int utest_cnid_prepare_shared_sqlite(void)
{
    char base[MAXPATHLEN + 1];
    char dbdir[MAXPATHLEN + 1];
    char dbpath[MAXPATHLEN + 2];
    char desktop[MAXPATHLEN + 1];
    char olddesktop[MAXPATHLEN + 1];
    char oldicon[MAXPATHLEN + 1];
    char icon[MAXPATHLEN + 1];
    char dbfile[MAXPATHLEN + 1];
    char wal[MAXPATHLEN + 8];
    char shm[MAXPATHLEN + 8];
    char journal[MAXPATHLEN + 16];
    char target[MAXPATHLEN + 1];
    char kept[MAXPATHLEN + 16];
    char kepticon[MAXPATHLEN + 32];
    char aside[MAXPATHLEN + 48] = "";
    char entry[MAXPATHLEN + 32] = "";
    char jaside[MAXPATHLEN + 48] = "";
    char jentry[MAXPATHLEN + 64];
    char dotted[MAXPATHLEN + 8];
    char localname[] = "prepare";
    /* a 4.6 configuration's scheme, which sqlite serves */
    char scheme[] = "dbd";
    struct stat st;
    struct vol vol;
    ino_t squatted = 0;
    int result = 1;
    int len = snprintf(base, sizeof(base), "%s/netatalk-cnid-prepare-XXXXXX",
                       tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    snprintf(dbdir, sizeof(dbdir), "%s/db", base);
    /* as a [Global] 'vol dbpath' gives it */
    snprintf(dbpath, sizeof(dbpath), "%s/", dbdir);
    snprintf(desktop, sizeof(desktop), "%s/.AppleDesktop", dbdir);
    snprintf(olddesktop, sizeof(olddesktop), "%s/.AppleDesktop", base);
    snprintf(oldicon, sizeof(oldicon), "%s/icon", olddesktop);
    snprintf(icon, sizeof(icon), "%s/icon", desktop);
    snprintf(dbfile, sizeof(dbfile), "%s/prepare.sqlite", dbdir);
    snprintf(wal, sizeof(wal), "%s-wal", dbfile);
    snprintf(shm, sizeof(shm), "%s-shm", dbfile);
    snprintf(journal, sizeof(journal), "%s-journal", dbfile);
    snprintf(target, sizeof(target), "%s/target", base);
    snprintf(kept, sizeof(kept), "%s/kept", base);
    snprintf(kepticon, sizeof(kepticon), "%s/icon", kept);
    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_path = base;
    vol.v_dbpath = dbpath;
    vol.v_localname = localname;
    vol.v_cnidscheme = scheme;
    snprintf(dotted, sizeof(dotted), "%s/./db", base);
    vol.v_dbpath = dotted;

    if (cnid_prepare(&vol) != -1 || lstat(dbdir, &st) == 0) {
        fprintf(stderr, "cnid_prepare: %s passed\n", dotted);
        goto out;
    }

    vol.v_dbpath = dbpath;

    /* a Netatalk 2 desktop in the volume root, a user's */
    if (mkdir(olddesktop, 0755) != 0 || create_disk_file(oldicon) != 0 //NOSONAR c:S2612: the test needs this mode
            || chown(olddesktop, 1, 1) != 0) { //NOSONAR c:S5847: the test's own fixture
        goto out;
    }

    if (cnid_prepare(&vol) != 0 || cnid_prepare(&vol) != 0
            || stat(dbdir, &st) != 0 || (st.st_mode & 07777) != 0750
            || st.st_gid != test_sessions_gid()
            || stat(desktop, &st) != 0 || !S_ISDIR(st.st_mode)
            || st.st_uid != 0 || st.st_gid != test_sessions_gid()
            || (st.st_mode & 07777) != 03770
            || lstat(oldicon, &st) != 0 || lstat(icon, &st) == 0
            || !cnid_prepared_file(dbfile) || !cnid_prepared_file(wal)
            || !cnid_prepared_file(shm) || !cnid_prepared_file(journal)) {
        fprintf(stderr, "cnid_prepare: state of %s not as shared\n", dbdir);
        goto out;
    }

    /* a user's folder at the name moves aside for a new one of root's */
    if (rename(desktop, kept) != 0 || mkdir(desktop, 0755) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || chown(desktop, 1, 1) != 0 || stat(desktop, &st) != 0) { //NOSONAR c:S5847: the test's own fixture
        goto out;
    }

    squatted = st.st_ino;
    snprintf(aside, sizeof(aside), "%s/.AppleDesktop.%ju", dbdir,
             (uintmax_t)squatted);

    if (cnid_prepare(&vol) != 0 || stat(desktop, &st) != 0 || st.st_uid != 0
            || st.st_ino == squatted || (st.st_mode & 07777) != 03770
            || stat(aside, &st) != 0 || st.st_uid != 1) {
        fprintf(stderr, "cnid_prepare: a user's desktop folder in %s became "
                        "root's\n", dbdir);
        goto out;
    }

    /* and a user's directory with entries at the journal's name */
    snprintf(entry, sizeof(entry), "%s/x", journal);

    if (unlink(journal) != 0 || mkdir(journal, 0755) != 0 //NOSONAR c:S2612: the test needs this mode
            || create_disk_file(entry) != 0 || chown(journal, 1, 1) != 0 //NOSONAR c:S5847: the test's own fixture
            || stat(journal, &st) != 0) {
        goto out;
    }

    snprintf(jaside, sizeof(jaside), "%s.%ju", journal, (uintmax_t)st.st_ino);

    if (cnid_prepare(&vol) != 0 || !cnid_prepared_file(journal)
            || stat(jaside, &st) != 0) {
        fprintf(stderr, "cnid_prepare: a user's directory at %s stayed\n",
                journal);
        goto out;
    }

    if (unlink(dbfile) != 0 || symlink(target, dbfile) != 0 //NOSONAR c:S5847: the test's own fixture
            || cnid_prepare(&vol) != -1 || lstat(dbfile, &st) != 0
            || !S_ISLNK(st.st_mode) || lstat(target, &st) == 0) {
        fprintf(stderr, "cnid_prepare: a link as %s passed\n", dbfile);
        goto out;
    }

    /* root's file takes a user's place at a database name; a user's database
     * directory is refused */
    if (unlink(dbfile) != 0 || create_disk_file(dbfile) != 0
            || chown(dbfile, 1, 1) != 0 || unlink(shm) != 0 //NOSONAR c:S5847: the test's own fixture
            || create_disk_file(shm) != 0 || chown(shm, 1, 1) != 0
            || unlink(journal) != 0 || create_disk_file(journal) != 0
            || chown(journal, 1, 1) != 0 || cnid_prepare(&vol) != 0
            || !cnid_prepared_file(dbfile) || !cnid_prepared_file(shm)
            || !cnid_prepared_file(journal) || unlink(dbfile) != 0
            || unlink(wal) != 0 || unlink(shm) != 0 || unlink(journal) != 0
            || chown(dbdir, 1, 1) != 0 || cnid_prepare(&vol) != -1
            || lstat(dbfile, &st) == 0) {
        fprintf(stderr, "cnid_prepare: a user's state in %s passed\n", dbdir);
        goto out;
    }

    result = 0;
out:
    unlink(icon);
    unlink(dbfile);
    unlink(wal);
    unlink(shm);
    unlink(journal);
    unlink(target);
    rmdir(desktop);

    if (aside[0] != '\0') {
        rmdir(aside);
    }

    if (jaside[0] != '\0') {
        snprintf(jentry, sizeof(jentry), "%s/x", jaside);
        unlink(jentry);
        rmdir(jaside);
    }

    if (entry[0] != '\0') {
        unlink(entry);
        rmdir(journal);
    }

    rmdir(dbdir);
    unlink(kepticon);
    rmdir(kept);
    unlink(oldicon);
    rmdir(olddesktop);
    rmdir(base);
    return result;
}

/*!
 * @brief The mode of dir's first entry named prefix plus more, else -1
 */
static int cnid_entry_mode(const char *dir, const char *prefix)
{
    const size_t n = strlen(prefix);
    const struct dirent *de;
    struct stat st;
    int mode = -1;
    DIR *d = opendir(dir);

    while (d != NULL && mode == -1 && (de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, prefix, n) == 0 && de->d_name[n] != '\0'
                && fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) //NOSONAR c:S5488: d is an open stream
                == 0) {
            mode = (int)(st.st_mode & 07777);
        }
    }

    if (d != NULL) {
        closedir(d);
    }

    return mode;
}

/*!
 * @brief Remove a directory with its files and empty folders
 */
static void cnid_remove_flat(const char *dir)
{
    const struct dirent *de;
    DIR *d = opendir(dir);

    while (d != NULL && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0
                && unlinkat(dirfd(d), de->d_name, 0) != 0) { //NOSONAR c:S5488: d is an open stream
            (void)unlinkat(dirfd(d), de->d_name, AT_REMOVEDIR); //NOSONAR c:S5488: d is an open stream
        }
    }

    if (d != NULL) {
        closedir(d);
    }

    rmdir(dir);
}

/*!
 * @brief cnid_prepare() widens, renames and removes nothing sessions may hold
 *
 * A refused entry stays as it is; root's of one link take the sessions' group
 * and mode in place, and a folder its group may not use moves aside.
 *
 * @returns 0, 1 when a mode changed or a refusal went wrong, -1 when the
 *          setup failed, TEST_SKIP without root or a scratch directory
 */
int utest_cnid_prepare_widens_nothing(void)
{
    char base[MAXPATHLEN + 1];
    char dbdir[MAXPATHLEN + 1];
    char desktop[MAXPATHLEN + 16];
    char journal[MAXPATHLEN + 32];
    char wal[MAXPATHLEN + 32];
    char sqlite[MAXPATHLEN + 32];
    char foreign[MAXPATHLEN + 32];
    char berkeley[MAXPATHLEN + 32];
    char outside[MAXPATHLEN + 16];
    char held[MAXPATHLEN + 16];
    char linked[MAXPATHLEN + 16];
    char taken[MAXPATHLEN + 48];
    char prefix[64];
    char logpath[64];
    char localname[] = "widen";
    char scheme[] = "sqlite";
    struct stat st;
    struct vol vol;
    int result = -1;
    int len = snprintf(base, sizeof(base), "%s/netatalk-cnid-widen-XXXXXX",
                       tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    snprintf(dbdir, sizeof(dbdir), "%s/db", base);
    snprintf(desktop, sizeof(desktop), "%s/.AppleDesktop", dbdir);
    snprintf(journal, sizeof(journal), "%s/widen.sqlite-journal", dbdir);
    snprintf(wal, sizeof(wal), "%s/widen.sqlite-wal", dbdir);
    snprintf(sqlite, sizeof(sqlite), "%s/widen.sqlite", dbdir);
    snprintf(foreign, sizeof(foreign), "%s/systemd-private", dbdir);
    snprintf(berkeley, sizeof(berkeley), "%s/.AppleDB", dbdir);
    snprintf(outside, sizeof(outside), "%s/outside", base);
    snprintf(held, sizeof(held), "%s/held", base);
    snprintf(linked, sizeof(linked), "%s/linked", base);
    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_path = base;
    vol.v_dbpath = dbdir;
    vol.v_localname = localname;
    vol.v_cnidscheme = scheme;

    /* root's file of another mode at the journal's name, which sessions may
     * hold, is refused and left as it is */
    if (cnid_prepare(&vol) != 0 || unlink(journal) != 0
            || write_disk_file(journal, "hashes", 6) != 0
            || chmod(journal, 0600) != 0) {
        goto out;
    }

    result = 1;

    if (cnid_prepare(&vol) != -1 || stat(journal, &st) != 0
            || (st.st_mode & 07777) != 0600 || st.st_size != 6) {
        fprintf(stderr, "cnid_prepare: root's 0600 file at %s was not left "
                        "as it is\n", journal);
        goto out;
    }

    /* with a second name the refusal names no chmod, only a move aside */
    if (conf_mklog(logpath, sizeof(logpath)) != 0 || link(journal, linked) != 0) { //NOSONAR c:S5847: the test's own fixture
        result = -1;
        goto out;
    }

    setuplog("default:info", logpath, true);
    const int twice = cnid_prepare(&vol);
    setuplog("default:note", "/dev/stderr", true);
    const bool chmod_named = conf_log_contains(logpath, "chmod 0660") != 0
                             || conf_log_contains(logpath, "move it aside") != 1;
    unlink(logpath);
    unlink(linked);

    if (twice != -1 || chmod_named) {
        fprintf(stderr, "cnid_prepare: root's file at %s with a second name "
                        "drew a chmod remedy\n", journal);
        goto out;
    }

    /* an earlier release's, root's 0666 file, keeps its bytes and takes the
     * sessions' group and mode 0660 */
    if (chown(journal, 0, 0) != 0 || chmod(journal, 0666) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || stat(journal, &st) != 0) {
        result = -1;
        goto out;
    }

    const ino_t earlier = st.st_ino;

    if (cnid_prepare(&vol) != 0 || stat(journal, &st) != 0
            || st.st_ino != earlier || st.st_size != 6
            || st.st_gid != test_sessions_gid()
            || (st.st_mode & 07777) != 0660) {
        fprintf(stderr, "cnid_prepare: an earlier release's 0666 file at %s "
                        "was not kept, or kept other users' access\n", journal);
        goto out;
    }

    /* the master's file of another group, as a moved disk brings, the same */
    if (chown(journal, 0, 54321) != 0) { //NOSONAR c:S5847: the test's own fixture
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != 0 || stat(journal, &st) != 0
            || st.st_ino != earlier || st.st_size != 6
            || st.st_gid != test_sessions_gid()
            || (st.st_mode & 07777) != 0660) {
        fprintf(stderr, "cnid_prepare: root's 0660 file of another group at "
                        "%s was not kept, or not given to the sessions\n",
                journal);
        goto out;
    }

    /* a link to another file of root's at the WAL's name, the same */
    if (unlink(journal) != 0 || write_disk_file(outside, "keep", 4) != 0
            || chmod(outside, 0644) != 0 || unlink(wal) != 0 //NOSONAR c:S2612: the test needs this mode
            || link(outside, wal) != 0) { //NOSONAR c:S5847: the test's own fixture
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != -1 || stat(outside, &st) != 0
            || (st.st_mode & 07777) != 0644 || st.st_size != 4
            || stat(wal, &st) != 0 || st.st_nlink != 2) {
        fprintf(stderr, "cnid_prepare: the link at %s took a mode or a "
                        "rename\n", wal);
        goto out;
    }

    /* the master's WAL with a second name elsewhere is sound */
    if (unlink(wal) != 0 || unlink(outside) != 0 || cnid_prepare(&vol) != 0
            || link(wal, outside) != 0) { //NOSONAR c:S5847: the test's own fixture
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != 0 || stat(wal, &st) != 0 || st.st_nlink != 2) {
        fprintf(stderr, "cnid_prepare: the master's %s with a second name was "
                        "refused or renamed\n", wal);
        goto out;
    }

    /* root's desktop folder that others may not use, whose first aside name
     * another entry took */
    if (rmdir(desktop) != 0 || mkdir(desktop, 0700) != 0 //NOSONAR c:S5847: the test's own fixture
            || stat(desktop, &st) != 0) {
        result = -1;
        goto out;
    }

    snprintf(taken, sizeof(taken), "%s.%ju", desktop, (uintmax_t)st.st_ino);
    snprintf(prefix, sizeof(prefix), ".AppleDesktop.%ju.",
             (uintmax_t)st.st_ino);

    if (create_disk_file(taken) != 0) {
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != 0 || stat(desktop, &st) != 0
            || (st.st_mode & 07777) != 03770
            || cnid_entry_mode(dbdir, prefix) != 0700) {
        fprintf(stderr, "cnid_prepare: root's 0700 desktop folder in %s was "
                        "widened or not moved aside\n", dbdir);
        goto out;
    }

    /* root's folder that its group may use stays, given to the sessions,
     * whether every user's or another group's, as a moved disk brings */
    const ino_t open_folder = st.st_ino;

    for (int other = 0; other < 2; other++) {
        if (chown(desktop, 0, other ? 54321 : 0) != 0 //NOSONAR c:S5847: the test's own fixture
                || chmod(desktop, other ? 01770 : 0777) != 0) {
            result = -1;
            goto out;
        }

        if (cnid_prepare(&vol) != 0 || stat(desktop, &st) != 0
                || st.st_ino != open_folder
                || st.st_gid != test_sessions_gid()
                || (st.st_mode & 07777) != 03770) {
            fprintf(stderr, "cnid_prepare: root's %s desktop folder in %s did "
                            "not stay, or kept other users' access\n",
                    other ? "01770" : "0777", dbdir);
            goto out;
        }
    }

    /* refused, keeping its mode: a directory others may write, or a sticky
     * one without the volume's database, which the system may share */
    if (unlink(outside) != 0 || chmod(dbdir, 0775) != 0 //NOSONAR c:S2612: the test needs this mode
            || cnid_prepare(&vol) != -1 || stat(dbdir, &st) != 0
            || (st.st_mode & 07777) != 0775 || chown(dbdir, 0, 0) != 0 //NOSONAR c:S5847: the test's own fixture
            || chmod(dbdir, 01777) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || rename(sqlite, held) != 0 || cnid_prepare(&vol) != -1
            || stat(dbdir, &st) != 0 || (st.st_mode & 07777) != 01777
            || rename(held, sqlite) != 0) {
        fprintf(stderr, "cnid_prepare: %s, 0775 or 01777 without the volume's "
                        "database, was not refused as it is\n", dbdir);
        goto out;
    }

    /* a sticky one with the volume's database beside another entry, as
     * /var/tmp would hold, is refused and keeps its mode */
    if (write_disk_file(foreign, "x", 1) != 0 || cnid_prepare(&vol) != -1
            || stat(dbdir, &st) != 0 || (st.st_mode & 07777) != 01777
            || unlink(foreign) != 0) {
        fprintf(stderr, "cnid_prepare: %s, 01777 with the volume's database "
                        "and another entry, was not refused as it is\n", dbdir);
        goto out;
    }

    /* an earlier release's 01777 one with the database and a Berkeley DB folder
     * keeps its mode while the journal has a second link, then narrows */
    if (unlink(journal) != 0 || write_disk_file(outside, "kept", 4) != 0
            || chmod(outside, 0666) != 0 || link(outside, journal) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || mkdir(berkeley, 0755) != 0) { //NOSONAR c:S2612: the test needs this mode
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != -1 || stat(dbdir, &st) != 0
            || (st.st_mode & 07777) != 01777 || stat(journal, &st) != 0
            || st.st_nlink != 2 || unlink(journal) != 0
            || cnid_prepare(&vol) != 0 || stat(dbdir, &st) != 0
            || (st.st_mode & 07777) != 0750 || st.st_gid != test_sessions_gid()
            || stat(journal, &st) != 0
            || st.st_nlink != 1 || st.st_size != 0 || stat(outside, &st) != 0
            || st.st_nlink != 1 || st.st_size != 4) { //NOSONAR c:S1764: the stat() between the tests refills st
        fprintf(stderr, "cnid_prepare: the mode of %s went wrong, or the "
                        "refusal of the link did\n", dbdir);
        goto out;
    }

    /* root's file at the desktop folder's name stays, refused */
    cnid_remove_flat(desktop);

    if (create_disk_file(desktop) != 0) {
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != 0 || lstat(desktop, &st) != 0
            || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "cnid_prepare: root's file at %s did not stay\n",
                desktop);
        goto out;
    }

    result = 0;
out:
    cnid_remove_flat(desktop);
    cnid_remove_flat(dbdir);
    unlink(outside);
    unlink(held);
    rmdir(base);
    return result;
}

/*!
 * @brief On Linux cnid_prepare() refuses a 'vol dbpath' below a default ACL
 *
 * The directory and files it would make would take the ACL's named entries.
 *
 * @returns 0, 1 when it made the directory, -1 when the setup failed,
 *          TEST_SKIP without root, libacl or ACLs on the scratch file system
 */
int utest_cnid_prepare_refuses_default_acl(void)
{
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    char base[MAXPATHLEN + 1];
    char dbdir[MAXPATHLEN + 16];
    char localname[] = "defacl";
    char scheme[] = "sqlite";
    struct vol vol;
    acl_t acl;
    int result;
    int len = snprintf(base, sizeof(base), "%s/netatalk-cnid-defacl-XXXXXX",
                       tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    snprintf(dbdir, sizeof(dbdir), "%s/db", base);

    /* a default ACL with a named entry, nobody's */
    if ((acl = acl_from_text("u::rwx,g::r-x,o::r-x,u:nobody:rwx,m::rwx"))
            == NULL || chmod(base, 0755) != 0 //NOSONAR c:S2612: the test needs this mode
            || acl_set_file(base, ACL_TYPE_DEFAULT, acl) != 0) {
        if (acl != NULL) {
            acl_free(acl);
        }

        rmdir(base);
        return TEST_SKIP;
    }

    acl_free(acl);
    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_path = base;
    vol.v_dbpath = dbdir;
    vol.v_localname = localname;
    vol.v_cnidscheme = scheme;
    result = cnid_prepare(&vol) == -1 && access(dbdir, F_OK) != 0 ? 0 : 1;

    if (result != 0) {
        fprintf(stderr, "cnid_prepare: made %s below a default ACL\n", dbdir);
    }

    (void)acl_delete_def_file(base);
    rmdir(dbdir);
    rmdir(base);
    return result;
#else
    return TEST_SKIP;
#endif
}

/*!
 * @brief cnid_prepare() needs a 'vol dbpath' below a directory only root writes
 *
 * A user's directory, or root's that others may write, is refused.
 *
 * @returns 0, 1 when a refusal went wrong, -1 when the setup failed,
 *          TEST_SKIP without root or a scratch directory
 */
int utest_cnid_prepare_refuses_open_parent(void)
{
    char base[MAXPATHLEN + 1];
    char above[MAXPATHLEN + 16];
    char dbdir[MAXPATHLEN + 32];
    char localname[] = "parent";
    char scheme[] = "sqlite";
    struct stat st;
    struct vol vol;
    int result = -1;
    int len = snprintf(base, sizeof(base), "%s/netatalk-cnid-parent-XXXXXX",
                       tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    snprintf(above, sizeof(above), "%s/above", base);
    snprintf(dbdir, sizeof(dbdir), "%s/db", above);
    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_path = base;
    vol.v_dbpath = dbdir;
    vol.v_localname = localname;
    vol.v_cnidscheme = scheme;

    if (mkdir(above, 0755) != 0 || chown(above, 1, 1) != 0) { //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
        goto out;
    }

    result = 1;

    /* a user's directory above it, then root's that others may write */
    if (cnid_prepare(&vol) != -1 || lstat(dbdir, &st) == 0
            || chown(above, 0, 0) != 0 || chmod(above, 0775) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || cnid_prepare(&vol) != -1 || lstat(dbdir, &st) == 0) {
        fprintf(stderr, "cnid_prepare: a vol dbpath below %s, a user's or "
                        "open to others, was not refused\n", above);
        goto out;
    }

    /* below root's directory that only root writes, it is made */
    if (chmod(above, 0755) != 0 || cnid_prepare(&vol) != 0 //NOSONAR c:S2612: the test needs this mode
            || stat(dbdir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "cnid_prepare: %s below root's closed directory was "
                        "not made\n", dbdir);
        goto out;
    }

    result = 0;
out:
    cnid_remove_flat(dbdir);
    rmdir(above);
    rmdir(base);
    return result;
}

/*!
 * @brief Root refuses a 'vol dbpath' whose link leads into a user's directory
 *
 * The master and a tool both make nothing there, and take the path once every
 * directory it resolves to is root's.
 *
 * @returns 0, 1 when a preparation or an open went wrong, -1 when the setup
 *          failed, TEST_SKIP without root or a scratch directory
 */
int utest_cnid_prepare_resolves_links(void)
{
    char base[MAXPATHLEN + 1];
    char userdir[MAXPATHLEN + 16];
    char real[MAXPATHLEN + 32];
    char state[MAXPATHLEN + 16];
    char dbdir[MAXPATHLEN + 32];
    char madedir[MAXPATHLEN + 48];
    char desktop[MAXPATHLEN + 64];
    char localname[] = "linked";
    char scheme[] = "sqlite";
    char uuid[] = "0F0F0F0F-1111-2222-3333-999999999999";
    struct _cnid_db *cdb;
    struct stat st;
    struct vol vol;
    int result = -1;
    int len = snprintf(base, sizeof(base), "%s/netatalk-cnid-linked-XXXXXX",
                       tmpdir());

    if (geteuid() != 0 || len <= 0 || (size_t)len >= sizeof(base)
            || mkdtemp(base) == NULL) {
        return TEST_SKIP;
    }

    snprintf(userdir, sizeof(userdir), "%s/user", base);
    snprintf(real, sizeof(real), "%s/real", userdir);
    snprintf(state, sizeof(state), "%s/state", base);
    snprintf(dbdir, sizeof(dbdir), "%s/db", state);
    snprintf(madedir, sizeof(madedir), "%s/db", real);
    snprintf(desktop, sizeof(desktop), "%s/.AppleDesktop", madedir);
    memset(&vol, 0, sizeof(vol));
    vol.v_obj = cnid_test_obj();
    vol.v_path = base;
    vol.v_dbpath = dbdir;
    vol.v_localname = localname;
    vol.v_cnidscheme = scheme;
    vol.v_uuid = uuid;

    /* root's link where only root writes, to root's directory in a user's */
    if (mkdir(userdir, 0755) != 0 || chown(userdir, 1, 1) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || mkdir(real, 0755) != 0 || symlink(real, state) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    result = 1;

    if (cnid_prepare(&vol) != -1 || lstat(madedir, &st) == 0) {
        fprintf(stderr, "cnid_prepare: the master took %s, which leads "
                        "through %s, or made its directory\n", dbdir, userdir);
        goto out;
    }

    if ((cdb = cnid_open(&vol, scheme, 0)) != NULL
            || lstat(madedir, &st) == 0) {
        if (cdb != NULL) {
            cnid_close(cdb);
        }

        fprintf(stderr, "cnid_open: a tool opened %s, which leads through %s, "
                        "or made its directory\n", dbdir, userdir);
        goto out;
    }

    if (chown(userdir, 0, 0) != 0) { //NOSONAR c:S5847: the test's own fixture
        result = -1;
        goto out;
    }

    if (cnid_prepare(&vol) != 0) {
        fprintf(stderr, "cnid_prepare: the master refused %s, all root's\n",
                dbdir);
        goto out;
    }

    if ((cdb = cnid_open(&vol, scheme, 0)) == NULL) {
        fprintf(stderr, "cnid_open: a tool refused %s, all root's\n", dbdir);
        goto out;
    }

    cnid_close(cdb);
    result = 0;
out:
    cnid_remove_flat(desktop);
    cnid_remove_flat(madedir);
    unlink(state);
    rmdir(real);
    rmdir(userdir);
    rmdir(base);
    return result;
}

/*!
 * @brief The master gives the Spotlight state directories their exact modes
 *
 * It refuses either when root does not own it, and moves aside an index entry
 * that is no folder of the sessions' group.
 *
 * @returns 0, 1 when a mode, a refusal or a move went wrong, -1 when the setup
 *          failed, TEST_SKIP without root or xapian
 */
int utest_xapian_state_dirs_rooted(void)
{
#ifdef SPOTLIGHT_BACKEND_XAPIAN
    char base[MAXPATHLEN + 1];
    char root[MAXPATHLEN + 16];
    char xapian[MAXPATHLEN + 24];
    const char *const dirs[] = { root, xapian };
    const gid_t gid = test_sessions_gid();
    char err[256];
    struct stat st;
    int ret = 1;

    if (geteuid() != 0) {
        return TEST_SKIP;
    }

    /* a root of the test's own leaves an installed server's state alone */
    snprintf(base, sizeof(base), "%s/netatalk-sl-XXXXXX", tmpdir());

    if (mkdtemp(base) == NULL) {
        return -1;
    }

    snprintf(root, sizeof(root), "%s/spotlight", base);
    snprintf(xapian, sizeof(xapian), "%s/xapian", root);

    if (sl_xapian_state_dirs(root, true, gid, err, sizeof(err)) != 0
            || chmod(dirs[0], 0775) != 0) { //NOSONAR c:S2612: the test needs this mode
        ret = -1;
        goto out;
    }

    if (sl_xapian_state_dirs(root, true, gid, err, sizeof(err)) != 0
            || stat(dirs[0], &st) != 0 || (st.st_mode & 07777) != 0755) {
        fprintf(stderr, "xapian state: %s kept a mode beyond 0755\n", dirs[0]);
        goto out;
    }

    for (int i = 0; i < 2; i++) {
        if (stat(dirs[i], &st) != 0 || chown(dirs[i], 1, st.st_gid) != 0) {
            ret = -1;
            goto out;
        }

        const int rc = sl_xapian_state_dirs(root, true, gid, err, sizeof(err));

        if (chown(dirs[i], 0, st.st_gid) != 0) {
            ret = -1;
            goto out;
        }

        if (rc != -1) {
            fprintf(stderr, "xapian state: %s of a user's passed\n", dirs[i]);
            goto out;
        }
    }

    /* an earlier release's index folder of another group, and a link at an
     * index's name, move aside; the sessions' own folder stays */
    char foreign[MAXPATHLEN + 1];
    char stray[MAXPATHLEN + 1];
    char own[MAXPATHLEN + 1];
    snprintf(foreign, sizeof(foreign), "%s/rq-foreign", dirs[1]);
    snprintf(stray, sizeof(stray), "%s/rq-stray", dirs[1]);
    snprintf(own, sizeof(own), "%s/rq-own", dirs[1]);
    struct stat fst;
    struct stat pst;
    char aside[MAXPATHLEN + 32];

    if (mkdir(foreign, 0777) != 0 || chown(foreign, 1, 1) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || symlink("/tmp", stray) != 0 || mkdir(own, 02770) != 0 //NOSONAR c:S5443: a link to /tmp is the fixture the refusal needs
            || chown(own, 1, gid) != 0 || lstat(foreign, &fst) != 0 //NOSONAR c:S5847: the test's own fixture
            || lstat(stray, &pst) != 0) {
        ret = -1;
        goto out;
    }

    const int moved = sl_xapian_state_dirs(root, true, gid, err, sizeof(err));
    const bool foreign_gone = lstat(foreign, &st) != 0;
    const bool stray_gone = lstat(stray, &st) != 0;
    const bool own_kept = lstat(own, &st) == 0;
    (void)rmdir(own);
    (void)unlink(stray);
    (void)rmdir(foreign);
    snprintf(aside, sizeof(aside), "%s/.aside.%ju", dirs[1],
             (uintmax_t)pst.st_ino);
    (void)unlink(aside);
    snprintf(aside, sizeof(aside), "%s/.aside.%ju", dirs[1],
             (uintmax_t)fst.st_ino);
    (void)rmdir(aside);

    if (moved != 0 || !foreign_gone || !stray_gone || !own_kept) {
        fprintf(stderr, "xapian state: another group's folder %s, a link %s, "
                        "the sessions' folder %s\n",
                foreign_gone ? "moved" : "kept", stray_gone ? "moved" : "kept",
                own_kept ? "kept" : "moved");
        goto out;
    }

    ret = 0;
out:
    (void)rmdir(xapian);
    (void)rmdir(root);
    (void)rmdir(base);
    return ret;
#else
    return TEST_SKIP;
#endif
}

/*!
 * @brief Open a scratch volume's database as uid 1, as a session does
 *
 * @param[in] s        scratch volume
 * @param[in] logpath  the log the open writes to
 * @param[in] grouped  the open has the sessions' group, as a session's does
 * @param[in] needle   the line a refusal must log, or NULL for an open that
 *                     must succeed
 * @returns 1 when the open went as needle asks, else 0
 */
static int cnid_open_as_user(struct cnid_scratch *s, const char *logpath,
                             bool grouped, const char *needle)
{
    static char scheme[] = "sqlite";
    /* the user's own group, which the database's files do not have, first:
     * a BSD kernel keeps the effective group in a list's first entry */
    const gid_t own = 1;
    const gid_t groups[2] = { own, test_sessions_gid() };
    gid_t saved[256];
    const int nsaved = getgroups(256, saved);
    struct _cnid_db *cdb;
    conf_log_truncate(logpath);

    if (nsaved < 0 || setgroups(grouped ? 2 : 1, groups) != 0
            || setegid(own) != 0 || seteuid(1) != 0) {
        return 0;
    }

    cdb = cnid_open(&s->vol, scheme, 0);

    if (seteuid(0) != 0 || setegid(0) != 0
            || setgroups(nsaved, saved) != 0) {
        AFP_PANIC("cnid_open_as_user: can't return to root");
    }

    if (cdb != NULL) {
        cnid_close(cdb);
        return needle == NULL;
    }

    return needle != NULL && conf_log_contains(logpath, needle) == 1;
}

/*!
 * @brief A shared volume's opens use only the files cnid_prepare() made
 *
 * A root tool's close leaves root's companions; a session opens through them
 * and refuses a missing one, a user's, or a directory others may rename in.
 *
 * @returns 0, or the number of the first failed check, TEST_SKIP without
 *          root or a scratch directory
 */
int utest_cnid_shared_companions(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct stat st;
    char parent[MAXPATHLEN + 1];
    char logpath[64];
    char wal[MAXPATHLEN + 8];
    char shm[MAXPATHLEN + 8];
    char journal[MAXPATHLEN + 16];
    int result = 1;

    if (geteuid() != 0 || conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "companions", "companionvol",
                           "0F0F0F0F-1111-2222-3333-777777777777") != 0) {
        unlink(logpath);
        return TEST_SKIP;
    }

    /* uid 1 reaches the scratch volume through the process's 0700 directory */
    snprintf(parent, sizeof(parent), "%s", tmpdir());
    snprintf(wal, sizeof(wal), "%s-wal", s.dbfile);
    snprintf(shm, sizeof(shm), "%s-shm", s.dbfile);
    snprintf(journal, sizeof(journal), "%s-journal", s.dbfile);
    setuplog("default:info", logpath, true);

    if (chmod(parent, 0711) != 0 //NOSONAR c:S2612: the test needs this mode
            || (cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        goto out;
    }

    cnid_close(cdb);
    result = 2;

    if (lstat(wal, &st) != 0 || st.st_uid != 0
            || st.st_gid != test_sessions_gid()
            || (st.st_mode & 07777) != 0660 || lstat(shm, &st) != 0
            || st.st_uid != 0 || st.st_gid != test_sessions_gid()
            || (st.st_mode & 07777) != 0660
            || !cnid_prepared_file(journal)) { //NOSONAR c:S1764: the lstat() between the tests refills st
        const char *names[] = { wal, shm, journal };

        for (size_t i = 0; i < 3; i++) {
            if (lstat(names[i], &st) == 0) {
                fprintf(test_stream(), "# %s: uid %ju, gid %ju, mode %04o, "
                        "%jd bytes\n", names[i], (uintmax_t)st.st_uid,
                        (uintmax_t)st.st_gid,
                        (unsigned int)(st.st_mode & 07777),
                        (intmax_t)st.st_size);
            }
        }

        goto out;
    }

    result = 3;

    if (!cnid_open_as_user(&s, logpath, true, NULL)) {
        goto out;
    }

    result = 4;

    /* a user who is no session's has no way in, and the refusal names root
     * for a tool and the group for a session */
    if (!cnid_open_as_user(&s, logpath, false,
                           "a tool must run as root, and a session needs "
                           "group")) {
        goto out;
    }

    result = 5;

    if (chown(wal, 1, 1) != 0
            || !cnid_open_as_user(&s, logpath, true,
                                  "-wal: not a file of root and group")) {
        goto out;
    }

    result = 6;

    if (chown(wal, 0, test_sessions_gid()) != 0 || unlink(shm) != 0
            || !cnid_open_as_user(&s, logpath, true, "the afpd master makes "
                                  "it when it starts or reloads")) {
        goto out;
    }

    result = 7;

    /* the master's mode of an earlier scheme, open to every user */
    if (create_disk_file(shm) != 0 || chown(shm, 0, test_sessions_gid()) != 0
            || chmod(shm, 0666) != 0 //NOSONAR c:S2612: the test needs this mode
            || !cnid_open_as_user(&s, logpath, true,
                                  "-shm: not a file of root and group")) {
        goto out;
    }

    result = 8;

    /* root's file of another group */
    if (chmod(shm, 0660) != 0 || chown(shm, 0, 0) != 0
            || !cnid_open_as_user(&s, logpath, true,
                                  "-shm: not a file of root and group")) {
        goto out;
    }

    result = 9;

    if (chown(shm, 0, test_sessions_gid()) != 0 || chown(journal, 1, 1) != 0
            || !cnid_open_as_user(&s, logpath, true,
                                  "-journal: not a file of root and group")) {
        goto out;
    }

    result = 10;

    /* a directory whose entries other users may rename */
    if (chown(journal, 0, test_sessions_gid()) != 0 || chmod(s.base, 0775) != 0 //NOSONAR c:S2612: the test needs this mode
            || !cnid_open_as_user(&s, logpath, true, "a user other than root "
                                  "may rename what it holds")
            || chmod(s.base, 0755) != 0) { //NOSONAR c:S2612: the test needs this mode
        goto out;
    }

    result = 0;
out:
    setuplog("default:note", "/dev/stderr", true);
    chmod(parent, 0700);
    unlink(logpath);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A shared volume below a directory others may not search is reported
 *
 * Root's preparing open warns, a session's refusal names the right it lacks;
 * a directory the sessions search through their group draws no warning.
 *
 * @returns 0, or the number of the first failed check, TEST_SKIP without
 *          root or a scratch directory
 */
int utest_cnid_unsearchable_reported(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct stat st;
    char logpath[64];
    char closed[MAXPATHLEN];
    char named[MAXPATHLEN + 48];
    int result = 1;

    if (geteuid() != 0 || conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    /* the walk names the directory as its canonical path */
    if (realpath(tmpdir(), closed) == NULL || stat(closed, &st) != 0) {
        unlink(logpath);
        return TEST_SKIP;
    }

    snprintf(named, sizeof(named), "%s lets neither others nor group "
             NETATALK_GROUP " search it", closed);

    if (cnid_scratch_setup(&s, "unsearchable", "unsearchablevol",
                           "0F0F0F0F-1111-2222-3333-B0B0B0B0B0B0") != 0) {
        unlink(logpath);
        return TEST_SKIP;
    }

    setuplog("default:info", logpath, true);

    /* only root searches the process's scratch directory */
    if (chmod(tmpdir(), 0700) != 0
            || (cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        goto out;
    }

    cnid_close(cdb);
    result = 2;

    if (conf_log_contains(logpath, named) != 1) {
        goto out;
    }

    result = 3;

    if (!cnid_open_as_user(&s, logpath, true, "and a path the session may "
                                              "search to it")) {
        goto out;
    }

    result = 4;
    conf_log_truncate(logpath);

    /* the sessions search it through their group */
    if (chown(closed, 0, test_sessions_gid()) != 0 || chmod(closed, 0750) != 0
            || (cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        goto out;
    }

    cnid_close(cdb);
    result = 5;

    if (conf_log_contains(logpath, named) != 0
            || !cnid_open_as_user(&s, logpath, true, NULL)) {
        goto out;
    }

    result = 0;
out:
    setuplog("default:note", "/dev/stderr", true);
    (void)chown(closed, st.st_uid, st.st_gid);
    chmod(closed, st.st_mode & 07777);
    unlink(logpath);
    cnid_scratch_cleanup(&s);
    return result;
}

#ifndef SQLITE_OPEN_SUPER_JOURNAL
#define SQLITE_OPEN_SUPER_JOURNAL SQLITE_OPEN_MASTER_JOURNAL
#endif

/*!
 * @brief The CNID VFS deletes only a journal or WAL, and opens no super-journal
 *
 * Where only root writes, root's 0660 one is emptied in place, whatever its
 * links; any other goes by its name.
 *
 * @returns 0, or the number of the first failed check, TEST_SKIP without a
 *          scratch directory
 */
int utest_cnid_vfs_refuses_super_journal(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    sqlite3_vfs *vfs;
    sqlite3_file *file = NULL;
    struct stat st;
    char keep[MAXPATHLEN + 16];
    char journal[MAXPATHLEN + 32] = "";
    char wal[MAXPATHLEN + 32] = "";
    char linked[MAXPATHLEN + 32] = "";
    char owned[MAXPATHLEN + 32] = "";
    char elsewhere[MAXPATHLEN + 16] = "";
    char userdir[MAXPATHLEN + 16] = "";
    char userwal[MAXPATHLEN + 48] = "";
    char stickydir[MAXPATHLEN + 16] = "";
    char stickywal[MAXPATHLEN + 48] = "";
    int flags = 0;
    int result = 1;

    if (cnid_scratch_setup(&s, "vfs", "vfsvol",
                           "0F0F0F0F-1111-2222-3333-888888888888") != 0) {
        return TEST_SKIP;
    }

    snprintf(keep, sizeof(keep), "%s/keep", s.base);

    /* an open registers the VFS */
    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || create_disk_file(keep) != 0
            || (vfs = sqlite3_vfs_find("netatalk-cnid")) == NULL
            || (file = calloc(1, (size_t)vfs->szOsFile)) == NULL) {
        goto out;
    }

    result = 2;

    if (vfs->xDelete(vfs, keep, 0) != SQLITE_IOERR_DELETE
            || access(keep, F_OK) != 0
            || vfs->xOpen(vfs, keep, file, SQLITE_OPEN_SUPER_JOURNAL
                          | SQLITE_OPEN_READONLY, &flags) != SQLITE_CANTOPEN) {
        goto out;
    }

    /* the master's journal or WAL, root's 0660 file, keeps its name empty at
     * a delete, the WAL even with a second name elsewhere */
    snprintf(journal, sizeof(journal), "%s/other.sqlite-journal", s.base);
    snprintf(wal, sizeof(wal), "%s/other.sqlite-wal", s.base);
    snprintf(elsewhere, sizeof(elsewhere), "%s/elsewhere", s.base);
    result = 3;

    if (create_disk_file(journal) != 0 || chmod(journal, 0660) != 0
            || truncate(journal, 4096) != 0
            || vfs->xDelete(vfs, journal, 0) != SQLITE_OK
            || stat(journal, &st) != 0 || st.st_size != 0) {
        goto out;
    }

    result = 4;

    if (create_disk_file(wal) != 0 || chmod(wal, 0660) != 0
            || truncate(wal, 4096) != 0 || link(wal, elsewhere) != 0
            || vfs->xDelete(vfs, wal, 0) != SQLITE_OK || stat(wal, &st) != 0
            || st.st_size != 0) {
        goto out;
    }

    /* a link to another file at a WAL's name goes, its other name keeping
     * its bytes, and so does a user's journal */
    snprintf(linked, sizeof(linked), "%s/linked.sqlite-wal", s.base);
    snprintf(owned, sizeof(owned), "%s/owned.sqlite-journal", s.base);
    result = 5;

    if (truncate(keep, 4096) != 0 || link(keep, linked) != 0 //NOSONAR c:S5847: the test's own fixture
            || vfs->xDelete(vfs, linked, 0) != SQLITE_OK
            || access(linked, F_OK) == 0 || stat(keep, &st) != 0
            || st.st_size != 4096) {
        goto out;
    }

    result = 6;

    if (create_disk_file(owned) != 0 || truncate(owned, 4096) != 0
            || chown(owned, 1, 1) != 0
            || vfs->xDelete(vfs, owned, 0) != SQLITE_OK
            || access(owned, F_OK) == 0) {
        goto out;
    }

    /* in a user's directory, as a private volume's, even root's 0660 WAL
     * goes by its name, as a tool run as root leaves it there */
    snprintf(userdir, sizeof(userdir), "%s/private", s.base);
    snprintf(userwal, sizeof(userwal), "%s/private.sqlite-wal", userdir);
    result = 7;

    if (mkdir(userdir, 0700) != 0 || create_disk_file(userwal) != 0
            || chmod(userwal, 0660) != 0 || chown(userdir, 1, 1) != 0 //NOSONAR c:S5847: the test's own fixture
            || vfs->xDelete(vfs, userwal, 0) != SQLITE_OK
            || access(userwal, F_OK) == 0) {
        goto out;
    }

    /* in a root directory others may write, root's 0660 WAL with a second
     * name goes by its name, the other keeping its bytes */
    snprintf(stickydir, sizeof(stickydir), "%s/sticky", s.base);
    snprintf(stickywal, sizeof(stickywal), "%s/sticky.sqlite-wal", stickydir);
    result = 8;

    if (mkdir(stickydir, 0755) != 0 || chmod(stickydir, 01777) != 0 //NOSONAR c:S2612 c:S5847: the test's own fixture, in the mode it needs
            || truncate(elsewhere, 4096) != 0 || link(elsewhere, stickywal) != 0 //NOSONAR c:S5847: the test's own fixture
            || vfs->xDelete(vfs, stickywal, 0) != SQLITE_OK
            || access(stickywal, F_OK) == 0 || stat(elsewhere, &st) != 0
            || st.st_size != 4096) {
        goto out;
    }

    result = 0;
out:
    free(file);

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    unlink(keep);
    unlink(journal);
    unlink(wal);
    unlink(elsewhere);
    unlink(linked);
    unlink(owned);
    unlink(userwal);
    rmdir(userdir);
    unlink(stickywal);
    rmdir(stickydir);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief cnid_open() serves an unknown scheme through the sqlite backend
 */
int utest_cnid_open_unknown_scheme_uses_sqlite(void)
{
    static char scheme[] = "dbd";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    int result = 1;

    if (cnid_scratch_setup(&s, "scheme", "fallback",
                           "0F0F0F0F-1111-2222-3333-444444444444") != 0) {
        return TEST_SKIP;
    }

    cdb = cnid_open(&s.vol, scheme, 0);

    if (cdb != NULL) {
        cnid_close(cdb);
        result = cnid_scratch_db_exists(&s) ? 0 : 2;
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A reset is seen by a connection opened before it and by no other
 *
 * @returns 0, or the number of the first failed check, TEST_SKIP without a
 *          scratch directory
 */
int utest_cnid_was_reset(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *before;
    struct _cnid_db *after = NULL;
    int result = 1;

    if (cnid_scratch_setup(&s, "reset", "resetvol",
                           "0F0F0F0F-1111-2222-3333-565656565656") != 0) {
        return TEST_SKIP;
    }

    if ((before = cnid_open(&s.vol, scheme, 0)) != NULL
            && cnid_was_reset(before) == 0) {
        result = 2;

        if (cnid_scratch_sql(&s, "UPDATE volumes SET Depleted = 1 "
                                 "WHERE VolUUID = '%1$s'") == 0
                && cnid_was_reset(before) == 1) {
            result = 3;
            after = cnid_open(&s.vol, scheme, 0);

            if (after != NULL && cnid_was_reset(after) == 0) {
                result = 0;
            }
        }
    }

    if (after != NULL) {
        cnid_close(after);
    }

    if (before != NULL) {
        cnid_close(before);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief cnid_open() refuses a backend this build was compiled without
 */
int utest_cnid_open_missing_backend_refused(void)
{
#ifdef CNID_BACKEND_MYSQL
    return TEST_SKIP;
#else
    static char scheme[] = "mysql";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    int result = 0;

    if (cnid_scratch_setup(&s, "missing", "missing",
                           "0F0F0F0F-1111-2222-3333-666666666666") != 0) {
        return TEST_SKIP;
    }

    cdb = cnid_open(&s.vol, scheme, 0);

    if (cdb != NULL) {
        cnid_close(cdb);
        result = 1;
    }

    if (cnid_scratch_db_exists(&s)) {
        result = 2;
    }

    cnid_scratch_cleanup(&s);
    return result;
#endif
}

/*!
 * @brief cnid_scheme_registered() knows the registered backends by name
 */
int utest_cnid_scheme_registered(void)
{
    if (!cnid_scheme_registered("sqlite")
            || !cnid_scheme_registered("SQLite")) {
        return 1;
    }

    if (cnid_scheme_registered("dbd") || cnid_scheme_registered("")) {
        return 2;
    }

#ifdef CNID_BACKEND_MYSQL
    return cnid_scheme_registered("mysql") ? 0 : 3;
#else
    return cnid_scheme_registered("mysql") ? 3 : 0;
#endif
}

/*!
 * @brief Open and close the scratch volume's database, then report whether
 *        that open logged @p needle
 *
 * @param[in] s        scratch volume
 * @param[in] scheme   CNID scheme to open it with
 * @param[in] logpath  the log the open writes
 * @param[in] needle   text to find in the log
 * @returns 1 when the log holds @p needle, 0 when it does not, -1 when the
 *          open fails or the log is unreadable
 */
static int cnid_open_logged(struct cnid_scratch *s, char *scheme,
                            const char *logpath, const char *needle)
{
    struct _cnid_db *cdb;
    conf_log_truncate(logpath);

    if ((cdb = cnid_open(&s->vol, scheme, 0)) == NULL) {
        return -1;
    }

    cnid_close(cdb);
    return conf_log_contains(logpath, needle);
}

/*!
 * @brief cnid_open() logs the creation of a new database once
 */
int utest_cnid_sqlite_creation_logged(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    char logpath[64];
    char needle[MAXPATHLEN + 64];
    int first;
    int second = -2;

    if (cnid_scratch_setup(&s, "create", "createvol",
                           "0F0F0F0F-1111-2222-3333-999999999999") != 0) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    /* shared or private depends on who runs the test */
    snprintf(needle, sizeof(needle),
             " SQLite CNID database for volume '%s' in %s", s.base, s.dbfile);
    setuplog("default:info", logpath, true);

    if ((first = cnid_open_logged(&s, scheme, logpath, needle)) == 1) {
        second = cnid_open_logged(&s, scheme, logpath, needle);
    }

    setuplog("default:note", "/dev/stderr", true);
    unlink(logpath);
    cnid_scratch_cleanup(&s);

    if (first != 1 || second != 0) {
        fprintf(test_stream(),
                "# utest_cnid_sqlite_creation_logged: first open %d, "
                "second open %d\n", first, second);
        return 1;
    }

    return 0;
}

/*!
 * @brief A sqlite database that does not open is named in the error
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_sqlite_open_failure_named(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    char page[4096];
    char logpath[64];
    char needle[MAXPATHLEN + 64];
    int found;
    int result = 0;

    if (cnid_scratch_setup(&s, "garbage", "garbagevol",
                           "0F0F0F0F-1111-2222-3333-EEEEEEEEEEEE") != 0) {
        return TEST_SKIP;
    }

    memset(page, 'x', sizeof(page));

    /* as the master makes it, so the open gets as far as SQLite */
    if (write_disk_file(s.dbfile, page, sizeof(page)) != 0
            || chown(s.dbfile, 0, test_sessions_gid()) != 0
            || chmod(s.dbfile, 0660) != 0
            || conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    snprintf(needle, sizeof(needle), "can't open CNID database '%s'",
             s.dbfile);
    setuplog("default:info", logpath, true);
    cdb = cnid_open(&s.vol, scheme, 0);
    found = conf_log_contains(logpath, needle);
    setuplog("default:note", "/dev/stderr", true);
    unlink(logpath);

    if (cdb != NULL) {
        cnid_close(cdb);
        result = 1;
    } else if (found != 1) {
        result = 2;
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief An open sqlite database keeps its locks on its shared memory file
 *
 * The second open finds the database in WAL mode, so SQLite opens that file
 * during the open. Only another process sees a lock, so a child probes it.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_sqlite_keeps_shm_lock(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    char shm[MAXPATHLEN + 8];
    char held = 0;
    int verdict[2];
    pid_t pid;
    int result = 0;

    if (cnid_scratch_setup(&s, "shm", "shmvol",
                           "0F0F0F0F-1111-2222-3333-ABCDABCDABCD") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) != NULL) {
        cnid_close(cdb);
        cdb = cnid_open(&s.vol, scheme, 0);
    }

    if (cdb == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    snprintf(shm, sizeof(shm), "%s-shm", s.dbfile);

    if (pipe(verdict) != 0) {
        cnid_close(cdb);
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    if ((pid = fork()) == 0) {
        struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
        int fd = open(shm, O_RDWR);
        char found = '0';

        /* without WAL mode there is no shared memory file */
        if (fd < 0 && errno == ENOENT) {
            found = 'n';
        } else if (fd >= 0 && fcntl(fd, F_GETLK, &lock) == 0
                   && lock.l_type != F_UNLCK) {
            found = '1';
        }

        _exit(write(verdict[1], &found, 1) == 1 ? 0 : 1);
    }

    close(verdict[1]);

    if (pid < 0 || read(verdict[0], &held, 1) != 1) {
        result = 2;
    } else if (held == 'n') {
        result = TEST_SKIP;
    } else if (held != '1') {
        result = 3;
    }

    close(verdict[0]);

    if (pid > 0) {
        waitpid(pid, NULL, 0);
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/* Names that tell the search syntax's wildcards from literal characters */
static const char *const cnid_syntax_names[] = {
    "50% off.pdf", "50 off.pdf", "my_file.doc", "myXfile.doc",
    "report draft final.txt", "IMG_1234.JPG", "\xc3\x89lan.txt",
    "My Caf\xc3\xa9.txt", "foo\\bar.txt", "food.txt",
};

/*!
 * @brief Count the CNIDs a search for a term answers
 *
 * @param[in] cdb   CNID database
 * @param[in] term  search term
 * @returns the count, or -1 for a failed search
 */
static int cnid_find_count(struct _cnid_db *cdb, const char *term)
{
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = false;
    return cnid_find(cdb, term, strlen(term), results, sizeof(results),
                     &more);
}

/*!
 * @brief Register names in the root of a scratch database, each with an
 *        inode of its own
 *
 * @param[in] cdb    CNID database
 * @param[in] names  the names
 * @param[in] n      number of names
 * @param[in] ino    inode of the first name
 * @returns 0, or -1 when an add fails
 */
static int cnid_add_names(struct _cnid_db *cdb, const char *const *names,
                          size_t n, ino_t ino)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;

    for (size_t i = 0; i < n; i++) {
        st.st_ino = ino + i;

        if (cnid_add(cdb, &st, DIRDID_ROOT, names[i], strlen(names[i]),
                     CNID_INVALID) == CNID_INVALID) {
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief Check what searches for the syntax names answer
 *
 * @param[in] cdb  CNID database holding cnid_syntax_names
 * @returns 0, or the number of the first failed check
 */
static int cnid_syntax_checks(struct _cnid_db *cdb)
{
    static const struct {
        const char *term;
        int want;
    } checks[] = {
        {"50%", 1},
        {"my_file", 1},
        {"report*final", 1},
        {"IMG_??34", 1},
        {"\xc3\xa9lan", 1},
        {"off.pdf", 2},
        {"foo\\", 1},
    };

    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        if (cnid_find_count(cdb, checks[i].term) != checks[i].want) {
            return (int)i + 1;
        }
    }

    return 0;
}

/*!
 * @brief A name search reads '*' and '?' as wildcards, '%', '_' and a final
 *        backslash as themselves, and letters without regard to case
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_syntax(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    int result = 10;

    if (cnid_scratch_setup(&s, "syntax", "syntaxvol",
                           "0F0F0F0F-1111-2222-3333-BBBBBBBBBBBB") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) != NULL) {
        result = cnid_add_names(cdb, cnid_syntax_names,
                                sizeof(cnid_syntax_names)
                                / sizeof(cnid_syntax_names[0]), 100) != 0
                 ? 11 : cnid_syntax_checks(cdb);
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief Search a folder into a buffer of CNID_FIND_MIN_RESULTS entries
 *
 * @param[in]  cdb      CNID database
 * @param[in]  text     the query
 * @param[in]  folder   CNID of the folder
 * @param[out] results  receives the CNIDs
 * @param[out] more     receives whether more matches exist
 * @returns the CNIDs, or -1 for a failed search
 */
static int cnid_scoped_find(struct _cnid_db *cdb, const char *text,
                            cnid_t folder, cnid_t *results, bool *more)
{
    struct sl_name_query *query = sl_name_query_parse(text, 0, 8);
    int count = -1;

    if (query != NULL) {
        count = cnid_find_scoped(cdb, query, folder, results,
                                 CNID_FIND_MIN_RESULTS * sizeof(cnid_t), more);
        sl_name_query_free(query);
    }

    return count;
}

/*!
 * @brief Count the CNIDs a query answers into a buffer of
 *        CNID_FIND_MIN_RESULTS entries
 *
 * @param[in]  cdb    CNID database
 * @param[in]  query  the query string
 * @param[out] more   receives whether more matches exist
 * @returns the count, or -1 for a failed search
 */
static int cnid_query_count(struct _cnid_db *cdb, const char *query,
                            bool *more)
{
    cnid_t results[CNID_FIND_MIN_RESULTS];
    return cnid_scoped_find(cdb, query, CNID_INVALID, results, more);
}

/*!
 * @brief An exact-name search answers the whole name alone, without regard to
 *        case, past more names that contain it than its buffer holds
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_exact_name(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    char name[32];
    const char *names[1] = { name };
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = true;
    int result = 0;

    if (cnid_scratch_setup(&s, "exact", "exactvol",
                           "0F0F0F0F-1111-2222-3333-ACACACACACAC") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    for (int i = 0; i <= CNID_FIND_MIN_RESULTS && result == 0; i++) {
        snprintf(name, sizeof(name), "ce target %03d", i);
        result = cnid_add_names(cdb, names, 1, 4000 + (ino_t)i) == 0 ? 0 : 10;
    }

    snprintf(name, sizeof(name), "ce target");

    if (result == 0 && cnid_add_names(cdb, names, 1, 5000) != 0) {
        result = 11;
    } else if (result == 0
               && (cnid_find_exact(cdb, "Ce Target", 9, results,
                                   sizeof(results), &more) != 1 || more)) {
        result = 2;
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A search fills its buffer with matches of the whole query, an &&
 *        and a != included, however many names one comparison of it takes
 *
 * The names that match come after twice a buffer of names that match one
 * side of the && alone.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_query_limit(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    char name[32];
    const char *names[1] = { name };
    bool more = true;
    int result = 0;

    if (cnid_scratch_setup(&s, "limit", "limitvol",
                           "0F0F0F0F-1111-2222-3333-DDDDDDDDDDDD") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    for (int i = 0; i < 2 * CNID_FIND_MIN_RESULTS && result == 0; i++) {
        snprintf(name, sizeof(name), "photo %03d.jpg", i);
        result = cnid_add_names(cdb, names, 1, 2000 + i) == 0 ? 0 : 10;
    }

    for (int i = 0; i < 3 && result == 0; i++) {
        snprintf(name, sizeof(name), "trip 2024 %d.jpg", i);
        result = cnid_add_names(cdb, names, 1, 3000 + i) == 0 ? 0 : 11;
    }

    if (result == 0
            && (cnid_query_count(cdb, "kMDItemFSName==\"*.jpg\"c"
                                 "&&kMDItemFSName==\"*2024*\"c", &more) != 3
                || more)) {
        result = 1;
    } else if (result == 0
               && (cnid_query_count(cdb, "kMDItemFSName!=\"photo*\"c", &more)
                   != 3 || more)) {
        result = 2;
    } else if (result == 0
               && (cnid_query_count(cdb, "kMDItemFSName==\"*.jpg\"c", &more)
                   != CNID_FIND_MIN_RESULTS || !more)) {
        result = 3;
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief Tell whether this SQLite library builds an FTS5 trigram table
 *
 * @returns true when it does
 */
static bool cnid_fts5_trigram(void)
{
    static const char sql[] = "CREATE VIRTUAL TABLE t USING "
                              "fts5(n, tokenize='trigram')";
    sqlite3 *probe = NULL;
    bool ok = sqlite3_open(":memory:", &probe) == SQLITE_OK
              && sqlite3_exec(probe, sql, NULL, NULL, NULL) == SQLITE_OK;
    sqlite3_close(probe);
    return ok;
}

/*!
 * @brief Count the CNIDs a value with its modifiers answers on the whole
 *        volume
 *
 * @param[in] cdb    CNID database
 * @param[in] value  the value
 * @param[in] flags  SL_NAMES_* flags
 * @returns the count, or -1 for a failed search
 */
static int cnid_value_count(struct _cnid_db *cdb, const char *value,
                            unsigned int flags)
{
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = false;
    struct sl_name_query *query = sl_name_query_value(value, strlen(value),
                                                      flags);
    int count = query == NULL ? -1
                : cnid_find_scoped(cdb, query, CNID_INVALID, results,
                                   sizeof(results), &more);
    sl_name_query_free(query);
    return count;
}

/*!
 * @brief Check the anchors, d and w on the syntax names
 *
 * @param[in] cdb  CNID database holding cnid_syntax_names
 * @returns 0, or the number of the first failed check
 */
static int cnid_value_checks(struct _cnid_db *cdb)
{
    if (cnid_value_count(cdb, "cafe*", SL_NAMES_CASE | SL_NAMES_DIACRITIC
                         | SL_NAMES_WORD) != 1) {
        return 1;
    }

    if (cnid_value_count(cdb, "*.JPG", 0) != 1) {
        return 2;
    }

    if (cnid_value_count(cdb, "IMG_1234.JPG", 0) != 1) {
        return 3;
    }

    return cnid_value_count(cdb, "IMG_1234", 0) == 0 ? 0 : 4;
}

/*!
 * @brief Runs of the table scan statement during one search
 *
 * @param[in] cdb   sqlite CNID database
 * @param[in] term  search term
 * @param[in] want  results the search must answer
 * @returns the runs, or -1 when the search answers another count
 */
static int cnid_scan_runs(struct _cnid_db *cdb, const char *term, int want)
{
    const CNID_sqlite_private *db = cdb->cnid_db_private;
    sqlite3_stmt_status(db->cnid_find_stmt, SQLITE_STMTSTATUS_RUN, 1);

    if (cnid_find_count(cdb, term) != want) {
        return -1;
    }

    return sqlite3_stmt_status(db->cnid_find_stmt, SQLITE_STMTSTATUS_RUN, 0);
}

/*!
 * @brief Tell whether a statement reads the volume's table by Id alone, as
 *        its query plan says
 *
 * @param[in] cdb   sqlite CNID database
 * @param[in] stmt  a prepared statement of the backend
 * @returns true when each step on the table or its alias t reads one Id, and
 *          from SQLite 3.40.1 no step sorts
 */
static bool cnid_reads_by_id(struct _cnid_db *cdb, sqlite3_stmt *stmt)
{
    const CNID_sqlite_private *db = cdb->cnid_db_private;
    const char *uuid = db->cnid_sqlite_voluuid_str;
    char *sql = sqlite3_mprintf("EXPLAIN QUERY PLAN %s", sqlite3_sql(stmt));
    sqlite3_stmt *plan = NULL;
    bool by_id = sql != NULL
                 && sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, &plan,
                                       NULL) == SQLITE_OK;

    while (by_id && sqlite3_step(plan) == SQLITE_ROW) {
        const char *step = (const char *)sqlite3_column_text(plan, 3);
        const char *name;
        size_t len;
        bool scan;

        /* SQLite 3.37 sorts a compound's virtual-table arms, 3.40.1 does not */
        if (step != NULL && strncmp(step, "USE TEMP B-TREE", 15) == 0
                && sqlite3_libversion_number() >= 3040001) {
            by_id = false;
            continue;
        }

        if (step == NULL || (!(scan = strncmp(step, "SCAN ", 5) == 0)
                             && strncmp(step, "SEARCH ", 7) != 0)) {
            continue;
        }

        /* SQLite before 3.36 writes SCAN TABLE and SEARCH TABLE */
        name = step + (scan ? 5 : 7);
        name += strncmp(name, "TABLE ", 6) == 0 ? 6 : 0;
        len = strcspn(name, " ");

        if ((len == 1 && name[0] == 't')
                || (len == strlen(uuid) && strncmp(name, uuid, len) == 0)) {
            by_id = !scan && strcmp(name + len, " USING INTEGER PRIMARY KEY "
                                                "(rowid=?)") == 0;
        }
    }

    sqlite3_finalize(plan);
    sqlite3_free(sql);
    return by_id;
}

/*!
 * @brief Tell whether every index statement the searches prepared reads the
 *        volume's table by Id alone, while the scan statement does not
 *
 * @param[in] cdb  sqlite CNID database
 * @returns true when they do, and two at least were prepared
 */
static bool cnid_index_reads_by_id(struct _cnid_db *cdb)
{
    const CNID_sqlite_private *db = cdb->cnid_db_private;
    int prepared = 0;

    for (int i = 0; i < CNID_FIND_MAX_SEEDS; i++) {
        if (db->cnid_find_index_stmt[i] != NULL
                && !cnid_reads_by_id(cdb, db->cnid_find_index_stmt[i])) {
            return false;
        }

        prepared += db->cnid_find_index_stmt[i] != NULL;
    }

    return prepared > 1 && db->cnid_find_stmt != NULL
           && !cnid_reads_by_id(cdb, db->cnid_find_stmt);
}

/*!
 * @brief Open a second connection to a scratch database that may write the
 *        name index's own tables and the schema, as the tests that break an
 *        index do
 *
 * A library that opens its connections in defensive mode refuses both.
 *
 * @param[in]  dbfile  the database
 * @param[out] peer    receives the connection, to sqlite3_close() either way
 * @returns SQLITE_OK, or the result of the open
 */
static int cnid_scratch_peer(const char *dbfile, sqlite3 **peer)
{
    int rc = sqlite3_open(dbfile, peer);
#ifdef SQLITE_DBCONFIG_DEFENSIVE

    if (rc == SQLITE_OK) {
        sqlite3_db_config(*peer, SQLITE_DBCONFIG_DEFENSIVE, 0, (int *)NULL);
    }

#endif
    return rc;
}

/*!
 * @brief Run one SQL text through a second connection to the scratch database
 *
 * @param[in] s    scratch volume
 * @param[in] fmt  SQL with %1$s for the table name
 * @returns the first column of the first row, -1 on an error, 0 without a row
 */
static int cnid_scratch_sql(const struct cnid_scratch *s, const char *fmt)
{
    sqlite3 *peer = NULL;
    sqlite3_stmt *stmt = NULL;
    char *uuid = uuid_strip_dashes(s->vol.v_uuid);
    char *sql = NULL;
    int ret = -1;

    if (uuid != NULL && asprintf(&sql, fmt, uuid) >= 0) { //NOSONAR: fmt is one of this file's SQL templates
        if (cnid_scratch_peer(s->dbfile, &peer) == SQLITE_OK
                && sqlite3_prepare_v2(peer, sql, -1, &stmt, NULL)
                == SQLITE_OK) {
            int rc = sqlite3_step(stmt);
            ret = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0)
                  : rc == SQLITE_DONE ? 0 : -1;
        }

        sqlite3_finalize(stmt);
        sqlite3_close(peer);
        free(sql);
    }

    free(uuid);
    return ret;
}

/* The volume's name index objects, and the changes its log holds */
#define CNID_INDEX_OBJECTS_SQL \
    "SELECT count(*) FROM sqlite_master WHERE name COLLATE NOCASE IN " \
    "('%1$s_names1', '%1$s_changes', '%1$s_added', '%1$s_renamed', " \
    "'%1$s_deleted')"
#define CNID_INDEX_LOGGED_SQL "SELECT count(*) FROM \"%1$s_changes\""
#define CNID_INDEX_TRIGGERS_SQL \
    "SELECT count(*) FROM sqlite_master WHERE type = 'trigger' " \
    "AND name LIKE '%1$s\\_%%' ESCAPE '\\'"
/* The volume table's indexes, one per unique key */
#define CNID_TABLE_INDEXES_SQL \
    "SELECT count(*) FROM sqlite_master WHERE type = 'index' " \
    "AND tbl_name = '%1$s'"
/* The volume's table without its (DevNo, InodeNo) key */
#define CNID_KEYLESS_TABLE_SQL \
    "CREATE TABLE \"%1$s\" (Id INTEGER PRIMARY KEY AUTOINCREMENT, " \
    "Name VARCHAR(255) NOT NULL, Did INTEGER NOT NULL, " \
    "DevNo INTEGER NOT NULL, InodeNo INTEGER NOT NULL, UNIQUE (Did, Name))"
/* What an open logs for a database other than this netatalk creates */
#define CNID_SCHEMA_DIFFERS " needs a CNID rebuild: "

/*!
 * @brief Register numbered names in the root of a scratch database, each with
 *        an inode of its own
 *
 * @param[in] cdb    CNID database
 * @param[in] fmt    printf format of a name, taking its number
 * @param[in] first  number of the first name
 * @param[in] n      number of names
 * @param[in] ino    inode of the first name
 * @returns 0, or -1 when an add fails
 */
static int cnid_add_numbered(struct _cnid_db *cdb, const char *fmt,
                             int first, int n, ino_t ino)
{
    char name[48];
    const char *names[1] = { name };

    for (int i = 0; i < n; i++) {
        snprintf(name, sizeof(name), fmt, first + i); //NOSONAR: fmt is a name pattern of this file's tests

        if (cnid_add_names(cdb, names, 1, ino + (ino_t)i) != 0) {
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief A name search leaves out the rows whose Ids no CNID holds, fills
 *        its buffer and reports more
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_invalid_ids(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = false;
    int result = 0;

    if (cnid_scratch_setup(&s, "invalid", "invalidvol",
                           "0F0F0F0F-1111-2222-3333-DEDEDEDEDEDE") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    if (cnid_add_numbered(cdb, "invalid %03d.txt", 0,
                          CNID_FIND_MIN_RESULTS + 1, 10000) != 0
            || cnid_scratch_sql(&s, "INSERT INTO \"%1$s\" (Id, Name, Did, "
                                "DevNo, InodeNo) VALUES (-1, 'invalid a.txt', "
                                "2, 4242, 9998), (0, 'invalid b.txt', 2, "
                                "4242, 9999)") != 0) {
        result = 10;
    } else if (cnid_find(cdb, "invalid", 7, results, sizeof(results), &more)
               != CNID_FIND_MIN_RESULTS || !more) {
        result = 1;
    }

    for (int i = 0; result == 0 && i < CNID_FIND_MIN_RESULTS; i++) {
        if (ntohl(results[i]) < CNID_START || ntohl(results[i]) == UINT32_MAX) {
            result = 2;
        }
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A volume of Latin-1 names: a search folds the case and the
 *        diacritics of their letters and matches no other letter, through
 *        the name index and without it
 *
 * The names move into the index's full-text table at the 1024th write, its
 * copy of each folded from Latin-1; the rename after them answers from the
 * log. An exact search folds case and diacritics, so été.txt and ete.txt
 * answer it alike, and àtà.txt does not.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_latin1(void)
{
    static char scheme[] = "sqlite";
    static char ete_latin[] = "\xe9t\xe9.txt";
    static char ata_latin[] = "\xe0t\xe0.txt";
    static char ete[] = "ete.txt";
    const char *names[] = { ete_latin, ata_latin, ete };
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct stat st;
    cnid_t results[CNID_FIND_MIN_RESULTS];
    cnid_t id;
    bool more = false;
    int result = 0;

    if (cnid_scratch_setup(&s, "latin", "latinvol",
                           "0F0F0F0F-1111-2222-3333-E1E1E1E1E1E1") != 0) {
        return TEST_SKIP;
    }

    if ((s.vol.v_volcharset = add_charset("ISO-8859-1")) == (charset_t) -1) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    if (cnid_add_names(cdb, names, 3, 70) != 0
            || cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000) != 0) {
        result = 10;
    } else if (cnid_find_exact(cdb, "\xc9T\xc9.TXT", 7, results,
                               sizeof(results), &more) != 2
               || results[0] != cnid_get(cdb, DIRDID_ROOT, ete_latin, 7)
               || results[1] != cnid_get(cdb, DIRDID_ROOT, ete, 7)) {
        result = 1;
    } else if (cnid_find(cdb, "\xc0T\xc0", 3, results, sizeof(results),
                         &more) != 1
               || results[0] != cnid_get(cdb, DIRDID_ROOT, ata_latin, 7)) {
        result = 2;
    }

    /* a rename the log holds, the full-text table its old name */
    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;
    st.st_ino = 72;

    if (result == 0
            && ((id = cnid_get(cdb, DIRDID_ROOT, ete, 7)) == CNID_INVALID
                || cnid_update(cdb, id, &st, DIRDID_ROOT, "\xe9T\xc9 2.txt",
                               9) != 0)) {
        result = 11;
    } else if (result == 0
               && (cnid_find_exact(cdb, "\xc9t\xe9 2.TXT", 9, results,
                                   sizeof(results), &more) != 1
                   || results[0] != id)) {
        result = 3;
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief Register a name in a folder
 *
 * @param[in] cdb   CNID database
 * @param[in] did   CNID of the folder
 * @param[in] name  the name
 * @param[in] ino   its inode
 * @returns the CNID, or CNID_INVALID when the add fails
 */
static cnid_t cnid_add_in(struct _cnid_db *cdb, cnid_t did, const char *name,
                          ino_t ino)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;
    st.st_ino = ino;
    st.st_mode = S_IFREG | 0644;
    return cnid_add(cdb, &st, did, name, strlen(name), CNID_INVALID);
}

/*!
 * @brief Register a folder in a folder
 *
 * @param[in] cdb   CNID database
 * @param[in] did   CNID of the parent
 * @param[in] name  the name
 * @param[in] ino   its inode
 * @returns the CNID, or CNID_INVALID when the add fails
 */
static cnid_t cnid_add_dir(struct _cnid_db *cdb, cnid_t did, const char *name,
                           ino_t ino)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;
    st.st_ino = ino;
    st.st_mode = S_IFDIR | 0755;
    return cnid_add(cdb, &st, did, name, strlen(name), CNID_INVALID);
}

/*!
 * @brief Tell whether a folder search answers the CNIDs given, in their
 *        order, and reports more matches as given
 *
 * @param[in] cdb        CNID database
 * @param[in] text       the query
 * @param[in] folder     CNID of the folder
 * @param[in] want       the CNIDs
 * @param[in] nwant      number of CNIDs, at most CNID_FIND_MIN_RESULTS
 * @param[in] want_more  whether the search reports more matches
 * @returns true when it does
 */
static bool cnid_scoped_is(struct _cnid_db *cdb, const char *text,
                           cnid_t folder, const cnid_t *want, int nwant,
                           bool want_more)
{
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = !want_more;
    return cnid_scoped_find(cdb, text, folder, results, &more) == nwant
           && more == want_more
           && memcmp(results, want, (size_t)nwant * sizeof(cnid_t)) == 0;
}

/* The fixture's queries: a word start whose seed takes the word inside other
 * words, a word inside names, and either of two words */
#define CNID_WORD_QUERY "kMDItemFSName==\"sum*\"cdw"
#define CNID_REPORT_QUERY "kMDItemFSName==\"*report*\"c"
#define CNID_EITHER_QUERY \
    "kMDItemFSName==\"*summary*\"c||kMDItemFSName==\"*report*\"c"
/* The fixture's name moved in from the root, which the word query matches */
#define CNID_MOVED_WORD "moved summary.txt"
/* A needle that no other query of the fixture matches */
#define CNID_NEEDLE_QUERY "kMDItemFSName==\"*needle*\"c"
/* The names moved in, more than a buffer, and one made in the folder */
#define CNID_MOVED_QUERY "kMDItemFSName==\"moved*\"c"

/*! The folders of cnid_scoped_fixture() and the matches its queries answer */
struct cnid_scoped_set {
    cnid_t folder;                          /*!< the searches' folder */
    cnid_t sub;                             /*!< a folder in it */
    cnid_t other;                           /*!< a folder outside it */
    cnid_t reports[CNID_FIND_MIN_RESULTS];  /*!< its first reports */
    cnid_t words[5];                        /*!< its word query's matches */
};

/*!
 * @brief Register a folder whose matches lie above its Id and below it
 *
 * It holds more names than a buffer that the word's seed takes and its
 * matcher does not, and more than a buffer moved in from the root; 1100
 * fills leave its last match in a change log.
 *
 * @param[in]  cdb  CNID database
 * @param[out] f    receives the folders and the matches
 * @returns 0, or the number of the step that failed, from 10
 */
static int cnid_scoped_fixture(struct _cnid_db *cdb, struct cnid_scoped_set *f)
{
    static char moved_word[] = CNID_MOVED_WORD;
    static char moved_report[] = "moved report.txt";
    char *const moved_names[2] = { moved_word, moved_report };
    struct stat st;
    char name[32];
    cnid_t moved[2];
    cnid_t many[CNID_FIND_MIN_RESULTS];

    for (int i = 0; i < 2; i++) {
        if ((moved[i] = cnid_add_in(cdb, DIRDID_ROOT, moved_names[i],
                                    300 + (ino_t)i)) == CNID_INVALID) {
            return 10;
        }
    }

    for (int i = 0; i < CNID_FIND_MIN_RESULTS; i++) {
        snprintf(name, sizeof(name), "moved %03d.txt", i);

        if ((many[i] = cnid_add_in(cdb, DIRDID_ROOT, name, 800 + (ino_t)i))
                == CNID_INVALID) {
            return 10;
        }
    }

    if ((f->folder = cnid_add_dir(cdb, DIRDID_ROOT, "summary folder", 302))
            == CNID_INVALID) {
        return 10;
    }

    for (int i = 0; i < CNID_FIND_MIN_RESULTS + 5; i++) {
        cnid_t id;
        snprintf(name, sizeof(name), "report %03d.txt", i);

        if ((id = cnid_add_in(cdb, f->folder, name, 400 + (ino_t)i))
                == CNID_INVALID) {
            return 10;
        }

        if (i < CNID_FIND_MIN_RESULTS) {
            f->reports[i] = id;
        }
    }

    for (int i = 0; i <= CNID_FIND_MIN_RESULTS; i++) {
        snprintf(name, sizeof(name), "consumer %03d.txt", i);

        if (cnid_add_in(cdb, f->folder, name, 600 + (ino_t)i)
                == CNID_INVALID) {
            return 10;
        }
    }

    if ((f->sub = cnid_add_dir(cdb, f->folder, "sub", 303)) == CNID_INVALID
            || (f->words[0] = cnid_add_in(cdb, f->folder, "summary a.txt",
                                          304)) == CNID_INVALID
            || (f->words[1] = cnid_add_in(cdb, f->sub, "summary b.txt", 305))
            == CNID_INVALID
            || (f->words[2] = cnid_add_in(cdb, f->sub, "summary report.txt",
                                          306)) == CNID_INVALID
            || (f->other = cnid_add_dir(cdb, DIRDID_ROOT, "other", 307))
            == CNID_INVALID
            || cnid_add_in(cdb, f->other, "summary outside.txt", 308)
            == CNID_INVALID
            || cnid_add_in(cdb, DIRDID_ROOT, "summary root.txt", 309)
            == CNID_INVALID
            || cnid_add_in(cdb, f->folder, "moved here.txt", 900)
            == CNID_INVALID) {
        return 11;
    }

    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;

    for (int i = 0; i < 2; i++) {
        st.st_ino = 300 + (ino_t)i;

        if (cnid_update(cdb, moved[i], &st, f->folder, moved_names[i],
                        strlen(moved_names[i])) != 0) {
            return 12;
        }
    }

    for (int i = 0; i < CNID_FIND_MIN_RESULTS; i++) {
        snprintf(name, sizeof(name), "moved %03d.txt", i);
        st.st_ino = 800 + (ino_t)i;

        if (cnid_update(cdb, many[i], &st, f->folder, name, strlen(name))
                != 0) {
            return 12;
        }
    }

    if (cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000) != 0
            || (f->words[3] = cnid_add_in(cdb, f->folder, "summary log.txt",
                                          310)) == CNID_INVALID) {
        return 13;
    }

    f->words[4] = moved[0];
    return 0;
}

/*!
 * @brief Tell whether a folder search in batches of CNID_FIND_MIN_RESULTS
 *        answers what one search answers, in its order
 *
 * @param[in] cdb     CNID database
 * @param[in] text    the query
 * @param[in] folder  CNID of the folder
 * @param[in] nwant   the matches, more than a batch and fewer than four
 * @returns true when the batches hold the one search's CNIDs
 */
static bool cnid_batches_same(struct _cnid_db *cdb, const char *text,
                              cnid_t folder, int nwant)
{
    struct sl_name_query *query = sl_name_query_parse(text, 0, 8);
    struct cnid_find_cursor *cursor = NULL;
    cnid_t all[4 * CNID_FIND_MIN_RESULTS];
    cnid_t batch[CNID_FIND_MIN_RESULTS];
    bool more = false;
    bool same = query != NULL
                && cnid_find_scoped(cdb, query, folder, all, sizeof(all),
                                    &more) == nwant && !more;
    int n = 0;

    for (more = true; same && more;) {
        const int got = cnid_find_next(cdb, query, folder, &cursor, batch,
                                       sizeof(batch), &more);
        same = got > 0 && n + got <= nwant
               && memcmp(batch, all + n, (size_t)got * sizeof(cnid_t)) == 0;
        n += got;
    }

    cnid_find_end(cursor);
    sl_name_query_free(query);
    return same && n == nwant;
}

/*!
 * @brief Run the fixture's folder searches, at once and in batches
 *
 * @param[in] cdb  CNID database holding cnid_scoped_fixture()'s folders
 * @param[in] f    the folders and the matches
 * @returns 0, or the number of the search that answered otherwise, from 1
 */
static int cnid_scoped_checks(struct _cnid_db *cdb,
                              const struct cnid_scoped_set *f)
{
    if (!cnid_scoped_is(cdb, CNID_WORD_QUERY, f->folder, f->words, 5, false)) {
        return 1;
    }

    if (!cnid_scoped_is(cdb, CNID_REPORT_QUERY, f->folder, f->reports,
                        CNID_FIND_MIN_RESULTS, true)) {
        return 2;
    }

    if (!cnid_scoped_is(cdb, CNID_EITHER_QUERY, f->sub, f->words + 1, 2,
                        false)) {
        return 3;
    }

    /* a batch ends in the first pass, in the second, and in the volume's */
    if (!cnid_batches_same(cdb, CNID_REPORT_QUERY, f->folder,
                           CNID_FIND_MIN_RESULTS + 7)) {
        return 4;
    }

    if (!cnid_batches_same(cdb, CNID_MOVED_QUERY, f->folder,
                           CNID_FIND_MIN_RESULTS + 3)) {
        return 5;
    }

    return cnid_batches_same(cdb, CNID_REPORT_QUERY, CNID_INVALID,
                             CNID_FIND_MIN_RESULTS + 7) ? 0 : 6;
}

/*!
 * @brief A sqlite folder search answers the folder's matches alone, those
 *        above the folder's Id first, at once and in batches, with the name
 *        index and without it
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_scoped_order(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct cnid_scoped_set f;
    const CNID_sqlite_private *db;
    int result;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "order", "ordervol",
                           "0F0F0F0F-1111-2222-3333-A0A0A0A0A0A0") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    /* the index holds the names before the fills, the log the last match */
    if ((result = cnid_scoped_fixture(cdb, &f)) == 0
            && (cnid_scratch_sql(&s, "SELECT count(*) FROM \"%1$s_names1\" "
                                 "WHERE Name GLOB '*summary a.txt*'") != 1
                || cnid_scratch_sql(&s, "SELECT count(*) FROM \"%1$s_names1\" "
                                    "WHERE Name GLOB '*summary log*'") != 0)) {
        result = 14;
    }

    db = cdb->cnid_db_private;
    sqlite3_stmt_status(db->cnid_find_stmt, SQLITE_STMTSTATUS_RUN, 1);

    if (result == 0
            && ((result = cnid_scoped_checks(cdb, &f)) == 0
                && sqlite3_stmt_status(db->cnid_find_stmt,
                                       SQLITE_STMTSTATUS_RUN, 0) != 0)) {
        result = 7;
    }

    if (result == 0) {
        cnid_close(cdb);
        cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_added\"");
        cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_renamed\"");
        cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_deleted\"");
        cnid_scratch_sql(&s, "DROP TABLE \"%1$s_changes\"");
        cnid_scratch_sql(&s, "DROP TABLE \"%1$s_names1\"");

        if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 0) {
            result = 15;
        } else if ((result = cnid_scoped_checks(cdb, &f)) != 0) {
            result += 15;
        }
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/* Whether cnid_match_once() has failed */
static bool match_failed;

/*!
 * @brief netatalk_match() that fails once, on CNID_MOVED_WORD
 *
 * @param[in,out] ctx   receives the result or the error
 * @param[in]     argc  2
 * @param[in]     argv  the name and the query
 */
static void cnid_match_once(sqlite3_context *ctx, int argc _U_,
                            sqlite3_value **argv)
{
    const struct sl_name_query *query =
        sqlite3_value_pointer(argv[1], "sl_name_query");
    const char *name = (const char *)sqlite3_value_text(argv[0]);

    if (name != NULL && !match_failed && strcmp(name, CNID_MOVED_WORD) == 0) {
        match_failed = true;
        sqlite3_result_error(ctx, "the matcher fails once", -1);
        return;
    }

    sqlite3_result_int(ctx, query != NULL && name != NULL
                       && sl_name_query_match(query, name,
                                              (size_t)sqlite3_value_bytes(argv[0])));
}

/*!
 * @brief A sqlite folder search whose name index fails in its second pass
 *        answers the folder's matches from the table
 *
 * The matcher fails once on a name moved into the folder, whose Id lies
 * below the folder's own.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_scoped_abandon(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct cnid_scoped_set f;
    CNID_sqlite_private *db;
    int result;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "abandon", "abandonvol",
                           "0F0F0F0F-1111-2222-3333-A1A1A1A1A1A1") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    db = cdb->cnid_db_private;
    match_failed = false;

    if ((result = cnid_scoped_fixture(cdb, &f)) == 0
            && sqlite3_create_function(db->cnid_sqlite_con, "netatalk_match",
                                       2, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                       NULL, cnid_match_once, NULL, NULL)
            != SQLITE_OK) {
        result = 14;
    } else if (result == 0
               && !cnid_scoped_is(cdb, CNID_WORD_QUERY, f.folder, f.words, 5,
                                  false)) {
        result = 1;
    } else if (result == 0
               && (!match_failed || db->cnid_find_index_stmt[0] != NULL)) {
        result = 2;
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/* A needle's parent row damaged, a needle whose folder Id wraps past 32 bits
 * to the folder's own, and a folder row named "." */
#define CNID_CORRUPT_PARENT_SQL "UPDATE \"%%1$s\" SET Did = Did + 4294967296 " \
    "WHERE Id = %" PRIu32
#define CNID_WRAPPED_NEEDLE_SQL "INSERT INTO \"%%1$s\" (Name, Did, DevNo, " \
    "InodeNo) VALUES ('needle wrapped.txt', %" PRIu32 " + 4294967296, 4242, " \
    "504)"
#define CNID_DOT_NAME_SQL "UPDATE \"%%1$s\" SET Name = '.' WHERE Id = %" PRIu32

/*!
 * @brief A sqlite folder search leaves out the entries under a damaged or "."
 *        folder row or of a folder Id no CNID holds, and answers the rest
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_scoped_corrupt(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    cnid_t results[CNID_FIND_MIN_RESULTS];
    char sql[3][160];
    cnid_t folder = CNID_INVALID;
    cnid_t damaged = CNID_INVALID;
    cnid_t dotted = CNID_INVALID;
    cnid_t fine = CNID_INVALID;
    bool more = true;
    int result = 0;

    if (cnid_scratch_setup(&s, "corrupt", "corruptvol",
                           "0F0F0F0F-1111-2222-3333-A2A2A2A2A2A2") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    if ((folder = cnid_add_dir(cdb, DIRDID_ROOT, "folder", 500))
            == CNID_INVALID
            || (damaged = cnid_add_dir(cdb, folder, "damaged", 501))
            == CNID_INVALID
            || cnid_add_in(cdb, damaged, "needle under damaged.txt", 502)
            == CNID_INVALID
            || (dotted = cnid_add_dir(cdb, folder, "dotted", 505))
            == CNID_INVALID
            || cnid_add_in(cdb, dotted, "needle under dot.txt", 506)
            == CNID_INVALID
            || (fine = cnid_add_in(cdb, folder, "needle fine.txt", 503))
            == CNID_INVALID) {
        result = 10;
    } else {
        snprintf(sql[0], sizeof(sql[0]), CNID_CORRUPT_PARENT_SQL,
                 ntohl(damaged));
        snprintf(sql[1], sizeof(sql[1]), CNID_WRAPPED_NEEDLE_SQL,
                 ntohl(folder));
        snprintf(sql[2], sizeof(sql[2]), CNID_DOT_NAME_SQL, ntohl(dotted));

        if (cnid_scratch_sql(&s, sql[0]) != 0
                || cnid_scratch_sql(&s, sql[1]) != 0
                || cnid_scratch_sql(&s, sql[2]) != 0) {
            result = 10;
        }
    }

    if (result == 0
            && (cnid_scoped_find(cdb, CNID_NEEDLE_QUERY, folder, results,
                                 &more) != 1
                || results[0] != fine || more)) {
        result = 1;
    }

    cnid_close(cdb);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A search on a new sqlite database reads the name index, one on an
 *        older database reads the table, and both answer alike
 *
 * The names before the 1024th write move into the index's full-text table,
 * and those after it answer from the log.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_name_index(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "needle report.pdf";
    static char newname[] = "haystack report.pdf";
    static char gone[] = "fill 0042.txt";
    /* bytes that start no UTF-8 character, one before a continuation byte */
    static char latin[] = "R\xe9sum\xe9\x96 2.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    struct stat st;
    const char *names[1] = { needle };
    const char *latins[1] = { latin };
    cnid_t id;
    bool more = false;
    int logged;
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "index", "indexvol",
                           "0F0F0F0F-1111-2222-3333-CCCCCCCCCCCC") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    if (cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 5) {
        result = 12;
    } else if (cnid_add_names(cdb, cnid_syntax_names,
                              sizeof(cnid_syntax_names)
                              / sizeof(cnid_syntax_names[0]), 100) != 0
               || cnid_add_names(cdb, names, 1, 50) != 0
               || cnid_add_names(cdb, latins, 1, 51) != 0
               || cnid_add_numbered(cdb, "needle %d.txt", 0, 2, 60) != 0
               || cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000)
               != 0) {
        result = 11;
    }

    logged = cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL);

    if (result == 0 && cnid_scan_runs(cdb, "needle", 3) != 0) {
        result = 2;
    } else if (result == 0 && (logged < 1 || logged >= 1100)) {
        result = 3;
    } else if (result == 0
               && cnid_scratch_sql(&s, "SELECT count(*) FROM \"%1$s_names1\" "
                                   "WHERE Name GLOB '*needle*'") != 3) {
        result = 13;
    } else if (result == 0 && (cnid_syntax_checks(cdb) != 0
                               || cnid_value_checks(cdb) != 0)) {
        result = 4;
    } else if (result == 0 && cnid_scan_runs(cdb, "\xe9sum\xe9", 1) != 0) {
        result = 16;
    } else if (result == 0
               && (cnid_query_count(cdb, CNID_NEEDLE_QUERY "||"
                                    CNID_REPORT_QUERY, &more) != 4
                   || !cnid_index_reads_by_id(cdb))) {
        result = 17;
    }

    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;
    st.st_ino = 50;

    if (result == 0
            && ((id = cnid_get(cdb, DIRDID_ROOT, needle,
                               strlen(needle))) == CNID_INVALID
                || cnid_update(cdb, id, &st, DIRDID_ROOT, newname,
                               strlen(newname)) != 0
                || cnid_find_count(cdb, "needle") != 2
                || cnid_find_count(cdb, "haystack") != 1)) {
        result = 5;
    }

    if (result == 0
            && ((id = cnid_get(cdb, DIRDID_ROOT, gone, strlen(gone)))
                == CNID_INVALID
                || cnid_delete(cdb, id) != 0
                || cnid_find_count(cdb, "fill 0042") != 0)) {
        result = 6;
    }

    cnid_close(cdb);
    cdb = NULL;

    if (result == 0
            && cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_added\"") != 0) {
        result = 7;
    }

    if (result == 0) {
        cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_renamed\"");
        cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_deleted\"");
        cnid_scratch_sql(&s, "DROP TABLE \"%1$s_changes\"");
        cnid_scratch_sql(&s, "DROP TABLE \"%1$s_names1\"");
        cdb = cnid_open(&s.vol, scheme, 0);
    }

    if (result == 0
            && (cdb == NULL || cnid_scan_runs(cdb, "haystack", 1) < 1
                || cnid_syntax_checks(cdb) != 0
                || cnid_value_checks(cdb) != 0)) {
        result = 8;
    }

    if (result == 0
            && cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 0) {
        result = 9;
    }

    if (result == 0
            && (cnid_wipe(cdb) != 0
                || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 5
                || cnid_add_names(cdb, names, 1, 50) != 0
                || cnid_add_numbered(cdb, "after %04d.txt", 0, 30, 30000) != 0
                || cnid_scan_runs(cdb, "needle", 1) != 0)) {
        result = 14;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A wipe recreates a damaged volume table as a new, empty one
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_wipe_recreates_table(void)
{
    static char scheme[] = "sqlite";
    static char name[] = "after wipe";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    const char *names[1] = { name };
    int result = 0;

    if (cnid_scratch_setup(&s, "recreate", "recreatevol",
                           "0F0F0F0F-1111-2222-3333-DDDDDDDDDDDD") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    cnid_close(cdb);
    cdb = NULL;

    if (cnid_scratch_sql(&s, "DROP TABLE \"%1$s\"") != 0
            || cnid_scratch_sql(&s, CNID_KEYLESS_TABLE_SQL) != 0
            || cnid_scratch_sql(&s, "INSERT INTO \"%1$s\" "
                                "VALUES (90, 'stale', 2, 4242, 90)") != 0
            || cnid_scratch_sql(&s, CNID_TABLE_INDEXES_SQL) != 1) {
        result = 2;
    } else if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 3;
    } else if (cnid_wipe(cdb) != 0) {
        result = 4;
    } else if (cnid_scratch_sql(&s, CNID_TABLE_INDEXES_SQL) != 2) {
        result = 5;
    } else if (cnid_scratch_sql(&s, "SELECT count(*) FROM \"%1$s\"") != 0) {
        result = 6;
    } else if (cnid_add_names(cdb, names, 1, 50) != 0
               || cnid_get(cdb, DIRDID_ROOT, name, strlen(name))
               != htonl(CNID_START)) {
        result = 7;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A sqlite open logs the rebuild command for a damaged name index or
 *        table, and none after a wipe
 *
 * The config file's name holds a quote, which the command quotes for a shell.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_sqlite_schema_check(void)
{
    static char scheme[] = "sqlite";
    static char conf[] = "/etc/netatalk/it's afp.conf";
    static char name[] = "schema row";
    const char *names[1] = { name };
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    AFPObj obj;
    char logpath[64];
    char command[MAXPATHLEN + 256];
    int result = 0;

    if (cnid_scratch_setup(&s, "schema", "schemavol",
                           "0F0F0F0F-1111-2222-3333-ABABABABABAB") != 0) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    memset(&obj, 0, sizeof(obj));
    obj.options.configfile = conf;
    obj.options.netatalk_gid = test_sessions_gid();
    s.vol.v_obj = &obj;
    snprintf(command, sizeof(command),
             "Volume 'schemavol'" CNID_SCHEMA_DIFFERS
             "missing unique index (DevNo, InodeNo), origin u. Run: dbd -f "
             "-F '/etc/netatalk/it'\\''s afp.conf' '%s'", s.base);
    setuplog("default:info", logpath, true);
    conf_log_truncate(logpath);

    /* the open rebuilds an empty table's name index, not one with a row */
    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 1;
    } else if (conf_log_contains(logpath, CNID_SCHEMA_DIFFERS) != 0
               || cnid_add_names(cdb, names, 1, 50) != 0) {
        cnid_close(cdb);
        result = 1;
    } else {
        cnid_close(cdb);
    }

    if (result == 0 && cnid_fts5_trigram()
            && (cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_renamed\"") != 0
                || cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS
                                    "damaged name index: 4 of 5 objects")
                != 1)) {
        result = 2;
    }

    if (result == 0
            && (cnid_scratch_sql(&s, "DROP TABLE \"%1$s\"") != 0
                || cnid_scratch_sql(&s, CNID_KEYLESS_TABLE_SQL) != 0
                || cnid_open_logged(&s, scheme, logpath, command) != 1)) {
        result = 3;
    }

    if (result == 0) {
        if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
            result = 4;
        } else {
            if (cnid_wipe(cdb) != 0 || cnid_add_names(cdb, names, 1, 50) != 0) {
                result = 4;
            }

            cnid_close(cdb);
        }
    }

    if (result == 0
            && cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS) != 0) {
        result = 5;
    }

    setuplog("default:note", "/dev/stderr", true);
    unlink(logpath);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A sqlite table whose rows were all deleted hands out no CNID twice
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_sqlite_emptied_keeps_sequence(void)
{
    static char scheme[] = "sqlite";
    static char first[] = "first";
    static char second[] = "second";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    const char *names[1] = { first };
    cnid_t id;
    int result = 0;

    if (cnid_scratch_setup(&s, "emptied", "emptiedvol",
                           "0F0F0F0F-1111-2222-3333-BCDEBCDEBCDE") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        cnid_scratch_cleanup(&s);
        return 1;
    }

    if (cnid_add_names(cdb, names, 1, 50) != 0
            || (id = cnid_get(cdb, DIRDID_ROOT, first, strlen(first)))
            != htonl(CNID_START)
            || cnid_delete(cdb, id) != 0) {
        result = 2;
    }

    cnid_close(cdb);
    names[0] = second;

    if (result == 0 && (cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 3;
    } else if (result == 0) {
        if (cnid_add_names(cdb, names, 1, 51) != 0
                || cnid_get(cdb, DIRDID_ROOT, second, strlen(second))
                != htonl(CNID_START + 1)) {
            result = 4;
        }

        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief The change log moves into the name index once the writes of the
 *        connections that share it reach a batch, a bounded share at a time
 *
 * One connection writes fewer names than a batch, and the next one moves the
 * log when its own writes bring the log to a batch. A log longer than one
 * move takes moves over the next writes.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_moves(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    int logged[4] = { -2, -2, -2, -2 };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "moves", "movesvol",
                           "0F0F0F0F-1111-2222-3333-EEEEEEEEEEEE") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_numbered(cdb, "first %04d.txt", 0, 1000, 20000) != 0) {
        result = 10;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
    }

    logged[0] = cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL);

    if (result == 0
            && ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                || cnid_add_numbered(cdb, "second %04d.txt", 0, 24, 30000)
                != 0)) {
        result = 11;
    }

    logged[1] = cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL);

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
    }

    /* five times the table's Ids, as deleted rows log them */
    for (int i = 0; result == 0 && i < 5; i++) {
        static const char *const backlog[] = {
            "INSERT INTO \"%1$s_changes\" SELECT Id FROM \"%1$s\"",
            "INSERT INTO \"%1$s_changes\" SELECT Id + 100000 FROM \"%1$s\"",
            "INSERT INTO \"%1$s_changes\" SELECT Id + 200000 FROM \"%1$s\"",
            "INSERT INTO \"%1$s_changes\" SELECT Id + 300000 FROM \"%1$s\"",
            "INSERT INTO \"%1$s_changes\" SELECT Id + 400000 FROM \"%1$s\"",
        };

        if (cnid_scratch_sql(&s, backlog[i]) != 0) {
            result = 12;
        }
    }

    if (result == 0
            && ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                || cnid_add_numbered(cdb, "third %04d.txt", 0, 1, 40000)
                != 0)) {
        result = 13;
    }

    logged[2] = cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL);

    if (result == 0
            && cnid_add_numbered(cdb, "third %04d.txt", 1, 1, 40001) != 0) {
        result = 14;
    }

    logged[3] = cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL);

    if (result == 0
            && (logged[0] != 1000 || logged[1] != 0
                || logged[2] != 5 * 1024 + 1 - 4096 || logged[3] != 0)) {
        result = 1;
    } else if (result == 0
               && (cnid_find_count(cdb, "first 0999") != 1
                   || cnid_find_count(cdb, "second 0023") != 1
                   || cnid_find_count(cdb, "third 0001") != 1)) {
        result = 2;
    }

    if (result != 0) {
        fprintf(test_stream(), "# utest_cnid_name_index_moves: result %d, "
                "logged %d %d %d %d\n", result, logged[0], logged[1],
                logged[2], logged[3]);
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief Progress handler that interrupts every statement of a connection
 *
 * @param[in] arg  unused
 * @returns 1
 */
static int cnid_interrupt(void *arg _U_)
{
    return 1;
}

/*!
 * @brief SQL function netatalk_fold() that fails as a busy database does, so
 *        only a move of the change log fails
 *
 * @param[in,out] ctx   receives SQLITE_BUSY
 * @param[in]     argc  unused
 * @param[in]     argv  unused
 */
static void cnid_fold_busy(sqlite3_context *ctx, int argc _U_,
                           sqlite3_value **argv _U_)
{
    sqlite3_result_error_code(ctx, SQLITE_BUSY);
}

/*!
 * @brief Part of a name index on an empty table, as an older build's cleanup
 *        of a volume leaves the index's tables, gives way to a whole index
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_partial(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "partial needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const char *names[1] = { needle };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "partial", "partialvol",
                           "0F0F0F0F-1111-2222-3333-CECECECECECE") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 10;
    } else {
        cnid_close(cdb);
        cdb = NULL;
    }

    /* the table goes with its triggers, and the index's tables stay */
    if (result == 0 && (cnid_scratch_sql(&s, "DROP TABLE \"%1$s\"") != 0
                        || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 2)) {
        result = 11;
    }

    if (result == 0 && ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                        || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 5
                        || cnid_add_names(cdb, names, 1, 50) != 0
                        || cnid_find_count(cdb, "needle") != 1)) {
        result = 1;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief The name index outlasts a failure that says nothing about it, and an
 *        empty table's open keeps its index without a word
 *
 * An interrupted search fails, and the next one still reads the index. A
 * move that fails keeps the index and the changes it would move, which the
 * searches through the index still answer. The second open of an empty
 * table logs no missing index and keeps the index it finds, the change its
 * log holds included.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_kept(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "kept needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const char *names[1] = { needle };
    char logpath[64];
    int quiet = -2;
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "kept", "keptvol",
                           "0F0F0F0F-1111-2222-3333-FFFFFFFFFFFF") != 0) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    setuplog("default:info", logpath, true);

    if (cnid_open_logged(&s, scheme, logpath, "has no name index") == 0
            && cnid_scratch_sql(&s, "INSERT INTO \"%1$s_changes\" "
                                "VALUES (999)") == 0) {
        quiet = cnid_open_logged(&s, scheme, logpath, "has no name index");
    }

    setuplog("default:note", "/dev/stderr", true);
    unlink(logpath);

    if (quiet != 0) {
        result = 1;
    } else if (cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL) != 1) {
        result = 5;
    } else if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
               || cnid_add_names(cdb, names, 1, 50) != 0
               || cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000)
               != 0) {
        result = 10;
    } else {
        const CNID_sqlite_private *db = cdb->cnid_db_private;
        sqlite3_progress_handler(db->cnid_sqlite_con, 1, cnid_interrupt, NULL);

        if (cnid_find_count(cdb, "needle") != -1) {
            result = 2;
        }

        sqlite3_progress_handler(db->cnid_sqlite_con, 0, NULL, NULL);

        if (result == 0 && cnid_scan_runs(cdb, "needle", 1) != 0) {
            result = 3;
        }

        if (result == 0
                && (sqlite3_create_function(db->cnid_sqlite_con,
                                            "netatalk_fold", 1, SQLITE_UTF8,
                                            NULL, cnid_fold_busy, NULL, NULL)
                    != SQLITE_OK
                    || cnid_add_numbered(cdb, "more %04d.txt", 0, 1100, 30000)
                    != 0)) {
            result = 6;
        }

        if (result == 0
                && (db->cnid_find_index_stmt[0] == NULL
                    || cnid_scratch_sql(&s, CNID_INDEX_LOGGED_SQL) < 1100
                    || cnid_scan_runs(cdb, "more 1099", 1) != 0)) {
            result = 7;
        }
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/* The volume's full-text table, 1 or 0 */
#define CNID_INDEX_NAMES_SQL \
    "SELECT count(*) FROM sqlite_master " \
    "WHERE name = '%1$s_names1' COLLATE NOCASE"

/*!
 * @brief A name index that fails to create leaves the table without one, and
 *        the open and a wipe go on with searches that read the table
 *
 * An index of the database named as the index's change log makes the
 * creation fail, which rolls back to its savepoint and leaves no full-text
 * table behind. The index is on the volumes table, which a wipe keeps.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_refused(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "refused needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const char *names[1] = { needle };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "refused", "refusedvol",
                           "0F0F0F0F-1111-2222-3333-ABABABABABAB") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 10;
    } else {
        cnid_close(cdb);
        cdb = NULL;
    }

    if (result == 0
            && (cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_added\"") != 0
                || cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_renamed\"") != 0
                || cnid_scratch_sql(&s, "DROP TRIGGER \"%1$s_deleted\"") != 0
                || cnid_scratch_sql(&s, "DROP TABLE \"%1$s_changes\"") != 0
                || cnid_scratch_sql(&s, "DROP TABLE \"%1$s_names1\"") != 0
                || cnid_scratch_sql(&s, "CREATE INDEX \"%1$s_changes\" "
                                    "ON volumes (VolPath)") != 0)) {
        result = 11;
    }

    if (result == 0 && ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                        || cnid_scratch_sql(&s, CNID_INDEX_NAMES_SQL) != 0)) {
        result = 1;
    } else if (result == 0
               && (cnid_add_numbered(cdb, "fill %04d.txt", 0, 20, 10000) != 0
                   || cnid_add_names(cdb, names, 1, 50) != 0
                   || cnid_scan_runs(cdb, "needle", 1) < 1)) {
        result = 2;
    } else if (result == 0
               && (cnid_wipe(cdb) != 0
                   || cnid_scratch_sql(&s, CNID_INDEX_NAMES_SQL) != 0)) {
        result = 3;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A name index a connection cannot use stays, and its searches scan
 *
 * An incomplete index shows at the open of its table, a broken one at the
 * search that finds it so. A wipe gives the emptied table a whole index
 * again.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_unused(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "unused needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const char *names[1] = { needle };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "unused", "unusedvol",
                           "0F0F0F0F-1111-2222-3333-CDCDCDCDCDCD") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_names(cdb, names, 1, 50) != 0) {
        result = 10;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
    }

    if (result == 0
            && cnid_scratch_sql(&s, "DROP TABLE \"%1$s_names1\"") != 0) {
        result = 11;
    }

    if (result == 0 && ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
                        || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 4
                        || cnid_find_count(cdb, "needle") != 1)) {
        result = 1;
    } else if (result == 0
               && (cnid_wipe(cdb) != 0
                   || cnid_scratch_sql(&s, CNID_INDEX_OBJECTS_SQL) != 5
                   || cnid_add_names(cdb, names, 1, 50) != 0
                   || cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000)
                   != 0)) {
        result = 12;
    } else if (result == 0
               && cnid_scratch_sql(&s, "DELETE FROM \"%1$s_names1_data\"")
               != 0) {
        result = 13;
    } else if (result == 0) {
        const CNID_sqlite_private *db = cdb->cnid_db_private;

        if (cnid_find_count(cdb, "needle") != 1
                || db->cnid_find_index_stmt[0] != NULL
                || cnid_scratch_sql(&s, CNID_INDEX_TRIGGERS_SQL) != 3) {
            result = 2;
        }
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A two-seed prepare that fails on a broken index ends its use and scans
 *
 * A lookup after another connection drops the log reads the new schema, so
 * the statement of two seeds fails at its prepare rather than at its first
 * step.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_prepare_broken(void)
{
    static char scheme[] = "sqlite";
    static char volname[] = "brokenvol";
    static char needle[] = "broken needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const CNID_sqlite_private *db = NULL;
    const char *names[1] = { needle };
    bool more = false;
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "broken", volname,
                           "0F0F0F0F-1111-2222-3333-BABABABABABA") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_names(cdb, names, 1, 60) != 0
            || (db = cdb->cnid_db_private)->cnid_find_index_stmt[0] == NULL
            || cnid_scratch_sql(&s, "DROP TABLE \"%1$s_changes\"") != 0
            || cnid_get(cdb, DIRDID_ROOT, needle, strlen(needle))
            == CNID_INVALID) {
        result = 10;
    } else if (cnid_query_count(cdb, "kMDItemFSName==\"*broken*\"c"
                                "||kMDItemFSName==\"*needle*\"c", &more) != 1
               || db->cnid_find_index_stmt[0] != NULL) {
        result = 1;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A move of the logged changes that finds the name index broken ends
 *        the connection's use of it, and its searches read the table
 *
 * Another connection empties the index's data; the writes then reach a move
 * before any search reads the index.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_move_broken(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "moved needle.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const CNID_sqlite_private *db = NULL;
    const char *names[1] = { needle };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "movebroken", "movebrokenvol",
                           "0F0F0F0F-1111-2222-3333-ABABABABABAB") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_names(cdb, names, 1, 70) != 0
            || (db = cdb->cnid_db_private)->cnid_find_index_stmt[0] == NULL
            || cnid_scratch_sql(&s, "DELETE FROM \"%1$s_names1_data\"") != 0
            || cnid_add_numbered(cdb, "moved %04d.txt", 0, 1100, 20000) != 0) {
        result = 10;
    } else if (db->cnid_find_index_stmt[0] != NULL) {
        result = 1;
    } else if (cnid_find_count(cdb, "needle") != 1
               || cnid_scratch_sql(&s, CNID_INDEX_TRIGGERS_SQL) != 3) {
        result = 2;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/* The full-text rows of the name "a long needle name.txt", 1 once a move
 * takes it into the index */
#define CNID_LONG_NEEDLE_SQL \
    "SELECT count(*) FROM \"%1$s_names1\" WHERE rowid IN " \
    "(SELECT Id FROM \"%1$s\" WHERE Name = 'a long needle name.txt')"

/*!
 * @brief A seed whose pattern passes the connection's limit for a GLOB
 *        pattern reads the table, and the connection keeps its index
 *
 * The 1100 names after the needle reach a move, which takes the needle into
 * the full-text table: a search through the index would hand it to SQLite's
 * check of each candidate against the pattern, which fails past the limit.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_name_index_long_pattern(void)
{
    static char scheme[] = "sqlite";
    static char needle[] = "a long needle name.txt";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const CNID_sqlite_private *db = NULL;
    const char *names[1] = { needle };
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "longglob", "longglobvol",
                           "0F0F0F0F-1111-2222-3333-EFEFEFEFEFEF") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_names(cdb, names, 1, 80) != 0
            || cnid_add_numbered(cdb, "long %04d.txt", 0, 1100, 30000) != 0
            || (db = cdb->cnid_db_private)->cnid_find_index_stmt[0] == NULL
            || cnid_scratch_sql(&s, CNID_LONG_NEEDLE_SQL) != 1) {
        result = 10;
    } else {
        /* "*long needle name.txt*" holds 22 bytes */
        sqlite3_limit(db->cnid_sqlite_con, SQLITE_LIMIT_LIKE_PATTERN_LENGTH,
                      20);

        if (cnid_find_count(cdb, "long needle name.txt") != 1
                || db->cnid_find_index_stmt[0] == NULL) {
            result = 1;
        }
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/* A stale volume's row and the objects of the schema its UUID ?1 names */
#define CNID_STALE_LEFT_SQL \
    "SELECT (SELECT count(*) FROM volumes WHERE VolUUID = ?1) " \
    "+ (SELECT count(*) FROM sqlite_master WHERE name LIKE ?1 || '%')"

/*!
 * @brief The open's cleanup of a stale volume keeps the volume's row while
 *        its full-text table stays, as a library without FTS5 leaves it, and
 *        removes the row once the table is gone
 *
 * The old volume's full-text table names a module the library lacks, so no
 * drop removes it; the other objects of the old volume go at once.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_stale_names_kept(void)
{
    static char scheme[] = "sqlite";
    static char volname[] = "stalevol";
    static const char old_uuid[] = "0F0F0F0F-1111-2222-3333-CACACACACACA";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    sqlite3 *peer = NULL;
    sqlite3_stmt *stmt = NULL;
    char *old = uuid_strip_dashes(old_uuid);
    char *sql = NULL;
    int result = 0;

    if (old == NULL || !cnid_fts5_trigram()) {
        free(old);
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "stale", volname, old_uuid) != 0) {
        free(old);
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 10;
    } else {
        cnid_close(cdb);
        cdb = NULL;
    }

    if (result == 0
            && asprintf(&sql, "DROP TABLE \"%s_names1\";"
                        "PRAGMA writable_schema = ON;"
                        "INSERT INTO sqlite_master VALUES ('table', "
                        "'%s_names1', '%s_names1', 0, 'CREATE VIRTUAL "
                        "TABLE \"%s_names1\" USING nosuchmodule()');"
                        "PRAGMA writable_schema = OFF;", old, old, old, old)
            < 0) {
        sql = NULL;
        result = 11;
    }

    if (result == 0
            && (cnid_scratch_peer(s.dbfile, &peer) != SQLITE_OK
                || sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK)) {
        result = 11;
    }

    sqlite3_close(peer);
    peer = NULL;

    /* the volume comes back under another UUID, so the old one is stale */
    if (result == 0) {
        snprintf(s.uuid, sizeof(s.uuid), "%s",
                 "0F0F0F0F-1111-2222-3333-CACACACACACB");

        if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
            result = 12;
        }
    }

    if (result == 0
            && (cnid_scratch_peer(s.dbfile, &peer) != SQLITE_OK
                || sqlite3_prepare_v2(peer, CNID_STALE_LEFT_SQL, -1, &stmt,
                                      NULL) != SQLITE_OK
                || sqlite3_bind_text(stmt, 1, old, -1, SQLITE_STATIC)
                != SQLITE_OK
                || sqlite3_step(stmt) != SQLITE_ROW
                || sqlite3_column_int(stmt, 0) != 2)) {
        result = 1;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
        cdb = NULL;
    }

    /* without its full-text table the next open removes the stale volume,
     * its row the last */
    free(sql);
    sql = NULL;

    if (result == 0
            && asprintf(&sql, "PRAGMA writable_schema = ON;"
                        "DELETE FROM sqlite_master WHERE name = "
                        "'%s_names1';PRAGMA writable_schema = OFF;", old)
            < 0) {
        sql = NULL;
        result = 13;
    } else if (result == 0
               && (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK
                   || (cdb = cnid_open(&s.vol, scheme, 0)) == NULL)) {
        result = 13;
    } else if (result == 0
               && (sqlite3_reset(stmt) != SQLITE_OK
                   || sqlite3_step(stmt) != SQLITE_ROW
                   || sqlite3_column_int(stmt, 0) != 0)) {
        result = 2;
    }

    sqlite3_finalize(stmt);
    sqlite3_close(peer);

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    free(sql);
    free(old);
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief A search by two seeds through the name index takes each match once,
 *        the renamed names its change log holds included, up to its limit
 *
 * Names both seeds match come through both seeds' arms, and renamed names,
 * whose old names match neither seed, through the log's arm alone.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_seeds_once(void)
{
    static char scheme[] = "sqlite";
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    const CNID_sqlite_private *db = NULL;
    struct sl_name_query *q = NULL;
    cnid_t results[200];
    struct stat st;
    char name[32];
    bool more = false;
    int count = -1;
    int result = 0;

    if (!cnid_fts5_trigram()) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&s, "seeds", "seedsvol",
                           "0F0F0F0F-1111-2222-3333-EFEFEFEFEFEF") != 0) {
        return TEST_SKIP;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_add_numbered(cdb, "alpha beta %02d.txt", 0, 30, 19000)
            != 0
            || cnid_add_numbered(cdb, "gamma %03d.txt", 0, 60, 21000) != 0
            || cnid_add_numbered(cdb, "beta %03d.txt", 0, 250, 20000) != 0
            || cnid_add_numbered(cdb, "fill %04d.txt", 0, 1100, 10000) != 0) {
        result = 10;
    }

    memset(&st, 0, sizeof(st));
    st.st_dev = 4242;

    for (int i = 0; result == 0 && i < 60; i++) {
        cnid_t id;
        snprintf(name, sizeof(name), "gamma %03d.txt", i);
        id = cnid_get(cdb, DIRDID_ROOT, name, strlen(name));
        snprintf(name, sizeof(name), "beta again %03d.txt", i);
        st.st_ino = 21000 + (ino_t)i;

        if (id == CNID_INVALID
                || cnid_update(cdb, id, &st, DIRDID_ROOT, name,
                               strlen(name)) != 0) {
            result = 11;
        }
    }

    if (result == 0
            && (q = sl_name_query_parse("kMDItemFSName==\"*alpha*\"c"
                                        "||kMDItemFSName==\"*beta*\"c", 0, 8))
            == NULL) {
        result = 12;
    }

    if (result == 0) {
        db = cdb->cnid_db_private;
        sqlite3_stmt_status(db->cnid_find_stmt, SQLITE_STMTSTATUS_RUN, 1);
        count = cnid_find_scoped(cdb, q, CNID_INVALID, results,
                                 sizeof(results), &more);
    }

    for (int i = 1; result == 0 && i < count; i++) {
        if (ntohl(results[i]) <= ntohl(results[i - 1])) {
            result = 2;
        }
    }

    if (result == 0 && (count != 200 || !more)) {
        result = 1;
    }

    if (result == 0
            && (sqlite3_stmt_status(db->cnid_find_stmt, SQLITE_STMTSTATUS_RUN,
                                    0) != 0
                || db->cnid_find_index_stmt[1] == NULL)) {
        result = 4;
    }

    /* the 31st match is the first renamed name, which only the log's arm
     * takes */
    if (result == 0
            && results[30] != cnid_get(cdb, DIRDID_ROOT,
                                       "beta again 000.txt", 18)) {
        result = 3;
    }

    sl_name_query_free(q);

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief Whether opening the scratch volume reports @p orphan as a database
 *        left in the share root
 */
static int cnid_orphan_logged(struct cnid_scratch *s, const char *logpath,
                              const char *orphan)
{
    static char scheme[] = "sqlite";
    char needle[MAXPATHLEN + 64];
    snprintf(needle, sizeof(needle),
             "CNID database %s in the share root is not used", orphan);
    return cnid_open_logged(s, scheme, logpath, needle);
}

/*!
 * @brief cnid_open() reports a sqlite database left in the share root
 *
 * A regular file with the SQLite header is reported; a file without it, a
 * symbolic link, and the live database of a volume whose database directory
 * is its share root are not.
 */
int utest_cnid_sqlite_orphan_reported(void)
{
    static const char header[] = "SQLite format 3";
    struct cnid_scratch s;
    struct cnid_scratch symvol;
    struct cnid_scratch live;
    char logpath[64];
    char orphan[MAXPATHLEN];
    char linked[MAXPATHLEN];
    char target[MAXPATHLEN];
    int got[4] = { -2, -2, -2, -2 };
    int result = 0;

    if (cnid_scratch_setup(&s, "orphan", "orphanvol",
                           "0F0F0F0F-1111-2222-3333-777777777777") != 0) {
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&symvol, "link", "linkvol",
                           "0F0F0F0F-1111-2222-3333-AAAAAAAAAAAA") != 0) {
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    if (cnid_scratch_setup(&live, "live", "livevol",
                           "0F0F0F0F-1111-2222-3333-888888888888") != 0) {
        cnid_scratch_cleanup(&symvol);
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    if (cnid_scratch_separate_db(&s) != 0
            || cnid_scratch_separate_db(&symvol) != 0
            || conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&live);
        cnid_scratch_cleanup(&symvol);
        cnid_scratch_cleanup(&s);
        return TEST_SKIP;
    }

    snprintf(orphan, sizeof(orphan), "%s/orphanvol.sqlite", s.base);
    snprintf(linked, sizeof(linked), "%s/linkvol.sqlite", symvol.base);
    snprintf(target, sizeof(target), "%s/target.sqlite", symvol.base);
    setuplog("default:note", logpath, true);

    if (write_disk_file(orphan, header, sizeof(header)) == 0) {
        got[0] = cnid_orphan_logged(&s, logpath, orphan);
    }

    if (write_disk_file(orphan, "plain text\n", 11) == 0) {
        got[1] = cnid_orphan_logged(&s, logpath, orphan);
    }

    if (write_disk_file(target, header, sizeof(header)) == 0
            && symlink(target, linked) == 0) {
        got[2] = cnid_orphan_logged(&symvol, logpath, linked);
    }

    /* the second open finds the database the first one created */
    if (cnid_orphan_logged(&live, logpath, live.dbfile) >= 0) {
        got[3] = cnid_orphan_logged(&live, logpath, live.dbfile);
    }

    setuplog("default:note", "/dev/stderr", true);

    if (got[0] != 1 || got[1] != 0 || got[2] != 0 || got[3] != 0) {
        fprintf(test_stream(),
                "# utest_cnid_sqlite_orphan_reported: header %d, plain %d, "
                "symlink %d, live %d\n", got[0], got[1], got[2], got[3]);
        result = 1;
    }

    unlink(orphan);
    unlink(linked);
    unlink(target);
    unlink(logpath);
    cnid_scratch_cleanup(&live);
    cnid_scratch_cleanup(&symvol);
    cnid_scratch_cleanup(&s);
    return result;
}

static int fake_open_calls;

/*!
 * @brief Backend open that records the call and opens nothing
 */
static struct _cnid_db *fake_cnid_open(struct cnid_open_args *args _U_)
{
    fake_open_calls++;
    return NULL;
}

/*!
 * @brief cnid_open() matches the scheme name without regard to case
 */
int utest_cnid_open_scheme_case_insensitive(void)
{
    static struct _cnid_module fake = {
        .name = "UTestScheme",
        .cnid_open = fake_cnid_open,
    };
    static char scheme[] = "utestscheme";
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    int result;

    if (cnid_scratch_setup(&s, "case", "casevol",
                           "0F0F0F0F-1111-2222-3333-555555555555") != 0) {
        return TEST_SKIP;
    }

    cnid_register(&fake);
    fake_open_calls = 0;
    cdb = cnid_open(&s.vol, scheme, 0);

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    result = fake_open_calls == 1 ? 0 : 1;
    /* a fallback to sqlite, the failing case, leaves a database to remove */
    cnid_scratch_cleanup(&s);
    return result;
}

/*!
 * @brief cnid_volume_tag() names the CNID table, not the session's volume slot
 *
 * v_vid is a counter each child assigns in its own volume-load order, so the
 * same vid names different volumes in different children. The tag is derived
 * from the volume UUID, which every child that opens the volume agrees on.
 */
int utest_cnid_volume_tag_identity(void)
{
    struct vol vol_a;
    struct vol vol_b;
    char uuid_a[] = "8A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F9";
    char uuid_same[] = "8A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F9";
    char uuid_b[] = "8A1B2C3D-4E5F-6071-8293-A4B5C6D7E8FA";
    memset(&vol_a, 0, sizeof(vol_a));
    memset(&vol_b, 0, sizeof(vol_b));

    /* A volume with no UUID cannot be named, and must say so rather than
     * returning a tag that could collide with a real one */
    if (cnid_volume_tag(NULL) != 0) {
        return 1;
    }

    vol_a.v_uuid = NULL;

    if (cnid_volume_tag(&vol_a) != 0) {
        return 2;
    }

    /* Same UUID in two separate volume structs — the cross-process case, where
     * the sender and receiver have different v_vid but the same table */
    vol_a.v_uuid = uuid_a;
    vol_b.v_uuid = uuid_same;
    vol_a.v_vid = 1;
    vol_b.v_vid = 7;

    if (cnid_volume_tag(&vol_a) != cnid_volume_tag(&vol_b)) {
        return 3;
    }

    /* v_vid must not contribute: it is exactly the field that is unreliable */
    vol_b.v_vid = 99;

    if (cnid_volume_tag(&vol_a) != cnid_volume_tag(&vol_b)) {
        return 4;
    }

    /* A one-character UUID difference must not alias */
    vol_b.v_uuid = uuid_b;

    if (cnid_volume_tag(&vol_a) == cnid_volume_tag(&vol_b)) {
        return 5;
    }

    /* 0 is reserved for "no tag", so a real volume never yields it */
    if (cnid_volume_tag(&vol_a) == 0 || cnid_volume_tag(&vol_b) == 0) {
        return 6;
    }

    return 0;
}

/*!
 * @brief Second connection to the volume's CNID database
 *
 * The view a peer session has of v_dbpath/v_localname.sqlite, mode 0660, which
 * every session writes; NULL when the volume is not on the sqlite backend.
 */
static sqlite3 *cnid_peer_open(struct vol *vol)
{
    sqlite3 *peer = NULL;
    char dbfile[MAXPATHLEN];
    struct stat st;

    if (vol->v_cdb == NULL || vol->v_dbpath == NULL
            || vol->v_cnidscheme == NULL
            || strcmp(vol->v_cnidscheme, "sqlite") != 0) {
        return NULL;
    }

    snprintf(dbfile, sizeof(dbfile), "%s/%s.sqlite", vol->v_dbpath,
             vol->v_localname);

    if (stat(dbfile, &st) != 0) {
        return NULL;
    }

    if (sqlite3_open(dbfile, &peer) != SQLITE_OK) {
        if (peer) {
            sqlite3_close(peer);
        }

        return NULL;
    }

    return peer;
}

/*!
 * @brief Read the volume's AUTOINCREMENT high-water mark
 *
 * sqlite keeps the mark in sqlite_sequence keyed by table name, and the sqlite
 * backend names each per-volume table after the volume UUID with the dashes
 * stripped.
 *
 * @returns the mark, or -1 when it cannot be read -- in which case a test must
 *          not plant a row that raises it, having no way to put it back
 */
static long long cnid_peer_get_seq(sqlite3 *peer, const char *uuid)
{
    sqlite3_stmt *stmt = NULL;
    long long seq = -1;
    char *sql = NULL;

    if (asprintf(&sql, "SELECT seq FROM sqlite_sequence WHERE name = '%s'",
                 uuid) == -1) {
        return -1;
    }

    if (sqlite3_prepare_v2(peer, sql, -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            seq = sqlite3_column_int64(stmt, 0);
        }

        sqlite3_finalize(stmt);
    }

    free(sql);
    return seq;
}

/*!
 * @brief Restore the AUTOINCREMENT high-water mark a probe row raised
 *
 * An explicit rowid above 2^32 lifts sqlite_sequence past the CNID range, and
 * from there every add on the volume mints out-of-range rowids that fail the
 * rest of the suite. A negative @p seq means the mark was never read, so no
 * caller should have planted such a row; the mismatch is reported rather than
 * passed over in silence.
 */
static void cnid_peer_set_seq(sqlite3 *peer, const char *uuid, long long seq)
{
    char *sql = NULL;

    if (seq < 0) {
        fprintf(stderr,
                "# cnid_peer_set_seq: no saved sequence for '%s', cannot restore\n",
                uuid);
        return;
    }

    if (asprintf(&sql, "UPDATE sqlite_sequence SET seq = %lld WHERE name = '%s'",
                 seq, uuid) != -1) {
        sqlite3_exec(peer, sql, NULL, NULL, NULL);
        free(sql);
    }
}

/*!
 * @brief Read the volume's Depleted mark
 *
 * Set when the CNID space is exhausted; while it stands, the backend discards
 * every AppleDouble CNID hint offered to it.
 *
 * @returns the mark, or -1 when it cannot be read
 */
static int cnid_peer_get_depleted(sqlite3 *peer, const char *uuid)
{
    sqlite3_stmt *stmt = NULL;
    int depleted = -1;
    char *sql = NULL;

    if (asprintf(&sql, "SELECT Depleted FROM volumes WHERE VolUUID = '%s'",
                 uuid) == -1) {
        return -1;
    }

    if (sqlite3_prepare_v2(peer, sql, -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            depleted = sqlite3_column_int(stmt, 0);
        }

        sqlite3_finalize(stmt);
    }

    free(sql);
    return depleted;
}

/*!
 * @brief Every CNID_INVALID from the wrapper carries its own errno
 *
 * Callers branch on the CNID_ERR_* values to choose between a permanent reply
 * and a retryable one, and get_id() (etc/afpd/file.c) ends the session on
 * CNID_ERR_DB, so a rejection sets errno itself rather than leaving an earlier
 * operation's value in place. The poison value here, EPERM, is what a failed
 * chown or seteuid leaves behind.
 */
int utest_cnid_wrapper_sets_errno(void)
{
    cnid_t id;
    errno = EPERM;
    /* len == 0 is rejected before cdb is dereferenced, so NULL is safe here */
    id = cnid_add(NULL, NULL, htonl(2), "name", 0, CNID_INVALID);

    if (id != CNID_INVALID) {
        return 1;
    }

    if (CNID_ERRNO() != CNID_ERR_PARAM) {
        return 2;
    }

    return 0;
}

static cnid_t fake_get_result;

/*!
 * @brief Backend cnid_get that answers with fake_get_result, whatever is asked
 */
static cnid_t fake_cnid_get(struct _cnid_db *cdb _U_, cnid_t did _U_,
                            const char *name _U_, size_t len _U_)
{
    return fake_get_result;
}

/*!
 * @brief valide() compares CNIDs in the right byte order
 *
 * Backends return CNIDs in network byte order, and valide()
 * (libatalk/cnid/cnid.c) screens them against the host-order CNID_START of 17.
 * On a little-endian host 16 valid ids byte-swap to below that bound, the
 * lowest being host id 0x01000000, and the reserved ids 1-16 swap to above it.
 */
int utest_cnid_valide_byteorder(void)
{
    struct _cnid_db cdb = { 0 };
    char name[] = "name";
    cnid_t id;
    cdb.cnid_get = fake_cnid_get;
    /* Host id 0x01000000 is valid; its network representation on
     * little-endian is 1, below CNID_START */
    fake_get_result = htonl(0x01000000u);
    errno = 0;
    id = cnid_get(&cdb, htonl(2), name, 4);

    if (id != fake_get_result) {
        return 1;
    }

    /* Host id 3 is reserved and must be rejected whatever the host order */
    fake_get_result = htonl(3);
    errno = 0;
    id = cnid_get(&cdb, htonl(2), name, 4);

    if (id != CNID_INVALID) {
        return 2;
    }

    if (CNID_ERRNO() != CNID_ERR_CORRUPT) {
        return 3;
    }

    return 0;
}

/*!
 * @brief A contended CNID database classifies as BUSY, not as a dead backend
 *
 * A peer connection holding the write lock is ordinary contention between two
 * sessions on one volume. afpd ends the session on CNID_ERR_DB (get_id() in
 * etc/afpd/file.c), so contention must not report as one. The blocked add
 * waits out the backend's busy timeout, so this test stalls for that long.
 */
int utest_cnid_add_busy_not_fatal(struct vol *vol)
{
    sqlite3 *peer;
    char probe[MAXPATHLEN];
    const char *name;
    struct stat st;
    cnid_t id;
    int fd;
    int result = 0;

    /* NULL when the volume is not on the sqlite backend: a leftover .sqlite
     * file beside a differently-backed volume must not be locked instead */
    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    snprintf(probe, sizeof(probe), "%s/cnid_busy_XXXXXX", vol->v_path);

    if ((fd = mkstemp(probe)) < 0) {
        sqlite3_close(peer);
        return 1;
    }

    if (fstat(fd, &st) != 0) {
        result = 2;
        goto exit;
    }

    name = strrchr(probe, '/') + 1;

    /* Take the writer lock the way a sibling session's transaction would */
    if (sqlite3_exec(peer, "BEGIN EXCLUSIVE", NULL, NULL, NULL) != SQLITE_OK) {
        result = 4;
        goto exit;
    }

    errno = 0;
    id = cnid_add(vol->v_cdb, &st, htonl(2), name, strlen(name), CNID_INVALID);

    if (id != CNID_INVALID) {
        /* The row this unexpected success minted must not outlive the test */
        cnid_delete(vol->v_cdb, id);
        result = 5;
        goto exit;
    }

    if (CNID_ERRNO() != CNID_ERR_BUSY) {
        result = 6;
        goto exit;
    }

    sqlite3_exec(peer, "ROLLBACK", NULL, NULL, NULL);
    sqlite3_close(peer);
    peer = NULL;
    /* The lock is gone: the very same add must now succeed */
    id = cnid_add(vol->v_cdb, &st, htonl(2), name, strlen(name), CNID_INVALID);

    if (id == CNID_INVALID) {
        result = 7;
        goto exit;
    }

    cnid_delete(vol->v_cdb, id);
exit:

    if (peer) {
        sqlite3_exec(peer, "ROLLBACK", NULL, NULL, NULL);
        sqlite3_close(peer);
    }

    close(fd);
    unlink(probe);
    return result;
}

/*!
 * @brief A UUID differing only in case reuses the live table, never drops it
 *
 * SQLite table names are case-insensitive, but the stale-volume scan compares
 * VolUUID bytewise. A second session under a case-flipped spelling of the same
 * UUID must therefore find the same table, and the CNIDs in it must survive.
 */
int utest_cnid_uuid_case_keeps_table(struct vol *vol)
{
    struct vol peer_vol;
    struct _cnid_db *peer_db;
    char *flipped = NULL;
    char probe[MAXPATHLEN];
    char resolved[MAXPATHLEN];
    const char *name;
    struct stat st;
    cnid_t id;
    cnid_t did;
    int fd;
    int result = 0;

    if (vol->v_cdb == NULL || vol->v_uuid == NULL
            || vol->v_cnidscheme == NULL
            || strcmp(vol->v_cnidscheme, "sqlite") != 0) {
        return TEST_SKIP;
    }

    if ((flipped = strdup(vol->v_uuid)) == NULL) {
        return 1;
    }

    for (char *c = flipped; *c != '\0'; c++) {
        unsigned char ch = *c;
        *c = (char)(isupper(ch) ? tolower(ch) : toupper(ch));
    }

    /* An all-digit UUID has nothing to flip */
    if (strcmp(flipped, vol->v_uuid) == 0) {
        free(flipped);
        return TEST_SKIP;
    }

    snprintf(probe, sizeof(probe), "%s/cnid_uuidcase_XXXXXX", vol->v_path);

    if ((fd = mkstemp(probe)) < 0) {
        free(flipped);
        return 2;
    }

    if (fstat(fd, &st) != 0) {
        result = 3;
        goto close_probe;
    }

    name = strrchr(probe, '/') + 1;
    id = cnid_add(vol->v_cdb, &st, htonl(2), name, strlen(name), CNID_INVALID);

    if (id == CNID_INVALID) {
        result = 4;
        goto close_probe;
    }

    peer_vol = *vol;
    peer_vol.v_uuid = flipped;
    peer_vol.v_cdb = NULL;
    peer_db = cnid_open(&peer_vol, vol->v_cnidscheme, 0);

    if (peer_db == NULL) {
        result = 5;
        goto delete_id;
    }

    cnid_close(peer_db);
    did = id;

    if (cnid_resolve(vol->v_cdb, &did, resolved, sizeof(resolved)) == NULL
            || strcmp(resolved, name) != 0) {
        result = 6;
    }

delete_id:
    cnid_delete(vol->v_cdb, id);
close_probe:
    close(fd);
    unlink(probe);
    free(flipped);
    return result;
}

/*!
 * @brief Exhausting the CNID space reports CNID_ERR_RESET, not a recycled id
 *
 * The 32-bit ceiling empties the table, so every CNID any session holds now
 * names nothing or, as the table refills, another file. Returning a fresh id
 * as though nothing happened is what the classification exists to prevent.
 */
int utest_cnid_add_depletion_resets(struct vol *vol)
{
    sqlite3 *peer;
    char *uuid = NULL;
    char probe[MAXPATHLEN];
    const char *name;
    struct stat st;
    long long saved_seq;
    cnid_t id;
    int fd;
    int result = 0;
    int depleted = 0;

    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    if ((uuid = uuid_strip_dashes(vol->v_uuid)) == NULL) {
        sqlite3_close(peer);
        return 1;
    }

    if ((saved_seq = cnid_peer_get_seq(peer, uuid)) < 0) {
        /* Without the mark there is no way to put the sequence back */
        result = TEST_SKIP;
        goto exit;
    }

    snprintf(probe, sizeof(probe), "%s/cnid_depleted_XXXXXX", vol->v_path);

    if ((fd = mkstemp(probe)) < 0) {
        result = 1;
        goto exit;
    }

    if (fstat(fd, &st) != 0) {
        result = 2;
        goto close_probe;
    }

    name = strrchr(probe, '/') + 1;
    /* The next AUTOINCREMENT rowid is the last CNID the space can hold */
    cnid_peer_set_seq(peer, uuid, (long long) UINT32_MAX - 1);
    errno = 0;
    /* Past here the add may have emptied the table and marked the volume,
     * whatever it returns, so the cleanup below has to undo that */
    depleted = 1;
    id = cnid_add(vol->v_cdb, &st, htonl(2), name, strlen(name), CNID_INVALID);

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
        result = 3;
        goto close_probe;
    }

    if (CNID_ERRNO() != CNID_ERR_RESET) {
        result = 4;
    } else if (cnid_peer_get_seq(peer, uuid) != CNID_START - 1) {
        /* the next CNID is CNID_START again */
        result = 7;
    }

close_probe:
    close(fd);
    unlink(probe);
exit:

    /* Reaching the ceiling marked the volume depleted, on disk and latched in
     * this connection — left set, every later test and run would have its
     * AppleDouble CNID hints discarded. cnid_wipe() is the path that clears
     * both; it reseeds the sequence, so the saved mark goes back after it. */
    if (depleted && cnid_wipe(vol->v_cdb) != 0) {
        fprintf(stderr, "# utest_cnid_add_depletion_resets: cnid_wipe failed, "
                "volume '%s' left marked depleted\n", vol->v_localname);

        if (result == 0) {
            result = 5;
        }
    }

    cnid_peer_set_seq(peer, uuid, saved_seq);

    /* An unreadable mark says nothing about the cleanup, so only a mark still
     * standing fails */
    if (depleted && cnid_peer_get_depleted(peer, uuid) > 0) {
        fprintf(stderr, "# utest_cnid_add_depletion_resets: volume '%s' still "
                "marked depleted after cleanup\n", vol->v_localname);

        if (result == 0) {
            result = 6;
        }
    }

    free(uuid);
    sqlite3_close(peer);
    return result;
}

/*!
 * @brief The CNID error codes stay distinct and out of the errno range
 *
 * The codes travel in errno and are compared against it, so each must be
 * unique and clear of every system errno value. Their handling diverges
 * sharply: get_id() (etc/afpd/file.c) ends the session on CNID_ERR_DB and
 * fails just the one operation on the rest.
 */
int utest_cnid_error_codes_distinct(void)
{
    static const int codes[] = {
        CNID_ERR_PARAM, CNID_ERR_PATH, CNID_ERR_DB, CNID_ERR_MAX,
        CNID_ERR_CLOSE, CNID_ERR_RESET, CNID_ERR_BUSY, CNID_ERR_CORRUPT,
        CNID_ERR_NOTFOUND,
    };
    const int count = (int)(sizeof(codes) / sizeof(codes[0]));

    for (int i = 0; i < count; i++) {
        /* Above INT_MAX, well clear of any system errno, so a stale errno
         * cannot read as a CNID condition */
        if ((unsigned int)codes[i] < 0x80000000u) {
            return 1;
        }

        for (int j = i + 1; j < count; j++) {
            if (codes[i] == codes[j]) {
                return 2;
            }
        }
    }

    return 0;
}

/*!
 * @brief A not-found answer classifies out of the syscall errno range
 *
 * Callers that switch on raw errno map EPERM to AFPERR_ACCESS (movecwd() in
 * etc/afpd/directory.c), so an absent row answers CNID_ERR_NOTFOUND. The CNID
 * probed here is high in the range and has no row.
 */
int utest_cnid_resolve_notfound_errno(struct vol *vol)
{
    char buf[MAXPATHLEN];
    cnid_t id = htonl(0x00fffff0u);

    if (vol->v_cdb == NULL || vol->v_cnidscheme == NULL
            || strcmp(vol->v_cnidscheme, "sqlite") != 0) {
        return TEST_SKIP;
    }

    errno = 0;

    if (cnid_resolve(vol->v_cdb, &id, buf, sizeof(buf)) != NULL) {
        return 1;
    }

    if (CNID_ERRNO() != CNID_ERR_NOTFOUND) {
        return 2;
    }

    return 0;
}

static char fake_resolve_dot[] = ".";
static char fake_resolve_dotdot[] = "..";
static char *fake_resolve_name;

/*!
 * @brief Backend cnid_resolve that answers fake_resolve_name, a corrupt name
 *        to reject
 */
static char *fake_cnid_resolve(struct _cnid_db *cdb _U_, cnid_t *id,
                               void *buffer _U_, size_t len _U_,
                               uint64_t *dev _U_, uint64_t *ino _U_)
{
    *id = htonl(2);
    return fake_resolve_name;
}

/*!
 * @brief The wrapper's "." and ".." rejection fails like a backend failure
 *
 * cnid_resolve() (libatalk/cnid/cnid.c) refuses either name from the backend
 * as a whole failure: NULL return, *id overwritten with CNID_INVALID in place
 * of the parent DID the backend wrote, and errno set to CNID_ERR_CORRUPT.
 */
int utest_cnid_resolve_dot_names_rejected(void)
{
    char *const names[] = { fake_resolve_dot, fake_resolve_dotdot };
    struct _cnid_db cdb = { 0 };
    char buf[64];
    cdb.cnid_resolve = fake_cnid_resolve;

    for (int i = 0; i < 2; i++) {
        cnid_t id = htonl(1234);
        fake_resolve_name = names[i];
        errno = 0;

        if (cnid_resolve(&cdb, &id, buf, sizeof(buf)) != NULL) {
            return 1;
        }

        if (id != CNID_INVALID) {
            return 2;
        }

        if (CNID_ERRNO() != CNID_ERR_CORRUPT) {
            return 3;
        }
    }

    return 0;
}

/* The searches fake_seeds_find() saw, and what it answers */
static struct {
    int found;              /*!< matches the search has */
    bool fails;             /*!< whether the search fails */
    int runs;               /*!< searches that ran */
    int nseeds;             /*!< seeds the last search took */
    size_t literals;        /*!< literal bytes of its first seed */
    bool narrows;           /*!< what fake_cnid_find_narrows() answers */
} fake_seeds;

/*!
 * @brief Backend cnid_find that answers as fake_seeds says, and notes the
 *        seeds it takes and the literal bytes of the first
 *
 * @param[in]  cdb             unused
 * @param[in]  query           unused
 * @param[in]  seeds           the seeds, or NULL
 * @param[in]  nseeds          number of seeds
 * @param[in]  scope_did       unused
 * @param[in]  cursor          unused
 * @param[out] buffer          receives CNIDs 17 onwards
 * @param[in]  buflen          size of buffer
 * @param[out] more_available  receives whether more matches exist
 * @returns the CNIDs written, or -1 when the search fails
 */
static int fake_seeds_find(struct _cnid_db *cdb _U_,
                           const struct sl_name_query *query _U_,
                           const struct sl_name_pattern *const *seeds,
                           int nseeds, cnid_t scope_did _U_,
                           struct cnid_find_cursor *cursor _U_, void *buffer,
                           size_t buflen, bool *more_available)
{
    cnid_t *cnids = buffer;
    int room = (int)(buflen / sizeof(cnid_t));
    int n = fake_seeds.found < room ? fake_seeds.found : room;
    fake_seeds.runs++;
    fake_seeds.nseeds = seeds != NULL ? nseeds : 0;
    fake_seeds.literals = fake_seeds.nseeds > 0
                          ? sl_name_pattern_literals(seeds[0]) : 0;

    if (fake_seeds.fails) {
        return -1;
    }

    for (int i = 0; i < n; i++) {
        cnids[i] = htonl((uint32_t)(17 + i));
    }

    *more_available = fake_seeds.found > n;
    return n;
}

/*!
 * @brief Backend cnid_find_narrows that answers as fake_seeds says
 *
 * @param[in] cdb   unused
 * @param[in] seed  unused
 * @returns fake_seeds.narrows
 */
static bool fake_cnid_find_narrows(struct _cnid_db *cdb _U_,
                                   const struct sl_name_pattern *seed _U_)
{
    return fake_seeds.narrows;
}

/*!
 * @brief cnid_find() accepts a name of MAXPATHLEN bytes and rejects one more
 *
 * The wrapper's bound is the path-buffer limit; a longer name, or an empty
 * one, is a parameter error that never reaches the backend.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_name_bound(void)
{
    struct _cnid_db cdb = { 0 };
    char name[MAXPATHLEN + 1];
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = false;
    cdb.cnid_find = fake_seeds_find;
    cdb.cnid_find_narrows = fake_cnid_find_narrows;
    memset(&fake_seeds, 0, sizeof(fake_seeds));
    fake_seeds.narrows = true;
    memset(name, 'a', MAXPATHLEN);
    name[MAXPATHLEN] = '\0';
    errno = 0;

    if (cnid_find(&cdb, name, MAXPATHLEN, results, sizeof(results), &more) != 0
            || fake_seeds.literals != MAXPATHLEN) {
        return 1;
    }

    errno = 0;

    if (cnid_find(&cdb, name, MAXPATHLEN + 1, results, sizeof(results),
                  &more) != -1 || fake_seeds.runs != 1) {
        return 2;
    }

    if (CNID_ERRNO() != CNID_ERR_PARAM) {
        return 3;
    }

    errno = 0;

    if (cnid_find(&cdb, name, 0, results, sizeof(results), &more) != -1
            || fake_seeds.runs != 1) {
        return 4;
    }

    if (CNID_ERRNO() != CNID_ERR_PARAM) {
        return 5;
    }

    return 0;
}

/*!
 * @brief A query's seeds reach the backend in one search
 *
 * None go when the backend does not narrow by them, and a failed search leaves
 * more_available false.
 *
 * @returns 0, or the number of the first failed check
 */
int utest_cnid_find_seeds_together(void)
{
    static const char either[] = "kMDItemFSName==\"*alpha*\""
                                 "||kMDItemFSName==\"*beta*\"";
    struct _cnid_db cdb = { 0 };
    cnid_t results[CNID_FIND_MIN_RESULTS];
    struct sl_name_query *q = sl_name_query_parse(either, 0, 8);
    bool more = true;
    int result = 0;
    cdb.cnid_find = fake_seeds_find;
    cdb.cnid_find_narrows = fake_cnid_find_narrows;

    if (q == NULL) {
        return 1;
    }

    memset(&fake_seeds, 0, sizeof(fake_seeds));
    fake_seeds.found = CNID_FIND_MIN_RESULTS + 1;
    fake_seeds.narrows = true;

    if (cnid_find_scoped(&cdb, q, CNID_INVALID, results, sizeof(results),
                         &more) != CNID_FIND_MIN_RESULTS || !more
            || fake_seeds.runs != 1 || fake_seeds.nseeds != 2) {
        result = 2;
    }

    memset(&fake_seeds, 0, sizeof(fake_seeds));
    fake_seeds.found = 3;

    if (result == 0 && (cnid_find_scoped(&cdb, q, CNID_INVALID, results,
                                         sizeof(results), &more) != 3 || more
                        || fake_seeds.runs != 1 || fake_seeds.nseeds != 0)) {
        result = 3;
    }

    memset(&fake_seeds, 0, sizeof(fake_seeds));
    fake_seeds.narrows = true;
    fake_seeds.fails = true;
    more = true;

    if (result == 0 && (cnid_find_scoped(&cdb, q, CNID_INVALID, results,
                                         sizeof(results), &more) != -1
                        || more)) {
        result = 4;
    }

    sl_name_query_free(q);
    return result;
}

/*!
 * @brief 64-bit rows that do not fit a CNID classify as corrupt, not truncate
 *
 * A narrowed rowid names an unrelated live file, to hand out or to delete
 * through, so an out-of-range Id or Did fails as CNID_ERR_CORRUPT.
 */
int utest_cnid_corrupt_row_classified(struct vol *vol)
{
    sqlite3 *peer;
    char *uuid = NULL;
    char *sql = NULL;
    char buf[MAXPATHLEN];
    char name_id[] = "cnid_corrupt_id";
    cnid_t id;
    int result = 0;

    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    if ((uuid = uuid_strip_dashes(vol->v_uuid)) == NULL) {
        sqlite3_close(peer);
        return 1;
    }

    long long saved_seq = cnid_peer_get_seq(peer, uuid);

    /* The row below raises the high-water mark past the CNID range, so it is
     * only planted when the mark can be restored afterwards */
    if (saved_seq < 0) {
        free(uuid);
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    /* Id 2^32 + 17, which narrows to CNID 17, the first valid id */
    if (asprintf(&sql,
                 "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) "
                 "VALUES (4294967313, 'cnid_corrupt_id', 2, 424241, 4242424241)",
                 uuid) == -1) {
        /* asprintf leaves the pointer indeterminate on failure, so it must not
         * reach the free() at the exit label */
        sql = NULL;
        result = 2;
        goto exit;
    }

    if (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK) {
        result = 2;
        goto exit;
    }

    free(sql);
    sql = NULL;
    errno = 0;
    id = cnid_get(vol->v_cdb, htonl(2), name_id, strlen(name_id));

    if (id != CNID_INVALID) {
        result = 3;
        goto exit;
    }

    if (CNID_ERRNO() != CNID_ERR_CORRUPT) {
        result = 4;
        goto exit;
    }

    /* Did too large for a CNID on the resolve read */
    if (asprintf(&sql,
                 "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) "
                 "VALUES (16777001, 'cnid_corrupt_did', 4294967300, 424242, 4242424242)",
                 uuid) == -1) {
        sql = NULL;
        result = 5;
        goto exit;
    }

    if (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK) {
        result = 5;
        goto exit;
    }

    free(sql);
    sql = NULL;
    id = htonl(16777001);
    errno = 0;

    if (cnid_resolve(vol->v_cdb, &id, buf, sizeof(buf)) != NULL) {
        result = 6;
        goto exit;
    }

    if (CNID_ERRNO() != CNID_ERR_CORRUPT) {
        result = 7;
        goto exit;
    }

exit:

    if (sql) {
        free(sql);
    }

    if (asprintf(&sql, "DELETE FROM \"%s\" WHERE Name LIKE 'cnid_corrupt_%%'",
                 uuid) != -1) {
        sqlite3_exec(peer, sql, NULL, NULL, NULL);
        free(sql);
    }

    cnid_peer_set_seq(peer, uuid, saved_seq);
    free(uuid);
    sqlite3_close(peer);
    return result;
}

/*!
 * @brief A search never returns a CNID narrowed out of a 64-bit rowid
 *
 * cnid_find() feeds FPCatSearch, and a client opens what the search reports, so
 * a narrowed Id hands it an unrelated live file. The out-of-range row is left
 * out of the results.
 */
int utest_cnid_find_no_truncated_id(struct vol *vol)
{
    sqlite3 *peer;
    char *uuid = NULL;
    char *sql = NULL;
    char name[] = "cnid_find_trunc";
    cnid_t results[CNID_FIND_MIN_RESULTS];
    bool more = false;
    int count;
    int result = 0;

    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    if ((uuid = uuid_strip_dashes(vol->v_uuid)) == NULL) {
        sqlite3_close(peer);
        return 1;
    }

    long long saved_seq = cnid_peer_get_seq(peer, uuid);

    if (saved_seq < 0) {
        free(uuid);
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    /* Id 2^32 + 4242 narrows to 4242, the id the search must not report for
     * this name */
    if (asprintf(&sql,
                 "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) "
                 "VALUES (4294971538, 'cnid_find_trunc', 2, 434341, 4343434341)",
                 uuid) == -1) {
        sql = NULL;
        result = 2;
        goto exit;
    }

    if (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK) {
        result = 2;
        goto exit;
    }

    free(sql);
    sql = NULL;
    errno = 0;
    count = cnid_find(vol->v_cdb, name, strlen(name), results, sizeof(results),
                      &more);

    if (count < 0) {
        result = 3;
        goto exit;
    }

    for (int i = 0; i < count; i++) {
        if (ntohl(results[i]) == 4242) {
            result = 4;
            goto exit;
        }
    }

exit:

    if (sql) {
        free(sql);
    }

    if (asprintf(&sql, "DELETE FROM \"%s\" WHERE Name = 'cnid_find_trunc'",
                 uuid) != -1) {
        sqlite3_exec(peer, sql, NULL, NULL, NULL);
        free(sql);
    }

    cnid_peer_set_seq(peer, uuid, saved_seq);
    free(uuid);
    sqlite3_close(peer);
    return result;
}

/*!
 * @brief Duplicate-row cleanup never deletes through a truncated rowid
 *
 * Two rows can legitimately satisfy lookup's disjuncts, (Name, Did) and
 * (DevNo, InodeNo), and the surplus one is deleted. A surplus Id that does not
 * fit a CNID narrows onto an unrelated live row, so it is reported as
 * corruption and both rows are left in place.
 */
int utest_cnid_dup_row_no_truncated_delete(struct vol *vol)
{
    sqlite3 *peer;
    char *uuid = NULL;
    char *sql = NULL;
    char name_a[] = "cnid_dup_a";
    struct stat st;
    cnid_t id;
    int result = 0;

    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    if (vol->v_cdb->cnid_db_flags & CNID_FLAG_NODEV) {
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    if ((uuid = uuid_strip_dashes(vol->v_uuid)) == NULL) {
        sqlite3_close(peer);
        return 1;
    }

    long long saved_seq = cnid_peer_get_seq(peer, uuid);

    /* As above: row B's explicit rowid lifts the high-water mark out of the
     * CNID range, so it is only planted when the mark can be restored */
    if (saved_seq < 0) {
        free(uuid);
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    /* A matches lookup by (Name, Did); B matches by (DevNo, InodeNo) with an
     * Id of 2^32 + 99999926, which narrows to C's Id; C matches nothing and is
     * the live bystander a narrowed DELETE reaches */
    if (asprintf(&sql,
                 "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) VALUES "
                 "(99999903, 'cnid_dup_a', 2, 515151, 616161), "
                 "(4394967222, 'cnid_dup_b', 3, 717171, 818181), "
                 "(99999926, 'cnid_dup_c', 5, 919191, 101010)",
                 uuid) == -1) {
        sql = NULL;
        result = 2;
        goto exit;
    }

    if (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK) {
        result = 2;
        goto exit;
    }

    free(sql);
    sql = NULL;
    memset(&st, 0, sizeof(st));
    st.st_dev = 717171;
    st.st_ino = 818181;
    errno = 0;
    id = cnid_lookup(vol->v_cdb, &st, htonl(2), name_a, strlen(name_a));

    if (id != CNID_INVALID) {
        result = 3;
        goto exit;
    }

    /* Which row the cursor returned first is unspecified: the out-of-range
     * surplus classifies as corrupt, a deletable surplus as not-found */
    if (CNID_ERRNO() != CNID_ERR_CORRUPT
            && CNID_ERRNO() != CNID_ERR_NOTFOUND) {
        result = 4;
        goto exit;
    }

    /* The bystander and the out-of-range row itself must both survive */
    sqlite3_stmt *check = NULL;

    if (asprintf(&sql,
                 "SELECT COUNT(*) FROM \"%s\" WHERE Id IN (99999926, 4394967222)",
                 uuid) == -1) {
        sql = NULL;
        result = 6;
        goto exit;
    }

    if (sqlite3_prepare_v2(peer, sql, -1, &check, NULL) != SQLITE_OK) {
        result = 6;
        goto exit;
    }

    if (sqlite3_step(check) != SQLITE_ROW
            || sqlite3_column_int(check, 0) != 2) {
        result = 7;
    }

    sqlite3_finalize(check);
exit:

    if (sql) {
        free(sql);
    }

    if (asprintf(&sql, "DELETE FROM \"%s\" WHERE Name LIKE 'cnid_dup_%%'",
                 uuid) != -1) {
        sqlite3_exec(peer, sql, NULL, NULL, NULL);
        free(sql);
    }

    cnid_peer_set_seq(peer, uuid, saved_seq);
    free(uuid);
    sqlite3_close(peer);
    return result;
}

/*!
 * @brief cnid_lookup() drops by CNID a surplus row with an out-of-range parent
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the lookup answers CNID_ERR_NOTFOUND and the surplus row is
 *          gone, a step number otherwise, or TEST_SKIP without a second
 *          SQLite connection, on a backend that records no device, or where
 *          the volume's CNID sequence cannot be read
 */
int utest_cnid_dup_row_parent_out_of_range(struct vol *vol)
{
    sqlite3 *peer;
    sqlite3_stmt *check = NULL;
    char *uuid = NULL;
    char *sql = NULL;
    char name_a[] = "cnid_dup_pa";
    struct stat st;
    cnid_t id;
    bool planted = false;
    int result = 0;

    if ((peer = cnid_peer_open(vol)) == NULL) {
        return TEST_SKIP;
    }

    if (vol->v_cdb->cnid_db_flags & CNID_FLAG_NODEV) {
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    if ((uuid = uuid_strip_dashes(vol->v_uuid)) == NULL) {
        sqlite3_close(peer);
        return 1;
    }

    long long saved_seq = cnid_peer_get_seq(peer, uuid);

    if (saved_seq < 0) {
        free(uuid);
        sqlite3_close(peer);
        return TEST_SKIP;
    }

    /* A matches the lookup by name and parent, B by device and inode with a
     * parent of 2^32 + 3 */
    if (asprintf(&sql,
                 "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) VALUES "
                 "(99999905, 'cnid_dup_pa', 2, 525252, 626262), "
                 "(99999906, 'cnid_dup_pb', 4294967299, 727272, 828282)",
                 uuid) == -1) {
        sql = NULL;
        result = 2;
        goto exit;
    }

    if (sqlite3_exec(peer, sql, NULL, NULL, NULL) != SQLITE_OK) {
        result = 2;
        goto exit;
    }

    planted = true;
    free(sql);
    sql = NULL;

    /* A comes first: SQLite reads OR terms in order; table scans go by Id */
    if (asprintf(&sql,
                 "SELECT Id,Did,Name,DevNo,InodeNo FROM \"%s\" "
                 "WHERE (Name = 'cnid_dup_pa' AND Did = 2) "
                 "OR (DevNo = 727272 AND InodeNo = 828282)",
                 uuid) == -1) {
        sql = NULL;
        result = 6;
        goto exit;
    }

    if (sqlite3_prepare_v2(peer, sql, -1, &check, NULL) != SQLITE_OK) {
        result = 6;
        goto exit;
    }

    if (sqlite3_step(check) != SQLITE_ROW
            || sqlite3_column_int64(check, 0) != 99999905) {
        sqlite3_finalize(check);
        result = 6;
        goto exit;
    }

    sqlite3_finalize(check);
    free(sql);
    sql = NULL;
    memset(&st, 0, sizeof(st));
    st.st_dev = 727272;
    st.st_ino = 828282;
    errno = 0;
    id = cnid_lookup(vol->v_cdb, &st, htonl(2), name_a, strlen(name_a));

    if (id != CNID_INVALID || CNID_ERRNO() != CNID_ERR_NOTFOUND) {
        result = 3;
        goto exit;
    }

    if (asprintf(&sql, "SELECT COUNT(*) FROM \"%s\" WHERE Id = 99999906",
                 uuid) == -1) {
        sql = NULL;
        result = 4;
        goto exit;
    }

    if (sqlite3_prepare_v2(peer, sql, -1, &check, NULL) != SQLITE_OK) {
        result = 4;
        goto exit;
    }

    if (sqlite3_step(check) != SQLITE_ROW
            || sqlite3_column_int(check, 0) != 0) {
        result = 5;
    }

    sqlite3_finalize(check);
exit:

    if (sql) {
        free(sql);
    }

    if (planted && asprintf(&sql, "DELETE FROM \"%s\" WHERE Id IN "
                                  "(99999905, 99999906)", uuid) != -1) {
        sqlite3_exec(peer, sql, NULL, NULL, NULL);
        free(sql);
    }

    cnid_peer_set_seq(peer, uuid, saved_seq);
    free(uuid);
    sqlite3_close(peer);
    return result;
}

/*!
 * @brief The process's supplementary groups
 *
 * @param[out] ngroups  their number
 *
 * @returns the list, which the caller frees, or NULL
 */
static gid_t *cnid_groups(int *ngroups)
{
    int n = getgroups(0, NULL);
    gid_t *groups = n < 0 ? NULL : malloc((size_t)(n + 1) * sizeof(gid_t));

    if (groups == NULL || (*ngroups = getgroups(n, groups)) < 0) {
        free(groups);
        return NULL;
    }

    return groups;
}

/*!
 * @brief Tell whether the process's supplementary groups are a list taken
 *        before
 *
 * @param[in] groups   the list
 * @param[in] ngroups  its number
 *
 * @returns true for the same groups in the same order
 */
static bool cnid_groups_are(const gid_t *groups, int ngroups)
{
    int n;
    gid_t *now = cnid_groups(&n);
    bool same = now != NULL && n == ngroups
                && memcmp(now, groups, (size_t)n * sizeof(gid_t)) == 0;
    free(now);
    return same;
}

/*!
 * @brief cnid_delete_row() deletes only while parent, name, dev and ino match
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when calls that each change one of the four keep the row and
 *          answer 0, the call with the row's own removes it and answers 1,
 *          and one more answers 0
 */
int utest_cnid_delete_row_conditional(struct vol *vol)
{
    static char name[] = "cnid_delete_row";
    static char other[] = "cnid_delete_rox";
    char path[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    /* a parent the row does not record */
    const cnid_t elsewhere = htonl(ntohl(DIRDID_ROOT) + 1);
    const size_t len = strlen(name);
    cnid_t id = CNID_INVALID;
    cnid_t probe;
    uint64_t dev;
    uint64_t ino;
    int kept[4] = { -1, -1, -1, -1 };
    bool row_kept = false;
    int gone = -1;
    int again = -1;
    int ret = -1;
    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);

    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name, strlen(name),
                              CNID_INVALID)) == CNID_INVALID) {
        goto out;
    }

    dev = cnid_row_dev(vol->v_cdb, &st);
    ino = (uint64_t)st.st_ino;
    kept[0] = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev,
                              ino + 1);
    kept[1] = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev + 1,
                              ino);
    kept[2] = cnid_delete_row(vol->v_cdb, id, elsewhere, name, len, dev, ino);
    kept[3] = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, other, len, dev,
                              ino);
    probe = id;
    row_kept = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;
    gone = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino);
    again = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino);

    if (kept[0] == 0 && kept[1] == 0 && kept[2] == 0 && kept[3] == 0
            && row_kept && gone == 1 && again == 0) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_delete_row: another inode %d, device %d, "
                        "parent %d, name %d, the row %s, its own %d, once "
                        "more %d\n", kept[0], kept[1], kept[2], kept[3],
                row_kept ? "kept" : "gone", gone, again);
    }

out:

    if (id != CNID_INVALID && gone != 1) {
        cnid_delete(vol->v_cdb, id);
    }

    unlink(path);
    return ret;
}

/*!
 * @brief cnid_update_row() rewrites only while parent, name, dev and ino match
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when calls that each change one of the four keep the row and
 *          the other row and answer 0, the call with the row's own answers 1,
 *          the row then records the stat and the other row is gone, and one
 *          more answers 0
 */
int utest_cnid_update_row_conditional(struct vol *vol)
{
    static char name[] = "cnid_update_row";
    static char other[] = "cnid_update_rox";
    static char held[] = "cnid_update_held";
    char path[MAXPATHLEN + 1];
    char hpath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    struct stat hst;
    /* a parent the row does not record */
    const cnid_t elsewhere = htonl(ntohl(DIRDID_ROOT) + 1);
    const size_t len = strlen(name);
    cnid_t id = CNID_INVALID;
    cnid_t hid = CNID_INVALID;
    cnid_t probe;
    uint64_t dev;
    uint64_t ino;
    uint64_t now_dev = 0;
    uint64_t now_ino = 0;
    int kept[4] = { -1, -1, -1, -1 };
    bool other_kept = false;
    bool holds = false;
    int changed = -1;
    int again = -1;
    int ret = -1;
    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(hpath, sizeof(hpath), "%s/%s", vol->v_path, held);

    /* a file's row, and another's with the identity the first row takes */
    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name, len,
                              CNID_INVALID)) == CNID_INVALID
            || create_disk_file(hpath) != 0 || stat(hpath, &hst) != 0
            || (hid = cnid_add(vol->v_cdb, &hst, DIRDID_ROOT, held,
                               strlen(held), CNID_INVALID)) == CNID_INVALID) {
        goto out;
    }

    dev = cnid_row_dev(vol->v_cdb, &st);
    ino = (uint64_t)st.st_ino;
    kept[0] = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev,
                              ino + 1, &hst, NULL, NULL);
    kept[1] = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev + 1,
                              ino, &hst, NULL, NULL);
    kept[2] = cnid_update_row(vol->v_cdb, id, elsewhere, name, len, dev, ino,
                              &hst, NULL, NULL);
    kept[3] = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, other, len, dev,
                              ino, &hst, NULL, NULL);
    probe = hid;
    other_kept = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino,
                              &hst, NULL, NULL);
    again = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino,
                            &hst, NULL, NULL);
    probe = id;
    holds = cnid_resolve_row(vol->v_cdb, &probe, buf, sizeof(buf), &now_dev,
                             &now_ino) != NULL
            && cnid_row_holds(vol->v_cdb, now_dev, now_ino, &hst);
    probe = hid;

    if (kept[0] == 0 && kept[1] == 0 && kept[2] == 0 && kept[3] == 0
            && other_kept && changed == 1 && again == 0 && holds
            && cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) == NULL
            && CNID_ERRNO() == CNID_ERR_NOTFOUND) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_update_row: another inode %d, device %d, "
                        "parent %d, name %d, the other row %s, its own %d, "
                        "once more %d, the row %s\n",
                kept[0], kept[1], kept[2], kept[3],
                other_kept ? "kept" : "gone", changed, again,
                holds ? "moved" : "unmoved");
    }

out:

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    if (hid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, hid);
    }

    unlink(path);
    unlink(hpath);
    return ret;
}

/* the statement run_hook_sql() runs, whether the hook ran, and whether the
 * statement did */
static const char *hook_sql;
static int hook_fired;
static int hook_ran;

/*!
 * @brief Run hook_sql on the backend's connection ahead of its statement
 */
static void run_hook_sql(void *con)
{
    hook_fired = 1;
    hook_ran = fi.sql.exec(con, hook_sql) == 0;
}

/*!
 * @brief cnid_update_row() of a row moved before its hold keeps the other row
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the call answers 0, the other row stays and the row is
 *          where the other session moved it, 1 otherwise, -1 when the
 *          fixture failed, or TEST_SKIP without the fault-injection shim
 */
int utest_cnid_update_row_moved_keeps_other(struct vol *vol)
{
    static char name[] = "cnid_update_rbk";
    static char held[] = "cnid_update_rbh";
    static char moved[] = "cnid_update_rbm";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    char path[MAXPATHLEN + 1];
    char hpath[MAXPATHLEN + 1];
    const char *quote = mysql ? "`" : "\"";
    char buf[CNID_MAX_PATH_LEN];
    char *uuid = NULL;
    char *sql = NULL;
    const char *now = NULL;
    struct stat st;
    struct stat hst;
    cnid_t id = CNID_INVALID;
    cnid_t hid = CNID_INVALID;
    cnid_t probe;
    bool held_kept = false;
    int changed = -1;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(hpath, sizeof(hpath), "%s/%s", vol->v_path, held);
    fault_inject_reset();

    /* the row, and another file's row with the identity the row is to take */
    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name,
                              strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(hpath) != 0 || stat(hpath, &hst) != 0
            || (hid = cnid_add(vol->v_cdb, &hst, DIRDID_ROOT, held,
                               strlen(held), CNID_INVALID)) == CNID_INVALID
            || (uuid = uuid_strip_dashes(vol->v_uuid)) == NULL
            || asprintf(&sql,
                        "UPDATE %s%s%s SET Name = '%s' WHERE Id = %" PRIu32,
                        quote, uuid, quote, moved, ntohl(id)) == -1) {
        sql = NULL;
        goto out;
    }

    /* the move lands ahead of SQLite's BEGIN and of InnoDB's row lock, which
     * the check's FOR UPDATE takes */
    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = mysql ? "SELECT Id FROM" : "BEGIN";
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, strlen(name),
                              cnid_row_dev(vol->v_cdb, &st),
                              (uint64_t)st.st_ino, &hst, NULL, NULL);
    fault_inject_reset();
    probe = hid;
    held_kept = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;
    probe = id;
    now = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf));

    if (hook_ran && changed == 0 && held_kept && now != NULL
            && strcmp(now, moved) == 0) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_update_row, its row moved before the hold: %d, "
                        "the move %s, the other row %s, the row at %s\n",
                changed,
                !hook_fired ? "never ran" : hook_ran ? "ran" : "failed",
                held_kept ? "kept" : "gone", now != NULL ? now : "no name");
        ret = 1;
    }

out:
    fault_inject_reset();
    free(sql);
    free(uuid);

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    if (hid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, hid);
    }

    unlink(path);
    unlink(hpath);
    return ret;
}

/* the handle and the other row's CNID that replace_reads_other_row() reads,
 * and whether it found the row */
static struct _cnid_db *replace_cdb;
static cnid_t replace_other;
static int replace_read;

/*!
 * @brief A replace that reads another row through the update's own handle
 *
 * @returns 0
 */
static int replace_reads_other_row(void *arg _U_)
{
    char buf[CNID_MAX_PATH_LEN];
    cnid_t probe = replace_other;
    replace_read = cnid_resolve(replace_cdb, &probe, buf, sizeof(buf)) != NULL;
    return 0;
}

/*!
 * @brief cnid_update_row() whose replace reads another row changes only its own
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the call answers 1, the row records the stat and the other
 *          row its own file, 1 otherwise, or -1 when the fixture failed
 */
int utest_cnid_update_row_replace_calls(struct vol *vol)
{
    static char name[] = "cnid_update_rpl";
    static char other[] = "cnid_update_rpo";
    static char repl[] = "cnid_update_rpr";
    char path[MAXPATHLEN + 1];
    char opath[MAXPATHLEN + 1];
    char rpath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    struct stat ost;
    struct stat rst;
    cnid_t id = CNID_INVALID;
    cnid_t oid = CNID_INVALID;
    cnid_t probe;
    uint64_t now_dev = 0;
    uint64_t now_ino = 0;
    bool holds = false;
    bool other_kept = false;
    int changed = -1;
    int ret = -1;
    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(opath, sizeof(opath), "%s/%s", vol->v_path, other);
    snprintf(rpath, sizeof(rpath), "%s/%s", vol->v_path, repl);

    /* the row, another file's row, and the stat the row is to take */
    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name,
                              strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(opath) != 0 || stat(opath, &ost) != 0
            || (oid = cnid_add(vol->v_cdb, &ost, DIRDID_ROOT, other,
                               strlen(other), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(rpath) != 0 || stat(rpath, &rst) != 0) {
        goto out;
    }

    replace_cdb = vol->v_cdb;
    replace_other = oid;
    replace_read = 0;
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, strlen(name),
                              cnid_row_dev(vol->v_cdb, &st),
                              (uint64_t)st.st_ino, &rst,
                              replace_reads_other_row, NULL);
    probe = id;
    holds = cnid_resolve_row(vol->v_cdb, &probe, buf, sizeof(buf), &now_dev,
                             &now_ino) != NULL
            && cnid_row_holds(vol->v_cdb, now_dev, now_ino, &rst);
    probe = oid;
    other_kept = cnid_resolve_row(vol->v_cdb, &probe, buf, sizeof(buf),
                                  &now_dev, &now_ino) != NULL
                 && cnid_row_holds(vol->v_cdb, now_dev, now_ino, &ost);

    if (changed == 1 && replace_read && holds && other_kept) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_update_row whose replace read another row: %d, "
                        "the read %s, the row %s, the other row %s\n", changed,
                replace_read ? "found it" : "failed",
                holds ? "changed" : "unchanged",
                other_kept ? "kept" : "changed");
        ret = 1;
    }

out:

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    if (oid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, oid);
    }

    unlink(path);
    unlink(opath);
    unlink(rpath);
    return ret;
}

/* Has the server end the session once it idles for a second, and marks it */
#define CNID_MYSQL_DROP_SQL "SET SESSION wait_timeout = 1, @fi_drop = 1"
/* Runs only on a session other than the marked one, whose mark gives the
 * subquery a second row; SET reports that error, which MariaDB's DO drops */
#define CNID_MYSQL_RENEWED_SQL \
    "SET @fi_seen = (SELECT 1 UNION ALL SELECT 2 FROM DUAL WHERE " \
    "@fi_drop IS NOT NULL)"

/*!
 * @brief Run a statement on a volume's MySQL connection ahead of a stamp read
 *
 * @param[in] vol  the harness's open volume
 * @param[in] sql  the statement
 * @returns 1 when the statement ran, 0 when it failed, or -1 when the shim
 *          reached no stamp read
 */
static int reconnect_step(struct vol *vol, const char *sql)
{
    char stamp[sizeof(vol->v_stamp)];
    fault_inject_reset();
    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = "SELECT Stamp";
    (void)cnid_getstamp(vol->v_cdb, stamp, sizeof(stamp));
    fault_inject_reset();
    return hook_fired ? hook_ran : -1;
}

/*!
 * @brief cnid_update_row() on a connection the server dropped reconnects
 *
 * A session variable set before the drop tells the new session from the
 * old one.
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the call answers 1, the row records the stat and the
 *          connection is a new session, 1 otherwise, -1 when the fixture
 *          failed, or TEST_SKIP on a backend other than MySQL or without the
 *          fault-injection shim
 */
int utest_cnid_update_row_after_reconnect(struct vol *vol)
{
    static char name[] = "cnid_update_rcn";
    static char other[] = "cnid_update_rco";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    char path[MAXPATHLEN + 1];
    char opath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    struct stat ost;
    cnid_t id = CNID_INVALID;
    cnid_t probe;
    uint64_t now_dev = 0;
    uint64_t now_ino = 0;
    bool holds = false;
    int dropping = -1;
    int renewed = -1;
    int changed = -1;
    int ret = -1;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(opath, sizeof(opath), "%s/%s", vol->v_path, other);

    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name,
                              strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(opath) != 0 || stat(opath, &ost) != 0) {
        goto out;
    }

    if ((dropping = reconnect_step(vol, CNID_MYSQL_DROP_SQL)) != 1) {
        goto out;
    }

    sleep(2);
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, strlen(name),
                              cnid_row_dev(vol->v_cdb, &st),
                              (uint64_t)st.st_ino, &ost, NULL, NULL);
    renewed = reconnect_step(vol, CNID_MYSQL_RENEWED_SQL);
    probe = id;
    holds = cnid_resolve_row(vol->v_cdb, &probe, buf, sizeof(buf), &now_dev,
                             &now_ino) != NULL
            && cnid_row_holds(vol->v_cdb, now_dev, now_ino, &ost);

    if (changed == 1 && holds && renewed == 1) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_update_row after a dropped connection: %d, the "
                        "row %s, the session %s\n", changed,
                holds ? "changed" : "unchanged",
                renewed == 1 ? "new" : renewed == 0 ? "the old one"
                : "unread");
        ret = 1;
    }

out:

    /* a session the server kept keeps its timeout */
    if (dropping == 1 && renewed != 1) {
        (void)reconnect_step(vol, "SET SESSION wait_timeout = DEFAULT");
    }

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    unlink(path);
    unlink(opath);
    return ret;
}

/*!
 * @brief A lookup on a dropped MySQL session finds its row, after a folder
 *        search that answers on that session, or first
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0, the failed round (1 after a search, 2 lookup first), -1 for a
 *          fixture failure, or TEST_SKIP without MySQL or the shim
 */
int utest_cnid_mysql_lookup_after_drop(struct vol *vol)
{
    static char folder_name[] = "drop folder";
    static char name[] = "drop needle.txt";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    cnid_t results[CNID_FIND_MIN_RESULTS];
    cnid_t folder = CNID_INVALID;
    cnid_t id = CNID_INVALID;
    bool more = false;
    int dropping = -1;
    int renewed = -1;
    int ret = -1;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if ((folder = cnid_add_dir(vol->v_cdb, DIRDID_ROOT, folder_name, 320))
            == CNID_INVALID
            || (id = cnid_add_in(vol->v_cdb, folder, name, 321))
            == CNID_INVALID) {
        goto out;
    }

    for (int round = 1; round <= 2; round++) {
        int found = -2;
        cnid_t got;

        if ((dropping = reconnect_step(vol, CNID_MYSQL_DROP_SQL)) != 1) {
            goto out;
        }

        sleep(2);

        if (round == 1) {
            found = cnid_scoped_find(vol->v_cdb, CNID_NEEDLE_QUERY, folder,
                                     results, &more);
        }

        got = cnid_get(vol->v_cdb, folder, name, strlen(name));
        renewed = reconnect_step(vol, CNID_MYSQL_RENEWED_SQL);

        if (got != id || renewed != 1
                || (round == 1 && (found != 1 || results[0] != id || more))) {
            fprintf(stderr, "a lookup on a dropped MySQL session, round %d: "
                            "%u for the row's %u, the search %d, the session "
                            "%s\n", round, ntohl(got), ntohl(id), found,
                    renewed == 1 ? "new" : renewed == 0 ? "the old one"
                    : "unread");
            ret = round;
            goto out;
        }
    }

    ret = 0;
out:

    /* a session the server kept keeps its timeout */
    if (dropping == 1 && renewed != 1) {
        (void)reconnect_step(vol, "SET SESSION wait_timeout = DEFAULT");
    }

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    if (folder != CNID_INVALID) {
        cnid_delete(vol->v_cdb, folder);
    }

    return ret;
}

/* Marks the row of the given table and CNID as a folder's */
#define CNID_MYSQL_FLAG_SQL "UPDATE `%s` SET IsDir = 1 WHERE Id = %" PRIu32
/* Fails unless the row of the given table and CNID holds folder flag `flag`:
 * a second row of the subquery fails the SET */
#define CNID_MYSQL_ISDIR_SQL(flag) \
    "SET @fi_isdir = (SELECT 1 UNION ALL SELECT 2 FROM DUAL WHERE COALESCE(" \
    "(SELECT IsDir FROM `%s` WHERE Id = %" PRIu32 "), -1) <> " #flag ")"

/*!
 * @brief Run one of this file's SQL templates on a MySQL volume's
 *        connection, given a volume's table and a CNID
 *
 * @param[in] vol   the harness's open volume
 * @param[in] uuid  the UUID of the volume whose table the SQL names
 * @param[in] fmt   the SQL, the table its first conversion and the CNID its
 *                  second, if it names one
 * @param[in] id    the CNID
 * @returns as reconnect_step(), or -1 when the SQL cannot be built
 */
static int cnid_mysql_table_step(struct vol *vol, const char *uuid,
                                 const char *fmt, cnid_t id)
{
    char *table = uuid_strip_dashes(uuid);
    char *sql = NULL;
    int ran = -1;

    if (table != NULL && asprintf(&sql, fmt, table, ntohl(id)) >= 0) { //NOSONAR c:S5281: fmt is one of this file's SQL templates
        ran = reconnect_step(vol, sql);
        free(sql);
    }

    free(table);
    return ran;
}

/*!
 * @brief cnid_add() of a file in the volume's root, @p sql run ahead of its
 *        first statement that starts with @p verb, the table and @p tail
 *
 * @param[in] vol   the harness's open volume
 * @param[in] ino   inode of the file
 * @param[in] name  its name
 * @param[in] verb  the statement's start, up to the table
 * @param[in] tail  what follows the table
 * @param[in] sql   what runs ahead of it
 * @param[in] fail  whether that statement then fails unrun
 * @returns the add's answer; hook_fired tells whether such a statement ran
 */
static cnid_t cnid_mysql_add_armed(struct vol *vol, ino_t ino,
                                   const char *name, const char *verb,
                                   const char *tail, const char *sql,
                                   int fail)
{
    char *table = uuid_strip_dashes(vol->v_uuid);
    char prefix[128];
    cnid_t got;

    if (table == NULL) {
        return CNID_INVALID;
    }

    snprintf(prefix, sizeof(prefix), "%s`%s`%s", verb, table, tail);
    free(table);
    fault_inject_reset();
    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = prefix;
    fi.sql.fail = fail;
    got = cnid_add_in(vol->v_cdb, DIRDID_ROOT, name, ino);
    fault_inject_reset();
    return got;
}

/*!
 * @brief A file's lookup clears its row's folder flag without an insert,
 *        answers while that update fails, and the next lookup clears it
 *
 * @param[in] vol   the harness's open volume
 * @param[in] ino   inode of the file
 * @param[in] name  its name in the volume's root
 * @param[in] id    the CNID its row holds
 * @returns 0, or the number of the first failed check, from 5
 */
static int cnid_mysql_flag_repairs(struct vol *vol, ino_t ino,
                                   const char *name, cnid_t id)
{
    /* every insert into the table starts so, with or without an Id */
    if (cnid_mysql_add_armed(vol, ino, name, "INSERT INTO ", " (", "DO 0", 0)
            != id || hook_fired
            || cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_ISDIR_SQL(0),
                                     id) != 1) {
        return 5;
    }

    if (cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_FLAG_SQL, id) != 1
            || cnid_mysql_add_armed(vol, ino, name, "UPDATE ", " SET IsDir=",
                                    "DO 0", 1) != id
            || cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_ISDIR_SQL(1),
                                     id) != 1) {
        return 6;
    }

    if (cnid_add_in(vol->v_cdb, DIRDID_ROOT, name, ino) != id
            || cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_ISDIR_SQL(0),
                                     id) != 1) {
        return 7;
    }

    return 0;
}

/*!
 * @brief A MySQL folder flag holds 1 for a directory and 0 for a file, on a
 *        row a directory takes over from a file and the file takes back
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0, the number of the first failed check, -1 for a fixture
 *          failure, or TEST_SKIP without MySQL or the fault-injection shim
 */
int utest_cnid_mysql_isdir(struct vol *vol)
{
    static char dir_name[] = "isdir folder";
    static char file_name[] = "isdir file";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    cnid_t dir = CNID_INVALID;
    cnid_t file = CNID_INVALID;
    int ret = -1;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if ((dir = cnid_add_dir(vol->v_cdb, DIRDID_ROOT, dir_name, 340))
            == CNID_INVALID
            || (file = cnid_add_in(vol->v_cdb, DIRDID_ROOT, file_name, 341))
            == CNID_INVALID) {
        goto out;
    }

    if (cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_ISDIR_SQL(1), dir)
            != 1) {
        ret = 1;
    } else if (cnid_mysql_table_step(vol, vol->v_uuid, CNID_MYSQL_ISDIR_SQL(0),
                                     file) != 1) {
        ret = 2;
    } else {
        /* a directory of the file's name and inode, which its lookup finds */
        if (cnid_add_dir(vol->v_cdb, DIRDID_ROOT, file_name, 341) != file) {
            ret = 3;
        } else if (cnid_mysql_table_step(vol, vol->v_uuid,
                                         CNID_MYSQL_ISDIR_SQL(1), file) != 1) {
            ret = 4;
        } else {
            ret = cnid_mysql_flag_repairs(vol, 341, file_name, file);
        }
    }

out:

    if (dir != CNID_INVALID) {
        cnid_delete(vol->v_cdb, dir);
    }

    if (file != CNID_INVALID) {
        cnid_delete(vol->v_cdb, file);
    }

    return ret;
}

/* Drops the folder flag and keys DirKids and IdFolded of the given table */
#define CNID_MYSQL_NO_FLAG_SQL \
    "ALTER TABLE `%s` DROP KEY IdFolded, DROP KEY DirKids, DROP COLUMN IsDir"

/*!
 * @brief Set up a scratch volume whose table goes to the harness volume's
 *        MySQL server
 *
 * Its path is its own: an open drops another volume's table at its path.
 *
 * @param[in]  vol        the harness's open volume
 * @param[out] s          the scratch volume
 * @param[in]  tag        a name for its directory
 * @param[in]  localname  the volume's name
 * @param[in]  uuid       its UUID, which names its table
 * @returns 0, or -1 when the directory cannot be made
 */
static int cnid_mysql_scratch_setup(const struct vol *vol,
                                    struct cnid_scratch *s, const char *tag,
                                    char *localname, const char *uuid)
{
    if (cnid_scratch_setup(s, tag, localname, uuid) != 0) {
        return -1;
    }

    s->vol.v_obj = vol->v_obj;
    s->vol.v_volcharset = vol->v_volcharset;
    return 0;
}

/*!
 * @brief Remove a scratch volume's MySQL table, its volumes row and its
 *        directories
 *
 * @param[in] vol  the harness's open volume
 * @param[in] s    the scratch volume
 */
static void cnid_mysql_scratch_cleanup(struct vol *vol,
                                       const struct cnid_scratch *s)
{
    char desktop[MAXPATHLEN];
    (void)cnid_mysql_table_step(vol, s->vol.v_uuid,
                                "DROP TABLE IF EXISTS `%s`", CNID_INVALID);
    (void)cnid_mysql_table_step(vol, s->vol.v_uuid,
                                "DELETE FROM volumes WHERE VolUUID = '%s'",
                                CNID_INVALID);
    snprintf(desktop, sizeof(desktop), "%sCNID/%s", _PATH_STATEDIR,
             s->vol.v_localname);
    rmdir(desktop);
    cnid_scratch_cleanup(s);
}

/*!
 * @brief A MySQL open logs the rebuild command for a table other than this
 *        netatalk creates, and none after a wipe
 *
 * @param[in] vol  the harness's open volume, on the server of the scratch
 *                 volume's table
 *
 * @returns 0, the number of the first failed check, -1 for a fixture
 *          failure, or TEST_SKIP without MySQL or the fault-injection shim
 */
int utest_cnid_mysql_schema_check(struct vol *vol)
{
    static char scheme[] = "mysql";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    struct cnid_scratch s;
    struct _cnid_db *cdb;
    char logpath[64];
    char command[2 * MAXPATHLEN + 64];
    int result = 0;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (vol->v_obj == NULL || vol->v_obj->options.configfile == NULL
            || cnid_mysql_scratch_setup(vol, &s, "myschema", "myschemavol",
                                        "0F0F0F0F-1111-2222-3333-ACACACACACAC")
            != 0) {
        return -1;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        cnid_scratch_cleanup(&s);
        return -1;
    }

    snprintf(command, sizeof(command),
             ". Run: dbd -f -F '%s' '%s'",
             vol->v_obj->options.configfile, s.base);
    setuplog("default:info", logpath, true);

    if (cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS) != 0) {
        result = 1;
    } else if (cnid_mysql_table_step(vol, s.vol.v_uuid,
                                     CNID_MYSQL_NO_FLAG_SQL, CNID_INVALID) != 1
               || cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS
                                   "missing column IsDir ") != 1
               || conf_log_contains(logpath, command) != 1) {
        result = 2;
    } else if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
        result = 3;
    } else {
        result = cnid_wipe(cdb) != 0 ? 3 : 0;
        cnid_close(cdb);
    }

    if (result == 0
            && cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS) != 0) {
        result = 4;
    } else if (result == 0
               && (cnid_mysql_table_step(vol, s.vol.v_uuid, "ALTER TABLE `%s` "
                                         "MODIFY Name VARCHAR(200) NOT NULL",
                                         CNID_INVALID) != 1
                   || cnid_open_logged(&s, scheme, logpath, CNID_SCHEMA_DIFFERS
                                       "unexpected column Name varchar(200)")
                   != 1)) {
        result = 5;
    }

    setuplog("default:note", "/dev/stderr", true);
    unlink(logpath);
    cnid_mysql_scratch_cleanup(vol, &s);
    return result;
}

/*!
 * @brief Run hook_sql, then idle past a one-second session timeout
 *
 * @param[in] con  the connection
 */
static void run_hook_sql_idle(void *con)
{
    run_hook_sql(con);
    sleep(2);
}

/*!
 * @brief A MySQL folder search whose session the server drops ahead of the
 *        folder listing
 *
 * @param[in] svol    the scratch volume whose table it reads
 * @param[in] cdb     its CNID database
 * @param[in] folder  the search's folder
 * @param[in] needle  the search's only match
 * @returns true when the search answered the needle on a new session
 */
static bool cnid_mysql_find_dropped(struct vol *svol, struct _cnid_db *cdb,
                                    cnid_t folder, cnid_t *needle)
{
    struct _cnid_db *was = svol->v_cdb;
    char *table = uuid_strip_dashes(svol->v_uuid);
    char prefix[96];
    bool found;

    if (table == NULL) {
        return false;
    }

    snprintf(prefix, sizeof(prefix),
             "SELECT Id FROM `%s` WHERE IsDir = 1 AND Did IN (", table);
    free(table);
    fault_inject_reset();
    hook_sql = CNID_MYSQL_DROP_SQL;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql_idle;
    fi.sql.prefix = prefix;
    found = cnid_scoped_is(cdb, CNID_NEEDLE_QUERY, folder, needle, 1, false)
            && hook_ran;
    fault_inject_reset();
    svol->v_cdb = cdb;
    found = found && reconnect_step(svol, CNID_MYSQL_RENEWED_SQL) == 1;
    svol->v_cdb = was;
    return found;
}

/*!
 * @brief A MySQL folder search lists the folders at its first batch alone
 *
 * @param[in] svol  the scratch volume whose table it reads
 * @param[in] cdb   its CNID database
 * @param[in] f     cnid_scoped_fixture()'s folders
 * @returns true when the second batch sends no listing and a new search does
 */
static bool cnid_mysql_lists_once(const struct vol *svol, struct _cnid_db *cdb,
                                  const struct cnid_scoped_set *f)
{
    struct sl_name_query *query = sl_name_query_parse(CNID_REPORT_QUERY, 0, 8);
    struct cnid_find_cursor *cursor = NULL;
    char *table = uuid_strip_dashes(svol->v_uuid);
    cnid_t batch[CNID_FIND_MIN_RESULTS];
    char prefix[96];
    bool more = false;
    bool once = false;

    if (query != NULL && table != NULL
            && cnid_find_next(cdb, query, f->folder, &cursor, batch,
                              sizeof(batch), &more) == CNID_FIND_MIN_RESULTS
            && more) {
        snprintf(prefix, sizeof(prefix),
                 "SELECT Id FROM `%s` WHERE IsDir = 1 AND Did IN (", table);
        fault_inject_reset();
        hook_sql = "DO 0";
        hook_fired = 0;
        fi.sql.hook = run_hook_sql;
        fi.sql.prefix = prefix;
        once = cnid_find_next(cdb, query, f->folder, &cursor, batch,
                              sizeof(batch), &more) == 7 && !hook_fired
               && cnid_find_scoped(cdb, query, f->folder, batch, sizeof(batch),
                                   &more) == CNID_FIND_MIN_RESULTS
               && hook_fired;
        fault_inject_reset();
    }

    cnid_find_end(cursor);
    sl_name_query_free(query);
    free(table);
    return once;
}

/* The layouts a MySQL folder search meets in turn, given the table: without
 * key IdFolded, without the folder flag, and without the folded names */
static const char *const cnid_mysql_layouts[] = {
    "ALTER TABLE `%s` DROP KEY IdFolded",
    "ALTER TABLE `%s` DROP KEY DirKids, DROP COLUMN IsDir",
    "ALTER TABLE `%s` DROP COLUMN Folded1"
};

/*!
 * @brief A MySQL folder search answers the folder's matches on every table
 *        layout, in batches that list the folders once, past a level of 1000
 *        folders and after a dropped session
 *
 * Rows without a folded name and a folder row whose Id no CNID holds join
 * the fixture.
 *
 * @param[in] vol  the harness's open volume, on the server of the scratch
 *                 volume's table
 *
 * @returns 0, the failed check as 10 times the layout plus the check, -1 for
 *          a fixture failure, or TEST_SKIP without MySQL or the shim
 */
int utest_cnid_mysql_find_scoped(struct vol *vol)
{
    static char scheme[] = "mysql";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    struct cnid_scratch s;
    struct _cnid_db *cdb = NULL;
    struct cnid_scoped_set f = {0};
    char name[32];
    char sql[192];
    cnid_t needle = CNID_INVALID;
    cnid_t dir = CNID_INVALID;
    int result = 0;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (vol->v_obj == NULL
            || cnid_mysql_scratch_setup(vol, &s, "myfind", "myfindvol",
                                        "0F0F0F0F-1111-2222-3333-ADADADADADAD")
            != 0) {
        return -1;
    }

    if ((cdb = cnid_open(&s.vol, scheme, 0)) == NULL
            || cnid_scoped_fixture(cdb, &f) != 0) {
        result = -1;
    }

    for (int i = 0; result == 0 && i < 1000; i++) {
        snprintf(name, sizeof(name), "dir %04d", i);

        if ((dir = cnid_add_dir(cdb, f.folder, name, 20000 + (ino_t)i))
                == CNID_INVALID) {
            result = -1;
        }
    }

    /* the wrapped folder's Id holds the other folder's in its low 32 bits */
    snprintf(sql, sizeof(sql),
             "INSERT INTO `%%s` (Id, Name, Did, DevNo, InodeNo, IsDir) VALUES "
             "(4294967296 + %" PRIu32 ", 'wrapped', %" PRIu32 ", 4242, 22000, "
             "1)", ntohl(f.other), ntohl(f.folder));

    /* the needle's folder lists only from the level's second IN list */
    if (result == 0
            && ((dir = cnid_add_dir(cdb, dir, "inner", 21001)) == CNID_INVALID
                || (needle = cnid_add_in(cdb, dir, "needle deep.txt", 21000))
                == CNID_INVALID
                || cnid_mysql_table_step(vol, s.vol.v_uuid, sql,
                                         CNID_INVALID) != 1
                || cnid_mysql_table_step(vol, s.vol.v_uuid, "UPDATE `%s` SET "
                                         "Folded1 = NULL WHERE Name LIKE "
                                         "'summary%%'", CNID_INVALID) != 1)) {
        result = -1;
    }

    for (int layout = 0; result == 0 && layout <= 3; layout++) {
        if (layout > 0) {
            cnid_close(cdb);
            cdb = NULL;

            if (cnid_mysql_table_step(vol, s.vol.v_uuid,
                                      cnid_mysql_layouts[layout - 1],
                                      CNID_INVALID) != 1
                    || (cdb = cnid_open(&s.vol, scheme, 0)) == NULL) {
                result = -1;
                break;
            }
        }

        if ((result = cnid_scoped_checks(cdb, &f)) != 0) {
            result += 10 * layout;
        } else if (!cnid_scoped_is(cdb, CNID_NEEDLE_QUERY, f.folder, &needle,
                                   1, false)) {
            result = 10 * layout + 7;
        } else if (layout == 0
                   && !cnid_mysql_find_dropped(&s.vol, cdb, f.folder,
                                               &needle)) {
            result = 8;
        } else if (layout == 0 && !cnid_mysql_lists_once(&s.vol, cdb, &f)) {
            result = 9;
        }
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    cnid_mysql_scratch_cleanup(vol, &s);
    return result;
}

/*!
 * @brief A MySQL open that fails after its connect closes the connection
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the open answers NULL and its session has ended, 1
 *          otherwise, or TEST_SKIP on a backend other than MySQL or without
 *          the fault-injection shim
 */
int utest_cnid_mysql_failed_open_closes(struct vol *vol)
{
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    const struct timespec tick = { .tv_nsec = 100 * 1000 * 1000 };
    struct _cnid_db *cdb;
    int locked;
    int same = 0;
    int ret;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    /* the open's session takes a named lock, which only its end releases */
    fault_inject_reset();
    hook_sql = "DO GET_LOCK('fi_failed_open', 0)";
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = "SELECT @@character_set_results";
    fi.sql.fail = 1;
    cdb = cnid_open(vol, "mysql", 0);
    locked = hook_ran;
    fault_inject_reset();

    /* the SET fails while the lock is held, as its subquery has two rows */
    for (int i = 0; locked && i < 20 && !same; i++) {
        same = reconnect_step(vol, "SET @fi_same = (SELECT 1 UNION ALL "
                                   "SELECT 2 FROM DUAL WHERE IS_USED_LOCK("
                                   "'fi_failed_open') IS NOT NULL)") == 1;

        if (!same) {
            nanosleep(&tick, NULL);
        }
    }

    if (cdb == NULL && same) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_open of MySQL failing after its connect: %s, "
                        "its session %s\n",
                cdb != NULL ? "opened" : "failed",
                !locked ? "untraced" : same ? "ended" : "still open");
        ret = 1;
    }

    if (cdb != NULL) {
        cnid_close(cdb);
    }

    return ret;
}

/* the volume whose connection replace_drops_connection() lets the server
 * drop, the row its CNID call reads, and whether the drop was armed */
static struct vol *replace_vol;
static cnid_t replace_id;
static int replace_dropping;

/*!
 * @brief A replace whose CNID call meets a connection the server dropped
 *
 * @returns 0
 */
static int replace_drops_connection(void *arg _U_)
{
    char buf[CNID_MAX_PATH_LEN];
    cnid_t probe = replace_id;
    replace_dropping = reconnect_step(replace_vol, CNID_MYSQL_DROP_SQL);
    sleep(2);
    (void)cnid_resolve(replace_vol->v_cdb, &probe, buf, sizeof(buf));
    return 0;
}

/*!
 * @brief cnid_update_row() whose connection drops in the hold answers -1
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the call answers -1 and the row still records the file, 1
 *          otherwise, -1 when the fixture failed, or TEST_SKIP on a backend
 *          other than MySQL or without the fault-injection shim
 */
int utest_cnid_update_row_dropped_in_hold(struct vol *vol)
{
    static char name[] = "cnid_update_rrc";
    static char other[] = "cnid_update_rro";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    char path[MAXPATHLEN + 1];
    char opath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    struct stat ost;
    cnid_t id = CNID_INVALID;
    cnid_t probe;
    uint64_t now_dev = 0;
    uint64_t now_ino = 0;
    bool kept = false;
    int renewed = -1;
    int changed = -2;
    int ret = -1;

    if (!mysql || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(opath, sizeof(opath), "%s/%s", vol->v_path, other);

    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name,
                              strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(opath) != 0 || stat(opath, &ost) != 0) {
        goto out;
    }

    replace_vol = vol;
    replace_id = id;
    replace_dropping = -1;
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, strlen(name),
                              cnid_row_dev(vol->v_cdb, &st),
                              (uint64_t)st.st_ino, &ost,
                              replace_drops_connection, NULL);
    probe = id;
    kept = cnid_resolve_row(vol->v_cdb, &probe, buf, sizeof(buf), &now_dev,
                            &now_ino) != NULL
           && cnid_row_holds(vol->v_cdb, now_dev, now_ino, &st);
    renewed = reconnect_step(vol, CNID_MYSQL_RENEWED_SQL);

    if (replace_dropping != 1) {
        fprintf(stderr, "cnid_update_row, its connection dropped in the "
                        "hold: the drop not armed\n");
    } else if (changed == -1 && kept && renewed == 1) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_update_row, its connection dropped in the "
                        "hold: %d, the row %s, the session %s\n", changed,
                kept ? "kept" : "changed or unread",
                renewed == 1 ? "new" : renewed == 0 ? "the old one"
                : "unread");
        ret = 1;
    }

out:
    /* a session the server kept keeps its timeout otherwise */
    (void)reconnect_step(vol, "SET SESSION wait_timeout = DEFAULT");

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    unlink(path);
    unlink(opath);
    return ret;
}

/*!
 * @brief cnid_add() keeps the CNID of a stale row rewritten before the delete
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when the add answers the row's CNID, 1 when it answers another
 *          or the other session's write did not run, -1 when the fixture
 *          failed, or TEST_SKIP without the fault-injection shim
 */
int utest_cnid_lookup_row_changed(struct vol *vol)
{
    static char name[] = "cnid_lookup_chg";
    static char other[] = "cnid_lookup_chr";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    const char *quote = mysql ? "`" : "\"";
    char path[MAXPATHLEN + 1];
    char opath[MAXPATHLEN + 1];
    char *uuid = NULL;
    char *sql = NULL;
    struct stat st;
    struct stat ost;
    cnid_t id = CNID_INVALID;
    cnid_t oid = CNID_INVALID;
    cnid_t got = CNID_INVALID;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(opath, sizeof(opath), "%s/%s", vol->v_path, other);
    fault_inject_reset();

    /* another file takes the file's name, its own row deleted; the rewrite
     * sets the inode alone, as the files share a device whose number SQLite
     * would keep as a float from SQL text past 2^63 */
    if (create_disk_file_stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name,
                              strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file_stat(opath, &ost) != 0
            || (oid = cnid_add(vol->v_cdb, &ost, DIRDID_ROOT, other,
                               strlen(other), CNID_INVALID)) == CNID_INVALID
            || cnid_delete(vol->v_cdb, oid) != 0
            || rename(opath, path) != 0
            || (uuid = uuid_strip_dashes(vol->v_uuid)) == NULL
            || asprintf(&sql,
                        "UPDATE %s%s%s SET InodeNo = %" PRIu64
                        " WHERE Id = %" PRIu32, quote, uuid, quote,
                        (uint64_t)ost.st_ino, ntohl(id)) == -1) {
        sql = NULL;
        goto out;
    }

    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = "DELETE FROM";
    got = cnid_add(vol->v_cdb, &ost, DIRDID_ROOT, name, strlen(name),
                   CNID_INVALID);
    fault_inject_reset();

    if (hook_ran && got == id) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_add, its stale row rewritten before the "
                        "lookup's delete: %u for the row's %u, the rewrite "
                        "%s\n", ntohl(got), ntohl(id),
                !hook_fired ? "never ran" : hook_ran ? "ran"
                : "failed");
        ret = 1;
    }

out:
    fault_inject_reset();
    free(sql);
    sql = NULL;
    free(uuid);

    if (got != CNID_INVALID && got != id) {
        cnid_delete(vol->v_cdb, got);
    }

    /* the other file's row, where the fixture stopped before its delete */
    if (oid != CNID_INVALID && oid != got) {
        cnid_delete(vol->v_cdb, oid);
    }

    if (id != CNID_INVALID) {
        cnid_delete(vol->v_cdb, id);
    }

    unlink(path);
    unlink(opath);
    return ret;
}

/*!
 * @brief cnid_lookup() keeps stale rows changed before its delete
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when both lookups answer CNID_ERR_NOTFOUND and every row they
 *          read stays, 1 otherwise, -1 when the fixture failed, or TEST_SKIP
 *          without the fault-injection shim
 */
int utest_cnid_lookup_rows_changed(struct vol *vol)
{
    static char moved[] = "cnid_lookup_mvd";
    static char was[] = "cnid_lookup_was";
    static char name[] = "cnid_lookup_two";
    static char other[] = "cnid_lookup_oth";
    const bool mysql = vol->v_cnidscheme != NULL
                       && strcasecmp(vol->v_cnidscheme, "mysql") == 0;
    const char *quote = mysql ? "`" : "\"";
    char mpath[MAXPATHLEN + 1];
    char npath[MAXPATHLEN + 1];
    char opath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    char *uuid = NULL;
    char *sql = NULL;
    struct stat mst;
    struct stat nst;
    struct stat ost;
    cnid_t rid = CNID_INVALID;
    cnid_t aid = CNID_INVALID;
    cnid_t bid = CNID_INVALID;
    cnid_t probe;
    cnid_t got_moved = CNID_INVALID;
    cnid_t got_two = CNID_INVALID;
    unsigned int moved_errno = 0;
    unsigned int two_errno = 0;
    bool moved_kept = false;
    bool both_kept = false;
    int moved_write = -1;
    int two_write = -1;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(mpath, sizeof(mpath), "%s/%s", vol->v_path, moved);
    snprintf(npath, sizeof(npath), "%s/%s", vol->v_path, name);
    snprintf(opath, sizeof(opath), "%s/%s", vol->v_path, other);
    fault_inject_reset();

    /* a file whose row records the name it had before it moved */
    if (create_disk_file(mpath) != 0 || stat(mpath, &mst) != 0
            || (rid = cnid_add(vol->v_cdb, &mst, DIRDID_ROOT, was,
                               strlen(was), CNID_INVALID)) == CNID_INVALID
            || (uuid = uuid_strip_dashes(vol->v_uuid)) == NULL
            || asprintf(&sql,
                        "UPDATE %s%s%s SET Name = '%s' WHERE Id = %" PRIu32,
                        quote, uuid, quote, moved, ntohl(rid)) == -1) {
        sql = NULL;
        goto out;
    }

    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = "DELETE FROM";
    got_moved = cnid_lookup(vol->v_cdb, &mst, DIRDID_ROOT, moved,
                            strlen(moved));
    moved_errno = CNID_ERRNO();
    fault_inject_reset();
    moved_write = hook_fired ? hook_ran : -1;
    probe = rid;
    moved_kept = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;
    free(sql);
    sql = NULL;

    /* one row meets the name, another the inode of the file at the name */
    if (create_disk_file(npath) != 0 || stat(npath, &nst) != 0
            || (aid = cnid_add(vol->v_cdb, &nst, DIRDID_ROOT, name,
                               strlen(name), CNID_INVALID)) == CNID_INVALID
            || create_disk_file(opath) != 0 || stat(opath, &ost) != 0
            || (bid = cnid_add(vol->v_cdb, &ost, DIRDID_ROOT, other,
                               strlen(other), CNID_INVALID)) == CNID_INVALID
            || asprintf(&sql,
                        "UPDATE %s%s%s SET InodeNo = InodeNo + 1000000 "
                        "WHERE Id = %" PRIu32 " OR Id = %" PRIu32, quote,
                        uuid, quote, ntohl(aid), ntohl(bid)) == -1) {
        sql = NULL;
        goto out;
    }

    hook_sql = sql;
    hook_fired = 0;
    hook_ran = 0;
    fi.sql.hook = run_hook_sql;
    fi.sql.prefix = "DELETE FROM";
    got_two = cnid_lookup(vol->v_cdb, &ost, DIRDID_ROOT, name, strlen(name));
    two_errno = CNID_ERRNO();
    fault_inject_reset();
    two_write = hook_fired ? hook_ran : -1;
    probe = aid;
    both_kept = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;
    probe = bid;
    both_kept = both_kept
                && cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf)) != NULL;

    if (moved_write == 1 && got_moved == CNID_INVALID
            && moved_errno == CNID_ERR_NOTFOUND && moved_kept
            && two_write == 1 && got_two == CNID_INVALID
            && two_errno == CNID_ERR_NOTFOUND && both_kept) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_lookup, its rows changed before its delete: "
                        "the moved file's write %s, its lookup %u errno %#x, "
                        "its row %s, the two rows' write %s, their lookup %u "
                        "errno %#x, the rows %s\n",
                moved_write < 0 ? "never ran" : moved_write ? "ran" : "failed",
                ntohl(got_moved), moved_errno, moved_kept ? "kept" : "gone",
                two_write < 0 ? "never ran" : two_write ? "ran" : "failed",
                ntohl(got_two), two_errno,
                both_kept ? "kept" : "not both kept");
        ret = 1;
    }

out:
    fault_inject_reset();
    free(sql);
    sql = NULL;
    free(uuid);

    if (rid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, rid);
    }

    if (aid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, aid);
    }

    if (bid != CNID_INVALID) {
        cnid_delete(vol->v_cdb, bid);
    }

    unlink(mpath);
    unlink(npath);
    unlink(opath);
    return ret;
}

/*!
 * @brief Conditional row writes keep a row renamed by case alone
 *
 * @param[in] vol  the harness's open volume
 *
 * @returns 0 when both calls with the old name answer 0 and keep the renamed
 *          row, and the delete by the resolved name answers 1, 1 otherwise,
 *          or -1 when the fixture failed
 */
int utest_cnid_row_case_renamed(struct vol *vol)
{
    static char name[] = "cnid_row_Case";
    static char lower[] = "cnid_row_case";
    static char held[] = "cnid_row_held";
    static char accented[] = "cnid_row_caf\xc3\xa9";
    char path[MAXPATHLEN + 1];
    char hpath[MAXPATHLEN + 1];
    char apath[MAXPATHLEN + 1];
    char buf[CNID_MAX_PATH_LEN];
    struct stat st;
    struct stat hst;
    struct stat ast;
    const size_t len = strlen(name);
    const char *now = NULL;
    cnid_t id = CNID_INVALID;
    cnid_t aid = CNID_INVALID;
    cnid_t probe;
    uint64_t dev;
    uint64_t ino;
    bool kept = false;
    int gone = -1;
    int changed = -1;
    int accented_gone = -1;
    int ret = -1;
    snprintf(path, sizeof(path), "%s/%s", vol->v_path, name);
    snprintf(hpath, sizeof(hpath), "%s/%s", vol->v_path, held);
    snprintf(apath, sizeof(apath), "%s/%s", vol->v_path, accented);

    /* the row at its new name, another file's stat for the update, and a
     * row whose name is not ASCII */
    if (create_disk_file(path) != 0 || stat(path, &st) != 0
            || (id = cnid_add(vol->v_cdb, &st, DIRDID_ROOT, name, len,
                              CNID_INVALID)) == CNID_INVALID
            || cnid_update(vol->v_cdb, id, &st, DIRDID_ROOT, lower,
                           strlen(lower)) != 0
            || create_disk_file(hpath) != 0 || stat(hpath, &hst) != 0
            || create_disk_file(apath) != 0 || stat(apath, &ast) != 0
            || (aid = cnid_add(vol->v_cdb, &ast, DIRDID_ROOT, accented,
                               strlen(accented), CNID_INVALID))
            == CNID_INVALID) {
        goto out;
    }

    dev = cnid_row_dev(vol->v_cdb, &st);
    ino = (uint64_t)st.st_ino;
    gone = cnid_delete_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino);
    changed = cnid_update_row(vol->v_cdb, id, DIRDID_ROOT, name, len, dev, ino,
                              &hst, NULL, NULL);
    probe = id;
    now = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf));
    kept = now != NULL && strcmp(now, lower) == 0;
    probe = aid;

    if ((now = cnid_resolve(vol->v_cdb, &probe, buf, sizeof(buf))) != NULL) {
        accented_gone = cnid_delete_row(vol->v_cdb, aid, DIRDID_ROOT, now,
                                        strlen(now),
                                        cnid_row_dev(vol->v_cdb, &ast),
                                        (uint64_t)ast.st_ino);
    }

    if (gone == 0 && changed == 0 && kept && accented_gone == 1) {
        ret = 0;
    } else {
        fprintf(stderr, "cnid_delete_row and cnid_update_row by the old case: "
                        "%d and %d, the row %s, the non-ASCII row's delete "
                        "%d\n", gone, changed, kept ? "kept" : "changed",
                accented_gone);
        ret = 1;
    }

out:

    if (id != CNID_INVALID && gone != 1) {
        cnid_delete(vol->v_cdb, id);
    }

    if (aid != CNID_INVALID && accented_gone != 1) {
        cnid_delete(vol->v_cdb, aid);
    }

    unlink(path);
    unlink(hpath);
    unlink(apath);
    return ret;
}

/*!
 * @brief A private volume's CNID state is its owner's and owner-only; a
 *        shared open refuses it
 *
 * The test runs as root, so cnid_open() takes the owner's ids for the open:
 * the sqlite backend, as the owner, creates the directory 0700 and the
 * database 0600. A shared open of that directory, not root's, fails and leaves
 * both modes. The owner is nobody: root can't own a private volume. An owner
 * without an account fails the open before the backend runs.
 *
 * @param[in] vol  the harness's open sqlite volume
 *
 * @returns 0 when both opens leave the owner and modes their rule gives them,
 *          the private one hands the ids back, and the open for an owner
 *          without an account leaves no state
 */
int utest_cnid_sqlite_owner_only(struct vol *vol)
{
    struct vol priv_vol;
    struct _cnid_db *db;
    struct stat st;
    const struct passwd *owner;
    uid_t owner_uid;
    gid_t egid;
    gid_t *groups;
    int ngroups;
    char dbdir[MAXPATHLEN];
    char dbfile[MAXPATHLEN];
    char aux[MAXPATHLEN];
    int result = 0;

    if (vol->v_cdb == NULL || vol->v_dbpath == NULL
            || vol->v_cnidscheme == NULL
            || strcmp(vol->v_cnidscheme, "sqlite") != 0 || getuid() != 0
            || (owner = getpwnam("nobody")) == NULL
            || (groups = cnid_groups(&ngroups)) == NULL) {
        return TEST_SKIP;
    }

    snprintf(dbdir, sizeof(dbdir), "%s.owneronly", vol->v_dbpath);
    snprintf(dbfile, sizeof(dbfile), "%s/%s.sqlite", dbdir, vol->v_localname);
    /* the record is the C library's, which the open looks up again */
    owner_uid = owner->pw_uid;
    priv_vol = *vol;
    priv_vol.v_dbpath = dbdir;
    priv_vol.v_cdb = NULL;
    priv_vol.v_flags |= AFPVOL_PRIVATE;
    priv_vol.v_private_uid = owner_uid;
    egid = getegid();

    if ((db = cnid_open(&priv_vol, vol->v_cnidscheme, 0)) == NULL) {
        result = 1;
    } else {
        cnid_close(db);

        /* the open hands euid 0, the egid and the groups back */
        if (geteuid() != 0 || getegid() != egid
                || !cnid_groups_are(groups, ngroups)) {
            result = 9;
        } else if (stat(dbdir, &st) != 0 || st.st_uid != owner_uid
                   || (st.st_mode & 07777) != 0700) {
            result = 2;
        } else if (stat(dbfile, &st) != 0 || st.st_uid != owner_uid
                   || (st.st_mode & 0777) != 0600) {
            result = 3;
        }
    }

    priv_vol.v_flags &= ~AFPVOL_PRIVATE;

    if (result == 0) {
        if ((db = cnid_open(&priv_vol, vol->v_cnidscheme, 0)) != NULL) {
            cnid_close(db);
            result = 4;
        } else if (stat(dbdir, &st) != 0 || (st.st_mode & 07777) != 0700) {
            result = 5;
        } else if (stat(dbfile, &st) != 0 || (st.st_mode & 0777) != 0600) {
            result = 6;
        }
    }

    unlink(dbfile);
    snprintf(aux, sizeof(aux), "%s-wal", dbfile);
    unlink(aux);
    snprintf(aux, sizeof(aux), "%s-shm", dbfile);
    unlink(aux);
    snprintf(aux, sizeof(aux), "%s-journal", dbfile);
    unlink(aux);
    rmdir(dbdir);

    /* an owner without an account fails the open before the backend creates
     * anything as root */
    if (result == 0) {
        uid_t ghost = owner_uid + 1;

        while (getpwuid(ghost) != NULL) {
            ghost++;
        }

        priv_vol.v_flags |= AFPVOL_PRIVATE;
        priv_vol.v_private_uid = ghost;

        if ((db = cnid_open(&priv_vol, vol->v_cnidscheme, 0)) != NULL) {
            cnid_close(db);
            result = 7;
        } else if (stat(dbdir, &st) == 0) {
            result = 8;
        }

        rmdir(dbdir);
    }

    free(groups);
    return result;
}

/*!
 * @brief Give a fresh directory, and a db directory made inside it, to an
 *        account
 *
 * Both are reached through descriptors, so no path is resolved twice.
 *
 * @param[in] root  the fresh directory
 * @param[in] uid   the account
 * @param[in] gid   the account's group
 *
 * @returns true when both directories are the account's
 */
static bool desktop_scratch_owned(const char *root, uid_t uid, gid_t gid)
{
    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int dbfd = -1;
    bool owned = false;

    if (rootfd >= 0 && mkdirat(rootfd, "db", 0700) == 0
            && (dbfd = openat(rootfd, "db", O_RDONLY | O_DIRECTORY
                              | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
        owned = fchown(dbfd, uid, gid) == 0 && fchown(rootfd, uid, gid) == 0;
    }

    if (dbfd >= 0) {
        close(dbfd);
    }

    if (rootfd >= 0) {
        close(rootfd);
    }

    return owned;
}

/*!
 * @brief The owner's FPOpenDT makes a private desktop folder as the owner
 *
 * The harness's volume is private to nobody, in a directory nobody owns, and
 * the harness takes nobody's euid and egid, as the owner's session has them.
 *
 * @param[in] obj  the harness's session
 * @param[in] vol  the harness's open volume
 *
 * @returns 0, 1 when FPOpenDT fails, 2 when the switch to the owner or back
 *          fails, 3 when the folder is not the owner's
 */
int utest_cnid_desktop_folder_as_owner(AFPObj *obj, struct vol *vol)
{
    char root[MAXPATHLEN];
    char dbdir[MAXPATHLEN];
    char dtdir[MAXPATHLEN];
    /* the request: the command, a pad byte and the volume id */
    char ibuf[4] = { 0 };
    char rbuf[sizeof(uint16_t)];
    size_t rbuflen = 0;
    char *const path = vol->v_path;
    char *const dbpath = vol->v_dbpath;
    const int flags = vol->v_flags;
    const uid_t private_uid = vol->v_private_uid;
    const gid_t egid = getegid();
    const struct passwd *owner;
    uid_t owner_uid;
    gid_t owner_gid;
    struct stat st;
    int result = 0;

    if (getuid() != 0 || (owner = getpwnam("nobody")) == NULL) {
        return TEST_SKIP;
    }

    owner_uid = owner->pw_uid;
    owner_gid = owner->pw_gid;
    snprintf(root, sizeof(root), "%s.desktop-XXXXXX", vol->v_dbpath);

    if (mkdtemp(root) == NULL) {
        return TEST_SKIP;
    }

    snprintf(dbdir, sizeof(dbdir), "%s/db", root);
    snprintf(dtdir, sizeof(dtdir), "%s/.AppleDesktop", dbdir);

    if (!desktop_scratch_owned(root, owner_uid, owner_gid)) {
        rmdir(dbdir);
        rmdir(root);
        return TEST_SKIP;
    }

    vol->v_path = root;
    vol->v_dbpath = dbdir;
    vol->v_flags |= AFPVOL_PRIVATE;
    vol->v_private_uid = owner_uid;
    memcpy(ibuf + 2, &vol->v_vid, sizeof(vol->v_vid));

    if (setegid(owner_gid) != 0 || seteuid(owner_uid) != 0) {
        result = 2;
    } else if (afp_opendt(obj, ibuf, sizeof(ibuf), rbuf, &rbuflen) != AFP_OK) {
        result = 1;
    } else if (stat(dtdir, &st) != 0 || st.st_uid != owner_uid) {
        result = 3;
    }

    /* a lost hand-back would run the rest of the suite as the owner */
    if ((geteuid() != 0 && seteuid(0) != 0) || setegid(egid) != 0) {
        result = 2;
    }

    vol->v_path = path;
    vol->v_dbpath = dbpath;
    vol->v_flags = flags;
    vol->v_private_uid = private_uid;
    rmdir(dtdir);
    rmdir(dbdir);
    rmdir(root);
    return result;
}

static int fake_adds;

/*!
 * @brief Backend cnid_add that counts its calls and answers one CNID
 */
static cnid_t fake_cnid_add(struct _cnid_db *cdb _U_,
                            const struct stat *st _U_, cnid_t did _U_,
                            const char *name _U_, size_t len _U_,
                            cnid_t hint _U_)
{
    fake_adds++;
    return htonl(1000);
}

/*!
 * @brief Backend cnid_dirlist whose rows are one above 32 bits, one
 *        without its name and a sound one
 */
static int fake_cnid_dirlist(struct _cnid_db *cdb _U_, cnid_t did _U_,
                             size_t max _U_, cnid_dirlist_fn fn, void *ctx)
{
    return fn(ctx, 0x100000064ULL, "big", 3, 1, 10) != 0
           || fn(ctx, 101, NULL, 4, 1, 11) != 0
           || fn(ctx, 102, "sound", 5, 1, 12) != 0 ? -1 : 0;
}

/*!
 * @brief cnid_close() of the stand-in backend, which holds nothing
 */
static void fake_cnid_close(struct _cnid_db *cdb _U_)
{
    /* the backend opened nothing */
}

/*!
 * @brief A folder table leaves the rows a lookup refuses to the backend
 *        and answers a sound one inside its listing's batch alone
 *
 * @returns 0, 1 when the row above 32 bits was answered, 2 when the sound
 *          row was not, 3 when the table answered outside the batch
 */
int utest_cnid_dirtab_rows(void)
{
    struct _cnid_db cdb = { 0 };
    struct stat st = { .st_dev = 1 };
    char miss[] = "miss";
    char big[] = "big";
    char sound[] = "sound";
    const cnid_t did = htonl(100);
    int ret = 0;
    cdb.cnid_add = fake_cnid_add;
    cdb.cnid_dirlist = fake_cnid_dirlist;
    cdb.cnid_close = fake_cnid_close;
    cnid_dir_arm(&cdb, did);
    cnid_dir_serve(&cdb, did);

    /* the misses before the load, the last of them loading the rows */
    for (int i = 0; i <= CNID_DIRTAB_MISSES; i++) {
        cnid_add(&cdb, &st, did, miss, 4, CNID_INVALID);
    }

    fake_adds = 0;
    st.st_ino = 10;
    cnid_add(&cdb, &st, did, big, 3, CNID_INVALID);

    if (fake_adds != 1) {
        ret = 1;
    }

    st.st_ino = 12;

    if (ret == 0
            && cnid_add(&cdb, &st, did, sound, 5, CNID_INVALID) != htonl(102)) {
        ret = 2;
    }

    cnid_dir_serve(&cdb, CNID_INVALID);
    fake_adds = 0;
    cnid_add(&cdb, &st, did, sound, 5, CNID_INVALID);

    if (ret == 0 && fake_adds != 1) {
        ret = 3;
    }

    cnid_close(&cdb);
    return ret;
}

/* names whose hashes share an index slot; row i holds CNID and inode
 * 200 + i */
static char collide_names[CNID_DIRTAB_PROBES + 1][16];
static int collide_rows;

/*!
 * @brief The FNV-1a hash a folder table keeps of a name
 */
static uint64_t name_hash(const char *name, size_t len)
{
    uint64_t h = 14695981039346656037ULL;

    for (size_t i = 0; i < len; i++) {
        h = (h ^ (unsigned char)name[i]) * 1099511628211ULL;
    }

    return h;
}

/*!
 * @brief Backend cnid_dirlist whose collide_rows rows' names share an
 *        index slot
 */
static int collide_dirlist(struct _cnid_db *cdb _U_, cnid_t did _U_,
                           size_t max _U_, cnid_dirlist_fn fn, void *ctx)
{
    for (int i = 0; i < collide_rows; i++) {
        if (fn(ctx, 200 + i, collide_names[i], strlen(collide_names[i]), 1,
                200 + i) != 0) {
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief What cnid_add() answers for one of rows colliding rows once their
 *        table loads, with fake_adds counting the backend's lookups
 */
static cnid_t collide_answer(int rows, int row)
{
    struct _cnid_db cdb = { 0 };
    struct stat st = { .st_dev = 1, .st_ino = 200 + row };
    char miss[] = "miss";
    const char *name = collide_names[row];
    const cnid_t did = htonl(100);
    cnid_t id;
    cdb.cnid_add = fake_cnid_add;
    cdb.cnid_dirlist = collide_dirlist;
    cdb.cnid_close = fake_cnid_close;
    collide_rows = rows;
    cnid_dir_arm(&cdb, did);
    cnid_dir_serve(&cdb, did);

    for (int i = 0; i <= CNID_DIRTAB_MISSES; i++) {
        cnid_add(&cdb, &st, did, miss, 4, CNID_INVALID);
    }

    fake_adds = 0;
    id = cnid_add(&cdb, &st, did, name, strlen(name), CNID_INVALID);
    cnid_close(&cdb);
    return id;
}

/*!
 * @brief A folder table answers a row CNID_DIRTAB_PROBES - 1 slots past
 *        its own, and turns off where a row would sit farther
 *
 * @returns 0, 1 when the table missed its farthest row, 2 when it loaded
 *          rows past the limit
 */
int utest_cnid_dirtab_collisions(void)
{
    char name[16];
    uint64_t slot = name_hash("c0", 2) & 0x3ff;
    int n = 0;

    /* names whose hashes share their low 10 bits share a slot in any
     * table of up to 512 rows */
    for (unsigned int i = 0; n <= CNID_DIRTAB_PROBES; i++) {
        int len = snprintf(name, sizeof(name), "c%u", i);

        if ((name_hash(name, (size_t)len) & 0x3ff) == slot) {
            memcpy(collide_names[n++], name, (size_t)len + 1);
        }
    }

    /* the last of CNID_DIRTAB_PROBES rows sits CNID_DIRTAB_PROBES - 1 slots
     * past its hash slot */
    if (collide_answer(CNID_DIRTAB_PROBES, CNID_DIRTAB_PROBES - 1)
            != htonl(200 + CNID_DIRTAB_PROBES - 1) || fake_adds != 0) {
        return 1;
    }

    /* one more turns the table off, so even the first row asks the
     * backend */
    if (collide_answer(CNID_DIRTAB_PROBES + 1, 0) != htonl(1000)
            || fake_adds != 1) {
        return 2;
    }

    return 0;
}
