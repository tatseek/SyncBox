#include "syncbox/routes/sync_routes.hpp"

#include <charconv>
#include <string>

#include <spdlog/spdlog.h>

#include "syncbox/models/uuid.hpp"
#include "syncbox/routes/support.hpp"

namespace syncbox::routes {
namespace {

using sync::SyncFailure;

http::Problem to_problem(SyncFailure failure) {
    switch (failure) {
        case SyncFailure::NoSuchSyncRoot:
            return http::not_found("no such sync root");
        case SyncFailure::NoSuchFile:
            return http::not_found("no such file");
        case SyncFailure::InvalidPath:
            return http::unprocessable("that is not a valid path inside a sync root");
        case SyncFailure::InvalidCursor:
            return http::unprocessable("cursor must be between 0 and the root's head");
        case SyncFailure::StalePath:
            return http::conflict(
                "the file moved or was deleted by another device; fetch it and try again");
        case SyncFailure::PathConflict:
            return http::conflict("something already occupies the destination path");
        case SyncFailure::NoSuchVersion:
            return http::not_found("no such version of this file");
        case SyncFailure::AlreadyCurrent:
            return http::conflict("that version is already the current one");
        case SyncFailure::Internal:
            return http::internal_error();
    }
    return http::internal_error();
}

[[noreturn]] void fail(SyncFailure failure) { throw http::HttpError{to_problem(failure)}; }

/// Parses a non-negative integer query value. Absent means @p fallback;
/// present but malformed is an error, because silently treating `cursor=abc`
/// as zero would replay the whole history.
std::int64_t integer_param(const http::Request& request, std::string_view name,
                           std::int64_t fallback) {
    const auto raw = request.query_value(name);
    if (!raw || raw->empty()) return fallback;

    std::int64_t value = 0;
    const auto* begin = raw->data();
    const auto result = std::from_chars(begin, begin + raw->size(), value);
    if (result.ec != std::errc{} || result.ptr != begin + raw->size() || value < 0) {
        throw http::HttpError{http::unprocessable(
            "query parameter must be a non-negative integer",
            nlohmann::json{{"parameter", std::string{name}}})};
    }
    return value;
}

std::string require_root_id(const http::Request& request) {
    const auto id = request.query_value("sync_root_id");
    if (!id || !is_uuid(*id)) {
        throw http::HttpError{http::unprocessable("sync_root_id must be a UUID")};
    }
    return *id;
}

std::string require_file_id(const http::Request& request) {
    const std::string id = request.param("fileId").value_or("");
    if (!is_uuid(id)) throw http::HttpError{http::not_found("no such file")};
    return id;
}

nlohmann::json event_json(const models::ChangeEvent& event) {
    nlohmann::json json{
        {"event_seq", event.event_seq},
        {"file_id", event.file_id},
        {"event_type", models::to_string(event.event_type)},
        {"path", event.path},
        {"created_at", event.created_at},
    };
    if (event.version_id) json["version_id"] = *event.version_id;
    if (event.old_path) json["old_path"] = *event.old_path;
    return json;
}

nlohmann::json file_json(const models::FileRecord& file) {
    nlohmann::json json{
        {"id", file.id},
        {"sync_root_id", file.sync_root_id},
        {"relative_path", file.relative_path},
        {"entry_type", models::to_string(file.entry_type)},
        {"path_generation", file.path_generation},
        {"is_deleted", file.is_deleted},
    };
    if (file.current_version_id) json["current_version_id"] = *file.current_version_id;
    return json;
}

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

}  // namespace

void register_sync_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                          std::shared_ptr<sync::SyncService> sync) {
    // --- the change feed ----------------------------------------------------
    router.get("/api/v1/sync/changes", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string root_id = require_root_id(request);

        const auto cursor = integer_param(request, "cursor", 0);
        const auto limit = integer_param(request, "limit", sync::kDefaultChangeLimit);

        auto page = sync->changes_since(principal.user_id, principal.device_id, root_id, cursor,
                                        static_cast<int>(limit));
        if (!page) fail(page.error());

        nlohmann::json events = nlohmann::json::array();
        for (const auto& event : page->events) events.push_back(event_json(event));

        return http::Response::json(200, nlohmann::json{
                                             {"sync_root_id", root_id},
                                             {"events", std::move(events)},
                                             {"cursor", cursor},
                                             {"next_cursor", page->next_cursor},
                                             {"has_more", page->has_more},
                                             {"device_cursor", page->device_cursor},
                                             {"head", page->head},
                                         });
    });

    router.post("/api/v1/sync/ack", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const auto body = parse_json_object(request);

        const std::string root_id = require_string(body, "sync_root_id", 64);
        if (!is_uuid(root_id)) {
            throw http::HttpError{http::unprocessable("sync_root_id must be a UUID")};
        }

        if (!body.contains("cursor") || !body["cursor"].is_number_integer()) {
            throw http::HttpError{http::unprocessable(
                "cursor must be an integer", nlohmann::json{{"field", "cursor"}})};
        }

        auto now = sync->acknowledge(principal.user_id, principal.device_id, root_id,
                                     body["cursor"].get<std::int64_t>());
        if (!now) fail(now.error());

        return http::Response::json(200, nlohmann::json{{"sync_root_id", root_id},
                                                        {"device_cursor", *now}});
    });

    // --- metadata commits ---------------------------------------------------
    router.post("/api/v1/sync/commit", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const auto body = parse_json_object(request);

        const std::string operation = require_string(body, "operation", 16);
        const std::string file_id = require_string(body, "file_id", 64);
        if (!is_uuid(file_id)) throw http::HttpError{http::not_found("no such file")};

        if (operation == "delete") {
            auto result = sync->remove(principal.user_id, file_id);
            if (!result) fail(result.error());
            return http::Response::json(200, nlohmann::json{{"file", file_json(result->file)},
                                                            {"event_seq", result->event_seq}});
        }

        if (operation == "rename") {
            const std::string new_path = require_string(body, "new_path", 1024);

            if (!body.contains("expected_generation") ||
                !body["expected_generation"].is_number_integer()) {
                // Required, not defaulted. A caller that omits it would get
                // generation 0 and either fail confusingly or, worse,
                // succeed by accident on a file nobody has moved yet.
                throw http::HttpError{http::unprocessable(
                    "expected_generation is required; send the path_generation you last saw",
                    nlohmann::json{{"field", "expected_generation"}})};
            }

            auto result = sync->rename(principal.user_id, file_id, new_path,
                                       body["expected_generation"].get<std::int64_t>());
            if (!result) fail(result.error());
            return http::Response::json(200, nlohmann::json{{"file", file_json(result->file)},
                                                            {"event_seq", result->event_seq}});
        }

        // A content change is deliberately not accepted here: it needs bytes
        // transferred before there is anything to commit.
        throw http::HttpError{http::unprocessable(
            "operation must be \"rename\" or \"delete\"; content changes go through /uploads",
            nlohmann::json{{"operation", operation}})};
    });

    // --- files --------------------------------------------------------------
    router.get("/api/v1/files", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string root_id = require_root_id(request);

        auto files = sync->list_files(principal.user_id, root_id);
        if (!files) fail(files.error());

        nlohmann::json items = nlohmann::json::array();
        for (const auto& file : *files) items.push_back(file_json(file));

        return http::Response::json(200, nlohmann::json{{"sync_root_id", root_id},
                                                        {"files", std::move(items)}});
    });

    router.get("/api/v1/files/{fileId}", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        auto file = sync->find_file(principal.user_id, require_file_id(request));
        if (!file) fail(file.error());
        return http::Response::json(200, file_json(*file));
    });

    router.get("/api/v1/files/{fileId}/versions", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string file_id = require_file_id(request);

        auto versions = sync->list_versions(principal.user_id, file_id);
        if (!versions) fail(versions.error());

        nlohmann::json items = nlohmann::json::array();
        for (const auto& version : *versions) items.push_back(version_json(version));

        return http::Response::json(200, nlohmann::json{{"file_id", file_id},
                                                        {"versions", std::move(items)}});
    });

    router.post("/api/v1/files/{fileId}/restore", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const std::string file_id = require_file_id(request);
        const auto body = parse_json_object(request);

        const std::string version_id = require_string(body, "version_id", 64);
        if (!is_uuid(version_id)) {
            throw http::HttpError{http::not_found("no such version of this file")};
        }

        auto result = sync->restore(principal.user_id, principal.device_id, file_id, version_id);
        if (!result) fail(result.error());

        // The new version, the file, and where the restore lands in the
        // feed. A dashboard needs the first to show what it did; a client
        // watching the feed needs the last to know it has already seen it.
        return http::Response::json(200, nlohmann::json{
                                             {"file", file_json(result->file)},
                                             {"version", version_json(result->version)},
                                             {"event_seq", result->event_seq},
                                         });
    });

    router.del("/api/v1/files/{fileId}", [auth, sync](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        auto result = sync->remove(principal.user_id, require_file_id(request));
        if (!result) fail(result.error());

        // 200 with the tombstone rather than 204: a deletion is an event
        // other devices must apply, and the caller needs its sequence number
        // to know where that lands in the feed.
        return http::Response::json(200, nlohmann::json{{"file", file_json(result->file)},
                                                        {"event_seq", result->event_seq}});
    });
}

}  // namespace syncbox::routes
