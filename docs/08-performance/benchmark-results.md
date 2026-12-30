# Benchmark results

Measured figures only. Per specification §19, nothing here is a target or an
estimate — each number came from a run on the hardware recorded below, and the
procedure is stated so it can be repeated or disputed.

---

## Environment

| | |
|---|---|
| CPU | AMD Ryzen 5 7535HS, 6 cores / 12 threads |
| RAM | 23 GB |
| Disk | WD PC SN810 NVMe SSD, 512 GB |
| OS | Windows 11 Home Single Language, 10.0.26300 |
| Compiler | MSVC 19.44.35230 |
| Defender | Real-time protection **enabled** |

One caveat that matters more than the numbers: **Defender real-time scanning
is enabled**, and it intercepts every file open. On Windows this is often the
dominant cost in a filesystem walk. Figures with Defender exclusions configured
would be meaningfully different, and that has not been measured. Treat
everything below as "what a developer machine does out of the box", not as the
system's ceiling.

---

## Initial directory scan (milestone M1)

**Dataset:** `build/windows-debug/vcpkg_installed` — 7,993 files and 665
directories totalling 315.0 MiB. A realistic mix: many small headers, some
large static libraries, deep nesting.

**Procedure:** `syncbox-client scan <dir>` with the flags below. Duration is
the scanner's own `stats.duration_ms`, which excludes process start and JSON
serialization. Single run per configuration.

| Configuration | Debug | Release (RelWithDebInfo) |
|---|---|---|
| Metadata only (`--no-hashes --no-identities`) | 3,823 ms | **2,172 ms** |
| \+ file identities (`--no-hashes`) | 4,570 ms | **2,477 ms** |
| \+ SHA-256 of every file (default) | 6,792 ms | **3,995 ms** |

Derived, from the Release column:

- **Directory walk:** ~0.25 ms per entry (2,172 ms / 8,658 entries).
- **File identity:** ~0.04 ms per entry (+305 ms), one `CreateFileW` plus
  `GetFileInformationByHandle` each.
- **Hashing throughput:** 315.0 MiB / 1.518 s ≈ **207 MiB/s**.
- Release is **1.7x faster** than Debug across all three configurations.

### What this says

The **directory walk dominates**, at 54% of the full Release scan. Hashing —
the part that looks expensive — is 38%. Any optimization effort should start
with the walk, not the digest.

The walk cost is largely not CPU. At 0.25 ms per entry on an NVMe SSD, most of
the time is going into per-file syscalls and Defender interception rather than
into SyncBox's own logic — though the 1.7x Debug-to-Release gap shows a real
CPU component too, mostly MSVC's debug iterators and unoptimized string
handling in the path layer.

### Candidate optimizations, unmeasured

Recorded so they are not rediscovered later. None have been tried.

- **Batch metadata per directory.** `GetFileInformationByHandleEx` with
  `FILE_ID_BOTH_DIR_INFO` returns name, size, timestamps *and* file ID for a
  whole directory in one call. That would collapse the separate `stat`,
  `file_size`, `last_write_time` and identity calls into one, and is the single
  biggest structural win available.
- **Parallel hashing.** Hashing is independent per file and trivially
  parallel across a bounded thread pool (spec §17.4). Worth roughly the 1.5 s
  hashing component, divided by core count, minus I/O contention. Six physical
  cores are available.
- **Skip hashing when size and mtime are unchanged.** Not an optimization of
  the scan itself but of the common case: a rescan of an unchanged tree should
  not need to read any file content at all. This matters far more in practice
  than making the hash faster.

---

## Transfer, synchronization and recovery (milestones M2-M6)

Everything below came from one run of [`scripts/benchmark.ps1`](../../scripts/benchmark.ps1)
on 31 December 2026. The harness drives the **real release binaries** --
`syncbox-server.exe` and `syncbox-client.exe` from `build/windows-release` --
over loopback TCP against a dedicated `syncbox_bench` PostgreSQL database in
the project's own container. It is not a library benchmark: every figure
includes HTTP framing, JSON, Argon2-backed auth on the session, and real
PostgreSQL writes.

