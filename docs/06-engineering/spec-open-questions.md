# Open questions in the specification

Design gaps found while reviewing `docs/PROJECT_SPECIFICATION.md` v1.0 on
2026-12-27, before implementation started. Each one changes either the database
schema or the wire protocol, so they were settled on paper before M2 fixed the
wire protocol and M3 wrote the schema.

None of these were errors of principle — the spec's core model (server-assigned
cursors, base-version conflict detection, streaming hashes) is sound. They were
places where the model was underspecified.

## Status

All seven are **resolved**, each in an ADR. This document is kept as the record
of what was wrong and why, not as a live list.

| # | Question | Resolved by |
|---|---|---|
| 1 | Renames have no version to carry them | [ADR-007](../decisions/ADR-007-file-versioning-and-renames.md) |
| 2 | The BIGINT cursor can skip events | [ADR-006](../decisions/ADR-006-change-feed-and-device-cursors.md) |
| 3 | Path uniqueness collides with tombstones | [ADR-005](../decisions/ADR-005-path-case-and-normalization.md) |
| 4 | No table for refresh tokens or sessions | [ADR-008](../decisions/ADR-008-authentication-and-token-lifecycle.md) |
| 5 | Blobs have no reference count | [ADR-009](../decisions/ADR-009-blob-storage-and-deduplication.md) |
| 6 | Two endpoints both commit a version | [ADR-007](../decisions/ADR-007-file-versioning-and-renames.md) |
| 7 | Path case handling was deferred | [ADR-005](../decisions/ADR-005-path-case-and-normalization.md) |

One of these changed on review. Item 1 originally recommended making every
change create a version, renames included. That was wrong: §13.1 defines a
version as a *content* state, and the uniformity was not worth contradicting
the model. ADR-007 keeps versions content-only and puts paths on change events
instead.

---

## 1. Rename has no version to carry it — BLOCKING for M4

> **Resolved** by [ADR-007](../decisions/ADR-007-file-versioning-and-renames.md): versions stay content-only; `change_events` carries `path` and `old_path`; `files.path_generation` gives renames a conflict check.

**Where:** §13.1, §14.1 (`change_events`, `file_versions`)

`change_events.event_type` includes `rename`, but `file_versions` records only
content: `content_hash`, `size_bytes`, `storage_key`. A rename changes no
content, so it produces no version row. A device replaying the change feed from
its cursor therefore receives a `rename` event with no record of the new path.

The path lives on `files.relative_path`, which is mutable and reflects only the
*current* state — so a device that is several events behind reconstructs the
wrong history.

**Options**

- (a) Add `path_version` (BIGINT) to `files`, incremented on every metadata or
  path change, and record `from_path` / `to_path` on the change event.
- (b) Make `file_versions` record path as well as content, so every change —
  content or path — creates a version. Simpler and more uniform; costs more rows.
- (c) Represent rename as delete + create. Loses version history across renames.

**Leaning:** (b). It makes "version" mean "state of this file at a point in
time", which is what §13.1 already says a version is.

## 2. The BIGINT cursor can skip events — BLOCKING for M4

> **Resolved** by [ADR-006](../decisions/ADR-006-change-feed-and-device-cursors.md): a per-sync-root counter allocated with `UPDATE ... RETURNING`, whose row lock makes allocation order equal commit order.

**Where:** §13.3, §14.1 (`change_events.id`)

A PostgreSQL sequence allocates IDs in order but transactions **commit** out of
order. Two concurrent commits can allocate 104 and 105; if 105 commits first, a
client polling `WHERE id > cursor ORDER BY id` reads 105, advances its cursor to
105, and never sees 104 when it commits a moment later. The event is lost
permanently and silently — exactly the data-loss class §25 forbids.

This is a well-known problem with sequence-ordered change feeds, and it does not
show up in single-client testing. It will appear under concurrent devices.

**Options**

- (a) Serve only events below the oldest in-flight transaction:
  `WHERE id < (SELECT min(...) FROM pg_snapshot_xmin(pg_current_snapshot()))`.
  Correct, slightly laggy, no schema change.
- (b) Serialize event insertion per user with an advisory lock, so IDs commit in
  order within a user's feed. Simple, costs write concurrency per user.
- (c) PostgreSQL logical replication / `pgoutput`. Correct and scalable; heavy.

**Leaning:** (b) for the first release — the per-user write rate is low, and the
invariant is easy to state and test. Revisit if it becomes a bottleneck.

## 3. Path uniqueness collides with tombstones — BLOCKING for M3

> **Resolved** by [ADR-005](../decisions/ADR-005-path-case-and-normalization.md) and the partial index below.

**Where:** §14.1 (`files`)

The spec suggests `UNIQUE (sync_root_id, relative_path)`. Once a file is deleted
(§13.6 keeps the row as a tombstone) and a new file is created at the same path,
two rows share that key and the insert fails.

**Resolution:** partial index over active rows only —

