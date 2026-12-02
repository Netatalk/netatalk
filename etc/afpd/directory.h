/*
 * Copyright (C) 2025 Andy Lemin (andylemin)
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
 * Copyright (C) 1990,1991 Regents of The University of Michigan.
 * All Rights Reserved.
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation, and that the name of The University
 * of Michigan not be used in advertising or publicity pertaining to
 * distribution of the software without specific, written prior
 * permission. This software is supplied as is without expressed or
 * implied warranties of any kind.
 *
 *	Research Systems Unix Group
 *	The University of Michigan
 *	c/o Mike Clark
 *	535 W. William Street
 *	Ann Arbor, Michigan
 *	+1-313-763-0525
 *	netatalk@itd.umich.edu
 */

/*!
 * @file
 * @brief AFP directory command handlers and path resolution helpers
 */

#ifndef AFPD_DIRECTORY_H
#define AFPD_DIRECTORY_H 1

#include <arpa/inet.h>
#include <dirent.h>
#include <stdbool.h>

/* sys/types.h usually snarfs in major/minor macros. if they don't
 * try this file. */
#ifndef major
#include <sys/sysmacros.h>
#endif

#include <sys/types.h>
#include <time.h>

#include <atalk/adouble.h>
#include <atalk/directory.h>
#include <atalk/globals.h>

#include "volume.h"

/* Dircache modify flags — bitmask for selective field updates in dir_modify() */
#define DCMOD_PATH   (1 << 0)  /*!< Identity/navigation: d_pdid, names, d_fullpath */
#define DCMOD_STAT   (1 << 1)  /*!< Stat cache: dcache_ctime/ino/mode/mtime/uid/gid/size;
                                *   a change drops d_rights_cache */
#define DCMOD_AD     (1 << 2)  /*!< AD cache: finderinfo/filedatesi/afpfilei/rlen */
#define DCMOD_AD_INV (1 << 3)  /*!< AD invalidate: zero AD fields, set rlen = -1;
                                *   with DCMOD_STAT drops d_rights_cache */
#define DCMOD_NO_PROMOTE (1 << 4)  /* Skip ARC promotion (cross-process hints) */

/*!
 * @brief Parameters for dir_modify() selective field updates
 *
 * Callers set flags to indicate which field groups to update.
 * Only fields corresponding to set DCMOD_* flags are read.
 */
struct dir_modify_args {
    unsigned int     flags;          /*!< DCMOD_* bitmask */
    cnid_t           new_pdid;       /*!< New parent DID (DCMOD_PATH) */
    const char      *new_mname;      /*!< New mac name, NULL = use new_uname (DCMOD_PATH) */
    const char      *new_uname;      /*!< New unix name (DCMOD_PATH) */
    bstring          new_pdir_path;  /*!< New parent directory fullpath (DCMOD_PATH) */
    struct stat     *st;             /*!< Fresh stat result (DCMOD_STAT) */
    struct adouble  *adp;            /*!< AD data to store (DCMOD_AD) */
};

/* directory bits */
#define DIRPBIT_ATTR	0
#define DIRPBIT_PDID	1
#define DIRPBIT_CDATE	2
#define DIRPBIT_MDATE	3
#define DIRPBIT_BDATE	4
#define DIRPBIT_FINFO	5
#define DIRPBIT_LNAME	6
#define DIRPBIT_SNAME	7
#define DIRPBIT_DID	8
#define DIRPBIT_OFFCNT	9
#define DIRPBIT_UID	10
#define DIRPBIT_GID	11
#define DIRPBIT_ACCESS	12
#define DIRPBIT_PDINFO  13         /*!< ProDOS Info */
#define DIRPBIT_UNIXPR  15

/* the folder parameters whose request makes getdirparams() read metadata */
#define DIRPBITS_AD ((1 << DIRPBIT_ATTR) | (1 << DIRPBIT_CDATE) \
                     | (1 << DIRPBIT_MDATE) | (1 << DIRPBIT_BDATE) \
                     | (1 << DIRPBIT_FINFO))

#define FILDIRBIT_ISDIR        (1 << 7) /*!< is a directory */
#define FILDIRBIT_ISFILE       (0)      /*!< is a file */

/* file/directory ids. what a mess. we scramble things in a vain attempt
 * to get something meaningful */

#define CNID(a,b)     ((a)->st_ino & 0xffffffff)

struct maccess {
    uint8_t	ma_user;
    uint8_t	ma_world;
    uint8_t	ma_group;
    uint8_t	ma_owner;
};

#define	AR_USEARCH	(1<<0)
#define	AR_UREAD	(1<<1)
#define	AR_UWRITE	(1<<2)
#define	AR_UOWN		(1<<7)

