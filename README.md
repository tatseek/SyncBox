# SyncBox

A cross-platform file synchronization system built with C++20. SyncBox keeps a
selected directory consistent across multiple devices through a central server.

**Status:** early development — milestones M1–M7 complete. Two directories on
two machines stay in step through the server: creates, edits, deletes and
renames travel both ways, concurrent edits keep both sides, and work in flight
survives a restart. A web dashboard shows the account that synchronizing
produces — storage, files, version history, devices, activity and errors — and
can restore an old version. The whole product runs in containers: `docker
compose --profile demo up` brings up database, server and dashboard, and a
host-built client syncs against it. What is missing is live push (the
`/events` WebSocket), release packaging, and a client on any platform but
Windows.

See [docs/PROJECT_SPECIFICATION.md](docs/PROJECT_SPECIFICATION.md) for the full design.

---

## What works today

| Component | State |
|---|---|
| Build system (CMake + vcpkg) | working |
| Path validation and normalization | working — ASCII case folding; NFC deferred |
| Streaming SHA-256 | working — verified against FIPS 180-4 vectors |
| Directory scanner | working — metadata, hashes, file identity, JSON output |
| Filesystem watcher | working on Windows (`ReadDirectoryChangesW`); Linux and macOS pending |
| `syncbox-client scan` / `watch` / `diff` | working |
| HTTP server (Boost.Beast) | working — routing, error model, graceful shutdown |
| `syncbox-server` | serves `/healthz`, `/readyz`, `/api/v1/meta/version` |
| Event debouncer | working — collapses duplicate events, drops transient temp files |
| Reconciler | working — diffs two scans, detects renames by file identity |
| HTTP client (Boost.Beast) | working — connection reuse, bounded retry, idempotency |
| `syncbox-client ping` | working |
| PostgreSQL schema + migrations | working — 11 tables, checksummed, forward-only |
| Connection pool and repositories | working — bounded, transaction-scoped |
| Authentication (Argon2id + JWT) | working — rotation, leak detection, device revocation |
| Device management endpoints | working |
| Chunked upload (sessions, resume, idempotent commit) | working |
| Content-addressed blob store with per-user dedup | working |
| Streaming download with verify-then-rename | working |
| `syncbox-client upload` / `download` | working |
| Change feed, cursors, metadata commits (`/sync/*`) | working |
| Client state database (SQLite) and durable operation queue | working |
| Sync engine (pull, reconcile, push) | working — see "Synchronizing a directory" |
| `syncbox-client sync` | working |
| Conflict handling (preserve both copies) | working |
| Dashboard API (overview, activity, errors) | working — paged, deduplicated, per-account |
| Version restore (`POST /files/{id}/restore`) | working — appends; never rewinds |
| CORS (explicit origin allowlist) | working — off unless `--allow-origin` says otherwise |
| Web dashboard (React 19 + TypeScript + Tailwind 4) | working — see [dashboard/](dashboard/) |
| Client reporting its own errors to the server | endpoint and page ready; engine still only logs |
| Live push (`/events` WebSocket) | not started |
| CI (build, test, dashboard, formatting, images) | green — 392 of 570 tests run there; the rest need PostgreSQL |
| Server container image | working — Linux, server only, non-root, 216 MB |
| Dashboard container image | working — nginx, same-origin API proxy, 74 MB |
| Compose demo (`--profile demo`) | working — see [docker/README.md](docker/README.md) |
| Linux build of the server | working — GCC 13, same `-Werror` bar as MSVC |
| Linux/macOS client | not started — the only watcher backend is Windows |
| Benchmarks | measured — see [docs/08-performance/benchmark-results.md](docs/08-performance/benchmark-results.md) |
| Release packaging | not started |
| Unit tests (GoogleTest) | 334 passing |
| Integration tests (sockets + PostgreSQL) | 222 passing |
| System tests (several clients, one server) | 13 passing — see [tests/system/](tests/system/) |
| Unicode filenames | working — UTF-8 end to end; not yet from `argv` ([ADR-019](docs/decisions/ADR-019-utf8-paths-and-socket-timeouts.md)) |
| Client read/write timeouts | working — `SO_RCVTIMEO`/`SO_SNDTIMEO`; a silent peer no longer hangs the client |
| Toolchain verified | MSVC 19.44, Windows SDK 10.0.22621, CMake 4.5.2, Ninja 1.13.2 |

