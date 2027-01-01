# Indexed Spotlight Search

Starting with version 3.1 Netatalk supports Spotlight (Finder search)
compatible searching for macOS clients.

The AFP Spotlight RPC implementation lives in `etc/afpd/spotlight.c`.
It is shared by all Spotlight search backends. Query execution is delegated
to a per-volume backend selected with the `spotlight backend` configuration
option.

**Note**: Remote Netatalk volumes are searchable through **Finder search**
in macOS, not through the Spotlight Search widget.
Spotlight Search is reserved for local volumes.
This is a macOS client behavior and not a Netatalk limitation.

## Backend interface

Spotlight backends implement the `sl_backend_ops` vtable declared in
`include/atalk/spotlight.h`.

| Hook | Purpose |
|------|---------|
| `sbo_init` | Initialize backend process or connection state. |
| `sbo_close` | Release backend global state on shutdown. |
| `sbo_open_query` | Start or execute a Spotlight query. |
| `sbo_fetch_results` | Fill the next page of query results. |
| `sbo_close_query` | Release only this query's backend resources after asynchronous callbacks have finished. |
| `sbo_index_event` | Optional hook for incremental index updates. |

The common query handle is `slq_t`. It carries the query string, search
scope, requested metadata, optional CNID filter, result limit, query state,
and backend-private query state.

On success, `sbo_open_query` leaves `slq_state` as `SLQ_STATE_RUNNING`,
`SLQ_STATE_FULL`, or `SLQ_STATE_DONE`. On failure it may set
`SLQ_STATE_ERROR`.

The caller ensures asynchronous callbacks have finished before invoking
`sbo_close_query`. The hook must not pump callbacks or remove other queries:
query cleanup traversals retain a pointer to the next query. It must tolerate
a NULL `slq_backend_private`, including when an open fails before
`sbo_open_query` is called.

Enabled backend ops are declared in `etc/spotlight/sl_backends.h`.
At volume open time, `etc/afpd/volume.c` binds `vol->v_sl_backend` to one
of the compiled backends.

Session-local ownership and deferred cancellation live in
`etc/afpd/spotlight_queries.c`. Cancelling a query removes it from client
lookup while retaining resources needed by asynchronous callbacks. Backend
close and final release occur only after those callbacks no longer own it.
Volume/query teardown must preserve this ordering; see
[Volume Lifecycle](volumes.md).

Spotlight RPC object packing is implemented in
`etc/afpd/spotlight_marshalling.c` with allocations from `libatalk/dalloc/`.
It is a separate layer from backend query execution. The wider request and
notification path is described in [AFP Request Processing](request-flow.md).

## Data flow overview

```mermaid
flowchart TD
    Client["macOS Finder search"] --> RPC["AFP Spotlight RPC<br/>etc/afpd/spotlight.c"]
    RPC --> Query["slq_t query handle<br/>scope, query string, CNID filter, requested metadata"]
    Volume["Volume open<br/>etc/afpd/volume.c"] --> Select["Select per-volume<br/>spotlight backend"]
    Select --> Ops["sl_backend_ops vtable"]
    Query --> Ops

    Ops -->|"sbo_open_query<br/>sbo_fetch_results"| CNID["cnid backend"]
    Ops -->|"sbo_open_query<br/>sbo_fetch_results"| LocalSearch["localsearch backend"]
    Ops -->|"sbo_open_query<br/>sbo_fetch_results"| Xapian["xapian backend"]

    CNID --> CNIDStore[("Netatalk CNID database")]
    LocalSearch --> LocalSearchStore[("LocalSearch or Tracker index")]
    Xapian --> XapianStore[("Netatalk Xapian index")]

    CNIDStore --> Candidates["Candidate CNIDs or paths"]
    LocalSearchStore --> Candidates
    XapianStore --> Candidates

    Candidates --> Filter["Common result validation<br/>scope, stat, access, CNID filter"]
    Filter --> Metadata["add_filemeta<br/>requested result metadata"]
    Metadata --> Results["query_results<br/>CNID array plus metadata array"]
    Results --> Reply["Spotlight RPC reply"]
    Reply --> Client

    FileEvents["AFP file and directory changes"] --> IndexEvent["sl_index_event"]
    IndexEvent -->|"optional sbo_index_event"| Ops
```

## Available backends

