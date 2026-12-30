/// @file
/// Client-reported failures, and the read-only aggregates the dashboard
/// shows (FR-08, spec 20, migration 0004).

#include <algorithm>

#include <pqxx/pqxx>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::db {
namespace {

DbError from_sql(const pqxx::sql_error& e) {
    const std::string state{e.sqlstate()};
    return DbError{classify_sqlstate(state), e.what(), state};
}

template <typename Field>
std::optional<std::string> optional_text(const Field& field) {
    if (field.is_null()) return std::nullopt;
    return field.template as<std::string>();
}

template <typename Field>
std::optional<models::UnixSeconds> optional_unix(const Field& field) {
    if (field.is_null()) return std::nullopt;
    return field.template as<models::UnixSeconds>();
}

template <typename Field>
std::optional<std::int64_t> optional_int(const Field& field) {
    if (field.is_null()) return std::nullopt;
    return field.template as<std::int64_t>();
}

// --- sync_errors -----------------------------------------------------------

constexpr const char* kErrorColumns =
    "id, user_id, device_id, sync_root_id, relative_path, operation, kind, message, attempts, "
    "extract(epoch from first_seen_at)::bigint, extract(epoch from last_seen_at)::bigint, "
    "extract(epoch from resolved_at)::bigint";

template <typename Row>
models::SyncError read_error(const Row& row) {
    models::SyncError error;
    error.id = row[0].template as<std::string>();
    error.user_id = row[1].template as<std::string>();
    error.device_id = optional_text(row[2]);
    error.sync_root_id = optional_text(row[3]);
    error.relative_path = optional_text(row[4]);

    // The CHECK constraints make these total, so a miss means the column
    // holds something the migration should have refused. Fall back rather
    // than throw: an unreadable error row must not break the error page.
    error.operation = models::sync_operation_from_string(row[5].template as<std::string>())
                          .value_or(models::SyncOperation::Upload);
    error.kind = models::sync_error_kind_from_string(row[6].template as<std::string>())
                     .value_or(models::SyncErrorKind::Transport);

    error.message = row[7].template as<std::string>();
    error.attempts = row[8].template as<std::int64_t>();
    error.first_seen_at = row[9].template as<models::UnixSeconds>();
    error.last_seen_at = row[10].template as<models::UnixSeconds>();
    error.resolved_at = optional_unix(row[11]);
    return error;
}

/// The identifying columns, in the order the dedup index declares them.
/// Shared by the upsert and by resolve_matching so the two cannot drift
/// apart and start disagreeing about what "the same error" means.
pqxx::params identity_params(const sync_errors::Report& report) {
    pqxx::params params;
    params.append(report.user_id);
    params.append(report.device_id);
    params.append(report.sync_root_id);
    params.append(report.relative_path);
    params.append(std::string{models::to_string(report.operation)});
    params.append(std::string{models::to_string(report.kind)});
    return params;
}

}  // namespace

