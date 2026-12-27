/*
 * Copyright (C) 2013 Ralph Boehme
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
 * @brief MySQL CNID backend
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include <atalk/adouble.h>
#include <atalk/cnid_mysql_private.h>
#include <atalk/cnid_private.h>
#include <atalk/errchk.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/sl_names.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

/* A hint binds as an explicit Id, raising the AUTO_INCREMENT high-water mark.
 * Hints come from AppleDouble/EA metadata any file owner can write, so the
 * reserve must be wide enough that a planted hint cannot put the depletion
 * reset — which empties the table and disconnects every session — within reach
 * of ordinary file creation. Hints inside the reserve are not inserted. */
#define CNID_MYSQL_HINT_RESERVE    (1u << 28)
#define CNID_MYSQL_MAX_HINT        (UINT32_MAX - CNID_MYSQL_HINT_RESERVE)

/* Bound on the lookup-then-insert and update-then-verify cycles: a duplicate-key
 * race that keeps repeating would otherwise spin the session forever */
#define CNID_MYSQL_ADD_ATTEMPTS 16

/* Bound on lost-session recovery: a server that reconnects but keeps dropping
 * the execute would otherwise hold the child inside cnid_add() indefinitely,
 * out of reach of the deferred-die path */
#define CNID_MYSQL_RECONNECT_ATTEMPTS 2

/*
 * The column of folded names: netatalk folds a name for case and diacritics
 * as the matcher does, so a search compares bytes whatever the collation.
 * The 1 in its name is the version of the folding, so a netatalk that folds
 * otherwise never reads it. A row without a folded name, as an older
 * netatalk writes one, holds NULL.
 */
#define CNID_MYSQL_FOLDED_NAME  "Folded1"
#define CNID_MYSQL_FOLDED       CNID_MYSQL_FOLDED_NAME " VARBINARY(1020) NULL"
/* Bytes of a folded name the column holds; a longer one is NULL */
#define CNID_MYSQL_FOLDED_MAX   1020

/* The folder flag: a row written without it counts as a possible folder, and
 * key DirKids lists a folder's folders */
#define CNID_MYSQL_ISDIR        "IsDir TINYINT NOT NULL DEFAULT 1"
/* A volume's CNID table, after its name in a CREATE TABLE;
 * cnid_mysql_key_idfolded() adds key IdFolded */
#define CNID_MYSQL_TABLE "(Id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT," \
    "Name VARCHAR(255) NOT NULL," \
    "Did INT UNSIGNED NOT NULL," \
    "DevNo BIGINT UNSIGNED NOT NULL," \
    "InodeNo BIGINT UNSIGNED NOT NULL," CNID_MYSQL_FOLDED "," \
    CNID_MYSQL_ISDIR "," \
    "UNIQUE DidName(Did, Name), UNIQUE DevIno(DevNo, InodeNo)," \
    "KEY DirKids(Did, IsDir)) " \
    "ENGINE=InnoDB AUTO_INCREMENT=17"

static MYSQL_BIND lookup_param[4], lookup_result[6];
static MYSQL_BIND add_param[6], put_param[7];
static MYSQL_BIND get_param[2], get_result[1];
static MYSQL_BIND delete_param[1];
static MYSQL_BIND delete_row_param[5];
static MYSQL_BIND update_row_param[7], del_devino_other_param[3];
static MYSQL_BIND check_row_param[5];
static MYSQL_BIND resolve_param[1], resolve_result[4];
static MYSQL_BIND purge_param[5];
static MYSQL_BIND dirlist_param[2], dirlist_result[4];
static unsigned long long dirlist_param_max;
static unsigned long long dirlist_result_id;
static char               dirlist_result_name[MAXPATHLEN];
static unsigned long      dirlist_result_name_len;
static unsigned long long dirlist_result_dev;
static unsigned long long dirlist_result_ino;

/*!
 * Prepared statement parameters
 */
static char               stmt_param_name[MAXPATHLEN];
static unsigned long      stmt_param_name_len;
/* the folded name, 0 bytes for none */
static char               stmt_param_folded[CNID_MYSQL_FOLDED_MAX];
static unsigned long      stmt_param_folded_len;
static signed char        stmt_param_isdir;
static unsigned long long stmt_param_id;
static unsigned long long stmt_param_did;
static unsigned long long stmt_param_dev;
static unsigned long long stmt_param_ino;
/* the device and inode update_row sets, which del_devino_other matches */
static unsigned long long stmt_param_newdev;
static unsigned long long stmt_param_newino;

/*!
 * lookup result parameters
 */
static unsigned long long lookup_result_id;
static unsigned long long lookup_result_did;
static char               lookup_result_name[MAXPATHLEN];
static unsigned long      lookup_result_name_len;
static unsigned long long lookup_result_dev;
static unsigned long long lookup_result_ino;
static signed char        lookup_result_isdir;
static unsigned long long get_result_id;
static unsigned long long resolve_result_did;
static char               resolve_result_name[MAXPATHLEN];
static unsigned long      resolve_result_name_len;
static unsigned long long resolve_result_dev;
static unsigned long long resolve_result_ino;

/*!
 * @brief Tell whether a CNID hint from AppleDouble or EA metadata is safe to
 * bind
 *
 * The call rejects the reserved range under CNID_START. It also rejects any
 * value above CNID_MYSQL_MAX_HINT, which as an explicit Id would push the
 * AUTO_INCREMENT high-water mark toward the depletion reset.
 *
 * @param[in] hint  CNID in network order
 * @returns true when CNID_START <= hint <= CNID_MYSQL_MAX_HINT in host order
 */
static bool cnid_mysql_hint_usable(cnid_t hint)
{
    uint32_t id = ntohl(hint);
    return id >= CNID_START && id <= CNID_MYSQL_MAX_HINT;
}

/*!
 * @brief Prepare the lookup statement of a MySQL CNID table
 *
 * The statement selects the rows that match an object's name and parent, or
 * its device and inode, and their folder flag where the table has it.
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_lookup(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    lookup_param[0].buffer_type    = MYSQL_TYPE_STRING;
    lookup_param[0].buffer         = &stmt_param_name;
    lookup_param[0].buffer_length  = sizeof(stmt_param_name);
    lookup_param[0].length         = &stmt_param_name_len;
    lookup_param[1].buffer_type    = MYSQL_TYPE_LONGLONG;
    lookup_param[1].buffer         = &stmt_param_did;
    lookup_param[1].is_unsigned    = true;
    lookup_param[2].buffer_type    = MYSQL_TYPE_LONGLONG;
    lookup_param[2].buffer         = &stmt_param_dev;
    lookup_param[2].is_unsigned    = true;
    lookup_param[3].buffer_type    = MYSQL_TYPE_LONGLONG;
    lookup_param[3].buffer         = &stmt_param_ino;
    lookup_param[3].is_unsigned    = true;
    lookup_result[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    lookup_result[0].buffer        = &lookup_result_id;
    lookup_result[0].is_unsigned   = true;
    lookup_result[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    lookup_result[1].buffer        = &lookup_result_did;
    lookup_result[1].is_unsigned   = true;
    lookup_result[2].buffer_type   = MYSQL_TYPE_STRING;
    lookup_result[2].buffer        = &lookup_result_name;
    lookup_result[2].buffer_length = sizeof(lookup_result_name);
    lookup_result[2].length        = &lookup_result_name_len;
    lookup_result[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    lookup_result[3].buffer        = &lookup_result_dev;
    lookup_result[3].is_unsigned   = true;
    lookup_result[4].buffer_type   = MYSQL_TYPE_LONGLONG;
    lookup_result[4].buffer        = &lookup_result_ino;
    lookup_result[4].is_unsigned   = true;
    lookup_result[5].buffer_type   = MYSQL_TYPE_TINY;
    lookup_result[5].buffer        = &lookup_result_isdir;
    EC_NULL(db->cnid_lookup_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "SELECT Id,Did,Name,DevNo,InodeNo%s FROM `%s` "
                     "WHERE (Name=? AND Did=?) OR (DevNo=? AND InodeNo=?)",
                     db->cnid_mysql_isdir ? ",IsDir" : "",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_lookup_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_lookup_stmt, lookup_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Point a statement parameter at the folded name
 *
 * NULLIF() in the statements stores the 0 bytes of no fold as NULL.
 *
 * @param[out] param  the parameter
 */
static void cnid_mysql_folded_param(MYSQL_BIND *param)
{
    param->buffer_type   = MYSQL_TYPE_BLOB;
    param->buffer        = stmt_param_folded;
    param->buffer_length = sizeof(stmt_param_folded);
    param->length        = &stmt_param_folded_len;
}

/*!
 * @brief Fold a name into the statement parameter of the folded column
 *
 * A fold longer than the column, or none for want of memory, leaves the
 * column NULL, which every search takes as a candidate.
 *
 * @param[in] name     the name
 * @param[in] len      bytes of name
 * @param[in] charset  the name's charset, the volume's
 */
static void cnid_mysql_fold_param(const char *name, size_t len,
                                  charset_t charset)
{
    char *folded = sl_name_fold_in(name, len, charset);
    size_t n = folded != NULL ? strlen(folded) : 0;
    stmt_param_folded_len = 0;

    if (folded != NULL && n <= sizeof(stmt_param_folded)) {
        memcpy(stmt_param_folded, folded, n);
        stmt_param_folded_len = n;
    }

    free(folded);
}

