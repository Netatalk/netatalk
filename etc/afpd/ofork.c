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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1996 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief Open fork table of a session
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h> /* works around a bug */
#include <unistd.h>

#include <bstrlib.h>

#include <atalk/ea.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/server_ipc.h>
#ifdef WITH_SPOTLIGHT
#include <atalk/spotlight.h>
#endif
#include <atalk/unix.h>
#include <atalk/util.h>

#include "ad_cache.h"
#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "file.h"
#include "filedir.h"
#include "fork.h"
#include "virtual_icon.h"
#include "volume.h"

/* we need to have a hashed list of oforks (by dev inode) */
#define OFORK_HASHSIZE  64
/* forks hashed by dev/inode */
static struct ofork *ofork_table[OFORK_HASHSIZE];
/* point to allocated table of open forks pointers */
static struct ofork **oforks = NULL;
static int          nforks = 0;

/* Free-slot FIFO of free slot indices; cap nforks+1 avoids head==tail
 * full/empty ambiguity. Pop from head, push to tail: maximal reuse window. */
static uint16_t      *of_freeq      = NULL;
static int            of_freeq_cap  = 0;   /* nforks + 1 */
static int            of_freeq_head = 0;
static int            of_freeq_tail = 0;

/* live forks now, and lifetime peak (logged at session close) */
static int            of_curr_forks = 0;
static int            of_peak_forks = 0;

/* forks opened over the session's life: refnums recycle, this does not */
static uintmax_t      of_opens = 0;

/* descriptor limit the table was sized from */
static int            of_fdlimit = 0;

/* refused opens, counted for log backoff */
static unsigned int   of_full_refusals = 0;
static unsigned int   of_nfile_refusals = 0;

/* warning thresholds reached, see usage_level_update() */
static int            of_fork_level = 0;
static int            of_fd_level = 0;

#define OF_USAGE_LEN    320
#define OF_MIX_LEN      160

/* forks counted by fork (data, resource) and access (none, read, write, both) */
struct of_mix {
    int n[2][4];
};

/*!
 * @brief Count one fork into its fork and access bucket
 *
 * @param[in,out] mix  bucket counts
 * @param[in]     of   fork to count
 */
static void of_mix_add(struct of_mix *mix, const struct ofork *of)
{
    int fork = (of->of_flags & AFPFORK_RSRC) ? 1 : 0;
    int access = ((of->of_flags & AFPFORK_ACCRD) ? 1 : 0)
                 | ((of->of_flags & AFPFORK_ACCWR) ? 2 : 0);
    mix->n[fork][access]++;
}

/*!
 * @brief Format the non-empty buckets, e.g. "data rd 10, rsrc rw 1"
 *
 * @param[in]  mix  bucket counts
 * @param[out] buf  destination
 * @param[in]  len  size of @p buf
 *
 * @returns @p buf, empty when every bucket is
 */
static const char *of_mix_str(const struct of_mix *mix, char *buf, size_t len)
{
    static const char *const forkname[2] = { "data", "rsrc" };
    static const char *const accessname[4] = { "none", "rd", "wr", "rw" };
    size_t off = 0;
    buf[0] = '\0';

    for (int f = 0; f < 2; f++) {
        for (int a = 0; a < 4; a++) {
            if (mix->n[f][a] > 0 && off < len) {
                int w = snprintf(buf + off, len - off, "%s%s %s %d",
                                 off ? ", " : "", forkname[f], accessname[a],
                                 mix->n[f][a]);

                if (w > 0) {
                    off += (size_t)w;
                }
            }
        }
    }

    return buf;
}

/*!
 * @brief Format the live forks by fork and access mode
 *
 * Scans the whole table, so it is for log lines on rare events only.
 *
 * @param[out] buf  destination
 * @param[in]  len  size of @p buf
 *
 * @returns @p buf, empty when no fork is open
 */
const char *of_breakdown(char *buf, size_t len)
{
    struct of_mix mix = { { { 0 } } };

    for (int i = 0; oforks != NULL && i < nforks; i++) {
        if (oforks[i] != NULL) {
            of_mix_add(&mix, oforks[i]);
        }
    }

    return of_mix_str(&mix, buf, len);
}

/*!
 * @brief Format fork-table and descriptor usage for a log line
 *
 * @param[out] buf  destination
 * @param[in]  len  size of @p buf
 *
 * @returns @p buf
 */
static const char *of_usage_str(char *buf, size_t len)
{
    char mix[OF_MIX_LEN + 3] = "";
    int fdlimit;
    int fds = count_open_fds(&fdlimit);

    if (of_curr_forks > 0) {
        char kinds[OF_MIX_LEN];
        snprintf(mix, sizeof(mix), " (%s)", of_breakdown(kinds, sizeof(kinds)));
    }

    snprintf(buf, len,
             "%d forks open%s, peak %d of %d slots, %ju opens, %d fds open of %d",
             of_curr_forks, mix, of_peak_forks, nforks, of_opens, fds, fdlimit);
    return buf;
}

/*!
 * @brief Bucket of the open fork hash table for a file
 *
 * The bucket is the inode masked to the 64 buckets of OFORK_HASHSIZE.
 *
 * @param[in] key  device and inode of the file
 * @returns the bucket index
 */
static unsigned long hashfn(const struct file_key *key)
{
    return key->inode & (OFORK_HASHSIZE - 1);
}

/*!
 * @brief Insert an open fork at the head of its hash bucket
 *
 * @param[in,out] of  open fork with its device and inode filled in
 */
static void of_hash(struct ofork *of)
{
    struct ofork **table;
    table = &ofork_table[hashfn(&of->key)];

    if ((of->next = *table) != NULL) {
        (*table)->prevp = &of->next;
    }

    *table = of;
    of->prevp = table;
}

/*!
 * @brief Take an open fork out of its hash bucket
 *
 * A second call does nothing, because the first one clears the links.
 *
 * @param[in,out] of  open fork
 */
static void of_unhash(struct ofork *of)
{
    if (of->prevp) {
        if (of->next) {
            of->next->prevp = of->prevp;
        }

        *(of->prevp) = of->next;
        /* Idempotent: a second call short-circuits on the prevp guard. */
        of->prevp = NULL;
        of->next = NULL;
    }
}

/*!
 * @brief Give an open fork the device and inode of st, in the hash bucket
 *        they select
 *
 * @param[in,out] of  open fork
 * @param[in]     st  stat of the file the fork opened
 */
void of_rekey(struct ofork *of, const struct stat *st)
{
    of_unhash(of);
    of->key.dev = st->st_dev;
    of->key.inode = st->st_ino;
    of_hash(of);
}

/*!
 * @brief Whether the free slot queue holds no slot
 *
 * @returns true when no fork slot is free
 */
static inline bool of_freeq_empty(void)
{
    return of_freeq_head == of_freeq_tail;
}

/*!
 * @brief Return a fork slot to the tail of the free slot queue
 *
 * The queue holds nforks plus one entries, so it cannot overflow, and an
 * assertion guards that.
 *
 * @param[in] slot  slot to free, 1 to nforks minus 1
 */
static inline void of_freeq_push(uint16_t slot)
{
    of_freeq[of_freeq_tail] = slot;

    /* branch, not `% of_freeq_cap`: cap (nforks+1) is not a power of two. */
    if (++of_freeq_tail == of_freeq_cap) {
        of_freeq_tail = 0;
    }

    /* cap == nforks+1 makes overflow impossible; assert it. */
    AFP_ASSERT(!of_freeq_empty());
}

/*!
 * @brief Take the oldest free fork slot from the head of the queue
 *
 * @returns the slot, or -1 when no slot is free
 */
static inline int of_freeq_pop(void)   /* slot, or -1 if empty */
{
    if (of_freeq_empty()) {
        return -1;
    }

    uint16_t slot = of_freeq[of_freeq_head];

    if (++of_freeq_head == of_freeq_cap) {
        of_freeq_head = 0;
    }

    return slot;
}

/*!
 * @brief Print the reference number and name of every open fork
 *
 * @param[in] f  stream to print to
 */
void of_pforkdesc(FILE *f)
{
    int ofrefnum;

    if (!oforks) {
        return;
    }

    for (ofrefnum = 0; ofrefnum < nforks; ofrefnum++) {
        if (oforks[ofrefnum] != NULL) {
            fprintf(f, "%d <%s>\n", ofrefnum, of_name(oforks[ofrefnum]));
        }
    }
}

/*!
 * @brief Flush every open fork of a volume through flushfork
 *
 * Failures only log.
 *
 * @param[in] vol  volume whose forks to flush
 * @returns 0
 */
