/*
 * CNID database implementation using SQLite embedded database engine.
 * Built on proof-of-concept code written by Christopher Kobayashi in 2022
 * for the netatalk-classic project, in turn based on the cnid_mysql.c
 * implementation by Ralph Boehme.
 *
 * Copyright (C) 2013 Ralph Boehme
 * Copyright (C) 2024-2026 Daniel Markstedt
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
 * @brief SQLite CNID backend
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>

#include <bstrlib.h>
#include <sqlite3.h>

#include <atalk/adouble.h>
#include <atalk/cnid_private.h>
#include <atalk/cnid_sqlite_private.h>
#include <atalk/errchk.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/sl_names.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

/* Total time SQLite waits for a contended lock before returning SQLITE_BUSY.
 * The busy handler polls internally and returns as soon as the lock frees. */
#define CNID_SQLITE_BUSY_TIMEOUT    3000

/* Bound on the lookup-then-insert cycle, which does not converge when a row
 * satisfies the insert's unique keys but no lookup index reaches it */
#define CNID_SQLITE_ADD_ATTEMPTS    16

/* Attempts at the table-emptiness probe during open. Each step already waits
 * out CNID_SQLITE_BUSY_TIMEOUT, so this only covers sustained contention. */
#define CNID_SQLITE_EMPTY_PROBE_TRIES   3

/* A hint binds as an explicit rowid, raising the AUTOINCREMENT high-water mark.
 * Hints come from AppleDouble/EA metadata any file owner can write, so the
 * reserve must be wide enough that a planted hint cannot put the depletion
 * reset — which empties the table and disconnects every session — within reach
 * of ordinary file creation. Hints inside the reserve are not inserted. */
#define CNID_SQLITE_HINT_RESERVE    (1u << 28)
#define CNID_SQLITE_MAX_HINT        (UINT32_MAX - CNID_SQLITE_HINT_RESERVE)

/* The value of a numeric macro below as SQL text */
#define CNID_SQLITE_STR(n)          CNID_SQLITE_STR_(n)
#define CNID_SQLITE_STR_(n)         #n

/* Writes of a connection between moves of the change log into the name
 * index; the count starts at the changes already logged */
#define CNID_SQLITE_INDEX_BATCH     1024
/* Logged changes one move takes at most, which bounds the time it holds the
 * write lock */
#define CNID_SQLITE_INDEX_MOVE      4096

/* The parameters after the seeds' ?1 to ?CNID_FIND_MAX_SEEDS: the query, and
 * the Ids the matches lie above and at most */
#define CNID_SQLITE_FIND_MATCH      9
#define CNID_SQLITE_FIND_AFTER      10
#define CNID_SQLITE_FIND_UPTO       11
_Static_assert(CNID_SQLITE_FIND_MATCH == CNID_FIND_MAX_SEEDS + 1,
               "the query's parameter follows the seeds'");

/* Suffix of the name index's full-text table, numbered by the folding it
 * holds, so a netatalk that folds otherwise never reads it */
#define CNID_SQLITE_NAMES           "_names1"

/*
 * The name index of table %1$s: a trigram full-text table of the names
 * folded for case and diacritics, and a log keyed by the Id of each row
 * changed since its name last moved in. The triggers write only the log, so
 * a library without FTS5 and a netatalk without the index still write the
 * table.
 */
#define CNID_SQLITE_INDEX_SQL \
    "SAVEPOINT name_index;" \
    "CREATE VIRTUAL TABLE \"%1$s" CNID_SQLITE_NAMES "\" USING fts5(Name, " \
    "tokenize='trigram', detail='none', columnsize=0);" \
    "CREATE TABLE \"%1$s_changes\" (Id INTEGER PRIMARY KEY);" \
    "CREATE TRIGGER \"%1$s_added\" AFTER INSERT ON \"%1$s\" " \
    "BEGIN INSERT OR IGNORE INTO \"%1$s_changes\" VALUES (new.Id); END;" \
    "CREATE TRIGGER \"%1$s_renamed\" AFTER UPDATE OF Id, Name ON \"%1$s\" " \
    "WHEN old.Id IS NOT new.Id OR old.Name IS NOT new.Name " \
    "BEGIN INSERT OR IGNORE INTO \"%1$s_changes\" SELECT old.Id " \
    "UNION SELECT new.Id; END;" \
    "CREATE TRIGGER \"%1$s_deleted\" AFTER DELETE ON \"%1$s\" " \
    "BEGIN INSERT OR IGNORE INTO \"%1$s_changes\" VALUES (old.Id); END;" \
    "RELEASE name_index;"
#define CNID_SQLITE_INDEX_OBJECTS   5
/* The index's own objects, its tables and triggers: an object of another
 * kind by one of their names is no part of it */
#define CNID_SQLITE_INDEX_OBJECTS_SQL \
    "SELECT count(*) FROM sqlite_master WHERE (type = 'table' " \
    "AND name COLLATE NOCASE IN ('%1$s" CNID_SQLITE_NAMES "', " \
    "'%1$s_changes')) " \
    "OR (type = 'trigger' AND name COLLATE NOCASE IN ('%1$s_added', " \
    "'%1$s_renamed', '%1$s_deleted'))"
/* The index's objects of the expected types: the FTS5 table, a plain log
 * table and the triggers on the volume's table */
#define CNID_SQLITE_INDEX_SOUND_SQL \
    "SELECT (SELECT count(*) FROM sqlite_master WHERE type = 'table' " \
    "AND name COLLATE NOCASE = '%1$s" CNID_SQLITE_NAMES "' " \
    "AND sql LIKE 'CREATE VIRTUAL TABLE %% USING fts5(%%') " \
    "+ (SELECT count(*) FROM sqlite_master WHERE type = 'table' " \
    "AND name COLLATE NOCASE = '%1$s_changes' " \
    "AND sql NOT LIKE 'CREATE VIRTUAL %%') " \
    "+ (SELECT count(*) FROM sqlite_master WHERE type = 'trigger' " \
    "AND tbl_name COLLATE NOCASE = '%1$s' AND name COLLATE NOCASE IN " \
    "('%1$s_added', '%1$s_renamed', '%1$s_deleted'))"
/* The logged changes up to a batch: a move starts at a batch, so a count
 * past it reads the log for nothing */
#define CNID_SQLITE_INDEX_LOGGED_SQL \
    "SELECT count(*) FROM (SELECT 1 FROM \"%1$s_changes\" LIMIT " \
    CNID_SQLITE_STR(CNID_SQLITE_INDEX_BATCH) ")"
#define CNID_SQLITE_INDEX_DROP_SQL \
    "DROP TRIGGER IF EXISTS \"%1$s_added\";" \
    "DROP TRIGGER IF EXISTS \"%1$s_renamed\";" \
    "DROP TRIGGER IF EXISTS \"%1$s_deleted\";" \
    "DROP TABLE IF EXISTS \"%1$s_changes\";"
/* The %2$d lowest logged Ids move, in Id order: FTS5 writes out its pending
 * terms whenever a rowid is below the one before */
#define CNID_SQLITE_INDEX_UPDATE_SQL \
    "DELETE FROM \"%1$s" CNID_SQLITE_NAMES "\" WHERE rowid IN " \
    "(SELECT Id FROM \"%1$s_changes\" ORDER BY Id LIMIT %2$d);" \
    "INSERT INTO \"%1$s" CNID_SQLITE_NAMES "\" (rowid, Name) " \
    "SELECT Id, netatalk_fold(Name) FROM \"%1$s\" " \
    "WHERE Id IN (SELECT Id FROM \"%1$s_changes\" ORDER BY Id LIMIT %2$d) " \
    "ORDER BY Id;" \
    "DELETE FROM \"%1$s_changes\" WHERE Id IN " \
    "(SELECT Id FROM \"%1$s_changes\" ORDER BY Id LIMIT %2$d);"
/* A WHERE term that holds column id to the search's Id range */
#define CNID_SQLITE_FIND_RANGE(id) \
    id " > ?" CNID_SQLITE_STR(CNID_SQLITE_FIND_AFTER) " AND " id " <= ?" \
    CNID_SQLITE_STR(CNID_SQLITE_FIND_UPTO)
/* One seed's arm, given the table twice, the seed's parameter and the table:
 * the Id and folder of each index candidate the log does not hold */
#define CNID_SQLITE_FIND_ARM_SQL \
    "SELECT n.rowid, t.Did FROM \"%s" CNID_SQLITE_NAMES "\" n " \
    "CROSS JOIN \"%s\" t ON t.Id = n.rowid WHERE n.Name GLOB ?%d " \
    "AND " CNID_SQLITE_FIND_RANGE("n.rowid") " " \
    "AND n.rowid NOT IN (SELECT Id FROM \"%s_changes\") " \
    "AND netatalk_match(t.Name, ?" CNID_SQLITE_STR(CNID_SQLITE_FIND_MATCH) \
    ") UNION ALL "
/* The last arm, given the table twice: the rows whose Ids the log holds in
 * the range, which reads the table by Id alone */
#define CNID_SQLITE_FIND_LOG_SQL \
    "SELECT Id, Did FROM \"%s\" WHERE Id IN (SELECT Id FROM \"%s_changes\" " \
    "WHERE " CNID_SQLITE_FIND_RANGE("Id") ") " \
    "AND netatalk_match(Name, ?" CNID_SQLITE_STR(CNID_SQLITE_FIND_MATCH) ")"
/* SQLite merges the arms in rowid order, where UNION would sort each arm
 * first */
#define CNID_SQLITE_FIND_INDEX_SQL "%s ORDER BY 1"

static void cnid_sqlite_set_errno(int sqlite_return);
static void cnid_sqlite_index_prepare(CNID_sqlite_private *db);

/*!
 * @brief Change the mode of a SQLite file without following a symlink
 *
 * The call opens the file with O_NOFOLLOW, and refuses a file that is not
 * regular or has more than 1 link.
 *
 * @param[in] path        file to change
 * @param[in] mode        new permission bits
 * @param[in] missing_ok  true to accept a missing file
 * @returns 0, or -1 with errno set, EMLINK for a file with more than 1 link
 */
static int cnid_sqlite_fchmod_regular(const char *path, mode_t mode,
                                      bool missing_ok)
{
    int fd;
    int saved_errno;
    struct stat st;
    fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);

    if (fd < 0) {
        if (missing_ok && errno == ENOENT) {
            return 0;
        }

        return -1;
    }

    if (fstat(fd, &st) != 0) {
        saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    if (st.st_nlink != 1) {
        close(fd);
        errno = EMLINK;
        return -1;
    }

    if ((st.st_mode & 07777) != mode && fchmod(fd, mode) != 0) {
        saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    if (close(fd) != 0) {
        return -1;
    }

    return 0;
}

/*!
 * @brief Check and set the mode of the -wal and -shm files of a SQLite database
 *
 * It runs before SQLite opens them, to reject unsafe files, and after, for the
 * -wal alone: a close of a -shm descriptor would drop SQLite's locks on it.
 *
 * @param[in] dbpath  path of the database file
 * @param[in] mode    permission bits
 * @param[in] shm     whether to check the -shm file too
 * @returns 0, or -1 for an unsafe companion or a path that is too long
 */
static int cnid_sqlite_fchmod_companions(const char *dbpath, mode_t mode,
                                         bool shm)
{
    static const char *suffixes[] = { "-wal", "-shm" };
    char path[PATH_MAX];

    for (size_t i = 0; i < (shm ? 2 : 1); i++) {
        if (snprintf(path, sizeof(path), "%s%s", dbpath, suffixes[i])
                >= sizeof(path)) {
            errno = ENAMETOOLONG;
            return -1;
        }

        if (cnid_sqlite_fchmod_regular(path, mode, true) != 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_open: refusing unsafe SQLite companion %s: %s",
                path, strerror(errno));
            return -1;
        }
    }

    return 0;
}

/* A shared volume's database file and what SQLite opens beside it by name,
 * all of them cnid_prepare()'s */
static const char *const cnid_sqlite_files[] = {
    "", "-wal", "-shm", "-journal"
};

/*!
 * @brief Whether a stat shows one of the master's files
 *
 * Callers that have the sessions' group check it too.
 *
 * @param[in] st       the file's stat
 * @param[in] trusted  only root may add an entry to its directory
 * @returns true for root's regular file of mode 0660, of one link unless
 *          trusted
 */
static bool cnid_sqlite_sound_file(const struct stat *st, bool trusted)
{
    return S_ISREG(st->st_mode) && st->st_uid == 0
           && (st->st_mode & 07777) == 0660 && (st->st_nlink == 1 || trusted);
}

/*!
 * @brief An administrator's remedy for a failed open of a shared volume's file
 *
 * @param[in] err  the open's errno
 * @returns the advice with its separator, for a log line, or "" for an error
 *          a restart does not mend
 */
static const char *cnid_sqlite_hint(int err)
{
    if (err == EACCES) {
        return "; a tool must run as root, and a session needs group "
               NETATALK_GROUP ", which its login line names when the login "
                       "could not add it, a directory the group may read "
                       "and search, and a path the session may search to it";
    }

    if (err == ENOENT) {
        return "; the afpd master makes it when it starts or reloads, and "
               "logs why it does not";
    }

    return "";
}

/*!
 * @brief Check that a shared volume's database files are cnid_prepare()'s
 *
 * The check holds for SQLite's later opens by path: SQLITE_FCNTL_PERSIST_WAL
 * and the VFS keep root's files at their names.
 *
 * @param[in] dbpath  path of the database file
 * @param[in] gid     the sessions' group
 * @param[in] closed  only root may add an entry to its directory
 * @returns 0, or -1 after a LOG line
 */
static int cnid_sqlite_shared_files(const char *dbpath, gid_t gid,
                                    bool closed)
{
    const size_t n = sizeof(cnid_sqlite_files) / sizeof(cnid_sqlite_files[0]);
    char path[PATH_MAX];
    struct stat st;

    for (size_t i = 0; i < n; i++) {
        if (snprintf(path, sizeof(path), "%s%s", dbpath, cnid_sqlite_files[i])
                >= (int)sizeof(path)) {
            errno = ENAMETOOLONG;
        } else if (lstat(path, &st) == 0) {
            if (!cnid_sqlite_sound_file(&st, closed) || st.st_gid != gid) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_open: %s: not a file of root and group "
                    NETATALK_GROUP " with mode 0660%s; refused, and the afpd "
                    "master's log names the fix", path,
                    closed ? "" : " and one link");
                errno = EPERM;
                return -1;
            }

            continue;
        }

        LOG(log_error, logtype_cnid, "cnid_sqlite_open: %s: %s%s", path,
            strerror(errno), cnid_sqlite_hint(errno));
        return -1;
    }

    return 0;
}

#ifndef SQLITE_OPEN_SUPER_JOURNAL
#define SQLITE_OPEN_SUPER_JOURNAL SQLITE_OPEN_MASTER_JOURNAL
#endif

/* The VFS every CNID database opens through: the default one, opening no
 * super-journal and deleting nothing but a WAL or a journal */
static sqlite3_vfs cnid_sqlite_vfs;

/*!
 * @brief Open a file for SQLite, apart from a super-journal
 *
 * A super-journal serves a transaction over several databases, which no CNID
 * database joins.
 *
 * @returns the default VFS's result, or SQLITE_CANTOPEN for a super-journal
 */
static int cnid_sqlite_vfs_open(sqlite3_vfs *vfs, const char *name,
                                sqlite3_file *file, int flags, int *outflags)
{
    sqlite3_vfs *base = vfs->pAppData;

    if (flags & SQLITE_OPEN_SUPER_JOURNAL) {
        LOG(log_error, logtype_cnid, "cnid_sqlite: refused a super-journal "
                                     "for SQLite: %s", name ? name : "-");
        return SQLITE_CANTOPEN;
    }

    return base->xOpen(base, name, file, flags, outflags);
}

/*!
 * @brief Whether a name ends in a suffix, with something before it
 *
 * @returns true for such a name
 */
static bool cnid_sqlite_ends(const char *name, const char *suffix)
{
    const size_t len = strlen(name);
    const size_t n = strlen(suffix);
    return len > n && strcmp(name + len - n, suffix) == 0;
}

/*!
 * @brief Delete a WAL or journal for SQLite, or empty it if it is the master's
 *
 * An empty WAL or journal is none to SQLite.
 *
 * @returns SQLITE_OK, or an SQLite error code
 */
static int cnid_sqlite_vfs_delete(sqlite3_vfs *vfs, const char *name,
                                  int syncdir)
{
    sqlite3_vfs *base = vfs->pAppData;
    const char *slash = strrchr(name, '/');
    char dir[PATH_MAX];
    struct stat dst;
    struct stat st;
    int fd;
    int rc;

    if (!cnid_sqlite_ends(name, ".sqlite-wal")
            && !cnid_sqlite_ends(name, ".sqlite-journal")) {
        LOG(log_error, logtype_cnid, "cnid_sqlite: refused SQLite's delete of "
                                     "%s", name);
        return SQLITE_IOERR_DELETE;
    }

    /* the file's directory, "/" for one at the root */
    if (slash != NULL && (size_t)(slash - name) < sizeof(dir)) {
        snprintf(dir, sizeof(dir), "%.*s", slash == name ? 1
                 : (int)(slash - name), name);
        const int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        bool closed = false;
        const bool rooted = dfd >= 0 && fstat(dfd, &dst) == 0
                            && cnid_dir_trust(dfd, &dst, &closed);

        if (dfd >= 0) {
            close(dfd);
        }

        if (rooted && (fd = open(name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK
                                 | O_CLOEXEC)) >= 0) {
            if (fstat(fd, &st) == 0 && cnid_sqlite_sound_file(&st, closed)) {
                rc = ftruncate(fd, 0) == 0 ? SQLITE_OK : SQLITE_IOERR_DELETE;
                close(fd);
                return rc;
            }

            close(fd);
        }
    }

    return base->xDelete(base, name, syncdir);
}

/*!
 * @brief The name of the CNID databases' VFS, registered at the first call
 *
 * Only the default VFS's open uses its own pAppData, and the wrapper hands
 * that VFS on.
 *
 * @returns the name, or NULL when SQLite has no default VFS or refuses it
 */
static const char *cnid_sqlite_vfs_name(void)
{
    sqlite3_vfs *base;

    if (cnid_sqlite_vfs.zName != NULL) {
        return cnid_sqlite_vfs.zName;
    }

    if ((base = sqlite3_vfs_find(NULL)) == NULL) {
        return NULL;
    }

    cnid_sqlite_vfs = *base;
    cnid_sqlite_vfs.pNext = NULL;
    cnid_sqlite_vfs.zName = "netatalk-cnid";
    cnid_sqlite_vfs.pAppData = base;
    cnid_sqlite_vfs.xOpen = cnid_sqlite_vfs_open;
    cnid_sqlite_vfs.xDelete = cnid_sqlite_vfs_delete;

    if (sqlite3_vfs_register(&cnid_sqlite_vfs, 0) != SQLITE_OK) {
        cnid_sqlite_vfs.zName = NULL;
        return NULL;
    }

    return cnid_sqlite_vfs.zName;
}

/*!
 * @brief SQL function netatalk_match(name, query): whether the name matches
 *
 * @param[in,out] ctx   receives 1 or 0
 * @param[in]     argc  2
 * @param[in]     argv  the name, and the query bound with
 *                      sqlite3_bind_pointer()
 */
static void cnid_sqlite_match(sqlite3_context *ctx, int argc _U_,
                              sqlite3_value **argv)
{
    const struct sl_name_query *query =
        sqlite3_value_pointer(argv[1], "sl_name_query");
    const char *name = (const char *)sqlite3_value_text(argv[0]);
    size_t len = (size_t)sqlite3_value_bytes(argv[0]);
    sqlite3_result_int(ctx, query != NULL && name != NULL
                       && sl_name_query_match(query, name, len));
}

/*!
 * @brief SQL function netatalk_fold(name): the name as the name index holds it
 *
 * The function's data is the volume, in whose charset the name comes.
 *
 * @param[in,out] ctx   receives the folded name
 * @param[in]     argc  1
 * @param[in]     argv  the name
 */
static void cnid_sqlite_fold(sqlite3_context *ctx, int argc _U_,
                             sqlite3_value **argv)
{
    const struct vol *vol = sqlite3_user_data(ctx);
    const char *name = (const char *)sqlite3_value_text(argv[0]);
    const char *folded;

    if (name == NULL) {
        sqlite3_result_null(ctx);
        return;
    }

    if ((folded = sl_name_fold_in(name, (size_t)sqlite3_value_bytes(argv[0]),
                                  vol->v_volcharset)) == NULL) {
        sqlite3_result_error_nomem(ctx);
        return;
    }

    sqlite3_result_text(ctx, folded, -1, free);
}

