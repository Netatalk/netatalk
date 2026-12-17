/*
 * Spotlight Xapian backend for Netatalk.
 *
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief Spotlight Xapian backend: index state, queries, and results
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <talloc.h>

#include <atalk/cnid.h>
#include <atalk/errchk.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/spotlight.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "etc/afpd/volume.h"
#include "etc/spotlight/sl_backends.h"
#include "etc/spotlight/spotlight_private.h"
#include "etc/spotlight/xapian/sl_xapian.h"

#define SL_XAPIAN_PAGE_SIZE 20
/* Safety cap used when the global result limit is configured as unlimited. */
#define SL_XAPIAN_DB_ID_MAX 128

struct sl_xapian_seeded {
    char *volpath;
    struct sl_xapian_seeded *next;
};

struct sl_xapian_query {
    char **paths;
    size_t count;
    size_t pos;
};

static struct sl_xapian_seeded *seeded_volumes;

/*!
 * @brief Move aside each spotlight/xapian entry that is no folder of the group
 *
 * Each index is a cache the sessions build again, an earlier release's too. A
 * name aside starts with a dot, which no index name does.
 *
 * @param[in] dirfd  spotlight/xapian
 * @param[in] gid    the sessions' group
 */
static void sl_xapian_move_foreign(int dirfd, gid_t gid)
{
    const int fd = dup(dirfd);
    DIR *dp = fd >= 0 ? fdopendir(fd) : NULL;
    const struct dirent *de;

    if (dp == NULL) {
        if (fd >= 0) {
            close(fd);
        }

        return;
    }

    while ((de = readdir(dp)) != NULL) {
        char aside[64];
        struct stat st;

        if (de->d_name[0] == '.'
                || fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0
                || (S_ISDIR(st.st_mode) && st.st_gid == gid)) {
            continue;
        }

        snprintf(aside, sizeof(aside), ".aside.%ju", (uintmax_t)st.st_ino);

        if (renameat(dirfd, de->d_name, dirfd, aside) == 0) {
            LOG(log_note, logtype_sl,
                "xapian backend: %sspotlight/xapian/%s, no folder of group "
                "%s, moved aside to %s; the sessions index the volume again",
                _PATH_STATEDIR, de->d_name, NETATALK_GROUP, aside);
        } else {
            LOG(log_error, logtype_sl,
                "xapian backend: %sspotlight/xapian/%s: %s", _PATH_STATEDIR,
                de->d_name, strerror(errno));
        }
    }

    closedir(dp);
}

/*!
 * @brief Make or check the Spotlight state directories
 *
 * spotlight/xapian's mode 03770 lets each session add entries, which take the
 * group, and remove no other session's.
 *
 * @param[in]  root    the state's root, SL_XAPIAN_STATE_ROOT outside tests
 * @param[in]  create  make the directories and set their modes
 * @param[in]  gid     the sessions' group
 * @param[out] errbuf  receives the error text
 * @param[in]  errlen  size of errbuf
 * @returns 0, or -1 with the reason in errbuf
 */
