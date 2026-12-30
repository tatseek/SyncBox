# Running SyncBox in Docker

Two stacks live in [`docker-compose.yml`](docker-compose.yml), separated by a
compose profile.

| What you want | Command |
| --- | --- |
| A database to develop against | `docker compose -f docker/docker-compose.yml --env-file .env up -d` |
| The whole product, in containers | `docker compose -f docker/docker-compose.yml --project-directory . --env-file .env --profile demo up -d --build` |

The first is the development workflow and has not changed: PostgreSQL in a
container, server and client built natively on the host. The second is the
demo — database, server and dashboard, nothing installed but Docker.

## Before the first run

Copy `.env.example` to `.env` and fill in two values:

```
POSTGRES_PASSWORD=<a long random value>
SYNCBOX_JWT_SECRET=<at least 32 random bytes>
```

Generate the secret with:

```
python -c "import secrets; print(secrets.token_urlsafe(48))"
```

There is no default for it on purpose. A built-in signing key would make
every token in every deployment forgeable.

## The demo stack

Run it from the repository root:

```
docker compose -f docker/docker-compose.yml --project-directory . \
    --env-file .env --profile demo up -d --build
```

`--project-directory .` is not decoration. The images are built from the
repository root — they need `CMakeLists.txt`, `shared/` and `server/`, none
of which live under `docker/` — and without it the build context sits
outside the compose project directory, which BuildKit will not read without
being asked. The first time you run it, BuildKit may ask to confirm reading
the context; answer yes. In a script, with no terminal to ask, set
`BUILDX_BAKE_ENTITLEMENTS_FS=0`.

The first build takes a while — vcpkg compiles Boost, OpenSSL and libpq from
source. Later builds reuse a BuildKit cache mount and finish in under a
minute unless a dependency changed.

When it settles, open **<http://127.0.0.1:8081>** and register an account.
The server is on <http://127.0.0.1:8080> if you want to reach the API
directly. Both are published on the loopback interface only.

To point a host-built client at it — the server's default port is already
8080, so only the sync root id is required:

```
.\build\windows-release\bin\syncbox-client.exe sync D:\MySyncFolder `
    --sync-root-id <id> --host 127.0.0.1 --port 8080
```

The client reads its bearer token from `$SYNCBOX_ACCESS_TOKEN` unless you
pass `--token`.

Stop it with `down`; add `-v` only if you mean to discard the database and
the stored blobs:

```
docker compose -f docker/docker-compose.yml --project-directory . --profile demo down
```

## What the images contain

**`docker/Dockerfile`** builds the server in two stages. The build stage
installs a toolchain and vcpkg pinned to the same commit as
`vcpkg.json`'s `builtin-baseline`, so the container resolves the identical
dependency versions the Windows build does. The runtime stage holds the
binary, the migrations, `ca-certificates` and `curl` for the healthcheck —
the vcpkg libraries are linked statically, so there is no libpq or libssl to
install. It runs as uid 10001, not root.

Only the server is built. The client's one file-watcher backend is
`ReadDirectoryChangesW`, so it does not compile on Linux yet; the top-level
CMake defaults `SYNCBOX_BUILD_CLIENT` to off anywhere but Windows, and the
`linux-release` preset builds the server alone. See
[ADR-018](../docs/decisions/ADR-018-container-images.md).

**`docker/dashboard.Dockerfile`** runs the Vite build and serves `dist/`
from nginx, which also proxies `/api` to the server container. Browser and
API therefore share one origin, and the server's `--allow-origin` allowlist
is not involved in this stack at all — it exists for the Vite dev server on
port 5173, which is a genuinely different origin.

## Storage and data

Two named volumes:

- `syncbox_postgres_data` — the database.
- `syncbox_syncbox_storage` — content-addressed blobs, mounted at
  `/var/lib/syncbox`.

The demo stack shares the database volume with the development stack, so an
account registered through the browser is the same account a host-built
server sees.

## Checking it is healthy

```
docker compose -f docker/docker-compose.yml --project-directory . --profile demo ps
curl http://127.0.0.1:8080/readyz
curl http://127.0.0.1:8080/api/v1/meta/version
```

`/healthz` answers as soon as the process is listening; `/readyz` answers
only once the database is reachable, which is what the container healthcheck
and the dashboard's `depends_on` wait for.

When something does not come up, see
[troubleshooting.md](../docs/development/troubleshooting.md).