/*!
 * @brief Prepare the insert statement for a new entry, numbered by
 * AUTO_INCREMENT
 *
 * A table with the folder flag holds folded names; on another, the prepare
 * tells whether it has them.
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_add(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    EC_NULL(db->cnid_add_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "INSERT INTO `%s` (Name,Did,DevNo,InodeNo,"
                     CNID_MYSQL_FOLDED_NAME "%s) VALUES(?,?,?,?,NULLIF(?,'')%s)",
                     db->cnid_mysql_voluuid_str,
                     db->cnid_mysql_isdir ? ",IsDir" : "",
                     db->cnid_mysql_isdir ? ",?" : ""));
    db->cnid_mysql_folded = false;

    if (mysql_stmt_prepare(db->cnid_add_stmt, sql, strlen(sql)) == 0) {
        db->cnid_mysql_folded = true;
    } else if (db->cnid_mysql_isdir
               || mysql_stmt_errno(db->cnid_add_stmt) != ER_BAD_FIELD_ERROR) {
        LOG(log_error, logtype_cnid, "init_prepared_stmt_add: %s",
            mysql_stmt_error(db->cnid_add_stmt));
        EC_FAIL;
    } else {
        free(sql);
        sql = NULL;
        EC_NEG1(asprintf(&sql,
                         "INSERT INTO `%s` (Name,Did,DevNo,InodeNo) "
                         "VALUES(?,?,?,?)", db->cnid_mysql_voluuid_str));
        EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_add_stmt, sql, strlen(sql)));
    }

    add_param[0].buffer_type    = MYSQL_TYPE_STRING;
    add_param[0].buffer         = &stmt_param_name;
    add_param[0].buffer_length  = sizeof(stmt_param_name);
    add_param[0].length         = &stmt_param_name_len;
    add_param[1].buffer_type    = MYSQL_TYPE_LONGLONG;
    add_param[1].buffer         = &stmt_param_did;
    add_param[1].is_unsigned    = true;
    add_param[2].buffer_type    = MYSQL_TYPE_LONGLONG;
    add_param[2].buffer         = &stmt_param_dev;
    add_param[2].is_unsigned    = true;
    add_param[3].buffer_type    = MYSQL_TYPE_LONGLONG;
    add_param[3].buffer         = &stmt_param_ino;
    add_param[3].is_unsigned    = true;
    cnid_mysql_folded_param(&add_param[4]);
    add_param[5].buffer_type    = MYSQL_TYPE_TINY;
    add_param[5].buffer         = &stmt_param_isdir;
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_add_stmt, add_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the insert statement for an entry with an explicit CNID
 *
 * The statement writes the folded name where init_prepared_stmt_add() found
 * the column, and the folder flag where the table has it.
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_put(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    EC_NULL(db->cnid_put_stmt = mysql_stmt_init(db->cnid_mysql_con));

    if (db->cnid_mysql_folded) {
        EC_NEG1(asprintf(&sql,
                         "INSERT INTO `%s` (Id,Name,Did,DevNo,InodeNo,"
                         CNID_MYSQL_FOLDED_NAME "%s) "
                         "VALUES(?,?,?,?,?,NULLIF(?,'')%s)",
                         db->cnid_mysql_voluuid_str,
                         db->cnid_mysql_isdir ? ",IsDir" : "",
                         db->cnid_mysql_isdir ? ",?" : ""));
    } else {
        EC_NEG1(asprintf(&sql,
                         "INSERT INTO `%s` (Id,Name,Did,DevNo,InodeNo) "
                         "VALUES(?,?,?,?,?)", db->cnid_mysql_voluuid_str));
    }

    put_param[0].buffer_type    = MYSQL_TYPE_LONGLONG;
    put_param[0].buffer         = &stmt_param_id;
    put_param[0].is_unsigned    = true;
    put_param[1].buffer_type    = MYSQL_TYPE_STRING;
    put_param[1].buffer         = &stmt_param_name;
    put_param[1].buffer_length  = sizeof(stmt_param_name);
    put_param[1].length         = &stmt_param_name_len;
    put_param[2].buffer_type    = MYSQL_TYPE_LONGLONG;
    put_param[2].buffer         = &stmt_param_did;
    put_param[2].is_unsigned    = true;
    put_param[3].buffer_type    = MYSQL_TYPE_LONGLONG;
    put_param[3].buffer         = &stmt_param_dev;
    put_param[3].is_unsigned    = true;
    put_param[4].buffer_type    = MYSQL_TYPE_LONGLONG;
    put_param[4].buffer         = &stmt_param_ino;
    put_param[4].is_unsigned    = true;
    cnid_mysql_folded_param(&put_param[5]);
    put_param[6].buffer_type    = MYSQL_TYPE_TINY;
    put_param[6].buffer         = &stmt_param_isdir;
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_put_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_put_stmt, put_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the statement that finds the CNID of a name in a directory
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_get(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    get_param[0].buffer_type   = MYSQL_TYPE_STRING;
    get_param[0].buffer        = &stmt_param_name;
    get_param[0].buffer_length = sizeof(stmt_param_name);
    get_param[0].length        = &stmt_param_name_len;
    get_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    get_param[1].buffer        = &stmt_param_did;
    get_param[1].is_unsigned   = true;
    get_result[0].buffer_type  = MYSQL_TYPE_LONGLONG;
    get_result[0].buffer       = &get_result_id;
    get_result[0].is_unsigned  = true;
    EC_NULL(db->cnid_get_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql, "SELECT Id FROM `%s` WHERE Name=? AND Did=?",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_get_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_get_stmt, get_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the statement that removes an entry by CNID
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_delete(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    delete_param[0].buffer_type = MYSQL_TYPE_LONGLONG;
    delete_param[0].buffer      = &stmt_param_id;
    delete_param[0].is_unsigned = true;
    EC_NULL(db->cnid_delete_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql, "DELETE FROM `%s` WHERE Id=?",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_delete_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_delete_stmt, delete_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the delete of a row by CNID, parent, name, device and inode
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_delete_row(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    delete_row_param[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    delete_row_param[0].buffer        = &stmt_param_id;
    delete_row_param[0].is_unsigned   = true;
    delete_row_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    delete_row_param[1].buffer        = &stmt_param_did;
    delete_row_param[1].is_unsigned   = true;
    delete_row_param[2].buffer_type   = MYSQL_TYPE_BLOB;
    delete_row_param[2].buffer        = &stmt_param_name;
    delete_row_param[2].buffer_length = sizeof(stmt_param_name);
    delete_row_param[2].length        = &stmt_param_name_len;
    delete_row_param[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    delete_row_param[3].buffer        = &stmt_param_dev;
    delete_row_param[3].is_unsigned   = true;
    delete_row_param[4].buffer_type   = MYSQL_TYPE_LONGLONG;
    delete_row_param[4].buffer        = &stmt_param_ino;
    delete_row_param[4].is_unsigned   = true;
    EC_NULL(db->cnid_delete_row_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "DELETE FROM `%s` WHERE Id=? AND Did=? AND %s "
                     "AND DevNo=? AND InodeNo=?",
                     db->cnid_mysql_voluuid_str, db->cnid_mysql_name_is));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_delete_row_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_delete_row_stmt,
                                      delete_row_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the conditional update of a row's device and inode
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_update_row(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    update_row_param[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[0].buffer        = &stmt_param_newdev;
    update_row_param[0].is_unsigned   = true;
    update_row_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[1].buffer        = &stmt_param_newino;
    update_row_param[1].is_unsigned   = true;
    update_row_param[2].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[2].buffer        = &stmt_param_id;
    update_row_param[2].is_unsigned   = true;
    update_row_param[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[3].buffer        = &stmt_param_did;
    update_row_param[3].is_unsigned   = true;
    update_row_param[4].buffer_type   = MYSQL_TYPE_BLOB;
    update_row_param[4].buffer        = &stmt_param_name;
    update_row_param[4].buffer_length = sizeof(stmt_param_name);
    update_row_param[4].length        = &stmt_param_name_len;
    update_row_param[5].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[5].buffer        = &stmt_param_dev;
    update_row_param[5].is_unsigned   = true;
    update_row_param[6].buffer_type   = MYSQL_TYPE_LONGLONG;
    update_row_param[6].buffer        = &stmt_param_ino;
    update_row_param[6].is_unsigned   = true;
    EC_NULL(db->cnid_update_row_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "UPDATE `%s` SET DevNo=?, InodeNo=? WHERE Id=? AND Did=? "
                     "AND %s AND DevNo=? AND InodeNo=?",
                     db->cnid_mysql_voluuid_str, db->cnid_mysql_name_is));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_update_row_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_update_row_stmt,
                                      update_row_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the removal of the other rows that record a device and inode
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_del_devino_other(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    del_devino_other_param[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    del_devino_other_param[0].buffer        = &stmt_param_newdev;
    del_devino_other_param[0].is_unsigned   = true;
    del_devino_other_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    del_devino_other_param[1].buffer        = &stmt_param_newino;
    del_devino_other_param[1].is_unsigned   = true;
    del_devino_other_param[2].buffer_type   = MYSQL_TYPE_LONGLONG;
    del_devino_other_param[2].buffer        = &stmt_param_id;
    del_devino_other_param[2].is_unsigned   = true;
    EC_NULL(db->cnid_del_devino_other_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "DELETE FROM `%s` WHERE DevNo=? AND InodeNo=? AND Id<>?",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_del_devino_other_stmt, sql,
                                   strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_del_devino_other_stmt,
                                      del_devino_other_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the update's check of its row, which locks it on InnoDB
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_check_row(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    check_row_param[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    check_row_param[0].buffer        = &stmt_param_id;
    check_row_param[0].is_unsigned   = true;
    check_row_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    check_row_param[1].buffer        = &stmt_param_did;
    check_row_param[1].is_unsigned   = true;
    check_row_param[2].buffer_type   = MYSQL_TYPE_BLOB;
    check_row_param[2].buffer        = &stmt_param_name;
    check_row_param[2].buffer_length = sizeof(stmt_param_name);
    check_row_param[2].length        = &stmt_param_name_len;
    check_row_param[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    check_row_param[3].buffer        = &stmt_param_dev;
    check_row_param[3].is_unsigned   = true;
    check_row_param[4].buffer_type   = MYSQL_TYPE_LONGLONG;
    check_row_param[4].buffer        = &stmt_param_ino;
    check_row_param[4].is_unsigned   = true;
    EC_NULL(db->cnid_check_row_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "SELECT Id FROM `%s` WHERE Id=? AND Did=? AND %s "
                     "AND DevNo=? AND InodeNo=? FOR UPDATE",
                     db->cnid_mysql_voluuid_str, db->cnid_mysql_name_is));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_check_row_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_check_row_stmt,
                                      check_row_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the read of a CNID's parent, name, device and inode
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_resolve(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    resolve_param[0].buffer_type    = MYSQL_TYPE_LONGLONG;
    resolve_param[0].buffer         = &stmt_param_id;
    resolve_param[0].is_unsigned    = true;
    resolve_result[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    resolve_result[0].buffer        = &resolve_result_did;
    resolve_result[0].is_unsigned   = true;
    resolve_result[1].buffer_type   = MYSQL_TYPE_STRING;
    resolve_result[1].buffer        = &resolve_result_name;
    resolve_result[1].buffer_length = sizeof(resolve_result_name);
    resolve_result[1].length        = &resolve_result_name_len;
    resolve_result[2].buffer_type   = MYSQL_TYPE_LONGLONG;
    resolve_result[2].buffer        = &resolve_result_dev;
    resolve_result[2].is_unsigned   = true;
    resolve_result[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    resolve_result[3].buffer        = &resolve_result_ino;
    resolve_result[3].is_unsigned   = true;
    EC_NULL(db->cnid_resolve_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql, "SELECT Did, Name, DevNo, InodeNo FROM `%s` "
                           "WHERE Id=?", db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_resolve_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_resolve_stmt, resolve_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the statement that removes every entry clashing with an update
 *
 * The statement removes the rows that match the CNID, the name and parent, or
 * the device and inode.
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_purge(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    purge_param[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    purge_param[0].buffer        = &stmt_param_id;
    purge_param[0].is_unsigned   = true;
    purge_param[1].buffer_type   = MYSQL_TYPE_LONGLONG;
    purge_param[1].buffer        = &stmt_param_did;
    purge_param[1].is_unsigned   = true;
    purge_param[2].buffer_type   = MYSQL_TYPE_STRING;
    purge_param[2].buffer        = &stmt_param_name;
    purge_param[2].buffer_length = sizeof(stmt_param_name);
    purge_param[2].length        = &stmt_param_name_len;
    purge_param[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    purge_param[3].buffer        = &stmt_param_dev;
    purge_param[3].is_unsigned   = true;
    purge_param[4].buffer_type   = MYSQL_TYPE_LONGLONG;
    purge_param[4].buffer        = &stmt_param_ino;
    purge_param[4].is_unsigned   = true;
    EC_NULL(db->cnid_purge_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "DELETE FROM `%s` WHERE Id=? OR (Did=? AND Name=?) "
                     "OR (DevNo=? AND InodeNo=?)",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_purge_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_purge_stmt, purge_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/*!
 * @brief Prepare the statement that lists the rows of one folder
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 when preparing or binding fails
 */
static int init_prepared_stmt_dirlist(CNID_mysql_private *db)
{
    EC_INIT;
    char *sql = NULL;
    dirlist_param[0].buffer_type    = MYSQL_TYPE_LONGLONG;
    dirlist_param[0].buffer         = &stmt_param_did;
    dirlist_param[0].is_unsigned    = true;
    dirlist_param[1].buffer_type    = MYSQL_TYPE_LONGLONG;
    dirlist_param[1].buffer         = &dirlist_param_max;
    dirlist_param[1].is_unsigned    = true;
    dirlist_result[0].buffer_type   = MYSQL_TYPE_LONGLONG;
    dirlist_result[0].buffer        = &dirlist_result_id;
    dirlist_result[0].is_unsigned   = true;
    dirlist_result[1].buffer_type   = MYSQL_TYPE_STRING;
    dirlist_result[1].buffer        = &dirlist_result_name;
    dirlist_result[1].buffer_length = sizeof(dirlist_result_name);
    dirlist_result[1].length        = &dirlist_result_name_len;
    dirlist_result[2].buffer_type   = MYSQL_TYPE_LONGLONG;
    dirlist_result[2].buffer        = &dirlist_result_dev;
    dirlist_result[2].is_unsigned   = true;
    dirlist_result[3].buffer_type   = MYSQL_TYPE_LONGLONG;
    dirlist_result[3].buffer        = &dirlist_result_ino;
    dirlist_result[3].is_unsigned   = true;
    EC_NULL(db->cnid_dirlist_stmt = mysql_stmt_init(db->cnid_mysql_con));
    EC_NEG1(asprintf(&sql,
                     "SELECT Id,Name,DevNo,InodeNo FROM `%s` "
                     "WHERE Did=? LIMIT ?",
                     db->cnid_mysql_voluuid_str));
    EC_ZERO_LOG(mysql_stmt_prepare(db->cnid_dirlist_stmt, sql, strlen(sql)));
    EC_ZERO_LOG(mysql_stmt_bind_param(db->cnid_dirlist_stmt, dirlist_param));
EC_CLEANUP:

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

static void close_prepared_stmt(CNID_mysql_private *db);

/*!
 * @brief Set the SQL that compares a row's name with a name read back
 *
 * Name converts to the results charset, as a read converts it, and compares
 * as bytes: an unchanged name matches whatever the column's charset, and a
 * name that differs in case alone does not. A charset name the SQL cannot
 * carry falls back to the table's collation.
 *
 * @param[in,out] db       MySQL backend state
 * @param[in]     charset  the connection's character_set_results, or NULL
 *                         when a read hands names back as stored
 */
static void cnid_mysql_set_name_is(CNID_mysql_private *db,
                                   const char *charset)
{
    if (charset == NULL) {
        snprintf(db->cnid_mysql_name_is, sizeof(db->cnid_mysql_name_is),
                 "CAST(Name AS BINARY)=?");
    } else if (charset[0] != '\0' && strlen(charset) < 32
               && strspn(charset, "abcdefghijklmnopqrstuvwxyz0123456789_")
               == strlen(charset)) {
        snprintf(db->cnid_mysql_name_is, sizeof(db->cnid_mysql_name_is),
                 "CAST(CONVERT(Name USING %s) AS BINARY)=?", charset);
    } else {
        LOG(log_warning, logtype_cnid,
            "MySQL results charset '%s' has no usable name; row names compare "
            "under the table's collation", charset);
        snprintf(db->cnid_mysql_name_is, sizeof(db->cnid_mysql_name_is),
                 "Name=?");
    }
}

/*!
 * @brief Prepare the statements of a MySQL CNID table
 *
 * A failure closes every statement and sets CNID_ERR_DB, which ends the
 * session. The lookup or purge before an add's or an update's insert then
 * finds its statement NULL in cnid_mysql_stmt_execute(), which prepares them
 * all again.
 *
 * @param[in,out] db  MySQL backend state with the connection and the table name
 * @returns 0, or -1 with errno CNID_ERR_DB when one fails
 */
static int init_prepared_stmt(CNID_mysql_private *db)
{
    EC_INIT;
    EC_ZERO(init_prepared_stmt_lookup(db));
    EC_ZERO(init_prepared_stmt_dirlist(db));
    EC_ZERO(init_prepared_stmt_add(db));
    EC_ZERO(init_prepared_stmt_put(db));
    EC_ZERO(init_prepared_stmt_get(db));
    EC_ZERO(init_prepared_stmt_delete(db));
    EC_ZERO(init_prepared_stmt_delete_row(db));
    EC_ZERO(init_prepared_stmt_update_row(db));
    EC_ZERO(init_prepared_stmt_del_devino_other(db));
    EC_ZERO(init_prepared_stmt_check_row(db));
    EC_ZERO(init_prepared_stmt_resolve(db));
    EC_ZERO(init_prepared_stmt_purge(db));
    db->cnid_mysql_stmt_thread = mysql_thread_id(db->cnid_mysql_con);
EC_CLEANUP:

    if (ret != 0) {
        close_prepared_stmt(db);
        errno = CNID_ERR_DB;
    }

    EC_EXIT;
}

/*!
 * @brief Close and clear the backend's prepared MySQL statements
 *
 * NULL-safe, and NULLs each statement after closing it. A failed recovery
 * leaves a mix of closed and live statements, and a later close or re-init must
 * neither double-close nor leak the survivors.
 *
 * @param[in,out] db  backend private data holding the statement pointers
 */
static void close_prepared_stmt(CNID_mysql_private *db)
{
    MYSQL_STMT **stmts[] = {
        &db->cnid_lookup_stmt, &db->cnid_add_stmt, &db->cnid_put_stmt,
        &db->cnid_get_stmt, &db->cnid_delete_stmt, &db->cnid_resolve_stmt,
        &db->cnid_purge_stmt, &db->cnid_dirlist_stmt,
        &db->cnid_delete_row_stmt, &db->cnid_update_row_stmt,
        &db->cnid_del_devino_other_stmt, &db->cnid_check_row_stmt,
    };

    for (size_t i = 0; i < sizeof(stmts) / sizeof(stmts[0]); i++) {
        if (*stmts[i]) {
            mysql_stmt_close(*stmts[i]);
            *stmts[i] = NULL;
        }
    }
}

/*!
 * @brief Classify a MySQL error code as a CNID_ERR_* errno
 *
 * Lock wait timeouts and deadlocks become CNID_ERR_BUSY, because the lock
 * frees again. InnoDB reports a deadlock at once, and concurrent sessions that
 * insert into one CNID table hit both codes routinely. Crashed tables become
 * CNID_ERR_CORRUPT. Any other code becomes CNID_ERR_DB, which ends the session.
 *
 * @param[in] mysql_error_code  MySQL error number, or 0 for a failure without
 *                              one
 */
static void cnid_mysql_set_errno(unsigned int mysql_error_code)
{
    switch (mysql_error_code) {
    case ER_LOCK_WAIT_TIMEOUT:
    case ER_LOCK_DEADLOCK:
        errno = CNID_ERR_BUSY;
        break;

    case ER_CRASHED_ON_USAGE:
    case ER_CRASHED_ON_REPAIR:
        errno = CNID_ERR_CORRUPT;
        break;

    default:
        errno = CNID_ERR_DB;
        break;
    }
}

/*!
 * @brief Drain the remaining results of a multi-statement batch
 *
 * The cnid_mysql_execute call reports only the first statement of a batch. A
 * positive mysql_next_result means a later statement failed.
 *
 * @param[in] con  MySQL connection
 * @returns 0 when every statement succeeded, -1 with errno classified otherwise
 */
static int cnid_mysql_drain_results(MYSQL *con)
{
    int next;

    do {
        MYSQL_RES *result = mysql_store_result(con);

        if (result) {
            mysql_free_result(result);
        }
    } while ((next = mysql_next_result(con)) == 0);

    if (next > 0) {
        LOG(log_error, logtype_cnid, "MySQL multi-statement error: %s",
            mysql_error(con));
        cnid_mysql_set_errno(mysql_errno(con));
        return -1;
    }

    return 0;
}

static int cnid_mysql_execute(MYSQL *con, const char *sql);

/*!
 * @brief Empty the volume's table, restart its CNIDs at 17 and set Depleted
 *
 * One batch runs it, but TRUNCATE and ALTER commit on their own, so a
 * TRUNCATE that fails leaves the new mark and the rows in place.
 *
 * @param[in] db  MySQL backend state
 * @returns 0, or -1 with errno classified when a statement failed
 */
static int cnid_mysql_empty(const CNID_mysql_private *db)
{
    const char *uuid = db->cnid_mysql_voluuid_str;
    char *sql = NULL;
    int ret = -1;

    if (asprintf(&sql, "START TRANSACTION;"
                       "UPDATE volumes SET Depleted=1 WHERE VolUUID='%s';"
                       "TRUNCATE TABLE `%s`;"
                       "ALTER TABLE `%s` AUTO_INCREMENT = 17;"
                       "COMMIT;", uuid, uuid, uuid) < 0) {
        errno = CNID_ERR_DB;
        return -1;
    }

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) == 0) {
        ret = cnid_mysql_drain_results(db->cnid_mysql_con);
    }

    free(sql);
    return ret;
}