Nothing in this table is a claim about synchronization behaviour. Features are
added milestone by milestone and this README is updated to match.

## Requirements

- **Windows 10/11 x64** (primary development target; the Linux build is the
  server only, and is exercised by the container image)
- **Visual Studio 2022 Build Tools** with the C++ workload (MSVC v143)
- **CMake 3.25+** and **Ninja**
- **vcpkg**, with the `VCPKG_ROOT` environment variable set
- **Docker Desktop** — for PostgreSQL, and for the containerised demo

## Building

```powershell
. .\scripts\dev-shell.ps1        # loads MSVC env; dot-source it, once per terminal
cmake --preset windows-debug      # first run also builds vcpkg dependencies
cmake --build --preset windows-debug
ctest --preset windows-debug
```

Swap `windows-debug` for `windows-release` to build and test the optimised
configuration, which is the one CI builds. Both must pass before a commit.

Formatting is enforced, so run it before pushing:

```powershell
clang-format -i $(git ls-files '*.cpp' '*.hpp')
```

Database tests skip unless a server is configured:

```powershell
$env:SYNCBOX_TEST_DATABASE_URL = "postgresql://syncbox:...@127.0.0.1:5432/syncbox"
```

Binaries are written to `build/windows-debug/bin/`.

The first configure downloads and compiles all vcpkg dependencies and can take
a while. Subsequent configures reuse the binary cache.

## Running

Scan a directory and print a manifest to standard output:

```powershell
.\build\windows-debug\bin\syncbox-client.exe scan C:\path\to\folder
```

Diagnostics go to stderr and the manifest to stdout, so it redirects cleanly:

```powershell
syncbox-client scan C:\path\to\folder -o manifest.json
syncbox-client scan C:\path\to\folder --no-hashes   # metadata only, faster
```

Each entry carries its path in both forms (case-preserving and normalized),
type, size, modification time, SHA-256, and the platform file identity used
for rename detection. Entries are sorted by normalized path, so scanning the
same tree twice produces identical output and two scans can be diffed.

Exit codes: `0` clean, `1` completed with issues (listed under `issues`),
`2` the root could not be read.

Watch a directory and print events until interrupted:

```powershell
syncbox-client watch C:\path\to\folder
```

Events are **hints, not facts**. The watcher may coalesce them, report several
for one logical change, or emit `overflow` when the kernel's buffer fills — at
which point only a full rescan is correct.

Raw OS events are debounced before being reported. One save produces three to
four notifications on Windows, and a transient temp file produces a
create/modify/delete triple that should never reach a sync engine at all. A
representative run reported **1 event from 7 raw notifications**. Pass `--raw`
to see the unfiltered stream, or `--quiet-period <ms>` to tune the window.

Compare two observations of a tree and see what changed:

```powershell
syncbox-client scan C:\path\to\folder -o baseline.json
# ... time passes, files change ...
syncbox-client diff baseline.json C:\path\to\folder
```

Either side may be a saved scan or a live directory. Moves are detected by
platform file identity, so a file relocated across directories is reported as
one `renamed` rather than a deletion and a creation; `--no-renames` forces the
fallback. Deletions are ordered first, so applying the set in order frees a
path before anything is created at it. Every change carries the reason it was
reached. `--json` emits the change set on stdout.

Exit codes follow the diff convention: `0` identical, `1` differences found,
`2` an input could not be read.

### Server

```powershell
.\build\windows-debug\bin\syncbox-server.exe --port 8080 --routes
```

It binds loopback by default; exposing it to a network has to be a deliberate
`--bind` away. `--port 0` takes any free port and logs which one. Logs go to
stderr, like the client.

```
GET /healthz                 liveness -- never consults a dependency
GET /readyz                  readiness -- 503 when the database is unreachable
GET /api/v1/meta/version     build identity
```

Every response carries `X-Request-Id`, which also appears in the log line and
inside error bodies, so one token links a report to the request that caused it.
Failures share a single shape:

```json
{ "error": { "code": "not_found", "message": "No route for GET /nope",
             "request_id": "b523a0d66521d664" } }
```

`code` is stable and safe to branch on. Internal failures return `internal_error`
and nothing else: the detail is logged, never sent. See
[ADR-010](docs/decisions/ADR-010-http-transport-and-handler-interface.md).

Implemented so far, from specification §15:

```
POST   /api/v1/auth/register     create an account and its first device
POST   /api/v1/auth/login        authenticate and register a device
POST   /api/v1/auth/refresh      rotate the refresh token
POST   /api/v1/auth/logout       revoke a refresh token
GET    /api/v1/devices           list the caller's devices
DELETE /api/v1/devices/{id}      revoke a device

POST   /api/v1/sync-roots        create a synchronization root
GET    /api/v1/sync-roots        list them

POST   /api/v1/uploads                        open an upload session
GET    /api/v1/uploads/{id}                   progress, including what is missing
PUT    /api/v1/uploads/{id}/chunks/{index}    send one chunk
POST   /api/v1/uploads/{id}/complete          verify and commit
DELETE /api/v1/uploads/{id}                   abandon it
GET    /api/v1/downloads/{versionId}          stream a version's content
```

The change-feed endpoints (`/sync/changes`, `/sync/ack`, `/events`) are not
built yet; their tables exist and are tested, and uploads already append to
them, but nothing reads them over HTTP.

### Database

```powershell
cp .env.example .env            # then edit it; .env is gitignored
docker compose -f docker/docker-compose.yml --env-file .env up -d
syncbox-server migrate          # apply pending migrations
syncbox-server migrate-status   # exit 0 up to date, 1 pending
```

Migrations are forward-only and checksummed. Editing one that has already been
applied stops the server rather than silently diverging two databases that
claim the same schema version.

### Running the server

```powershell
$env:DATABASE_URL = "postgresql://syncbox:...@127.0.0.1:5432/syncbox"
$env:SYNCBOX_JWT_SECRET = "at least 32 bytes"
.\build\windows-release\bin\syncbox-server.exe --port 8080 --routes
```

There is deliberately no default signing key. A built-in one eventually ships,
and every deployment carrying it has forgeable tokens, so the server refuses to
start without `SYNCBOX_JWT_SECRET`.

### What the authentication actually guarantees

Passwords are Argon2id. Refresh tokens are 256 random bits, stored only as a
SHA-256 hash — a database leak yields nothing usable. Access tokens are 15-minute
HS256 JWTs, and every request re-checks that the device has not been revoked,
because a JWT cannot be withdrawn once issued.

Refresh tokens rotate on use. Presenting one that was already rotated means it
leaked, and since there is no way to tell the thief from the owner, the entire
token chain **and the device** are revoked. Other devices on the account are
untouched, so one stolen token cannot lock a user out everywhere.

A wrong password and an unknown email return the same error, and the password
hash runs either way, so neither the response nor its timing reveals which
addresses are registered.

See [ADR-008](docs/decisions/ADR-008-authentication-and-token-lifecycle.md),
[ADR-012](docs/decisions/ADR-012-database-access-layer.md) and
[ADR-013](docs/decisions/ADR-013-jwt-implementation.md).

### Transferring a file

```powershell
$env:SYNCBOX_ACCESS_TOKEN = "<access token from /api/v1/auth/login>"

syncbox-client upload .\report.bin -r <sync-root-id> --as reports/q4.bin --json
syncbox-client download <version-id> .\restored.bin --expect-hash <sha256> --json
```

A file is split into server-chosen chunks (4 MiB by default, `--chunk-size-kib`
on the server). Each chunk carries its own SHA-256 and is rejected at the door
if the bytes do not match it; the assembled file is hashed again and refused if
it is not what the client declared. Content that fails either check is never
stored under the digest that claims to describe it.

Uploads resume. The client asks the server which chunks are still missing and
sends only those, so an upload interrupted at chunk 400 of 500 restarts at 400.
Replaying the whole operation is safe too: the session is keyed on an
idempotency key, and completing twice returns the same version rather than
creating a second one.

If the server already holds the content — the same bytes under any path in the
same account — nothing is transferred at all and the reply says
`"deduplicated": true`. Deduplication never crosses accounts: two users with
identical files get separate copies, so neither can learn the other has them.