/*!
 * @brief Prepare one statement of the volume, finalizing the previous one
 *
 * Preparing loads the schema, so a corrupt or read-only database fails here,
 * and errno gets the same classification as a failed step.
 *
 * @param[in,out] db       SQLite backend state
 * @param[in,out] stmt     statement to finalize and prepare again
 * @param[in]     tag      statement name for the log
 * @param[in]     sql_fmt  SQL with %s for the table name of the volume, or
 *                         without one
 * @returns 0, or -1 with errno classified
 */
static int init_prepared_stmt_one(CNID_sqlite_private *db,
                                  sqlite3_stmt **stmt,
                                  const char *tag, const char *sql_fmt)
{
    char *sql = NULL;
    int prepare_return = SQLITE_NOMEM;

    if (*stmt) {
        sqlite3_finalize(*stmt);
        *stmt = NULL;
    }

    if (asprintf(&sql, sql_fmt, db->cnid_sqlite_voluuid_str) >= 0) { //NOSONAR: sql_fmt is one of this file's SQL templates
        LOG(log_maxdebug, logtype_cnid, "init_prepared_stmt_%s: SQL: %s", tag,
            sql);
        prepare_return = sqlite3_prepare_v2(db->cnid_sqlite_con, sql,
                                            (int) strlen(sql), stmt, NULL);
        free(sql);
    }

    if (prepare_return != SQLITE_OK) {
        LOG(log_error, logtype_cnid, "init_prepared_stmt_%s: prepare failed: %s",
            tag, sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(prepare_return);
        return -1;
    }

    return 0;
}

/*!
 * @brief Prepare the volume's statements, at open and after a wipe
 *
 * A failure leaves the later statements NULL, which cnid_sqlite_stmt_ready
 * refuses; the name index's searches prepare last and fail over to the scans.
 *
 * @param[in,out] db  SQLite backend state
 * @returns 0, or -1 with errno classified
 */
static int init_prepared_stmt(CNID_sqlite_private * db)
{
    EC_INIT;
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_lookup_stmt, "lookup",
                                   "SELECT Id,Did,Name,DevNo,InodeNo FROM \"%s\" "
                                   "WHERE (Name = ? AND Did = ?) OR (DevNo = ? AND InodeNo = ?)"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_add_stmt, "add",
                                   "INSERT INTO \"%s\" (Name, Did, DevNo, InodeNo) VALUES(?, ?, ?, ?)"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_put_stmt, "put",
                                   "INSERT INTO \"%s\" (Id, Name, Did, DevNo, InodeNo) VALUES(?, ?, ?, ?, ?)"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_get_stmt, "get",
                                   "SELECT Id FROM \"%s\" WHERE Name = ? AND Did = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_resolve_stmt, "resolve",
                                   "SELECT Did, Name, DevNo, InodeNo "
                                   "FROM \"%s\" WHERE Id = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_delete_stmt, "delete",
                                   "DELETE FROM \"%s\" WHERE Id = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_getstamp_stmt, "getstamp",
                                   "SELECT Stamp FROM volumes WHERE VolPath = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_find_stmt, "find",
                                   "SELECT Id, Did FROM \"%s\" "
                                   "WHERE " CNID_SQLITE_FIND_RANGE("Id") " "
                                   "AND netatalk_match(Name, ?"
                                   CNID_SQLITE_STR(CNID_SQLITE_FIND_MATCH) ") "
                                   "ORDER BY Id"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_update_stmt, "update",
                                   "UPDATE \"%s\" SET Name = ?, Did = ?, DevNo = ?, InodeNo = ? WHERE Id = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_del_didname_stmt, "del_didname",
                                   "DELETE FROM \"%s\" WHERE Did = ? AND Name = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_del_devino_stmt, "del_devino",
                                   "DELETE FROM \"%s\" WHERE DevNo = ? AND InodeNo = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_dirlist_stmt, "dirlist",
                                   "SELECT Id, Name, DevNo, InodeNo "
                                   "FROM \"%s\" WHERE Did = ? LIMIT ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_delete_row_stmt, "delete_row",
                                   "DELETE FROM \"%s\" WHERE Id = ? "
                                   "AND Did = ? AND Name = ? "
                                   "AND DevNo = ? AND InodeNo = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_update_row_stmt, "update_row",
                                   "UPDATE \"%s\" SET DevNo = ?, InodeNo = ? "
                                   "WHERE Id = ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_del_devino_other_stmt,
                                   "del_devino_other",
                                   "DELETE FROM \"%s\" WHERE DevNo = ? "
                                   "AND InodeNo = ? AND Id <> ?"));
    EC_ZERO(init_prepared_stmt_one(db, &db->cnid_check_row_stmt, "check_row",
                                   "SELECT Id FROM \"%s\" WHERE Id = ? "
                                   "AND Did = ? AND Name = ? "
                                   "AND DevNo = ? AND InodeNo = ?"));
    cnid_sqlite_index_prepare(db);
    EC_EXIT;
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Finalize the name index's searches and clear their pointers
 *
 * @param[in,out] db  SQLite backend state
 */
static void cnid_sqlite_index_retire(CNID_sqlite_private *db)
{
    for (int i = 0; i < CNID_FIND_MAX_SEEDS; i++) {
        sqlite3_finalize(db->cnid_find_index_stmt[i]);
        db->cnid_find_index_stmt[i] = NULL;
    }
}

/*!
 * @brief Prepare the search through the name index for a number of seeds
 *
 * Each seed takes an arm of the index's candidates, a last arm the rows whose
 * Ids the log holds, and the arms join by UNION ALL.
 *
 * @param[in] db      SQLite backend state
 * @param[in] nseeds  number of seeds, 1 to CNID_FIND_MAX_SEEDS
 * @param[out] stmt   receives the statement
 * @returns the result of the prepare, SQLITE_NOMEM when the SQL cannot be
 *          built
 */
static int cnid_sqlite_index_stmt(const CNID_sqlite_private *db, int nseeds,
                                  sqlite3_stmt **stmt)
{
    const char *uuid = db->cnid_sqlite_voluuid_str;
    const size_t size = (size_t)(nseeds + 1)
                        * (strlen(CNID_SQLITE_FIND_ARM_SQL) + 3 * strlen(uuid)
                           + 16);
    char *arms = malloc(size);
    char *sql = NULL;
    size_t n = 0;
    int rc = SQLITE_NOMEM;

    if (arms == NULL) {
        return rc;
    }

    for (int i = 0; i < nseeds && n < size; i++) {
        n += (size_t)snprintf(arms + n, size - n, CNID_SQLITE_FIND_ARM_SQL,
                              uuid, uuid, i + 1, uuid);
    }

    if (n < size) {
        n += (size_t)snprintf(arms + n, size - n, CNID_SQLITE_FIND_LOG_SQL,
                              uuid, uuid);
    }

    /* the size fits every arm, and a truncated one prepares no statement */
    if (n < size && asprintf(&sql, CNID_SQLITE_FIND_INDEX_SQL, arms) >= 0) {
        rc = sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, stmt, NULL);
        free(sql);
    }

    free(arms);
    return rc;
}

/*!
 * @brief Finalize every prepared statement and clear the pointers
 *
 * @param[in,out] db  SQLite backend state
 */
static void close_prepared_stmt(CNID_sqlite_private * db)
{
    sqlite3_finalize(db->cnid_lookup_stmt);
    sqlite3_finalize(db->cnid_add_stmt);
    sqlite3_finalize(db->cnid_put_stmt);
    sqlite3_finalize(db->cnid_get_stmt);
    sqlite3_finalize(db->cnid_resolve_stmt);
    sqlite3_finalize(db->cnid_delete_stmt);
    sqlite3_finalize(db->cnid_getstamp_stmt);
    sqlite3_finalize(db->cnid_find_stmt);
    sqlite3_finalize(db->cnid_update_stmt);
    sqlite3_finalize(db->cnid_del_didname_stmt);
    sqlite3_finalize(db->cnid_del_devino_stmt);
    sqlite3_finalize(db->cnid_dirlist_stmt);
    sqlite3_finalize(db->cnid_delete_row_stmt);
    sqlite3_finalize(db->cnid_update_row_stmt);
    sqlite3_finalize(db->cnid_del_devino_other_stmt);
    sqlite3_finalize(db->cnid_check_row_stmt);
    cnid_sqlite_index_retire(db);
    db->cnid_lookup_stmt = NULL;
    db->cnid_add_stmt = NULL;
    db->cnid_put_stmt = NULL;
    db->cnid_get_stmt = NULL;
    db->cnid_resolve_stmt = NULL;
    db->cnid_delete_stmt = NULL;
    db->cnid_getstamp_stmt = NULL;
    db->cnid_find_stmt = NULL;
    db->cnid_update_stmt = NULL;
    db->cnid_del_didname_stmt = NULL;
    db->cnid_del_devino_stmt = NULL;
    db->cnid_dirlist_stmt = NULL;
    db->cnid_delete_row_stmt = NULL;
    db->cnid_update_row_stmt = NULL;
    db->cnid_del_devino_other_stmt = NULL;
    db->cnid_check_row_stmt = NULL;
}

/*!
 * @brief Tell whether a CNID hint from AppleDouble or EA metadata is safe to
 * bind
 *
 * The call rejects the reserved range under CNID_START. It also rejects any
 * value above CNID_SQLITE_MAX_HINT, which as an explicit rowid would push the
 * AUTOINCREMENT high-water mark toward the depletion reset.
 *
 * @param[in] hint  CNID in network order
 * @returns true when CNID_START <= hint <= CNID_SQLITE_MAX_HINT in host order
 */
static bool cnid_sqlite_hint_usable(cnid_t hint)
{
    uint32_t id = ntohl(hint);
    return id >= CNID_START && id <= CNID_SQLITE_MAX_HINT;
}

/*!
 * @brief Tell whether a rowid from the database still fits a CNID
 *
 * The Id column holds 64-bit integers, and a CNID has 32 bits. A narrowed
 * rowid would name an unrelated live row, which the caller could then hand
 * to a client or remove.
 *
 * @param[in] rowid  rowid from the database
 * @returns true when 1 <= rowid <= UINT32_MAX
 */
static bool cnid_sqlite_rowid_ok(uint64_t rowid)
{
    return rowid != 0 && rowid <= (uint64_t) UINT32_MAX;
}

/*!
 * @brief Tell whether a volume UUID is safe to place in SQL text as a table
 * name
 *
 * A table name cannot bind as a parameter. The uuid_strip_dashes call yields
 * 32 hex digits. UUIDs read back from the volumes table are only as
 * trustworthy as the database file, which local users can write. The call
 * refuses any other value instead of quoting it.
 *
 * @param[in] uuid  UUID string, or NULL
 * @returns true for exactly 32 hex digits
 */
static bool cnid_sqlite_uuid_usable(const char *uuid)
{
    size_t i;

    if (uuid == NULL) {
        return false;
    }

    for (i = 0; uuid[i] != '\0'; i++) {
        if (!isxdigit((unsigned char) uuid[i])) {
            return false;
        }
    }

    return i == 32;
}

/*!
 * @brief Map a SQLite result code onto the CNID_ERR_* contract in errno
 *
 * CNID_ERR_BUSY covers states that clear by themselves: contention, a full
 * disk, I/O errors, out of memory, SQLITE_PROTOCOL, and the READONLY recovery
 * states. SQLITE_READONLY maps to EROFS, which afp_deleteid answers with
 * AFPERR_VLOCK. SQLITE_LOCKED stays out of the busy set, because a retry
 * meets the same conflict.
 *
 * Every other code fails the single operation as CNID_ERR_CORRUPT.
 * CNID_ERR_DB, which ends the session, means an unreachable backend, and a
 * local database file has no such state.
 *
 * @param[in] sqlite_return  extended SQLite result code
 */
static void cnid_sqlite_set_errno(int sqlite_return)
{
    /* The READONLY family mixes a permanently read-only database with recovery
     * states that clear on their own, so it is read before the 0xff mask */
    switch (sqlite_return) {
    case SQLITE_READONLY_RECOVERY:
    case SQLITE_READONLY_ROLLBACK:
    case SQLITE_READONLY_DBMOVED:
        errno = CNID_ERR_BUSY;
        return;

    case SQLITE_READONLY:
        /* afp_deleteid() in etc/afpd/file.c maps EROFS to AFPERR_VLOCK */
        errno = EROFS;
        return;

    default:
        /* Not a READONLY code: classified by primary result below */
        break;
    }

    switch (sqlite_return & 0xff) {
    case SQLITE_BUSY:
    case SQLITE_PROTOCOL:
    case SQLITE_FULL:
    case SQLITE_IOERR:
    case SQLITE_NOMEM:
        errno = CNID_ERR_BUSY;
        break;

    default:
        errno = CNID_ERR_CORRUPT;
        break;
    }
}

/*!
 * @brief Run one SQL statement and classify a failure into errno
 *
 * @param[in] con  SQLite connection
 * @param[in] sql  SQL text
 * @returns 0, or -1 with errno set by cnid_sqlite_set_errno
 */
static int cnid_sqlite_execute(sqlite3 *con, const char *sql)
{
    int rv;
    LOG(log_maxdebug, logtype_cnid, "SQL: %s", sql);
    rv = sqlite3_exec(con, sql, NULL, NULL, NULL);

    if (rv != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "sqlite query \"%s\", error: %s", sql, sqlite3_errmsg(con));
        cnid_sqlite_set_errno(rv);
        return -1;
    }

    return 0;
}

/*!
 * @brief Set the journal mode and tell whether it took
 *
 * SQLite answers a mode it cannot switch to with the mode it keeps.
 *
 * @param[in] con   SQLite connection
 * @param[in] mode  the journal mode, as the pragma names it
 * @returns true when the database is in mode afterwards
 */
static bool cnid_sqlite_journal_mode(sqlite3 *con, const char *mode)
{
    char sql[32];
    sqlite3_stmt *stmt = NULL;
    bool took = false;
    (void)snprintf(sql, sizeof(sql), "PRAGMA journal_mode=%s;", mode);

    if (sqlite3_prepare_v2(con, sql, -1, &stmt, NULL) == SQLITE_OK
            && sqlite3_step(stmt) == SQLITE_ROW) {
        const char *now = (const char *)sqlite3_column_text(stmt, 0);
        took = now != NULL && strcasecmp(now, mode) == 0;
    }

    sqlite3_finalize(stmt);
    return took;
}

/*!
 * @brief Remove a row by UUID through a bound parameter
 *
 * The UUID comes from the database file, which local users can write, so it
 * never enters the SQL text. A crafted value would otherwise run as SQL under
 * the root privileges of the cleanup.
 *
 * @param[in] con   SQLite connection
 * @param[in] sql   SQL statement with 1 placeholder
 * @param[in] uuid  UUID of the row
 * @returns 0, or -1 with errno set by cnid_sqlite_set_errno
 */
static int cnid_sqlite_delete_by_uuid(sqlite3 *con, const char *sql,
                                      const char *uuid)
{
    sqlite3_stmt *stmt = NULL;
    int rv;
    LOG(log_maxdebug, logtype_cnid, "SQL: %s", sql);

    if ((rv = sqlite3_prepare_v2(con, sql, -1, &stmt, NULL)) != SQLITE_OK) {
        LOG(log_error, logtype_cnid, "sqlite prepare \"%s\", error: %s", sql,
            sqlite3_errmsg(con));
        cnid_sqlite_set_errno(rv);
        return -1;
    }

    if ((rv = sqlite3_bind_text(stmt, 1, uuid, -1, SQLITE_STATIC)) == SQLITE_OK) {
        rv = sqlite3_step(stmt);
    }

    sqlite3_finalize(stmt);

    if (rv != SQLITE_DONE) {
        LOG(log_error, logtype_cnid, "sqlite query \"%s\", error: %s", sql,
            sqlite3_errmsg(con));
        cnid_sqlite_set_errno(rv);
        return -1;
    }

    return 0;
}

/*!
 * @brief Remove the row of a stale volume from the volumes table
 *
 * @param[in] con   SQLite connection
 * @param[in] uuid  UUID of the stale volume
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_delete_volumes_row(sqlite3 *con, const char *uuid)
{
    return cnid_sqlite_delete_by_uuid(con,
                                      "DELETE FROM volumes WHERE VolUUID = ?", uuid);
}

/*!
 * @brief Remove the AUTOINCREMENT high-water mark of a volume
 *
 * @param[in] con   SQLite connection
 * @param[in] uuid  UUID of the volume
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_delete_sequence_row(sqlite3 *con, const char *uuid)
{
    return cnid_sqlite_delete_by_uuid(con,
                                      "DELETE FROM sqlite_sequence WHERE name = ?", uuid);
}

/*!
 * @brief Reset a prepared statement and keep errno
 *
 * The sqlite3_reset call enters the VFS and can leave errno from a
 * speculative syscall. Cleanup paths run it after errno holds the
 * classification, the only failure signal of the caller.
 *
 * @param[in,out] stmt  prepared statement
 */
static void cnid_sqlite_stmt_reset(sqlite3_stmt *stmt)
{
    int saved_errno = errno;
    sqlite3_reset(stmt);
    errno = saved_errno;
}

/*!
 * @brief Tell whether a prepared statement is available to bind and step
 *
 * The statements stay NULL when the reprepare of cnid_sqlite_wipe stopped
 * partway. Binding tolerates a NULL statement, but sqlite3_step on one invokes
 * undefined behavior, so every entry point checks the statements it uses.
 *
 * @param[in] stmt    prepared statement
 * @param[in] caller  function name for the log
 * @returns true, or false with errno CNID_ERR_CLOSE
 */
static bool cnid_sqlite_stmt_ready(sqlite3_stmt *stmt, const char *caller)
{
    if (stmt == NULL) {
        LOG(log_error, logtype_cnid,
            "%s: prepared statement is unavailable; the CNID database for this "
            "volume has to be reopened", caller);
        errno = CNID_ERR_CLOSE;
        return false;
    }

    return true;
}

/*!
 * @brief Open a transaction and mark it as owned by the calling function
 *
 * A failed COMMIT can leave the connection inside a transaction. The owner
 * flag lets a cleanup path roll back only a transaction that its function
 * opened, never one of a caller.
 *
 * @param[in]  con    SQLite connection
 * @param[out] owned  set to 1 once the transaction opens
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_begin(sqlite3 *con, int *owned)
{
    if (cnid_sqlite_execute(con, "BEGIN") < 0) {
        return -1;
    }

    *owned = 1;
    return 0;
}

/*!
 * @brief Commit the owned transaction and release ownership on success only
 *
 * SQLITE_BUSY on COMMIT leaves the transaction open, and only the cleanup
 * rollback can close it, so ownership survives a failed COMMIT.
 *
 * @param[in]     con    SQLite connection
 * @param[in,out] owned  cleared after a successful COMMIT
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_commit(sqlite3 *con, int *owned)
{
    /* Ownership must survive a failed COMMIT: SQLITE_BUSY leaves the
     * transaction open, and the cleanup rollback is the only thing that can
     * close it. Releasing ownership first would strand the write lock for the
     * life of the connection. */
    if (cnid_sqlite_execute(con, "COMMIT") < 0) {
        return -1;
    }

    *owned = 0;
    return 0;
}

/*!
 * @brief Roll back an owned transaction and keep errno
 *
 * Cleanup paths call it after errno holds the classification, and the
 * ROLLBACK enters the VFS, which could change errno.
 *
 * @param[in]     con    SQLite connection, or NULL
 * @param[in,out] owned  owner flag, cleared by the call
 */
static void cnid_sqlite_rollback(sqlite3 *con, int *owned)
{
    if (!*owned) {
        return;
    }

    *owned = 0;

    if (con && !sqlite3_get_autocommit(con)) {
        int saved_errno = errno;
        sqlite3_exec(con, "ROLLBACK", NULL, NULL, NULL);
        errno = saved_errno;
    }
}

/*!
 * @brief Raise the AUTOINCREMENT sequence of the volume to CNID_START - 1
 *
 * A higher sequence stays: CNIDs below it can still name deleted objects.
 * The call updates the sequence row and inserts it only when the UPDATE
 * changed no row, because sqlite_sequence has no UNIQUE constraint for an
 * upsert. It runs inside the transaction of the caller, which also owns the
 * rollback.
 *
 * @param[in] db  SQLite backend state
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_seed_sequence(CNID_sqlite_private *db)
{
    EC_INIT;
    char *sql = NULL;
    EC_NEG1(asprintf(&sql,
                     "UPDATE sqlite_sequence SET seq = max(seq, %d) "
                     "WHERE name = '%s';",
                     CNID_START - 1, db->cnid_sqlite_voluuid_str));
    EC_NEG1(cnid_sqlite_execute(db->cnid_sqlite_con, sql));
    free(sql);
    sql = NULL;
    EC_NEG1(asprintf(&sql,
                     "INSERT INTO sqlite_sequence (name,seq) SELECT '%s', %d "
                     "WHERE NOT EXISTS "
                     "(SELECT changes() AS change "
                     "FROM sqlite_sequence WHERE change <> 0);",
                     db->cnid_sqlite_voluuid_str, CNID_START - 1));
    EC_NEG1(cnid_sqlite_execute(db->cnid_sqlite_con, sql));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Read the count that a SQL template of the volume selects
 *
 * @param[in] db   SQLite backend state
 * @param[in] fmt  SQL with %1$s for the table name, selecting the count
 * @returns the count, or -1 when it cannot be read, with the reason in
 *          sqlite3_errmsg()
 */