/*!
 * @brief Read the collation of the Name column of the volume's table
 *
 * @param[in]  db         MySQL backend state with the connection and the
 *                        table name
 * @param[out] collation  receives the collation, to free, or NULL when the
 *                        column has none or its name is not a plain identifier
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_name_collation(const CNID_mysql_private *db,
                                     char **collation)
{
    EC_INIT;
    MYSQL_RES *result = NULL;
    MYSQL_ROW row;
    char *sql = NULL;
    *collation = NULL;
    EC_NEG1(asprintf(&sql, "SELECT COLLATION_NAME "
                           "FROM information_schema.COLUMNS "
                           "WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='%s' "
                           "AND COLUMN_NAME='Name'",
                     db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    if ((result = mysql_store_result(db->cnid_mysql_con)) == NULL) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
        EC_FAIL;
    }

    if ((row = mysql_fetch_row(result)) != NULL && row[0] != NULL
            && row[0][0] != '\0' && strlen(row[0]) < 64
            && strspn(row[0], "abcdefghijklmnopqrstuvwxyz0123456789_")
            == strlen(row[0])) {
        EC_NULL(*collation = strdup(row[0]));
    }

EC_CLEANUP:

    if (result) {
        mysql_free_result(result);
    }

    free(sql);
    EC_EXIT;
}

/*!
 * @brief Give a table that a CREATE just made key IdFolded
 *
 * COMPACT and REDUNDANT rows cap a key at 767 bytes, below the 1020-byte
 * Folded1 part; the table works without the key.
 *
 * @param[in] db      MySQL backend state with the connection and the table
 *                    name
 * @param[in] suffix  the suffix to the volume's table name: "", "_new" or
 *                    "_check"
 * @param[in] warn    whether a refused key logs a warning
 */
static void cnid_mysql_key_idfolded(const CNID_mysql_private *db,
                                    const char *suffix, bool warn)
{
    char *sql = NULL;

    if (asprintf(&sql, "ALTER TABLE `%s%s` ADD KEY IdFolded(Id, "
                 CNID_MYSQL_FOLDED_NAME ", Did)", db->cnid_mysql_voluuid_str,
                 suffix) < 0) {
        return;
    }

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) != 0 && warn) {
        LOG(log_warning, logtype_cnid,
            "CNID table %s%s for volume '%s' has no key IdFolded: %s",
            db->cnid_mysql_voluuid_str, suffix, db->vol->v_localname,
            mysql_error(db->cnid_mysql_con));
    }

    free(sql);
}

/*!
 * @brief Read how the volume's table compares names, holds its rows and
 *        flags its folders
 *
 * @param[in,out] db  MySQL backend state with the connection and the table
 *                    name
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_read_table(CNID_mysql_private *db)
{
    EC_INIT;
    MYSQL_RES *result = NULL;
    MYSQL_ROW row;
    char *sql = NULL;
    /* the results charset decides how names compare; the engine, which an
     * existing table keeps, decides how a conditional update holds a row */
    EC_NEG1(asprintf(&sql, "SELECT @@character_set_results, "
                           "(SELECT ENGINE FROM information_schema.TABLES "
                           "WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='%1$s'), "
                           "(SELECT COUNT(*) FROM information_schema.COLUMNS "
                           "WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='%1$s' "
                           "AND COLUMN_NAME='IsDir')",
                     db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    if ((result = mysql_store_result(db->cnid_mysql_con)) == NULL
            || (row = mysql_fetch_row(result)) == NULL) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
        EC_FAIL;
    }

    cnid_mysql_set_name_is(db, row[0]);
    db->cnid_mysql_hold_kind = CNID_MYSQL_HOLD_TABLE;

    if (row[1] != NULL && strcmp(row[1], "InnoDB") == 0) {
        db->cnid_mysql_hold_kind = CNID_MYSQL_HOLD_ROW;
    }

    db->cnid_mysql_isdir = row[2] != NULL && strcmp(row[2], "0") != 0;
EC_CLEANUP:

    if (result) {
        mysql_free_result(result);
    }

    free(sql);
    EC_EXIT;
}

/* A SHOW field, SQL NULL as the word */
#define CNID_MYSQL_FIELD(f) ((f) != NULL ? (f) : "NULL")

/*!
 * @brief Describe a table's columns or its keys in the server's words
 *
 * @param[in]  db      MySQL backend state with the connection and the table
 *                     name
 * @param[in]  keys    whether the lines describe the keys
 * @param[in]  suffix  the suffix to the volume's table name: "" or "_check"
 * @param[out] lines   receives CNID_SCHEMA_LINES lines at most, each to
 *                     free()
 * @returns the number of lines, or -1 when the statement fails or memory
 *          runs out
 */
static int cnid_mysql_schema_lines(const CNID_mysql_private *db, bool keys,
                                   const char *suffix, char **lines)
{
    MYSQL_RES *res = NULL;
    MYSQL_ROW row;
    char *sql = NULL;
    int n = 0;

    if (asprintf(&sql, "SHOW %s FROM `%s%s`", keys ? "INDEX" : "COLUMNS",
                 db->cnid_mysql_voluuid_str, suffix) < 0) {
        return -1;
    }

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) != 0
            || (res = mysql_store_result(db->cnid_mysql_con)) == NULL
            || mysql_num_fields(res) < (keys ? 8U : 6U)) {
        n = -1;
    }

    while (n >= 0 && n < CNID_SCHEMA_LINES
            && (row = mysql_fetch_row(res)) != NULL) {
        int len;

        if (keys) {
            /* 1 Non_unique, 2 Key_name, 3 Seq_in_index, 4 Column_name,
             * 7 Sub_part */
            len = asprintf(&lines[n], "key %s, part %s: %s(%s), %s",
                           CNID_MYSQL_FIELD(row[2]), CNID_MYSQL_FIELD(row[3]),
                           CNID_MYSQL_FIELD(row[4]),
                           row[7] != NULL ? row[7] : "whole",
                           strcmp(CNID_MYSQL_FIELD(row[1]), "0") == 0
                           ? "unique" : "not unique");
        } else {
            /* 0 Field, 1 Type, 2 Null, 4 Default, 5 Extra */
            const char *extra = row[5] != NULL ? row[5] : "";
            len = asprintf(&lines[n], "column %s %s%s, default %s%s%s",
                           CNID_MYSQL_FIELD(row[0]), CNID_MYSQL_FIELD(row[1]),
                           strcmp(CNID_MYSQL_FIELD(row[2]), "NO") == 0
                           ? " NOT NULL" : "", CNID_MYSQL_FIELD(row[4]),
                           extra[0] != '\0' ? ", " : "", extra);
        }

        if (len < 0) {
            while (n > 0) {
                free(lines[--n]);
            }

            n = -1;
        } else {
            n++;
        }
    }

    if (res != NULL) {
        mysql_free_result(res);
    }

    free(sql);
    return n;
}

/*!
 * @brief Check the volume's table against the table this netatalk creates,
 *        and log the command that rebuilds it where they differ
 *
 * A temporary copy of the definition shows how this server spells it;
 * without the CREATE TEMPORARY TABLES privilege the check only warns.
 *
 * @param[in] db  MySQL backend state with the connection and the table name
 */
static void cnid_mysql_check_schema(const CNID_mysql_private *db)
{
    char *live[CNID_SCHEMA_LINES];
    char *want[CNID_SCHEMA_LINES];
    char what[512];
    char *sql = NULL;
    bool differs = false;
    bool ran = true;

    if (asprintf(&sql, "CREATE TEMPORARY TABLE `%s_check`" CNID_MYSQL_TABLE,
                 db->cnid_mysql_voluuid_str) < 0) {
        return;
    }

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) != 0) {
        LOG(log_warning, logtype_cnid,
            "CNID schema check failed on volume '%s': %s",
            db->vol->v_localname, mysql_error(db->cnid_mysql_con));
        free(sql);
        return;
    }

    free(sql);
    sql = NULL;
    cnid_mysql_key_idfolded(db, "_check", false);

    for (int keys = 0; keys < 2 && ran && !differs; keys++) {
        const int nlive = cnid_mysql_schema_lines(db, keys, "", live);
        const int nwant = nlive < 0 ? -1
                          : cnid_mysql_schema_lines(db, keys, "_check", want);

        if (nlive < 0 || nwant < 0) {
            ran = false;
        } else {
            differs = cnid_schema_differ(live, nlive, want, nwant, what,
                                         sizeof(what));
        }

        for (int i = 0; i < nlive; i++) {
            free(live[i]);
        }

        for (int i = 0; i < nwant; i++) {
            free(want[i]);
        }
    }

    if (!ran) {
        LOG(log_warning, logtype_cnid,
            "CNID schema check failed on volume '%s': %s",
            db->vol->v_localname, mysql_error(db->cnid_mysql_con));
    } else if (differs) {
        cnid_log_rebuild(db->vol, what);
    }

    if (asprintf(&sql, "DROP TEMPORARY TABLE `%s_check`",
                 db->cnid_mysql_voluuid_str) >= 0) {
        (void)cnid_mysql_execute(db->cnid_mysql_con, sql);
        free(sql);
    }
}

/*!
 * @brief Execute a prepared statement and reprepare after a lost session
 *
 * stmtp must point into db: a reprepare replaces every statement and drops
 * the stored result of any other.
 *
 * @param[in,out] db     MySQL backend state
 * @param[in,out] stmtp  address of the statement field in db
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_stmt_execute(CNID_mysql_private *db, MYSQL_STMT **stmtp)
{
    EC_INIT;
    bool retry = true;
    unsigned int stmt_errno = 0;
    int reconnects = 0;

    /* A failed earlier recovery leaves handles NULL; re-prepare before use. */
    if (*stmtp == NULL) {
        close_prepared_stmt(db);
        EC_ZERO(init_prepared_stmt(db));
    }

    while (retry) {
        retry = false;

        if (mysql_stmt_execute(*stmtp)) {
            switch (mysql_stmt_errno(*stmtp)) {
            case CR_SERVER_LOST:
            case CR_COMMANDS_OUT_OF_SYNC:
            case ER_UNKNOWN_STMT_HANDLER:
                if (++reconnects >= CNID_MYSQL_RECONNECT_ATTEMPTS) {
                    LOG(log_error, logtype_cnid,
                        "cnid_mysql_stmt_execute: session lost on %d "
                        "successive executes, giving up: %s", reconnects,
                        mysql_stmt_error(*stmtp));
                    stmt_errno = mysql_stmt_errno(*stmtp);
                    EC_FAIL;
                }

                close_prepared_stmt(db);
                EC_ZERO(init_prepared_stmt(db));
                retry = true;
                continue;

            default:
                LOG(log_error, logtype_cnid, "MySQL statement error: %s",
                    mysql_stmt_error(*stmtp));
                stmt_errno = mysql_stmt_errno(*stmtp);
                EC_FAIL;
            }
        }
    }

EC_CLEANUP:

    if (ret != 0) {
        /* 0 for the re-prepare failures above, which classify as CNID_ERR_DB */
        cnid_mysql_set_errno(stmt_errno);
    }

    EC_EXIT;
}

/*!
 * @brief Run an SQL statement or batch on a connection
 *
 * The call returns -1 for any failure of mysql_query, so EC_NEG1 call sites
 * see it.
 *
 * @param[in] con  MySQL connection
 * @param[in] sql  SQL text
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_execute(MYSQL *con, const char *sql)
{
    LOG(log_maxdebug, logtype_cnid, "SQL: %s", sql);

    if (mysql_query(con, sql)) {
        LOG(log_debug, logtype_cnid, "MySQL query \"%s\", error: %s", sql,
            mysql_error(con));
        cnid_mysql_set_errno(mysql_errno(con));
        return -1;
    }

    return 0;
}

/*!
 * @brief Escape a string for a quoted literal of SQL text
 *
 * @param[in] con  MySQL connection, whose charset the escaping follows
 * @param[in] s    the string
 * @returns the escaped string, to free(), or NULL when out of memory
 */
static char *cnid_mysql_escape(MYSQL *con, const char *s)
{
    const size_t len = strlen(s);
    char *out = malloc(2 * len + 1);

    /* libmysqlclient fails with -1 under NO_BACKSLASH_ESCAPES, where a
     * backslash is itself and a doubled quote is the escape */
    if (out != NULL
            && mysql_real_escape_string(con, out, s, (unsigned long)len)
            == (unsigned long) -1) {
        char *o = out;

        for (const char *p = s; *p != '\0'; p++) {
            if (*p == '\'') {
                *o++ = '\'';
            }

            *o++ = *p;
        }

        *o = '\0';
    }

    return out;
}

/*!
 * @brief Remove a CNID from the MySQL table
 *
 * @param[in] cdb  CNID database
 * @param[in] id   CNID in network order, not 0
 * @returns 0, or -1 with errno classified
 */
