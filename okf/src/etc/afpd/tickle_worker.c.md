---
type: C Source File
title: "etc/afpd/tickle_worker.c"
description: "Tickle thread that tickles the client while a slow disk operation holds the session loop."
resource: "https://github.com/Netatalk/netatalk/blob/main/etc/afpd/tickle_worker.c"
tags: ["etc/afpd"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-16T13:26:14+11:00 }
---

Part of the [etc/afpd](../afpd.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/dsi.h](../../include/atalk/dsi.h.md)
* [atalk/logger.h](../../include/atalk/logger.h.md)
* [atalk/util.h](../../include/atalk/util.h.md)
* [tickle_worker.h](tickle_worker.h.md)
* System headers: `errno.h`, `poll.h`, `pthread.h`, `sched.h`, `signal.h`, `stdatomic.h`, `string.h`, `sys/socket.h`, `time.h`

# Functions

### tw_sleep

```c
static void tw_sleep(int seconds)
```

Defined at lines 65 to 72.

Sleep for seconds, sleeping the rest after a signal.

Parameters:
* `seconds`: how long

Called by: [tw_main](tickle_worker.c.md#tw_main)

### tw_send_tickle

```c
static void tw_send_tickle(DSI *dsi)
```

Defined at lines 82 to 112.

Send one DSITickle, if the session socket has room.

Once part of the frame is out, the rest waits for room as long as the connection lasts: the client finds each frame from the one before it.

Parameters:
* `dsi`: the session

Calls: [dsi_tickle_frame](../../include/atalk/dsi.h.md#dsi_tickle_frame)

Called by: [tw_main](tickle_worker.c.md#tw_main)

Uses file-scope variables: `tw_cut`

### tw_main

```c
static void * tw_main(void *arg)
```

Defined at lines 120 to 143.

Run the tickle thread.

Parameters:
* `arg`: the session's [DSI](../../include/atalk/dsi.h.md#struct-dsi)

Returns: never

Calls: [fault_setup_thread](../../libatalk/util/fault.c.md#fault_setup_thread), [tw_send_tickle](tickle_worker.c.md#tw_send_tickle), [tw_sleep](tickle_worker.c.md#tw_sleep)

Called by: [tw_init](tickle_worker.c.md#tw_init)

Uses file-scope variables: `tw_busy_tickle`, `tw_sending`

### tw_init

```c
void tw_init(DSI *dsi)
```

Defined at lines 150 to 173.

Start the session's tickle thread.

Parameters:
* `dsi`: the session, which the thread sends on

Calls: [tw_main](tickle_worker.c.md#tw_main)

Called by: [afp_over_dsi](afp_dsi.c.md#afp_over_dsi)

Uses file-scope variables: `tw_dsi`

### tw_busy_tickle_on

```c
void tw_busy_tickle_on(void)
```

Defined at lines 180 to 185.

Turn the tickle on for a slow operation, unless the session sleeps.

Main thread only.

Called by: [afp_copyfile](file.c.md#afp_copyfile), [enumerate](enumerate.c.md#enumerate), [renamedir](directory.c.md#renamedir), [renamefile](file.c.md#renamefile)

Uses file-scope variables: `tw_busy_tickle`, `tw_dsi`

### tw_busy_tickle_off

```c
void tw_busy_tickle_off(void)
```

Defined at lines 192 to 207.

Turn the tickle off, and return once no tickle is leaving.

Main thread only, before its next stream write; it logs a cut tickle.

Called by: [afp_copyfile](file.c.md#afp_copyfile), [enumerate](enumerate.c.md#enumerate), [renamedir](directory.c.md#renamedir), [renamefile](file.c.md#renamefile)

Uses file-scope variables: `tw_busy_tickle`, `tw_cut`, `tw_sending`

# Macros

* Undocumented: `TW_LOOK`, `TW_SETTLE`

# File-scope variables

`tw_busy_tickle`, `tw_cut`, `tw_dsi`, `tw_sending`
