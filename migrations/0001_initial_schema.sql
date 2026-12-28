-- 0001_initial_schema
--
-- The schema described in docs/04-database/schema.md, which consolidates
-- ADR-005 through ADR-009. Read that document for why each decision was made;
-- this file only states them.
--
-- Forward-only. There is no down-migration: reversing a schema change on a
-- database holding real file metadata is a restore, not a script.

CREATE EXTENSION IF NOT EXISTS pgcrypto;

-- --- users -------------------------------------------------------------

CREATE TABLE users (
    id            UUID        PRIMARY KEY,
    email         TEXT        NOT NULL,
    email_folded  TEXT        NOT NULL UNIQUE,
    password_hash TEXT        NOT NULL,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at    TIMESTAMPTZ NOT NULL DEFAULT now()
);

COMMENT ON COLUMN users.email IS 'As the user typed it; shown back to them.';
COMMENT ON COLUMN users.email_folded IS 'Lower-cased, for lookup and uniqueness.';
COMMENT ON COLUMN users.password_hash IS 'Argon2id encoded string; parameters are embedded in it.';

-- --- devices -----------------------------------------------------------

CREATE TABLE devices (
    id           UUID        PRIMARY KEY,
    user_id      UUID        NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    device_name  TEXT        NOT NULL,
    platform     TEXT        NOT NULL CHECK (platform IN ('windows', 'linux', 'macos')),
    last_seen_at TIMESTAMPTZ NULL,
    revoked_at   TIMESTAMPTZ NULL,
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE INDEX devices_user_idx ON devices (user_id) WHERE revoked_at IS NULL;

-- --- refresh_tokens (ADR-008) ------------------------------------------

CREATE TABLE refresh_tokens (
    id          UUID        PRIMARY KEY,
    user_id     UUID        NOT NULL REFERENCES users(id)   ON DELETE CASCADE,
    device_id   UUID        NOT NULL REFERENCES devices(id) ON DELETE CASCADE,
    token_hash  CHAR(64)    NOT NULL UNIQUE,
    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at  TIMESTAMPTZ NOT NULL,
    revoked_at  TIMESTAMPTZ NULL,
    replaced_by UUID        NULL REFERENCES refresh_tokens(id)
);

CREATE INDEX refresh_tokens_device_idx ON refresh_tokens (device_id) WHERE revoked_at IS NULL;

COMMENT ON COLUMN refresh_tokens.token_hash IS
    'SHA-256 of the token. The token itself is never stored: a database leak must not yield usable credentials.';

-- --- sync_roots --------------------------------------------------------

CREATE TABLE sync_roots (
    id            UUID        PRIMARY KEY,
    user_id       UUID        NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name          TEXT        NOT NULL,
    event_counter BIGINT      NOT NULL DEFAULT 0,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE INDEX sync_roots_user_idx ON sync_roots (user_id);

COMMENT ON COLUMN sync_roots.event_counter IS
    'Allocated with UPDATE ... RETURNING as the last statement of a transaction, so the row lock makes allocation order equal commit order (ADR-006).';

-- --- blobs (ADR-009) ---------------------------------------------------

CREATE TABLE blobs (
    user_id      UUID        NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    content_hash CHAR(64)    NOT NULL,
    size_bytes   BIGINT      NOT NULL CHECK (size_bytes >= 0),
    storage_key  TEXT        NOT NULL UNIQUE,
    refcount     BIGINT      NOT NULL DEFAULT 0 CHECK (refcount >= 0),
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    zero_since   TIMESTAMPTZ NULL,
    PRIMARY KEY (user_id, content_hash)
);

CREATE INDEX blobs_collectable_idx ON blobs (zero_since) WHERE refcount = 0;

COMMENT ON TABLE blobs IS
    'Keyed by (user_id, content_hash) so deduplication never crosses users, which would leak whether another user holds a given file (ADR-009).';

-- --- files -------------------------------------------------------------

CREATE TABLE files (
    id                       UUID        PRIMARY KEY,
    sync_root_id             UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    parent_id                UUID        NULL REFERENCES files(id),
    relative_path            TEXT        NOT NULL,
    relative_path_normalized TEXT        NOT NULL,
    entry_type               TEXT        NOT NULL CHECK (entry_type IN ('file', 'directory')),
    current_version_id       UUID        NULL,
    path_generation          BIGINT      NOT NULL DEFAULT 0,
    is_deleted               BOOLEAN     NOT NULL DEFAULT false,
    deleted_at               TIMESTAMPTZ NULL,
    updated_at               TIMESTAMPTZ NOT NULL DEFAULT now(),

    -- A directory has no content and therefore never has a version.
    CONSTRAINT files_directory_has_no_version
        CHECK (entry_type <> 'directory' OR current_version_id IS NULL),

    -- is_deleted and deleted_at must agree, or "when was this deleted" has
    -- two different answers.
    CONSTRAINT files_deletion_is_consistent
        CHECK ((is_deleted AND deleted_at IS NOT NULL) OR (NOT is_deleted AND deleted_at IS NULL))
);

-- Uniqueness over ACTIVE paths only: a file deleted and recreated at the same
-- path must be insertable, and a tombstone must not block it.
CREATE UNIQUE INDEX files_active_path_idx
    ON files (sync_root_id, relative_path_normalized)
    WHERE is_deleted = false;

CREATE INDEX files_root_idx ON files (sync_root_id);
CREATE INDEX files_parent_idx ON files (parent_id);

COMMENT ON COLUMN files.path_generation IS
    'Bumped on rename, delete and undelete; never by a content change. The stale-base check for path changes, mirroring base_version_id for content (ADR-007).';

-- --- file_versions (ADR-007: content only) -----------------------------

CREATE TABLE file_versions (
    id                   UUID        PRIMARY KEY,
    file_id              UUID        NOT NULL REFERENCES files(id) ON DELETE CASCADE,
    version_number       BIGINT      NOT NULL CHECK (version_number > 0),
    user_id              UUID        NOT NULL,
    content_hash         CHAR(64)    NOT NULL,
    size_bytes           BIGINT      NOT NULL CHECK (size_bytes >= 0),
    created_by_device_id UUID        NULL REFERENCES devices(id),
    base_version_id      UUID        NULL REFERENCES file_versions(id),
    created_at           TIMESTAMPTZ NOT NULL DEFAULT now(),

    UNIQUE (file_id, version_number),
    FOREIGN KEY (user_id, content_hash) REFERENCES blobs (user_id, content_hash)
);

CREATE INDEX file_versions_file_idx ON file_versions (file_id, version_number DESC);

ALTER TABLE files
    ADD CONSTRAINT files_current_version_fk
    FOREIGN KEY (current_version_id) REFERENCES file_versions(id);

COMMENT ON TABLE file_versions IS
    'A version is a content state (spec 13.1). A rename creates no row here; the new path travels on the change event instead (ADR-007).';

-- --- upload sessions ---------------------------------------------------

CREATE TABLE upload_sessions (
    id              UUID        PRIMARY KEY,
    user_id         UUID        NOT NULL REFERENCES users(id)      ON DELETE CASCADE,
    device_id       UUID        NOT NULL REFERENCES devices(id)    ON DELETE CASCADE,
    file_id         UUID        NULL REFERENCES files(id),
    sync_root_id    UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    relative_path   TEXT        NOT NULL,
    base_version_id UUID        NULL REFERENCES file_versions(id),
    expected_size   BIGINT      NOT NULL CHECK (expected_size >= 0),
    expected_hash   CHAR(64)    NOT NULL,
    chunk_size      INTEGER     NOT NULL CHECK (chunk_size > 0),
    chunk_count     INTEGER     NOT NULL CHECK (chunk_count >= 0),
    status          TEXT        NOT NULL
                    CHECK (status IN ('open', 'assembling', 'committed', 'failed', 'expired')),
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at      TIMESTAMPTZ NOT NULL
);

CREATE INDEX upload_sessions_expiry_idx ON upload_sessions (expires_at) WHERE status = 'open';

CREATE TABLE upload_chunks (
    upload_session_id UUID        NOT NULL REFERENCES upload_sessions(id) ON DELETE CASCADE,
    chunk_index       INTEGER     NOT NULL CHECK (chunk_index >= 0),
    chunk_hash        CHAR(64)    NOT NULL,
    size_bytes        INTEGER     NOT NULL CHECK (size_bytes >= 0),
    received_at       TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (upload_session_id, chunk_index)
);

-- --- change feed (ADR-006) ---------------------------------------------

CREATE TABLE change_events (
    sync_root_id UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    event_seq    BIGINT      NOT NULL,
    file_id      UUID        NOT NULL REFERENCES files(id) ON DELETE CASCADE,
    version_id   UUID        NULL REFERENCES file_versions(id),
    event_type   TEXT        NOT NULL
                 CHECK (event_type IN ('create', 'update', 'delete', 'rename')),
    path         TEXT        NOT NULL,
    old_path     TEXT        NULL,
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),

    PRIMARY KEY (sync_root_id, event_seq),

    -- old_path is meaningful only for a rename; allowing it elsewhere would
    -- let a client read a move that never happened.
    CONSTRAINT change_events_old_path_only_on_rename
        CHECK ((event_type = 'rename') = (old_path IS NOT NULL))
);

CREATE TABLE device_cursors (
    device_id      UUID        NOT NULL REFERENCES devices(id)    ON DELETE CASCADE,
    sync_root_id   UUID        NOT NULL REFERENCES sync_roots(id) ON DELETE CASCADE,
    last_event_seq BIGINT      NOT NULL DEFAULT 0 CHECK (last_event_seq >= 0),
    updated_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (device_id, sync_root_id)
);
