# Troubleshooting and deviations

Problems hit while building SyncBox, and what was decided instead. Each entry
records the **symptom**, the **cause**, and the **choice taken** — so a decision
made once under time pressure is not silently re-litigated later.

[setup.md](setup.md) describes only the route that works. This document is the
record of how that route was arrived at.

---

## Environment setup

### vcpkg: `failed to unpack tree object` on the first configure

**Date:** 2026-12-27 · **Status:** resolved

**Symptom**

```
error: ... read-tree -- eedad562... failed with exit code 128
fatal: failed to unpack tree object eedad562cc6fc2825e8cfd74e79cfe1959293106
D:\vcpkg\.git: note: vcpkg was cloned as a shallow repository.
note: while checking out port boost-cmake with git tree eedad562...
note: while loading boost-cmake@1.92.0
```

Followed by cascading errors that are **not** the real fault and can be ignored:
`CMake was unable to find a build program corresponding to "Ninja"` and
`CMAKE_CXX_COMPILER not set, after EnableLanguage`. CMake never reached compiler
detection because vcpkg aborted during toolchain setup.

**Cause**

vcpkg was cloned with `git clone --depth 1`. Manifest mode resolves every port
at the pinned `builtin-baseline` commit, which requires checking out git trees
from history. A shallow clone has exactly one commit and none of those trees.

**Chosen fix**

Convert the existing clone in place rather than re-cloning:

```powershell
git -C D:\vcpkg fetch --unshallow
```

Restored full history (32,115 commits) and the configure proceeded.

**Alternatives rejected**

- *Delete and re-clone without `--depth`.* Same end state, more download, and
  discards the already-bootstrapped `vcpkg.exe`.
- *Drop `builtin-baseline` from `vcpkg.json` so a shallow clone suffices.*
  Rejected: the pinned baseline is what makes the dependency set reproducible.
  Trading reproducibility for clone size is the wrong way round.

**Consequence for setup.md:** clone vcpkg with no `--depth` flag.

---

### Disk: C: too small for the default toolchain layout

**Date:** 2026-12-27 · **Status:** resolved

**Symptom**

C: had 9.1 GB free. Visual Studio Build Tools' C++ workload needs ~7–9 GB, and
vcpkg's `buildtrees` needs ~20 GB of scratch to compile Boost and OpenSSL.

**Chosen fix**

Everything that can be relocated went to D: (264 GB free):

- Build Tools installed with `--installPath D:\VS\BuildTools`
- vcpkg cloned to `D:\vcpkg`, with `VCPKG_DEFAULT_BINARY_CACHE=D:\vcpkg\bincache`

Roughly 3 GB still lands on C: regardless — the Windows SDK
(`C:\Program Files (x86)\Windows Kits`) and the VS package cache
(`C:\ProgramData\Microsoft\VisualStudio\Packages`) are not relocatable.

**Alternatives rejected**

- *Free space on C: first.* Doesn't scale — `buildtrees` grows with every new
  dependency added in later milestones.

**Consequence for setup.md:** budget ~35 GB, and put vcpkg on a roomy drive.

---

### CMake: `No CMAKE_CXX_COMPILER could be found` after vcpkg succeeds

**Date:** 2026-12-27 · **Status:** resolved

**Symptom**

vcpkg installs every dependency successfully, then configure dies immediately:

```
-- Running vcpkg install - done
-- The CXX compiler identification is unknown
CMake Error at CMakeLists.txt:4 (project):
  No CMAKE_CXX_COMPILER could be found.
```

**Cause**

`CMakePresets.json` sets `"architecture": { "value": "x64", "strategy": "external" }`.
`external` tells CMake that the caller has already prepared the toolchain
environment. The Ninja generator does not load the MSVC environment on its own,
so `cl.exe`, the Windows SDK headers and the linker are unreachable unless
`vcvars64.bat` has run in that shell.

This is not specific to the `external` strategy — Ninja plus MSVC always needs
the developer environment. The Visual Studio generator would not, but it is
slower and vcpkg targets Ninja.

**Chosen fix**

`scripts/dev-shell.ps1`, dot-sourced once per terminal:

```powershell
. .\scripts\dev-shell.ps1
cmake --preset windows-debug
```

It locates the toolset with `vswhere`, enters the developer environment through
`Microsoft.VisualStudio.DevShell.dll`, restores `VCPKG_ROOT`, and prints what it
resolved so a missing component is visible at once.

**Two traps it works around**

- `Enter-VsDevShell` **replaces** `PATH` instead of extending it, which drops
  `cmake` and `ninja`. The script merges the machine and user `PATH` back in,
  MSVC entries first, duplicates removed.
