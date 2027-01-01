# Search

Netatalk provides support for Spotlight (Finder search) compatible search and indexing on macOS clients.
This allows users to search for files and metadata on Netatalk volumes in macOS.

> ***NOTE:*** The Netatalk development team has observed that in macOS,
remote file systems can be searched only through *Finder Search* and not through
the *Spotlight Search* widget access from the looking glass icon in the menu bar.
This is a limitation of macOS and not of Netatalk.
>
> Open a Finder window and use the search box in the top right corner, enter a search term,
and make sure to select the Network neighborhood or the specific Netatalk volume in the search scope options.

For Classic Mac OS clients and very early Mac OS X clients,
Netatalk provides support for the older search feature called Catalog Search,
which is used by the Sherlock app in Mac OS.

## Spotlight (Finder search) for macOS

Netatalk's Spotlight (Finder search) compatible search can be controlled with the **spotlight** option.
Enabled by default, you can turn it on or off globally and per volume.

Spotlight query handling uses a pluggable backend architecture.
The AFP Spotlight RPC protocol layer is shared,
while query execution is delegated to a backend selected per volume.

You can select the backend with the volume option **spotlight backend**.
If not set, the default is **cnid** which is the simple and lightweight backend
that uses the Netatalk CNID database for filename search.
A **private** volume, as every home is by default, always uses **cnid**; see **private** in afp.conf(5).

Example:

    [Global]
    spotlight = yes

    [Documents]
    path = /srv/afp/docs
    spotlight backend = cnid

    [Media]
    path = /srv/afp/media
    spotlight backend = localsearch

    [Private]
    path = /srv/afp/private
    spotlight = no

Available Spotlight backends:

- **cnid**
  Uses *cnid_find()* against the CNID database for filename-oriented searches.
  It has no extra runtime dependencies beyond the *talloc* library and Netatalk's CNID database.
  The section *The cnid backend* below describes its searches.

- **localsearch**
  Uses the LocalSearch/Tracker SPARQL backend for broader file contents and metadata indexing/search.
  This backend requires LocalSearch/Tracker, TinySPARQL, GLib, D-Bus, and related tooling.

- **xapian**
  Uses a per-volume Xapian index maintained by Netatalk for filename, plain-text content, and MIME type search.
  This backend requires xapian-core and libmagic.

The **xapian** backend stores a shared per-volume index coordinated across
concurrent AFP sessions through a per-volume interprocess lock and a durable
recovery request queue (`pending/` and `claimed/`). If an AFP write arrives
while another session is reconciling the index, the AFP operation succeeds
immediately and records a persistent recovery request so a later query
reconciles the change. Queries answer from any existing baseline even while
maintenance runs, and concurrent first queries coordinate so one session builds
the index while competing queries wait up to five seconds (returning a query
error if the initial build is still running).

To protect private file contents in a shared index:

- Every search result is verified under the connected user's effective
  credentials (UID, GID, supplementary groups, and POSIX or NFSv4 ACLs) before
  applying **spotlight results limit**.
- Body text is indexed only for regular files that are world-readable,
  plain-text-like, below the backend's 16 MiB text size limit, free of
  extended ACLs, and whose every ancestor directory up to the volume root is
  world-searchable and free of extended ACLs. Files readable to a specific AFP
  user but not publicly readable still match filename queries for authorized
  users, while MIME/type matching depends on whether the indexing session could
  open the file; `kMDItemTextContent` is not indexed for them.
- Admin-group sessions (`euid == 0`) do not extract or write to the Xapian
  index; their queries search existing baselines with `euid == 0`, matching
  AFP filesystem access.
- Setting `spotlight backend = xapian` explicitly on a **private** volume is a
  configuration error and skips that volume (a global setting falls back to
  **cnid** on private volumes and Homes). Switching a volume off **xapian**
  removes its root-owned stale Xapian index contents on the next open once no
  active Xapian session holds the maintenance lock; legacy non-root-owned
  indexes from earlier releases are left untouched and must be removed manually
  when switching directly to another backend. Note that bind-mounting a private
  directory tree inside a shared volume is not detected by the nested-volume
  check.
