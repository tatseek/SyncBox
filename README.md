# SyncBox

A cross-platform file synchronization system built with C++20. SyncBox keeps a
selected directory consistent across multiple devices through a central server.

**Status:** early development — milestone M0 (foundation). The client and server
are skeletons; no synchronization is implemented yet.

See [docs/PROJECT_SPECIFICATION.md](docs/PROJECT_SPECIFICATION.md) for the full design.

---

## What works today

| Component | State |
|---|---|
| Build system (CMake + vcpkg) | working |
| `syncbox-client` | skeleton — parses arguments, logs, exits |
| `syncbox-server` | skeleton — parses arguments, logs, exits |
| Unit tests (GoogleTest) | 3 smoke tests passing |
| Toolchain verified | MSVC 19.44, Windows SDK 10.0.22621, CMake 4.5.2, Ninja 1.13.2 |
| Everything else | not started |

Nothing in this table is a claim about synchronization behaviour. Features are
added milestone by milestone and this README is updated to match.

## Requirements

- **Windows 10/11 x64** (primary development target; Linux supported by the build, untested)
- **Visual Studio 2022 Build Tools** with the C++ workload (MSVC v143)
- **CMake 3.25+** and **Ninja**
- **vcpkg**, with the `VCPKG_ROOT` environment variable set
- **Docker Desktop** — for PostgreSQL from milestone M3 onward

## Building

```powershell
. .\scripts\dev-shell.ps1        # loads MSVC env; dot-source it, once per terminal
cmake --preset windows-debug      # first run also builds vcpkg dependencies
cmake --build --preset windows-debug
ctest --preset windows-debug
```

Binaries are written to `build/windows-debug/bin/`.

The first configure downloads and compiles all vcpkg dependencies and can take
a while. Subsequent configures reuse the binary cache.

## Running

```powershell
.\build\windows-debug\bin\syncbox-server.exe --port 8080
.\build\windows-debug\bin\syncbox-client.exe --root C:\path\to\sync\folder
```

## Repository layout

```
client/     C++ client: scanning, watching, hashing, local state, sync decisions
server/     C++ server: auth, metadata, transfer coordination, versioning, events
shared/     Code used by both: protocol types, models, utilities
dashboard/  React + TypeScript management UI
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

## License

MIT — see [LICENSE](LICENSE).
