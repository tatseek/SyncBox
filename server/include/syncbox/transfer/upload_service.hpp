#pragma once

/// @file
/// Upload sessions, chunk acceptance, and the commit that turns verified
/// bytes into a version (spec 12.2, 12.3).
///
/// The route handlers above this are thin on purpose: every rule that decides
/// whether an upload is accepted lives here, where it can be tested against a
/// database without a socket, and where the ordering the commit depends on is
/// visible in one function rather than spread across four handlers.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/db/connection_pool.hpp"
#include "syncbox/models/entities.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::transfer {

enum class TransferFailure : std::uint8_t {
    InvalidPath,     ///< The relative path failed validation (spec 16.2).
    InvalidHash,     ///< Not a 64-character lowercase SHA-256.
    TooLarge,        ///< Beyond the configured maximum file size.
    NoSuchSyncRoot,  ///< Unknown, or owned by someone else.
    NoSuchSession,   ///< Unknown, or owned by someone else -- deliberately one case.
    SessionNotOpen,  ///< Already committed, cancelled or expired.
    SessionExpired,
    BadChunkIndex,      ///< Outside 0..chunk_count-1.
    BadChunkSize,       ///< Not the length the plan says that index must hold.
    ChunkHashMismatch,  ///< The bytes did not match the digest the client sent.
    IncompleteUpload,   ///< Complete was called with chunks still missing.
    ContentMismatch,    ///< Assembled content did not match the promised hash or size.
    StaleBase,          ///< Another device changed the file first (ADR-007).
    PathConflict,       ///< A different file already occupies the path.
    Storage,            ///< The filesystem failed.
    Internal,
};

std::string_view to_string(TransferFailure failure);

struct TransferConfig {
    /// Bytes per chunk. Server-chosen, not client-supplied: the chunk size
    /// bounds the request body the server must buffer, so letting a caller
    /// name it would let them name the server's memory use.
    std::uint32_t chunk_size{4u * 1024u * 1024u};

    /// Rejected beyond this (spec 16.3). 0 means no limit, which is not a
    /// configuration any deployment should choose.
    std::uint64_t max_file_bytes{5ull * 1024ull * 1024ull * 1024ull};

    /// How long an open session survives without progress before the reaper
    /// may take it.
    std::chrono::seconds session_ttl{std::chrono::hours{24}};
};

/// What to do when the base version turns out to be stale.
enum class ConflictPolicy : std::uint8_t {
    /// Refuse with StaleBase and change nothing. The caller decides.
    Fail,

    /// Preserve both (spec 13.5): commit the content to a deterministic
    /// conflict path beside the original, leaving the other device's version
    /// in place. The sync engine uses this, because it has no user to ask
    /// and discarding either side would lose work.
    CreateCopy,
};

/// What a client asked to upload.
struct CreateUploadRequest {
    std::string user_id;
    std::string device_id;
    std::string sync_root_id;
    std::string relative_path;
    std::uint64_t size_bytes{0};
    std::string content_hash;
    std::optional<std::string> base_version_id;
    std::optional<std::string> idempotency_key;

    ConflictPolicy on_conflict{ConflictPolicy::Fail};

    /// Used to name a conflict copy. The device's own name, as the user sees
    /// it in their device list, so the copy says who made it.
    std::string device_label;
};

/// Where an upload stands. The same shape answers create, chunk and progress,
/// so a client has one thing to parse at every step.
struct UploadProgress {
    models::UploadSession session;
    std::vector<int> received;  ///< Indexes already stored, ascending.
    std::vector<int> missing;   ///< Indexes still wanted, ascending.
    std::int64_t received_bytes{0};

    /// Set once the session has committed. Filled on a create that
    /// deduplicated and on every later call, so a client that lost the
    /// original response can still learn the outcome.
    std::optional<models::FileVersion> version;

    /// True when the content was already stored for this user and no chunk
    /// was ever uploaded (ADR-009).
    bool deduplicated{false};

    /// Set when the commit lost a race and the content was preserved
    /// elsewhere. Holds the path actually written, which is NOT the path the
    /// client asked for -- a client that ignores this field will think its
    /// edit landed where it meant it to.
    std::optional<std::string> conflict_path;
};

/// Orchestrates uploads. One instance, shared by every request.
class UploadService {
public:
    UploadService(std::shared_ptr<db::ConnectionPool> pool,
                  std::shared_ptr<storage::BlobStore> store, TransferConfig config,
                  std::function<std::int64_t()> clock = {});
    ~UploadService();

    UploadService(const UploadService&) = delete;
    UploadService& operator=(const UploadService&) = delete;

    /// Opens a session, or returns the one an earlier call with the same
    /// idempotency key opened.
    ///
    /// When the user already holds this content, the session is created and
    /// committed in the same call and `deduplicated` comes back true: there
    /// is nothing to transfer, and asking the client to send bytes the server
    /// already has would be the one case where chunking makes things slower.
    [[nodiscard]] Expected<UploadProgress, TransferFailure> create(
        const CreateUploadRequest& request);

    /// Verifies and stores one chunk.
    ///
    /// @param declared_hash optional `Content-SHA256` from the request. When
    ///        present it must match the bytes, which catches a corrupted
    ///        chunk at the point it arrives rather than at assembly, when the
    ///        client has already sent the rest of the file.
    [[nodiscard]] Expected<UploadProgress, TransferFailure> put_chunk(
        std::string_view user_id, std::string_view session_id, int index,
        std::span<const std::byte> bytes, std::optional<std::string> declared_hash);

    [[nodiscard]] Expected<UploadProgress, TransferFailure> progress(std::string_view user_id,
                                                                     std::string_view session_id);

    /// Assembles, verifies and commits. Idempotent: calling it again on a
    /// committed session returns that session's version rather than
    /// assembling a second time (spec 16.3).
    [[nodiscard]] Expected<UploadProgress, TransferFailure> complete(std::string_view user_id,
                                                                     std::string_view session_id);

    /// Abandons the session and deletes its chunks.
    [[nodiscard]] Expected<void, TransferFailure> cancel(std::string_view user_id,
                                                         std::string_view session_id);

    /// Where a version's content lives, for the download endpoint. Returns
    /// NoSuchSession when the version is not this user's, so probing version
    /// ids tells a caller nothing.
    struct Download {
        models::FileVersion version;
        std::filesystem::path path;
        std::uint64_t size_bytes{0};
    };

    [[nodiscard]] Expected<Download, TransferFailure> locate_download(std::string_view user_id,
                                                                      std::string_view version_id);

    /// Marks timed-out sessions expired and deletes their scratch space
    /// (spec 16.3). Returns how many sessions were reaped.
    [[nodiscard]] Expected<int, TransferFailure> reap_expired();

    [[nodiscard]] const TransferConfig& config() const noexcept;

    /// Chunk count for a file of @p size at the configured chunk size.
    /// An empty file has no chunks: there is nothing to send, and a
    /// zero-length chunk would only exist to be counted.
    [[nodiscard]] int chunk_count_for(std::uint64_t size) const;

    /// Length the chunk at @p index must have, given the total size.
    [[nodiscard]] std::uint32_t expected_chunk_size(std::uint64_t total, int index) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace syncbox::transfer