- The VS developer-command batch emits a spurious
  `'vswhere.exe' is not recognized` line on startup. It is harmless and can be
  ignored. It cannot be suppressed with `2>$null`, because it is written by a
  child `cmd` process that PowerShell's redirection does not reach; the script
  still prints the toolset path it resolved, which is the line that matters.

**Alternatives rejected**

- *Switch the generator to `Visual Studio 17 2022`.* CMake would find MSVC
  unaided, but builds are slower and it diverges from vcpkg's default.
- *Hard-code `CMAKE_CXX_COMPILER` to the `cl.exe` path.* Does not work —
  `cl.exe` also needs `INCLUDE`, `LIB` and `LIBPATH`, which only vcvars sets.
- *Require a "x64 Native Tools Command Prompt".* Works, but depends on the
  developer remembering, and gives no diagnostics when they forget.

**Consequence for setup.md:** the build section dot-sources the script first.

---

### CMake: `Could not find toolchain file: /scripts/buildsystems/vcpkg.cmake`

**Date:** 2026-12-27 · **Status:** resolved

**Symptom**

The toolchain path is missing its prefix, and CMake additionally complains that
the cache must be deleted.

**Cause**

`VCPKG_ROOT` was set with `[Environment]::SetEnvironmentVariable(..., 'User')`,
which writes the registry but does **not** update already-running processes.
The preset's `$env{VCPKG_ROOT}` expanded to an empty string in a shell started
before that point. The bad value was then cached in `CMakeCache.txt`, so the
error persisted after the environment was fixed.

**Chosen fix**

Open a new terminal (or let `scripts/dev-shell.ps1` repopulate `VCPKG_ROOT`
from the user environment), and delete the poisoned build directory:

```powershell
Remove-Item -Recurse -Force build\windows-debug
```

A changed `CMAKE_TOOLCHAIN_FILE` is not something CMake can reconcile in place.

---

### vcpkg recompiles every port on a clean build (13 min instead of 20 s)

**Date:** 2026-12-27 · **Status:** resolved

**Symptom**

A clean configure took **774 s** and recompiled all 75 ports, even though a
populated binary cache existed at `D:\vcpkg\bincache`. `buildtrees` timestamps
confirmed recompilation rather than restore. Afterwards an identical 71 MB /
75-package cache appeared at `%LOCALAPPDATA%\vcpkg\archives`.

**Cause**

`scripts/dev-shell.ps1` restored `VCPKG_ROOT` but not
`VCPKG_DEFAULT_BINARY_CACHE`. Both were set as *user* environment variables, so
neither reaches a shell that started earlier. With the variable unset, vcpkg
does not fail — it silently falls back to its default cache under
`%LOCALAPPDATA%`, finds it empty, rebuilds everything, and writes a second copy
of the cache to `C:`. That is doubly wrong here, because `C:` is the drive the
D: layout exists to protect.

The silence is the trap: there is no warning that the configured cache was not
consulted.

**Chosen fix**

`dev-shell.ps1` now restores `VCPKG_DEFAULT_BINARY_CACHE` alongside
`VCPKG_ROOT`, creates the directory if absent, prints it, and warns when it is
unset. The duplicate cache on `C:` was deleted.

Measured afterwards:

```
Restored 75 package(s) from D:\vcpkg\bincache in 1.8 s
All requested installations completed successfully in: 10 s
-- Configuring done (19.8s)
```

**774 s → 19.9 s**, and nothing written to `C:`.

**Alternatives rejected**

- *Rely on the user environment variable alone.* That is exactly what failed:
  it is invisible to any shell started before it was set.
- *Set the cache path in `CMakePresets.json`.* vcpkg reads the environment, not
  CMake cache variables, for binary-cache configuration.

**Note:** `D:\vcpkg\buildtrees` (~2.1 GB) is scratch and safe to delete at any
time. The binary cache, not buildtrees, is what makes rebuilds fast.

---

### libpqxx: `LNK2005 ... basic_string_view ... already defined in pqxx.lib`

**Symptom.** Linking anything that uses both libpqxx and `std::string_view`
fails with a wall of duplicate-symbol errors:

```
pqxx.lib(pqxx.dll) : error LNK2005: "public: ... basic_string_view<char>::substr(...)"
    already defined in syncbox_server_lib.lib(url.cpp.obj)
```

`url.cpp` does not include a single libpqxx header, which is the clue.

**Cause.** libpqxx 8's Windows DLL applies `PQXX_LIBEXPORT`
(`__declspec(dllexport)`) to classes that hold `std::` members. MSVC then
exports the implicitly instantiated std template members as real symbols in
`pqxx.lib`. Every other object file carries its own COMDAT copies of those
same inline functions, which the linker would normally fold -- but it cannot
fold a COMDAT against a hard exported symbol.

