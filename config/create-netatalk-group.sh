#!/bin/sh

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

# meson install runs this to create the afpd sessions' group, which owns the
# shared volumes' state; an install into DESTDIR leaves it to the package

set -u
group=${1:?usage: create-netatalk-group.sh GROUP}
kernel=$(uname -s)

exists() {
    if [ "$kernel" = Darwin ]; then
        dscl . -read "/Groups/$group" > /dev/null 2>&1
    else
        getent group "$group" > /dev/null 2>&1 || grep -q "^$group:" /etc/group
    fi
}

exists && exit 0

if [ "$(id -u)" -ne 0 ]; then
    echo "netatalk: group $group does not exist, and only root can create" \
        "it; afpd refuses shared volumes until it does" >&2
    exit 0
fi

case "$kernel" in
    Darwin) dseditgroup -o create -r "Netatalk sessions" "$group" ;;
    FreeBSD | DragonFly) pw groupadd "$group" ;;
    NetBSD | OpenBSD | SunOS) groupadd "$group" ;;
    *)
        if command -v groupadd > /dev/null 2>&1; then
            groupadd -r "$group"
        else
            addgroup -S "$group"
        fi
        ;;
esac && exit 0

echo "netatalk: could not create group $group; afpd refuses shared" \
    "volumes until it exists" >&2
exit 0
