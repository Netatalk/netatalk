# Setting up Netatalk

## Setting up the AFP file server

Netatalk's **afpd** daemon provides AFP file services to clients.
You usually launch the AFP file service daemon through the **netatalk** controller daemon.
The controller daemon manages the lifecycle of the AFP file service daemon,
including Zeroconf service registration and housekeeping for
Spotlight (Finder search) indexing.

Configuration of both the daemons and the AFP volumes are managed through the *afp.conf* file,
which uses an ini-style syntax.

### afp.conf

*afp.conf* is the configuration file used by **afpd** to determine
the behavior and configuration of the AFP file server and the AFP volumes that it provides.

*afp.conf* is divided into several sections:

[Global]

> The global section defines general server options.

[Homes]

> The homes section defines user home volumes.

Any section not named **Global** or **Homes** is interpreted as an AFP volume.

> **Note:** Nested volumes (where one volume's path is a subdirectory of another's) are not allowed.
When Netatalk detects a nested volume configuration, it will skip the nested volume and log a warning.
This is because nested volumes cause CNID database inconsistencies that lead to crashes or data corruption.
If you need to share both a parent directory and a subdirectory,
use the **path** option in the **Homes** section to limit the home volume to a subdirectory,
or reorganize your shares so that no volume path is contained within another.

To share user homes,
define a **Homes** section and specify the **basedir regex** option.
This can be a simple path to the parent directory of all user homes,
or a regular expression.

Example:

    [Homes]
    basedir regex = /home

Any user logging into the AFP server will now have a user volume
available at the path */home/NAME*.

A more complex setup involves a server with many user homes
split across two different filesystems:

- /RAID1/homes

- /RAID2/morehomes

The following configuration handles this:

    [Homes]
    basedir regex = /RAID./.*homes

If **basedir regex** contains a symlink, set the canonicalized absolute path.
For example, when */home* links to */usr/home*:

    [Homes]
    basedir regex = /usr/home

For a detailed explanation of all available options,
refer to the [afp.conf](afp.conf.5.html) man page.

### Service discovery

Netatalk advertises its AFP server on the local network via Zeroconf (Bonjour)
when built with Avahi or mDNSResponder. The **zeroconf** option in *afp.conf*
controls these advertisements and defaults to **yes**.

- Netatalk Client 1.0.0 and later can discover the server when built with
  Avahi or mDNSResponder support.
- Mac OS X 10.2 and later can discover the server through built-in Zeroconf
  support.
