---
type: C Source File
title: "libatalk/cnid/cnid.c"
description: "The CNID database front end and backend registry."
resource: "https://github.com/Netatalk/netatalk/blob/main/libatalk/cnid/cnid.c"
tags: ["libatalk/cnid"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-26T09:27:24+01:00 }
---

Part of the [libatalk/cnid](../cnid.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/cnid.h](../../include/atalk/cnid.h.md)
* [atalk/cnid_private.h](../../include/atalk/cnid_private.h.md)
* [atalk/globals.h](../../include/atalk/globals.h.md)
* [atalk/logger.h](../../include/atalk/logger.h.md)
* [atalk/sl_names.h](../../include/atalk/sl_names.h.md)
* [atalk/util.h](../../include/atalk/util.h.md)
* [atalk/volume.h](../../include/atalk/volume.h.md)
* System headers: `arpa/inet.h`, `errno.h`, `stdlib.h`, `string.h`, `strings.h`, `sys/param.h`, `sys/types.h`, `time.h`, `unistd.h`

# Functions

### cnid_module_named

```c
static const cnid_module * cnid_module_named(const char *name)
```

Defined at lines 56 to 65.

Find a registered CNID backend by name, ignoring case.

Parameters:
* `name`: backend name

Returns: the backend module, or NULL