**Build:** RelWithDebInfo, MSVC 19.44.35230, commit `b67c0fb` plus this
session's uncommitted UTF-8 and socket-timeout fixes.
**Default chunk size:** 4 MiB (`kDefaultChunkSize`).
**Server:** one process, default thread count, storage on the same NVMe disk.

### Caveats, stated up front

- **Loopback, not a network.** There is no bandwidth limit, no latency and no
  packet loss here. These numbers measure SyncBox's own costs -- chunking,
  hashing, HTTP, PostgreSQL -- with the network removed. Over a real link the
  wire would dominate the larger transfers.
- **Everything is warm.** Files are written immediately before they are
  transferred or scanned, so they are read from the OS page cache, not from
  disk. The hashing figures in particular are a CPU measurement, not a storage
  one.
- **Defender is on**, as in the scan section above.
- **Single run per figure**, except transfer throughput, which is the median of
  three. Treat one-run numbers as indicative; the 100 MB upload varied by
  nearly 2x across runs before medians were introduced.

---

### Transfer throughput

Fresh random content each run so nothing is deduplicated; median of three.
Duration is the client's own `elapsed_ms`, which excludes process startup.

| Size | Chunks | Upload | Download | Upload rate | Download rate |
|---|---|---|---|---|---|
| 1 KB | 1 | 47 ms | 8 ms | — | — |
| 100 KB | 1 | 49 ms | 8 ms | 2.0 MiB/s | 12.2 MiB/s |
| 1 MB | 1 | 95 ms | 17 ms | 10.5 MiB/s | 58.8 MiB/s |
| 20 MB | 5 | 780 ms | 154 ms | 25.6 MiB/s | 129.9 MiB/s |
| 100 MB | 25 | 3,707 ms | 714 ms | **27.0 MiB/s** | **140.1 MiB/s** |

Rates are omitted for 1 KB because at that size the figure is the fixed
per-request cost divided by a trivial payload, which says nothing about
throughput.

**Upload is roughly 5x more expensive than download**, and that gap is
structural rather than accidental. A download streams bytes out of one blob
file. An upload hashes the whole file, hashes each chunk again on arrival,
writes each chunk, and then runs a commit transaction that touches `blobs`,
`files`, `file_versions` and `change_events`. The per-request floor is about
**47 ms up / 8 ms down**, which at these sizes is the entire cost below 1 MB.

### Content deduplication

A 20 MB file, uploaded, then the identical content uploaded again under a
different path:

| | |
|---|---|
| First upload | 787 ms |
| Identical content again | **57 ms** |
| Chunks sent the second time | **0** |

The second upload is a hash lookup and a version row. Dedup is per-user and
refcounted, as decided in [ADR-009](../decisions/ADR-009-blob-storage-and-deduplication.md).

### Many small files

500 files of 4,096 bytes each, on their own sync root, pushed by one device
and pulled by a second. Wall clock around the client's full sync pass,
including process startup.

| | Wall | Per file |
|---|---|---|
| Push (500 uploads) | 19,558 ms | **39.1 ms** |
| Pull (500 downloads) | 2,551 ms | **5.1 ms** |

This is the weakest result in the suite and the one worth acting on. At 39 ms
per small file the cost is **entirely per-request**, not per-byte: 500 files
totalling 2 MB take 25x longer than a single 100 MB file. Each upload is a
separate session create, chunk PUT and commit -- three round trips and three
transactions for 4 KB of payload. Batching small files into one request, or
pipelining the per-file round trips, is the obvious fix and has not been
attempted.

### End-to-end latency, one device to another

A single small file: device A's sync pass, then device B's. Two separate client
processes, so each run includes about 30 ms of startup twice.

Runs: 514, 277, 268, 268, 409 ms — **median 277 ms**.

The first run is consistently the slowest; it pays for the server's connection
and statement setup.

### Concurrent uploads

N client processes each uploading a distinct 20 MiB file at the same time,
started with `Start-Job`. Wall clock from first start to last finish.

| Clients | Total | Wall | Aggregate | Failed |
|---|---|---|---|---|
| 1 | 20 MiB | 1,162 ms | 17.2 MiB/s | 0 |
| 5 | 100 MiB | 1,946 ms | **51.4 MiB/s** | 0 |
| 10 | 200 MiB | 12,862 ms | 15.5 MiB/s | 0 |

