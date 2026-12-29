#pragma once

/// @file
/// Row-shaped domain types.
///
/// These mirror the tables in docs/04-database/schema.md. They carry no
/// behaviour and no database types, so a route handler can work with them
/// without libpqxx being in scope.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace syncbox::models {

/// Seconds since the Unix epoch, UTC. Chosen over a chrono type at this
/// boundary because it crosses to JSON and SQL unchanged in both directions.
using UnixSeconds = std::int64_t;

struct User {
    std::string id;
    std::string email;         ///< As the user typed it.
    std::string email_folded;  ///< Lower-cased, used for lookup.
    std::string password_hash;
    UnixSeconds created_at{0};
};

struct Device {
    std::string id;
    std::string user_id;
    std::string device_name;
    std::string platform;  ///< windows | linux | macos
    std::optional<UnixSeconds> last_seen_at;
    std::optional<UnixSeconds> revoked_at;
    UnixSeconds created_at{0};

    [[nodiscard]] bool revoked() const noexcept { return revoked_at.has_value(); }
};

struct RefreshToken {
    std::string id;
    std::string user_id;
    std::string device_id;
    std::string token_hash;  ///< SHA-256 hex. The token itself is never stored.
    UnixSeconds issued_at{0};
    UnixSeconds expires_at{0};
    std::optional<UnixSeconds> revoked_at;
    std::optional<std::string> replaced_by;

    [[nodiscard]] bool revoked() const noexcept { return revoked_at.has_value(); }
    [[nodiscard]] bool rotated() const noexcept { return replaced_by.has_value(); }
};

struct SyncRoot {
    std::string id;
    std::string user_id;
    std::string name;
    std::int64_t event_counter{0};
    UnixSeconds created_at{0};
};

struct Blob {
    std::string user_id;
    std::string content_hash;
    std::int64_t size_bytes{0};
    std::string storage_key;
    std::int64_t refcount{0};
};

enum class EntryType { File, Directory };

std::string_view to_string(EntryType type);
std::optional<EntryType> entry_type_from_string(std::string_view text);

struct FileRecord {
    std::string id;
    std::string sync_root_id;
    std::optional<std::string> parent_id;
    std::string relative_path;
    std::string relative_path_normalized;
    EntryType entry_type{EntryType::File};
    std::optional<std::string> current_version_id;
    std::int64_t path_generation{0};
    bool is_deleted{false};
};

struct FileVersion {
    std::string id;
    std::string file_id;
    std::int64_t version_number{0};
    std::string user_id;
    std::string content_hash;
    std::int64_t size_bytes{0};
    std::optional<std::string> created_by_device_id;
    std::optional<std::string> base_version_id;
    UnixSeconds created_at{0};
};

enum class UploadStatus {
    Open,        ///< Accepting chunks.
    Assembling,  ///< Chunks complete; the server is joining and verifying them.
    Committed,   ///< A version exists. `committed_version_id` names it.
    Failed,      ///< Cancelled, or verification rejected the content.
    Expired,     ///< Abandoned past `expires_at` and reaped.
};

std::string_view to_string(UploadStatus status);
std::optional<UploadStatus> upload_status_from_string(std::string_view text);

/// One in-progress or finished upload (spec 12.2).
struct UploadSession {
    std::string id;
    std::string user_id;
    std::string device_id;
    std::optional<std::string> file_id;  ///< Known only once the file row exists.
    std::string sync_root_id;
    std::string relative_path;
    std::optional<std::string> base_version_id;
    std::int64_t expected_size{0};
    std::string expected_hash;   ///< SHA-256 hex of the whole file, as the client claims it.
    std::int32_t chunk_size{0};  ///< Server-chosen; the client does not get to pick.
    std::int32_t chunk_count{0};
    UploadStatus status{UploadStatus::Open};

    /// "fail" or "create_copy"; see migration 0003. Kept as text rather than
    /// an enum because this struct mirrors a row, and the policy enum lives
    /// with the service that acts on it.
    std::string on_conflict{"fail"};

    std::optional<std::string> idempotency_key;
    std::optional<std::string> committed_version_id;
    UnixSeconds created_at{0};
    UnixSeconds expires_at{0};

    [[nodiscard]] bool open() const noexcept { return status == UploadStatus::Open; }
};

struct UploadChunk {
    std::string upload_session_id;
    std::int32_t chunk_index{0};
    std::string chunk_hash;  ///< SHA-256 hex of this chunk's bytes.
    std::int32_t size_bytes{0};
    UnixSeconds received_at{0};
};

enum class ChangeEventType { Create, Update, Delete, Rename };

std::string_view to_string(ChangeEventType type);
std::optional<ChangeEventType> change_event_type_from_string(std::string_view text);

struct ChangeEvent {
    std::string sync_root_id;
    std::int64_t event_seq{0};
    std::string file_id;
    std::optional<std::string> version_id;
    ChangeEventType event_type{ChangeEventType::Create};
    std::string path;                       ///< The path AFTER the event.
    std::optional<std::string> old_path;    ///< Set only for a rename.
    UnixSeconds created_at{0};
};

/// What a client was doing when it failed (migration 0004).
enum class SyncOperation { Upload, Download, Delete, Rename, Scan, Pull };

std::string_view to_string(SyncOperation operation);
std::optional<SyncOperation> sync_operation_from_string(std::string_view text);

/// Why it failed. Mirrors the client's `sync::EngineFailure`, plus Conflict,
/// which is not an engine failure but is still something the user may want
/// to see on the dashboard.
enum class SyncErrorKind {
    Configuration,
    Unauthorized,
    Transport,
    Protocol,
    LocalIo,
    StateStore,
    Conflict,
};

std::string_view to_string(SyncErrorKind kind);
std::optional<SyncErrorKind> sync_error_kind_from_string(std::string_view text);

/// One client-reported failure (FR-08).
///
/// Deduplicated while open: a device retrying a doomed upload bumps
/// `attempts` rather than writing another row, so the page stays readable.
struct SyncError {
    std::string id;
    std::string user_id;
    std::optional<std::string> device_id;
    std::optional<std::string> sync_root_id;
    std::optional<std::string> relative_path;
    SyncOperation operation{SyncOperation::Upload};
    SyncErrorKind kind{SyncErrorKind::Transport};
    std::string message;
    std::int64_t attempts{1};
    UnixSeconds first_seen_at{0};
    UnixSeconds last_seen_at{0};
    std::optional<UnixSeconds> resolved_at;

    [[nodiscard]] bool resolved() const noexcept { return resolved_at.has_value(); }
};

}  // namespace syncbox::models