int sl_xapian_state_dirs(const char *root, bool create, gid_t gid,
                         char *errbuf, size_t errlen)
{
    char xapian[MAXPATHLEN + 1];
    snprintf(xapian, sizeof(xapian), "%s/xapian", root);
    const struct {
        const char *name;
        const char *path;
        mode_t mode;
        bool grouped;
    } dirs[] = {
        { root, root, 0755, false },
        { "xapian", xapian, 03770, true },
    };
    int parent = AT_FDCWD;
    int ret = -1;

    if (gid == (gid_t) -1) {
        snprintf(errbuf, errlen, "group " NETATALK_GROUP " does not exist");
        return -1;
    }

    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        struct stat st;
        int fd;

        if (create && mkdirat(parent, dirs[i].name, dirs[i].mode) != 0
                && errno != EEXIST) {
            snprintf(errbuf, errlen, "%s: %s", dirs[i].path, strerror(errno));
            goto out;
        }

        if ((fd = openat(parent, dirs[i].name, O_RDONLY | O_DIRECTORY
                         | O_NOFOLLOW | O_CLOEXEC)) < 0) {
            snprintf(errbuf, errlen, "%s: %s", dirs[i].path, strerror(errno));
            goto out;
        }

        if (parent != AT_FDCWD) {
            close(parent);
        }

        parent = fd;

        if (fstat(fd, &st) != 0) {
            snprintf(errbuf, errlen, "%s: %s", dirs[i].path, strerror(errno));
            goto out;
        }

        if (st.st_uid != 0) {
            snprintf(errbuf, errlen, "%s: owned by uid %ju; it needs root's",
                     dirs[i].path, (uintmax_t)st.st_uid);
            goto out;
        }

        const bool regroup = dirs[i].grouped && st.st_gid != gid;

        if (((st.st_mode & 07777) != dirs[i].mode || regroup)
                && (!create
                    || (regroup && fchown(fd, (uid_t) -1, gid) != 0)
                    || fchmod(fd, dirs[i].mode) != 0)) {
            snprintf(errbuf, errlen,
                     "%s: group %ju, mode %04o; it needs mode %04o%s",
                     dirs[i].path, (uintmax_t)st.st_gid,
                     (unsigned int)(st.st_mode & 07777),
                     (unsigned int)dirs[i].mode,
                     dirs[i].grouped ? " and group " NETATALK_GROUP : "");
            goto out;
        }
    }

    if (create) {
        sl_xapian_move_foreign(parent, gid);
    }

    ret = 0;
out:

    if (parent != AT_FDCWD) {
        close(parent);
    }

    return ret;
}

/*!
 * @brief Order two 64-bit host-order CNIDs, for bsearch over the client filter
 *
 * @param[in] p1  first CNID
 * @param[in] p2  second CNID
 * @returns -1, 0, or 1
 */
static int cnid_comp_fn(const void *p1, const void *p2)
{
    const uint64_t *c1 = p1, *c2 = p2;

    if (*c1 == *c2) {
        return 0;
    }

    return (*c1 < *c2) ? -1 : 1;
}

/*!
 * @brief Tell whether this process has the Xapian index of a volume ready
 *
 * @param[in] vol  volume
 * @returns true when the volume path is in the seeded list
 */
static bool sl_xapian_seeded(const struct vol *vol)
{
    for (struct sl_xapian_seeded *p = seeded_volumes; p != NULL; p = p->next) {
        if (strcmp(p->volpath, vol->v_path) == 0) {
            return true;
        }
    }

    return false;
}

/*!
 * @brief Add a volume to the seeded list, which holds the volumes whose Xapian
 * index is ready
 *
 * @param[in] vol  volume
 * @returns 0, or -1 when an allocation fails
 */
static int sl_xapian_mark_seeded(const struct vol *vol)
{
    struct sl_xapian_seeded *p;
    p = calloc(1, sizeof(*p));

    if (p == NULL) {
        return -1;
    }

    p->volpath = strdup(vol->v_path);

    if (p->volpath == NULL) {
        free(p);
        return -1;
    }

    p->next = seeded_volumes;
    seeded_volumes = p;
    return 0;
}

/*!
 * @brief Remove a volume from the seeded list
 *
 * @param[in] vol  volume, or NULL
 */
static void sl_xapian_unmark_seeded(const struct vol *vol)
{
    struct sl_xapian_seeded **pp = &seeded_volumes;

    if (vol == NULL) {
        return;
    }

    while (*pp != NULL) {
        struct sl_xapian_seeded *p = *pp;

        if (strcmp(p->volpath, vol->v_path) == 0) {
            *pp = p->next;
            free(p->volpath);
            free(p);
            return;
        }

        pp = &p->next;
    }
}

/*!
 * @brief Tell whether a byte may appear in a Xapian database ID
 *
 * @param[in] c  byte
 * @returns true for an ASCII letter, a digit, '-', '_', or '.'
 */
static bool sl_xapian_db_id_char_safe(unsigned char c)
{
    return (c >= 'A' && c <= 'Z')
           || (c >= 'a' && c <= 'z')
           || (c >= '0' && c <= '9')
           || c == '-' || c == '_' || c == '.';
}

