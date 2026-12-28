# ADR-015: Chunked uploads, verification, and what happens to the bytes

## Status

Accepted.

## Context

Spec 12.2 and 12.3 describe an upload as a session: the client declares what
it is about to send, sends it in fixed-size pieces, and asks the server to
commit. Spec 16.3 adds the rules that make it safe — verify chunk and file
hashes, keep content in temporary storage until it is validated, expire
abandoned sessions, and make completion idempotent.

The schema from ADR-005 to ADR-009 already had `upload_sessions` and
`upload_chunks`. What it did not have was anywhere to record what a session
*produced*, which is what idempotent completion needs: a client whose
"complete" call times out has to be able to ask again and get the same
answer rather than a second version of the same bytes.

Several decisions here are forced by things already settled:

- Content is addressed by SHA-256 and deduplicated per user (ADR-009), so
  the physical path of a blob is a function of the user and the digest.
- A version is a content state; a rename creates no version (ADR-007).
- The change-event sequence number must be allocated in the transaction that
  writes the change it numbers (ADR-006).

## Decision

### The session is the unit, and the server owns its parameters

`POST /api/v1/uploads` takes the path, the size and the content hash, and
returns a session id, the chunk size and the chunk count. **The chunk size
is the server's to choose.** A client-supplied value would let a caller name
the size of the request body the server must buffer, which is to say name
the server's memory use. Startup refuses a configured chunk size larger than
the HTTP body limit, so that mismatch is a clear message rather than a
puzzling 413 on the first upload.

An empty file has zero chunks. A zero-length chunk would exist only to be
counted.

### Nothing is trusted until it has been verified twice

A chunk may carry `Content-SHA256`. When it does, the server hashes the bytes
and compares **before writing anything to disk**, so a corrupted chunk never
leaves a bad part for assembly to find. Assembly then streams every part
through a second digest and compares the result against the hash the client
declared at session creation, along with the length.

Content that fails either check is deleted and never installed. A
content-addressed store whose addresses can lie is not one.

### Physical paths are derived, never received

```
storage/
  blobs/<user-uuid>/<first-two-hex>/<64-hex-digest>
  tmp/uploads/<session-uuid>/000000.part
  tmp/assembly/<session-uuid>.tmp-<uuid>
```

Every component is either a UUID the server generated or a digest the server
computed, each re-validated at the point it becomes a path. The user's
`relative_path` never touches the filesystem on the server at all. This is
why a traversal attempt is not something the storage layer has to defend
against: it is not something the storage layer is ever handed.

The user id is in the path because deduplication is per-user (ADR-009). Two
accounts holding identical bytes get separate files, which costs storage and
buys the property that neither can learn the other has them.

### Completion is idempotent, and claimed exactly once

Migration 0002 adds `committed_version_id` to `upload_sessions`, set in the
same statement as the status change, with a CHECK that a committed session
must have one. Completing a committed session returns that version.

Two concurrent completions are serialized by a conditional update: the move
from `open` to `assembling` only affects a row if the session is still
`open`, so exactly one caller proceeds. Completeness is checked *before* that
move, so an early call leaves the session open and the client can carry on
sending.

Session creation is idempotent too, keyed on the `Idempotency-Key` header
scoped to the user. The client defaults that key to a digest of the sync
root, the path and the content, so an upload replayed from a cold start finds
its own earlier session rather than opening a second one.

### Deduplication short-circuits the whole transfer

If the user already holds the content, creation commits the session
immediately and answers 200 with `deduplicated: true` and no missing chunks.
Asking a client to send bytes the server already has is the one case where
chunking makes a transfer slower rather than faster.

This is also why a committed session reports **no** missing chunks even
though its chunk count is non-zero: it wants nothing, and saying otherwise
would send a client into a loop of PUTs the session refuses.

### The refcount counts versions, not files

`blobs.refcount` is incremented once per `file_versions` row that references
the blob, and is never decremented on update. An older version still points
at its own content and history is kept (ADR-007), so a decrement at that
point would make live content look collectable.

### Commit ordering

One transaction, in this order: ensure the blob row, find or create the file,
create the version, increment the refcount, mark the session committed,
allocate the event sequence, append the change event. The allocation is last
because the row lock it takes is held until commit, which is what makes the
order devices read events in match the order the events happened (ADR-006).

## Alternatives considered

- **Hold chunks in memory until completion.** Rejected: the memory cost of
  one upload becomes the size of the file, and an abandoned upload holds it
  until the process restarts.
- **Write chunks straight into the final blob at their offsets.** Faster, and
  no assembly pass. Rejected because it puts unverified bytes at the address
  that claims to describe them; a client that abandoned the upload would
  leave a file under a digest it does not have, and a later upload of the
  real content would deduplicate against corruption.
- **Trusting the client's declared hash and skipping the assembly digest.**
  Rejected: it is the only check that covers a chunk that arrived intact but
  at the wrong index, and the only one that catches a client whose own
  hashing is wrong.
- **A `Range`-based resume instead of indexed chunks.** Reasonable, and a
  better fit for downloads. Rejected for uploads because per-chunk digests
  need chunk boundaries both sides agree on, and byte ranges would have to
  invent them anyway.
- **Letting the client choose the chunk size.** Rejected, as above.
- **Deleting the assembled blob when the commit transaction fails.** See the
  known gap below; rejected as unsafe without a lock.

## Consequences

- An upload costs one write of the content as chunks plus one more as the
  assembled blob, then the chunks are deleted. Peak disk use during an upload
  is therefore roughly twice the file size. Writing chunks in place would
  avoid that, at the cost described above.
- Chunk scratch space is removed on commit, on cancellation, and on any
  failure during completion. The reaper handles only what a crash left
  behind.
- **Known gap: a blob assembled by an upload that then fails to commit is
  left on disk with no row in `blobs`.** Content addressing makes it
  harmless — a later upload of the same content finds and reuses it — but
  nothing will ever collect it, because the `zero_since` collector ADR-009
  describes walks rows, not files. Deleting it here would need a lock: a
  concurrent upload of the same content may legitimately have just created
  the row, and a check-then-delete would remove the file out from under it.
  The fix is a sweep that reconciles the blob directory against the table,
  which belongs with the collector ADR-009 already defers. Until then, an
  orphan costs storage and nothing else.
- Sessions are expired by timestamp and scratch directories by age, so the
  two sweeps do not depend on each other. A directory whose row was already
  deleted is still collected.

## References

- Spec 12.2, 12.3, 15.4, 16.3, 17.3.
- [ADR-006](ADR-006-change-feed-and-device-cursors.md),
  [ADR-007](ADR-007-file-versioning-and-renames.md),
  [ADR-009](ADR-009-blob-storage-and-deduplication.md),
  [ADR-014](ADR-014-streaming-response-bodies.md).
- `migrations/0002_upload_session_results.sql`.
