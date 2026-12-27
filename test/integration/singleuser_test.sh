#!/bin/sh
# Single-user mode integration tests.
# Copyright (C) 2026  Andy Lemin (andylemin)
#
# This program is free software; you can redistribute it and/or
# modify it under the terms of the GNU General Public License
# as published by the Free Software Foundation; either version 2
# of the License, or (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# Run as root inside the netatalk testsuite container.
set -e
. /integration/lib.sh

USER1=afpsingle
USER2=afpother
# passwords a cracklib-enabled afppasswd accepts
PASS1=Kw7vTq9zLp2rXm4b
PASS2=Jx3nRd8vPq5tYw7c
for u in $USER1 $USER2; do
    id $u > /dev/null 2>&1 || adduser -D $u
done
HOME1=$(getent passwd $USER1 | cut -d: -f6)
STATE=$HOME1/.local/state/netatalk
CONF=$HOME1/.config/netatalk
STORE=$CONF/afppasswd.srp
SHARE=$HOME1/Files
SHARE2=$HOME1/Backup
LOG1=$HOME1/netatalk.log

trap 'stop_netatalk $USER1' EXIT
stop_netatalk $USER1

su $USER1 -c "mkdir -p -m 700 $CONF $STATE"
su $USER1 -c "mkdir -p $SHARE $SHARE2 $STATE/cnid"
su $USER1 -c "afppasswd -c -f -p $STORE -w $PASS1"
VERIFIER1=$STORE/$(id -u $USER1)
CNID1=$SHARE/.AppleDB
CNID_DIR_DIAG="requires the CNID directory of volume"
STORE_DIAG="requires 'srp verifier path' to be a mode-0700 directory"

# Two volumes: "single-user" is about privileges and accounts, not about how
# many volumes the daemon may serve. Each is private to the serving user, as
# the mode requires, so its CNID state lives inside it; the global vol dbpath
# holds the signature and volume uuid files the server generates. Section
# names are lowercase because that is how iniparser stores them and how the
# served volume name reads.
write_conf() {
    su $USER1 -c "cat > $CONF/afp.conf" << EOF
[Global]
cnid scheme = sqlite
vol dbpath = $STATE/cnid
uam list = uams_srp.so
srp verifier path = $STORE
afp port = 5548
log file = $LOG1
zeroconf = no

[files]
path = $SHARE
private = $USER1

[backup]
path = $SHARE2
private = $USER1
EOF
    su $USER1 -c "chmod 600 $CONF/afp.conf"
}

# True once a start in the background has either bound port $1 or exited.
settled() {
    settled_port=$1
    settled_pid=$2

    if afp_listening "$settled_port"; then
        return 0
    fi

    if kill -0 "$settled_pid" 2> /dev/null; then
        return 1
    fi

    return 0
}

# Start with the current config and report whether afpd is accepting
# connections; stderr lands in /tmp/su_out. Every "must be rejected" assertion
# needs this rather than a grep alone, because a grep-only check passes when
# the diagnostic is printed as a warning and the daemon starts anyway.
try_start() {
    ts_port=${1:-5548}
    su $USER1 -c \
        "netatalk --single-user -P $STATE/netatalk.pid -F $CONF/afp.conf -d" \
        > /tmp/su_out 2>&1 &
    wait_for 10 settled "$ts_port" $! || return 1

    if afp_listening "$ts_port"; then
        return 0
    fi

    return 1
}

start_singleuser() {
    try_start || fail "the single-user daemon failed to start (see /tmp/su_out)"
}

# The owner's own AFP client. $@ = afparg arguments after the credentials.
# lib.sh's afp_can_open cannot be used here: a shell function does not cross
# su, and the owner's probes must run as the owner. The verb is the same one,
# FPEnumerateExt, for the reason lib.sh gives; afp_can_open serves the probes
# that need no identity switch.
owner_afparg() {
    su $USER1 -c \
        "afparg -7 -h 127.0.0.1 -p 5548 -u $USER1 -w $PASS1 -A SRP $*"
}

