#!/bin/sh
# Xapian Spotlight index storage integration tests.
# Copyright (C) 2026  Daniel Markstedt <daniel@mindani.net>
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
#
# The Xapian indexes live in a directory only root can enter. Sessions read
# the files they index as the connected user and reach the index as root, so
# a local account can neither read an index nor plant anything in it, and an
# index left world-writable by an earlier release is moved aside and rebuilt.
set -e
. /integration/lib.sh

# passwords a cracklib-enabled afppasswd accepts
PASS1=Kw7vTq9zLp2rXm4b
PASS2=Jx3nRd8vPq5tYw7c
LOG=/var/log/afpd.log
CONF=$(netatalk_confdir)/afp.conf
VOL=indexed
VOL_DIR=/srv/indexed
STATE_DIR="$(afpd_buildinfo 'state directory')spotlight"
INDEX_DIR=$STATE_DIR/xapian
NAME_QUERY='kMDItemFSName=="xneedle*"cd'
TEXT_QUERY='kMDItemTextContent=="haystack"cd'
EVENT_QUERY='kMDItemFSName=="xevent*"cd'
ROOT_700='root 700'

case "$(afpd_buildinfo 'Spotlight search backends')" in
    *xapian*) ;;
    *)
        echo "skip: afpd was built without the xapian Spotlight backend"
        exit 0
        ;;
esac

trap 'stop_netatalk ""' EXIT
stop_netatalk ""

for u in alice bob; do
    id $u > /dev/null 2>&1 || adduser -D $u
done

rm -rf "$VOL_DIR" "$STATE_DIR"
mkdir -p "$VOL_DIR" "$(dirname "$CONF")" /var/log
chmod 1777 "$VOL_DIR"
printf 'a haystack of words\n' > "$VOL_DIR/xneedle-alice.txt"
chmod 644 "$VOL_DIR/xneedle-alice.txt"
rm -rf "$(netatalk_confdir)/afppasswd.srp"
afppasswd -c
afppasswd -a alice -w $PASS1 > /dev/null
afppasswd -a bob -w $PASS2 > /dev/null

cat > "$CONF" << EOF
[Global]
uam list = uams_srp.so
log file = $LOG

[$VOL]
path = $VOL_DIR
spotlight = yes
spotlight backend = xapian
EOF

# Run Spotlight query $3 on the volume as user $1 with password $2 and print
# the number of results, or nothing when the client could not run the query.
spotlight_count() {
    afparg -7 -h 127.0.0.1 -p 548 -u "$1" -w "$2" -A SRP -s "$VOL" \
        -f FPSpotlightQuery "$3" 2> /dev/null | sed -n 's/^results: //p'
    return 0
}

# Fail unless query $2 run as alice gives $1 results.
expect_results() {
    er_want=$1
    er_query=$2
    er_got=$(spotlight_count alice $PASS1 "$er_query")
    [ "$er_got" = "$er_want" ] \
        || fail "query $er_query gave '${er_got}' results, not $er_want"
    return 0
}

# Fail when the backend logged a failure since the log was emptied.
no_backend_errors() {
    if grep -E "xapian backend: .*(fail|error)" $LOG; then
        fail "the xapian backend logged a failure"
    fi

    return 0
}

# Restart the server with an empty log.
restart() {
    stop_netatalk ""
    : > $LOG
    start_root_netatalk
    return 0
}

restart

# --- the first query builds the index as root, in directories only root can
# enter, and reads the volume's files as the session
expect_results 1 "$NAME_QUERY"
expect_results 1 "$TEXT_QUERY"
owned "$STATE_DIR" "root 755" || fail "$STATE_DIR is not root's with mode 755"
owned "$INDEX_DIR" "$ROOT_700" || fail "$INDEX_DIR is not root's with mode 700"
[ "$(ls -A "$INDEX_DIR" | wc -l | tr -d " ")" = 1 ] \
    || fail "$INDEX_DIR does not hold exactly one index"
ID=$(ls -A "$INDEX_DIR")
owned "$INDEX_DIR/$ID" "$ROOT_700" \
    || fail "the index directory $ID is not root's with mode 700"
[ -z "$(find "$INDEX_DIR" ! -user root)" ] \
    || fail "an index file does not belong to root"
no_backend_errors
pass "a query builds the index as root in owner-only directories"

# --- a local account can neither read the index nor plant entries next to it
su alice -c "ls $INDEX_DIR" > /dev/null 2>&1 \
    && fail "alice listed the index directory"
su alice -c "mkdir $INDEX_DIR/planted" > /dev/null 2>&1 \
    && fail "alice made a directory in the index directory"
su alice -c "touch $STATE_DIR/planted" > /dev/null 2>&1 \
    && fail "alice made a file in the Spotlight state directory"
pass "a local account can neither read nor plant entries in the index directory"

# --- a file bob writes over AFP reaches the index through the session's
# index events, which write the index as root
afparg -7 -h 127.0.0.1 -p 548 -u bob -w $PASS2 -A SRP -s "$VOL" \
    -f FPWrite xevent-bob.txt "written by bob" > /dev/null 2>&1 \
    || fail "bob could not write xevent-bob.txt"
expect_results 1 "$EVENT_QUERY"
[ -z "$(find "$INDEX_DIR" ! -user root)" ] \
    || fail "an index event left a file that does not belong to root"
no_backend_errors
pass "a session's index events write the index as root"

