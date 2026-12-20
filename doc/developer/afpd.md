# AFP Daemon

The `afpd` daemon implements the AFP server with a process per connection.
Its parent listens for clients, forks session workers, relays control
messages and cache hints, prepares the volumes' shared state, and serves
password changes. Each worker owns its authentication state, open
volumes and forks, transport buffers, and caches. The
[Netatalk Controller Daemon](netatalk.md) supervises the parent.

This chapter describes the TCP listener and DSI workers. Optional ASP
sessions use a separate transport path; see [AppleTalk](ddp.md).

## Key modules

| Location | Responsibility |
| --- | --- |
| `etc/afpd/main.c` | Listener initialization, poll loop, session startup, and parent signals |
| `libatalk/dsi/dsi_getsess.c`, `libatalk/dsi/dsi_tcp.c` | Session channels, TCP accept, and fork |
| `etc/afpd/afp_dsi.c`, `etc/afpd/switch.c` | DSI worker loop, signals, replay cache, and AFP dispatch |
| `etc/afpd/fork.h`, `etc/afpd/ofork.c`, `etc/afpd/fork.c` | Open-fork state, lookup, reference allocation, and AFP fork operations |
| `libatalk/util/server_child.c`, `include/atalk/server_child.h` | Child table, session state, and reconnect transfer |
| `libatalk/util/server_ipc.c`, `libatalk/util/sigpipe.c` | Control messages, cache hint relay, and signal wakeups |
| `etc/afpd/idle_worker.c`, `etc/afpd/idle_worker.h` | Deferred cleanup and cache-access handshake |
| `etc/afpd/tickle_worker.c`, `etc/afpd/tickle_worker.h` | Tickles while a slow disk operation holds the worker loop |
| `libatalk/cnid/cnid.c` (cnid_prepare()) | The parent's preparation of each shared volume's CNID directory and desktop folder |
| `etc/afpd/passwd_service.c` | The parent's password service: a helper per change, the session's end of its socket |

```mermaid
flowchart TD
    Client[AFP client] -->|DSI over TCP| Parent[afpd listener]
    Parent -->|Fork| Worker[Session worker]
    Worker --> Dispatch[AFP command dispatch]
    Dispatch --> Forks[Open forks and volumes]
    Dispatch --> Caches[Private worker caches]
    Dispatch --> CNID[CNID backend]
    Worker -->|IPC pipe| Parent
    Parent -->|Descriptor socket| Worker
    Parent -->|Hint pipe| Worker
    Worker --- Idle[Idle cleanup thread]
    Worker --- Tickle[Tickle thread]
```

## Parent event loop

File-scope state in `main.c` includes `dsi_obj` and optional `asp_obj`
protocol objects, the `server_children` table, the `asev` poll descriptor
set, and `reloadconfig`/`gotsigchld` signal flags. The loop polls listening
sockets, child IPC pipes, and the optional afpstats Unix socket.

Buffered hints set the poll timeout to the time left until the oldest has
waited `HINT_FLUSH_INTERVAL_MS` (50 ms); otherwise poll blocks indefinitely.
Signals in the loop's set are unblocked immediately before poll and blocked
immediately afterward. The set includes SIGALRM, SIGHUP, SIGUSR1, and SIGCHLD.

The processing order preserves child-table and descriptor validity:

1. Save poll's `errno`, then reap children if `gotsigchld` is set.
   child_handler() removes their table entries and poll descriptors, and
   when it reaps the reload's preparing child, signals the sessions with
   SIGHUP.
2. Handle poll errors using the saved value; reaping can overwrite `errno`.
   EINTR restarts the loop, unless SIGHUP asked for a reload.
3. If `reloadconfig` is set, reset listeners, reparse configuration,
   offer the password service, initialize listeners, and fork the child
   that prepares the volumes' shared state (prepare_reload_state()).
4. Dispatch ready descriptors: `LISTEN_FD` starts sessions, `IPC_FD` calls
   ipc_server_read(), and `STATS_FD` serves afpstats requests.
5. Flush the buffered hints once the oldest has waited 50 ms or the buffer
   holds `HINT_BUF_SIZE` (128), whether the poll timed out or found
   descriptors ready.