int cnid_mysql_delete(struct _cnid_db *cdb, const cnid_t id)
{
    EC_INIT;
    CNID_mysql_private *db;

    if (!cdb || !(db = cdb->cnid_db_private) || !id) {
        LOG(log_error, logtype_cnid, "cnid_mysql_delete: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    LOG(log_debug, logtype_cnid, "cnid_mysql_delete(%" PRIu32 "): BEGIN",
        ntohl(id));
    stmt_param_id = ntohl(id);
    EC_ZERO(cnid_mysql_stmt_execute(db, &db->cnid_delete_stmt));
    LOG(log_debug, logtype_cnid, "cnid_mysql_delete(%" PRIu32 "): END", ntohl(id));
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Remove a CNID's row while it records a parent, name, device and inode
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID in network order, not 0
 * @param[in] did   parent the row must record, in network order
 * @param[in] name  name the row must record, as a read handed it back
 * @param[in] len   length of name, up to MAXPATHLEN
 * @param[in] dev   device the row must record
 * @param[in] ino   inode the row must record
 * @returns 1 when the row went, 0 when no row matched, or -1 with errno
 *          classified
 */
static int cnid_mysql_delete_row(struct _cnid_db *cdb, const cnid_t id,
                                 const cnid_t did, const char *name,
                                 size_t len, uint64_t dev, uint64_t ino)
{
    CNID_mysql_private *db;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !name) {
        LOG(log_error, logtype_cnid, "cnid_mysql_delete_row: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_mysql_delete_row: name is too long");
        errno = CNID_ERR_PATH;
        return -1;
    }

    stmt_param_id = ntohl(id);
    stmt_param_did = ntohl(did);
    strncpy(stmt_param_name, name, sizeof(stmt_param_name));
    stmt_param_name_len = len;
    stmt_param_dev = dev;
    stmt_param_ino = ino;

    if (cnid_mysql_stmt_execute(db, &db->cnid_delete_row_stmt) != 0) {
        return -1;
    }

    return mysql_stmt_affected_rows(db->cnid_delete_row_stmt) > 0 ? 1 : 0;
}

/*!
 * @brief Hold a CNID table's rows for a conditional update
 *
 * On InnoDB the update's check locks its row in a transaction, and on any
 * other engine, or one the open could not read, the hold locks the table.
 * There, a user who may not lock tables gets no hold for the handle's updates.
 *
 * @param[in,out] db  MySQL backend state
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_hold(CNID_mysql_private *db)
{
    char *sql = NULL;
    unsigned int err;
    int ret;

    if (db->cnid_mysql_hold_kind == CNID_MYSQL_HOLD_ROW) {
        return cnid_mysql_execute(db->cnid_mysql_con, "START TRANSACTION");
    }

    if (db->cnid_mysql_hold_kind == CNID_MYSQL_HOLD_NONE) {
        return 0;
    }

    if (asprintf(&sql, "LOCK TABLES `%s` WRITE",
                 db->cnid_mysql_voluuid_str) < 0) {
        errno = CNID_ERR_DB;
        return -1;
    }

    ret = cnid_mysql_execute(db->cnid_mysql_con, sql);
    free(sql);
    err = mysql_errno(db->cnid_mysql_con);

    if (ret != 0 && (err == ER_DBACCESS_DENIED_ERROR
                     || err == ER_TABLEACCESS_DENIED_ERROR)) {
        LOG(log_warning, logtype_cnid,
            "MySQL user lacks LOCK TABLES for CNID table `%s`: its "
            "conditional updates hold no row", db->cnid_mysql_voluuid_str);
        db->cnid_mysql_hold_kind = CNID_MYSQL_HOLD_NONE;
        return 0;
    }

    return ret;
}

/*!
 * @brief End a hold of cnid_mysql_hold()
 *
 * A table lock ends the same way either way: its engine cannot undo writes.
 *
 * @param[in] db    MySQL backend state
 * @param[in] keep  keep the hold's writes, or roll them back on InnoDB
 * @returns 0, or -1 with errno classified, or unchanged when keep is false
 */
static int cnid_mysql_release(const CNID_mysql_private *db, bool keep)
{
    const int saved_errno = errno;
    const char *sql = "UNLOCK TABLES";
    int ret;

    if (db->cnid_mysql_hold_kind == CNID_MYSQL_HOLD_NONE) {
        return 0;
    }

    if (db->cnid_mysql_hold_kind == CNID_MYSQL_HOLD_ROW) {
        sql = keep ? "COMMIT" : "ROLLBACK";
    }

    ret = cnid_mysql_execute(db->cnid_mysql_con, sql);

    if (!keep) {
        errno = saved_errno;
    }

    return ret;
}

/*!
 * @brief Drop the prepared statements after a failed conditional update
 *
 * After a reconnect, MariaDB's client keeps handles the new session lacks,
 * whose executes answer ER_UNKNOWN_STMT_HANDLER or CR_COMMANDS_OUT_OF_SYNC,
 * and a restarted server can reuse the thread ID. An update fails rarely, and
 * preparing again costs less than telling those failures apart. Until a later
 * call prepares them, a listing looks its names up one by one.
 *
 * @param[in,out] db  MySQL backend state
 */
static void cnid_mysql_drop_stmts(CNID_mysql_private *db)
{
    const int saved_errno = errno;
    close_prepared_stmt(db);
    errno = saved_errno;
}

/*!
 * @brief End a failed conditional update's hold, and drop the statements
 *
 * @param[in,out] db  MySQL backend state
 */
static void cnid_mysql_update_row_end(CNID_mysql_private *db)
{
    (void)cnid_mysql_release(db, false);
    cnid_mysql_drop_stmts(db);
}

/*!
 * @brief Report a failed statement and end the hold, rolling back on InnoDB
 *
 * @param[in,out] db    MySQL backend state
 * @param[in]     stmt  the statement that failed
 * @returns -1 with errno classified
 */
static int cnid_mysql_update_row_failed(CNID_mysql_private *db,
                                        MYSQL_STMT *stmt)
{
    const unsigned int err = mysql_stmt_errno(stmt);
    LOG(log_error, logtype_cnid,
        "cnid_mysql_update_row: MySQL statement error: %s",
        mysql_stmt_error(stmt));
    /* a pending result keeps MariaDB's client from closing other statements */
    (void)mysql_stmt_free_result(stmt);
    cnid_mysql_set_errno(err);
    cnid_mysql_update_row_end(db);
    return -1;
}

/*!
 * @brief End a conditional update that lost its hold to a reconnect
 *
 * @param[in,out] db  MySQL backend state
 * @returns -1 with errno CNID_ERR_BUSY
 */
static int cnid_mysql_update_row_lost(CNID_mysql_private *db)
{
    LOG(log_error, logtype_cnid,
        "cnid_mysql_update_row: the connection reconnected inside the hold");
    errno = CNID_ERR_BUSY;
    cnid_mysql_update_row_end(db);
    return -1;
}

/*!
 * @brief Set the parameters of a conditional update's statements
 *
 * Every handle in a process shares the statements' parameter buffers.
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID in network order
 * @param[in] did   parent the row must record, in network order
 * @param[in] name  name the row must record
 * @param[in] len   length of name, up to MAXPATHLEN
 * @param[in] dev   device the row must record
 * @param[in] ino   inode the row must record
 * @param[in] st    stat whose device and inode the row takes
 */
static void cnid_mysql_update_row_params(const struct _cnid_db *cdb,
                                         cnid_t id, cnid_t did,
                                         const char *name, size_t len,
                                         uint64_t dev, uint64_t ino,
                                         const struct stat *st)
{
    stmt_param_newdev = cnid_row_dev(cdb, st);
    stmt_param_newino = st->st_ino;
    stmt_param_id = ntohl(id);
    stmt_param_did = ntohl(did);
    strncpy(stmt_param_name, name, sizeof(stmt_param_name));
    stmt_param_name_len = len;
    stmt_param_dev = dev;
    stmt_param_ino = ino;
}

/*!
 * @brief Give a CNID's row a stat's device and inode while it still matches
 *
 * The hold spans the check, replace and the update, so another session's
 * delete of the row waits for the update, which removes another row with the
 * stat's device and inode as stale. A reconnect in the hold fails the call
 * rather than replay outside it. Without a hold, the update's own condition
 * answers 0 for a row that changed after the check, after replace ran.
 *
 * @param[in] cdb      CNID database
 * @param[in] id       CNID in network order, not 0
 * @param[in] did      parent the row must record, in network order
 * @param[in] name     name the row must record, as a read handed it back
 * @param[in] len      length of name, up to MAXPATHLEN
 * @param[in] dev      device the row must record
 * @param[in] ino      inode the row must record
 * @param[in] st       stat whose device and inode the row takes
 * @param[in] replace  runs inside the hold when the row matched, or NULL
 * @param[in] arg      replace's argument
 * @returns 1 when the row changed, 0 when no row matched, the row already
 *          records the stat's device and inode or, without a hold, the row
 *          changed after the check, or -1 with errno classified, or with
 *          replace's errno when replace failed
 */
static int cnid_mysql_update_row(struct _cnid_db *cdb, const cnid_t id,
                                 const cnid_t did, const char *name,
                                 size_t len, uint64_t dev, uint64_t ino,
                                 const struct stat *st,
                                 cnid_replace_fn replace, void *arg)
{
    CNID_mysql_private *db;
    MYSQL_STMT *stmt;
    unsigned long held;
    bool matched;
    int changed = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !name || !st) {
        LOG(log_error, logtype_cnid, "cnid_mysql_update_row: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_mysql_update_row: name is too long");
        errno = CNID_ERR_PATH;
        return -1;
    }

    /* the ping reconnects a connection the server closed; MySQL's client
     * needs a second ping where the server wrote an error before it closed,
     * as MySQL's idle timeout does */
    if (mysql_ping(db->cnid_mysql_con) != 0
            && mysql_ping(db->cnid_mysql_con) != 0) {
        LOG(log_error, logtype_cnid, "cnid_mysql_update_row: ping: %s",
            mysql_error(db->cnid_mysql_con));
        cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
        cnid_mysql_drop_stmts(db);
        return -1;
    }

    if (mysql_thread_id(db->cnid_mysql_con) != db->cnid_mysql_stmt_thread
            || db->cnid_check_row_stmt == NULL
            || db->cnid_update_row_stmt == NULL
            || db->cnid_del_devino_other_stmt == NULL) {
        close_prepared_stmt(db);

        if (init_prepared_stmt(db) != 0) {
            cnid_mysql_set_errno(0);
            return -1;
        }
    }

    if (cnid_mysql_hold(db) != 0) {
        cnid_mysql_drop_stmts(db);
        return -1;
    }

    /* the hold's query can reconnect, onto a session without the statements */
    held = mysql_thread_id(db->cnid_mysql_con);

    if (held != db->cnid_mysql_stmt_thread) {
        return cnid_mysql_update_row_lost(db);
    }

    cnid_mysql_update_row_params(cdb, id, did, name, len, dev, ino, st);
    stmt = db->cnid_check_row_stmt;

    if (mysql_stmt_execute(stmt) != 0 || mysql_stmt_store_result(stmt) != 0) {
        return cnid_mysql_update_row_failed(db, stmt);
    }

    matched = mysql_stmt_num_rows(stmt) > 0;
    mysql_stmt_free_result(stmt);

    if (matched) {
        if (replace != NULL && replace(arg) != 0) {
            cnid_mysql_update_row_end(db);
            return -1;
        }

        /* a replace whose CNID calls reconnected ended the hold */
        if (mysql_thread_id(db->cnid_mysql_con) != held
                || db->cnid_update_row_stmt == NULL
                || db->cnid_del_devino_other_stmt == NULL) {
            return cnid_mysql_update_row_lost(db);
        }

        /* replace's CNID calls, on any handle, can overwrite the parameters */
        cnid_mysql_update_row_params(cdb, id, did, name, len, dev, ino, st);
        stmt = db->cnid_update_row_stmt;

        /* the update runs first, and the delete only for a stale row it
         * meets: a delete that matches no row gap-locks the DevIno index
         * where another hold's update inserts, so two such holds deadlock */
        if (mysql_stmt_execute(stmt) != 0) {
            if (mysql_stmt_errno(stmt) != ER_DUP_ENTRY) {
                return cnid_mysql_update_row_failed(db, stmt);
            }

            if (mysql_stmt_execute(db->cnid_del_devino_other_stmt) != 0) {
                return cnid_mysql_update_row_failed(
                           db, db->cnid_del_devino_other_stmt);
            }

            if (mysql_stmt_execute(stmt) != 0) {
                return cnid_mysql_update_row_failed(db, stmt);
            }
        }

        changed = mysql_stmt_affected_rows(stmt) > 0 ? 1 : 0;
    }

    if (cnid_mysql_release(db, true) != 0) {
        cnid_mysql_update_row_end(db);
        return -1;
    }

    return changed;
}

/*!
 * @brief Close the MySQL connection of a CNID database and free the database
 *
 * @param[in] cdb  CNID database, and a NULL one logs an error
 */
void cnid_mysql_close(struct _cnid_db *cdb)
{
    CNID_mysql_private *db;

    if (!cdb) {
        LOG(log_error, logtype_cnid, "cnid_close called with NULL argument !");
        return;
    }

    if ((db = cdb->cnid_db_private) != NULL) {
        LOG(log_debug, logtype_cnid, "closing database connection for volume '%s'",
            cdb->cnid_db_vol->v_localname);
        free(db->cnid_mysql_voluuid_str);
        free(db->cnid_mysql_volpath);
        close_prepared_stmt(db);

        if (db->cnid_mysql_con) {
            mysql_close(db->cnid_mysql_con);
        }

        free(db);
    }

    free(cdb);
    return;
}

/*!
 * @brief Rewrite the entry of a CNID with a new name, parent, and stat
 *
 * The call removes every row that clashes on the CNID, the name and parent,
 * or the device and inode. It then inserts the entry with its CNID.
 * ER_DUP_ENTRY or CR_SERVER_LOST repeats both steps, up to
 * CNID_MYSQL_ADD_ATTEMPTS times.
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID to keep
 * @param[in] st    stat of the object
 * @param[in] did   new parent CNID
 * @param[in] name  new name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns 0, or -1 with errno classified, CNID_ERR_CORRUPT after the last
 *          attempt
 */
