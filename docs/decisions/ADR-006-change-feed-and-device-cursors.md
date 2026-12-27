# ADR-006: Change-event feed and device cursors

## Status

Accepted — 2026-12-28

## Context

Specification §13.3 requires an ordered change history per user or
synchronization root, with each device storing its last acknowledged cursor and
asking for changes after it. §14.1 sketches `change_events.id BIGINT` as that
cursor.

A `BIGINT` fed by a PostgreSQL sequence **does not work**, and the way it fails
is silent.

A sequence allocates values in request order, but transactions **commit** in
whatever order they finish. Two concurrent commits can allocate 104 and 105; if
105 commits first, a device polling

```sql
SELECT * FROM change_events WHERE id > :cursor ORDER BY id
```

reads 105, advances its cursor to 105, and never sees 104 when it commits a
moment later. The event is lost permanently. No error is raised, nothing is
logged, and single-client testing cannot reproduce it — it needs two concurrent
writers, which is exactly the condition the product exists to support.

Specification §25 forbids leaving a known data-loss path unaddressed.

## Decision

Replace the global sequence with a **per-sync-root counter allocated under a
row lock**.

```sql
ALTER TABLE sync_roots
    ADD COLUMN event_counter BIGINT NOT NULL DEFAULT 0;

CREATE TABLE change_events (
    sync_root_id UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    event_seq    BIGINT      NOT NULL,
    file_id      UUID        NOT NULL REFERENCES files(id),
    version_id   UUID        NULL     REFERENCES file_versions(id),
    event_type   VARCHAR(16) NOT NULL
                 CHECK (event_type IN ('create','update','delete','rename')),
    path         TEXT        NOT NULL,   -- logical path AFTER the event
    old_path     TEXT        NULL,       -- set only for rename (see ADR-007)
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (sync_root_id, event_seq)
);

CREATE TABLE device_cursors (
    device_id      UUID        NOT NULL REFERENCES devices(id) ON DELETE CASCADE,
    sync_root_id   UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    last_event_seq BIGINT      NOT NULL DEFAULT 0,
    updated_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (device_id, sync_root_id)
);
```

Every event is allocated in the **same transaction** as the change it records:

```sql
BEGIN;
  -- ... insert the version, update files, whatever the change is ...

  -- Allocate last, so the lock is held for as short a time as possible.
  UPDATE sync_roots
     SET event_counter = event_counter + 1
   WHERE id = :sync_root_id
  RETURNING event_counter;                      -- :event_seq

  INSERT INTO change_events (sync_root_id, event_seq, ...)
  VALUES (:sync_root_id, :event_seq, ...);
COMMIT;
```

### Why this is correct

The `UPDATE` takes a row-level exclusive lock on the `sync_roots` row and holds
it until commit. Therefore, within one sync root:

- allocation order **is** lock-acquisition order;
- commit order **is** lock-release order;
- so allocation order **is** commit order.

A reader using `WHERE sync_root_id = ? AND event_seq > ? ORDER BY event_seq`
cannot skip an event, because event *n* is always committed before *n+1* is
allocated.

The counter is also **gapless**, which a sequence is not: a rolled-back
transaction rolls back the increment too, because it is an ordinary `UPDATE`
rather than a sequence. Gaplessness is not required for correctness, but it
makes "did I miss anything?" answerable by inspection.

Per-root rather than per-user is deliberate: it matches the granularity device
cursors already use (§14.1 `device_cursors` is keyed by device *and* root), and
it keeps roots from contending with one another.

## Alternatives considered

- **Transaction watermark.** Keep the global sequence, record `txid_current()`
  on each event, and serve only events below `pg_snapshot_xmin(pg_current_snapshot())`.
  Correct, avoids serializing writes, and scales further. Rejected for the first
  release: it is subtler to implement and to test, adds a column, and delays
  delivery by the duration of the longest in-flight transaction. Worth revisiting
  if root-level write contention ever shows up in a benchmark.
- **Advisory lock per user** (`pg_advisory_xact_lock`). Works, but it is an
  extra locking mechanism to reason about, and per-user is coarser than the
  per-root granularity cursors already use.
- **Logical replication / `pgoutput`.** Correct and scalable, and the right
  answer at a much larger size. Far too much machinery here.
- **Timestamps instead of a counter.** Rejected outright; §13.3 already explains
  why device clocks cannot be trusted, and server clocks can still move
  backwards under NTP correction.

## Consequences

**Improves**

- The silent skip is structurally impossible rather than unlikely.
- Cursors are gapless, so a device can detect a malformed feed.
- No new locking primitive: it is an ordinary row update.

**Becomes more complex**

- Every write to a sync root serializes on one row. At one device's edit rate
  this is irrelevant; a root being written by many devices at once would
  contend. The mitigation is to acquire the counter **last** in the
  transaction, which the example above does deliberately.
- A long-running transaction that has allocated a counter blocks every other
  write to that root until it commits. Transactions touching `change_events`
  must stay short, and must never wait on network I/O while holding it. In
  particular, blob upload and assembly happen **before** the committing
  transaction opens.
- The API's `GET /sync/changes?cursor=` becomes per-root rather than per-user,
  so a client with several roots polls per root, or the endpoint takes a set of
  cursors. To be settled in the protocol ADR during M2.

## References

- `docs/PROJECT_SPECIFICATION.md` §13.3, §14.1, §25
- `docs/06-engineering/spec-open-questions.md` item 2
- [ADR-007](ADR-007-file-versioning-and-renames.md) for `path` and `old_path`