/*!
 * @brief Fold the bytes of a string into a 64-bit FNV-1a hash
 *
 * @param[in] hash  running hash
 * @param[in] s     string, or NULL to add nothing
 * @returns the updated hash
 */
static uint64_t sl_xapian_fnv1a_update(uint64_t hash, const char *s)
{
    while (s != NULL && *s != '\0') {
        hash ^= (unsigned char) * s++;
        hash *= 1099511628211ULL;
    }

    return hash;
}

/*!
 * @brief Tell whether an ID can name a Xapian database directory as it is
 *
 * The ID needs 1 to SL_XAPIAN_DB_ID_MAX bytes that sl_xapian_db_id_char_safe
 * accepts, and "." and ".." fail.
 *
 * @param[in] id  candidate ID, or NULL
 * @returns true for a safe ID
 */
static bool sl_xapian_db_id_safe(const char *id)
{
    size_t len;

    if (id == NULL || id[0] == '\0') {
        return false;
    }

    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) {
        return false;
    }

    len = strnlen(id, SL_XAPIAN_DB_ID_MAX + 1);

    if (len > SL_XAPIAN_DB_ID_MAX) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        if (!sl_xapian_db_id_char_safe((unsigned char)id[i])) {
            return false;
        }
    }

    return true;
}

/*!
 * @brief Hash an unsafe ID and the volume path into a 64-bit FNV-1a value
 *
 * A 0xff byte separates the ID from the path.
 *
 * @param[in] vol  volume, or NULL
 * @param[in] id   ID
 * @returns the hash
 */
static uint64_t sl_xapian_db_id_hash(const struct vol *vol, const char *id)
{
    uint64_t hash = 1469598103934665603ULL;
    hash = sl_xapian_fnv1a_update(hash, id);
    hash = sl_xapian_fnv1a_update(hash, "\xff");
    return sl_xapian_fnv1a_update(hash, vol ? vol->v_path : NULL);
}

/*!
 * @brief Return the path of the Xapian database of a volume under the Spotlight
 * state directory
 *
 * The directory takes the volume UUID as its name, or the local name without
 * one, or "unknown" without either. A name that sl_xapian_db_id_safe refuses
 * becomes unsafe- and the hex of sl_xapian_db_id_hash.
 *
 * @param[in] mem_ctx  talloc context for the path
 * @param[in] vol      volume
 * @returns the path, or NULL when talloc fails
 */
static char *sl_xapian_db_path(TALLOC_CTX *mem_ctx, const struct vol *vol)
{
    const char *uuid = vol->v_uuid && vol->v_uuid[0] != '\0'
                       ? vol->v_uuid : vol->v_localname;
    char *db_id;

    if (uuid == NULL || uuid[0] == '\0') {
        uuid = "unknown";
    }

    if (sl_xapian_db_id_safe(uuid)) {
        db_id = talloc_strdup(mem_ctx, uuid);
    } else {
        db_id = talloc_asprintf(mem_ctx, "unsafe-%016" PRIx64,
                                sl_xapian_db_id_hash(vol, uuid));
    }

    if (db_id == NULL) {
        return NULL;
    }

    return talloc_asprintf(mem_ctx, _PATH_STATEDIR "spotlight/xapian/%s", db_id);
}

/*!
 * @brief Return the volume UUID that the index metadata records, or the local
 * name without one
 *
 * @param[in] vol  volume, or NULL
 * @returns the UUID, the local name, or ""
 */
static const char *sl_xapian_volume_uuid(const struct vol *vol)
{
    if (vol == NULL) {
        return "";
    }

    if (vol->v_uuid != NULL && vol->v_uuid[0] != '\0') {
        return vol->v_uuid;
    }

    if (vol->v_localname != NULL && vol->v_localname[0] != '\0') {
        return vol->v_localname;
    }

    return "";
}

/*!
 * @brief Make sure the Xapian index of the query volume is ready, once per
 * process
 *
 * The call prepares the state directories and checks the index metadata
 * against the volume path and UUID. An index that is not ready, or whose
 * check fails, goes through sl_xapian_reconcile. Either way the volume then
 * joins the seeded list.
 *
 * @param[in] slq      query with the volume
 * @param[in] db_path  path of the Xapian database
 * @returns 0, or -1 when the state directories, the reconcile, or an allocation
 *          fails
 */
