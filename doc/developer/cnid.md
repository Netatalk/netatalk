# CNID Persistent File Identity

Catalog Node Identifiers (CNIDs) let AFP clients refer to files and
directories independently of their current names. Netatalk reconciles
parent/name and device/inode information with persistent records. Supported
AFP renames and moves should preserve identity; a database reset or arbitrary
external file replacement cannot promise the same IDs.

## Key modules

| Location | Responsibility |
| --- | --- |
| `libatalk/cnid/cnid.c`, `libatalk/cnid/cnid_init.c` | Input validation, backend registry, and dispatch |
| `include/atalk/cnid.h` | Backend operations and public error contract |
| `include/atalk/cnid_private.h` | cnid_find_under(), the schema comparison and the rebuild log line the backends share; not installed |
| `libatalk/cnid/cnid_sqlite.c`, `libatalk/cnid/cnid_mysql.c` | Embedded SQLite and optional MySQL implementations |
| `etc/afpd/directory.c`, `etc/afpd/volume.c` | AFP identity resolution and volume reset handling |
| `bin/dbd/` | Offline filesystem/catalog reconciliation |

## Backend and handle ownership

SQLite is always built and is the default. MySQL/MariaDB is optional.
cnid_init() registers statically linked implementations, and cnid_open()
returns a backend handle for an open volume. Each worker has its own
connection and backend-private state, even when workers use the same
persistent database.

The command named `dbd` is a maintenance utility. It is distinct from the
historical *Database Daemon* backend that used Berkeley DB.

The dispatch layer separates lookup by parent/name, reconciliation against
stat identity, ID-to-name resolution, allocation, update, and deletion.
Choosing the correct operation matters: an unavailable database does not
authorize creating a replacement identity for an existing file.

CNIDs and parent DIDs at the AFP-facing API use network byte order. SQL IDs
are host-order numeric values. Preserve that boundary through comparisons,
serialization, and backend dispatch. Reserved IDs below `CNID_START` are
not ordinary database allocations.

## Storage, UUIDs, and transactions

SQLite opens a database in the resolved volume database directory. The
database filename derives from the volume name, and the per-volume table
name derives from its UUID. A volume registry stores path, stamp, and
depletion information. The UUID therefore participates in persistent
identity as well as discovery; changing it is not a cosmetic rename.

Rows associate an ID with name, parent DID, device, and inode. Uniqueness
constraints on parent/name and device/inode require mutation code to
reconcile conflicting records. Current SQLite connections use WAL,
`synchronous=NORMAL`, a bounded busy timeout, and per-connection prepared
statements. Readers can overlap, while write contention still needs handling.

A table the SQLite backend creates, with a library that has FTS5 and its
trigram tokenizer, also carries a name index: `<uuid>_names1`, an FTS5
trigram table of each name folded for case and diacritics and kept
decomposed, so that dropping a mark never joins the characters beside it,
its 1 the version of the folding; `<uuid>_changes`, the Ids, each once, of
the rows changed since their names last moved into it; and three plain-SQL
triggers that log every insert, rename and delete there, so every Netatalk
build and every SQLite library still writes the table. A connection moves
the lowest 4096 logged Ids into the full-text table once its writes and the
log it found at its open reach 1024, and a name search reads the full-text
table for the rows the log does not hold and the table for those it does.
A search or a move that finds the index broken ends its connection's use
of it, and logs at ERROR the command that rebuilds the database.
Only an empty table gets the index; `dbd -f` rebuilds a volume's database
with one, and a database Netatalk creates after its file is deleted
starts with one, empty until clients list the files or `dbd` runs.
Code that writes the table leaves the triggers in place. Code that empties
it drops the index in one savepoint, deletes the rows (`dbd -f` drops the
table and creates it again), and creates the index in another savepoint,
inside a transaction of the caller that holds the three together.

Transaction ownership must remain explicit. Error cleanup should roll back
only the transaction it owns and preserve the failure being reported.
Retries must be bounded; contention or an unusable row must not cause an
endless lookup/insert cycle. Backend code validates rows, UUIDs, and metadata
hints before using them.

cnid_resolve_row() hands back a row's device and inode with its name.
cnid_delete_row() and cnid_update_row() change a row only while it records the
parent, name, device, and inode such a resolve read, so a row that another
session moved or rewrote meanwhile stays. On MySQL both compare the name byte
for byte as the connection hands names back, so a name that differs only in
case does not match them, unless its results charset has a name the SQL
cannot carry; lookups by name still match under the table's collation. A
lookup deletes a stale row it read on the same condition, and SQLite's
lookup deletes by its ID alone a surplus row whose parent no CNID can name.

cnid_update_row() holds the row from its check to its update: SQLite takes
the write lock, and MySQL locks the row on an InnoDB table and the table on
any other engine or one whose engine the open could not read. A MySQL user
who may not lock tables gets no hold there, with a warning. A caller's
replace runs only when the row matched, inside the hold where there is one.
Another session's conditional delete or update of a held row waits and then
finds the row as the update left it, or gives up with `CNID_ERR_BUSY`, which
leaves open whether the row matched. That session's queries that only read
wait only under MySQL's table lock. The update deletes as stale another row
that holds the new device and inode.

