# ADR-009: Blob storage, deduplication scope and lifecycle

## Status

Accepted — 2026-12-28

## Context

§7.3 stores file content in a content-addressed layout. §12.1 says a content
hash supports "deduplication within an authorized scope" without saying what
that scope is. §26.11 lists server-side garbage collection as a *future*
enhancement.

Together those leave the first release with **no defined behaviour when a file
is deleted**. Either blobs leak forever, or a naive cleanup deletes content
that another `file_versions` row — possibly another user's — still references.
The second is data loss, which §25 forbids leaving unaddressed.

The unstated dedup scope is also a security question. If deduplication is
global, a user can learn whether given content already exists on the server by
timing an upload: a deduplicated upload completes without transferring bytes.
That is an existence oracle over other users' data. It has been a real,
exploited weakness in deployed file-sync products.

## Decision

### Deduplication is per user

```sql
CREATE TABLE blobs (
    user_id      UUID        NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    content_hash CHAR(64)    NOT NULL,
    size_bytes   BIGINT      NOT NULL,
    storage_key  TEXT        NOT NULL UNIQUE,
    refcount     BIGINT      NOT NULL DEFAULT 0 CHECK (refcount >= 0),
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (user_id, content_hash)
);
```

`user_id` is part of the primary key, so identical content belonging to two
users is stored twice. That is the point: no cross-user inference is possible,
because nothing is ever shared. The storage cost is accepted in exchange for
removing the oracle.

`file_versions` references `(user_id, content_hash)` rather than carrying its
own `storage_key`, so the physical location is recorded in exactly one place.

### Storage keys are generated, never derived

`storage_key` is server-generated and unrelated to any user-supplied filename,
as §7.3 and §16.2 both require. A user who names a file `../../etc/passwd`
cannot influence where bytes land, because the name never reaches the
filesystem layer.

### Reference counting is transactional

`refcount` moves in the **same transaction** as the `file_versions` row that
causes it:

- creating a version referencing a blob increments it;
- deleting a version decrements it.

The `CHECK (refcount >= 0)` is deliberate. If a code path ever decrements
without a matching increment, the transaction fails loudly instead of leaving
a blob that looks unreferenced and is then deleted while still in use. A
constraint violation is a bug report; silent data loss is not.

### Deletion is deferred, never inline

A blob reaching `refcount = 0` is **not** deleted at that moment. A background
job (§7.2 item 10) removes blobs that have been at zero for longer than a
grace period of 24 hours.

The delay exists because reaching zero is not proof of being unwanted. An
upload that deduplicates against an existing blob, a restore from version
history, or a retried operation can all take a blob from zero back to one.
Deleting inline races with every one of those. A day of dead bytes is cheap;
deleting content a restore still needs is not.

The job deletes the database row and the file in one direction only: it
removes the blob record first, then the file. A crash between the two leaves an
orphaned file, which wastes space and is detectable by an integrity sweep. The
reverse order would leave a record pointing at nothing, which is data loss.

## Alternatives considered

- **Never delete blobs in the first release.** Simplest safe option, and
  defensible. Rejected because refcounting is not much harder *now* and is
  considerably harder to retrofit once versions exist without counts — the
  initial count would have to be reconstructed by a full scan.
- **Global deduplication across all users.** Best storage efficiency, and what
  several commercial products originally did. Rejected for the existence
  oracle described above.
- **Global deduplication with a proof-of-possession challenge.** Closes the
  oracle by requiring the client to prove it holds the content before
  deduplicating. Rejected as too much mechanism for a first release, though it
  is the right answer if storage cost ever becomes the binding constraint.
- **Deleting inline at `refcount = 0`.** Rejected: races with restore,
  deduplication and retries, all of which legitimately resurrect a blob.
- **Keeping `storage_key` on `file_versions`.** Rejected: the physical location
  would be duplicated across every version sharing content, and the two copies
  could disagree.

## Consequences

**Improves**

- Deleting a file can never destroy another file's content, in the same
  transaction or any other.
- No cross-user information leak through upload timing.
- Blob lifecycle is defined for the first release instead of deferred, so §25
  holds.

**Becomes more complex**

- Storage grows with duplication across users. For the intended use — one
  person's own devices — there is no cross-user duplication to lose.
- Every version insert and delete must touch `refcount`, and a path that
  forgets to will either leak a blob or trip the `CHECK`. Both are detectable;
  there should be a test for each.
- A background job is now required for correctness-adjacent cleanup rather
  than being optional, which means it needs monitoring: a job that silently
  stops looks exactly like a system with no deletions.
- Orphaned files after a crash need an integrity sweep to find. That sweep is
  listed in §7.2 item 10 and is not yet written.

## References

- `docs/PROJECT_SPECIFICATION.md` §7.2, §7.3, §12.1, §16.2, §25, §26.11
- `docs/06-engineering/spec-open-questions.md` item 5
