#pragma once

/// @file
/// The change feed, device cursors, and the commits that carry no content
/// (spec 13.3, 15.5).
///
/// Content commits go through the upload path: they need bytes transferred
/// before there is anything to commit. A rename and a delete change only
/// metadata, so they commit here, in one transaction with the event that
/// announces them (ADR-006).

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/db/connection_pool.hpp"
#include "syncbox/models/entities.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::sync {

enum class SyncFailure : std::uint8_t {
    NoSuchSyncRoot,  ///< Unknown, or owned by someone else -- deliberately one case.
    NoSuchFile,
    InvalidPath,
    InvalidCursor,
    StalePath,       ///< Another device moved or deleted it first (ADR-007).
    PathConflict,    ///< Something already occupies the destination.
    NoSuchVersion,   ///< Unknown, or belongs to a different file.
    AlreadyCurrent,  ///< Restoring the version the file already has.
    Internal,
};

std::string_view to_string(SyncFailure failure);

/// A page of the change feed.
struct ChangePage {
    std::vector<models::ChangeEvent> events;

    /// The cursor to pass next. Equal to the request's when nothing came
    /// back, so a client that polls an idle root does not have to special-case
    /// the empty page.
    std::int64_t next_cursor{0};

    /// True when the page was truncated by the limit, so a caller knows to
    /// come straight back rather than wait for the poll interval.
    bool has_more{false};

    /// Where the server thinks this device is. A client that has lost its
    /// local state can start from this instead of replaying all of history.
    std::int64_t device_cursor{0};

    /// The highest sequence allocated in this root, so a client can show
    /// how far behind it is.
    std::int64_t head{0};
};

/// Largest page the feed will return, whatever the caller asks for. A limit
/// the client chooses is a limit on the server's memory.
inline constexpr int kMaxChangeLimit = 500;
inline constexpr int kDefaultChangeLimit = 100;

class SyncService {
public:
    explicit SyncService(std::shared_ptr<db::ConnectionPool> pool);
    ~SyncService();

    SyncService(const SyncService&) = delete;
    SyncService& operator=(const SyncService&) = delete;

    /// Events strictly after @p cursor, oldest first.
    [[nodiscard]] Expected<ChangePage, SyncFailure> changes_since(std::string_view user_id,
                                                                   std::string_view device_id,
                                                                   std::string_view sync_root_id,
                                                                   std::int64_t cursor,
                                                                   int limit);

    /// Records that the device has applied everything up to @p cursor.
    ///
    /// Never moves backwards: an acknowledgement that arrives out of order
    /// must not re-deliver changes the device already applied.
    [[nodiscard]] Expected<std::int64_t, SyncFailure> acknowledge(std::string_view user_id,
                                                                   std::string_view device_id,
                                                                   std::string_view sync_root_id,
                                                                   std::int64_t cursor);

    /// What a metadata-only commit produced.
    struct CommitResult {
        models::FileRecord file;
        std::int64_t event_seq{0};
    };

    /// Moves a file, refusing when another device moved it first.
    ///
    /// @p expected_generation is the stale check. A client passes the
    /// `path_generation` it last saw; a mismatch means its view of where the
    /// file lives is out of date, and the move is refused rather than
    /// silently undoing someone else's.
    [[nodiscard]] Expected<CommitResult, SyncFailure> rename(std::string_view user_id,
                                                              std::string_view file_id,
                                                              std::string_view new_path,
                                                              std::int64_t expected_generation);

    /// Tombstones a file (spec 13.6). The row is kept, so an offline device
    /// learns the file was deleted rather than finding it absent and
    /// re-uploading it.
    [[nodiscard]] Expected<CommitResult, SyncFailure> remove(std::string_view user_id,
                                                              std::string_view file_id);

    /// The active files in a root, for a client reconciling from scratch.
    [[nodiscard]] Expected<std::vector<models::FileRecord>, SyncFailure> list_files(
        std::string_view user_id, std::string_view sync_root_id);

    [[nodiscard]] Expected<models::FileRecord, SyncFailure> find_file(std::string_view user_id,
                                                                       std::string_view file_id);

    [[nodiscard]] Expected<std::vector<models::FileVersion>, SyncFailure> list_versions(
        std::string_view user_id, std::string_view file_id);

    /// What a restore produced.
    struct RestoreResult {
        models::FileRecord file;
        models::FileVersion version;  ///< The NEW version, not the one restored from.
        std::int64_t event_seq{0};
    };

    /// Makes an older version current again (FR-08).
    ///
    /// This appends rather than rewinds: a new version is created carrying
    /// the old content, and the versions in between are kept. Deleting them
    /// would make "restore" a destructive operation offered one click away
    /// from a history page, and an accidental restore would be the one kind
    /// of mistake this system could not undo.
    ///
    /// No bytes move. The old version's blob is still stored and still
    /// referenced, so restoring is a metadata commit and costs one more
    /// reference, not one more copy (ADR-009).
    ///
    /// @p device_id is recorded as the author, so the activity feed can say
    /// which session did it.
    [[nodiscard]] Expected<RestoreResult, SyncFailure> restore(std::string_view user_id,
                                                                std::string_view device_id,
                                                                std::string_view file_id,
                                                                std::string_view version_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace syncbox::sync
