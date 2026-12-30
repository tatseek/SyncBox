#include "syncbox/transfer/uploader.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

#include <spdlog/spdlog.h>

#include "syncbox/transfer/chunker.hpp"
#include "syncbox/utilities/path_encoding.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::transfer {
namespace {

UploadError transport_error(const net::TransportError& error) {
    return UploadError{UploadFailure::Transport,
                       std::string{net::to_string(error.kind)} + ": " + error.message, 0};
}

/// Turns a non-2xx answer into something a caller can branch on.
UploadError from_status(const net::Response& response) {
    std::string message = "the server answered " + std::to_string(response.status);
    if (const auto json = response.json()) {
        if (json->contains("error") && (*json)["error"].contains("message")) {
            message = (*json)["error"]["message"].get<std::string>();
        }
    }

    UploadFailure kind = UploadFailure::Rejected;
    if (response.status == 401 || response.status == 403) kind = UploadFailure::Unauthorized;
    if (response.status == 409) kind = UploadFailure::Conflict;
    if (response.status >= 500) kind = UploadFailure::Transport;

    return UploadError{kind, std::move(message), response.status};
}

std::optional<std::string> string_field(const nlohmann::json& json, const char* name) {
    if (!json.contains(name) || !json[name].is_string()) return std::nullopt;
    return json[name].get<std::string>();
}

}  // namespace

std::string_view to_string(UploadFailure failure) {
    switch (failure) {
        case UploadFailure::FileUnreadable: return "file_unreadable";
        case UploadFailure::FileChanged: return "file_changed";
        case UploadFailure::Unauthorized: return "unauthorized";
        case UploadFailure::Rejected: return "rejected";
        case UploadFailure::Conflict: return "conflict";
        case UploadFailure::Transport: return "transport";
        case UploadFailure::MalformedReply: return "malformed_reply";
    }
    return "transport";
}

Uploader::Uploader(net::HttpClient& client, std::string access_token)
    : client_(client), access_token_(std::move(access_token)) {}

syncbox::HeaderMap Uploader::authorized() const {
    syncbox::HeaderMap headers;
    headers["Authorization"] = "Bearer " + access_token_;
    return headers;
}

