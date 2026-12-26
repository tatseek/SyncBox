# ADR-001: Language, toolchain and initial platform

## Status

Accepted — 2026-12-27

## Context

SyncBox needs a language and toolchain for a filesystem-watching client and a
networked server, plus a decision about which operating system to target first.

The specification (§6) fixes C++20, Boost.Asio/Beast, CMake, PostgreSQL, SQLite
and GoogleTest, and proposes Linux as the initial platform with `inotify` as the
watcher backend (§11.2).

Two facts about the development environment changed the platform half of that:

- The only available development machine runs **Windows 11**.
- The specification names technologies but **no C++ libraries or dependency
  manager** for several of them (SHA-256, Argon2id, PostgreSQL access, JSON,
  logging). On Windows, assembling Boost + OpenSSL + libpqxx + GoogleTest by
  hand is a significant cost.

## Decision

1. **C++20 with MSVC v143** (Visual Studio 2022 Build Tools) as the primary
   compiler. CMake 3.25+ with Ninja; `CMakePresets.json` drives configuration.
2. **vcpkg in manifest mode** (`vcpkg.json`, pinned `builtin-baseline`) for all
   third-party dependencies, so the dependency set is reproducible and declared
   in the repository.
3. **Windows is the first target platform**, not Linux. The filesystem watcher
   backend is `ReadDirectoryChangesW`.
4. The `FileWatcher` abstraction from §11.2 is introduced **before** any backend
   is written, so the sync engine never depends on a platform mechanism.
5. **PostgreSQL runs in Docker** from the start; the server itself runs natively
   on Windows during development.

Concrete library choices filling the gaps in §6:

| Need | Library | Notes |
|---|---|---|
| SHA-256, TLS | OpenSSL | streaming `EVP_Digest*` API satisfies NFR-03 |
| JSON | nlohmann/json | named in §6 |
| Logging | spdlog | §6 names none; NFR-06 requires structured logs |
| CLI parsing | CLI11 | header-only |
| Tests | GoogleTest | named in §6 |
| Client database | SQLite | named in §6 |
| Server database | libpqxx | C++ client for PostgreSQL |
| Password hashing | argon2 | §16.1 requires Argon2id |
| Networking | Boost.Asio / Boost.Beast | granular vcpkg ports, not all of Boost |

## Alternatives considered

- **WSL2, following the spec exactly.** Closest match to the written design and
  gives `inotify` immediately. Rejected because the client would watch a Linux
  filesystem rather than the one the developer actually uses, which hides the
  Windows-specific problems (case-insensitivity, file locking, path length)
  until much later. Those problems are cheaper to face in M1 than in M6.
- **MinGW-w64 / clang instead of MSVC.** Rejected: vcpkg's Windows triplets and
  binary caching are best supported on MSVC, and `ReadDirectoryChangesW` work is
  simpler against the Microsoft SDK headers.
- **Conan instead of vcpkg.** Comparable; vcpkg chosen for tighter MSVC and
  CMake-preset integration.
- **Rust or Go.** Would reduce memory-safety and concurrency risk, but the
  project's stated purpose (§1) is to demonstrate C++ systems programming.

## Consequences

**Improves**

- Development happens on the machine and filesystem that is actually available.
- Cross-platform assumptions are tested early rather than assumed.
- One command (`cmake --preset windows-debug`) produces a complete build.

**Becomes more complex**

- The watcher backend diverges from the specification text on day one; §11.2
  must be read as "start with the host platform", not "start with Linux".
- `ReadDirectoryChangesW` is harder to use correctly than `inotify`: it is
  per-directory-handle, requires overlapped I/O, and silently overflows its
  buffer under bursts (`ERROR_NOTIFY_ENUM_DIR`). This raises the importance of
  the periodic rescan already required by §11.3 — it is load-bearing, not a
  safety net.
- NTFS is case-insensitive and case-preserving. The client cannot distinguish
  `README.md` from `readme.md`, so the path model must be decided now rather
  than deferred as §14.1 suggests. Tracked separately in ADR-005.
- Building the Linux Docker image for the server (§21) becomes an M7 task
  rather than a side effect of local development.
- Windows path limits (260 characters unless long paths are enabled) and
  mandatory file locking will need explicit handling in the Safe File Applier
  (§7.1 item 10).

## References

- `docs/PROJECT_SPECIFICATION.md` §6, §11.2, §14.1, §21
- `vcpkg.json`, `CMakePresets.json`
