/*
 * Copyright (C) 2003 the Netatalk Team
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
 * Copyright (C) 2010 Frank Lahm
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
 * @brief CNID database types, backend operations and catalog lookup interface
 */

#ifndef _ATALK_CNID__H
#define _ATALK_CNID__H 1

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <atalk/adouble.h>
#include <atalk/uuid.h>

/* CNID object flags */
#define CNID_FLAG_PERSISTENT   0x01      /*!< This backend implements DID persistence */
#define CNID_FLAG_NODEV        0x10      /*!< don't use device number only inode */

#define CNID_INVALID   0
#define CNID_START     17    /*!< first valid ID */

#define CNID_ERR_PARAM 0x80000001
#define CNID_ERR_PATH  0x80000002
#define CNID_ERR_DB    0x80000003   /*!< the backend itself is gone */
#define CNID_ERR_CLOSE 0x80000004   /*!< the db was not open */
#define CNID_ERR_MAX   0x80000005
#define CNID_ERR_RESET 0x80000006   /*!< CNID table was reset, all CNIDs stale */
#define CNID_ERR_BUSY  0x80000007   /*!< contended or transient, retryable */
#define CNID_ERR_CORRUPT 0x80000008 /*!< unusable data returned for a CNID */
#define CNID_ERR_NOTFOUND 0x80000009 /*!< no row for the query */

/* CNID_ERR_* exceed INT_MAX; compare against errno through this unsigned view */
#define CNID_ERRNO() ((unsigned int) errno)

/*!
 * @brief Whether errno says the backend could not answer at all
 *
 * The object's existence is unknown, so the reply is the retryable AFPERR_MISC:
 * AFPERR_NOOBJ and AFPERR_NOID are permanent and a client does not retry them.
 */
#define CNID_ERRNO_IS_BACKEND_FAILURE()         \
    (CNID_ERRNO() == CNID_ERR_BUSY              \
     || CNID_ERRNO() == CNID_ERR_CORRUPT        \
     || CNID_ERRNO() == CNID_ERR_DB)

/* Smallest result buffer the cnid_find() wrapper accepts for any backend */
#define CNID_FIND_MIN_RESULTS  100
#define CNID_FIND_MIN_BUFLEN   (CNID_FIND_MIN_RESULTS * sizeof(uint32_t))
/* Seeds one name search narrows by at most, all in one statement; a query
 * with more reads every name */
#define CNID_FIND_MAX_SEEDS    8

/* the cnid_add calls a listing sends the backend before its folder's rows
 * load */
#define CNID_DIRTAB_MISSES 16
/* the rows a folder's table holds at most */
#define CNID_DIRTAB_ROWS   65536
/* the slots a folder's table tries for a name; names that collide past
 * them turn the table off */
#define CNID_DIRTAB_PROBES 128

/* receives one row of a folder; nonzero stops the rows */
typedef int (*cnid_dirlist_fn)(void *ctx, uint64_t id, const char *name,
                               size_t len, uint64_t dev, uint64_t ino);

struct cnid_dirtab;
struct cnid_find_cursor;
struct sl_name_pattern;
struct sl_name_query;

/*!
 * Replaces the object at a row's name once cnid_update_row() matched the row,
 * inside its hold if any: 0, or -1 with errno set
 */
typedef int (*cnid_replace_fn)(void *arg);

/*!
 * This is instance of CNID database object.
 */
typedef struct _cnid_db {
    /* Flags describing some CNID backend aspects. */
    uint32_t      cnid_db_flags;
    struct vol   *cnid_db_vol;
    /* back-end speficic data */
    void         *cnid_db_private;

    cnid_t (*cnid_add)(struct _cnid_db *cdb, const struct stat *st, cnid_t did,
                       const char *name, size_t, cnid_t hint);
    int (*cnid_delete)(struct _cnid_db *cdb, cnid_t id);
    int (*cnid_delete_row)(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                           const char *name, size_t len, uint64_t dev,
                           uint64_t ino);
    cnid_t (*cnid_get)(struct _cnid_db *cdb, cnid_t did, const char *name,
                       size_t);
    cnid_t (*cnid_lookup)(struct _cnid_db *cdb, const struct stat *st,
                          cnid_t did, const char *name, size_t);
    char *(*cnid_resolve)(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                          size_t len, uint64_t *dev, uint64_t *ino);
    int (*cnid_update)(struct _cnid_db *cdb, cnid_t id, const struct stat *st,
                       cnid_t did, const char *name, size_t len);
    int (*cnid_update_row)(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                           const char *name, size_t len, uint64_t dev,
                           uint64_t ino, const struct stat *st,
                           cnid_replace_fn replace, void *arg);
    void (*cnid_close)(struct _cnid_db *cdb);
    int (*cnid_getstamp)(struct _cnid_db *cdb, void *buffer, const size_t len);
    /*! 1 when the table was emptied after this connection opened */
    int (*cnid_was_reset)(struct _cnid_db *cdb);
    int (*cnid_find)(struct _cnid_db *cdb, const struct sl_name_query *query,
                     const struct sl_name_pattern *const *seeds, int nseeds,
                     cnid_t scope_did, struct cnid_find_cursor *cursor,
                     void *buffer, size_t buflen, bool *more_available);
    bool (*cnid_find_narrows)(struct _cnid_db *cdb,
                              const struct sl_name_pattern *seed);
    int (*cnid_wipe)(struct _cnid_db *cdb);
    int (*cnid_dirlist)(struct _cnid_db *cdb, cnid_t did, size_t max,
                        cnid_dirlist_fn fn, void *ctx);
    struct cnid_dirtab *cnid_dirtabs;
    cnid_t cnid_dirtab_did;     /*!< folder whose listing batch runs */
} cnid_db;