# --- the state the root service keeps in the system state directory (the
# generated signature, the volume uuids) lives under vol dbpath here, so a
# config without a [Global] vol dbpath has nowhere for it and is refused before
# any volume loads: the system afp_voluuid.conf is never written by this mode.
VOLUUID_CONF=$(afpd_buildinfo afp_voluuid.conf)
[ -n "$VOLUUID_CONF" ] || fail "afpd -V does not report afp_voluuid.conf"
rm -f "$VOLUUID_CONF"
write_conf
su $USER1 -c ": > $LOG1; sed -i '/^vol dbpath =/d' $CONF/afp.conf"
try_start && fail "a config with no vol dbpath was not rejected"
stop_netatalk $USER1
[ ! -s "$VOLUUID_CONF" ] || fail "the system afp_voluuid.conf was written by a single-user server"
grep -q "could not load the configuration" /tmp/su_out \
    || fail "the refusal did not reach stderr"
grep -q "requires a .Global. 'vol dbpath'" $LOG1 \
    || fail "the log does not name the missing vol dbpath"
pass "a config without vol dbpath is rejected before any load side effect"

# --- the clause matrix: each bad config trips exactly its own clause
# $4 names the file the diagnostic must land in: stderr (the default) for the
# controller's clauses, the log for what the parse refuses. The log is
# truncated first, so a line left by an earlier leg cannot satisfy this one.
check_reject() {
    cr_case=$1
    cr_mutation=$2
    cr_diag=$3
    cr_where=${4:-/tmp/su_out}
    write_conf
    su $USER1 -c ": > $LOG1; $cr_mutation"
    try_start && {
        stop_netatalk $USER1
        fail "$cr_case: the daemon started instead of rejecting the config"
    }
    stop_netatalk $USER1
    grep -q "$cr_diag" "$cr_where" \
        || fail "$cr_case: the expected diagnostic is missing"
    pass "$cr_case rejected"
    return 0
}

# --- one volume that cannot load refuses the whole config: the survivor would
# otherwise be served alone, with the skip known only to the log
check_reject "a volume section without a path" \
    ": > $LOG1; sed -i 's|^path = $SHARE2$|paht = $SHARE2|' $CONF/afp.conf" \
    "requires every configured volume to load"
grep -q "section \[backup\] has no 'path'" $LOG1 \
    || fail "the log does not name the section without a path"

check_reject "no uam list at all" \
    "sed -i '/uam list =/d' $CONF/afp.conf" \
    "requires 'uam list = uams_srp.so'"
check_reject "uam list not SRP-only" \
    "sed -i 's/uam list = uams_srp.so/uam list = uams_srp.so uams_dhx2.so/' $CONF/afp.conf" \
    "requires 'uam list = uams_srp.so'"
check_reject "config file not private" \
    "chmod 664 $CONF/afp.conf" \
    "not writable by group or others"
check_reject "config directory not private" \
    "chmod 755 $CONF" \
    "lives in a mode-0700 directory owned by that user"
su $USER1 -c "chmod 700 $CONF"
# the [Global] vol dbpath holds the signature and uuid files, so the parse
# itself refuses one it cannot create or one reached through a symbolic link;
# a volume-level vol dbpath is the controller's per-volume clause
check_reject "[Global] vol dbpath that cannot be created" \
    "sed -i 's|^vol dbpath = .*|vol dbpath = /var/lib/nowhere|' $CONF/afp.conf" \
    "cannot use 'vol dbpath' /var/lib/nowhere" $LOG1
check_reject "[Global] vol dbpath that is a symbolic link" \
    "ln -sfn $STATE/cnid $STATE/link; sed -i 's|^vol dbpath = .*|vol dbpath = $STATE/link|' $CONF/afp.conf" \
    "to be a directory owned by the calling user, not a symbolic link" $LOG1
su $USER1 -c "rm $STATE/link"
check_reject "CNID directory that cannot be created" \
    "printf 'vol dbpath = /var/lib/nowhere/backup\n' >> $CONF/afp.conf" \
    "$CNID_DIR_DIAG"
