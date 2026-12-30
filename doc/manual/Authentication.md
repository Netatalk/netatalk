# Authentication

## AFP authentication basics

Apple chose a flexible model called "User Authentication Methods" (UAMs)
for authentication between AFP clients and servers.
An AFP client connecting to an AFP server first requests the list of UAMs that the server supports,
then chooses the one with the strongest encryption that the client also supports.

Several UAMs have been developed by Apple over the years,
and some by third-party developers.

## UAMs supported by Netatalk

Netatalk provides the following UAMs in its default configuration:

- *SRP* ("Secure Remote Password", RFC 2945: strongest password encryption, resistant to man-in-the-middle attacks)
- *DHX2* (Diffie-Hellman key exchange with 128-bit CAST in CBC mode: strong password encryption)
- *No User Authent* (guest access without authentication)

A Netatalk built with **-Dwith-insecure-uams=true** also provides these, for clients that support nothing better:

- *DHCAST128* (a.k.a. DHX; Diffie-Hellman key exchange with 128-bit CAST: weak password encryption)
- *Randnum exchange*/"*2-Way Randnum exchange*" (56-bit DES password encryption: weak password encryption)
- *Cleartxt Passwrd* (no password encryption)

With Kerberos support enabled at compile time, Netatalk also supports:

- *Client Krb v2*
(Kerberos V, suitable for "Single Sign On" scenarios)

You can configure which UAMs to activate by setting **uam list** in the **Global** section.
**afpd** logs which UAMs it activates and reports any problems in either **netatalk.log**
or syslog at startup.
**asip-status** can also query the available UAMs of AFP servers.

Having a specific UAM available on the server does not automatically mean that a client can use it.
Client-side support is also required.
For older Macintosh clients running Classic Mac OS,
DHCAST128 support has been available since AppleShare client 3.8.x.