namespace sync_errors {

DbResult<models::SyncError> report(pqxx::work& tx, const Report& report) {
    try {
        auto params = identity_params(report);
        params.append(generate_uuid());
        params.append(report.message);

        // ON CONFLICT names the partial index's columns and its predicate,
        // which is how PostgreSQL picks that index as the arbiter. Without
        // the WHERE clause it cannot, and the insert fails instead of
        // folding into the open row.
        const auto result = tx.exec(
            "INSERT INTO sync_errors "
            "    (id, user_id, device_id, sync_root_id, relative_path, operation, kind, message) "
            "VALUES ($7, $1, $2, $3, $4, $5, $6, $8) "
            "ON CONFLICT (user_id, device_id, sync_root_id, relative_path, operation, kind) "
            "    WHERE resolved_at IS NULL "
            "DO UPDATE SET attempts = sync_errors.attempts + 1, "
            "              last_seen_at = now(), "
            // The newest message wins. The same failure can carry a
            // different detail each time (a different errno, a different
            // byte count), and the most recent one is the one worth
            // reading.
            "              message = excluded.message "
            "RETURNING " +
                std::string{kErrorColumns},
            params);
        return read_error(result.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::SyncError>> list_for_user(pqxx::work& tx, std::string_view user_id,
                                                       bool include_resolved, int limit) {
    if (!is_uuid(user_id)) return std::vector<models::SyncError>{};
    try {
        const auto result = tx.exec("SELECT " + std::string{kErrorColumns} +
                                        " FROM sync_errors "
                                        " WHERE user_id = $1 AND ($2 OR resolved_at IS NULL) "
                                        // Open errors first whatever their age: a resolved row is
                                        // history, and history must not push a live problem off
                                        // the first page.
                                        " ORDER BY (resolved_at IS NULL) DESC, last_seen_at DESC "
                                        " LIMIT $3",
                                    pqxx::params{std::string{user_id}, include_resolved, limit});

        std::vector<models::SyncError> errors;
        errors.reserve(result.size());
        for (const auto& row : result) errors.push_back(read_error(row));
        return errors;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::SyncError>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::SyncError>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kErrorColumns} + " FROM sync_errors WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::SyncError>{};
        return std::optional<models::SyncError>{read_error(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<bool> resolve(pqxx::work& tx, std::string_view user_id, std::string_view id) {
    if (!is_uuid(id) || !is_uuid(user_id)) return false;
    try {
        // The user_id predicate is the authorization check, in the statement
        // rather than before it: a separate read-then-write would let the
        // row change owner in between, and would need a second round trip to
        // say nothing more.
        const auto result = tx.exec(
            "UPDATE sync_errors SET resolved_at = now() "
            " WHERE id = $1 AND user_id = $2 AND resolved_at IS NULL",
            pqxx::params{std::string{id}, std::string{user_id}});
        return result.affected_rows() > 0;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<int> resolve_all(pqxx::work& tx, std::string_view user_id) {
    if (!is_uuid(user_id)) return 0;
    try {
        const auto result = tx.exec(
            "UPDATE sync_errors SET resolved_at = now() "
            " WHERE user_id = $1 AND resolved_at IS NULL",
            pqxx::params{std::string{user_id}});
        return static_cast<int>(result.affected_rows());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<int> resolve_matching(pqxx::work& tx, const Report& report) {
    try {
        // `IS NOT DISTINCT FROM` rather than `=`, because three of these
        // columns are nullable and `null = null` is null: a plain equality
        // would never match the rows that have no device, root or path.
        const auto result = tx.exec(
            "UPDATE sync_errors SET resolved_at = now() "
            " WHERE resolved_at IS NULL "
            "   AND user_id = $1 "
            "   AND device_id IS NOT DISTINCT FROM $2 "
            "   AND sync_root_id IS NOT DISTINCT FROM $3 "
            "   AND relative_path IS NOT DISTINCT FROM $4 "
            "   AND operation = $5 "
            "   AND kind = $6",
            identity_params(report));
        return static_cast<int>(result.affected_rows());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace sync_errors

// ---------------------------------------------------------------------------

namespace insight {

DbResult<Summary> summarize(pqxx::work& tx, std::string_view user_id) {
    if (!is_uuid(user_id)) return Summary{};
    try {
        // One statement rather than nine. Each subquery is independent, so
        // this is not cheaper to execute, but it is one round trip and --
        // more to the point -- one snapshot: separate queries could report a
        // file count and a byte total taken either side of a commit, and the
        // overview page would show a state that never existed.
        const auto result = tx.exec(
            "SELECT "
            "  (SELECT count(*) FROM sync_roots WHERE user_id = $1), "
            "  (SELECT count(*) FROM devices WHERE user_id = $1 AND revoked_at IS NULL), "
            "  (SELECT count(*) FROM devices WHERE user_id = $1 AND revoked_at IS NOT NULL), "
            "  (SELECT count(*) FROM files f JOIN sync_roots r ON r.id = f.sync_root_id "
            "     WHERE r.user_id = $1 AND f.entry_type = 'file' AND NOT f.is_deleted), "
            "  (SELECT count(*) FROM files f JOIN sync_roots r ON r.id = f.sync_root_id "
            "     WHERE r.user_id = $1 AND f.entry_type = 'directory' AND NOT f.is_deleted), "
            "  (SELECT count(*) FROM files f JOIN sync_roots r ON r.id = f.sync_root_id "
            "     WHERE r.user_id = $1 AND f.is_deleted), "
            "  (SELECT count(*) FROM file_versions WHERE user_id = $1), "
            // Only live blobs. One whose refcount has fallen to zero is
            // waiting for the collector and is not the user's data any more,
            // so charging them for it would be wrong.
            "  (SELECT coalesce(sum(size_bytes), 0) FROM blobs "
            "     WHERE user_id = $1 AND refcount > 0), "
            "  (SELECT coalesce(sum(size_bytes), 0) FROM file_versions WHERE user_id = $1), "
            "  (SELECT count(*) FROM sync_errors WHERE user_id = $1 AND resolved_at IS NULL), "
            "  (SELECT extract(epoch from max(ce.created_at))::bigint FROM change_events ce "
            "     JOIN sync_roots r ON r.id = ce.sync_root_id WHERE r.user_id = $1)",
            pqxx::params{std::string{user_id}});

        const auto row = result.one_row();
        Summary summary;
        summary.sync_root_count = row[0].as<std::int64_t>();
        summary.device_count = row[1].as<std::int64_t>();
        summary.revoked_device_count = row[2].as<std::int64_t>();
        summary.file_count = row[3].as<std::int64_t>();
        summary.directory_count = row[4].as<std::int64_t>();
        summary.deleted_file_count = row[5].as<std::int64_t>();
        summary.version_count = row[6].as<std::int64_t>();
        summary.stored_bytes = row[7].as<std::int64_t>();
        summary.logical_bytes = row[8].as<std::int64_t>();
        summary.open_error_count = row[9].as<std::int64_t>();
        summary.last_change_at = optional_unix(row[10]);
        return summary;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<ActivityPage> activity(pqxx::work& tx, std::string_view user_id,
                                std::optional<std::string_view> sync_root_id,
                                std::optional<ActivityCursor> before, int limit) {
    if (!is_uuid(user_id)) return ActivityPage{};
    if (sync_root_id && !is_uuid(*sync_root_id)) return ActivityPage{};

    const int bounded =
        std::clamp(limit <= 0 ? kDefaultActivityLimit : limit, 1, kMaxActivityLimit);
    try {
        pqxx::params params;
        params.append(std::string{user_id});
        params.append(sync_root_id ? std::optional<std::string>{std::string{*sync_root_id}}
                                   : std::nullopt);
        params.append(before ? std::optional<std::int64_t>{before->created_at_micros}
                             : std::nullopt);
        params.append(before ? std::optional<std::string>{before->sync_root_id} : std::nullopt);
        params.append(before ? std::optional<std::int64_t>{before->event_seq} : std::nullopt);
        params.append(bounded + 1);

        // The cursor is a row comparison over the same triple the ORDER BY
        // uses. Comparing the columns one at a time with AND/OR would be
        // the same logic written out wrongly more often than not.
        //
        // The timestamp is rebuilt from microseconds by integer arithmetic
        // rather than to_timestamp(), which takes a double and would round
        // the boundary row onto the wrong side of the comparison.
        const auto result = tx.exec(
            "SELECT ce.sync_root_id, ce.event_seq, ce.file_id, ce.version_id, ce.event_type, "
            "       ce.path, ce.old_path, extract(epoch from ce.created_at)::bigint, "
            "       (extract(epoch from ce.created_at) * 1000000)::bigint, "
            "       r.name, v.created_by_device_id, d.device_name, v.size_bytes, v.content_hash "
            "  FROM change_events ce "
            "  JOIN sync_roots r ON r.id = ce.sync_root_id "
            "  LEFT JOIN file_versions v ON v.id = ce.version_id "
            "  LEFT JOIN devices d ON d.id = v.created_by_device_id "
            " WHERE r.user_id = $1 "
            "   AND ($2::uuid IS NULL OR ce.sync_root_id = $2::uuid) "
            "   AND ($3::bigint IS NULL OR "
            "        (ce.created_at, ce.sync_root_id, ce.event_seq) < "
            "        (timestamptz 'epoch' + $3::bigint * interval '1 microsecond', "
            "         $4::uuid, $5::bigint)) "
            " ORDER BY ce.created_at DESC, ce.sync_root_id DESC, ce.event_seq DESC "
            " LIMIT $6",
            params);

        // One row more than asked for: whether there is another page is then
        // a fact, not the guess that a full page implies one -- which is
        // wrong exactly when the last page is full.
        // Both sides cast explicitly: pqxx::result::size_type is signed on
        // some platforms and unsigned on others, so an implicit comparison
        // is a warning on exactly one of them.
        const bool has_more =
            static_cast<std::size_t>(result.size()) > static_cast<std::size_t>(bounded);

        ActivityPage page;
        page.entries.reserve(static_cast<std::size_t>(bounded));

        std::int64_t last_micros = 0;
        for (const auto& row : result) {
            if (page.entries.size() == static_cast<std::size_t>(bounded)) break;

            ActivityEntry entry;
            entry.event.sync_root_id = row[0].as<std::string>();
            entry.event.event_seq = row[1].as<std::int64_t>();
            entry.event.file_id = row[2].as<std::string>();
            entry.event.version_id = optional_text(row[3]);
            entry.event.event_type = models::change_event_type_from_string(row[4].as<std::string>())
                                         .value_or(models::ChangeEventType::Update);
            entry.event.path = row[5].as<std::string>();
            entry.event.old_path = optional_text(row[6]);
            entry.event.created_at = row[7].as<models::UnixSeconds>();
            last_micros = row[8].as<std::int64_t>();
            entry.sync_root_name = row[9].as<std::string>();
            entry.device_id = optional_text(row[10]);
            entry.device_name = optional_text(row[11]);
            entry.size_bytes = optional_int(row[12]);
            entry.content_hash = optional_text(row[13]);
            page.entries.push_back(std::move(entry));
        }

        if (has_more && !page.entries.empty()) {
            page.next = ActivityCursor{last_micros, page.entries.back().event.sync_root_id,
                                       page.entries.back().event.event_seq};
        }
        return page;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace insight

}  // namespace syncbox::db