- Changes made outside AFP (for example via Samba, NFS, or a local shell)
  reach the index through periodic reconciliation on **multi protocol**
  volumes (default age 5 minutes, checked when a query opens); idle volumes are
  not refreshed automatically.

The indexes and coordination state are kept in *spotlight/xapian* under the
state directory, which only root can enter, so local accounts can neither read
nor modify them. Earlier releases kept them world-writable. On first use, such
an index is moved aside as `<volume uuid>~untrusted-<time>-<pid>` and rebuilt,
and the server logs a warning naming it. Remove the old copy once you no
longer need it. If you later downgrade to an earlier Netatalk release, remove
the new root-only *spotlight/xapian* directory first so the older release can
rebuild its legacy layout.

### The cnid backend

The **cnid** backend searches the names of files and folders in Apple's
query syntax. `*` matches any run of characters, `?` one character, and a
backslash makes the next character literal. A value without wildcards
must match all of a name. The `c` modifier ignores case, `d` diacritics,
and `w` anchors the value at word boundaries. In text without spaces, such
as Chinese, Japanese, or Thai, every character starts a word. On a volume
whose **vol charset** is not UTF-8, the query and each name convert to
UTF-8 before they compare.

A *sqlite* database that Netatalk creates has a name index when the SQLite
library has FTS5 and its trigram tokenizer (SQLite 3.34 or later). The
index needs 3 characters in a row, so a two-character Chinese or Japanese
word reads every row. So does every search of a database without the
index. A *mysql* table that Netatalk creates holds each name folded for
case and diacritics.

A search inside a folder reads the volume's matching names and keeps those
inside the folder. It can take as long as a search of the volume or
longer. With *mysql*, Netatalk first lists the folders inside the folder.
The Finder shows each page of results as Netatalk finds it.

Netatalk does not change the layout of an existing CNID database. When a
volume's database has another layout, as an older or damaged one does,
each open of the volume logs an ERROR line. The line gives the command
that rebuilds the database, for example
`dbd -f -F '/usr/local/etc/afp.conf' '/srv/archive'`. Back up the
database, disconnect the volume's clients, and run the command for each
volume the log names, as dbd(1) says. The command logs the same line once
before it rebuilds.

A file keeps its CNID only where its metadata stores it. Any other file
gets a new CNID, which breaks the Mac aliases and saved references that
point to it. A change of **vol charset** needs the same rebuild, though no
log line asks for it. An open that cannot check the layout logs a WARNING
instead, as on a MySQL account without the CREATE TEMPORARY TABLES
privilege.

### Searching for phrases and multiple words

- A multi-word search (`two words`) is split into individual words by
  macOS and sent to the server as an OR of per-word predicates; the
  results contain files whose names match any of the words.
- To search for words that must appear next to each other, wrap the
  phrase in double quotes in the Finder search field, for example
  `"two words"`. With the **cnid** backend a phrase matches where the
  query puts it: at the start of a word, as in `my two words.txt`, when
  the comparison carries `w`, and anywhere in a name when it stands
  between `*` wildcards.
- Searching within a folder returns only results from that folder and
  its subfolders.

The **localsearch** and **xapian** backends do not yet support quoted
phrase searches.

### Building Spotlight backends

The Meson option **with-spotlight-backends** controls which Spotlight backends are built.
Supported values are **cnid**, **localsearch**, and **xapian**.

Example:

    meson setup build -Dwith-spotlight-backends=cnid,localsearch,xapian

The default build enables the selected backends when their dependencies are available.

### D-Bus daemon for localsearch

The *dbus-daemon* binary is required when using the **localsearch** backend.
Its path is determined at compile time by the dbus-daemon build system option.

If *dbus-daemon* is installed at a different path, use the global option
**dbus daemon** to specify it.
For example, for Solaris with Tracker from OpenCSW:

    dbus daemon = /opt/csw/bin/dbus-daemon

## Catalog Search for Classic Mac OS

Netatalk leverages the CNID database for fast filename search on shared volumes.
You can also control whether to use fast database search or the slower recursive directory scanning
through the **search db** option.
