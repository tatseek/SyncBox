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

A developer command prompt is **not** required — CMake locates MSVC through the
preset's `architecture` setting.

```powershell
cmake --preset windows-debug
cmake --build --preset windows-debug
ctest --preset windows-debug
```

The first configure builds every vcpkg dependency from source and will take
considerably longer than later ones. Results are cached in
`VCPKG_DEFAULT_BINARY_CACHE`, so a clean rebuild of the project itself is fast.

## Troubleshooting

**`Could not find toolchain file ... vcpkg.cmake`**
`VCPKG_ROOT` is unset in this shell. Check with `$env:VCPKG_ROOT`; open a new
terminal if you set it in the step above.

**`No CMAKE_CXX_COMPILER could be found`**
The Build Tools install did not complete, or the Windows SDK component is
missing. Re-run the `vswhere` check in step 1.

**vcpkg fails with a disk-space error**
`buildtrees` filled the drive. `Remove-Item -Recurse -Force D:\vcpkg\buildtrees`
is safe — it is scratch space and will be recreated.

**`ninja: command not found`**
Ninja is not on `PATH`. Re-open the terminal after installing it.