static int sl_xapian_ensure_seeded(slq_t *slq, const char *db_path)
{
    char errbuf[512] = {0};
    const char *volume_uuid = sl_xapian_volume_uuid(slq->slq_vol);
    int ready;

    if (sl_xapian_seeded(slq->slq_vol)) {
        return 0;
    }

    if (sl_xapian_state_dirs(SL_XAPIAN_STATE_ROOT, false,
                             slq->slq_vol->v_obj->options.netatalk_gid,
                             errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: state directory unusable: %s; the afpd master "
            "makes it when it starts or reloads, and logs why it does not",
            errbuf);
        return -1;
    }

    ready = sl_xapian_index_ready(db_path, slq->slq_vol->v_path, volume_uuid,
                                  errbuf, sizeof(errbuf));

    if (ready > 0) {
        if (sl_xapian_mark_seeded(slq->slq_vol) != 0) {
            LOG(log_error, logtype_sl, "xapian backend: out of memory");
            return -1;
        }

        return 0;
    }

    if (ready < 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: index metadata check failed for %s: %s",
            slq->slq_vol->v_path, errbuf);
    }

    LOG(log_info, logtype_sl,
        "xapian backend: reconciling index for volume %s",
        slq->slq_vol->v_path);

    if (sl_xapian_reconcile(db_path, slq->slq_vol->v_path, volume_uuid,
                            errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: reconcile failed for %s: %s",
            slq->slq_vol->v_path, errbuf);
        return -1;
    }

    if (sl_xapian_mark_seeded(slq->slq_vol) != 0) {
        LOG(log_error, logtype_sl, "xapian backend: out of memory");
        return -1;
    }

    return 0;
}

/*!
 * @brief Add up to SL_XAPIAN_PAGE_SIZE results from the candidate paths to the
 * result page
 *
 * The call skips a path out of scope, a stale or unreadable file, a file
 * without a CNID, and a CNID outside the client filter. A CNID reset during a
 * lookup marks the volume reset and fails the query. Candidates left after a
 * full page set SLQ_STATE_FULL, and none left set SLQ_STATE_DONE.
 *
 * @param[in,out] slq  query with the result page and the candidate paths
 * @returns 0, or -1 on error
 */