static int cnid_sqlite_count(const CNID_sqlite_private *db, const char *fmt)
{
    sqlite3_stmt *stmt = NULL;
    char *sql = NULL;
    int count = -1;

    if (asprintf(&sql, fmt, db->cnid_sqlite_voluuid_str) < 0) { //NOSONAR: fmt is one of this file's SQL templates
        return -1;
    }

    if (sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, &stmt, NULL)
            == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }

    sqlite3_finalize(stmt);
    free(sql);
    return count;
}

/*!
 * @brief Remove the name index of a table in one savepoint
 *
 * The full-text table drops on its own statement and may stay: a library
 * without FTS5 cannot drop it, and once the triggers and the log go the table
 * logs nothing. Outside a transaction RELEASE commits; a reader that holds
 * off that commit in rollback-journal mode holds off the fallback's RELEASE
 * too, so there the fallback is ROLLBACK.
 *
 * @param[in] con   SQLite connection
 * @param[in] uuid  name of the table
 * @returns 0, or -1 with errno classified when the index stays or a failure
 *          rolled back the transaction
 */
static int cnid_sqlite_index_drop(sqlite3 *con, const char *uuid)
{
    const bool outermost = sqlite3_get_autocommit(con) != 0;
    char *sql = NULL;
    int ret;

    if (asprintf(&sql, "SAVEPOINT index_drop;" CNID_SQLITE_INDEX_DROP_SQL,
                 uuid) < 0) {
        errno = CNID_ERR_BUSY;
        return -1;
    }

    ret = cnid_sqlite_execute(con, sql);
    free(sql);

    if (ret == 0
            && asprintf(&sql, "DROP TABLE IF EXISTS \"%s" CNID_SQLITE_NAMES "\"",
                        uuid) < 0) {
        errno = CNID_ERR_BUSY;
        ret = -1;
    } else if (ret == 0) {
        sqlite3_exec(con, sql, NULL, NULL, NULL);
        free(sql);
    }

    /* SQLite answers some failures that clear by themselves by rolling back
     * the transaction, the savepoint's and the caller's */
    if (sqlite3_get_autocommit(con)) {
        errno = CNID_ERR_BUSY;
        return -1;
    }

    if (ret == 0 && cnid_sqlite_execute(con, "RELEASE index_drop") == 0) {
        return 0;
    }

    const int err = errno;
    sqlite3_exec(con, outermost ? "ROLLBACK"
                 : "ROLLBACK TO index_drop; RELEASE index_drop;", NULL, NULL,
                 NULL);
    errno = err;
    return -1;
}

/*!
 * @brief Tell whether the full-text table of a stale volume remains
 *
 * @param[in] con   SQLite connection
 * @param[in] uuid  name of the volume's table
 * @returns true when the table remains or the check fails
 */
static bool cnid_sqlite_names_left(sqlite3 *con, const char *uuid)
{
    sqlite3_stmt *stmt = NULL;
    char *name = NULL;
    bool left = true;

    if (asprintf(&name, "%s" CNID_SQLITE_NAMES, uuid) < 0) {
        return true;
    }

    if (sqlite3_prepare_v2(con, "SELECT 1 FROM sqlite_master WHERE "
                                "type = 'table' AND name = ? COLLATE NOCASE",
                           -1, &stmt, NULL) == SQLITE_OK
            && sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC)
            == SQLITE_OK) {
        left = sqlite3_step(stmt) != SQLITE_DONE;
    }

    sqlite3_finalize(stmt);
    free(name);
    return left;
}

/*!
 * @brief Give an empty table its name index, in the caller's write transaction
 *
 * The index takes in only rows written after it, so a table with rows keeps
 * its scan and an empty table with a whole index keeps it. Part of an index,
 * as a drop of the table alone leaves, goes first. A library without FTS5 or
 * its trigram tokenizer answers SQLITE_ERROR and leaves the table without an
 * index.
 *
 * @param[in] db  SQLite backend state
 * @returns 0, or -1 with errno classified when a failure ended the caller's
 *          transaction or left an empty table without the index, which it
 *          would never get once rows fill it
 */
static int cnid_sqlite_index_create(const CNID_sqlite_private *db)
{
    const bool held = !sqlite3_get_autocommit(db->cnid_sqlite_con);
    const int rows = cnid_sqlite_count(db, "SELECT count(*) FROM (SELECT 1 "
                                           "FROM \"%1$s\" LIMIT 1)");
    const int objects = rows == 0
                        ? cnid_sqlite_count(db, CNID_SQLITE_INDEX_OBJECTS_SQL)
                        : 0;
    char *sql = NULL;
    int rc;

    /* SQLite answers some failures that clear by themselves by rolling back
     * the transaction */
    if (held && sqlite3_get_autocommit(db->cnid_sqlite_con)) {
        errno = CNID_ERR_BUSY;
        return -1;
    }

    if (rows > 0 || objects == CNID_SQLITE_INDEX_OBJECTS) {
        return 0;
    }

    if (objects > 0
            && cnid_sqlite_index_drop(db->cnid_sqlite_con,
                                      db->cnid_sqlite_voluuid_str) != 0) {
        return -1;
    }

    if (rows < 0 || objects < 0
            || asprintf(&sql, CNID_SQLITE_INDEX_SQL,
                        db->cnid_sqlite_voluuid_str) < 0) {
        LOG(log_error, logtype_cnid,
            "CNID table %s: cannot give it a name index: %s",
            db->cnid_sqlite_voluuid_str, sqlite3_errmsg(db->cnid_sqlite_con));
        errno = CNID_ERR_BUSY;
        return -1;
    }

    if ((rc = sqlite3_exec(db->cnid_sqlite_con, sql, NULL, NULL, NULL))
            != SQLITE_OK) {
        const bool lacking = (rc & 0xff) == SQLITE_ERROR;

        if (lacking) {
            LOG(log_info, logtype_cnid,
                "CNID table %s has no name index, so name searches read every "
                "row: %s", db->cnid_sqlite_voluuid_str,
                sqlite3_errmsg(db->cnid_sqlite_con));
        } else {
            LOG(log_error, logtype_cnid,
                "CNID table %s: cannot give it a name index: %s",
                db->cnid_sqlite_voluuid_str,
                sqlite3_errmsg(db->cnid_sqlite_con));
        }

        free(sql);

        /* SQLite answers some failures by rolling back the transaction */
        if ((held && sqlite3_get_autocommit(db->cnid_sqlite_con))
                || sqlite3_exec(db->cnid_sqlite_con,
                                "ROLLBACK TO name_index; RELEASE name_index;",
                                NULL, NULL, NULL) != SQLITE_OK
                || !lacking) {
            cnid_sqlite_set_errno(rc);
            return -1;
        }

        return 0;
    }

    free(sql);
    return 0;
}

/*!
 * @brief Tell whether a failure on the name index says the index is unusable
 *
 * An index another connection dropped answers SQLITE_ERROR, one that fails
 * FTS5's own checks SQLITE_CORRUPT.
 *
 * @param[in] rc  SQLite result of the prepare, step or move
 * @returns true for SQLITE_ERROR and SQLITE_CORRUPT
 */
static bool cnid_sqlite_index_broken(int rc)
{
    return (rc & 0xff) == SQLITE_ERROR || (rc & 0xff) == SQLITE_CORRUPT;
}

/*!
 * @brief Stop using the name index on this connection, and log why
 *
 * The connection's searches scan the table; the index stays for the
 * connections that can use it.
 *
 * @param[in,out] db      SQLite backend state
 * @param[in]     reason  why, for the log
 * @param[in]     remedy  what serves the index again, for the log, or NULL to
 *                        log the command that rebuilds the database
 */
static void cnid_sqlite_index_abandon(CNID_sqlite_private *db,
                                      const char *reason, const char *remedy)
{
    LOG(log_warning, logtype_cnid,
        "CNID table %s stops using its name index, which %s, so name searches "
        "read every row%s%s: %s", db->cnid_sqlite_voluuid_str, reason,
        remedy != NULL ? "; " : "", remedy != NULL ? remedy : "",
        sqlite3_errmsg(db->cnid_sqlite_con));

    if (remedy == NULL) {
        cnid_log_rebuild(db->vol, "name index error");
    }

    cnid_sqlite_index_retire(db);
}

/*!
 * @brief Prepare the name index's searches when this library reads a whole one
 *
 * The changes the log holds count as writes of the connection, so a full log
 * that other connections left moves at its next write.
 *
 * @param[in,out] db  SQLite backend state
 */
static void cnid_sqlite_index_prepare(CNID_sqlite_private *db)
{
    int objects;
    int logged;
    int rc;
    cnid_sqlite_index_retire(db);
    db->cnid_sqlite_changes = 0;

    if ((objects = cnid_sqlite_count(db, CNID_SQLITE_INDEX_OBJECTS_SQL))
            == 0) {
        return;
    }

    if (objects < 0) {
        LOG(log_warning, logtype_cnid,
            "CNID table %s cannot tell whether it holds a name index, so this "
            "connection's name searches read every row: %s",
            db->cnid_sqlite_voluuid_str, sqlite3_errmsg(db->cnid_sqlite_con));
        return;
    }

    if (objects != CNID_SQLITE_INDEX_OBJECTS) {
        LOG(log_warning, logtype_cnid,
            "CNID table %s holds an incomplete name index, so name searches "
            "read every row", db->cnid_sqlite_voluuid_str);
        return;
    }

    rc = cnid_sqlite_index_stmt(db, 1, &db->cnid_find_index_stmt[0]);

    if (rc != SQLITE_OK) {
        if (cnid_sqlite_index_broken(rc)) {
            cnid_sqlite_index_abandon(db, "this SQLite library cannot read",
                                      "a netatalk with SQLite 3.34 or later "
                                      "and FTS5 reads it");
        } else {
            LOG(log_warning, logtype_cnid,
                "CNID table %s cannot prepare the searches through its name "
                "index, so this connection's name searches read every row: %s",
                db->cnid_sqlite_voluuid_str,
                sqlite3_errmsg(db->cnid_sqlite_con));
            cnid_sqlite_index_retire(db);
        }

        return;
    }

    logged = cnid_sqlite_count(db, CNID_SQLITE_INDEX_LOGGED_SQL);
    db->cnid_sqlite_changes = logged > 0 ? (unsigned int)logged : 0;
}

/*!
 * @brief Count a write; at a batch, move the lowest logged Ids into the index
 *
 * The changes the log still holds after a move count as writes again, so a
 * larger log moves on the next writes. A move that says the index is broken
 * ends the connection's use of it; after any other failure, a COMMIT's
 * included, the changes stay logged for CNID_SQLITE_INDEX_BATCH more writes.
 * errno is kept.
 *
 * @param[in,out] db  SQLite backend state
 */
static void cnid_sqlite_index_changed(CNID_sqlite_private *db)
{
    const int saved_errno = errno;
    char *sql = NULL;
    int owned = 0;
    int logged;
    int rc = SQLITE_NOMEM;

    if (db->cnid_find_index_stmt[0] == NULL
            || ++db->cnid_sqlite_changes < CNID_SQLITE_INDEX_BATCH) {
        return;
    }

    if (asprintf(&sql, CNID_SQLITE_INDEX_UPDATE_SQL,
                 db->cnid_sqlite_voluuid_str, CNID_SQLITE_INDEX_MOVE) < 0) {
        sql = NULL;
    } else if (cnid_sqlite_begin(db->cnid_sqlite_con, &owned) == 0
               && (rc = sqlite3_exec(db->cnid_sqlite_con, sql, NULL, NULL,
                                     NULL)) == SQLITE_OK
               && cnid_sqlite_commit(db->cnid_sqlite_con, &owned) != 0) {
        rc = SQLITE_BUSY;
    }

    /* log sqlite3_errmsg() before the rollback replaces it */
    if (cnid_sqlite_index_broken(rc)) {
        cnid_sqlite_index_abandon(db, "a move of its changes failed on", NULL);
    } else if (rc != SQLITE_OK) {
        LOG(log_warning, logtype_cnid,
            "the name index of CNID table %s falls behind its writes: %s",
            db->cnid_sqlite_voluuid_str, sqlite3_errmsg(db->cnid_sqlite_con));
        db->cnid_sqlite_changes = 0;
    }

    cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
    free(sql);

    if (rc == SQLITE_OK) {
        logged = cnid_sqlite_count(db, CNID_SQLITE_INDEX_LOGGED_SQL);
        db->cnid_sqlite_changes = logged > 0 ? (unsigned int)logged : 0;
    }

    errno = saved_errno;
}

/*!
 * @brief Tell whether the name index narrows a search for a seed
 *
 * The trigram index needs 3 characters in a row free of the wildcards of its
 * pattern; without them it reads every name it holds, slower than the table
 * scan. A pattern longer than the connection's limit for a GLOB pattern
 * fails each candidate's check against the index's copy of its name, so it
 * takes the scan too.
 *
 * @param[in] db    SQLite backend state
 * @param[in] seed  the seed
 * @returns true when the index pattern holds such a run within the limit
 */
static bool cnid_sqlite_indexable(const CNID_sqlite_private *db,
                                  const struct sl_name_pattern *seed)
{
    const char *glob = sl_name_pattern_index_glob(seed);
    const unsigned char *c = (const unsigned char *)glob;
    int run = 0;

    if (strlen(glob) > (size_t)sqlite3_limit(db->cnid_sqlite_con,
                                             SQLITE_LIMIT_LIKE_PATTERN_LENGTH,
                                             -1)) {
        return false;
    }

    for (; *c != '\0'; c++) {
        if (*c == '*' || *c == '?') {
            run = 0;
        } else if ((*c & 0xc0) != 0x80 && ++run == 3) {
            return true;
        }
    }

    return false;
}

/*!
 * @brief cnid_find_narrows: whether the name index narrows a search by a seed
 *
 * @param[in] cdb   CNID database
 * @param[in] seed  the seed
 * @returns true when the connection reads the index and
 *          cnid_sqlite_indexable() takes the seed
 */
static bool cnid_sqlite_find_narrows(struct _cnid_db *cdb,
                                     const struct sl_name_pattern *seed)
{
    const CNID_sqlite_private *db = cdb->cnid_db_private;
    return db->cnid_find_index_stmt[0] != NULL
           && cnid_sqlite_indexable(db, seed);
}

/* The schema check's database: a TEMP copy's AUTOINCREMENT would leave a
 * temp.sqlite_sequence that the unqualified sqlite_sequence then names */
#define CNID_SQLITE_CHECK_DB "netatalk_check"

/*!
 * @brief Create the volume's table where missing, or the schema check's copy
 *
 * @param[in] db    SQLite backend state
 * @param[in] copy  whether to create the copy, in CNID_SQLITE_CHECK_DB
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_create_table(const CNID_sqlite_private *db, bool copy)
{
    char *sql = NULL;
    int ret;

    if (asprintf(&sql, "CREATE TABLE IF NOT EXISTS %s\"%s\" ("
                       "Id INTEGER PRIMARY KEY AUTOINCREMENT,"
                       "Name VARCHAR(255) NOT NULL,"
                       "Did INTEGER NOT NULL,"
                       "DevNo INTEGER NOT NULL,"
                       "InodeNo INTEGER NOT NULL,"
                       "UNIQUE (Did, Name),"
                       "UNIQUE (DevNo, InodeNo)"
                       ");", copy ? CNID_SQLITE_CHECK_DB "." : "",
                 db->cnid_sqlite_voluuid_str) < 0) {
        errno = CNID_ERR_BUSY;
        return -1;
    }

    ret = cnid_sqlite_execute(db->cnid_sqlite_con, sql);
    free(sql);
    return ret;
}

/*!
 * @brief Name an index's columns in order
 *
 * @param[in] db      SQLite backend state
 * @param[in] schema  the index's schema, "main" or CNID_SQLITE_CHECK_DB
 * @param[in] index   the index
 * @returns the names, comma-separated, to sqlite3_free(), or NULL when the
 *          pragma fails or memory runs out
 */
static char *cnid_sqlite_index_columns(const CNID_sqlite_private *db,
                                       const char *schema, const char *index)
{
    char *sql = sqlite3_mprintf("PRAGMA %s.index_info(%Q)", schema, index);
    char *cols = sqlite3_mprintf("%s", "");
    sqlite3_stmt *stmt = NULL;
    int rc = SQLITE_ERROR;

    if (sql != NULL && cols != NULL
            && sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, &stmt, NULL)
            == SQLITE_OK) {
        /* seqno, cid, name */
        while (cols != NULL && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            cols = sqlite3_mprintf("%z%s%s", cols, cols[0] != '\0' ? ", " : "",
                                   (const char *)sqlite3_column_text(stmt, 2));
        }
    }

    sqlite3_finalize(stmt);
    sqlite3_free(sql);

    if (rc != SQLITE_DONE) {
        sqlite3_free(cols);
        return NULL;
    }

    return cols;
}

/*!
 * @brief Describe a table's columns or its indexes in SQLite's words
 *
 * An index's name does not count: SQLite names a constraint's index after
 * its table.
 *
 * @param[in]  db       SQLite backend state
 * @param[in]  indexes  whether the lines describe the indexes
 * @param[in]  schema   "main" or CNID_SQLITE_CHECK_DB
 * @param[out] lines    receives CNID_SCHEMA_LINES lines at most, each to
 *                      sqlite3_free()
 * @returns the number of lines, or -1 when a pragma fails or memory runs out
 */
static int cnid_sqlite_schema_lines(const CNID_sqlite_private *db,
                                    bool indexes, const char *schema,
                                    char **lines)
{
    char *sql = sqlite3_mprintf("PRAGMA %s.%s(\"%w\")", schema,
                                indexes ? "index_list" : "table_xinfo",
                                db->cnid_sqlite_voluuid_str);
    sqlite3_stmt *stmt = NULL;
    int rc = SQLITE_ERROR;
    int n = 0;

    if (sql == NULL
            || sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, &stmt, NULL)
            != SQLITE_OK) {
        n = -1;
    }

    while (n >= 0 && n < CNID_SCHEMA_LINES
            && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (indexes) {
            /* seq, name, unique, origin, partial */
            const char *index = (const char *)sqlite3_column_text(stmt, 1);
            const char *kind = sqlite3_column_int(stmt, 2) ? "unique"
                               : "plain";
            const char *part = sqlite3_column_int(stmt, 4) ? ", partial" : "";
            char *cols = cnid_sqlite_index_columns(db, schema, index);
            lines[n] = NULL;

            if (cols != NULL) {
                lines[n] = sqlite3_mprintf("%s index (%s), origin %s%s", kind,
                                           cols,
                                           (const char *)
                                           sqlite3_column_text(stmt, 3), part);
                sqlite3_free(cols);
            }
        } else {
            /* cid, name, type, notnull, dflt_value, pk, hidden */
            lines[n] = sqlite3_mprintf("column %s %s%s, default %Q%s",
                                       (const char *)sqlite3_column_text(stmt, 1),
                                       (const char *)sqlite3_column_text(stmt, 2),
                                       sqlite3_column_int(stmt, 3)
                                       ? " NOT NULL" : "",
                                       (const char *)sqlite3_column_text(stmt, 4),
                                       sqlite3_column_int(stmt, 5) > 0
                                       ? ", in the primary key" : "");
        }

        if (lines[n] == NULL) {
            break;
        }

        n++;
    }

    if (n >= 0 && n < CNID_SCHEMA_LINES && rc != SQLITE_DONE) {
        while (n > 0) {
            sqlite3_free(lines[--n]);
        }

        n = -1;
    }

    sqlite3_finalize(stmt);
    sqlite3_free(sql);
    return n;
}

/*!
 * @brief Tell whether this SQLite library makes a trigram full-text table
 *
 * @param[in] db  SQLite backend state, the schema check's database attached
 * @returns true when a trigram table creates there
 */
static bool cnid_sqlite_trigram(const CNID_sqlite_private *db)
{
    return sqlite3_exec(db->cnid_sqlite_con,
                        "CREATE VIRTUAL TABLE " CNID_SQLITE_CHECK_DB ".probe "
                        "USING fts5(n, tokenize='trigram');"
                        "DROP TABLE " CNID_SQLITE_CHECK_DB ".probe;", NULL,
                        NULL, NULL) == SQLITE_OK;
}

/*!
 * @brief Check the volume's table and name index, and log the rebuild where
 *        they differ from the wanted ones
 *
 * The name index is missing when none of its objects exists on a library that
 * makes it, and damaged when only some exist or one is of the wrong kind.
 *
 * @param[in] db  SQLite backend state
 */
