FROM debian:13.8-slim@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0

ARG RUN_DEPS="\
    ca-certificates \
    iproute2 \
    libevent-2.1-7 \
    libgcrypt20 \
    libiniparser4 \
    libpam0g \
    libsqlite3-0 \
    sudo \
    systemtap \
    "
ARG BUILD_DEPS="\
    build-essential \
    file \
    libevent-dev \
    libgcrypt20-dev \
    libiniparser-dev \
    libpam0g-dev \
    libsqlite3-dev \
    meson \
    ninja-build \
    pkg-config \
    systemtap-sdt-dev \
    "
ARG WEBMIN_VERSION=2.690
ARG WEBMIN_ASC_SHA256=a611327d7aec27e3696651a0a3d3220c55bf3e0173d28f76be75832ea1f84441

ARG RUN_DEPS
ARG BUILD_DEPS
ENV RUN_DEPS=$RUN_DEPS
ENV BUILD_DEPS=$BUILD_DEPS
ENV PERLLIB=/usr/share/webmin

ARG DEBIAN_FRONTEND=noninteractive
ADD --checksum=sha256:${WEBMIN_ASC_SHA256} --chmod=644 \
    https://download.webmin.com/developers-key.asc /etc/apt/keyrings/webmin.asc
RUN apt-get update \
&&  apt-get install --yes --no-install-recommends \
    $RUN_DEPS \
    $BUILD_DEPS \
&&  echo "deb [signed-by=/etc/apt/keyrings/webmin.asc] https://download.webmin.com/download/newkey/repository stable contrib" \
    > /etc/apt/sources.list.d/webmin.list \
&&  apt-get update \
&&  apt-get install --yes --no-install-recommends webmin=${WEBMIN_VERSION} \
&&  rm -rf /var/lib/apt/lists/*

WORKDIR /netatalk-code
COPY bin/ ./bin/
COPY config/ ./config/
COPY contrib/meson.build ./contrib/
COPY contrib/a2boot/ ./contrib/a2boot/
COPY contrib/bin_utils/ ./contrib/bin_utils/
COPY contrib/macipgw/ ./contrib/macipgw/
COPY contrib/timelord/ ./contrib/timelord/
COPY contrib/webmin_module/ ./contrib/webmin_module/
COPY distrib/docker/ ./distrib/docker/
COPY etc/ ./etc/
COPY include/ ./include/
COPY libatalk/ ./libatalk/
COPY subprojects/ ./subprojects/
COPY sys/ ./sys/
COPY test/ ./test/
COPY COPYING .
COPY meson_config.h .
COPY meson_options.txt .
COPY meson.build .

RUN sed -i 's/hide_service_controls=0/hide_service_controls=1/' /netatalk-code/contrib/webmin_module/config.in \
&&  meson setup build \
    -Dbuildtype=release \
    -Dwith-appletalk=true \
    -Dwith-docs= \
    -Dwith-dtrace=false \
    -Dwith-fce=false \
    -Dwith-init-style=none \
    -Dwith-krbV-uam=false \
    -Dwith-pkgconfdir-path=/etc/netatalk \
    -Dwith-rpath=false \
    -Dwith-spotlight=true \
    -Dwith-tcp-wrappers=false \
    -Dwith-tests=false \
    -Dwith-testsuite=false \
    -Dwith-webmin=true \
&&  meson compile -C build \
&&  useradd -r -U -u 548 -M -d /nonexistent -s /usr/sbin/nologin _netatalk \
&&  meson install -C build \
&&  apt-get remove --yes --auto-remove --purge $BUILD_DEPS \
&&  rm -rf \
    /netatalk-code \
    /usr/include/netatalk \
    /usr/share/man \
    /usr/share/mime \
    /usr/share/doc \
    /usr/share/poppler

COPY /distrib/docker/entrypoint_webmin.sh /entrypoint.sh

WORKDIR /
EXPOSE 10000
CMD ["/entrypoint.sh"]