| Backend | Source | Storage | Query model | Index updates |
|---------|--------|---------|-------------|---------------|
| `cnid` | `etc/spotlight/cnid/` | Netatalk CNID database | Filename-oriented search through `cnid_find()` | No separate Spotlight index |
| `localsearch` | `etc/spotlight/localsearch/` | GNOME LocalSearch/Tracker over D-Bus/SPARQL | Metadata and full-text query mapping | Managed by LocalSearch/Tracker |
| `xapian` | `etc/spotlight/xapian/` | Per-volume Xapian database | Filename, plain text, MIME/type/category terms | AFP file events plus full reconciliation |

The Meson option `with-spotlight-backends` controls which backends are
built. Supported values are `cnid`, `localsearch`, and `xapian`.

The global `spotlight results limit` option (default 10000; former name
`sparql results limit` remains as a deprecated alias) caps the backends
identically, and `0` removes the limit. A nonzero value below
`SPOTLIGHT_RESULTS_LIMIT_MIN` (100, the smallest result buffer `cnid_find()`
accepts) is raised to it
at parse time, and one above `SPOTLIGHT_RESULTS_LIMIT_MAX` falls back to
the default, so every backend sees a usable value. The maximum keeps the
limit clear of the 32-bit match counts the Xapian API uses. LocalSearch maps
it to a SPARQL `LIMIT`, Xapian to the requested match count, and the CNID
backend to the CNIDs its search returns before it stops.

## Query flow

1. The macOS client sends an AFP Spotlight RPC.
2. `etc/afpd/spotlight.c` unpacks the request into an `slq_t`.
3. The selected backend handles `sbo_open_query`.
4. The backend finds candidate paths or CNIDs.
5. Before returning results, backends validate paths with `stat()` and
   effective-ID readability checks (`unix_path_readable()`), resolve or
   filter CNIDs, and call add_filemeta().
6. Results are returned in pages as CNID arrays plus metadata arrays.

All current backends ultimately return filesystem results through the same
`query_results` structure.

## CNID backend

The CNID backend is the smallest backend. It reads the name comparisons of
the query (`kMDItemFSName`, `kMDItemDisplayName`, `_kMDItemFileName` and the
any-attribute `*`, with `==` or `!=`, joined by `&&` and `||`) through the
matcher in `libatalk/util/sl_names.c`, which decides every name the backend
returns; any other comparison drops out of the query. The matcher reads
attribute names and modifiers without regard to case, as a volume that folds
its names to one case converts the query, and on a volume whose charset is
not UTF-8 it converts the query's values and each name to UTF-8 first. macOS
sends one predicate per word of a multi-word search, joined with `||`, and a
quoted phrase as one value.

It searches the Netatalk CNID database with cnid_find_next(), a batch of
`CNID_FIND_MIN_RESULTS` CNIDs at a time: `sbo_open_query` fills the first
page from the first batch, and each `sbo_fetch_results` runs the search on
when its batch runs out, so the first page waits for the first batch alone.
The call hands the database backend the whole query: the sqlite scheme
narrows by its name
index, the mysql scheme by LIKE patterns over its names, both described in
[CNID Persistent File Identity](cnid.md). A backend that narrows the search
by the query's seeds, positive comparisons that every match satisfies one
of, reads the candidates of all of them in one statement; otherwise one
statement reads every name. Of the two sides of an `&&` the seeds come from
the one the backend narrows by, the left one where it narrows by both, and
the search reads every candidate of that side. Either way the results are
the first matches of the whole query in CNID order, each once, those
above the folder's CNID first in a folder search, so a result limit
counts matches and a term with many matches leaves the others no less
room than a search of every name would. A repeated comparison counts once
toward the eight a query keeps, and is read once in an `&&` or an `||` of
its own kind, and a query of more than 32 name comparisons, repeats
included, or of parentheses nested more than 64 deep, matches no name. When
the query carries a folder scope, the scope path is resolved to its
directory CNID with cnid_for_path(), and the backend keeps the matches under
that directory, as [CNID Persistent File Identity](cnid.md) describes.
Resolved paths are still checked against the scope afterwards, for renames
that race the query.

It resolves CNIDs back to paths with cnid_resolve(), memoizing ancestor
directories for the duration of a query, and returns matching files. It
does not maintain a separate Spotlight index and does not implement
`sbo_index_event`.

## LocalSearch backend

The LocalSearch backend maps Spotlight RAW query strings to SPARQL using
the lexer, parser, and attribute map in `etc/spotlight/localsearch/`.