This is not a consumer misconfiguration. The vcpkg target already defines
`PQXX_SHARED` correctly, so our side is compiling with `dllimport`; the
duplicates come out of the DLL itself.

**Chosen fix.** Build only libpqxx statically, via the overlay triplet in
[`triplets/x64-windows-syncbox.cmake`](../../triplets/x64-windows-syncbox.cmake):

```cmake
set(VCPKG_LIBRARY_LINKAGE dynamic)
if(PORT STREQUAL "libpqxx")
    set(VCPKG_LIBRARY_LINKAGE static)
endif()
```

Static linkage removes the dllexport entirely, so the duplicates go back to
being ordinary COMDATs. The CRT stays dynamic, so nothing else changes.

**Cost.** Changing the triplet name invalidates every vcpkg ABI hash, so all
ports rebuild once. Afterwards the binary cache covers the new triplet and
configures are fast again.

**Alternatives rejected.**

- `/FORCE:MULTIPLE`. Works, and is what most search results suggest. Rejected
  because it applies to the whole link and would silently hide a genuine
  duplicate-definition bug for the rest of the project's life.
- Switching everything to `x64-windows-static`. Also fixes it, but makes the
  CRT static too, which means `/MT` everywhere and a different set of runtime
  problems for no benefit here.
- Keeping pqxx out of the test binaries. Not possible: the collision is
  between pqxx and *any* object using `std::string_view`, which includes
  GoogleTest.

---

### CMake: stale cache after changing the vcpkg triplet

**Symptom.** After editing the triplet, configure fails with errors that do
not match reality:

```
IMPORTED_LOCATION not set for imported target "PostgreSQL::PostgreSQL" configuration "Debug".
Target "syncbox_shared" links to OpenSSL::Crypto but the target was not found.
```

Both libraries are installed and correct on disk.

**Cause.** `CMakeCache.txt` holds `find_library` results from the previous
triplet, pointing into `vcpkg_installed/x64-windows/`. Those paths still
exist, so the cached entries are never re-searched, and the build ends up
half-resolved against two different triplet trees.

**Fix.** Delete the build directory and configure fresh. A triplet change is
not an incremental change.

```powershell
Remove-Item -Recurse -Force build\windows-debug, build\windows-release
cmake --preset windows-debug
```

This is the same class of problem as the `VCPKG_ROOT` cache issue above: when
CMake reports that something installed is missing, suspect the cache before
the package.

---

## Repository and tooling

### git: `.gitignore` silently excluded a source directory

**Date:** 2026-12-28 · **Status:** resolved

**Symptom**

M5 added `server/include/syncbox/storage/` and `server/src/storage/`. Both
compiled locally and both were missing from `git status`, so a commit would
have pushed a tree that does not build.

```
$ git check-ignore -v server/include/syncbox/storage/blob_store.hpp
.gitignore:29:storage/	server/include/syncbox/storage/blob_store.hpp
```

**Cause**

The entry was written as `storage/`, meaning the server's runtime blob
directory. A gitignore pattern containing no slash other than a trailing one
matches a directory of that name **at any depth**, so it also matched the C++
source directory added five months later.

The same was true of `logs/`.

**Chosen fix**

Anchor both to the repository root:

```gitignore
/storage/
/logs/
```

**Why this was nearly missed**

Nothing warns. The build was green, the tests passed, and `git status` simply
did not mention the files. The check that found it is worth keeping:

```bash
find client server shared tests -type f \( -name '*.cpp' -o -name '*.hpp' \) \
  | while read f; do git check-ignore -q "$f" && echo "IGNORED: $f"; done
```

**Rule taken from it:** an ignore rule for a *runtime* directory is always
anchored. Only patterns meant to match everywhere (`*.obj`, `.vs/`) are left
unanchored.

---

### CI: red on both jobs from M1 until M7

**Date:** 2026-12-28, fixed 2026-12-30 · **Status:** resolved

Every run of `.github/workflows/ci.yml` failed from `af1f93f` until the fix.
Both jobs failed, for three unrelated reasons, and the red was constant long
enough to stop being informative.

**Cause 1 — C4864, a warning the local toolset does not have**

```
server/src/db/repo_content.cpp(35): error C2220: the following warning is treated as an error
server/src/db/repo_content.cpp(35): warning C4864: expected 'template' keyword before dependent template name
```

Not a toolchain quirk to be suppressed: the code was wrong, and the newer
compiler on `windows-latest` is right. Inside

