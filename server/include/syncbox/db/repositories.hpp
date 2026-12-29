#pragma once

/// @file
/// Data access, one namespace per table group.
///
/// Every function takes the caller's `pqxx::work&` rather than opening its
/// own transaction. That is deliberate and load-bearing: ADR-006 requires the
/// change-event sequence number to be allocated in the same transaction as
/// the write it numbers, which is impossible if each call commits separately.
///
/// Functions are free rather than members of a class because none of them
/// hold state; a repository object here would be a namespace with extra steps.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <pqxx/transaction>

#include "syncbox/db/database_error.hpp"
#include "syncbox/models/entities.hpp"

namespace syncbox::db {

/// Lower-cases an email for storage in `email_folded` and for lookup.
/// ASCII-only, matching the path-folding decision in ADR-005.
[[nodiscard]] std::string fold_email(std::string_view email);

// --- users -----------------------------------------------------------------

namespace users {

/// Fails with DbErrorKind::Conflict when the folded address already exists.
DbResult<models::User> create(pqxx::work& tx, std::string_view email,
                              std::string_view password_hash);

DbResult<std::optional<models::User>> find_by_email(pqxx::work& tx, std::string_view email);
DbResult<std::optional<models::User>> find_by_id(pqxx::work& tx, std::string_view id);

}  // namespace users

// --- devices ---------------------------------------------------------------

namespace devices {

DbResult<models::Device> create(pqxx::work& tx, std::string_view user_id,
                                std::string_view device_name, std::string_view platform);

DbResult<std::optional<models::Device>> find_by_id(pqxx::work& tx, std::string_view id);
DbResult<std::vector<models::Device>> list_for_user(pqxx::work& tx, std::string_view user_id,
                                                    bool include_revoked = false);

/// Marks the device revoked. Returns false when it was already revoked or
/// does not belong to @p user_id, so a caller cannot revoke someone else's.
DbResult<bool> revoke(pqxx::work& tx, std::string_view user_id, std::string_view device_id);

DbResult<void> touch_last_seen(pqxx::work& tx, std::string_view device_id);

/// True when the device exists and has not been revoked. This is the check
/// an access token's `did` claim is validated against (ADR-008).
DbResult<bool> is_active(pqxx::work& tx, std::string_view device_id);

}  // namespace devices

// --- refresh tokens (ADR-008) ----------------------------------------------

namespace refresh_tokens {

DbResult<models::RefreshToken> create(pqxx::work& tx, std::string_view user_id,
                                      std::string_view device_id, std::string_view token_hash,
                                      models::UnixSeconds expires_at);

DbResult<std::optional<models::RefreshToken>> find_by_hash(pqxx::work& tx,
                                                           std::string_view token_hash);

/// Marks @p old_id as replaced by @p new_id and revokes it.
DbResult<void> mark_rotated(pqxx::work& tx, std::string_view old_id, std::string_view new_id);

/// Revokes every live token for a device. Called when a rotated token is
/// presented again, which means it leaked: the whole chain is burned and the
/// device with it.
DbResult<int> revoke_all_for_device(pqxx::work& tx, std::string_view device_id);

DbResult<bool> revoke_by_id(pqxx::work& tx, std::string_view id);

}  // namespace refresh_tokens

// --- sync roots and the change feed (ADR-006) ------------------------------

namespace sync_roots {

DbResult<models::SyncRoot> create(pqxx::work& tx, std::string_view user_id,
                                  std::string_view name);

DbResult<std::optional<models::SyncRoot>> find_by_id(pqxx::work& tx, std::string_view id);
DbResult<std::vector<models::SyncRoot>> list_for_user(pqxx::work& tx, std::string_view user_id);

/// Allocates the next event sequence number.
///
/// Must be the LAST statement before commit. The UPDATE takes a row lock that
/// is held until the transaction ends, so the order in which transactions
/// obtain numbers is the order in which they commit. A reader scanning
/// `event_seq > cursor` therefore cannot step over a number that is still
/// uncommitted, which is the gap that would silently lose a change.
DbResult<std::int64_t> allocate_event_seq(pqxx::work& tx, std::string_view sync_root_id);

}  // namespace sync_roots

namespace change_events {

/// Appends one event. @p event_seq must come from allocate_event_seq in this
/// same transaction.
DbResult<void> append(pqxx::work& tx, const models::ChangeEvent& event);

/// Events strictly after @p cursor, oldest first, at most @p limit.
DbResult<std::vector<models::ChangeEvent>> after(pqxx::work& tx, std::string_view sync_root_id,
                                                 std::int64_t cursor, int limit);

}  // namespace change_events

namespace device_cursors {

DbResult<std::int64_t> get(pqxx::work& tx, std::string_view device_id,
                           std::string_view sync_root_id);

/// Moves the cursor forward. Never backward: an acknowledgement that arrives
/// out of order must not re-deliver changes the device already applied.
DbResult<void> advance(pqxx::work& tx, std::string_view device_id,
                       std::string_view sync_root_id, std::int64_t last_event_seq);

}  // namespace device_cursors

// --- content (ADR-009) -----------------------------------------------------

namespace blobs {

/// Records the blob if absent. Returns true when it was newly created, so a
/// caller can tell deduplication from a first upload.
DbResult<bool> ensure(pqxx::work& tx, std::string_view user_id, std::string_view content_hash,
                      std::int64_t size_bytes, std::string_view storage_key);

DbResult<std::optional<models::Blob>> find(pqxx::work& tx, std::string_view user_id,
                                           std::string_view content_hash);

DbResult<std::int64_t> increment_refcount(pqxx::work& tx, std::string_view user_id,
                                          std::string_view content_hash);

/// Decrements, and stamps `zero_since` when the count reaches zero so the
/// collector can wait out the grace period. The CHECK constraint turns an
/// unbalanced decrement into a failed transaction rather than a negative
/// count.
DbResult<std::int64_t> decrement_refcount(pqxx::work& tx, std::string_view user_id,
                                          std::string_view content_hash);

}  // namespace blobs

namespace files {

DbResult<models::FileRecord> create(pqxx::work& tx, std::string_view sync_root_id,
                                    std::string_view relative_path, models::EntryType type);

DbResult<std::optional<models::FileRecord>> find_by_id(pqxx::work& tx, std::string_view id);

/// Finds the ACTIVE file at a path. A tombstone at the same path is ignored,
/// which is what the partial unique index makes possible.
DbResult<std::optional<models::FileRecord>> find_active_by_path(pqxx::work& tx,
                                                                std::string_view sync_root_id,
                                                                std::string_view relative_path);

DbResult<std::vector<models::FileRecord>> list_active(pqxx::work& tx,
                                                      std::string_view sync_root_id);

/// Changes the path and bumps `path_generation`.
///
/// @p expected_generation is the stale-base check (ADR-007): when it does not
/// match, another device moved the file first and this rename is refused with
/// DbErrorKind::Conflict rather than silently overwriting their move.
DbResult<void> rename(pqxx::work& tx, std::string_view file_id,
                      std::string_view new_relative_path, std::int64_t expected_generation);

/// Tombstones the file and bumps `path_generation`, freeing the path for
/// reuse under the partial unique index.
DbResult<void> soft_delete(pqxx::work& tx, std::string_view file_id);

}  // namespace files

namespace file_versions {

/// Creates the next version and points the file at it.
///
/// @p expected_base is the content stale-check: nullopt means "this is the
/// first version". A mismatch with the file's current version is a Conflict.
DbResult<models::FileVersion> create(pqxx::work& tx, std::string_view file_id,
                                     std::string_view user_id, std::string_view content_hash,
                                     std::int64_t size_bytes,
                                     std::optional<std::string> device_id,
                                     std::optional<std::string> expected_base);

DbResult<std::optional<models::FileVersion>> find_by_id(pqxx::work& tx, std::string_view id);

DbResult<std::vector<models::FileVersion>> list_for_file(pqxx::work& tx,
                                                         std::string_view file_id);

}  // namespace file_versions

// --- transfers (spec 12.2) -------------------------------------------------

namespace upload_sessions {

/// Inserts @p session. The caller supplies the id, because it has to be in
/// the response and in the scratch directory name before the row commits.
DbResult<models::UploadSession> create(pqxx::work& tx, const models::UploadSession& session);

DbResult<std::optional<models::UploadSession>> find_by_id(pqxx::work& tx, std::string_view id);

/// The session a previous call with the same `Idempotency-Key` created, if
/// any. This is what turns a replayed POST /uploads into a lookup rather
/// than a second session against the same path (spec 17.3).
DbResult<std::optional<models::UploadSession>> find_by_idempotency_key(pqxx::work& tx,
                                                                       std::string_view user_id,
                                                                       std::string_view key);

/// Moves the session to @p status, but only from @p expected.
///
/// The precondition is the lock: two concurrent completes both read `open`,
/// both try to move to `assembling`, and exactly one affects a row. The
/// loser is told the upload is already being assembled instead of joining
/// the same chunks into a second blob.
DbResult<bool> transition(pqxx::work& tx, std::string_view id, models::UploadStatus expected,
                          models::UploadStatus next);

/// Records the version the session produced and marks it committed, in one
/// statement so the two can never disagree.
DbResult<void> mark_committed(pqxx::work& tx, std::string_view id, std::string_view file_id,
                              std::string_view version_id);

/// Marks every open session past its expiry as expired. Returns how many.
DbResult<int> expire_due(pqxx::work& tx);

}  // namespace upload_sessions

namespace upload_chunks {

/// Records a received chunk, replacing any earlier record of the same index.
/// Re-sending a chunk after a timeout is a retry, not an error.
DbResult<void> record(pqxx::work& tx, std::string_view session_id, int index,
                      std::string_view chunk_hash, int size_bytes);

DbResult<std::vector<models::UploadChunk>> list(pqxx::work& tx, std::string_view session_id);

/// Indexes received so far, ascending. Cheaper than list() for the progress
/// endpoint, which only needs to say what is still missing.
DbResult<std::vector<int>> received_indexes(pqxx::work& tx, std::string_view session_id);

/// How many chunks are recorded, and how many bytes they hold.
struct Received {
    int count{0};
    std::int64_t bytes{0};
};

DbResult<Received> summary(pqxx::work& tx, std::string_view session_id);

}  // namespace upload_chunks

// --- client-reported failures (FR-08, migration 0004) ----------------------

namespace sync_errors {

/// What a client is reporting. Everything but the message identifies the
/// error; the message is the only part a repeat may change.
struct Report {
    std::string user_id;
    std::optional<std::string> device_id;
    std::optional<std::string> sync_root_id;
    std::optional<std::string> relative_path;
    models::SyncOperation operation{models::SyncOperation::Upload};
    models::SyncErrorKind kind{models::SyncErrorKind::Transport};
    std::string message;
};

/// Records a failure, or bumps the open row that already describes it.
///
/// An upsert rather than an insert: a device retrying a doomed operation
/// every few seconds would otherwise bury every other error. The returned
/// row's `attempts` says how many times this has now happened.
DbResult<models::SyncError> report(pqxx::work& tx, const Report& report);

/// Open errors, most recently seen first. @p include_resolved folds in the
/// history, which the dashboard offers but does not show by default.
DbResult<std::vector<models::SyncError>> list_for_user(pqxx::work& tx, std::string_view user_id,
                                                        bool include_resolved, int limit);

DbResult<std::optional<models::SyncError>> find_by_id(pqxx::work& tx, std::string_view id);

/// Marks one error resolved. False when it does not exist, is already
/// resolved, or belongs to someone else -- the three cases a caller should
/// treat alike, because the alternative tells a stranger that an id is real.
DbResult<bool> resolve(pqxx::work& tx, std::string_view user_id, std::string_view id);

/// Resolves every open error for a user. Returns how many. This is the
/// dashboard's "dismiss all" after the user has fixed the underlying cause.
DbResult<int> resolve_all(pqxx::work& tx, std::string_view user_id);

/// Resolves the open error matching an operation that has now succeeded, if
/// there is one. Returns how many were closed, which is 0 or 1.
///
/// This is what keeps the page honest without the user touching it: the
/// client that reported the failure also reports the recovery.
DbResult<int> resolve_matching(pqxx::work& tx, const Report& report);

}  // namespace sync_errors

// --- dashboard projections (FR-08, spec 20) --------------------------------
//
// These are read-only aggregates over tables the other namespaces own. They
// live apart because they answer questions about the account as a whole,
// and because joining in a route handler would put SQL where the HTTP is.

namespace insight {

/// The overview page, in one round trip.
struct Summary {
    std::int64_t sync_root_count{0};
    std::int64_t device_count{0};         ///< Not revoked.
    std::int64_t revoked_device_count{0};
    std::int64_t file_count{0};           ///< Active files; directories excluded.
    std::int64_t directory_count{0};
    std::int64_t deleted_file_count{0};   ///< Tombstones; they still cost a row.
    std::int64_t version_count{0};