int of_flush(const struct vol *vol)
{
    int refnum;

    if (!oforks) {
        return 0;
    }

    for (refnum = 0; refnum < nforks; refnum++) {
        if (oforks[refnum] != NULL && (oforks[refnum]->of_vol == vol) &&
                flushfork(oforks[refnum]) < 0) {
            LOG(log_error, logtype_afpd, "of_flush: %s", strerror(errno));
        }
    }

    return 0;
}

/*!
 * @brief Whether a stat of path, by the volume's symlink rule, finds an open
 *        fork's file
 *
 * @param[in]  of    open fork
 * @param[in]  path  path to stat
 * @param[out] st    receives the stat
 * @returns 1 when the stat finds the fork's device and inode, else 0
 */
static int of_path_holds(const struct ofork *of, const char *path,
                         struct stat *st)
{
    return ostat(path, st, vol_syml_opt(of->of_vol)) == 0
           && st->st_dev == of->key.dev
           && st->st_ino == of->key.inode;
}

/*!
 * @brief The path of an open fork's name in dir, while it holds the fork's
 *        file
 *
 * @param[in]  of   open fork
 * @param[in]  dir  the fork's directory, or NULL
 * @param[out] st   the stat of the path, by the volume's symlink rule
 * @returns the path, which the caller frees, or NULL with errno ENOMEM when
 *          it cannot be built, the stat's errno when the path cannot be
 *          stat'ed, else ENOENT
 */
static bstring of_name_path(const struct ofork *of, const struct dir *dir,
                            struct stat *st)
{
    bstring path;

    if (dir == NULL) {
        errno = ENOENT;
        return NULL;
    }

    if ((path = fullpath_join(dir->d_fullpath, of->of_uname)) == NULL) {
        errno = ENOMEM;
        return NULL;
    }

    errno = 0;

    if (!of_path_holds(of, bdata(path), st)) {
        /* the stat's own errno, or ENOENT for a name that holds another file */
        const int err = errno ? errno : ENOENT;
        bdestroy(path);
        errno = err;
        return NULL;
    }

    return path;
}

/*!
 * @brief Whether an open fork's name on disk still names its file in dir
 *
 * @param[in] of   open fork
 * @param[in] dir  the fork's directory, or NULL
 * @returns 1 when a stat of the name, by the volume's symlink rule, finds the
 *          fork's device and inode, else 0
 */
static int of_name_holds(const struct ofork *of, const struct dir *dir)
{
    struct stat st;
    bstring path = of_name_path(of, dir, &st);

    if (path == NULL) {
        return 0;
    }

    bdestroy(path);
    return 1;
}

/*!
 * @brief The path under which an open fork's name holds its file
 *
 * The session's own rename of an ancestor leaves the cached paths below it
 * stale until the scan the rename queued drops them, so a path that does not
 * hold the file is built again under the parent dirlookup_strict()
 * validates, which may drop stale entries from the dircache.
 *
 * @param[in] ofork  open fork
 * @returns the path, which the caller frees, or NULL with errno ENOENT when
 *          no name holds the file, the stat's errno when the name cannot be
 *          stat'ed, EACCES or EAGAIN when the lookup of the fork's folder
 *          was refused or got no answer, ENOMEM when the path cannot be built
 */
bstring of_held_path(const struct ofork *ofork)
{
    struct stat st;
    bstring path = of_name_path(ofork, dirlookup(ofork->of_vol, ofork->of_did),
                                &st);

    if (path == NULL && errno != ENOMEM) {
        const int first = errno;
        const struct dir *dir = dirlookup_strict(ofork->of_vol, ofork->of_did);

        /* a folder that is gone leaves the first error; a lookup the CNID
         * backend refused or failed names no missing file */
        if (dir == NULL) {
            if (afp_errno == AFPERR_NOOBJ) {
                errno = first;
            } else {
                errno = afp_errno == AFPERR_ACCESS ? EACCES : EAGAIN;
            }

            return NULL;
        }

        path = of_name_path(ofork, dir, &st);
    }

    return path;
}

/*!
 * @brief Point the open forks of a renamed file at its new name and directory
 *
 * Every fork with the volume, parent directory, device, and inode of s_of
 * that records the old name, or a name that no longer holds the file,
 * follows: another name of a hard link keeps its forks. The name in the
 * shared AppleDouble changes once, and each fork moves to newdir.
 *
 * @param[in]     vol      volume of the file
 * @param[in,out] s_of     one open fork of the file, or NULL when none is open
 * @param[in]     olddir   previous parent directory
 * @param[in]     oldupath previous name on disk
 * @param[in]     newdir   new parent directory
 * @param[in]     newpath  new name
 * @param[in]     newupath new name on disk, recorded in each fork
 * @returns AFP_OK, or AFPERR_MISC when strdup fails
 */
int of_rename(const struct vol *vol,
              struct ofork *s_of,
              struct dir *olddir, const char *oldupath,
              struct dir *newdir, const char *newpath, const char *newupath)
{
    struct ofork *of, *next;
    int done = 0;

    if (!s_of) {
        return AFP_OK;
    }

    next = ofork_table[hashfn(&s_of->key)];

    while ((of = next)) {
        next = next->next; /* so we can unhash and still be all right. */

        if (vol == of->of_vol
                && olddir->d_did == of->of_did
                && s_of->key.dev == of->key.dev
                && s_of->key.inode == of->key.inode
                && (strcmp(of->of_uname, oldupath) == 0
                    || !of_name_holds(of, olddir))) {
            char *uname = strdup(newupath);

            if (uname == NULL) {
                return AFPERR_MISC;
            }

            free(of->of_uname);
            of->of_uname = uname;

            if (!done) {
                free(of_name(of));

                if ((of_name(of) = strdup(newpath)) == NULL) {
                    return AFPERR_MISC;
                }

                done = 1;
            }

            if (newdir != olddir) {
                of->of_did = newdir->d_did;
            }
        }
    }

    return AFP_OK;
}

/*!
 * @brief Allocate an open fork slot and its reference number
 *
 * The first call sizes the table to half the descriptor limit, capped at
 * 65535 slots, because a fork can hold two descriptors. Slot 0 stays reserved,
 * and the reference number equals the slot. A shared AppleDouble gains a
 * reference, otherwise the fork gets a new one named path. The fork enters the
 * hash table under the device and inode of st.
 *
 * @param[in]  vol       volume of the file
 * @param[in]  dir       parent directory
 * @param[in]  path      file name, for a new AppleDouble
 * @param[in]  upath     file name on disk, recorded in the fork
 * @param[out] ofrefnum  receives the reference number
 * @param[in]  eid       ADEID_DFORK or ADEID_RFORK
 * @param[in]  ad        AppleDouble of another fork of the file, or NULL
 * @param[in]  st        stat of the file
 * @returns the open fork, or NULL when the table is full or an allocation
 *          failed
 */
struct ofork *
of_alloc(struct vol *vol,
         struct dir    *dir,
         char      *path,
         const char *upath,
         uint16_t     *ofrefnum,
         const int      eid,
         struct adouble *ad,
         struct stat    *st)
{
    struct ofork        *of;
    uint16_t       refnum, of_refnum;

    if (!oforks) {
        /* Two ceilings: the 16-bit protocol max (0xffff), and half the realised
         * fd limit -- a fork costs ~2 fds (data fork + sidecar/resource fd) on
         * both AD and EA backends -- so we never advertise a slot whose backing
         * open(2)s would EMFILE.  getdtablesize() read once. */
        int fdlimit = getdtablesize();
        int fdcap   = fdlimit / 2;

        /* Floor at 2: slot 0 is reserved, so one usable fork needs 2 slots. */
        if (fdcap < 2) {
            fdcap = 2;
        }

        nforks = (fdcap < 0xffff) ? fdcap : 0xffff;
        of_fdlimit   = fdlimit;
        oforks       = (struct ofork **) calloc(nforks, sizeof(struct ofork *));
        of_freeq_cap = nforks + 1;
        of_freeq     = (uint16_t *) calloc(of_freeq_cap, sizeof(uint16_t));

        if (!oforks || !of_freeq) {
            LOG(log_error, logtype_afpd,
                "of_alloc: cannot allocate %d-slot ofork table: %s",
                nforks, strerror(errno));
            free(oforks);
            free(of_freeq);
            oforks = NULL;
            of_freeq = NULL;
            return NULL;
        }

        /* Seed slots 1..nforks-1; slot 0 reserved (refnum 0 means "no fork"). */
        for (int s = 1; s < nforks; s++) {
            of_freeq_push((uint16_t)s);
        }

        LOG(log_debug, logtype_afpd,
            "of_alloc: ofork table sized to %d slots (protocol max 0xffff, "
            "fd limit %d, ~2 fds/fork)", nforks, fdlimit);
    }

