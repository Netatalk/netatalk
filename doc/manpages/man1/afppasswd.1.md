# Name

afppasswd — AFP password maintenance utility

# Synopsis

**afppasswd** [-cmn] [-a *username* | -d *username*] [-p *directory*] [-u *minimum uid*] [-w *password*]

**afppasswd** [-c -p *directory*] [-f] [-w *password*]

# Description

**afppasswd** creates and maintains the credential directory used by the SRP
("Secure Remote Password") UAM. It stores per-user salts and verifiers in
separate per-user files under the SRP verifier directory (default
*afppasswd.srp* under the netatalk configuration directory).

There are two invocation styles:

- *As root*, **afppasswd** manages credentials for any system user.
  The user is named with **-a** *username* (which both adds new entries
  and updates existing ones) or **-d** *username* (which disables SRP for that
  user), or the credential store is initialized at once with **-c**.
- *As a regular user*, **afppasswd** takes no positional arguments and
  changes the calling user's own SRP password. The caller may use **-p** to
  select the verifier directory. A regular user can also use **-c** with
  **-p** to create a private verifier directory containing only their own
  account, for use with **netatalk --single-user**.

The named user must already exist as a local system user.

When upgrading from the flat-file layout, stop **afpd** and run
**afppasswd -m** as root. The migration validates every record and local user,
builds and synchronizes a temporary verifier directory, retains the flat file
as *afppasswd.srp.legacy* (or a numbered sibling if that name exists), and only
then installs the completed directory. Salts and verifiers are copied without
cryptographic conversion, so users keep their existing SRP passwords. Use
**-p** with **-m** when migrating a store at a non-default path.

Migration rejects malformed records, duplicate users, numeric-uid collisions,
unknown local users, unsafe source metadata, an existing verifier directory,
a partial migration sibling, and a source that changes during the operation.
Before publication, failures remove the temporary directory and leave the
source untouched. Publication failures trigger an automatic rollback; if
rollback itself cannot complete, **afppasswd** reports the exact backup name
containing the original. Do not start **afpd** until that condition has been
resolved.

For manual recovery, keep **afpd** stopped, move any incomplete verifier
directory at the configured path aside, and move the reported *.legacy*
backup back to the configured path. After verifying that the restored object
is a root-owned flat file inaccessible to group and other, retry
**afppasswd -m**. If the automatic migration cannot be used, the
password-reset fallback is to move the flat file aside, run **afppasswd -c**,
and reset each affected password with **afppasswd -a** *username*.

The SRP verifier directory must be root-owned, searchable by users, and not
writable by group or other. Its files are named by numeric uid, have mode
0600, and contain one *username:hex_salt:hex_verifier* record. Disabled
placeholders created by **-c** or preserved by **-m** are root-owned. Root's
**-a** operation transfers ownership to the corresponding user only after
writing and synchronizing a real verifier. User ownership enables SRP login
and lets enrolled users update their own verifier without elevated privileges.
If a restore changes an enrolled verifier's metadata, stop **afpd**, restore
the file's ownership to its local user and its mode to 0600, then restart
**afpd**. For example, to repair alice's verifier in */path/to/verifiers*, run
**chown** *alice* */path/to/verifiers/$(id -u alice)* and **chmod 0600** on
that file as root. Do not change a root-owned disabled placeholder this way;
use **afppasswd -a** *username* to set a password and re-enable it. A verifier
with more than one hard link must be replaced or have its extra links removed.
The private verifier directory of a single-user server is
instead owned by its user; see **-c**.

Once enrolled, users can also replace their verifier directly. The old-password
proof and optional CrackLib password-quality checks in **afppasswd** are
utility checks, not server-enforced password policy. Root can use **-d** to
disable an SRP account: it writes a root-owned disabled placeholder, creating
one when the uid file is absent. Use **-a** to set a new password and re-enable
the account. Disabling does not terminate existing sessions or disable other
UAMs.

The compiled-in default covers packaged installations. For a non-default
installation, pass **-p** the same directory configured by "**srp verifier
path**" in **afp.conf**(5). **afppasswd** does not read *afp.conf* to resolve
this path. The kernel enforces access to an explicitly selected path; a user who
selects another user's credential store simply receives an access error.