# a symbolic link or a read-only directory would fail at every mount instead,
# so both are refused here; the link is tried by a volume-level vol dbpath,
# whose trailing slash must not hide it, and as the volume's own .AppleDB
check_reject "CNID directory that is a symbolic link" \
    "ln -sfn $STATE/cnid/files $STATE/cnid/link; printf 'vol dbpath = %s/link/\n' $STATE/cnid >> $CONF/afp.conf" \
    "$CNID_DIR_DIAG"
su $USER1 -c "rm $STATE/cnid/link"
# a final . in a volume-level vol dbpath would fail at every mount too
check_reject "CNID directory named with a final ." \
    "printf 'vol dbpath = %s/.\n' $STATE/cnid >> $CONF/afp.conf" \
    "not a symbolic link or a path ending in"
check_reject "CNID directory named with a final .." \
    "printf 'vol dbpath = %s/..\n' $STATE/cnid >> $CONF/afp.conf" \
    "not a symbolic link or a path ending in"
check_reject "CNID directory inside the volume that is a symbolic link" \
    "ln -sfn $STATE/cnid $SHARE2/.AppleDB" \
    "$CNID_DIR_DIAG"
su $USER1 -c "rm $SHARE2/.AppleDB"
check_reject "CNID directory that exists but is not writable" \
    "mkdir -m 500 $SHARE2/.AppleDB" \
    "$CNID_DIR_DIAG"
su $USER1 -c "rmdir $SHARE2/.AppleDB"
check_reject "CNID directory that exists but is not readable" \
    "mkdir -m 300 $SHARE2/.AppleDB" \
    "$CNID_DIR_DIAG"
su $USER1 -c "rmdir $SHARE2/.AppleDB"
check_reject "a .Homes. section" \
    "printf '\n[Homes]\nbasedir regex = /home\n' >> $CONF/afp.conf" \
    "does not support .Homes. volumes"
check_reject "a .Homes. section without a basedir regex" \
    "printf '\n[Homes]\npath = Public\n' >> $CONF/afp.conf" \
    "does not support .Homes. volumes"
# a volume root that is its own CNID directory would be closed to everyone
# else by the owner-only rule
check_reject "a vol dbpath naming the volume itself" \
    "sed -i 's|^\[backup\]\$|[backup]\nvol dbpath = $SHARE2|' $CONF/afp.conf" \
    "volume 'backup' names itself as its CNID directory"
# a trailing slash must not hide that the path is the volume's
check_reject "a vol dbpath naming the volume itself with a trailing slash" \
    "sed -i 's|^\[backup\]\$|[backup]\nvol dbpath = $SHARE2/|' $CONF/afp.conf" \
    "volume 'backup' names itself as its CNID directory"
# the parse makes the [Global] directory owner-only before any volume loads
SHARE2_MODE=$(stat -c %a "$SHARE2")
check_reject "a [Global] vol dbpath naming a volume's directory" \
    "sed -i 's|^vol dbpath = .*|vol dbpath = $SHARE2|' $CONF/afp.conf" \
    "is the path of volume .backup." $LOG1
[ "$(stat -c %a "$SHARE2")" = "$SHARE2_MODE" ] \
    || fail "the refused [Global] vol dbpath changed the mode of $SHARE2"
check_reject "a volume that is not private" \
    "sed -i '/^private = /d' $CONF/afp.conf" \
    "requires every configured volume to load"
grep -q "single-user mode serves only volumes with 'private' naming the user who started it" $LOG1 \
    || fail "the log does not name the missing 'private'"
check_reject "a volume private to another account" \
    "sed -i 's/^private = .*/private = $USER2/' $CONF/afp.conf" \
    "requires every configured volume to load"
check_reject "a volume the calling user cannot read" \
    "chmod 0 $SHARE2" \
    "cannot access volume"
su $USER1 -c "chmod 755 $SHARE2"

# --- the SRP store is the verifier directory and the caller's file in it: the
# UAM opens both on every login, so a directory others can enter and a file
# others can read are each refused
check_reject "verifier directory not private" \
    "chmod 755 $STORE" \
    "$STORE_DIAG"