```mermaid
flowchart TD
    Timeout[Select timeout: until the oldest buffered hint is 50 ms old, otherwise indefinite]
    Timeout --> Poll[Unblock signals, poll, then block signals]
    Poll --> Reap[Save errno and reap children if signaled]
    Reap --> Result{Poll result?}
    Result -->|EINTR| Timeout
    Result -->|Other error| Exit[Leave event loop]
    Result -->|Success or timeout| Reload{Reload requested?}
    Reload -->|Yes| Config[Reparse, fork the child that prepares volume state]
    Config --> Timeout
    Reload -->|No| Events[Dispatch ready listener, IPC, and stats descriptors]
    Events --> Pending{Hints pending?}
    Pending -->|No| Timeout
    Pending -->|Yes| Flush{Oldest hint 50 ms old or hint buffer full?}
    Flush -->|No| Timeout
    Flush -->|Yes| Relay[Flush hints to workers]
    Relay --> Timeout
```

Descriptor activity does not postpone the flush: a batch goes out on the
first pass that reaches step 5 after its oldest hint has waited 50 ms.
Delivery and drop handling are covered by
[Caching and Consistency](caching.md).

## Session creation and channel ownership

dsi_start() calls dsi_getsession(), which creates the session's nonblocking
channels with ipc_channels_open() before calling the transport's
`proto_open` hook. The TCP implementation accepts the connection and forks.
The session cap is checked before forking, with a second check when adding
the child.

| Channel | Parent endpoint | Worker endpoint | Role |
| --- | --- | --- | --- |
| IPC pipe | `afpch_ipc_fd` (read) | `AFPObj.ipc_fd` (write) | State updates, outgoing hints, and requests to the parent |
| Descriptor socket pair | `afpch_pass_fd` | `AFPObj.pass_fd`, shut for sending | Descriptors the parent passes: a password change's socket and a reconnect's pair |
| Hint pipe | `afpch_hint_fd` (write) | `AFPObj.hint_fd` (read) | Incoming cache invalidation hints |
| Client socket | Closed after fork setup | DSI socket | AFP requests and replies |

No channel carries a descriptor from a worker to the parent: a worker runs
as its user, and the parent's close of a descriptor the user prepared could
wait, for a socket that lingers or a file on a FUSE mount the user serves.
The worker's end of the socket pair is shut for sending before the fork.

The parent closes worker-side channel ends, records the child through
server_child_add(), closes its accepted client socket, and adds the IPC pipe
to its poll set. The worker closes parent-side ends and inherited
listener state, frees its copy of the child table, and negotiates OpenSession.
It returns to dsi_start(), which releases unneeded configuration/listener
state through configfree(). session_leave_master() then calls setsid(),
points the standard descriptors away from the master's terminal, and closes
the afpstats listener and the other protocol's listeners, before
afp_over_dsi() starts the session. A GetStatus request has its own
reply-and-exit path.

The successful OpenSession path splits into independent parent and worker
branches after fork:

```mermaid
sequenceDiagram
    participant P as AFP listener
    participant W as Session worker
    P->>P: dsi_getsession(): create IPC pipe, socket pair and hint pipe
    P->>P: Shut the worker's end of the pair for sending, set all six nonblocking
    P->>W: TCP transport accepts connection and forks
    par Parent setup
        P->>P: Close the worker's ends
        P->>P: server_child_add(): keep the parent's three ends
        P->>P: Close accepted client socket
        P->>P: Add child IPC pipe to poll set
    and Worker setup
        W->>W: Keep its three ends in AFPObj
        W->>W: Close the parent's ends and inherited listener
        W->>W: Release spare descriptor and inherited child table
        W->>W: dsi_opensession(): negotiate transport options
        W->>W: Return to dsi_start(), then configfree()
        W->>W: session_leave_master(): setsid, no terminal, close the other listeners
        W->>W: Enter afp_over_dsi()
    end
```

Separate hint delivery keeps invalidations off the descriptor socket.
Bounded writes within `PIPE_BUF` do not interleave, but pipe reads can be
partial; receiver framing must preserve incomplete messages.

## Worker loop and dispatch

afp_over_dsi() initializes the directory cache, applies socket options,
creates the signal self-pipe, and records the descriptors the session holds
with fd_snapshot(). Once the session has the user's ids, login() starts the
optional idle worker through iw_init() and, outside DEBUGGING builds, the
tickle thread through tw_init(). Failure to start the idle worker selects
synchronous cleanup; without the tickle thread, no tickle goes out during a
slow disk operation.

