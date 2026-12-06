---
type: C Source File
title: "libatalk/cnid/cnid_mysql.c"
description: "MySQL CNID backend."
resource: "https://github.com/Netatalk/netatalk/blob/main/libatalk/cnid/cnid_mysql.c"
tags: ["libatalk/cnid"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-07T03:00:10+11:00 }
---

Part of the [libatalk/cnid](../cnid.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/adouble.h](../../include/atalk/adouble.h.md)
* [atalk/cnid_mysql_private.h](../../include/atalk/cnid_mysql_private.h.md)
* [atalk/cnid_private.h](../../include/atalk/cnid_private.h.md)
* [atalk/errchk.h](../../include/atalk/errchk.h.md)
* [atalk/globals.h](../../include/atalk/globals.h.md)
* [atalk/logger.h](../../include/atalk/logger.h.md)
* [atalk/sl_names.h](../../include/atalk/sl_names.h.md)
* [atalk/unix.h](../../include/atalk/unix.h.md)
* [atalk/util.h](../../include/atalk/util.h.md)
* [atalk/volume.h](../../include/atalk/volume.h.md)
* System headers: `arpa/inet.h`, `errmsg.h`, `errno.h`, `mysql.h`, `mysqld_error.h`, `net/if.h`, `netdb.h`, `netinet/in.h`, `netinet/tcp.h`, `stdlib.h`, `string.h`, `sys/param.h`, `sys/socket.h`, `sys/stat.h`, `sys/time.h`, `sys/uio.h`, `sys/un.h`, `time.h`

# Function tables

### cnid_mysql_module

Initialized at line 3673 as `struct _cnid_module`. Assigns:

* `cnid_open`: [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open)

# Functions

### cnid_mysql_hint_usable

```c
static bool cnid_mysql_hint_usable(cnid_t hint)
```

Defined at lines 165 to 169.

Tell whether a CNID hint from AppleDouble or EA metadata is safe to bind.

The call rejects the reserved range under CNID_START. It also rejects any value above CNID_MYSQL_MAX_HINT, which as an explicit Id would push the AUTO_INCREMENT high-water mark toward the depletion reset.

Parameters:
* `hint`: CNID in network order

Returns: true when CNID_START <= hint <= CNID_MYSQL_MAX_HINT in host order

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add)

### init_prepared_stmt_lookup

```c
static int init_prepared_stmt_lookup(CNID_mysql_private *db)
```

Defined at lines 180 to 230.

Prepare the lookup statement of a MySQL CNID table.

The statement selects the rows that match an object's name and parent, or its device and inode, and their folder flag where the table has it.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `lookup_param`, `lookup_result`, `lookup_result_dev`, `lookup_result_did`, `lookup_result_id`, `lookup_result_ino`, `lookup_result_isdir`, `lookup_result_name`, `lookup_result_name_len`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_folded_param

```c
static void cnid_mysql_folded_param(MYSQL_BIND *param)
```

Defined at lines 239 to 245.

Point a statement parameter at the folded name.

NULLIF() in the statements stores the 0 bytes of no fold as NULL.

Parameters:
* `param`: the parameter

