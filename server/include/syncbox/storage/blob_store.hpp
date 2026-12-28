#pragma once

/// @file
/// Content-addressed storage for file content, and the scratch space uploads
/// are assembled in (spec 7.3).
///
/// The one rule this file exists to enforce: **no byte of a physical path
/// here comes from the client**. A storage key is derived from a validated
/// UUID and a validated 64-character hex digest, both of which the server
/// either generated or checked character by character. A relative path the
/// user chose never reaches the filesystem, so `..\..\windows\system32` is
/// not a traversal attempt the store has to defend against -- it is simply
/// not something the store is ever handed (spec 16.2).

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::storage {

enum class StorageErrorKind : std::uint8_t {
    Configuration,  ///< The root is unusable: missing, not a directory, not writable.
    InvalidName,    ///< An identifier failed validation before it was used as a path.
    NotFound,       ///< The blob or chunk asked for is not there.
    Io,             ///< The filesystem reported a failure.
    HashMismatch,   ///< Assembled content did not hash to what was promised.
    SizeMismatch,   ///< Assembled content was not the promised length.
};

std::string_view to_string(StorageErrorKind kind);

struct StorageError {
    StorageErrorKind kind{StorageErrorKind::Io};
    std::string message;
};

template <typename T>
using StorageResult = Expected<T, StorageError>;

/// True for exactly 64 lowercase hexadecimal characters.
///
/// Exposed because it is the gate every hash passes before it can become a
/// directory name, and a mapping that strict deserves its own test.
[[nodiscard]] bool is_sha256_hex(std::string_view text) noexcept;

/// What an assembly produced.
struct AssembledBlob {
    std::string content_hash;     ///< Recomputed from the bytes, not copied from the request.
    std::uint64_t size_bytes{0};
    bool already_present{false};  ///< The blob existed; the assembled copy was discarded.
};

/// A directory tree holding blobs and in-flight uploads.
///
/// Thread-safe for distinct sessions. Two threads writing the *same* chunk of
/// the same session is a client error, and the last writer wins; the content
/// is identical in any case, because the chunk is verified against its own
/// digest before it is accepted.
class BlobStore {
public:
    /// Creates the directory layout if it is absent and proves it is
    /// writable, so a misconfigured storage root fails at startup rather than
    /// on the first upload that reaches it.
    [[nodiscard]] static StorageResult<BlobStore> open(std::filesystem::path root);

    /// The server-generated storage key for a user's copy of some content.
    ///
    /// Scoped by user because deduplication is per-user (ADR-009): two
    /// accounts holding identical bytes get separate files, so neither can
    /// learn the other has them.
    [[nodiscard]] static StorageResult<std::string> storage_key(std::string_view user_id,
                                                                std::string_view content_hash);

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    /// Absolute path of a blob. The key must be one `storage_key` produced.
    [[nodiscard]] StorageResult<std::filesystem::path> blob_path(std::string_view key) const;

    [[nodiscard]] bool blob_exists(std::string_view key) const;

    [[nodiscard]] StorageResult<std::uint64_t> blob_size(std::string_view key) const;

    /// Removes a blob. Absent is success: the collector's job is to make it
    /// gone, and it already is.
    [[nodiscard]] StorageResult<void> remove_blob(std::string_view key) const;

    // --- upload scratch space ----------------------------------------------

    [[nodiscard]] StorageResult<void> begin_session(std::string_view session_id) const;

    /// Writes one chunk and returns its SHA-256.
    ///
    /// Written to a temporary name and renamed into place, so a chunk file
    /// that exists is a chunk file that is complete: an interrupted write
    /// cannot leave a short part that assembly would later join in silently.
    [[nodiscard]] StorageResult<std::string> write_chunk(std::string_view session_id, int index,
                                                         std::span<const std::byte> bytes) const;

    [[nodiscard]] bool has_chunk(std::string_view session_id, int index) const;

    /// Joins chunks 0..@p chunk_count-1, hashing as it goes, and installs the
    /// result as a blob only if the digest and the length both match.
    ///
    /// Streaming: the file is never held in memory, which is what lets a
    /// file larger than RAM be uploaded at all (NFR-03).
    [[nodiscard]] StorageResult<AssembledBlob> assemble(std::string_view session_id,
                                                        int chunk_count,
                                                        std::string_view expected_hash,
                                                        std::uint64_t expected_size,
                                                        std::string_view key) const;

    /// Deletes the session's scratch directory. Absent is success.
    [[nodiscard]] StorageResult<void> discard_session(std::string_view session_id) const;

    /// Scratch directories older than @p older_than, for the reaper. Returns
    /// session ids, not paths, so the caller works in the same terms the
    /// database does.
    [[nodiscard]] StorageResult<std::vector<std::string>> stale_sessions(
        std::chrono::seconds older_than) const;

private:
    explicit BlobStore(std::filesystem::path root) : root_(std::move(root)) {}

    [[nodiscard]] std::filesystem::path session_directory(std::string_view session_id) const;

    std::filesystem::path root_;
};

/// Name of one chunk file: six zero-padded digits plus `.part`, so a
/// directory listing sorts into assembly order.
[[nodiscard]] std::string chunk_filename(int index);

/// Largest chunk index the store will name. Six digits, and at the 4 MiB
/// default chunk size that is a 4 TiB file -- far past the configured
/// maximum, so the limit is never the thing a user meets first.
inline constexpr int kMaxChunkIndex = 999'999;

}  // namespace syncbox::storage