The loop processes deferred actions, and drains the signal self-pipe when
poll reports it readable; a self-pipe that poll reports broken ends the
session. It can consume already-buffered DSI input without polling.
Otherwise it polls the client socket, hint pipe, and signal self-pipe,
granting idle-worker access before the wait and revoking it immediately on
return. Revocation must precede signal actions, hint processing, and any
other cache access, including after EINTR. Disconnected/dying states have
separate receive paths; sleeping sessions still poll so reconnect and
shutdown can wake them.

The diagram follows ordinary frame processing. Reconnect and receive-error
handling can restart the loop, retain the session, or end it. Poll/descriptor
error paths are omitted; every poll return still revokes idle-worker access.

```mermaid
flowchart TD
    Signals[Process deferred signals]
    Signals --> Buffered{DSI input buffered?}
    Buffered -->|Yes| Receive[dsi_stream_receive]
    Buffered -->|No| State{Disconnected or dying?}
    State -->|Yes| Hints[Process pending cache hints]
    Hints --> Receive
    State -->|No| Grant[iw_grant]
    Grant --> Poll[Poll client socket, hint pipe, and signal self-pipe]
    Poll --> Revoke[iw_revoke before any cache access]
    Revoke --> Interrupted{Interrupted by signal?}
    Interrupted -->|Yes| Signals
    Interrupted -->|No| Ready[Drain a readable self-pipe, process deferred signals and cache hints]
    Ready --> Socket{Client data ready?}
    Socket -->|No| Signals
    Socket -->|Yes| Receive
    Receive --> Frame{Frame received?}
    Frame -->|No| Transition[Receive-error and reconnect handling]
    Frame -->|Yes| Dispatch[Dispatch DSI frame and AFP handler]
    Dispatch --> Reply[Reply or streamed transfer]
    Reply --> Signals
```

dsi_stream_receive() supplies a frame, and the worker dispatches DSICommand
or DSIWrite AFP operations through `afp_switch`. The handler returns a reply
or performs a streamed transfer. See [Request Processing](request-flow.md)
and [DSI over TCP](dsi.md) for operation and framing contracts.

The 256-entry `preauth_switch` and `postauth_switch` tables live in `switch.c`.
Before login, only afp_login(), afp_logincont(), afp_logout(), and
afp_login_ext() are available. set_auth_switch() enables authenticated
commands according to protocol version and features; UAMs can modify handlers.
See [Authentication and Session Identity](authentication.md).

The replay cache stores request ID, AFP command, and result code in
`replaycache[REPLAYCACHE_SIZE]`, indexed by `dsi->clientID % REPLAYCACHE_SIZE`
(128 slots). A matching repeated DSICommand can reuse the result without
running the handler again. A later request can replace the same cache slot.
DSIWrite bypasses this cache. Entries do not retain arbitrary full reply
payloads: a reused result goes out with no reply data, and a streamed FPRead
takes its slot with no command, so a repeated read reads again.

## Open-fork state

`struct ofork` binds an AFP fork reference to its volume, parent directory
CNID, filesystem device/inode key, shared `struct adouble`, and access/state
flags. Virtual forks additionally hold a data pointer and length.

`ofork.c` maintains two indexes: a 64-bucket device/inode hash table for
finding existing opens, and the `oforks` array for reference-number lookup.
The bucket uses the low inode bits; matching still checks file identity.
Reference lookup uses `refnum % nforks` and verifies the stored reference.
`nforks` is half the process descriptor limit, bounded to 2 through `0xffff`;
slot zero is reserved. The `of_freeq` FIFO supplies free slots without an
ordinary allocation scanning the whole array.

| Operation | Ownership effect |
| --- | --- |
| of_alloc() | Allocate a fork, assign its reference, index its identity, and acquire AppleDouble ownership |
| of_find() | Resolve and verify an AFP fork reference |
| of_findname() | Find an open file using filesystem identity |
| of_dealloc() | Unhash the fork, return its slot, and release its AppleDouble reference |
| of_closefork() | Flush required state, notify changes, close storage, and deallocate the fork |

