-- 0004_sync_errors
--
-- Where a client reports a synchronization failure the user needs to see
-- (FR-08, spec 20).
--
-- A failure that only ever reaches a client log is invisible: the device
-- that failed may be a machine the user is not sitting at, and the whole
-- point of the dashboard's error page is to answer "is anything stuck?"
-- from somewhere else. So the client reports, and the server keeps.
--
-- Rows are deduplicated rather than appended. A device retrying a doomed
-- upload every five seconds would otherwise write thousands of identical
-- rows and bury the one error that matters; instead the repeat bumps
-- `attempts` and `last_seen_at`. That makes "this has failed 400 times
-- since Tuesday" a single legible row.

CREATE TABLE sync_errors (
    id            UUID        PRIMARY KEY,
    user_id       UUID        NOT NULL REFERENCES users(id)      ON DELETE CASCADE,

    -- A device may be revoked and removed while its errors are still worth
    -- reading, so this does not cascade: the row survives with a null.
    device_id     UUID        NULL     REFERENCES devices(id)    ON DELETE SET NULL,
    sync_root_id  UUID        NULL     REFERENCES sync_roots(id) ON DELETE CASCADE,

    -- Null when the failure is not about one file: a pull, a scan, an
    -- expired token.
    relative_path TEXT        NULL,

    operation     TEXT        NOT NULL
                  CHECK (operation IN ('upload', 'download', 'delete', 'rename', 'scan', 'pull')),

    -- Mirrors the client's EngineFailure, plus 'conflict', which is not an
    -- engine failure but is something the user may want to know about.
    kind          TEXT        NOT NULL
                  CHECK (kind IN ('configuration', 'unauthorized', 'transport', 'protocol',
                                  'local_io', 'state_store', 'conflict')),

    message       TEXT        NOT NULL CHECK (length(message) <= 2000),
    attempts      BIGINT      NOT NULL DEFAULT 1 CHECK (attempts > 0),
    first_seen_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    last_seen_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    resolved_at   TIMESTAMPTZ NULL,

    CONSTRAINT sync_errors_last_seen_not_before_first
        CHECK (last_seen_at >= first_seen_at)
);

-- The deduplication key. NULLS NOT DISTINCT (PostgreSQL 15+) is what makes
-- this work: two reports that both have no path are the same error, but
-- under the default null semantics they would be distinct rows forever.
--
-- Partial on unresolved, so clearing an error and hitting it again later
-- gives a fresh row with a fresh count, rather than silently resurrecting
-- the one the user already dealt with.
CREATE UNIQUE INDEX sync_errors_dedup_idx
    ON sync_errors (user_id, device_id, sync_root_id, relative_path, operation, kind)
    NULLS NOT DISTINCT
    WHERE resolved_at IS NULL;

-- The dashboard's error page: this user's open errors, newest first.
CREATE INDEX sync_errors_open_idx
    ON sync_errors (user_id, last_seen_at DESC)
    WHERE resolved_at IS NULL;

COMMENT ON TABLE sync_errors IS
    'Client-reported synchronization failures, deduplicated by (device, root, path, operation, kind) while unresolved (FR-08).';

COMMENT ON COLUMN sync_errors.attempts IS
    'How many times this same failure has been reported. Bumped by the upsert; never reset while the row is open.';

COMMENT ON COLUMN sync_errors.resolved_at IS
    'Set when the user dismisses the error, or when the client reports the same operation succeeding. A resolved row is history and is never reopened.';

-- --- the activity page -------------------------------------------------
--
-- The dashboard reads change_events newest-first across every root an
-- account owns, which the primary key (sync_root_id, event_seq) cannot
-- serve: event_seq orders within a root, not between roots, and the page
-- is ordered by time.
--
-- The column order matches the keyset the activity query pages on, so one
-- index scan per root serves both the ordering and the cursor comparison.
CREATE INDEX change_events_recent_idx
    ON change_events (sync_root_id, created_at DESC, event_seq DESC);