static void cnid_sqlite_check_schema(const CNID_sqlite_private *db)
{
    char *live[CNID_SCHEMA_LINES];
    char *want[CNID_SCHEMA_LINES];
    char what[512];
    bool differs = false;
    const bool attached = sqlite3_exec(db->cnid_sqlite_con,
                                       "ATTACH DATABASE ':memory:' AS "
                                       CNID_SQLITE_CHECK_DB, NULL, NULL,
                                       NULL) == SQLITE_OK;
    bool ran = attached && cnid_sqlite_create_table(db, true) == 0;

    for (int indexes = 0; ran && !differs && indexes < 2; indexes++) {
        const int nlive = cnid_sqlite_schema_lines(db, indexes, "main", live);
        const int nwant = nlive < 0 ? -1
                          : cnid_sqlite_schema_lines(db, indexes,
                                                     CNID_SQLITE_CHECK_DB, want);

        if (nlive < 0 || nwant < 0) {
            ran = false;
        } else {
            differs = cnid_schema_differ(live, nlive, want, nwant, what,
                                         sizeof(what));
        }

        for (int i = 0; i < nlive; i++) {
            sqlite3_free(live[i]);
        }

        for (int i = 0; i < nwant; i++) {
            sqlite3_free(want[i]);
        }
    }

    if (ran && !differs) {
        const int objects = cnid_sqlite_count(db,
                                              CNID_SQLITE_INDEX_OBJECTS_SQL);
        const int sound = cnid_sqlite_count(db, CNID_SQLITE_INDEX_SOUND_SQL);

        if (objects < 0 || sound < 0) {
            ran = false;
        } else if (objects == 0 && cnid_sqlite_trigram(db)) {
            snprintf(what, sizeof(what), "missing name index");
            differs = true;
        } else if (objects > 0 && (objects != CNID_SQLITE_INDEX_OBJECTS
                                   || sound != CNID_SQLITE_INDEX_OBJECTS)) {
            snprintf(what, sizeof(what),
                     "damaged name index: %d of %d objects, %d valid", objects,
                     CNID_SQLITE_INDEX_OBJECTS, sound);
            differs = true;
        }
    }

    if (!ran) {
        LOG(log_warning, logtype_cnid,
            "CNID schema check failed on volume '%s': %s",
            db->vol->v_localname, sqlite3_errmsg(db->cnid_sqlite_con));
    } else if (differs) {
        cnid_log_rebuild(db->vol, what);
    }

    if (attached) {
        (void)sqlite3_exec(db->cnid_sqlite_con,
                           "DETACH DATABASE " CNID_SQLITE_CHECK_DB, NULL, NULL,
                           NULL);
    }
}

/*!
 * @brief Empty the volume's table and restart its CNIDs at CNID_START
 *
 * It runs inside the caller's transaction. Dropping the name index first keeps
 * the emptying out of its change log; the index is rebuilt after.
 *
 * @param[in] db        SQLite backend state
 * @param[in] recreate  true to drop the table and create it again, false to
 *                      delete its rows
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_empty_table(CNID_sqlite_private *db, bool recreate)
{
    EC_INIT;
    char *sql = NULL;
    EC_NEG1(cnid_sqlite_index_drop(db->cnid_sqlite_con,
                                   db->cnid_sqlite_voluuid_str));

    if (asprintf(&sql, "%s \"%s\"", recreate ? "DROP TABLE IF EXISTS"
                 : "DELETE FROM", db->cnid_sqlite_voluuid_str) < 0) {
        sql = NULL;
        errno = CNID_ERR_BUSY;
        EC_FAIL;
    }

    EC_NEG1(cnid_sqlite_execute(db->cnid_sqlite_con, sql));

    if (recreate) {
        EC_NEG1(cnid_sqlite_create_table(db, false));
    }

    EC_NEG1(cnid_sqlite_delete_sequence_row(db->cnid_sqlite_con,
                                            db->cnid_sqlite_voluuid_str));
    EC_NEG1(cnid_sqlite_seed_sequence(db));
    EC_NEG1(cnid_sqlite_index_create(db));
EC_CLEANUP:
    free(sql);
    EC_EXIT;
}

/*!
 * @brief Remove a CNID from the SQLite table
 *
 * @param[in] cdb  CNID database
 * @param[in] id   CNID in network order, not 0
 * @returns 0, or -1 with errno classified
 */
int cnid_sqlite_delete(struct _cnid_db *cdb, const cnid_t id)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    int sqlite_return;

    if (!cdb || !(db = cdb->cnid_db_private) || !id) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_delete: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_delete(id: %" PRIu32 "): BEGIN", ntohl(id));

    if (!cnid_sqlite_stmt_ready(db->cnid_delete_stmt, "cnid_sqlite_delete")) {
        EC_FAIL;
    }

    sqlite3_reset(db->cnid_delete_stmt);
    sqlite3_clear_bindings(db->cnid_delete_stmt);
    sqlite3_bind_int64(db->cnid_delete_stmt, 1, ntohl(id));
    sqlite_return = sqlite3_step(db->cnid_delete_stmt);

    if (sqlite_return != SQLITE_DONE) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_delete: sqlite query error: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(sqlite_return);
        EC_FAIL;
    }

    cnid_sqlite_index_changed(db);
EC_CLEANUP:
    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_delete(id: %" PRIu32 "): END", ntohl(id));

    if (db) {
        cnid_sqlite_stmt_reset(db->cnid_delete_stmt);
    }

    EC_EXIT;
}

/*!
 * @brief Remove a CNID's row if it records did, name, dev, ino
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID in network order, not 0
 * @param[in] did   parent the row must record, in network order
 * @param[in] name  name the row must record
 * @param[in] len   length of name
 * @param[in] dev   device the row must record
 * @param[in] ino   inode the row must record
 * @returns 1 when deleted, 0 when no row matched, or -1 with errno classified
 */
static int cnid_sqlite_delete_row(struct _cnid_db *cdb, const cnid_t id,
                                  const cnid_t did, const char *name,
                                  size_t len, uint64_t dev, uint64_t ino)
{
    CNID_sqlite_private *db = NULL;
    int sqlite_return;
    int ret = -1;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !name) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_delete_row: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (!cnid_sqlite_stmt_ready(db->cnid_delete_row_stmt,
                                "cnid_sqlite_delete_row")) {
        return -1;
    }

    sqlite3_reset(db->cnid_delete_row_stmt);
    sqlite3_clear_bindings(db->cnid_delete_row_stmt);
    sqlite3_bind_int64(db->cnid_delete_row_stmt, 1, ntohl(id));
    sqlite3_bind_int64(db->cnid_delete_row_stmt, 2, ntohl(did));
    sqlite3_bind_text(db->cnid_delete_row_stmt, 3, name, (int)len,
                      SQLITE_STATIC);
    sqlite3_bind_int64(db->cnid_delete_row_stmt, 4, (sqlite3_int64)dev);
    sqlite3_bind_int64(db->cnid_delete_row_stmt, 5, (sqlite3_int64)ino);
    sqlite_return = sqlite3_step(db->cnid_delete_row_stmt);

    if (sqlite_return == SQLITE_DONE) {
        ret = sqlite3_changes(db->cnid_sqlite_con) > 0 ? 1 : 0;
    } else {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_delete_row: sqlite query error: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(sqlite_return);
    }

    cnid_sqlite_stmt_reset(db->cnid_delete_row_stmt);

    if (ret > 0) {
        cnid_sqlite_index_changed(db);
    }

    return ret;
}

/*!
 * @brief Report a failed statement of a conditional update and roll it back
 *
 * @param[in]     db             SQLite backend state
 * @param[in]     sqlite_return  the statement's result code
 * @param[in,out] owned          owner flag of the update's transaction
 * @returns -1 with errno classified
 */
static int cnid_sqlite_update_row_failed(CNID_sqlite_private *db,
                                         int sqlite_return, int *owned)
{
    LOG(log_error, logtype_cnid, "cnid_sqlite_update_row: sqlite query error: %s",
        sqlite3_errmsg(db->cnid_sqlite_con));
    cnid_sqlite_set_errno(sqlite_return);
    cnid_sqlite_rollback(db->cnid_sqlite_con, owned);
    return -1;
}

/*!
 * @brief Give a CNID's row st's dev and ino if it records did, name, dev, ino
 *
 * The write lock spans the check, replace and the update, so other sessions'
 * writes wait; another row that records the stat's device and inode is
 * stale, as the object holds them now, and goes in the same transaction.
 *
 * @param[in] cdb      CNID database
 * @param[in] id       CNID in network order, not 0
 * @param[in] did      parent the row must record, in network order
 * @param[in] name     name the row must record
 * @param[in] len      length of name
 * @param[in] dev      device the row must record
 * @param[in] ino      inode the row must record
 * @param[in] st       stat whose device and inode the row takes
 * @param[in] replace  runs under the write lock once the row matched, or NULL
 * @param[in] arg      replace's argument
 * @returns 1 when the row changed, 0 when no row matched, or -1 with errno
 *          classified, or with replace's errno when replace failed
 */
static int cnid_sqlite_update_row(struct _cnid_db *cdb, const cnid_t id,
                                  const cnid_t did, const char *name,
                                  size_t len, uint64_t dev, uint64_t ino,
                                  const struct stat *st,
                                  cnid_replace_fn replace, void *arg)
{
    CNID_sqlite_private *db = NULL;
    sqlite3_stmt *stmt;
    uint64_t now_dev;
    int sqlite_return;
    int matched;
    int changed = 0;
    int owned = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !name || !st) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_update_row: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (!cnid_sqlite_stmt_ready(db->cnid_check_row_stmt,
                                "cnid_sqlite_update_row")
            || !cnid_sqlite_stmt_ready(db->cnid_update_row_stmt,
                                       "cnid_sqlite_update_row")
            || !cnid_sqlite_stmt_ready(db->cnid_del_devino_other_stmt,
                                       "cnid_sqlite_update_row")) {
        return -1;
    }

    /* BEGIN defers the write lock to the first write, after the check */
    if (cnid_sqlite_execute(db->cnid_sqlite_con, "BEGIN IMMEDIATE") < 0) {
        return -1;
    }

    owned = 1;
    stmt = db->cnid_check_row_stmt;
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    sqlite3_bind_int64(stmt, 1, ntohl(id));
    sqlite3_bind_int64(stmt, 2, ntohl(did));
    sqlite3_bind_text(stmt, 3, name, (int)len, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)dev);
    sqlite3_bind_int64(stmt, 5, (sqlite3_int64)ino);
    sqlite_return = sqlite3_step(stmt);
    matched = sqlite_return == SQLITE_ROW;
    cnid_sqlite_stmt_reset(stmt);

    if (!matched && sqlite_return != SQLITE_DONE) {
        return cnid_sqlite_update_row_failed(db, sqlite_return, &owned);
    }

    if (matched) {
        if (replace != NULL && replace(arg) != 0) {
            cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
            return -1;
        }

        now_dev = cnid_row_dev(cdb, st);
        stmt = db->cnid_del_devino_other_stmt;
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)now_dev);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)st->st_ino);
        sqlite3_bind_int64(stmt, 3, ntohl(id));
        sqlite_return = sqlite3_step(stmt);
        cnid_sqlite_stmt_reset(stmt);

        if (sqlite_return != SQLITE_DONE) {
            return cnid_sqlite_update_row_failed(db, sqlite_return, &owned);
        }

        /* the write lock keeps the row as the check found it */
        stmt = db->cnid_update_row_stmt;
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)now_dev);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)st->st_ino);
        sqlite3_bind_int64(stmt, 3, ntohl(id));
        sqlite_return = sqlite3_step(stmt);
        changed = sqlite3_changes(db->cnid_sqlite_con);
        cnid_sqlite_stmt_reset(stmt);

        if (sqlite_return != SQLITE_DONE) {
            return cnid_sqlite_update_row_failed(db, sqlite_return, &owned);
        }
    }

    if (cnid_sqlite_commit(db->cnid_sqlite_con, &owned) < 0) {
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
        return -1;
    }

    if (matched) {
        cnid_sqlite_index_changed(db);
    }

    return changed > 0 ? 1 : 0;
}

/*!
 * @brief Close the SQLite connection of a CNID database and free the database
 *
 * The call first folds the WAL back into the database with a TRUNCATE
 * checkpoint and no busy timeout. Readers in other sessions can make the
 * checkpoint skip, and the next close tries again.
 *
 * @param[in] cdb  CNID database, and a NULL one logs an error
 */
void cnid_sqlite_close(struct _cnid_db *cdb)
{
    CNID_sqlite_private *db;

    if (!cdb) {
        LOG(log_error, logtype_cnid,
            "cnid_close called with NULL argument !");
        return;
    }

    db = cdb->cnid_db_private;

    if (db != NULL) {
        LOG(log_debug, logtype_cnid,
            "closing database connection for volume '%s'",
            cdb->cnid_db_vol->v_localname);
        free(db->cnid_sqlite_voluuid_str);
        close_prepared_stmt(db);

        if (db->cnid_sqlite_con) {
            /* Fold the WAL back into the database so the next session starts
             * with a small one. TRUNCATE invokes the busy handler, which with
             * readers in other sessions waits the whole budget and truncates
             * nothing, so the timeout is dropped first. A skipped checkpoint is
             * retried at the next close. */
            sqlite3_busy_timeout(db->cnid_sqlite_con, 0);
            sqlite3_wal_checkpoint_v2(db->cnid_sqlite_con, NULL,
                                      SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
            sqlite3_close(db->cnid_sqlite_con);
        }

        free(db);
    }

    free(cdb);
    return;
}

/*!
 * @brief Rewrite the entry of a CNID with a new name, parent, and stat
 *
 * An UPDATE that matches no row inserts the entry with its CNID. A
 * SQLITE_CONSTRAINT collision retries once inside a transaction, after the
 * call removes the rows that hold the name and parent or the device and inode.
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID to keep
 * @param[in] st    stat of the object
 * @param[in] did   new parent CNID
 * @param[in] name  new name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns 0, or -1 with errno classified
 */
int cnid_sqlite_update(struct _cnid_db *cdb,
                       cnid_t id,
                       const struct stat *st,
                       cnid_t did, const char *name, size_t len)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    uint64_t dev = 0;
    uint64_t ino;
    int sqlite_return;
    int owned = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !st || !name) {
        if (!cdb) {
            LOG(log_error, logtype_cnid,
                "cnid_update: Parameter error: cdb is NULL");
        } else if (!db) {
            LOG(log_error, logtype_cnid,
                "cnid_update: Parameter error: db is NULL");
        } else if (!id) {
            LOG(log_error, logtype_cnid, "cnid_update: Parameter error: id is NULL");
        } else if (!st) {
            LOG(log_error, logtype_cnid,
                "cnid_update: Parameter error: st is NULL");
        } else {
            LOG(log_error, logtype_cnid,
                "cnid_update: Parameter error: name is NULL");
        }

        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_update(id: %" PRIu32 ", did: %" PRIu32 ", name: \"%s\"): BEGIN",
        ntohl(id), ntohl(did), name);

    if (!cnid_sqlite_stmt_ready(db->cnid_update_stmt, "cnid_sqlite_update")
            || !cnid_sqlite_stmt_ready(db->cnid_put_stmt, "cnid_sqlite_update")
            || !cnid_sqlite_stmt_ready(db->cnid_del_didname_stmt,
                                       "cnid_sqlite_update")
            || !cnid_sqlite_stmt_ready(db->cnid_del_devino_stmt,
                                       "cnid_sqlite_update")) {
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_update: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    dev = cnid_row_dev(cdb, st);
    ino = st->st_ino;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0) {
            /* Clearing the colliding rows and re-applying the update has to
             * be atomic: a failure in between would leave another file
             * without its CNID row */
            EC_NEG1(cnid_sqlite_begin(db->cnid_sqlite_con, &owned));
            sqlite3_reset(db->cnid_del_didname_stmt);
            sqlite3_clear_bindings(db->cnid_del_didname_stmt);
            sqlite3_bind_int64(db->cnid_del_didname_stmt, 1, ntohl(did));
            sqlite3_bind_text(db->cnid_del_didname_stmt, 2, name, (int)len,
                              SQLITE_STATIC);
            sqlite_return = sqlite3_step(db->cnid_del_didname_stmt);

            if (sqlite_return != SQLITE_DONE) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_update: clearing (Did, Name) failed: %s",
                    sqlite3_errmsg(db->cnid_sqlite_con));
                sqlite3_reset(db->cnid_del_didname_stmt);
                cnid_sqlite_set_errno(sqlite_return);
                EC_FAIL;
            }

            sqlite3_reset(db->cnid_del_didname_stmt);
            sqlite3_reset(db->cnid_del_devino_stmt);
            sqlite3_clear_bindings(db->cnid_del_devino_stmt);
            sqlite3_bind_int64(db->cnid_del_devino_stmt, 1, dev);
            sqlite3_bind_int64(db->cnid_del_devino_stmt, 2, ino);
            sqlite_return = sqlite3_step(db->cnid_del_devino_stmt);

            if (sqlite_return != SQLITE_DONE) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_update: clearing (DevNo, InodeNo) failed: %s",
                    sqlite3_errmsg(db->cnid_sqlite_con));
                sqlite3_reset(db->cnid_del_devino_stmt);
                cnid_sqlite_set_errno(sqlite_return);
                EC_FAIL;
            }

            sqlite3_reset(db->cnid_del_devino_stmt);
        }

        sqlite3_reset(db->cnid_update_stmt);
        sqlite3_clear_bindings(db->cnid_update_stmt);
        sqlite3_bind_text(db->cnid_update_stmt, 1, name, (int)len,
                          SQLITE_STATIC);
        sqlite3_bind_int64(db->cnid_update_stmt, 2, ntohl(did));
        sqlite3_bind_int64(db->cnid_update_stmt, 3, dev);
        sqlite3_bind_int64(db->cnid_update_stmt, 4, ino);
        sqlite3_bind_int64(db->cnid_update_stmt, 5, ntohl(id));
        sqlite_return = sqlite3_step(db->cnid_update_stmt);
        sqlite3_reset(db->cnid_update_stmt);

        if (sqlite_return == SQLITE_DONE) {
            if (sqlite3_changes(db->cnid_sqlite_con) != 0) {
                break;
            }

            /* The UPDATE matched nothing, so no row holds this Id: reinsert */
            sqlite3_reset(db->cnid_put_stmt);
            sqlite3_clear_bindings(db->cnid_put_stmt);
            sqlite3_bind_int64(db->cnid_put_stmt, 1, ntohl(id));
            sqlite3_bind_text(db->cnid_put_stmt, 2, name, (int)len,
                              SQLITE_STATIC);
            sqlite3_bind_int64(db->cnid_put_stmt, 3, ntohl(did));
            sqlite3_bind_int64(db->cnid_put_stmt, 4, dev);
            sqlite3_bind_int64(db->cnid_put_stmt, 5, ino);
            sqlite_return = sqlite3_step(db->cnid_put_stmt);
            sqlite3_reset(db->cnid_put_stmt);

            if (sqlite_return == SQLITE_DONE) {
                break;
            }
        }

        /* Only a unique-key collision is worth a second attempt, and only
         * once: the next pass clears the colliding rows first */
        if ((sqlite_return & 0xff) != SQLITE_CONSTRAINT || attempt > 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_update: sqlite query error: %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            cnid_sqlite_set_errno(sqlite_return);
            EC_FAIL;
        }
    }

    if (owned) {
        EC_NEG1(cnid_sqlite_commit(db->cnid_sqlite_con, &owned));
    }

    cnid_sqlite_index_changed(db);
EC_CLEANUP:

    if (db) {
        LOG(log_maxdebug, logtype_cnid,
            "cnid_sqlite_update(id: %" PRIu32 ", did: %" PRIu32 ", name: \"%s\"): END",
            ntohl(id), ntohl(did), name);
        cnid_sqlite_stmt_reset(db->cnid_put_stmt);
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
    }

    EC_EXIT;
}

/*!
 * @brief Find the CNID of an object by name and parent or by device and inode
 *
 * Extra matching rows are stale: each goes while it still records what the
 * call read, or by its ID alone where its parent is outside the CNID range,
 * and the call reports CNID_ERR_NOTFOUND. One whose ID is outside the range
 * stays, and the call reports CNID_ERR_CORRUPT, as for a found row with an ID
 * or parent outside the range.
 *
 * A row with another name or parent means a server-side move or a reused
 * inode. When its CNID equals the hint of the current add, the row takes the
 * new name and parent. Otherwise, and for a row with another device or inode,
 * the row goes while it still records what the call read, and the call
 * reports CNID_ERR_NOTFOUND: cnid_sqlite_add inserts a new entry, or meets a
 * row another session changed meanwhile and repeats the lookup.
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory, at least 2
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns the CNID, or CNID_INVALID with errno classified
 */
