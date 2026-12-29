#pragma once

/// @file
/// The client's durable local state (spec 14.3, 17.1).
///
/// Everything the client must remember across a restart lives here, in one
/// SQLite file under the sync root's `.syncbox` directory: what it believes
/// is on disk, what it still owes the server, and how far it has read the
/// change feed.
///
/// Why a database and not a JSON file: a queued operation has to survive a
/// crash *between* the moment the work is decided and the moment it is done.
/// A file rewritten in place can be truncated by that crash; a transaction
/// cannot. Section 17.1 requires the operation be persisted before it counts
/// as queued, which is only meaningful with atomic commit.
///
/// No secrets are stored (spec 14.3): tokens are held in memory and come
/// from the environment.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/utilities/expected.hpp"

struct sqlite3;

namespace syncbox::state {

enum class StoreErrorKind : std::uint8_t {
    CannotOpen,  ///< The file or its directory could not be opened or created.
    Migration,   ///< The schema could not be brought up to date.
    Query,       ///< A statement failed.
    Corrupt,     ///< The file is not a SyncBox state database.
    Conflict,    ///< A uniqueness rule refused the write.
};

[[nodiscard]] std::string_view to_string(StoreErrorKind kind) noexcept;

struct StoreError {
    StoreErrorKind kind{StoreErrorKind::Query};
    std::string message;
};

/// What the client last believed about one local path.
///
/// `remote_version_id` is the version the local content is known to match.
/// It is the base for the next upload, which is how a concurrent edit on
/// another device is detected rather than overwritten (ADR-007).
struct LocalFile {
    std::string relative_path;    ///< Case-preserving, as displayed.
    std::string normalized_path;  ///< Case-folded; the identity used for lookup.
    std::uint64_t size_bytes{0};
    std::int64_t modified_unix_ns{0};
    std::string content_hash;
    std::optional<std::string> remote_file_id;
    std::optional<std::string> remote_version_id;
    std::int64_t path_generation{0};
};

enum class OperationType : std::uint8_t { Upload, Download, Delete, Rename };

/// `pending -> in_progress -> completed`, with two terminal-ish resting
/// places for failure (spec 17.1).
enum class OperationState : std::uint8_t {
    Pending,
    InProgress,
    Completed,
    Retryable,  ///< Failed transiently; will be picked up again.
    Failed,     ///< Failed permanently; needs a human or a config change.
};

[[nodiscard]] std::string_view to_string(OperationType type) noexcept;
[[nodiscard]] std::string_view to_string(OperationState state) noexcept;
[[nodiscard]] std::optional<OperationType> operation_type_from_string(std::string_view text);
[[nodiscard]] std::optional<OperationState> operation_state_from_string(std::string_view text);

/// One unit of work that must survive a restart.
struct Operation {
    std::int64_t id{0};

    /// Stable across retries, so replaying after a timeout cannot create a
    /// second version (spec 17.3). Also the uniqueness key for the queue:
    /// enqueuing the same logical operation twice is a no-op, not a
    /// duplicate.
    std::string operation_id;

    OperationType type{OperationType::Upload};
    OperationState state{OperationState::Pending};
    std::string sync_root_id;
    std::string relative_path;
    std::optional<std::string> target_path;  ///< Rename destination.
    std::optional<std::string> remote_file_id;
    std::optional<std::string> base_version_id;
    std::optional<std::string> content_hash;
    std::int64_t attempts{0};
    std::optional<std::string> last_error;
    std::int64_t created_unix_ms{0};
    std::int64_t updated_unix_ms{0};
};

/// What to queue. Everything the worker needs, and nothing it can look up.
struct NewOperation {
    std::string operation_id;
    OperationType type{OperationType::Upload};
    std::string sync_root_id;
    std::string relative_path;
    std::optional<std::string> target_path;
    std::optional<std::string> remote_file_id;
    std::optional<std::string> base_version_id;
    std::optional<std::string> content_hash;
};

/// A transfer that can be resumed rather than restarted (spec 14.3).
struct TransferState {
    std::string operation_id;
    std::string session_id;
    std::string content_hash;
    std::uint64_t size_bytes{0};
    std::int64_t chunk_size{0};
    std::int64_t chunks_total{0};
    std::int64_t chunks_done{0};
};

/// The client's durable state for one sync root's working directory.
///
/// Not thread-safe: one instance per thread, or serialize access. SQLite
/// would allow more, but the engine is single-threaded by design (spec 17.4
/// asks for serialized state transitions per sync root) and pretending
/// otherwise would invite races the schema cannot catch.
class LocalStore {
public:
    /// Opens or creates the database at @p path, creating parent
    /// directories and applying the schema.
    [[nodiscard]] static Expected<LocalStore, StoreError> open(const std::filesystem::path& path);

    /// An in-memory database, for tests.
    [[nodiscard]] static Expected<LocalStore, StoreError> open_in_memory();

