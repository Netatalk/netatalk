/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
 * Copyright (C) 2025-2026 Andy Lemin (andylemin)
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

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <bstrlib.h>

#include <atalk/cnid.h>
#include <atalk/directory.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/queue.h>
#include <atalk/server_ipc.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "ad_cache.h"
#include "dircache.h"
#include "directory.h"
#include "pfd_cache.h"
#include "hash.h"
#include "idle_worker.h"


/*!
 * @file
 * @brief Directory Cache
 *
 * Cache files and directories in a LRU cache.
 *
 * The directory cache caches directories and files(!). The main reason for having the cache
 * is avoiding recursive walks up the path, querying the CNID database each time, when
 * we have to calculate the location of e.g. directory with CNID 30, which is located in a dir with
 * CNID 25, next CNID 20 and then CNID 2 (the volume root as per AFP spec).
 * If all these dirs where in the cache, each database look up can be avoided. Additionally there's
 * the element "fullpath" in struct dir, which is used to avoid the recursion in any case. Wheneveer
 * a struct dir is initialized, the fullpath to the directory is stored there.
 *
 * In order to speed up the CNID query for files too, which e.g. happens when a directory is enumerated,
 * files are stored too in the dircache. In order to differentiate between files and dirs, we set
 * the flag DIRF_ISFILE in struct dir.d_flags for files.
 *
 * The most frequent codepatch that leads to caching is directory enumeration (cf enumerate.c):
 * - if a element is a directory:
 *    1. the cache is searched by dircache_search_by_name()
 *    2. if it wasn't found a new struct dir is created and cached both from within dir_add()
 * - for files the caching happens a little bit down the call chain:
 *    3. first getfilparams() is called, which calls
 *    4. getmetadata() where the cache is searched with dircache_search_by_name()
 *    5. if the element is not found
 *    6. get_id() queries the CNID from the database
 *    7. then a struct dir is initialized via dir_new() (note the fullpath arg is NULL)
 *    8. finally added to the cache with dircache_add()
 * (2) of course does contain the steps 6,7 and 8.
 *
 * The dircache is a LRU cache, whenever it fills up we call dircache_evict internally which removes
 * DIRCACHE_FREE_QUANTUM elements from the cache.
 *
 * There is only one cache for all volumes, so of course we use the volume id in hashing calculations.
 *
 * In order to avoid cache poisoning, we store the cached entries st_ctime from stat in
 * struct dir.ctime_dircache. Later when we search the cache we compare the stored
 * value with the result of a fresh stat. If the times differ, we remove the cached
 * entry and return "no entry found in cache".
 * A elements ctime changes when
 *   1. the element is renamed
 *      (we lose the cached entry here, but it will expire when the cache fills)
 *   2. its a directory and an object has been created therein
 *   3. the element is deleted and recreated under the same name
 * Using ctime leads to cache eviction in case 2) where it wouldn't be necessary, because
 * the dir itself (name, CNID, ...) hasn't changed, but there's no other way.
 *
 * Indexes
 * =======
 *
 * The maximum dircache size resolves from the requested size: unset or
 * below MIN_DIRCACHE_SIZE uses DEFAULT_DIRCACHE_SIZE, in-range values
 * round up to the next power of two, larger requests clamp to
 * MAX_DIRCACHE_SIZE. It is a hashtable which we use to store "struct
 * dir"s in. If the cache gets full, oldest entries are evicted in
 * chunks of DIRCACHE_FREE_QUANTUM.
 *
 * We have/need two indexes:
 * - a DID/name index on the main dircache, another hashtable
 * - a queue index on the dircache, for evicting the oldest entries
 *
 * Debugging
 * =========
 *
 * Sending SIGINT to a afpd child causes it to dump the dircache to a file "/tmp/dircache.PID".
 */

/********************************************************
 * Local funcs and variables
 ********************************************************/

/*****************************
 *       the dircache        */

static hash_t       *dircache;
static unsigned int dircache_maxsize;

/* Cached entries per volume id, maintained in dircache_add()/dircache_remove(),
 * so closing a volume with nothing cached costs one read, not a table scan */
static uint32_t     vid_entry_count[UINT16_MAX + 1];

/*!
 * @brief First node of one chain of a hash table
 *
 * The deferred child scans walk the dircache one chain at a time with it.
 *
 * @param[in] hash   hash table
 * @param[in] chain  chain index
 * @returns the first node, or NULL for an empty chain or an index out of range
 */
static inline hnode_t *hash_chain_head(hash_t *hash, hashcount_t chain)
{
    return (chain < hash->hash_nchains) ? hash->hash_table[chain] : NULL;
}

/* Deferred cleanup queue — accessed by idle worker.
 * THREADING: main thread enqueues at the tail; the worker consumes LIFO
 * from the tail and compacts dead slots from both ends.
 * Never concurrent — temporal separation enforced by iw_grant/iw_revoke.
 * Plain int is correct; seq_cst fences on iw_can_work/iw_is_working ensure
 * visibility. */
struct deferred_cleanup {
    char *parent_path;
    size_t parent_len;
    uint16_t v_vid;             /* Volume ID via getvolbyvid() */
    hashcount_t chain_idx;      /* resumable scan progress */
    unsigned int seq;           /* enqueue order, for covered-cancellation */
    unsigned int depth;         /* number of '/' in parent_path */
};

/* Monotonic enqueue counter (main thread writes, worker reads — never
 * concurrent per the iw_can_work/iw_is_working temporal contract) */
static unsigned int deferred_seq = 0;

/* Sequence number the currently-scanning job started at; memoized on
 * completion so jobs enqueued before the scan can be dropped when popped */
static unsigned int deferred_scan_started_seq = 0;

/* Ring index of the job currently being scanned, -1 = none */
static int deferred_active = -1;

/* Depth watermarks over jobs enqueued since the ring last drained
 * (killed jobs do not narrow them — errs toward skipping a batch, never
 * toward a wrong one). Equal watermarks prove no such job can be a
 * strict '/'-boundary descendant of another (a descendant has strictly
 * more slashes), enabling the merged flat batch scan. */
static unsigned int deferred_depth_min = 0;
static unsigned int deferred_depth_max = 0;

/* Covering-scan memo: byte path of the most recently completed single-job
 * scan and the seq that scan started at. Jobs popped later that were
 * enqueued before that scan and sit at or strictly below the memoized
 * path are already purged — dropped in O(1) without their own scan.
 * All comparisons are raw byte memcmp with stored lengths. */
static char *deferred_cover_path = NULL;
static size_t deferred_cover_len = 0;
static uint16_t deferred_cover_vid = 0;
static unsigned int deferred_cover_seq = 0;

/* Flat batch scan: when every pending job sits at one depth, a single
 * full-table scan serves them all — each entry's unique candidate
 * ancestor is its path truncated at the (depth+1)-th slash, matched
 * against the sorted member paths. */
static int deferred_batch_active = 0;
static unsigned int deferred_batch_seq = 0;
static unsigned int deferred_batch_depth = 0;
static hashcount_t deferred_batch_chain_idx = 0;
static int deferred_batch_n = 0;

/* Max deferred/queued entries before fallback to synchronous cleaning */
#define MAX_DEFERRED_CLEANUPS 5120

static struct deferred_cleanup deferred_queue[MAX_DEFERRED_CLEANUPS];
/* Sorted (vid, path-bytes) member index for the flat batch scan */
static int deferred_batch_idx[MAX_DEFERRED_CLEANUPS];
static int deferred_head = 0;
static int deferred_tail = 0;
static int deferred_count = 0;

/*! Peak cached entries reached this session (shared by LRU and ARC) */
static unsigned long queue_count_max = 0;

/* Counter for probabilistic validation - thread-safe with compiler builtins */
static volatile uint64_t validation_counter = 0;

static struct dircache_stat {
    unsigned long long lookups;
    /*! Hits in T1/T2 (cached data, instant return) */
    unsigned long long hits;
    /*! Hits in B1/B2 (ghost entries, instant return in our impl) */
    unsigned long long ghost_hits;
    /*! True misses (not in any ARC list) */
    unsigned long long misses;
    unsigned long long added;
    unsigned long long removed;
    unsigned long long expunged;
    unsigned long long evicted;
    /*! entries that failed when used */
    unsigned long long invalid_on_use;
    /*! deferred jobs cancelled as covered by a completed ancestor scan */
    unsigned long long covered_cancelled;
} dircache_stat;

/* Tier 2: Resource Fork data cache statistics.
 * Non-static: accessed from fork.c and ad_cache.c. */
unsigned long long rfork_stat_lookups = 0;
unsigned long long rfork_stat_hits = 0;
unsigned long long rfork_stat_misses = 0;
unsigned long long rfork_stat_added = 0;
unsigned long long rfork_stat_evicted = 0;
unsigned long long rfork_stat_invalidated = 0;
size_t rfork_stat_used_max = 0;

/* Tier 2: Resource Fork data cache — budget management and rfork LRU.
 * Non-static: accessed from ad_cache.c (rfork_cache_store_from_fd, etc.).
 * Process-safe: netatalk uses fork-per-connection — each child has its own
 * address space and dircache. No locking needed. */
/* Current total bytes in rfork cache */
size_t rfork_cache_used = 0;
/* Configurable limit (bytes), 0 = disabled */
size_t rfork_cache_budget = 0;
/* Per-entry limit (bytes), 0 = disabled */
size_t rfork_max_entry_size = 0;
/* Entries currently in rfork LRU list */
unsigned int rfork_lru_count = 0;
/* Dedicated LRU list for rfork cache entries */
q_t *rfork_lru = NULL;

/*! Cache hint processing statistics — logged by log_dircache_stat() */
static struct {
    unsigned long long hints_received;   /*!< Total hints read from pipe */
    unsigned long long hints_acted_on;   /*!< Hints that matched a local cache entry */
    unsigned long long hints_no_match;   /*!< Hints for entries not in local cache (zero cost) */
} cache_hint_stat;

/********************************************************
 * ARC (Adaptive Replacement Cache) Implementation
 * Based on: Megiddo & Modha, IBM 2004
 * "Outperforming LRU with an Adaptive Replacement Cache Algorithm"
 * https://theory.stanford.edu/~megiddo/pdf/IEEE_COMPUTER_0404.pdf
 ********************************************************/

/*! ARC list location for cache entries */
typedef enum {
    ARC_NONE = 0,   /*!< Not in any ARC list (matches calloc() zero init) */
    ARC_T1,         /*!< Recent entries */
    ARC_T2,         /*!< Frequent entries */
    ARC_B1,         /*!< Ghost entries evicted from T1 */
    ARC_B2          /*!< Ghost entries evicted from T2 */
} arc_list_t;

/*
 * NOTE: ARC Ghost entries in this implementation use full struct dir with
 * DIRF_ARC_GHOST flag set. This keeps them in the hash tables for O(1)
 * lookup while marking them as not-fully-cached. The ghost retains ALL
 * data (d_did, d_vid, d_pdid, d_u_name, d_fullpath) which allows instant
 * return and promotion back to T2 while still allowing the ARC to learn.
 *
 * This differs from the IBM paper's lightweight ghost (metadata only)
 * but is appropriate for Netatalk where entries are relatively small
 * and the hash tables already exist.
 */

/*! ARC cache state */
static struct {
    /* Configuration */
    int enabled;           /*!< 0 = LRU mode, 1 = ARC mode */

    /* The four ARC lists (using existing queue.h) */
    q_t *t1;               /*!< Recent entries (cached) */
    q_t *t2;               /*!< Frequent entries (cached) */
    q_t *b1;               /*!< Ghost entries from T1 (full struct dir with DIRF_ARC_GHOST) */
    q_t *b2;               /*!< Ghost entries from T2 (full struct dir with DIRF_ARC_GHOST) */

    /* List sizes (maintained explicitly for O(1) access) */
    size_t t1_size;
    size_t t2_size;
    size_t b1_size;
    size_t b2_size;

    /* Adaptation parameter (0 ≤ p ≤ c) */
    size_t p;              /*!< Target size for T1 */
    size_t c;              /*!< Total cache size */

    /* Statistics */
    struct {
        uint64_t hits_t1;         /*!< Hits in T1 */
        uint64_t hits_t2;         /*!< Hits in T2 */
        uint64_t ghost_hits_b1;   /*!< Ghost hits in B1 */
        uint64_t ghost_hits_b2;   /*!< Ghost hits in B2 */
        uint64_t adaptations;     /*!< Number of p adjustments */
        uint64_t evictions_t1;    /*!< Evictions from T1 */
        uint64_t evictions_t2;    /*!< Evictions from T2 */
        uint64_t promotions_t1_to_t2;  /*!< Promotions from T1 to T2 */
        size_t p_min, p_max;      /*!< Min/max p values seen */
        uint64_t p_increases;     /*!< Times p increased */
        uint64_t p_decreases;     /*!< Times p decreased */
    } stats;
} arc_cache = {
    .enabled = 0,  /* Default to LRU mode */
    .t1 = NULL, .t2 = NULL, .b1 = NULL, .b2 = NULL,
    .t1_size = 0, .t2_size = 0, .b1_size = 0, .b2_size = 0,
    .p = 0, .c = 0,
    .stats = {0}
};

/*
 * NOTE: Ghost entries in B1/B2 are stored as full struct dir with DIRF_ARC_GHOST
 * flag set. This allows O(1) hash table lookup and instant promotion back to T2.
 * No separate ghost_entry_t type or pool is needed.
 */

/* Ghost mid-promotion: arc_replace() can trim the very list it is leaving */
static const struct dir *arc_promoting_ghost = NULL;

/*!
 * @brief FNV-1a hash of the volume ID and directory ID of a dircache entry
 *
 * @param[in] key  struct dir whose d_vid and d_did to hash
 * @returns the hash value
 */
static inline hash_val_t hash_vid_did(const void *key)
{
    const struct dir *k = (const struct dir *)key;
    hash_val_t hash = 2166136261;
    hash ^= k->d_vid >> 8;
    hash *= 16777619;
    hash ^= k->d_vid;
    hash *= 16777619;
    hash ^= k->d_did >> 24;
    hash *= 16777619;
    hash ^= (k->d_did >> 16) & 0xff;
    hash *= 16777619;
    hash ^= (k->d_did >> 8) & 0xff;
    hash *= 16777619;
    hash ^= (k->d_did >> 0) & 0xff;
    hash *= 16777619;
    return hash;
}

/*!
 * @brief Compare two dircache keys by volume ID and directory ID
 *
 * @param[in] key1  first struct dir
 * @param[in] key2  second struct dir
 * @returns 0 when both keys carry the same d_vid and d_did, 1 otherwise
 */
static inline int hash_comp_vid_did(const void *key1, const void *key2)
{
    const struct dir *k1 = key1;
    const struct dir *k2 = key2;
    return !(k1->d_did == k2->d_did && k1->d_vid == k2->d_vid);
}

/********************************************************
 * ARC Core Algorithm Functions
 ********************************************************/

/*!
 * @brief Initialize ARC cache structures
 *
 * @param[in] cache_size  Total cache size (c)
 * @returns 0 on success, -1 on error
 */
static int arc_init(size_t cache_size)
{
    /* Initialize the four queues */
    arc_cache.t1 = queue_init();
    arc_cache.t2 = queue_init();
    arc_cache.b1 = queue_init();
    arc_cache.b2 = queue_init();

    if (!arc_cache.t1 || !arc_cache.t2 || !arc_cache.b1 || !arc_cache.b2) {
        LOG(log_error, logtype_afpd, "arc_init: failed to initialize queues");
        return -1;
    }

    /* Initialize sizes */
    arc_cache.c = cache_size;
    arc_cache.p = 0;  /* Start with no preference (will adapt) */
    arc_cache.t1_size = 0;
    arc_cache.t2_size = 0;
    arc_cache.b1_size = 0;
    arc_cache.b2_size = 0;
    /* No separate ghost pool needed - ghosts are full struct dir with DIRF_ARC_GHOST flag */
    /* Initialize statistics */
    memset(&arc_cache.stats, 0, sizeof(arc_cache.stats));
    arc_cache.stats.p_min = cache_size;  /* Will track minimum */
    arc_cache.stats.p_max = 0;            /* Will track maximum */
    arc_cache.enabled = 1;
    return 0;
}

/*!
 * @brief Destroy ARC cache structures
 */
static void arc_destroy(void)
{
    if (!arc_cache.enabled) {
        return;
    }

    /* Destroy queues
     * T1/T2: don't free data, hash table cleanup handles it
     * B1/B2: ghosts are full struct dir, also freed via hash table cleanup
     */
    if (arc_cache.t1) {
        queue_destroy(arc_cache.t1, NULL);
    }

    if (arc_cache.t2) {
        queue_destroy(arc_cache.t2, NULL);
    }

    if (arc_cache.b1) {
        queue_destroy(arc_cache.b1, NULL);
    }

    if (arc_cache.b2) {
        queue_destroy(arc_cache.b2, NULL);
    }

    /* Reset state */
    arc_cache.enabled = 0;
    arc_cache.t1 = arc_cache.t2 = arc_cache.b1 = arc_cache.b2 = NULL;
    arc_cache.t1_size = arc_cache.t2_size = 0;
    arc_cache.b1_size = arc_cache.b2_size = 0;
    arc_cache.p = arc_cache.c = 0;
    LOG(log_debug, logtype_afpd, "ARC cache destroyed");
}

/*!
 * @brief Verify ARC invariants (debug mode)
 *
 * Checks that ARC list sizes satisfy all constraints from the paper.
 * Called after each operation in debug builds.
 */