It keeps a process-level Tracker/LocalSearch connection in `AFPObj::sl_ctx`
and uses asynchronous SPARQL queries. Returned URIs are converted back to
Unix paths, checked against the filesystem, resolved to CNIDs, and packed
into Spotlight result pages.

The `spotlight attributes` option can restrict which mapped Spotlight
attributes are accepted by the SPARQL mapper.

## Xapian backend

The Xapian backend is split into a C backend/coordination layer and a C++
wrapper:

| File | Responsibility |
|------|----------------|
| `sl_xapian.c` | Implements `sl_backend_ops`, coordinated maintenance engine, result paging, CNID filtering, owner-only storage setup, stale index removal, and incremental event routing. |
| `sl_xapian_lock.c` / `.h` | Portable per-volume interprocess maintenance lock (`F_OFD_SETLK` with `flock()` and POSIX fallbacks, `O_CLOEXEC`, `pthread_atfork()` child cleanup). |
| `sl_xapian_queue.c` / `.h` | Durable per-volume `pending/` and `claimed/` full-rescan recovery request queue and retry-backoff state (`maint.state`). |
| `sl_xapian.h` | C ABI and status codes between C backend code and the C++ libxapian implementation. |
| `xapian_wrapper.cc` | Owns libxapian, libmagic (`magic_descriptor()`), writer-scoped transactional mutations, fd-relative walks, ACL/ancestor checks, query paging, `DatabaseModifiedError` reopen retries, and exception classification. |

Each volume stores its Xapian state under:

```shell
_PATH_STATEDIR/spotlight/xapian/<volume uuid>/
  db/           # Xapian database directory (0700)
  maint.lock    # Interprocess maintenance lock file (0600, never unlinked)
  pending/      # Per-producer durable full-rescan request slots (0700)
  claimed/      # Active/abandoned claimed request batches (0700)
  maint.state   # Persisted failure timestamp for retry backoff (0600)
```

### Index storage and the index owner

Only the index owner can enter the index directory, so a local account can't
read an index's terms, write to an index, forge recovery requests, or plant a
file or link where an index will be created. The owner is root. A server that
doesn't run as root, such as a test run, owns its indexes itself. Single-user
mode serves only private volumes, which never use this backend. Before each
reconciliation or index event, `sl_xapian_prepare_storage()` runs as the owner
and checks the layout. No directory is opened through a symbolic link.

| Path | Owner and mode |
|------|----------------|
| `spotlight` | The owner's, not writable by group or others. Otherwise the backend refuses to use it. |
| `spotlight/xapian` | The owner's, mode 0700. Another mode, such as the 01777 of earlier releases, is cut back to 0700. |
| `spotlight/xapian/<volume uuid>` | The owner's, without group or other bits. Anything else in its place is renamed to `<volume uuid>~untrusted-<time>-<pid>` and the index is rebuilt. |

A session keeps real UID 0 and changes only its effective UID at login,
so it can reach the index through `sl_xapian_become_index_owner()`. The
wrapper makes every libxapian call as the index owner, including opening and
destroying a database, because any call may open or create a file in the
index directory and the `WritableDatabase` destructor commits.
`IndexOwnerScope` wraps a block of libxapian calls. `IndexWriter` keeps a
writer open while the walk reads files as the session, and switches to the
owner for each call made through `with()`. Reading a file's text, running
`magic_descriptor()` on the verified descriptor, splitting the client's query
string, and filtering query candidates with `unix_path_readable()` all happen
as the session. The Xapian query parser runs as the owner, because it reads
the database to expand wildcards.

### Writer coordination, recovery, and readiness

All index mutations serialize on the per-volume `maint.lock` file using a
nonblocking lock (`F_OFD_SETLK` where available, falling back to `flock()`
and finally POSIX `fcntl()`). Lock descriptors use `O_NOFOLLOW | O_CLOEXEC`,
and a `pthread_atfork()` child handler closes inherited lock descriptors in
forked children (`afprun`, `preexec`, `postexec`) without releasing the
parent's lock. `WritableDatabase` is always opened without `DB_RETRY_LOCK`,
and all mutations use a single writer-scoped transaction (including file
moves and directory moves).