int cnid_mysql_update(struct _cnid_db *cdb,
                      cnid_t id,
                      const struct stat *st,
                      cnid_t did,
                      const char *name,
                      size_t len)
{
    EC_INIT;
    CNID_mysql_private *db;
    cnid_t update_id = 0;
    int attempts = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !id || !st || !name) {
        LOG(log_error, logtype_cnid, "cnid_update: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_update: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    uint64_t dev = cnid_row_dev(cdb, st);
    uint64_t ino = st->st_ino;

    do {
        stmt_param_id = ntohl(id);
        strncpy(stmt_param_name, name, sizeof(stmt_param_name));
        stmt_param_name_len = len;
        stmt_param_did = ntohl(did);
        stmt_param_dev = dev;
        stmt_param_ino = ino;
        EC_ZERO(cnid_mysql_stmt_execute(db, &db->cnid_purge_stmt));

        /* here, not before the purge: a reconnect prepares the statements
         * again and reads cnid_mysql_folded anew */
        if (db->cnid_mysql_folded) {
            cnid_mysql_fold_param(name, len, cdb->cnid_db_vol->v_volcharset);
        }

        stmt_param_isdir = S_ISDIR(st->st_mode) ? 1 : 0;

        if (mysql_stmt_execute(db->cnid_put_stmt)) {
            switch (mysql_stmt_errno(db->cnid_put_stmt)) {
            case ER_DUP_ENTRY:
                /*
                 * Race condition:
                 * between deletion and insert another process may have inserted
                 * this entry.
                 */
                continue;

            case CR_SERVER_LOST:
                close_prepared_stmt(db);
                EC_ZERO(init_prepared_stmt(db));
                continue;

            default:
                LOG(log_error, logtype_cnid, "cnid_mysql_update: %s",
                    mysql_stmt_error(db->cnid_put_stmt));
                cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_put_stmt));
                EC_FAIL;
            }
        }

        update_id = (cnid_t)mysql_stmt_insert_id(db->cnid_put_stmt);
    } while (update_id != ntohl(id) && ++attempts < CNID_MYSQL_ADD_ATTEMPTS);

    if (update_id != ntohl(id)) {
        LOG(log_error, logtype_cnid,
            "cnid_mysql_update: giving up after %d attempts for id: %" PRIu32
            ", did: %" PRIu32 ", name: \"%s\"",
            attempts, ntohl(id), ntohl(did), name);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Set the folder flag of a row that still holds the object
 *
 * @param[in] db     MySQL backend state
 * @param[in] id     the row's CNID, in network order
 * @param[in] dev    the object's device
 * @param[in] ino    the object's inode
 * @param[in] isdir  whether the object is a folder
 * @returns 0, or -1 with errno classified
 */
static int cnid_mysql_set_isdir(const CNID_mysql_private *db, cnid_t id,
                                uint64_t dev, uint64_t ino, bool isdir)
{
    char *sql;
    int rc;

    if (asprintf(&sql, "UPDATE `%s` SET IsDir=%d WHERE Id=%" PRIu32
                 " AND DevNo=%" PRIu64 " AND InodeNo=%" PRIu64,
                 db->cnid_mysql_voluuid_str, isdir ? 1 : 0, ntohl(id), dev,
                 ino) < 0) {
        errno = CNID_ERR_DB;
        return -1;
    }

    rc = cnid_mysql_execute(db->cnid_mysql_con, sql);
    free(sql);
    return rc;
}

/*!
 * @brief Find the CNID of an object by name and parent or by device and inode
 *
 * A single matching row is the answer. Two rows, one per index, are stale:
 * the call removes each one that still records what it read.
 *
 * A row with another name or parent means a server-side move or a reused
 * inode. When its CNID equals the hint of the current add, the row takes the
 * new name and parent. Otherwise, and for a row with another device or inode,
 * the call removes the row while it still records what the call read. Each
 * removal reports CNID_ERR_NOTFOUND: cnid_mysql_add inserts a new entry, or
 * meets a row another session changed meanwhile and repeats the lookup.
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns the CNID, or CNID_INVALID with errno classified, CNID_ERR_NOTFOUND
 *          for a missing entry
 */
cnid_t cnid_mysql_lookup(struct _cnid_db *cdb,
                         const struct stat *st,
                         cnid_t did,
                         const char *name,
                         size_t len)
{
    EC_INIT;
    CNID_mysql_private *db;
    cnid_t id = CNID_INVALID;
    bool have_result = false;

    if (!cdb || !(db = cdb->cnid_db_private) || !st || !name) {
        LOG(log_error, logtype_cnid, "cnid_mysql_lookup: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_mysql_lookup: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    uint64_t dev = cnid_row_dev(cdb, st);
    uint64_t ino = st->st_ino;
    cnid_t hint = db->cnid_mysql_hint;
    LOG(log_maxdebug, logtype_cnid,
        "cnid_mysql_lookup(did: %" PRIu32 ", name: \"%s\", hint: %" PRIu32 "): START",
        ntohl(did), name, ntohl(hint));
    strncpy(stmt_param_name, name, sizeof(stmt_param_name));
    stmt_param_name_len = len;
    stmt_param_did = ntohl(did);
    stmt_param_dev = dev;
    stmt_param_ino = ino;
    EC_ZERO(cnid_mysql_stmt_execute(db, &db->cnid_lookup_stmt));

    /* Classified rather than left to the caller's stale errno: CNID_INVALID
     * with errno untouched would reach cnid_mysql_add()'s not-found gate.
     * Not-found is carried as CNID_ERR_NOTFOUND, clear of the syscall errno
     * range. */
    if (mysql_stmt_store_result(db->cnid_lookup_stmt)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_lookup: store_result: %s",
            mysql_stmt_error(db->cnid_lookup_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_lookup_stmt));
        EC_FAIL;
    }

    have_result = true;

    if (mysql_stmt_bind_result(db->cnid_lookup_stmt, lookup_result)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_lookup: bind_result: %s",
            mysql_stmt_error(db->cnid_lookup_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_lookup_stmt));
        EC_FAIL;
    }

    uint64_t retdev, retino;
    cnid_t retid, retdid;
    const char *retname;

    switch (mysql_stmt_num_rows(db->cnid_lookup_stmt)) {
    case 0:
        /* not found */
        LOG(log_debug, logtype_cnid,
            "cnid_mysql_lookup: name: '%s', did: %u is not in the CNID database",
            name, ntohl(did));
        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;

    case 1:

        /* either both OR clauses matched the same id or only one matched, handled below */
        if (mysql_stmt_fetch(db->cnid_lookup_stmt)) {
            LOG(log_error, logtype_cnid, "cnid_mysql_lookup: fetch: %s",
                mysql_stmt_error(db->cnid_lookup_stmt));
            cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_lookup_stmt));
            EC_FAIL;
        }

        break;

    case 2: {
        /* fetch both rows before deleting: a CR_SERVER_LOST recovery inside
         * the delete re-prepares every statement, which would invalidate a
         * fetch still in flight on the lookup handle */
        struct {
            cnid_t id;
            cnid_t did;
            uint64_t dev;
            uint64_t ino;
            unsigned long len;
            char name[MAXPATHLEN];
        } mismatched[2];
        int nfetched = 0;

        while (nfetched < 2
                && mysql_stmt_fetch(db->cnid_lookup_stmt) == 0) {
            mismatched[nfetched].id = htonl((cnid_t)lookup_result_id);
            mismatched[nfetched].did = htonl((cnid_t)lookup_result_did);
            mismatched[nfetched].dev = lookup_result_dev;
            mismatched[nfetched].ino = lookup_result_ino;
            mismatched[nfetched].len = lookup_result_name_len;
            memcpy(mismatched[nfetched].name, lookup_result_name,
                   sizeof(mismatched[nfetched].name));
            nfetched++;
        }

        for (int i = 0; i < nfetched; i++) {
            if (cnid_mysql_delete_row(cdb, mismatched[i].id, mismatched[i].did,
                                      mismatched[i].name, mismatched[i].len,
                                      mismatched[i].dev,
                                      mismatched[i].ino) < 0) {
                /* errno carries the delete's own classification: overwriting it
                 * would turn a lock that will free into a session-fatal error */
                LOG(log_error, logtype_cnid, "MySQL query error: %s",
                    mysql_error(db->cnid_mysql_con));
                EC_FAIL;
            }
        }

        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    }

    default:
        /* More rows than the two UNIQUE indexes can produce: unusable data
         * rather than a failing backend, so not session-fatal */
        LOG(log_error, logtype_cnid,
            "cnid_mysql_lookup: %llu rows for did: %" PRIu32 ", name: \"%s\"",
            (unsigned long long)mysql_stmt_num_rows(db->cnid_lookup_stmt),
            ntohl(did), name);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

    retid = htonl((uint32_t)lookup_result_id);
    retdid = htonl((uint32_t)lookup_result_did);
    retname = lookup_result_name;
    retdev = lookup_result_dev;
    retino = lookup_result_ino;

    if (retdid != did || STRCMP(retname, !=, name)) {
        LOG(log_debug, logtype_cnid,
            "cnid_mysql_lookup(CNID hint: %" PRIu32 ", DID: %" PRIu32
            ", name: \"%s\"): server side mv oder reused inode",
            ntohl(hint), ntohl(did), name);

        if (hint != retid) {
            if (cnid_mysql_delete_row(cdb, retid, retdid, retname,
                                      lookup_result_name_len, retdev,
                                      retino) < 0) {
                /* errno carries the delete's own classification */
                LOG(log_error, logtype_cnid, "MySQL query error: %s",
                    mysql_error(db->cnid_mysql_con));
                EC_FAIL;
            }

            errno = CNID_ERR_NOTFOUND;
            EC_FAIL;
        }

        LOG(log_debug, logtype_cnid,
            "cnid_mysql_lookup: server side mv, got hint, updating");

        if (cnid_mysql_update(cdb, retid, st, did, name, len) != 0) {
            /* errno carries the update's own classification */
            LOG(log_error, logtype_cnid, "MySQL query error: %s",
                mysql_error(db->cnid_mysql_con));
            EC_FAIL;
        }

        id = retid;
    } else if (retdev != dev || retino != ino) {
        LOG(log_debug, logtype_cnid,
            "cnid_mysql_lookup(DID:%u, name: \"%s\"): changed dev/ino",
            ntohl(did), name);

        if (cnid_mysql_delete_row(cdb, retid, retdid, retname,
                                  lookup_result_name_len, retdev, retino) < 0) {
            /* errno carries the delete's own classification */
            LOG(log_error, logtype_cnid, "MySQL query error: %s",
                mysql_error(db->cnid_mysql_con));
            EC_FAIL;
        }

        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    } else if (db->cnid_mysql_isdir
               && lookup_result_isdir != (S_ISDIR(st->st_mode) ? 1 : 0)) {
        /* folder searches list only the rows flagged as folders; a refused
         * update leaves the row for the next lookup */
        if (cnid_mysql_set_isdir(db, retid, dev, ino, S_ISDIR(st->st_mode))
                != 0) {
            LOG(log_warning, logtype_cnid,
                "cnid_mysql_lookup: id %" PRIu32 ": folder flag not set: %s",
                ntohl(retid), mysql_error(db->cnid_mysql_con));
        }

        id = retid;
    } else {
        /* everythings good */
        id = retid;
    }

EC_CLEANUP: {
        /* cnid_mysql_add() inserts only on an exact CNID_ERR_NOTFOUND, so an
         * errno clobbered by the logging or the free below would stop CNID
         * allocation rather than merely misreport the cause */
        const int saved_errno = errno;
        LOG(log_debug, logtype_cnid, "cnid_mysql_lookup: id: %" PRIu32, ntohl(id));

        /* a delete or an update above whose reprepare failed closed every
         * statement, and the stored result with it */
        if (have_result && db->cnid_lookup_stmt != NULL) {
            mysql_stmt_free_result(db->cnid_lookup_stmt);
        }

        if (ret != 0) {
            id = CNID_INVALID;
        }

        errno = saved_errno;
    }
    return id;
}

/*!
 * @brief Find the CNID of an object or add a new entry for it
 *
 * A failed lookup leads to an insert only on CNID_ERR_NOTFOUND. A usable hint
 * goes in as an explicit Id, unless a depletion emptied the table before.
 * ER_DUP_ENTRY from a racing session repeats the lookup, up to
 * CNID_MYSQL_ADD_ATTEMPTS times.
 *
 * Near CNID_MYSQL_MAX_HINT the call warns once. Past UINT32_MAX it empties
 * the table, marks the volume depleted, and fails with CNID_ERR_RESET, so the
 * session ends.
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @param[in] hint  CNID from the metadata of the object, or CNID_INVALID
 * @returns the CNID, or CNID_INVALID with errno classified
 */
cnid_t cnid_mysql_add(struct _cnid_db *cdb,
                      const struct stat *st,
                      cnid_t did,
                      const char *name,
                      size_t len,
                      cnid_t hint)
{
    EC_INIT;
    CNID_mysql_private *db = NULL;
    cnid_t id = CNID_INVALID;
    MYSQL_STMT *stmt;
    my_ulonglong lastid;
    int attempts = 0;

    if (!cdb || !(db = cdb->cnid_db_private) || !st || !name) {
        LOG(log_error, logtype_cnid, "cnid_mysql_add: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_mysql_add: Path name is too long");
        errno = CNID_ERR_PATH;
        EC_FAIL;
    }

    uint64_t dev = cnid_row_dev(cdb, st);
    uint64_t ino = st->st_ino;
    /* The reserve gate governs inserting the hint as an explicit Id only.
     * The raw hint still drives lookup's update-in-place vs delete-and-reinsert
     * choice: existing databases hold rows in the reserve range, and a
     * server-side move must not renumber them. */
    bool hint_insertable = hint != CNID_INVALID && cnid_mysql_hint_usable(hint);

    if (hint != CNID_INVALID && !hint_insertable) {
        /* A scan over a volume whose AppleDouble metadata is uniformly out of
         * range would log this per file, so only the first is a warning */
        if (db->cnid_mysql_flags & CNID_MYSQL_FLAG_HINT_RANGE_LOGGED) {
            LOG(log_debug, logtype_cnid,
                "cnid_mysql_add: not inserting out-of-range CNID hint %" PRIu32
                " for name: \"%s\"", ntohl(hint), name);
        } else {
            db->cnid_mysql_flags |= CNID_MYSQL_FLAG_HINT_RANGE_LOGGED;
            LOG(log_warning, logtype_cnid,
                "cnid_mysql_add: not inserting out-of-range CNID hint %" PRIu32
                " for name: \"%s\" (further occurrences logged at debug level)",
                ntohl(hint), name);
        }
    }

    db->cnid_mysql_hint = hint;
    LOG(log_maxdebug, logtype_cnid,
        "cnid_mysql_add(did: %" PRIu32 ", name: \"%s\", hint: %" PRIu32 "): START",
        ntohl(did), name, ntohl(hint));

    do {
        if ((id = cnid_mysql_lookup(cdb, st, did, name, len)) == CNID_INVALID) {
            /* Only a genuine "not in the database" answer justifies an insert.
             * Any other failure — contention, a corrupt row, a bad parameter —
             * cannot be resolved by inserting, so retrying would waste an
             * attempt and then report the wrong cause. errno carries the
             * lookup's classification to the caller unchanged. */
            if (errno != CNID_ERR_NOTFOUND) {
                LOG(log_error, logtype_cnid,
                    "cnid_mysql_add: lookup failed for did: %" PRIu32
                    ", name: \"%s\", errno=%d", ntohl(did), name, errno);
                EC_FAIL;
            }

            /*
             * The CNID "hint" from the AppleDouble file is only bound as an
             * explicit Id when in range and the set has not overflowed
             * before (CNID_MYSQL_FLAG_DEPLETED).
             */
            if (!db->cnid_mysql_hint || !hint_insertable
                    || (db->cnid_mysql_flags & CNID_MYSQL_FLAG_DEPLETED)) {
                stmt = db->cnid_add_stmt;
            } else {
                stmt = db->cnid_put_stmt;
                stmt_param_id = ntohl(db->cnid_mysql_hint);
            }

            strncpy(stmt_param_name, name, sizeof(stmt_param_name));
            stmt_param_name_len = len;
            stmt_param_did = ntohl(did);
            stmt_param_dev = dev;
            stmt_param_ino = ino;

            if (db->cnid_mysql_folded) {
                cnid_mysql_fold_param(name, len,
                                      cdb->cnid_db_vol->v_volcharset);
            }

            stmt_param_isdir = S_ISDIR(st->st_mode) ? 1 : 0;

            if (mysql_stmt_execute(stmt)) {
                switch (mysql_stmt_errno(stmt)) {
                case ER_DUP_ENTRY:
                    break;

                case CR_SERVER_LOST:
                    close_prepared_stmt(db);
                    EC_ZERO(init_prepared_stmt(db));
                    continue;

                default:
                    LOG(log_error, logtype_cnid, "cnid_mysql_add: %s",
                        mysql_stmt_error(stmt));
                    cnid_mysql_set_errno(mysql_stmt_errno(stmt));
                    EC_FAIL;
                }

                /*
                 * Race condition:
                 * between lookup and insert another process may have inserted
                 * this entry.
                 */
                if (db->cnid_mysql_hint) {
                    db->cnid_mysql_hint = CNID_INVALID;
                }

                continue;
            }

            lastid = mysql_stmt_insert_id(stmt);

            if (lastid >= (my_ulonglong) CNID_MYSQL_MAX_HINT
                    && !(db->cnid_mysql_flags & CNID_MYSQL_FLAG_NEAR_DEPLETION)) {
                db->cnid_mysql_flags |= CNID_MYSQL_FLAG_NEAR_DEPLETION;
                LOG(log_warning, logtype_cnid,
                    "cnid_mysql_add: volume '%s' has reached CNID %llu"
                    " of %" PRIu32 "; when the ceiling is reached the CNID table "
                    "is emptied and every session on the volume is "
                    "disconnected. Rebuild with dbd to reclaim the range gracefully.",
                    cdb->cnid_db_vol->v_localname, (unsigned long long) lastid,
                    UINT32_MAX);
            }

            if (lastid > UINT32_MAX) {
                /* CNID set ist depleted, restart from scratch */
                LOG(log_warning, logtype_cnid,
                    "cnid_mysql_add: CNID set is depleted, emptying the CNID "
                    "table for volume '%s'; entries are rebuilt on access",
                    cdb->cnid_db_vol->v_localname);
                /* Checked before the table is called reset: announcing a reset
                 * of a table still holding its rows, with the sequence not
                 * reseeded, would disconnect every session and do it again on
                 * the next insert. */
                EC_NEG1(cnid_mysql_empty(db));
                db->cnid_mysql_flags |= CNID_MYSQL_FLAG_DEPLETED;
                /* CNIDs issued before the reset now name nothing, or name a
                 * different file as the table refills. Report rather than
                 * retry: the caller ends the session. */
                errno = CNID_ERR_RESET;
                EC_FAIL;
            }

            /* Finally assign our result */
            id = htonl((uint32_t)lastid);
        }
    } while (id == CNID_INVALID && ++attempts < CNID_MYSQL_ADD_ATTEMPTS);

    if (id == CNID_INVALID) {
        /* Every attempt ended in a duplicate-key collision that the following
         * lookup then failed to find: a row owns the name or the dev/ino pair
         * but is not reachable through either index. */
        LOG(log_error, logtype_cnid,
            "cnid_mysql_add: giving up after %d attempts for did: %" PRIu32
            ", name: \"%s\": colliding row is not reachable by lookup",
            attempts, ntohl(did), name);
        errno = CNID_ERR_CORRUPT;
        EC_FAIL;
    }

EC_CLEANUP: {
        /* Callers read errno to tell a table reset from an ordinary failure */
        const int saved_errno = errno;
        LOG(log_debug, logtype_cnid, "cnid_mysql_add: id: %" PRIu32, ntohl(id));

        if (db) {
            /* The hint channel spans only this add: a later direct lookup
             * acting on a stale hint would rewrite an unrelated row's identity
             * in the server-side-move branch */
            db->cnid_mysql_hint = CNID_INVALID;
        }

        errno = saved_errno;
    }
    return id;
}

