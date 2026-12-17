# Name

dbd — CNID database maintenance utility

# Synopsis

**dbd** [-cfistv] [-F *configfile*] [-u *username*] *volumepath*

**dbd** [-V]

# Description

**dbd** scans all files and directories of an AFP volume and updates the CNID
database when discrepancies are found between the database and the filesystem.
It must be run as root. The argument must resolve to the configured volume
root; a subdirectory is refused. Use **-F** when the volume is defined in a
non-default configuration.

Run maintenance with affected AFP clients disconnected and other writers
stopped. Back up volume metadata and catalog state before resetting or
converting them.

When run with the **-f** parameter, it will completely wipe the existing
volume table in the database and create a new one from scratch, with the
definition that a new volume gets. With the *mysql* backend, the new table
keeps the collation of the old table's names.
This can be used for example to convert a volume from one CNID scheme to another.
With the *sqlite* backend, it also records the volume's configured path in the database.
This recovers a volume whose **path** changed while its **volume name** stayed
the same, which **afpd** otherwise refuses to open because it finds no database
stamp for the new path.

If the database cannot be opened, such as a damaged *sqlite* file, or the
volume root cannot be read, **dbd** reports the error and wipes nothing.
To build a new *sqlite* database from the volume instead, move the damaged
file, with its *-wal*, *-shm* and *-journal* files, out of the way and run
**dbd**.
An interrupted run exits with an error: before the wipe it leaves the table
as it was, and after it the table is incomplete until **dbd -f** runs again.
It can change IDs and invalidate Mac aliases or saved references. It is not
a routine first diagnostic step for contention or a missing volume.
A volume whose **cnid scheme** names a CNID backend this installation does not
have is refused with a message naming the scheme; correct *afp.conf* first.
Run as root on a shared volume, **dbd** prepares the CNID directory as
**afpd** does, and refuses a **vol dbpath** unless every directory on its
path, through any link, is root's and writable by root alone or sticky.
Keep it out of a sticky one, as */var/tmp*.
Its log
line names the first directory that is not, such as a Homebrew prefix,
which a user owns; set **vol dbpath** below directories that only root can
write.

# Options

**-c**

> convert from *AppleDouble v2* to *Extended Attributes* filesystem metadata

**-f**

> Delete and recreate the volume's CNID table. Existing IDs may change;
combine with **-i** when fresh IDs rather than stored AppleDouble hints are
required.

**-F** *configfile*

> location of the *afp.conf* config file

**-i**

> invalidate CNID hints stored in AppleDouble files,
so existing database entries are used instead of stale AD hints,
and update each stored CNID that differs from the database's;
combine with **-f** to assign fresh CNIDs to all files and directories

**-s**

> scan volume: treat the volume as read only and don't perform any
filesystem modifications, except that it still deletes orphaned `._` files
and, under **ea = ad**, EA files whose size does not match their header.
Database opening and CNID reconciliation can
still create or update database state, including records. This is not a
zero-write database dry run. It does not cancel a separately requested
**-c** conversion or **-f** reset. Run as root on a shared volume, **dbd**
first prepares the volume's CNID directory as **afpd** does, with **-s**
too.

**-t**

> show statistics while running

**-u** *username*

> username for use with AFP volumes using user variable $u. With it,
**dbd** skips the **private** volumes of other accounts; without it, it
reaches every private volume. Either way it opens a private volume's state
as the volume's owner

**-v**

> verbose

**-V**

> display version info

# CNID usage

The CNID backends maintain filename-to-ID mappings. If you change a
filename outside **afpd**(8) (shell, samba), the CNID database will not
reflect that change. Netatalk tries to recover from such inconsistencies
as gracefully as possible.

For when you want to operate on a Netatalk volume outside of an AFP client
without sacrificing the integrity of the CNID database,
you can use the **nad**(1) tool which updates the CNID records while
modifying files.

# See also

nad(1), afpd(8)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