Expected<UploadOutcome, UploadError> Uploader::upload(const UploadRequest& request) {
    // --- measure and hash the local file ------------------------------------
    std::error_code ec;
    const auto size = std::filesystem::file_size(request.local_path, ec);
    if (ec) {
        return Unexpected<UploadError>{UploadError{
            UploadFailure::FileUnreadable,
            "cannot stat " + utilities::to_utf8(request.local_path) + ": " + ec.message(), 0}};
    }

    auto hashed = utilities::sha256_file(request.local_path);
    if (!hashed) {
        return Unexpected<UploadError>{
            UploadError{UploadFailure::FileUnreadable,
                        "cannot hash " + utilities::to_utf8(request.local_path) + ": " +
                            std::string{utilities::describe(hashed.error())},
                        0}};
    }

    // --- open the session ---------------------------------------------------
    nlohmann::json body{
        {"sync_root_id", request.sync_root_id},
        {"relative_path", request.relative_path},
        {"size_bytes", size},
        {"content_hash", *hashed},
    };
    if (request.base_version_id) body["base_version_id"] = *request.base_version_id;
    if (request.preserve_both) body["on_conflict"] = "create_copy";

    // The key defaults to the content and destination, so an interrupted
    // upload replayed from a cold start finds its own earlier session rather
    // than opening a second one (spec 17.3).
    const std::string key = request.idempotency_key.value_or(utilities::sha256_string(
        request.sync_root_id + "\n" + request.relative_path + "\n" + *hashed));

    auto created = client_.post_json("/api/v1/uploads", body, key, authorized());
    if (!created) return Unexpected<UploadError>{transport_error(created.error())};
    if (!created->ok()) return Unexpected<UploadError>{from_status(*created)};

    const auto session_json = created->json();
    if (!session_json || !session_json->is_object()) {
        return Unexpected<UploadError>{UploadError{UploadFailure::MalformedReply,
                                                   "the upload session reply was not a JSON object",
                                                   created->status}};
    }

    const auto session_id = string_field(*session_json, "upload_session_id");
    if (!session_id) {
        return Unexpected<UploadError>{UploadError{UploadFailure::MalformedReply,
                                                   "the reply carried no upload_session_id",
                                                   created->status}};
    }

    UploadOutcome outcome;
    outcome.session_id = *session_id;
    outcome.content_hash = *hashed;
    outcome.size_bytes = size;
    outcome.chunk_count = session_json->value("chunk_count", 0);
    outcome.deduplicated = session_json->value("deduplicated", false);

    const auto chunk_size =
        static_cast<std::uint32_t>(session_json->value("chunk_size", kDefaultChunkSize));
    const ChunkPlan plan = plan_chunks(size, chunk_size);

    const bool already_committed = session_json->value("status", std::string{}) == "committed";

    // --- send what the server is still missing ------------------------------
    //
    // A committed session wants nothing, whatever else the reply says: it
    // deduplicated, or an earlier call finished it. Trusting the status over
    // the list means one wrong field cannot send the client into a loop of
    // chunks the server will refuse.
    std::vector<int> missing = already_committed
                                   ? std::vector<int>{}
                                   : session_json->value("missing_chunks", std::vector<int>{});
    std::uint64_t sent_bytes = 0;

    if (progress_) {
        progress_(plan.chunk_count - static_cast<int>(missing.size()), plan.chunk_count, 0);
    }

    for (const int index : missing) {
        const ChunkSpec spec = plan.at(index);

        auto bytes = read_chunk(request.local_path, spec);
        if (!bytes) {
            const auto kind = bytes.error() == ChunkReadError::ShortRead
                                  ? UploadFailure::FileChanged
                                  : UploadFailure::FileUnreadable;
            return Unexpected<UploadError>{
                UploadError{kind, std::string{describe(bytes.error())}, 0}};
        }

        syncbox::HeaderMap headers = authorized();
        headers["Content-Type"] = "application/octet-stream";
        // Sent so the server rejects a corrupted chunk the moment it lands,
        // rather than at assembly once the whole file has been transferred.
        headers["Content-SHA256"] = utilities::sha256_string(*bytes);

        const std::string target =
            "/api/v1/uploads/" + outcome.session_id + "/chunks/" + std::to_string(index);

        auto put = client_.put_bytes(target, *bytes, std::move(headers));
        if (!put) return Unexpected<UploadError>{transport_error(put.error())};
        if (!put->ok()) return Unexpected<UploadError>{from_status(*put)};

        ++outcome.chunks_sent;
        sent_bytes += spec.size;
        if (progress_) {
            progress_(plan.chunk_count - static_cast<int>(missing.size()) + outcome.chunks_sent,
                      plan.chunk_count, sent_bytes);
        }
    }

    // --- commit --------------------------------------------------------------
    // Already committed by the create call, which means the server held the
    // content: there is nothing left to do and calling complete would only
    // ask it to look the session up again.
    if (already_committed) {
        if (session_json->contains("version")) {
            const auto& version = (*session_json)["version"];
            outcome.version_id = version.value("id", std::string{});
            outcome.file_id = version.value("file_id", std::string{});
        }
        spdlog::debug("upload {} was satisfied from existing content", outcome.session_id);
        return outcome;
    }

    auto completed = client_.post_json("/api/v1/uploads/" + outcome.session_id + "/complete",
                                       nlohmann::json::object(), key + ":complete", authorized());
    if (!completed) return Unexpected<UploadError>{transport_error(completed.error())};
    if (!completed->ok()) return Unexpected<UploadError>{from_status(*completed)};

    const auto final_json = completed->json();
    if (!final_json || !final_json->contains("version")) {
        return Unexpected<UploadError>{UploadError{UploadFailure::MalformedReply,
                                                   "the completed upload reported no version",
                                                   completed->status}};
    }

    const auto& version = (*final_json)["version"];
    outcome.version_id = version.value("id", std::string{});
    outcome.file_id = version.value("file_id", std::string{});
    outcome.deduplicated = final_json->value("deduplicated", outcome.deduplicated);
    if (final_json->contains("conflict_path")) {
        outcome.conflict_path = (*final_json)["conflict_path"].get<std::string>();
    }

    return outcome;
}

}  // namespace syncbox::transfer