struct offcnt_stats {
    unsigned long long requests;  /*!< DIRPBIT_OFFCNT answered */
    unsigned long long cached;    /*!< served from the entry */
    unsigned long long first;     /*!< walked: never counted */
    unsigned long long older;     /*!< walked: stat ctime behind the count's */
    unsigned long long confirmed; /*!< walked: the count held stood */
    unsigned long long changed;   /*!< walked: the count held was wrong */
    unsigned long long failed;    /*!< walk refused: unreadable folder */
    unsigned long long entries;   /*!< visible entries the walks counted */
};

extern q_t *invalid_dircache_entries;

extern void        dir_remove_and_free(const struct vol *, struct dir *);

typedef int (*dir_loop)(struct dirent *, char *, void *);

extern void        dir_free_invalid_q(void);
extern bstring     fullpath_join(const bstring parent, const char *name);
extern bstring     fullpath_join_blk(const bstring parent, const char *name,
                                     int nlen);
extern struct dir  *dir_new(const char *mname, const char *uname,
                            const struct vol *,
                            cnid_t pdid, cnid_t did, bstring fullpath, struct stat *);
extern void        dir_free(struct dir *);
extern struct dir  *dir_add_fill(struct vol *, const struct dir *,
                                 struct path *, int, bool);
extern struct dir  *dir_add(struct vol *, const struct dir *, struct path *,
                            int);
extern int         dir_modify(const struct vol *vol, struct dir *dir,
                              const struct dir_modify_args *args);
extern int         dir_stat_refresh(const struct vol *vol, struct dir *dir,
                                    struct stat *st);
extern bool        dir_takes_stat(const struct vol *vol, struct dir *dir,
                                  struct stat *st);
extern int         dir_remove(const struct vol *vol, struct dir *dir,
                              int report_invalid);
extern void        dir_remove_tree(const struct vol *vol, struct dir *dir,
                                   int report_invalid);
extern bool        dir_path_follows(const struct dir *entry,
                                    const struct dir *parent);
extern struct dir  *dirlookup(const struct vol *, cnid_t);
extern struct dir  *dirlookup_strict(const struct vol *, cnid_t);
extern struct dir *dirlookup_bypath(const struct vol *vol, const char *path);

extern int         movecwd(const struct vol *, struct dir *);
extern bool        lookup_inconclusive(int err);
extern int         stat_answer(int err);
extern struct path *cname(struct vol *, struct dir *, char **);

extern int         deletecurdir(struct vol *);
extern mode_t      mtoumode(struct maccess *);
extern int         getdirparams(const AFPObj *obj, const struct vol *, uint16_t,
                                struct path *,
                                struct dir *, char *, size_t *);

extern int         setdirparams(struct vol *, struct path *, uint16_t, char *);
extern int         renamedir(struct vol *, int, char *, char *, struct dir *,
                             char *);
extern int         path_error(struct path *, int error);
extern void        setdiroffcnt(struct dir *dir, const struct stat *st,
                                uint32_t count);
extern int         dirreenumerate(struct dir *dir, struct stat *st);
extern void        offcnt_stats_get(struct offcnt_stats *out);
extern void        offcnt_log_stats(const char *username);
extern int         for_each_dirent(const struct vol *, char *, dir_loop,
                                   void *);
extern int         check_access(const AFPObj *obj, struct vol *, char *name,
                                int mode);
extern int         file_access(const AFPObj *obj, struct vol *vol,
                               struct path *path, int mode);
extern int         netatalk_unlink(const char *name);

/* from enumerate.c */
extern char        *check_dirent(const struct vol *, char *);

struct enumerate_stats {
    unsigned long long reads;   /*!< directory reads */
    unsigned long long rereads; /*!< reads by batches past index 1 whose listing no slot holds, not the root's */
    unsigned long long changed; /*!< reads of folders that changed, or may have, since their listing's read */
    unsigned long long names;   /*!< names the reads saved */
};
extern void        enumerate_stats_get(struct enumerate_stats *out);
extern void        enumerate_log_stats(void);
extern bool        enumerate_ctime_recent(const struct timespec *ctime,
                                          const struct timespec *now);

/* FP functions */
int afp_createdir(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                  size_t *rbuflen);
int afp_opendir(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                size_t *rbuflen);
int afp_setdirparams(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                     size_t *rbuflen);
int afp_closedir(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                 size_t *rbuflen);
int afp_mapid(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
              size_t *rbuflen);
int afp_mapname(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                size_t *rbuflen);
int afp_syncdir(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                size_t *rbuflen);

/* from enumerate.c */
int afp_enumerate(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                  size_t *rbuflen);
int afp_enumerate_ext(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                      size_t *rbuflen);
int afp_enumerate_ext2(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                       size_t *rbuflen);

/* from catsearch.c */
/* CNIDs a search of the database holds at most; a name of more files walks
 * the volume instead */
extern unsigned int catsearch_db_max_results;
int afp_catsearch(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                  size_t *rbuflen);
int afp_catsearch_ext(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                      size_t *rbuflen);

#endif