- **Contention and crash recovery**: When an incremental AFP event encounters
  a busy maintenance lock, external Xapian lock, or non-missing `lstat()`
  error (`EACCES`/`EIO`), it publishes a durable recovery request to
  `pending/req-<128-bit-id>` (atomic temp write + `fsync()` + `renameat()` +
  directory `fsync()`) without needing a Xapian writer. Requests contain no
  filenames or file text. Before scanning, a lock owner claims pending slots
  into `claimed/batch-<time>-<rand>/` and adopts any abandoned batches left by
  crashed owners. Only a full scan that commits with complete coverage
  acknowledges the batches claimed before traversal; requests published during
  the scan survive in `pending/`, and incremental successes never acknowledge
  pending full-rescan requests.
- **Readiness vs freshness**: The database metadata records schema version
  (`2`), volume path, volume UUID, volume root `st_dev`/`st_ino`, last
  completed generation, last scan timestamp, and coverage (`complete` or
  `partial`). Queries answer immediately from an existing usable baseline even
  while maintenance is busy or recovery is pending. Without a usable baseline,
  racing first queries coordinate so one builds the baseline while peers wait
  boundedly and return an explicit error (never an empty result) if no
  baseline is ready. Replaced volume roots (changed `st_dev`/`st_ino`) and
  identity mismatches fail rather than overwriting or wiping an index.
- **Partial coverage and scheduling**: Unreadable subtrees or `EIO` during
  reconciliation preserve existing indexed documents under the affected path,
  commit a `partial` baseline, keep recovery pending, and record a retry
  backoff timestamp in `maint.state` (default 60 seconds). Query open checks
  pending work, retry deadlines, and (for `multi protocol` volumes) a periodic
  reconciliation age (default 300 seconds); volume open never runs
  reconciliation synchronously so mounts stay nonblocking, and idle volumes are
  not refreshed automatically.
- **Query concurrency and lifecycle**: `sl_xapian_query()` pages matches in
  bounded batches (never requesting `db.get_doccount()` in one shot for
  unlimited queries), filters candidates as the session user before applying
  `spotlight results limit`, and retries `Xapian::DatabaseModifiedError` via
  `reopen()` up to five times. `closevol()` calls `slq_close_for_vol()` so no
  query or `slq_vol` pointer outlives a closed or reloaded volume.

### Privacy model

The Xapian index is shared per volume, not per AFP user.

- **Per-result filtering**: All Spotlight backends verify candidate
  readability using `unix_path_readable()` (opening the file or directory
  under the session's effective credentials, enforcing effective UID/GID,
  supplementary groups, and POSIX/NFSv4 ACLs). The Xapian backend applies this
  check before counting results toward `spotlight results limit`.
- **Body text gating**: Body text is indexed only for regular files that are
  world-readable (`S_IROTH`), plain-text-like, below the 16 MiB limit, free of
  extended ACLs, and whose every ancestor directory up to and including the
  volume root is world-searchable (`S_IXOTH`) and free of extended ACLs. Walks
  and upserts navigate relative to open directory descriptors (`openat()` /
  `fdopendir()` / `O_NOFOLLOW`), and MIME detection uses `magic_descriptor()`
  on the verified descriptor.
- **Admin-group sessions (`euid == 0`)**: Admin sessions never extract or
  write to the Xapian index (publishing a recovery request on writes instead)
  and search existing baselines with `euid == 0`, matching AFP filesystem
  access.
- **Private volumes and stale indexes**: Setting `spotlight backend = xapian`
  in a private volume's own section is a configuration error that skips the
  volume; a global setting falls back to `cnid` on private volumes and Homes.
  Opening a volume that no longer uses Xapian clears its root-owned stale
  Xapian index data (`db/`, recovery queue, and `maint.state`) under a
  nonblocking `maint.lock` after verifying volume path, UUID, and root
  `st_dev`/`st_ino`, leaving `maint.lock` intact for pre-reload session
  coordination and leaving legacy non-root-owned indexes untouched. Nested
  volume paths are rejected using `realpath()`-normalized paths; bind mounts of
  private trees inside a shared volume are not detected.

## Supported metadata attributes

Spotlight attribute support depends on the selected backend. There are two
different kinds of support:

- query support: attributes that can be used in a Spotlight search predicate;
- result metadata support: attributes that Netatalk can return for a matched
  filesystem object.

### Searchable attributes