    LocalStore(const LocalStore&) = delete;
    LocalStore& operator=(const LocalStore&) = delete;
    LocalStore(LocalStore&& other) noexcept;
    LocalStore& operator=(LocalStore&& other) noexcept;
    ~LocalStore();

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// The schema version the file is at. Useful in diagnostics; a mismatch
    /// is already handled by open().
    [[nodiscard]] Expected<int, StoreError> schema_version() const;

    // --- local_files --------------------------------------------------

    /// Inserts or replaces the record for `file.normalized_path`.
    [[nodiscard]] Expected<void, StoreError> put_file(const LocalFile& file);

    [[nodiscard]] Expected<std::optional<LocalFile>, StoreError> find_file(
        std::string_view normalized_path) const;

    [[nodiscard]] Expected<void, StoreError> forget_file(std::string_view normalized_path);

    /// Moves a record to a new path, keeping its remote identity. Returns
    /// Conflict if something already sits at the destination.
    [[nodiscard]] Expected<void, StoreError> move_file(std::string_view from_normalized,
                                                       std::string_view to_display,
                                                       std::string_view to_normalized);

    /// Every known file, ordered by normalized path, which is the order
    /// `scan_directory` produces -- so the two can be compared directly.
    [[nodiscard]] Expected<std::vector<LocalFile>, StoreError> all_files() const;

    // --- pending_operations -------------------------------------------

    /// Queues @p operation. If its `operation_id` is already present and is
    /// not yet completed, nothing changes and the existing row's id is
    /// returned: the same logical work is never queued twice (spec 17.3).
    [[nodiscard]] Expected<std::int64_t, StoreError> enqueue(const NewOperation& operation);

    /// The next operation to run: the oldest `pending` or `retryable` one.
    [[nodiscard]] Expected<std::optional<Operation>, StoreError> next_operation() const;

    [[nodiscard]] Expected<std::vector<Operation>, StoreError> operations(
        std::optional<OperationState> state = std::nullopt) const;

    [[nodiscard]] Expected<std::optional<Operation>, StoreError> find_operation(
        std::string_view operation_id) const;

    /// Moves an operation to @p state, incrementing `attempts` when it
    /// enters `in_progress` and recording @p error otherwise.
    [[nodiscard]] Expected<void, StoreError> set_operation_state(
        std::int64_t id, OperationState state, std::optional<std::string> error = std::nullopt);

    /// Drops completed rows older than @p keep_newest, so the queue does
    /// not grow without bound. Returns how many were removed.
    [[nodiscard]] Expected<int, StoreError> prune_completed(int keep_newest);

    /// Anything left `in_progress` by a crash becomes `retryable`. Called
    /// at startup; without it a killed client would never retry that work.
    [[nodiscard]] Expected<int, StoreError> requeue_interrupted();

    // --- transfer_state -----------------------------------------------

    [[nodiscard]] Expected<void, StoreError> put_transfer(const TransferState& transfer);
    [[nodiscard]] Expected<std::optional<TransferState>, StoreError> find_transfer(
        std::string_view operation_id) const;
    [[nodiscard]] Expected<void, StoreError> clear_transfer(std::string_view operation_id);

    // --- sync_cursors -------------------------------------------------

    /// 0 when the root has never been read.
    [[nodiscard]] Expected<std::int64_t, StoreError> cursor(std::string_view sync_root_id) const;

    /// Never moves a cursor backwards: a late write must not cause the
    /// client to re-apply changes it has already applied.
    [[nodiscard]] Expected<void, StoreError> set_cursor(std::string_view sync_root_id,
                                                        std::int64_t cursor);

    // --- client_config ------------------------------------------------

    /// Non-secret settings only (spec 14.3).
    [[nodiscard]] Expected<void, StoreError> set_config(std::string_view key,
                                                        std::string_view value);
    [[nodiscard]] Expected<std::optional<std::string>, StoreError> config(
        std::string_view key) const;

    /// Runs @p body inside a transaction, rolling back if it fails or
    /// throws. Used so a batch of queue writes cannot be half-applied.
    template <typename Body>
    [[nodiscard]] Expected<void, StoreError> in_transaction(Body&& body) {
        if (auto begun = begin(); !begun) return syncbox::Unexpected(begun.error());
        auto result = body();
        if (!result) {
            (void)rollback();
            return syncbox::Unexpected(result.error());
        }
        return commit();
    }

private:
    LocalStore(sqlite3* handle, std::filesystem::path path);

    /// Shared by both open() overloads: applies pragmas and the schema,
    /// checks the stored version, and takes ownership of the handle.
    [[nodiscard]] static Expected<LocalStore, StoreError> open_handle(const std::string& uri,
                                                                      std::filesystem::path path,
                                                                      int flags);

    [[nodiscard]] Expected<void, StoreError> begin();
    [[nodiscard]] Expected<void, StoreError> commit();
    [[nodiscard]] Expected<void, StoreError> rollback();

    sqlite3* handle_{nullptr};
    std::filesystem::path path_;
};

}  // namespace syncbox::state