Called by: [init_prepared_stmt_add](cnid_mysql.c.md#init_prepared_stmt_add), [init_prepared_stmt_put](cnid_mysql.c.md#init_prepared_stmt_put)

Uses file-scope variables: `stmt_param_folded`, `stmt_param_folded_len`

### cnid_mysql_fold_param

```c
static void cnid_mysql_fold_param(const char *name, size_t len, charset_t charset)
```

Defined at lines 257 to 270.

Fold a name into the statement parameter of the folded column.

A fold longer than the column, or none for want of memory, leaves the column NULL, which every search takes as a candidate.

Parameters:
* `name`: the name
* `len`: bytes of name
* `charset`: the name's charset, the volume's

Calls: [sl_name_fold_in](../util/sl_names.c.md#sl_name_fold_in)

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update)

Uses file-scope variables: `stmt_param_folded`, `stmt_param_folded_len`

### init_prepared_stmt_add

```c
static int init_prepared_stmt_add(CNID_mysql_private *db)
```

Defined at lines 282 to 335.

Prepare the insert statement for a new entry, numbered by AUTO_INCREMENT.

A table with the folder flag holds folded names; on another, the prepare tells whether it has them.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_folded_param](cnid_mysql.c.md#cnid_mysql_folded_param)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `add_param`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_ino`, `stmt_param_isdir`, `stmt_param_name`, `stmt_param_name_len`

Mentioned in the documentation of: [init_prepared_stmt_put](cnid_mysql.c.md#init_prepared_stmt_put)

### init_prepared_stmt_put

```c
static int init_prepared_stmt_put(CNID_mysql_private *db)
```

Defined at lines 346 to 394.

Prepare the insert statement for an entry with an explicit CNID.

The statement writes the folded name where [init_prepared_stmt_add()](cnid_mysql.c.md#init_prepared_stmt_add) found the column, and the folder flag where the table has it.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_folded_param](cnid_mysql.c.md#cnid_mysql_folded_param)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `put_param`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_isdir`, `stmt_param_name`, `stmt_param_name_len`

### init_prepared_stmt_get

```c
static int init_prepared_stmt_get(CNID_mysql_private *db)
```

Defined at lines 402 to 428.

Prepare the statement that finds the CNID of a name in a directory.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `get_param`, `get_result`, `get_result_id`, `stmt_param_did`, `stmt_param_name`, `stmt_param_name_len`

### init_prepared_stmt_delete

```c
static int init_prepared_stmt_delete(CNID_mysql_private *db)
```

Defined at lines 436 to 455.

Prepare the statement that removes an entry by CNID.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `delete_param`, `stmt_param_id`

### init_prepared_stmt_delete_row

```c
static int init_prepared_stmt_delete_row(CNID_mysql_private *db)
```

Defined at lines 463 to 498.

Prepare the delete of a row by CNID, parent, name, device and inode.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `delete_row_param`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### init_prepared_stmt_update_row

```c
static int init_prepared_stmt_update_row(CNID_mysql_private *db)
```

Defined at lines 506 to 547.

Prepare the conditional update of a row's device and inode.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`, `stmt_param_newdev`, `stmt_param_newino`, `update_row_param`

### init_prepared_stmt_del_devino_other

```c
static int init_prepared_stmt_del_devino_other(CNID_mysql_private *db)
```

Defined at lines 555 to 583.

Prepare the removal of the other rows that record a device and inode.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `del_devino_other_param`, `stmt_param_id`, `stmt_param_newdev`, `stmt_param_newino`

### init_prepared_stmt_check_row

```c
static int init_prepared_stmt_check_row(CNID_mysql_private *db)
```

Defined at lines 591 to 626.

Prepare the update's check of its row, which locks it on InnoDB.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `check_row_param`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### init_prepared_stmt_resolve

```c
static int init_prepared_stmt_resolve(CNID_mysql_private *db)
```

Defined at lines 634 to 666.

Prepare the read of a CNID's parent, name, device and inode.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `resolve_param`, `resolve_result`, `resolve_result_dev`, `resolve_result_did`, `resolve_result_ino`, `resolve_result_name`, `resolve_result_name_len`, `stmt_param_id`

### init_prepared_stmt_purge

```c
static int init_prepared_stmt_purge(CNID_mysql_private *db)
```

Defined at lines 677 to 711.

Prepare the statement that removes every entry clashing with an update.

The statement removes the rows that match the CNID, the name and parent, or the device and inode.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `purge_param`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### init_prepared_stmt_dirlist

```c
static int init_prepared_stmt_dirlist(CNID_mysql_private *db)
```

Defined at lines 719 to 756.

Prepare the statement that lists the rows of one folder.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 when preparing or binding fails

Calls: [asprintf](../compat/misc.c.md#asprintf)

Called by: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Uses file-scope variables: `dirlist_param`, `dirlist_param_max`, `dirlist_result`, `dirlist_result_dev`, `dirlist_result_id`, `dirlist_result_ino`, `dirlist_result_name`, `dirlist_result_name_len`, `stmt_param_did`

### cnid_mysql_set_name_is

```c
static void cnid_mysql_set_name_is(CNID_mysql_private *db, const char *charset)
```

Defined at lines 772 to 790.

Set the SQL that compares a row's name with a name read back.

Name converts to the results charset, as a read converts it, and compares as bytes: an unchanged name matches whatever the column's charset, and a name that differs in case alone does not. A charset name the SQL cannot carry falls back to the table's collation.

Parameters:
* `db`: MySQL backend state
* `charset`: the connection's character_set_results, or NULL when a read hands names back as stored

Called by: [cnid_mysql_read_table](cnid_mysql.c.md#cnid_mysql_read_table)

### init_prepared_stmt

```c
static int init_prepared_stmt(CNID_mysql_private *db)
```

Defined at lines 803 to 827.

Prepare the statements of a MySQL CNID table.

A failure closes every statement and sets CNID_ERR_DB, which ends the session. The lookup or purge before an add's or an update's insert then finds its statement NULL in [cnid_mysql_stmt_execute()](cnid_mysql.c.md#cnid_mysql_stmt_execute), which prepares them all again.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 with errno CNID_ERR_DB when one fails

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [init_prepared_stmt_add](cnid_mysql.c.md#init_prepared_stmt_add), [init_prepared_stmt_check_row](cnid_mysql.c.md#init_prepared_stmt_check_row), [init_prepared_stmt_del_devino_other](cnid_mysql.c.md#init_prepared_stmt_del_devino_other), [init_prepared_stmt_delete](cnid_mysql.c.md#init_prepared_stmt_delete), [init_prepared_stmt_delete_row](cnid_mysql.c.md#init_prepared_stmt_delete_row), [init_prepared_stmt_dirlist](cnid_mysql.c.md#init_prepared_stmt_dirlist), [init_prepared_stmt_get](cnid_mysql.c.md#init_prepared_stmt_get), [init_prepared_stmt_lookup](cnid_mysql.c.md#init_prepared_stmt_lookup), [init_prepared_stmt_purge](cnid_mysql.c.md#init_prepared_stmt_purge), [init_prepared_stmt_put](cnid_mysql.c.md#init_prepared_stmt_put), [init_prepared_stmt_resolve](cnid_mysql.c.md#init_prepared_stmt_resolve), [init_prepared_stmt_update_row](cnid_mysql.c.md#init_prepared_stmt_update_row)

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### close_prepared_stmt

```c
static void close_prepared_stmt(CNID_mysql_private *db)
```

Defined at lines 838 to 854.

Close and clear the backend's prepared MySQL statements.

NULL-safe, and NULLs each statement after closing it. A failed recovery leaves a mix of closed and live statements, and a later close or re-init must neither double-close nor leak the survivors.

Parameters:
* `db`: backend private data holding the statement pointers

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_close](cnid_mysql.c.md#cnid_mysql_close), [cnid_mysql_drop_stmts](cnid_mysql.c.md#cnid_mysql_drop_stmts), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

### cnid_mysql_set_errno

```c
static void cnid_mysql_set_errno(unsigned int mysql_error_code)
```

Defined at lines 867 to 884.

Classify a MySQL error code as a CNID_ERR_* errno.

Lock wait timeouts and deadlocks become CNID_ERR_BUSY, because the lock frees again. InnoDB reports a deadlock at once, and concurrent sessions that insert into one CNID table hit both codes routinely. Crashed tables become CNID_ERR_CORRUPT. Any other code becomes CNID_ERR_DB, which ends the session.

Parameters:
* `mysql_error_code`: MySQL error number, or 0 for a failure without one

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_drain_results](cnid_mysql.c.md#cnid_mysql_drain_results), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_folders](cnid_mysql.c.md#cnid_mysql_folders), [cnid_mysql_get](cnid_mysql.c.md#cnid_mysql_get), [cnid_mysql_getstamp](cnid_mysql.c.md#cnid_mysql_getstamp), [cnid_mysql_kept_names](cnid_mysql.c.md#cnid_mysql_kept_names), [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_name_collation](cnid_mysql.c.md#cnid_mysql_name_collation), [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_read_table](cnid_mysql.c.md#cnid_mysql_read_table), [cnid_mysql_resolve](cnid_mysql.c.md#cnid_mysql_resolve), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_update_row_failed](cnid_mysql.c.md#cnid_mysql_update_row_failed)

### cnid_mysql_drain_results

```c
static int cnid_mysql_drain_results(MYSQL *con)
```

Defined at lines 895 to 915.

Drain the remaining results of a multi-statement batch.

The cnid_mysql_execute call reports only the first statement of a batch. A positive mysql_next_result means a later statement failed.

Parameters:
* `con`: MySQL connection

Returns: 0 when every statement succeeded, -1 with errno classified otherwise

Calls: [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno)

Called by: [cnid_mysql_empty](cnid_mysql.c.md#cnid_mysql_empty), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### cnid_mysql_empty

```c
static int cnid_mysql_empty(const CNID_mysql_private *db)
```

Defined at lines 928 to 949.

Empty the volume's table, restart its CNIDs at 17 and set Depleted.

One batch runs it, but TRUNCATE and ALTER commit on their own, so a TRUNCATE that fails leaves the new mark and the rows in place.

Parameters:
* `db`: MySQL backend state

Returns: 0, or -1 with errno classified when a statement failed

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_drain_results](cnid_mysql.c.md#cnid_mysql_drain_results), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add)

### cnid_mysql_name_collation

```c
static int cnid_mysql_name_collation(const CNID_mysql_private *db, char **collation)
```

Defined at lines 960 to 1002.

Read the collation of the Name column of the volume's table.

Parameters:
* `db`: MySQL backend state with the connection and the table name
* `collation`: receives the collation, to free, or NULL when the column has none or its name is not a plain identifier

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno)

Called by: [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### cnid_mysql_key_idfolded

```c
static void cnid_mysql_key_idfolded(const CNID_mysql_private *db, const char *suffix, bool warn)
```

Defined at lines 1016 to 1035.

Give a table that a CREATE just made key IdFolded.

COMPACT and REDUNDANT rows cap a key at 767 bytes, below the 1020-byte Folded1 part; the table works without the key.

Parameters:
* `db`: MySQL backend state with the connection and the table name
* `suffix`: the suffix to the volume's table name: "", "_new" or "_check"
* `warn`: whether a refused key logs a warning

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### cnid_mysql_read_table

```c
static int cnid_mysql_read_table(CNID_mysql_private *db)
```

Defined at lines 1045 to 1091.

Read how the volume's table compares names, holds its rows and flags its folders.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_set_name_is](cnid_mysql.c.md#cnid_mysql_set_name_is)

Called by: [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### cnid_mysql_schema_lines

```c
static int cnid_mysql_schema_lines(const CNID_mysql_private *db, bool keys, const char *suffix, char **lines)
```

Defined at lines 1108 to 1167.

Describe a table's columns or its keys in the server's words.

Parameters:
* `db`: MySQL backend state with the connection and the table name
* `keys`: whether the lines describe the keys
* `suffix`: the suffix to the volume's table name: "" or "_check"
* `lines`: receives CNID_SCHEMA_LINES lines at most, each to free()

Returns: the number of lines, or -1 when the statement fails or memory runs out

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema)

### cnid_mysql_check_schema

```c
static void cnid_mysql_check_schema(const CNID_mysql_private *db)
```

Defined at lines 1178 to 1238.

Check the volume's table against the table this netatalk creates, and log the command that rebuilds it where they differ.

A temporary copy of the definition shows how this server spells it; without the CREATE TEMPORARY TABLES privilege the check only warns.

Parameters:
* `db`: MySQL backend state with the connection and the table name

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_log_rebuild](cnid.c.md#cnid_log_rebuild), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_key_idfolded](cnid_mysql.c.md#cnid_mysql_key_idfolded), [cnid_mysql_schema_lines](cnid_mysql.c.md#cnid_mysql_schema_lines), [cnid_schema_differ](cnid.c.md#cnid_schema_differ)

Called by: [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open)

### cnid_mysql_stmt_execute

```c
static int cnid_mysql_stmt_execute(CNID_mysql_private *db, MYSQL_STMT **stmtp)
```

Defined at lines 1250 to 1302.

Execute a prepared statement and reprepare after a lost session.

stmtp must point into db: a reprepare replaces every statement and drops the stored result of any other.

Parameters:
* `db`: MySQL backend state
* `stmtp`: address of the statement field in db

Returns: 0, or -1 with errno classified

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Called by: [cnid_mysql_delete](cnid_mysql.c.md#cnid_mysql_delete), [cnid_mysql_delete_row](cnid_mysql.c.md#cnid_mysql_delete_row), [cnid_mysql_dirlist](cnid_mysql.c.md#cnid_mysql_dirlist), [cnid_mysql_get](cnid_mysql.c.md#cnid_mysql_get), [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_resolve](cnid_mysql.c.md#cnid_mysql_resolve), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update)

Mentioned in the documentation of: [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

### cnid_mysql_execute

```c
static int cnid_mysql_execute(MYSQL *con, const char *sql)
```

Defined at lines 1314 to 1326.

Run an SQL statement or batch on a connection.

The call returns -1 for any failure of mysql_query, so EC_NEG1 call sites see it.

Parameters:
* `con`: MySQL connection
* `sql`: SQL text

Returns: 0, or -1 with errno classified

Calls: [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno)

Called by: [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_mysql_empty](cnid_mysql.c.md#cnid_mysql_empty), [cnid_mysql_folders](cnid_mysql.c.md#cnid_mysql_folders), [cnid_mysql_getstamp](cnid_mysql.c.md#cnid_mysql_getstamp), [cnid_mysql_hold](cnid_mysql.c.md#cnid_mysql_hold), [cnid_mysql_kept_names](cnid_mysql.c.md#cnid_mysql_kept_names), [cnid_mysql_key_idfolded](cnid_mysql.c.md#cnid_mysql_key_idfolded), [cnid_mysql_name_collation](cnid_mysql.c.md#cnid_mysql_name_collation), [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_read_table](cnid_mysql.c.md#cnid_mysql_read_table), [cnid_mysql_release](cnid_mysql.c.md#cnid_mysql_release), [cnid_mysql_schema_lines](cnid_mysql.c.md#cnid_mysql_schema_lines), [cnid_mysql_set_isdir](cnid_mysql.c.md#cnid_mysql_set_isdir), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

### cnid_mysql_escape

```c
static char * cnid_mysql_escape(MYSQL *con, const char *s)
```

Defined at lines 1335 to 1359.

Escape a string for a quoted literal of SQL text.

Parameters:
* `con`: MySQL connection, whose charset the escaping follows
* `s`: the string

Returns: the escaped string, to free(), or NULL when out of memory

Called by: [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open)

### cnid_mysql_delete

```c
int cnid_mysql_delete(struct _cnid_db *cdb, const cnid_t id)
```

Defined at lines 1368 to 1386.

Remove a CNID from the MySQL table.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0

Returns: 0, or -1 with errno classified

Calls: [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `stmt_param_id`

### cnid_mysql_delete_row

```c
static int cnid_mysql_delete_row(struct _cnid_db *cdb, const cnid_t id, const cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino)
```

Defined at lines 1401 to 1431.

Remove a CNID's row while it records a parent, name, device and inode.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0
* `did`: parent the row must record, in network order
* `name`: name the row must record, as a read handed it back
* `len`: length of name, up to MAXPATHLEN
* `dev`: device the row must record
* `ino`: inode the row must record

Returns: 1 when the row went, 0 when no row matched, or -1 with errno classified

Calls: [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute)

Called by: [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_hold

```c
static int cnid_mysql_hold(CNID_mysql_private *db)
```

Defined at lines 1443 to 1477.

Hold a CNID table's rows for a conditional update.

On InnoDB the update's check locks its row in a transaction, and on any other engine, or one the open could not read, the hold locks the table. There, a user who may not lock tables gets no hold for the handle's updates.

Parameters:
* `db`: MySQL backend state

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row)

Mentioned in the documentation of: [cnid_mysql_release](cnid_mysql.c.md#cnid_mysql_release)

### cnid_mysql_release

```c
static int cnid_mysql_release(const CNID_mysql_private *db, bool keep)
```

Defined at lines 1488 to 1509.

End a hold of [cnid_mysql_hold()](cnid_mysql.c.md#cnid_mysql_hold).

A table lock ends the same way either way: its engine cannot undo writes.

Parameters:
* `db`: MySQL backend state
* `keep`: keep the hold's writes, or roll them back on InnoDB

Returns: 0, or -1 with errno classified, or unchanged when keep is false

Calls: [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_update_row_end](cnid_mysql.c.md#cnid_mysql_update_row_end)

### cnid_mysql_drop_stmts

```c
static void cnid_mysql_drop_stmts(CNID_mysql_private *db)
```

Defined at lines 1522 to 1527.

Drop the prepared statements after a failed conditional update.

After a reconnect, MariaDB's client keeps handles the new session lacks, whose executes answer ER_UNKNOWN_STMT_HANDLER or CR_COMMANDS_OUT_OF_SYNC, and a restarted server can reuse the thread ID. An update fails rarely, and preparing again costs less than telling those failures apart. Until a later call prepares them, a listing looks its names up one by one.

Parameters:
* `db`: MySQL backend state

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_update_row_end](cnid_mysql.c.md#cnid_mysql_update_row_end)

### cnid_mysql_update_row_end

```c
static void cnid_mysql_update_row_end(CNID_mysql_private *db)
```

Defined at lines 1534 to 1538.

End a failed conditional update's hold, and drop the statements.

Parameters:
* `db`: MySQL backend state

Calls: [cnid_mysql_drop_stmts](cnid_mysql.c.md#cnid_mysql_drop_stmts), [cnid_mysql_release](cnid_mysql.c.md#cnid_mysql_release)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_update_row_failed](cnid_mysql.c.md#cnid_mysql_update_row_failed), [cnid_mysql_update_row_lost](cnid_mysql.c.md#cnid_mysql_update_row_lost)

### cnid_mysql_update_row_failed

```c
static int cnid_mysql_update_row_failed(CNID_mysql_private *db, MYSQL_STMT *stmt)
```

Defined at lines 1547 to 1559.

Report a failed statement and end the hold, rolling back on InnoDB.

Parameters:
* `db`: MySQL backend state
* `stmt`: the statement that failed

Returns: -1 with errno classified

Calls: [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_update_row_end](cnid_mysql.c.md#cnid_mysql_update_row_end)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row)

### cnid_mysql_update_row_lost

```c
static int cnid_mysql_update_row_lost(CNID_mysql_private *db)
```

Defined at lines 1567 to 1574.

End a conditional update that lost its hold to a reconnect.

Parameters:
* `db`: MySQL backend state

Returns: -1 with errno CNID_ERR_BUSY

Calls: [cnid_mysql_update_row_end](cnid_mysql.c.md#cnid_mysql_update_row_end)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row)

### cnid_mysql_update_row_params

```c
static void cnid_mysql_update_row_params(const struct _cnid_db *cdb, cnid_t id, cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino, const struct stat *st)
```

Defined at lines 1590 to 1604.

Set the parameters of a conditional update's statements.

Every handle in a process shares the statements' parameter buffers.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order
* `did`: parent the row must record, in network order
* `name`: name the row must record
* `len`: length of name, up to MAXPATHLEN
* `dev`: device the row must record
* `ino`: inode the row must record
* `st`: stat whose device and inode the row takes

Calls: [cnid_row_dev](cnid.c.md#cnid_row_dev)

Called by: [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row)

Uses file-scope variables: `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`, `stmt_param_newdev`, `stmt_param_newino`

### cnid_mysql_update_row

```c
static int cnid_mysql_update_row(struct _cnid_db *cdb, const cnid_t id, const cnid_t did, const char *name, size_t len, uint64_t dev, uint64_t ino, const struct stat *st, cnid_replace_fn replace, void *arg)
```

Defined at lines 1630 to 1744.

Give a CNID's row a stat's device and inode while it still matches.

The hold spans the check, replace and the update, so another session's delete of the row waits for the update, which removes another row with the stat's device and inode as stale. A reconnect in the hold fails the call rather than replay outside it. Without a hold, the update's own condition answers 0 for a row that changed after the check, after replace ran.

Parameters:
* `cdb`: CNID database
* `id`: CNID in network order, not 0
* `did`: parent the row must record, in network order
* `name`: name the row must record, as a read handed it back
* `len`: length of name, up to MAXPATHLEN
* `dev`: device the row must record
* `ino`: inode the row must record
* `st`: stat whose device and inode the row takes
* `replace`: runs inside the hold when the row matched, or NULL
* `arg`: replace's argument

Returns: 1 when the row changed, 0 when no row matched, the row already records the stat's device and inode or, without a hold, the row changed after the check, or -1 with errno classified, or with replace's errno when replace failed

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [cnid_mysql_drop_stmts](cnid_mysql.c.md#cnid_mysql_drop_stmts), [cnid_mysql_hold](cnid_mysql.c.md#cnid_mysql_hold), [cnid_mysql_release](cnid_mysql.c.md#cnid_mysql_release), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_update_row_end](cnid_mysql.c.md#cnid_mysql_update_row_end), [cnid_mysql_update_row_failed](cnid_mysql.c.md#cnid_mysql_update_row_failed), [cnid_mysql_update_row_lost](cnid_mysql.c.md#cnid_mysql_update_row_lost), [cnid_mysql_update_row_params](cnid_mysql.c.md#cnid_mysql_update_row_params), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

### cnid_mysql_close

```c
void cnid_mysql_close(struct _cnid_db *cdb)
```

Defined at lines 1751 to 1776.

Close the MySQL connection of a CNID database and free the database.

Parameters:
* `cdb`: CNID database, and a NULL one logs an error

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new), [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open)

### cnid_mysql_update

```c
int cnid_mysql_update(struct _cnid_db *cdb, cnid_t id, const struct stat *st, cnid_t did, const char *name, size_t len)
```

Defined at lines 1795 to 1876.

Rewrite the entry of a CNID with a new name, parent, and stat.

The call removes every row that clashes on the CNID, the name and parent, or the device and inode. It then inserts the entry with its CNID. ER_DUP_ENTRY or CR_SERVER_LOST repeats both steps, up to CNID_MYSQL_ADD_ATTEMPTS times.

Parameters:
* `cdb`: CNID database
* `id`: CNID to keep
* `st`: stat of the object
* `did`: new parent CNID
* `name`: new name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: 0, or -1 with errno classified, CNID_ERR_CORRUPT after the last attempt

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [cnid_mysql_fold_param](cnid_mysql.c.md#cnid_mysql_fold_param), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute), [cnid_row_dev](cnid.c.md#cnid_row_dev), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Called by: [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_isdir`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_set_isdir

```c
static int cnid_mysql_set_isdir(const CNID_mysql_private *db, cnid_t id, uint64_t dev, uint64_t ino, bool isdir)
```

Defined at lines 1888 to 1905.

Set the folder flag of a row that still holds the object.

Parameters:
* `db`: MySQL backend state
* `id`: the row's CNID, in network order
* `dev`: the object's device
* `ino`: the object's inode
* `isdir`: whether the object is a folder

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute)

Called by: [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup)

### cnid_mysql_lookup

```c
cnid_t cnid_mysql_lookup(struct _cnid_db *cdb, const struct stat *st, cnid_t did, const char *name, size_t len)
```

Defined at lines 1928 to 2152.

Find the CNID of an object by name and parent or by device and inode.

A single matching row is the answer. Two rows, one per index, are stale: the call removes each one that still records what it read.

A row with another name or parent means a server-side move or a reused inode. When its CNID equals the hint of the current add, the row takes the new name and parent. Otherwise, and for a row with another device or inode, the call removes the row while it still records what the call read. Each removal reports CNID_ERR_NOTFOUND: cnid_mysql_add inserts a new entry, or meets a row another session changed meanwhile and repeats the lookup.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object
* `did`: CNID of the parent directory
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: the CNID, or CNID_INVALID with errno classified, CNID_ERR_NOTFOUND for a missing entry

Calls: [cnid_mysql_delete_row](cnid_mysql.c.md#cnid_mysql_delete_row), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_set_isdir](cnid_mysql.c.md#cnid_mysql_set_isdir), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_row_dev](cnid.c.md#cnid_row_dev)

Called by: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `lookup_result`, `lookup_result_dev`, `lookup_result_did`, `lookup_result_id`, `lookup_result_ino`, `lookup_result_isdir`, `lookup_result_name`, `lookup_result_name_len`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_ino`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_add

```c
cnid_t cnid_mysql_add(struct _cnid_db *cdb, const struct stat *st, cnid_t did, const char *name, size_t len, cnid_t hint)
```

Defined at lines 2174 to 2363.

Find the CNID of an object or add a new entry for it.

A failed lookup leads to an insert only on CNID_ERR_NOTFOUND. A usable hint goes in as an explicit Id, unless a depletion emptied the table before. ER_DUP_ENTRY from a racing session repeats the lookup, up to CNID_MYSQL_ADD_ATTEMPTS times.

Near CNID_MYSQL_MAX_HINT the call warns once. Past UINT32_MAX it empties the table, marks the volume depleted, and fails with CNID_ERR_RESET, so the session ends.

Parameters:
* `cdb`: CNID database
* `st`: stat of the object
* `did`: CNID of the parent directory
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN
* `hint`: CNID from the metadata of the object, or CNID_INVALID

Returns: the CNID, or CNID_INVALID with errno classified

Calls: [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [cnid_mysql_empty](cnid_mysql.c.md#cnid_mysql_empty), [cnid_mysql_fold_param](cnid_mysql.c.md#cnid_mysql_fold_param), [cnid_mysql_hint_usable](cnid_mysql.c.md#cnid_mysql_hint_usable), [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_row_dev](cnid.c.md#cnid_row_dev), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `stmt_param_dev`, `stmt_param_did`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_isdir`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_get

```c
cnid_t cnid_mysql_get(struct _cnid_db *cdb, cnid_t did, const char *name, size_t len)
```

Defined at lines 2378 to 2445.

Look up the CNID that a directory holds under a name.

A contended database reports a classified errno, not a missing name, which the caller would turn into a permanent AFPERR_NOOBJ.

Parameters:
* `cdb`: CNID database
* `did`: CNID of the directory
* `name`: name on disk
* `len`: length of name, up to MAXPATHLEN

Returns: the CNID, or CNID_INVALID with errno CNID_ERR_NOTFOUND for a missing name

Calls: [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `get_result`, `get_result_id`, `stmt_param_did`, `stmt_param_name`, `stmt_param_name_len`

### cnid_mysql_resolve

```c
char * cnid_mysql_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer, size_t len, uint64_t *dev, uint64_t *ino)
```

Defined at lines 2462 to 2528.

Resolve a CNID to its parent, name, device and inode.

A contended database reports a classified errno, not a missing CNID, which afp_resolveid would turn into a permanent AFPERR_NOID.

Parameters:
* `cdb`: CNID database
* `id`: CNID to resolve, receives the parent CNID or CNID_INVALID
* `buffer`: receives the name
* `len`: size of buffer
* `dev`: receives the row's device
* `ino`: receives the row's inode

Returns: buffer, or NULL with errno classified

Calls: [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `resolve_result`, `resolve_result_dev`, `resolve_result_did`, `resolve_result_ino`, `resolve_result_name`, `resolve_result_name_len`, `stmt_param_id`

### cnid_mysql_getstamp

```c
int cnid_mysql_getstamp(struct _cnid_db *cdb, void *buffer, const size_t len)
```

Defined at lines 2540 to 2603.

Read the stamp of a volume from the volumes table.

The stamp is the time the volume first entered the table.

Parameters:
* `cdb`: CNID database
* `buffer`: receives len bytes of the stamp
* `len`: bytes to read

Returns: 0, or -1 on error

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

### cnid_mysql_like

```c
static const char * cnid_mysql_like(const struct sl_name_pattern *seed, bool folded)
```

Defined at lines 2622 to 2627.

The LIKE pattern a name search sends the server for a seed.

Folded1 compares bytes, so it takes the seed's pattern over folded names; Name takes the pattern that holds under any collation. Every name the seed matches satisfies the pattern of either column.

Parameters:
* `seed`: the seed
* `folded`: whether the pattern compares the folded names

Returns: the pattern, which the seed holds

Calls: [sl_name_pattern_index_like](../util/sl_names.c.md#sl_name_pattern_index_like), [sl_name_pattern_like](../util/sl_names.c.md#sl_name_pattern_like)

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find), [cnid_mysql_find_narrows](cnid_mysql.c.md#cnid_mysql_find_narrows)

### cnid_mysql_find_narrows

```c
static bool cnid_mysql_find_narrows(struct _cnid_db *cdb, const struct sl_name_pattern *seed)
```

Defined at lines 2636 to 2642.

Tell whether a seed's LIKE pattern narrows a name search.

Parameters:
* `cdb`: CNID database
* `seed`: the seed

Returns: true when the pattern holds a character other than ''

Calls: [cnid_mysql_like](cnid_mysql.c.md#cnid_mysql_like)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

### cnid_mysql_find_cond

```c
static bool cnid_mysql_find_cond(bool folded, int npat, char *cond, size_t size)
```

Defined at lines 2656 to 2679.

Write the WHERE condition of a name search over its LIKE patterns.

The condition keeps the rows whose names one pattern keeps, every row for none, and a row without a folded name as a candidate for the matcher.

Parameters:
* `folded`: whether the patterns compare the folded names
* `npat`: LIKE patterns, 0 for every row
* `cond`: receives the condition
* `size`: room in cond

Returns: true when the condition fits

Called by: [cnid_mysql_find_prepare](cnid_mysql.c.md#cnid_mysql_find_prepare)

### cnid_mysql_find_prepare

```c
static int cnid_mysql_find_prepare(const CNID_mysql_private *db, MYSQL_STMT *stmt, int npat, bool folded, bool names)
```

Defined at lines 2692 to 2720.

Prepare a name search's batch: the rows of an Id range whose names a LIKE pattern keeps, in Id order, with their folders.

Parameters:
* `db`: MySQL backend state
* `stmt`: the statement
* `npat`: LIKE patterns, 0 for every name
* `folded`: whether the patterns compare the folded names
* `names`: whether the rows carry their names

Returns: 0, or -1 when the prepare fails

Calls: [asprintf](../compat/misc.c.md#asprintf), [cnid_mysql_find_cond](cnid_mysql.c.md#cnid_mysql_find_cond)

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

### cnid_mysql_find_bind

```c
static int cnid_mysql_find_bind(MYSQL_STMT *stmt, bool binary, const char *const *likes, unsigned long *lens, int npat, unsigned long long *bounds, MYSQL_BIND *result)
```

Defined at lines 2735 to 2765.

Bind a name search's parameters and its result columns.

Parameters:
* `stmt`: the prepared search
* `binary`: whether the patterns compare bytes of folded names
* `likes`: the LIKE patterns
* `lens`: bytes of each pattern
* `npat`: number of patterns
* `bounds`: the Id the rows of a batch follow, the Id they reach at most, and the rows one batch fetches
* `result`: the Id, the folder and the name of a row

Returns: 0, or -1 when a bind fails

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

### cnid_mysql_id_order

```c
static int cnid_mysql_id_order(const void *a, const void *b)
```

Defined at lines 2774 to 2779.

Order two host-order Ids.

Parameters:
* `a`: an Id
* `b`: another

Returns: -1, 0 or 1

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find), [cnid_mysql_folders](cnid_mysql.c.md#cnid_mysql_folders)

### cnid_mysql_folders

```c
static int cnid_mysql_folders(const CNID_mysql_private *db, uint32_t scope, uint32_t **dirs, size_t *ndirs)
```

Defined at lines 2793 to 2878.

List a folder search's folder and the folders under it.

Each level takes a statement through key DirKids per CNID_MYSQL_IN_MAX folders; a loop in the table ends at MAXPATHLEN / 2 levels.

Parameters:
* `db`: MySQL backend state
* `scope`: CNID of the search's folder, in host order
* `dirs`: receives the folders in Id order, to free()
* `ndirs`: receives their number

Returns: 0, or -1 when a statement fails or memory runs out

Calls: [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_id_order](cnid_mysql.c.md#cnid_mysql_id_order), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno)

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

Mentioned in the documentation of: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

### cnid_mysql_kept_names

```c
static int cnid_mysql_kept_names(const CNID_mysql_private *db, const struct sl_name_query *query, const uint32_t *kept, size_t nkept, cnid_t *cnids, int *count, int max)
```

Defined at lines 2895 to 2955.

Read the names of a folder search batch's kept candidates and keep the matches.

In Id order, CNID_MYSQL_IN_MAX Ids a statement, until count passes max.

Parameters:
* `db`: MySQL backend state
* `query`: the name comparisons
* `kept`: the candidates' Ids in Id order, host order
* `nkept`: their number
* `cnids`: receives the matches in network order, max at most
* `count`: the matches so far
* `max`: room in cnids

Returns: 0, or -1 when a statement fails or memory runs out

Calls: [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [sl_name_query_match](../util/sl_names.c.md#sl_name_query_match)

Called by: [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find)

### cnid_mysql_find

```c
int cnid_mysql_find(struct _cnid_db *cdb, const struct sl_name_query *query, const struct sl_name_pattern *const *seeds, int nseeds, cnid_t scope_did, struct cnid_find_cursor *cursor, void *buffer, size_t buflen, bool *more_available)
```

Defined at lines 2977 to 3160.

Find the CNIDs whose names match a query, for cnid_find.

The search reads on after the cursor's CNID. A folder search reads the Ids above its folder's Id first, and keeps the candidates under the folder by the cursor's [cnid_mysql_folders()](cnid_mysql.c.md#cnid_mysql_folders) list or [cnid_find_under()](cnid.c.md#cnid_find_under).

Parameters:
* `cdb`: CNID database
* `query`: the name comparisons
* `seeds`: the query's seeds, or NULL for every name
* `nseeds`: number of seeds
* `scope_did`: CNID of the scope directory, or CNID_INVALID for all of the volume
* `cursor`: where the search goes on
* `buffer`: receives the CNIDs in network order
* `buflen`: size of buffer
* `more_available`: receives true when more matches exist, or NULL

Returns: the number of CNIDs, or -1 on error

Calls: [cnid_find_range](cnid.c.md#cnid_find_range), [cnid_find_under](cnid.c.md#cnid_find_under), [cnid_mysql_find_bind](cnid_mysql.c.md#cnid_mysql_find_bind), [cnid_mysql_find_prepare](cnid_mysql.c.md#cnid_mysql_find_prepare), [cnid_mysql_folders](cnid_mysql.c.md#cnid_mysql_folders), [cnid_mysql_id_order](cnid_mysql.c.md#cnid_mysql_id_order), [cnid_mysql_kept_names](cnid_mysql.c.md#cnid_mysql_kept_names), [cnid_mysql_like](cnid_mysql.c.md#cnid_mysql_like), [sl_name_query_match](../util/sl_names.c.md#sl_name_query_match)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

### cnid_mysql_wipe

```c
int cnid_mysql_wipe(struct _cnid_db *cdb)
```

Defined at lines 3171 to 3233.

Recreate the MySQL table of a volume and restart its CNIDs at 17.

MySQL commits each DDL statement on its own, so a new table with the Name column's collation replaces the old one in one atomic RENAME.

Parameters:
* `cdb`: CNID database

Returns: 0, or -1 with errno classified

Calls: [asprintf](../compat/misc.c.md#asprintf), [close_prepared_stmt](cnid_mysql.c.md#close_prepared_stmt), [cnid_mysql_drain_results](cnid_mysql.c.md#cnid_mysql_drain_results), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_key_idfolded](cnid_mysql.c.md#cnid_mysql_key_idfolded), [cnid_mysql_name_collation](cnid_mysql.c.md#cnid_mysql_name_collation), [cnid_mysql_read_table](cnid_mysql.c.md#cnid_mysql_read_table), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

### cnid_mysql_dirlist

```c
static int cnid_mysql_dirlist(struct _cnid_db *cdb, cnid_t did, size_t max, cnid_dirlist_fn fn, void *ctx)
```

Defined at lines 3248 to 3279.

Hand at most max rows of one folder to fn.

Every row is fetched, so the connection is free for the next statement when fn stops early.

Parameters:
* `cdb`: CNID database
* `did`: the folder
* `max`: the rows to hand over at most
* `fn`: receives each row; nonzero stops the rows
* `ctx`: passed to fn

Returns: 0, or -1 when the query or fn failed

Calls: [cnid_mysql_stmt_execute](cnid_mysql.c.md#cnid_mysql_stmt_execute)

Called by: [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new)

Uses file-scope variables: `dirlist_param_max`, `dirlist_result`, `dirlist_result_dev`, `dirlist_result_id`, `dirlist_result_ino`, `dirlist_result_name`, `dirlist_result_name_len`, `stmt_param_did`

### cnid_mysql_new

```c
static struct _cnid_db * cnid_mysql_new(struct vol *vol)
```

Defined at lines 3287 to 3312.

Allocate a CNID database object with the MySQL function table.

Parameters:
* `vol`: volume of the database

Returns: the object, or NULL when calloc fails

Calls: [cnid_mysql_add](cnid_mysql.c.md#cnid_mysql_add), [cnid_mysql_close](cnid_mysql.c.md#cnid_mysql_close), [cnid_mysql_delete](cnid_mysql.c.md#cnid_mysql_delete), [cnid_mysql_delete_row](cnid_mysql.c.md#cnid_mysql_delete_row), [cnid_mysql_dirlist](cnid_mysql.c.md#cnid_mysql_dirlist), [cnid_mysql_find](cnid_mysql.c.md#cnid_mysql_find), [cnid_mysql_find_narrows](cnid_mysql.c.md#cnid_mysql_find_narrows), [cnid_mysql_get](cnid_mysql.c.md#cnid_mysql_get), [cnid_mysql_getstamp](cnid_mysql.c.md#cnid_mysql_getstamp), [cnid_mysql_lookup](cnid_mysql.c.md#cnid_mysql_lookup), [cnid_mysql_resolve](cnid_mysql.c.md#cnid_mysql_resolve), [cnid_mysql_update](cnid_mysql.c.md#cnid_mysql_update), [cnid_mysql_update_row](cnid_mysql.c.md#cnid_mysql_update_row), [cnid_mysql_wipe](cnid_mysql.c.md#cnid_mysql_wipe)

Called by: [cnid_mysql_open](cnid_mysql.c.md#cnid_mysql_open)

### cnid_mysql_open

```c
struct _cnid_db * cnid_mysql_open(struct cnid_open_args *args)
```

Defined at lines 3327 to 3671.

Open the MySQL CNID backend for a volume.

The call creates the state directory of the volume as root, connects to the server, and creates the database when missing. It then creates the volumes table and the CNID table of the volume, named by the volume UUID. It drops the tables and rows of the same path under another UUID. The volume row gets its stamp on first use, and a depleted flag carries into the connection.

Parameters:
* `args`: open arguments with the volume and the flags

Returns: the database, or NULL on error

Calls: [asprintf](../compat/misc.c.md#asprintf), [become_root](../util/unix.c.md#become_root), [cnid_mysql_check_schema](cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_mysql_close](cnid_mysql.c.md#cnid_mysql_close), [cnid_mysql_escape](cnid_mysql.c.md#cnid_mysql_escape), [cnid_mysql_execute](cnid_mysql.c.md#cnid_mysql_execute), [cnid_mysql_key_idfolded](cnid_mysql.c.md#cnid_mysql_key_idfolded), [cnid_mysql_new](cnid_mysql.c.md#cnid_mysql_new), [cnid_mysql_read_table](cnid_mysql.c.md#cnid_mysql_read_table), [cnid_mysql_set_errno](cnid_mysql.c.md#cnid_mysql_set_errno), [init_prepared_stmt](cnid_mysql.c.md#init_prepared_stmt), [unbecome_root](../util/unix.c.md#unbecome_root), [uuid_strip_dashes](../util/cnid.c.md#uuid_strip_dashes)

Called through [`_cnid_module::cnid_open`](../../include/atalk/cnid.h.md#struct-_cnid_module) by: [cnid_open](cnid.c.md#cnid_open)

Dispatched via: [cnid_mysql_module](cnid_mysql.c.md#cnid_mysql_module)

# Macros

* Undocumented: `CNID_MYSQL_ADD_ATTEMPTS`, `CNID_MYSQL_FIELD`, `CNID_MYSQL_FIND_BATCH`, `CNID_MYSQL_FOLDED`, `CNID_MYSQL_FOLDED_MAX`, `CNID_MYSQL_FOLDED_NAME`, `CNID_MYSQL_HINT_RESERVE`, `CNID_MYSQL_IN_MAX`, `CNID_MYSQL_ISDIR`, `CNID_MYSQL_MAX_HINT`, `CNID_MYSQL_RECONNECT_ATTEMPTS`, `CNID_MYSQL_TABLE`

# File-scope variables

`add_param`, `check_row_param`, `del_devino_other_param`, `delete_param`, `delete_row_param`, `dirlist_param`, `dirlist_param_max`, `dirlist_result`, `dirlist_result_dev`, `dirlist_result_id`, `dirlist_result_ino`, `dirlist_result_name`, `dirlist_result_name_len`, `get_param`, `get_result`, `get_result_id`, `lookup_param`, `lookup_result`, `lookup_result_dev`, `lookup_result_did`, `lookup_result_id`, `lookup_result_ino`, `lookup_result_isdir`, `lookup_result_name`, `lookup_result_name_len`, `purge_param`, `put_param`, `resolve_param`, `resolve_result`, `resolve_result_dev`, `resolve_result_did`, `resolve_result_ino`, `resolve_result_name`, `resolve_result_name_len`, `stmt_param_dev`, `stmt_param_did`, `stmt_param_folded`, `stmt_param_folded_len`, `stmt_param_id`, `stmt_param_ino`, `stmt_param_isdir`, `stmt_param_name`, `stmt_param_name_len`, `stmt_param_newdev`, `stmt_param_newino`, `update_row_param`
