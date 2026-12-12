# Standalone code formatting container for Netatalk
#
# Bundles the same formatters as the "Code Formatting" job in
# .github/workflows/test.yml, so that contrib/scripts/codefmt.sh can be run
# against a local checkout without installing any formatters on the host.
#
# Build (from the repository root):
#   podman build -t netatalk-codefmt -f distrib/docker/codefmt.Dockerfile .
#
# Run (from the root of a netatalk checkout):
#   podman run --rm --userns=keep-id -v "$PWD:/src:Z" netatalk-codefmt [-v] [-s TYPE]
#   docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/src" netatalk-codefmt [-v] [-s TYPE]
#
# Exit status is that of codefmt.sh: 0 = compliant, 1 = files were reformatted.

ARG ASTYLE_VERSION=3.6.19
ARG ASTYLE_SHA256=7bb1fa11ce24fb94db139bb49e73fd05604b28cd7fb75c0dcbf6661e52d3e43e
ARG MARKDOWNLINT_VERSION=0.22.0
ARG MARKDOWNLINT_SHA512=98e0bd058fd71ad757dccf67dc080445defd174f92ef0d7cc81053348438e77b08f3b7ad65fa75cf879a8ea48c57bd026236f129ee64b4abd3d870a9bdc5b1f7

FROM alpine:3.24.4@sha256:f59abe656b692d901e184be3445e084786602108599d2a51d229c0f5a48c71bf AS build

ARG ASTYLE_VERSION
ARG ASTYLE_SHA256
ARG MARKDOWNLINT_VERSION
ARG MARKDOWNLINT_SHA512

RUN apk add --no-cache \
    build-base \
    ca-certificates \
    cmake \
    curl \
    nodejs \
    npm

# astyle is built from source to match the version used in CI
RUN curl --proto '=https' --location --fail -o /tmp/astyle.tar.gz \
        "https://gitlab.com/saalen/astyle/-/archive/${ASTYLE_VERSION}/astyle-${ASTYLE_VERSION}.tar.gz" \
&&  echo "${ASTYLE_SHA256}  /tmp/astyle.tar.gz" | sha256sum -c - \
&&  mkdir -p /tmp/astyle \
&&  tar -xzf /tmp/astyle.tar.gz -C /tmp/astyle --strip-components=1 \
&&  cmake -S /tmp/astyle -B /tmp/astyle/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/usr/local \
&&  cmake --build /tmp/astyle/build -j"$(nproc)" \
&&  cmake --install /tmp/astyle/build \
&&  astyle --version

RUN curl --proto '=https' --location --fail -o /tmp/markdownlint-cli2.tgz \
        "https://registry.npmjs.org/markdownlint-cli2/-/markdownlint-cli2-${MARKDOWNLINT_VERSION}.tgz" \
&&  echo "${MARKDOWNLINT_SHA512}  /tmp/markdownlint-cli2.tgz" | sha512sum -c - \
&&  npm install --global --ignore-scripts /tmp/markdownlint-cli2.tgz

FROM alpine:3.24.4@sha256:f59abe656b692d901e184be3445e084786602108599d2a51d229c0f5a48c71bf

RUN apk add --no-cache \
    git \
    libstdc++ \
    muon \
    nodejs \
    perl-tidy \
    shfmt \
    yamlfmt

COPY --from=build /usr/local/bin/astyle /usr/local/bin/astyle
COPY --from=build /usr/local/lib/node_modules/markdownlint-cli2 /usr/local/lib/node_modules/markdownlint-cli2
RUN ln -s ../lib/node_modules/markdownlint-cli2/markdownlint-cli2-bin.mjs /usr/local/bin/markdownlint-cli2 \
&&  astyle --version \
&&  { markdownlint-cli2 --help || true; } | grep -q '^markdownlint-cli2 v'

COPY contrib/scripts/codefmt.sh /usr/local/bin/codefmt.sh

# codefmt.sh writes a global git config (safe.directory); keep it writable
# when the container runs as an unprivileged host user
ENV HOME=/tmp

WORKDIR /src
ENTRYPOINT ["/usr/local/bin/codefmt.sh"]