On macOS, there are client-side techniques to make the AFP client more verbose,
allowing you to observe the UAM negotiation process.
See this [hint](https://web.archive.org/web/20080312054723/http://article.gmane.org/gmane.network.netatalk.devel/7383/).

## Which UAMs to activate?

UAM protection applies to the authentication exchange. It does not encrypt
subsequent AFP commands or file contents over DSI. Password-exchange
encryption and transport confidentiality are different properties.

The choice depends primarily on your needs and the clients you need to support.
If your network consists exclusively of macOS (Mac OS X) clients,
DHX2 provides strong encryption with PAM (or system password database) integration.

If you want stronger security and don't mind the extra maintenance overhead of a separate verifier store,
then SRP is the best choice.

- Unless you specifically need guest access,
  do not enable "No User Authent" to prevent accidental unauthorized access.
  If you must enable guest access,
  enforce it on a per-volume basis using access controls.

    Note: "No User Authent" is required to use Apple II network boot services
    (**a2boot**) to boot an Apple //e over AFP.

- The "ClearTxt Passwrd" UAM is as bad as it sounds:
  passwords are sent unencrypted over the wire.
  Avoid it on both the server and client side.

    Note: If you want to provide Mac OS 8/9 clients with network boot services,
    you need uams_clrtxt.so since the AFP client integrated into
    the Mac's firmware can only handle this basic form of authentication.

- "Randnum exchange"/"2-Way Randnum exchange" uses only 56-bit DES for encryption,
  so it should also be avoided.
  An additional disadvantage is that passwords are stored separately on the server:
  DES-encrypted and hex-encoded with a required key file.

    However, this is the strongest form of authentication available for
    Macintosh System Software 7.1 or earlier.

- "DHCAST128" ("DHX") is a significant improvement over Randnum,
  but has weak encryption by today's standards.

   This is the strongest form of authentication available for
   Mac OS 8/9 clients.

- "DHX2" is the best choice for most users,
  combining stronger encryption with the convenience of PAM integration.

- "SRP" is the strongest UAM with the strongest password encryption and resistance to man-in-the-middle attacks,
  but it requires administration of a directory of per-user salt/verifier files.
  See the password storage section below for enrollment and ownership rules.

- The Kerberos V ("Client Krb v2")
  UAM enables true single sign-on scenarios using Kerberos tickets.
  The password is not sent over the network.
  Instead, the user's password decrypts a service ticket for the AFP server.
  The service ticket contains an encryption key for the client and some encrypted data
  (which only the AFP server can decrypt).
  The encrypted portion of the service ticket is sent to the server and used to authenticate the user.
  Because of how **afpd** implements service principal detection,
  this authentication method is vulnerable to man-in-the-middle attacks.

For a more detailed overview of the technical implications of the different UAMs,
see Apple's [File Server Security](http://developer.apple.com/library/mac/#documentation/Networking/Conceptual/AFP/AFPSecurity/AFPSecurity.html#//apple_ref/doc/uid/TP40000854-CH232-SW1)
documentation.

## Password storage

Randnum and SRP do not use system passwords directly. They use separate
credential stores managed with **afppasswd**:

- **Randnum** uses the legacy *afppasswd* file. It requires a key file
  alongside the Randnum password file (same path with a `.key` suffix).
  **afppasswd -r -c** creates this key file if it is missing and validates an
  existing one; password updates refuse to proceed unless the key file is
  present and valid. The Randnum UAM logs a startup warning when the key file
  is missing or invalid, but authentication fails until it is fixed. Stored
  passwords are DES-encrypted using that key. Randnum credentials can be reset
  only by root.

  The key file must contain exactly 16 hexadecimal characters, such as
  `0123456789ABCDEF`, with an optional trailing newline. Generate a fresh
  random key for each server instead of reusing this example value.

- **SRP** uses the *afppasswd.srp* directory, with one mode-0600 salt and
  verifier file per numeric uid. Initialize root-owned disabled placeholders
  with **afppasswd -c**, then set each password as root with **afppasswd -a**
  *username*. Setting a real verifier transfers ownership to the user and
  enables SRP login; enrolled users can then update their own verifier without
  an elevated executable. See **afppasswd**(1) for password-policy limits and
  how to disable SRP access.

## Using different authentication backends

Some UAMs support different authentication backends,
namely **uams_clrtxt.so**, **uams_dhx.so**, and **uams_dhx2.so**.
They can use either classic UNIX passwords from */etc/passwd* (*/etc/shadow*)
or PAM if the system supports it.
**uams_clrtxt.so** can be symlinked to either **uams_passwd.so** or **uams_pam.so**,
**uams_dhx.so** to **uams_dhx_passwd.so** or **uams_dhx_pam.so**,
and **uams_dhx2.so** to **uams_dhx2_passwd.so** or **uams_dhx2_pam.so**.

If Netatalk's UAM folder (the one that **uam path** names, or else the "UAM search path" that **afpd -V** prints)
looks like this,
then you are using PAM;
otherwise you are using classic UNIX passwords:

    uams_dhx2.so -> uams_dhx2_pam.so

A build with insecure UAMs also has:

    uams_clrtxt.so -> uams_pam.so
    uams_dhx.so -> uams_dhx_pam.so

The main advantage of PAM is that it integrates Netatalk into centralized authentication scenarios,
such as LDAP, NIS, and similar systems.
Keep in mind that the security of your users' login credentials in such scenarios
also depends on the encryption strength of the UAM in use.

PAM-backed UAMs use the **netatalk** PAM service and the host's account and
session policy.

The LDAP settings under Netatalk's ACL options perform name/UUID lookup;
they do not themselves enable an LDAP password-authentication UAM.
Configure login through the appropriate PAM/NSS infrastructure
and diagnose it separately from [ACL identity mapping](ACL.html).

### Separate AFP passwords with PAM

The **netatalk** PAM service has its own configuration file,
separate from the services used for local login or SSH.
You can use this to give AFP users a password that differs from their system password,
similar to what **smbpasswd** does for Samba.
This is useful when you need to support older clients with weak password encryption
and do not want to expose the system password.
The same AFP password then works for ClearTxt, DHCAST128, and DHX2.

The example below uses the third-party **pam_pwdfile** module on a Linux system.
Create a password file that only root can read,
and add one line per user with the username and a password hash:

    touch /etc/netatalk/afp.passwd
    chmod 600 /etc/netatalk/afp.passwd
    pwhash=$(openssl passwd -6) && sed -i '/^myuser:/d' /etc/netatalk/afp.passwd && printf 'myuser:%s\n' "$pwhash" >> /etc/netatalk/afp.passwd

If the username contains a dot, write the dot as `\.` in the `sed` part only.
Otherwise the line of another user can be deleted too,
because a plain dot matches any character.

If the two passwords you type differ, nothing changes.
Users cannot change these passwords themselves.
To change a user's password, run the last command again.
It replaces the user's line with the new hash.
Never leave a line without a hash in this file, because it accepts any password.

Then change the *auth* and *password* lines in */etc/pam.d/netatalk*,
and leave the *account* and *session* lines as they are:

    auth     required pam_pwdfile.so pwdfile=/etc/netatalk/afp.passwd
    password required pam_deny.so

The *password* line matters when **set password** is *yes*.
**pam_deny.so** refuses password changes from clients, so they never reach the system password.
Keep this line even while **set password** is *no*, in case the setting changes later.

Keep the following in mind:

- The user must still exist as a system user,
  and the *account* line still applies, so expired accounts are rejected.
- Users without an entry in the password file cannot log in with these UAMs.
- Use only ASCII characters in the password, because the UAMs encode other characters differently.
  DHCAST128 is limited to 64 characters, and ClearTxt to 8.
- **papd** uses the same PAM service when it authenticates print users with ClearTxt.
- SRP and Randnum do not use PAM, see [Password storage](#password-storage).

Other PAM modules with their own user database, such as **pam_userdb**, can be used in the same way.

## Netatalk UAM overview table

An overview of the officially supported UAMs on Macs.

| UAM              | No User Auth  | Cleartxt Passwrd | RandNum Exchange | DHCAST128    | DHX2          | Kerberos V       | SRP              |
| ---------------- | ------------- | ---------------- | ---------------- | ------------ | ------------- | ---------------- | ---------------- |
| Password length  | guest access  | max 8 chars      | max 8 chars      | max 64 chars | max 255 chars | Kerberos tickets | max 255 chars    |
| Client support   | built-in into all Mac OS versions | built-in in all Mac OS versions except 10.0; deprecated in 10.7 and later | built-in into almost all Mac OS versions; deprecated in 10.7 and later | built-in since AppleShare client 3.8.4, available as a plug-in for 3.8.3; deprecated in 10.7 and later | built-in since Mac OS X 10.2 | built-in since Mac OS X 10.2 | built-in since Mac OS X 10.7 |
| Encryption       | Enables guest access without authentication between client and server. | Password will be sent in cleartext over the wire. Just as bad as it sounds, therefore avoid at all costs. | 8-byte random numbers are sent over the wire, comparable with DES, 56 bits. Vulnerable to offline dictionary attack. Requires separately stored server-side passwords. | Password will be encrypted with 128 bit CAST, user will be authenticated against the server but not vice versa. Therefore weak against man-in-the-middle attacks. | Password will be encrypted with 128 bit CAST in CBC mode. User will be authenticated against the server but not vice versa. Therefore weak against man-in-the-middle attacks. | Password is not sent over the network. Due to the service principal detection method, this authentication method is vulnerable to man-in-the-middle attacks. | Password is never sent; SRP uses a verifier and mutual proofs (M1/M2) to authenticate both client and server, providing protection against man‑in‑the‑middle attacks. |
| Server support   | uams_guest.so | uams_clrtxt.so   | uams_randnum.so  | uams_dhx.so  | uams_dhx2.so  | uams_gss.so      | uams_srp.so      |
| Password storage | None          | Either system auth or PAM | Separate *afppasswd* file (DES-encrypted) | Either system auth or PAM | Either system auth or PAM | At the Kerberos Key Distribution Center | Per-user files under *afppasswd.srp* |

See the Apple Support knowledge base article on [Connecting to legacy AFP services](https://support.apple.com/en-us/101137)
on how to enable deprecated legacy UAM in macOS.
It is not recommended that you do this in production environments, however,
since this may expose AFP user credentials in network traffic.

Note that a number of open-source and other third-party AFP clients exist.
Refer to their documentation for a list of supported UAMs.

## Save and change passwords

Netatalk can be configured to allow clients to save or change their passwords on the server.
The **save password** option in the **Global** section of *afp.conf* enables this feature,
but the AFP client must also support and honor this flag.

To allow users to change their passwords remotely through the client, set the **set password** option.
This depends on the UAM in use and is not supported by all of them.
Notably, the PAM-based UAMs support this feature, while those based on classic UNIX passwords do not.
The legacy Randnum UAM supports password changes, but the SRP UAM does not.
With **set password** on, a user whose password expired can log in with a PAM-based UAM, but only to change it.
That change works where the **netatalk** PAM service can store the new password.
The main afpd process checks the old password and stores the new one in a short-lived root process.
Users change only the password of the account they are logged in with.
Use only ASCII characters in the new password, because UAMs and clients encode other characters differently.
On macOS the password line of the **netatalk** PAM service is *pam_permit.so*, which stores nothing.
A change with a PAM-based UAM reports success there all the same, but that of an expired password is refused.
On OpenBSD PAM changes no password, and refuses an expired one at the login.
With SSSD, users can change a password only after it has expired.
To allow earlier changes, add the option *allow_chauthtok_by_root*, which SSSD has since version 2.11,
to the **pam_sss.so** password line that the **netatalk** PAM service uses, often in a file that it includes.