# Examples

Administrator initializing the SRP verifier directory and adding a new user:

    example% sudo afppasswd -c
    example% sudo afppasswd -a newuser
    Enter NEW AFP password: (hidden)
    Enter NEW AFP password again: (hidden)
    afppasswd: updated SRP verifier.

Administrator updating an existing user's SRP password:

    example% sudo afppasswd -a someuser

Administrator migrating the default legacy flat SRP file after stopping
**afpd**:

    example% sudo afppasswd -m
    afppasswd: migrated 2 SRP verifiers; original retained as /etc/netatalk/afppasswd.srp.legacy

Local user changing their own SRP password:

    example% afppasswd

Local user creating a private SRP verifier directory for a single-user AFP
server:

    example% afppasswd -c -p ~/.config/netatalk/afppasswd.srp

Administrator managing credentials at a non-default path:

    example% sudo afppasswd -c -p /usr/local/etc/afppasswd.srp
    example% sudo afppasswd -a olduser -p /usr/local/etc/afppasswd.srp
    Enter NEW AFP password: (hidden)
    Enter NEW AFP password again: (hidden)
    afppasswd: updated SRP verifier.

# Options

**-a** *username*

> Add or update the named user. Required when an administrator operates
on a specific user. Non-root invocations always operate on the calling
user and do not accept this option. A successful password set also enables
the user's verifier by transferring file ownership to that user.
Existing SRP verifiers may have any permission mode; permissions are reset to
0600 before processing the verifier. Files must still be owned by the named
user or root and be regular files with exactly one hard link.

**-d** *username*

> As root, disable the named user's SRP credential. The uid verifier is
replaced with a root-owned, mode-0600 disabled placeholder; a missing verifier
is created with that state. This is idempotent and is useful when cleaning up a
reused uid. Use **-a** to set a new password and re-enable the user. This
option accepts only **-p**.
Existing verifiers may have any permission mode; permissions are reset to 0600.
The same ownership and file-type requirements as **-a** apply.

**-c**

> Create and initialize the verifier directory. As root, a root-owned
mode-0600 verifier file for each local system user with a uid at or above
the **-u** threshold is populated with a disabled placeholder.
Passwords must be set individually by root with **-a** before users can log
in over SRP or change their own SRP password. SRP initialization refuses an
existing credential path; migrate a legacy flat file with **-m** or move it
aside before intentionally starting with an empty store.
When run by a regular user, **-c** requires **-p** and instead creates a
mode-0700 verifier directory owned by that user (an existing directory must
already have that ownership and mode) containing only the calling user's own
mode-0600 verifier, then prompts for the initial password or takes it from
**-w**. Use **-f** to replace the caller's existing verifier. The password is
collected (and, when prompted for, confirmed) before the directory or verifier
is created or replaced, so an aborted prompt leaves an existing verifier
intact. This form is intended for **netatalk --single-user** and does not
accept **-a**, **-d**, **-m**, or **-u**.

**-f**

> Accepted only by a regular user's **-c -p** bootstrap, where it replaces
the caller's own existing verifier.

**-m**

> As root, migrate the legacy flat SRP verifier file at the selected path to
the per-uid verifier directory layout without resetting passwords. No option
other than **-p** may be combined with **-m**. **afpd** must remain stopped for
the entire operation.

**-p** *path*

> Override the compiled-in verifier directory.

**-n**

> If cracklib support is built into *netatalk*, this option disables
password strength validation for this invocation.

**-u** *minimum uid*

> The minimum *user id* (uid) that **afppasswd** considers when **-c**
walks the local user database to populate the directory. Defaults to 100.

**-w** *password*

> Use *string* as the password instead of typing it interactively. Use
this option only when absolutely necessary, since the password may
remain in the terminal history in plain text.

# Files

*afppasswd.srp*

> Default SRP verifier directory, located under the netatalk configuration
directory. Each numeric-uid file contains one
*username:hex_salt:hex_verifier* record. Override with **-p**.

*afppasswd.srp.legacy*, *afppasswd.srp.legacy.N*

> Collision-safe backup names used by **-m** for the original flat verifier
file.

# See Also

afpd(8), afp.conf(5)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