cnid_t cnid_sqlite_lookup(struct _cnid_db *cdb, const struct stat *st,
                          cnid_t did, const char *name, size_t len)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    cnid_t id = CNID_INVALID;
    uint64_t dev = 0;
    uint64_t ino;
    cnid_t hint = CNID_INVALID;
    const unsigned char *retname;
    cnid_t retid;
    uint64_t retdid;
    int sqlite_return;
    char lookup_result_name[MAXPATHLEN];
    uint64_t lookup_result_id;
    uint64_t lookup_result_did;
    uint64_t lookup_result_dev;
    uint64_t lookup_result_ino;

    if (!cdb || !st || !name || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_lookup: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    if (!cnid_sqlite_stmt_ready(db->cnid_lookup_stmt, "cnid_sqlite_lookup")) {
        EC_FAIL;
    }

    ino = st->st_ino;
    hint = db->cnid_sqlite_hint;
    dev = cnid_row_dev(cdb, st);
    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_lookup(did: %" PRIu32 ", name: \"%s\", hint: %" PRIu32 "): BEGIN",
        ntohl(did), name, ntohl(hint));

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_lookup: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    if (ntohl(did) < 2) {
        LOG(log_warning, logtype_cnid,
            "cnid_sqlite_lookup: not looking up illegal did: %" PRIu32, ntohl(did));
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    sqlite3_reset(db->cnid_lookup_stmt);
    sqlite3_clear_bindings(db->cnid_lookup_stmt);
    sqlite3_bind_text(db->cnid_lookup_stmt, 1, name, (int)len, SQLITE_STATIC);
    sqlite3_bind_int64(db->cnid_lookup_stmt, 2, ntohl(did));
    sqlite3_bind_int64(db->cnid_lookup_stmt, 3, dev);
    sqlite3_bind_int64(db->cnid_lookup_stmt, 4, ino);
    sqlite_return = sqlite3_step(db->cnid_lookup_stmt);

    if (sqlite_return == SQLITE_DONE) {
        /* Not found (no rows) */
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup: name: '%s', did: %u is not in the CNID database",
            name, ntohl(did));
        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    } else if (sqlite_return != SQLITE_ROW) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_lookup: sqlite query error (1): %s - %i",
            sqlite3_errmsg(db->cnid_sqlite_con), sqlite_return);
        cnid_sqlite_set_errno(sqlite_return);
        EC_FAIL;
    }

    /* got at least one row, store result in lookup_result_X */
    lookup_result_id = sqlite3_column_int64(db->cnid_lookup_stmt, 0);
    lookup_result_did = sqlite3_column_int64(db->cnid_lookup_stmt, 1);
    retname = sqlite3_column_text(db->cnid_lookup_stmt, 2);

    if (retname) {
        strlcpy(lookup_result_name, (const char *)retname, MAXPATHLEN);
    } else {
        lookup_result_name[0] = '\0';
    }

    lookup_result_dev = sqlite3_column_int64(db->cnid_lookup_stmt, 3);
    lookup_result_ino = sqlite3_column_int64(db->cnid_lookup_stmt, 4);
    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_lookup: id=%" PRIu64 ", did=%" PRIu64 ", name=%s, dev=%" PRIu64
        ", ino=%" PRIu64,
        lookup_result_id, lookup_result_did, lookup_result_name,
        lookup_result_dev, lookup_result_ino);
    /* Check for additional rows; collect them first, delete once the
     * statement is reset. Deleting mid-SELECT mutates the table under the
     * active cursor, whose remaining row order is then unspecified. The two
     * UNIQUE indexes bound the query to one row per disjunct, so the buffer
     * only has to hold the surplus one; a larger count is logged and cleaned
     * up over successive lookups. */
    int row_count = 1;
    int delete_errno = 0;
    struct {
        uint64_t id;
        uint64_t did;
        uint64_t dev;
        uint64_t ino;
        char name[MAXPATHLEN];
    } extras[2];
    int extra_count = 0;

    while ((sqlite_return = sqlite3_step(db->cnid_lookup_stmt)) == SQLITE_ROW) {
        if (extra_count < (int)(sizeof(extras) / sizeof(extras[0]))) {
            sqlite3_stmt *stmt = db->cnid_lookup_stmt;
            const unsigned char *extra_name = sqlite3_column_text(stmt, 2);
            extras[extra_count].id = sqlite3_column_int64(stmt, 0);
            extras[extra_count].did = sqlite3_column_int64(stmt, 1);
            extras[extra_count].dev = sqlite3_column_int64(stmt, 3);
            extras[extra_count].ino = sqlite3_column_int64(stmt, 4);
            strlcpy(extras[extra_count].name,
                    extra_name ? (const char *)extra_name : "",
                    sizeof(extras[extra_count].name));
            extra_count++;
        }

        row_count++;
    }

    if (sqlite_return != SQLITE_DONE) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_lookup: sqlite query error (step): %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(sqlite_return);
        EC_FAIL;
    }

    sqlite3_reset(db->cnid_lookup_stmt);

    for (int i = 0; i < extra_count; i++) {
        int gone;

        /* the deletes take 32-bit CNIDs: a row with an id out of range stays,
         * and one with a parent out of range goes by its id alone, as no
         * session rewrites a row whose parent no CNID names */
        if (!cnid_sqlite_rowid_ok(extras[i].id)) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_lookup: out of range duplicate id %" PRIu64
                " for did: %u, name: '%s', not deleted",
                extras[i].id, ntohl(did), name);
            delete_errno = CNID_ERR_CORRUPT;
            continue;
        }

        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup: multiple matches for did: %u, name: '%s', deleting extra id: %"
            PRIu64,
            ntohl(did), name, extras[i].id);

        if (!cnid_sqlite_rowid_ok(extras[i].did)) {
            gone = cnid_sqlite_delete(cdb, htonl((cnid_t)extras[i].id));
        } else {
            /* a row another session changed since the read stays */
            gone = cnid_sqlite_delete_row(cdb, htonl((cnid_t)extras[i].id),
                                          htonl((cnid_t)extras[i].did),
                                          extras[i].name,
                                          strlen(extras[i].name),
                                          extras[i].dev, extras[i].ino);
        }

        if (gone < 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_lookup: sqlite query error (delete extra): %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            delete_errno = errno;
        }
    }

    /* row_count, not extra_count: extras saturates at its size */
    if (row_count > 1) {
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup: deleted %d duplicate rows for did: %u, name: '%s'",
            row_count - 1, ntohl(did), name);

        if (delete_errno != 0) {
            /* Latched at the failure: a later successful delete enters the VFS,
             * which can overwrite errno */
            errno = delete_errno;
            EC_FAIL;
        }

        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    }

    /* Did is range-checked with Id: a truncated Did can equal the queried did,
     * passing the comparison below on a row cnid_sqlite_resolve() calls corrupt */
    if (!cnid_sqlite_rowid_ok(lookup_result_id)
            || !cnid_sqlite_rowid_ok(lookup_result_did)) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_lookup: Invalid/corrupt row: id=%" PRIu64 ", did=%" PRIu64
            ", name='%s', dev=%" PRIu64 ", ino=%" PRIu64,
            lookup_result_id, lookup_result_did, lookup_result_name,
            lookup_result_dev, lookup_result_ino);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

    retid = htonl((uint32_t)lookup_result_id);
    retdid = htonl((uint32_t)lookup_result_did);

    if (retdid != did || STRCMP(lookup_result_name, !=, name)) {
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup(CNID %" PRIu32 ", hint %" PRIu32 ", DID: %" PRIu32
            ", name: \"%s\"): server side mv oder reused inode",
            retdid, ntohl(hint), ntohl(did), name);

        /* a row another session changed since the read stays */
        if (hint != retid) {
            if (cnid_sqlite_delete_row(cdb, retid, (cnid_t)retdid,
                                       lookup_result_name,
                                       strlen(lookup_result_name),
                                       lookup_result_dev,
                                       lookup_result_ino) < 0) {
                /* errno holds the delete's classification and is passed through */
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_lookup: sqlite query error (hint delete): %s",
                    sqlite3_errmsg(db->cnid_sqlite_con));
                EC_FAIL;
            }

            errno = CNID_ERR_NOTFOUND;
            EC_FAIL;
        }

        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup: server side mv, got hint, updating");

        if (cnid_sqlite_update(cdb, retid, st, did, name, len) != 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_lookup: sqlite query error (update): %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            EC_FAIL;
        }

        id = retid;
    } else if (lookup_result_dev != dev || lookup_result_ino != ino) {
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_lookup(DID:%u, name: \"%s\"): changed dev/ino",
            ntohl(did), name);

        if (cnid_sqlite_delete_row(cdb, retid, (cnid_t)retdid,
                                   lookup_result_name,
                                   strlen(lookup_result_name),
                                   lookup_result_dev, lookup_result_ino) < 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_lookup: sqlite query error (delete): %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            EC_FAIL;
        }

        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    } else {
        /* everything is good */
        id = retid;
    }

EC_CLEANUP:

    if (db) {
        LOG(log_maxdebug, logtype_cnid,
            "cnid_sqlite_lookup(id: %" PRIu32 ", did: %" PRIu32 ", name: \"%s\"): END",
            ntohl(id), ntohl(did), name);
        cnid_sqlite_stmt_reset(db->cnid_lookup_stmt);
    }

    if (ret != 0) {
        id = CNID_INVALID;
    }

    return id;
}

/*!
 * @brief Find the CNID of an object or add a new entry for it
 *
 * A failed lookup leads to an insert only on CNID_ERR_NOTFOUND. The call
 * refuses an empty name, a parent of 0, or an inode of 0. A usable hint goes
 * in as an explicit rowid, unless a depletion emptied the table before.
 * SQLITE_CONSTRAINT from a racing session drops the hint and repeats the
 * lookup, up to CNID_SQLITE_ADD_ATTEMPTS times.
 *
 * Near CNID_SQLITE_MAX_HINT the call warns once. At UINT32_MAX it empties the
 * table, reseeds the sequence, marks the volume depleted, and fails with
 * CNID_ERR_RESET, so the session ends.
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @param[in] hint  CNID from the metadata of the object, or CNID_INVALID
 * @returns the CNID, or CNID_INVALID with errno classified
 */
cnid_t cnid_sqlite_add(struct _cnid_db *cdb,
                       const struct stat *st,
                       cnid_t did,
                       const char *name, size_t len, cnid_t hint)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    cnid_t id = CNID_INVALID;
    uint64_t lastid;
    uint64_t dev = 0;
    uint64_t ino;
    int sqlite_return;
    int owned = 0;
    int attempts = 0;
    uint64_t stmt_param_id;
    uint64_t stmt_param_did;
    uint64_t stmt_param_dev;
    uint64_t stmt_param_ino;
    char *sql = NULL;

    if (!cdb || !(db = cdb->cnid_db_private) || !st || !name) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_add: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_add(did: %" PRIu32 ", name: \"%s\", hint: %" PRIu32 "): BEGIN",
        ntohl(did), name, ntohl(hint));

    if (!cnid_sqlite_stmt_ready(db->cnid_add_stmt, "cnid_sqlite_add")
            || !cnid_sqlite_stmt_ready(db->cnid_put_stmt, "cnid_sqlite_add")) {
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_add: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    dev = cnid_row_dev(cdb, st);
    ino = st->st_ino;
    /* The reserve gate governs inserting the hint as an explicit rowid only.
     * The raw hint still drives lookup's update-in-place vs delete-and-reinsert
     * choice: existing databases hold rows in the reserve range, and a
     * server-side move must not renumber them. */
    bool hint_insertable = hint != CNID_INVALID && cnid_sqlite_hint_usable(hint);

    if (hint != CNID_INVALID && !hint_insertable) {
        /* A scan over a volume whose AppleDouble metadata is uniformly out of
         * range would log this per file, so only the first is a warning */
        if (db->cnid_sqlite_flags & CNID_SQLITE_FLAG_HINT_RANGE_LOGGED) {
            LOG(log_debug, logtype_cnid,
                "cnid_sqlite_add: not inserting out-of-range CNID hint %" PRIu32
                " for name: \"%s\"", ntohl(hint), name);
        } else {
            db->cnid_sqlite_flags |= CNID_SQLITE_FLAG_HINT_RANGE_LOGGED;
            LOG(log_warning, logtype_cnid,
                "cnid_sqlite_add: not inserting out-of-range CNID hint %" PRIu32
                " for name: \"%s\" (further occurrences logged at debug level)",
                ntohl(hint), name);
        }
    }

    db->cnid_sqlite_hint = hint;

    do {
        id = cnid_sqlite_lookup(cdb, st, did, name, len);
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_add: lookup returned id=%" PRIu32 ", errno=%d", ntohl(id), errno);

        if (id == CNID_INVALID) {
            /* Only a "not in the database" answer is resolvable by inserting.
             * Any other classification passes to the caller unchanged. */
            if (errno != CNID_ERR_NOTFOUND) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_add: lookup failed for did: %" PRIu32
                    ", name: \"%s\", errno=%d", ntohl(did), name, errno);
                EC_FAIL;
            }

            stmt_param_did = ntohl(did);
            stmt_param_dev = dev;
            stmt_param_ino = ino;
            LOG(log_debug, logtype_cnid,
                "cnid_sqlite_add: binding name='%s', did=%" PRIu64 ", dev=%" PRIu64 ", ino=%"
                PRIu64,
                name, stmt_param_did, stmt_param_dev, stmt_param_ino);

            if (name[0] == '\0' ||
                    stmt_param_did == 0 ||
                    stmt_param_ino == 0) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_add: Refusing to insert invalid/empty entry");
                errno = CNID_ERR_PARAM;
                EC_FAIL;
            }

            EC_NEG1(cnid_sqlite_begin(db->cnid_sqlite_con, &owned));

            /*
             * If the CNID set has previously overflowed
             * (CNID_SQLITE_FLAG_DEPLETED flag) ignore the CNID "hint"
             * read from AppleDouble or Extended Attributes.
             */
            if (!hint_insertable
                    || (db->cnid_sqlite_flags & CNID_SQLITE_FLAG_DEPLETED)) {
                LOG(log_debug, logtype_cnid,
                    "cnid_sqlite_add: not inserting the CNID hint: out of range, "
                    "depleted set, or not set");
                sqlite3_reset(db->cnid_add_stmt);
                sqlite3_clear_bindings(db->cnid_add_stmt);
                sqlite3_bind_text(db->cnid_add_stmt, 1, name, (int)len,
                                  SQLITE_STATIC);
                sqlite3_bind_int64(db->cnid_add_stmt, 2, stmt_param_did);
                sqlite3_bind_int64(db->cnid_add_stmt, 3, stmt_param_dev);
                sqlite3_bind_int64(db->cnid_add_stmt, 4, stmt_param_ino);
                sqlite_return = sqlite3_step(db->cnid_add_stmt);

                if ((sqlite_return & 0xff) == SQLITE_BUSY) {
                    LOG(log_warning, logtype_cnid,
                        "cnid_sqlite_add: database still locked after %d ms",
                        CNID_SQLITE_BUSY_TIMEOUT);
                }
            } else {
                stmt_param_id = ntohl(db->cnid_sqlite_hint);
                sqlite3_reset(db->cnid_put_stmt);
                sqlite3_clear_bindings(db->cnid_put_stmt);
                sqlite3_bind_int64(db->cnid_put_stmt, 1, stmt_param_id);
                sqlite3_bind_text(db->cnid_put_stmt, 2, name, (int)len,
                                  SQLITE_STATIC);
                sqlite3_bind_int64(db->cnid_put_stmt, 3, stmt_param_did);
                sqlite3_bind_int64(db->cnid_put_stmt, 4, stmt_param_dev);
                sqlite3_bind_int64(db->cnid_put_stmt, 5, stmt_param_ino);
                sqlite_return = sqlite3_step(db->cnid_put_stmt);

                if ((sqlite_return & 0xff) == SQLITE_BUSY) {
                    LOG(log_warning, logtype_cnid,
                        "cnid_sqlite_add: database still locked after %d ms",
                        CNID_SQLITE_BUSY_TIMEOUT);
                }
            }

            if (sqlite_return == SQLITE_DONE) {
                EC_NEG1(cnid_sqlite_commit(db->cnid_sqlite_con, &owned));
            } else {
                cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);

                if ((sqlite_return & 0xff) == SQLITE_CONSTRAINT) {
                    LOG(log_debug, logtype_cnid,
                        "cnid_sqlite_add: Unique constraint violation for combinations of: (name=%s, did=%"
                        PRIu32 ") or (dev=%" PRIu64 ", ino=%" PRIu64 ")", name, ntohl(did),
                        dev, ino);
                    db->cnid_sqlite_hint = CNID_INVALID;
                    hint_insertable = false;
                    continue;
                } else {
                    LOG(log_error, logtype_cnid,
                        "cnid_sqlite_add: sqlite query error: %s",
                        sqlite3_errmsg(db->cnid_sqlite_con));
                    cnid_sqlite_set_errno(sqlite_return);
                    EC_FAIL;
                }
            }

            lastid = sqlite3_last_insert_rowid(db->cnid_sqlite_con);

            if (lastid >= (uint64_t) CNID_SQLITE_MAX_HINT
                    && !(db->cnid_sqlite_flags & CNID_SQLITE_FLAG_NEAR_DEPLETION)) {
                db->cnid_sqlite_flags |= CNID_SQLITE_FLAG_NEAR_DEPLETION;
                LOG(log_warning, logtype_cnid,
                    "cnid_sqlite_add: volume '%s' has reached CNID %" PRIu64
                    " of %" PRIu32 "; when the ceiling is reached the CNID table "
                    "is emptied and every session on the volume is "
                    "disconnected. Rebuild with dbd to reclaim the range gracefully.",
                    cdb->cnid_db_vol->v_localname, lastid, UINT32_MAX);
            }

            if (lastid >= (uint64_t) UINT32_MAX) {
                /* CNID set is depleted, restart from scratch */
                LOG(log_warning, logtype_cnid,
                    "cnid_sqlite_add: CNID set is depleted, emptying the CNID "
                    "table for volume '%s'; entries are rebuilt on access",
                    cdb->cnid_db_vol->v_localname);
                EC_NEG1(cnid_sqlite_begin(db->cnid_sqlite_con, &owned));
                EC_NEG1(asprintf(&sql, "UPDATE volumes SET Depleted = 1 WHERE VolUUID = '%s'",
                                 db->cnid_sqlite_voluuid_str));

                if (cnid_sqlite_execute(db->cnid_sqlite_con, sql) < 0) {
                    cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
                    EC_FAIL;
                }

                free(sql);
                sql = NULL;

                if (cnid_sqlite_empty_table(db, false) < 0) {
                    cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
                    EC_FAIL;
                }

                EC_NEG1(cnid_sqlite_commit(db->cnid_sqlite_con, &owned));
                db->cnid_sqlite_flags |= CNID_SQLITE_FLAG_DEPLETED;
                /* CNIDs issued before the reset now name nothing, or name a
                 * different file as the table refills. Report rather than
                 * retry: the caller ends the session. */
                errno = CNID_ERR_RESET;
                EC_FAIL;
            }

            /* Finally assign our result */
            id = htonl((uint32_t) lastid);

            if (id == 0) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_add: Invalid CNID 0 returned after insert!");
                errno = CNID_ERR_CORRUPT;
                EC_FAIL;
            }

            /* after last_insert_rowid(), which a move into the index changes */
            cnid_sqlite_index_changed(db);
        }
    } while (id == CNID_INVALID && ++attempts < CNID_SQLITE_ADD_ATTEMPTS);

    if (id == CNID_INVALID) {
        /* Every attempt ended in a unique-key collision that the following
         * lookup then failed to find: a row owns (Did, Name) or
         * (DevNo, InodeNo) but is not reachable through either index. */
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_add: giving up after %d attempts for did: %" PRIu32
            ", name: \"%s\": colliding row is not reachable by lookup",
            attempts, ntohl(did), name);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

EC_CLEANUP: {
        /* Callers read errno to tell a table reset from an ordinary failure */
        const int saved_errno = errno;

        if (db) {
            LOG(log_maxdebug, logtype_cnid,
                "cnid_sqlite_add(id: %" PRIu32 ", did: %" PRIu32 ", name: \"%s\", hint: %"
                PRIu32 "): END",
                ntohl(id), ntohl(did), name, ntohl(hint));
            cnid_sqlite_stmt_reset(db->cnid_add_stmt);
            cnid_sqlite_stmt_reset(db->cnid_put_stmt);
            cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
            /* The hint channel spans only this add: a later direct lookup acting
             * on a stale hint would rewrite an unrelated row's identity in the
             * server-side-move branch */
            db->cnid_sqlite_hint = CNID_INVALID;
        }

        if (sql) {
            free(sql);
        }

        errno = saved_errno;
    }
    return id;
}