su $USER1 -c "chmod 700 $STORE"
check_reject "verifier file not private" \
    "chmod 644 $VERIFIER1" \
    "$STORE_DIAG"
su $USER1 -c "chmod 600 $VERIFIER1"
check_reject "verifier with a second hard link" \
    "ln $VERIFIER1 $STORE/second" \
    "$STORE_DIAG"
su $USER1 -c "rm $STORE/second"
# a trailing slash makes lstat() and an O_NOFOLLOW open follow a final
# symbolic link, so the store's path is judged without it
check_reject "verifier store reached through a symbolic link and a trailing slash" \
    "ln -sfn $STORE $CONF/store-link; sed -i 's|^srp verifier path = .*|srp verifier path = $CONF/store-link/|' $CONF/afp.conf" \
    "$STORE_DIAG"
su $USER1 -c "rm $CONF/store-link"

# --- a verifier the UAM serves is not refused: the file rule is "no group or
# other bits", not one exact mode
write_conf
su $USER1 -c "chmod 400 $VERIFIER1"
try_start || {
    su $USER1 -c "chmod 600 $VERIFIER1"
    fail "a read-only verifier with no group or other bits was refused"
}
stop_netatalk $USER1
su $USER1 -c "chmod 600 $VERIFIER1"
pass "a verifier with owner bits only is accepted"

# --- fixture for the refusal leg below: the store also holds a second
# account's verifier. Root's afppasswd -a requires a root-owned directory and
# a user's afppasswd -c writes only that user's own file, so the second
# verifier is built by $USER2 in a private directory of its own and copied
# into the owner's store with its owner and mode kept.
VER2=/tmp/su_v2
rm -rf $VER2
su $USER2 -c "afppasswd -c -p $VER2 -w $PASS2"
cp -p "$VER2/$(id -u $USER2)" $STORE/
rm -rf $VER2
VERIFIER2=$STORE/$(id -u $USER2)
owned $VERIFIER2 "$USER2 600" \
    || fail "the second verifier lost its owner or mode"
owned $STORE "$USER1 700" \
    || fail "the verifier directory lost its owner or mode"

# --- the documented bootstrap, started and used once: both volumes open as
# the owner
write_conf
start_singleuser
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || fail "single-user login and volume open as the owner failed"
owner_afparg -s backup -f FPEnumerateExt > /dev/null \
    || fail "the second single-user volume could not be opened"
# a process without root cannot change its group list and already has its
# user's, so a login must not try and log the refusal
grep -q "initgroups" $LOG1 \
    && fail "a single-user login tried to set the group list"

# --- the signature and both volume uuids were generated into vol dbpath as
# the owner's files, the way the root service fills its state directory, and
# a restart reads the same ones back rather than generating again
SIG_CONF=$STATE/cnid/afp_signature.conf
UUID_CONF=$STATE/cnid/afp_voluuid.conf
[ -s "$SIG_CONF" ] || fail "no afp_signature.conf was generated under vol dbpath"
[ "$(stat -c %U "$SIG_CONF")" = $USER1 ] || fail "afp_signature.conf is not the owner's"
grep -q '^"files"' "$UUID_CONF" && grep -q '^"backup"' "$UUID_CONF" \
    || fail "afp_voluuid.conf under vol dbpath lacks a volume's uuid"
[ "$(stat -c %U "$UUID_CONF")" = $USER1 ] || fail "afp_voluuid.conf is not the owner's"
# the fixture made the directory with the default umask; the server owns it
# and keeps it, and so the files in it, owner-only
owned $STATE/cnid "$USER1 700" \
    || fail "vol dbpath was left at mode $(stat -c %a $STATE/cnid)"
cp "$SIG_CONF" /tmp/su_sig
cp "$UUID_CONF" /tmp/su_uuid
stop_netatalk $USER1
start_singleuser
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || fail "the volume did not open again after a restart"
cmp -s "$SIG_CONF" /tmp/su_sig || fail "the signature changed across a restart"
cmp -s "$UUID_CONF" /tmp/su_uuid || fail "a volume uuid changed across a restart"
pass "the signature and volume uuids are generated once under vol dbpath and kept"

