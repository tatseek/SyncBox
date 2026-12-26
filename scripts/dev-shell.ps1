<#
.SYNOPSIS
    Enters the MSVC x64 developer environment in the current PowerShell session.

.DESCRIPTION
    The CMake presets use the Ninja generator, which does not set up the MSVC
    environment by itself: cl.exe, the Windows SDK headers and the linker are
    only reachable once the Visual Studio developer environment is loaded.

    Dot-source this script, then use cmake normally:

        . .\scripts\dev-shell.ps1
        cmake --preset windows-debug
        cmake --build --preset windows-debug
        ctest --preset windows-debug

    Dot-sourcing matters -- running it as `.\scripts\dev-shell.ps1` would set
    the environment in a child process that exits immediately.
#>

$ErrorActionPreference = 'Stop'

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Install Visual Studio Build Tools (see docs/development/setup.md)."
}

$vsPath = & $vswhere -all -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath -format value | Select-Object -First 1

if (-not $vsPath) {
    throw "No Visual Studio installation with the C++ toolset was found. See docs/development/setup.md."
}

$devShell = Join-Path $vsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
if (-not (Test-Path $devShell)) {
    throw "DevShell module missing at $devShell"
}

Import-Module $devShell
# The VS developer-command batch prints a harmless
# "'vswhere.exe' is not recognized" line from a child cmd process. PowerShell
# redirection cannot reach it, so it is left visible rather than faked away.
Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation `
    -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

# Enter-VsDevShell REPLACES PATH rather than extending it, which drops cmake
# and ninja. Merge the machine and user PATH back in, keeping the MSVC entries
# first and discarding duplicates.
$merged = @($env:Path, [Environment]::GetEnvironmentVariable('Path', 'Machine'),
            [Environment]::GetEnvironmentVariable('Path', 'User')) -join ';'
$seen = [System.Collections.Generic.HashSet[string]]::new(
            [StringComparer]::OrdinalIgnoreCase)
$env:Path = ($merged -split ';' |
             Where-Object { $_ -and $seen.Add($_.TrimEnd('\')) }) -join ';'

# vcpkg: the presets read $env:VCPKG_ROOT to locate the toolchain file.
if (-not $env:VCPKG_ROOT) {
    $env:VCPKG_ROOT = [Environment]::GetEnvironmentVariable('VCPKG_ROOT', 'User')
}
if (-not $env:VCPKG_ROOT) {
    throw "VCPKG_ROOT is not set. See docs/development/setup.md."
}

# Must be restored too. Without it vcpkg silently falls back to
# %LOCALAPPDATA%\vcpkg\archives, misses the existing cache, and recompiles
# every port -- roughly 13 minutes, plus ~71 MB written to C:.
if (-not $env:VCPKG_DEFAULT_BINARY_CACHE) {
    $env:VCPKG_DEFAULT_BINARY_CACHE =
        [Environment]::GetEnvironmentVariable('VCPKG_DEFAULT_BINARY_CACHE', 'User')
}
if ($env:VCPKG_DEFAULT_BINARY_CACHE -and
    -not (Test-Path $env:VCPKG_DEFAULT_BINARY_CACHE)) {
    New-Item -ItemType Directory -Force $env:VCPKG_DEFAULT_BINARY_CACHE | Out-Null
}

Write-Host "MSVC x64 environment ready." -ForegroundColor Green
Write-Host "  toolset    : $(((Get-Command cl.exe).Source))"
Write-Host "  VCPKG_ROOT : $env:VCPKG_ROOT"
if ($env:VCPKG_DEFAULT_BINARY_CACHE) {
    Write-Host "  bincache   : $env:VCPKG_DEFAULT_BINARY_CACHE"
} else {
    Write-Warning "VCPKG_DEFAULT_BINARY_CACHE is unset -- vcpkg will cache to C:"
}

foreach ($tool in 'cmake', 'ninja') {
    $found = Get-Command $tool -ErrorAction SilentlyContinue
    if ($found) { Write-Host "  $($tool.PadRight(11)): $($found.Source)" }
    else { Write-Warning "$tool is not on PATH -- see docs/development/setup.md" }
}