    int slot = of_freeq_pop();

    /* Queued slots are always in 1..nforks-1, so slot indexes oforks[] safely;
     * the upper bound is stated explicitly so the array access is provably in
     * range. */
    if (slot < 1 || slot >= nforks) {
        if (log_backoff(&of_full_refusals)) {
            char usage[OF_USAGE_LEN];
            LOG(log_error, logtype_afpd,
                "of_alloc: maximum number of forks exceeded, refusal %u: %s",
                of_full_refusals, of_usage_str(usage, sizeof(usage)));
        }

        return NULL;
    }

    refnum    = (uint16_t)slot;   /* refnum == slot, by design */
    of_refnum = (uint16_t)slot;
    AFP_ASSERT(oforks[of_refnum] == NULL);   /* a free slot must be empty */

    if ((oforks[of_refnum] =
                (struct ofork *)malloc(sizeof(struct ofork))) == NULL) {
        LOG(log_error, logtype_afpd, "of_alloc: malloc: %s", strerror(errno));
        of_freeq_push(of_refnum);
        return NULL;
    }

    of = oforks[of_refnum];

    if ((of->of_uname = strdup(upath)) == NULL) {
        goto fail;
    }

    /* see if we need to allocate space for the adouble struct */
    if (!ad) {
        ad = malloc(sizeof(struct adouble));

        if (!ad) {
            goto fail;
        }

        /* initialize to zero. This is important to ensure that
           ad_open really does reinitialize the structure. */
        ad_init(ad, vol);

        if ((ad->ad_name = strdup(path)) == NULL) {
            free(ad);
            goto fail;
        }
    } else {
        /* Increase the refcount on this struct adouble. This is
           decremented again in oforc_dealloc. */
        ad_ref(ad);
    }

    of->of_ad = ad;
    of->of_vol = vol;
    of->of_did = dir->d_did;
    *ofrefnum = refnum;
    of->of_refnum = refnum;
    of->key.dev = st->st_dev;
    of->key.inode = st->st_ino;

    if (eid == ADEID_DFORK) {
        of->of_flags = AFPFORK_DATA;
    } else {
        of->of_flags = AFPFORK_RSRC;
    }

    of->of_adflags = 0;
    of_hash(of);

    if (++of_curr_forks > of_peak_forks) {
        of_peak_forks = of_curr_forks;
    }

    return of;
fail:
    LOG(log_error, logtype_afpd, "of_alloc: malloc: %s", strerror(errno));
    free(of->of_uname);
    free(of);
    oforks[of_refnum] = NULL;
    of_freeq_push(of_refnum);
    return NULL;
}

/*!
 * @brief Open fork with a reference number
 *
 * A slot that now holds a different fork means the requested fork already
 * closed, and the call logs that and fails.
 *
 * @param[in] ofrefnum  reference number from the request
 * @returns the open fork, or NULL
 */
struct ofork *of_find(const uint16_t ofrefnum)
{
    struct ofork *of;

    if (!oforks || !nforks) {
        return NULL;
    }

    of = oforks[ofrefnum % nforks];

    if (of && of->of_refnum != ofrefnum) {
        /* Slot collision: different fork now occupies this slot. */
        LOG(log_error, logtype_afpd,
            "of_find(%" PRIu16 "): slot %d occupied by refnum %" PRIu16
            " (\"%s\"), requested fork already closed",
            ofrefnum, ofrefnum % nforks,
            of->of_refnum, of_name(of));
        return NULL;
    }

    return of;
}

/*!
 * @brief Stat path->u_name in the working directory and record the outcome in
 * path
 *
 * The stat follows symlinks only when the volume does. The st_errno field
 * receives the errno of a failure, and st_valid becomes 1 either way.
 *
 * @param[in]     vol   volume of the path
 * @param[in,out] path  path whose stat to fill
 * @returns 0, or -1 when the stat failed
 */
int of_stat(const struct vol *vol, struct path *path)
{
    int ret;
    path->st_errno = 0;
    path->st_valid = 1;

    if ((ret = ostat(path->u_name, &path->st, vol_syml_opt(vol))) < 0) {
        LOG(log_debug, logtype_afpd, "of_stat('%s/%s': %s)",
            cfrombstr(curdir->d_fullpath), path->u_name, strerror(errno));
        path->st_errno = errno;
    }

    return ret;
}

/*!
 * @brief Stat the directory that path names, also when it is the working
 * directory
 *
 * A path with a name defers to of_stat. For the working directory the call
 * stats ../name instead of ".", because stat(".") succeeds even after the
 * directory went away. EACCES on that stat moves up to the parent and stats
 * the name from there.
 *
 * @param[in]     vol   volume of the directory
 * @param[in,out] path  path whose stat to fill, with st_errno and st_valid set
 * @returns 0, or -1 when the stat or the change of directory failed
 */
int of_statdir(struct vol *vol, struct path *path)
{
    static char pathname[MAXPATHLEN + 1] = "../";
    int ret;
    size_t len;
    struct dir *dir;

    if (*path->m_name) {
        /* not curdir */
        return of_stat(vol, path);
    }

    path->st_errno = 0;
    path->st_valid = 1;
    /* FIXME, what about: we don't have r-x perm anymore ? */
    len = blength(path->d_dir->d_u_name);

    if (len > (MAXPATHLEN - 3)) {
        len = MAXPATHLEN - 3;
    }

    strncpy(pathname + 3, cfrombstr(path->d_dir->d_u_name), len + 1);
    LOG(log_debug, logtype_afpd, "of_statdir: stating: '%s'", pathname);

    if (!(ret = ostat(pathname, &path->st, vol_syml_opt(vol)))) {
        return 0;
    }

    path->st_errno = errno;

    /* hmm, can't stat curdir anymore */
    if (errno == EACCES && (dir = dirlookup(vol, curdir->d_pdid))) {
        if (movecwd(vol, dir)) {
            return -1;
        }

        path->st_errno = 0;

        if ((ret = ostat(cfrombstr(path->d_dir->d_u_name), &path->st,
                         vol_syml_opt(vol))) < 0) {
            path->st_errno = errno;
        }
    }

    return ret;
}

/*!
 * @brief Open fork of the file that path names in the working directory,
 * matched by device and inode
 *
 * @param[in]     vol   volume of the path
 * @param[in,out] path  path of the file, its stat filled when missing
 * @returns an open fork of the file, or NULL when none is open or the stat
 *          failed
 */
struct ofork *of_findname(const struct vol *vol, struct path *path)
{
    return of_findnameat(vol, -1, path);
}

/*!
 * @brief Open fork of the file that path names relative to dirfd, matched by
 * device and inode
 *
 * A path without a valid stat gets one first, following symlinks as the
 * volume does: forks are keyed by that stat.
 *
 * @param[in]     vol    volume of the path
 * @param[in]     dirfd  directory descriptor, -1 for the working directory
 * @param[in,out] path   path of the file, its stat filled when missing
 * @returns an open fork of the file, or NULL when none is open or the stat
 *          failed
 */
struct ofork *of_findnameat(const struct vol *vol, int dirfd,
                            struct path *path)
{
    struct ofork *of;
    struct file_key key;

    if (!path->st_valid) {
        path->st_errno = 0;
        path->st_valid = 1;

        if (ostatat(dirfd, path->u_name, &path->st, vol_syml_opt(vol)) < 0) {
            path->st_errno = errno;
        }
    }

    if (path->st_errno) {
        return NULL;
    }

    key.dev = path->st.st_dev;
    key.inode = path->st.st_ino;

    for (of = ofork_table[hashfn(&key)]; of; of = of->next) {
        if (key.dev == of->key.dev && key.inode == of->key.inode) {
            return of;
        }
    }

    return NULL;
}

/*!
 * @brief Does this child hold a delete-blocking claim on the fork's file?
 *
 * The cross-process conflict check (deletefile()'s F_GETLK read) cannot by
 * POSIX report the calling process's own locks, so the delete path asks this
 * helper for the local complement: scan the session's own lock bookkeeping
 * for the same claims and apply the same DELETE_BLOCKING_BAND_BITS policy —
 * a deny mode or content byte-range lock refuses the delete whether its
 * holder is a peer process or this session itself.  OPEN_* markers never
 * block (an open is just an open; only declared claims do).
 *
 * Any one fork on the file suffices as @p of: sibling forks on an inode
 * share one adouble, whose data-fork adf_lock[] holds ALL of the session's
 * band entries (OPEN/DENY incl. the RSRC_* mirrors via rf2off) and its own
 * content ranges; the rfork's adf_lock[] (reached via ad_rfp on the same
 * adouble) holds only rfork content ranges.  So one lookup sees every claim
 * — unlike the post-delete sweep, which must visit each fork to close it.
 *
 * @param[in]  of       a fork this child holds on the file
 * @param[out] band     held blocking band bits, positional (may be NULL)
 * @param[out] content  set if a content byte-range lock is held (may be NULL)
 * @returns nonzero if the delete must be refused
 */