# --- an afpd started with stdin closed opens its log as descriptor 0, and a
# session keeps that: what it logs still reaches the file
stop_netatalk $USER1
su $USER1 -c ": > $LOG1"
su $USER1 -c "afpd -d -u -F $CONF/afp.conf 0<&-" > /tmp/su_out 2>&1 &
wait_for 10 afp_listening 5548 \
    || fail "afpd did not start with stdin closed (see /tmp/su_out and $LOG1)"
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || fail "a volume of an afpd started with stdin closed did not open"
wait_for 10 grep -q "Login by $USER1" $LOG1 \
    || fail "a session of an afpd started with stdin closed does not log"
pass "a session of an afpd started with stdin closed logs to the file"

# --- a volume hook runs as the serving user: the process has no privilege
# to drop, so afprun() runs the command as what it already is
stop_netatalk $USER1
write_conf
su $USER1 -c "rm -f $HOME1/hook-ran; printf 'preexec = touch %s/hook-ran\npreexec close = yes\n' $HOME1 >> $CONF/afp.conf"
start_singleuser
owner_afparg -s backup -f FPEnumerateExt > /dev/null \
    || fail "a volume with a preexec hook did not open"
[ -e "$HOME1/hook-ran" ] || fail "the preexec hook did not run"
stop_netatalk $USER1
su $USER1 -c "rm -f $HOME1/hook-ran"
write_conf
start_singleuser
pass "a volume preexec hook runs as the serving user"

# --- a connection that opens a DSI session and drops before logging in must
# end its afpd child rather than wait out 'disconnect time'; the bytes are a
# DSIOpenSession request. The child's own last line is the observable, and only
# the listening afpd may remain: an exited child the parent has not reaped yet
# is a zombie, not a survivor, so state Z is not counted. The state comes from
# /proc, because busybox ps cuts the user column to eight characters.
only_afpd_parent() {
    oap_live=0

    for oap_pid in $(pgrep -u $USER1 afpd); do
        oap_state=$(awk '{print $3}' "/proc/$oap_pid/stat" 2> /dev/null)
        [ "$oap_state" = Z ] || oap_live=$((oap_live + 1))
    done

    [ "$oap_live" -le 1 ]
}
wait_for 10 only_afpd_parent \
    || fail "a child of an earlier login is still running"
drop_lines=$(($(wc -l < "$LOG1") + 0))
{
    printf '\000\004\000\001\000\000\000\000\000\000\000\000\000\000\000\000'
    sleep 5
} | timeout 8 nc 127.0.0.1 5548 > /dev/null 2>&1 &
drop_client=$!
# every session leads a session and a process group of its own
child_leads_session() {
    for cls_pid in $(pgrep -u $USER1 afpd); do
        cls_parent=$(awk '$3 != "Z" && $5 == $1 && $6 == $1 {print $4}' \
            "/proc/$cls_pid/stat" 2> /dev/null)

        if pgrep -u $USER1 afpd | grep -qx "$cls_parent"; then
            return 0
        fi
    done

    return 1
}
wait_for 4 child_leads_session \
    || fail "a session does not lead a process group of its own"
wait $drop_client || true
# only lines written after the drop count, as controller_started reads a log
dropped_child_terminated() {
    tail -n +"$((drop_lines + 1))" "$LOG1" \
        | grep -q "Disconnected session terminating"
}
wait_for 10 dropped_child_terminated \
    || {
        grep -iE "dsi_disconnect|afp_alarm|afp_over_dsi" $LOG1 | tail -6 >&2
        fail "the child of a client that dropped before login did not terminate"
    }
wait_for 10 only_afpd_parent \
    || {
        ps -o pid,stat,etime,args | grep "[a]fpd" >&2
        fail "an afpd child survived a client that dropped before login"
    }
pass "a connection dropped before login leaves no child behind"