```cpp
template <typename Row>
models::FileRecord read_file(const Row& row) {
    file.id = row[0].as<std::string>();   // row[0] has a dependent type
```

`row[0]` depends on `Row`, so `as` is a dependent template name and the
standard requires `row[0].template as<std::string>()`. MSVC 19.44 accepts the
short form silently and has no C4864 at all, so `/w14864` does not reproduce
it locally -- the warning simply does not exist in that toolset.

Fixed at 38 sites across `repo_content.cpp`, `repo_identity.cpp` and
`repo_sync.cpp`. `repo_transfer.cpp` and `repo_insight.cpp` were already
written the correct way, which is why the error named only the other three.

The general rule, worth remembering because the wrong form compiles on MSVC:
**inside a template, a member template call on a dependent object needs
`.template`.**

**Cause 2 — formatting had never been run**

`clang-format --dry-run --Werror` rejected 103 of 125 files. The repository
had a `.clang-format` and a CI job enforcing it, but nothing had ever been run
against it, so the job had never once passed.

Fixing it meant deciding what the style actually is, because Google's defaults
fight two habits the code uses deliberately:

| Conflict | Resolution |
|---|---|
| `case X: return "y";` on one line, aligned into a table | `AllowShortCaseLabelsOnASingleLine: true`. The one-line form is kept; the manual column alignment is lost, because clang-format has no option to preserve it. Accepted -- the formatter is the authority, and the table still reads as one. |
| `IncludeBlocks: Regroup` interleaving `<spdlog/spdlog.h>` with `<algorithm>` | Explicit `IncludeCategories`: standard library, then third-party, then `"syncbox/..."`. Without them every angled include lands in one block. |
| `public:` moved from column 0 to column 2 | `AccessModifierOffset: -4`, matching how every header was written. The previous `-2` was inherited from Google's 2-space indent and had never been reconciled with this project's 4. |

Then `clang-format -i $(git ls-files '*.cpp' '*.hpp')`: 100 files, net 229
lines shorter.

**Cause 3 — the test step ran a preset the job never configured**

```yaml
- run: cmake --preset windows-release
- run: cmake --build --preset windows-release
- run: ctest --preset windows-debug      # configured release, tested debug
```

`CMakePresets.json` had no `windows-release` *test* preset, so the release
build could not be tested through a preset at all. Added one; CI now tests
what it built, and `ctest --preset windows-release` works locally too.

**What CI still does not cover, and why that is now visible**

164 of 549 tests need PostgreSQL and skip themselves without
`SYNCBOX_TEST_DATABASE_URL`, which CI does not set. The trap is that **ctest
counts a skipped test as passed**: a single `ctest` run reports

```
100% tests passed out of 549
```

while a third of them never executed. So the workflow runs `-L unit` and
`-L integration` as separate steps and writes the real numbers to the job
summary. The tick is honest about what is behind it.

Getting a database into CI is not cheap. Windows runners cannot run Linux
service containers, and a Linux job would need the client to build there
first -- `windows_file_watcher.cpp` is compiled unconditionally, so that is
the cross-platform watcher work, not a CI change.

**Local verification remains the real gate**

```powershell
. .\scripts\dev-shell.ps1
cmake --build --preset windows-debug;   ctest --preset windows-debug
cmake --build --preset windows-release; ctest --preset windows-release
```

Both configurations, with `SYNCBOX_TEST_DATABASE_URL` set, before every
commit. CI is a second opinion, not the first.

---

## Client state and the sync engine

### SQLite: a column typed INTEGER that holds a string id

**Symptom.** `put_transfer` failed on the first insert, with no obvious cause
in the statement.

**Cause.** `transfer_state.operation_id` was declared `INTEGER NOT NULL` while
the code binds the operation's stable string id. SQLite's type affinity is
permissive enough that this is not always an error, which is exactly why it
was easy to write and awkward to read back.

**Fix.** The column is `TEXT`, keyed on the same identity the queue uses. The
unit test now prints the store's error message on failure rather than only
asserting success, which is what turned a silent `false` into a diagnosis.

**Status: resolved.**

---

### The engine downloaded over an unsaved local edit

**Symptom.** Two integration tests expected a conflict and got none: the
losing edit had simply vanished, and the pass reported a clean download.

**Cause.** A pass pulls before it pushes. Applying an incoming version wrote
straight over the file on disk, so a local edit made since the last pass —
one that exists nowhere else — was destroyed before the scan could ever see
it. The tests were written expecting the *server* to detect the conflict,
which it never got the chance to do.

This was a genuine data-loss bug, found only because the test asserted on the
contents of both directories rather than on the number of requests made.