/*!
 * @brief Look up the CNID that a directory holds under a name
 *
 * A rowid outside the CNID range means a corrupted database.
 *
 * @param[in] cdb   CNID database
 * @param[in] did   CNID of the directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns the CNID, or CNID_INVALID with errno CNID_ERR_NOTFOUND for a missing
 *          name or another classified value
 */
cnid_t cnid_sqlite_get(struct _cnid_db *cdb, cnid_t did, const char *name,
                       size_t len)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    cnid_t id = CNID_INVALID;
    int sqlite_return;

    if (!cdb || !(db = cdb->cnid_db_private) || !name) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_get: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_cnid,
        "cnid_sqlite_get(did: %" PRIu32 ", name: \"%s\"): BEGIN",
        ntohl(did), name);

    if (!cnid_sqlite_stmt_ready(db->cnid_get_stmt, "cnid_sqlite_get")) {
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_get: name is too long");
        errno = CNID_ERR_PATH;
        return CNID_INVALID;
    }

    sqlite3_reset(db->cnid_get_stmt);
    sqlite3_clear_bindings(db->cnid_get_stmt);
    sqlite_return = sqlite3_bind_text(db->cnid_get_stmt, 1, name, (int) len,
                                      SQLITE_STATIC);

    if (sqlite_return == SQLITE_OK) {
        sqlite_return = sqlite3_bind_int64(db->cnid_get_stmt, 2, ntohl(did));
    }

    if (sqlite_return != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_get: bind failed: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(sqlite_return);
        EC_FAIL;
    }

    sqlite_return = sqlite3_step(db->cnid_get_stmt);

    if (sqlite_return == SQLITE_DONE) {
        LOG(log_debug, logtype_cnid,
            "cnid_sqlite_get: name: '%s', did: %u is not in the CNID database",
            name, ntohl(did));
        errno = CNID_ERR_NOTFOUND;
    } else if (sqlite_return != SQLITE_ROW) {
        /* Classified so the caller can tell a missing entry from a contended
         * database */
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_get: sqlite query error: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(sqlite_return);
        EC_FAIL;
    } else {
        uint64_t retid = sqlite3_column_int64(db->cnid_get_stmt, 0);

        if (!cnid_sqlite_rowid_ok(retid)) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_get: out of range id %" PRIu64
                " for did: %u, name: '%s'", retid, ntohl(did), name);
            errno = CNID_ERR_CORRUPT;
            EC_FAIL;
        }

        id = htonl((uint32_t) retid);
    }

EC_CLEANUP:

    if (db) {
        LOG(log_maxdebug, logtype_cnid,
            "cnid_sqlite_get(id: %" PRIu32 ", did: %" PRIu32 ", name: \"%s\"): END",
            ntohl(id), ntohl(did), name);
        cnid_sqlite_stmt_reset(db->cnid_get_stmt);
    }

    return id;
}

/*!
 * @brief Resolve a CNID to the parent, name, device and inode of its row
 *
 * Only a missing row reports CNID_ERR_NOTFOUND, which afp_resolveid answers
 * with the permanent AFPERR_NOID. A parent outside the CNID range or a NULL
 * name means a corrupted database.
 *
 * @param[in]     cdb     CNID database
 * @param[in,out] id      CNID to resolve, receives the parent CNID or
 *                        CNID_INVALID
 * @param[out]    buffer  receives the name, always NUL-terminated
 * @param[in]     len     size of buffer, not 0
 * @param[out]    dev     receives the row's device
 * @param[out]    ino     receives the row's inode
 * @returns buffer, or NULL with errno classified
 */
char *cnid_sqlite_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                          size_t len, uint64_t *dev, uint64_t *ino)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;

    /* id is both an input and an output: the failure paths below write it */
    if (!cdb || !(db = cdb->cnid_db_private) || !id || !buffer || len == 0) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_resolve: Parameter error");
        errno = CNID_ERR_PARAM;

        if (id) {
            *id = CNID_INVALID;
        }

        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_resolve(id: %" PRIu32 "): BEGIN",
        ntohl(*id));

    if (!cnid_sqlite_stmt_ready(db->cnid_resolve_stmt, "cnid_sqlite_resolve")) {
        *id = CNID_INVALID;
        EC_FAIL;
    }

    sqlite3_reset(db->cnid_resolve_stmt);
    sqlite3_clear_bindings(db->cnid_resolve_stmt);
    int resolve_return = sqlite3_bind_int64(db->cnid_resolve_stmt, 1,
                                            ntohl(*id));

    if (resolve_return != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_resolve: bind failed for id: %" PRIu32 ": %s",
            ntohl(*id), sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(resolve_return);
        EC_FAIL;
    }

    resolve_return = sqlite3_step(db->cnid_resolve_stmt);

    if (resolve_return != SQLITE_ROW) {
        /* Only SQLITE_DONE is a missing id. afp_resolveid() in etc/afpd/file.c
         * answers that with the permanent AFPERR_NOID. */
        if (resolve_return == SQLITE_DONE) {
            LOG(log_debug, logtype_cnid,
                "cnid_sqlite_resolve: No result found for id: %" PRIu32, ntohl(*id));
            errno = CNID_ERR_NOTFOUND;
        } else {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_resolve: sqlite query error for id: %" PRIu32 ": %s",
                ntohl(*id), sqlite3_errmsg(db->cnid_sqlite_con));
            cnid_sqlite_set_errno(resolve_return);
        }

        *id = CNID_INVALID;
        EC_FAIL;
    }

    uint64_t resolve_result_did = sqlite3_column_int64(db->cnid_resolve_stmt, 0);
    const unsigned char *resolve_result_name =
        sqlite3_column_text(db->cnid_resolve_stmt, 1);

    /* Name can be NULL on a corrupt page or under memory pressure, and
     * strlcpy on it would fault afpd inside dirlookup */
    if (!cnid_sqlite_rowid_ok(resolve_result_did)
            || resolve_result_name == NULL) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_resolve: invalid/corrupt row for id: %" PRIu32
            ": did=%" PRIu64 ", name=%s",
            ntohl(*id), resolve_result_did,
            resolve_result_name ? (const char *) resolve_result_name : "(null)");
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

    *id = htonl((uint32_t) resolve_result_did);
    strlcpy(buffer, (const char *) resolve_result_name, len);
    ((char *)buffer)[len - 1] = '\0';
    *dev = (uint64_t)sqlite3_column_int64(db->cnid_resolve_stmt, 2);
    *ino = (uint64_t)sqlite3_column_int64(db->cnid_resolve_stmt, 3);
    LOG(log_debug, logtype_cnid,
        "cnid_sqlite_resolve: resolved did: %u, name: \"%s\"",
        ntohl(*id), buffer);
EC_CLEANUP:
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_resolve(): END");

    if (db) {
        cnid_sqlite_stmt_reset(db->cnid_resolve_stmt);
    }

    if (ret != 0) {
        if (id) {
            *id = CNID_INVALID;
        }

        return NULL;
    }

    return buffer;
}

/*!
 * @brief Whether the volume's table was emptied after this connection opened
 *
 * A connection that saw the volume depleted at its open, or depleted it
 * itself, cannot tell a later reset and answers 0.
 *
 * @param[in] cdb  CNID database
 * @returns 1, 0, or -1 when the volumes row cannot be read
 */
static int cnid_sqlite_was_reset(struct _cnid_db *cdb)
{
    CNID_sqlite_private *db = cdb->cnid_db_private;
    sqlite3_stmt *stmt = NULL;
    int ret = -1;

    if (db->cnid_sqlite_flags & CNID_SQLITE_FLAG_DEPLETED) {
        return 0;
    }

    if (sqlite3_prepare_v2(db->cnid_sqlite_con,
                           "SELECT Depleted FROM volumes WHERE VolUUID = ?", -1,
                           &stmt, NULL) == SQLITE_OK
            && sqlite3_bind_text(stmt, 1, db->cnid_sqlite_voluuid_str, -1,
                                 SQLITE_STATIC) == SQLITE_OK) {
        switch (sqlite3_step(stmt)) {
        case SQLITE_ROW:
            ret = sqlite3_column_int(stmt, 0) != 0;
            break;

        case SQLITE_DONE:
            ret = 0;
            break;

        default:
            break;
        }
    }

    if (ret < 0) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_was_reset: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
    }

    sqlite3_finalize(stmt);
    return ret;
}

/*!
 * @brief Read the stamp of a volume from the volumes table
 *
 * A missing row or a NULL stamp means unusable data, not a failing backend,
 * so both report CNID_ERR_CORRUPT and the session survives.
 *
 * @param[in]  cdb     CNID database
 * @param[out] buffer  receives the stamp, written as a string
 * @param[in]  len     size of buffer
 * @returns 0, or -1 with errno classified
 */
int cnid_sqlite_getstamp(struct _cnid_db *cdb, void *buffer,
                         const size_t len)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_getstamp(): BEGIN");

    /* CNID_INVALID is 0, which this int-returning function's callers read as
     * success, so parameter failures have to return -1 like every other path */
    if (!cdb || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_getstamp: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (!buffer) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_getstamp: bad buffer");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (!cnid_sqlite_stmt_ready(db->cnid_getstamp_stmt, "cnid_sqlite_getstamp")) {
        return -1;
    }

    sqlite3_reset(db->cnid_getstamp_stmt);
    sqlite3_clear_bindings(db->cnid_getstamp_stmt);
    int stamp_return = sqlite3_bind_text(db->cnid_getstamp_stmt, 1,
                                         cdb->cnid_db_vol->v_path,
                                         (int) strlen(cdb->cnid_db_vol->v_path),
                                         SQLITE_STATIC);

    if (stamp_return != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_getstamp: bind failed for volume \"%s\": %s",
            cdb->cnid_db_vol->v_path, sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(stamp_return);
        EC_FAIL;
    }

    stamp_return = sqlite3_step(db->cnid_getstamp_stmt);

    /* A missing volumes row is missing data, not a failing backend:
     * classifying SQLITE_DONE would end the session over a row that a
     * rebuild recreates */
    if (stamp_return == SQLITE_DONE) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_getstamp: no DB stamp for volume \"%s\"",
            cdb->cnid_db_vol->v_path);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

    if (stamp_return != SQLITE_ROW) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_getstamp: Can't get DB stamp for volume \"%s\": %s",
            cdb->cnid_db_vol->v_path, sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(stamp_return);
        EC_FAIL;
    }

    /* A row with no Stamp is unusable data, not a failing backend: classifying
     * SQLITE_ROW would fall through to the session-fatal CNID_ERR_DB */
    if (sqlite3_column_text(db->cnid_getstamp_stmt, 0) == NULL) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_getstamp: NULL DB stamp for volume \"%s\"",
            cdb->cnid_db_vol->v_path);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

    LOG(log_debug, logtype_cnid,
        "cnid_sqlite_getstamp: Got DB stamp for volume \"%s\"",
        cdb->cnid_db_vol->v_path);
    strlcpy(buffer, (const char *)sqlite3_column_text(db->cnid_getstamp_stmt, 0),
            len);
EC_CLEANUP:
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_getstamp(): END");

    if (db) {
        cnid_sqlite_stmt_reset(db->cnid_getstamp_stmt);
    }

    EC_EXIT;
}

/*!
 * @brief Bind a name search's parameters
 *
 * @param[in] stmt     the statement
 * @param[in] indexed  whether it searches through the index
 * @param[in] query    the name comparisons
 * @param[in] seeds    the seeds
 * @param[in] nseeds   number of seeds
 * @param[in] after    the Id the matches lie above, in host order
 * @param[in] upto     the Id the matches lie at or below, in host order
 * @returns SQLITE_OK, or the result of the bind that failed
 */
static int cnid_sqlite_find_bind(sqlite3_stmt *stmt, bool indexed,
                                 const struct sl_name_query *query,
                                 const struct sl_name_pattern *const *seeds,
                                 int nseeds, sqlite3_int64 after,
                                 sqlite3_int64 upto)
{
    int rc = SQLITE_OK;

    for (int i = 0; indexed && i < nseeds && rc == SQLITE_OK; i++) {
        rc = sqlite3_bind_text(stmt, i + 1,
                               sl_name_pattern_index_glob(seeds[i]), -1,
                               SQLITE_STATIC);
    }

    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(stmt, CNID_SQLITE_FIND_AFTER, after);
    }

    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(stmt, CNID_SQLITE_FIND_UPTO, upto);
    }

    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_pointer(stmt, CNID_SQLITE_FIND_MATCH, (void *)query, //NOSONAR: netatalk_match() reads it as const
                                  "sl_name_query", NULL);
    }

    return rc;
}

/*!
 * @brief Find the CNIDs whose names match a query, for cnid_find
 *
 * The search reads on after the cursor's CNID. A folder search reads the Ids
 * above the folder's first, as an entry takes a later Id than its folder; a
 * broken name index turns the search into a scan.
 *
 * @param[in]     cdb             CNID database
 * @param[in]     query           the name comparisons
 * @param[in]     seeds           the query's seeds, or NULL for every name
 * @param[in]     nseeds          number of seeds
 * @param[in]     scope_did       CNID of the scope directory, or CNID_INVALID
 *                                for an unscoped search
 * @param[in,out] cursor          where the search goes on
 * @param[out]    buffer          receives the CNIDs in network order
 * @param[in]     buflen          size of buffer
 * @param[out]    more_available  receives true when more matches exist, or
 *                                NULL
 * @returns the number of CNIDs, or -1 with errno classified
 */
int cnid_sqlite_find(struct _cnid_db *cdb, const struct sl_name_query *query,
                     const struct sl_name_pattern *const *seeds, int nseeds,
                     cnid_t scope_did, struct cnid_find_cursor *cursor,
                     void *buffer, size_t buflen, bool *more_available)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    sqlite3_stmt *stmt = NULL;
    const bool scoped = scope_did != CNID_INVALID;
    bool indexed;
    int owned = 0;
    int count = 0;
    int pass = 0;
    int find_return;
    uint64_t last = 0;
    cnid_t *cnids = (cnid_t *)buffer;
    unsigned long max_results = buflen / sizeof(cnid_t);
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_find(): BEGIN");

    if (!cdb || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_find: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    indexed = seeds != NULL && nseeds > 0 && nseeds <= CNID_FIND_MAX_SEEDS
              && db->cnid_find_index_stmt[0] != NULL;

    if (indexed) {
        sqlite3_stmt **slot = &db->cnid_find_index_stmt[nseeds - 1];
        int rc;

        if (*slot == NULL
                && (rc = cnid_sqlite_index_stmt(db, nseeds, slot))
                != SQLITE_OK) {
            if (cnid_sqlite_index_broken(rc)) {
                cnid_sqlite_index_abandon(db, "a search failed on", NULL);
            } else {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_find: a search through the name index does "
                    "not prepare: %s", sqlite3_errmsg(db->cnid_sqlite_con));
            }

            indexed = false;
        }

        stmt = *slot;
    }

    if (!indexed) {
        stmt = db->cnid_find_stmt;
    }

    if (!cnid_sqlite_stmt_ready(stmt, "cnid_sqlite_find")) {
        EC_FAIL;
    }

    /* Parameters pre-validated by the libatalk/cnid/cnid.c wrapper:
     *   cdb, query non-NULL; buflen >= CNID_FIND_MIN_BUFLEN.
     * Re-checking here would risk emitting a different errno value than
     * the wrapper for the same input. */

    if (more_available) {
        *more_available = false;
    }

    if (scoped) {
        if (cursor->sc == NULL) {
            EC_NULL(cursor->sc = calloc(1, sizeof(*cursor->sc)));
            cursor->sc->scope = scope_did;
        }

        /* The passes and the walks read one snapshot */
        if (sqlite3_get_autocommit(db->cnid_sqlite_con)
                && cnid_sqlite_begin(db->cnid_sqlite_con, &owned) != 0) {
            LOG(log_debug, logtype_cnid,
                "cnid_sqlite_find: the folder search reads without a "
                "transaction: %s", sqlite3_errmsg(db->cnid_sqlite_con));
        }
    }

    while (pass < 2) {
        uint32_t after;
        uint32_t upto;

        if (!cnid_find_range(scope_did, cursor->after, pass, &after, &upto)) {
            pass++;
            continue;
        }

        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        find_return = cnid_sqlite_find_bind(stmt, indexed, query, seeds,
                                            nseeds, after, upto);

        if (find_return != SQLITE_OK) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_find: bind failed: %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            cnid_sqlite_set_errno(find_return);
            EC_FAIL;
        }

        /* The (max_results + 1)-th match, if it exists, is the "more
         * available" sentinel and is not stored in cnids[]. The step return
         * is the only reliable source here: sqlite3_errcode() is sticky on
         * the connection, so a SQLITE_CONSTRAINT that cnid_sqlite_add()
         * handled and moved on from would make this successful search look
         * failed. */
        while (count <= (int)max_results
                && (find_return = sqlite3_step(stmt)) == SQLITE_ROW) {
            const uint64_t rowid = sqlite3_column_int64(stmt, 0);
            const uint64_t did = sqlite3_column_int64(stmt, 1);
            int under = 1;

            /* the arms return a name two seeds match twice in a row */
            if (rowid == last) {
                continue;
            }

            last = rowid;

            if (scoped && !cnid_sqlite_rowid_ok(did)) {
                LOG(log_error, logtype_cnid,
                    "cnid_sqlite_find: id %" PRIu64 " skipped, folder id %"
                    PRIu64 " out of range", rowid, did);
                under = 0;
            } else if (scoped
                       && (under = cnid_find_under(cdb, cursor->sc,
                                                   htonl((uint32_t)did))) < 0) {
                EC_FAIL;
            }

            if (under) {
                if (count < (int)max_results) {
                    cnids[count] = htonl((uint32_t)rowid);
                }

                count++;
            }
        }

        if (count > (int)max_results) {
            break;
        }

        if (indexed && cnid_sqlite_index_broken(find_return)) {
            cnid_sqlite_index_abandon(db, "a search failed on", NULL);
            stmt = db->cnid_find_stmt;
            indexed = false;
            count = 0;
            pass = 0;
            last = 0;
            continue;
        }

        if (find_return != SQLITE_DONE) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_find: sqlite query error: %s",
                sqlite3_errmsg(db->cnid_sqlite_con));
            cnid_sqlite_set_errno(find_return);
            EC_FAIL;
        }

        pass++;
    }

    if (count > (int)max_results) {
        if (more_available) {
            *more_available = true;
        }

        count = (int)max_results;
    }

    LOG(log_debug, logtype_cnid, "cnid_sqlite_find: got %d matches", count);
EC_CLEANUP:
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_find(): END");

    /* the seeds' patterns and the query go when the caller frees the query */
    if (db && stmt) {
        cnid_sqlite_stmt_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }

    if (db) {
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
    }

    if (ret != 0) {
        count = -1;
    }

    return count;
}

/*!
 * @brief Bind a new volume stamp, the current time, to a statement parameter
 *
 * The stamp is binary but has always been stored as text up to its first NUL,
 * so it is bound the same way here.
 *
 * @param[in] stmt  prepared statement
 * @param[in] idx   parameter index, counted from 1
 * @returns the SQLite result of the bind
 */
static int cnid_sqlite_bind_new_stamp(sqlite3_stmt *stmt, int idx)
{
    time_t now = time(NULL);
    char stamp[8];
    memset(stamp, 0, sizeof(stamp));
    memcpy(stamp, &now, sizeof(time_t));
    return sqlite3_bind_text(stmt, idx, stamp,
                             (int)strnlen(stamp, sizeof(stamp)),
                             SQLITE_TRANSIENT);
}

/*!
 * @brief Point a volume's row in the volumes table at its configured path
 *
 * The row is keyed by the volume UUID, which follows the volume name, while
 * the stamp is read by path. A volume whose path changed under the same name
 * keeps the row with the old path, since the open only inserts a missing row,
 * and every open then fails for want of a stamp. This moves the row to the
 * configured path, or adds it when it is gone, and clears its depletion mark.
 * The stored stamp is kept, and a new one is set only where it is missing.
 *
 * @param[in] db    SQLite backend state, its UUID set
 * @param[in] path  the volume's configured path
 * @returns 0, or -1 with errno classified
 */
static int cnid_sqlite_rebind_volume(const CNID_sqlite_private *db,
                                     const char *path)
{
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->cnid_sqlite_con,
                                "INSERT INTO volumes "
                                "(VolUUID, VolPath, Stamp, Depleted) "
                                "VALUES(?, ?, ?, 0) "
                                "ON CONFLICT(VolUUID) DO UPDATE SET "
                                "VolPath = excluded.VolPath, "
                                "Stamp = COALESCE(volumes.Stamp, excluded.Stamp), "
                                "Depleted = 0",
                                -1, &stmt, NULL);

    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_text(stmt, 1, db->cnid_sqlite_voluuid_str, -1,
                               SQLITE_STATIC);
    }

    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC);
    }

    if (rc == SQLITE_OK) {
        rc = cnid_sqlite_bind_new_stamp(stmt, 3);
    }

    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);

        if (rc == SQLITE_DONE) {
            rc = SQLITE_OK;
        }
    }

    if (rc != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_rebind_volume: could not set the path of volume "
            "'%s': %s", path, sqlite3_errmsg(db->cnid_sqlite_con));
        cnid_sqlite_set_errno(rc);
    }

    sqlite3_finalize(stmt);
    return rc == SQLITE_OK ? 0 : -1;
}

