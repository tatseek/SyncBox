# syntax=docker/dockerfile:1.7
#
# SyncBox server image.
#
# Two stages: a build stage that compiles the server with vcpkg, and a
# runtime stage holding the binary, the migrations and nothing else. Only
# the server is built -- the client's one watcher backend is
# ReadDirectoryChangesW, so it does not compile here yet (ADR-018).
#
# Build from the repository root, not from docker/:
#   docker build -f docker/Dockerfile -t syncbox-server:dev .

# --- build -------------------------------------------------------------------
FROM ubuntu:24.04 AS build

# perl, bison and flex are not ours: vcpkg needs them to build OpenSSL and
# libpq from source. Everything else is the ordinary C++ toolchain.
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        ninja-build \
        git \
        curl \
        zip \
        unzip \
        tar \
        pkg-config \
        perl \
        bison \
        flex \
        python3 \
    && rm -rf /var/lib/apt/lists/*

# Pinned to the same commit as vcpkg.json's builtin-baseline, so the image
# resolves the identical dependency versions the Windows build does.
ARG VCPKG_COMMIT=41536654189961b6bf8ff603207f7efc2cf98ca3
ENV VCPKG_ROOT=/opt/vcpkg
ENV VCPKG_FORCE_SYSTEM_BINARIES=1

RUN git clone https://github.com/microsoft/vcpkg.git "$VCPKG_ROOT" \
    && git -C "$VCPKG_ROOT" checkout --detach "$VCPKG_COMMIT" \
    && "$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics

WORKDIR /src

# The manifest alone, so a source-only change does not rebuild every
# dependency. vcpkg installs during configure, so this layer just caches it.
COPY vcpkg.json CMakePresets.json ./
COPY triplets/ triplets/

COPY CMakeLists.txt ./
COPY shared/ shared/
COPY server/ server/
COPY migrations/ migrations/

# A binary cache on a BuildKit cache mount: the first build pays for Boost
# and OpenSSL, later ones do not.
ENV VCPKG_DEFAULT_BINARY_CACHE=/vcpkg-cache
RUN --mount=type=cache,target=/vcpkg-cache,sharing=locked \
    mkdir -p "$VCPKG_DEFAULT_BINARY_CACHE" \
    && cmake --preset linux-release \
    && cmake --build --preset linux-release

# --- runtime -----------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

# curl is here for the container healthcheck, nothing else. The vcpkg
# libraries are linked statically, so there is no libpq or libssl to install.
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
    && rm -rf /var/lib/apt/lists/*

# A fixed uid, so a bind-mounted storage directory has predictable ownership.
RUN groupadd --gid 10001 syncbox \
    && useradd --uid 10001 --gid 10001 --no-create-home --shell /usr/sbin/nologin syncbox

COPY --from=build /src/build/linux-release/bin/syncbox-server /usr/local/bin/syncbox-server
COPY --from=build /src/migrations/ /opt/syncbox/migrations/

# Content-addressed blobs live here; declare it so an unmounted run does not
# silently write into the container's writable layer and lose the files.
RUN mkdir -p /var/lib/syncbox/storage && chown -R syncbox:syncbox /var/lib/syncbox
VOLUME ["/var/lib/syncbox"]

ENV SYNCBOX_STORAGE_ROOT=/var/lib/syncbox/storage
WORKDIR /opt/syncbox

USER syncbox
EXPOSE 8080

# 0.0.0.0 rather than the loopback default: nothing outside the container can
# reach a loopback listener, and compose publishes the port deliberately.
ENTRYPOINT ["syncbox-server", "--bind", "0.0.0.0", "--port", "8080", \
            "--migrations", "/opt/syncbox/migrations"]

HEALTHCHECK --interval=10s --timeout=3s --start-period=20s --retries=5 \
    CMD curl --fail --silent --show-error http://127.0.0.1:8080/readyz || exit 1