static int sl_xapian_fill_results(slq_t *slq)
{
    EC_INIT;
    struct sl_xapian_query *xsq = slq->slq_backend_private;
    int page_count = 0;

    if (slq->query_results == NULL) {
        LOG(log_error, logtype_sl, "xapian backend: no result handle");
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    if (xsq == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    while (xsq->pos < xsq->count && page_count < SL_XAPIAN_PAGE_SIZE) {
        const char *path = xsq->paths[xsq->pos++];
        struct stat sb;
        cnid_t did, id;
        uint64_t uint64var;
        bool ok;

        if (!sl_path_in_scope(path, slq->slq_scope)) {
            continue;
        }

        if (stat(path, &sb) != 0) {
            LOG(log_debug, logtype_sl,
                "xapian backend: skipping stale result: %s", path);
            continue;
        }

        if (access(path, R_OK) != 0) {
            LOG(log_debug, logtype_sl,
                "xapian backend: access denied: %s", path);
            continue;
        }

        id = cnid_for_path(slq->slq_vol->v_cdb, slq->slq_vol->v_path, path, &did);

        if (id == CNID_INVALID) {
            if (CNID_ERRNO() == CNID_ERR_RESET) {
                /* The lookup emptied the table: CNIDs every session holds
                 * will name other files as it refills. Not a missing result. */
                LOG(log_error, logtype_sl,
                    "xapian backend: CNID table for volume '%s' was reset "
                    "during search", slq->slq_vol->v_path);
                cnid_volume_reset(slq->slq_vol);
                /* Breaking would report the pre-wipe rows as a successful,
                 * resumable result set, every CNID in it recycled */
                slq->slq_state = SLQ_STATE_ERROR;
                EC_FAIL;
            }

            LOG(log_debug, logtype_sl,
                "xapian backend: no CNID for result: %s", path);
            continue;
        }

        uint64var = ntohl(id);

        if (slq->slq_cnids) {
            ok = bsearch(&uint64var, slq->slq_cnids, slq->slq_cnids_num,
                         sizeof(uint64_t), cnid_comp_fn);

            if (!ok) {
                continue;
            }
        }

        dalloc_add_copy(slq->query_results->cnids->ca_cnids,
                        &uint64var, uint64_t);
        ok = add_filemeta(slq->slq_reqinfo, slq->query_results->fm_array,
                          path, &sb);

        if (!ok) {
            LOG(log_error, logtype_sl, "xapian backend: add_filemeta error");
            slq->slq_state = SLQ_STATE_ERROR;
            EC_FAIL;
        }

        slq->query_results->num_results++;
        page_count++;
    }

    slq->slq_state = xsq->pos < xsq->count ? SLQ_STATE_FULL : SLQ_STATE_DONE;
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Start the Xapian backend, which only logs once per process
 *
 * @param[in] obj  AFP object, unused
 * @returns 0
 */
static int sl_xapian_init(AFPObj *obj _U_)
{
    static bool initialized;

    if (initialized) {
        return 0;
    }

    LOG(log_info, logtype_sl, "Initializing xapian backend");
    initialized = true;
    return 0;
}

/*!
 * @brief Stop the Xapian backend and empty the seeded list
 *
 * @param[in] obj  AFP object, unused
 */
static void sl_xapian_close(AFPObj *obj _U_)
{
    struct sl_xapian_seeded *p = seeded_volumes;

    while (p != NULL) {
        struct sl_xapian_seeded *next = p->next;
        free(p->volpath);
        free(p);
        p = next;
    }

    seeded_volumes = NULL;
}

/*!
 * @brief Run a Spotlight query on the Xapian index of the volume
 *
 * The call seeds the index first when this process has not. The search
 * returns candidate paths up to the result limit, and a truncated result logs
 * a hint to raise the spotlight results limit. The first page fills at once.
 *
 * @param[in,out] slq  query
 * @returns 0, or -1 on error
 */
static int sl_xapian_open_query(slq_t *slq)
{
    EC_INIT;
    struct sl_xapian_query *xsq;
    const char *db_path = NULL;
    char errbuf[512] = {0};
    size_t limit;
    int more = 0;
    xsq = talloc_zero(slq, struct sl_xapian_query);

    if (xsq == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    slq->slq_backend_private = xsq;
    db_path = sl_xapian_db_path(slq, slq->slq_vol);

    if (db_path == NULL) {
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    EC_ZERO(sl_xapian_ensure_seeded(slq, db_path));
    /* 0 = unlimited, handled in the wrapper */
    limit = slq->slq_result_limit;

    if (sl_xapian_query(db_path, slq->slq_scope, slq->slq_qstring,
                        0, limit, &xsq->paths, &xsq->count, &more,
                        errbuf, sizeof(errbuf)) != 0) {
        LOG(log_error, logtype_sl,
            "xapian backend: query failed: %s", errbuf);
        slq->slq_state = SLQ_STATE_ERROR;
        EC_FAIL;
    }

    LOG(log_debug, logtype_sl,
        "xapian backend: query returned %zu candidate result(s)%s",
        xsq->count, more ? " (truncated)" : "");

    if (more) {
        LOG(log_info, logtype_sl,
            "xapian backend: query truncated at %zu candidate result(s); "
            "raise 'spotlight results limit' (0 removes the limit)",
            xsq->count);
    }

    EC_ZERO(sl_xapian_fill_results(slq));
EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Fill the next result page of a Xapian query
 *
 * A page that holds results already goes out first, since open_query fills
 * the first one. A finished query adds nothing.
 *
 * @param[in,out] slq  query
 * @returns 0, or -1 without a result set or when the fill fails
 */
static int sl_xapian_fetch_results(slq_t *slq)
{
    if (slq->query_results == NULL) {
        LOG(log_error, logtype_sl, "xapian backend: no result handle");
        slq->slq_state = SLQ_STATE_ERROR;
        return -1;
    }

    if (slq->query_results->num_results > 0 || slq->slq_state == SLQ_STATE_DONE) {
        return 0;
    }

    return sl_xapian_fill_results(slq);
}

/*!
 * @brief Free the candidate paths and the backend state of a Xapian query
 *
 * @param[in,out] slq  query
 */
static void sl_xapian_close_query(slq_t *slq)
{
    struct sl_xapian_query *xsq = slq->slq_backend_private;

    if (xsq != NULL) {
        sl_xapian_free_paths(xsq->paths, xsq->count);
        xsq->paths = NULL;
        xsq->count = 0;
        talloc_free(xsq);
        slq->slq_backend_private = NULL;
    }
}

/*!
 * @brief Apply a file system change of a volume to its Xapian index
 *
 * Creates and modifications upsert the path, and a file delete drops it. A
 * directory delete drops every path under it. A file move drops the old path
 * and upserts the new one, and a directory move reindexes the subtree. A
 * failed update marks the index dirty and drops the volume from the seeded
 * list, so the next query reconciles the index.
 *
 * @param[in] obj      AFP object, unused
 * @param[in] vol      volume
 * @param[in] event    SL_INDEX_* change
 * @param[in] path     new path
 * @param[in] oldpath  old path of a move, or NULL
 * @returns 0, or -1 when the update fails
 */
static int sl_xapian_index_event(const AFPObj *obj _U_,
                                 const struct vol *vol,
                                 sl_index_event_t event,
                                 const char *path,
                                 const char *oldpath)
{
    TALLOC_CTX *tmp = talloc_new(NULL);
    const char *db_path;
    char errbuf[512] = {0};
    int ret = 0;

    if (tmp == NULL) {
        return -1;
    }

    db_path = sl_xapian_db_path(tmp, vol);

    if (db_path == NULL) {
        talloc_free(tmp);
        return -1;
    }

    if (sl_xapian_state_dirs(SL_XAPIAN_STATE_ROOT, false,
                             vol->v_obj->options.netatalk_gid, errbuf,
                             sizeof(errbuf)) != 0) {
        LOG(log_warning, logtype_sl,
            "xapian backend: state directory unusable: %s", errbuf);
        talloc_free(tmp);
        return -1;
    }

    switch (event) {
    case SL_INDEX_FILE_CREATE:
    case SL_INDEX_DIR_CREATE:
    case SL_INDEX_FILE_MODIFY:
        ret = sl_xapian_upsert_path(db_path, path, errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_FILE_DELETE:
        ret = sl_xapian_delete_path(db_path, path, errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_DIR_DELETE:
        ret = sl_xapian_delete_prefix(db_path, path, errbuf, sizeof(errbuf));
        break;

    case SL_INDEX_FILE_MOVE:
        ret = sl_xapian_delete_path(db_path, oldpath, errbuf, sizeof(errbuf));

        if (ret == 0) {
            ret = sl_xapian_upsert_path(db_path, path, errbuf, sizeof(errbuf));
        }

        break;

    case SL_INDEX_DIR_MOVE:
        ret = sl_xapian_reindex_subtree(db_path, vol->v_path, path, oldpath,
                                        errbuf, sizeof(errbuf));
        break;
    }

    if (ret != 0) {
        char dirty_errbuf[512] = {0};
        sl_xapian_unmark_seeded(vol);

        if (sl_xapian_mark_dirty(db_path, dirty_errbuf,
                                 sizeof(dirty_errbuf)) != 0) {
            LOG(log_warning, logtype_sl,
                "xapian backend: failed to mark index dirty for %s: %s",
                vol->v_path, dirty_errbuf);
        }

        LOG(log_warning, logtype_sl,
            "xapian backend: incremental index update failed for %s: %s",
            path ? path : "(null)", errbuf);
    }

    talloc_free(tmp);
    return ret;
}

const sl_backend_ops sl_xapian_ops = {
    .sbo_name          = "xapian",
    .sbo_init          = sl_xapian_init,
    .sbo_close         = sl_xapian_close,
    .sbo_open_query    = sl_xapian_open_query,
    .sbo_fetch_results = sl_xapian_fetch_results,
    .sbo_close_query   = sl_xapian_close_query,
    .sbo_index_event   = sl_xapian_index_event,
};
