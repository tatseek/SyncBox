#include "syncbox/routes/transfer_routes.hpp"

#include <charconv>
#include <cstddef>
#include <span>
#include <string>

#include <spdlog/spdlog.h>

#include "syncbox/models/uuid.hpp"
#include "syncbox/routes/support.hpp"
#include "syncbox/storage/blob_store.hpp"

namespace syncbox::routes {
namespace {

using transfer::TransferFailure;
using transfer::UploadProgress;

/// Maps a transfer failure to the status and code a client sees.
///
/// Every mapping here is a decision about what to tell a caller, so they are
/// in one table rather than scattered across handlers: a 404 that should
/// have been a 409 is easy to miss when the choice is made inline.
http::Problem to_problem(TransferFailure failure) {
    switch (failure) {
        case TransferFailure::InvalidPath:
            return http::unprocessable("relative_path is not a valid path inside a sync root");
        case TransferFailure::InvalidHash:
            return http::unprocessable("content_hash must be 64 lowercase hex characters");
        case TransferFailure::TooLarge:
            return http::payload_too_large("the file exceeds the maximum upload size");
        case TransferFailure::NoSuchSyncRoot:
            return http::not_found("no such sync root");
        case TransferFailure::NoSuchSession:
            return http::not_found("no such upload session");
        case TransferFailure::SessionNotOpen:
            return http::conflict("this upload session is no longer accepting changes");
        case TransferFailure::SessionExpired:
            return http::conflict("this upload session has expired; start a new one");
        case TransferFailure::BadChunkIndex:
            return http::not_found("that chunk index is not part of this upload");
        case TransferFailure::BadChunkSize:
            return http::unprocessable("the chunk is not the length this index must hold");
        case TransferFailure::ChunkHashMismatch:
            return http::unprocessable("the chunk does not match the digest you sent");
        case TransferFailure::IncompleteUpload:
            return http::conflict("some chunks have not been received yet");
        case TransferFailure::ContentMismatch:
            return http::unprocessable(
                "the assembled file does not match the hash or size you declared");
        case TransferFailure::StaleBase:
            return http::conflict(
                "the file changed since base_version_id was read; fetch it and try again");
        case TransferFailure::PathConflict:
            return http::conflict("something else already occupies that path");
        case TransferFailure::Storage:
        case TransferFailure::Internal:
            return http::internal_error();
    }
    return http::internal_error();
}

[[noreturn]] void fail(TransferFailure failure) { throw http::HttpError{to_problem(failure)}; }

nlohmann::json version_json(const models::FileVersion& version) {
    nlohmann::json json{
        {"id", version.id},
        {"file_id", version.file_id},
        {"version_number", version.version_number},
        {"content_hash", version.content_hash},
        {"size_bytes", version.size_bytes},
        {"created_at", version.created_at},
    };
    if (version.created_by_device_id) json["created_by_device_id"] = *version.created_by_device_id;
    if (version.base_version_id) json["base_version_id"] = *version.base_version_id;
    return json;
}

nlohmann::json progress_json(const UploadProgress& progress) {
    const auto& session = progress.session;

    nlohmann::json json{
        {"upload_session_id", session.id},
        {"sync_root_id", session.sync_root_id},
        {"relative_path", session.relative_path},
        {"size_bytes", session.expected_size},
        {"content_hash", session.expected_hash},
        {"chunk_size", session.chunk_size},
        {"chunk_count", session.chunk_count},
        {"status", models::to_string(session.status)},
        {"received_chunks", progress.received.size()},
        {"received_bytes", progress.received_bytes},
        {"missing_chunks", progress.missing},
        {"expires_at", session.expires_at},
        {"deduplicated", progress.deduplicated},
    };
    if (session.base_version_id) json["base_version_id"] = *session.base_version_id;
    if (session.file_id) json["file_id"] = *session.file_id;
    if (progress.version) json["version"] = version_json(*progress.version);
    // Present only when the commit lost a race. A client that ignores it
    // will believe its edit landed at the path it asked for.
    if (progress.conflict_path) json["conflict_path"] = *progress.conflict_path;
    return json;
}

/// Parses a chunk index from a path segment.
///
/// Strict: `007`, `+7` and `7 ` are all refused. A lenient parse would let
/// two spellings of one index exist, and the index is a filename.
std::optional<int> parse_index(std::string_view text) {
    if (text.empty() || text.size() > 7) return std::nullopt;
    if (text.size() > 1 && text.front() == '0') return std::nullopt;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
    }

    int value = 0;
    const auto* begin = text.data();
    const auto result = std::from_chars(begin, begin + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != begin + text.size()) return std::nullopt;
    return value;
}

std::optional<std::string> header_value(const http::Request& request, std::string_view name) {
    const std::string* found = request.header(name);
    if (found == nullptr || found->empty()) return std::nullopt;
    return *found;
}

std::string require_session_id(const http::Request& request) {
    const std::string id = request.param("sessionId").value_or("");
    if (!is_uuid(id)) throw http::HttpError{http::not_found("no such upload session")};
    return id;
}

}  // namespace

