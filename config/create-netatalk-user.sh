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

# meson install runs this to create the account for the server's own files; an
# install into DESTDIR leaves it to the package.

set -u
user=${1:?usage: create-netatalk-user.sh USER}
kernel=$(uname -s)
name="Netatalk server files"
home=/nonexistent
# root lacks these after a plain su on Debian
PATH=$PATH:/usr/sbin:/sbin

# dscl fails now and then, and works when asked again
directory() {
    dscl . "$@" || { sleep 1 && dscl . "$@"; }
}

exists() {
    if [ "$kernel" = Darwin ]; then
        # macOS can remember a failed lookup of id(1)
        directory -read "/Users/$user" UniqueID 2> /dev/null \
            | grep -q '^UniqueID:'
    else
        id -u "$user" > /dev/null 2>&1
    fi
}

create_linux() {
    if command -v useradd > /dev/null 2>&1; then
        # -U makes the group and fails where there is one
        if getent group "$user" > /dev/null 2>&1; then
            set -- -g "$user"
        else
            set -- -U
        fi
        useradd -r "$@" -M -d "$home" -s /usr/sbin/nologin -c "$name" "$user"
    else
        adduser -S -D -H -h "$home" -s /sbin/nologin -g "$name" "$user"
    fi
}

create_macos() {
    # dscl prints its errors on stdout too
    used=$(directory -list /Users UniqueID) && [ -n "$used" ] || return 1
    # a new number would take the account away from its files
    echo "$used" | grep -q "^$user[[:space:]]" && return 0
    # Apple's range for the accounts of services
    free=499

    while echo "$used" | grep -q "[[:space:]]$free\$"; do
        free=$((free - 1))
        [ "$free" -ge 450 ] || return 1
    done

    directory -create "/Users/$user" \
        && directory -create "/Users/$user" RealName "$name" \
        && directory -create "/Users/$user" NFSHomeDirectory /var/empty \
        && directory -create "/Users/$user" UserShell /usr/bin/false \
        && directory -create "/Users/$user" Password '*' \
        && directory -create "/Users/$user" IsHidden 1 \
        && directory -create "/Users/$user" PrimaryGroupID -2 \
        && directory -create "/Users/$user" UniqueID "$free" \
        && return 0

    directory -delete "/Users/$user"
    return 1
}

exists && exit 0

if [ "$(id -u)" -ne 0 ]; then
    echo "netatalk: account $user does not exist, and only root can create" \
        "it, see afpd(8)" >&2
    exit 0
fi

case "$kernel" in
    Darwin) create_macos ;;
    FreeBSD | DragonFly)
        pw useradd "$user" -d "$home" -s /usr/sbin/nologin -w no -c "$name"
        ;;
    NetBSD | OpenBSD)
        useradd -d "$home" -s /sbin/nologin -c "$name" "$user"
        ;;
    SunOS) useradd -d "$home" -s /usr/bin/false -c "$name" "$user" ;;
    *) create_linux ;;
esac

exists || echo "netatalk: could not create account $user, see afpd(8)" >&2
exit 0
