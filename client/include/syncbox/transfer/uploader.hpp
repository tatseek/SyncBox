#pragma once

/// @file
/// Driving an upload session from the client side (spec 12.3).
///
/// Resumable by construction: every step asks the server what it still
/// wants rather than assuming, so an upload interrupted at chunk 400 of 500
/// resumes at 400 instead of starting over. That matters more than it looks
/// -- without it, a large transfer over a flaky link may never finish, since
/// each restart has the same chance of failing again.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/net/http_client.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::transfer {

enum class UploadFailure : std::uint8_t {
    FileUnreadable,   ///< The local file could not be opened or hashed.
    FileChanged,      ///< It was modified while it was being sent.
    Unauthorized,     ///< The token was rejected.
    Rejected,         ///< The server refused the upload; see `detail`.
    Conflict,         ///< A stale base or an occupied path.
    Transport,        ///< The server could not be reached.
    MalformedReply,   ///< The server answered, but not with what the protocol says.
};

std::string_view to_string(UploadFailure failure);

struct UploadError {
    UploadFailure kind{UploadFailure::Transport};
    std::string message;
    int status{0};  ///< HTTP status, when there was one.
};

struct UploadRequest {
    std::string sync_root_id;
    std::string relative_path;
    std::filesystem::path local_path;

    /// The version this edit is based on, or nullopt for a new file. A wrong
    /// value is refused by the server rather than silently overwriting
    /// someone else's change (ADR-007).
    std::optional<std::string> base_version_id;

    /// Replays safely when set. Generated per logical upload, reused across
    /// retries of that same upload, never shared between two of them.
    std::optional<std::string> idempotency_key;

    /// Ask the server to keep both sides when the base turns out to be
    /// stale, rather than refusing the upload (spec 13.4). The local edit
    /// lands beside the winner under a conflict name instead of being lost,
    /// at the cost of a file the user has to look at.
    bool preserve_both{false};
};

struct UploadOutcome {
    std::string session_id;
    std::string version_id;
    std::string file_id;
    std::string content_hash;
    std::uint64_t size_bytes{0};
    int chunks_sent{0};
    int chunk_count{0};
    bool deduplicated{false};  ///< The server already held the content.

    /// Where the content actually landed, when `preserve_both` was set and
    /// a conflict occurred. Absent on an ordinary upload.
    std::optional<std::string> conflict_path;
};

/// Progress callback: (chunks done, chunks total, bytes sent).
using ProgressCallback = std::function<void(int, int, std::uint64_t)>;

class Uploader {
public:
    /// @param client        one per server; not shared between threads.
    /// @param access_token  the bearer token, without the "Bearer " prefix.
    Uploader(net::HttpClient& client, std::string access_token);

    void on_progress(ProgressCallback callback) { progress_ = std::move(callback); }

    [[nodiscard]] Expected<UploadOutcome, UploadError> upload(const UploadRequest& request);

private:
    net::HttpClient& client_;
    std::string access_token_;
    ProgressCallback progress_;

    [[nodiscard]] syncbox::HeaderMap authorized() const;
};

}  // namespace syncbox::transfer
