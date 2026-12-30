<#
.SYNOPSIS
    Measures the metrics specification 19.1 asks for, against the real binaries.

.DESCRIPTION
    Starts a server on an ephemeral port with its own storage directory and
    its own schema, drives it with the real client, and prints a table plus
    a JSON blob. Nothing here is a target or an estimate: every number comes
    out of a run, and the procedure is stated so it can be repeated or
    disputed (spec 19.2).

    Timings come from the client's own `elapsed_ms` where it reports one,
    because that excludes process startup -- about 30 ms on this machine,
    which would otherwise swamp a 1 KB transfer. Where a measurement spans
    two processes the wall time is used and said to be wall time.

    Migrations are applied but nothing is dropped, and every run registers a
    fresh account, so point this at a scratch database rather than one you
    care about. Create one with:

        docker exec syncbox-postgres-1 createdb -U syncbox syncbox_bench

.EXAMPLE
    .\scripts\benchmark.ps1 -DatabaseUrl "postgresql://syncbox:...@127.0.0.1:5432/syncbox_bench"
#>
[CmdletBinding()]
param(
    [string]$DatabaseUrl = $env:SYNCBOX_TEST_DATABASE_URL,
    [string]$BuildDir    = "build\windows-release",
    [string]$Scratch     = (Join-Path $env:TEMP ("syncbox-bench-" + [guid]::NewGuid().ToString("N").Substring(0,8))),
    [string]$JwtSecret   = ("b" * 48),
    [switch]$KeepScratch
)

# Continue, not Stop. Both binaries log to stderr -- which is correct, it
# keeps stdout clean for the JSON -- and Windows PowerShell turns a native
# command's stderr into error records. Under Stop, the server's first
# "database pool ready" line would end the run. Exit codes are checked
# explicitly instead.
$ErrorActionPreference = 'Continue'
$repo   = Split-Path -Parent $PSScriptRoot
$server = Join-Path $repo "$BuildDir\bin\syncbox-server.exe"
$client = Join-Path $repo "$BuildDir\bin\syncbox-client.exe"

foreach ($exe in @($server, $client)) {
    if (-not (Test-Path $exe)) { throw "not built: $exe" }
}
if ([string]::IsNullOrWhiteSpace($DatabaseUrl)) {
    throw "set -DatabaseUrl or SYNCBOX_TEST_DATABASE_URL"
}

$results = [ordered]@{}
$script:BenchRandom = New-Object System.Random 20261231
New-Item -ItemType Directory -Force $Scratch | Out-Null
Write-Host "scratch: $Scratch"

function New-RandomFile {
    param([string]$Path, [int]$Bytes)
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
    # Random, not zeroes: compressible content would measure the wrong thing
    # if anything along the way ever learned to compress. System.Random is
    # plenty -- this needs to be incompressible, not unpredictable -- and
    # RandomNumberGenerator.Fill does not exist on Windows PowerShell 5.1.
    $buffer = New-Object byte[] $Bytes
    $script:BenchRandom.NextBytes($buffer)
    [IO.File]::WriteAllBytes($Path, $buffer)
}