```sql
CREATE UNIQUE INDEX files_active_path_idx
    ON files (sync_root_id, relative_path_normalized)
    WHERE is_deleted = false;
```

See item 7 for what `relative_path_normalized` must contain.

## 4. No table for refresh tokens or sessions — BLOCKING for M3

> **Resolved** by [ADR-008](../decisions/ADR-008-authentication-and-token-lifecycle.md): hashed, rotating refresh tokens with reuse treated as theft; 15-minute JWTs with a device-revocation check.

**Where:** §14.1 vs FR-01 and §15.1

FR-01 says "tokens can expire and be revoked"; §15.1 defines `/auth/refresh`
and `/auth/logout`; §16.1 asks for "short-lived access tokens and a deliberate
refresh/revocation design". The schema contains no table to support any of it.

Revocation cannot be implemented against stateless JWTs alone.

**Resolution:** add `refresh_tokens` (id, user_id, device_id, token_hash,
issued_at, expires_at, revoked_at, replaced_by). Store a hash of the token, never
the token. Rotate on every refresh and treat reuse of a rotated token as theft.

## 5. Content-addressed blobs have no reference count

> **Resolved** by [ADR-009](../decisions/ADR-009-blob-storage-and-deduplication.md): per-user dedup, transactional refcounts, deferred deletion after a grace period.

**Where:** §7.3, §12.1, §26.11

Deduplication means one blob may back many `file_versions` rows, potentially
across users. Blob deletion appears only as a *future* enhancement, so the first
release has no defined behaviour when a file is deleted: either blobs leak
forever, or a naive cleanup deletes content another user still references.

**Resolution:** decide explicitly and write it down. Either
(a) `blobs` table with a reference count maintained in the same transaction as
`file_versions` inserts and deletes, or
(b) "blobs are never deleted in v1" stated in the retention policy, with GC
deferred. (b) is acceptable for a first release; silence is not.

**Also worth deciding:** whether dedup crosses user boundaries at all. Global
dedup leaks information — a user can learn whether content already exists on the
server by timing an upload. Per-user dedup avoids this. §12.1's phrase
"deduplication within an authorized scope" hints at this but does not decide it.

## 6. Two endpoints both commit a version

> **Resolved** by [ADR-007](../decisions/ADR-007-file-versioning-and-renames.md): `/uploads/{id}/complete` commits content; `/sync/commit` commits metadata-only changes.

**Where:** §15.4 (`POST /uploads/{id}/complete`) vs §15.5 (`POST /sync/commit`)

Both appear to create a version and resolve the base-version conflict check.
§12.3's sequence diagram shows the commit happening at `complete`, with no
mention of `/sync/commit`.

**Resolution:** pick one. Recommend `POST /uploads/{sessionId}/complete` as the
single commit point for content changes, since that is where the assembled
content and its verified hash exist. Reserve `/sync/commit` for changes with no
content transfer (rename, delete, directory create) — which also gives item 1 a
natural home.

## 7. Path case handling is deferred but cannot be

> **Resolved** by [ADR-005](../decisions/ADR-005-path-case-and-normalization.md), implemented in `RelativePath`.

**Where:** §14.1 ("Handle case sensitivity consistently across supported platforms")

Windows/NTFS is case-insensitive and case-preserving; Linux/ext4 is
case-sensitive. Since Windows is the first target (ADR-001), the client
physically cannot hold both `README.md` and `readme.md` in one directory. If the
server allows both, the first Windows client to sync that folder loses one of
them.

Deferring this to M4 means rewriting the path model after the schema exists.

**Resolution:** decide in M1, record in ADR-005. Recommended model — store
`relative_path` case-preserving for display, plus `relative_path_normalized`
(case-folded, Unicode NFC) for the uniqueness index in item 3. Reject a create
whose normalized path collides with an existing active file.

Normalization must also cover: Unicode form (macOS/HFS+ historically normalizes
to NFD), trailing dots and spaces (stripped by Win32), reserved device names
(`CON`, `PRN`, `AUX`, `NUL`, `COM1`–`COM9`, `LPT1`–`LPT9`), and characters legal
on Linux but not Windows (`:`, `*`, `?`, `"`, `<`, `>`, `|`).

---

## Smaller notes

- **Directories have no version model.** `files.entry_type` can be `directory`,
  but a directory has no content hash. Decided: `current_version_id` is `NULL`
  for a directory, and a directory never gets a `file_versions` row. Its
  creation, rename and deletion travel as change events only (ADR-007).
- **§6 names no C++ libraries and no dependency manager.** Resolved in ADR-001.
- **`upload_sessions` has no `base_version_id`.** §15.6's example request carries
  one, and §13.4 needs it at commit time, but the table does not store it.
  Added in ADR-007.
- **Schedule (§5): 7–8 weeks is optimistic** for one developer building a C++
  client, a C++ server, a React dashboard, Docker packaging and CI. M0–M4 is the
  substantive core; M6–M7 are comparatively cheap. The spec already calls the
  estimate non-binding.