Called by: [cnid_open](cnid.c.md#cnid_open), [cnid_register](cnid.c.md#cnid_register), [cnid_scheme_registered](cnid.c.md#cnid_scheme_registered)

Uses file-scope variables: `modules`

### cnid_scheme_registered

```c
bool cnid_scheme_registered(const char *name)
```

Defined at lines 73 to 76.

Tell whether cnid_register added a CNID backend of a name.

Parameters:
* `name`: backend name, compared without case

Returns: true when cnid_module_named finds it

Calls: [cnid_module_named](cnid.c.md#cnid_module_named)

Called by: [main](../../bin/dbd/cmd_dbd.c.md#main), [openvol_optional](../../bin/nad/nad_util.c.md#openvol_optional), [resolve_metadata_volume](../../bin/nad/megatron.c.md#resolve_metadata_volume)

### cnid_register

```c
void cnid_register(struct _cnid_module *module)
```

Defined at lines 87 to 105.

Add a CNID backend to the list of registered backends.

A second backend with the same name, compared without case, only logs an error. A backend cannot leave the registry again and must remain alive for the lifetime of the process.

Parameters:
* `module`: backend to add, kept by pointer

Calls: [cnid_module_named](cnid.c.md#cnid_module_named)

Called by: [cnid_init](cnid_init.c.md#cnid_init)

Uses file-scope variables: `modules`

### cnid_open

```c
struct _cnid_db * cnid_open(struct vol *vol, char *type, int flags)
```

Defined at lines 122 to 185.

Open the CNID database of a volume with the backend that a scheme names.

An unknown scheme falls back to DEFAULT_CNID_SCHEME with a warning. A build without MySQL refuses the mysql scheme instead. CNID_FLAG_NODEV in flags also lands in the database flags. A caller at euid 0 opens a private volume as its owner, through [become_owner()](../util/unix.c.md#become_owner), and a failed switch fails the open.

Parameters:
* `vol`: volume of the database
* `type`: CNID scheme name
* `flags`: CNID_FLAG_* open flags

Returns: the database, or NULL when no backend fits or the open fails

Calls: [become_owner](../util/unix.c.md#become_owner), [cnid_module_named](cnid.c.md#cnid_module_named), [unbecome_owner](../util/unix.c.md#unbecome_owner)

Called by: [main](../../bin/dbd/cmd_dbd.c.md#main), [openvol_optional](../../bin/nad/nad_util.c.md#openvol_optional), [resolve_metadata_volume](../../bin/nad/megatron.c.md#resolve_metadata_volume), [volume_openDB](../../etc/afpd/volume.c.md#volume_opendb)

Calls through [`_cnid_module::cnid_open`](../../include/atalk/cnid.h.md#struct-_cnid_module): [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open)

Mentioned in the documentation of: [cnid_sqlite_open](cnid_sqlite.c.md#cnid_sqlite_open), [create_appledesktop_folder](../../etc/afpd/desktop.c.md#create_appledesktop_folder)

### valide

```c
static cnid_t valide(cnid_t id)
```

Defined at lines 199 to 221.

Reject a CNID from a backend that falls in the reserved range.

An ID under CNID_START means a corrupted database. The first such ID logs an error, and each one sets errno to CNID_ERR_CORRUPT. CNID_INVALID passes with the errno of the backend. Callers read the CNID_ERR_* value to choose between a permanent reply and a retry, and CNID_ERR_DB ends the session. The logger keeps errno, so the value stays until a later call replaces it.

Parameters:
* `id`: CNID in network order

Returns: id, or CNID_INVALID

Called by: [cnid_add](cnid.c.md#cnid_add), [cnid_get](cnid.c.md#cnid_get), [cnid_lookup](cnid.c.md#cnid_lookup)

### dirtab_hash

```c
static uint64_t dirtab_hash(const char *name, size_t len)
```

Defined at lines 260 to 269.

FNV-1a hash of a name.

Parameters:
* `name`: the name
* `len`: its length

Returns: the hash

Called by: [dirtab_lookup](cnid.c.md#dirtab_lookup), [dirtab_take](cnid.c.md#dirtab_take)

### dirtab_empty

```c
static void dirtab_empty(struct cnid_dirtab *t)
```

Defined at lines 276 to 281.

Free a table's rows and mark it free.

Parameters:
* `t`: the table

Called by: [cnid_close](cnid.c.md#cnid_close), [cnid_dir_arm](cnid.c.md#cnid_dir_arm), [cnid_dir_forget](cnid.c.md#cnid_dir_forget)

### dirtab_of

```c
static struct cnid_dirtab * dirtab_of(const struct _cnid_db *cdb, cnid_t did)
```

Defined at lines 290 to 300.

The table a folder holds, or NULL.

Parameters:
* `cdb`: CNID database
* `did`: the folder

Returns: the table, or NULL

Called by: [cnid_add](cnid.c.md#cnid_add), [cnid_dir_arm](cnid.c.md#cnid_dir_arm), [cnid_dir_forget](cnid.c.md#cnid_dir_forget)

### dirtab_take

```c
static int dirtab_take(void *ctx, uint64_t id, const char *name, size_t len, uint64_t dev, uint64_t ino)
```

Defined at lines 313 to 342.

Take one row of a folder into its table.

Parameters:
* `ctx`: the table
* `id`: the row's CNID
* `name`: the row's name
* `len`: the name's length
* `dev`: the row's device
* `ino`: the row's inode

Returns: 0, or -1 when the rows cannot grow

Calls: [dirtab_hash](cnid.c.md#dirtab_hash)

Called by: [dirtab_load](cnid.c.md#dirtab_load)

### dirtab_load

```c
static void dirtab_load(struct _cnid_db *cdb, struct cnid_dirtab *t)
```

Defined at lines 354 to 392.

Load a folder's rows from one backend query.

A failed query or allocation turns the table off, and the folder's names take the backend; so does a row that finds no free slot within CNID_DIRTAB_PROBES of its own, which names chosen to collide make.

Parameters:
* `cdb`: CNID database
* `t`: the folder's table

Calls: [dirtab_take](cnid.c.md#dirtab_take)

Called by: [cnid_add](cnid.c.md#cnid_add)

Calls through [`_cnid_db::cnid_dirlist`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### dirtab_lookup

```c
static cnid_t dirtab_lookup(const struct cnid_dirtab *t, const char *name, size_t len, uint64_t dev, uint64_t ino)
```

Defined at lines 405 to 425.

A loaded table's CNID for a name whose row holds the object's device and inode.

Parameters:
* `t`: the folder's table
* `name`: the name
* `len`: its length
* `dev`: the object's device, as the backend stores it
* `ino`: the object's inode

Returns: the CNID, or CNID_INVALID

Calls: [dirtab_hash](cnid.c.md#dirtab_hash)

Called by: [cnid_add](cnid.c.md#cnid_add)

### dirtab_off

```c
static void dirtab_off(const struct _cnid_db *cdb)
```

Defined at lines 432 to 439.

Turn the loaded tables off: a CNID write may have moved a row.

Parameters:
* `cdb`: CNID database

Called by: [cnid_delete](cnid.c.md#cnid_delete), [cnid_delete_row](cnid.c.md#cnid_delete_row), [cnid_update](cnid.c.md#cnid_update), [cnid_update_row](cnid.c.md#cnid_update_row), [cnid_wipe](cnid.c.md#cnid_wipe)

### cnid_dir_arm

```c
void cnid_dir_arm(struct _cnid_db *cdb, cnid_t did)
```

Defined at lines 452 to 480.

Let one backend query answer a folder's cnid_add calls.

The rows load at the folder's (CNID_DIRTAB_MISSES + 1)-th call. Arming a folder again drops its rows, and the least recently armed table makes room.

Parameters:
* `cdb`: CNID database, where a backend without cnid_dirlist arms nothing
* `did`: the folder

Calls: [dirtab_empty](cnid.c.md#dirtab_empty), [dirtab_of](cnid.c.md#dirtab_of)

Called by: [enumerate_in](../../etc/afpd/enumerate.c.md#enumerate_in)

Uses file-scope variables: `dirtab_clock`

### cnid_dir_forget

```c
void cnid_dir_forget(struct _cnid_db *cdb, cnid_t did)
```

Defined at lines 488 to 495.

Free a folder's table.

Parameters:
* `cdb`: CNID database, or NULL
* `did`: the folder

Calls: [dirtab_empty](cnid.c.md#dirtab_empty), [dirtab_of](cnid.c.md#dirtab_of)

Called by: [dir_modify](../../etc/afpd/directory.c.md#dir_modify), [enumerate_in](../../etc/afpd/enumerate.c.md#enumerate_in), [sd_drop](../../etc/afpd/enumerate.c.md#sd_drop)

### cnid_dir_serve

```c
void cnid_dir_serve(struct _cnid_db *cdb, cnid_t did)
```

Defined at lines 504 to 509.

Let a folder's table answer [cnid_add()](cnid.c.md#cnid_add) while its listing's batch runs, and no table outside one.

Parameters:
* `cdb`: CNID database, or NULL
* `did`: the folder, CNID_INVALID when the batch ends

Called by: [enumerate_in](../../etc/afpd/enumerate.c.md#enumerate_in)

### cnid_close

```c
void cnid_close(struct _cnid_db *db)
```

Defined at lines 516 to 529.

Close a CNID database through its backend.

Parameters:
* `db`: database, and a NULL one logs an error

Calls: [dirtab_empty](cnid.c.md#dirtab_empty)

Called by: [afp_openvol](../../etc/afpd/volume.c.md#afp_openvol), [close_metadata_volume](../../bin/nad/megatron.c.md#close_metadata_volume), [closevol](../../bin/nad/nad_util.c.md#closevol), [closevol](../../etc/afpd/volume.c.md#closevol), [main](../../bin/dbd/cmd_dbd.c.md#main), [nad_cleanup](../../bin/nad/nad.c.md#nad_cleanup)

Calls through [`_cnid_db::cnid_close`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_row_dev

```c
uint64_t cnid_row_dev(const struct _cnid_db *cdb, const struct stat *st)
```

Defined at lines 540 to 543.

The device a CNID row records for st: 0 under CNID_FLAG_NODEV.

Every write, lookup and check of a row's device goes through it.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object

Returns: the device

Called by: [cnid_add](cnid.c.md#cnid_add), [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_mysql_update_row_params](cnid_mysql.c.md#cnid_mysql_update_row_params), [cnid_row_holds](cnid.c.md#cnid_row_holds), [cnid_sqlite_add](cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_lookup](cnid_sqlite.c.md#cnid_sqlite_lookup), [cnid_sqlite_update](cnid_sqlite.c.md#cnid_sqlite_update), [cnid_sqlite_update_row](cnid_sqlite.c.md#cnid_sqlite_update_row), [dirlookup_internal](../../etc/afpd/directory.c.md#dirlookup_internal)

Mentioned in the documentation of: [cnid_row_holds](cnid.c.md#cnid_row_holds)

### cnid_add

```c
cnid_t cnid_add(struct _cnid_db *cdb, const struct stat *st, const cnid_t did, const char *name, const size_t len, cnid_t hint)
```

Defined at lines 563 to 595.

Add an object to the CNID database or find its existing CNID.

The call clears errno before it asks the backend, so errno reports the classification of this call only. The result passes through valide. While the folder's listing batch runs, its table answers for an object last changed before the second preceding the table's load, whose row holds the object's device and inode, unless hint names another CNID.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object, for the device and inode
* `did`: CNID of the parent directory
* `name`: name on disk
* `len`: length of name, where 0 fails with CNID_ERR_PARAM
* `hint`: CNID that the metadata of the object carries, or CNID_INVALID

Returns: the CNID, or CNID_INVALID with errno set to a CNID_ERR_* value or 0

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev), [dirtab_load](cnid.c.md#dirtab_load), [dirtab_lookup](cnid.c.md#dirtab_lookup), [dirtab_of](cnid.c.md#dirtab_of), [valide](cnid.c.md#valide)

Called by: [check_cnid](../../bin/dbd/cmd_dbd_scanvol.c.md#check_cnid), [cnid_for_path](../util/cnid.c.md#cnid_for_path), [cnid_for_paths_parent](../../bin/nad/nad_util.c.md#cnid_for_paths_parent), [get_id](../../etc/afpd/file.c.md#get_id), [object_cnid](../../etc/afpd/directory.c.md#object_cnid), [reenumerate_loop](../../etc/afpd/file.c.md#reenumerate_loop)

Calls through [`_cnid_db::cnid_add`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

Mentioned in the documentation of: [cnid_dir_serve](cnid.c.md#cnid_dir_serve), [cnid_for_path](../util/cnid.c.md#cnid_for_path)

### cnid_delete

```c
int cnid_delete(struct _cnid_db *cdb, cnid_t id)
```

Defined at lines 604 to 611.

Remove a CNID from the database.

Parameters:
* `cdb`: CNID database
* `id`: CNID to remove

Returns: the backend result, 0 on success

Calls: [dirtab_off](cnid.c.md#dirtab_off)

Called by: [afp_delete](../../etc/afpd/filedir.c.md#afp_delete), [afp_deleteid](../../etc/afpd/file.c.md#afp_deleteid), [afp_exchangefiles](../../etc/afpd/file.c.md#afp_exchangefiles), [deletecurdir](../../etc/afpd/directory.c.md#deletecurdir), [deletefile](../../etc/afpd/file.c.md#deletefile), [dir_modify](../../etc/afpd/directory.c.md#dir_modify), [of_closefork](../../etc/afpd/ofork.c.md#of_closefork), [rm](../../bin/nad/nad_rm.c.md#rm), [rmdir_with_cnid](../../bin/nad/nad_rmdir.c.md#rmdir_with_cnid)

Calls through [`_cnid_db::cnid_delete`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_delete_row

```c
int cnid_delete_row(struct _cnid_db *cdb, cnid_t id, cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino)
```

Defined at lines 628 to 634.

Remove a CNID's row if it records did, name, dev, ino.

Parameters:
* `cdb`: CNID database
* `id`: CNID to remove
* `did`: the parent the row must record
* `name`: the name the row must record, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) hands it back
* `len`: length of name, up to MAXPATHLEN
* `dev`: the device the row must record, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) hands it back
* `ino`: the inode the row must record

Returns: 1 when the row went, 0 when no row of the CNID records them, or -1 with errno classified

Calls: [dirtab_off](cnid.c.md#dirtab_off)

Called by: [retire_row](../../etc/afpd/directory.c.md#retire_row)

Calls through [`_cnid_db::cnid_delete_row`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_get

```c
cnid_t cnid_get(struct _cnid_db *cdb, const cnid_t did, char *name, const size_t len)
```

Defined at lines 645 to 652.

Look up the CNID of a name in a directory.

Parameters:
* `cdb`: CNID database
* `did`: CNID of the directory
* `name`: name on disk
* `len`: length of name

Returns: the CNID after valide, or CNID_INVALID

Calls: [valide](cnid.c.md#valide)

Called by: [ad_addcomment](../../etc/afpd/desktop.c.md#ad_addcomment), [ad_rmvcomment](../../etc/afpd/desktop.c.md#ad_rmvcomment), [afp_delete](../../etc/afpd/filedir.c.md#afp_delete), [afp_setacl](../../etc/afpd/acls.c.md#afp_setacl), [deletefile](../../etc/afpd/file.c.md#deletefile), [dir_modify](../../etc/afpd/directory.c.md#dir_modify), [ea_written](../../etc/afpd/extattrs.c.md#ea_written), [getmetadata](../../etc/afpd/file.c.md#getmetadata), [moveandrename](../../etc/afpd/filedir.c.md#moveandrename), [of_closefork](../../etc/afpd/ofork.c.md#of_closefork), [of_hint_siblings](../../etc/afpd/ofork.c.md#of_hint_siblings), [setfilparams](../../etc/afpd/file.c.md#setfilparams), [symlink_keeps_cnid](../../etc/afpd/file.c.md#symlink_keeps_cnid)

Calls through [`_cnid_db::cnid_get`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_getstamp

```c
int cnid_getstamp(struct _cnid_db *cdb, void *buffer, const size_t len)
```

Defined at lines 666 to 687.

Read the stamp of a CNID database.

A backend without stamps gets the current time instead, which makes every cached CNID stale.

Parameters:
* `cdb`: CNID database
* `buffer`: receives the stamp
* `len`: size of buffer

Returns: the backend result, or for a backend without stamps 0, or -1 when buffer cannot hold a time_t

Called by: [afp_openvol](../../etc/afpd/volume.c.md#afp_openvol), [cmd_dbd_scanvol](../../bin/dbd/cmd_dbd_scanvol.c.md#cmd_dbd_scanvol), [dbd_readdir](../../bin/dbd/cmd_dbd_scanvol.c.md#dbd_readdir), [openvol_optional](../../bin/nad/nad_util.c.md#openvol_optional), [resolve_metadata_volume](../../bin/nad/megatron.c.md#resolve_metadata_volume)

Calls through [`_cnid_db::cnid_getstamp`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_lookup

```c
cnid_t cnid_lookup(struct _cnid_db *cdb, const struct stat *st, const cnid_t did, char *name, const size_t len)
```

Defined at lines 700 to 708.

Look up the CNID of an object by name and parent or by device and inode.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object
* `did`: CNID of the parent directory
* `name`: name on disk
* `len`: length of name

Returns: the CNID after valide, or CNID_INVALID

Calls: [valide](cnid.c.md#valide)

Called by: [afp_createid](../../etc/afpd/file.c.md#afp_createid), [afp_exchangefiles](../../etc/afpd/file.c.md#afp_exchangefiles), [dir_modify](../../etc/afpd/directory.c.md#dir_modify), [enumerate_in](../../etc/afpd/enumerate.c.md#enumerate_in), [update_cnid](../../bin/dbd/cmd_dbd_scanvol.c.md#update_cnid)

Calls through [`_cnid_db::cnid_lookup`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_find_narrows

```c
static bool cnid_find_narrows(const struct sl_name_pattern *seed, void *ctx)
```

Defined at lines 718 to 722.

[sl_name_query_seeds()](../util/sl_names.c.md#sl_name_query_seeds) test: whether the backend narrows by a seed

Parameters:
* `seed`: the seed
* `ctx`: the CNID database

Returns: the backend's answer, false for a backend without the test

Called by: [cnid_find_next](cnid.c.md#cnid_find_next)

Calls through [`_cnid_db::cnid_find_narrows`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_find_scoped

```c
int cnid_find_scoped(struct _cnid_db *cdb, const struct sl_name_query *query, cnid_t scope_did, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 751 to 760.

Find the CNIDs whose names match a query, in a directory's subtree.

Centralises parameter validation so all CNID backends behave identically against bad input. A backend that narrows by every seed of the query reads their candidates in one search, otherwise every name. The results are the first matches of the whole query in CNID order, each once, so the buffer's room counts matches. With `scope_did` other than CNID_INVALID only entries beneath that directory match, the directory itself excluded, those above its CNID first.

`more_available`, when non-NULL, is false after any failure, the wrapper's included, and true when more matches exist than fit.

Parameters:
* `cdb`: CNID database handle
* `query`: the name comparisons
* `scope_did`: CNID of the scope directory in network byte order, or CNID_INVALID for the whole volume
* `buffer`: receives the CNIDs in network byte order
* `buflen`: capacity of `buffer` in bytes, at least CNID_FIND_MIN_BUFLEN
* `more_available`: set to true when more matches exist than fit, NULL to opt out

Returns: number of CNIDs written to `buffer` on success, -1 on failure (errno = CNID_ERR_PARAM for invalid arguments, otherwise the backend's CNID_ERR_* classification, or 0 where it makes none)

Calls: [cnid_find_end](cnid.c.md#cnid_find_end), [cnid_find_next](cnid.c.md#cnid_find_next)

Called by: [cnid_find_string](cnid.c.md#cnid_find_string)

Mentioned in the documentation of: [cnid_find_next](cnid.c.md#cnid_find_next), [cnid_find_string](cnid.c.md#cnid_find_string)

### cnid_find_next

```c
int cnid_find_next(struct _cnid_db *cdb, const struct sl_name_query *query, cnid_t scope_did, struct cnid_find_cursor **cursor, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 782 to 826.

[cnid_find_scoped()](cnid.c.md#cnid_find_scoped) in batches: each call returns the matches that follow the last call's

The batches together hold the results of one [cnid_find_scoped()](cnid.c.md#cnid_find_scoped) call with a buffer of their sum, in the same order. No statement or transaction stays open between the calls.

Parameters:
* `cdb`: CNID database handle
* `query`: the name comparisons, the same each call
* `scope_did`: as for [cnid_find_scoped()](cnid.c.md#cnid_find_scoped), the same each call
* `cursor`: where the search goes on, NULL before the first call; [cnid_find_end()](cnid.c.md#cnid_find_end) frees it
* `buffer`: receives the CNIDs in network byte order
* `buflen`: capacity of `buffer` in bytes, at least CNID_FIND_MIN_BUFLEN
* `more_available`: set to true when more matches follow, NULL to opt out

Returns: as [cnid_find_scoped()](cnid.c.md#cnid_find_scoped)

Calls: [cnid_find_narrows](cnid.c.md#cnid_find_narrows), [sl_name_query_seeds](../util/sl_names.c.md#sl_name_query_seeds)

Called by: [cnid_find_scoped](cnid.c.md#cnid_find_scoped), [sl_cnid_next_batch](../../etc/spotlight/cnid/sl_cnid.c.md#sl_cnid_next_batch)

Calls through [`_cnid_db::cnid_find`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_find_end

```c
void cnid_find_end(struct cnid_find_cursor *cursor)
```

Defined at lines 833 to 840.

Free what a name search kept between its batches.

Parameters:
* `cursor`: the search's cursor, or NULL

Called by: [cnid_find_scoped](cnid.c.md#cnid_find_scoped), [sl_cnid_query_free](../../etc/spotlight/cnid/sl_cnid.c.md#sl_cnid_query_free)

Mentioned in the documentation of: [cnid_find_next](cnid.c.md#cnid_find_next)

### cnid_find_range

```c
bool cnid_find_range(cnid_t scope_did, cnid_t after, int pass, uint32_t *lo, uint32_t *hi)
```

Defined at lines 855 to 876.

The Id range a pass of a name search reads after a cursor's CNID.

A folder search reads the Ids above its folder's first, then the rest, so the CNID a batch ends on tells its pass.

Parameters:
* `scope_did`: the search's folder, or CNID_INVALID
* `after`: the cursor's CNID, CNID_INVALID before the first
* `pass`: 0 or 1
* `lo`: receives the Id the range's rows lie above
* `hi`: receives the Id they reach at most

Returns: true when the search reads the pass from the cursor on

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find)

### cnid_find_under

```c
int cnid_find_under(struct _cnid_db *cdb, struct cnid_find_scope *sc, cnid_t did)
```

Defined at lines 891 to 928.

Tell whether an entry's folder is the search's folder or under it.

The walk climbs to the search's folder, the root or a kept verdict; a missing or corrupt row, or a loop, leaves the entry outside.

Parameters:
* `cdb`: CNID database
* `sc`: the search's folder and the verdicts, zeroed but for the folder before the first call
* `did`: CNID of the entry's folder, in network order

Returns: 1 when the entry lies under the search's folder, 0 when outside, -1 when a resolve fails otherwise, errno classified

Calls: [cnid_resolve](cnid.c.md#cnid_resolve)

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find), [cnid_sqlite_find](cnid_sqlite.c.md#cnid_sqlite_find)

Mentioned in the documentation of: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

### cnid_schema_order

```c
static int cnid_schema_order(const void *a, const void *b)
```

Defined at lines 937 to 940.

Order two lines of a schema description.

Parameters:
* `a`: a line
* `b`: another

Returns: as strcmp()

Called by: [cnid_schema_differ](cnid.c.md#cnid_schema_differ)

### cnid_schema_differ

```c
bool cnid_schema_differ(char **live, int nlive, char **want, int nwant, char *what, size_t size)
```

Defined at lines 955 to 984.

Tell whether a table's schema differs from the wanted one, and how.

The order of the lines does not count; both arrays are sorted in place.

Parameters:
* `live`: the volume's table's lines
* `nlive`: their number
* `want`: the lines of the table this netatalk creates
* `nwant`: their number
* `what`: receives the first difference, for the log
* `size`: room in what

Returns: true when the descriptions differ

Calls: [cnid_schema_order](cnid.c.md#cnid_schema_order)

Called by: [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema)

### cnid_log_rebuild

```c
void cnid_log_rebuild(const struct vol *vol, const char *what)
```

Defined at lines 994 to 1006.

Log that a volume's CNID database needs a rebuild, and the command.

The command names the config file that afpd or dbd read, quoted for a shell.

Parameters:
* `vol`: the volume
* `what`: the reason, for the log

Calls: [shell_quote](../util/unix.c.md#shell_quote)

Called by: [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_sqlite_check_schema](cnid_sqlite.c.md#cnid_sqlite_check_schema), [cnid_sqlite_index_abandon](cnid_sqlite.c.md#cnid_sqlite_index_abandon)

### cnid_find_string

```c
static int cnid_find_string(struct _cnid_db *cdb, const char *name, size_t namelen, bool exact, unsigned int flags, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 1023 to 1056.

Find the CNIDs for a name string, within names or as whole names.

Parameters:
* `cdb`: CNID database handle
* `name`: the name in the volume's charset, UTF-8 for a handle without a volume, NUL-terminated
* `namelen`: bytes in `name`, range 1..MAXPATHLEN
* `exact`: match whole names, the name's wildcards escaped
* `flags`: SL_NAMES_CASE and SL_NAMES_DIACRITIC bits
* `buffer`: receives the CNIDs in network byte order
* `buflen`: capacity of `buffer` in bytes
* `more_available`: set to true when more matches exist than fit, NULL to opt out

Returns: the number of CNIDs, or -1 as [cnid_find_scoped()](cnid.c.md#cnid_find_scoped) fails

Calls: [cnid_find_scoped](cnid.c.md#cnid_find_scoped), [sl_name_query_free](../util/sl_names.c.md#sl_name_query_free), [sl_name_query_term_in](../util/sl_names.c.md#sl_name_query_term_in)

Called by: [cnid_find](cnid.c.md#cnid_find), [cnid_find_exact](cnid.c.md#cnid_find_exact)

### cnid_find

```c
int cnid_find(struct _cnid_db *cdb, const char *name, size_t namelen, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 1085 to 1090.

Search the CNID database for entries whose name contains a term.

The term follows Spotlight's value syntax: '*' matches any run of characters, '?' one character, and a backslash makes the next character literal; a backslash at the end means itself. Letters match without regard to case. Centralises parameter validation so all CNID backends behave identically against bad input.

`more_available`, when non-NULL, is false after any failure, the wrapper's included, and true when more matches exist than fit.

Parameters:
* `cdb`: CNID database handle
* `name`: term to search for in the volume's charset, UTF-8 for a handle without a volume, NUL-terminated
* `namelen`: bytes in `name`, range 1..MAXPATHLEN
* `buffer`: receives the CNIDs in network byte order
* `buflen`: capacity of `buffer` in bytes, at least CNID_FIND_MIN_BUFLEN
* `more_available`: set to true when more matches exist than fit, NULL to opt out

Returns: number of CNIDs written to `buffer` on success, -1 on failure (errno = CNID_ERR_PARAM for invalid arguments, CNID_ERR_BUSY when the term does not parse, otherwise the backend's CNID_ERR_* classification, or 0 where it makes none)

Calls: [cnid_find_string](cnid.c.md#cnid_find_string)

Called by: [nad_find](../../bin/nad/nad_find.c.md#nad_find)

Mentioned in the documentation of: [cnid_find_exact](cnid.c.md#cnid_find_exact)

### cnid_find_exact

```c
int cnid_find_exact(struct _cnid_db *cdb, const char *name, size_t namelen, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 1112 to 1118.

[cnid_find()](cnid.c.md#cnid_find) for whole names, every character of the name literal

Letters match without regard to case or diacritics, so the result holds every name that a comparison without regard to case takes, I with dot above against i included, for a caller such as Catalog Search that compares each name itself.

Parameters:
* `cdb`: CNID database handle
* `name`: name to search for in the volume's charset, UTF-8 for a handle without a volume, NUL-terminated
* `namelen`: bytes in `name`, range 1..MAXPATHLEN
* `buffer`: receives the CNIDs in network byte order
* `buflen`: capacity of `buffer` in bytes, at least CNID_FIND_MIN_BUFLEN
* `more_available`: set to true when more matches exist than fit, NULL to opt out

Returns: the number of CNIDs, or -1 as [cnid_find()](cnid.c.md#cnid_find) fails

Calls: [cnid_find_string](cnid.c.md#cnid_find_string)

Called by: [catsearch_db](../../etc/afpd/catsearch.c.md#catsearch_db)

Mentioned in the documentation of: [catsearch_db](../../etc/afpd/catsearch.c.md#catsearch_db)

### cnid_resolve_row

```c
char * cnid_resolve_row(struct _cnid_db *cdb, cnid_t *id, void *buffer, size_t len, uint64_t *dev, uint64_t *ino)
```

Defined at lines 1135 to 1153.

Resolve a CNID to the name, parent, device and inode its row records.

A stored name of "." or ".." means a corrupted database, and the call then fails with CNID_ERR_CORRUPT.

Parameters:
* `cdb`: CNID database
* `id`: CNID to resolve, receives the parent CNID or CNID_INVALID
* `buffer`: work buffer for the name
* `len`: size of buffer
* `dev`: receives the row's device, for [cnid_row_holds()](cnid.c.md#cnid_row_holds)
* `ino`: receives the row's inode

Returns: the name inside buffer, or NULL

Called by: [cnid_resolve](cnid.c.md#cnid_resolve), [dirlookup_internal](../../etc/afpd/directory.c.md#dirlookup_internal), [retire_row](../../etc/afpd/directory.c.md#retire_row), [symlink_keeps_cnid](../../etc/afpd/file.c.md#symlink_keeps_cnid)

Calls through [`_cnid_db::cnid_resolve`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

Mentioned in the documentation of: [cnid_delete_row](cnid.c.md#cnid_delete_row), [cnid_resolve](cnid.c.md#cnid_resolve), [cnid_row_holds](cnid.c.md#cnid_row_holds), [cnid_update_row](cnid.c.md#cnid_update_row)

### cnid_resolve

```c
char * cnid_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer, size_t len)
```

Defined at lines 1165 to 1170.

Resolve a CNID to its name and parent directory.

Parameters:
* `cdb`: CNID database
* `id`: CNID to resolve, receives the parent CNID or CNID_INVALID
* `buffer`: work buffer for the name
* `len`: size of buffer

Returns: the name inside buffer, or NULL, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) answers

Calls: [cnid_resolve_row](cnid.c.md#cnid_resolve_row)

Called by: [afp_deleteid](../../etc/afpd/file.c.md#afp_deleteid), [afp_resolveid](../../etc/afpd/file.c.md#afp_resolveid), [catsearch_db](../../etc/afpd/catsearch.c.md#catsearch_db), [cnid_find_under](cnid.c.md#cnid_find_under), [nad_find](../../bin/nad/nad_find.c.md#nad_find), [object_cnid](../../etc/afpd/directory.c.md#object_cnid), [private_demangle](../../etc/afpd/mangle.c.md#private_demangle), [sl_cnid_to_path](../../etc/spotlight/cnid/sl_cnid.c.md#sl_cnid_to_path), [sl_rpc_fetchAttributesForOIDArray](../../etc/afpd/spotlight.c.md#sl_rpc_fetchattributesforoidarray), [sl_rpc_storeAttributesForOIDArray](../../etc/afpd/spotlight.c.md#sl_rpc_storeattributesforoidarray)

Mentioned in the documentation of: [sl_cnid_to_path](../../etc/spotlight/cnid/sl_cnid.c.md#sl_cnid_to_path)

### cnid_row_holds

```c
bool cnid_row_holds(const struct _cnid_db *cdb, uint64_t dev, uint64_t ino, const struct stat *st)
```

Defined at lines 1181 to 1185.

Tell whether st shows the device and inode a CNID row records.

Parameters:
* `cdb`: CNID database
* `dev`: the row's device, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) hands it back
* `ino`: the row's inode
* `st`: the stat

Returns: true when [cnid_row_dev()](cnid.c.md#cnid_row_dev) of st and st's inode are the row's

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev)

Called by: [dirlookup_internal](../../etc/afpd/directory.c.md#dirlookup_internal), [retire_row](../../etc/afpd/directory.c.md#retire_row), [row_holds_link](../../etc/afpd/directory.c.md#row_holds_link), [symlink_keeps_cnid](../../etc/afpd/file.c.md#symlink_keeps_cnid)

Mentioned in the documentation of: [cnid_resolve_row](cnid.c.md#cnid_resolve_row)

### cnid_update

```c
int cnid_update(struct _cnid_db *cdb, const cnid_t id, const struct stat *st, const cnid_t did, char *name, const size_t len)
```

Defined at lines 1198 to 1206.

Update the name, parent, and stat of a CNID entry.

Parameters:
* `cdb`: CNID database
* `id`: CNID to update
* `st`: new stat of the object
* `did`: new parent CNID
* `name`: new name on disk
* `len`: length of name

Returns: the backend result, 0 on success

Calls: [dirtab_off](cnid.c.md#dirtab_off)

Called by: [afp_exchangefiles](../../etc/afpd/file.c.md#afp_exchangefiles), [do_move](../../bin/nad/nad_mv.c.md#do_move), [enumerate_in](../../etc/afpd/enumerate.c.md#enumerate_in), [moveandrename](../../etc/afpd/filedir.c.md#moveandrename), [update_cnid](../../bin/dbd/cmd_dbd_scanvol.c.md#update_cnid)

Calls through [`_cnid_db::cnid_update`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_update_row

```c
int cnid_update_row(struct _cnid_db *cdb, cnid_t id, cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino, const struct stat *st, cnid_replace_fn replace, void *arg)
```

Defined at lines 1237 to 1245.

Give a CNID's row st's dev and ino if it records did, name, dev, ino.

The backend holds the row from the check to the update, except on a MySQL table that the open did not read as InnoDB and that its user may not lock, where only the update's own condition guards the row. Under a hold, another session's conditional delete or update of the row waits and then finds it as the update left it, and that session's queries that only read wait only under MySQL's table lock. The update drops as stale another row that records the stat's device and inode.

Parameters:
* `cdb`: CNID database
* `id`: CNID whose row changes
* `did`: the parent the row must record
* `name`: the name the row must record, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) hands it back
* `len`: length of name, up to MAXPATHLEN
* `dev`: the device the row must record, as [cnid_resolve_row()](cnid.c.md#cnid_resolve_row) hands it back
* `ino`: the inode the row must record
* `st`: stat of the object whose device and inode the row takes
* `replace`: replaces the object at the name once the row matched, inside the hold if any, or NULL
* `arg`: replace's argument

Returns: 1 when the row changed, 0 when no row of the CNID records them or, on MySQL after replace ran, when the row already records the stat's device and inode or changed after a check without a hold, or -1 with errno classified, or replace's errno when replace failed

Calls: [dirtab_off](cnid.c.md#dirtab_off)

Called by: [symlink_keeps_cnid](../../etc/afpd/file.c.md#symlink_keeps_cnid)

Calls through [`_cnid_db::cnid_update_row`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

### cnid_wipe

```c
int cnid_wipe(struct _cnid_db *cdb)
```

Defined at lines 1256 to 1267.

Drop and recreate the volume's CNID table.

A backend without a wipe function leaves the database unchanged and reports success.

Parameters:
* `cdb`: CNID database

Returns: the backend result, 0 on success

Calls: [dirtab_off](cnid.c.md#dirtab_off)

Called by: [dbd_readdir](../../bin/dbd/cmd_dbd_scanvol.c.md#dbd_readdir)

Calls through [`_cnid_db::cnid_wipe`](../../include/atalk/cnid.h.md#struct-_cnid_db): no table assigns this field

# Types

### struct cnid_dirrow

a folder's row, its name kept as a hash

Defined at line 230.
* `uint64_t hash`
* `uint64_t dev`
* `uint64_t ino`
* `cnid_t id`

### struct cnid_dirtab

the rows of one folder, indexed by name hash

Defined at line 238.
* `cnid_t did`
* `enum dirtab_state state`
* `unsigned long armed`: arm order; the oldest makes room
* `unsigned int calls`: cnid_add calls while armed
* `time_t loaded`: the second before the load began
* `uint32_t count`
* `uint32_t cap`
* `struct cnid_dirrow * rows`
* `uint32_t * index`: row number + 1, 0 for a free slot
* `uint32_t mask`

# Typedefs and enums

* `enum dirtab_state`: `DIRTAB_FREE`, `DIRTAB_ARMED`, `DIRTAB_READY`, `DIRTAB_OFF`

# Macros

* Undocumented: `DIRTABS`

# File-scope variables

`dirtab_clock`, `modules`