/*!
 * @brief Look up the CNID that a directory holds under a name
 *
 * A contended database reports a classified errno, not a missing name, which
 * the caller would turn into a permanent AFPERR_NOOBJ.
 *
 * @param[in] cdb   CNID database
 * @param[in] did   CNID of the directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, up to MAXPATHLEN
 * @returns the CNID, or CNID_INVALID with errno CNID_ERR_NOTFOUND for a missing
 *          name
 */
cnid_t cnid_mysql_get(struct _cnid_db *cdb, cnid_t did, const char *name,
                      size_t len)
{
    EC_INIT;
    CNID_mysql_private *db;
    cnid_t id = CNID_INVALID;
    bool have_result = false;

    if (!cdb || !(db = cdb->cnid_db_private) || !name) {
        LOG(log_error, logtype_cnid, "cnid_mysql_get: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    if (len > MAXPATHLEN) {
        LOG(log_error, logtype_cnid, "cnid_mysql_get: name is too long");
        errno = CNID_ERR_PATH;
        return CNID_INVALID;
    }

    LOG(log_debug, logtype_cnid,
        "cnid_mysql_get(did: %" PRIu32 ", name: \"%s\"): START",
        ntohl(did), name);
    strncpy(stmt_param_name, name, sizeof(stmt_param_name));
    stmt_param_name_len = len;
    stmt_param_did = ntohl(did);
    EC_ZERO(cnid_mysql_stmt_execute(db, &db->cnid_get_stmt));

    /* A contended database must not be reported as a missing name: the caller
     * turns that into a permanent AFPERR_NOOBJ for the client */
    if (mysql_stmt_store_result(db->cnid_get_stmt)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_get: store_result: %s",
            mysql_stmt_error(db->cnid_get_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_get_stmt));
        EC_FAIL;
    }

    have_result = true;

    if (mysql_stmt_bind_result(db->cnid_get_stmt, get_result)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_get: bind_result: %s",
            mysql_stmt_error(db->cnid_get_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_get_stmt));
        EC_FAIL;
    }

    if (mysql_stmt_num_rows(db->cnid_get_stmt)) {
        if (mysql_stmt_fetch(db->cnid_get_stmt)) {
            LOG(log_error, logtype_cnid, "cnid_mysql_get: fetch: %s",
                mysql_stmt_error(db->cnid_get_stmt));
            cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_get_stmt));
            EC_FAIL;
        }

        id = htonl((uint32_t)get_result_id);
    } else {
        errno = CNID_ERR_NOTFOUND;
    }

EC_CLEANUP:
    LOG(log_debug, logtype_cnid, "cnid_mysql_get: id: %" PRIu32, ntohl(id));

    if (have_result) {
        mysql_stmt_free_result(db->cnid_get_stmt);
    }

    return id;
}

/*!
 * @brief Resolve a CNID to its parent, name, device and inode
 *
 * A contended database reports a classified errno, not a missing CNID, which
 * afp_resolveid would turn into a permanent AFPERR_NOID.
 *
 * @param[in]     cdb     CNID database
 * @param[in,out] id      CNID to resolve, receives the parent CNID or
 *                        CNID_INVALID
 * @param[out]    buffer  receives the name
 * @param[in]     len     size of buffer
 * @param[out]    dev     receives the row's device
 * @param[out]    ino     receives the row's inode
 * @returns buffer, or NULL with errno classified
 */
char *cnid_mysql_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                         size_t len, uint64_t *dev, uint64_t *ino)
{
    EC_INIT;
    CNID_mysql_private *db;
    bool have_result = false;

    if (!cdb || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_get: Parameter error");
        errno = CNID_ERR_PARAM;
        EC_FAIL;
    }

    stmt_param_id = ntohl(*id);
    EC_ZERO(cnid_mysql_stmt_execute(db, &db->cnid_resolve_stmt));

    /* A contended database must not be reported as a missing id: afp_resolveid
     * turns that into a permanent AFPERR_NOID and the client gives up on the
     * alias, where a retry would have succeeded */
    if (mysql_stmt_store_result(db->cnid_resolve_stmt)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_resolve: store_result: %s",
            mysql_stmt_error(db->cnid_resolve_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_resolve_stmt));
        EC_FAIL;
    }

    have_result = true;

    if (mysql_stmt_bind_result(db->cnid_resolve_stmt, resolve_result)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_resolve: bind_result: %s",
            mysql_stmt_error(db->cnid_resolve_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_resolve_stmt));
        EC_FAIL;
    }

    if (mysql_stmt_num_rows(db->cnid_resolve_stmt) != 1) {
        errno = CNID_ERR_NOTFOUND;
        EC_FAIL;
    }

    if (mysql_stmt_fetch(db->cnid_resolve_stmt)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_resolve: fetch: %s",
            mysql_stmt_error(db->cnid_resolve_stmt));
        cnid_mysql_set_errno(mysql_stmt_errno(db->cnid_resolve_stmt));
        EC_FAIL;
    }

    /* The connector is not guaranteed to NUL-terminate string results;
     * Name is VARCHAR(255) against a MAXPATHLEN buffer, so there is room. */
    resolve_result_name[resolve_result_name_len] = '\0';
    *id = htonl((uint32_t)resolve_result_did);
    strncpy(buffer, resolve_result_name, len);
    *dev = resolve_result_dev;
    *ino = resolve_result_ino;