int of_delete_blocked(const struct ofork *of, uint16_t *band, int *content)
{
    const struct ad_fd *adf = &of->of_ad->ad_data_fork;
    uint16_t bits = 0;
    int bytelock = 0;

    for (int i = 0; i < adf->adf_lockcount; i++) {
        off_t start = adf->adf_lock[i].lock.l_start;

        if (start >= AD_FILELOCK_BASE
                && start - AD_FILELOCK_BASE < AD_FILELOCK_BAND_BITS) {
            bits |= 1U << (start - AD_FILELOCK_BASE);
        } else {
            /* content range, or unclassifiable (negative / past the band):
             * refuse rather than treat unknown state as no-claim */
            bytelock = 1;
        }
    }

    /* the rfork's own adf_lock[] holds only content ranges (its share-mode
     * state lives on the data fd via rf2off) */
    adf = of->of_ad->ad_rfp;

    if (adf->adf_lockcount > 0) {
        bytelock = 1;
    }

    bits &= DELETE_BLOCKING_BAND_BITS;

    if (band != NULL) {
        *band = bits;
    }

    if (content != NULL) {
        *content = bytelock;
    }

    return bits || bytelock;
}

/*!
 * @brief Close every fork this child holds on path's inode.
 *
 * Same-session sweep for FPDelete, called after a successful delete: every
 * refusal condition (DeleteInhibit, peer claims, the session's own claims
 * via of_delete_blocked()) has already passed and the file is unlinked, so
 * only claim-free forks (any OPEN_* access, no deny mode, no content lock)
 * reach this sweep.  Each fork is closed individually — the blocking check
 * needs one fork (shared adouble), the close needs them all.
 * of_closefork() deallocs even on flush error (nothing is stranded), so a
 * failed close is logged and the sweep continues — matching of_closevol().
 *
 * @param[in] obj   the AFP session object
 * @param[in] vol   volume the deleted file lived on
 * @param[in] path  deleted file; path->st must be the pre-delete stat (the
 *                  file no longer exists, so a re-stat cannot rebuild it)
 */
void of_close_inode_forks(const AFPObj *obj, const struct vol *vol,
                          struct path *path)
{
    struct ofork *of;

    /* The inode key must come from the caller's pre-delete stat: the name is
     * already unlinked, so a re-stat inside of_findname() would ENOENT and
     * the sweep would silently leak the forks it exists to close. */
    if (!path->st_valid || path->st_errno) {
        LOG(log_error, logtype_afpd,
            "of_close_inode_forks(\"%s\"): stale path state (st_valid %d, "
            "st_errno %d); fork sweep skipped", path->u_name,
            path->st_valid, path->st_errno);
        return;
    }

    /* of_closefork() rewrites the static mtoupath() buffer path->u_name may
     * alias: snapshot the name for logging before the first close. */
    char name[MAXPATHLEN + 1];
    strlcpy(name, path->u_name, sizeof(name));

    /* of_closefork() unhashes the fork it closes, so the loop converges. */
    while ((of = of_findname(vol, path))) {
        LOG(log_note, logtype_afpd,
            "of_close_inode_forks(\"%s\"): self-clean refnum %" PRIu16
            " flags 0x%x%s%s%s%s%s%s", name, of->of_refnum,
            of->of_flags,
            (of->of_flags & AFPFORK_DATA) ? " [data]" : "",
            (of->of_flags & AFPFORK_RSRC) ? " [rsrc]" : "",
            (of->of_flags & AFPFORK_ACCRD) ? " [rd]" : "",
            (of->of_flags & AFPFORK_ACCWR) ? " [wr]" : "",
            (of->of_flags & AFPFORK_DIRTY) ? " [dirty]" : "",
            (of->of_flags & AFPFORK_MODIFIED) ? " [modified]" : "");

        /* the delete told the siblings, FCE and Spotlight of a file with no
         * other name: nothing is left to refresh or announce by name */
        if (path->st.st_nlink <= 1) {
            of->of_flags &= ~AFPFORK_MODIFIED;
        }

        if (of_closefork(obj, of) < 0) {
            LOG(log_error, logtype_afpd, "of_close_inode_forks: %s",
                strerror(errno));
        }
    }
}

/*!
 * @brief Whether a stat names a FIFO, socket or device node
 *
 * @param[in] st  stat of the file
 * @returns true for a special file, which carries no fork locks
 */
static bool of_special_file(const struct stat *st)
{
    return S_ISFIFO(st->st_mode) || S_ISSOCK(st->st_mode)
           || S_ISCHR(st->st_mode) || S_ISBLK(st->st_mode);
}

/*!
 * @brief Conflict GET (F_GETLK only): read another holder's locks on a file.
 *
 * Reuses a held fork's fd when one exists, else opens+closes a transient one.
 * Reading through a held fd (never a transient open+close on an inode we hold a
 * lock on) is what keeps the held byte locks from being dropped on close.  The
 * rfork is never opened onto of->of_ad (would corrupt ad_rlen / underflow the v2
 * meta refcount).
 *
 * A FIFO, socket or device node has no data-fork locks, so its data leg is
 * skipped: opening one can block or act on a device. A target swapped for one
 * after its stat fails the open and reads as OF_LOCKS_ERROR.
 *
 * @param[in]  vol          volume the target lives on
 * @param[in]  dirfd        directory fd for openat-style resolution, or -1
 * @param[in]  path         target; both fork inodes derive from it
 * @param[in]  df_get       probe data-fork content if non-zero
 * @param[in]  df_off       data-fork content offset
 * @param[in]  df_len       data-fork content length (0 = whole data zone)
 * @param[in]  rf_get       probe resource-fork content if non-zero
 * @param[in]  rf_off       resource-fork content offset
 * @param[in]  rf_len       resource-fork content length (0 = whole zone)
 * @param[in]  band_request share-mode band bitmap; OR together the per-offset
 *                          *_BIT aliases from adouble.h (or ALL_BAND_BITS for all
 *                          ten).  Bit n maps to offset AD_FILELOCK_BASE + n.
 * @param[in]  try_root     retry the open as root on EACCES (the band is the
 *                          server's own bookkeeping, not a user permission)
 * @param[out] df_locked    set if the data-fork content range is locked
 * @param[out] rf_locked    set if the resource-fork content range is locked
 * @param[out] band_held    positional bitmap of held band bits (same positions
 *                          as band_request)
 *
 * @returns OF_LOCKS_OK (0)    outputs valid (all 0 == nothing locked)
 *          OF_LOCKS_NOENT (1) target absent; outputs stay zeroed
 *          OF_LOCKS_ERROR(-1) lock state indeterminate -> caller must fail closed
 *          Outputs are zeroed on entry and only populated on OF_LOCKS_OK, so a
 *          caller that ignores the return still reads zeros, never stale data -
 *          but the return MUST be checked (zeros do not mean "no locks").
 *
 * Data/band fd is fail-closed (any non-ENOENT failure -> ERROR).  The
 * rfork-content leg is best-effort (rf_locked stays 0 on open failure / the
 * HAVE_EAFD && SOLARIS skip; the rfork band is still read via the data fd).
 */