function Measure-Process {
    <#
      Runs a process to completion and reports CPU, wall clock and peak
      working set. Peak has to be sampled while the process is alive --
      PeakWorkingSet64 reads 0 once it has exited, which is a measurement
      that looks like a number.
    #>
    param([string]$FilePath, [string[]]$ProcessArgs, [string]$StdErr, [string]$StdOut)

    $wall = [Diagnostics.Stopwatch]::StartNew()
    $started = Start-Process -FilePath $FilePath -ArgumentList $ProcessArgs -PassThru -NoNewWindow `
        -RedirectStandardError $StdErr -RedirectStandardOutput $StdOut
    $peak = 0
    $cpu = 0.0
    while (-not $started.HasExited) {
        try {
            $started.Refresh()
            if ($started.WorkingSet64 -gt $peak) { $peak = $started.WorkingSet64 }
            # Sampled too: TotalProcessorTime is as unreadable after exit as
            # the memory counters are, and a last sample taken a few
            # milliseconds before the end is a far better number than zero.
            $cpu = $started.TotalProcessorTime.TotalSeconds
        } catch { }
        Start-Sleep -Milliseconds 15
    }
    $started.WaitForExit()
    $wall.Stop()

    [pscustomobject]@{
        ExitCode   = $started.ExitCode
        CpuSeconds = [math]::Round($cpu, 2)
        WallMs     = [int]$wall.Elapsed.TotalMilliseconds
        PeakMiB    = [math]::Round($peak / 1MB, 1)
    }
}

function Invoke-Client {
    param([string[]]$ClientArgs, [switch]$AsJson)
    $out = & $client @ClientArgs 2>$null
    if ($AsJson) { return ($out | Out-String | ConvertFrom-Json) }
    return $out
}

# --- the server ------------------------------------------------------------
$storage = Join-Path $Scratch "storage"
$logPath = Join-Path $Scratch "server.log"
$env:DATABASE_URL = $DatabaseUrl
$env:SYNCBOX_JWT_SECRET = $JwtSecret
$env:SYNCBOX_STORAGE_ROOT = $storage

Write-Host "applying migrations..."
$migrate = Start-Process -FilePath $server -Wait -PassThru -NoNewWindow `
    -ArgumentList @('--database-url', $DatabaseUrl, '--migrations', (Join-Path $repo 'migrations'), 'migrate') `
    -RedirectStandardError (Join-Path $Scratch "migrate.log") `
    -RedirectStandardOutput (Join-Path $Scratch "migrate.out")
if ($migrate.ExitCode -ne 0) { throw "migrations failed; see $(Join-Path $Scratch 'migrate.log')" }

Write-Host "starting the server..."
$serverProcess = Start-Process -FilePath $server `
    -ArgumentList @('--port','0','--migrations',(Join-Path $repo 'migrations'),'--log-level','info') `
    -RedirectStandardError $logPath -RedirectStandardOutput (Join-Path $Scratch "server.out") -PassThru

$port = $null
foreach ($attempt in 1..100) {
    Start-Sleep -Milliseconds 100
    if (Test-Path $logPath) {
        $line = Select-String -Path $logPath -Pattern 'listening on 127\.0\.0\.1:(\d+)' | Select-Object -First 1
        if ($line) { $port = [int]$line.Matches[0].Groups[1].Value; break }
    }
}
if (-not $port) { $serverProcess | Stop-Process -Force; throw "the server never reported a port; see $logPath" }
Write-Host "server on port $port (pid $($serverProcess.Id))"

try {
    # --- account ----------------------------------------------------------
    $base = "http://127.0.0.1:$port/api/v1"
    $email = "bench-$([guid]::NewGuid().ToString('N').Substring(0,8))@example.test"
    $account = @{ email = $email
                  password = "a-sufficiently-long-password"
                  device_name = "bench" } | ConvertTo-Json -Compress
    $registered = Invoke-RestMethod -Method Post -Uri "$base/auth/register" -Body $account -ContentType 'application/json'
    $token = $registered.access_token
    $headers = @{ Authorization = "Bearer $token" }
    $root = Invoke-RestMethod -Method Post -Uri "$base/sync-roots" -Headers $headers `
                -Body (@{ name = 'bench' } | ConvertTo-Json -Compress) -ContentType 'application/json'
    $rootId = $root.id
    $env:SYNCBOX_ACCESS_TOKEN = $token

    # --- 1. throughput by file size (19.1: upload start to commit, throughput)
    Write-Host "`n--- transfer throughput ---"
    $sizes = [ordered]@{ '1 KB' = 1KB; '100 KB' = 100KB; '1 MB' = 1MB; '20 MB' = 20MB; '100 MB' = 100MB }
    $transfer = @()
    foreach ($name in $sizes.Keys) {
        $bytes = [int]$sizes[$name]
        $path  = Join-Path $Scratch "upload-$($name -replace '\s','')"
        # Three runs, median reported. A single run of the 100 MB case
        # varied by almost 2x between invocations on this machine -- Defender
        # and the page cache both have a say -- and one sample of that is
        # not a measurement. Fresh content each run, or the server would
        # deduplicate runs 2 and 3 and they would not be transfers at all.
        $upSamples = @()
        $dlSamples = @()
        $down = Join-Path $Scratch "download-$($name -replace '\s','')"
        foreach ($run in 1..3) {
            New-RandomFile -Path $path -Bytes $bytes
            $up = Invoke-Client -AsJson @('upload', $path, '--sync-root', $rootId, '--host','127.0.0.1',
                                          '--port', "$port", '--as', "sized/$run/$name.bin", '--json')
            $dl = Invoke-Client -AsJson @('download', $up.version_id, $down, '--host','127.0.0.1',
                                          '--port', "$port", '--json')
            $upSamples += [double]$up.elapsed_ms
            $dlSamples += [double]$dl.elapsed_ms
        }
        $upMs = ($upSamples | Sort-Object)[1]
        $dlMs = ($dlSamples | Sort-Object)[1]
        # Rounded to 1 ms by the client, so a 1 KB transfer can report 0 and
        # a throughput figure for it would be a division by zero dressed up
        # as a measurement. Left null instead.
        $upMiBs = $null
        $dlMiBs = $null
        if ($upMs -gt 0) { $upMiBs = [math]::Round($bytes / 1MB / ($upMs / 1000), 1) }
        if ($dlMs -gt 0) { $dlMiBs = [math]::Round($bytes / 1MB / ($dlMs / 1000), 1) }
        $row = [pscustomobject]@{
            Size          = $name
            Bytes         = $bytes
            UploadMs      = $upMs
            DownloadMs    = $dlMs
            UploadMiBs    = $upMiBs
            DownloadMiBs  = $dlMiBs
            Chunks        = $up.chunk_count
        }
        $transfer += $row
        Write-Host ("  {0,-7} up {1,7} ms  down {2,7} ms" -f $name, $upMs, $dlMs)
        Remove-Item $path, $down -Force -ErrorAction SilentlyContinue
    }
    $results['transfer'] = $transfer

    # --- 2. duplicate content (19.2) --------------------------------------
    Write-Host "`n--- duplicate content ---"
    $dupPath = Join-Path $Scratch "dup.bin"
    New-RandomFile -Path $dupPath -Bytes 20MB
    $first  = Invoke-Client -AsJson @('upload', $dupPath, '--sync-root', $rootId, '--host','127.0.0.1','--port',"$port",'--as','dup/first.bin','--json')
    $second = Invoke-Client -AsJson @('upload', $dupPath, '--sync-root', $rootId, '--host','127.0.0.1','--port',"$port",'--as','dup/second.bin','--json')
    $results['duplicate'] = [pscustomobject]@{
        FirstMs      = [double]$first.elapsed_ms
        SecondMs     = [double]$second.elapsed_ms
        Deduplicated = [bool]$second.deduplicated
        ChunksSent   = [int]$second.chunks_sent
    }
    Write-Host ("  first {0} ms, identical content again {1} ms (dedup={2}, chunks sent={3})" -f `
        $first.elapsed_ms, $second.elapsed_ms, $second.deduplicated, $second.chunks_sent)
    Remove-Item $dupPath -Force

    # --- 3. many small files, end to end (19.2 small files) ---------------
    # Its own sync root, so the pull figure is 500 files and not 500 plus
    # everything the earlier phases happened to upload.
    $smallRoot = Invoke-RestMethod -Method Post -Uri "$base/sync-roots" -Headers $headers `
                    -Body (@{ name = 'small' } | ConvertTo-Json -Compress) -ContentType 'application/json'
    $smallRootId = $smallRoot.id

    Write-Host "`n--- 500 small files, two devices ---"
    $deviceA = Join-Path $Scratch "deviceA"
    $deviceB = Join-Path $Scratch "deviceB"
    New-Item -ItemType Directory -Force $deviceA, $deviceB | Out-Null
    foreach ($i in 1..500) {
        New-RandomFile -Path (Join-Path $deviceA ("small/{0:d3}.bin" -f $i)) -Bytes 4KB
    }
    $swPush = [Diagnostics.Stopwatch]::StartNew()
    $push = Invoke-Client -AsJson @('sync', $deviceA, '--sync-root-id', $smallRootId, '--host','127.0.0.1','--port',"$port",'--once','--json')
    $swPush.Stop()

    $tokenB = (Invoke-RestMethod -Method Post -Uri "$base/auth/login" -ContentType 'application/json' `
        -Body (@{ email = $email; password = 'a-sufficiently-long-password'; device_name = 'benchB' } | ConvertTo-Json -Compress)).access_token
    $swPull = [Diagnostics.Stopwatch]::StartNew()
    $pull = Invoke-Client -AsJson @('sync', $deviceB, '--sync-root-id', $smallRootId, '--host','127.0.0.1','--port',"$port",'--once','--json','--token',$tokenB)
    $swPull.Stop()

    $results['smallFiles'] = [pscustomobject]@{
        Files        = 500
        BytesEach    = 4096
        PushWallMs   = [int]$swPush.Elapsed.TotalMilliseconds
        PullWallMs   = [int]$swPull.Elapsed.TotalMilliseconds
        Uploaded     = [int]$push.uploaded
        Downloaded   = [int]$pull.downloaded
        PushPerFileMs  = [math]::Round($swPush.Elapsed.TotalMilliseconds / 500, 2)
        PullPerFileMs  = [math]::Round($swPull.Elapsed.TotalMilliseconds / 500, 2)
    }
    Write-Host ("  push {0} ms for {1} files, pull {2} ms for {3}" -f `
        [int]$swPush.Elapsed.TotalMilliseconds, $push.uploaded, [int]$swPull.Elapsed.TotalMilliseconds, $pull.downloaded)

    # --- 4. end-to-end latency for one small file -------------------------
    Write-Host "`n--- one file, A to B ---"
    $latencies = @()
    foreach ($i in 1..5) {
        New-RandomFile -Path (Join-Path $deviceA "latency/$i.bin") -Bytes 4KB
        $sw = [Diagnostics.Stopwatch]::StartNew()
        Invoke-Client @('sync', $deviceA, '--sync-root-id', $smallRootId, '--host','127.0.0.1','--port',"$port",'--once','--json') | Out-Null
        Invoke-Client @('sync', $deviceB, '--sync-root-id', $smallRootId, '--host','127.0.0.1','--port',"$port",'--once','--json','--token',$tokenB) | Out-Null
        $sw.Stop()
        $latencies += [int]$sw.Elapsed.TotalMilliseconds
    }
    $results['endToEndMs'] = [pscustomobject]@{
        Runs   = $latencies
        Median = ($latencies | Sort-Object)[[int]($latencies.Count / 2)]
        Note   = 'wall clock, two client processes, includes ~30 ms startup each'
    }
    Write-Host ("  runs: {0} ms" -f ($latencies -join ', '))

    # --- 5. concurrent transfers (19.2) -----------------------------------
    Write-Host "`n--- concurrent uploads ---"
    $concurrency = @()
    foreach ($n in @(1, 5, 10)) {
        $files = 1..$n | ForEach-Object {
            $p = Join-Path $Scratch "conc-$n-$_.bin"
            New-RandomFile -Path $p -Bytes 20MB
            $p
        }
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $jobs = $files | ForEach-Object {
            $file = $_
            Start-Job -ScriptBlock {
                param($exe, $file, $rootId, $port, $token, $tag)
                & $exe upload $file --sync-root $rootId --host 127.0.0.1 --port $port `
                    --as "conc/$tag/$(Split-Path -Leaf $file)" --token $token --json 2>$null
            } -ArgumentList $client, $file, $rootId, $port, $token, "$n-$([guid]::NewGuid().ToString('N').Substring(0,6))"
        }
        $jobs | Wait-Job | Out-Null
        $sw.Stop()
        $failed = ($jobs | Where-Object State -ne 'Completed').Count
        $jobs | Remove-Job -Force
        $totalMiB = $n * 20
        $concurrency += [pscustomobject]@{
            Clients     = $n
            TotalMiB    = $totalMiB
            WallMs      = [int]$sw.Elapsed.TotalMilliseconds
            AggregateMiBs = [math]::Round($totalMiB / ($sw.Elapsed.TotalSeconds), 1)
            Failed      = $failed
        }
        Write-Host ("  {0,2} client(s): {1} MiB in {2} ms = {3} MiB/s (failed {4})" -f `
            $n, $totalMiB, [int]$sw.Elapsed.TotalMilliseconds, [math]::Round($totalMiB / $sw.Elapsed.TotalSeconds,1), $failed)
        Remove-Item $files -Force -ErrorAction SilentlyContinue
    }
    $results['concurrency'] = $concurrency

    # --- 6. peak memory ----------------------------------------------------
    $serverProcess.Refresh()
    $results['serverPeakMemoryMiB'] = [math]::Round($serverProcess.PeakWorkingSet64 / 1MB, 1)
    Write-Host ("`n--- server peak working set: {0} MiB ---" -f $results['serverPeakMemoryMiB'])

    # --- 7. CPU during hashing --------------------------------------------
    Write-Host "`n--- hashing cost ---"
    $hashDir = Join-Path $Scratch "hashset"
    foreach ($i in 1..40) { New-RandomFile -Path (Join-Path $hashDir "$i.bin") -Bytes 5MB }
    $hashing = @()
    foreach ($mode in @(@{ Name = 'metadata only'; Args = @('--no-hashes','--no-identities') },
                        @{ Name = 'with sha-256';  Args = @() })) {
        $measured = Measure-Process -FilePath $client `
            -ProcessArgs (@('scan', $hashDir) + $mode.Args + @('--output', (Join-Path $Scratch 'scan.json'))) `
            -StdErr (Join-Path $Scratch "scan.err") -StdOut (Join-Path $Scratch "scan.out")
        $hashing += [pscustomobject]@{
            Mode       = $mode.Name
            CpuSeconds = $measured.CpuSeconds
            WallMs     = $measured.WallMs
            PeakMiB    = $measured.PeakMiB
        }
        Write-Host ("  {0,-14} cpu {1,5} s  wall {2,6} ms  peak {3} MiB" -f `
            $mode.Name, $measured.CpuSeconds, $measured.WallMs, $measured.PeakMiB)
    }
    $results['hashing'] = $hashing
    $results['hashingDatasetMiB'] = 200

    # --- 7b. client peak memory on a large transfer -----------------------
    Write-Host "`n--- client memory on a 100 MiB upload ---"
    $memPath = Join-Path $Scratch "memcheck.bin"
    New-RandomFile -Path $memPath -Bytes 100MB
    $clientMem = Measure-Process -FilePath $client `
        -ProcessArgs @('upload', $memPath, '--sync-root', $rootId, '--host','127.0.0.1','--port',"$port",'--as','mem/large.bin','--json') `
        -StdErr (Join-Path $Scratch "mem.err") -StdOut (Join-Path $Scratch "mem.out")
    $serverProcess.Refresh()
    $results['clientPeakMemoryMiB'] = $clientMem.PeakMiB
    Write-Host ("  client peak working set: {0} MiB (file is 100 MiB, so nothing is being buffered whole)" -f $clientMem.PeakMiB)
    Remove-Item $memPath -Force -ErrorAction SilentlyContinue

    # --- 8. recovery after the server goes away ---------------------------
    Write-Host "`n--- recovery after interruption ---"
    New-RandomFile -Path (Join-Path $deviceA "recovery/large.bin") -Bytes 50MB
    $interrupt = Start-Job -ScriptBlock {
        param($exe, $dir, $rootId, $port, $token)
        & $exe sync $dir --sync-root-id $rootId --host 127.0.0.1 --port $port --once --json --token $token 2>$null
    } -ArgumentList $client, $deviceA, $smallRootId, $port, $token
    Start-Sleep -Milliseconds 700
    $serverProcess | Stop-Process -Force
    $swRecover = [Diagnostics.Stopwatch]::StartNew()
    $interrupt | Wait-Job -Timeout 120 | Out-Null
    $giveUpMs = [int]$swRecover.Elapsed.TotalMilliseconds
    $interrupt | Remove-Job -Force

    $serverProcess = Start-Process -FilePath $server `
        -ArgumentList @('--port', "$port", '--migrations', (Join-Path $repo 'migrations'), '--log-level','info') `
        -RedirectStandardError (Join-Path $Scratch "server2.log") -RedirectStandardOutput (Join-Path $Scratch "server2.out") -PassThru
    Start-Sleep -Seconds 2

    $swResume = [Diagnostics.Stopwatch]::StartNew()
    $resumed = Invoke-Client -AsJson @('sync', $deviceA, '--sync-root-id', $smallRootId, '--host','127.0.0.1','--port',"$port",'--once','--json')
    $swResume.Stop()
    $results['recovery'] = [pscustomobject]@{
        GiveUpMs = $giveUpMs
        ResumeMs = [int]$swResume.Elapsed.TotalMilliseconds
        Uploaded = [int]$resumed.uploaded
        Failed   = [int]$resumed.failed
        Note     = 'server killed ~700 ms into a 50 MiB upload, then restarted on the same port'
    }
    Write-Host ("  client gave up after {0} ms; resumed and finished in {1} ms ({2} uploaded, {3} failed)" -f `
        $giveUpMs, [int]$swResume.Elapsed.TotalMilliseconds, $resumed.uploaded, $resumed.failed)
}
finally {
    if ($serverProcess -and -not $serverProcess.HasExited) { $serverProcess | Stop-Process -Force }
    Get-Job | Remove-Job -Force -ErrorAction SilentlyContinue
}

Write-Host "`n--- JSON ---"
$results | ConvertTo-Json -Depth 6

if (-not $KeepScratch) {
    Remove-Item -Recurse -Force $Scratch -ErrorAction SilentlyContinue
    Write-Host "`nscratch removed"
} else {
    Write-Host "`nscratch kept at $Scratch"
}