static void arc_verify_invariants(void)
{
#ifdef DEBUG
    AFP_ASSERT(arc_cache.enabled);
    /* A ghost mid-promotion is not trimmed, so B1+B2 may sit one over c */
    size_t slack = arc_promoting_ghost ? 1 : 0;
    /* Invariant 1: Total cached entries = c */
    AFP_ASSERT(arc_cache.t1_size + arc_cache.t2_size <= arc_cache.c);
    /* Invariant 2: Total ghost entries ≤ c */
    AFP_ASSERT(arc_cache.b1_size + arc_cache.b2_size <= arc_cache.c + slack);
    /* Invariant 3: p within bounds */
    AFP_ASSERT(arc_cache.p <= arc_cache.c);
    /* Invariant 4: cached entries plus ghosts ≤ 2c */
    size_t l1 = arc_cache.t1_size + arc_cache.b1_size;
    size_t l2 = arc_cache.t2_size + arc_cache.b2_size;
    AFP_ASSERT(l1 + l2 <= 2 * arc_cache.c + slack);

    /* Once the dircache is full, maintain exact sizes */
    if (slack == 0 && l1 + l2 == 2 * arc_cache.c) {
        AFP_ASSERT(arc_cache.t1_size + arc_cache.t2_size == arc_cache.c);
        AFP_ASSERT(arc_cache.b1_size + arc_cache.b2_size == arc_cache.c);
    }

#endif
}

static void dircache_defer_free(struct dir *dir);

/*!
 * @brief Release every cache entry belonging to a closing volume
 *
 * Nothing else reclaims by volume, so entries left behind are found as valid
 * when the vid is reused. DIRCACHE_NOSHRINK keeps the scan valid: each entry
 * deletes only its own just-returned node and the table never rehashes
 * mid-scan.
 *
 * Nothing is exempt: closevol() frees v_root next, so an entry kept back
 * would outlive its volume under a reusable vid. A curdir still inside the
 * volume is dropped to rootParent rather than left cached.
 *
 * @param[in] vol  Volume being closed (required)
 */
void dircache_purge_vol(const struct vol *vol)
{
    unsigned int removed = 0;
    hscan_t scan;
    hnode_t *node;

    if (dircache == NULL || vol == NULL) {
        return;
    }

    const uint16_t vid = vol->v_vid;
    uint32_t remaining = vid_entry_count[vid];

    if (remaining == 0) {
        return;
    }

    hash_scan_begin(&scan, dircache);

    while (remaining > 0 && (node = hash_scan_next(&scan)) != NULL) {
        struct dir *e = hnode_get(node);

        if (e == NULL || e->d_vid != vid) {
            continue;
        }

        remaining--;

        /* v_root is freed next, so it cannot serve as the fallback */
        if (e == curdir) {
            curdir = &rootParent;
        }

        dircache_remove(vol, e, DIRCACHE_ALL | DIRCACHE_NOSHRINK);
        /* Deferred: callers hold entries across a close */
        dircache_defer_free(e);
        removed++;
    }

    LOG(removed ? log_info : log_debug, logtype_afpd,
        "dircache_purge_vol: vid:%u released %u entries", vid, removed);
}

/*!
 * @brief Queue a dircache entry that left every index for a later free
 *
 * The caller first removes the entry from both hash indexes and every ARC and
 * LRU queue. The entry gets CNID_INVALID as its DID, so pointers that this
 * request handed out earlier stay valid and their holders see the entry as
 * stale. ARC ghost eviction can reach entries returned during the same
 * request, so an immediate free could leave a dangling pointer.
 * dir_free_invalid_q frees the queue at the end of every AFP request, and the
 * idle worker drains it while afpd waits in poll. When enqueue cannot allocate
 * a queue node, the entry leaks, as in dir_remove.
 *
 * @param[in,out] dir  entry to retire
 */
static void dircache_defer_free(struct dir *dir)
{
    dir->d_did = CNID_INVALID;

    if (enqueue(invalid_dircache_entries, dir) == NULL) {
        LOG(log_error, logtype_afpd,
            "dircache_defer_free: enqueue failed (OOM), entry leaked");
        return;
    }

    iw_note_work();
}

/*!
 * @brief Pick the ghost to release from a list at capacity
 *
 * LRU first, skipping the excluded entry; a single-node list is both MRU and
 * LRU, so MRU ordering alone cannot exclude it.
 *
 * @param[in] q     Ghost queue (B1 or B2)
 * @param[in] skip  Entry that must not be selected (ghost mid-promotion),
 *                  or NULL
 *
 * @returns node to release, or NULL to leave the list alone
 */
qnode_t *arc_ghost_trim_candidate(q_t *q, const struct dir *skip)
{
    if (q == NULL || q->next == q) {
        return NULL;
    }

    qnode_t *node = q->next;

    if ((const struct dir *)node->data == skip) {
        node = node->next;
    }

    if (node == q || node->data == NULL) {
        return NULL;
    }

    return node;
}

/*!
 * @brief Ensure the ghost lists have room for one more entry
 *
 * Maintains the ARC invariant: B1 + B2 ≤ c
 *
 * Called before operations that will add a ghost entry to B1 or B2.
 * If the ghost lists are at or over capacity, deletes the LRU ghost
 * from the specified target list to make room.
 *
 * This handles the edge case where entries are removed from the cache
 * via dircache_remove() (bypassing ghost lists), causing the ghost
 * lists to stay at capacity while the cache shrinks.
 *
 * A ghost mid-promotion is skipped, leaving the ghost lists one over
 * capacity until that promotion moves it out.
 *
 * @param[in] target_list  Which ghost list will receive new entry (ARC_B1 or ARC_B2)
 */
static void arc_ensure_ghost_capacity(arc_list_t target_list)
{
    AFP_ASSERT(target_list == ARC_B1 || target_list == ARC_B2);

    /* Quick exit: already have room */
    if ((arc_cache.b1_size + arc_cache.b2_size) < arc_cache.c) {
        return;
    }

    /* Ghost lists at or over capacity - must delete LRU from target list
     * to maintain invariant B1+B2 <= c */
    q_t *target_queue = (target_list == ARC_B1) ? arc_cache.b1 : arc_cache.b2;
    size_t *target_size = (target_list == ARC_B1) ? &arc_cache.b1_size :
                          &arc_cache.b2_size;
    qnode_t *victim_node = arc_ghost_trim_candidate(target_queue,
                                                    arc_promoting_ghost);

    if (victim_node == NULL) {
        return;
    }

    struct dir *ghost = (struct dir *)victim_node->data;

    queue_remove(victim_node);

    /* Guarded: a counter below the queue length would wrap to SIZE_MAX and
     * disable trimming for the rest of the session */
    if (*target_size > 0) {
        (*target_size)--;
    }

    ghost->qidx_node = NULL;
    LOG(log_debug, logtype_afpd,
        "arc_ensure_ghost_capacity: deleted %s ghost (did:%u) to maintain invariant (B1=%zu, B2=%zu)",
        target_list == ARC_B1 ? "B1" : "B2",
        ntohl(ghost->d_did),
        arc_cache.b1_size,
        arc_cache.b2_size);
    dircache_remove(NULL, ghost, DIRCACHE | DIDNAME_INDEX);
    dircache_defer_free(ghost);
}

/*!
 * @brief Find an evictable victim in a cache queue, skipping curdir
 *
 * Only searches T1 and T2 (the real cache queues).
 * B1/B2 are ghost lists with full data.
 *
 * Tries the LRU entry first; if it's curdir, tries the second-LRU.
 *
 * @param[in] queue      The ARC queue to search (T1 or T2)
 * @param[in] queue_size Number of entries in the queue
 * @return evictable dir entry, or NULL if queue is empty/only contains curdir
 */
static struct dir *arc_find_victim(q_t *queue, size_t queue_size)
{
    struct dir *victim;

    if (queue_size == 0 || queue->next == queue) {
        return NULL;
    }

    victim = (struct dir *)queue->next->data;

    if (!victim || !victim->qidx_node) {
        return NULL;
    }

    if (victim == curdir) {
        if (queue_size < 2 || queue->next->next == queue) {
            return NULL;
        }

        victim = (struct dir *)queue->next->next->data;

        if (!victim || !victim->qidx_node || victim == curdir) {
            return NULL;
        }
    }

    return victim;
}

/*!
 * @brief Evict a victim from a cache queue to the corresponding ghost list
 *
 * Moves victim's queue node from src to dst, sets ghost flag, and updates
 * all ARC size counters and stats.
 *
 * @param[in] victim    Directory entry to evict (must have valid qidx_node)
 * @param[in] src       Source cache queue (T1 or T2)
 * @param[in] dst       Destination ghost queue (B1 or B2)
 * @param[in] dst_list  ARC_B1 or ARC_B2 (determines which counters to update)
 * @param[in] fallback  true if this is a cross-queue fallback eviction (for logging)
 */
static void arc_evict_to_ghost(struct dir *victim, q_t *src, q_t *dst,
                               int dst_list, bool fallback)
{
    const char *src_name = (dst_list == ARC_B1) ? "T1" : "T2";
    const char *dst_name = (dst_list == ARC_B1) ? "B1" : "B2";
    arc_ensure_ghost_capacity(dst_list);

    if (queue_move_to_tail_of(src, dst, victim->qidx_node) == NULL) {
        LOG(log_error, logtype_afpd,
            "arc_replace: %s→%s migration failed", src_name, dst_name);
        AFP_PANIC("arc_replace ghost migration");
    }

    /* a ghost keeps its stat and metadata; a ghost hit is a miss for
     * the EA payload */
    ea_cache_free(victim);
    victim->d_flags |= DIRF_ARC_GHOST;
    victim->arc_list = (uint8_t)dst_list;

    if (dst_list == ARC_B1) {
        arc_cache.t1_size--;
        arc_cache.b1_size++;
        arc_cache.stats.evictions_t1++;
    } else {
        arc_cache.t2_size--;
        arc_cache.b2_size++;
        arc_cache.stats.evictions_t2++;
    }

    LOG(log_debug, logtype_afpd,
        "arc_replace: evicted from %s to %s (%sdid:%u)",
        src_name, dst_name, fallback ? "fallback, " : "",
        ntohl(victim->d_did));
}

/*!
 * @brief ARC REPLACE subroutine (from paper Figure 1)
 *
 * Evicts one entry from T1 or T2 and moves it to the corresponding ghost list (B1 or B2).
 * Decision based on:
 * - Current size of T1 relative to target p
 * - Whether the incoming request is in B2
 *
 * If the preferred queue only contains curdir (which must never be evicted),
 * falls back to the other queue. Returns -1 only when both queues are
 * exhausted, allowing the caller to proceed with a temporarily over-capacity
 * cache that self-heals on the next eviction cycle.
 *
 * From paper:
 * "if |T1| ≥ 1 and ((x ∈ B2 and |T1| = p) or |T1| > p):
 *      Move LRU of T1 to MRU of B1, remove from cache
 *  else:
 *      Move LRU of T2 to MRU of B2, remove from cache"
 *
 * @param[in] in_b2  1 if incoming request is in B2, 0 otherwise
 * @return 0 on successful eviction, -1 if no entry could be evicted
 */
static int arc_replace(int in_b2)
{
    struct dir *victim;
    int try_t1_first;
    /* Decide which list to evict from */
    try_t1_first = (arc_cache.t1_size >= 1 &&
                    ((in_b2 && arc_cache.t1_size == arc_cache.p) ||
                     (arc_cache.t1_size > arc_cache.p)));

    if (try_t1_first) {
        victim = arc_find_victim(arc_cache.t1, arc_cache.t1_size);

        if (victim) {
            arc_evict_to_ghost(victim, arc_cache.t1, arc_cache.b1,
                               ARC_B1, false);
        } else {
            /* T1 blocked by curdir or empty — fall back to T2 */
            victim = arc_find_victim(arc_cache.t2, arc_cache.t2_size);

            if (!victim) {
                LOG(log_warning, logtype_afpd,
                    "arc_replace: both queues blocked by curdir "
                    "(T1=%zu, T2=%zu, c=%zu)",
                    arc_cache.t1_size, arc_cache.t2_size, arc_cache.c);
                return -1;
            }

            arc_evict_to_ghost(victim, arc_cache.t2, arc_cache.b2,
                               ARC_B2, true);
        }
    } else {
        victim = arc_find_victim(arc_cache.t2, arc_cache.t2_size);

        if (victim) {
            arc_evict_to_ghost(victim, arc_cache.t2, arc_cache.b2,
                               ARC_B2, false);
        } else {
            /* T2 blocked by curdir or empty — fall back to T1 */
            victim = arc_find_victim(arc_cache.t1, arc_cache.t1_size);

            if (!victim) {
                LOG(log_warning, logtype_afpd,
                    "arc_replace: both queues blocked by curdir "
                    "(T1=%zu, T2=%zu, c=%zu)",
                    arc_cache.t1_size, arc_cache.t2_size, arc_cache.c);
                return -1;
            }

            arc_evict_to_ghost(victim, arc_cache.t1, arc_cache.b1,
                               ARC_B1, true);
        }
    }

    arc_verify_invariants();
    return 0;
}

/*!
 * @brief ARC Case I: Cache hit in T1 or T2
 *
 * From paper: "Move x to MRU of T2"
 *
 * Promotes entry from T1 to T2 (frequency list) on second+ access,
 * or moves within T2 if already frequent.
 *
 * @param[in] dir  Directory entry in T1 or T2
 */
static void arc_case_i(struct dir *dir)
{
    AFP_ASSERT(dir);
    int in_t1 = (dir->arc_list == ARC_T1);

    if (in_t1) {
        /* Hit in T1: promote to T2 (frequency list) */
        if (!dir->qidx_node) {
            LOG(log_error, logtype_afpd, "arc_case_i: NULL qidx_node in T1");
            return;
        }

        /* Move node from T1 to T2 without reallocation */
        if (queue_move_to_tail_of(arc_cache.t1, arc_cache.t2, dir->qidx_node) == NULL) {
            LOG(log_error, logtype_afpd, "arc_case_i: T1→T2 migration failed");
            AFP_PANIC("arc_case_i T1→T2 migration");
        }

        arc_cache.t1_size--;
        arc_cache.t2_size++;
        arc_cache.stats.hits_t1++;
        arc_cache.stats.promotions_t1_to_t2++;
        dir->arc_list = ARC_T2;  /* Update list membership */
        LOG(log_debug, logtype_afpd,
            "arc_case_i: promoted T1→T2 (did:%u)", ntohl(dir->d_did));
    } else {
        /* Hit in T2: move to MRU (tail) of T2 */
        if (!dir->qidx_node) {
            LOG(log_error, logtype_afpd, "arc_case_i: NULL qidx_node in T2");
            return;
        }

        /* Move node to tail without dequeue/enque (node recycling)
         * dir->qidx_node unchanged - new position */
        if (queue_move_to_tail(arc_cache.t2, dir->qidx_node) == NULL) {
            LOG(log_error, logtype_afpd, "arc_case_i: T2 move to tail failed");
            AFP_PANIC("arc_case_i T2 move_to_tail");
        }

        arc_cache.stats.hits_t2++;
        dir->arc_list = ARC_T2;  /* Stays in T2 */
        LOG(log_debug, logtype_afpd,
            "arc_case_i: T2 hit, moved to MRU (did:%u)", ntohl(dir->d_did));
    }

    arc_verify_invariants();
}

/*!
 * @brief ARC Case II: Ghost hit in B1
 *
 * From paper:
 * "Adapt p = min(c, p + max(|B2|/|B1|, 1))
 *  REPLACE(p)
 *  Move x to MRU of T2, load into cache"
 *
 * B1 hit indicates we evicted this entry too soon from T1.
 * Increase p to favor recency (grow T1 target size).
 *
 * Ghost entries in this implementation are full struct dir with DIRF_ARC_GHOST flag.
 * This function adapts p, calls REPLACE, and promotes ghost from B1 to T2 inline
 * using queue_move_to_tail_of() for zero-allocation transition.
 *
 * @param[in] ghost  Ghost entry (struct dir with DIRF_ARC_GHOST) in B1
 */
static void arc_case_ii_adapt_and_replace(struct dir *ghost)
{
    AFP_ASSERT(ghost);
    AFP_ASSERT(ghost->arc_list == ARC_B1);
    AFP_ASSERT(ghost->d_flags & DIRF_ARC_GHOST);
    /* Adapt p: increase T1 target size */
    size_t delta = 1;

    if (arc_cache.b1_size > 0 && arc_cache.b2_size > 0) {
        delta = (arc_cache.b2_size / arc_cache.b1_size) > 1 ?
                (arc_cache.b2_size / arc_cache.b1_size) : 1;
    }

    size_t old_p = arc_cache.p;
    arc_cache.p = (arc_cache.p + delta > arc_cache.c) ?
                  arc_cache.c : arc_cache.p + delta;

    if (arc_cache.p != old_p) {
        arc_cache.stats.adaptations++;
        arc_cache.stats.p_increases++;

        if (arc_cache.p > arc_cache.stats.p_max) {
            arc_cache.stats.p_max = arc_cache.p;
        }
    }

    if (!ghost->qidx_node) {
        LOG(log_error, logtype_afpd, "arc_case_ii: NULL qidx_node in B1");
        AFP_PANIC("arc_case_ii NULL qidx_node");
    }

    /* REPLACE can trim B1, and this ghost is leaving it */
    arc_promoting_ghost = ghost;

    /* Call REPLACE to make room in cache */
    if (arc_replace(0) != 0) {
        LOG(log_warning, logtype_afpd,
            "arc_case_ii: arc_replace failed, cache temporarily over capacity");
    }

    arc_promoting_ghost = NULL;

    /* Promote ghost node from B1 to T2 */
    if (queue_move_to_tail_of(arc_cache.b1, arc_cache.t2,
                              ghost->qidx_node) == NULL) {
        LOG(log_error, logtype_afpd, "arc_case_ii: B1→T2 migration failed");
        AFP_PANIC("arc_case_ii B1→T2 migration");
    }

    /* Clear ghost flag - now a full cache entry in T2 */
    ghost->d_flags &= ~DIRF_ARC_GHOST;
    ghost->arc_list = ARC_T2;
    arc_cache.b1_size--;
    arc_cache.t2_size++;
    arc_cache.stats.ghost_hits_b1++;
    LOG(log_debug, logtype_afpd,
        "arc_case_ii: B1 ghost hit (did:%u), p: %zu→%zu, delta:%zu, promoted to T2",
        ntohl(ghost->d_did), old_p, arc_cache.p, delta);
    arc_verify_invariants();
}