int of_get_locks(const struct vol *vol, int dirfd, struct path *path,
                 int df_get, off_t df_off, off_t df_len,
                 int rf_get, off_t rf_off, off_t rf_len,
                 uint16_t band_request, int try_root,
                 int *df_locked, int *rf_locked, uint16_t *band_held)
{
    struct ofork   *of;
    struct adouble  addata;
    struct adouble  adrf;
    struct adouble *dadp = NULL;
    struct adouble *radp = NULL;
    uint16_t        held = 0;
    int             d_opened = 0, r_opened = 0, rc = OF_LOCKS_OK;
    int             dflk = 0, rflk = 0;
    int             need_data = (df_get || band_request);
    *df_locked = 0;
    *rf_locked = 0;
    *band_held = 0;
    of = of_findnameat(vol, dirfd, path);

    /* of_findnameat() stat()s the target (filling path->st_errno) and returns
     * NULL when it does not exist.  Map a provably-absent target to NOENT here, so
     * the tri-valued contract holds for every request shape - including an
     * rfork-only probe, whose ADFLAGS_NORF open would otherwise succeed (no rfork
     * is not an error) and leave a missing file reported as OF_LOCKS_OK. */
    if (of == NULL && path->st_errno == ENOENT) {
        rc = OF_LOCKS_NOENT;
        goto done;
    }

    if (of == NULL && path->st_errno == 0 && of_special_file(&path->st)) {
        need_data = 0;
#if defined(HAVE_EAFD) && defined(SOLARIS)
        /* the rfork is an attribute, which such a file cannot have */
        rf_get = 0;
#endif
    }

    /* --- data fd: carries data content + the whole band --- */
    if (need_data) {
        if (of != NULL && (ad_data_fileno(of->of_ad) >= 0
                           || ad_data_fileno(of->of_ad) == AD_SYMLINK)) {
            dadp = of->of_ad;            /* reuse held fd, never close */
        } else if (of != NULL) {
            /* held ofork with a closed data fd: GETting through -1 would
             * short-circuit to "no conflict" (fail-OPEN), so refuse */
            LOG(log_error, logtype_afpd,
                "of_get_locks(\"%s\"): held ofork has no data fd (refnum %" PRIu16
                ") - failing closed", path->u_name, of->of_refnum);
            rc = OF_LOCKS_ERROR;
            goto done;
        }

        if (dadp == NULL) {
            /* DF|RDONLY, no SETSHRMD (a F_GETLK test needs no write access; the
             * probe sets F_WRLCK explicitly regardless of fd mode) and no HF
             * (metadata is not a lock surface).  NOHDR marks the lock probe,
             * whose open refuses a FIFO instead of waiting on it. */
            int dflags = ADFLAGS_DF | ADFLAGS_RDONLY | ADFLAGS_NOHDR;
            int derr, oerr;
            ad_init(&addata, vol);
            derr = ad_openat(&addata, dirfd, path->u_name, dflags);
            oerr = errno;

            if (derr < 0 && oerr == EACCES && try_root) {
                become_root();
                derr = ad_openat(&addata, dirfd, path->u_name, dflags);
                oerr = errno;            /* before unbecome_root: seteuid sets errno */
                unbecome_root();
            }

            if (derr == 0) {
                dadp = &addata;
                d_opened = 1;
            } else if (oerr == ENOENT) {
                rc = OF_LOCKS_NOENT;
                goto done;
            } else {
                rc = OF_LOCKS_ERROR;     /* fail closed */
                goto done;
            }
        }
    }

    /* --- rfork fd: separate inode; never opened onto of->of_ad --- */
    if (rf_get) {
        /* a lock probe's open of the resource fork */
        int rflags = ADFLAGS_RF | ADFLAGS_NORF | ADFLAGS_RDONLY | ADFLAGS_NOHDR;

        if (of != NULL && ad_rsrc_open(of->of_ad)) {
            radp = of->of_ad;            /* reuse held rfork, never close */
        } else if (of != NULL) {
            /* hold a fork but not the rfork.  On HAVE_EAFD && SOLARIS the rfork's
             * O_XATTR fd hangs off the data fd, so a private open here would open a
             * second fd to an inode we hold a lock on, and closing it would drop
             * that lock -> skip.  Other backends open the rfork as a separate
             * object and are safe. */
#if !(defined(HAVE_EAFD) && defined(SOLARIS))
            int rerr, roerr;
            ad_init(&adrf, vol);
            rerr = ad_openat(&adrf, dirfd, path->u_name, rflags);
            roerr = errno;

            if (rerr < 0 && roerr == EACCES && try_root) {
                become_root();
                rerr = ad_openat(&adrf, dirfd, path->u_name, rflags);
                /* roerr is not re-read: any failure here is unconditional ERROR */
                unbecome_root();
            }

            if (rerr == 0) {
                /* ADFLAGS_NORF returns 0 with no rfork opened when none is present;
                 * probe only when the rfork actually opened, but close whatever did
                 * open (the base fd may have, e.g. on Solaris). */
                r_opened = 1;

                if (ad_rsrc_open(&adrf)) {
                    radp = &adrf;
                }
            } else {
                /* ADFLAGS_NORF masks only a missing rfork, not a hard error, so a
                 * failure here means the rfork lock state is indeterminate: fail
                 * closed rather than let the caller read it as "unlocked". */
                rc = OF_LOCKS_ERROR;
                goto done;
            }

#endif
        } else {
            /* no fork held: a transient open strands nothing.  HAVE_EAFD &&
             * SOLARIS needs DF too (the O_XATTR base fd). */
            int rerr, roerr;
#if defined(HAVE_EAFD) && defined(SOLARIS)
            rflags |= ADFLAGS_DF;
#endif
            ad_init(&adrf, vol);
            rerr = ad_openat(&adrf, dirfd, path->u_name, rflags);
            roerr = errno;

            if (rerr < 0 && roerr == EACCES && try_root) {
                become_root();
                rerr = ad_openat(&adrf, dirfd, path->u_name, rflags);
                roerr = errno;
                unbecome_root();
            }

            if (rerr == 0) {
                /* close whatever opened (on Solaris ADFLAGS_DF opens the O_XATTR
                 * base fd even when the rfork itself does not open); probe only when
                 * the rfork actually opened. */
                r_opened = 1;

                if (ad_rsrc_open(&adrf)) {
                    radp = &adrf;
                }
            } else if (roerr == ENOENT) {
                /* target vanished after the lookup (race): definitely absent */
                rc = OF_LOCKS_NOENT;
                goto done;
            } else {
                /* hard error (not masked by NORF): indeterminate -> fail closed */
                rc = OF_LOCKS_ERROR;
                goto done;
            }
        }
    }

    /* rfork content: one range probe (no band lives on the rfork fd) */
    if (rf_get && radp != NULL) {
        int r = ad_testlock_range(radp, ADEID_RFORK, rf_off, rf_len);

        if (r < 0) {
            rc = OF_LOCKS_ERROR;
            goto done;
        }

        rflk = (r > 0);
    }

    /* data fd: whole-fd fast path when >= 2 dimensions requested, else probe the
     * one dimension directly.  band_request & (band_request-1) tests ">= 2 bits". */
    if (dadp != NULL) {
        int band_multi = (band_request & (band_request - 1)) != 0;
        int use_whole  = (df_get && band_request != 0) || band_multi;
        int resolve    = 1;

        if (use_whole) {
            int whole = ad_testlock_whole(dadp, ADEID_DFORK);

            if (whole < 0) {
                rc = OF_LOCKS_ERROR;
                goto done;
            }

            resolve = (whole > 0);       /* clear => data fd holds nothing */
        }

        if (resolve) {
            if (df_get) {
                int r = ad_testlock_range(dadp, ADEID_DFORK, df_off, df_len);

                if (r < 0) {
                    rc = OF_LOCKS_ERROR;
                    goto done;
                }

                dflk = (r > 0);
            }

            for (int bit = 0; bit < AD_FILELOCK_BAND_BITS; bit++) {
                int r;

                if (!(band_request & (1U << bit))) {
                    continue;
                }

                r = ad_testlock_range(dadp, ADEID_DFORK, AD_FILELOCK_BASE + bit, 1);

                if (r < 0) {
                    rc = OF_LOCKS_ERROR;
                    goto done;
                }

                if (r > 0) {
                    held |= (uint16_t)(1U << bit);
                }
            }
        }
    }

done:

    if (d_opened) {
        ad_close(&addata, ADFLAGS_DF);
    }

    if (r_opened) {
        ad_close(&adrf, ADFLAGS_RF | ADFLAGS_HF
#if defined(HAVE_EAFD) && defined(SOLARIS)
                 | ADFLAGS_DF
#endif
                );
    }

    if (rc == OF_LOCKS_OK) {
        *df_locked = dflk;
        *rf_locked = rflk;
        *band_held = held;
    }

    return rc;
}

/*!
 * @brief Free an open fork and return its slot to the free slot queue
 *
 * The fork leaves the hash table, and its AppleDouble drops one reference.
 * The last reference frees the AppleDouble. A reference count that already
 * reached zero logs an error and asserts.
 *
 * @param[in] of  open fork, invalid afterwards
 */
void of_dealloc(struct ofork *of)
{
    if (!oforks) {
        return;
    }

    /* pairs each removal with its afp_openfork open */
    LOG(log_debug, logtype_afpd,
        "of_dealloc(refnum %" PRIu16 ", \"%s\", flags 0x%x, dev/ino %ju/%ju)",
        of->of_refnum, of_name(of), of->of_flags,
        (uintmax_t)of->key.dev, (uintmax_t)of->key.inode);
    of_unhash(of);
    int slot = of->of_refnum;          /* refnum == slot, no modulus needed */
    AFP_ASSERT(oforks[slot] == of);    /* this ofork must still own its slot */
    oforks[slot] = NULL;
    of_freeq_push((uint16_t)slot);
    of_curr_forks--;
    (void)usage_level_update(&of_fork_level, of_curr_forks, nforks);

    /* decrease refcount; guard so a stray double-dealloc on a shared adouble is
     * logged (and asserts in non-NDEBUG builds) instead of silently absorbed. */
    if (of->of_ad->ad_refcount > 0) {
        if (--of->of_ad->ad_refcount == 0) {
            free(of->of_ad->ad_name);
            free(of->of_ad);
        }
    } else {
        LOG(log_error, logtype_afpd,
            "of_dealloc: ad_refcount underflow (already %d) — stray double "
            "of_dealloc()?", of->of_ad->ad_refcount);
        AFP_ASSERT(of->of_ad->ad_refcount > 0);
    }

    free(of->of_uname);
    free(of);
}