void register_transfer_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                              std::shared_ptr<transfer::UploadService> uploads) {
    // --- create -------------------------------------------------------------
    router.post("/api/v1/uploads", [auth, uploads](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const auto body = parse_json_object(request);

        transfer::CreateUploadRequest create;
        create.user_id = principal.user_id;
        create.device_id = principal.device_id;
        create.sync_root_id = require_string(body, "sync_root_id", 64);
        create.relative_path = require_string(body, "relative_path", 1024);
        create.content_hash = require_string(body, "content_hash", 64);

        if (!body.contains("size_bytes") || !body["size_bytes"].is_number_unsigned()) {
            throw http::HttpError{http::unprocessable(
                "size_bytes must be a non-negative integer",
                nlohmann::json{{"field", "size_bytes"}})};
        }
        create.size_bytes = body["size_bytes"].get<std::uint64_t>();

        if (body.contains("base_version_id") && !body["base_version_id"].is_null()) {
            create.base_version_id = require_string(body, "base_version_id", 64);
        }
        // The header is the idempotency key (spec 17.3): a replayed create
        // returns the session the first call opened instead of a second one.
        create.idempotency_key = header_value(request, "Idempotency-Key");

        // Defaults to refusing, which is what every caller before the sync
        // engine expected. Only a caller that says so gets preserve-both.
        const std::string policy = optional_string(body, "on_conflict", "fail", 16);
        if (policy == "create_copy") {
            create.on_conflict = transfer::ConflictPolicy::CreateCopy;
        } else if (policy != "fail") {
            throw http::HttpError{http::unprocessable(
                "on_conflict must be \"fail\" or \"create_copy\"",
                nlohmann::json{{"field", "on_conflict"}})};
        }

        auto result = uploads->create(create);
        if (!result) fail(result.error());

        // 200 rather than 201 when the content was already held: nothing was
        // created, and a client that sees 201 will expect to upload.
        const int status = result->deduplicated ? 200 : 201;
        return http::Response::json(status, progress_json(*result));
    });

    // --- progress -----------------------------------------------------------
    router.get("/api/v1/uploads/{sessionId}", [auth, uploads](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string session_id = require_session_id(request);

        auto result = uploads->progress(principal.user_id, session_id);
        if (!result) fail(result.error());
        return http::Response::json(200, progress_json(*result));
    });

    // --- one chunk ----------------------------------------------------------
    router.put("/api/v1/uploads/{sessionId}/chunks/{index}",
               [auth, uploads](const http::Request& request) {
                   const auto principal = require_auth(*auth, request);
                   const std::string session_id = require_session_id(request);

                   const auto index = parse_index(request.param("index").value_or(""));
                   if (!index) {
                       throw http::HttpError{http::not_found("that is not a chunk index")};
                   }

                   auto declared = header_value(request, "Content-SHA256");
                   if (declared && !storage::is_sha256_hex(*declared)) {
                       throw http::HttpError{http::unprocessable(
                           "Content-SHA256 must be 64 lowercase hex characters")};
                   }

                   const std::span<const std::byte> bytes{
                       reinterpret_cast<const std::byte*>(request.body.data()),
                       request.body.size()};

                   auto result = uploads->put_chunk(principal.user_id, session_id, *index, bytes,
                                                    std::move(declared));
                   if (!result) fail(result.error());
                   return http::Response::json(200, progress_json(*result));
               });

    // --- complete -----------------------------------------------------------
    router.post("/api/v1/uploads/{sessionId}/complete",
                [auth, uploads](const http::Request& request) {
                    const auto principal = require_auth(*auth, request);
                    const std::string session_id = require_session_id(request);

                    auto result = uploads->complete(principal.user_id, session_id);
                    if (!result) fail(result.error());

                    // 200, not 201: completing a second time is a lookup, and
                    // a client cannot tell which call it made without this
                    // staying the same either way.
                    return http::Response::json(200, progress_json(*result));
                });

    // --- cancel -------------------------------------------------------------
    router.del("/api/v1/uploads/{sessionId}", [auth, uploads](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string session_id = require_session_id(request);

        auto result = uploads->cancel(principal.user_id, session_id);
        if (!result) fail(result.error());
        return http::Response::no_content();
    });

    // --- download -----------------------------------------------------------
    router.get("/api/v1/downloads/{versionId}", [auth, uploads](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        const std::string version_id = request.param("versionId").value_or("");
        if (!is_uuid(version_id)) {
            throw http::HttpError{http::not_found("no such version")};
        }

        auto found = uploads->locate_download(principal.user_id, version_id);
        if (!found) {
            if (found.error() == TransferFailure::NoSuchSession) {
                throw http::HttpError{http::not_found("no such version")};
            }
            fail(found.error());
        }

        // The digest travels with the content so the client can verify what
        // it received before it replaces a local file with it (spec 12.4).
        return http::Response::file(200, found->path, found->size_bytes)
            .with_header("X-Content-Sha256", found->version.content_hash)
            .with_header("X-Version-Id", found->version.id);
    });
}

}  // namespace syncbox::routes
