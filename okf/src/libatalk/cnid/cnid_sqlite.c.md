---
type: C Source File
title: "libatalk/cnid/cnid_sqlite.c"
description: "SQLite CNID backend."
resource: "https://github.com/Netatalk/netatalk/blob/main/libatalk/cnid/cnid_sqlite.c"
tags: ["libatalk/cnid"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-14T00:56:39+01:00 }
---

Part of the [libatalk/cnid](../cnid.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/adouble.h](../../include/atalk/adouble.h.md)
* [atalk/cnid_private.h](../../include/atalk/cnid_private.h.md)
* [atalk/cnid_sqlite_private.h](../../include/atalk/cnid_sqlite_private.h.md)
* [atalk/errchk.h](../../include/atalk/errchk.h.md)
* [atalk/globals.h](../../include/atalk/globals.h.md)
* [atalk/logger.h](../../include/atalk/logger.h.md)
* [atalk/sl_names.h](../../include/atalk/sl_names.h.md)
* [atalk/unix.h](../../include/atalk/unix.h.md)
* [atalk/util.h](../../include/atalk/util.h.md)
* [atalk/volume.h](../../include/atalk/volume.h.md)
* System headers: `arpa/inet.h`, `bstrlib.h`, `ctype.h`, `errno.h`, `fcntl.h`, `inttypes.h`, `net/if.h`, `netdb.h`, `netinet/in.h`, `netinet/tcp.h`, `sqlite3.h`, `stdio.h`, `stdlib.h`, `string.h`, `sys/param.h`, `sys/socket.h`, `sys/stat.h`, `sys/time.h`, `sys/uio.h`, `sys/un.h`, `time.h`

# Function tables

### cnid_sqlite_module

Initialized at line 41 as `struct _cnid_module`. Assigns:

* `cnid_open`: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

# Functions

### cnid_sqlite_fchmod_regular

```c
static int cnid_sqlite_fchmod_regular(const char *path, mode_t mode, bool missing_ok)
```

Defined at lines 213 to 260.

Change the mode of a SQLite file without following a symlink.

Local users share the database directory, so afpd never passes a path to chmod while privileged. The call opens the file with O_NOFOLLOW. It refuses a file that is not regular or has more than 1 link, because a hard link could point outside the CNID directory.

Parameters:
* `path`: file to change
* `mode`: new permission bits
* `missing_ok`: true to accept a missing file

Returns: 0, or -1 with errno set, EMLINK for a file with more than 1 link