/*!
 * @brief Log fork-table and descriptor usage at a session event
 *
 * After a clean session close no forks remain and only the session's own
 * few descriptors are open; more of either flags a leak.
 *
 * @param[in] level  log level
 * @param[in] event  session event being logged
 */
void of_log_usage(int level, const char *event)
{
    char usage[OF_USAGE_LEN];
    LOG(level, logtype_afpd, "fork table at %s: %s", event,
        of_usage_str(usage, sizeof(usage)));
}

/*!
 * @brief Log an open refused because descriptors ran out
 *
 * @param[in] call  the refused call, named in the log
 * @param[in] name  file being opened
 * @param[in] err   errno of the failed open
 */
void of_log_nfile(const char *call, const char *name, int err)
{
    if (log_backoff(&of_nfile_refusals)) {
        char usage[OF_USAGE_LEN];
        LOG(log_error, logtype_afpd, "%s(\"%s\"): %s, refusal %u: %s", call,
            name, strerror(err), of_nfile_refusals,
            of_usage_str(usage, sizeof(usage)));
    }
}

/*!
 * @brief Warn as descriptor use climbs toward its limit
 *
 * open(2) returns the lowest free descriptor, so the highest one an open
 * created bounds those in use from below, at no cost.
 *
 * @param[in] newfd  highest descriptor the open created, or -1 for none
 */
void of_note_fd(int newfd)
{
    if (newfd >= 0 && usage_level_update(&of_fd_level, newfd + 1, of_fdlimit)) {
        char usage[OF_USAGE_LEN];
        LOG(log_warning, logtype_afpd, "fd use over %d%% of the limit: %s",
            usage_level_pct(of_fd_level), of_usage_str(usage, sizeof(usage)));
    }
}

/*!
 * @brief Warn as fork or descriptor use climbs toward its limit
 *
 * Runs once the fork is fully open: the open counts, and the breakdown sees
 * its access mode.
 *
 * @param[in] newfd  highest descriptor the open created, or -1 for none
 */
void of_note_open(int newfd)
{
    of_opens++;

    if (usage_level_update(&of_fork_level, of_curr_forks, nforks)) {
        char usage[OF_USAGE_LEN];
        LOG(log_warning, logtype_afpd, "fork table over %d%% full: %s",
            usage_level_pct(of_fork_level), of_usage_str(usage, sizeof(usage)));
    }

    of_note_fd(newfd);
}

/*!
 * @brief The dircache entry of an open fork's file, or NULL
 *
 * The entry under the fork's name on disk counts only while it describes
 * the open file: another session's rename or save can put a different
 * file under that name.
 *
 * @param[in] ofork  open fork
 * @returns the entry whose inode is the open file's, or NULL
 */
struct dir *of_dircache_entry(const struct ofork *ofork)
{
    const struct dir *parent = dirlookup(ofork->of_vol, ofork->of_did);
    struct dir *cached;

    if (parent == NULL) {
        return NULL;
    }

    cached = dircache_search_by_name(ofork->of_vol, parent, ofork->of_uname,
                                     strlen(ofork->of_uname));
    return cached && cached->dcache_ino == ofork->key.inode ? cached : NULL;
}

/*!
 * @brief Drop the cached resource fork data of every open fork on ofork's
 *        adouble
 *
 * The session's forks of one file share its adouble, and each name of a
 * hard link has a dircache entry of its own.
 *
 * @param[in] ofork  open fork whose resource fork changed
 */
void of_rfork_changed(const struct ofork *ofork)
{
    for (const struct ofork *of = ofork_table[hashfn(&ofork->key)]; of;
            of = of->next) {
        struct dir *cached;

        /* the forks under ofork's name share its entry */
        if (of->of_ad == ofork->of_ad
                && (of == ofork || of->of_vol != ofork->of_vol
                    || of->of_did != ofork->of_did
                    || strcmp(of->of_uname, ofork->of_uname) != 0)
                && (cached = of_dircache_entry(of)) != NULL) {
            dir_modify(of->of_vol, cached, &(struct dir_modify_args) {
                .flags = DCMOD_AD_INV,
            });
        }
    }
}

/*!
 * @brief Tell sibling sessions that an open fork's file has changed
 *
 * The file's id is that of cached, the fork's dircache entry, when there is
 * one, else the one its metadata records for the open file's device and
 * inode, else the CNID database's for the name, while the name holds the
 * fork's file.
 *
 * @param[in] obj     session object
 * @param[in] ofork   open fork whose file changed
 * @param[in] cached  the fork's dircache entry, or NULL
 */
void of_hint_siblings(const AFPObj *obj, const struct ofork *ofork,
                      const struct dir *cached)
{
    const struct vol *vol = ofork->of_vol;
    cnid_t id = cached ? cached->d_did : CNID_INVALID;

    if (id == CNID_INVALID && ad_meta_loaded(ofork->of_ad)) {
        id = ad_getid(ofork->of_ad, ofork->key.dev, ofork->key.inode, 0,
                      vol->v_stamp);
    }

    if (id == CNID_INVALID
            && of_name_holds(ofork, dirlookup(vol, ofork->of_did))) {
        id = cnid_get(vol->v_cdb, ofork->of_did, ofork->of_uname,
                      strlen(ofork->of_uname));
    }

    if (id != CNID_INVALID) {
        ipc_send_cache_hint(obj, vol->v_vid, id, CACHE_HINT_REFRESH);
    }
}

/*!
 * @brief Whether the AppleDouble file under a fork's name holds the resource
 *        fork the fork's descriptor reads
 *
 * Forks of one inode share an adouble, while each name of a hard link has an
 * AppleDouble file of its own. A resource fork in an EA belongs to the data
 * file.
 *
 * @param[in] ofork     open fork that holds the resource fork
 * @param[in] forkpath  path of the fork's name
 * @returns 1 when they are one file, else 0
 */
int of_rfork_held(const struct ofork *ofork, const char *forkpath)
{
    const struct adouble *ad = ofork->of_ad;
    const char *rfpath;
    struct stat rst;
    struct stat pst;
#ifdef HAVE_EAFD

    if (ad->ad_vers == AD_VERSION_EA) {
        return 1;
    }

#endif
    rfpath = ad->ad_ops->ad_path(forkpath, 0);
    return rfpath != NULL
           && fstat(ad_reso_fileno(ad), &rst) == 0
           && lstat(rfpath, &pst) == 0
           && rst.st_dev == pst.st_dev && rst.st_ino == pst.st_ino;
}

/*!
 * @brief The descriptor through which this session holds the ._ file name in
 *        the working directory
 *
 * A fork of the file holds it on its data descriptor, and a resource fork
 * whose sidecar the file is holds it on its resource fork descriptor, on any
 * of the session's volumes and by whatever name the session or another opened
 * or renamed it. A read through that descriptor keeps the locks the session
 * holds on the file, which another descriptor's close drops. Only the ea
 * layout without HAVE_EAFD keeps resource forks in ._ files, so volumes of the
 * other layout, other names and a session without forks stat nothing.
 *
 * @param[in] vol   volume of the working directory
 * @param[in] name  a name in the working directory
 * @returns the descriptor, or -1 when no fork holds the file
 */
int of_sidecar_fd(const struct vol *vol, const char *name)
{
#ifndef HAVE_EAFD
    struct stat st;
    struct stat rst;
    struct file_key key;

    if (vol->v_adouble != AD_VERSION_EA || strncmp(name, "._", 2) != 0
            || of_curr_forks == 0 || stat(name, &st) != 0) {
        return -1;
    }

    key.dev = st.st_dev;
    key.inode = st.st_ino;

    /* a fork of any volume holds the locks the inode carries */
    for (const struct ofork *of = ofork_table[hashfn(&key)]; of;
            of = of->next) {
        if (of->key.dev == key.dev && of->key.inode == key.inode
                && ad_data_fileno(of->of_ad) >= 0) {
            return ad_data_fileno(of->of_ad);
        }
    }

    for (int i = 0; i < OFORK_HASHSIZE; i++) {
        for (const struct ofork *of = ofork_table[i]; of; of = of->next) {
            if (ad_reso_fileno(of->of_ad) >= 0
                    && fstat(ad_reso_fileno(of->of_ad), &rst) == 0
                    && rst.st_dev == st.st_dev && rst.st_ino == st.st_ino) {
                return ad_reso_fileno(of->of_ad);
            }
        }
    }

#else
    (void)vol;
    (void)name;
#endif
    return -1;
}

