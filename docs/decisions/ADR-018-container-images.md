# ADR-018: Container images — what ships, what is left out, and why

## Status

Accepted.

## Context

Spec 21 asks for a container image and a compose file that brings the whole
product up. Until now `docker/docker-compose.yml` started PostgreSQL only,
with a comment deferring the server image to M7, and the server and client
were built natively on Windows.

Packaging forced four questions that the spec does not answer.

1. **The client does not compile on Linux.** Its only file-watcher backend
   is `ReadDirectoryChangesW` (ADR-004), compiled unconditionally by
   `client/CMakeLists.txt`. Any Linux build of the repository fails there,
   which is also why CI has never run the database-backed tests: a Linux
   job cannot configure the project at all.
2. **The development workflow must survive.** `docker compose up -d` means
   "give me a database to develop against" everywhere in the docs. If
   adding a server service changes what that command does, every setup
   instruction becomes wrong.
3. **The dashboard needs an origin.** In development it runs on the Vite
   dev server at port 5173 and reaches the API at 8080 — two origins, which
   is why the CORS allowlist exists (ADR-017). A packaged stack does not
   have to repeat that arrangement.
4. **A fresh database has no schema.** Someone running the demo has an
   empty volume and no host toolchain to run the migrator with.

## Decision

**The image builds the server alone.** The top-level CMake gains
`SYNCBOX_BUILD_CLIENT`, defaulting to on for Windows and off everywhere
else, and `SYNCBOX_BUILD_SERVER`. The `linux-release` preset builds the
server with no tests. Requesting tests without the client is a configure
error with a message that says so, because both test binaries link
`syncbox::client_lib` and there is no honest way to build a subset.

This records the gap rather than hiding it. A Linux client needs an inotify
backend; that is watcher work, not packaging work, and it is still the
prerequisite for integration tests in CI.

**vcpkg is pinned to the same commit as `builtin-baseline`.** The image
resolves the identical dependency versions the Windows build does, so a
difference in behaviour between the two is a difference in our code or in
the platform, never in a silently newer Boost.

A Linux overlay triplet, `x64-linux-syncbox`, sets `VCPKG_BUILD_TYPE
release`. Stock `x64-linux` builds a debug and a release copy of every
dependency; the image ships one RelWithDebInfo binary and links none of the
debug ones.

**Both stages are `ubuntu:24.04`.** The runtime stage must have at least
the glibc the binary was linked against, so a smaller base from another
distribution (`debian:bookworm-slim`, glibc 2.36 against Ubuntu's 2.39)
would fail at exec time, not at build time. The vcpkg libraries are static,
so the runtime image needs no libpq and no libssl — only
`ca-certificates` and `curl`, the latter purely for the healthcheck. The
server runs as uid 10001.

**The demo lives behind a compose profile.** `docker compose up -d` still
starts PostgreSQL and nothing else. `--profile demo up -d --build` adds the
server and the dashboard. Both share the `postgres_data` volume, so an
account created in the browser is the same account a host-built server
sees, which is what makes the demo useful while developing rather than a
separate world.

**nginx serves the dashboard and proxies `/api` to the server**, so the
browser talks to one origin and no request in the demo stack is
cross-origin. The CORS allowlist is left empty there. It is not dead code:
it is what makes the Vite dev server work, and it stays the supported way
to run a dashboard on a different host.

**The server container runs `--migrate` on boot.** It is idempotent, so a
restart costs nothing, and a first run against an empty volume comes up
with the current schema instead of failing on a missing table.

## What the first Linux build found

The server had never been compiled by anything but MSVC. GCC 13, under the
same `-Werror` bar, rejected three things — all of them real, none of them
reported on Windows:

1. `constant_time_equals` accumulated into an `unsigned char`, but
   `unsigned char ^ unsigned char` promotes to `int`, so every iteration
   narrowed. Now accumulated as `unsigned int`, still branch-free.
2. `pqxx::result::size_type` is signed on this platform and unsigned on the
   other, so one comparison in `repo_insight.cpp` was a signedness warning
   on exactly one of them. Both sides are now cast explicitly.
3. `-Wdangling-reference` on a `static const auto&` bound to
   `make_error_code(...).category()`. That one is a false positive —
   `category()` returns a reference to a static singleton — but the code now
   holds the `error_code` as well, which costs nothing and makes the
   lifetime visible.

Two of the three were latent defects that happened not to matter. That is
the argument for building on a second compiler even while only one platform
ships.

## Consequences

- There is no client image and no client in the image. Windows hosts run a
  natively built client against the containerised server.
- The first image build is slow — vcpkg compiles Boost, OpenSSL and libpq
  from source. A BuildKit cache mount holds the binary cache, so later
  builds are fast unless a dependency changed. There is no shared remote
  cache, so a cold machine pays the full cost once.
- The image is not multi-architecture. It is built and tested for amd64.
- Nothing is published to a registry; the compose file builds locally.
  Tagging and pushing a release image is release work, not this.
- `SYNCBOX_JWT_SECRET` has no default and the compose file refuses to start
  without it, so the demo cannot be brought up with a guessable signing key
  by accident.
- Both published ports are bound to 127.0.0.1. Serving this stack to a
  network needs TLS in front of it, which is out of scope here.