**Fix.** Before writing an incoming version, the engine compares the file on
disk to the hash it recorded. If they differ it renames the local file to a
conflict name first; the scan later in the same pass uploads it as an ordinary
new file. The server-side `create_copy` path remains for the narrower race
where a commit lands between this device's pull and its push.

**Status: resolved.** Both routes are covered by
`SyncEngineTest.ConcurrentEditsKeepBothSides`.

---

### A conflict that re-created itself every pass

**Symptom.** Before the fix above was complete, an upload refused for a stale
base left the local file where it was and only forgot its record. The next
scan found an untracked file at an occupied path and uploaded it again,
producing a new conflict copy on every pass.

**Cause.** Forgetting a file does not change what is on disk. Convergence
needs the local tree to match the decision, not just the database.

**Fix.** On a conflict the local file is moved to the path the server actually
used, and recorded there. The original path is left empty for the version that
won, which is still waiting on the change feed.

**Status: resolved.**

---

### `idle()` is false on the pass right after an upload

Not a bug, but it reads like one. A device's own upload comes back to it on
the change feed, so the pass immediately after an upload reports
`events_received: 1` while doing no work. It is the pass after *that* which is
silent. A test asserting "nothing happened" has to allow for the settling
pass, or it fails for the wrong reason.

---

## The dashboard and its API

### PostgreSQL: a unique index would not have matched a null

Designed around rather than hit, and recorded because the failure would
have been silent and the fix is not obvious.

**The hazard.** `null = null` is null, not true, so a `UNIQUE` index treats
every row with a null in its key as distinct from every other. The
`sync_errors` deduplication key has three nullable columns, so a plain
unique index would have failed in exactly the cases deduplication matters
most: a device retrying a doomed pull -- which names no path -- would write
one row per attempt, and nothing would look broken.

**Fix.** `NULLS NOT DISTINCT` on the index (PostgreSQL 15+):

```sql
CREATE UNIQUE INDEX sync_errors_dedup_idx
    ON sync_errors (user_id, device_id, sync_root_id, relative_path, operation, kind)
    NULLS NOT DISTINCT
    WHERE resolved_at IS NULL;
```

The upsert's `ON CONFLICT` must then repeat both the column list **and** the
`WHERE resolved_at IS NULL` predicate. Without the predicate PostgreSQL
cannot pick the partial index as the arbiter, and the insert fails with
"no unique or exclusion constraint matching" instead of folding into the
open row.

Verified by `AnErrorWithNoPathDeduplicatesWithItself`, which would pass
against a broken index only if the test used a path.

### A keyset cursor that would have lost a second of history per page

Also designed around rather than hit. Worth recording because it would have
shown up only on busy accounts, and intermittently.

**The hazard.** Every other timestamp that crosses this API is seconds
(`models::UnixSeconds`), so a cursor carrying
`extract(epoch from created_at)::bigint` would have been the consistent
choice -- and wrong. The column stores microseconds; rebuilding the boundary
from whole seconds rounds down, and `(created_at, ...) < (boundary, ...)`
then excludes every row sharing that second, not just the ones already
shown.

**Fix.** Carry microseconds, and rebuild by integer arithmetic rather than
`to_timestamp()`, which takes a double and reintroduces the rounding:

```sql
timestamptz 'epoch' + $3::bigint * interval '1 microsecond'
```

`PagingNeverSkipsAndNeverRepeats` walks nine events across two sync roots in
pages of two and compares the whole sequence, which is what catches this;
asserting only on counts would not.

### nlohmann::json: iterating a temporary returned by value

**Symptom.** `json.exception.type_error.305` in a test, on a loop that looked
correct.

**Cause.** `Response::json()` returns `std::optional<json>` **by value**.
Writing `for (const auto& x : (*response->json())["files"])` destroys the
temporary at the end of the full expression, and the loop walks freed
memory.

**Fix.** Bind first: `const auto body = response->json();` then iterate
`(*body)["files"]`.

Hit once, while writing the M6 feed tests. Listed under the dashboard
because that is where the rule was applied deliberately: every test here
binds the body first, and the habit is worth keeping -- the broken form
compiles, and whether it crashes depends on the allocator.

### CORS: failures need the headers too

**The hazard.** It is natural to add CORS headers alongside a successful
response and stop there. A cross-origin response the browser cannot read is
indistinguishable from one that never arrived, so an expired session would
have surfaced in the dashboard as an unexplained connection failure rather
than a sign-in prompt.

**Fix.** `apply_cors` runs on every response, failures included, and the
request headers are copied out of the Beast request *before* the branch that
rejects a bad method or malformed target -- otherwise those two paths have no
Origin to match against. `Vary: Origin` goes on every response that consulted
the Origin header, so a shared cache cannot serve one origin's response to
another.