/*
 * Consolidation of args passed from main cnid_open to modules cnid_XXX_open, so
 * that it's easier to add aditional args as required.
 */
struct cnid_open_args {
    uint32_t cnid_args_flags;
    struct vol *cnid_args_vol;
};

/*
 * CNID module - represents particular CNID implementation
 */
struct _cnid_module {
    char *name;
    struct _cnid_module *next; /*!< Permanent registry link, owned by cnid.c. */
    struct _cnid_db *(*cnid_open)(struct cnid_open_args *args);
    /*! makes and checks a shared volume's files in dirfd, its database
     *  directory, which only root may add to; or NULL */
    int (*cnid_prepare)(const struct vol *vol, int dirfd);
};

typedef struct _cnid_module cnid_module;

/* Inititalize the CNID backends */
void cnid_init(void);

/* Registers new CNID backend module */
void cnid_register(struct _cnid_module *module);

/* This function opens a CNID database for selected volume. */
struct _cnid_db *cnid_open(struct vol *vol, char *type, int flags);
/* A master at euid 0 makes the state a shared volume's sessions use */
int cnid_prepare(const struct vol *vol);
/* Whether a registered backend carries the scheme name (case-insensitive) */
bool cnid_scheme_registered(const char *name);
cnid_t cnid_add(struct _cnid_db *cdb, const struct stat *st, const cnid_t did,
                const char *name, const size_t len, cnid_t hint);
int    cnid_delete(struct _cnid_db *cdb, cnid_t id);
int    cnid_delete_row(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                       const char *name, size_t len, uint64_t dev,
                       uint64_t ino);
cnid_t cnid_get(struct _cnid_db *cdb, const cnid_t did, char *name,
                const size_t len);
int    cnid_getstamp(struct _cnid_db *cdb, void *buffer, const size_t len);
int    cnid_was_reset(struct _cnid_db *cdb);
cnid_t cnid_lookup(struct _cnid_db *cdb, const struct stat *st,
                   const cnid_t did, char *name, const size_t len);
char  *cnid_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                    size_t len);
char  *cnid_resolve_row(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                        size_t len, uint64_t *dev, uint64_t *ino);
bool   cnid_row_holds(const struct _cnid_db *cdb, uint64_t dev, uint64_t ino,
                      const struct stat *st);
uint64_t cnid_row_dev(const struct _cnid_db *cdb, const struct stat *st);
int    cnid_update(struct _cnid_db *cdb, const cnid_t id,
                   const struct stat *st, const cnid_t did, char *name,
                   const size_t len);
int    cnid_update_row(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                       const char *name, size_t len, uint64_t dev,
                       uint64_t ino, const struct stat *st,
                       cnid_replace_fn replace, void *arg);
int    cnid_find(struct _cnid_db *cdb, const char *name, size_t namelen,
                 void *buffer, size_t buflen, bool *more_available);
int    cnid_find_scoped(struct _cnid_db *cdb,
                        const struct sl_name_query *query,
                        cnid_t scope_did, void *buffer, size_t buflen,
                        bool *more_available);
int    cnid_find_next(struct _cnid_db *cdb, const struct sl_name_query *query,
                      cnid_t scope_did, struct cnid_find_cursor **cursor,
                      void *buffer, size_t buflen, bool *more_available);
void   cnid_find_end(struct cnid_find_cursor *cursor);
int    cnid_find_exact(struct _cnid_db *cdb, const char *name,
                       size_t namelen, void *buffer, size_t buflen,
                       bool *more_available);
int    cnid_wipe(struct _cnid_db *cdb);
void   cnid_close(struct _cnid_db *db);
void   cnid_dir_arm(struct _cnid_db *cdb, cnid_t did);
void   cnid_dir_serve(struct _cnid_db *cdb, cnid_t did);
void   cnid_dir_forget(struct _cnid_db *cdb, cnid_t did);

#endif
