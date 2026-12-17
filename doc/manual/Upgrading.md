# Upgrading from prior Netatalk versions

## Upgrading to Netatalk 4.7

Before you start Netatalk 4.7 for the first time:

- Make sure the group **_netatalk** exists and has no members.
  `meson install` run as root creates it, and **afpd**(8) shows how to
  create it by hand. Without it, no shared volume opens.
- If you set **vol dbpath** for a shared volume, keep it outside every
  volume, below directories that only root can write. **afpd** refuses a
  volume that holds it, and a database below a directory others may
  write.
- Remove **admin group**, **close vol**, **force xattr with sticky bit**
  and **passwd file** from *afp.conf*, and **uams_randnum.so** from
  **uam list**.

### Berkeley DB (dbd) CNID backend removal

Netatalk 4.7 ships two CNID backends, *sqlite* (always built, the default)
and *mysql*. The *dbd* backend, its **cnid_metad** and **cnid_dbd** daemons
and the **cnid server**, **cnid listen** and **vol dbnest** options are gone;
a volume still set to **cnid scheme = dbd** is served with *sqlite*.

Nothing reads the Berkeley DB files any more; delete them. They live in the
*.AppleDB* folder of each volume's CNID directory (**vol dbpath**, by default
the volume's own subdirectory of *$localstatedir/netatalk/CNID*), or of the
share root where **vol dbnest** was set. A **vol dbnest** volume served by
*sqlite* kept its database in the share root, a *.sqlite* file named after
the volume with *-wal* and *-shm* companions; delete it too.

### CNID database layout

Netatalk 4.7 changes the layout of its CNID databases: a *sqlite* database
gains a name index where the SQLite library can build it, and a *mysql*
table gains folded names, a folder flag and two indexes, which make name
and folder searches fast. Netatalk does not change the layout of an
existing database. Each open of a volume whose database has another layout
logs an ERROR line with the command that rebuilds it, as the
[Search](Search.html) chapter describes; an open that cannot check the
layout logs a WARNING instead. Until the rebuild the volume works as
before, and its searches read more of the database.

### Home volumes are now private

Every **[Homes]** volume is now private to its owner. Nothing needs doing
on upgrade. The server rebuilds each home's CNID database outside its
central CNID store, by default in a *.AppleDB* directory inside the home.
The home's owner owns that directory. A home's former CNID directory, or
its MySQL table, is no longer read and can be deleted.

Shared homes are gone: **afpd** skips **[Homes]** under **force user** or
with **private =** empty, and so a shared volume whose path, name or **vol
dbpath** holds **$u**, **$g**, **$f**, **$c** or **$i**; each login logs a
warning naming the cause. To serve homes, remove **force user** or the empty
**private**; give a volume that names its user a section per user, with
**private** naming that user, or serve those folders through **[Homes]**
and its **path**. Private homes on NFS, or on a filesystem or
quota unsuited to SQLite, need a **[Homes]** **vol dbpath** with **$u**. The Private volumes
section of the [Configuration](Configuration.html) chapter has the
details. If a home does not open, its log line names the command that
fixes it.

### Mac Roman currency and euro signs

On Unicode volumes, Netatalk 4.7 decodes Mac Roman byte `0xDB` as the euro
sign (`€`). Earlier Netatalk versions decoded it as the currency sign (`¤`),
so a file named `My€` on a Mac OS 8.5 or 9 client could be stored as `My¤`
on the server. AFP 3.x clients see the Unicode name on disk.

When Netatalk encodes a filename for a Mac Roman AFP 2.x client, both signs
use `0xDB`. Mac OS 8.5 through 9.x display `€`, and earlier versions use
`¤`. Names stored with `¤` get a `#<CNID>` suffix on these clients so
they can coexist with each other.

### Sessions follow Unix permissions

