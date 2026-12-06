---
type: C Header File
title: "include/atalk/cnid_private.h"
description: "What the CNID backends share and libatalk does not install."
resource: "https://github.com/Netatalk/netatalk/blob/main/include/atalk/cnid_private.h"
tags: ["include/atalk"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-07T03:00:10+11:00 }
---

Part of the [include/atalk](../atalk.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/cnid.h](cnid.h.md)
* System headers: `stdbool.h`, `stddef.h`, `stdint.h`

# Included by

* [libatalk/cnid/cnid.c](../../libatalk/cnid/cnid.c.md)
* [libatalk/cnid/cnid_mysql.c](../../libatalk/cnid/cnid_mysql.c.md)
* [libatalk/cnid/cnid_sqlite.c](../../libatalk/cnid/cnid_sqlite.c.md)

# Types

### struct cnid_find_cursor

What a name search keeps between the calls of [cnid_find_next()](../../libatalk/cnid/cnid.c.md#cnid_find_next).

Defined at line 28.
* `cnid_t after`: the last CNID returned, network order
* `struct cnid_find_scope * sc`: [cnid_find_under()](../../libatalk/cnid/cnid.c.md#cnid_find_under)'s verdicts, or NULL
* `uint32_t * dirs`: MySQL: the folders, in Id order.
* `size_t ndirs`

### struct cnid_find_scope

A folder search's folder and the verdicts its walks keep.

Defined at line 19.
* `cnid_t scope`: the search's folder, in network order
* `cnid_t did`
* `bool under`
* `struct cnid_find_scope seen`: by CNID, modulo the size

# Macros

* Undocumented: `CNID_FIND_SCOPE_CACHE`, `CNID_SCHEMA_LINES`