/*!
 * @brief ARC Case III: Ghost hit in B2
 *
 * From paper:
 * "Adapt p = max(0, p - max(|B1|/|B2|, 1))
 *  REPLACE(p)
 *  Move x to MRU of T2, load into cache"
 *
 * B2 hit indicates we evicted this entry too soon from T2.
 * Decrease p to favor frequency (grow T2 target size).
 *
 * Ghost entries in this implementation are full struct dir with DIRF_ARC_GHOST flag.
 * This function adapts p, calls REPLACE, and promotes ghost from B2 to T2 inline
 * using queue_move_to_tail_of() for zero-allocation transition.
 *
 * @param[in] ghost  Ghost entry (struct dir with DIRF_ARC_GHOST) in B2
 */
static void arc_case_iii_adapt_and_replace(struct dir *ghost)
{
    AFP_ASSERT(ghost);
    AFP_ASSERT(ghost->arc_list == ARC_B2);
    AFP_ASSERT(ghost->d_flags & DIRF_ARC_GHOST);
    /* Adapt p: decrease T1 target size (increase T2) */
    size_t delta = 1;

    if (arc_cache.b1_size > 0 && arc_cache.b2_size > 0) {
        delta = (arc_cache.b1_size / arc_cache.b2_size) > 1 ?
                (arc_cache.b1_size / arc_cache.b2_size) : 1;
    }

    size_t old_p = arc_cache.p;
    arc_cache.p = (arc_cache.p > delta) ? arc_cache.p - delta : 0;

    if (arc_cache.p != old_p) {
        arc_cache.stats.adaptations++;
        arc_cache.stats.p_decreases++;

        if (arc_cache.p < arc_cache.stats.p_min) {
            arc_cache.stats.p_min = arc_cache.p;
        }
    }

    if (!ghost->qidx_node) {
        LOG(log_error, logtype_afpd, "arc_case_iii: NULL qidx_node in B2");
        AFP_PANIC("arc_case_iii NULL qidx_node");
    }

    /* REPLACE can trim B2, and this ghost is leaving it */
    arc_promoting_ghost = ghost;

    /* Call REPLACE to make room in cache */
    if (arc_replace(1) != 0) {  /* in_b2 = 1 */
        LOG(log_warning, logtype_afpd,
            "arc_case_iii: arc_replace failed, cache temporarily over capacity");
    }

    arc_promoting_ghost = NULL;

    /* Move ghost node from B2 to T2 */
    if (queue_move_to_tail_of(arc_cache.b2, arc_cache.t2,
                              ghost->qidx_node) == NULL) {
        LOG(log_error, logtype_afpd, "arc_case_iii: B2→T2 migration failed");
        AFP_PANIC("arc_case_iii B2→T2 migration");
    }

    /* Clear ghost flag - now a full cache entry in T2 */
    ghost->d_flags &= ~DIRF_ARC_GHOST;
    ghost->arc_list = ARC_T2;
    arc_cache.b2_size--;
    arc_cache.t2_size++;
    arc_cache.stats.ghost_hits_b2++;
    LOG(log_debug, logtype_afpd,
        "arc_case_iii: B2 ghost hit (did:%u), p: %zu→%zu, delta:%zu, promoted to T2",
        ntohl(ghost->d_did), old_p, arc_cache.p, delta);
    arc_verify_invariants();
}

/*!
 * @brief ARC Case IV, eviction half: make room for a complete miss
 *
 * From paper:
 * "case (i): |L1| = c
 *      if |T1| < c then delete LRU of B1, REPLACE(p)
 *      else delete LRU of T1, remove from cache
 *  case (ii): |L1| < c and |L1| + |L2| ≥ c
 *      if |L1| + |L2| = 2c then delete LRU of B2
 *      REPLACE(p)"
 *
 * Runs before the new entry's hash inserts: whenever the dircache holds 2c
 * entries this deletes one from the hash, so hash_insert() never sees a full
 * table (its nodecount < maxcount assert holds).
 */
static void arc_case_iv_make_room(void)
{
    size_t l1_size = arc_cache.t1_size + arc_cache.b1_size;
    size_t l2_size = arc_cache.t2_size + arc_cache.b2_size;

    /* Case (i): |L1| = c */
    if (l1_size == arc_cache.c) {
        if (arc_cache.t1_size < arc_cache.c) {
            /* Delete LRU of B1 (ghost), then REPLACE */
            struct dir *ghost = (struct dir *)dequeue(arc_cache.b1);

            if (ghost) {
                arc_cache.b1_size--;
                ghost->qidx_node = NULL;
                dircache_remove(NULL, ghost, DIRCACHE | DIDNAME_INDEX);
                dircache_defer_free(ghost);
            }

            if (arc_replace(0) != 0) {
                LOG(log_warning, logtype_afpd,
                    "arc_case_iv(i): arc_replace failed, cache temporarily over capacity");
            }
        } else {
            /* |T1| = c: Delete LRU of T1 (no ghost created).
             * Use arc_find_victim to skip curdir — never free a live curdir pointer.
             * If T1 only has curdir, try T2 as fallback. */
            struct dir *victim = arc_find_victim(arc_cache.t1, arc_cache.t1_size);

            if (!victim) {
                /* T1 only has curdir, try T2 */
                victim = arc_find_victim(arc_cache.t2, arc_cache.t2_size);
            }

            if (victim) {
                queue_remove(victim->qidx_node);
                victim->qidx_node = NULL;

                if (victim->arc_list == ARC_T1) {
                    arc_cache.t1_size--;
                } else {
                    arc_cache.t2_size--;
                }

                dircache_remove(NULL, victim, DIRCACHE | DIDNAME_INDEX);
                dircache_defer_free(victim);
            } else {
                LOG(log_warning, logtype_afpd,
                    "arc_case_iv(i): cannot evict, all entries are curdir "
                    "(T1=%zu, T2=%zu)", arc_cache.t1_size, arc_cache.t2_size);
            }
        }
    }
    /* Case (ii): |L1| < c and |L1| + |L2| ≥ c */
    else if (l1_size < arc_cache.c && (l1_size + l2_size) >= arc_cache.c) {
        /* If the dircache is full (2c), delete LRU of B2 (ghost) */
        if ((l1_size + l2_size) == 2 * arc_cache.c) {
            struct dir *ghost = (struct dir *)dequeue(arc_cache.b2);

            if (ghost) {
                arc_cache.b2_size--;
                ghost->qidx_node = NULL;
                dircache_remove(NULL, ghost, DIRCACHE | DIDNAME_INDEX);
                dircache_defer_free(ghost);
            }
        }

        /* Call REPLACE */
        if (arc_replace(0) != 0) {
            LOG(log_warning, logtype_afpd,
                "arc_case_iv(ii): arc_replace failed, cache temporarily over capacity");
        }
    }

    /* Case (iii): Cache not full yet, nothing to evict */
}

/*!
 * @brief ARC Case IV, insertion half: "Put x at MRU of T1, load into cache"
 *
 * @param[in] dir  New directory entry, already in both hash indexes
 */
static void arc_case_iv_insert(struct dir *dir)
{
    AFP_ASSERT(dir);

    if ((dir->qidx_node = enqueue(arc_cache.t1, dir)) == NULL) {
        LOG(log_error, logtype_afpd, "arc_case_iv: T1 enqueue failed");
        AFP_PANIC("arc_case_iv T1 enqueue");
    }

    arc_cache.t1_size++;
    dir->arc_list = ARC_T1;
    /* Track peak cached entries (parallel to LRU's queue_count_max tracking) */
    size_t total_cached = arc_cache.t1_size + arc_cache.t2_size;

    if (total_cached > queue_count_max) {
        queue_count_max = total_cached;
    }

    arc_verify_invariants();
}

/**************************************************
 * DID/name index on dircache (another hashtable) */

static hash_t *index_didname;

#undef get16bits
#if defined(__i386__)
#define get16bits(d) (*((const uint16_t *) (d)))
#else
#define get16bits(d) ((((uint32_t)(((const uint8_t *)(d))[1])) << 8)    \
                      +(uint32_t)(((const uint8_t *)(d))[0]) )
#endif

/*!
 * @brief Hash of the volume ID, parent DID, and name of a dircache entry
 *
 * The didname index uses it. The mixing follows the SuperFastHash algorithm
 * by Paul Hsieh over the bytes of d_u_name, seeded with d_pdid plus d_vid.
 *
 * @param[in] p  struct dir whose d_vid, d_pdid, and d_u_name to hash
 * @returns the hash value
 */
static inline hash_val_t hash_didname(const void *p)
{
    const struct dir *key = (const struct dir *)p;
    const unsigned char *data = key->d_u_name->data;
    int len = key->d_u_name->slen;
    hash_val_t hash = key->d_pdid + key->d_vid;
    hash_val_t tmp;
    int rem = len & 3;
    len >>= 2;

    /* Main loop */
    for (; len > 0; len--) {
        hash  += get16bits(data);
        tmp    = (get16bits(data + 2) << 11) ^ hash;
        hash   = (hash << 16) ^ tmp;
        data  += 2 * sizeof(uint16_t);
        hash  += hash >> 11;
    }

    /* Handle end cases */
    switch (rem) {
    case 3:
        hash += get16bits(data);
        hash ^= hash << 16;
        hash ^= data[sizeof(uint16_t)] << 18;
        hash += hash >> 11;
        break;

    case 2:
        hash += get16bits(data);
        hash ^= hash << 11;
        hash += hash >> 17;
        break;

    case 1:
        hash += *data;
        hash ^= hash << 10;
        hash += hash >> 1;
    }

    /* Force "avalanching" of final 127 bits */
    hash ^= hash << 3;
    hash += hash >> 5;
    hash ^= hash << 4;
    hash += hash >> 17;
    hash ^= hash << 25;
    hash += hash >> 6;
    return hash;
}

/*!
 * @brief Compare two dircache entries by volume ID, parent DID, and name
 *
 * @param[in] k1  first struct dir
 * @param[in] k2  second struct dir
 * @returns 0 when volume ID, parent DID, and name all match, 1 otherwise
 */
static inline int hash_comp_didname(const void *k1, const void *k2)
{
    const struct dir *key1 = (const struct dir *)k1;
    const struct dir *key2 = (const struct dir *)k2;
    return !(key1->d_vid == key2->d_vid
             && key1->d_pdid == key2->d_pdid
             && (bstrcmp(key1->d_u_name, key2->d_u_name) == 0));
}

/***************************
 * queue index on dircache */

static q_t *index_queue;
static unsigned long queue_count;

/*!
 * @brief Validation frequency in effect
 *
 * Read live: the coherency defaults are applied per volume, after
 * dircache_init().  The single reader for the validation decision and
 * the statistics, so both always report the same frequency.
 *
 * @returns configured validation frequency, never 0 (divisor)
 */
static unsigned int validation_freq(void)
{
    extern AFPObj *AFPobj;
    unsigned int freq = AFPobj
                        ? (unsigned int)AFPobj->options.dircache_validation_freq
                        : 0;
    return freq ? freq : DEFAULT_DIRCACHE_VALIDATION_FREQ;
}

/*!
 * @brief Determine if cache entry should be validated against filesystem
 *
 * Uses probabilistic validation to reduce filesystem calls while still
 * detecting external changes. Internal netatalk operations use explicit
 * cache invalidation via dir_remove() calls, so frequent validation is
 * only needed to detect external filesystem changes.
 *
 * @returns 1 if validation should be performed, 0 otherwise
 */
static int should_validate_cache_entry(void)
{
    /* Thread-safe increment using compiler builtins */
    uint64_t count = __atomic_fetch_add(&validation_counter, 1, __ATOMIC_SEQ_CST);
    /* Use the fetched value + 1 (post-increment semantics) */
    return ((count + 1) % validation_freq() == 0);
}


/*!
 * @brief Remove a fixed number of (oldest) entries from the cache and indexes
 *
 * The default is to remove the 256 oldest entries from the cache.
 * 1. Get the oldest entry
 * 2. If it's in use i.e. open forks reference it or it's curdir requeue it,
 *    don't remove it
 * 3. Remove the dir from the main cache and the didname index
 * 4. Free the struct dir structure and all its members
 */
static void dircache_evict(void)
{
    int i = DIRCACHE_FREE_QUANTUM;
    struct dir *dir;

    while (i--) {
        if ((dir = (struct dir *)dequeue(index_queue)) == NULL) { /* 1 */
            dircache_dump();
            AFP_PANIC("dircache_evict");
        }

        queue_count--;
        dir->qidx_node = NULL;  /* Clear queue pointer after dequeue */

        if (curdir == dir) {                          /* 2 */
            if ((dir->qidx_node = enqueue(index_queue, dir)) == NULL) {
                dircache_dump();
                AFP_PANIC("dircache_evict");
            }

            queue_count++;
            continue;
        }

        dircache_remove(NULL, dir, DIRCACHE | DIDNAME_INDEX);   /* 3 */
        dircache_defer_free(dir);                               /* 4 */
    }

    AFP_ASSERT(queue_count == dircache->hash_nodecount);
    dircache_stat.evicted += DIRCACHE_FREE_QUANTUM;
    LOG(log_debug, logtype_afpd,
        "dircache_evict: evictions complete (entries now=%lu)", queue_count);
}


/********************************************************
 * Interface
 ********************************************************/

/*!
 * @brief Cache hint event to send when dir disappears
 *
 * Files map to CACHE_HINT_DELETE and directories to
 * CACHE_HINT_DELETE_CHILDREN. Receivers treat CACHE_HINT_DELETE as file-only
 * when they decide whether a pfd slot may exist. The mapping therefore has a
 * single definition.
 *
 * @param[in] dir  dircache entry that disappeared
 * @returns CACHE_HINT_DELETE for a file, CACHE_HINT_DELETE_CHILDREN for a
 *          directory
 */
static uint8_t gone_event_for(const struct dir *dir)
{
    return (dir->d_flags & DIRF_ISFILE)
           ? CACHE_HINT_DELETE
           : CACHE_HINT_DELETE_CHILDREN;
}

/*!
 * @brief Expunge an entry that validation found gone and tell the sibling afpd
 * processes
 *
 * One hint message saves every sibling afpd a separate full-path stat. The
 * hint reports the evidence. A recreated object of the same name does no
 * harm, because hints only invalidate and receivers rebuild. A folder's
 * children leave with it. The call counts the expunge as a cache miss.
 *
 * @param[in]     vol   volume of the entry
 * @param[in,out] cdir  entry to expunge, invalid afterwards
 */
static void validation_expunge_and_hint(const struct vol *vol,
                                        struct dir *cdir)
{
    /* Capture before dir_remove invalidates d_did */
    cnid_t gone_did = cdir->d_did;
    uint8_t gone_event = gone_event_for(cdir);
    dir_remove_tree(vol, cdir, 1);  /* Invalid, Expunged during validation */
    ipc_send_cache_hint(AFPobj, vol->v_vid, gone_did, gone_event);
    dircache_stat.expunged++;
    dircache_stat.misses++;  /* Count expunge as miss */
}

/*!
 * @brief Bring an entry to a fresh stat of its object and tell the sibling
 * afpd processes
 *
 * An entry that takes another inode now holds the object that replaced the
 * old one. The call then sends CACHE_HINT_REFRESH under the current DID.
 * When dir_modify gave the entry a new DID, a second hint goes out under the
 * old DID that siblings still cache. When dir_modify evicted the entry
 * instead, the gone event of the entry goes out under the old DID. A stat
 * the entry does not take sends nothing.
 *
 * A ctime-only change sends nothing. Fork writes advance ctime on every
 * flush, and a hint per write would rebuild the sibling AppleDouble and
 * resource fork caches. Each sibling picks up pure metadata changes when it
 * validates the entry itself.
 *
 * @param[in]     vol   volume of the entry
 * @param[in,out] cdir  entry to refresh
 * @param[in]     st    fresh stat of the entry
 * @returns 0 when the entry survived, -1 when dir_modify evicted it
 */
int dircache_refresh(const struct vol *vol, struct dir *cdir,
                     struct stat *st)
{
    /* Capture before dir_modify may invalidate or re-key the entry */
    cnid_t old_did = cdir->d_did;
    uint8_t gone_event = gone_event_for(cdir);
    bool ino_changed = (cdir->dcache_ino != 0
                        && cdir->dcache_ino != st->st_ino);
    dir_modify(vol, cdir, &(struct dir_modify_args) {
        .flags = DCMOD_STAT,
        .st = st
    });

    /* dir_modify may evict the entry (the other kind at its path, or another
     * inode with no CNID for the object) */
    if (cdir->d_did == CNID_INVALID) {
        ipc_send_cache_hint(AFPobj, vol->v_vid, old_did, gone_event);
        return -1;
    }

    if (ino_changed && cdir->dcache_ino == st->st_ino) {
        ipc_send_cache_hint(AFPobj, vol->v_vid, cdir->d_did,
                            CACHE_HINT_REFRESH);

        if (cdir->d_did != old_did) {
            /* Re-keyed: siblings hold the object under the OLD DID */
            ipc_send_cache_hint(AFPobj, vol->v_vid, old_did,
                                CACHE_HINT_REFRESH);
        }
    }

    return 0;
}

/*!
 * @brief Refresh an entry whose inode or ctime validation found changed
 *
 * @param[in]     vol   volume of the entry
 * @param[in,out] cdir  entry to refresh
 * @param[in]     st    fresh stat of the entry
 * @returns 0 when the entry survived, -1 when it was evicted, counted as an
 *          expunged miss
 */
static int validation_refresh_and_hint(const struct vol *vol,
                                       struct dir *cdir, struct stat *st)
{
    if (dircache_refresh(vol, cdir, st) != 0) {
        dircache_stat.expunged++;
        dircache_stat.misses++;
        return -1;
    }

    return 0;
}

/*!
 * @brief Look up a cached entry by DID without validating it
 *
 * The probe never validates, changes, or promotes the entry. It skips ARC
 * ghosts, whose identity fields are frozen and unvalidated.
 *
 * @param[in] vol  volume of the entry
 * @param[in] did  CNID of a file or directory
 * @returns the entry, or NULL for an invalid DID, a miss, or a ghost
 */
struct dir *dircache_lookup_did(const struct vol *vol, cnid_t did)
{
    struct dir key;
    hnode_t *hn;
    struct dir *d;

    if (did == CNID_INVALID || ntohl(did) < CNID_START) {
        return NULL;
    }

    key.d_vid = vol->v_vid;
    key.d_did = did;