/*!
 * @brief Recreate a volume's SQLite table and restart its CNIDs at CNID_START
 *
 * One transaction points the volume's row at its configured path, clears its
 * depletion mark, recreates the table, and reseeds the sequence, so a rebuild
 * also recovers a volume whose path changed under the same name. The call
 * then clears the depletion flags of the connection,
 * so a dbd rebuild restores the CNIDs from the metadata, and prepares the
 * statements again. A failed reprepare leaves every statement closed until
 * the database reopens.
 *
 * @param[in] cdb  CNID database
 * @returns 0, or -1 with errno classified, CNID_ERR_CLOSE after a failed
 *          reprepare
 */
int cnid_sqlite_wipe(struct _cnid_db *cdb)
{
    EC_INIT;
    CNID_sqlite_private *db = NULL;
    int owned = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !cdb->cnid_db_vol) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_wipe: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_wipe(\"%s\"): BEGIN",
        cdb->cnid_db_vol->v_localname);
    EC_NEG1(cnid_sqlite_begin(db->cnid_sqlite_con, &owned));

    if (cnid_sqlite_rebind_volume(db, cdb->cnid_db_vol->v_path) < 0) {
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
        EC_FAIL;
    }

    if (cnid_sqlite_empty_table(db, true) < 0) {
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
        EC_FAIL;
    }

    EC_NEG1(cnid_sqlite_commit(db->cnid_sqlite_con, &owned));
    /* The Depleted column is cleared above, but this connection latched the
     * flag at open. Leaving it set would make the rest of a dbd rebuild
     * silently discard every AppleDouble CNID hint it is trying to restore,
     * renumbering the volume from scratch. */
    db->cnid_sqlite_flags &= ~(CNID_SQLITE_FLAG_DEPLETED
                               | CNID_SQLITE_FLAG_NEAR_DEPLETION);

    if (init_prepared_stmt(db) != 0) {
        /* The wipe is committed and the handles past the failure are NULL.
         * Finalizing the rest leaves no half-prepared set to bind into, and
         * cnid_sqlite_stmt_ready() then fails every operation until reopen. */
        close_prepared_stmt(db);
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_wipe: could not re-prepare statements for volume "
            "'%s'; the CNID database has to be reopened",
            cdb->cnid_db_vol->v_localname);
        errno = CNID_ERR_CLOSE;
        EC_FAIL;
    }

EC_CLEANUP:
    LOG(log_maxdebug, logtype_cnid, "cnid_sqlite_wipe(\"%s\"): END",
        cdb->cnid_db_vol->v_localname);

    if (db) {
        cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
    }

    EC_EXIT;
}

/*!
 * @brief Hand at most max rows of one folder to fn
 *
 * @param[in] cdb  CNID database
 * @param[in] did  the folder
 * @param[in] max  the rows to hand over at most
 * @param[in] fn   receives each row; nonzero stops the rows
 * @param[in] ctx  passed to fn
 * @returns 0, or -1 when the query or fn failed
 */
static int cnid_sqlite_dirlist(struct _cnid_db *cdb, cnid_t did, size_t max,
                               cnid_dirlist_fn fn, void *ctx)
{
    const CNID_sqlite_private *db = cdb->cnid_db_private;
    sqlite3_stmt *stmt;
    int rc;

    if (db == NULL
            || !cnid_sqlite_stmt_ready(db->cnid_dirlist_stmt,
                                       "cnid_sqlite_dirlist")) {
        return -1;
    }

    stmt = db->cnid_dirlist_stmt;
    sqlite3_reset(stmt);
    sqlite3_bind_int64(stmt, 1, ntohl(did));
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)max);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        /* the text before its length, as SQLite asks */
        const char *name = (const char *)sqlite3_column_text(stmt, 1);

        if (fn(ctx, (uint64_t)sqlite3_column_int64(stmt, 0), name,
                (size_t)sqlite3_column_bytes(stmt, 1),
                (uint64_t)sqlite3_column_int64(stmt, 2),
                (uint64_t)sqlite3_column_int64(stmt, 3)) != 0) {
            break;
        }
    }

    sqlite3_reset(stmt);
    return rc == SQLITE_DONE ? 0 : -1;
}

/*!
 * @brief Allocate a CNID database object with the SQLite function table
 *
 * @param[in] vol  volume of the database
 * @returns the object, or NULL when calloc fails
 */
static struct _cnid_db *cnid_sqlite_new(struct vol *vol)
{
    struct _cnid_db *cdb = (struct _cnid_db *) calloc(1, sizeof(struct _cnid_db));

    if (cdb == NULL) {
        return NULL;
    }

    cdb->cnid_db_vol = vol;
    cdb->cnid_db_flags = CNID_FLAG_PERSISTENT;
    cdb->cnid_add = cnid_sqlite_add;
    cdb->cnid_dirlist = cnid_sqlite_dirlist;
    cdb->cnid_delete = cnid_sqlite_delete;
    cdb->cnid_delete_row = cnid_sqlite_delete_row;
    cdb->cnid_update_row = cnid_sqlite_update_row;
    cdb->cnid_get = cnid_sqlite_get;
    cdb->cnid_lookup = cnid_sqlite_lookup;
    cdb->cnid_find = cnid_sqlite_find;
    cdb->cnid_find_narrows = cnid_sqlite_find_narrows;
    cdb->cnid_resolve = cnid_sqlite_resolve;
    cdb->cnid_getstamp = cnid_sqlite_getstamp;
    cdb->cnid_was_reset = cnid_sqlite_was_reset;
    cdb->cnid_update = cnid_sqlite_update;
    cdb->cnid_close = cnid_sqlite_close;
    cdb->cnid_wipe = cnid_sqlite_wipe;
    return cdb;
}

/*!
 * @brief Tell whether a private volume refuses a CNID directory it found,
 *        and log why
 *
 * @param[in] vol  the volume
 * @param[in] dir  the directory
 * @param[in] st   the directory's lstat or fstat
 * @returns true for a symbolic link, the volume's own root, or another
 *          account's directory
 */
static bool cnid_sqlite_refused(const struct vol *vol, const char *dir,
                                const struct stat *st)
{
    struct stat root;

    if (S_ISLNK(st->st_mode)) {
        LOG(log_error, logtype_cnid,
            "CNID DB directory '%s' is a symbolic link; name the directory "
            "itself in the volume's 'vol dbpath'", dir);
        return true;
    }

    /* made owner-only, the root would close the share, and a root another
     * account owns would draw a chown of the whole volume */
    if (stat(vol->v_path, &root) == 0 && root.st_dev == st->st_dev
            && root.st_ino == st->st_ino) {
        LOG(log_error, logtype_cnid,
            "CNID DB directory '%s' is the volume itself; remove the volume's "
            "'vol dbpath' to keep it in .AppleDB", dir);
        return true;
    }

    if (S_ISDIR(st->st_mode) && st->st_uid != vol->v_private_uid) {
        char *word = shell_quote(dir);
        LOG(log_error, logtype_cnid,
            "CNID DB directory '%s' is owned by uid %ju, not by the volume's "
            "owner %ju; if it holds only this volume's state, fix with: "
            "chown -R %ju %s", dir, (uintmax_t)st->st_uid,
            (uintmax_t)vol->v_private_uid, (uintmax_t)vol->v_private_uid,
            word ? word : "''");
        free(word);
        return true;
    }

    return false;
}

/*!
 * @brief Log an unused CNID database named after the volume in its share root
 *
 * The call looks for the v_localname file with the .sqlite suffix in the
 * share root, unless the share root is the database directory. Only a
 * regular file with the SQLite header counts, opened without following a
 * link or blocking.
 *
 * @param[in] vol    volume
 * @param[in] dbdir  database directory in use
 */
static void cnid_sqlite_report_orphan(const struct vol *vol, const char *dbdir)
{
    static const char magic[] = "SQLite format 3";
    char path[MAXPATHLEN];
    char header[sizeof(magic)];
    struct stat st;
    int fd;
    int len;

    if (vol->v_path == NULL || strcmp(dbdir, vol->v_path) == 0) {
        return;
    }

    len = snprintf(path, sizeof(path), "%s/%s.sqlite", vol->v_path,
                   vol->v_localname);

    if (len <= 0 || (size_t)len >= sizeof(path) || lstat(path, &st) != 0
            || !S_ISREG(st.st_mode)) {
        return;
    }

    if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0) {
        return;
    }

    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
            && read(fd, header, sizeof(header)) == (ssize_t)sizeof(header)
            && memcmp(header, magic, sizeof(magic)) == 0) {
        LOG(log_error, logtype_cnid,
            "Volume \"%s\": CNID database %s in the share root is not used, "
            "see the Upgrading chapter", vol->v_localname, path);
    }

    close(fd);
}

/*!
 * @brief Open the SQLite CNID backend for a volume
 *
 * A private volume's database stays its owner's, with mode 0600 in a 0700
 * directory that the call creates or checks as the calling process, which
 * cnid_open() makes the owner. A shared volume's files are cnid_prepare()'s.
 * The directory is opened O_NOFOLLOW, its path first losing trailing slashes.
 *
 * The volumes table maps each volume path to its UUID, stamp, and depletion
 * mark. A UUID that differs only in case takes the spelling on disk, and the
 * call drops the tables of the same path under another UUID. A new CNID table
 * starts its sequence at CNID_START.
 *
 * @param[in] args  open arguments with the volume and the flags
 * @returns the database, or NULL on error
 */
struct _cnid_db *cnid_sqlite_open(struct cnid_open_args *args)
{
    EC_INIT;
    int owned = 0;
    CNID_sqlite_private *db = NULL;
    struct _cnid_db *cdb = NULL;
    char *sql = NULL;
    struct vol *vol = args->cnid_args_vol;
    sqlite3_stmt *transient_stmt = NULL;
    char dirpath[PATH_MAX];
    char resolved_dirpath[PATH_MAX];
    bstring dbpath = NULL;
    const char *dbpath_str = NULL;
    int sqlite_return;
    const bool priv = (vol->v_flags & AFPVOL_PRIVATE) != 0;
    EC_NULL(cdb = cnid_sqlite_new(vol));
    EC_NULL(db =
                (CNID_sqlite_private *) calloc(1,
                                               sizeof(CNID_sqlite_private)));
    cdb->cnid_db_private = db;
    db->vol = vol;

    if (vol->v_dbpath) {
        if (snprintf(dirpath, sizeof(dirpath), "%s", vol->v_dbpath)
                >= sizeof(dirpath)) {
            errno = ENAMETOOLONG;
            EC_FAIL;
        }
    } else {
        if (snprintf(dirpath, sizeof(dirpath), "%sCNID/%s", _PATH_STATEDIR,
                     vol->v_localname) >= sizeof(dirpath)) {
            errno = ENAMETOOLONG;
            EC_FAIL;
        }
    }

    /* a trailing slash or a final . or .. lets the open follow a symbolic
     * link, and a bare . or .. is relative to the working directory */
    const char *last = stripped_slashes_basename(dirpath);

    if (strcmp(last, ".") == 0 || strcmp(last, "..") == 0) {
        LOG(log_error, logtype_cnid,
            "CNID DB directory '%s' ends in . or ..; name the directory "
            "itself in the volume's 'vol dbpath'", dirpath);
        errno = EINVAL;
        EC_FAIL;
    }

    /* a shared volume's directory is cnid_prepare()'s */
    if (priv && mkdir(dirpath, 0700) != 0 && errno != EEXIST) {
        int saved_errno = errno;

        /* root cures a parent the owner cannot write, or a missing one */
        if (saved_errno == EACCES || saved_errno == ENOENT) {
            char *word = shell_quote(dirpath);
            LOG(log_error, logtype_cnid,
                "Failed to create CNID DB directory '%s': %s; fix with: "
                "mkdir -p -m 700 %s && chown %ju %s under parents the "
                "owner can search, or move it with the volume's 'vol dbpath'",
                dirpath, strerror(saved_errno), word ? word : "''",
                (uintmax_t)vol->v_private_uid, word ? word : "''");
            free(word);
        } else {
            LOG(log_error, logtype_cnid,
                "Failed to create CNID DB directory '%s': %s", dirpath,
                strerror(saved_errno));
        }

        errno = saved_errno;
        EC_FAIL;
    }

    /* a fresh directory is judged like a found one: it can inherit a
     * set-group-id bit from its parent, and a tool's umask trims its mode */
    int dirfd = open(dirpath, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    bool closed = false;

    if (dirfd < 0) {
        int saved_errno = errno;

        /* a link, the root or another account's 0700 directory refuses it */
        if (!priv) {
            LOG(log_error, logtype_cnid,
                "Can't open CNID DB directory '%s': %s%s", dirpath,
                strerror(saved_errno), cnid_sqlite_hint(saved_errno));
        } else if (lstat(dirpath, &st) != 0
                   || !cnid_sqlite_refused(vol, dirpath, &st)) {
            LOG(log_error, logtype_cnid,
                "Can't open CNID DB directory '%s': %s", dirpath,
                strerror(saved_errno));
        }

        errno = saved_errno;
        EC_FAIL;
    }

    /* Shared state is shared with authenticated users and nad; private
     * state is kept owner-only and refused when it is not the owner's. */
    if (fstat(dirfd, &st) != 0) {
        int saved_errno = errno;
        LOG(log_error, logtype_cnid,
            "Can't stat CNID DB directory '%s': %s", dirpath, strerror(errno));
        close(dirfd);
        errno = saved_errno;
        EC_FAIL;
    }

    if (priv) {
        if (cnid_sqlite_refused(vol, dirpath, &st)) {
            close(dirfd);
            errno = EPERM;
            EC_FAIL;
        }

        if ((st.st_mode & 07777) != 0700 && fchmod(dirfd, 0700) != 0) {
            int saved_errno = errno;
            LOG(log_error, logtype_cnid,
                "Can't make CNID DB directory '%s' owner-only: %s", dirpath,
                strerror(errno));
            close(dirfd);
            errno = saved_errno;
            EC_FAIL;
        }
    } else if (!cnid_dir_trust(dirfd, &st, &closed)) {
        LOG(log_error, logtype_cnid,
            "CNID DB directory '%s' has owner %ju and mode %04o: a user other "
            "than root may rename what it holds, through the mode or an ACL; "
            "refused, and the afpd master's log names the fix", dirpath,
            (uintmax_t)st.st_uid, (unsigned int)(st.st_mode & 07777));
        close(dirfd);
        errno = EACCES;
        EC_FAIL;
    }

    close(dirfd);
    /* SQLITE_OPEN_NOFOLLOW rejects a symlink in any pathname component on
     * some platforms. Resolve trusted ancestor aliases such as macOS /tmp
     * after the directory itself has been opened with O_NOFOLLOW, leaving the
     * database leaf as the only unresolved component. */
    EC_NULL(realpath(dirpath, resolved_dirpath));
    cnid_sqlite_report_orphan(vol, resolved_dirpath);
    EC_NULL(dbpath = bformat("%s/%s.sqlite", resolved_dirpath,
                             vol->v_localname));
    dbpath_str = bdata(dbpath);

    if (vol->v_uuid != NULL) {
        EC_NULL(db->cnid_sqlite_voluuid_str = uuid_strip_dashes(vol->v_uuid));
    }

    /* The UUID names this volume's CNID table and is its key in the volumes
     * table. Volumes sharing an empty one would share a single table named ""
     * and collide on that primary key, serving each other's CNIDs. */
    if (db->cnid_sqlite_voluuid_str == NULL
            || db->cnid_sqlite_voluuid_str[0] == '\0') {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: volume '%s' has no UUID, so its CNID table "
            "cannot be named: set 'volume uuid', or give the volume a line "
            "in %s, a regular file of one name", vol->v_path,
            vol->v_obj ? vol->v_obj->options.uuidconf : "the UUID file");
        EC_FAIL;
    }

    EC_ZERO(sqlite3_initialize());

    if (!priv) {
        EC_ZERO(cnid_sqlite_shared_files(dbpath_str,
                                         vol->v_obj->options.netatalk_gid,
                                         closed));
    }

    const char *vfs = cnid_sqlite_vfs_name();