# --- an index left world-writable by an earlier release, under a 01777
# index directory, is moved aside and rebuilt
stop_netatalk ""
chmod 1777 "$INDEX_DIR"
chown -R alice "$INDEX_DIR/$ID"
chmod -R a+rwX "$INDEX_DIR/$ID"
restart
expect_results 1 "$NAME_QUERY"
expect_results 1 "$EVENT_QUERY"
owned "$INDEX_DIR" "$ROOT_700" || fail "$INDEX_DIR was not made root-only again"
owned "$INDEX_DIR/$ID" "$ROOT_700" || fail "the index $ID was not rebuilt as root's"
ls -d "$INDEX_DIR/$ID"~untrusted-* > /dev/null 2>&1 \
    || fail "the world-writable index was not moved aside"
grep -q "made $INDEX_DIR owner-only, mode 0700" $LOG \
    || fail "making $INDEX_DIR owner-only was not logged"
grep -q "$INDEX_DIR/$ID was not the index owner's alone" $LOG \
    || fail "moving the world-writable index aside was not logged"
no_backend_errors
pass "a world-writable index from an earlier release is moved aside and rebuilt"

# --- a symbolic link in place of the index is moved aside, not followed
stop_netatalk ""
rm -rf "$INDEX_DIR/$ID" "$INDEX_DIR/$ID"~untrusted-*
rm -rf /srv/elsewhere && mkdir /srv/elsewhere
ln -s /srv/elsewhere "$INDEX_DIR/$ID"
restart
expect_results 1 "$NAME_QUERY"
[ -d "$INDEX_DIR/$ID" ] && [ ! -L "$INDEX_DIR/$ID" ] \
    || fail "the link in place of the index was not replaced by a directory"
owned "$INDEX_DIR/$ID" "$ROOT_700" || fail "the index $ID is not root's after a link"
[ -z "$(ls -A /srv/elsewhere)" ] || fail "the index was written through the link"
no_backend_errors
pass "a link in place of the index is moved aside, not followed"

# --- multi-user privacy: bob cannot see alice's mode 0600 file in a 0711
# directory, and alice's unreadable files do not consume bob's result limit
stop_netatalk ""
rm -rf "$INDEX_DIR/$ID"
mkdir -p "$VOL_DIR/traversable" "$VOL_DIR/aliceonly"
chown alice:alice "$VOL_DIR/traversable" "$VOL_DIR/aliceonly"
chmod 711 "$VOL_DIR/traversable"
chmod 700 "$VOL_DIR/aliceonly"
printf 'alice secret\n' > "$VOL_DIR/traversable/privonly-alice.txt"
chown alice:alice "$VOL_DIR/traversable/privonly-alice.txt"
chmod 600 "$VOL_DIR/traversable/privonly-alice.txt"
printf 'ancestorgatedtoken\n' > "$VOL_DIR/aliceonly/world-in-privdir.txt"
chown alice:alice "$VOL_DIR/aliceonly/world-in-privdir.txt"
chmod 644 "$VOL_DIR/aliceonly/world-in-privdir.txt"
restart
expect_results 1 'kMDItemFSName=="privonly-alice*"cd'
bob_priv=$(spotlight_count bob $PASS2 'kMDItemFSName=="privonly-alice*"cd')
[ "$bob_priv" = "0" ] \
    || fail "bob saw alice's 0600 file in a 0711 directory (got '$bob_priv')"
alice_anc=$(spotlight_count alice $PASS1 'kMDItemTextContent=="ancestorgatedtoken"cd')
[ "$alice_anc" = "0" ] \
    || fail "body text inside a 0700 directory was indexed (got '$alice_anc')"
no_backend_errors
pass "effective-ID result filtering and ancestor-dir body gating hold across users"

# --- concurrent first queries from alice and bob race cleanly without errors
stop_netatalk ""
rm -rf "$INDEX_DIR/$ID"
restart
(spotlight_count alice $PASS1 "$NAME_QUERY" > /tmp/xapian_race_alice.out) &
pid_a=$!
(spotlight_count bob $PASS2 "$NAME_QUERY" > /tmp/xapian_race_bob.out) &
pid_b=$!
wait $pid_a
wait $pid_b
[ "$(cat /tmp/xapian_race_alice.out)" = "1" ] \
    || fail "concurrent first query for alice returned '$(cat /tmp/xapian_race_alice.out)'"
[ "$(cat /tmp/xapian_race_bob.out)" = "1" ] \
    || fail "concurrent first query for bob returned '$(cat /tmp/xapian_race_bob.out)'"
rm -f /tmp/xapian_race_alice.out /tmp/xapian_race_bob.out
no_backend_errors
pass "concurrent initial queries coordinate without lock failures"

# --- switching the volume off xapian removes its stale Xapian index
cat > "$CONF" << EOF
[Global]
uam list = uams_srp.so
log file = $LOG

[$VOL]
path = $VOL_DIR
spotlight = yes
spotlight backend = cnid
EOF
restart
expect_results 1 "$NAME_QUERY"
[ ! -e "$INDEX_DIR/$ID/db" ] \
    && [ ! -e "$INDEX_DIR/$ID/pending" ] \
    && [ ! -e "$INDEX_DIR/$ID/claimed" ] \
    || fail "stale Xapian index contents under $INDEX_DIR/$ID were not removed after switching to cnid"
pass "switching a volume off xapian removes its stale index"

echo "xapian storage: all tests passed"