    if ((hn = hash_lookup(dircache, &key)) == NULL) {
        return NULL;
    }

    d = hnode_get(hn);

    if (d->d_flags & DIRF_ARC_GHOST) {
        return NULL;
    }

    return d;
}

/*!
 * @brief Look up a directory entry by DID for parent resolution
 *
 * A parent is a directory, and a ghost would let the pfd sync test pass
 * against stale identity, so dircache_lookup_did skips it. The volume root
 * is never in the hash, but always live on the volume.
 *
 * @param[in] vol  volume of the entry
 * @param[in] did  directory ID
 * @returns the entry, the volume root's for DIRDID_ROOT, or NULL for an
 *          invalid DID, a miss, a ghost, or a file
 */
struct dir *dircache_lookup_parent(const struct vol *vol, cnid_t did)
{
    if (did == DIRDID_ROOT) {
        return vol->v_root;
    }

    struct dir *d = dircache_lookup_did(vol, did);

    return d != NULL && !(d->d_flags & DIRF_ISFILE) ? d : NULL;
}

/*!
 * @brief Search the dircache via a CNID for a directory
 *
 * One lookup in validation_freq() stats the entry: an entry whose stat fails
 * is expunged, and one whose inode or ctime changed goes to dir_modify(),
 * which refreshes it, re-keys it to another CNID or expunges it.
 * Its callers search the dircache by CNID expecting directories to be
 * returned, but not files (a caller that takes either uses
 * dircache_lookup_did()). Thus
 * (1) if we find a file for a given CNID we
 *     (1a) remove it from the cache
 *     (1b) return NULL indicating nothing found
 * (2) we can then use d_fullpath to stat the directory
 *
 * @param[in] vol      pointer to struct vol
 * @param[in] cnid     CNID of the directory to search
 *
 * @returns            Pointer to struct dir if found, else NULL
 */
struct dir *dircache_search_by_did(const struct vol *vol, cnid_t cnid)
{
    struct dir *cdir = NULL;
    struct dir key;
    struct stat st;
    hnode_t *hn;
    AFP_ASSERT(vol);

    /* Handle CNID_INVALID (0) gracefully - can occur in race conditions
     * when another process deletes a directory while we're looking it up. */
    if (cnid == CNID_INVALID) {
        LOG(log_debug, logtype_afpd,
            "dircache_search_by_did: cnid is CNID_INVALID, returning NULL");
        return NULL;
    }

    /* Special AFP system DIDs (DIRDID_ROOT_PARENT=1, DIRDID_ROOT=2) are not cached */
    if (ntohl(cnid) == 1 || ntohl(cnid) == 2) {
        LOG(log_debug, logtype_afpd,
            "dircache_search_by_did: cnid %u is a special AFP system DID, returning NULL",
            ntohl(cnid));
        return NULL;
    }

    /* DIDs 3-16 are reserved but unused - should never occur in normal operation */
    AFP_ASSERT(ntohl(cnid) >= CNID_START);
    dircache_stat.lookups++;
    key.d_vid = vol->v_vid;
    key.d_did = cnid;

    if ((hn = hash_lookup(dircache, &key))) {
        cdir = hnode_get(hn);
    }

    if (cdir) {
        /* Files found when expecting directories are always invalid */
        if (cdir->d_flags & DIRF_ISFILE) {
            LOG(log_debug, logtype_afpd,
                "dircache(cnid:%u): {not a directory:\"%s\"}",
                ntohl(cnid), cdir->d_u_name ? cfrombstr(cdir->d_u_name) : "(null)");
            (void)dir_remove(vol, cdir, 1);  /* Invalid, Expunged during validation */
            dircache_stat.expunged++;
            dircache_stat.misses++;  /* Count expunge as miss */
            return NULL;
        }

        /* Periodic validation to detect external filesystem changes.
         * Internal netatalk operations invalidate cache explicitly via dir_remove(). */
        if (should_validate_cache_entry()) {
            /* Check if file still exists */
            if (pfd_ostat(vol, cdir, &st, vol_syml_opt(vol)) != 0) {
                LOG(log_debug, logtype_afpd,
                    "dircache(cnid:%u): {missing:\"%s\"}",
                    ntohl(cnid), cfrombstr(cdir->d_fullpath));
                validation_expunge_and_hint(vol, cdir);
                return NULL;
            }

            /* Direct validation: inode or ctime changed = refresh in-place.
             * Per POSIX (IEEE 1003.1-2017 §4.9 "File Times Update"), st_ctime
             * ("time of last file status change") is updated by any operation
             * that modifies file metadata: chmod (mode), chown (uid/gid),
             * write/truncate (size/mtime), link/unlink, rename, utimens, etc.
             * Therefore checking only inode + ctime is sufficient to detect
             * external changes to ALL cached stat fields.
             * This is guaranteed on all Netatalk target platforms: Linux
             * (ext4/XFS/Btrfs), macOS (APFS/HFS+), FreeBSD/NetBSD/OpenBSD
             * (UFS/FFS/ZFS) — all implement POSIX ctime semantics. */
            if (dir_stat_differs(cdir, &st)) {
                LOG(log_debug, logtype_afpd,
                    "dircache(cnid:%u): {modified:\"%s\"} (ino:%llu->%llu, ctime:%ld->%ld)",
                    ntohl(cnid), cdir->d_u_name ? cfrombstr(cdir->d_u_name) : "(null)",
                    (unsigned long long)cdir->dcache_ino, (unsigned long long)st.st_ino,
                    (long)cdir->dcache_ctime, (long)st.st_ctime);

                if (validation_refresh_and_hint(vol, cdir, &st) != 0) {
                    return NULL;
                }

                /* a re-keyed entry answers the object's CNID; the DID asked
                 * for resolves through its own row */
                if (cdir->d_did != cnid) {
                    dircache_stat.misses++;
                    return NULL;
                }

                /* Entry kept under its DID — fall through to ARC handling */
            } else {
                cdir->dcache_mode = st.st_mode;
                cdir->dcache_mtime = st.st_mtime;
                cdir->dcache_uid = st.st_uid;
                cdir->dcache_gid = st.st_gid;
                cdir->dcache_size = st.st_size;
            }

            LOG(log_maxdebug, logtype_afpd,
                "dircache(cnid:%u): {validated: path:\"%s\"}",
                ntohl(cnid), cfrombstr(cdir->d_fullpath));
        } else {
            /* Skipped validation for performance */
            LOG(log_maxdebug, logtype_afpd,
                "dircache(cnid:%u): {cached (unvalidated): path:\"%s\"}",
                ntohl(cnid), cfrombstr(cdir->d_fullpath));
        }

        /* ARC mode: Handle cache hits or ghost hits */
        if (arc_cache.enabled) {
            if (cdir->d_flags & DIRF_ARC_GHOST) {
                /* Ghost hit (Case II or III)
                 * Per ARC paper: Ghost hit = CACHE MISS + ghost learning
                 * "a miss in ARC(c), a hit in DBL(2c)"
                 * Ghost entries keep ALL data so we can return them after promotion.
                 * Handle adaptation and REPLACE
                 */
                if (cdir->arc_list == ARC_B1) {
                    arc_case_ii_adapt_and_replace(cdir);  /* Case II - promotes inline */
                } else if (cdir->arc_list == ARC_B2) {
                    arc_case_iii_adapt_and_replace(cdir);  /* Case III - promotes inline */
                }

                /* Ghost promoted to T2 inside case_ii/case_iii (zero-allocation) */
                dircache_stat.ghost_hits++;
            } else {
                /* Regular cache hit (Case I) in T1 or T2 */
                arc_case_i(cdir);
                dircache_stat.hits++;
            }
        } else {
            /* LRU mode: All found entries are cache hits */
            dircache_stat.hits++;
        }
    } else {
        LOG(log_debug, logtype_afpd,
            "dircache(cnid:%u): {not in cache}", ntohl(cnid));
        dircache_stat.misses++;
    }

    return cdir;
}

/*!
 * @brief Search the cache via did/name hashtable
 *
 * Found cache entries are expunged if both the parent directory st_ctime and the objects
 * st_ctime are modified.
 *
 * @param[in] vol      volume
 * @param[in] dir      directory
 * @param[in] name     name (server side encoding)
 * @param[in] len      strlen of name
 * @param[in] sample   true to take part in the sampled validation
 *
 * @returns pointer to struct dir if found in cache, else NULL
 */
static struct dir *search_by_name(const struct vol *vol, const struct dir *dir,
                                  char *name, size_t len, bool sample)
{
    struct dir *cdir = NULL;
    struct dir key;
    struct stat st;
    hnode_t *hn;
    AFP_ASSERT(vol);
    AFP_ASSERT(dir);
    AFP_ASSERT(name);
    AFP_ASSERT(len == strlen(name));
    AFP_ASSERT(len < 256);  /* Ensure safe conversion to int */
    struct tagbstring uname = {-1, (int)len, (unsigned char *)name};
    dircache_stat.lookups++;
    LOG(log_debug, logtype_afpd,
        "dircache_search_by_name(did:%u, \"%s\")",
        ntohl(dir->d_did), name);

    if (dir->d_did != DIRDID_ROOT_PARENT) {
        key.d_vid = vol->v_vid;
        key.d_pdid = dir->d_did;
        key.d_u_name = &uname;

        if ((hn = hash_lookup(index_didname, &key))) {
            cdir = hnode_get(hn);
        }
    }

    if (cdir) {
        /* Periodic validation to detect external filesystem changes.
         * Internal netatalk operations invalidate cache explicitly via dir_remove(). */
        if (sample && should_validate_cache_entry()) {
            /* Check if file still exists */
            if (pfd_ostat(vol, cdir, &st, vol_syml_opt(vol)) != 0) {
                LOG(log_debug, logtype_afpd,
                    "dircache(did:%u,\"%s\"): {missing:\"%s\"}",
                    ntohl(dir->d_did), name, cfrombstr(cdir->d_fullpath));
                validation_expunge_and_hint(vol, cdir);
                return NULL;
            }

            /* Direct validation: inode or ctime changed = refresh in-place.
             * Per POSIX (IEEE 1003.1-2017 §4.9 "File Times Update"), st_ctime
             * ("time of last file status change") is updated by any operation
             * that modifies file metadata: chmod (mode), chown (uid/gid),
             * write/truncate (size/mtime), link/unlink, rename, utimens, etc.
             * Therefore checking only inode + ctime is sufficient to detect
             * external changes to ALL cached stat fields.
             * This is guaranteed on all Netatalk target platforms: Linux
             * (ext4/XFS/Btrfs), macOS (APFS/HFS+), FreeBSD/NetBSD/OpenBSD
             * (UFS/FFS/ZFS) — all implement POSIX ctime semantics. */
            if (dir_stat_differs(cdir, &st)) {
                LOG(log_debug, logtype_afpd,
                    "dircache(did:%u,\"%s\"): {modified} (ino:%llu->%llu, ctime:%ld->%ld)",
                    ntohl(dir->d_did), name,
                    (unsigned long long)cdir->dcache_ino, (unsigned long long)st.st_ino,
                    (long)cdir->dcache_ctime, (long)st.st_ctime);

                if (validation_refresh_and_hint(vol, cdir, &st) != 0) {
                    return NULL;
                }

                /* Entry kept under its name — fall through to ARC handling */
            } else {
                cdir->dcache_mode = st.st_mode;
                cdir->dcache_mtime = st.st_mtime;
                cdir->dcache_uid = st.st_uid;
                cdir->dcache_gid = st.st_gid;
                cdir->dcache_size = st.st_size;
            }
        }

        /* ARC mode: Handle cache hits or ghost hits */
        if (arc_cache.enabled) {
            if (cdir->d_flags & DIRF_ARC_GHOST) {
                /* Ghost hit (Case II or III) = cache miss per ARC paper */
                /* Handle adaptation and REPLACE */
                if (cdir->arc_list == ARC_B1) {
                    arc_case_ii_adapt_and_replace(cdir);  /* Case II - promotes inline */
                } else if (cdir->arc_list == ARC_B2) {
                    arc_case_iii_adapt_and_replace(cdir);  /* Case III - promotes inline */
                }

                /* Ghost promoted to T2 inside case_ii/case_iii (zero-allocation) */
                /* Ghost hit = instant return in our implementation (keeps full data) */
                dircache_stat.ghost_hits++;
            } else {
                /* Regular cache hit (Case I) in T1 or T2 */
                arc_case_i(cdir);
                /* Real cache hit */
                LOG(log_maxdebug, logtype_afpd,
                    "dircache(did:%u,\"%s\"): {found in cache}",
                    ntohl(dir->d_did), name);
                dircache_stat.hits++;
            }
        } else {
            /* LRU mode: All found entries are cache hits */
            LOG(log_maxdebug, logtype_afpd,
                "dircache(did:%u,\"%s\"): {found in cache}",
                ntohl(dir->d_did), name);
            dircache_stat.hits++;
        }
    } else {
        LOG(log_debug, logtype_afpd,
            "dircache(did:%u,\"%s\"): {not in cache}",
            ntohl(dir->d_did), name);
        dircache_stat.misses++;
    }

    return cdir;
}

/*!
 * @brief Search the cache by parent and name
 *
 * @param[in] vol   volume
 * @param[in] dir   directory
 * @param[in] name  name (server side encoding)
 * @param[in] len   strlen of name
 * @returns the entry, validated when the sample falls due, or NULL
 */
struct dir *dircache_search_by_name(const struct vol *vol,
                                    const struct dir *dir,
                                    char *name,
                                    size_t len)
{
    return search_by_name(vol, dir, name, len, true);
}

/*!
 * @brief Search the cache by parent and name, and bring the entry found to a
 *        stat of the path, which no sampled validation stats again
 *
 * The caller took the stat in the parent's folder, entered at its cached
 * path or, as cname()'s steps do, by name from the folder above. The entry
 * takes the stat as dir_modify() gives it: it can stay, be re-keyed, or go,
 * in which case the caller builds the object's own entry. An entry that
 * holds the stat's inode takes the path under its parent's, where a rename
 * of an ancestor left its own stale. An entry with a stale path, for which
 * the stat shows another inode, keeps its fields, so the caller compares its
 * inode with the stat's.
 *
 * @param[in]     vol   volume
 * @param[in]     dir   directory
 * @param[in]     name  name (server side encoding)
 * @param[in]     len   strlen of name
 * @param[in]     st    the stat of the object at the path
 * @returns the entry, which may not hold the stat, or NULL for none
 */
struct dir *dircache_search_at_stat(const struct vol *vol,
                                    const struct dir *dir, char *name,
                                    size_t len, struct stat *st)
{
    struct dir *cdir = search_by_name(vol, dir, name, len, false);

    if (cdir == NULL) {
        return NULL;
    }

    dir_takes_stat(vol, cdir, st);

    if (cdir->d_did == CNID_INVALID) {
        return NULL;
    }

    /* a descriptor opened at the stale path may hold whatever sits there */
    if (cdir->dcache_ino == st->st_ino && pfd_repair_path(cdir, dir)) {
        pfd_purge(cdir->d_vid, cdir->d_did);
    }

    return cdir;
}

/*!
 * @brief Retire a cached entry that a pending insert is about to supersede
 *
 * Not dir_remove(): its curdir recovery calls dirlookup(), which re-enters
 * dircache_add() and re-publishes the key the caller is clearing. curdir is
 * handed back instead, for the caller to re-point once its entry is published.
 *
 * @param[in]  vol         Volume the entry belongs to
 * @param[in]  dup         Entry to retire
 * @param[out] took_curdir set if the retired entry was curdir
 */
static void dircache_expunge_duplicate(const struct vol *vol, struct dir *dup,
                                       int *took_curdir)
{
    /* Reserved ids are never hashed: dircache_add() asserts did >= CNID_START
     * and invalidated entries leave the indexes before d_did is cleared */
    AFP_ASSERT(dup->d_did != DIRDID_ROOT_PARENT && dup->d_did != DIRDID_ROOT
               && dup->d_did != CNID_INVALID);

    if ((curdir == dup) && !(dup->d_flags & DIRF_ISFILE)) {
        curdir = NULL;
        *took_curdir = 1;
    }

    dircache_remove(vol, dup, DIRCACHE | DIDNAME_INDEX | QUEUE_INDEX);
    /* Deferred: pointers handed out earlier this request stay readable */
    dircache_defer_free(dup);
    dircache_stat.expunged++;
}

/*!
 * @brief create struct dir from struct path
 *
 * Add a struct dir to the cache and its indexes.
 * Supports both LRU mode (legacy) and ARC mode.
 *
 * @param[in] vol   pointer to volume
 * @param[in] dir   pointer to parent directory
 *
 * @returns 0; a failed hash insert aborts the process
 */
int dircache_add(const struct vol *vol,
                 struct dir *dir)
{
    struct dir key;
    hnode_t *hn;
    /* An expunged curdir is taken over by this entry, describing the same dir */
    int took_curdir = 0;
    AFP_ASSERT(dir);
    AFP_ASSERT(ntohl(dir->d_pdid) >= 2);

