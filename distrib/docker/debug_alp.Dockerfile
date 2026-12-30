# Debug / profiling Alpine Dockerfile for Netatalk
# Builds with -Dbuildtype=release plus explicit -g, and includes perf + FlameGraph tools
# See doc/developer/profiling.md for usage guidance

ARG RUN_DEPS="\
    acl \
    avahi \
    cups \
    dbus \
    glib \
    iniparser \
    krb5 \
    libevent \
    libgcrypt \
    linux-pam \
    localsearch \
    mariadb \
    mariadb-client \
    mariadb-connector-c \
    openldap \
    sqlite \
    talloc \
    tinysparql \
    tzdata \
    "
ARG BUILD_DEPS="\
    acl-dev \
    avahi-dev \
    bison \
    cups-dev \
    dbus-dev \
    build-base \
    flex \
    gcc \
    iniparser-dev \
    krb5-dev \
    libevent-dev \
    libgcrypt-dev \
    linux-pam-dev \
    mariadb-dev \
    meson \
    ninja \
    openldap-dev \
    pkgconfig \
    sqlite-dev \
    talloc-dev \
    tinysparql-dev \
    "
ARG DEBUG_DEPS="\
    binutils \
    git \
    perf \
    perl \
    "

FROM alpine:3.25.0@sha256:69447917796609cfd4bc55d0e4989e311549510ca3c5ee4eb768e25dce5f78bc AS build

ARG RUN_DEPS
ARG BUILD_DEPS
ARG DEBUG_DEPS
ENV RUN_DEPS=$RUN_DEPS
ENV BUILD_DEPS=$BUILD_DEPS
ENV DEBUG_DEPS=$DEBUG_DEPS

RUN apk update \
&&  apk add --no-cache \
    $RUN_DEPS \
    $BUILD_DEPS \
    $DEBUG_DEPS

WORKDIR /netatalk-code
COPY bin/ ./bin/
COPY config/ ./config/
COPY contrib/meson.build ./contrib/
COPY contrib/a2boot/ ./contrib/a2boot/
COPY contrib/bin_utils/ ./contrib/bin_utils/
COPY contrib/macipgw/ ./contrib/macipgw/
COPY contrib/scripts/ ./contrib/scripts/
COPY contrib/timelord/ ./contrib/timelord/
COPY distrib/docker/ ./distrib/docker/
COPY etc/ ./etc/
COPY include/ ./include/
COPY libatalk/ ./libatalk/
COPY subprojects/ ./subprojects/
COPY sys/ ./sys/
COPY test/ ./test/
COPY meson_config.h .
COPY meson_options.txt .
COPY meson.build .
RUN rm -rf build

# Release, so the profile is not dominated by assertions. -g is explicit because
# release omits it and perf needs symbols; frame pointers for stack unwinding.
RUN meson setup build \
    -Dbuildtype=release \
    -Dc_args="-fno-omit-frame-pointer -g" \
    -Dwith-appletalk=true \
    -Dwith-dbus-daemon-path=/usr/bin/dbus-daemon \
    -Dwith-docs= \
    -Dwith-dtrace=false \
    -Dwith-init-style=none \
    -Dwith-insecure-uams=true \
    -Dwith-pkgconfdir-path=/etc/netatalk \
    -Dwith-quota=false \
    -Dwith-spotlight=true \
    -Dwith-tcp-wrappers=false \
    -Dwith-tests=true \
    -Dwith-testsuite=true \
&&  meson compile -C build

RUN meson install --destdir=/staging/ -C build

FROM alpine:3.25.0@sha256:69447917796609cfd4bc55d0e4989e311549510ca3c5ee4eb768e25dce5f78bc AS deploy

ARG RUN_DEPS
ARG DEBUG_DEPS
ENV RUN_DEPS=$RUN_DEPS
ENV DEBUG_DEPS=$DEBUG_DEPS

COPY --from=build /staging/ /

RUN apk update \
&&  apk add --no-cache $RUN_DEPS $DEBUG_DEPS musl-dbg

RUN adduser -S -D -H -u 548 -h /nonexistent -s /sbin/nologin _netatalk

# Pre-clone FlameGraph tools so we don't need network at runtime
RUN git clone --depth 1 https://github.com/brendangregg/FlameGraph.git /opt/FlameGraph

COPY distrib/docker/config_watch.sh /config_watch.sh
COPY distrib/docker/env_setup_netatalk.sh /env_setup.sh
COPY distrib/docker/debug_entrypoint_netatalk.sh /entrypoint.sh

WORKDIR /mnt
EXPOSE 548
VOLUME ["/mnt/afpshare", "/mnt/afpbackup"]
CMD ["/entrypoint.sh"]