The optional MySQL backend uses an external server and UUID-based volume
tables. A table it creates holds each name folded in `Folded1`, NULL for a
row written without it or a fold past its 1020 bytes, which every search
takes as a candidate, and `IsDir`, 1 for a directory and 0 for any other
object, its default 1 for a row written without it. Key `DirKids (Did,
IsDir)` lists a folder's folders, and key `IdFolded (Id, Folded1, Did)`,
for a folder search to read in Id order without the rows, comes by an
`ALTER TABLE` after each `CREATE`, as a row format that caps a
key at 767 bytes refuses its 1020-byte part. Every insert and every try of
an update writes `Folded1` and `IsDir` with the name, and a lookup that
finds a row's `IsDir` wrong for its object sets it. Centralizing CNID
records does not provide distributed file locking or cross-host cache
invalidation. User configuration and backend setup are documented in
[CNID Backends](https://netatalk.io/manual/en/CNID.html).

A name search reads the names its query narrows to in Id order, through the
name index on SQLite and through LIKE patterns over `Folded1` on MySQL, and
stops once it holds one more match than its buffer. cnid_find_next() goes
on after the last CNID it returned, the pass told by that CNID, with no
statement or transaction open between its calls; its cursor keeps the
verdicts of cnid_find_under() and MySQL's list of folders. A folder search reads
the same names and keeps those whose folder lies under the search's folder:
first the Ids above the folder's own, as an entry made in a folder takes a
later Id, then the rest, for entries moved in. SQLite places each name's
folder with cnid_find_under(), which walks a folder's parents and keeps up
to 16,384 verdicts a search. MySQL lists the search's folder and the folders
under it through `DirKids` first, a level at a time in statements of 999
folders at most, as MariaDB turns an `IN` list of 1000 or more into a
subquery, and reads the names of the rows a batch keeps after; on a table
without `IsDir` it uses cnid_find_under(). A search reads few names for a
rare word, a buffer's worth for a common word in a folder that holds many
of its names, and every one of the word's names for a common word in a
folder that holds few; a MySQL folder search also reads one row for each
folder under its folder.

Each open of a volume's database compares its schema with the one this
build creates. MySQL creates the definition again as a temporary table and
compares `SHOW COLUMNS` and `SHOW INDEX` of the two; SQLite creates it in an
attached in-memory database and compares `PRAGMA table_xinfo` and
`index_list`, then counts the name index's five objects, whose absence is
no difference on a library without the trigram tokenizer. A difference logs
one line at ERROR, with the first difference and the command that rebuilds
that volume's database, `dbd -f -F '<config>' '<volume path>'`, quoted for
a shell. Netatalk changes the schema of no table that holds rows: a schema
change edits the definitions alone, and the check then names each table of
the old layout at its open.

## Metadata hints and error contracts

AppleDouble can cache an ID hint and database stamp. A hint accelerates
reconciliation only when it belongs to the current identity space and
passes validation. User-writable metadata is not authoritative database
state. See [Mac Metadata and Fork Storage](appledouble.md).

`CNID_ERR_*` values occupy an unsigned range stored through `errno`. Use
`CNID_ERRNO()` to compare them, and preserve the following distinctions:

| Result | Caller implication |
| --- | --- |
| `CNID_ERR_NOTFOUND` | The lookup found no matching record |
| `CNID_ERR_BUSY`, `CNID_ERR_CORRUPT`, `CNID_ERR_DB` | The backend could not establish existence; treat as a backend failure |
| `CNID_ERR_RESET` | The identity space was reset; existing client IDs are stale |
| Parameter/path/closed-handle errors | Check arguments, path policy, and lifetime |

`CNID_ERRNO_IS_BACKEND_FAILURE()` groups unusable backend answers. AFP
callers use retryable `AFPERR_MISC` for those answers instead of permanent
`AFPERR_NOOBJ` or `AFPERR_NOID`. This distinction must survive path lookup,
catalog search, and parameter handling.

Name search also has a completeness contract. cnid_find(),
cnid_find_scoped() and cnid_find_next() return a `more_available` indication
and require a minimum result-buffer capacity. A filled buffer is not proof that the search is
complete. See the API declarations rather than copying its signature into
new callers.

## Reset and maintenance boundaries

A table reset invalidates every old ID in that table. cnid_volume_reset()
in `etc/afpd/volume.c` emits a UUID-tagged reset hint and ends the originating
session. A sibling session with a matching open volume ends too, unless
cnid_was_reset() finds no reset in the volume's database.
The client must obtain new IDs; clearing a worker cache alone cannot repair
client-held references. See [Caching and Consistency](caching.md).

The offline `dbd` utility scans filesystem entries and reconciles catalog
records and AppleDouble hints. Resetting records can invalidate aliases and
stored references. Its read-only-filesystem mode does not promise that
opening a backend has no database side effects. Operational commands and
preconditions belong in [dbd(1)](https://netatalk.io/manual/en/dbd.1.html).