    /// Bytes this user's content actually occupies: the sum over distinct
    /// blobs, not over versions. Two versions of the same content, and two
    /// files with the same content, are stored once and counted once
    /// (ADR-009).
    std::int64_t stored_bytes{0};

    /// What the versions would occupy with no deduplication. The pair makes
    /// the saving visible, which is the only reason the dashboard shows
    /// either number.
    std::int64_t logical_bytes{0};

    std::int64_t open_error_count{0};
    std::optional<models::UnixSeconds> last_change_at;
};

DbResult<Summary> summarize(pqxx::work& tx, std::string_view user_id);

/// One line of the activity page: a change event, with the names a human
/// needs to read it.
struct ActivityEntry {
    models::ChangeEvent event;
    std::string sync_root_name;

    /// Null for a rename or delete, which create no version and so name no
    /// device. The feed records what happened, not who asked for it.
    std::optional<std::string> device_id;
    std::optional<std::string> device_name;
    std::optional<std::int64_t> size_bytes;
    std::optional<std::string> content_hash;
};

/// Where a page of activity ended, so the next call can continue exactly.
///
/// Three parts because `event_seq` is per-root and `created_at` can tie:
/// neither alone orders events across an account's roots, and a cursor that
/// does not order totally will either skip a row or repeat one.
struct ActivityCursor {
    /// Microseconds, not the seconds used elsewhere, because that is the
    /// resolution PostgreSQL stores. Rounding the boundary row's timestamp
    /// to a second would place it on the wrong side of the comparison and
    /// drop up to a second of history at every page break.
    std::int64_t created_at_micros{0};
    std::string sync_root_id;
    std::int64_t event_seq{0};
};

struct ActivityPage {
    std::vector<ActivityEntry> entries;
    std::optional<ActivityCursor> next;  ///< Absent at the end of history.
};

inline constexpr int kMaxActivityLimit = 200;
inline constexpr int kDefaultActivityLimit = 50;

/// Newest first, across every sync root the user owns.
///
/// @p before continues a previous page; nullopt starts at the newest event.
/// @p sync_root_id narrows to one root, which is how the files page shows
/// "recent activity here".
DbResult<ActivityPage> activity(pqxx::work& tx, std::string_view user_id,
                                std::optional<std::string_view> sync_root_id,
                                std::optional<ActivityCursor> before, int limit);

}  // namespace insight

}  // namespace syncbox::db
