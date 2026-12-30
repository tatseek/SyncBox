#include "syncbox/transfer/downloader.hpp"

#include <random>
#include <system_error>
#include <utility>

#include <spdlog/spdlog.h>

#include "syncbox/utilities/path_encoding.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::transfer {
namespace {

/// A temporary name next to the destination, unlikely to collide with
/// another download of the same file running at the same time.
std::filesystem::path temporary_beside(const std::filesystem::path& destination) {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const auto token = rng();

    char suffix[32];
    std::snprintf(suffix, sizeof(suffix), ".syncbox-%016llx.part",
                  static_cast<unsigned long long>(token));

    auto temporary = destination;
    temporary += suffix;
    return temporary;
}

/// Deletes the temporary file, ignoring failure: the download has already
/// failed, and a second error about cleanup would bury the first.
void discard(const std::filesystem::path& path) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

}  // namespace

std::string_view to_string(DownloadFailure failure) {
    switch (failure) {
        case DownloadFailure::Unauthorized: return "unauthorized";
        case DownloadFailure::NotFound: return "not_found";
        case DownloadFailure::Transport: return "transport";
        case DownloadFailure::HashMismatch: return "hash_mismatch";
        case DownloadFailure::SizeMismatch: return "size_mismatch";
        case DownloadFailure::CannotWrite: return "cannot_write";
        case DownloadFailure::CannotReplace: return "cannot_replace";
    }
    return "transport";
}

Downloader::Downloader(net::HttpClient& client, std::string access_token)
    : client_(client), access_token_(std::move(access_token)) {}

Expected<DownloadOutcome, DownloadError> Downloader::download(const DownloadRequest& request) {
    const auto destination = std::filesystem::absolute(request.destination);
    const auto directory = destination.parent_path();

    std::error_code ec;
    if (!directory.empty() && !std::filesystem::exists(directory, ec)) {
        std::filesystem::create_directories(directory, ec);
        if (ec) {
            return Unexpected<DownloadError>{DownloadError{
                DownloadFailure::CannotWrite,
                "cannot create " + utilities::to_utf8(directory) + ": " + ec.message(), 0}};
        }
    }

    // Step 1: into the destination's own directory, so the rename later is a
    // rename and not a cross-device copy.
    const auto temporary = temporary_beside(destination);

    syncbox::HeaderMap headers;
    headers["Authorization"] = "Bearer " + access_token_;

    auto response =
        client_.download_to_file("/api/v1/downloads/" + request.version_id, temporary, headers);

    if (!response) {
        discard(temporary);
        return Unexpected<DownloadError>{DownloadError{
            DownloadFailure::Transport,
            std::string{net::to_string(response.error().kind)} + ": " + response.error().message,
            0}};
    }

    if (!response->ok()) {
        discard(temporary);

        DownloadFailure kind = DownloadFailure::Transport;
        if (response->status == 404) kind = DownloadFailure::NotFound;
        if (response->status == 401 || response->status == 403) {
            kind = DownloadFailure::Unauthorized;
        }

        std::string message = "the server answered " + std::to_string(response->status);
        const auto json = nlohmann::json::parse(response->body, nullptr, false);
        if (!json.is_discarded() && json.contains("error") && json["error"].contains("message")) {
            message = json["error"]["message"].get<std::string>();
        }
        return Unexpected<DownloadError>{DownloadError{kind, std::move(message), response->status}};
    }

    // Step 2: verify before anything is put in place.
    if (request.expected_size && *request.expected_size != response->bytes_written) {
        discard(temporary);
        return Unexpected<DownloadError>{
            DownloadError{DownloadFailure::SizeMismatch,
                          "received " + std::to_string(response->bytes_written) +
                              " bytes, expected " + std::to_string(*request.expected_size),
                          response->status}};
    }

    auto actual = utilities::sha256_file(temporary);
    if (!actual) {
        discard(temporary);
        return Unexpected<DownloadError>{DownloadError{
            DownloadFailure::CannotWrite,
            "cannot hash the downloaded file: " + std::string{utilities::describe(actual.error())},
            response->status}};
    }

    // The caller's expectation takes precedence; the server's header is the
    // fallback. Checking only the header would verify the response against
    // itself, which catches corruption in transit but not the wrong file.
    std::string expected;
    if (request.expected_hash) {
        expected = *request.expected_hash;
    } else if (const auto it = response->headers.find("X-Content-Sha256");
               it != response->headers.end()) {
        expected = it->second;
    }

    if (!expected.empty() && expected != *actual) {
        discard(temporary);
        return Unexpected<DownloadError>{DownloadError{
            DownloadFailure::HashMismatch,
            "the downloaded content hashes to " + *actual + ", not " + expected, response->status}};
    }

    // Step 3: replace. Up to this point the destination has not been touched,
    // so every failure above leaves the user's existing file intact.
    const bool existed = std::filesystem::exists(destination, ec);

    std::filesystem::rename(temporary, destination, ec);
    if (ec) {
        discard(temporary);
        return Unexpected<DownloadError>{DownloadError{
            DownloadFailure::CannotReplace,
            "cannot move the verified file into place: " + ec.message(), response->status}};
    }

    DownloadOutcome outcome;
    outcome.version_id = request.version_id;
    outcome.content_hash = *actual;
    outcome.size_bytes = response->bytes_written;
    outcome.path = destination;
    outcome.replaced_existing = existed;

    spdlog::debug("downloaded version {} to {} ({} bytes)", request.version_id,
                  utilities::to_utf8(destination), outcome.size_bytes);
    return outcome;
}

}  // namespace syncbox::transfer