# --- a second account cannot authenticate: its verifier is a real record (a
# hex salt, not the disabled placeholder) but it is $USER2's mode-0600 file,
# which a daemon running as $USER1 cannot open, so srp_lookup_verifier()
# refuses before any proof is exchanged and login()'s uid check is never
# reached. The refusal is the UAM's own log line naming that uid's file.
grep -q "^$USER2:[0-9A-Fa-f]" $VERIFIER2 \
    || fail "the store has no usable verifier for $USER2"
afp_can_open $USER2 $PASS2 files 5548 \
    && {
        stop_netatalk $USER1
        fail "a second account was served by the single-user daemon"
    }
grep -q "can't open verifier .*/$(id -u $USER2)" $LOG1 \
    || {
        stop_netatalk $USER1
        fail "the second account's verifier was not refused by the uam"
    }
pass "a second account's verifier is unreadable to the single-user daemon and its login is refused"

# --- the CNID state lives inside the volume, owner-only: the directory 0700,
# the database, WAL and SHM files 0600, all the serving user's
owner_only_cnid $CNID1 $USER1 \
    || fail "single-user CNID state inside the volume is not owner-only"
stop_netatalk $USER1
pass "single-user CNID state is owner-only inside the volume"

# --- the serving user's own tools keep that state owner-only: nad reads the
# same afp.conf, so the volume is private to it too
su $USER1 -c "nad -F $CONF/afp.conf ls $SHARE" > /dev/null \
    || fail "nad could not open the single-user volume as its user"
owner_only_cnid $CNID1 $USER1 || fail "nad widened the CNID state"
pass "the serving user's nad keeps the CNID state owner-only"

# --- state the user's nad creates before the server's first start is
# owner-only from the start, and the server opens it
rm -rf $CNID1
su $USER1 -c "nad -F $CONF/afp.conf ls $SHARE" > /dev/null \
    || fail "nad could not create the CNID state as its user"
owner_only_cnid $CNID1 $USER1 \
    || fail "nad did not create owner-only CNID state inside the volume"
start_singleuser
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || {
        stop_netatalk $USER1
        fail "the volume could not be opened over state nad created"
    }
stop_netatalk $USER1
pass "state created by the user's nad is owner-only and served"

