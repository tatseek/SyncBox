-- 0002_upload_session_results
--
-- Makes upload completion idempotent (spec 16.3 and 17.3).
--
-- 0001 recorded what an upload session was *asked* to do but not what it
-- *did*. Without that, a client whose "complete" call times out has no safe
-- move: retrying would assemble the content a second time and create a second
-- version of the same bytes, and not retrying would leave the upload in limbo.
-- Recording the version the session produced turns the retry into a lookup.
--
-- The idempotency key does the same job one step earlier, for session
-- creation: a replayed POST /uploads returns the session the first call made
-- instead of opening a second one against the same path.

ALTER TABLE upload_sessions
    ADD COLUMN idempotency_key      TEXT NULL,
    ADD COLUMN committed_version_id UUID NULL REFERENCES file_versions(id);

-- Scoped to the user, not global: two accounts choosing the same key is a
-- coincidence, not a collision.
CREATE UNIQUE INDEX upload_sessions_idempotency_idx
    ON upload_sessions (user_id, idempotency_key)
    WHERE idempotency_key IS NOT NULL;

-- A committed session that cannot say which version it produced is exactly
-- the state this migration exists to prevent, so the database refuses it.
ALTER TABLE upload_sessions
    ADD CONSTRAINT upload_sessions_committed_has_version
    CHECK (status <> 'committed' OR committed_version_id IS NOT NULL);

CREATE INDEX upload_sessions_user_idx ON upload_sessions (user_id);

COMMENT ON COLUMN upload_sessions.committed_version_id IS
    'The version this session produced. Set once, with the status change, in the same transaction: completing twice returns this rather than assembling again.';