In Netatalk 4.7, the process that serves each user's session gives up root
for good at login, so it can do only what the user's Unix permissions
allow. A few things are
stricter than in a shell, as
[File permissions](Configuration.html#file-permissions) says:

- A file whose permissions refuse the user read stays out of folder
  listings and search results, catalog search and Spotlight alike, and
  asked for by name it answers "access denied". The user cannot open,
  copy, rename, delete or replace it either, even where the folder's
  permissions would allow that in a shell. This holds for the user's own
  files too: a file its owner sets to No Access in the Finder disappears
  from the owner's view, and only a shell, or a client that names the file,
  gives it a read bit back. A folder that holds such a file cannot be
  deleted, a copy of the folder leaves the file out, and a new file cannot
  take its name.
- A folder the user cannot read stays listed, without its label or custom
  icon, but Spotlight search leaves it out.
- Exchanging two files, as an application's safe save does, leaves each
  name holding the other file's data with that data's owner, so a document
  saved this way becomes the saving user's. Where that user is in the
  document's group, the saved data takes the document's group, permissions
  and POSIX access ACL, so a document shared through a group stays shared;
  otherwise it keeps those of the application's temporary file.
- **admin group**, **close vol** and **force xattr with sticky bit** are
  ignored with a deprecation warning; remove them from *afp.conf*. Members
  of the admin group work with their own rights, so give them access
  through group ownership or ACLs. On Linux, the label, comment and icon of
  a folder with the sticky bit, such as a public drop folder, then come from
  its owner alone.
- **force user** with a user of uid 0, such as root, and **force group**
  with a group of gid 0, such as root, or wheel on BSD and macOS, are
  ignored with a warning, so every user acts as themselves. With **force
  user**, **set password** is off. Each password change runs the password
  rules of the **netatalk** PAM service for the user, as **passwd**(1) does,
  so a password those rules refuse is refused. On macOS that service's
  password line is *pam_permit.so*, which stores no password.
- Edits to *afp.conf* reach sessions only with a reload. Each session of a
  Mac with AFP 3 (Mac OS X and later) then restarts once it has no file
  open and its client has paused, and the Mac reconnects with the new
  settings; a session of Mac OS 9 and earlier, or of an AppleTalk client,
  which cannot reconnect, keeps its settings until it logs out. Until then
  a session keeps the volumes it had, and **close
  vol** no longer applies: to cut off a removed volume at once, end its
  sessions with `kill` (SIGTERM) on their **afpd** processes.
- **preexec**, **postexec** and the **fce notify script** run as the user,
  with the user's groups but without the sessions' group. On Linux and
  FreeBSD, setuid programs such as **sudo** gain them no privileges; on
  illumos and Solaris such a program gains no privilege beyond the basic
  set, but still takes its owner's ids.
- Each logged-in session of a server run as root runs as two **afpd**
  processes. The one the master started keeps root's rights to close the
  login's PAM session at logout and to start those commands as the user;
  its child serves the user. The first's
  PID names the session: **afpstats** and the master's log lines show it,
  and signals, the server message file, FCE events and **netatalk-diag -p**
  take it. The child's own log lines and debug files carry its own PID,
  which `pgrep -P PID -x afpd` prints. The first passes SIGHUP, SIGINT, SIGQUIT,
  SIGTERM, SIGURG, SIGUSR1 and SIGUSR2 on to its child. A SIGKILL does not
  pass: `kill -KILL -- -PID` ends both. A child that its user stops is
  ended.
- Sessions carry a supplementary group, **_netatalk** (the build option
  **with-netatalk-group** names another), which owns the shared volumes'
  state, so that other local users cannot open it. **nad** run by a user
  no longer opens a shared *sqlite* volume: run it as root. Add no account
  to the group: a member reads and rewrites every shared volume's
  databases outside **afpd**. `meson install`
  run as root creates the group; a package must create it, and a systemd
  install ships a *sysusers.d* file for that. Without the group, or with a
  group of gid 0, **afpd**
  skips every shared volume and logs each one: create the group with a gid
  other than 0 (see **afpd**(8)) and reload. A user already in as many groups as the system
  allows (16 on macOS, NetBSD, OpenBSD and DragonFly, and by default on
  illumos and Solaris, where *ngroups_max* raises it) gets no sessions'
  group, and no shared volume opens for that user; the log says so. Take
  the user out of a group. **force group** may not name the sessions'
  group.
- Sessions open a shared volume's CNID database as the user, so every
  directory above it must let all users, or the group **_netatalk**,
  search it.
  **afpd** makes a new **vol dbpath** directory root's and the group's with
  mode 0750, and the SQLite files in it with mode 0660. It refuses a volume
  that holds a shared volume's **vol dbpath**: set every **vol dbpath**
  outside every volume.
  It gives the group
  to an earlier release's directory, mode 1777 with the volume's database
  in it and nothing but its state, and takes other users' access from it,
  unless a file of root's there has a second name, which it names: remove
  that name and leave its other
  names alone. It refuses any other directory others may add files to: a
  sticky one that holds other entries, as */tmp* does (set **vol dbpath**
  to a directory of the volume's own), one without the volume's database
  (if only this volume uses it, move it aside and the master makes it
  again), and one without the sticky bit (`chmod 755` it). An older
  release's Berkeley DB folder, *.AppleDB*, the desktop folder,
  *.AppleDesktop*, and SQLite files beside the database count as the
  volume's state, also with a number appended to their names. It refuses a
  directory that another user owns (set **vol dbpath** to a directory of
  root's). A volume given a new **vol dbpath** starts its CNIDs over,
  unless netatalk is stopped and its *.sqlite*, *-wal*, *-shm* and
  *-journal* files are moved (`mv`, not `cp`) there first. The permissions
  of existing shared databases are tightened to root and **_netatalk**:
  root's files there of mode 0666, as an earlier release left them, or
  0660, of any group and with one link, take the group and mode 0660,
  keeping the volume's CNIDs. It replaces a file a user left there, and refuses a file
  of root's of another mode or with a second name, naming it. For a file
  of one name, `chmod 0660` and `chgrp _netatalk` it to keep the volume's
  CNIDs. Move a file with a second name aside, as the other name may be
  another file, and the master makes the file again. A link
  or another entry of root's there it refuses too: remove it, and the
  master makes the file again, with the volume's CNIDs starting over.
  **afpd** refuses a **vol dbpath**
  unless every directory above it is root's and writable by root alone or
  sticky, along the path as written and through any link, and so do
  **dbd** and **nad** run as root. Keep it below directories only root can
  write, not in a sticky one such as */var/tmp*. On FreeBSD, NetBSD, illumos
  and Solaris, a directory whose ACL goes beyond its mode counts as
  writable by others. On macOS, a directory with any ACL counts as such,
  and on Linux and the BSDs one with a default ACL, which the database
  would take. Remove the ACL entries:
  `setfacl -b` on FreeBSD and NetBSD, `chmod -N` on macOS, `chmod A-` on
  illumos and Solaris, and a default ACL with `setfacl -k`. On an install whose prefix a user owns, such as
  Homebrew's, the default **vol dbpath** fails that test: set **vol
  dbpath** in **[Global]** to a directory below root's, such as
  */var/netatalk/CNID/*, which root creates, and move the volumes' CNID
  directories there.
- A shared volume's desktop database, the *.AppleDesktop* folder in its
  **vol dbpath** directory that holds icons and the application list, is
  root's, with the group and mode 03770, so that every folder made in it
  takes the group. Root's folder that every user may use, or that its own
  group may, takes the group and mode 03770 in place, whatever group it
  had. Other users lose their access to it. A folder that a user owns, such
  as a Netatalk 2 folder that an earlier release moved in from the volume
  root, and one of root's that neither every user nor its group may use,
  get a number appended to their name, and an empty folder takes their
  place. A Netatalk 2 folder still in the volume root stays there unused.
  To keep a folder's contents, stop netatalk, remove the empty folder, give
  the old one back its name, `chown root:_netatalk` it and `chmod 3770` it,
  and start netatalk.
- The server no longer writes *afp_voluuid.conf*. A volume with a line
  there keeps its UUID; a volume without one takes a UUID derived from the
  server signature and its name, which changes with the host name unless
  **signature** is set. A new UUID starts the volume's CNIDs over at its
  first open, and Time Machine takes the volume for a new disk. To pin it,
  add the line that the master logs for the volume at start. A volume
  whose line holds a malformed UUID is
  refused, and the log names the file. The master takes group and other
  write from the file.
- **convert appledouble** converts only the files that the user who lists
  them owns and may write; **dbd -c** run as root converts a shared volume
  in one pass. Both leave a version 2 file of a user other than the data
  file's owner and root, or with a second link, and **dbd -c** names each:
  if it holds the file's own metadata, give it the file's owner, or
  replace one with a second link by a copy, and run **dbd -c** again.
- The server message file stays after delivery until you remove it, and
  while it exists it replaces every **veto message** notice.

### Randnum UAM removal

Netatalk 4.7 no longer ships the Randnum UAM (*Randnum exchange* and
*2-Way Randnum exchange*), and **afppasswd** no longer has its **-r**
mode. Remove **uams_randnum.so** from **uam list**: **afpd** skips it with
a warning. The **passwd file** option is ignored with a warning, and the
*afppasswd* and *afppasswd.key* files it named can be deleted. A
third-party UAM that asks for the option no longer gets it. A third-party
UAM's password change runs with the user's ids, so one that needs root
fails; its logout runs with root's, as its login did.

Clients that used Randnum can log in with DHX2, DHX or SRP where they
support it. Randnum was the strongest login of a Mac whose AppleShare
client is older than 3.8.4 and lacks the DHCAST128 plug-in; such a Mac now
needs **uams_clrtxt.so**, which sends the password unencrypted.

## Upgrading to Netatalk 4.6

Netatalk 4.6 changes how the credential store used by the SRP UAM
is maintained. Review the following steps before starting
the new server if **uams_srp.so** is enabled.

### afppasswd invocation

**afppasswd** again accepts **-p** *path* for a non-default credential store.
In SRP mode, *path* is the verifier directory and must match **srp verifier
path** in *afp.conf*. With **-r**, it is the Randnum password file and must
match **passwd file**. The compiled-in default covers packaged installations.

For example, with a **srp verifier path** setting of */path/to/verifiers*, run:

    sudo afppasswd -p /path/to/verifiers -a alice

Regular users may use **-p** when changing their own SRP verifier. It grants
no additional privilege: filesystem permissions enforce access, so selecting
someone else's store results in an access error.

### SRP verifier migration

SRP no longer uses one shared *afppasswd.srp* flat file. Its configured path
is now a root-owned verifier directory containing one file for each numeric
uid. Each verifier file is mode 0600. Active verifiers are user-owned, allowing
enrolled users to change their own SRP password without giving **afppasswd**
elevated privileges. Disabled placeholders are root-owned and cannot be
enabled by the corresponding local user. Root enrolls a user with
**afppasswd -a** *username*: ownership is transferred to the user only after
a real verifier has been written and synchronized.

If a restore changes an enrolled verifier's ownership or mode, stop **afpd**
and repair that uid-named file as root before restarting it. Restore ownership
to the matching local user and mode 0600; for example, alice's verifier at a
custom path can be repaired with **chown** *alice*
*/path/to/verifiers/$(id -u alice)* followed by **chmod 0600** on that file.
Do not apply this to root-owned disabled placeholders: use
**afppasswd -a** *username* to set a password and re-enable the account. A
verifier with more than one hard link must be replaced or have its additional
links removed.

In *afp.conf*, the new **srp verifier path** option replaces the old
**srp passwd file** option. The old name is still accepted as a deprecated alias,
but its value is now interpreted as a directory and logs a migration warning.

Existing SRP credentials must be migrated before users can log in with their
existing passwords. The migration is performed with **afppasswd -m**.

1. Stop **netatalk** and keep it stopped for the complete migration.

2. If your *afp.conf* explicitly configures the **srp passwd file** path,
   update it to the **srp verifier path** option pointing to the location
   of the existing flat file to be migrated.

3. Run the migration as root. For the standard configuration, use:

       sudo afppasswd -m

   If the verifier path is non-default, pass that directory:

       sudo afppasswd -m -p /path/to/verifiers

   The migration preserves the existing salts and verifiers, so users keep
   their SRP passwords. Active credentials become user-owned; disabled
   placeholders remain root-owned and require root's **afppasswd -a** before
   use. It validates all records and local accounts, creates
   the new directory atomically, and retains the original flat file as
   *afppasswd.srp.legacy* (or a numbered sibling). Do not start **netatalk** if
   migration reports a failure; resolve the reported condition first.

4. Start **netatalk** and test an SRP login. Thereafter, a local user changes that
   user's SRP password simply with **afppasswd**. An administrator uses
   **afppasswd -a** *username* to set or reset a user's SRP credential.

Alternatively, if retaining user passwords is not desired: delete the legacy file,
typically at */etc/netatalk/afppasswd.srp*, and initialize a new store with
**afppasswd -c**. This creates root-owned disabled placeholders; set passwords
individually as root with **afppasswd -a** *username* to enroll users.

After enrollment, users own their verifier and can replace it directly.
The old-password proof and optional CrackLib check in **afppasswd** do not
enforce server-wide password policy. To disable future SRP logins for a user,
run **afppasswd -d** *username* as root. It replaces the uid verifier with a
root-owned disabled placeholder (and creates one if it is absent); use
**afppasswd -a** *username* to set a password and re-enable the account.
Existing sessions and other UAMs are unaffected.

### Randnum hardening

Randnum remains a legacy, weak UAM intended only for old clients. Managing its
*afppasswd* file is now root-only: use **afppasswd -r -a** *username* to reset
or update a Randnum credential.

## Upgrading from Netatalk 3 to Netatalk 4

Upgrading to Netatalk 4 from Netatalk 3 is trivial. Just install the new
version on top of the old one. The primary difference is that Netatalk 4
brings back essential AppleTalk services, configuration files, and tools
that were removed between Netatalk 2 and Netatalk 3.

Notably, the **atalkd** daemon with its **atalkd.conf** configuration file,
and the **papd** daemon with its **papd.conf** configuration file are once
more available.

A handful of options in *afp.conf* have been changed or removed incrementally
throughout the Netatalk v4 release history.
See the table of old and new option names below for details.

| v3 afp.conf                 | v4 afp.conf      | Change in | Remarks                                                     |
| --------------------------- | ---------------- | --------- | ----------------------------------------------------------- |
| admin group                 | -                | 4.7.0     | ignored with a deprecation warning; no session runs as root |
| afp read locks              | strict locking   | 4.6.0     | old name is a deprecated synonym that logs a warning        |
| appledouble                 | -                | 4.2.0     | controlled solely by 'ea' now                               |
| close vol                   | -                | 4.7.0     | ignored with a deprecation warning; no in-place reload      |
| cnid listen                 | -                | 4.7.0     | dbd CNID backend removed                                    |
| cnid server                 | -                | 4.7.0     | dbd CNID backend removed                                    |
| dircachesize                | dircache size    | 4.5.0     | -                                                           |
| fce ignore names            | fce ignore names | 4.2.0     | comma delineation rather than forward slash delineation     |
| force xattr with sticky bit | -                | 4.7.0     | ignored with a deprecation warning; no session runs as root |
| passwd file                 | -                | 4.7.0     | ignored with a deprecation warning; Randnum UAM retired     |
| root postexec               | -                | 4.1.0     | 'postexec' runs as the user, without root                   |
| root preexec                | -                | 4.1.0     | 'preexec' runs as the user, without root                    |
| root preexec close          | -                | 4.1.0     | 'preexec close' applies to the user's 'preexec'             |
| start dbus                  | -                | 4.1.0     | D-Bus is controlled with 'spotlight'                        |
| start tracker               | -                | 4.1.0     | Tracker/Localsearch is controlled with 'spotlight'          |
| vol dbnest                  | -                | 4.7.0     | dbd CNID backend removed                                    |
| zeroconf name               | server name      | 4.2.0     | now applies to Classic Mac OS clients too                   |

### afpstats breaking changes

The **afpstats** tool was introduced as a replacement for the historical **macusers**
script in Netatalk 3.0. In its original shape, the tool communicated with *afpd* over
D-Bus, but as of Netatalk 4.5 it has been rewritten to use a standard Unix socket for
simplicity and portability.

If you upgrade from a previous version, you may need to manually delete the
*netatalk-dbus.conf* file which is usually stored in */usr/share/dbus-1/system.d*.

## Upgrading from Netatalk 2 to Netatalk 4

There are three major changes between Netatalk 2 and Netatalk 4:

1. New configuration files that replaces most of the previous ones:
   *afp.conf* and *extmap.conf*

2. New backend for file metadata which stores metadata in extended attributes
   of the filesystem.

3. The AppleTalk transport layer is disabled by default. If you want to
   use Netatalk with very old Macs, turn it on with the
   **appletalk = yes** option in *afp.conf*. Then start the **atalkd**
   daemon before **netatalk** in order to activate the AppleTalk
   transport layer.

### New configuration

#### afp.conf

- ini style syntax (akin to Samba's smb.conf)

- one to rule them all: configure AFP settings and volumes in one file

- obsoletes *afpd.conf*, *netatalk.conf*, *AppleVolumes.default* and
*afp_ldap.conf*

> ***WARNING:*** Most option names have changed. Read the full manpage
[afp.conf](afp.conf.5.html) for details.

#### extmap.conf

- maps file extensions to Classic Mac OS type/creator

- unlike 2.x, the mappings are disabled by default; uncomment the lines
in the file to enable them

- obsoletes *AppleVolumes.system*

### New metadata backend

New file metadata backend **ea = sys** which stores macOS extended attributes
and Classic Mac OS resource forks in extended attributes of the filesystem.

- default backend (!)

- requires a filesystem with Extended Attributes, fallback is AppleDouble v2
which is enabled with **ea = ad**

- on the fly conversion from AppleDouble v2 to Extended Attributes
when accessed by clients, enabled with **convert appledouble = yes**

- **dbd** can be used to do conversion in one shot

Implementation details:

- stores Mac Metadata (e.g. FinderInfo, AFP Flags, Comment, CNID) in an
Extended Attributed named *org.netatalk.Metadata*

  - Additionally, on macOS hosts running Netatalk 4.1.0 or later,
    FinderInfo is natively stored in the file system and appears as an
    Extended Attribute named *com.apple.FinderInfo*

- stores Mac ResourceFork either in

  - an Extended Attribute named *org.netatalk.ResourceFork* on
    Solaris w. ZFS, or in

  - an extra AppleDouble file named *._file* for a file named *file*,
    or

  - natively stored in the resource fork on macOS hosts as of Netatalk
    4.1.0.

- the format of the .\_ file is exactly as the Mac’s CIFS client expects
it when accessing the same filesystem via a CIFS server (Samba), thus
you can have parallel access from Macs to the same dataset via AFP and
CIFS without the risk of losing data (resources or metadata).
Accessing the same dataset with CIFS from Windows clients will still
break the coupling of *file* and *._file* on non ZFS filesystems
(see above), so for this we still need an enhanced Samba VFS module.

### Other major changes

- New service controller daemon [netatalk](netatalk.8.html) which is
responsible for starting and restarting the AFP daemon. All
bundled start scripts have been updated, make sure to update yours!

- All CNID databases are now stored in a *netatalk/CNID* subdirectory
of your system's state directory path, e.g. */var/lib*,
rather than in the individual shared volume directories

- Netatalk 2.x volume options **usedots** and **upriv** now enabled by
default

- Removed SLP and AFP proxy support

### Upgrading procedure

1. Stop Netatalk 2.x

2. Install Netatalk 4

3. Manually recreate configurations in *afp.conf* and *extmap.conf*

4. Update your Netatalk init script to start **netatalk** instead of
   **afpd** and **cnid_metad**, or replace it with the appropriate stock
   init script for your system.

5. Move *afp_voluuid.conf* and *afp_signature.conf* to the localstate
   directory (default *$prefix/var/netatalk/*), you can use **afpd -v**
   in order to find the correct path

6. Start Netatalk 4

### Old and new configuration file names

| Old File Name        | New File Name      | Remarks                       |
|----------------------|--------------------|-------------------------------|
| -                    | afp.conf           | new ini-style format          |
| afp_signature.conf   | afp_signature.conf | moved to $localstatedir       |
| afp_voluuid.conf     | afp_voluuid.conf   | moved to $localstatedir       |
| netatalk.conf        | -                  | obsolete                      |
| afpd.conf            | -                  | merged into afp.conf          |
| afp_ldap.conf        | -                  | merged into afp.conf          |
| AppleVolumes.default | -                  | merged into afp.conf          |
| AppleVolumes.system  | extmap.conf        | introduced in netatalk 3.0.2  |
| ~/.AppleVolumes      | -                  | obsolete                      |

### Old and new option names

Mappings from netatalk.conf (Debian: */etc/default/netatalk*) to afp.conf or
to the means of invocation

| Old netatalk.conf  | New afp.conf    | Old Default Value        | New Default Value        | Section | Remarks                       |
|--------------------|-----------------|--------------------------|--------------------------|---------|-------------------------------|
| ATALK_NAME         | hostname        | -                        | -                        | (G)     | use gethostname() by default  |
| ATALK_UNIX_CHARSET | unix charset    | LOCALE                   | UTF8                     | (G)     | -                             |
| ATALK_MAC_CHARSET  | mac charset     | MAC_ROMAN                | MAC_ROMAN                | (G)/(V) | -                             |
| CNID_METAD_RUN     | -               | yes                      | -                        | -       | cnid_metad removed in 4.7.0   |
| AFPD_RUN           | -               | yes                      | -                        | -       | controlled by netatalk(8)     |
| AFPD_MAX_CLIENTS   | max connections | 20                       | 200                      | (G)     | -                             |
| AFPD_UAMLIST       | uam list        | uams_dhx.so,uams_dhx2.so | uams_dhx2.so             | (G)     | -                             |
| AFPD_GUEST         | guest account   | nobody                   | nobody                   | (G)     | -                             |
| CNID_CONFIG        | log level       | log_note                 | cnid:note                | (G)     | -                             |
| CNID_CONFIG        | log file        | -                        | -                        | (G)     | -                             |
| ATALKD_RUN         | -               | no                       | -                        | -       | controlled by the init system |
| PAPD_RUN           | -               | no                       | -                        | -       | controlled by the init system |
| TIMELORD_RUN       | -               | no                       | -                        | -       | controlled by the init system |
| A2BOOT_RUN         | -               | no                       | -                        | -       | controlled by the init system |
| ATALK_BGROUND      | -               | no                       | -                        | -       | obsolete                      |
| ATALK_ZONE         | ddp zone        | -                        | -                        | (G)     | introduced in 4.0.0           |

Mappings from afpd.conf to afp.conf

| Old afpd.conf      | New afp.conf    | Old Default Value        | New Default Value        | Section | Remarks                              |
|--------------------|-----------------|--------------------------|--------------------------|---------|--------------------------------------|
| - or "server name" | server name     | -                        | -                        | (G)     | new in 4.2.0; default is *hostname*    |
| -uamlist           | uam list        | uams_dhx.so,uams_dhx2.so | uams_dhx2.so             | (G)     | -                                    |
| -nozeroconf        | zeroconf        | -                        | yes (if supported)       | (G)     | -                                    |
| -advertise_ssh     | advertise ssh   | -                        | no                       | (G)     | -                                    |
| -[no]savepassword  | save password   | -savepassword            | yes                      | (G)     | -                                    |
| -[no]setpassword   | set password    | -nosetpassword           | no                       | (G)     | -                                    |
| -client_polling    | client polling  | -                        | no                       | (G)     | -                                    |
| -hostname          | hostname        | -                        | -                        | (G)     | use gethostname() by default         |
| -loginmesg         | login message   | -                        | -                        | (G)/(V) | -                                    |
| -guestname         | guest account   | nobody                   | nobody                   | (G)     | -                                    |
| -passwdfile        | -               | afppasswd                | -                        | (G)     | ignored in 4.7.0                     |
| -passwdminlen      | passwd minlen   | -                        | -                        | (G)     | -                                    |
| -tickleval         | tickleval       | 30                       | 30                       | (G)     | -                                    |
| -timeout           | timeout         | 4                        | 4                        | (G)     | -                                    |
| -sleep             | sleep time      | 10                       | 10                       | (G)     | -                                    |
| -dsireadbuf        | dsireadbuf      | 12                       | 12                       | (G)     | -                                    |
| -server_quantum    | server quantum  | 303840                   | 1048576                  | (G)     | -                                    |
| -volnamelen        | volnamelen      | 80                       | 80                       | (G)     | -                                    |
| -setuplog          | log level       | default log_note         | default:note             | (G)     | -                                    |
| -setuplog          | log file        | -                        | -                        | (G)     | -                                    |
| -admingroup        | -               | -                        | -                        | (G)     | ignored in 4.7.0                     |
| -k5service         | k5 service      | -                        | -                        | (G)     | -                                    |
| -k5realm           | k5 realm        | -                        | -                        | (G)     | -                                    |
| -k5keytab          | k5 keytab       | -                        | -                        | (G)     | -                                    |
| -uampath           | uam path        | etc/netatalk/uams        | lib/netatalk             | (G)     | moved to $libdir                     |
| -ipaddr            | afp listen      | -                        | -                        | (G)     | -                                    |
| -cnidserver        | -               | localhost:4700           | -                        | -       | removed in 4.7.0                     |
| -port              | port            | 548                      | 548                      | (G)     | -                                    |
| -signature         | signature       | auto                     | -                        | (G)     | -                                    |
| -fqdn              | fqdn            | -                        | -                        | (G)     | -                                    |
| -unixcodepage      | unix charset    | LOCALE                   | UTF8                     | (G)     | -                                    |
| -maccodepage       | mac charset     | MAC_ROMAN                | MAC_ROMAN                | (G)/(V) | -                                    |
| -closevol          | -               | -                        | -                        | (G)     | ignored in 4.7.0                     |
| -ntdomain          | nt domain       | -                        | -                        | (G)     | -                                    |
| -ntseparator       | nt separator    | -                        | -                        | (G)     | -                                    |
| -dircachesize      | dircache size   | 8192                     | 65536                    | (G)     | -                                    |
| -tcpsndbuf         | tcpsndbuf       | -                        | -                        | (G)     | OS default                           |
| -tcprcvbuf         | tcprcvbuf       | -                        | -                        | (G)     | OS default                           |
| -fcelistener       | fce listener    | -                        | -                        | (G)     | -                                    |
| -fcecoalesce       | fce coalesce    | -                        | -                        | (G)     | -                                    |
| -fceevents         | fce events      | -                        | -                        | (G)     | -                                    |
| -fceholdfmod       | fce holdfmod    | 60                       | 60                       | (G)     | -                                    |
| -mimicmodel        | mimic model     | -                        | -                        | (G)     | -                                    |
| -adminauthuser     | -               | -                        | -                        | (G)     | removed in 4.5.0                     |
| -noacl2maccess     | map acls        | -                        | rights                   | (G)     | -                                    |
| -[no]tcp           | -               | -tcp                     | -                        | -       | TCP transport layer is always active |
| -[no]ddp           | appletalk       | -ddp                     | no                       | (G)     | introduced in 4.0.0                  |
| -[no]transall      | -               | -transall                | -                        | -       | TCP transport layer is always active |
| -nodebug           | -               | -                        | -                        | -       | obsolete                             |
| -[no]slp           | -               | -noslp                   | -                        | -       | SLP support is obsoleted             |
| -[no]uservolfirst  | -               | -nouservolfirst          | -                        | -       | uservol is obsoleted                 |
| -[no]uservol       | -               | -uservol                 | -                        | -       | uservol is obsoleted                 |
| -proxy             | -               | -                        | -                        | -       | obsolete                             |
| -defaultvol        | -               | AppleVolumes.default     | -                        | -       | afp.conf only                        |
| -systemvol         | -               | AppleVolumes.system      | -                        | -       | extmap.conf only                     |
| -loginmaxfail      | -               | -                        | -                        | -       | obsolete                             |
| -unsetuplog        | -               | -                        | -                        | -       | obsolete                             |
| -authprintdir      | -               | -                        | -                        | -       | CAP style auth is obsoleted          |
| -ddpaddr           | ddp address     | 0.0                      | 0.0                      | (G)     | introduced in 4.0.0                  |
| -[no]icon          | legacy icon     | -noicon                  | -                        | (G)/(V) | introduced in 4.0.2                  |
| -keepsessions      | -               | -                        | -                        | -       | obsolete; Use kill -HUP              |

Mappings from afp_ldap.conf to afp.conf

| Old afp_ldap.conf | New afp.conf     | Old Default Value | New Default Value | Section | Remarks |
|-------------------|------------------|-------------------|-------------------|---------|---------|
| ldap_server       | ldap server      | -                 | -                 | (G)     | -       |
| ldap_auth_method  | ldap auth method | -                 | -                 | (G)     | -       |
| ldap_auth_dn      | ldap auth dn     | -                 | -                 | (G)     | -       |
| ldap_auth_pw      | ldap auth pw     | -                 | -                 | (G)     | -       |
| ldap_userbase     | ldap userbase    | -                 | -                 | (G)     | -       |
| ldap_userscope    | ldap userscope   | -                 | -                 | (G)     | -       |
| ldap_groupbase    | ldap groupbase   | -                 | -                 | (G)     | -       |
| ldap_groupscope   | ldap groupscope  | -                 | -                 | (G)     | -       |
| ldap_uuid_attr    | ldap uuid attr   | -                 | -                 | (G)     | -       |
| ldap_uuid_string  | ldap uuid string | -                 | -                 | (G)     | -       |
| ldap_name_attr    | ldap name attr   | -                 | -                 | (G)     | -       |
| ldap_group_attr   | ldap group attr  | -                 | -                 | (G)     | -       |

Mappings from AppleVolumes.\* to afp.conf

| Old AppleVolumes.\*         | New afp.conf       | Old Default Value     | New Default Value | Section | Remarks                          |
|----------------------------|--------------------|-----------------------|-------------------|---------|----------------------------------|
| (leading-dot lines)        | -                  | -                     | -                 | -       | moved to extmap.conf             |
| :DEFAULT:                  | -                  | options:upriv,usedots | -                 | -       | use *vol preset*                   |
| 1st field ("~")            | -                  | -                     | -                 | -       | use [Homes] section              |
| 1st field ("/path")        | path               | -                     | -                 | (V)     | -                                |
| 2nd field                  | volume name        | -                     | *section name*      | (V)     | introduced in 4.2.0              |
| allow:                     | valid users        | -                     | -                 | (V)     | -                                |
| deny:                      | invalid users      | -                     | -                 | (V)     | -                                |
| rwlist:                    | rwlist             | -                     | -                 | (V)     | -                                |
| rolist:                    | rolist             | -                     | -                 | (V)     | -                                |
| volcharset:                | vol charset        | UTF8                  | *unix charset*      | (G)/(V) | -                                |
| maccharset:                | mac charset        | MAC_ROMAN             | MAC_ROMAN         | (G)/(V) | -                                |
| veto:                      | veto files         | -                     | -                 | (V)     | -                                |
| cnidscheme:                | cnid scheme        | dbd                   | sqlite             | (G)/(V) | -                                 |
| casefold:                  | casefold           | -                     | -                 | (V)     | -                                |
| adouble:                   | -                  | v2                    | -                 | -       | removed in 4.2.0                 |
| cnidserver:                | -                  | localhost:4700        | -                 | -       | removed in 4.7.0                 |
| dbpath:                    | vol dbpath         | (volume directory)    | var/netatalk/CNID | (G)     | moved to $localstatedir          |
| umask:                     | umask              | 0000                  | 0000              | (V)     | -                                |
| dperm:                     | directory perm     | 0000                  | 0000              | (V)     | -                                |
| fperm:                     | file perm          | 0000                  | 0000              | (V)     | -                                |
| password:                  | password           | -                     | -                 | (V)     | -                                |
| root_preexec:              | -                  | -                     | -                 | -       | removed in 4.1.0                 |
| preexec:                   | preexec            | -                     | -                 | (V)     | -                                |
| postexec:                  | postexec           | -                     | -                 | (V)     | -                                |
| allowed_hosts:             | hosts allow        | -                     | -                 | (V)     | -                                |
| denied_hosts:              | hosts deny         | -                     | -                 | (V)     | -                                |
| ea:                        | ea                 | auto                  | *auto detection*    | (V)     | leave empty for auto detection   |
| volsizelimit:              | vol size limit     | -                     | -                 | (V)     | -                                |
| perm:                      | -                  | -                     | -                 | -       | Use *directory perm* and *file perm* |
| forceuid:                  | -                  | -                     | -                 | -       | obsolete                         |
| forcegid:                  | -                  | -                     | -                 | -       | obsolete                         |
| options:ro                 | read only          | -                     | no                | (V)     | -                                |
| options:invisibledots      | invisible dots     | -                     | no                | (V)     | -                                |
| options:nostat             | stat vol           | -                     | yes               | (V)     | -                                |
| options:preexec_close      | preexec close      | -                     | no                | (V)     | -                                |
| options:root_preexec_close | -                  | -                     | -                 | -       | removed in 4.1.0                 |
| options:upriv              | unix priv          | -                     | yes               | (V)     | -                                |
| options:nodev              | cnid dev           | -                     | yes               | (V)     | -                                |
| options:illegalseq         | illegal seq        | -                     | no                | (V)     | -                                |
| options:tm                 | time machine       | -                     | no                | (V)     | -                                |
| options:searchdb           | search db          | -                     | no                | (V)     | -                                |
| options:nonetids           | network ids        | -                     | yes               | (V)     | -                                |
| options:noacls             | acls               | -                     | yes               | (V)     | -                                |
| options:followsymlinks     | follow symlinks    | -                     | no                | (V)     | -                                |
| options:nohex              | -                  | -                     | -                 | -       | auto-convert from ":2f" to ":"   |
| options:usedots            | -                  | -                     | -                 | -       | auto-convert from ":2e" to "."   |
| options:nofileid           | -                  | -                     | -                 | -       | obsolete                         |
| options:prodos             | prodos             | -                     | no                | (V)     | introduced in 4.0.0              |
| options:mswindows          | -                  | -                     | -                 | -       | obsolete                         |
| options:crlf               | -                  | -                     | -                 | -       | obsolete                         |
| options:noadouble          | -                  | -                     | -                 | -       | obsolete                         |
| options:limitsize          | legacy volume size | -                     | no                | (V)     | introduced in 4.0.0              |
| options:dropbox            | -                  | -                     | -                 | -       | obsolete                         |
| options:dropkludge         | -                  | -                     | -                 | -       | obsolete                         |
| options:nocnidcache        | -                  | -                     | -                 | -       | obsolete                         |
| options:caseinsensitive    | -                  | -                     | -                 | -       | obsolete                         |