# --- state widened while the server is down is owner-only again at its next
# open, by the server itself, which has no root to take
chmod 777 $CNID1
chmod 666 $CNID1/*.sqlite
start_singleuser
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || fail "the volume did not open over widened state"
stop_netatalk $USER1
owner_only_cnid $CNID1 $USER1 \
    || fail "the server did not make widened state owner-only"
pass "widened state is owner-only again at the server's next open"

# --- the global cnid scheme is not read for a private volume: sqlite, and the
# volume creates that state afresh; mysql, for which this container runs no
# server, would fail the open
write_conf
su $USER1 -c "sed -i 's/^cnid scheme = sqlite/cnid scheme = mysql/' $CONF/afp.conf"
rm -rf $CNID1
start_singleuser
owner_afparg -s files -f FPEnumerateExt > /dev/null \
    || fail "the volume did not open with another scheme set"
stop_netatalk $USER1
owner_only_cnid $CNID1 $USER1 || fail "the volume did not open on its own sqlite state"
pass "the global scheme is not read: the volume opens on sqlite"

# --- foreign-owned CNID state is refused at startup with the fix named: the
# backend would refuse it at every mount, so the controller judges ownership
# as well as writability. The directory is left writable so ownership is what
# answers, not the directory open.
chown -R root $CNID1
chmod 0777 $CNID1
write_conf
try_start && {
    stop_netatalk $USER1
    fail "a config whose CNID directory another account owns started"
}
stop_netatalk $USER1
grep -q "$CNID_DIR_DIAG" /tmp/su_out \
    || fail "the startup refusal does not name the CNID directory"
chown -R $USER1 $CNID1
pass "foreign-owned CNID state is refused at startup"

# --- state that changes hands after the start is the backend's to refuse,
# at the mount of that volume only, with the other volume still served
start_singleuser
chown -R root $CNID1
chmod 0777 $CNID1
su $USER1 -c ": > $LOG1"
owner_afparg -s files -f FPEnumerateExt > /dev/null 2>&1 \
    && {
        stop_netatalk $USER1
        fail "a volume with CNID state the owner does not own was opened"
    }
owner_afparg -s backup -f FPEnumerateExt > /dev/null \
    || {
        stop_netatalk $USER1
        fail "the volume with usable state was not served"
    }
stop_netatalk $USER1
grep -q "fix with: chown -R $(id -u $USER1) " $LOG1 \
    || fail "the backend's ownership diagnostic does not name the chown that fixes it"
chown -R $USER1 $CNID1
pass "foreign-owned CNID state refuses the mount of that volume only, naming the fix"

# --- the AFP desktop database sits beside the CNID state, owned by the
# serving user, inside the 0700 directory that keeps it private. An AFP 2
# client would create it through FPOpenDT; afparg drives the same call.
su $USER1 -c ": > $LOG1"
start_singleuser
owner_afparg -s files -f FPOpenDT > /dev/null 2>&1 \
    || {
        stop_netatalk $USER1
        fail "FPOpenDT failed on a single-user volume"
    }
stop_netatalk $USER1
owned $CNID1 "$USER1 700" \
    || fail "the CNID directory is no longer owner-only after the desktop database was created"
[ "$(stat -c %U $CNID1/.AppleDesktop 2> /dev/null)" = "$USER1" ] \
    || fail "the desktop database is not owned by the serving user"
pass "the desktop database is created by the serving user inside the volume"

# --- a relative -F is resolved before afpd is handed it. This start
# daemonizes, because daemonize() is what moves the process to /: with -d the
# controller keeps its working directory and afpd would parse the relative
# path from there whether or not it had been resolved.
cd $CONF
su $USER1 -c "netatalk --single-user -P $STATE/netatalk.pid -F afp.conf" \
    > /tmp/su_out 2>&1 \
    || {
        cd /
        fail "a relative -F was refused (see /tmp/su_out)"
    }
cd /
wait_for 10 afp_listening 5548 \
    || {
        stop_netatalk $USER1
        fail "a relative -F did not start afpd (see /tmp/su_out and $LOG1)"
    }
stop_netatalk $USER1
pass "a relative -F is resolved before afpd is started"

# --- a second start against a running instance is refused by the lock file
# before the configuration is parsed: the second start is given a config that
# fails validation, so only the lock can be what refused it
start_singleuser
su $USER1 -c "sed -i '/uam list =/d' $CONF/afp.conf"
su $USER1 -c "netatalk --single-user -P $STATE/netatalk.pid -F $CONF/afp.conf -d" \
    > /tmp/su_out 2>&1 \
    && {
        stop_netatalk $USER1
        fail "a second start against a running instance was not refused"
    }
stop_netatalk $USER1
grep -qi "lock" /tmp/su_out \
    || fail "the refusal does not name the lock file"
grep -q "requires 'uam list" /tmp/su_out \
    && fail "the second start parsed its config before the lock file refused it"
pass "a start against a running instance is refused by the lock file before its config is parsed"

# --- a privileged port warns but does not stop the daemon. Whether a process
# without root can bind 548 here depends on the runtime's
# net.ipv4.ip_unprivileged_port_start, so the listener is not the observable;
# the controller is: the warning is printed at the end of a validation that
# passed, and the controller goes on to log its startup line, which a
# rejection never reaches.
write_conf
su $USER1 -c ": > $LOG1; sed -i 's/afp port = 5548/afp port = 548/' $CONF/afp.conf"
su $USER1 -c "netatalk --single-user -P $STATE/netatalk.pid -F $CONF/afp.conf -d" \
    > /tmp/su_out 2>&1 &
SU_PID=$!
wait_for 10 grep -q "is below 1024" /tmp/su_out \
    || fail "no warning for a privileged afp port"
wait_for 10 controller_started $LOG1 0 \
    || fail "the controller did not start after the warning (see /tmp/su_out and $LOG1)"
kill -0 $SU_PID 2> /dev/null \
    || fail "a privileged afp port was treated as a rejection"
stop_netatalk $USER1
pass "a privileged afp port warns without rejecting the config"

echo "ALL singleuser tests passed"
