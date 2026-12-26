# Development environment setup (Windows)

Target: Windows 10/11 x64, MSVC v143, CMake + Ninja, vcpkg, Docker.
Rationale for these choices is in
[ADR-001](../decisions/ADR-001-language-and-framework.md).

## Disk space

Budget roughly **35 GB**. vcpkg's `buildtrees` directory is the largest
consumer — building Boost and OpenSSL from source needs ~20 GB of scratch,
most of which can be deleted afterwards.

If your `C:` drive is short on space, put vcpkg on another drive and set
`VCPKG_ROOT` accordingly (below). The Visual Studio *installation* can also be
redirected with `--installPath`, but its shared components and the Windows SDK
always go to `C:` and need ~3 GB there.

## 1. Visual Studio 2022 Build Tools

The C++ workload only — the full IDE is not required.

```powershell
winget install --id Microsoft.VisualStudio.2022.BuildTools `
  --accept-package-agreements --accept-source-agreements `
  --override "--quiet --wait --norestart --nocache --installPath D:\VS\BuildTools --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621"
```

Verify — this must print an installation path:

```powershell
& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" `
  -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
  -format value -property installationPath
```

The Windows SDK is a separate component and finishes after the compiler. Both
are required; `cl.exe` alone cannot link a Windows program.

## 2. CMake and Ninja

```powershell
winget install --id Kitware.CMake --accept-package-agreements --accept-source-agreements
winget install --id Ninja-build.Ninja --accept-package-agreements --accept-source-agreements
```

CMake 3.25 or newer is required (`CMakePresets.json` uses schema version 6).

## 3. vcpkg

```powershell
git clone https://github.com/microsoft/vcpkg.git D:\vcpkg
D:\vcpkg\bootstrap-vcpkg.bat -disableMetrics

[Environment]::SetEnvironmentVariable('VCPKG_ROOT','D:\vcpkg','User')
New-Item -ItemType Directory -Force D:\vcpkg\bincache | Out-Null
[Environment]::SetEnvironmentVariable('VCPKG_DEFAULT_BINARY_CACHE','D:\vcpkg\bincache','User')
```

`VCPKG_ROOT` must be set — `CMakePresets.json` reads it to locate the toolchain
file. Open a new shell afterwards so the variable is visible.

Dependencies are **not** installed by hand. They are declared in `vcpkg.json`
and installed automatically on the first CMake configure.

## 4. Docker Desktop

Needed from milestone M3 for PostgreSQL. Install from docker.com, then:

```powershell
cd <repo root>
copy .env.example .env     # edit POSTGRES_PASSWORD to a long random value
docker compose -f docker/docker-compose.yml --env-file .env up -d
docker compose -f docker/docker-compose.yml ps    # postgres should be healthy
```

Postgres binds to `127.0.0.1:5432` only, so it is not reachable from the
network.

## 5. Build

The presets use the Ninja generator, which needs the MSVC developer
environment loaded first. `scripts/dev-shell.ps1` does that — **dot-source** it
so it applies to your current session:

```powershell
. .\scripts\dev-shell.ps1      # note the leading dot and space
cmake --preset windows-debug
cmake --build --preset windows-debug
ctest --preset windows-debug
```

It prints the toolset, `VCPKG_ROOT`, cmake and ninja paths it resolved, so a
missing piece is obvious immediately. Run it once per terminal session.

The first configure builds every vcpkg dependency from source and will take
considerably longer than later ones. Results are cached in
`VCPKG_DEFAULT_BINARY_CACHE`, so a clean rebuild of the project itself is fast.

---

If a step fails, see
[troubleshooting.md](troubleshooting.md) — it records the problems hit while
setting this environment up and what was done instead.