**Nothing failed at any level**, which is the result that matters for
correctness. But throughput peaks around five concurrent clients and then
collapses: ten clients are three times slower in aggregate than five. The
machine has six physical cores and the ten-client case asks it to hash and
write 200 MiB while PostgreSQL commits 50 chunk transactions, so this is
plausibly saturation rather than a lock. It has **not** been profiled, and
until it is, the cause is a guess. What can be said is that the server stays
correct under the overload rather than erroring or corrupting.

### Memory

| | Peak working set |
|---|---|
| Server, across the whole benchmark | **38.4 MiB** |
| Client, uploading a single 100 MiB file | **22.9 MiB** |

The client figure is the one to note: 22.9 MiB peak while transferring a
100 MiB file confirms that nothing in the upload path buffers a whole file.
Chunks are read, hashed and sent one at a time, as spec §17.3 requires.

### Hashing cost, isolated

40 files of 5 MB each (200 MiB total), written immediately before the scan and
therefore read from page cache.

| Mode | CPU | Wall | Peak |
|---|---|---|---|
| Metadata only (`--no-hashes --no-identities`) | below resolution | 46 ms | 7.1 MiB |
| \+ SHA-256 of every file | 0.25 s | 291 ms | 10.7 MiB |

SHA-256 therefore costs about **245 ms for 200 MiB ≈ 816 MiB/s**. That is four
times the 207 MiB/s derived from the M1 scan above, and the difference is
informative: the M1 figure was measured over 7,993 mostly small files during a
directory walk, so it was dominated by per-file syscalls and Defender, not by
the digest. Hashing itself is fast — this CPU has SHA-NI — and **hashing is not
the bottleneck anywhere in this system.**

"Below resolution" is literal: the metadata-only scan finished in 46 ms and
`Measure-Process` samples every 15 ms, so its CPU time is reported as zero
because it was never sampled meaningfully, not because it used no CPU.

### Recovery after interruption

A 50 MB upload (13 chunks) with the server killed roughly 700 ms in, then
restarted on the same port.

| | |
|---|---|
| Client gave up after | 7,624 ms |
| Resumed and finished in | **2,030 ms** |
| Files uploaded | 1 |
| Files failed | 0 |

The give-up time is the retry policy spending its attempts against a dead port,
not a hang — and it is bounded, which is exactly what the socket-timeout fix in
[ADR-019](../decisions/ADR-019-utf8-paths-and-socket-timeouts.md) was for.
Before that fix this case hung indefinitely.

The resume **does not replay the whole file**. Resumption works through the
deterministic idempotency key `sha256(sync_root_id + path + content_hash)`, so
the second attempt finds the existing upload session and sends only the chunks
that were missing. The system test `TheServerRestartingMidUploadResumesRather`
`ThanStartingOver` asserts this directly: for a 2,048-chunk file it observes
exactly 2,048 chunk PUTs across the interruption, not one more.

---

## Where to optimize, in order

Based on the above and on nothing else:

1. **Small-file sync, 39 ms each.** Three round trips per 4 KB file. The
   largest and most clearly addressable cost in the system.
2. **The directory walk, 0.25 ms per entry.** Batch per-directory metadata
   via `FILE_ID_BOTH_DIR_INFO` (see the M1 section).
3. **Concurrency past ~5 clients.** Needs profiling before it needs fixing.
4. **Not hashing.** At 816 MiB/s it is nowhere near the limiting factor, and
   parallelising it would buy very little.

---

## Still not measured

- **Time to detect a local change.** The watcher exists and is tested, but it
  is not yet wired into the sync engine, which still polls. There is no
  detection latency to measure until that lands.
- **Behaviour on a full disk.** Not simulated. The system tests cover a file
  locked by another process and a download blocked by the local tree, which
  exercise the same error path, but they are not the same failure.
- **Effect of Defender exclusions** on the directory walk.
- **Anything over a real network** — all transfer figures here are loopback.
- **Sustained or long-running load.** Every figure is a short burst; nothing
  here says what happens after an hour.
