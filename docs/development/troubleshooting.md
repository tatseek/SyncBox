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