**Downloads cannot corrupt what is already on disk.** The content streams to a
temporary file *in the destination's own directory*, is verified against the
expected hash, and only then renamed over the destination — a rename within one
filesystem, so it is atomic. Every failure path, including a bad hash, leaves
the existing file exactly as it was and removes the partial download. Neither
side ever holds a whole file in memory, so a file larger than RAM is an
ordinary transfer rather than a special case.

See [ADR-014](docs/decisions/ADR-014-streaming-response-bodies.md) and
[ADR-015](docs/decisions/ADR-015-chunked-uploads-and-blob-lifecycle.md). ADR-015
also records one known gap: a blob assembled by an upload that then loses a
conflict is left on disk with no database row, and nothing collects it yet.

Server-side content lives under `--storage` (or `$SYNCBOX_STORAGE_ROOT`,
defaulting to `./storage`):

```
storage/blobs/<user-uuid>/<ab>/<64-hex-digest>
storage/tmp/uploads/<session-uuid>/000000.part
```

Every component of that path is a UUID the server generated or a digest it
computed. A user-supplied path never reaches the filesystem on the server.

### Synchronizing a directory

```powershell
$env:SYNCBOX_ACCESS_TOKEN = "<token from /auth/login>"

# One pass, then exit. Useful in a script, and the easiest thing to read.
syncbox-client sync D:\work --sync-root-id <root-uuid> --port 8080 --once --json

# Keep going until Ctrl+C.
syncbox-client sync D:\work --sync-root-id <root-uuid> --port 8080
```

A pass is always **pull, then reconcile, then push**:

1. Read the change feed from this device's cursor and apply each event —
   download a new version, move a renamed file, remove a deleted one — then
   acknowledge exactly what was applied.
2. Scan the directory and diff it against what the client last recorded,
   producing creates, edits, deletes and renames.
3. Queue each as a durable operation and drain the queue.

Pulling first is not an optimization: it means a local edit is committed
against the newest version the client has seen, so an ordinary edit is an
ordinary edit rather than a conflict.

Exit codes: `0` everything applied, `1` the pass ran but some operation failed,
`2` it could not start (no token, bad root, rejected credentials).

Client state lives in `<root>/.syncbox/state.db`, a SQLite database holding the
known files, the durable operation queue, resumable transfer state and the
device's cursor. No tokens or passwords are stored in it. The scanner ignores
`.syncbox`, so the client never synchronizes its own state.

**When two devices edit the same file**, both edits are kept. The loser's
content is written beside the winner's as
`report (conflict laptop 3f9a1c22).txt` and replicated to every device, so no
edit is ever discarded in the name of convergence. Pass `--fail-on-conflict` to
park the change instead and decide by hand. See
[ADR-016](docs/decisions/ADR-016-client-sync-engine.md).

### Watching an account in the browser

The dashboard is a supporting interface, not a second client: it observes and
can restore, but folder watching and synchronizing stay in `syncbox-client`
(spec 20).

With the server running, in a second shell:

```powershell
cd dashboard
npm install
npm run dev
```

Open <http://localhost:5173>. The dev server proxies `/api` to the C++ server
on port 8080, so the browser sees one origin and no CORS is involved. Point it
elsewhere with `$env:SYNCBOX_API`.

Signing in registers the browser as a device named `dashboard`, because the
server has no notion of a caller that is not a device. It appears on the
devices page alongside your computers and is revoked the same way.

Seven pages: sign-in, an overview, files, version history, activity, devices,
and settings. Three of them do more than report:

- **Version history** can restore an old version. This *appends* a new
  version carrying the old content; nothing is deleted, the versions in
  between stay, and no bytes transfer, because the content is already stored.
  Every device picks it up as an ordinary update. Restoring is therefore
  itself undoable.
- **Devices** can revoke one, burning its refresh-token chain. It cannot get
  a new access token and the one it holds expires within minutes. Files it
  already synchronized stay on that machine.
- **Settings** lists failures clients have reported, deduplicated while open
  so one stuck file cannot bury the rest, and can dismiss them.

