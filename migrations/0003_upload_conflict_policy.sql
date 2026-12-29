-- 0003_upload_conflict_policy
--
-- Records what an upload should do if its base version turns out to be stale
-- (spec 13.4, 13.5).
--
-- The policy is chosen when the session is created and needed when it is
-- completed, which may be minutes and a process restart later, so it cannot
-- live in memory. 'fail' is the default because it is what every existing
-- caller already does: refuse the commit and let the client decide.
--
-- 'create_copy' is the preserve-both strategy the sync engine uses. It has no
-- user to ask and discarding either side would lose work.

ALTER TABLE upload_sessions
    ADD COLUMN on_conflict TEXT NOT NULL DEFAULT 'fail'
        CHECK (on_conflict IN ('fail', 'create_copy'));

COMMENT ON COLUMN upload_sessions.on_conflict IS
    'fail: refuse a stale-base commit. create_copy: commit to a deterministic conflict path beside the original, keeping both sides (spec 13.5).';
