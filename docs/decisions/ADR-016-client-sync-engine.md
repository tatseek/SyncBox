# ADR-016: The client sync engine — pass order, conflicts, and durable work

## Status

Accepted.

## Context

M1 to M5 built the parts: a scanner, a watcher, a reconciler, a chunked
uploader, a verifying downloader, and on the server a change feed with
per-device cursors (ADR-006) and content-only versioning with an explicit
base (ADR-007). None of them synchronize anything on their own. M6 is the
loop that composes them, and that loop is where the decisions that can lose
a file actually live.

Three questions had to be answered before any of it could be written.

1. **In what order does a pass do its work?** Reconciling local changes and
   reading remote ones are both needed; which goes first changes what an
   ordinary edit looks like.
2. **What happens when both ends changed the same file?** Spec 13.4 says
   preserve both. It does not say which end decides, or what the local tree
   looks like afterwards.
3. **What has to survive a crash?** Spec 17.1 asks for a durable queue with
   `pending -> in_progress -> completed`. The open question was what
   actually goes in it and what can be recomputed.

## Decision

### Pull, then reconcile, then push

Each pass reads the change feed and applies it, then scans and diffs, then
drains the queue.

The alternative — push first, so local work goes out sooner — makes every
ordinary edit look like a conflict. The client would commit against the base
it last saw, which by then may be two versions old, and the server would
refuse it (ADR-007). Pulling first means the base is the newest version the
client could have known about, so a stale base genuinely indicates a
concurrent edit rather than a client that did not bother to look.

The cursor advances **one event at a time, after that event is applied**,
and the acknowledgement to the server is sent once at the end of the pull
with the highest applied sequence. The feed is read once; advancing past an
event that was not applied loses it permanently. A failed acknowledgement is
logged and not retried in the same pass: the local cursor has already moved,
so what is lost is the server's view of this device, not correctness.

### Conflicts are resolved by moving the local file aside

Two places can detect a conflict, and both now do the same thing.

**During pull**, if an incoming version lands on a path whose local content
no longer matches what the client recorded, that difference is an edit that
exists in exactly one place in the world. The engine renames it to a
conflict name (`report (conflict laptop 3f9a1c22).txt`) before writing the
incoming version, and the later scan in the same pass uploads the renamed
file as an ordinary new file. It cannot conflict again, because nothing else
holds that path.

**During push**, if the server refuses the base as stale, the upload asks
for `on_conflict: create_copy` and the server commits the content under a
conflict name instead. The client then moves its local file to match and
forgets the original path, which the pending feed event fills with the
version that won.

Both routes converge to the same state on every device: the winner at the
original path, the loser beside it, and no further conflict arising from
either. The earlier design — leave the local file where it was and only
record the conflict — looped: the next scan saw an untracked file at an
occupied path and uploaded it again, producing a new copy every pass.

Conflict names are deterministic (content hash, no clock), so a retry
through a flaky link produces the same name rather than a new file each
time.

### What is durable, and what is recomputed

The SQLite database at `<root>/.syncbox/state.db` holds five tables, as spec
14.3 lists: `local_files`, `pending_operations`, `transfer_state`,
`sync_cursors` and `client_config`. No tokens.

Of these, only the queue and the cursor are irreplaceable. `local_files` is
a cache — delete it and the next pass rebuilds it by rescanning, at the cost
of re-uploading content the server already has, which deduplication makes
cheap. The queue is not: a decision to delete a remote file cannot be
recovered from the local tree, because the evidence for it is the file's
*absence*.

An operation's id is derived from what it is (type, root, path, content
hash) and never from a clock or a counter. The same unfinished change seen
by a later scan maps to the same row rather than queueing a second copy of
itself, and the same id is sent as the upload's idempotency key, so a
replayed commit after a timeout returns the original version rather than
creating a second one (spec 17.3).

`attempts` counts *starts*, incremented on the way into `in_progress`
rather than on failure. A process killed mid-operation therefore still costs
an attempt, which is what stops a crash loop from retrying forever. Anything
left `in_progress` by a crash becomes `retryable` at startup; an operation
that exhausts `max_attempts` is parked as `failed` so one unfixable file
cannot block everything queued behind it.

### Renames are inferred from content, not from file identity

The reconciler can match a disappearance to an appearance by platform file
identity (ADR-005), but identity is not persisted, so after a restart there
is nothing to compare against. The engine instead pairs a deleted entry with
a created one carrying the same SHA-256 and commits a metadata-only rename.
A moved 1 GiB file costs one small request rather than a full transfer, and
its version history stays attached to it.

This is content-based, so moving a file and simultaneously editing it is
seen as a delete plus a create. That is correct, just not minimal.

## Consequences

Good:

- Two directories converge, and the tests assert that by reading the files
  rather than by trusting the layers underneath.
- No edit is discarded. Every conflict leaves two files and a warning.
- A crash costs at most one retry of one operation.
- A rename is a metadata commit.

Bad, and accepted:

- **Polling.** Each pass is a full scan plus a feed read, on a timer. The
  watcher built in M1 is not wired in yet, so latency is the poll interval
  and a large tree is re-hashed every pass. The scanner's
  size-and-timestamp fast path limits the cost, but this is the next thing
  worth fixing.
- **No live push.** `/events` is specified as a WebSocket and is not
  implemented; the feed is read by polling.
- **Empty directories are not synchronized.** The server models files, so a
  directory only exists where a file does.
- **Single-threaded.** One sync root at a time, one operation at a time.
  Spec 17.4 asks for serialized state transitions per root, and a single
  thread is the cheapest way for that to be true rather than hoped for. It
  also means one slow upload delays everything behind it.
- **A conflict copy is uploaded in full**, even though the server already
  holds those bytes under the winner's hash. Per-user deduplication
  (ADR-009) means it costs no storage, but it does cost the transfer.
