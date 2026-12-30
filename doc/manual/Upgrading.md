# Upgrading from prior Netatalk versions

## Upgrading to Netatalk 4.7

Before you start Netatalk 4.7 for the first time:

- Remove **admin group**, **force user**, **force group**, **close vol** and
  **force xattr with sticky bit** from *afp.conf*. **afpd** ignores them with a
  warning, see [Sessions follow Unix permissions](#sessions-follow-unix-permissions).
- If **force user** or **force group** was set, set **valid users** on each
  volume that not every account may see, as more accounts can log in now.
- Check that the files in shared folders let their users read them. A file that
  does not is now hidden from the user, see
  [Sessions follow Unix permissions](#sessions-follow-unix-permissions).
- If Classic Mac OS, Mac OS X before 10.2 or Apple II clients log in with a
  password, or users print with one, check that the UAM folder holds
  *uams_clrtxt.so*. **papd** uses the "UAM search path" that `afpd -V` prints,
  and **afpd** uses it too unless **uam path** is set. If the file is missing,
  see [Insecure UAMs are a build option](#insecure-uams-are-a-build-option).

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

Every **[Homes]** volume is now private to its owner. Most servers need no
change; the exceptions are below. The server rebuilds each home's CNID
database outside its central CNID store, by default in a *.AppleDB* directory
inside the home. The home's owner owns that directory. A home's former CNID
directory, or its MySQL table, is no longer read and can be deleted.

Homes on NFS, or on a filesystem or quota unsuited to SQLite, need a
**[Homes]** **vol dbpath** with **$u**. The Private volumes section of the
[Configuration](Configuration.html) chapter has the details. If a home does
not open, its log line names the command that fixes it.

To share a folder that is in a home, move it out of the homes and make it a
volume of its own: **afpd** skips a volume inside a home volume. Then give
its users access, as
[Sessions follow Unix permissions](#sessions-follow-unix-permissions) shows.

Where two accounts have one home in common, only the first to open it can use
it, and the **chown** that the log names only hands it to the other. Give each
account a home of its own, then move the old one out of the homes and share it
in the same way.

### Sessions follow Unix permissions

A session has the rights of the user who logged in, as in a shell:

- **admin group**: its members work with their own rights. Folders they made
  on the server, and the files in those folders, belong to root and may be
  closed to them.
- **force xattr with sticky bit**: on Linux, only the owner of a folder with
  the sticky bit, such as a public drop folder, can change its label, comment
  or icon.
- **set password**: users change only the password of the account they are
  logged in with. A client on Mac OS 9 or earlier that names another account
  gets an error.
- **force user** and **force group**: each user acts as themselves, and logins
  that these options made fail now succeed. Where **force user** named root,
  every user had root's rights and now needs rights of their own. Files and
  folders made under **force user** belong to the account it named.

In a home, `find /home/alice -user root` lists what these options left there;
under **force user**, search for the account it named. Look at each entry
before you give it back with `chown -h alice` and the entry's full path, and
leave alone a file that has more than one link.

To share a folder, put its users in one group made for it, here *projects*,
and give the folder that group and the set-group-ID bit, so that new files
take the group:

    chgrp projects /srv/projects
    chmod 2770 /srv/projects

Then keep the group's access when a Mac sets the permissions of a new file or
folder:

    [Projects]
    path = /srv/projects
    file perm = 0660
    directory perm = 0770

These options add the group's permission bits to a file or folder that a Mac
writes with only its owner's bits set. The owner's bits should always be set;
**0660** and **0770** include them for clients that do not set them correctly.
The options apply each time a Mac changes permissions, also to what is in the
folder already, so keep private files and folders out of this volume.

This needs **unix priv** left on, and no group bits in the volume's **umask**.
What is in the folder already keeps its group and permissions. Change them
where the group is to have access, and keep the folders closed that were
closed on purpose.

**afpd** also no longer reads as root for a user. Where a user lacks read
permission, a session is stricter than a shell:

- **Files**: a file whose permissions refuse the user read stays out of
  folder listings, catalog search and Spotlight, and the user cannot open,
  copy, rename, delete or replace it, see
  [File permissions](Configuration.html#file-permissions). A folder that
  holds only such files looks empty but cannot be deleted, a copy of a
  folder leaves them out, and a new file cannot take the name of one. A file
  set to No Access in the Finder disappears for its owner too. To get it
  back, give its owner read permission in a shell.

  To keep a shared folder's files visible to all who use it, give them read
  permission for the group, as shown above. With **unix priv = no**, new
  files take the folder's own permissions.

  With **ea = ad**, a file whose *.AppleDouble* file the user cannot read
  shows without its type, creator, comment and resource fork. A copy of it
  lacks them or fails, and the file cannot be renamed, moved or deleted. Give
  each *.AppleDouble* file the read permission of the file it belongs to.

  Without **ea = ad**, on Linux and the BSDs, a file cannot be deleted while
  the user cannot read its resource fork file, whose name starts with *._* and
  which has the same owner. Give that file the same read permission too.

  A file whose mode lets the user read and whose ACL does not stays in the
  listing. It cannot be opened or deleted, nor, unless **ea = ad**, renamed or
  moved.
- **Folders**: a folder the user cannot read stays in the listing, but may
  lose its label and custom icon, and Spotlight leaves it out. A folder whose
  metadata the user cannot read cannot be renamed or moved, and the server may
  refuse to delete it even when it is empty. This can apply to a folder
  without read permission for its own owner, to another user's private or drop
  folder and, with **ea = ad**, to a folder whose *.AppleDouble/.Parent* file
  the user cannot read. Give the folder's owner read permission, and *.Parent*
  the permissions the folder has.

  With **unix priv = no**, a file put into a drop folder takes the folder's
  permissions, so with mode 0733 the folder's owner no longer sees it. Give
  the folder mode 2773 and a group for the users who collect the files.

These refusals are there because metadata the user cannot read may hold a lock
that forbids a rename or a delete. To allow the renames, set **ignored
attributes = norename**; the server then ignores every such lock on renames.
On macOS, illumos and Solaris, *nodelete* does the same for the delete of a
folder.

**afpd** no longer writes as root for a user either, which changes two things:

- **Saved documents**: some Mac applications save by exchanging the document
  with a new file. A document saved this way now belongs to the user who saved
  it, as one saved by renaming a new file over it already does. It keeps its
  permissions, its group where that user is a member, and on Linux its POSIX
  ACL.

  If that user is not in the document's group, the document takes the group a
  new file gets there. If that is another group, it has no more access than
  everyone. The former owner and the members of the former group then have the
  access of everyone, or what the ACL gives them by name. So put all who edit
  a document in one group, as shown above.
- **AppleDouble conversion**: with **convert appledouble = yes**, a user's
  session converts only the files and folders that user owns and may write, in
  a folder the user may write. The others show without their type, creator,
  label, comment and resource fork, and a name with *:2e* or *:2f* stays
  encoded, until their owner lists the folder. To convert everything at once,
  the volume's own label and icon included, run **dbd -c** on the volume as
  root.

  Neither converts a version 2 file, in *.AppleDouble*, that belongs to a user
  other than the file's owner and root, or that has more than one link.
  **dbd -c** names each one and says what to do.

### A reload restarts sessions

Edits to *afp.conf* reach sessions only with a reload or a restart. At a
reload, each session of a Mac with AFP 3 (Mac OS X and later) restarts once it
has no file open and its client has paused, and the Mac reconnects with the
new settings. A session of Mac OS 9 and earlier, or of an AppleTalk client,
cannot reconnect and keeps its settings until it logs out. Until then a
session keeps the volumes it had. To cut off a removed volume at once, end
its sessions with `kill` (SIGTERM) on their **afpd** processes.

### Insecure UAMs are a build option

The ClearTxt, Randnum and DHX UAMs are built only with
**-Dwith-insecure-uams=true**. The option is off by default. These need it:

- password logins from Classic Mac OS, including its network boot, from Mac OS
  X before 10.2, and from Apple II clients
- printing with a password through **papd**

With a build that lacks them, a **uam list** that names only these UAMs
accepts no login, and the log names each one that is missing. Add
**uams_dhx2.so** for Mac OS X 10.2 and later, or **uams_srp.so** for 10.7 and
later once **afppasswd** has set up its verifiers.

If your distribution's package lacks these modules, ask its packager for the
option, build Netatalk from source, or use the Netatalk container image. Its
**AFP_UAMS** variable replaces the default list, so name every module that your
clients need, including *uams_dhx2.so* and *uams_srp.so* for newer Macs.

In *papd.conf*, the last **am** applies to all printers. If it names only
*uams_clrtxt.so* and the module is missing, every printer with **sp** and
without **ca** refuses all jobs.

A `meson install` over an older version leaves the old modules in place, and
**afpd** and **papd** still load them. Build with the option, or delete them
from the "UAM search path" that `afpd -V` prints, and from the folder that
**uam path** names where it is set: *uams_clrtxt.so*, *uams_passwd.so*,
*uams_pam.so*, *uams_randnum.so*, *uams_dhx.so*, *uams_dhx_passwd.so* and
*uams_dhx_pam.so*.

### Mac Roman currency and euro signs

On Unicode volumes, Netatalk 4.7 decodes Mac Roman byte `0xDB` as the euro
sign (`€`). Earlier Netatalk versions decoded it as the currency sign (`¤`),
so a file named `My€` on a Mac OS 8.5 or 9 client could be stored as `My¤`
on the server. AFP 3.x clients see the Unicode name on disk.

When Netatalk encodes a filename for a Mac Roman AFP 2.x client, both signs
use `0xDB`. Mac OS 8.5 through 9.x display `€`, and earlier versions use
`¤`. Names stored with `¤` get a `#<CNID>` suffix on these clients so
they can coexist with each other.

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

| v3 afp.conf                 | v4 afp.conf      | Change in | Remarks                                                  |
| --------------------------- | ---------------- | --------- | -------------------------------------------------------- |
| admin group                 | -                | 4.7.0     | a session has its login user's rights                    |
| afp read locks              | strict locking   | 4.6.0     | old name is a deprecated synonym that logs a warning     |
| appledouble                 | -                | 4.2.0     | controlled solely by 'ea' now                            |
| close vol                   | -                | 4.7.0     | the option had no effect                                 |
| cnid listen                 | -                | 4.7.0     | dbd CNID backend removed                                 |
| cnid server                 | -                | 4.7.0     | dbd CNID backend removed                                 |
| dircachesize                | dircache size    | 4.5.0     | -                                                        |
| fce ignore names            | fce ignore names | 4.2.0     | comma delineation rather than forward slash delineation  |
| force group                 | -                | 4.7.0     | a session has its login user's rights                    |
| force user                  | -                | 4.7.0     | a session has its login user's rights                    |
| force xattr with sticky bit | -                | 4.7.0     | a session has its login user's rights                    |
| root postexec               | -                | 4.1.0     | use 'postexec' instead                                   |
| root preexec                | -                | 4.1.0     | use 'preexec' instead                                    |
| root preexec close          | -                | 4.1.0     | use 'preexec close' instead                              |
| start dbus                  | -                | 4.1.0     | D-Bus is controlled with 'spotlight'                     |
| start tracker               | -                | 4.1.0     | Tracker/Localsearch is controlled with 'spotlight'       |
| vol dbnest                  | -                | 4.7.0     | dbd CNID backend removed                                 |
| zeroconf name               | server name      | 4.2.0     | now applies to Classic Mac OS clients too                |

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
| -passwdfile        | passwd file     | afppasswd                | afppasswd                | (G)     | -                                    |
| -passwdminlen      | passwd minlen   | -                        | -                        | (G)     | -                                    |
| -tickleval         | tickleval       | 30                       | 30                       | (G)     | -                                    |
| -timeout           | timeout         | 4                        | 4                        | (G)     | -                                    |
| -sleep             | sleep time      | 10                       | 10                       | (G)     | -                                    |
| -dsireadbuf        | dsireadbuf      | 12                       | 12                       | (G)     | -                                    |
| -server_quantum    | server quantum  | 303840                   | 1048576                  | (G)     | -                                    |
| -volnamelen        | volnamelen      | 80                       | 80                       | (G)     | -                                    |
| -setuplog          | log level       | default log_note         | default:note             | (G)     | -                                    |
| -setuplog          | log file        | -                        | -                        | (G)     | -                                    |
| -admingroup        | -               | -                        | -                        | (G)     | removed in 4.7.0                     |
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
| -closevol          | -               | -                        | -                        | (G)     | removed in 4.7.0                     |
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
| -keepsessions      | -               | -                        | -                        | -       | obsolete                             |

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
