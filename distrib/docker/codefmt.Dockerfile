# Standalone code formatting container for Netatalk
#
# Bundles the same formatters as the "Code Formatting" job in
# .github/workflows/test.yml, so that contrib/scripts/codefmt.sh can be run
# against a local checkout without installing any formatters on the host.
#
# Build (from the repository root):
#   podman build -t netatalk-codefmt -f distrib/docker/codefmt.Dockerfile .
#
# Run (from the root of an ordinary clone with a .git directory):
#   Linked worktrees point to Git metadata outside the checkout, which these
#   single-directory mounts do not provide to codefmt.sh.
#   podman run --rm --userns=keep-id --user "$(id -u):$(id -g)" -v "$PWD:/src:Z" netatalk-codefmt [-v] [-s TYPE]
#   docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/src" netatalk-codefmt [-v] [-s TYPE]
#
# Exit status is that of codefmt.sh: 0 = compliant, 1 = files were reformatted.

ARG ASTYLE_VERSION=3.6.19
ARG ASTYLE_SHA256=7bb1fa11ce24fb94db139bb49e73fd05604b28cd7fb75c0dcbf6661e52d3e43e
ARG MARKDOWNLINT_VERSION=0.22.0
ARG MARKDOWNLINT_SHA256=b3cd84304356b2e7e403f9280f8e325b0c614be41ce22b69eda642ffa354f8d5

FROM alpine:3.25.0@sha256:69447917796609cfd4bc55d0e4989e311549510ca3c5ee4eb768e25dce5f78bc AS build

ARG ASTYLE_VERSION
ARG ASTYLE_SHA256
ARG MARKDOWNLINT_VERSION
ARG MARKDOWNLINT_SHA256

RUN apk add --no-cache \
    build-base \
    ca-certificates \
    cmake \
    nodejs \
    npm

# astyle is built from source to match the version used in CI
ADD --checksum=sha256:${ASTYLE_SHA256} \
    https://gitlab.com/saalen/astyle/-/archive/${ASTYLE_VERSION}/astyle-${ASTYLE_VERSION}.tar.gz \
    /tmp/astyle.tar.gz
RUN mkdir -p /tmp/astyle \
&&  tar -xzf /tmp/astyle.tar.gz -C /tmp/astyle --strip-components=1 \
&&  cmake -S /tmp/astyle -B /tmp/astyle/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/usr/local \
&&  cmake --build /tmp/astyle/build -j"$(nproc)" \
&&  cmake --install /tmp/astyle/build \
&&  astyle --version

ADD --checksum=sha256:${MARKDOWNLINT_SHA256} \
    https://registry.npmjs.org/markdownlint-cli2/-/markdownlint-cli2-${MARKDOWNLINT_VERSION}.tgz \
    /tmp/markdownlint-cli2.tgz
RUN npm install --global --ignore-scripts /tmp/markdownlint-cli2.tgz

FROM alpine:3.25.0@sha256:69447917796609cfd4bc55d0e4989e311549510ca3c5ee4eb768e25dce5f78bc

RUN apk add --no-cache \
    git \
    libstdc++ \
    muon \
    nodejs \
    perl-tidy \
    shfmt \
    yamlfmt

RUN addgroup -S codefmt && adduser -S -G codefmt -h /tmp codefmt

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
USER codefmt
ENTRYPOINT ["/usr/local/bin/codefmt.sh"]