Called by: [cnid_sqlite_fchmod_companions](cnid_sqlite.c.md#cnid_sqlite_fchmod_companions), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_fchmod_companions

```c
static int cnid_sqlite_fchmod_companions(const char *dbpath, mode_t mode, bool shm)
```

Defined at lines 273 to 295.

Check and set the mode of the -wal and -shm files of a SQLite database.

It runs before SQLite opens them, to reject unsafe files, and after, for the -wal alone: a close of a -shm descriptor would drop SQLite's locks on it.

Parameters:
* `dbpath`: path of the database file
* `mode`: permission bits
* `shm`: whether to check the -shm file too

Returns: 0, or -1 for an unsafe companion or a path that is too long

Calls: [cnid_sqlite_fchmod_regular](cnid_sqlite.c.md#cnid_sqlite_fchmod_regular)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_match

```c
static void cnid_sqlite_match(sqlite3_context *ctx, int argc, sqlite3_value **argv)
```

Defined at lines 305 to 314.

SQL function netatalk_match(name, query): whether the name matches.

Parameters:
* `ctx`: receives 1 or 0
* `argc`: 2
* `argv`: the name, and the query bound with sqlite3_bind_pointer()

Calls: [sl_name_query_match](../util/sl_names.c.md#sl_name_query_match)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_fold

```c
static void cnid_sqlite_fold(sqlite3_context *ctx, int argc, sqlite3_value **argv)
```

Defined at lines 325 to 344.

SQL function netatalk_fold(name): the name as the name index holds it.

The function's data is the volume, in whose charset the name comes.

Parameters:
* `ctx`: receives the folded name
* `argc`: 1
* `argv`: the name

Calls: [sl_name_fold_in](../util/sl_names.c.md#sl_name_fold_in)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### init_prepared_stmt_one

```c
static int init_prepared_stmt_one(CNID_sqlite_private *db, sqlite3_stmt **stmt, const char *tag, const char *sql_fmt)
```

Defined at lines 359 to 387.

Prepare one statement of the volume, finalizing the previous one.

Preparing loads the schema, so a corrupt or read-only database fails here, and errno gets the same classification as a failed step.

Parameters:
* `db`: SQLite backend state
* `stmt`: statement to finalize and prepare again
* `tag`: statement name for the log
* `sql_fmt`: SQL with s for the table name of the volume, or without one

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [init_prepared_stmt](cnid_sqlite.c.md#init_prepared_stmt)

### init_prepared_stmt

```c
static int init_prepared_stmt(CNID_sqlite_private *db)
```

Defined at lines 398 to 451.

Prepare the volume's statements, at open and after a wipe.

A failure leaves the later statements NULL, which cnid_sqlite_stmt_ready refuses; the name index's searches prepare last and fail over to the scans.

Parameters:
* `db`: SQLite backend state

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare), [init_prepared_stmt_one](cnid_sqlite.c.md#init_prepared_stmt_one)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_index_retire

```c
static void cnid_sqlite_index_retire(CNID_sqlite_private *db)
```

Defined at lines 458 to 464.

Finalize the name index's searches and clear their pointers.

Parameters:
* `db`: SQLite backend state

Called by: [close_prepared_stmt](cnid_sqlite.c.md#close_prepared_stmt), [cnid_sqlite_index_abandon](cnid_sqlite.c.md#cnid_sqlite_index_abandon), [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare)

### cnid_sqlite_index_stmt

```c
static int cnid_sqlite_index_stmt(const CNID_sqlite_private *db, int nseeds, sqlite3_stmt **stmt)
```

Defined at lines 478 to 512.

Prepare the search through the name index for a number of seeds.

Each seed takes an arm of the index's candidates, a last arm the rows whose Ids the log holds, and the arms join by UNION ALL.

Parameters:
* `db`: SQLite backend state
* `nseeds`: number of seeds, 1 to CNID_FIND_MAX_SEEDS
* `stmt`: receives the statement

Returns: the result of the prepare, SQLITE_NOMEM when the SQL cannot be built

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare)

### close_prepared_stmt

```c
static void close_prepared_stmt(CNID_sqlite_private *db)
```

Defined at lines 519 to 554.

Finalize every prepared statement and clear the pointers.

Parameters:
* `db`: SQLite backend state

Calls: [cnid_sqlite_index_retire](cnid_sqlite.c.md#cnid_sqlite_index_retire)

Called by: [cnid_sqlite_close](cnid_sqlite.c.md#cnid_sqlite_close), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_hint_usable

```c
static bool cnid_sqlite_hint_usable(cnid_t hint)
```

Defined at lines 567 to 571.

Tell whether a CNID hint from AppleDouble or EA metadata is safe to bind.

The call rejects the reserved range under CNID_START. It also rejects any value above CNID_SQLITE_MAX_HINT, which as an explicit rowid would push the AUTOINCREMENT high-water mark toward the depletion reset.

Parameters:
* `hint`: CNID in network order

Returns: true when CNID_START <= hint <= CNID_SQLITE_MAX_HINT in host order

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add)

### cnid_sqlite_rowid_ok

```c
static bool cnid_sqlite_rowid_ok(uint64_t rowid)
```

Defined at lines 583 to 586.

Tell whether a rowid from the database still fits a CNID.

The Id column holds 64-bit integers, and a CNID has 32 bits. A narrowed rowid would name an unrelated live row, which the caller could then hand to a client or remove.

Parameters:
* `rowid`: rowid from the database

Returns: true when 1 <= rowid <= UINT32_MAX

Called by: [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_get](cnid_sqlite.c.md#cnid_sqlite_get), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_resolve](cnid_sqlite.c.md#cnid_sqlite_resolve)

### cnid_sqlite_uuid_usable

```c
static bool cnid_sqlite_uuid_usable(const char *uuid)
```

Defined at lines 600 to 615.

Tell whether a volume UUID is safe to place in SQL text as a table name.

A table name cannot bind as a parameter. The uuid_strip_dashes call yields 32 hex digits. UUIDs read back from the volumes table are only as trustworthy as the database file, which local users can write. The call refuses any other value instead of quoting it.

Parameters:
* `uuid`: UUID string, or NULL

Returns: true for exactly 32 hex digits

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_set_errno

```c
static void cnid_sqlite_set_errno(int sqlite_return)
```

Defined at lines 632 to 666.

Map a SQLite result code onto the CNID_ERR_* contract in errno.

CNID_ERR_BUSY covers states that clear by themselves: contention, a full disk, I/O errors, out of memory, SQLITE_PROTOCOL, and the READONLY recovery states. SQLITE_READONLY maps to EROFS, which afp_deleteid answers with AFPERR_VLOCK. SQLITE_LOCKED stays out of the busy set, because a retry meets the same conflict.

Every other code fails the single operation as CNID_ERR_CORRUPT. CNID_ERR_DB, which ends the session, means an unreachable backend, and a local database file has no such state.

Parameters:
* `sqlite_return`: extended SQLite result code

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_by_uuid](cnid_sqlite.c.md#cnid_sqlite_delete_by_uuid), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_get](cnid_sqlite.c.md#cnid_sqlite_get), [cnid_sqlite_getstamp](cnid_sqlite.c.md#cnid_sqlite_getstamp), [cnid_sqlite_index_create](cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_rebind_volume](cnid_sqlite.c.md#cnid_sqlite_rebind_volume), [cnid_sqlite_resolve](cnid_sqlite.c.md#cnid_sqlite_resolve), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row_failed](cnid_sqlite.c.md#cnid_sqlite_update_row_failed), [init_prepared_stmt_one](cnid_sqlite.c.md#init_prepared_stmt_one)

### cnid_sqlite_execute

```c
static int cnid_sqlite_execute(sqlite3 *con, const char *sql)
```

Defined at lines 675 to 689.

Run one SQL statement and classify a failure into errno.

Parameters:
* `con`: SQLite connection
* `sql`: SQL text

Returns: 0, or -1 with errno set by cnid_sqlite_set_errno

Calls: [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_create_table](cnid_sqlite.c.md#cnid_sqlite_create_table), [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_index_drop](cnid_sqlite.c.md#cnid_sqlite_index_drop), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_seed_sequence](cnid_sqlite.c.md#cnid_sqlite_seed_sequence), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row)

### cnid_sqlite_delete_by_uuid

```c
static int cnid_sqlite_delete_by_uuid(sqlite3 *con, const char *sql, const char *uuid)
```

Defined at lines 703 to 731.

Remove a row by UUID through a bound parameter.

The UUID comes from the database file, which local users can write, so it never enters the SQL text. A crafted value would otherwise run as SQL under the root privileges of the cleanup.

Parameters:
* `con`: SQLite connection
* `sql`: SQL statement with 1 placeholder
* `uuid`: UUID of the row

Returns: 0, or -1 with errno set by cnid_sqlite_set_errno

Calls: [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [cnid_sqlite_delete_sequence_row](cnid_sqlite.c.md#cnid_sqlite_delete_sequence_row), [cnid_sqlite_delete_volumes_row](cnid_sqlite.c.md#cnid_sqlite_delete_volumes_row)

### cnid_sqlite_delete_volumes_row

```c
static int cnid_sqlite_delete_volumes_row(sqlite3 *con, const char *uuid)
```

Defined at lines 740 to 744.

Remove the row of a stale volume from the volumes table.

Parameters:
* `con`: SQLite connection
* `uuid`: UUID of the stale volume

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_delete_by_uuid](cnid_sqlite.c.md#cnid_sqlite_delete_by_uuid)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_delete_sequence_row

```c
static int cnid_sqlite_delete_sequence_row(sqlite3 *con, const char *uuid)
```

Defined at lines 753 to 757.

Remove the AUTOINCREMENT high-water mark of a volume.

Parameters:
* `con`: SQLite connection
* `uuid`: UUID of the volume

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_delete_by_uuid](cnid_sqlite.c.md#cnid_sqlite_delete_by_uuid)

Called by: [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_stmt_reset

```c
static void cnid_sqlite_stmt_reset(sqlite3_stmt *stmt)
```

Defined at lines 768 to 773.

Reset a prepared statement and keep errno.

The sqlite3_reset call enters the VFS and can leave errno from a speculative syscall. Cleanup paths run it after errno holds the classification, the only failure signal of the caller.

Parameters:
* `stmt`: prepared statement

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_get](cnid_sqlite.c.md#cnid_sqlite_get), [cnid_sqlite_getstamp](cnid_sqlite.c.md#cnid_sqlite_getstamp), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_resolve](cnid_sqlite.c.md#cnid_sqlite_resolve), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row)

### cnid_sqlite_stmt_ready

```c
static bool cnid_sqlite_stmt_ready(sqlite3_stmt *stmt, const char *caller)
```

Defined at lines 786 to 797.

Tell whether a prepared statement is available to bind and step.

The statements stay NULL when the reprepare of cnid_sqlite_wipe stopped partway. Binding tolerates a NULL statement, but sqlite3_step on one invokes undefined behavior, so every entry point checks the statements it uses.

Parameters:
* `stmt`: prepared statement
* `caller`: function name for the log

Returns: true, or false with errno CNID_ERR_CLOSE

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_dirlist](cnid_sqlite.c.md#cnid_sqlite_dirlist), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_get](cnid_sqlite.c.md#cnid_sqlite_get), [cnid_sqlite_getstamp](cnid_sqlite.c.md#cnid_sqlite_getstamp), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_resolve](cnid_sqlite.c.md#cnid_sqlite_resolve), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row)

### cnid_sqlite_begin

```c
static int cnid_sqlite_begin(sqlite3 *con, int *owned)
```

Defined at lines 810 to 818.

Open a transaction and mark it as owned by the calling function.

A failed COMMIT can leave the connection inside a transaction. The owner flag lets a cleanup path roll back only a transaction that its function opened, never one of a caller.

Parameters:
* `con`: SQLite connection
* `owned`: set to 1 once the transaction opens

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_commit

```c
static int cnid_sqlite_commit(sqlite3 *con, int *owned)
```

Defined at lines 830 to 842.

Commit the owned transaction and release ownership on success only.

SQLITE_BUSY on COMMIT leaves the transaction open, and only the cleanup rollback can close it, so ownership survives a failed COMMIT.

Parameters:
* `con`: SQLite connection
* `owned`: cleared after a successful COMMIT

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_rollback

```c
static void cnid_sqlite_rollback(sqlite3 *con, int *owned)
```

Defined at lines 853 to 866.

Roll back an owned transaction and keep errno.

Cleanup paths call it after errno holds the classification, and the ROLLBACK enters the VFS, which could change errno.

Parameters:
* `con`: SQLite connection, or NULL
* `owned`: owner flag, cleared by the call

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row), [cnid_sqlite_update_row_failed](cnid_sqlite.c.md#cnid_sqlite_update_row_failed), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_seed_sequence

```c
static int cnid_sqlite_seed_sequence(CNID_sqlite_private *db)
```

Defined at lines 880 to 905.

Raise the AUTOINCREMENT sequence of the volume to CNID_START - 1.

A higher sequence stays: CNIDs below it can still name deleted objects. The call updates the sequence row and inserts it only when the UPDATE changed no row, because sqlite_sequence has no UNIQUE constraint for an upsert. It runs inside the transaction of the caller, which also owns the rollback.

Parameters:
* `db`: SQLite backend state

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute)

Called by: [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_count

```c
static int cnid_sqlite_count(const CNID_sqlite_private *db, const char *fmt)
```

Defined at lines 915 to 933.

Read the count that a SQL template of the volume selects.

Parameters:
* `db`: SQLite backend state
* `fmt`: SQL with %1$s for the table name, selecting the count

Returns: the count, or -1 when it cannot be read, with the reason in sqlite3_errmsg()

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_index_create](cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare)

### cnid_sqlite_index_drop

```c
static int cnid_sqlite_index_drop(sqlite3 *con, const char *uuid)
```

Defined at lines 949 to 991.

Remove the name index of a table in one savepoint.

The full-text table drops on its own statement and may stay: a library without FTS5 cannot drop it, and once the triggers and the log go the table logs nothing. Outside a transaction RELEASE commits; a reader that holds off that commit in rollback-journal mode holds off the fallback's RELEASE too, so there the fallback is ROLLBACK.

Parameters:
* `con`: SQLite connection
* `uuid`: name of the table

Returns: 0, or -1 with errno classified when the index stays or a failure rolled back the transaction

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute)

Called by: [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_index_create](cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_names_left

```c
static bool cnid_sqlite_names_left(sqlite3 *con, const char *uuid)
```

Defined at lines 1000 to 1021.

Tell whether the full-text table of a stale volume remains.

Parameters:
* `con`: SQLite connection
* `uuid`: name of the volume's table

Returns: true when the table remains or the check fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_index_create

```c
static int cnid_sqlite_index_create(const CNID_sqlite_private *db)
```

Defined at lines 1037 to 1108.

Give an empty table its name index, in the caller's write transaction.

The index takes in only rows written after it, so a table with rows keeps its scan and an empty table with a whole index keeps it. Part of an index, as a drop of the table alone leaves, goes first. A library without FTS5 or its trigram tokenizer answers SQLITE_ERROR and leaves the table without an index.

Parameters:
* `db`: SQLite backend state

Returns: 0, or -1 with errno classified when a failure ended the caller's transaction or left an empty table without the index, which it would never get once rows fill it

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_count](cnid_sqlite.c.md#cnid_sqlite_count), [cnid_sqlite_index_drop](cnid_sqlite.c.md#cnid_sqlite_index_drop), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_index_broken

```c
static bool cnid_sqlite_index_broken(int rc)
```

Defined at lines 1119 to 1122.

Tell whether a failure on the name index says the index is unusable.

An index another connection dropped answers SQLITE_ERROR, one that fails FTS5's own checks SQLITE_CORRUPT.

Parameters:
* `rc`: SQLite result of the prepare, step or move

Returns: true for SQLITE_ERROR and SQLITE_CORRUPT

Called by: [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare)

### cnid_sqlite_index_abandon

```c
static void cnid_sqlite_index_abandon(CNID_sqlite_private *db, const char *reason, const char *remedy)
```

Defined at lines 1135 to 1149.

Stop using the name index on this connection, and log why.

The connection's searches scan the table; the index stays for the connections that can use it.

Parameters:
* `db`: SQLite backend state
* `reason`: why, for the log
* `remedy`: what serves the index again, for the log, or NULL to log the command that rebuilds the database

Calls: [cnid_log_rebuild](cnid.c.md#cnid_log_rebuild), [cnid_sqlite_index_retire](cnid_sqlite.c.md#cnid_sqlite_index_retire)

Called by: [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_index_prepare](cnid_sqlite.c.md#cnid_sqlite_index_prepare)

### cnid_sqlite_index_prepare

```c
static void cnid_sqlite_index_prepare(CNID_sqlite_private *db)
```

Defined at lines 1159 to 1208.

Prepare the name index's searches when this library reads a whole one.

The changes the log holds count as writes of the connection, so a full log that other connections left moves at its next write.

Parameters:
* `db`: SQLite backend state

Calls: [cnid_sqlite_count](cnid_sqlite.c.md#cnid_sqlite_count), [cnid_sqlite_index_abandon](cnid_sqlite.c.md#cnid_sqlite_index_abandon), [cnid_sqlite_index_broken](cnid_sqlite.c.md#cnid_sqlite_index_broken), [cnid_sqlite_index_retire](cnid_sqlite.c.md#cnid_sqlite_index_retire), [cnid_sqlite_index_stmt](cnid_sqlite.c.md#cnid_sqlite_index_stmt)

Called by: [init_prepared_stmt](cnid_sqlite.c.md#init_prepared_stmt)

### cnid_sqlite_index_changed

```c
static void cnid_sqlite_index_changed(CNID_sqlite_private *db)
```

Defined at lines 1221 to 1263.

Count a write; at a batch, move the lowest logged Ids into the index.

The changes the log still holds after a move count as writes again, so a larger log moves on the next writes. A move that says the index is broken ends the connection's use of it; after any other failure, a COMMIT's included, the changes stay logged for CNID_SQLITE_INDEX_BATCH more writes. errno is kept.

Parameters:
* `db`: SQLite backend state

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_count](cnid_sqlite.c.md#cnid_sqlite_count), [cnid_sqlite_index_abandon](cnid_sqlite.c.md#cnid_sqlite_index_abandon), [cnid_sqlite_index_broken](cnid_sqlite.c.md#cnid_sqlite_index_broken), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row)

### cnid_sqlite_indexable

```c
static bool cnid_sqlite_indexable(const CNID_sqlite_private *db, const struct sl_name_pattern *seed)
```

Defined at lines 1278 to 1300.

Tell whether the name index narrows a search for a seed.

The trigram index needs 3 characters in a row free of the wildcards of its pattern; without them it reads every name it holds, slower than the table scan. A pattern longer than the connection's limit for a GLOB pattern fails each candidate's check against the index's copy of its name, so it takes the scan too.

Parameters:
* `db`: SQLite backend state
* `seed`: the seed

Returns: true when the index pattern holds such a run within the limit

Calls: [sl_name_pattern_index_glob](../util/sl_names.c.md#sl_name_pattern_index_glob)

Called by: [cnid_sqlite_find_narrows](cnid_sqlite.c.md#cnid_sqlite_find_narrows)

Mentioned in the documentation of: [cnid_sqlite_find_narrows](cnid_sqlite.c.md#cnid_sqlite_find_narrows)

### cnid_sqlite_find_narrows

```c
static bool cnid_sqlite_find_narrows(struct _cnid_db *cdb, const struct sl_name_pattern *seed)
```

Defined at lines 1310 to 1316.

cnid_find_narrows: whether the name index narrows a search by a seed

Parameters:
* `cdb`: CNID database
* `seed`: the seed

Returns: true when the connection reads the index and [cnid_sqlite_indexable()](cnid_sqlite.c.md#cnid_sqlite_indexable) takes the seed

Calls: [cnid_sqlite_indexable](cnid_sqlite.c.md#cnid_sqlite_indexable)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_create_table

```c
static int cnid_sqlite_create_table(const CNID_sqlite_private *db, bool copy)
```

Defined at lines 1329 to 1351.

Create the volume's table where missing, or the schema check's copy.

Parameters:
* `db`: SQLite backend state
* `copy`: whether to create the copy, in CNID_SQLITE_CHECK_DB

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute)

Called by: [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema), [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_index_columns

```c
static char * cnid_sqlite_index_columns(const CNID_sqlite_private *db, const char *schema, const char *index)
```

Defined at lines 1362 to 1389.

Name an index's columns in order.

Parameters:
* `db`: SQLite backend state
* `schema`: the index's schema, "main" or CNID_SQLITE_CHECK_DB
* `index`: the index

Returns: the names, comma-separated, to sqlite3_free(), or NULL when the pragma fails or memory runs out

Called by: [cnid_sqlite_schema_lines](cnid_sqlite.c.md#cnid_sqlite_schema_lines)

### cnid_sqlite_schema_lines

```c
static int cnid_sqlite_schema_lines(const CNID_sqlite_private *db, bool indexes, const char *schema, char **lines)
```

Defined at lines 1404 to 1469.

Describe a table's columns or its indexes in SQLite's words.

An index's name does not count: SQLite names a constraint's index after its table.

Parameters:
* `db`: SQLite backend state
* `indexes`: whether the lines describe the indexes
* `schema`: "main" or CNID_SQLITE_CHECK_DB
* `lines`: receives CNID_SCHEMA_LINES lines at most, each to sqlite3_free()

Returns: the number of lines, or -1 when a pragma fails or memory runs out

Calls: [cnid_sqlite_index_columns](cnid_sqlite.c.md#cnid_sqlite_index_columns)

Called by: [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema)

### cnid_sqlite_trigram

```c
static bool cnid_sqlite_trigram(const CNID_sqlite_private *db)
```

Defined at lines 1477 to 1484.

Tell whether this SQLite library makes a trigram full-text table.

Parameters:
* `db`: SQLite backend state, the schema check's database attached

Returns: true when a trigram table creates there

Called by: [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema)

### cnid_sqlite_check_schema

```c
static void cnid_sqlite_check_schema(const CNID_sqlite_private *db)
```

Defined at lines 1495 to 1561.

Check the volume's table and name index, and log the rebuild where they differ from the wanted ones.

The name index is missing when none of its objects exists on a library that makes it, and damaged when only some exist or one is of the wrong kind.

Parameters:
* `db`: SQLite backend state

Calls: [cnid_log_rebuild](cnid.c.md#cnid_log_rebuild), [cnid_schema_differ](cnid.c.md#cnid_schema_differ), [cnid_sqlite_count](cnid_sqlite.c.md#cnid_sqlite_count), [cnid_sqlite_create_table](cnid_sqlite.c.md#cnid_sqlite_create_table), [cnid_sqlite_schema_lines](cnid_sqlite.c.md#cnid_sqlite_schema_lines), [cnid_sqlite_trigram](cnid_sqlite.c.md#cnid_sqlite_trigram)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_empty_table

```c
static int cnid_sqlite_empty_table(CNID_sqlite_private *db, bool recreate)
```

Defined at lines 1574 to 1601.

Empty the volume's table and restart its CNIDs at CNID_START.

It runs inside the caller's transaction. Dropping the name index first keeps the emptying out of its change log; the index is rebuilt after.

Parameters:
* `db`: SQLite backend state
* `recreate`: true to drop the table and create it again, false to delete its rows

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_sqlite_create_table](cnid_sqlite.c.md#cnid_sqlite_create_table), [cnid_sqlite_delete_sequence_row](cnid_sqlite.c.md#cnid_sqlite_delete_sequence_row), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute), [cnid_sqlite_index_create](cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_index_drop](cnid_sqlite.c.md#cnid_sqlite_index_drop), [cnid_sqlite_seed_sequence](cnid_sqlite.c.md#cnid_sqlite_seed_sequence)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_delete

```c
int cnid_sqlite_delete(struct _cnid_db *cdb, const cnid_t id)
```

Defined at lines 1610 to 1652.

Remove a CNID from the SQLite table.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_delete_row

```c
static int cnid_sqlite_delete_row(struct _cnid_db *cdb, const cnid_t id, const cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino)
```

Defined at lines 1666 to 1711.

Remove a CNID's row if it records did, name, dev, ino.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0
* `did`: parent the row must record, in network order
* `name`: name the row must record
* `len`: length of name
* `dev`: device the row must record
* `ino`: inode the row must record

Returns: 1 when deleted, 0 when no row matched, or -1 with errno classified

Calls: [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_update_row_failed

```c
static int cnid_sqlite_update_row_failed(CNID_sqlite_private *db, int sqlite_return, int *owned)
```

Defined at lines 1721 to 1729.

Report a failed statement of a conditional update and roll it back.

Parameters:
* `db`: SQLite backend state
* `sqlite_return`: the statement's result code
* `owned`: owner flag of the update's transaction

Returns: -1 with errno classified

Calls: [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row)

### cnid_sqlite_update_row

```c
static int cnid_sqlite_update_row(struct _cnid_db *cdb, const cnid_t id, const cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino, const struct stat *st, cnid_replace_fn replace, void *arg)
```

Defined at lines 1751 to 1848.

Give a CNID's row st's dev and ino if it records did, name, dev, ino.

The write lock spans the check, replace and the update, so other sessions' writes wait; another row that records the stat's device and inode is stale, as the object holds them now, and goes in the same transaction.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0
* `did`: parent the row must record, in network order
* `name`: name the row must record
* `len`: length of name
* `dev`: device the row must record
* `ino`: inode the row must record
* `st`: stat whose device and inode the row takes
* `replace`: runs under the write lock once the row matched, or NULL
* `arg`: replace's argument

Returns: 1 when the row changed, 0 when no row matched, or -1 with errno classified, or with replace's errno when replace failed

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset), [cnid_sqlite_update_row_failed](cnid_sqlite.c.md#cnid_sqlite_update_row_failed)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_close

```c
void cnid_sqlite_close(struct _cnid_db *cdb)
```

Defined at lines 1859 to 1895.

Close the SQLite connection of a CNID database and free the database.

The call first folds the WAL back into the database with a TRUNCATE checkpoint and no busy timeout. Readers in other sessions can make the checkpoint skip, and the next close tries again.

Parameters:
* `cdb`: CNID database, and a NULL one logs an error

Calls: [close_prepared_stmt](cnid_sqlite.c.md#close_prepared_stmt)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_update

```c
int cnid_sqlite_update(struct _cnid_db *cdb, cnid_t id, const struct stat *st, cnid_t did, const char *name, size_t len)
```

Defined at lines 1912 to 2069.

Rewrite the entry of a CNID with a new name, parent, and stat.

An UPDATE that matches no row inserts the entry with its CNID. A SQLITE_CONSTRAINT collision retries once inside a transaction, after the call removes the rows that hold the name and parent or the device and inode.

Parameters:
* `cdb`: CNID database
* `id`: CNID to keep
* `st`: stat of the object
* `did`: new parent CNID
* `name`: new name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: 0, or -1 with errno classified

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_lookup

```c
cnid_t cnid_sqlite_lookup(struct _cnid_db *cdb, const struct stat *st, cnid_t did, const char *name, size_t len)
```

Defined at lines 2094 to 2373.

Find the CNID of an object by name and parent or by device and inode.

Extra matching rows are stale: each goes while it still records what the call read, or by its ID alone where its parent is outside the CNID range, and the call reports CNID_ERR_NOTFOUND. One whose ID is outside the range stays, and the call reports CNID_ERR_CORRUPT, as for a found row with an ID or parent outside the range.

A row with another name or parent means a server-side move or a reused inode. When its CNID equals the hint of the current add, the row takes the new name and parent. Otherwise, and for a row with another device or inode, the row goes while it still records what the call read, and the call reports CNID_ERR_NOTFOUND: cnid_sqlite_add inserts a new entry, or meets a row another session changed meanwhile and repeats the lookup.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object
* `did`: CNID of the parent directory, at least 2
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: the CNID, or CNID_INVALID with errno classified

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_rowid_ok](cnid_sqlite.c.md#cnid_sqlite_rowid_ok), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [strlcpy](../compat/strlcpy.c.md#strlcpy)

Called by: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_add

```c
cnid_t cnid_sqlite_add(struct _cnid_db *cdb, const struct stat *st, cnid_t did, const char *name, size_t len, cnid_t hint)
```

Defined at lines 2396 to 2661.

Find the CNID of an object or add a new entry for it.

A failed lookup leads to an insert only on CNID_ERR_NOTFOUND. The call refuses an empty name, a parent of 0, or an inode of 0. A usable hint goes in as an explicit rowid, unless a depletion emptied the table before. SQLITE_CONSTRAINT from a racing session drops the hint and repeats the lookup, up to CNID_SQLITE_ADD_ATTEMPTS times.

Near CNID_SQLITE_MAX_HINT the call warns once. At UINT32_MAX it empties the table, reseeds the sequence, marks the volume depleted, and fails with CNID_ERR_RESET, so the session ends.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object
* `did`: CNID of the parent directory
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN
* `hint`: CNID from the metadata of the object, or CNID_INVALID

Returns: the CNID, or CNID_INVALID with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_row_dev](cnid.c.md#cnid_row_dev), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute), [cnid_sqlite_hint_usable](cnid_sqlite.c.md#cnid_sqlite_hint_usable), [cnid_sqlite_index_changed](cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_get

```c
cnid_t cnid_sqlite_get(struct _cnid_db *cdb, cnid_t did, const char *name, size_t len)
```

Defined at lines 2675 to 2761.

Look up the CNID that a directory holds under a name.

A rowid outside the CNID range means a corrupted database.

Parameters:
* `cdb`: CNID database
* `did`: CNID of the directory
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: the CNID, or CNID_INVALID with errno CNID_ERR_NOTFOUND for a missing name or another classified value

Calls: [cnid_sqlite_rowid_ok](cnid_sqlite.c.md#cnid_sqlite_rowid_ok), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_resolve

```c
char * cnid_sqlite_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer, size_t len, uint64_t *dev, uint64_t *ino)
```

Defined at lines 2779 to 2879.

Resolve a CNID to the parent, name, device and inode of its row.

Only a missing row reports CNID_ERR_NOTFOUND, which afp_resolveid answers with the permanent AFPERR_NOID. A parent outside the CNID range or a NULL name means a corrupted database.

Parameters:
* `cdb`: CNID database
* `id`: CNID to resolve, receives the parent CNID or CNID_INVALID
* `buffer`: receives the name, always NUL-terminated
* `len`: size of buffer, not 0
* `dev`: receives the row's device
* `ino`: receives the row's inode

Returns: buffer, or NULL with errno classified

Calls: [cnid_sqlite_rowid_ok](cnid_sqlite.c.md#cnid_sqlite_rowid_ok), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset), [strlcpy](../compat/strlcpy.c.md#strlcpy)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_getstamp

```c
int cnid_sqlite_getstamp(struct _cnid_db *cdb, void *buffer, const size_t len)
```

Defined at lines 2892 to 2976.

Read the stamp of a volume from the volumes table.

A missing row or a NULL stamp means unusable data, not a failing backend, so both report CNID_ERR_CORRUPT and the session survives.

Parameters:
* `cdb`: CNID database
* `buffer`: receives the stamp, written as a string
* `len`: size of buffer

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset), [strlcpy](../compat/strlcpy.c.md#strlcpy)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_find_bind

```c
static int cnid_sqlite_find_bind(sqlite3_stmt *stmt, bool indexed, const struct sl_name_query *query, const struct sl_name_pattern *const *seeds, int nseeds, sqlite3_int64 after, sqlite3_int64 upto)
```

Defined at lines 2990 to 3018.

Bind a name search's parameters.

Parameters:
* `stmt`: the statement
* `indexed`: whether it searches through the index
* `query`: the name comparisons
* `seeds`: the seeds
* `nseeds`: number of seeds
* `after`: the Id the matches lie above, in host order
* `upto`: the Id the matches lie at or below, in host order

Returns: SQLITE_OK, or the result of the bind that failed

Calls: [sl_name_pattern_index_glob](../util/sl_names.c.md#sl_name_pattern_index_glob)

Called by: [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find)

### cnid_sqlite_find

```c
int cnid_sqlite_find(struct _cnid_db *cdb, const struct sl_name_query *query, const struct sl_name_pattern *const *seeds, int nseeds, cnid_t scope_did, struct cnid_find_cursor *cursor, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 3040 to 3234.

Find the CNIDs whose names match a query, for cnid_find.

The search reads on after the cursor's CNID. A folder search reads the Ids above the folder's first, as an entry takes a later Id than its folder; a broken name index turns the search into a scan.

Parameters:
* `cdb`: CNID database
* `query`: the name comparisons
* `seeds`: the query's seeds, or NULL for every name
* `nseeds`: number of seeds
* `scope_did`: CNID of the scope directory, or CNID_INVALID for an unscoped search
* `cursor`: where the search goes on
* `buffer`: receives the CNIDs in network order
* `buflen`: size of buffer
* `more_available`: receives true when more matches exist, or NULL

Returns: the number of CNIDs, or -1 with errno classified

Calls: [cnid_find_range](cnid.c.md#cnid_find_range), [cnid_find_under](cnid.c.md#cnid_find_under), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_find_bind](cnid_sqlite.c.md#cnid_sqlite_find_bind), [cnid_sqlite_index_abandon](cnid_sqlite.c.md#cnid_sqlite_index_abandon), [cnid_sqlite_index_broken](cnid_sqlite.c.md#cnid_sqlite_index_broken), [cnid_sqlite_index_stmt](cnid_sqlite.c.md#cnid_sqlite_index_stmt), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_rowid_ok](cnid_sqlite.c.md#cnid_sqlite_rowid_ok), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno), [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready), [cnid_sqlite_stmt_reset](cnid_sqlite.c.md#cnid_sqlite_stmt_reset)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_bind_new_stamp

```c
static int cnid_sqlite_bind_new_stamp(sqlite3_stmt *stmt, int idx)
```

Defined at lines 3246 to 3255.

Bind a new volume stamp, the current time, to a statement parameter.

The stamp is binary but has always been stored as text up to its first NUL, so it is bound the same way here.

Parameters:
* `stmt`: prepared statement
* `idx`: parameter index, counted from 1

Returns: the SQLite result of the bind

Calls: [strnlen](../compat/misc.c.md#strnlen)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_rebind_volume](cnid_sqlite.c.md#cnid_sqlite_rebind_volume)

### cnid_sqlite_rebind_volume

```c
static int cnid_sqlite_rebind_volume(const CNID_sqlite_private *db, const char *path)
```

Defined at lines 3271 to 3315.

Point a volume's row in the volumes table at its configured path.

The row is keyed by the volume UUID, which follows the volume name, while the stamp is read by path. A volume whose path changed under the same name keeps the row with the old path, since the open only inserts a missing row, and every open then fails for want of a stamp. This moves the row to the configured path, or adds it when it is gone, and clears its depletion mark. The stored stamp is kept, and a new one is set only where it is missing.

Parameters:
* `db`: SQLite backend state, its UUID set
* `path`: the volume's configured path

Returns: 0, or -1 with errno classified

Calls: [cnid_sqlite_bind_new_stamp](cnid_sqlite.c.md#cnid_sqlite_bind_new_stamp), [cnid_sqlite_set_errno](cnid_sqlite.c.md#cnid_sqlite_set_errno)

Called by: [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

### cnid_sqlite_wipe

```c
int cnid_sqlite_wipe(struct _cnid_db *cdb)
```

Defined at lines 3332 to 3388.

Recreate a volume's SQLite table and restart its CNIDs at CNID_START.

One transaction points the volume's row at its configured path, clears its depletion mark, recreates the table, and reseeds the sequence, so a rebuild also recovers a volume whose path changed under the same name. The call then clears the depletion flags of the connection, so a dbd rebuild restores the CNIDs from the metadata, and prepares the statements again. A failed reprepare leaves every statement closed until the database reopens.

Parameters:
* `cdb`: CNID database

Returns: 0, or -1 with errno classified, CNID_ERR_CLOSE after a failed reprepare

Calls: [close_prepared_stmt](cnid_sqlite.c.md#close_prepared_stmt), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_empty_table](cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_rebind_volume](cnid_sqlite.c.md#cnid_sqlite_rebind_volume), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [init_prepared_stmt](cnid_sqlite.c.md#init_prepared_stmt)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_dirlist

```c
static int cnid_sqlite_dirlist(struct _cnid_db *cdb, cnid_t did, size_t max, cnid_dirlist_fn fn, void *ctx)
```

Defined at lines 3400 to 3432.

Hand at most max rows of one folder to fn.

Parameters:
* `cdb`: CNID database
* `did`: the folder
* `max`: the rows to hand over at most
* `fn`: receives each row; nonzero stops the rows
* `ctx`: passed to fn

Returns: 0, or -1 when the query or fn failed

Calls: [cnid_sqlite_stmt_ready](cnid_sqlite.c.md#cnid_sqlite_stmt_ready)

Called by: [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new)

### cnid_sqlite_new

```c
static struct _cnid_db * cnid_sqlite_new(struct vol *vol)
```

Defined at lines 3440 to 3465.

Allocate a CNID database object with the SQLite function table.

Parameters:
* `vol`: volume of the database

Returns: the object, or NULL when calloc fails

Calls: [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_close](cnid_sqlite.c.md#cnid_sqlite_close), [cnid_sqlite_delete](cnid_sqlite.c.md#cnid_sqlite_delete), [cnid_sqlite_delete_row](cnid_sqlite.c.md#cnid_sqlite_delete_row), [cnid_sqlite_dirlist](cnid_sqlite.c.md#cnid_sqlite_dirlist), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find), [cnid_sqlite_find_narrows](cnid_sqlite.c.md#cnid_sqlite_find_narrows), [cnid_sqlite_get](cnid_sqlite.c.md#cnid_sqlite_get), [cnid_sqlite_getstamp](cnid_sqlite.c.md#cnid_sqlite_getstamp), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_resolve](cnid_sqlite.c.md#cnid_sqlite_resolve), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row), [cnid_sqlite_wipe](cnid_sqlite.c.md#cnid_sqlite_wipe)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_refused

```c
static bool cnid_sqlite_refused(const struct vol *vol, const char *dir, const struct stat *st)
```

Defined at lines 3477 to 3512.

Tell whether a private volume refuses a CNID directory it found, and log why.

Parameters:
* `vol`: the volume
* `dir`: the directory
* `st`: the directory's lstat or fstat

Returns: true for a symbolic link, the volume's own root, or another account's directory

Calls: [shell_quote](../util/unix.c.md#shell_quote)

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_report_orphan

```c
static void cnid_sqlite_report_orphan(const struct vol *vol, const char *dbdir)
```

Defined at lines 3525 to 3559.

Log an unused CNID database named after the volume in its share root.

The call looks for the v_localname file with the .sqlite suffix in the share root, unless the share root is the database directory. Only a regular file with the SQLite header counts, opened without following a link or blocking.

Parameters:
* `vol`: volume
* `dbdir`: database directory in use

Called by: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

### cnid_sqlite_open

```c
struct _cnid_db * cnid_sqlite_open(struct cnid_open_args *args)
```

Defined at lines 3581 to 4254.

Open the SQLite CNID backend for a volume.

A private volume's database stays its owner's, with mode 0600 in a 0700 directory that the call creates or checks as the calling process, which [cnid_open()](cnid.c.md#cnid_open) makes the owner. A shared volume's is shared, with mode 0666 in a 01777 directory that the call creates or checks as root. The directory is opened O_NOFOLLOW, a private one's path first losing the trailing slashes that make the open follow a final link. It opens the database with SQLITE_OPEN_NOFOLLOW and checks the -wal and -shm files before it turns on WAL, and the -wal file after.

The volumes table maps each volume path to its UUID, stamp, and depletion mark. A UUID that differs only in case takes the spelling on disk, and the call drops the tables of the same path under another UUID. A new CNID table starts its sequence at CNID_START.

Parameters:
* `args`: open arguments with the volume and the flags

Returns: the database, or NULL on error

Calls: [asprintf](../compat/misc.c.md#asprintf), [become_root](../util/unix.c.md#become_root), [close_prepared_stmt](cnid_sqlite.c.md#close_prepared_stmt), [cnid_sqlite_begin](cnid_sqlite.c.md#cnid_sqlite_begin), [cnid_sqlite_bind_new_stamp](cnid_sqlite.c.md#cnid_sqlite_bind_new_stamp), [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema), [cnid_sqlite_commit](cnid_sqlite.c.md#cnid_sqlite_commit), [cnid_sqlite_create_table](cnid_sqlite.c.md#cnid_sqlite_create_table), [cnid_sqlite_delete_sequence_row](cnid_sqlite.c.md#cnid_sqlite_delete_sequence_row), [cnid_sqlite_delete_volumes_row](cnid_sqlite.c.md#cnid_sqlite_delete_volumes_row), [cnid_sqlite_execute](cnid_sqlite.c.md#cnid_sqlite_execute), [cnid_sqlite_fchmod_companions](cnid_sqlite.c.md#cnid_sqlite_fchmod_companions), [cnid_sqlite_fchmod_regular](cnid_sqlite.c.md#cnid_sqlite_fchmod_regular), [cnid_sqlite_fold](cnid_sqlite.c.md#cnid_sqlite_fold), [cnid_sqlite_index_create](cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_index_drop](cnid_sqlite.c.md#cnid_sqlite_index_drop), [cnid_sqlite_match](cnid_sqlite.c.md#cnid_sqlite_match), [cnid_sqlite_names_left](cnid_sqlite.c.md#cnid_sqlite_names_left), [cnid_sqlite_new](cnid_sqlite.c.md#cnid_sqlite_new), [cnid_sqlite_refused](cnid_sqlite.c.md#cnid_sqlite_refused), [cnid_sqlite_report_orphan](cnid_sqlite.c.md#cnid_sqlite_report_orphan), [cnid_sqlite_rollback](cnid_sqlite.c.md#cnid_sqlite_rollback), [cnid_sqlite_seed_sequence](cnid_sqlite.c.md#cnid_sqlite_seed_sequence), [cnid_sqlite_uuid_usable](cnid_sqlite.c.md#cnid_sqlite_uuid_usable), [init_prepared_stmt](cnid_sqlite.c.md#init_prepared_stmt), [shell_quote](../util/unix.c.md#shell_quote), [stripped_slashes_basename](../util/unix.c.md#stripped_slashes_basename), [unbecome_root](../util/unix.c.md#unbecome_root), [uuid_strip_dashes](../util/cnid.c.md#uuid_strip_dashes)

Called through [`_cnid_module::cnid_open`](../../include/atalk/cnid.h.md#struct-_cnid_module) by: [cnid_open](cnid.c.md#cnid_open)

Dispatched via: [cnid_sqlite_module](cnid_sqlite.c.md#cnid_sqlite_module)

# Macros

* Undocumented: `CNID_SQLITE_ADD_ATTEMPTS`, `CNID_SQLITE_BUSY_TIMEOUT`, `CNID_SQLITE_CHECK_DB`, `CNID_SQLITE_EMPTY_PROBE_TRIES`, `CNID_SQLITE_FIND_AFTER`, `CNID_SQLITE_FIND_ARM_SQL`, `CNID_SQLITE_FIND_INDEX_SQL`, `CNID_SQLITE_FIND_LOG_SQL`, `CNID_SQLITE_FIND_MATCH`, `CNID_SQLITE_FIND_RANGE`, `CNID_SQLITE_FIND_UPTO`, `CNID_SQLITE_HINT_RESERVE`, `CNID_SQLITE_INDEX_BATCH`, `CNID_SQLITE_INDEX_DROP_SQL`, `CNID_SQLITE_INDEX_LOGGED_SQL`, `CNID_SQLITE_INDEX_MOVE`, `CNID_SQLITE_INDEX_OBJECTS`, `CNID_SQLITE_INDEX_OBJECTS_SQL`, `CNID_SQLITE_INDEX_SOUND_SQL`, `CNID_SQLITE_INDEX_SQL`, `CNID_SQLITE_INDEX_UPDATE_SQL`, `CNID_SQLITE_MAX_HINT`, `CNID_SQLITE_NAMES`, `CNID_SQLITE_STR`, `CNID_SQLITE_STR_`