    if (ntohl(dir->d_did) < CNID_START) {
        LOG(log_error, logtype_afpd,
            "dircache_add(): did:%u is less than the allowed %d for: \"%s\". "
            "This indicates a caller passed an invalid CNID (possible database error).",
            ntohl(dir->d_did), CNID_START,
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
    }

    AFP_ASSERT(ntohl(dir->d_did) >= CNID_START);
    AFP_ASSERT(dir->d_u_name);
    AFP_ASSERT(dir->d_vid);

    /* Hash table capacity check */
    if (arc_cache.enabled) {
        /* ARC can have up to 2c entries (c cached + c ghosts per paper) */
        AFP_ASSERT(dircache->hash_nodecount <= dircache_maxsize * 2);
    } else {
        /* LRU only has c entries, so max hash = max cache */
        AFP_ASSERT(dircache->hash_nodecount <= dircache_maxsize);
    }

    /*
     * Make sure we don't add duplicates
     */
    /* Search primary cache by CNID */
    key.d_vid = dir->d_vid;
    key.d_did = dir->d_did;

    if ((hn = hash_lookup(dircache, &key))) {
        dircache_expunge_duplicate(vol, hnode_get(hn), &took_curdir);
    }

    /* Keyed on the entry, exactly as both inserts below are */
    key.d_vid = dir->d_vid;
    key.d_pdid = dir->d_pdid;
    key.d_u_name = dir->d_u_name;

    if ((hn = hash_lookup(index_didname, &key))) {
        dircache_expunge_duplicate(vol, hnode_get(hn), &took_curdir);
    }

    /* Make room BEFORE the hash inserts: hash_insert() asserts
     * nodecount < maxcount, and a full dircache (2c in ARC, c in LRU)
     * is this cache's steady state */
    if (arc_cache.enabled) {
        arc_case_iv_make_room();
    } else if (dircache->hash_nodecount >= dircache_maxsize) {
        LOG(log_debug, logtype_afpd,
            "dircache_add: cache full, evicting before adding did:%u",
            ntohl(dir->d_did));
        dircache_evict();
    }

    /* Add it to the main dircache hash table (both modes), keeping the node
     * so removal can delete it without a keyed lookup */
    if ((dir->d_index_node = hash_alloc_insert_node(dircache, dir,
                                                    dir)) == NULL) {
        LOG(log_error, logtype_afpd,
            "dircache_add: main hash insert failed for did:%u",
            ntohl(dir->d_did));
        dircache_dump();
        exit(EXITERR_SYS);
    }

    vid_entry_count[dir->d_vid]++;

    /* Add it to the did/name index (both modes) */
    if ((dir->d_didname_node = hash_alloc_insert_node(index_didname, dir,
                                                      dir)) == NULL) {
        /* insert failed; Rollback main hash to keep counts consistent */
        LOG(log_error, logtype_afpd,
            "dircache_add: didname hash insert failed for did:%u, rolling back",
            ntohl(dir->d_did));
        hash_delete_free(dircache, dir->d_index_node);
        dir->d_index_node = NULL;
        dircache_dump();
        exit(EXITERR_SYS);
    }

    /* Set before the queue insert below, whose eviction can reach this entry:
     * dir_free() refuses only entries marked indexed */
    dir->d_flags |= DIRF_INDEXED;

    /* A file cannot be curdir, so an expunged curdir falls back to the
     * volume root, which is not yet built during volume setup */
    if (took_curdir) {
        curdir = (dir->d_flags & DIRF_ISFILE)
                 ? (vol->v_root ? vol->v_root : &rootParent)
                 : dir;
    }

    /* Add to queue index - dispatch based on mode */
    if (arc_cache.enabled) {
        /* ARC mode: Case IV (complete miss); room was made above */
        arc_case_iv_insert(dir);
    } else {
        /* LRU mode: Enqueue the new entry */
        if ((dir->qidx_node = enqueue(index_queue, dir)) == NULL) {
            dircache_dump();
            exit(EXITERR_SYS);
        }

        queue_count++;

        /* Track peak entries for statistics */
        if (queue_count > queue_count_max) {
            queue_count_max = queue_count;
        }
    }

    dircache_stat.added++;
    LOG(log_debug, logtype_afpd, "dircache(did:%u,'%s'): {added}",
        ntohl(dir->d_did), dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");

    if (!arc_cache.enabled) {
        AFP_ASSERT(queue_count == index_didname->hash_nodecount
                   && queue_count == dircache->hash_nodecount);
    }

    return 0;
}

/*!
 * @brief Abort afpd because an index node names an entry other than its owner
 *
 * Every node starts with its entry as data and goes away only when that entry
 * leaves the index. A mismatch therefore means memory corruption or a foreign
 * delete. Freeing an entry that a table still references would corrupt the
 * cache, so the call logs both entries, dumps the dircache, and panics.
 *
 * @param[in] index_name  name of the index, for the log line
 * @param[in] dir         entry that dircache_remove works on
 * @param[in] node        node that the entry stores, or NULL
 * @param[in] found       entry that the node names, or NULL
 */
static void dircache_mismatch_panic(const char *index_name,
                                    const struct dir *dir, const void *node,
                                    const struct dir *found)
{
    LOG(log_severe, logtype_afpd,
        "dircache_remove: entry %p did:%u pdid:%u name:\"%s\" flags:0x%x "
        "arc_list:%u — %s node %p carries %p did:%u",
        (const void *)dir, ntohl(dir->d_did), ntohl(dir->d_pdid),
        dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)",
        (unsigned)dir->d_flags, (unsigned)dir->arc_list,
        index_name, node, (const void *)found,
        found ? ntohl(found->d_did) : 0u);
    dircache_dump();
    AFP_PANIC("dircache index node mismatch");
}

/*!
 * @brief Remove an entry from the dircache indexes and queues that flags name
 *
 * The call removes only the nodes that the entry stores, so it never costs
 * another entry its node. An index that holds no node for the entry stays
 * untouched. A node that names a different entry panics before anything
 * changes, and so does a DIRF_INDEXED entry without a dircache node.
 * Removing a directory from the dircache also purges its pfd slot. Callers
 * outside dircache.c pass QUEUE_INDEX, DIDNAME_INDEX, and DIRCACHE.
 *
 * @param[in]     vol    unused
 * @param[in,out] dir    entry to remove
 * @param[in]     flags  QUEUE_INDEX, DIDNAME_INDEX, DIRCACHE, and
 *                       DIRCACHE_NOSHRINK to remove hash nodes without
 *                       shrinking the tables during a scan
 */
void dircache_remove(const struct vol *vol _U_, struct dir *dir, int flags)
{
    AFP_ASSERT(dir);
    AFP_ASSERT((flags & ~(QUEUE_INDEX | DIDNAME_INDEX | DIRCACHE |
                          DIRCACHE_NOSHRINK)) == 0);
    AFP_ASSERT(!(flags & DIRCACHE_NOSHRINK)
               || (flags & (DIRCACHE | DIDNAME_INDEX)));

    if (dir->d_didname_node && hnode_get(dir->d_didname_node) != dir) {
        dircache_mismatch_panic("didname index", dir, dir->d_didname_node,
                                hnode_get(dir->d_didname_node));
    }

    if (dir->d_index_node && hnode_get(dir->d_index_node) != dir) {
        dircache_mismatch_panic("dircache", dir, dir->d_index_node,
                                hnode_get(dir->d_index_node));
    }

    /* Marked as indexed but holding no node: some table may still point
     * at this entry, so freeing it is not safe */
    if ((flags & DIRCACHE) && dir->d_index_node == NULL
            && (dir->d_flags & DIRF_INDEXED)) {
        dircache_mismatch_panic("dircache", dir, NULL, NULL);
    }

    /* Unlinking dereferences qidx_node->prev; the node names its owner, so a
     * mismatch catches a stale pointer before it is followed */
    if (dir->qidx_node && dir->qidx_node->data != dir) {
        dircache_mismatch_panic("queue", dir, dir->qidx_node,
                                dir->qidx_node->data);
    }

    if (flags & QUEUE_INDEX) {
        /* Remove from queue - dispatch based on mode */
        if (arc_cache.enabled) {
            /* ARC mode: Remove from appropriate ARC list */
            if (dir->qidx_node) {
                queue_remove(dir->qidx_node);

                /* Update list size based on which list it was in */
                switch (dir->arc_list) {
                case ARC_T1:
                    arc_cache.t1_size--;
                    break;

                case ARC_T2:
                    arc_cache.t2_size--;
                    break;

                case ARC_B1:
                    arc_cache.b1_size--;
                    break;

                case ARC_B2:
                    arc_cache.b2_size--;
                    break;

                case ARC_NONE:
                    /* Entry not in any ARC list */
                    break;

                default:
                    /* Should never reach here - all arc_list values covered */
                    LOG(log_error, logtype_afpd,
                        "dircache_remove: unknown arc_list value: %d", dir->arc_list);
                    break;
                }

                dir->arc_list = ARC_NONE;
                dir->qidx_node = NULL;  /* Clear queue pointer after dequeue */
            }
        } else {
            /* LRU mode: Remove from queue */
            if (!dir->qidx_node) {
                LOG(log_error, logtype_afpd,
                    "dircache_remove: NULL qidx_node for did:%u (orphan entry!)",
                    ntohl(dir->d_did));
            } else {
                queue_remove(dir->qidx_node);
                dir->qidx_node = NULL;
                queue_count--;
            }
        }
    }

    if ((flags & DIDNAME_INDEX) && dir->d_didname_node) {
        if (flags & DIRCACHE_NOSHRINK) {
            hash_scan_delfree(index_didname, dir->d_didname_node);
        } else {
            hash_delete_free(index_didname, dir->d_didname_node);
        }

        dir->d_didname_node = NULL;
    }

    if ((flags & DIRCACHE) && dir->d_index_node) {
        if (flags & DIRCACHE_NOSHRINK) {
            hash_scan_delfree(dircache, dir->d_index_node);
        } else {
            hash_delete_free(dircache, dir->d_index_node);
        }

        dir->d_index_node = NULL;
        dir->d_flags &= ~DIRF_INDEXED;
        AFP_ASSERT(vid_entry_count[dir->d_vid] > 0);
        vid_entry_count[dir->d_vid]--;
    }

    /* Unpublish is the one choke point every removal funnels through
     * (dir_remove, deferred chains, capacity eviction, ARC ghost deletion,
     * dir_modify re-key) — purge here so no removal path can forget and
     * leave a slot pinning the directory's fd. Keyed on d_vid because
     * eviction callers pass vol == NULL. Files never own slots. */
    if ((flags & DIRCACHE) && !(dir->d_flags & DIRF_ISFILE)) {
        pfd_purge(dir->d_vid, dir->d_did);
    }

    LOG(log_debug, logtype_afpd, "dircache(did:%u,\"%s\"): {removed}",
        ntohl(dir->d_did), dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
    dircache_stat.removed++;
}

/*!
 * @brief Remove all child entries of a directory from the dircache
 *
 * When a directory is renamed or moved, the full paths stored in the
 * dircache become invalid for all child entries of the renamed dir.
 * This function prunes orphaned child dircache entries of given dir.
 * CNID entries use parent DIDs and name, and requre recursion to get
 * the full path, therefore parent changes do not invalidate the CNIDs.
 *
 * Removes as it scans: DIRCACHE_NOSHRINK deletes the entry's own
 * just-returned node without rehashing the table, and the free is deferred,
 * so nothing the scan is walking moves. dir_remove() cannot be used here —
 * its curdir recovery calls dirlookup(), and an insert mid-scan can grow the
 * table. A removed curdir is re-resolved once the scan is over instead: a
 * rename keeps the CNID, so the lookup rebuilds the entry on the new path.
 *
 * @param[in] vol  volume
 * @param[in] dir  parent directory whose children should be removed
 * @returns 0 on success, -1 if a removed curdir could not be re-resolved
 */
int dircache_remove_children(const struct vol *vol, struct dir *dir)
{
    struct dir *entry;
    hnode_t *hn;
    hscan_t hs;
    unsigned int removed = 0;
    int recovery_status = 0;

    if (!dir || !dir->d_fullpath) {
        return 0;
    }

    const char *parent_path = cfrombstr(dir->d_fullpath);
    size_t parent_len = blength(dir->d_fullpath);

    if (parent_path == NULL || parent_len == 0) {
        return 0;
    }

    LOG(log_debug, logtype_afpd,
        "dircache_remove_children: removing children of \"%s\" (did:%u)",
        parent_path, ntohl(dir->d_did));
    cnid_t saved_curdir_did = curdir ? curdir->d_did : CNID_INVALID;
    hash_scan_begin(&hs, dircache);

    while ((hn = hash_scan_next(&hs))) {
        entry = hnode_get(hn);

        /* Skip the parent directory itself */
        if (entry == dir || entry->d_fullpath == NULL) {
            continue;
        }

        /* A descendant's path is the parent's, then '/', then more */
        const char *entry_path = cfrombstr(entry->d_fullpath);

        if (entry_path == NULL
                || (size_t)blength(entry->d_fullpath) <= parent_len
                || memcmp(entry_path, parent_path, parent_len) != 0
                || entry_path[parent_len] != '/') {
            continue;
        }

        LOG(log_debug, logtype_afpd,
            "dircache_remove_children: removing stale \"%s\" (did:%u) from dircache",
            entry->d_u_name ? cfrombstr(entry->d_u_name) : "(null)",
            ntohl(entry->d_did));

        if (entry == curdir) {
            curdir = NULL;
        }

        dircache_remove(vol, entry, DIRCACHE_ALL | DIRCACHE_NOSHRINK);
        dircache_defer_free(entry);
        removed++;
    }

    /* Safe now the scan is over: this re-enters dircache_add() */
    if (!curdir && saved_curdir_did != CNID_INVALID) {
        struct dir *found = dirlookup(vol, saved_curdir_did);
        /* a file the DID's row now leads to cannot be curdir */
        curdir = found && !(found->d_flags & DIRF_ISFILE) ? found : NULL;
    }

    if (!curdir) {
        curdir = vol->v_root ? vol->v_root : &rootParent;
        LOG(log_debug, logtype_afpd,
            "dircache_remove_children: curdir (was did:%u) not resolvable, "
            "fallback to %s",
            ntohl(saved_curdir_did), vol->v_root ? "volume root" : "rootParent");
        recovery_status = -1;
    }

    LOG(log_debug, logtype_afpd,
        "dircache_remove_children: removed %u dircache entries of \"%s\"%s",
        removed, parent_path,
        recovery_status ? " (curdir recovery failed)" : "");
    return recovery_status;
}

/*!
 * @brief Re-insert entry into DID/name index after key change
 *
 * Called by dir_modify() after updating d_pdid / d_u_name.
 * The caller MUST have already removed the entry from the DIDNAME_INDEX
 * via dircache_remove(vol, dir, DIDNAME_INDEX) before calling this.
 *
 * @param[in] vol  Volume (required)
 * @param[in] dir  Entry with updated d_pdid / d_u_name (required)
 *
 * @returns 0 on success, -1 on hash insert failure
 */
int dircache_reindex_didname(const struct vol *vol, struct dir *dir)
{
    hnode_t *hn;
    AFP_ASSERT(dir);

    /* A stale entry may still hold the new key (destination deleted outside
     * this session); retire it like dircache_add() does, or the insert below
     * would publish a second node under one key */
    if ((hn = hash_lookup(index_didname, dir)) != NULL) {
        int took_curdir = 0;
        dircache_expunge_duplicate(vol, hnode_get(hn), &took_curdir);

        if (took_curdir) {
            curdir = (dir->d_flags & DIRF_ISFILE)
                     ? (vol->v_root ? vol->v_root : &rootParent)
                     : dir;
        }
    }

    /* Caller has already called dircache_remove(vol, dir, DIDNAME_INDEX)
     * and updated dir->d_pdid / dir->d_u_name. Re-insert with new key. */
    if ((dir->d_didname_node = hash_alloc_insert_node(index_didname, dir,
                                                      dir)) == NULL) {
        LOG(log_error, logtype_afpd,
            "dircache_reindex_didname: re-insert failed for did:%u",
            ntohl(dir->d_did));
        return -1;
    }

    return 0;
}

/*!
 * @brief Promote a cache entry to signal recency
 *
 * Dispatches based on cache mode:
 *
 * ARC mode (arc_list membership):
 *  T1/T2: arc_case_i() — move to MRU of T2
 *  B1:    arc_case_ii_adapt_and_replace() — promote ghost to T2
 *  B2:    arc_case_iii_adapt_and_replace() — promote ghost to T2
 *
 * LRU mode:
 *  Move entry to MRU position of the LRU queue, so recently accessed entries
 *  are evicted last. Prevents actively-used entries from being evicted.
 *
 * @param[in,out] dir  Cache entry to promote (required)
 */
void dircache_promote(struct dir *dir)
{
    AFP_ASSERT(dir);

    if (arc_cache.enabled) {
        switch (dir->arc_list) {
        case ARC_T1:
        case ARC_T2:
            arc_case_i(dir);       /* Case I: T1→T2 or T2 MRU */
            break;

        case ARC_B1:
            arc_case_ii_adapt_and_replace(dir);   /* Case II: B1→T2 */
            break;

        case ARC_B2:
            arc_case_iii_adapt_and_replace(dir);  /* Case III: B2→T2 */
            break;

        default:
            break;  /* ARC_NONE: not in any list */
        }
    } else {
        /* LRU mode: move to MRU position (tail) to avoid premature eviction */
        if (dir->qidx_node) {
            queue_move_to_tail(index_queue, dir->qidx_node);
        }
    }
}

/*!
 * @brief Resolve a requested dircache size to the effective maximum
 *
 * Unset or below-minimum sizes use DEFAULT_DIRCACHE_SIZE, in-range
 * sizes round up to the next power of two, oversize requests clamp
 * to MAX_DIRCACHE_SIZE.
 *
 * @param[in] reqsize   requested maximum size from afp.conf
 *
 * @returns the effective maximum cache size
 */
unsigned int dircache_resolve_size(int reqsize)
{
    unsigned int size;

    if (reqsize > 0 && reqsize >= MIN_DIRCACHE_SIZE
            && reqsize <= MAX_DIRCACHE_SIZE) {
        size = MIN_DIRCACHE_SIZE;

        while (size < reqsize && size < MAX_DIRCACHE_SIZE) {
            size *= 2;
        }
    } else if (reqsize > MAX_DIRCACHE_SIZE) {
        size = MAX_DIRCACHE_SIZE;
        LOG(log_warning, logtype_afpd,
            "dircache_resolve_size: requested size %d exceeds maximum %d, using maximum",
            reqsize, MAX_DIRCACHE_SIZE);
    } else {
        size = DEFAULT_DIRCACHE_SIZE;

        if (reqsize > 0 && reqsize < MIN_DIRCACHE_SIZE) {
            LOG(log_warning, logtype_afpd,
                "dircache_resolve_size: requested size %d below minimum %d, using default %d",
                reqsize, MIN_DIRCACHE_SIZE, DEFAULT_DIRCACHE_SIZE);
        }
    }

    return size;
}

/*!
 * @brief Initialize the dircache and indexes
 *
 * This is called in child afpd initialization. Unset or below-minimum
 * sizes use DEFAULT_DIRCACHE_SIZE, in-range sizes round up to the next
 * power of two, oversize requests clamp to MAX_DIRCACHE_SIZE.
 * It initializes a hashtable which we use to store a directory cache in.
 * It also initializes two indexes:
 * - a DID/name index on the main dircache
 * - a queue index on the dircache (LRU mode) or four queues (ARC mode)
 *
 * @param[in] reqsize   requested maximum size from afp.conf
 *
 * @returns 0 on success, -1 on error
 */
int dircache_init(int reqsize)
{
    extern AFPObj *AFPobj;
    int use_arc = 0;
    unsigned int hash_size;

    /* Check if ARC mode dircache via configuration first */
    if (AFPobj && AFPobj->options.dircache_mode == 1) {
        use_arc = 1;
    }

    dircache_maxsize = dircache_resolve_size(reqsize);
    /* Determine hash table size based on mode:
     * LRU: hash_size = c (only cached entries)
     * ARC: hash_size = 2c (c cached + c ghosts per ARC paper) */
    hash_size = use_arc ? (dircache_maxsize * 2) : dircache_maxsize;
    LOG(log_info, logtype_afpd,
        "dircache_init: cache size: %u, hash size: %u, mode: %s",
        dircache_maxsize, hash_size, use_arc ? "ARC" : "LRU");

    if ((dircache = hash_create(hash_size, hash_comp_vid_did,
                                hash_vid_did)) == NULL) {
        return -1;
    }

    /* Initialize did/name index hashtable with same size */
    if ((index_didname = hash_create(hash_size, hash_comp_didname,
                                     hash_didname)) == NULL) {
        return -1;
    }

    if (use_arc) {
        /* Initialize ARC cache structures */
        if (arc_init(dircache_maxsize) != 0) {
            LOG(log_error, logtype_afpd, "dircache_init: ARC initialization failed");
            return -1;
        }
    } else {
        /* Initialize LRU queue (legacy mode) */
        if ((index_queue = queue_init()) == NULL) {
            return -1;
        } else {
            queue_count = 0;
        }

        LOG(log_info, logtype_afpd,
            "dircache_init: LRU mode enabled (size: %u)", dircache_maxsize);
    }

    /* Initialize invalid entries queue (used by both modes) */
    if ((invalid_dircache_entries = queue_init()) == NULL) {
        if (arc_cache.enabled) {
            arc_destroy();
        }

        return -1;
    }

    /* As long as directory.c hasn't got its own initializer call, we do it here.
     * Most numeric fields are set by C11 designated initializers in directory.c.
     * d_did uses htonl() which is not a compile-time constant, set here at runtime. */
    rootParent.d_did = DIRDID_ROOT_PARENT;
    rootParent.d_fullpath = bfromcstr("ROOT_PARENT");
    rootParent.d_m_name = bfromcstr("ROOT_PARENT");
    rootParent.d_u_name = rootParent.d_m_name;
    dircache_reset_validation_counter();

    /* Tier 2: Resource Fork data cache initialization */
    if (AFPobj) {
        rfork_cache_budget = (size_t)AFPobj->options.dircache_rfork_budget * 1024;
        rfork_max_entry_size = (size_t)AFPobj->options.dircache_rfork_maxentry * 1024;

        if (rfork_cache_budget > 0) {
            rfork_lru = queue_init();

            if (rfork_lru == NULL) {
                LOG(log_error, logtype_afpd,
                    "dircache_init: rfork_lru queue_init failed (OOM), "
                    "disabling rfork caching for this session");
                rfork_cache_budget = 0;
                rfork_max_entry_size = 0;
            } else {
                LOG(log_info, logtype_afpd,
                    "dircache_init: rfork cache enabled "
                    "(budget: %zu KB, max_entry: %zu KB)",
                    rfork_cache_budget / 1024, rfork_max_entry_size / 1024);
            }
        }
    }

    return 0;
}

/*!
 * @brief Log dircache statistics
 *
 * Includes hit ratio percentage for monitoring cache effectiveness,
 * validation-specific metrics to monitor performance impact of
 * the optimization changes, and username for tracking per-user stats.
 * Shows both expunged (caught by validation) and invalid_on_use (missed by validation).
 */
void log_dircache_stat(void)
{
    double hit_ratio = 0.0;
    double validation_ratio = 0.0;
    /* Memory accounting: struct dir size × high-water mark entry count.
     * This is the fixed-size allocation per entry; excludes variable-length
     * heap data (d_fullpath, d_m_name, d_u_name bstrings). */
    unsigned long cache_max_mem_kb =
        (queue_count_max * sizeof(struct dir)) / 1024;

    if (dircache_stat.lookups > 0) {
        hit_ratio = ((double)dircache_stat.hits / (double)dircache_stat.lookups) *
                    100.0;
    }

    /* validation_ratio = validations / (entries_returned_from_cache) * 100
     * For LRU: entries_returned = hits (no ghosts)
     */
    if (dircache_stat.hits > 0) {
        /* Thread-safe read of validation counter */
        uint64_t counter_value = __atomic_load_n(&validation_counter, __ATOMIC_SEQ_CST);
        validation_ratio = ((double)counter_value / (double)validation_freq()) /
                           (double)dircache_stat.hits * 100.0;
    }

    /* Get username from AFPobj if available. AFPobj->username is an array,
     * not a pointer so only need to check if AFPobj is non-null. */
    extern AFPObj *AFPobj;
    const char *username = (AFPobj
                            && AFPobj->username[0]) ? AFPobj->username : "unknown";

    if (arc_cache.enabled) {
        /* ARC mode statistics - includes all LRU baseline metrics plus ARC-specific */
        size_t total_cached = arc_cache.t1_size + arc_cache.t2_size;
        size_t total_ghosts = arc_cache.b1_size + arc_cache.b2_size;
        uint64_t total_arc_evictions = arc_cache.stats.evictions_t1 +
                                       arc_cache.stats.evictions_t2;
        double freq_bias = (total_cached > 0) ?
                           ((double)arc_cache.t2_size / (double)total_cached) * 100.0 : 0.0;
        double miss_ratio = (dircache_stat.lookups > 0) ?
                            ((double)dircache_stat.misses / (double)dircache_stat.lookups) * 100.0 : 0.0;
        /* Safe read of validation counters
         * validation_ratio = validations / (entries_returned_from_cache) * 100
         * For ARC: entries_returned = hits + ghost_hits (both returned from cache)
         */
        uint64_t validations_performed = 0;
        uint64_t entries_returned = dircache_stat.hits + dircache_stat.ghost_hits;

        if (entries_returned > 0) {
            uint64_t counter_value = __atomic_load_n(&validation_counter, __ATOMIC_SEQ_CST);
            validations_performed = counter_value / validation_freq();
            validation_ratio = ((double)counter_value / (double)validation_freq()) /
                               (double)entries_returned * 100.0;
        }

        /* Main statistics line - shows cache hits, ghost hits, and true misses separately */
        double ghost_hit_ratio = (dircache_stat.lookups > 0) ?
                                 ((double)dircache_stat.ghost_hits / (double)dircache_stat.lookups) * 100.0 :
                                 0.0;
        double total_beneficial = (dircache_stat.lookups > 0) ?
                                  ((double)(dircache_stat.hits + dircache_stat.ghost_hits) /
                                   (double)dircache_stat.lookups) * 100.0 : 0.0;
        LOG(log_info, logtype_afpd,
            "dircache statistics (ARC): (user: %s) "
            "entries: %zu, ghost_entries: %zu, max_entries: %lu (%lu KB), config_max_entries: %zu, "
            "lookups: %llu, hits: %llu (%.1f%%), ghost_hits: %llu (%.1f%%), total_hits: (%.1f%%), misses: %llu (%.1f%%), "
            "validations: %llu (%.1f%%), "
            "added: %llu, removed: %llu, expunged: %llu, invalid_on_use: %llu, "
            "evicted: %llu, covered_cancelled: %llu, validation_freq: %u",
            username,
            total_cached,
            total_ghosts,
            queue_count_max,
            cache_max_mem_kb,
            arc_cache.c,
            dircache_stat.lookups,
            dircache_stat.hits, hit_ratio,
            dircache_stat.ghost_hits,
            ghost_hit_ratio,
            total_beneficial,
            dircache_stat.misses,
            miss_ratio,
            validations_performed,
            validation_ratio,
            dircache_stat.added,
            dircache_stat.removed,
            dircache_stat.expunged,
            dircache_stat.invalid_on_use,
            total_arc_evictions,
            dircache_stat.covered_cancelled,
            validation_freq());
        /* ARC-specific details: ghost hits breakdown and learning metrics */
        LOG(log_info, logtype_afpd,
            "ARC ghost performance: (user: %s) ghost_hits: %llu (%.1f%%), "
            "ghost_hits(B1=%llu, B2=%llu), learning_benefit: (%.1f%%)",
            username,
            dircache_stat.ghost_hits, ghost_hit_ratio,
            arc_cache.stats.ghost_hits_b1,
            arc_cache.stats.ghost_hits_b2,
            ghost_hit_ratio);  /* Learning benefit (wouldn't have been cached in LRU) */
        /* ARC table state - current snapshot of all four lists */
        LOG(log_info, logtype_afpd,
            "ARC table state: (user: %s) T1=%zu (recent/cached), T2=%zu (frequent/cached), "
            "B1=%zu (recent/ghost), B2=%zu (frequent/ghost), "
            "total_cached=%zu/%zu, total_ghosts=%zu, freq_bias: (%.1f%%)",
            username,
            arc_cache.t1_size, arc_cache.t2_size,
            arc_cache.b1_size, arc_cache.b2_size,
            total_cached, arc_cache.c, total_ghosts,
            freq_bias);
        /* ARC adaptation parameters - shows how cache is tuning itself */
        LOG(log_info, logtype_afpd,
            "ARC adaptation: (user: %s) p=%zu/%zu (%.1f%% target for T1), "
            "p_range=[%zu,%zu], adaptations=%llu (increases=%llu, decreases=%llu)",
            username,
            arc_cache.p, arc_cache.c,
            (arc_cache.c > 0) ? ((double)arc_cache.p / arc_cache.c * 100.0) : 0.0,
            arc_cache.stats.p_min, arc_cache.stats.p_max,
            arc_cache.stats.adaptations,
            arc_cache.stats.p_increases,
            arc_cache.stats.p_decreases);
        /* ARC operations breakdown - detailed operation counters */
        LOG(log_info, logtype_afpd,
            "ARC operations: (user: %s) hits(T1=%llu, T2=%llu), "
            "promotions(T1→T2=%llu), evictions(T1=%llu, T2=%llu)",
            username,
            arc_cache.stats.hits_t1,
            arc_cache.stats.hits_t2,
            arc_cache.stats.promotions_t1_to_t2,
            arc_cache.stats.evictions_t1,
            arc_cache.stats.evictions_t2);
    } else {
        /* LRU mode statistics (no ghost_hits in LRU, should always be 0) */
        double miss_ratio = (dircache_stat.lookups > 0) ?
                            ((double)dircache_stat.misses / (double)dircache_stat.lookups) * 100.0 : 0.0;
        LOG(log_info, logtype_afpd,
            "dircache statistics (LRU): (user: %s) "
            "entries: %lu, max_entries: %lu (%lu KB), config_max_entries: %u, lookups: %llu, hits: %llu (%.1f%%), misses: %llu (%.1f%%), "
            "validations: %llu (%.1f%%), "
            "added: %llu, removed: %llu, expunged: %llu, invalid_on_use: %llu, evicted: %llu, "
            "covered_cancelled: %llu, validation_freq: %u",
            username,
            queue_count,
            queue_count_max,
            cache_max_mem_kb,
            dircache_maxsize,
            dircache_stat.lookups,
            dircache_stat.hits, hit_ratio,
            dircache_stat.misses,
            miss_ratio,
            __atomic_load_n(&validation_counter,
                            __ATOMIC_SEQ_CST) / validation_freq(), validation_ratio,
            dircache_stat.added,
            dircache_stat.removed,
            dircache_stat.expunged,
            dircache_stat.invalid_on_use,
            dircache_stat.evicted,
            dircache_stat.covered_cancelled,
            validation_freq());
    }

    /* Cross-process dircache hint statistics */
    LOG(log_info, logtype_afpd,
        "dircache statistics (hints): (user: %s) sent: %llu, dropped: %llu, received: %llu, acted_on: %llu, no_match: %llu",
        username,
        ipc_get_hints_sent(),
        ipc_get_hints_dropped(),
        cache_hint_stat.hints_received,
        cache_hint_stat.hints_acted_on,
        cache_hint_stat.hints_no_match);
    /* AD cache statistics (Tier 1) — from ad_cache.c extern counters */
    double ad_hit_ratio = 0.0;
    unsigned long long ad_total = ad_cache_hits + ad_cache_misses + ad_cache_no_ad;

    if (ad_total > 0) {
        ad_hit_ratio = ((double)(ad_cache_hits + ad_cache_no_ad) /
                        (double)ad_total) * 100.0;
    }

    LOG(log_info, logtype_afpd,
        "dircache statistics (AD): (user: %s) hits: %llu, misses: %llu, no_ad: %llu, hit_ratio: %.1f%%",
        username, ad_cache_hits, ad_cache_misses, ad_cache_no_ad,
        ad_hit_ratio);
    LOG(log_info, logtype_afpd,
        "dircache statistics (EA): (user: %s) hits: %llu, misses: %llu, "
        "stored: %llu, oversize: %llu, dropped: %llu, absent: %llu",
        username, ea_cache_stat.hits, ea_cache_stat.misses,
        ea_cache_stat.stored, ea_cache_stat.oversize, ea_cache_stat.dropped,
        ea_cache_stat.absent);
    offcnt_log_stats(username);

    /* Tier 2: Resource Fork data cache statistics — only when enabled */
    if (rfork_cache_budget > 0) {
        double rfork_hit_ratio = (rfork_stat_lookups > 0) ?
                                 ((double)rfork_stat_hits /
                                  (double)rfork_stat_lookups) * 100.0 : 0.0;
        double rfork_miss_ratio = (rfork_stat_lookups > 0) ?
                                  ((double)rfork_stat_misses /
                                   (double)rfork_stat_lookups) * 100.0 : 0.0;
        LOG(log_info, logtype_afpd,
            "dircache statistics (rfork): (user: %s) "
            "entries: %u, peak: %zu MB (%.1f%%), budget: %zu MB, "
            "lookups: %llu, hits: %llu (%.1f%%), misses: %llu (%.1f%%), "
            "added: %llu, evicted: %llu, invalidated: %llu",
            username,
            rfork_lru_count,
            rfork_stat_used_max / (1024 * 1024),
            (double)rfork_stat_used_max / rfork_cache_budget * 100.0,
            rfork_cache_budget / (1024 * 1024),
            rfork_stat_lookups,
            rfork_stat_hits, rfork_hit_ratio,
            rfork_stat_misses, rfork_miss_ratio,
            rfork_stat_added,
            rfork_stat_evicted,
            rfork_stat_invalidated);
    }
}

/*!
 * @brief Shutdown the rfork cache — free remaining RFork LRU nodes and sentinel
 *
 * Called from the child shutdown path after log_dircache_stat().
 * Frees the qnodes (rfork data buffers are reclaimed by exit()) and the LRU sentinel.
 */
void dircache_rfork_shutdown(void)
{
    if (rfork_lru != NULL) {
        /* Free remaining LRU nodes. struct dir entries still exist but
         * the process is about to exit — just unlink and free each qnode. */
        while (rfork_lru->next != rfork_lru) {
            qnode_t *head = rfork_lru->next;
            qnode_t *next = head->next;
            rfork_lru->next = next;
            next->prev = rfork_lru;
            free(head);

            if (rfork_lru_count > 0) {
                rfork_lru_count--;
            }
        }

        free(rfork_lru);
        rfork_lru = NULL;
    }
}

/*!
 * @brief Dump dircache to /tmp/dircache.PID
 */
void dircache_dump(void)
{
    char tmpnam[MAXPATHLEN + 1];
    FILE *dump;
    qnode_t *n = NULL;
    hnode_t *hn;
    hscan_t hs;
    const struct dir *dir;
    int i;
    LOG(log_warning, logtype_afpd, "Dumping directory cache...");
    snprintf(tmpnam, sizeof(tmpnam) - 1, "%s/dircache.%u", tmpdir(),
             (unsigned int)getpid());

    if ((dump = fopen(tmpnam, "w+")) == NULL) {
        LOG(log_error, logtype_afpd, "dircache_dump: %s", strerror(errno));
        return;
    }

    setbuf(dump, NULL);

    /* Header with mode information */
    if (arc_cache.enabled) {
        fprintf(dump, "Directory Cache Mode: ARC (Adaptive Replacement Cache)\n");
        fprintf(dump, "Cache size (c): %zu\n", arc_cache.c);
        fprintf(dump, "Target T1 size (p): %zu (%.1f%%)\n",
                arc_cache.p,
                arc_cache.c > 0 ? ((double)arc_cache.p / (double)arc_cache.c) * 100.0 : 0.0);
        fprintf(dump, "T1: %zu, T2: %zu, B1: %zu, B2: %zu\n",
                arc_cache.t1_size, arc_cache.t2_size,
                arc_cache.b1_size, arc_cache.b2_size);
        fprintf(dump, "Total cached: %zu, Total ghosts: %zu\n\n",
                arc_cache.t1_size + arc_cache.t2_size,
                arc_cache.b1_size + arc_cache.b2_size);
    } else {
        fprintf(dump, "Directory Cache Mode: LRU (Least Recently Used)\n");
        fprintf(dump, "Number of cache entries in LRU queue: %lu\n", queue_count);
        fprintf(dump, "Configured maximum cache size: %u\n\n", dircache_maxsize);
    }

    /* Rfork cache header */
    if (rfork_cache_budget > 0) {
        fprintf(dump, "Rfork Cache: budget=%zu KB, used=%zu KB (%.1f%%), "
                      "entries=%u, max_entry=%zu KB\n\n",
                rfork_cache_budget / 1024,
                rfork_cache_used / 1024,
                (double)rfork_cache_used / (double)rfork_cache_budget * 100.0,
                rfork_lru_count,
                rfork_max_entry_size / 1024);
    }

    fprintf(dump, "Primary CNID index:\n");
    fprintf(dump, "       VID     DID    CNID STAT PATH\n");
    fprintf(dump,
            "====================================================================\n");
    hash_scan_begin(&hs, dircache);
    i = 1;

    while ((hn = hash_scan_next(&hs))) {
        dir = hnode_get(hn);
        const char *ad_cache_state;

        if (dir->dcache_rlen >= 0) {
            ad_cache_state = "cached";
        } else if (dir->dcache_rlen == AD_RLEN_UNKNOWN) {
            ad_cache_state = "unloaded";
        } else if (dir->dcache_rlen == AD_RLEN_RFORK_ONLY) {
            ad_cache_state = "rfork";
        } else {
            ad_cache_state = "absent";
        }

        const char *rfork_state = dir->dcache_rfork_buf ? "CACHED" : "-";
        fprintf(dump, "%05u: %3u  %6u  %6u %s  rlen:%-6lld ad:%-8s rf:%-6s  %s\n",
                i++,
                ntohs(dir->d_vid),
                ntohl(dir->d_pdid),
                ntohl(dir->d_did),
                dir->d_flags & DIRF_ISFILE ? "f" : "d",
                (long long)dir->dcache_rlen,
                ad_cache_state,
                rfork_state,
                cfrombstr(dir->d_fullpath));
    }

    fprintf(dump, "\nSecondary DID/name index:\n");
    fprintf(dump, "       VID     DID    CNID STAT PATH\n");
    fprintf(dump,
            "====================================================================\n");
    hash_scan_begin(&hs, index_didname);
    i = 1;

    while ((hn = hash_scan_next(&hs))) {
        dir = hnode_get(hn);
        fprintf(dump, "%05u: %3u  %6u  %6u %s    %s\n",
                i++,
                ntohs(dir->d_vid),
                ntohl(dir->d_pdid),
                ntohl(dir->d_did),
                dir->d_flags & DIRF_ISFILE ? "f" : "d",
                cfrombstr(dir->d_fullpath));
    }

    if (arc_cache.enabled) {
        /* ARC mode: Show T1, T2, B1, B2 lists separately */
        fprintf(dump, "\nT1 List (Recent, size=%zu, target_p=%zu):\n",
                arc_cache.t1_size, arc_cache.p);
        fprintf(dump, "       VID     DID    CNID STAT PATH\n");
        fprintf(dump,
                "====================================================================\n");
        n = arc_cache.t1->next;
        i = 1;

        while (n != arc_cache.t1) {
            dir = (struct dir *)n->data;
            fprintf(dump, "%05u: %3u  %6u  %6u %s    %s\n",
                    i++,
                    ntohs(dir->d_vid),
                    ntohl(dir->d_pdid),
                    ntohl(dir->d_did),
                    dir->d_flags & DIRF_ISFILE ? "f" : "d",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(ghost)");
            n = n->next;
        }

        fprintf(dump, "\nT2 List (Frequent, size=%zu):\n", arc_cache.t2_size);
        fprintf(dump, "       VID     DID    CNID STAT PATH\n");
        fprintf(dump,
                "====================================================================\n");
        n = arc_cache.t2->next;
        i = 1;

        while (n != arc_cache.t2) {
            dir = (struct dir *)n->data;
            fprintf(dump, "%05u: %3u  %6u  %6u %s    %s\n",
                    i++,
                    ntohs(dir->d_vid),
                    ntohl(dir->d_pdid),
                    ntohl(dir->d_did),
                    dir->d_flags & DIRF_ISFILE ? "f" : "d",
                    dir->d_fullpath ? cfrombstr(dir->d_fullpath) : "(ghost)");
            n = n->next;
        }

        fprintf(dump, "\nB1 List (Ghost/Recent, size=%zu):\n", arc_cache.b1_size);
        fprintf(dump, "       VID     DID    CNID STAT NAME\n");
        fprintf(dump,
                "====================================================================\n");
        n = arc_cache.b1->next;
        i = 1;

        while (n != arc_cache.b1) {
            dir = (struct dir *)n->data;
            fprintf(dump, "%05u: %3u  %6u  %6u %s    %s (GHOST)\n",
                    i++,
                    ntohs(dir->d_vid),
                    ntohl(dir->d_pdid),
                    ntohl(dir->d_did),
                    dir->d_flags & DIRF_ISFILE ? "f" : "d",
                    dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
            n = n->next;
        }

        fprintf(dump, "\nB2 List (Ghost/Frequent, size=%zu):\n", arc_cache.b2_size);
        fprintf(dump, "       VID     DID    CNID STAT NAME\n");
        fprintf(dump,
                "====================================================================\n");
        n = arc_cache.b2->next;
        i = 1;

        while (n != arc_cache.b2) {
            dir = (struct dir *)n->data;
            fprintf(dump, "%05u: %3u  %6u  %6u %s    %s (GHOST)\n",
                    i++,
                    ntohs(dir->d_vid),
                    ntohl(dir->d_pdid),
                    ntohl(dir->d_did),
                    dir->d_flags & DIRF_ISFILE ? "f" : "d",
                    dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
            n = n->next;
        }
    } else {
        /* LRU mode: Show single queue */
        fprintf(dump, "\nLRU Queue:\n");
        fprintf(dump, "       VID     DID    CNID STAT PATH\n");
        fprintf(dump,
                "====================================================================\n");
        n = index_queue ? index_queue->next : NULL;
        i = 1;

        while (n != NULL && n != index_queue && i <= (int)queue_count) {
            dir = (struct dir *)n->data;
            fprintf(dump, "%05u: %3u  %6u  %6u %s    %s\n",
                    i,
                    ntohs(dir->d_vid),
                    ntohl(dir->d_pdid),
                    ntohl(dir->d_did),
                    dir->d_flags & DIRF_ISFILE ? "f" : "d",
                    cfrombstr(dir->d_fullpath));
            n = n->next;
            i++;
        }
    }

    fprintf(dump, "\n");
    fflush(dump);
    fclose(dump);
    return;
}

/*!
 * @brief Reset validation counter for consistent testing
 *
 * Resets the global validation counter to ensure predictable
 * validation patterns between test runs or configuration changes.
 */
void dircache_reset_validation_counter(void)
{
    /* Thread-safe reset using compiler builtins */
    (void)__atomic_exchange_n(&validation_counter, 0, __ATOMIC_SEQ_CST);
    LOG(log_debug, logtype_afpd, "dircache: validation counter reset");
}

/***********************************************************************************
 * Cross-process dircache hint receiver (parent→child via dedicated hint pipe)
 *
 * Bulk framed read: single read() drains up to MAX_HINTS_PER_CYCLE hints,
 * then parses in 22-byte (IPC_HEADERLEN + payload) increments.
 ***********************************************************************************/

#define MAX_HINTS_PER_CYCLE 32
#define HINT_READ_BUF_SIZE  (MAX_HINTS_PER_CYCLE * \
    (IPC_HEADERLEN + sizeof(struct ipc_cache_hint_payload)))

/*!
 * @brief Apply the dircache invalidation hints that sibling afpd processes sent
 *
 * The DSI command loop calls it after every AFP command. Each call reads the
 * hint pipe without blocking and applies up to 32 hints, the
 * MAX_HINTS_PER_CYCLE limit. A partial message waits for the next call. End
 * of file means the master closed the pipe, so the call closes its end and
 * later calls return at once; a worker whose session parent ended ends the
 * session instead.
 *
 * The lookup uses hash_lookup on the DID index, because
 * dircache_search_by_did drops file entries and hints cover files too.
 * CACHE_HINT_REFRESH stats the entry and refreshes it with dir_modify, or
 * removes it with its children when the stat fails. CACHE_HINT_DELETE
 * removes the entry. CACHE_HINT_DELETE_CHILDREN stats the entry too: a
 * failed stat removes it with its children, else dir_modify refreshes it and
 * the children's removal is deferred where the entry keeps its inode, as
 * dir_modify defers it for one that takes another. A miss still purges a pfd
 * slot for the directory events.
 *
 * CACHE_HINT_VOLUME_RESET ends the session with SIGTERM once an open volume's
 * database shows a reset; the client reconnects to the rebuilt CNID table.
 *
 * @param[in,out] obj  session object holding the hint pipe
 */
void process_cache_hints(AFPObj *obj)
{
    static char buf[HINT_READ_BUF_SIZE];
    static size_t carry = 0;  /* bytes carried over from previous read */
    const size_t msg_size = IPC_HEADERLEN + sizeof(struct ipc_cache_hint_payload);
    struct stat st;
    int hints_processed = 0;

    if (obj->hint_fd < 0) {
        return;
    }

    /* Read into buffer after any carried-over partial message bytes */
    ssize_t n = read(obj->hint_fd, buf + carry, sizeof(buf) - carry);

    if (n == 0) {
        /* without a parent death signal, a worker outlives its watching
         * parent; the master closes this pipe's write end as it reaps it */
        if (obj->pid != getpid() && getppid() != obj->pid) {
            LOG(log_error, logtype_afpd,
                "process_cache_hints: the session's parent %d ended; the "
                "session ends", (int)obj->pid);
            obj->exit(EXITERR_SYS);
        }

        /*
         * EOF: parent write end closed. This is expected during parent
         * shutdown/restart, but can also happen if the parent crashed.
         */
        LOG(log_info, logtype_afpd,
            "process_cache_hints: hint pipe closed (parent exiting/restarting)");
        close(obj->hint_fd);
        obj->hint_fd = -1;
        carry = 0;
        return;
    }

    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }

        LOG(log_error, logtype_afpd,
            "process_cache_hints: read error: %s", strerror(errno));
        carry = 0;
        return;
    }

    size_t total = carry + (size_t)n;
    size_t offset = 0;

    while (offset + msg_size <= total
            && hints_processed < MAX_HINTS_PER_CYCLE) {
        struct ipc_cache_hint_payload hint;
        memcpy(&hint, buf + offset + IPC_HEADERLEN, sizeof(hint));
        offset += msg_size;
        cache_hint_stat.hints_received++;

        /* Resolved by tag, not vid: vid is per-process, so acting on it here
         * could end a session whose CNIDs are fine. The tag travels in the
         * otherwise unused cnid field. */
        if (hint.event == CACHE_HINT_VOLUME_RESET) {
            uint32_t reset_tag = ntohl(hint.cnid);
            struct vol *reset_vol = NULL;

            /* Tag 0 means "no UUID"; matching it would end sessions on
             * every UUID-less volume */
            if (reset_tag != 0) {
                for (struct vol *v = getvolumes(); v; v = v->v_next) {
                    if ((v->v_flags & AFPVOL_OPEN)
                            && cnid_volume_tag(v) == reset_tag) {
                        reset_vol = v;
                        break;
                    }
                }
            }

            /* the volume's own database confirms the reset */
            if (!reset_vol || cnid_was_reset(reset_vol->v_cdb) != 1) {
                cache_hint_stat.hints_no_match++;
                continue;
            }

            cache_hint_stat.hints_acted_on++;
            /* hints_processed counts hints that changed state */
            hints_processed++;
            LOG(log_warning, logtype_afpd,
                "process_cache_hints: CNID table for volume '%s' was reset, "
                "disconnecting so the client picks up the rebuilt table",
                reset_vol->v_path);
            /* Not cnid_volume_reset(): re-broadcasting would loop */
            raise(SIGTERM);
            /* The remaining hints mend a cache this session no longer has */
            break;
        }

        /* Resolve volume from vid (already network byte order).
         * Cannot be const — passed to dir_remove/dir_modify which take non-const vol. */
        struct vol *vol = getvolbyvid(hint.vid); // NOSONAR

        if (!vol) {
            cache_hint_stat.hints_no_match++;
            continue;
        }

        if (hint.cnid == CNID_INVALID || ntohl(hint.cnid) < CNID_START) {
            cache_hint_stat.hints_no_match++;
            continue;
        }

        /* Direct hash lookup to find entry in our local dircache.
         * Uses hash_lookup() instead of dircache_search_by_did() because
         * the latter removes file entries (DIRF_ISFILE check). */
        struct dir key = { .d_vid = vol->v_vid, .d_did = hint.cnid };
        hnode_t *hn = hash_lookup(dircache, &key);

        if (!hn) {
            /* Entry already evicted locally, but a pfd slot keyed on this
             * DID may survive it. Only directory-capable events consult:
             * CACHE_HINT_DELETE is sent exclusively for file deletions
             * (sender invariant), so file-delete storms cost zero scans. */
            if (hint.event == CACHE_HINT_DELETE_CHILDREN
                    || hint.event == CACHE_HINT_REFRESH) {
                pfd_purge(vol->v_vid, hint.cnid);
            }

            cache_hint_stat.hints_no_match++;
            continue;
        }

        struct dir *entry = hnode_get(hn);

        cache_hint_stat.hints_acted_on++;

        switch (hint.event) {
        case CACHE_HINT_REFRESH:

            /* ostat + dir_modify — unified handling for files and directories.
             * DCMOD_AD_INV unconditionally invalidates AD cache because the hint
             * is an authoritative signal metadata changed. ctime has second
             * granularity and misses sub-second cross-client changes.
             * DCMOD_NO_PROMOTE prevents ARC promotion from cross-process hints. */
            if (ostat(cfrombstr(entry->d_fullpath), &st, vol_syml_opt(vol)) != 0) {
                /* Entry gone or renamed — old path invalid, remove from cache */
                dir_remove_tree(vol, entry, 0);
            } else {
                dir_modify(vol, entry, &(struct dir_modify_args) {
                    .flags = DCMOD_STAT | DCMOD_AD_INV | DCMOD_NO_PROMOTE,
                    .st = &st
                });
            }

            break;

        case CACHE_HINT_DELETE:
            dir_remove(vol, entry, 0);
            break;

        case CACHE_HINT_DELETE_CHILDREN:
            if (ostat(cfrombstr(entry->d_fullpath), &st, vol_syml_opt(vol)) != 0) {
                dir_remove_tree(vol, entry, 0);
            } else {
                const ino_t ino = entry->dcache_ino;
                dir_modify(vol, entry, &(struct dir_modify_args) {
                    .flags = DCMOD_STAT | DCMOD_NO_PROMOTE,
                    .st = &st
                });

                /* an entry that dir_modify() moved to another object or
                 * removed lost its children there */
                if (entry->d_did != CNID_INVALID && entry->dcache_ino == ino) {
                    dircache_remove_children_defer(vol, entry);
                }
            }

            break;

        default:
            LOG(log_warning, logtype_afpd,
                "process_cache_hints: unknown hint event %u for did:%u",
                hint.event, ntohl(hint.cnid));
            cache_hint_stat.hints_no_match++;
            break;
        }

        hints_processed++;
    }

    /* Carry over any trailing partial message bytes for the next read */
    carry = total - offset;

    if (carry > 0) {
        memmove(buf, buf + offset, carry);
    }

    if (hints_processed > 0) {
        LOG(log_debug, logtype_afpd,
            "process_cache_hints: processed %d hints this cycle",
            hints_processed);
    }
}

/*!
 * @brief Report that a cache entry was invalid when actually used
 *
 * This function should be called when a cached directory entry that was
 * returned without validation (for performance) turns out to be invalid
 * when actually accessed (e.g., file doesn't exist, has been modified, etc).
 * This helps track the effectiveness of the validation frequency setting.
 *
 * @param[in] dir  The directory entry that was found to be invalid
 */
void dircache_report_invalid_entry(struct dir *dir)
{
    if (dir) {
        /* Increment for every cache refresh event */
        dircache_stat.invalid_on_use++;
        LOG(log_debug, logtype_afpd,
            "dircache: cache refresh required for \"%s\"",
            dir->d_u_name ? cfrombstr(dir->d_u_name) : "(null)");
    }
}

/********************************************************
 * Deferred cleanup functions (idle worker support)
 ********************************************************/

/*!
 * @brief Queue a deferred dircache_remove_children scan for dir
 *
 * The enqueue costs constant time, and the idle worker runs the hash scan
 * while afpd waits in poll. The job stores the full path of dir byte for
 * byte, with its volume, depth, and enqueue sequence number. Without an active
 * idle worker, with a full queue, or when malloc fails, the call runs
 * dircache_remove_children at once instead. A NULL dir, a file, or a dir
 * without a full path needs nothing.
 *
 * @param[in] vol  volume of dir
 * @param[in] dir  directory whose children leave the cache, or NULL
 */
void dircache_remove_children_defer(const struct vol *vol, struct dir *dir)
{
    if (!dir || !dir->d_fullpath || (dir->d_flags & DIRF_ISFILE)) {
        return;
    }

    /* Fallback if worker not running or queue full */
    if (!iw_is_active() || deferred_count >= MAX_DEFERRED_CLEANUPS) {
        if (iw_is_active() && deferred_count >= MAX_DEFERRED_CLEANUPS) {
            LOG(log_warning, logtype_afpd,
                "dircache_remove_children_defer: deferred queue full (%d/%d), "
                "falling back to synchronous removal for \"%s\"",
                deferred_count, MAX_DEFERRED_CLEANUPS,
                cfrombstr(dir->d_fullpath));
        }

        dircache_remove_children(vol, dir);
        return;
    }

    struct deferred_cleanup *dc = &deferred_queue[deferred_tail];

    /* Byte-exact copy: length from the bstring, no NUL scan, raw memcmp
     * identity everywhere downstream */
    size_t plen = (size_t)blength(dir->d_fullpath);
    const char *pdata = bdata(dir->d_fullpath);

    if (!pdata) {
        dircache_remove_children(vol, dir);
        return;
    }

    dc->parent_path = malloc(plen + 1);

    if (!dc->parent_path) {
        dircache_remove_children(vol, dir);
        return;
    }

    memcpy(dc->parent_path, pdata, plen);
    dc->parent_path[plen] = '\0';
    dc->parent_len = plen;
    dc->v_vid = vol->v_vid;
    dc->chain_idx = 0;
    dc->seq = deferred_seq++;
    dc->depth = 0;

    for (size_t bi = 0; bi < plen; bi++) {
        if (dc->parent_path[bi] == '/') {
            dc->depth++;
        }
    }

    if (deferred_count == 0) {
        deferred_depth_min = dc->depth;
        deferred_depth_max = dc->depth;
    } else {
        if (dc->depth < deferred_depth_min) {
            deferred_depth_min = dc->depth;
        }

        if (dc->depth > deferred_depth_max) {
            deferred_depth_max = dc->depth;
        }
    }

    deferred_tail = (deferred_tail + 1) % MAX_DEFERRED_CLEANUPS;
    deferred_count++;
    iw_note_work();
    LOG(log_debug, logtype_afpd,
        "dircache_remove_children_defer: queued \"%s\" (%d pending)",
        cfrombstr(dir->d_fullpath), deferred_count);
}

static void deferred_job_kill(int idx);
static void deferred_compact_head(void);

/*!
 * @brief Finish every deferred child scan of a closing volume at once
 *
 * The afp_closevol handler calls it before the volume structures go away,
 * while the idle worker is dormant. The call drops the active job cursor and
 * the covering memo when they belong to the volume. It also drops any batch in
 * progress, because the jobs it retires invalidate the batch member index. It
 * then scans the dircache for each job of the volume and frees the entries
 * below the job path, except curdir.
 *
 * @param[in] vid  v_vid of the closing volume
 */
void dircache_flush_deferred_for_vol(uint16_t vid)
{
    if (deferred_active >= 0 &&
            deferred_queue[deferred_active].v_vid == vid) {
        deferred_active = -1;
    }

    /* Flush kills slots, invalidating an in-flight batch's member index
     * and the covering memo for this volume — drop both; kills are
     * idempotent so a restarted batch is correct */
    deferred_batch_active = 0;
    deferred_batch_n = 0;

    if (deferred_cover_path && deferred_cover_vid == vid) {
        free(deferred_cover_path);
        deferred_cover_path = NULL;
        deferred_cover_len = 0;
    }

    int remaining = deferred_count;

    for (int i = 0; i < remaining; i++) {
        int idx = (deferred_head + i) % MAX_DEFERRED_CLEANUPS;

        if (deferred_queue[idx].v_vid == vid) {
            if (deferred_queue[idx].parent_path) {
                const struct vol *vol = getvolbyvid(vid);

                if (vol) {
                    hscan_t hs;
                    hnode_t *hn;
                    hash_scan_begin(&hs, dircache);

                    while ((hn = hash_scan_next(&hs)) != NULL) {
                        struct dir *entry = hnode_get(hn);

                        if (entry == curdir || entry->d_did == CNID_INVALID
                                || entry->d_fullpath == NULL) {
                            continue;
                        }

                        const char *ep = cfrombstr(entry->d_fullpath);

                        if (ep != NULL
                                && (size_t)blength(entry->d_fullpath) > deferred_queue[idx].parent_len
                                && memcmp(ep, deferred_queue[idx].parent_path,
                                          deferred_queue[idx].parent_len) == 0
                                && ep[deferred_queue[idx].parent_len] == '/') {
                            /* NOSHRINK inside dir_remove_and_free keeps the scan valid */
                            dir_remove_and_free(vol, entry);
                        }
                    }
                }
            }

            deferred_job_kill(idx);
        }
    }

    /* Compact: advance head past any dead entries */
    deferred_compact_head();
    /* Slot retirement for the closing volume lives in closevol(), which
     * every close path (afp_closevol, logout's close_all_vol) runs. */
}

/*!
 * @brief Whether deferred child scans wait in the queue
 *
 * The idle worker calls it to decide whether it has work.
 *
 * @returns nonzero when the queue holds jobs, 0 otherwise
 */
int dircache_has_deferred_work(void)
{
    return deferred_count > 0;
}

/*!
 * @brief Retire a deferred job slot without running its scan
 *
 * The callers retire jobs of a closing volume and jobs that a finished scan
 * already covers. The slot keeps its place in the ring until the head moves
 * past it.
 *
 * @param[in] idx  slot index in the deferred queue
 */
static void deferred_job_kill(int idx)
{
    free(deferred_queue[idx].parent_path);
    deferred_queue[idx].parent_path = NULL;
    deferred_queue[idx].v_vid = 0;
}

/*!
 * @brief Advance deferred_head past dead slots, keeping count consistent.
 */
static void deferred_compact_head(void)
{
    while (deferred_count > 0 &&
            deferred_queue[deferred_head].parent_path == NULL) {
        deferred_queue[deferred_head].v_vid = 0;
        deferred_head = (deferred_head + 1) % MAX_DEFERRED_CLEANUPS;
        deferred_count--;
    }
}

/*!
 * @brief Whether path lies strictly below parent_path
 *
 * The test compares bytes and requires a slash right after the parent prefix,
 * so "/A/BC" does not count as a child of "/A/B".
 *
 * @param[in] path         candidate path, or NULL
 * @param[in] len          bytes in path
 * @param[in] parent_path  parent path
 * @param[in] parent_len   bytes in parent_path
 * @returns 1 for a strict descendant, 0 otherwise
 */
static int path_is_strict_child(const char *path, size_t len,
                                const char *parent_path, size_t parent_len)
{
    return path && len > parent_len &&
           memcmp(path, parent_path, parent_len) == 0 &&
           path[parent_len] == '/';
}

/*!
 * @brief Remember a finished scan as the covering memo
 *
 * Jobs popped afterwards for the same path or a path below it need no
 * separate scan when they entered the queue before the scan started. When
 * malloc fails, no memo remains.
 *
 * @param[in] done      job whose scan finished
 * @param[in] scan_seq  enqueue sequence number at the start of the scan
 */
static void deferred_cover_set(const struct deferred_cleanup *done,
                               unsigned int scan_seq)
{
    free(deferred_cover_path);
    deferred_cover_path = malloc(done->parent_len + 1);

    if (!deferred_cover_path) {
        deferred_cover_len = 0;
        return;
    }

    memcpy(deferred_cover_path, done->parent_path, done->parent_len);
    deferred_cover_path[done->parent_len] = '\0';
    deferred_cover_len = done->parent_len;
    deferred_cover_vid = done->v_vid;
    deferred_cover_seq = scan_seq;
}

/*!
 * @brief Whether the covering memo makes a popped job redundant
 *
 * The job must belong to the memo volume, carry the memo path or a path
 * strictly below it, and predate the memo scan. The sequence test counts an
 * unsigned difference of 0x80000000 or more as earlier, so the test stays
 * defined across wraparound.
 *
 * @param[in] j  popped job
 * @returns 1 when the memo scan already purged the entries of the job, 0
 *          otherwise
 */
static int deferred_cover_drops(const struct deferred_cleanup *j)
{
    return deferred_cover_path &&
           (j->seq - deferred_cover_seq) >= 0x80000000u &&
           j->v_vid == deferred_cover_vid &&
           (j->parent_len == deferred_cover_len
            ? memcmp(j->parent_path, deferred_cover_path,
                     deferred_cover_len) == 0
            : path_is_strict_child(j->parent_path, j->parent_len,
                                   deferred_cover_path,
                                   deferred_cover_len));
}

/*!
 * @brief Compact deferred_tail backwards past dead slots.
 *
 * LIFO consumption retires slots at the tail; head compaction still
 * handles slots killed by the volume flush.
 */
static void deferred_compact_tail(void)
{
    while (deferred_count > 0) {
        int last = (deferred_tail + MAX_DEFERRED_CLEANUPS - 1)
                   % MAX_DEFERRED_CLEANUPS;

        if (deferred_queue[last].parent_path != NULL) {
            break;
        }

        deferred_queue[last].v_vid = 0;
        deferred_tail = last;
        deferred_count--;
    }

    if (deferred_count == 0) {
        deferred_depth_min = 0;
        deferred_depth_max = 0;
    }
}

/*!
 * @brief Order two batch members by volume ID, then by path bytes
 *
 * A shorter path that is a prefix of the other sorts first.
 *
 * @param[in] a  pointer to the deferred queue index of the first member
 * @param[in] b  pointer to the deferred queue index of the second member
 * @returns a negative value, 0, or a positive value, as qsort expects
 */
static int deferred_batch_cmp(const void *a, const void *b)
{
    const struct deferred_cleanup *ja = &deferred_queue[*(const int *)a];
    const struct deferred_cleanup *jb = &deferred_queue[*(const int *)b];

    if (ja->v_vid != jb->v_vid) {
        return ja->v_vid < jb->v_vid ? -1 : 1;
    }

    size_t n = ja->parent_len < jb->parent_len ? ja->parent_len
               : jb->parent_len;
    int c = memcmp(ja->parent_path, jb->parent_path, n);

    if (c != 0) {
        return c;
    }

    return ja->parent_len < jb->parent_len ? -1
           : ja->parent_len > jb->parent_len ? 1 : 0;
}

/*!
 * @brief Find the batch member that covers an entry path
 *
 * Every batch member sits at the same depth, so the only candidate ancestor is
 * the entry path truncated at slash number deferred_batch_depth + 1. A binary
 * search over the sorted member index compares bytes only. A path at or above
 * the member depth matches nothing.
 *
 * @param[in] vid   volume of the entry
 * @param[in] ep    entry path
 * @param[in] elen  bytes in ep
 * @returns the position in the member index, or -1 without a match
 */
static int deferred_batch_match(uint16_t vid, const char *ep, size_t elen)
{
    unsigned int slashes = 0;
    size_t cand_len = 0;

    for (size_t bi = 0; bi < elen; bi++) {
        if (ep[bi] == '/') {
            slashes++;

            if (slashes == deferred_batch_depth + 1) {
                cand_len = bi;
                break;
            }
        }
    }

    /* Entry at or above member depth cannot be a strict descendant */
    if (cand_len == 0) {
        return -1;
    }

    int lo = 0;
    int hi = deferred_batch_n - 1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const struct deferred_cleanup *m =
                &deferred_queue[deferred_batch_idx[mid]];
        int c;

        if (vid != m->v_vid) {
            c = vid < m->v_vid ? -1 : 1;
        } else {
            size_t n = cand_len < m->parent_len ? cand_len : m->parent_len;
            c = memcmp(ep, m->parent_path, n);

            if (c == 0) {
                c = cand_len < m->parent_len ? -1
                    : cand_len > m->parent_len ? 1 : 0;
            }
        }

        if (c == 0) {
            return mid;
        }

        if (c < 0) {
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }

    return -1;
}

/*!
 * @brief Start a flat batch scan over every live pending job.
 *
 * @pre deferred_depth_min == deferred_depth_max and no batch is active.
 * @returns 1 if the batch was armed, 0 if no live members exist
 */
static int deferred_batch_start(void)
{
    deferred_batch_n = 0;

    for (int i = 0; i < deferred_count; i++) {
        int idx = (deferred_head + i) % MAX_DEFERRED_CLEANUPS;

        if (deferred_queue[idx].parent_path) {
            deferred_batch_idx[deferred_batch_n++] = idx;
        }
    }

    if (deferred_batch_n == 0) {
        return 0;
    }

    qsort(deferred_batch_idx, deferred_batch_n, sizeof(int),
          deferred_batch_cmp);
    deferred_batch_active = 1;
    deferred_batch_seq = deferred_seq;
    deferred_batch_depth = deferred_depth_min;
    deferred_batch_chain_idx = 0;
    return 1;
}

/*!
 * @brief Finish the flat batch scan: retire every pre-batch member.
 *
 * Mid-batch enqueues (seq >= batch seq) stay pending — their entries may
 * sit in chains the batch already passed.
 */
static void deferred_batch_complete(void)
{
    for (int i = 0; i < deferred_batch_n; i++) {
        int idx = deferred_batch_idx[i];

        if (deferred_queue[idx].parent_path &&
                (deferred_queue[idx].seq - deferred_batch_seq)
                >= 0x80000000u) {
            deferred_job_kill(idx);
            dircache_stat.covered_cancelled++;
        }
    }

    deferred_batch_active = 0;
    deferred_batch_n = 0;
    deferred_compact_tail();
    deferred_compact_head();
}

/*!
 * @brief Scan one hash chain for the flat batch: purge every entry whose
 *        unique candidate ancestor is a batch member.
 *
 * @returns 1 if more chains remain, 0 when the batch completed
 */
static int deferred_batch_chain(void)
{
    hashcount_t nchains = hash_size(dircache);

    if (deferred_batch_chain_idx >= nchains) {
        deferred_batch_complete();
        return deferred_count > 0;
    }

    struct dir *to_remove[DEFERRED_CHAIN_BATCH];

    int remove_count = 0;
    hnode_t *node = hash_chain_head(dircache, deferred_batch_chain_idx);

    while (node) {
        hnode_t *next = node->hash_next;
        struct dir *entry = hnode_get(node);

        if (entry->d_did != CNID_INVALID && entry->d_fullpath) {
            const char *ep = cfrombstr(entry->d_fullpath);
            size_t elen = (size_t)blength(entry->d_fullpath);

            if (ep &&
                    deferred_batch_match(entry->d_vid, ep, elen) >= 0) {
                /* Never remove curdir from worker thread */
                if (entry == curdir) {
                    entry->d_flags |= DIRF_RECHECK;
                } else if (remove_count < DEFERRED_CHAIN_BATCH) {
                    to_remove[remove_count++] = entry;
                } else {
                    break;  /* Batch full — will re-scan this chain */
                }
            }
        }

        node = next;
    }

    for (int i = 0; i < remove_count; i++) {
        if (!iw_grant_active()) {
            return 1;
        }

        AFP_ASSERT(to_remove[i] != curdir);
        const struct vol *vol =
            getvolbyvid(to_remove[i]->d_vid);

        if (vol) {
            dir_remove_and_free(vol, to_remove[i]);
        }
    }

    if (remove_count < DEFERRED_CHAIN_BATCH) {
        deferred_batch_chain_idx++;

        if (deferred_batch_chain_idx >= nchains) {
            deferred_batch_complete();
            return deferred_count > 0;
        }
    }

    return 1;
}

/*!
 * @brief Process one unit of deferred cleanup.
 *
 * Called by idle worker under a validated grant. Jobs are consumed LIFO:
 * AFP deletes bottom-up, so a tree's covering root-most job arrives last
 * and its single scan purges the whole subtree; the covering memo then
 * drops the tree's remaining jobs in O(1) as they pop. When every pending
 * job sits at one depth, one merged batch scan serves all of them.
 * Every removal re-checks iw_can_work; scans resume via their chain
 * cursors across granted cycles.
 *
 * @returns 1 if more work remains, 0 if all deferred work is complete
 */
int dircache_process_deferred_chain(void)
{
    if (deferred_count == 0) {
        return 0;
    }

    if (deferred_batch_active) {
        return deferred_batch_chain();
    }

    /* Select LIFO: newest live job at the tail */
    if (deferred_active < 0) {
        deferred_compact_tail();
        deferred_compact_head();

        if (deferred_count == 0) {
            return 0;
        }

        /* Uniform depth across a multi-job queue: merge into one scan */
        if (deferred_count > 1 &&
                deferred_depth_min == deferred_depth_max) {
            if (deferred_batch_start()) {
                return deferred_batch_chain();
            }

            return deferred_count > 0;
        }

        int last = (deferred_tail + MAX_DEFERRED_CLEANUPS - 1)
                   % MAX_DEFERRED_CLEANUPS;
        const struct deferred_cleanup *cand = &deferred_queue[last];

        /* Already purged by the memoized covering scan: drop in O(1) */
        if (deferred_cover_drops(cand)) {
            deferred_job_kill(last);
            dircache_stat.covered_cancelled++;
            deferred_compact_tail();
            return deferred_count > 0;
        }

        deferred_active = last;
        deferred_scan_started_seq = deferred_seq;
    }

    struct deferred_cleanup *dc = &deferred_queue[deferred_active];

    /* Volume safety — look up by VID, skip if volume was closed */
    const struct vol *vol = getvolbyvid(dc->v_vid);

    if (!vol) {
        deferred_job_kill(deferred_active);
        deferred_active = -1;
        deferred_compact_tail();
        deferred_compact_head();
        return deferred_count > 0;
    }

    hashcount_t nchains = hash_size(dircache);

    if (dc->chain_idx >= nchains) {
        deferred_cover_set(dc, deferred_scan_started_seq);
        deferred_job_kill(deferred_active);
        deferred_active = -1;
        deferred_compact_tail();
        deferred_compact_head();
        return deferred_count > 0;
    }

    /* Walk one chain — collect stale child entries into batch */
    struct dir *to_remove[DEFERRED_CHAIN_BATCH];
    int remove_count = 0;
    hnode_t *node = hash_chain_head(dircache, dc->chain_idx);

    while (node) {
        hnode_t *next = node->hash_next;
        struct dir *entry = hnode_get(node);

        if (entry->d_did != CNID_INVALID &&
                entry->d_fullpath) {
            const char *ep = cfrombstr(entry->d_fullpath);

            if (path_is_strict_child(ep, (size_t)blength(entry->d_fullpath),
                                     dc->parent_path, dc->parent_len)) {
                /* Never remove curdir from worker thread */
                if (entry == curdir) {
                    entry->d_flags |= DIRF_RECHECK;
                } else if (remove_count < DEFERRED_CHAIN_BATCH) {
                    to_remove[remove_count++] = entry;
                } else {
                    break;  /* Batch full — will re-scan this chain */
                }
            }
        }

        node = next;
    }

    /* Remove and free collected entries directly.
     * iw_can_work is re-checked before EVERY removal so a revoke stops the
     * worker within ~one dir_remove_and_free (~1µs); chain_idx is not
     * advanced, so the next granted cycle rescans this chain — entries
     * already removed no longer match and are not double-freed. */
    for (int i = 0; i < remove_count; i++) {
        if (!iw_grant_active()) {
            return 1;
        }

        AFP_ASSERT(to_remove[i] != curdir);
        dir_remove_and_free(vol, to_remove[i]);
    }

    /* Advance chain index ONLY if batch was not full */
    if (remove_count < DEFERRED_CHAIN_BATCH) {
        dc->chain_idx++;

        if (dc->chain_idx >= nchains) {
            deferred_cover_set(dc, deferred_scan_started_seq);
            deferred_job_kill(deferred_active);
            deferred_active = -1;
            deferred_compact_tail();
            deferred_compact_head();
            return deferred_count > 0;
        }
    }

    return 1;  /* More work to do */
}