In development none of this is exercised: the Vite dev server proxies `/api`,
so the browser sees one origin. `--allow-origin` is only for pointing the app
at a server the proxy cannot front.

Seven `CorsTest` cases cover it, including an exact-match test
(`http://localhost:5173.evil.test` must not pass) and one asserting a 404
still carries the headers.

### `syncbox-server`: global options go before the subcommand

Not a bug. `syncbox-server migrate --database-url ...` fails with "the
following arguments were not expected"; the URL and `--migrations` are global
options, so they precede the subcommand:

```powershell
syncbox-server --database-url $env:DATABASE_URL --migrations .\migrations migrate
```

### Last-seen can be older than a device's own activity

Not a bug, but it reads like one on the devices page. `last_seen_at` is
stamped when a device refreshes its token, not on every sync, so a machine
synchronizing steadily with a valid access token shows an older last-seen
than the activity feed. Recorded in ADR-017 as an accepted gap; the activity
page is the accurate answer to "is this machine working".

---

## Containers and the Linux build

### GCC rejected three things MSVC had accepted

**Symptom.** The first Linux build of the server, in the container image,
failed under `-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror` with
three diagnostics from code that compiles clean under MSVC `/W4 /WX`:

```
server/src/auth/jwt.cpp:114: conversion from 'int' to 'unsigned char' may change value
server/src/db/repo_insight.cpp:311: comparison of integer expressions of different signedness
server/src/http/server.cpp:202: possibly dangling reference to a temporary
```

**Cause.** Two were real.

`constant_time_equals` accumulated into an `unsigned char`, but
`unsigned char ^ unsigned char` promotes to `int` first, so the `|=`
narrowed on every iteration. Harmless in practice — the value never exceeds
255 — but it is a conversion the compiler is right to point at.

`pqxx::result::size_type` is `int` on the Linux build of libpqxx and
unsigned on the Windows one. The comparison cast one side only, so it was
a mismatch on exactly one platform. Casting one side is never enough when
the other side's type is platform-dependent.

The third is a GCC false positive: `category()` returns a reference to a
static singleton, so binding it to a `static const auto&` does not dangle.
GCC cannot see that through the temporary `error_code` it is called on.

**Fix.** Accumulate in `unsigned int`; cast both sides of the comparison;
hold the `error_code` in its own static so the lifetime is visible.
Verified in both directions: the image builds clean, and the Windows suite
is still 549 of 549.

**The general point.** A second compiler found two latent defects in code
that had passed a strict warning bar for the whole project. That is the
argument for the Linux build existing at all, before any platform but
Windows ships.

### Docker Compose: `additional privileges requested: pass "--allow=fs.read=..."`

**Symptom.** `docker compose ... build` refuses to start:

```
additional privileges requested: pass "--allow=fs.read=docker\Dockerfile" to grant requested privileges
```

**Cause.** Compose v5 builds through BuildKit bake, which will not read a
build context outside the compose project directory without being asked.
The project directory defaults to the directory holding the compose file —
`docker/` — while the images are built from the repository root, which is
its parent.

**Fix.** Run from the repository root with `--project-directory .`, which
is what [docker/README.md](../../docker/README.md) documents. In a terminal
BuildKit asks once and you answer yes; with no terminal to ask — a script,
or CI — set `BUILDX_BAKE_ENTITLEMENTS_FS=0`.

`docker build -f docker/Dockerfile .` never had the problem: it is bake,
not BuildKit, that enforces this.

### The runtime image must not have an older glibc than the builder

**The hazard, designed around rather than hit.** The obvious way to shrink
the runtime stage is a smaller base — `debian:bookworm-slim` is less than
half of `ubuntu:24.04`. It would also break: bookworm carries glibc 2.36
and Ubuntu 24.04 links against 2.39. Nothing fails at build time. The image
builds, pushes, and dies on first exec with a `GLIBC_2.38 not found` that
names a symbol, not the mistake.

Both stages are therefore the same base. The size saving was not real
anyway: the vcpkg libraries are static, so the runtime stage installs no
libpq and no libssl.

### Deleting a user is not something the schema supports

**Found while clearing demo rows out of the development database.** There
is no account-deletion feature, and the foreign keys reflect that: removing
a user means deleting from `sync_errors`, `upload_sessions`,
`change_events`, nulling `files.current_version_id`, then `file_versions`,
`files`, `sync_roots`, `refresh_tokens`, `devices` and `blobs`, in that
order. Four separate constraints reject anything else, one at a time.

Not a defect — nothing in the product deletes an account, and a cascade
that silently erased a user's whole history would be worse. Recorded
because the next person to clear test data will hit the same four errors.