    if (vfs == NULL) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_open: SQLite has no VFS "
                                     "for the CNID databases");
        EC_FAIL;
    }

    if (sqlite3_open_v2(dbpath_str,
                        &db->cnid_sqlite_con,
                        SQLITE_OPEN_READWRITE | (priv ? SQLITE_OPEN_CREATE : 0)
                        | SQLITE_OPEN_NOFOLLOW, vfs)) {
        LOG(log_error, logtype_cnid, "sqlite open error: %s, path: %s%s",
            sqlite3_errmsg(db->cnid_sqlite_con), dbpath_str, priv ? ""
            : cnid_sqlite_hint(sqlite3_system_errno(db->cnid_sqlite_con)));
        EC_FAIL;
    }

    /* the master's -wal and -shm files outlive every connection */
    int persist = 1;

    if (!priv && sqlite3_file_control(db->cnid_sqlite_con, "main",
                                      SQLITE_FCNTL_PERSIST_WAL,
                                      &persist) != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: %s: SQLite cannot keep the -wal and -shm "
            "files", dbpath_str);
        EC_FAIL;
    }

    /* Without this every result code arrives masked to its primary value and
     * the READONLY sub-codes cnid_sqlite_set_errno() distinguishes can never
     * be seen: a transient recovery state would classify as a read-only
     * volume. Everything else classifies through a & 0xff mask, so the wider
     * codes change nothing there. */
    sqlite3_extended_result_codes(db->cnid_sqlite_con, 1);

    /* The searches call netatalk_match() and the index's moves
     * netatalk_fold(), so neither prepares without them */
    if (sqlite3_create_function(db->cnid_sqlite_con, "netatalk_match", 2,
                                SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                                cnid_sqlite_match, NULL, NULL) != SQLITE_OK
            || sqlite3_create_function(db->cnid_sqlite_con, "netatalk_fold", 1,
                                       SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                       vol, cnid_sqlite_fold, NULL,
                                       NULL) != SQLITE_OK) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: cannot register the name matcher: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        EC_FAIL;
    }

    /* a private volume's database is its owner's alone; a failure means the
     * path did not name the single-link regular file expected here */
    if (priv && cnid_sqlite_fchmod_regular(dbpath_str, 0600, false) != 0) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: can't make DB file %s owner-only: %s",
            dbpath_str, strerror(errno));
        EC_FAIL;
    }

    sqlite3_busy_timeout(db->cnid_sqlite_con, CNID_SQLITE_BUSY_TIMEOUT);

    /* Do not let SQLite process an attacker-planted companion entry before
     * it has been verified without following links. */
    if (priv) {
        EC_ZERO(cnid_sqlite_fchmod_companions(dbpath_str, 0600, true));
    }

    /* Neither pragma is worth refusing the volume over: a contended
     * journal_mode conversion leaves the database in rollback-journal mode,
     * which is slower but correct */
    if (cnid_sqlite_execute(db->cnid_sqlite_con,
                            "PRAGMA synchronous=NORMAL;") < 0) {
        LOG(log_warning, logtype_cnid,
            "cnid_sqlite_open: could not set synchronous=NORMAL for volume '%s'",
            vol->v_path);
    }

    /* in rollback mode, a truncated journal takes no checked delete through
     * the VFS at each commit */
    if (!cnid_sqlite_journal_mode(db->cnid_sqlite_con, "WAL")) {
        LOG(log_warning, logtype_cnid,
            "cnid_sqlite_open: could not switch volume '%s' to WAL mode",
            vol->v_path);
        (void)cnid_sqlite_journal_mode(db->cnid_sqlite_con, "TRUNCATE");
    }

    /* SQLite creates a private volume's WAL file when WAL mode is enabled; a
     * missing file is normal, one that cannot be verified is fatal */
    if (priv) {
        EC_ZERO(cnid_sqlite_fchmod_companions(dbpath_str, 0600, false));
    }

    /* Add volume to volume table */
    if (cnid_sqlite_execute(db->cnid_sqlite_con,
                            "CREATE TABLE IF NOT EXISTS volumes "
                            "(VolUUID CHAR(32) PRIMARY KEY, "
                            "VolPath TEXT(4096), "
                            "Stamp BINARY(8), "
                            "Depleted INT"
                            ")") < 0) {
        EC_FAIL;
    }

    /* Add index to volume */
    if (cnid_sqlite_execute(db->cnid_sqlite_con,
                            "CREATE INDEX IF NOT EXISTS idx_volpath "
                            "ON volumes(VolPath)") < 0) {
        EC_FAIL;
    }

    /*
     * SQLite table names are case-insensitive while VolUUID compares bytewise,
     * so a row for this path differing from the configured UUID only in case
     * names this volume's live table, and the stale scan below would drop it.
     * Adopt the spelling on disk instead.
     */
    if (sqlite3_prepare_v2(db->cnid_sqlite_con,
                           "SELECT VolUUID FROM volumes WHERE VolPath = ? "
                           "AND VolUUID != ? AND VolUUID = ? COLLATE NOCASE",
                           -1, &transient_stmt, NULL) == SQLITE_OK) {
        char *same_table_uuid = NULL;
        sqlite3_bind_text(transient_stmt, 1, vol->v_path, -1, SQLITE_STATIC);
        sqlite3_bind_text(transient_stmt, 2, db->cnid_sqlite_voluuid_str, -1,
                          SQLITE_STATIC);
        sqlite3_bind_text(transient_stmt, 3, db->cnid_sqlite_voluuid_str, -1,
                          SQLITE_STATIC);

        if (sqlite3_step(transient_stmt) == SQLITE_ROW) {
            const char *on_disk = (const char *)sqlite3_column_text(transient_stmt, 0);

            if (on_disk != NULL && cnid_sqlite_uuid_usable(on_disk)) {
                same_table_uuid = strdup(on_disk);
            }
        }

        /* The statement still reads the bound string, so it is finalized
         * before the swap */
        sqlite3_finalize(transient_stmt);
        transient_stmt = NULL;

        if (same_table_uuid != NULL) {
            LOG(log_info, logtype_cnid,
                "cnid_sqlite_open: volume '%s' UUID '%s' names the existing CNID "
                "table '%s'; keeping that spelling",
                vol->v_path, db->cnid_sqlite_voluuid_str, same_table_uuid);
            free(db->cnid_sqlite_voluuid_str);
            db->cnid_sqlite_voluuid_str = same_table_uuid;
        }
    } else {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: could not check the CNID table spelling for '%s': %s",
            vol->v_path, sqlite3_errmsg(db->cnid_sqlite_con));
        EC_FAIL;
    }

    /* a path's row under another UUID is stale: the volume's UUID changed,
     * as an edit of the UUID file or of 'volume uuid' changes it */
    if (sqlite3_prepare_v2(db->cnid_sqlite_con,
                           "SELECT VolUUID FROM volumes WHERE VolPath = ? AND VolUUID != ?",
                           -1, &transient_stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(transient_stmt, 1, vol->v_path, -1, SQLITE_STATIC);
        sqlite3_bind_text(transient_stmt, 2, db->cnid_sqlite_voluuid_str, -1,
                          SQLITE_STATIC);
        /* Collect stale UUIDs first, then clean up after finalizing the
         * statement.  Executing DROP TABLE while the SELECT is still
         * stepping would change the schema cookie and could cause
         * sqlite3_step() to return SQLITE_SCHEMA, aborting the loop
         * early and leaving stale entries behind. */
        char *stale_uuids[64];
        int stale_count = 0;
        int stale_return;

        while ((stale_return = sqlite3_step(transient_stmt)) == SQLITE_ROW
                && stale_count < 64) {
            const char *stale_uuid = (const char *)sqlite3_column_text(transient_stmt, 0);

            if (stale_uuid == NULL) {
                continue;
            }

            /* Only names this backend created are cleaned up; a row whose
             * VolUUID is not in table-name form is left in place and logged */
            if (!cnid_sqlite_uuid_usable(stale_uuid)) {
                LOG(log_warning, logtype_cnid,
                    "cnid_sqlite_open: ignoring volumes row for path '%s' whose "
                    "VolUUID is not a CNID table name", vol->v_path);
                continue;
            }

            if ((stale_uuids[stale_count] = strdup(stale_uuid)) == NULL) {
                continue;
            }

            stale_count++;
        }

        if (stale_return != SQLITE_DONE) {
            LOG(log_warning, logtype_cnid,
                "cnid_sqlite_open: stale volume scan for path '%s' stopped "
                "early; the remainder is retried at the next open", vol->v_path);
        }

        sqlite3_finalize(transient_stmt);
        transient_stmt = NULL;

        /* Each volumes row is the only record of its table's name, so a row is
         * removed only once its own table and sequence entry are gone: a
         * blanket delete after a failed or truncated drop pass would orphan
         * every table it missed. Deleting per UUID also converges past the
         * collection cap, one batch per open. */
        for (int i = 0; i < stale_count; i++) {
            char *stale_sql = NULL;
            int removed;
            LOG(log_warning, logtype_cnid,
                "cnid_sqlite_open: removing stale volume entry UUID '%s' for path '%s'",
                stale_uuids[i], vol->v_path);

            if (cnid_sqlite_index_drop(db->cnid_sqlite_con, stale_uuids[i]) != 0
                    || asprintf(&stale_sql, "DROP TABLE IF EXISTS \"%s\"",
                                stale_uuids[i]) == -1) {
                stale_sql = NULL;
                removed = 0;
            } else {
                removed = cnid_sqlite_execute(db->cnid_sqlite_con, stale_sql) == 0;
                free(stale_sql);
            }

            if (removed) {
                removed = cnid_sqlite_delete_sequence_row(db->cnid_sqlite_con,
                                                          stale_uuids[i]) == 0;
            }

            /* the row stays the record of a full-text table that a library
             * without FTS5 cannot drop */
            if (removed) {
                removed = !cnid_sqlite_names_left(db->cnid_sqlite_con,
                                                  stale_uuids[i]);
            }

            if (removed) {
                removed = cnid_sqlite_delete_volumes_row(db->cnid_sqlite_con,
                                                         stale_uuids[i]) == 0;
            }

            if (!removed) {
                LOG(log_warning, logtype_cnid,
                    "cnid_sqlite_open: could not fully remove stale volume UUID "
                    "'%s' for path '%s'; keeping its entry to retry at the next "
                    "open", stale_uuids[i], vol->v_path);
            }

            free(stale_uuids[i]);
        }
    }

    /* The stamp is binary, so it is bound rather than built into the SQL */
    EC_NEG1(asprintf
            (&sql,
             "INSERT OR IGNORE INTO volumes "
             "(VolUUID, Volpath, Stamp, Depleted) "
             "VALUES(?, ?, ?, 0)"));
    EC_ZERO_LOG(sqlite3_prepare_v2
                (db->cnid_sqlite_con, sql, (int) strlen(sql), &transient_stmt, NULL));
    free(sql);
    sql = NULL;
    EC_ZERO_LOG(sqlite3_bind_text(transient_stmt,
                                  1, db->cnid_sqlite_voluuid_str,
                                  (int) strlen(db->cnid_sqlite_voluuid_str), SQLITE_STATIC));
    EC_ZERO_LOG(sqlite3_bind_text(transient_stmt,
                                  2, vol->v_path,
                                  (int) strlen(vol->v_path), SQLITE_STATIC));
    EC_ZERO_LOG(cnid_sqlite_bind_new_stamp(transient_stmt, 3));

    if (sqlite3_step(transient_stmt) != SQLITE_DONE) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: sqlite query error: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        EC_FAIL;
    }

    sqlite3_reset(transient_stmt);
    sqlite3_clear_bindings(transient_stmt);
    sqlite3_finalize(transient_stmt);
    transient_stmt = NULL;

    /*
     * Check whether CNID set overflowed before.
     * If that's the case, in cnid_sqlite_add() we'll ignore the CNID
     * "hint" taken from the AppleDouble file.
     */
    if (sqlite3_prepare_v2(db->cnid_sqlite_con,
                           "SELECT Depleted FROM volumes WHERE VolUUID = ?", -1, &transient_stmt,
                           NULL) != SQLITE_OK) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_open: prepare failed: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        EC_FAIL;
    }

    if (sqlite3_bind_text(transient_stmt, 1, db->cnid_sqlite_voluuid_str, -1,
                          SQLITE_STATIC) != SQLITE_OK) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_open: bind failed: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        sqlite3_reset(transient_stmt);
        EC_FAIL;
    }

    sqlite_return = sqlite3_step(transient_stmt);

    if (sqlite_return == SQLITE_ROW) {
        if (sqlite3_column_int(transient_stmt, 0)) {
            LOG(log_info, logtype_cnid,
                "CNID set for volume '%s' was depleted before, "
                "ignoring CNID hints in AppleDouble metadata\n"
                "It is recommended to rebuild the CNID database with 'dbd -f' "
                "for long-term reliability",
                vol->v_path);
            db->cnid_sqlite_flags |= CNID_SQLITE_FLAG_DEPLETED;
        }
    } else if (sqlite_return != SQLITE_DONE) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_open: step failed: %s",
            sqlite3_errmsg(db->cnid_sqlite_con));
        sqlite3_reset(transient_stmt);
        EC_FAIL;
    }

    sqlite3_reset(transient_stmt);
    sqlite3_clear_bindings(transient_stmt);
    sqlite3_stmt *exists_stmt = NULL;
    bool created = false;

    if (sqlite3_prepare_v2(db->cnid_sqlite_con,
                           "SELECT 1 FROM sqlite_master WHERE type = 'table' "
                           "AND name = ? COLLATE NOCASE", -1, &exists_stmt,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_text(exists_stmt, 1, db->cnid_sqlite_voluuid_str, -1,
                          SQLITE_STATIC);
        created = sqlite3_step(exists_stmt) == SQLITE_DONE;
        sqlite3_finalize(exists_stmt);
    }

    if (created) {
        LOG(log_info, logtype_cnid,
            "Creating new %s SQLite CNID database for volume '%s' in %s",
            priv ? "private" : "shared", vol->v_path, dbpath_str);
    }

    EC_NEG1(cnid_sqlite_create_table(db, false));
    /* Whether the table is empty. LIMIT 1 answers that: only its emptiness
     * matters, not the row count. */
    int table_is_empty = -1;
    char *check_sql = NULL;
    sqlite3_stmt *check_table_stmt = NULL;
    EC_NEG1(asprintf(&check_sql, "SELECT 1 FROM \"%s\" LIMIT 1;",
                     db->cnid_sqlite_voluuid_str));

    /* The seeding below needs a definite answer: an unseeded empty table hands
     * out the CNIDs AFP reserves. The prepare is inside the loop because it
     * takes the schema lock and can itself return SQLITE_BUSY. */
    for (int attempt = 0; attempt < CNID_SQLITE_EMPTY_PROBE_TRIES
            && table_is_empty < 0; attempt++) {
        if (sqlite3_prepare_v2(db->cnid_sqlite_con, check_sql, -1, &check_table_stmt,
                               NULL) == SQLITE_OK) {
            int check_return = sqlite3_step(check_table_stmt);

            if (check_return == SQLITE_ROW) {
                table_is_empty = 0;
            } else if (check_return == SQLITE_DONE) {
                table_is_empty = 1;
            } else {
                LOG(log_warning, logtype_cnid,
                    "cnid_sqlite_open: emptiness probe for volume '%s' failed: "
                    "%s", vol->v_path, sqlite3_errmsg(db->cnid_sqlite_con));
            }

            sqlite3_finalize(check_table_stmt);
            check_table_stmt = NULL;
        }
    }

    free(check_sql);
    check_sql = NULL;

    if (table_is_empty < 0) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_open: could not determine whether the CNID table for "
            "volume '%s' is empty", vol->v_path);
        EC_FAIL;
    }

    if (table_is_empty == 1) {
        /* Directory IDs from 1 to 16 are reserved.
         * The Directory ID of the root is always 2.
         * The root’s Parent ID is always 1.
         * (The root does not really have a parent;
         * this value is returned only if an AFP command asks
         * for the root’s Parent ID.)
         * Zero (0) is not a valid Directory ID.
         *
         * https://developer.apple.com/library/archive/documentation/Networking/Conceptual/AFP/Concepts/Concepts.html
         */
        LOG(log_debug, logtype_cnid,
            "Seeding the ID sequence of the empty CNID table for volume '%s'",
            vol->v_path);
        /* Seeding is one unit: a partly seeded sequence would hand out CNIDs
         * from the range AFP reserves */
        EC_NEG1(cnid_sqlite_begin(db->cnid_sqlite_con, &owned));

        if (cnid_sqlite_seed_sequence(db) < 0
                || cnid_sqlite_index_create(db) < 0) {
            cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
            EC_FAIL;
        }

        EC_NEG1(cnid_sqlite_commit(db->cnid_sqlite_con, &owned));
        /* Verify the sequence was set correctly */
        sqlite3_stmt *verify_stmt = NULL;
        EC_NEG1(asprintf(&sql, "SELECT seq FROM sqlite_sequence WHERE name = '%s';",
                         db->cnid_sqlite_voluuid_str));

        if (sqlite3_prepare_v2(db->cnid_sqlite_con, sql, -1, &verify_stmt,
                               NULL) == SQLITE_OK) {
            if (sqlite3_step(verify_stmt) == SQLITE_ROW) {
                int64_t seq = sqlite3_column_int64(verify_stmt, 0);
                LOG(log_debug, logtype_cnid,
                    "Verified: sqlite_sequence initialized to seq = %" PRId64, seq);
            } else {
                LOG(log_warning, logtype_cnid,
                    "No row found in sqlite_sequence after initialization");
            }

            sqlite3_finalize(verify_stmt);
        } else {
            LOG(log_warning, logtype_cnid,
                "Failed to verify sqlite_sequence initialization");
        }

        free(sql);
        sql = NULL;
    } else {
        LOG(log_debug, logtype_cnid,
            "CNID table for volume '%s' is already initialized", vol->v_path);
    }

    cnid_sqlite_check_schema(db);
    EC_ZERO(init_prepared_stmt(db));
    LOG(log_debug, logtype_cnid,
        "Finished initializing sqlite CNID module for volume '%s'",
        vol->v_path);
EC_CLEANUP:

    if (transient_stmt) {
        sqlite3_finalize(transient_stmt);
    }

    if (ret != 0) {
        if (dbpath_str) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_open: can't open CNID database '%s' of "
                "volume '%s'", dbpath_str, vol->v_path);
        }

        if (cdb) {
            free(cdb);
        }

        cdb = NULL;

        if (db) {
            /* The connection is unreachable after this, so an abandoned
             * transaction would hold the write lock for the life of the
             * process */
            if (db->cnid_sqlite_con) {
                cnid_sqlite_rollback(db->cnid_sqlite_con, &owned);
                close_prepared_stmt(db);
                sqlite3_close(db->cnid_sqlite_con);
            }

            if (db->cnid_sqlite_voluuid_str) {
                free(db->cnid_sqlite_voluuid_str);
            }

            free(db);
        }
    }

    if (sql) {
        free(sql);
    }

    if (dbpath) {
        bdestroy(dbpath);
    }

    return cdb;
}

/*!
 * @brief Give a shared volume's database directory one of SQLite's files
 *
 * Only root may add an entry to the directory. Root's entry is never renamed
 * or removed, as sessions may hold it open.
 *
 * @param[in] vol    shared volume
 * @param[in] dirfd  its database directory, opened without following a link
 * @param[in] name   the file's name in the directory
 * @returns 0, or -1 after a LOG line
 */
static int cnid_sqlite_prepare_file(const struct vol *vol, int dirfd,
                                    const char *name)
{
    const gid_t sessions = vol->v_obj->options.netatalk_gid;
    struct stat st;
    int fd = -1;

    /* the second pass meets the file another preparer as root made meanwhile,
     * as dbd does beside the master */
    for (int pass = 0; fd < 0 && pass < 2; pass++) {
        if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) {
                LOG(log_error, logtype_cnid, "cnid_sqlite_prepare: %s/%s: %s",
                    vol->v_dbpath, name, strerror(errno));
                return -1;
            }
        } else if (cnid_sqlite_sound_file(&st, true) && st.st_gid == sessions) {
            /* a sound file is checked without an open, whose close would
             * drop the SQLite locks a tool run as root holds on it */
            return 0;
        } else if (st.st_uid == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1
                   && ((st.st_mode & 07777) == 0666
                       || (st.st_mode & 07777) == 0660)) {
            /* an earlier release's file of mode 0666, or one of another group,
             * keeps its CNIDs: it takes the group and mode 0660 in place */
            const ino_t earlier = st.st_ino;
            const gid_t was_gid = st.st_gid;
            const mode_t was_mode = st.st_mode & 07777;

            if ((fd = openat(dirfd, name, O_RDWR | O_NOFOLLOW | O_NONBLOCK
                             | O_CLOEXEC)) < 0 || fstat(fd, &st) != 0
                    || st.st_ino != earlier) {
                LOG(log_error, logtype_cnid, "cnid_sqlite_prepare: %s/%s: %s",
                    vol->v_dbpath, name, fd < 0 ? strerror(errno)
                    : "another file took the name; refused");

                if (fd >= 0) {
                    close(fd);
                }

                return -1;
            }

            LOG(log_note, logtype_cnid,
                "cnid_sqlite_prepare: %s/%s: group %ju and mode %04o, now "
                "group %s and mode 0660", vol->v_dbpath, name,
                (uintmax_t)was_gid, (unsigned int)was_mode, NETATALK_GROUP);
            break;
        } else if (st.st_uid == 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_prepare: %s/%s: root's %s of group %ju, mode "
                "%04o and %ju links, not the master's; refused: %s",
                vol->v_dbpath, name, S_ISREG(st.st_mode) ? "file"
                : S_ISLNK(st.st_mode) ? "link" : "entry",
                (uintmax_t)st.st_gid, (unsigned int)(st.st_mode & 07777),
                (uintmax_t)st.st_nlink, S_ISREG(st.st_mode) && st.st_nlink == 1
                ? "chmod 0660 and chgrp " NETATALK_GROUP " it, which keeps "
                "the volume's CNIDs"
                : S_ISREG(st.st_mode)
                ? "move it aside, as its other name may be another file, and "
                "the master makes the file again"
                : "remove it, and the master makes the file again");
            return -1;
        } else if (S_ISDIR(st.st_mode)) {
            /* a user's directory may hold entries */
            if (cnid_move_aside(vol, dirfd, name, &st, "a user's") != 0) {
                return -1;
            }
        } else if (unlinkat(dirfd, name, 0) != 0) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_prepare: %s/%s, a user's: %s", vol->v_dbpath,
                name, strerror(errno));
            return -1;
        } else {
            LOG(log_warning, logtype_cnid,
                "cnid_sqlite_prepare: %s/%s was a user's; removed",
                vol->v_dbpath, name);
        }

        if ((fd = openat(dirfd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW
                         | O_NONBLOCK | O_CLOEXEC, 0660)) < 0
                && errno != EEXIST) {
            LOG(log_error, logtype_cnid, "cnid_sqlite_prepare: %s/%s: %s",
                vol->v_dbpath, name, strerror(errno));
            return -1;
        }
    }

    if (fd < 0) {
        LOG(log_error, logtype_cnid,
            "cnid_sqlite_prepare: %s/%s: another entry took the name while it "
            "was made; refused", vol->v_dbpath, name);
        return -1;
    }

    /* the umask may narrow a new file, and an existing one keeps its own */
    if (fstat(fd, &st) != 0
            || (st.st_gid != sessions && fchown(fd, (uid_t) -1, sessions) != 0)
            || ((st.st_mode & 07777) != 0660 && fchmod(fd, 0660) != 0)) {
        LOG(log_error, logtype_cnid, "cnid_sqlite_prepare: %s/%s: %s",
            vol->v_dbpath, name, strerror(errno));
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

/*!
 * @brief Make a shared volume's database files for the sessions to share
 *
 * Each is made empty when missing: SQLite reads an empty database as empty, an
 * empty WAL or journal as none, and builds an empty -shm afresh.
 *
 * @param[in] vol    shared volume
 * @param[in] dirfd  its database directory, opened without following a link
 * @returns 0, or -1 after a LOG line
 */
static int cnid_sqlite_prepare(const struct vol *vol, int dirfd)
{
    const size_t n = sizeof(cnid_sqlite_files) / sizeof(cnid_sqlite_files[0]);
    char name[MAXPATHLEN];

    for (size_t i = 0; i < n; i++) {
        if (strchr(vol->v_localname, '/') != NULL
                || snprintf(name, sizeof(name), "%s.sqlite%s",
                            vol->v_localname, cnid_sqlite_files[i])
                >= (int)sizeof(name)) {
            LOG(log_error, logtype_cnid,
                "cnid_sqlite_prepare: volume \"%s\" names no database file",
                vol->v_localname);
            return -1;
        }

        if (cnid_sqlite_prepare_file(vol, dirfd, name) != 0) {
            return -1;
        }
    }

    return 0;
}

struct _cnid_module cnid_sqlite_module = {
    .name = "sqlite",
    .cnid_open = cnid_sqlite_open,
    .cnid_prepare = cnid_sqlite_prepare
};
