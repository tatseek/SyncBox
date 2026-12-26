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

## Not yet measured

Listed in specification §19.1 and still outstanding:

- Time to detect a local change (needs the watcher, M1 remainder)
- Upload start to server commit (M2)
- End-to-end synchronization latency (M4)
- Peak memory, client and server
- Concurrent transfer capacity
- Recovery time after network interruption
- Effect of Defender exclusions on the directory walk
