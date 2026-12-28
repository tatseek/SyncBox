#pragma once

/// @file
/// Fetching a version and putting it in place safely (spec 12.4).
///
/// The sequence is the whole point, and it is not negotiable:
///
///   1. stream to a temporary file in the destination's own directory
///   2. verify the complete hash
///   3. rename over the destination
///
/// Step 1 is in the same directory so the rename in step 3 stays within one
/// filesystem and is therefore atomic; a temp file in the system temp
/// directory would turn it into a copy, which can be interrupted halfway and
/// leave a half-written file where the user's data used to be. Step 2 before
/// step 3 means a truncated or corrupted download never replaces anything:
/// on any failure the destination is left exactly as it was.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "syncbox/net/http_client.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::transfer {

enum class DownloadFailure : std::uint8_t {
    Unauthorized,
    NotFound,
    Transport,
    HashMismatch,     ///< What arrived is not what was asked for; nothing was replaced.
    SizeMismatch,
    CannotWrite,      ///< The temporary file could not be created or written.
    CannotReplace,    ///< Verified content, but the rename into place failed.
};

std::string_view to_string(DownloadFailure failure);

struct DownloadError {
    DownloadFailure kind{DownloadFailure::Transport};
    std::string message;
    int status{0};
};

struct DownloadRequest {
    std::string version_id;
    std::filesystem::path destination;

    /// Checked against the downloaded content when set. The server also
    /// sends the digest in `X-Content-Sha256`; supplying it here means the
    /// check is against what the *caller* expected, not only against what
    /// the server claimed in the same response that carried the bytes.
    std::optional<std::string> expected_hash;

    /// Checked when set, before the hash: a length mismatch is cheaper to
    /// detect and says more plainly what went wrong.
    std::optional<std::uint64_t> expected_size;
};

struct DownloadOutcome {
    std::string version_id;
    std::string content_hash;
    std::uint64_t size_bytes{0};
    std::filesystem::path path;
    bool replaced_existing{false};
};

class Downloader {
public:
    Downloader(net::HttpClient& client, std::string access_token);

    [[nodiscard]] Expected<DownloadOutcome, DownloadError> download(
        const DownloadRequest& request);

private:
    net::HttpClient& client_;
    std::string access_token_;
};

}  // namespace syncbox::transfer