The following table lists the Spotlight attributes currently supported in
search predicates, based on Apple's
[MDItem object](https://developer.apple.com/documentation/coreservices/mditemref/)
Core Services file metadata standard.

| Description | Spotlight Key | CNID | LocalSearch | Xapian |
|-------------|---------------|------|-------------|--------|
| Name | `kMDItemDisplayName`, `kMDItemFSName`, `_kMDItemFileName` | yes | yes | yes |
| Any-term wildcard search | `*` / `*==` query form | filename only | filename or full text | filename or plain-text body |
| Document content | `kMDItemTextContent` | no | yes | plain text files only |
| File type / kind | `_kMDItemGroupId`, `kMDItemContentTypeTree` | no | yes | yes |
| File type / kind | `kMDItemContentType`, `kMDItemKind` | no | no | yes |
| File modification date | `kMDItemFSContentChangeDate`, `kMDItemContentModificationDate`, `kMDItemAttributeChangeDate` | no | yes | no |
| Content creation date | `kMDItemContentCreationDate` | no | yes | no |
| Last used date | `kMDItemLastUsedDate` | no | yes | no |
| Authors / creator | `kMDItemAuthors`, `kMDItemCreator` | no | yes | no |
| Copyright | `kMDItemCopyright` | no | yes | no |
| Country | `kMDItemCountry` | no | yes | no |
| Duration | `kMDItemDurationSeconds` | no | yes | no |
| Number of pages | `kMDItemNumberOfPages` | no | yes | no |
| Document title | `kMDItemTitle` | no | yes | no |
| Pixel width | `kMDItemPixelWidth` | no | yes | no |
| Pixel height | `kMDItemPixelHeight` | no | yes | no |
| Color space | `kMDItemColorSpace` | no | yes | no |
| Bits per sample | `kMDItemBitsPerSample` | no | yes | no |
| Focal length | `kMDItemFocalLength` | no | yes | no |
| ISO speed | `kMDItemISOSpeed` | no | yes | no |
| Orientation | `kMDItemOrientation` | no | yes | no |
| Resolution width | `kMDItemResolutionWidthDPI` | no | yes | no |
| Resolution height | `kMDItemResolutionHeightDPI` | no | yes | no |
| Exposure time | `kMDItemExposureTimeSeconds` | no | yes | no |
| Composer | `kMDItemComposer` | no | yes | no |
| Musical genre | `kMDItemMusicalGenre` | no | yes | no |

### Returned result metadata

All backends use the shared add_filemeta() helper when returning results.
The following result metadata keys are currently populated from filesystem
metadata when requested:

| Description | Spotlight Key |
|-------------|---------------|
| Name | `kMDItemDisplayName`, `kMDItemFSName`, `_kMDItemFileName` |
| Path | `kMDItemPath` |
| Size | `kMDItemFSSize`, `kMDItemLogicalSize` |
| Owner user ID | `kMDItemFSOwnerUserID` |
| Owner group ID | `kMDItemFSOwnerGroupID` |
| File modification date | `kMDItemFSContentChangeDate`, `kMDItemContentModificationDate` |
| Last used date | `kMDItemLastUsedDate` |
| Content creation date | `kMDItemContentCreationDate`, when supported by the platform stat structure |

Requested result attributes outside this list are returned as nil.

## Limitations and notes

- CNID backend

    The CNID backend depends on CNID database consistency and is intended
    for simple filename search rather than full Spotlight metadata search.

- LocalSearch backend

    The LocalSearch backend depends on LocalSearch/Tracker, TinySPARQL,
    GLib, D-Bus, and the host indexer's filesystem monitoring behavior.

    Tracker on Linux uses the inotify Kernel filesystem change event API
    for tracking filesystem changes. On large filesystems this may be
    problematic since the inotify API does not offer recursive directory
    watches but instead requires that for every subdirectory watches must
    be added individually.

    On Solaris the FEN file event notification system is used. It is
    unknown which limitations and resource consumption this Solaris
    subsystem may have.

    A known limitation means that shared volumes in a user's home directory
    may not get indexed by LocalSearch/Tracker. As a workaround, keep the
    shared volumes you want to have indexed elsewhere on the host filesystem.

- Xapian backend

    The Xapian backend is managed by Netatalk itself. Its index is local to
    the Netatalk state directory, in a directory only root can enter, and is
    refreshed by a full reconciliation on first use, then by AFP-originated
    file events. Changes made outside AFP may not be reflected until
    reconciliation runs again.

    Body text indexing is intentionally limited to world-readable regular
    files, because the Xapian database is a shared per-volume index. This
    avoids adding private file contents to shared index terms, but means
    content searches can miss files that the connected AFP user can read
    through owner, group, or ACL permissions.