---

## Defects the system tests found

Both were found by writing the scenarios specification 18.3 and 18.4 ask
for, against code that had passed 549 other tests. Both are now fixed; the
record stays because the diagnosis is the useful part. See
[ADR-019](../decisions/ADR-019-utf8-paths-and-socket-timeouts.md).

### A non-ANSI filename crashes the client

**Symptom.** With a file named `doc-中文.txt` in the directory:

```
> syncbox-client scan D:\some\folder
[info] Scanning D:\some\folder
> echo $LASTEXITCODE
-1073740791
```

`0xC0000409` is an unhandled C++ exception terminating the process. No error
is printed, nothing is skipped, and the exception message -- "No mapping for
the Unicode character exists in the target multi-byte code page" -- is only
visible when a test harness catches it.

**Cause.** `RelativePath::relative_to` ends in `rel.generic_string()`, and
the scanner uses `generic_string()` in nine places. On Windows a
`std::filesystem::path` holds wide characters, and `generic_string()`
narrows to the **active code page**. Any character that code page cannot
represent -- CJK under a Western default, and a great deal else -- makes the
conversion throw `std::system_error`. Nothing on the path from
`Scanner::scan` upward catches it.

The reverse direction is wrong too, and silently so: `config_.root /
std::filesystem::path{relative}` in the engine, and the equivalent in
`RelativePath::to_absolute`, build a path **from** a narrow string, which
Windows also reads in the active code page. A correct UTF-8 path arriving
from the server is therefore reinterpreted and writes a file with a mangled
name rather than failing.

**Status: fixed.** UTF-8 is now the only narrow encoding the project uses
for a path. `syncbox/utilities/path_encoding.hpp` holds `to_utf8`,
`generic_utf8` and `from_utf8`, and all 31 conversion sites across
`client/src` and `shared/src` go through them.

One case is deliberately still broken: a path typed on the **command line**.
`argv` arrives in the active code page because the program has `main` rather
than `wmain`, so `syncbox-client upload <chinese-name>` still cannot address
the file, while scanning or syncing the same file works. That is a `wmain`
change, recorded here rather than silently fixed halfway.

Covered by `MultiDeviceTest.AFilenameOutsideTheActiveCodePageRoundTrips`
(CJK and mixed-script paths, two devices, through the server) and seven
`PathEncoding` unit tests including an astral-plane character, which is two
UTF-16 units on Windows and so catches anything counting units.

### The client has no working request timeout

**Symptom.** Take the server away while a client is uploading, and the
client's sync pass never returns. Observed with 257 of 2048 chunks
transferred, a `request_timeout` of three seconds, and no return after four
minutes.

**Cause.** `HttpClient` sets `stream->expires_after(config.request_timeout)`
before every read and write, which looks exactly right. But Beast documents
`basic_stream`'s timeouts as applying to **asynchronous** operations only:

> Timeouts may be specified for each logical asynchronous operation
> performing any reading, writing, or connecting.

Every call in `HttpClient` is synchronous -- `bhttp::write`, `bhttp::read`,
`stream->connect`. The timer is set and never consulted, so
`ClientConfig::request_timeout` and `connect_timeout` are inert. A connection
that goes quiet without sending a FIN blocks the client for as long as the
peer stays silent, which is forever.

A dead peer that closes cleanly is fine, which is why every other test
passes: the error arrives and the retry policy handles it. It is the
half-open connection -- a stopped in-process server, a dropped route, a NAT
table that forgot -- that hangs.

**Status: fixed.** `SO_RCVTIMEO` and `SO_SNDTIMEO` are set on the socket
once the connection is up, so no single read or write blocks longer than
`request_timeout`. One change covers every synchronous path, the streamed
download included. `connect_timeout` is enforced too, which needed an
asynchronous connect -- Beast's timer only works for those.

`request_timeout` is now documented as per-operation rather than
per-request. That is narrower than it used to claim and wider than it
actually did.

`RecoveryTest.TheServerRestartingMidUploadResumesRatherThanStartingOver`
runs with the rest of the suite and takes about 43 seconds: it interrupts a
2048-chunk upload, restarts the server, and checks that exactly 2048 chunk
PUTs were made in total -- not one chunk re-sent.

### A refused connection takes about two seconds on Windows loopback

**Measured, and not what anyone expects.** Connecting to a port nothing
listens on takes 2042-2065 ms to be reported -- the stack retries the SYN
before admitting the port is closed. Synchronous and asynchronous connects
were both measured; the latency is the same, so it is the platform rather
than the API.