The `AFPFORK_DATA`, `AFPFORK_RSRC`, and `AFPFORK_META` bits identify opened
storage, and `of_adflags` the AppleDouble forks the open took, which
of_closefork() releases; `AFPFORK_ACCRD` and `AFPFORK_ACCWR` record access.
write_fork() sets `AFPFORK_DIRTY` when the fork has open metadata, and
fork_modified() sets `AFPFORK_MODIFIED` at the fork's first write or length
change, when it also hints sibling sessions. `AFPFORK_ERROR`
and `AFPFORK_VIRTUAL` distinguish failed opens and virtual-file state.

Multiple forks of one file can share an AppleDouble object through ad_ref().
of_dealloc() releases that ownership and frees the object at zero references.
It does not perform the descriptor close or metadata flush required before
deallocation. Closing must release the fork even when flushing fails.
Metadata persistence, storage descriptors, and locks are discussed in
[Mac Metadata and Fork Storage](appledouble.md).

## Signals and session timers

The parent's afp_goaway() handles shutdown, login shutdown, reload, and
child-reaping flags. SIGPIPE and SIGXFSZ are ignored. The parent ignores
SIGHUP in single-user mode.

DSI workers install request-recording handlers through
afp_over_dsi_sighandlers(). The shared `atalk_sigpipe_*` API wakes the loop;
process_deferred_signals() performs actions in main-loop context after
reclaiming cache ownership.

| Signal | Installed handler | Deferred action |
| --- | --- | --- |
| SIGHUP | afp_dsi_reload() | End the session once no fork is open and the client has paused, for it to reconnect |
| SIGURG | afp_dsi_transfer_handler() | Receive a transferred socket and resume the session |
| SIGTERM / SIGQUIT | afp_dsi_die_handler() | Close/exit with the recorded cause |
| SIGUSR1 | afp_dsi_timedown_handler() | Begin the five-minute shutdown path |
| SIGUSR2 | afp_dsi_getmesg_handler() | Deliver server-message attention |
| SIGINT | afp_dsi_debug() | Dump caches and toggle debug logging, for a signal from root or a single-user server's owner |
| SIGALRM | alarm_handler() | Process tickles and state-dependent timeouts |

A worker that logs in with root's ids forks in login() through
fork_worker(). The process the parent started keeps root's ids and the
UAM's PAM handle in watch_worker(): it closes its copies of the client
socket and the channels, passes SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGURG,
SIGUSR1 and SIGUSR2 on to its child, kills a child that stops, and runs
the UAM's logout once the child exits. It also runs the child's preexec,
postexec and FCE notify commands, which afprun() and afprun_bg() hand it
over a socket (`struct afprun_request` in `etc/afpd/afprun.h`): hook_exec()
forks each one as the user without the sessions' group, and the parent
answers with the exit status of a command the child waits for. A SIGCHLD wakes its
poll() through a pipe. The child puts /dev/null on each
descriptor opened since the snapshot but its end of that socket
(fd_neuter_new()), which PAM and the
name services opened as root, gives up root, and dies with its parent where
the system has PR_SET_PDEATHSIG or PROC_PDEATHSIG_CTL, or with the session's
process group, which the listener's SIGKILL of an unresponsive session
targets; elsewhere it ends when the listener, reaping the parent, closes
the session's hint pipe. It closes descriptors, not memory: as a copy of
the process that ran the login as root, its heap may still hold what PAM
and the name services read then. The parent's pid, which the listener's child table and afpstats
hold, names the session in `AFPObj.pid` in both processes: the server
message file and FCE events take it. What the child writes for itself, its
log lines, tmpdir() and the debug files in it, carries getpid(). The
listener reads no pid from a message: it takes the sender's from its
table.

alarm_handler() records pending work; handle_alarm() performs timer actions.
Recent `DSI_DATA` clears the idle indication. Otherwise tickles advance and
active, sleeping, disconnected, or dying sessions follow their own limits.
The parser converts `sleep time` and `disconnect time` from hours to tickles.
Transport loss can retain authenticated open state for primary reconnect.

