---
type: C Source File
title: "etc/spotlight/cnid/sl_cnid.c"
description: "Spotlight CNID backend: file name searches in the CNID database."
resource: "https://github.com/Netatalk/netatalk/blob/main/etc/spotlight/cnid/sl_cnid.c"
tags: ["etc/spotlight"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-07T03:00:10+11:00 }
---

Part of the [etc/spotlight](../../spotlight.md) subsystem. Built from the commit recorded in [build](../../../../build.md).

# Includes

* [atalk/cnid.h](../../../include/atalk/cnid.h.md)
* [atalk/directory.h](../../../include/atalk/directory.h.md)
* [atalk/errchk.h](../../../include/atalk/errchk.h.md)
* [atalk/globals.h](../../../include/atalk/globals.h.md)
* [atalk/logger.h](../../../include/atalk/logger.h.md)
* [atalk/sl_names.h](../../../include/atalk/sl_names.h.md)
* [atalk/spotlight.h](../../../include/atalk/spotlight.h.md)
* [atalk/util.h](../../../include/atalk/util.h.md)
* [atalk/volume.h](../../../include/atalk/volume.h.md)
* [etc/afpd/volume.h](../../afpd/volume.h.md)
* [etc/spotlight/spotlight_private.h](../spotlight_private.h.md)
* System headers: `ctype.h`, `inttypes.h`, `stdbool.h`, `stdint.h`, `stdlib.h`, `string.h`, `sys/stat.h`, `talloc.h`, `unistd.h`

# Function tables

### sl_cnid_ops

Initialized at line 661 as `struct sl_backend_ops`. Assigns:

* `sbo_close`: [sl_cnid_close](sl_cnid.c.md#sl_cnid_close)
* `sbo_close_query`: [sl_cnid_close_query](sl_cnid.c.md#sl_cnid_close_query)
* `sbo_fetch_results`: [sl_cnid_fetch_results](sl_cnid.c.md#sl_cnid_fetch_results)
* `sbo_init`: [sl_cnid_init](sl_cnid.c.md#sl_cnid_init)
* `sbo_open_query`: [sl_cnid_open_query](sl_cnid.c.md#sl_cnid_open_query)

# Functions

### cnid_comp_fn

```c
static int cnid_comp_fn(const void *p1, const void *p2)
```

Defined at lines 64 to 73.

Order two 64-bit host-order CNIDs, for bsearch over the client filter.

Parameters:
* `p1`: first CNID
* `p2`: second CNID

Returns: -1, 0, or 1

Called by: [sl_cnid_fill_results](sl_cnid.c.md#sl_cnid_fill_results)

### sl_cnid_query_free

```c
static int sl_cnid_query_free(struct sl_cnid_query *csq)
```

Defined at lines 153 to 158.

Free a query's name comparisons and its search's cursor as talloc frees its state.

Parameters:
* `csq`: query state

Returns: 0, so talloc goes on to free the state

Calls: [cnid_find_end](../../../libatalk/cnid/cnid.c.md#cnid_find_end), [sl_name_query_free](../../../libatalk/util/sl_names.c.md#sl_name_query_free)

Called by: [sl_cnid_open_query](sl_cnid.c.md#sl_cnid_open_query)

### sl_dcache_get

```c
static const char * sl_dcache_get(struct sl_cnid_query *csq, cnid_t did)
```

Defined at lines 171 to 180.

Return the memoized path of a directory in the query cache.

Parameters:
* `csq`: query state
* `did`: directory CNID

Returns: the path, or NULL without an entry

Called by: [sl_cnid_to_path](sl_cnid.c.md#sl_cnid_to_path)

### sl_dcache_put

```c
static void sl_dcache_put(struct sl_cnid_query *csq, cnid_t did, const char *path)
```

Defined at lines 192 to 216.

Memoize a directory path for the rest of the query.

The cache allocates its SL_CNID_DCACHE_MAX entries on first use. A full cache or a failed allocation skips the entry.

Parameters:
* `csq`: query state
* `did`: directory CNID
* `path`: full path of the directory

Called by: [sl_cnid_to_path](sl_cnid.c.md#sl_cnid_to_path)

### sl_cnid_to_path

```c
static char * sl_cnid_to_path(TALLOC_CTX *mem_ctx, const struct vol *vol, struct sl_cnid_query *csq, cnid_t cnid)
```

Defined at lines 233 to 286.

Reconstruct the full filesystem path for a CNID.

Walks the DID chain upward via repeated [cnid_resolve()](../../../libatalk/cnid/cnid.c.md#cnid_resolve) calls, prepending path components, until reaching DIRDID_ROOT or a directory whose path is already memoized in the query's cache. Ancestor directory paths discovered along the way are memoized, so results sharing a directory resolve it once per query.

Parameters:
* `mem_ctx`: talloc context for the returned string
* `vol`: volume whose CNID database to query
* `csq`: per-query state carrying the directory memo
* `cnid`: network-byte-order CNID (as returned by cnid_find)

Returns: talloc-allocated full path, or NULL on error

Calls: [cnid_resolve](../../../libatalk/cnid/cnid.c.md#cnid_resolve), [sl_dcache_get](sl_cnid.c.md#sl_dcache_get), [sl_dcache_put](sl_cnid.c.md#sl_dcache_put)

Called by: [sl_cnid_fill_results](sl_cnid.c.md#sl_cnid_fill_results)

### sl_cnid_init

```c
static int sl_cnid_init(AFPObj *obj)
```

Defined at lines 298 to 302.

Start the CNID backend, which keeps no global state.

Parameters:
* `obj`: AFP object, unused

Returns: 0

Called through [`sl_backend_ops::sbo_init`](../../../include/atalk/spotlight.h.md#struct-sl_backend_ops) by: [sl_rpc_openQuery](../../afpd/spotlight.c.md#sl_rpc_openquery)

Dispatched via: [sl_cnid_ops](sl_cnid.c.md#sl_cnid_ops)

### sl_cnid_close

```c
static void sl_cnid_close(AFPObj *obj)
```

Defined at lines 309 to 312.

Stop the CNID backend, which has nothing to release.

Parameters:
* `obj`: AFP object, unused

Dispatched via: [sl_cnid_ops](sl_cnid.c.md#sl_cnid_ops)

### sl_cnid_next_batch

```c
static int sl_cnid_next_batch(const slq_t *slq, struct sl_cnid_query *csq)
```

Defined at lines 323 to 352.

Run the search on for its next batch of CNIDs.

The batches stop at the query's result limit.

Parameters:
* `slq`: query
* `csq`: query state

Returns: 0, or -1 when the search fails

Calls: [cnid_find_next](../../../libatalk/cnid/cnid.c.md#cnid_find_next)

Called by: [sl_cnid_fill_results](sl_cnid.c.md#sl_cnid_fill_results)

### sl_cnid_fill_results

```c
static int sl_cnid_fill_results(slq_t *slq)
```

Defined at lines 370 to 498.

Add up to SL_CNID_PAGE_SIZE results from the search to the result page.

The call resolves each CNID of the search's batch to a path, and runs the search on when the batch runs out. It skips a CNID outside the client filter, a path that does not resolve or lies out of scope, and a name the query's comparisons do not match. It also skips a file that fails stat or a read access check. A full page with more CNIDs to come sets SLQ_STATE_FULL, so the client polls for the next page. Otherwise the call sets SLQ_STATE_DONE, and a failed search or add_filemeta sets SLQ_STATE_ERROR.

Parameters:
* `slq`: query with the result page and the backend state

Returns: 0, or -1 on error

Calls: [add_filemeta](../../afpd/spotlight.c.md#add_filemeta), [cnid_comp_fn](sl_cnid.c.md#cnid_comp_fn), [sl_cnid_next_batch](sl_cnid.c.md#sl_cnid_next_batch), [sl_cnid_to_path](sl_cnid.c.md#sl_cnid_to_path), [sl_name_query_match](../../../libatalk/util/sl_names.c.md#sl_name_query_match), [sl_path_in_scope](../../afpd/spotlight.c.md#sl_path_in_scope)

Called by: [sl_cnid_fetch_results](sl_cnid.c.md#sl_cnid_fetch_results), [sl_cnid_open_query](sl_cnid.c.md#sl_cnid_open_query)

### sl_cnid_scope_is_vol_root

```c
static bool sl_cnid_scope_is_vol_root(const char *scope, const char *vol_path)
```

Defined at lines 508 to 523.

Tell whether a search scope names the volume root, trailing slashes aside.

Parameters:
* `scope`: scope path of the query
* `vol_path`: path of the volume

Returns: true when both paths match without their trailing slashes

Called by: [sl_cnid_open_query](sl_cnid.c.md#sl_cnid_open_query)

### sl_cnid_open_query

```c
static int sl_cnid_open_query(slq_t *slq)
```

Defined at lines 539 to 618.

Run a filename search in the CNID database for a Spotlight query.

A query without a name comparison, or with a scope that does not resolve, returns no results. A scope below the volume root restricts the search to its subtree inside the database. The search runs a batch at a time: the first page fills from the first batch, and the fetches run it on.

A scope lookup that trips a CNID reset marks the volume reset and fails the query.

Parameters:
* `slq`: query

Returns: 0, or -1 on error

Calls: [cnid_for_path](../../../libatalk/util/cnid.c.md#cnid_for_path), [cnid_volume_reset](../../afpd/volume.c.md#cnid_volume_reset), [sl_cnid_fill_results](sl_cnid.c.md#sl_cnid_fill_results), [sl_cnid_query_free](sl_cnid.c.md#sl_cnid_query_free), [sl_cnid_scope_is_vol_root](sl_cnid.c.md#sl_cnid_scope_is_vol_root), [sl_name_query_free](../../../libatalk/util/sl_names.c.md#sl_name_query_free), [sl_name_query_parse_in](../../../libatalk/util/sl_names.c.md#sl_name_query_parse_in)

Called through [`sl_backend_ops::sbo_open_query`](../../../include/atalk/spotlight.h.md#struct-sl_backend_ops) by: [sl_rpc_openQuery](../../afpd/spotlight.c.md#sl_rpc_openquery)

Dispatched via: [sl_cnid_ops](sl_cnid.c.md#sl_cnid_ops)

### sl_cnid_fetch_results

```c
static int sl_cnid_fetch_results(slq_t *slq)
```

Defined at lines 629 to 646.

Fill the next result page of a CNID query.

A page that holds results already goes out first, since open_query fills the first one. A finished query adds nothing.

Parameters:
* `slq`: query

Returns: 0, or -1 without a result set or when the fill fails

Calls: [sl_cnid_fill_results](sl_cnid.c.md#sl_cnid_fill_results)

Called through [`sl_backend_ops::sbo_fetch_results`](../../../include/atalk/spotlight.h.md#struct-sl_backend_ops) by: [sl_rpc_fetchQueryResultsForContext](../../afpd/spotlight.c.md#sl_rpc_fetchqueryresultsforcontext)

Dispatched via: [sl_cnid_ops](sl_cnid.c.md#sl_cnid_ops)

### sl_cnid_close_query

```c
static void sl_cnid_close_query(slq_t *slq)
```

Defined at lines 653 to 659.

Free the backend state of a CNID query.

Parameters:
* `slq`: query

Called through [`sl_backend_ops::sbo_close_query`](../../../include/atalk/spotlight.h.md#struct-sl_backend_ops) by: [slq_destroy](../../afpd/spotlight_queries.c.md#slq_destroy)

Dispatched via: [sl_cnid_ops](sl_cnid.c.md#sl_cnid_ops)

# Types

### struct sl_cnid_query

Defined at line 120.
* `cnid_t cnids`
* `int count`
* `int pos`
* `uint64_t taken`
* `bool more_available`
* `cnid_t scope_did`
* `struct cnid_find_cursor * cursor`
* `struct sl_did_cache_ent * dcache`
* `int dcache_n`
* `struct sl_name_query * names`

### struct sl_did_cache_ent

Defined at line 108.
* `cnid_t did`
* `char * path`

# Macros

* Undocumented: `SL_CNID_BATCH`, `SL_CNID_DCACHE_MAX`, `SL_CNID_MAX_DEPTH`, `SL_CNID_MAX_TERMS`, `SL_CNID_MIN_TERMLEN`, `SL_CNID_PAGE_SIZE`