- Mac OS 9 can discover the server over TCP with the
  [AFP Browser Chooser extension](https://github.com/Netatalk/AFPBrowserOS9).
  The built-in AppleShare Chooser can also discover the server when
  [AppleTalk is enabled](AppleTalk.html).
- Mac OS X 10.1 and earlier use SLP (Server Location Protocol) for IP service
  discovery. Netatalk does not support SLP. Connect to the server by entering
  its hostname or IP address in the Finder's "Connect to Server" dialog.

When AppleTalk is enabled, the server is also discoverable by Mac OS 9 and earlier clients
through the AppleTalk protocol. See [AppleTalk](AppleTalk.html) for details.
Note that AppleShare clients with ASIP support (AFP over TCP) will establish
the AFP connection over TCP, even when the server is discovered via AppleTalk.

### Running a single-user server without root

Normally **netatalk** is a system service and must run as root. To share
directories owned by one regular user without granting the server access to
other accounts, start the controller with **--single-user** (**-u**).
This is an intentionally restricted, single-user mode: every AFP session
must authenticate as the UNIX user that started the daemon, and all file
operations use that user's permissions.

The mode is suitable for sharing a home-directory subdirectory to another
Mac. It is not a replacement for a multi-user system AFP server.

Create private configuration and state directories first. The configuration
file must be owned by the serving user, must not be writable by group or other
users, and must live in a directory owned by that user with mode 0700, because
the controller validates the file and **afpd** then reads it again on its own.
The SRP verifier directory and the directory holding the PID file are private
to that user in the same way, each owned by that user with mode 0700, and the
verifier file inside the SRP verifier directory is readable by its owner
alone:

    mkdir -p -m 700 "$HOME/.config/netatalk" "$HOME/.local/state/netatalk"

Use the SRP UAM and create its private one-user verifier directory as that
user:

    afppasswd -c -p "$HOME/.config/netatalk/afppasswd.srp"

The command creates the directory with mode 0700 and, inside it, a single
mode-0600 verifier file named after the calling user's numeric uid, then
prompts for the AFP password (or takes it from **-w**). Use **-f** to replace
an existing verifier. The password is collected (and, when prompted for,
confirmed) before the directory or verifier is created or replaced, so an
aborted prompt leaves an existing verifier intact. Do not enable ClearTxt, DHX,
DHX2, guest, or legacy RandNum authentication in this mode: those methods
depend on system account access or are unsuitable for this single-user profile.

Use a configuration like the following, replacing the paths with your own.
The server generates its signature and a UUID for each volume on the first
start and keeps them in *afp_signature.conf* and *afp_voluuid.conf* under
**vol dbpath**, as the system service does in its state directory; an
explicit **signature** or **volume uuid** is honoured as usual.

    [Global]
    vol dbpath = /home/alice/.local/state/netatalk
    uam list = uams_srp.so
    srp verifier path = /home/alice/.config/netatalk/afppasswd.srp
    afp port = 5548

    [Files]
    path = /home/alice/Files
    volume name = Alice's Files
    private = alice

The server creates the **vol dbpath** directory with mode 0700 if it does not
exist (an existing one must be a directory the serving user owns, and is made
mode 0700) and keeps the signature and volume UUID files in it. The value must
not use variables such as `$u`, which cannot be expanded before a session
exists. **nad** run by that user, and **nad** and **dbd** run by root, find the
signature and UUID files there too. Each volume carries **private = alice** (see
Private volumes below): the mode serves only volumes private to the serving
user, and **nad** and **dbd**, which read the same *afp.conf* without
**--single-user**, see the same private volume. Volume **preexec** and **postexec**
hooks run as the serving user.

The default AFP port 548 is privileged on many systems, so the example uses
**afp port = 5548** and the server can bind without any privileges. Clients
connect with `afp://server:5548`. **netatalk** warns at startup when
**afp port** is below 1024 and lets the start proceed rather than rejecting the
configuration, because a process without root can bind 548 on macOS 10.14 and
later and on Linux with **CAP_NET_BIND_SERVICE** or a lowered
**net.ipv4.ip_unprivileged_port_start**. Set **zeroconf = no** if clients will
connect directly; otherwise the user's server can advertise itself over Bonjour
like a normal AFP service.

Start the server with a PID file in private user state. Use **-d** while
testing to keep it in the foreground:

    netatalk --single-user --pidfile "$HOME/.local/state/netatalk/netatalk.pid" \
        --config "$HOME/.config/netatalk/afp.conf" -d

The long options above correspond to **-u**, **-P**, and **-F** respectively.
Without **--single-user**, a regular-user invocation is rejected with an
explicit diagnostic instead of starting a partially functional server.

Single-user mode requires a global **vol dbpath** naming a directory the
serving user owns (created with mode 0700 if absent), static volume sections
each carrying **private** with the serving user's name, **uam list =
uams_srp.so**, an SRP verifier directory owned by the serving user with mode
0700 holding that user's verifier file with no group or other permissions, and
a configuration file that is owned by the serving user, not writable by group
or others, and kept in a mode-0700 directory owned by that user. It does not
support AppleTalk, **[Homes]** volumes, AFP statistics, or administrator and
forced-user configuration. A **vol dbpath**, for a volume or in **[Global]**,
cannot name a volume's own directory: the mode would keep the share
owner-only. A
volume the serving user cannot read and search, or cannot write when it is
not read-only, is rejected at startup, as is one whose CNID directory is owned
by another user, is not readable and writable by the serving user, is a
symbolic link or a path ending in `.` or `..`, or does not exist and cannot be
created: a read-only volume whose root the serving user cannot write needs a
volume-level **vol dbpath** naming a directory that user owns. CNID state that changes hands while the
server runs is not taken over either: that volume fails to open at the mount
and the log names the **chown** that fixes it.

Configuration reloads are disabled in this mode. Restart **netatalk** after
changing *afp.conf*.

### Private volumes

**private** gives a volume to one account. Only that account sees the
volume and opens it. Every **[Homes]** volume is private to its owner by
default.

    [Alice]
    path = /srv/alice
    private = alice

A shared volume, the default, keeps its CNID database centrally on the
server, where every account that uses the volume updates it. That is a
*sqlite* database per volume under **vol dbpath**, by default in
*$localstatedir/netatalk/CNID*, or the *mysql* server. A private volume
has a separate *sqlite* database instead, by default in a *.AppleDB*
directory inside the volume. Only its account owns and reads that
directory, whichever process opens the volume.

Finder search needs no configuration. In a build with Spotlight support,
the default *cnid* **spotlight backend** searches each volume's CNID
database, on *mysql* or *sqlite* alike. A private volume always uses it,
because the *localsearch* index is readable by every local account. Shared
volumes can use *localsearch* instead.

A private volume takes its **vol dbpath** from the volume's section only.
Set one when the account cannot write the volume root. Use a path the
account can create or already owns, for this volume alone.

The account cannot be root, and a volume section names an account, never
`$u`. An empty value leaves the volume shared. A server with **force user**
skips private volume sections and shares the homes.

To share the homes, set **private =** with no value in **[Homes]**.

For private homes, a **[Homes]** **vol dbpath** applies only when it
contains `$u`. As root, create each owner's directory beforehand, mode 0700
and owned by that owner. Put the directories in a parent that the owners
can search and only root can write.

If a private volume does not open, the log names the fix. The **private**
entry in [afp.conf](afp.conf.5.html) summarizes the option.

### Backup Volumes

Netatalk provides remote backup functionality for macOS Time Machine over AFP.
To make a volume a Time Machine target,
set the volume option **time machine = yes**.

When used together with Zeroconf,
the backup volume will be automatically advertised via Bonjour when the server is running,
allowing macOS clients to discover and select it as a Time Machine backup destination.

Note that Netatalk will advertise the volume to Time Machine clients only if
the volume path is static and does *not* contain for instance a `$u` variable
that expands to the logged-in user's name.

#### Sparsebundle storage and size accounting

With **vol size limit** set, Netatalk estimates the used space of a Time
Machine volume by scanning the sparsebundles in its root: the entries whose
names end in *.sparsebundle*. Each sparsebundle contains an *Info.plist*
with a `band-size` value and a *bands/* directory.
For each bundle with band entries, the server multiplies the band size by one
less than the number of entries in *bands/*; an empty *bands/* adds no usage.
The estimate is cached for 60 seconds, with bytes appended through AFP added
to the cached value until the next scan.

Only sparsebundles contribute to this estimate. Other files on the volume
do not count against **vol size limit**, so keep the volume dedicated to Time
Machine backups.

The afpd fork for each connected user reads each sparsebundle with that user's
permissions. If a bundle cannot be counted, including if the connected user
doesn't have permission to read it, Netatalk reports zero free space for the volume
instead of guessing its usage. This applies to each user separately: a user who
can read every bundle still sees the real free space, so only some client may show
a full disk.

On a shared backup volume, every user of the volume needs:

- read and search access to each sparsebundle directory
- read access to each *Info.plist*
- read access to each *bands/* directory

You can grant this with ACLs, or with a group that all the users belong to.
To use a group:

1. Give the volume root to the group and set its setgid bit, so that new
   sparsebundles belong to the same group. Set the sticky bit too, so that
   users cannot rename or replace each other's sparsebundles. The sticky bit
   does not restrict the owner of the volume root, so make that root.
2. Set **directory perm = 0750** for the volume. Netatalk adds these bits when
   a Mac sets a folder's permissions, including folders in sparsebundles that
   Time Machine creates later. Make sure **umask** does not remove them.
   The option does not apply to files, so after a Mac's first backup, check
   that the group can read the new *Info.plist*.
3. Change each existing sparsebundle once, as the user who owns it.

For a group named *tmusers* and a volume in */srv/tm*, run step 1 as root:

    chown root:tmusers /srv/tm
    chmod g+rwxs,+t /srv/tm

Do not run step 3 as root. Root would follow a symlink that a user placed in
the volume, and change the permissions of a file outside it. For a
sparsebundle owned by the user *alice*, who is a member of *tmusers*:

    sudo -u alice sh -c 'cd /srv/tm/alice.sparsebundle &&
        chgrp tmusers . Info.plist bands &&
        chmod g+rxs . &&
        chmod g+r Info.plist bands'

Read access to *bands/* is enough to count it. However,
**directory perm = 0750** also grants search access there, which lets group
members open the band files of other users wherever the files' own permissions
allow. These files hold the backup data, so turn on backup encryption in Time
Machine if users must not read each other's backups.

### Symlinks

By default, symlinks are not followed on the server side but are instead passed to the client for
resolution, resulting in links that point somewhere inside the client's filesystem view.
This is the same behaviour as the historical Mac OS X AFP server.

Server-side symlink following can be enabled per volume with **follow symlinks = yes**.
When enabled, symlink targets created via AFP are validated: absolute paths, paths containing
**..** components, targets that resolve outside the volume root, and targets on a different
filesystem device are rejected.
Note that pre-existing symlinks created outside of AFP are not subject to this validation.

Be aware that enabling server-side symlink following can lead to security issues if not used carefully.

## Interoperability with Other Network File Systems

Netatalk and Samba can share the same volume and store Extended Attribute metadata
in a mutually compatible format,
enabling access via AFP or SMB.

> ***WARNING:*** The **ea = samba** and **ea = sys** (Netatalk default)
> metadata formats are **not** compatible,
> and there is currently no automated way to convert between them.
> If you have an existing Netatalk volume using the default settings and want to add Samba sharing,
> the recommended migration path is to copy files from one volume to another using an AFP client.

### Locking

AFP and SMB clients only respect each other's locks when both servers place
real POSIX byte-range locks on the shared files. Two settings make that happen:

- Netatalk's **strict locking** takes a POSIX
  read lock for every AFP read and a write lock for every AFP write, making
  AFP file access conflict with Samba's locks and vice versa. It is off by
  default; setting **multi protocol = yes** on any volume changes the default
  to on globally (an explicit *strict locking* setting still wins, with a
  logged warning).
- Samba's own **strict locking** option is the same concept on the SMB side.
  Set *strict locking = yes* in smb.conf: the default *Auto* skips the check
  for files under an SMB lease. Samba's *posix locking* must stay at its
  default *yes*, otherwise neither server sees the other's locks at all.

Samba's **fruit:locking = netatalk** module option (off by default in Samba)
additionally maps SMB open and deny modes onto the same on-disk convention
Netatalk uses for AFP deny modes, so conflicting opens are refused across
protocols and a file with open AFP forks is protected from deletion over SMB
when deny modes are in effect.

SMB client-side caching (oplocks and leases) is not aware of AFP activity:
with Samba's defaults, an SMB client may cache stale data and overwrite
AFP-side changes. On a volume shared by both servers, disable it in smb.conf
(*oplocks = no*, *level2 oplocks = no*, *smb2 leases = no*) or, on Linux,
set *kernel oplocks = yes* instead (real kernel leases that Netatalk's file
access breaks; this disables SMB2 leases and durable handles).

> ***WARNING:*** Do not export a Time Machine share over both protocols.
> Samba's *fruit:time machine = yes* preset disables *posix locking* and
> kernel oplocks, removing every cross-protocol safety described here.
> Time Machine shares should be served by one protocol only.

### Settings side by side

Each row pairs the afp.conf and smb.conf settings that serve the same purpose.
An empty cell means that side needs no setting for that row — either the
behavior is built in, or the other server needs several settings to match one
setting on this side. Settings marked *default* are listed so you know not to
change them.

| Netatalk (afp.conf)                  | Samba (smb.conf)                     | What it does |
| ------------------------------------ | ------------------------------------ | ------------ |
| **ea = samba**                       | **vfs objects = catia fruit streams_xattr** | Apple metadata (Finder info, resource forks) stored in a format both servers read and write. |
|                                      | **fruit:metadata = netatalk** *(Samba default)* | Finder metadata in the same extended attribute Netatalk uses. |
|                                      | **fruit:resource = file** *(Samba default)* | Resource forks in the same *._* AppleDouble files Netatalk uses. |
|                                      | **fruit:encoding = native**          | Same on-disk names for characters that are illegal on Windows. |
|                                      | **streams_xattr:prefix = user.**     | An AFP extended attribute and an SMB alternate data stream become the same object. Requires **ea = samba** on the Netatalk side (its trailing-byte format matches). |
|                                      | **streams_xattr:store_stream_type = no** | Second half of the row above — strips the *:$DATA* suffix so the names match. |
| **multi protocol = yes**             | | Declares that Samba modifies the volume too; defaults every Netatalk coherency setting in this table accordingly. |
| **strict locking = yes** *(the default when multi protocol = yes)* | **strict locking = yes** | Every read and write is checked against the other server's byte-range locks. Samba's default *Auto* skips the check for leased files — set *yes* explicitly. |
|                                      | **posix locking = yes** *(Samba default — keep)* | Samba mirrors its locks into the kernel where Netatalk can see them. With this off, no lock crosses between the servers at all. |
| *(built in — always on)*             | **fruit:locking = netatalk**         | AFP and SMB open/deny modes conflict across protocols: a deny-mode open on one side refuses a conflicting open on the other. |
| **dircache validation freq = 1** *(the default when multi protocol = yes)* | | Netatalk notices files that Samba created, renamed, or deleted. |
| *(built in when multi protocol = yes)* | | The volume's resource forks are not cached in afpd memory, so Samba-side changes are always re-read. |
| *(built in when multi protocol = yes)* | | The volume's extended attribute names and values are not cached in afpd memory, so Samba-side changes are always re-read. |
|                                      | **kernel change notify = yes** *(Samba default — keep)* | Samba notices files that Netatalk changed, and notifies SMB clients. |
|                                      | **oplocks = no**                     | SMB clients must not cache file data on a volume Netatalk also serves — a cached write could overwrite an AFP-side change. |
|                                      | **level2 oplocks = no**              | Second half of the row above. |
|                                      | **smb2 leases = no**                 | Third half of the row above. On Linux, **kernel oplocks = yes** may replace all three (real kernel leases that Netatalk's file access breaks). |
| **solaris share reservations = yes** *(default; Solaris/illumos only)* | | F_SHARE reservations — the one deny-mode layer Samba can see on illumos without *fruit:locking*. |
| **umask = 0002**                     | **create mask = 0664**               | New files get the same permissions no matter which protocol created them. |
|                                      | **directory mask = 0775**            | Same, for directories. |
|                                      | **map archive = no**                 | Stops Samba from setting a phantom execute bit on every new file (the DOS archive flag mapped to a mode bit). |

### Caching

When sharing a volume with other processes (Samba, NFS, local applications),
set *multi protocol = yes*, which defaults *dircache validation freq* to **1**
so Netatalk detects external changes on every access.
When Netatalk is the **only** process on the volume (the default posture),
*dircache validation freq* defaults to 100 for maximum performance.

### Netatalk configuration

Set *multi protocol = yes* on volumes Samba also serves. It changes the
defaults of the settings safe concurrent access requires: *strict locking*
defaults to yes, *dircache validation freq* defaults to 1, and the volume is
excluded from the resource-fork data cache and the extended attribute cache.
Explicit settings always win — an explicit value that weakens coherency
is honored and logged with a verbose warning. Pair it with *ea = samba*
to store Extended Attributes in the Samba-compatible format. The example
lists the defaulted settings explicitly anyway, so the intended
configuration is visible at a glance.

    [Global]
        multi protocol = yes
        ea = samba
        umask = 0002
        strict locking = yes            ; the default when multi protocol = yes
        dircache validation freq = 1    ; the default when multi protocol = yes
        solaris share reservations = yes ; already the default (Solaris/illumos only)

    [Homes]
        basedir regex = /home

    [Test Volume]
        path = /export/test1

    [My Time Machine Volume]
        path = /export/timemachine
        time machine = yes
        ; Time Machine over AFP only -- do not also export this path via SMB

### Samba configuration

The Samba **catia**, **fruit**, and **streams_xattr** VFS modules
provide compatibility for Apple SMB clients and interoperability with Netatalk.
Use **hide files** (not **veto files**) to hide Netatalk's invisible files from Windows clients.

    [global]
        ea support = yes
        vfs objects = catia fruit streams_xattr

        fruit:encoding = native
        fruit:locking = netatalk
        streams_xattr:prefix = user.
        streams_xattr:store_stream_type = no

        strict locking = yes
        ; posix locking = yes is the Samba default; do not disable it

        ; no SMB client caching on a volume Netatalk also serves
        oplocks = no
        level2 oplocks = no
        smb2 leases = no

        ; same permissions from both protocols
        create mask = 0664
        directory mask = 0775
        map archive = no

        hide files = /.DS_Store/Network Trash Folder/TheFindByContentFolder/TheVolumeSettingsFolder/Temporary Items/.TemporaryItems/.VolumeIcon.icns/Icon?/.FBCIndex/.FBCLockFolder/

        read only = no

    [homes]

    [Test Volume]
        path = /export/test1
