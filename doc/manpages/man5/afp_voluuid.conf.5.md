# Name

afp_voluuid.conf — Configuration file used by afpd to specify UUID for AFP volumes

# Description

**afp_voluuid.conf** is the configuration file used by **afpd** to store
the UUIDs of AFP volumes. The server reads it when it starts or reloads and
never writes it. A volume without a line takes a UUID derived from the
server signature (see **afp_signature.conf**(5)) and the volume name, which
stays the same as long as the signature does. At start, the server logs
each UUID it derives, with the line to add here to keep it. A server that
can neither read its signature from *afp_signature.conf* nor write one
there derives none: such a volume gets no UUID, and its CNID database does
not open. Lines an earlier release added keep their UUIDs. At start, the
server removes group and other write permission from the file, so that
only root can change it.
The configuration lines are composed like:

    "volume-name" uuid-string

The first field is the volume name. Volume names must be quoted if they
contain spaces. The second field is the UUID in its standard form of 36
characters: hexadecimal digits in groups of 8, 4, 4, 4 and 12, joined by
dashes. The UUID may also stand in double quotes. A line whose UUID has
another form names no UUID: the server refuses its volume, and the log
line names this file.

All leading spaces and tabs are ignored. Blank lines are ignored. The
lines prefixed with \# are ignored. Any other illegal lines are ignored.

This UUID is advertised by Zeroconf in order to provide robust
disambiguation of Time Machine volumes.

It is also used by the MySQL and SQLite CNID backends as the name
of the database table storing the CNID information for the volume.

> ***NOTE:*** This file should not be thoughtlessly edited or copied onto another
server.
>
> If you want to set a particular UUID for your volume, use the option
"volume uuid =" in afp.conf. In this case, afp_voluuid.conf is not used.
>
> A new host name gives the server a new signature, unless afp.conf sets
**signature**, and so a new UUID for each volume without a line: Time
Machine then treats the volume as a new disk, and the first open under the
new UUID removes the volume's CNID table. To keep a volume's UUID, add the
line the server logs for it at start, before the host name changes.
>
> The file must be a regular file, and one of another user than root must
have one name. A link at its name leaves
every volume without a **volume uuid** without a UUID, and so without its
CNID database, until a copy of the file takes the link's place.

# Examples

## Example: afp_voluuid.conf with three volumes

    # This is a comment.
    "Backup for John Smith" 1573974F-0ABD-69CC-C40A-8519B681A0E1
    "bob" 39A487F4-55AA-8240-E584-69AA01800FE9
    mary 6331E2D1-446C-B68C-3066-D685AADBE911

# See also

afpd(8), afp.conf(5), afp_signature.conf(5), avahi-daemon(8),
mDNSResponder(8)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