It matters now that `connect_timeout` is enforced: set it below two seconds
and a refusal is reported as a timeout. That is literally correct and
rarely what the caller meant. Two tests that used 2000 ms were raised to
8000 ms for exactly this reason.

### Stopping an in-process server does not close its connections

**Worth knowing before reading the two above.** `HttpServer::stop()` closes
the acceptor and joins the workers, but the sockets of connections still
open are released only when the process exits. In production that is the
same thing. In a test it is not: the client keeps a pooled connection to a
server that will never answer and never hangs up.

That is why the timeout defect shows up here as an unbounded hang rather
than as a slow failure, and it is the reason the reproduction is a system
test rather than an integration one.

---

## Benchmarking on Windows

Problems hit while writing [`scripts/benchmark.ps1`](../../scripts/benchmark.ps1).
Each produced a number that looked plausible and was wrong, which is the worst
kind of measurement bug.

### A process's memory and CPU counters read zero after it exits

`PeakWorkingSet64` and `TotalProcessorTime` on a `System.Diagnostics.Process`
are read from the live process. Once it has exited they return **0**, and the
property access does not throw — so a benchmark that measures after
`WaitForExit()` prints "peak 0 MiB" and "cpu 0 s" and looks like it worked.

The first run of the harness reported every peak as 0 MiB. The fix was to poll
while the process is alive:

```powershell
$wall = [Diagnostics.Stopwatch]::StartNew()
$started = Start-Process ... -PassThru -NoNewWindow
while (-not $started.HasExited) {
    try {
        $started.Refresh()
        if ($started.WorkingSet64 -gt $peak) { $peak = $started.WorkingSet64 }
        $cpu = $started.TotalProcessorTime.TotalSeconds
    } catch { }
    Start-Sleep -Milliseconds 15
}
```

Wall time has the same trap in a quieter form: `ExitTime - StartTime` is
unreliable on a short-lived process. Use a `Stopwatch` instead.

The sampling interval is itself a limit. The metadata-only scan finishes in
46 ms, so its CPU time is reported as below resolution rather than as a
number — a sampled zero is not a measured zero, and the results document says
so rather than printing `0`.

### Uploading the same bytes three times measures deduplication, not transfer

The transfer phase takes a median of three runs. The first version uploaded
the *same file* three times to three paths; the server deduplicated runs 2 and
3, which completed in ~50 ms and dragged the median far below the real
transfer cost. Each run now generates fresh random content.

### Earlier phases contaminate a shared sync root

The "500 small files" phase reported **507** downloads, because files uploaded
by the earlier transfer phases were still in the same sync root and the pulling
device collected those too. Each phase that counts files now gets its own sync
root.

### `$ErrorActionPreference = 'Stop'` kills a harness that runs real binaries

Both SyncBox binaries log to stderr by design (stdout carries JSON — see the
spdlog entry above). With `Stop` in force, PowerShell treats the server's first
ordinary log line as a terminating error and the benchmark dies before it
measures anything. The harness uses `'Continue'` and checks exit codes
explicitly instead.

### Windows PowerShell 5.1 is not PowerShell 7

Three constructs written out of habit do not exist in 5.1, and all three are
parse or runtime errors rather than warnings:

| Used | Why it fails | Instead |
|---|---|---|
| `$a ?? $b` | null-coalescing is 7.0+ | an explicit `if` |
| `@{ k = if (...) {...} }` | `if` is not an expression | compute into a variable first |
| `[Security.Cryptography.RandomNumberGenerator]::Fill` | .NET Core only | `System.Random.NextBytes` |

### The benchmark needs its own database

It is run against `syncbox_bench`, created separately, not against the
development database — the small-file phase alone writes 500 files and 500
versions, and mixing that into the dev data makes the dashboard's own figures
meaningless.

---

## Watch list

Not yet hit, but likely. Recorded so the diagnosis is cheap if they appear.

### CMake 4.x versus older vcpkg ports

CMake **4.5.2** is installed. CMake 4.x removed compatibility with
`cmake_minimum_required(VERSION < 3.5)`, and ports that still declare an old
minimum fail to configure with:

```
Compatibility with CMake < 3.5 has been removed from CMake.
```

The vcpkg baseline here is recent (2026-11-30), so most ports are already
clean. If one is not, the intended fix is to set
`CMAKE_POLICY_VERSION_MINIMUM=3.5` for the vcpkg build rather than downgrading
CMake — downgrading would mean abandoning `CMakePresets.json` schema features
the project already uses.

### Windows path length

The Win32 default limit is 260 characters unless long paths are enabled.
`buildtrees` paths are deep, and SyncBox itself must sync arbitrary user
directories. Relevant both to vcpkg builds and later to the Safe File Applier
(spec §7.1 item 10).
