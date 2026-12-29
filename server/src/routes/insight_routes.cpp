#include "syncbox/routes/insight_routes.hpp"

#include <charconv>
#include <string>

#include "syncbox/models/uuid.hpp"
#include "syncbox/routes/support.hpp"

namespace syncbox::routes {
namespace {

using insight::InsightFailure;

http::Problem to_problem(InsightFailure failure) {
    switch (failure) {
        case InsightFailure::NoSuchSyncRoot:
            return http::not_found("no such sync root");
        case InsightFailure::NoSuchError:
            return http::not_found("no such error");
        case InsightFailure::InvalidCursor:
            return http::unprocessable(
                "before_at, before_root and before_seq must be given together and be valid");
        case InsightFailure::Internal:
            return http::internal_error();
    }
    return http::internal_error();
}

[[noreturn]] void fail(InsightFailure failure) { throw http::HttpError{to_problem(failure)}; }

/// Parses a non-negative integer query value. Absent means @p fallback;
/// present but malformed is an error rather than the fallback, because a
/// mistyped `limit` silently becoming the default hides the mistake.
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

/// Reads a boolean query value. Only the two spellings a caller would mean;
/// anything else is a mistake worth reporting.
bool boolean_param(const http::Request& request, std::string_view name, bool fallback) {
    const auto raw = request.query_value(name);
    if (!raw || raw->empty()) return fallback;
    if (*raw == "true" || *raw == "1") return true;
    if (*raw == "false" || *raw == "0") return false;
    throw http::HttpError{http::unprocessable(
        "query parameter must be true or false",
        nlohmann::json{{"parameter", std::string{name}}})};
}

std::optional<std::string> uuid_param(const http::Request& request, std::string_view name) {
    const auto raw = request.query_value(name);
    if (!raw || raw->empty()) return std::nullopt;
    if (!is_uuid(*raw)) {
        throw http::HttpError{http::unprocessable(
            "query parameter must be a UUID", nlohmann::json{{"parameter", std::string{name}}})};
    }
    return std::string{*raw};
}

/// Rebuilds the activity cursor from its three query parameters.
///
/// All three or none: two of them describe a position that does not exist,
/// and continuing from a half-cursor would quietly return the wrong page
/// rather than say so.
std::optional<db::insight::ActivityCursor> activity_cursor(const http::Request& request) {
    const auto at = request.query_value("before_at");
    const auto root = request.query_value("before_root");
    const auto seq = request.query_value("before_seq");

    const int present = (at && !at->empty()) + (root && !root->empty()) + (seq && !seq->empty());
    if (present == 0) return std::nullopt;
    if (present != 3) {
        throw http::HttpError{http::unprocessable(
            "before_at, before_root and before_seq must be given together; send the `next` "
            "object from the previous page unchanged")};
    }

    db::insight::ActivityCursor cursor;
    cursor.created_at_micros = integer_param(request, "before_at", 0);
    cursor.event_seq = integer_param(request, "before_seq", 0);
    cursor.sync_root_id = uuid_param(request, "before_root").value_or("");
    return cursor;
}

nlohmann::json summary_json(const db::insight::Summary& summary) {
    nlohmann::json json{
        {"sync_roots", summary.sync_root_count},
        {"devices", summary.device_count},
        {"revoked_devices", summary.revoked_device_count},
        {"files", summary.file_count},
        {"directories", summary.directory_count},
        {"deleted_files", summary.deleted_file_count},
        {"versions", summary.version_count},
        {"stored_bytes", summary.stored_bytes},
        {"logical_bytes", summary.logical_bytes},
        {"open_errors", summary.open_error_count},
    };

    // The saving deduplication actually achieved, computed here rather than
    // in the browser so every caller reports the same number. Clamped at
    // zero: the two totals are taken in one snapshot, but a blob whose
    // refcount has just fallen to zero is excluded from `stored` while its
    // versions still count toward `logical`, which can make the difference
    // negative without anything being wrong.
    const std::int64_t saved = summary.logical_bytes - summary.stored_bytes;
    json["deduplicated_bytes"] = saved > 0 ? saved : 0;

    if (summary.last_change_at) json["last_change_at"] = *summary.last_change_at;
    return json;
}

nlohmann::json activity_json(const db::insight::ActivityEntry& entry) {
    nlohmann::json json{
        {"sync_root_id", entry.event.sync_root_id},
        {"sync_root_name", entry.sync_root_name},
        {"event_seq", entry.event.event_seq},
        {"file_id", entry.event.file_id},
        {"event_type", models::to_string(entry.event.event_type)},
        {"path", entry.event.path},
        {"created_at", entry.event.created_at},
    };
    if (entry.event.version_id) json["version_id"] = *entry.event.version_id;
    if (entry.event.old_path) json["old_path"] = *entry.event.old_path;
    if (entry.device_id) json["device_id"] = *entry.device_id;
    if (entry.device_name) json["device_name"] = *entry.device_name;
    if (entry.size_bytes) json["size_bytes"] = *entry.size_bytes;
    if (entry.content_hash) json["content_hash"] = *entry.content_hash;
    return json;
}

nlohmann::json error_json(const models::SyncError& error) {
    nlohmann::json json{
        {"id", error.id},
        {"operation", models::to_string(error.operation)},
        {"kind", models::to_string(error.kind)},
        {"message", error.message},
        {"attempts", error.attempts},
        {"first_seen_at", error.first_seen_at},
        {"last_seen_at", error.last_seen_at},
        {"resolved", error.resolved()},
    };
    if (error.device_id) json["device_id"] = *error.device_id;
    if (error.sync_root_id) json["sync_root_id"] = *error.sync_root_id;
    if (error.relative_path) json["relative_path"] = *error.relative_path;
    if (error.resolved_at) json["resolved_at"] = *error.resolved_at;
    return json;
}

/// Reads an optional UUID body field, rejecting a present-but-malformed one.
std::optional<std::string> optional_uuid_field(const nlohmann::json& body,
                                               std::string_view field) {
    const std::string name{field};
    if (!body.contains(name) || body[name].is_null()) return std::nullopt;
    if (!body[name].is_string() || !is_uuid(body[name].get<std::string>())) {
        throw http::HttpError{http::unprocessable("field must be a UUID when present",
                                                  nlohmann::json{{"field", name}})};
    }
    return body[name].get<std::string>();
}

/// Builds the report both directions of POST /errors share.
///
/// The device is taken from the token, never from the body: a client must
/// not be able to file its failures against another device, which would let
/// it make a machine the user trusts look broken.
db::sync_errors::Report read_report(const auth::Principal& principal,
                                    const nlohmann::json& body) {
    db::sync_errors::Report report;
    report.user_id = principal.user_id;
    report.device_id = principal.device_id;
    report.sync_root_id = optional_uuid_field(body, "sync_root_id");

    const std::string operation = require_string(body, "operation", 16);
    const auto parsed_operation = models::sync_operation_from_string(operation);
    if (!parsed_operation) {
        throw http::HttpError{http::unprocessable(
            "operation must be one of upload, download, delete, rename, scan, pull",
            nlohmann::json{{"operation", operation}})};
    }
    report.operation = *parsed_operation;

    const std::string kind = require_string(body, "kind", 32);
    const auto parsed_kind = models::sync_error_kind_from_string(kind);
    if (!parsed_kind) {
        throw http::HttpError{http::unprocessable(
            "kind must be one of configuration, unauthorized, transport, protocol, local_io, "
            "state_store, conflict",
            nlohmann::json{{"kind", kind}})};
    }
    report.kind = *parsed_kind;

    if (body.contains("relative_path") && !body["relative_path"].is_null()) {
        report.relative_path = require_string(body, "relative_path", 1024);
    }
    return report;
}

}  // namespace

void register_insight_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                             std::shared_ptr<insight::InsightService> insight) {
    // --- overview -----------------------------------------------------------
    router.get("/api/v1/overview", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        auto summary = insight->summarize(principal.user_id);
        if (!summary) fail(summary.error());

        return http::Response::json(200, summary_json(*summary));
    });

    // --- activity -----------------------------------------------------------
    router.get("/api/v1/activity", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        const auto root_id = uuid_param(request, "sync_root_id");
        const auto limit = integer_param(request, "limit", db::insight::kDefaultActivityLimit);

        auto page = insight->activity(
            principal.user_id,
            root_id ? std::optional<std::string_view>{*root_id} : std::nullopt,
            activity_cursor(request), static_cast<int>(limit));
        if (!page) fail(page.error());

        nlohmann::json entries = nlohmann::json::array();
        for (const auto& entry : page->entries) entries.push_back(activity_json(entry));

        nlohmann::json json{{"activity", std::move(entries)}, {"has_more", page->next.has_value()}};
        if (root_id) json["sync_root_id"] = *root_id;

        // The cursor goes back as an object the caller returns unchanged,
        // rather than three numbers it has to reassemble. Its parts are the
        // server's business, not the dashboard's.
        if (page->next) {
            json["next"] = nlohmann::json{{"before_at", page->next->created_at_micros},
                                          {"before_root", page->next->sync_root_id},
                                          {"before_seq", page->next->event_seq}};
        }
        return http::Response::json(200, std::move(json));
    });

    // --- errors -------------------------------------------------------------
    router.get("/api/v1/errors", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        const bool include_resolved = boolean_param(request, "include_resolved", false);
        const auto limit = integer_param(request, "limit", insight::kDefaultErrorLimit);

        auto errors =
            insight->list_errors(principal.user_id, include_resolved, static_cast<int>(limit));
        if (!errors) fail(errors.error());

        nlohmann::json items = nlohmann::json::array();
        for (const auto& error : *errors) items.push_back(error_json(error));

        return http::Response::json(200, nlohmann::json{{"errors", std::move(items)}});
    });

    router.post("/api/v1/errors", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const auto body = parse_json_object(request);

        const std::string status = optional_string(body, "status", "failed", 16);
        if (status != "failed" && status != "recovered") {
            throw http::HttpError{http::unprocessable(
                "status must be \"failed\" or \"recovered\"",
                nlohmann::json{{"status", status}})};
        }

        // A recovery carries no message: there is nothing to say about an
        // operation that worked. require_string would reject the body for
        // the wrong reason, so only the failure path reads it.
        auto report = read_report(principal, body);

        if (status == "recovered") {
            auto closed = insight->clear(report);
            if (!closed) fail(closed.error());

            // 200 even when nothing matched. The client is reporting a
            // success, and "there was no error to clear" is the good case,
            // not a failure of this request.
            return http::Response::json(200, nlohmann::json{{"resolved", *closed}});
        }

        report.message = require_string(body, "message", 2000);

        auto stored = insight->report(report);
        if (!stored) fail(stored.error());

        // 200, not 201: a repeat of the same failure updates the row that
        // already exists, and the caller cannot tell which happened without
        // reading `attempts` -- which is in the body either way.
        return http::Response::json(200, error_json(*stored));
    });

    router.del("/api/v1/errors/{errorId}", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        const std::string id = request.param("errorId").value_or("");
        if (!is_uuid(id)) throw http::HttpError{http::not_found("no such error")};

        auto resolved = insight->resolve_error(principal.user_id, id);
        if (!resolved) fail(resolved.error());

        // The resolved row rather than 204: the dashboard shows when it was
        // cleared, and a second round trip to learn that would be silly.
        return http::Response::json(200, error_json(*resolved));
    });

    router.del("/api/v1/errors", [auth, insight](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        auto count = insight->resolve_all_errors(principal.user_id);
        if (!count) fail(count.error());

        return http::Response::json(200, nlohmann::json{{"resolved", *count}});
    });
}

}  // namespace syncbox::routes
