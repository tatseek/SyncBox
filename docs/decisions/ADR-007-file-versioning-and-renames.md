# ADR-007: File versioning, renames, and where a change is committed

## Status

Accepted — 2026-12-28

## Context

Three gaps in the specification turn out to be one problem.

**A rename has nothing to carry it.** §14.1 lists `rename` among
`change_events.event_type`, but `file_versions` records only content
(`content_hash`, `size_bytes`, `storage_key`). A rename changes no content, so
it creates no version row — and a device replaying the change feed receives a
`rename` event with no indication of where the file went. `files.relative_path`
holds only the *current* path, so a device several events behind reconstructs
the wrong history.

**Two endpoints both commit.** §15.4 defines `POST /uploads/{sessionId}/complete`
and §15.5 defines `POST /sync/commit`, and both appear to create a version and
run the base-version conflict check. §12.3's sequence diagram shows the commit
at `complete` and never mentions `/sync/commit`.

**A rename has no conflict check.** §13.4 detects a conflicting *content* edit
by comparing `base_version_id` against the current version. There is no
equivalent for a path change, so two devices renaming the same file differently
would both succeed, last writer winning silently — which §NFR-05 forbids.

## Decision

### 1. Versions stay content-only

`file_versions` keeps the shape §14.1 gives it. §13.1 defines a version as
"an immutable record representing a particular content state", and that
definition is kept literally.

One addition, which §15.6's example request already implies but the table
omits:

```sql
ALTER TABLE upload_sessions
    ADD COLUMN base_version_id UUID NULL REFERENCES file_versions(id);
```

### 2. The change feed carries paths

`change_events` gains `path` (the logical path **after** the event) and
`old_path` (set only for `rename`), as defined in
[ADR-006](ADR-006-change-feed-and-device-cursors.md). A device replaying the
feed has everything it needs to apply a move without consulting mutable state.

### 3. Path changes get their own generation counter

```sql
ALTER TABLE files
    ADD COLUMN path_generation BIGINT NOT NULL DEFAULT 0;
```

Incremented on every change to the file's identity rather than its content:
rename, delete (tombstone), and undelete. Content commits do **not** touch it.

This gives path changes the same stale-base check that content changes already
have:

| Change | Client sends | Server compares against | On mismatch |
|---|---|---|---|
| Content | `base_version_id` | `files.current_version_id` | conflict (§13.5, preserve both) |
| Path or deletion | `expected_path_generation` | `files.path_generation` | conflict |

A case-only rename (`readme.md` → `README.md`, ADR-005) is a path change: it
bumps `path_generation`, updates `relative_path`, creates **no** version, and
leaves `relative_path_normalized` untouched.

### 4. One commit point per kind of change

| Endpoint | Commits | Carries |
|---|---|---|
| `POST /uploads/{sessionId}/complete` | content changes | `base_version_id` |
| `POST /sync/commit` | rename, delete, directory create — no content transfer | `expected_path_generation` |

`complete` owns content commits because that is the only place the assembled,
hash-verified bytes exist. `/sync/commit` stops being a second content path and
becomes the home for metadata-only changes, which is what a rename needs.

## Alternatives considered

- **Make every change create a version**, path included. One uniform mechanism,
  and the earlier draft of the open-questions document leaned this way.
  Rejected on reflection: it contradicts §13.1's own definition, inflates
  version numbers with non-content changes so that "version 7" might be four
  renames and three edits, and duplicates `storage_key` across rows that share
  content. Users reading a version list expect content revisions.
- **Rename as delete + create.** No new columns. Rejected: it discards version
  history at every rename and forces a re-upload of unchanged content.
- **Infer the rename server-side** by matching content hashes between a
  deletion and a creation. Rejected: two identical files are common, and the
  client already has the authoritative signal in platform file identity
  (§11.4), which the scanner and reconciler collect today.
- **Reuse `files.updated_at` as the generation.** Rejected for the reason
  §13.3 gives about clocks: a timestamp is not a reliable monotonic counter,
  and equal timestamps are possible within one clock tick.

## Consequences

**Improves**

- A rename is reconstructible from the change feed alone.
- Renames and deletions get real conflict detection, closing an NFR-05 gap.
- "Version" keeps the plain meaning a user expects.
- Exactly one endpoint commits each kind of change.

**Becomes more complex**

- Two conflict checks instead of one, and a change that is both a rename and an
  edit must be committed as two operations. The client sends the content commit
  first, so a failure leaves the file at its old path with new content rather
  than at a new path with stale content — the less confusing of the two
  outcomes.
- `path_generation` must be bumped in the same transaction as the path change,
  or the check silently stops working. This belongs in a test, not a comment.
- A device applying a rename must handle the destination already existing,
  because a concurrent create may have taken the path. That resolves through
  the normal conflict path (§13.5, preserve both).
- `change_events` stores a path per event, so the feed grows faster than one
  storing only identifiers. Acceptable: events are prunable once every device
  cursor has passed them, which §13.6 already requires for tombstones.

## References

- `docs/PROJECT_SPECIFICATION.md` §12.3, §13.1, §13.4, §13.5, §14.1, §15.4, §15.5, §15.6, NFR-05
- `docs/06-engineering/spec-open-questions.md` items 1 and 6
- [ADR-005](ADR-005-path-case-and-normalization.md) for case-only renames
- [ADR-006](ADR-006-change-feed-and-device-cursors.md) for the event schema
