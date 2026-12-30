# Name

afpd — Apple Filing Protocol daemon

# Synopsis

**afpd** [-d] [-u] [-F *configfile*]

**afpd** [-v | -V | -h]

# Description

**afpd** provides an Apple Filing Protocol (AFP) interface to the Unix
file system. It is normally started at boot time by **netatalk**(8).

*afp.conf* is the configuration file used by **afpd** to determine the
behavior and configuration of a file server.

The account **_netatalk** is for the server's own files. A build can name
another, which **afpd -V** shows. **afpd** refuses a login with the account. A
`meson install` run as root creates it, and a package should create it. To
create it by hand, run as root:

    # Linux
    useradd -r -U -M -d /nonexistent -s /usr/sbin/nologin _netatalk
    # Alpine Linux
    adduser -S -D -H -h /nonexistent -s /sbin/nologin _netatalk
    # FreeBSD, DragonFly
    pw useradd _netatalk -d /nonexistent -s /usr/sbin/nologin -w no
    # NetBSD, OpenBSD
    useradd -d /nonexistent -s /sbin/nologin _netatalk
    # illumos, Solaris
    useradd -d /nonexistent -s /usr/bin/false _netatalk

On macOS, choose a number from 450 to 499 that `dscl . -list /Users UniqueID`
does not show, here 499:

    dscl . -create /Users/_netatalk
    dscl . -create /Users/_netatalk NFSHomeDirectory /var/empty
    dscl . -create /Users/_netatalk UserShell /usr/bin/false
    dscl . -create /Users/_netatalk Password '*'
    dscl . -create /Users/_netatalk IsHidden 1
    dscl . -create /Users/_netatalk PrimaryGroupID -2
    dscl . -create /Users/_netatalk UniqueID 499

# Options

**-d**

> Do not disassociate daemon from terminal.

**-v**

> Print version information and exit.

**-V**

> Print verbose information and exit.

**-h**

> Print help and exit.

**-F** *configfile*

> Specifies the configuration file to use when starting the daemon.

**-u**

> Single-user mode: accept authentication only for the UNIX user that started
> **afpd**. Normally set by the **netatalk**(8) controller when it is started
> with **--single-user**, not given by hand. See **netatalk**(8).

# Signals

To shut down a user's **afpd** process it is recommended that
*SIGKILL (-9)* *NOT* be used, except as a last resort, as this may leave
the CNID database in an inconsistent state. The safe way to terminate an
**afpd** is to send it a *SIGTERM (-15)* signal and wait for it to die on
its own.

SIGTERM, SIGQUIT, SIGHUP, and SIGUSR1 requests sent to the parent **afpd**
process affect its sessions, as described below.
The **netatalk** controller can restart an AFP parent that exits; stop the
controller through its service manager or SIGTERM when shutting down the
whole service.
Each session leads a process group of its own, so launchd on macOS, which
ends a stopped service's process group, does not end a session the shutdown
missed. Such a session runs on with parent PID 1, outside the next AFP
parent's **afpstats** list: `pgrep -P 1 -x afpd` lists it, and `kill PID`
ends it. Use `kill -KILL -- -PID` only for one that does not end.

SIGTERM

> Clean exit. Propagates from parent to children.

SIGQUIT

> End sessions and exit when sent to the AFP parent. The parent sends SIGTERM
to its tracked DSI workers. This does not preserve connected sessions for a
restart without downtime.

SIGHUP

> The parent reparses configuration and forwards SIGHUP to workers. A worker
never reads *afp.conf* itself, so changes reach a session only through a
reload or a restart. The worker of an AFP 3 client ends its session once the
client has no file open and has paused, and the client reconnects to a new
worker with the new settings. A sleeping or disconnected session of such a
client with no file open ends too, whatever **sleep time** and **disconnect
time** say. A session whose client does not pause, as can happen with
**client polling**, or keeps a file open, keeps its settings meanwhile. A
Mac OS 9 or AppleTalk client cannot reconnect, so its worker keeps its
settings until it logs out. To end a session at once, send its worker
SIGTERM.
>
> The **netatalk**(8) controller daemon reloads volume definitions and
Zeroconf advertisements, then forwards SIGHUP to the AFP parent.
Configuration reloads are disabled in single-user mode; restart **netatalk**
after changing *afp.conf*.

SIGINT

> Sending a *SIGINT* to a child **afpd** requests a directory-cache dump
and UUID-cache debug messages, then enables *maxdebug* logging:
>
> - Debug log: *afpd.PID.XXXXXX*
> - Directory cache: *dircache.PID*
>
> Temporary paths and the random debug-log suffix are selected at runtime.
UUID-cache messages go through the logging configuration active before the
toggle; they are not a separate dump file. Send this signal to the intended
worker, not the AFP parent or **netatalk** controller.
>
> **Directory cache dump** (see **dircache mode** in **afp.conf(5)**):
>
> - **LRU mode**: Single queue of cached entries
> - **ARC mode**: T1/T2 (cached), B1/B2 (ghost) lists, parameter p, statistics
>
> Sending another *SIGINT* reverts to original log settings.

SIGUSR1

> The **afpd** process will send the message "The server is going down for
maintenance." to its client and shut that session down in 5 minutes. Sent
to the parent, it refuses new logins and forwards the timed-shutdown request
to workers. Sent to a DSI worker, it affects only that session; the parent
and other workers continue. It does not stop the supervising controller.

SIGUSR2

> Send a server message to the AFP client of a child **afpd** process.
When the signal is received, **afpd** looks in the message directory
(default: *LOCALSTATEDIR/netatalk/msg/*; the compiled-in path is
printed by **afpd -V**) for a message file in the following order:
>
> 1. *message.PID* — a file whose name ends with the child process ID
> 2. *message* — a fallback used when no PID-specific file is found
>
> The contents of the file are read and forwarded to the connected AFP
client as a server message.  **afpd** does not delete the file: the
administrator must delete it once the client shows the message.  Until
then every *SIGUSR2* sends it again, and with **veto message** it replaces
the notice of each vetoed name.
This signal must only be sent to a **child** afpd process.  The parent
afpd does not install a SIGUSR2 handler, so sending it there will
terminate the parent process and prevent new connections.
>
> **Example usage:**
>
>     # Find the child afpd PID for the connected user, then:
>     echo "Scheduled maintenance tonight at 22:00" \
>         > LOCALSTATEDIR/netatalk/msg/message.PID
>     kill -USR2 PID
>     # Once the client shows the message, delete the file:
>     rm LOCALSTATEDIR/netatalk/msg/message.PID

# Files

*afp.conf*

> configuration file used by afpd

*extmap.conf*

> file name extension mapping

*afp_signature.conf*

> list of server signatures

*afp_voluuid.conf*

> volume UUID registry used for CNID table identity and Time Machine discovery

*LOCALSTATEDIR/netatalk/msg/message.PID*, *LOCALSTATEDIR/netatalk/msg/message*

> Server message files read on SIGUSR2.  The PID-specific form
(*message.PID*) targets a single connected client; the plain *message*
form is a fallback when no PID-specific file exists.  Both stay until the
administrator deletes them.  The compiled-in directory path is printed by **afpd -V**.

# See Also

netatalk(8), hosts_access(5), afp.conf(5),
afp_signature.conf(5), afp_voluuid.conf(5), extmap.conf(5),
dbd(1)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
