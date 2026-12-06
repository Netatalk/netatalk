---
type: Subsystem
title: "libatalk/cnid"
description: "4 files, 160 functions."
resource: "https://github.com/Netatalk/netatalk/tree/main/libatalk/cnid"
tags: ["libatalk/cnid"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-07T03:00:10+11:00 }
---

# Files

* [libatalk/cnid/cnid.c](cnid/cnid.c.md): The CNID database front end and backend registry.
* [libatalk/cnid/cnid_init.c](cnid/cnid_init.c.md): initialization stuff for CNID backends.
* [libatalk/cnid/cnid_mysql.c](cnid/cnid_mysql.c.md): MySQL CNID backend.
* [libatalk/cnid/cnid_sqlite.c](cnid/cnid_sqlite.c.md): SQLite CNID backend.

# Includes headers from

* [include/atalk](../include/atalk.md): 29 includes

# Calls into

* [libatalk/compat](compat.md): 40 calls
* [libatalk/util](util.md): 24 calls

# Called from

* [etc/afpd](../etc/afpd.md): 58 calls
* [bin/nad](../bin/nad.md): 24 calls
* [bin/dbd](../bin/dbd.md): 9 calls
* [etc/spotlight](../etc/spotlight.md): 3 calls
* [libatalk/util](util.md): 1 calls

# Most called functions

* [cnid_mysql_set_errno](cnid/cnid_mysql.c.md#cnid_mysql_set_errno): 16 callers
* [cnid_mysql_execute](cnid/cnid_mysql.c.md#cnid_mysql_execute): 14 callers
* [cnid_sqlite_set_errno](cnid/cnid_sqlite.c.md#cnid_sqlite_set_errno): 14 callers
* [cnid_get](cnid/cnid.c.md#cnid_get): 13 callers
* [cnid_init](cnid/cnid_init.c.md#cnid_init): 12 callers
* [cnid_row_dev](cnid/cnid.c.md#cnid_row_dev): 11 callers
* [cnid_sqlite_stmt_ready](cnid/cnid_sqlite.c.md#cnid_sqlite_stmt_ready): 11 callers
* [cnid_resolve](cnid/cnid.c.md#cnid_resolve): 10 callers
* [cnid_sqlite_execute](cnid/cnid_sqlite.c.md#cnid_sqlite_execute): 10 callers
* [cnid_sqlite_stmt_reset](cnid/cnid_sqlite.c.md#cnid_sqlite_stmt_reset): 10 callers
