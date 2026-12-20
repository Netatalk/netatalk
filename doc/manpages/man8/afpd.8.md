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

Each session runs as the connected user, with the sessions' group as a
supplementary group: **_netatalk**, unless the build named another. The
group owns the shared volumes' state, the CNID databases, the desktop
databases and the *xapian* Spotlight index, which only root and the
sessions can open. A `meson install` run as root creates the group; a
package must create it itself. Without it, **afpd** serves no shared volume
and logs each one it skips; create the group as root, then reload:

    groupadd -r _netatalk              # Linux
    addgroup -S _netatalk              # Alpine
    pw groupadd _netatalk              # FreeBSD, DragonFly
    groupadd _netatalk                 # NetBSD, OpenBSD, illumos, Solaris
    dseditgroup -o create -r "Netatalk sessions" _netatalk  # macOS

Add no account to the group: a member reads and rewrites every shared
volume's databases outside **afpd**, the names of files that the volume
hides from that member included.

A user already in as many groups as the system allows, 16 on macOS,
NetBSD, OpenBSD and DragonFly, and by default on illumos and Solaris,
where *ngroups_max* raises it, gets no sessions' group, so no shared
volume opens for that user; the log says so. Take the user out of a group.
The **preexec**, **postexec** and **fce notify script** commands
run without the sessions' group.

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

SIGTERM, SIGQUIT, and SIGUSR1 requests sent to the parent **afpd** process
affect its sessions, as described below.
On a server run as root, a logged-in session runs as a child **afpd** that
keeps root's rights to close the login's PAM session and to start the
session's **preexec**, **postexec** and **fce notify script** commands as
the user, and its own child, which serves the user.
The first's PID names the session: **afpstats** and the parent's log lines
show it, and signals, *message.PID* and **netatalk-diag -p** take it. The
second's own log lines and debug files carry its own PID, which
`pgrep -P PID -x afpd` prints. The first passes SIGHUP, SIGINT,
SIGQUIT, SIGTERM, SIGURG, SIGUSR1 and SIGUSR2 on to the second. A SIGKILL
does not pass: as a last resort, `kill -KILL -- -PID` ends both, as they
share a process group. The second starts as a copy of the first after the
login, so its memory may still hold what the login read as root. A session
of a server run without root, such as a **netatalk \-\-single-user**
server, is one process.
The **netatalk** controller can restart an AFP parent that exits; stop the
controller through its service manager or SIGTERM when shutting down the
whole service.
Each session leads a process group of its own, so launchd on macOS, which
ends a stopped service's process group, does not end a session the shutdown
missed. Such a session runs on with parent PID 1, outside the next AFP
parent's **afpstats** list: `pgrep -P 1 -x afpd` lists it, and
`kill -KILL -- -PID` ends it.

SIGTERM

> Clean exit. Propagates from parent to children.

SIGQUIT

> End sessions and exit when sent to the AFP parent. The parent sends SIGTERM
to its tracked DSI workers. This does not preserve connected sessions for a
restart without downtime.

SIGHUP

> The parent reparses configuration, prepares the shared state of the
volumes, and forwards SIGHUP to workers. A worker never reads *afp.conf*
itself: it ends its session once the client has no file open and has paused,
and an AFP 3 client reconnects to a new worker with the new settings. A
Mac OS 9 or AppleTalk client cannot reconnect, so its worker keeps its
settings until it logs out.
A session that keeps a file open ends after it closes its last one. Changes
to *afp.conf* reach sessions only through a reload. The **netatalk**(8)
controller daemon reloads volume definitions and Zeroconf advertisements,
then forwards SIGHUP to the AFP parent.
Configuration reloads are disabled in single-user mode; restart **netatalk**
after changing *afp.conf*.

SIGINT

> Sending a *SIGINT* to a child **afpd** requests a directory-cache dump
and UUID-cache debug messages, then enables *maxdebug* logging:
>
> - Debug log: *afpd.PID.XXXXXX*
> - Directory cache: *dircache.PID*
>
> PID is that of the process that serves the session, the child of the PID
**afpstats** lists. Temporary paths and the random debug-log suffix are
selected at runtime.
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
> 1. *message.PID* — a file whose name ends with the session's PID, which
>    **afpstats** lists
> 2. *message* — a fallback used when no PID-specific file is found
>
> The contents of the file are read and forwarded to the connected AFP
client as a server message. The child reads the file with the rights of
the connected user at its client's next request, and leaves it in place, so
remove it once the client shows the message: every later SIGUSR2 sends it
again, a later session with the same process ID included, and with **veto
message** it replaces the notice of each vetoed name.
This signal must only be sent to a **child** afpd process.  The parent
afpd does not install a SIGUSR2 handler, so sending it there will
terminate the parent process and prevent new connections.
>
> **Example usage:**
>
>     # PID: the connected user's session, as afpstats lists it
>     echo "Scheduled maintenance tonight at 22:00" \
>         > LOCALSTATEDIR/netatalk/msg/message.PID
>     kill -USR2 PID
>     # once the client shows the message:
>     rm LOCALSTATEDIR/netatalk/msg/message.PID

# Files

*afp.conf*

> configuration file used by afpd

*extmap.conf*

> file name extension mapping

*afp_signature.conf*

> list of server signatures

*afp_voluuid.conf*

> volume UUIDs for CNID table identity and Time Machine discovery, which
afpd reads and never writes

*LOCALSTATEDIR/netatalk/msg/message.PID*, *LOCALSTATEDIR/netatalk/msg/message*

> Server message files read on SIGUSR2.  The PID-specific form
(*message.PID*) targets a single connected client; the plain *message*
form is a fallback when no PID-specific file exists. Both stay until you
remove them. The compiled-in directory path is printed by **afpd -V**.

# See Also

netatalk(8), hosts_access(5), afp.conf(5),
afp_signature.conf(5), afp_voluuid.conf(5), extmap.conf(5),
dbd(1)

# Author

[Contributors to the Netatalk Project](https://netatalk.io/contributors)