/*!
 * @brief Close an open fork and free it
 *
 * A closed resource fork gets its own header re-read; one that was written,
 * had its length set or shares its adouble gets its metadata re-read too, and
 * a dirty one gets its modification date stamped. A modified fork sends a
 * refresh hint to sibling afpd processes. The steps that go by the fork's
 * name run only while the name holds the fork's file: a modified fork reports
 * FCE and Spotlight events and refreshes its dircache entry. On a volume that
 * is not read-only, without HAVE_EAFD, the call deletes the empty ._ resource
 * fork of a regular file that no other fork holds while no other process has
 * the file open. On a volume with 'legacy icon' that is not read-only, the
 * close of a resource fork that is the session's last fork of a regular Icon
 * file at the volume root also deletes the file, with its AppleDouble file
 * and CNID, when its data fork is empty, its resource fork is a map without
 * resources, or shorter than a header after the fork changed it or found a
 * header in it at its open, no other process has the file open, and
 * FPDelete's checks allow it; FCE and Spotlight hear of that as a deletion.
 * Once that removal is chosen, the name's dircache entry goes, whether or not
 * the file does. A stamped date marks the volume changed.
 *
 * @param[in]     obj    session object
 * @param[in,out] ofork  open fork, invalid afterwards
 * @returns 0, or -1 with errno set when ad_close failed
 */
int of_closefork(const AFPObj *obj, struct ofork *ofork)
{
    struct timeval      tv;
    int                 ret;
    int                 saved_errno = 0;
    int                 reread = -1;
    struct dir *dir = NULL;
    bstring forkpath = NULL;

    /* Virtual forks don't have real file descriptors or adouble data */
    if (ofork->of_flags & AFPFORK_VIRTUAL) {
        of_dealloc(ofork);
        return 0;
    }

    /* the steps that go by the fork's name: a modified fork's cache refresh
     * and events, the emptied ._ fork's unlink and the emptied Icon file's
     * removal; another session's rename, save or delete can leave the name
     * holding another file, or none, so a close that may run one checks it.
     * A read-only volume keeps its files. */
    const int rw = !(ofork->of_vol->v_flags & AFPVOL_RO);
    const int icon = rw && (ofork->of_adflags & ADFLAGS_RF)
                     && ofork->of_ad->ad_refcount == 1
                     && ofork->of_did == DIRDID_ROOT
                     && is_virtual_icon_name(ofork->of_uname)
                     && virtual_icon_enabled(ofork->of_vol);
#ifdef HAVE_EAFD
    /* a resource fork in an EA leaves no ._ file to remove */
    const int judge = 0;
#else
    /* on adouble:v2 the resource fork descriptor is the metadata file; a
     * symlink's emulated data fork carries no lock to probe */
    const int judge = rw && ofork->of_ad->ad_vers == AD_VERSION_EA
                      && ad_data_fileno(ofork->of_ad) != AD_SYMLINK
                      && (ofork->of_adflags & ADFLAGS_RF)
                      && ofork->of_ad->ad_rfp->adf_refcount == 1;
#endif

    if (ofork->of_flags & AFPFORK_RSRC) {
        const int changed = ofork->of_flags
                            & (AFPFORK_DIRTY | AFPFORK_MODIFIED);
        const int shared = ofork->of_ad->ad_refcount > 1;

        /* the emptied-sidecar unlink judges by the header; the stamp, the
         * dircache copy, shared headers and the Icon file's removal read the
         * fork afresh */
        if (changed || shared || icon || judge) {
            reread = ad_refresh_rfork(NULL, ofork->of_ad);
        }

        if (ofork->of_ad->ad_vers == AD_VERSION_EA && (changed || shared)) {
            (void)ad_refresh_meta(NULL, ofork->of_ad);
        }

        if ((ofork->of_flags & AFPFORK_DIRTY) && !gettimeofday(&tv, NULL)) {
            ad_setdate(ofork->of_ad, AD_DATE_MODIFY | AD_DATE_UNIX, tv.tv_sec);

            /* the stamp on disk is the change the other sessions see */
            if (ad_flush(ofork->of_ad) == 0) {
                setvoltime(ofork->of_vol->v_obj, ofork->of_vol);
            }
        }
    }

#ifdef HAVE_EAFD
    const int rf_emptied = 0;
    (void)reread;
#else
    /* a header the close could not re-read keeps the open-time length, which
     * judges nothing */
    const int rf_emptied = judge && reread == 0 && ofork->of_ad->ad_rlen == 0;
#endif
    const int by_name = (ofork->of_flags & AFPFORK_MODIFIED) || icon
                        || rf_emptied;
    struct stat st;
    int same = 0;

    if (by_name && (dir = dirlookup(ofork->of_vol, ofork->of_did)) != NULL) {
        forkpath = of_name_path(ofork, dir, &st);
        same = bdata(forkpath) != NULL;
    }

    /* Pre-acquire cache pointer before ad_close changes ctime; an entry
     * that predates the fork's file is the one the refresh below repairs */
    struct dir *cached = NULL;

    if (same && ((ofork->of_flags & AFPFORK_MODIFIED) || icon)) {
        cached = dircache_search_by_name(ofork->of_vol, dir, ofork->of_uname,
                                         strlen(ofork->of_uname));
    }

    ad_unlock(ofork->of_ad, ofork->of_refnum);
#ifdef HAVE_FSHARE_T

    if (obj->options.flags & OPTION_SHARE_RESERV) {
        fshare_t shmd;
        shmd.f_id = ofork->of_refnum;

        if (ad_data_open(ofork->of_ad)
                && fcntl(ad_data_fileno(ofork->of_ad), F_UNSHARE, &shmd) < 0) {
            LOG(log_warning, logtype_afpd,
                "of_closefork: F_UNSHARE on data fork failed for refnum %"
                PRIu16 ": %s", ofork->of_refnum, strerror(errno));
        }

        if (ad_rsrc_open(ofork->of_ad)
                && fcntl(ad_reso_fileno(ofork->of_ad), F_UNSHARE, &shmd) < 0) {
            LOG(log_warning, logtype_afpd,
                "of_closefork: F_UNSHARE on rsrc fork failed for refnum %"
                PRIu16 ": %s", ofork->of_refnum, strerror(errno));
        }
    }

#endif
    ret = 0;
    /*
     * When the Finder removes a custom icon it empties the Icon\r
     * resource fork but does not send AFP_DELETE.  Detect this by
     * reading the resource fork header and checking whether the
     * resource data length is zero (i.e. no actual resources).
     * If so, delete the now-useless physical file plus its CNID
     * entry so the volume falls back to the virtual icon.
     */
    int delete_icon = 0;

    if (icon && same && st.st_size == 0) {
        char rfork_hdr[RFORK_HEADER_SIZE];
        ssize_t n = ad_read(ofork->of_ad, ADEID_RFORK,
                            0, rfork_hdr, sizeof(rfork_hdr));
        uint32_t data_len = 0;
        struct stat lst;

        if (n == RFORK_HEADER_SIZE) {
            memcpy(&data_len, rfork_hdr + RFORK_DATA_LEN_OFF,
                   sizeof(data_len));
            data_len = ntohl(data_len);
        }

        /* the resource fork is shorter than a header after this fork changed
         * it or found a header in it at its open, or the name's AppleDouble
         * file holds a resource map without resources; no other process has
         * a fork of the file open in any access or deny mode, and the name
         * holds a regular file, not a symlink to one */
        delete_icon = (((ofork->of_flags
                         & (AFPFORK_MODIFIED | AFPFORK_RFHEADER))
                        && n >= 0 && n < RFORK_HEADER_SIZE)
                       || (n == RFORK_HEADER_SIZE && data_len == 0))
                      && of_rfork_held(ofork, bdata(forkpath))
                      && ad_testlock_range(ofork->of_ad, ADEID_DFORK,
                                           AD_FILELOCK_BASE,
                                           AD_FILELOCK_BAND_BITS) == 0
                      && (vol_syml_opt(ofork->of_vol)
                          ? S_ISREG(st.st_mode)
                          : (lstat(bdata(forkpath), &lst) == 0
                             && S_ISREG(lst.st_mode)));
    }

    /*
     * An emptied resource fork's ._ file goes, on these conditions:
     * (1) the size must be 0, on a volume that is not read-only
     * (2) the fork's open must have taken the resource fork
     * (3) this fork holds the last reference to the ._ file's
     *     descriptor, which the ad_close() below closes
     * (4) no other process has a fork of the file open in any mode; the
     *     write probe sees its band read locks through a read-only
     *     descriptor too
     * (5) the fork's name still holds the fork's file
     * (6) the name's ._ file is the one this fork held
     * (7) the Icon file's removal, which takes the ._ file, does not run
     */
    if (rf_emptied && same && !delete_icon
            && ad_testlock_range(ofork->of_ad, ADEID_DFORK, AD_FILELOCK_BASE,
                                 AD_FILELOCK_BAND_BITS) == 0
            && of_rfork_held(ofork, bdata(forkpath))) {
        (void)unlink(ofork->of_ad->ad_ops->ad_path(bdata(forkpath), 0));
    }

    /* Refresh cache after fork close if metadata was modified */
    if ((ofork->of_flags & AFPFORK_MODIFIED) && !delete_icon) {
        if (cached) {
            /* a changed resource fork changed its AD header too; a hard
             * link's forks share the adouble of the name that opened first */
            int dflags = DCMOD_STAT;

            if ((ofork->of_flags & AFPFORK_RSRC)
                    && ad_meta_loaded(ofork->of_ad)) {
                dflags |= of_rfork_held(ofork, bdata(forkpath))
                          ? DCMOD_AD : DCMOD_AD_INV;
            }

            dir_modify(ofork->of_vol, cached, &(struct dir_modify_args) {
                .flags = dflags,
                .st = &st,
                .adp = (dflags & DCMOD_AD) ? ofork->of_ad : NULL,
            });
        }

        of_hint_siblings(obj, ofork, cached);
    }

    /* the open bit of a fork opened from the cache, which no reference
     * carries before its resource fork opens */
    if (ofork->of_flags & AFPFORK_CACHED) {
        ofork->of_ad->ad_held_forks &= ~ATTRBIT_ROPEN;
    }

    if (ad_close(ofork->of_ad, ofork->of_adflags) < 0) {
        /* A failed close(2) is a deferred flush error: the fd is already
         * detached and locks were released by F_UNLCK before the close, so
         * nothing is stranded.  Log and deallocate normally; the client gets
         * the error code.  Stash errno: the unlink/dealloc/bdestroy below would
         * otherwise clobber it before callers read it. */
        saved_errno = errno;
        ret = -1;
        LOG(log_error, logtype_afpd,
            "of_closefork: ad_close failed for fork %" PRIu16 " (\"%s\") "
            "dev=%ju ino=%ju: %s",
            ofork->of_refnum, of_name(ofork),
            (uintmax_t)ofork->key.dev, (uintmax_t)ofork->key.inode,
            strerror(saved_errno));
    }

    /* Remove the emptied Icon\r file and its AppleDouble file once ad_close
     * has released the descriptors, as FPDelete would */
    if (delete_icon) {
        /* no refresh ran, so an entry that predates the file has another
         * file's id */
        const cnid_t icon_cnid = cached
                                 && cached->dcache_ino == ofork->key.inode
                                 ? cached->d_did
                                 : cnid_get(ofork->of_vol->v_cdb, ofork->of_did,
                                            ofork->of_uname,
                                            strlen(ofork->of_uname));
        struct path ipath = { .u_name = bdata(forkpath) };
        /* deletefile()'s lock query would take this fork, its descriptors
         * closed, for a held one and refuse; the name must still hold the
         * fork's file at check_delete_inhibit()'s stat */
        of_unhash(ofork);
        delete_icon = check_delete_inhibit(ofork->of_vol, -1, &ipath) == AFP_OK
                      && ipath.st_errno == 0
                      && ipath.st.st_dev == ofork->key.dev
                      && ipath.st.st_ino == ofork->key.inode
                      && deletefile(ofork->of_vol, -1, bdata(forkpath), 0,
                                    NULL) == AFP_OK;

        if (delete_icon) {
            /* the root's cached item count follows the removal */
            dir_offcnt_take(dir);

            if (icon_cnid != CNID_INVALID) {
                cnid_delete(ofork->of_vol->v_cdb, icon_cnid);
            }
        }

        /* the file went, or no refresh ran above and the name may hold
         * another file */
        if (cached) {
            (void)dir_remove(ofork->of_vol, cached, 0);
        }

        /* a refused removal leaves the file as it was, so only a changed
         * fork's skipped refresh is the siblings' news */
        if (icon_cnid != CNID_INVALID
                && (delete_icon || (ofork->of_flags & AFPFORK_MODIFIED))) {
            ipc_send_cache_hint(obj, ofork->of_vol->v_vid, icon_cnid,
                                delete_icon ? CACHE_HINT_DELETE
                                : CACHE_HINT_REFRESH);
        }
    }

#ifdef WITH_FCE

    if (delete_icon) {
        fce_register(obj, FCE_FILE_DELETE, bdata(forkpath), NULL);
    } else if ((ofork->of_flags & AFPFORK_MODIFIED) && same) {
        fce_register(obj, FCE_FILE_MODIFY, bdata(forkpath), NULL);
    }

#endif /* WITH_FCE */
#ifdef WITH_SPOTLIGHT

    if (delete_icon) {
        sl_index_event(obj, ofork->of_vol, SL_INDEX_FILE_DELETE,
                       bdata(forkpath), NULL);
    } else if (ret == 0 && (ofork->of_flags & AFPFORK_MODIFIED) && same) {
        sl_index_event(obj, ofork->of_vol, SL_INDEX_FILE_MODIFY,
                       bdata(forkpath), NULL);
    }

#endif /* WITH_SPOTLIGHT */
    of_dealloc(ofork);

    if (forkpath) {
        bdestroy(forkpath);
    }

    if (ret < 0) {
        errno = saved_errno;
    }

    return ret;
}

