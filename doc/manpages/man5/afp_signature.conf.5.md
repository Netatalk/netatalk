# Name

afp_signature.conf — Configuration file used by afpd to specify server signature

# Description

**afp_signature.conf** is the configuration file used by **afpd** to store
a server signature automatically. The configuration lines are composed
like:

    "host-name" hexa-string

The first field is the host name: the **hostname** option of *afp.conf*,
else the system's host name up to the first period. A name must be quoted
if it contains spaces. The second field is the hexadecimal string of 32
characters for a 16-byte server signature.

All leading spaces and tabs are ignored. Blank lines are ignored. The
lines prefixed with \# are ignored. Any illegal lines are ignored.

The server signature is a unique 16-byte identifier used to prevent
users from logging on to the same server twice. It also seeds the UUID of
every volume without a line in **afp_voluuid.conf**(5). A new signature
gives each such volume a new UUID: the first open under it removes the
volume's CNID table, and Time Machine treats it as a new disk.

Netatalk 2.0 and earlier generated a server signature by using
*gethostid()*. This led to a problem where multiple servers could end up with
the same signature because the hostid is not unique enough.

Current netatalk generates the signature from random numbers and saves
it into afp_signature.conf upon initial startup. For subsequent starts, it is
read from this file.

> ***NOTE:*** This file should not be thoughtlessly edited or copied onto another
server.
>
> To move a server to another host, keep afp_signature.conf with it under
the same host name. Otherwise, first give each volume a line in
afp_voluuid.conf, as the server logs it at startup for each volume without
one, or a **volume uuid** in afp.conf. A removed file, a new host name, or
a new or removed **signature** option gives every volume without a line a
new UUID.
>
> If you want to set the signature intentionally, use the option
"signature =" in afp.conf. In this case, afp_signature.conf is not used.

# Examples

## Example: afp_signature.conf

    # This is a comment.
    "fileserver" 74A0BB94EC8C13988B2E75042347E528

# See also

afpd(8), afp.conf(5), afp_voluuid.conf(5), asip-status(1)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