The overview reports stored bytes and logical bytes separately, which is the
only place deduplication is visible: identical content is stored once per
account however many files or versions point at it.

Serving the dashboard from an origin the proxy cannot front needs the server
told which origin to trust:

```powershell
syncbox-server --allow-origin http://localhost:5173
```

The flag is repeatable, matched exactly, and never accepts `*`. Without it no
`Access-Control-Allow-Origin` is sent at all and the browser blocks every
call — the safe default, since the API answers with an account's whole file
index. See [ADR-017](docs/decisions/ADR-017-dashboard-and-observability.md)
and [dashboard/README.md](dashboard/README.md).

### Running the whole thing in containers

From the repository root:

```powershell
docker compose -f docker/docker-compose.yml --project-directory . `
    --env-file .env --profile demo up -d --build
```

That is the database, the server and the dashboard. Open
<http://127.0.0.1:8081> and register an account; the API is on port 8080 if
you want it directly. A host-built client syncs against it exactly as it
does against a host-built server.

Without `--profile demo` the same file starts PostgreSQL alone, which is
still the development workflow — nothing about it has changed.

Only the server is containerised. The client's one watcher backend is
`ReadDirectoryChangesW`, so it does not build on Linux yet; `cmake` defaults
`SYNCBOX_BUILD_CLIENT` to off anywhere but Windows. The first image build
compiles Boost, OpenSSL and libpq from source and takes a while; later ones
reuse a BuildKit cache.

See [docker/README.md](docker/README.md) and
[ADR-018](docs/decisions/ADR-018-container-images.md).

### Checking a server from the client

```powershell
syncbox-client ping 127.0.0.1 --port 8080
syncbox-client ping 127.0.0.1 --port 8080 --json
```

Exit codes: `0` up, `1` reachable but unhealthy, `2` unreachable. This is the
client's whole transport exercised end to end — connection, timeout, retry and
JSON decoding — so it is the first thing to run when sync is not working.

The transport underneath reuses one connection across requests and retries
transient failures with bounded exponential backoff and jitter. What it will
*not* do is replay a POST that carries no idempotency key: after a timeout the
client cannot tell whether the server already acted, and guessing wrong creates
a duplicate version. See
[ADR-011](docs/decisions/ADR-011-client-retry-and-idempotency.md).

### Measured performance

Driving the release binaries over loopback against the real server and
database: **100 MB uploads at 27 MiB/s and downloads at 140 MiB/s**, identical
content re-uploaded in 57 ms with zero chunks sent, end-to-end one-device-to-
another latency **277 ms**, server peak memory **38 MiB** and client peak
**23 MiB** while moving a 100 MiB file. Ten concurrent uploads all succeed, but
aggregate throughput peaks near five clients. The weakest number is small
files, at **39 ms each** — three round trips per 4 KB file, and the clearest
thing left to optimize. Full method, caveats and the unmeasured list in
[docs/08-performance/benchmark-results.md](docs/08-performance/benchmark-results.md).

## Repository layout

```
client/     C++ client: scanning, watching, hashing, local state, sync decisions
server/     C++ server: auth, metadata, transfer coordination, versioning, events
shared/     Code used by both: protocol types, models, utilities
dashboard/  React + TypeScript dashboard (Vite, Tailwind)
migrations/ PostgreSQL schema migrations
tests/      unit / integration / system suites
docker/     Dockerfiles and Compose configuration
docs/       Specification, architecture, ADRs, protocol and API documentation
```

## Platform support

Development targets Windows first; the filesystem watcher uses
`ReadDirectoryChangesW`. Platform-specific code is isolated behind the
`FileWatcher` interface (spec §11.2) so Linux (`inotify`) and macOS
(`FSEvents`) backends can be added without touching the sync engine.
See [ADR-001](docs/decisions/ADR-001-language-and-framework.md).

The **server** builds and runs on Linux today — that is what the container
image is — with GCC 13 held to the same `-Werror` bar as MSVC. The
**client** does not, and that same gap is why CI cannot yet run the 164
database-backed tests: a Linux job cannot configure the project without a
watcher backend. See
[ADR-018](docs/decisions/ADR-018-container-images.md).

## License

MIT — see [LICENSE](LICENSE).