/*!
 * @brief AppleDouble to use for a file, shared with an open fork when there is
 * one
 *
 * @param[in]     vol   volume of the file
 * @param[in,out] path  path of the file, its stat filled when missing
 * @param[out]    ad    caller AppleDouble to initialize when no fork holds the
 *                      file
 * @returns the AppleDouble of the open fork, or ad after ad_init
 */
struct adouble *of_ad(const struct vol *vol, struct path *path,
                      struct adouble *ad)
{
    struct ofork        *of;
    struct adouble      *adp;

    if ((of = of_findname(vol, path))) {
        adp = of->of_ad;
    } else {
        ad_init(ad, vol);
        adp = ad;
    }

    return adp;
}

/*!
 * @brief Close every fork on @p vol, or every fork when @p vol is NULL
 *
 * Logs what it closed by fork and access mode: at logout these are the
 * forks the client never closed.  of_closefork() deallocs even on flush
 * error, so a failed close is logged and the sweep continues.
 *
 * @param[in] obj  AFP session
 * @param[in] vol  volume whose forks to close, NULL for all
 * @param[in] who  caller name for log lines
 */
static void of_close_sweep(const AFPObj *obj, const struct vol *vol,
                           const char *who)
{
    struct of_mix mix = { { { 0 } } };
    int closed = 0;

    if (!oforks) {
        return;
    }

    for (int refnum = 0; refnum < nforks; refnum++) {
        if (oforks[refnum] != NULL
                && (vol == NULL || oforks[refnum]->of_vol == vol)) {
            of_mix_add(&mix, oforks[refnum]);
            closed++;

            if (of_closefork(obj, oforks[refnum]) < 0) {
                LOG(log_error, logtype_afpd, "%s: %s", who, strerror(errno));
            }
        }
    }

    if (closed == 0) {
        return;
    }

    char kinds[OF_MIX_LEN];

    if (vol != NULL) {
        LOG(log_info, logtype_afpd, "%s(\"%s\"): closed %d forks still open (%s)",
            who, vol->v_localname, closed, of_mix_str(&mix, kinds, sizeof(kinds)));
    } else {
        LOG(log_info, logtype_afpd, "%s: closed %d forks still open (%s)",
            who, closed, of_mix_str(&mix, kinds, sizeof(kinds)));
    }
}

/*!
 * @brief Close every open fork of a volume
 *
 * @param[in] obj  session object
 * @param[in] vol  volume whose forks to close
 */
void of_closevol(const AFPObj *obj, const struct vol *vol)
{
    of_close_sweep(obj, vol, "of_closevol");
}

/*!
 * @brief Close every open fork of the session
 *
 * @param[in] obj  session object
 */
void of_close_all_forks(const AFPObj *obj)
{
    of_close_sweep(obj, NULL, "of_close_all_forks");
}