EC_CLEANUP:

    if (have_result) {
        mysql_stmt_free_result(db->cnid_resolve_stmt);
    }

    if (ret != 0) {
        *id = CNID_INVALID;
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
static int cnid_mysql_was_reset(struct _cnid_db *cdb)
{
    CNID_mysql_private *db = cdb->cnid_db_private;
    MYSQL_RES *result = NULL;
    MYSQL_ROW row;
    char *sql = NULL;
    int ret = -1;

    if (db->cnid_mysql_flags & CNID_MYSQL_FLAG_DEPLETED) {
        return 0;
    }

    if (asprintf(&sql, "SELECT Depleted FROM volumes WHERE VolUUID='%s'",
                 db->cnid_mysql_voluuid_str) >= 0
            && cnid_mysql_execute(db->cnid_mysql_con, sql) == 0
            && (result = mysql_store_result(db->cnid_mysql_con)) != NULL) {
        row = mysql_fetch_row(result);
        ret = row && row[0] && atoi(row[0]) != 0;
    }

    if (ret < 0) {
        LOG(log_error, logtype_cnid, "cnid_mysql_was_reset: %s",
            mysql_error(db->cnid_mysql_con));
    }

    if (result) {
        mysql_free_result(result);
    }

    free(sql);
    return ret;
}

/*!
 * @brief Read the stamp of a volume from the volumes table
 *
 * The stamp is the time the volume first entered the table.
 *
 * @param[in]  cdb     CNID database
 * @param[out] buffer  receives len bytes of the stamp
 * @param[in]  len     bytes to read
 * @returns 0, or -1 on error
 */
int cnid_mysql_getstamp(struct _cnid_db *cdb, void *buffer, const size_t len)
{
    EC_INIT;
    CNID_mysql_private *db;
    char *sql = NULL;
    MYSQL_RES *result = NULL;
    MYSQL_ROW row;

    /* CNID_INVALID is 0, which this int-returning function's callers read as
     * success, so parameter failures have to return -1 like every other path */
    if (!cdb || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid, "cnid_mysql_getstamp: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (!buffer) {
        LOG(log_error, logtype_cnid, "cnid_mysql_getstamp: bad buffer");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    /* by the key: a path that an older build stored unescaped reads back
     * other than the volume's, and its open keeps that row */
    EC_NEG1(asprintf(&sql, "SELECT Stamp FROM volumes WHERE VolUUID='%s'",
                     db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)
            && mysql_errno(db->cnid_mysql_con) != ER_DUP_ENTRY) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    free(sql);
    sql = NULL;

    if ((result = mysql_store_result(db->cnid_mysql_con)) == NULL) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
        EC_FAIL;
    }

    if (!mysql_num_rows(result)) {
        LOG(log_error, logtype_cnid, "Can't get DB stamp for volumes \"%s\"",
            cdb->cnid_db_vol->v_path);
        EC_FAIL;
    }

    row = mysql_fetch_row(result);
    memcpy(buffer, row[0], len);
EC_CLEANUP:

    if (result) {
        mysql_free_result(result);
    }

    if (sql) {
        free(sql);
    }

    EC_EXIT;
}

/* Rows one batch of a name search fetches at most */
#define CNID_MYSQL_FIND_BATCH 65536
/* Values an IN list holds at most: MariaDB turns a list of 1000 or more into
 * a subquery, which can read the whole table */
#define CNID_MYSQL_IN_MAX 999

/*!
 * @brief The LIKE pattern a name search sends the server for a seed
 *
 * Folded1 compares bytes, so it takes the seed's pattern over folded names;
 * Name takes the pattern that holds under any collation. Every name the seed
 * matches satisfies the pattern of either column.
 *
 * @param[in] seed    the seed
 * @param[in] folded  whether the pattern compares the folded names
 * @returns the pattern, which the seed holds
 */
static const char *cnid_mysql_like(const struct sl_name_pattern *seed,
                                   bool folded)
{
    return folded ? sl_name_pattern_index_like(seed)
           : sl_name_pattern_like(seed);
}

/*!
 * @brief Tell whether a seed's LIKE pattern narrows a name search
 *
 * @param[in] cdb   CNID database
 * @param[in] seed  the seed
 * @returns true when the pattern holds a character other than '%'
 */
static bool cnid_mysql_find_narrows(struct _cnid_db *cdb,
                                    const struct sl_name_pattern *seed)
{
    const CNID_mysql_private *db = cdb->cnid_db_private;
    const char *like = cnid_mysql_like(seed, db->cnid_mysql_folded);
    return like[strspn(like, "%")] != '\0';
}

/*!
 * @brief Write the WHERE condition of a name search over its LIKE patterns
 *
 * The condition keeps the rows whose names one pattern keeps, every row for
 * none, and a row without a folded name as a candidate for the matcher.
 *
 * @param[in]  folded  whether the patterns compare the folded names
 * @param[in]  npat    LIKE patterns, 0 for every row
 * @param[out] cond    receives the condition
 * @param[in]  size    room in cond
 * @returns true when the condition fits
 */
static bool cnid_mysql_find_cond(bool folded, int npat, char *cond,
                                 size_t size)
{
    const char *column = folded ? CNID_MYSQL_FOLDED_NAME : "Name";
    size_t n = 0;

    if (npat == 0) {
        snprintf(cond, size, "1");
        return true;
    }

    for (int i = 0; i < npat && n < size; i++) {
        n += (size_t)snprintf(cond + n, size - n, "%st.%s LIKE ? ESCAPE '!'",
                              i ? " OR " : "(", column);
    }

    if (n < size) {
        n += (size_t)snprintf(cond + n, size - n, "%s)",
                              folded ? " OR t." CNID_MYSQL_FOLDED_NAME
                              " IS NULL" : "");
    }

    return n < size;
}

/*!
 * @brief Prepare a name search's batch: the rows of an Id range whose names
 *        a LIKE pattern keeps, in Id order, with their folders
 *
 * @param[in] db      MySQL backend state
 * @param[in] stmt    the statement
 * @param[in] npat    LIKE patterns, 0 for every name
 * @param[in] folded  whether the patterns compare the folded names
 * @param[in] names   whether the rows carry their names
 * @returns 0, or -1 when the prepare fails
 */
static int cnid_mysql_find_prepare(const CNID_mysql_private *db,
                                   MYSQL_STMT *stmt, int npat, bool folded,
                                   bool names)
{
    char cond[CNID_FIND_MAX_SEEDS * 48 + 32];
    char *sql = NULL;
    int ret = -1;

    /* cond has room for CNID_FIND_MAX_SEEDS patterns */
    if (!cnid_mysql_find_cond(folded, npat, cond, sizeof(cond))
            || asprintf(&sql, "SELECT t.Id, t.Did%s FROM `%s` t "
                        "WHERE %s AND t.Id > ? AND t.Id <= ? ORDER BY t.Id "
                        "LIMIT ?", names ? ", t.Name" : "",
                        db->cnid_mysql_voluuid_str, cond) < 0) {
        return -1;
    }

    LOG(log_maxdebug, logtype_cnid, "cnid_mysql_find: SQL query: %s", sql);

    if (mysql_stmt_prepare(stmt, sql, strlen(sql)) == 0) {
        ret = 0;
    } else {
        LOG(log_error, logtype_cnid, "cnid_mysql_find: prepare failed: %s",
            mysql_stmt_error(stmt));
    }

    free(sql);
    return ret;
}

/*!
 * @brief Bind a name search's parameters and its result columns
 *
 * @param[in] stmt    the prepared search
 * @param[in] binary  whether the patterns compare bytes of folded names
 * @param[in] likes   the LIKE patterns
 * @param[in] lens    bytes of each pattern
 * @param[in] npat    number of patterns
 * @param[in] bounds  the Id the rows of a batch follow, the Id they reach at
 *                    most, and the rows one batch fetches
 * @param[in] result  the Id, the folder and the name of a row
 * @returns 0, or -1 when a bind fails
 */
static int cnid_mysql_find_bind(MYSQL_STMT *stmt, bool binary,
                                const char *const *likes, unsigned long *lens,
                                int npat, unsigned long long *bounds,
                                MYSQL_BIND *result)
{
    MYSQL_BIND param[CNID_FIND_MAX_SEEDS + 3];
    int i = 0;
    memset(param, 0, sizeof(param));

    for (int k = 0; k < npat; k++, i++) {
        param[i].buffer_type = binary ? MYSQL_TYPE_BLOB : MYSQL_TYPE_STRING;
        param[i].buffer = (void *)likes[k]; //NOSONAR: MySQL only reads a parameter's buffer
        param[i].buffer_length = lens[k];
        param[i].length = &lens[k];
    }

    for (int k = 0; k < 3; k++, i++) {
        param[i].buffer_type = MYSQL_TYPE_LONGLONG;
        param[i].buffer = &bounds[k];
        param[i].is_unsigned = true;
    }

    if (mysql_stmt_bind_param(stmt, param) != 0
            || mysql_stmt_bind_result(stmt, result) != 0) {
        LOG(log_error, logtype_cnid, "cnid_mysql_find: bind failed: %s",
            mysql_stmt_error(stmt));
        return -1;
    }

    return 0;
}

/*!
 * @brief Order two host-order Ids
 *
 * @param[in] a  an Id
 * @param[in] b  another
 * @returns -1, 0 or 1
 */
static int cnid_mysql_id_order(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/*!
 * @brief List a folder search's folder and the folders under it
 *
 * Each level takes a statement through key DirKids per CNID_MYSQL_IN_MAX
 * folders; a loop in the table ends at MAXPATHLEN / 2 levels.
 *
 * @param[in]  db     MySQL backend state
 * @param[in]  scope  CNID of the search's folder, in host order
 * @param[out] dirs   receives the folders in Id order, to free()
 * @param[out] ndirs  receives their number
 * @returns 0, or -1 when a statement fails or memory runs out
 */
static int cnid_mysql_folders(const CNID_mysql_private *db, uint32_t scope,
                              uint32_t **dirs, size_t *ndirs)
{
    EC_INIT;
    const size_t size = 64 + strlen(db->cnid_mysql_voluuid_str)
                        + CNID_MYSQL_IN_MAX * 11;
    char *sql = NULL;
    MYSQL_RES *res = NULL;
    MYSQL_ROW row;
    uint32_t *d = NULL;
    size_t cap = 1024;
    size_t n = 0;
    size_t from = 0;
    int level = 0;
    EC_NULL(d = malloc(cap * sizeof(*d)));
    EC_NULL(sql = malloc(size));
    d[n++] = scope;

    for (; from < n && level < MAXPATHLEN / 2; level++) {
        const size_t to = n;

        for (size_t at = from; at < to; at += CNID_MYSQL_IN_MAX) {
            size_t len = (size_t)snprintf(sql, size,
                                          "SELECT Id FROM `%s` WHERE IsDir = 1 "
                                          "AND Did IN (",
                                          db->cnid_mysql_voluuid_str);

            for (size_t i = at; i < to && i < at + CNID_MYSQL_IN_MAX; i++) {
                len += (size_t)snprintf(sql + len, size - len,
                                        i == at ? "%" PRIu32 : ",%" PRIu32,
                                        d[i]);
            }

            snprintf(sql + len, size - len, ")");
            EC_NEG1(cnid_mysql_execute(db->cnid_mysql_con, sql));

            if ((res = mysql_store_result(db->cnid_mysql_con)) == NULL) {
                cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
                EC_FAIL;
            }

            while ((row = mysql_fetch_row(res)) != NULL) {
                /* no entry's Did, an INT UNSIGNED, names a folder past it */
                const unsigned long long id = strtoull(row[0], NULL, 10);

                if (id > UINT32_MAX) {
                    continue;
                }

                if (n == cap) {
                    uint32_t *more;
                    EC_NULL(more = realloc(d, 2 * cap * sizeof(*d)));
                    d = more;
                    cap *= 2;
                }

                d[n++] = (uint32_t)id;
            }

            mysql_free_result(res);
            res = NULL;
        }

        from = to;
    }

    if (from < n) {
        LOG(log_info, logtype_cnid,
            "cnid_mysql_find: CNID loop under folder %" PRIu32
            ", stopped at %d levels", scope, level);
    }

    qsort(d, n, sizeof(*d), cnid_mysql_id_order);
    *dirs = d;
    *ndirs = n;
    d = NULL;
EC_CLEANUP:

    if (res != NULL) {
        mysql_free_result(res);
    }

    free(sql);
    free(d);
    EC_EXIT;
}

/*!
 * @brief Read the names of a folder search batch's kept candidates and keep
 *        the matches
 *
 * In Id order, CNID_MYSQL_IN_MAX Ids a statement, until count passes max.
 *
 * @param[in]     db     MySQL backend state
 * @param[in]     query  the name comparisons
 * @param[in]     kept   the candidates' Ids in Id order, host order
 * @param[in]     nkept  their number
 * @param[out]    cnids  receives the matches in network order, max at most
 * @param[in,out] count  the matches so far
 * @param[in]     max    room in cnids
 * @returns 0, or -1 when a statement fails or memory runs out
 */
static int cnid_mysql_kept_names(const CNID_mysql_private *db,
                                 const struct sl_name_query *query,
                                 const uint32_t *kept, size_t nkept,
                                 cnid_t *cnids, int *count, int max)
{
    EC_INIT;
    const size_t size = 64 + strlen(db->cnid_mysql_voluuid_str)
                        + CNID_MYSQL_IN_MAX * 11;
    char *sql = NULL;
    MYSQL_RES *res = NULL;
    MYSQL_ROW row;
    EC_NULL(sql = malloc(size));

    for (size_t at = 0; at < nkept && *count <= max;
            at += CNID_MYSQL_IN_MAX) {
        size_t len = (size_t)snprintf(sql, size,
                                      "SELECT Id, Name FROM `%s` WHERE Id IN (",
                                      db->cnid_mysql_voluuid_str);

        for (size_t i = at; i < nkept && i < at + CNID_MYSQL_IN_MAX; i++) {
            len += (size_t)snprintf(sql + len, size - len,
                                    i == at ? "%" PRIu32 : ",%" PRIu32,
                                    kept[i]);
        }

        snprintf(sql + len, size - len, ") ORDER BY Id");
        EC_NEG1(cnid_mysql_execute(db->cnid_mysql_con, sql));

        if ((res = mysql_store_result(db->cnid_mysql_con)) == NULL) {
            cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
            EC_FAIL;
        }

        while (*count <= max && (row = mysql_fetch_row(res)) != NULL) {
            const unsigned long *lens = mysql_fetch_lengths(res);

            if (row[1] == NULL
                    || !sl_name_query_match(query, row[1], lens[1])) {
                continue;
            }

            if (*count < max) {
                cnids[*count] = htonl((uint32_t)strtoul(row[0], NULL, 10));
            }

            (*count)++;
        }

        mysql_free_result(res);
        res = NULL;
    }

EC_CLEANUP:

    if (res != NULL) {
        mysql_free_result(res);
    }

    free(sql);
    EC_EXIT;
}

/*!
 * @brief Find the CNIDs whose names match a query, for cnid_find
 *
 * The search reads on after the cursor's CNID. A folder search reads the Ids
 * above its folder's Id first, and keeps the candidates under the folder by
 * the cursor's cnid_mysql_folders() list or cnid_find_under().
 *
 * @param[in]     cdb             CNID database
 * @param[in]     query           the name comparisons
 * @param[in]     seeds           the query's seeds, or NULL for every name
 * @param[in]     nseeds          number of seeds
 * @param[in]     scope_did       CNID of the scope directory, or CNID_INVALID
 *                                for all of the volume
 * @param[in,out] cursor          where the search goes on
 * @param[out]    buffer          receives the CNIDs in network order
 * @param[in]     buflen          size of buffer
 * @param[out]    more_available  receives true when more matches exist, or
 *                                NULL
 * @returns the number of CNIDs, or -1 on error
 */
int cnid_mysql_find(struct _cnid_db *cdb, const struct sl_name_query *query,
                    const struct sl_name_pattern *const *seeds, int nseeds,
                    cnid_t scope_did, struct cnid_find_cursor *cursor,
                    void *buffer, size_t buflen, bool *more_available)
{
    EC_INIT;
    CNID_mysql_private *db = cdb->cnid_db_private;
    const char *likes[CNID_FIND_MAX_SEEDS];
    unsigned long lens[CNID_FIND_MAX_SEEDS];
    MYSQL_STMT *stmt = NULL;
    MYSQL_BIND result[3];
    uint32_t *kept = NULL;
    size_t nkept = 0;
    char name[MAXPATHLEN + 1];
    unsigned long name_len = 0;
    unsigned long long result_id = 0;
    unsigned long long result_did = 0;
    /* the Id a batch's rows follow, the Id they reach at most, its rows */
    unsigned long long bounds[3] = { 0, 0, 0 };
    const uint32_t scope = ntohl(scope_did);
    cnid_t *cnids = (cnid_t *)buffer;
    unsigned long max_results = buflen / sizeof(cnid_t);
    const bool scoped = scope_did != CNID_INVALID;
    const bool folded = db->cnid_mysql_folded;
    int npat = seeds != NULL ? nseeds : 0;
    int fetch_ret = 0;
    int count = 0;

    /* Parameters pre-validated by the libatalk/cnid/cnid.c wrapper:
     *   cdb, query non-NULL; buflen >= CNID_FIND_MIN_BUFLEN.
     * Re-checking here would risk emitting a different errno value than
     * the wrapper for the same input. */

    if (more_available) {
        *more_available = false;
    }

    for (int i = 0; i < npat; i++) {
        likes[i] = cnid_mysql_like(seeds[i], folded);
        lens[i] = strlen(likes[i]);
        LOG(log_debug, logtype_cnid, "cnid_mysql_find: LIKE pattern is '%s'",
            likes[i]);
    }

    memset(result, 0, sizeof(result));
    result[0].buffer_type = MYSQL_TYPE_LONGLONG;
    result[0].buffer = &result_id;
    result[0].is_unsigned = true;
    result[1].buffer_type = MYSQL_TYPE_LONGLONG;
    result[1].buffer = &result_did;
    result[1].is_unsigned = true;
    result[2].buffer_type = MYSQL_TYPE_STRING;
    result[2].buffer = name;
    result[2].buffer_length = sizeof(name);
    result[2].length = &name_len;

    if (scoped) {
        EC_NULL(kept = malloc(CNID_MYSQL_FIND_BATCH * sizeof(*kept)));
    }

    if (scoped && db->cnid_mysql_isdir && cursor->dirs == NULL) {
        EC_ZERO(cnid_mysql_folders(db, scope, &cursor->dirs, &cursor->ndirs));
    } else if (scoped && !db->cnid_mysql_isdir && cursor->sc == NULL) {
        EC_NULL(cursor->sc = calloc(1, sizeof(*cursor->sc)));
        cursor->sc->scope = scope_did;
    }

    EC_NULL(stmt = mysql_stmt_init(db->cnid_mysql_con));
    /* a folder search reads the names of the candidates it keeps after */
    EC_ZERO(cnid_mysql_find_prepare(db, stmt, npat, folded, !scoped));
    EC_ZERO(cnid_mysql_find_bind(stmt, folded, likes, lens, npat, bounds,
                                 result));

    for (int pass = 0; pass < 2 && count <= (int)max_results; pass++) {
        uint32_t lo;
        uint32_t hi;

        if (!cnid_find_range(scope_did, cursor->after, pass, &lo, &hi)) {
            continue;
        }

        bounds[0] = lo;
        bounds[1] = hi;
        bounds[2] = MIN(max_results + 1, CNID_MYSQL_FIND_BATCH);

        while (count <= (int)max_results) {
            unsigned long long rows = 0;

            if (mysql_stmt_execute(stmt) != 0) {
                LOG(log_error, logtype_cnid,
                    "cnid_mysql_find: execute failed: %s",
                    mysql_stmt_error(stmt));
                EC_FAIL;
            }

            EC_ZERO_LOG(mysql_stmt_store_result(stmt));

            while ((fetch_ret = mysql_stmt_fetch(stmt)) == 0) {
                const uint32_t did = (uint32_t)result_did;
                int under = 1;
                rows++;
                bounds[0] = result_id;

                if (!scoped && !sl_name_query_match(query, name, name_len)) {
                    continue;
                }

                if (cursor->dirs != NULL) {
                    under = bsearch(&did, cursor->dirs, cursor->ndirs,
                                    sizeof(*cursor->dirs),
                                    cnid_mysql_id_order) != NULL;
                } else if (cursor->sc != NULL
                           && (under = cnid_find_under(cdb, cursor->sc,
                                                       htonl(did))) < 0) {
                    mysql_stmt_free_result(stmt);
                    EC_FAIL;
                }

                if (!under) {
                    continue;
                }

                if (scoped) {
                    kept[nkept++] = (uint32_t)result_id;
                    continue;
                }

                if (count < (int)max_results) {
                    cnids[count] = htonl((uint32_t)result_id);
                }

                if (++count > (int)max_results) {
                    break;
                }
            }

            if (fetch_ret != 0 && fetch_ret != MYSQL_NO_DATA) {
                LOG(log_error, logtype_cnid,
                    "cnid_mysql_find: MySQL error after fetch: %s",
                    mysql_stmt_error(stmt));
                mysql_stmt_free_result(stmt);
                EC_FAIL;
            }

            mysql_stmt_free_result(stmt);

            if (nkept > 0) {
                EC_ZERO(cnid_mysql_kept_names(db, query, kept, nkept, cnids,
                                              &count, (int)max_results));
                nkept = 0;
            }

            if (rows < bounds[2]) {
                break;
            }

            bounds[2] = MIN(bounds[2] * 8, CNID_MYSQL_FIND_BATCH);
        }
    }

    if (count > (int)max_results) {
        count = (int)max_results;

        if (more_available) {
            *more_available = true;
        }
    }

    LOG(log_debug, logtype_cnid, "cnid_mysql_find: returning %d matches", count);
EC_CLEANUP:
    free(kept);

    if (stmt) {
        mysql_stmt_close(stmt);
    }

    if (ret != 0) {
        count = -1;
        LOG(log_debug, logtype_cnid,
            "cnid_mysql_find: returning error, count set to -1");
    }

    return count;
}

/*!
 * @brief Recreate the MySQL table of a volume and restart its CNIDs at 17
 *
 * MySQL commits each DDL statement on its own, so a new table with the Name
 * column's collation replaces the old one in one atomic RENAME.
 *
 * @param[in] cdb  CNID database
 * @returns 0, or -1 with errno classified
 */
int cnid_mysql_wipe(struct _cnid_db *cdb)
{
    EC_INIT;
    CNID_mysql_private *db;
    char *collation = NULL;
    char *sql = NULL;

    if (!cdb || !(db = cdb->cnid_db_private)) {
        LOG(log_error, logtype_cnid, "cnid_wipe: Parameter error");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    LOG(log_debug, logtype_cnid, "cnid_mysql_wipe");
    EC_ZERO(cnid_mysql_name_collation(db, &collation));
    /* No IF NOT EXISTS: DROP TABLE skips a view of the same name, and the
     * RENAME would swap it in */
    EC_NEG1(asprintf(&sql, "DROP TABLE IF EXISTS `%1$s_new`, `%1$s_old`;"
                           "CREATE TABLE `%1$s_new`" CNID_MYSQL_TABLE
                           "%2$s%3$s;",
                     db->cnid_mysql_voluuid_str, collation ? " COLLATE=" : "",
                     collation ? collation : ""));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    EC_NEG1(cnid_mysql_drain_results(db->cnid_mysql_con));
    cnid_mysql_key_idfolded(db, "_new", true);
    free(sql);
    sql = NULL;
    EC_NEG1(asprintf(&sql, "RENAME TABLE `%1$s` TO `%1$s_old`,"
                           " `%1$s_new` TO `%1$s`;"
                           "UPDATE volumes SET Depleted=0 WHERE VolUUID='%1$s';"
                           "DROP TABLE `%1$s_old`;",
                     db->cnid_mysql_voluuid_str));

    /* Before the latch is cleared: a caller told the wipe succeeded rebuilds
     * against a table that still holds its rows, with explicit-Id hint inserts
     * re-enabled against a sequence that was never reseeded. */
    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    EC_NEG1(cnid_mysql_drain_results(db->cnid_mysql_con));
    EC_ZERO(cnid_mysql_read_table(db));
    close_prepared_stmt(db);
    EC_ZERO(init_prepared_stmt(db));
    /* The Depleted column is cleared above, but this connection latched the
     * flag at open. Leaving it set would make the rest of a dbd rebuild
     * silently discard every AppleDouble CNID hint it is trying to restore,
     * renumbering the volume from scratch. */
    db->cnid_mysql_flags &= ~(CNID_MYSQL_FLAG_DEPLETED
                              | CNID_MYSQL_FLAG_NEAR_DEPLETION);
EC_CLEANUP:
    free(collation);
    free(sql);
    EC_EXIT;
}

/*!
 * @brief Hand at most max rows of one folder to fn
 *
 * Every row is fetched, so the connection is free for the next statement
 * when fn stops early.
 *
 * @param[in] cdb  CNID database
 * @param[in] did  the folder
 * @param[in] max  the rows to hand over at most
 * @param[in] fn   receives each row; nonzero stops the rows
 * @param[in] ctx  passed to fn
 * @returns 0, or -1 when the query or fn failed
 */
static int cnid_mysql_dirlist(struct _cnid_db *cdb, cnid_t did, size_t max,
                              cnid_dirlist_fn fn, void *ctx)
{
    CNID_mysql_private *db = cdb->cnid_db_private;
    int stop = 0;
    int rc;

    if (db == NULL || db->cnid_dirlist_stmt == NULL) {
        return -1;
    }

    stmt_param_did = ntohl(did);
    dirlist_param_max = max;

    if (cnid_mysql_stmt_execute(db, &db->cnid_dirlist_stmt) != 0
            || mysql_stmt_bind_result(db->cnid_dirlist_stmt,
                                      dirlist_result) != 0) {
        return -1;
    }

    while ((rc = mysql_stmt_fetch(db->cnid_dirlist_stmt)) == 0
            || rc == MYSQL_DATA_TRUNCATED) {
        if (stop == 0 && rc == 0) {
            stop = fn(ctx, dirlist_result_id, dirlist_result_name,
                      dirlist_result_name_len, dirlist_result_dev,
                      dirlist_result_ino);
        }
    }

    mysql_stmt_free_result(db->cnid_dirlist_stmt);
    return rc == MYSQL_NO_DATA && stop == 0 ? 0 : -1;
}

/*!
 * @brief Allocate a CNID database object with the MySQL function table
 *
 * @param[in] vol  volume of the database
 * @returns the object, or NULL when calloc fails
 */
static struct _cnid_db *cnid_mysql_new(struct vol *vol)
{
    struct _cnid_db *cdb;

    if ((cdb = (struct _cnid_db *)calloc(1, sizeof(struct _cnid_db))) == NULL) {
        return NULL;
    }

    cdb->cnid_db_vol = vol;
    cdb->cnid_db_flags = CNID_FLAG_PERSISTENT;
    cdb->cnid_add = cnid_mysql_add;
    cdb->cnid_dirlist = cnid_mysql_dirlist;
    cdb->cnid_delete = cnid_mysql_delete;
    cdb->cnid_delete_row = cnid_mysql_delete_row;
    cdb->cnid_update_row = cnid_mysql_update_row;
    cdb->cnid_get = cnid_mysql_get;
    cdb->cnid_lookup = cnid_mysql_lookup;
    cdb->cnid_find = cnid_mysql_find;
    cdb->cnid_find_narrows = cnid_mysql_find_narrows;
    cdb->cnid_resolve = cnid_mysql_resolve;
    cdb->cnid_getstamp = cnid_mysql_getstamp;
    cdb->cnid_was_reset = cnid_mysql_was_reset;
    cdb->cnid_update = cnid_mysql_update;
    cdb->cnid_close = cnid_mysql_close;
    cdb->cnid_wipe = cnid_mysql_wipe;
    return cdb;
}

/*!
 * @brief Open the MySQL CNID backend for a volume
 *
 * The call creates the state directory of the volume as root, connects to the
 * server, and creates the database when missing. It then creates the volumes
 * table and the CNID table of the volume, named by the volume UUID. It drops
 * the tables and rows of the same path under another UUID. The volume row
 * gets its stamp on first use, and a depleted flag carries into the
 * connection.
 *
 * @param[in] args  open arguments with the volume and the flags
 * @returns the database, or NULL on error
 */
struct _cnid_db *cnid_mysql_open(struct cnid_open_args *args)
{
    EC_INIT;
    CNID_mysql_private *db = NULL;
    struct _cnid_db *cdb = NULL;
    char *sql = NULL;
    char dirpath[PATH_MAX];
    MYSQL_RES *result = NULL;
    MYSQL_ROW row;
    struct vol *vol = args->cnid_args_vol;
    MYSQL *temp_conn = NULL;
    struct stat st;
    int dir_errno = 0;
    snprintf(dirpath, sizeof(dirpath), "%sCNID/%s", _PATH_STATEDIR,
             vol->v_localname);
    become_root();

    /* We need the volume dir under CNID to store .AppleDesktop,
       although this backend does not keep any database file here. */
    if (mkdir(dirpath, 0755) != 0) { //NOSONAR: AFP users need desktop directory access; only the owner can write.
        dir_errno = errno;

        if (dir_errno == EEXIST) {
            dir_errno = stat(dirpath, &st) == 0 && S_ISDIR(st.st_mode) ? 0
                        : ENOTDIR;
        }
    }

    /* before any failure, which would leave the session root */
    unbecome_root();

    if (dir_errno == ENOTDIR) {
        LOG(log_error, logtype_cnid, "'%s' exists but is not a directory", dirpath);
        EC_FAIL;
    }

    if (dir_errno != 0) {
        LOG(log_error, logtype_cnid, "Failed to create volume directory '%s': %s",
            dirpath, strerror(dir_errno));
        EC_FAIL;
    }

    EC_NULL(cdb = cnid_mysql_new(vol));
    EC_NULL(db = (CNID_mysql_private *)calloc(1, sizeof(CNID_mysql_private)));
    cdb->cnid_db_private = db;
    db->vol = vol;
    EC_NULL(db->cnid_mysql_voluuid_str = uuid_strip_dashes(vol->v_uuid));
    /* Initialize and connect to MySQL server */
    EC_NULL(db->cnid_mysql_con = mysql_init(NULL));
    /*
     * MySQL connection options for performance and reliability:
     * - MYSQL_OPT_RECONNECT: Auto-reconnect if connection is lost
     * - MYSQL_OPT_CONNECT_TIMEOUT: Connection timeout (30 seconds)
     * - MYSQL_OPT_READ_TIMEOUT: Read operation timeout (30 seconds)
     * - MYSQL_OPT_WRITE_TIMEOUT: Write operation timeout (30 seconds)
     * - MYSQL_SET_CHARSET_NAME: Set UTF-8 charset at connection time
     */
    bool my_recon = true;
    EC_ZERO(mysql_options(db->cnid_mysql_con, MYSQL_OPT_RECONNECT, &my_recon));
    unsigned int connect_timeout = 30;
    EC_ZERO(mysql_options(db->cnid_mysql_con, MYSQL_OPT_CONNECT_TIMEOUT,
                          &connect_timeout));
    unsigned int read_timeout = 30;
    EC_ZERO(mysql_options(db->cnid_mysql_con, MYSQL_OPT_READ_TIMEOUT,
                          &read_timeout));
    unsigned int write_timeout = 30;
    EC_ZERO(mysql_options(db->cnid_mysql_con, MYSQL_OPT_WRITE_TIMEOUT,
                          &write_timeout));

    /*
     * Set UTF-8 charset at connection time only if the volume uses UTF-8.
     * For non-UTF-8 volumes, let MySQL negotiate the charset dynamically.
     * utf8mb4 supports the full Unicode range including 4-byte characters.
     */
    if (vol->v_volcharset == CH_UTF8) {
        EC_ZERO(mysql_options(db->cnid_mysql_con, MYSQL_SET_CHARSET_NAME, "utf8mb4"));
    }

    const AFPObj *obj = vol->v_obj;
    LOG(log_info, logtype_cnid,
        "MySQL CNID backend: host='%s', database='%s'",
        obj->options.cnid_mysql_host ? obj->options.cnid_mysql_host : "(default)",
        obj->options.cnid_mysql_db ? obj->options.cnid_mysql_db : "(none)");
    temp_conn = mysql_init(NULL);

    if (temp_conn == NULL) {
        LOG(log_error, logtype_cnid, "Failed to initialize MySQL connection");
        EC_FAIL;
    }

    /* Set timeout options for temp connection as well */
    mysql_options(temp_conn, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);

    if (mysql_real_connect(temp_conn,
                           obj->options.cnid_mysql_host,
                           obj->options.cnid_mysql_user,
                           obj->options.cnid_mysql_pw,
                           NULL, 0, NULL, 0) == NULL) {
        LOG(log_error, logtype_cnid, "Failed to connect to MySQL server: %s",
            mysql_error(temp_conn));
        EC_FAIL;
    }

    LOG(log_info, logtype_cnid, "MySQL connection info: %s",
        mysql_get_host_info(temp_conn));
    EC_NEG1(asprintf(&sql, "SELECT SCHEMA_NAME FROM INFORMATION_SCHEMA.SCHEMATA "
                           "WHERE SCHEMA_NAME = '%s'", obj->options.cnid_mysql_db));

    if (cnid_mysql_execute(temp_conn, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s", mysql_error(temp_conn));
        EC_FAIL;
    }

    free(sql);
    sql = NULL;
    result = mysql_store_result(temp_conn);

    if (result == NULL) {
        LOG(log_error, logtype_cnid, "MySQL result error: %s", mysql_error(temp_conn));
        EC_FAIL;
    }

    if (mysql_num_rows(result) == 0) {
        LOG(log_info, logtype_cnid, "Creating MySQL database '%s'",
            obj->options.cnid_mysql_db);
        mysql_free_result(result);
        result = NULL;
        EC_NEG1(asprintf(&sql, "CREATE DATABASE `%s`",
                         obj->options.cnid_mysql_db));

        if (cnid_mysql_execute(temp_conn, sql)) {
            LOG(log_error, logtype_cnid, "Failed to create MySQL database '%s': %s",
                obj->options.cnid_mysql_db, mysql_error(temp_conn));
            EC_FAIL;
        }

        LOG(log_info, logtype_cnid, "Successfully created MySQL database '%s'",
            obj->options.cnid_mysql_db);
        free(sql);
        sql = NULL;
    } else {
        mysql_free_result(result);
        result = NULL;
    }

    mysql_close(temp_conn);
    temp_conn = NULL;
    EC_NULL(mysql_real_connect(db->cnid_mysql_con,
                               obj->options.cnid_mysql_host,
                               obj->options.cnid_mysql_user,
                               obj->options.cnid_mysql_pw,
                               obj->options.cnid_mysql_db,
                               0, NULL, CLIENT_MULTI_STATEMENTS));
#ifdef HAVE_MYSQL_GET_SOCKET

    /*
     * Disable Nagle algorithm (TCP_NODELAY) for TCP connections to reduce latency.
     * Important for the many small queries typical of CNID operations.
     * Only applies to TCP connections - "localhost" uses Unix socket.
     */
    if (obj->options.cnid_mysql_host != NULL &&
            strcasecmp(obj->options.cnid_mysql_host, "localhost") != 0) {
        int sock_fd = mysql_get_socket(db->cnid_mysql_con);

        if (sock_fd >= 0) {
            int flag = 1;

            if (setsockopt(sock_fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag)) == 0) {
                LOG(log_debug, logtype_cnid, "TCP_NODELAY enabled for MySQL connection");
            } else {
                LOG(log_warning, logtype_cnid, "Failed to set TCP_NODELAY: %s",
                    strerror(errno));
            }
        }
    }

#endif /* HAVE_MYSQL_GET_SOCKET */
    /* Add volume to volume table */
    EC_NEG1(asprintf(&sql, "CREATE TABLE IF NOT EXISTS volumes"
                           "(VolUUID CHAR(32) PRIMARY KEY, VolPath TEXT(4096), Stamp BINARY(8), "
                           "Depleted INT, INDEX(VolPath(64)))"));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    /* If no warnings, table was just created (not already existing) */
    if (mysql_warning_count(db->cnid_mysql_con) == 0) {
        LOG(log_info, logtype_cnid, "Created 'volumes' table in database '%s'",
            obj->options.cnid_mysql_db);
    }

    /* escaped after the first statement, whose answer carries the sql_mode
     * init_connect set, so a quote or a backslash stays in the path */
    EC_NULL(db->cnid_mysql_volpath = cnid_mysql_escape(db->cnid_mysql_con,
                                                       vol->v_path));
    free(sql);
    sql = NULL;
    /*
     * Clean up stale volume entries for the same path but with a different UUID.
     * This can happen when the UUID config file is rewritten without the entry
     * for this volume (e.g. [Homes] volumes not loaded during load_afp_conf_vols),
     * causing a new UUID to be generated on the next open.
     */
    EC_NEG1(asprintf(&sql,
                     "SELECT VolUUID FROM volumes WHERE VolPath='%s' AND VolUUID != '%s'",
                     db->cnid_mysql_volpath, db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) == 0) {
        MYSQL_RES *stale_result = mysql_store_result(db->cnid_mysql_con);

        if (stale_result) {
            MYSQL_ROW stale_row;

            while ((stale_row = mysql_fetch_row(stale_result))) {
                LOG(log_warning, logtype_cnid,
                    "cnid_mysql_open: removing stale volume entry UUID '%s' for path '%s'",
                    stale_row[0], vol->v_path);
                char *drop_sql = NULL;

                if (asprintf(&drop_sql, "DROP TABLE IF EXISTS `%s`", stale_row[0]) != -1) {
                    cnid_mysql_execute(db->cnid_mysql_con, drop_sql);
                    free(drop_sql);
                }
            }

            mysql_free_result(stale_result);
            free(sql);
            sql = NULL;
            EC_NEG1(asprintf(&sql,
                             "DELETE FROM volumes WHERE VolPath='%s' AND VolUUID != '%s'",
                             db->cnid_mysql_volpath, db->cnid_mysql_voluuid_str));
            cnid_mysql_execute(db->cnid_mysql_con, sql);
        }
    }

    free(sql);
    sql = NULL;
    time_t now = time(NULL);
    char stamp[8];
    memset(stamp, 0, 8);
    memcpy(stamp, &now, sizeof(time_t));
    char blob[16 + 1];
    mysql_real_escape_string(db->cnid_mysql_con, blob, stamp, 8);
    EC_NEG1(asprintf(&sql,
                     "INSERT INTO volumes (VolUUID, VolPath, Stamp, Depleted) "
                     "VALUES('%s','%s','%s',0)",
                     db->cnid_mysql_voluuid_str,
                     db->cnid_mysql_volpath,
                     blob));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        if (mysql_errno(db->cnid_mysql_con) == ER_DUP_ENTRY) {
            LOG(log_debug, logtype_cnid, "Volume '%s' already registered in database",
                vol->v_path);
        } else {
            LOG(log_error, logtype_cnid, "MySQL query error: %s",
                mysql_error(db->cnid_mysql_con));
            EC_FAIL;
        }
    }

    free(sql);
    sql = NULL;
    /*
     * Check whether CNID set overflowed before.
     * If that's the case, in cnid_mysql_add() we'll ignore the CNID "hint" taken from the
     * AppleDouble file.
     */
    EC_NEG1(asprintf(&sql, "SELECT Depleted FROM volumes WHERE VolUUID='%s'",
                     db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql)) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    free(sql);
    sql = NULL;

    if ((result = mysql_store_result(db->cnid_mysql_con)) == NULL) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        cnid_mysql_set_errno(mysql_errno(db->cnid_mysql_con));
        EC_FAIL;
    }

    if (mysql_num_rows(result)) {
        row = mysql_fetch_row(result);
        int depleted = atoi(row[0]);

        if (depleted) {
            db->cnid_mysql_flags |= CNID_MYSQL_FLAG_DEPLETED;
        }
    }

    mysql_free_result(result);
    result = NULL;
    /* Create CNID table for this volume, unless it is there */
    EC_NEG1(asprintf(&sql, "CREATE TABLE `%s`" CNID_MYSQL_TABLE,
                     db->cnid_mysql_voluuid_str));

    if (cnid_mysql_execute(db->cnid_mysql_con, sql) == 0) {
        LOG(log_info, logtype_cnid, "Created CNID table for volume '%s'",
            vol->v_localname);
        cnid_mysql_key_idfolded(db, "", true);
    } else if (mysql_errno(db->cnid_mysql_con) != ER_TABLE_EXISTS_ERROR) {
        LOG(log_error, logtype_cnid, "MySQL query error: %s",
            mysql_error(db->cnid_mysql_con));
        EC_FAIL;
    }

    free(sql);
    sql = NULL;
    cnid_mysql_check_schema(db);
    EC_ZERO(cnid_mysql_read_table(db));
    EC_ZERO(init_prepared_stmt(db));
    LOG(log_debug, logtype_cnid,
        "Finished initializing MySQL CNID module for volume '%s'",
        vol->v_path);
EC_CLEANUP:

    if (result) {
        mysql_free_result(result);
    }

    if (temp_conn) {
        mysql_close(temp_conn);
    }

    if (sql) {
        free(sql);
    }

    /* the close frees the connection, its statements and the strings */
    if (ret != 0 && cdb != NULL) {
        cnid_mysql_close(cdb);
        cdb = NULL;
    }

    return cdb;
}

struct _cnid_module cnid_mysql_module = {
    .name = "mysql",
    .cnid_open = cnid_mysql_open
};