A command holds the loop, and the tick with it, until it ends. The slow disk
operations, FPCopyFile's copy, the copy and delete of a move across disks,
and FPEnumerate's read, turn the tickle on with tw_busy_tickle_on(), unless
the session sleeps, and off with tw_busy_tickle_off(). The tickle thread
(`tickle_worker.c`) sleeps `TW_LOOK` (18 s), then looks; when the tickle is
on, and still on `TW_SETTLE` (2 s) later, it sends one, if the socket has
room: a tickle every 20 s while the operation runs, whatever `tickleval`. A
send cut short is finished, waiting for room. The thread never reads the
stream, and turning the tickle off waits for a tickle still leaving and logs
one that was cut.

## Idle cleanup and cache ownership

Each worker owns directory, AppleDouble metadata, and resource-fork caches.
Its idle thread frees queued invalidated entries and scans deferred
child-removal chains only during a granted poll window.

iw_note_work() records queued work; iw_grant() permits cleanup when work is
pending, and iw_revoke() waits for exclusive main-thread access to return.
The `iw_has_work`, `iw_can_work`, and `iw_is_working` handshake uses
sequentially consistent atomics:

| Flag | Ownership rule |
| --- | --- |
| `iw_has_work` | Main thread sets it after enqueue; worker clears it only after a full drain |
| `iw_can_work` | Main thread grants access immediately before poll when work is pending and revokes it on return |
| `iw_is_working` | Worker publishes it before rechecking the grant; main thread waits for it to clear after revocation |

The publish/recheck ordering ensures that either the worker observes a
revoked grant before touching queues or the main thread waits for its
release. Weakening that ordering can allow concurrent cache access. The
worker rechecks the grant before each invalid entry free and each deferred
child removal.

The worker wakes with nanosleep() at `IW_WAKE_MS` (10 ms). iw_wait_release()
first checks for release, then uses a bounded relax spin followed by 100 µs
sleeps. Platforms without always-lock-free integer atomics use synchronous
stubs. If no worker is active, the DSICommand handler calls
dir_free_invalid_q() synchronously.

iw_shutdown() joins the thread on session exit and abandons queued work
because the session is ending. Exit paths through afp_dsi_end() also use
iw_revoke_signal_safe(), which revokes without waiting and cannot establish
a window for ordinary cache access.
Session teardown closes forks and volumes. The queue and invalidation
contracts are in [Caching and Consistency](caching.md).

## Child tracking and reconnect

`server_child_t` holds the current count, session limit, and a 32-bucket
table of `afp_child_t` records. The PID hash is
`((pid >> 8) ^ pid) & (CHILD_HASHSIZE - 1)`. Each record owns the parent's
ends of the session's channels and tracks UID, client identity and boot
time, login time, reconnect token, hostname, session state, and mounted
volumes.

server_child_add() enforces the session limit. server_child_remove()
unlinks the entry, closes its descriptors, frees its state, and returns the
former IPC descriptor so the parent can remove it from the poll set.
server_child_free() releases the inherited table in a forked worker;
server_child_kill() signals tracked sessions.

`IPC_SESSIONTOKEN` publishes an opaque random eight-byte token through
server_child_set_session_token(). For a reconnect's `IPC_DISCOLDSESSION`,
server_child_transfer_session() validates the token and that the retained
worker has the new worker's user. It gives the retained worker its end of a
new socket pair with the DSI request ID and wakes it with SIGURG, and gives
the new worker the other end, or a refusal. The new worker passes the
client socket over the pair and exits; the retained worker receives it in
ordinary loop context. The parent never holds the client socket. See
[Authentication and Session Identity](authentication.md) for token security
and protocol compatibility constraints.

`IPC_CHANGEPW` asks the parent for a password change, since a session has no
root to store one. The password service (etc/afpd/passwd_service.c) forks a
root helper per request, only for a logged-in session and one at a time per
session (`afpch_pwhelper`), with one end of a new socket pair, and passes the
session the other end, or a refusal. A PAM UAM decrypts the passwords in the
session and calls uam_change_password(), which writes the request to its end
and waits for the answer. The helper keeps descriptors 0 to 2, the request
socket and the log of the parent's descriptors, refuses a name whose uid is
not the session's login uid, runs PAM authenticate, acct_mgmt and
chauthtok, writes the AFP result and exits. child_handler() frees the slot
when it reaps the helper, and pwsrv_start() when the helper has already
exited; a session's removal or the parent's termination ends its helper.
