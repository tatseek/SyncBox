/// @file
/// Sync roots, the change feed and device cursors (ADR-006).

#include <pqxx/pqxx>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::db {
namespace {

DbError from_sql(const pqxx::sql_error& e) {
    const std::string state{e.sqlstate()};
    return DbError{classify_sqlstate(state), e.what(), state};
}

template <typename Row>
models::SyncRoot read_root(const Row& row) {
    models::SyncRoot root;
    root.id = row[0].template as<std::string>();
    root.user_id = row[1].template as<std::string>();
    root.name = row[2].template as<std::string>();
    root.event_counter = row[3].template as<std::int64_t>();
    root.created_at = row[4].is_null() ? 0 : row[4].template as<models::UnixSeconds>();
    return root;
}

constexpr const char* kRootColumns =
    "id, user_id, name, event_counter, extract(epoch from created_at)::bigint";

}  // namespace

namespace sync_roots {

DbResult<models::SyncRoot> create(pqxx::work& tx, std::string_view user_id,
                                  std::string_view name) {
    try {
        const std::string id = generate_uuid();
        const auto result =
            tx.exec("INSERT INTO sync_roots (id, user_id, name) VALUES ($1, $2, $3) RETURNING " +
                        std::string{kRootColumns},
                    pqxx::params{id, std::string{user_id}, std::string{name}});
        return read_root(result.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::SyncRoot>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::SyncRoot>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kRootColumns} + " FROM sync_roots WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::SyncRoot>{};
        return std::optional<models::SyncRoot>{read_root(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::SyncRoot>> list_for_user(pqxx::work& tx, std::string_view user_id) {
    try {
        std::vector<models::SyncRoot> roots;
        for (const auto& row :
             tx.exec("SELECT " + std::string{kRootColumns} +
                         " FROM sync_roots WHERE user_id = $1 ORDER BY created_at",
                     pqxx::params{std::string{user_id}})) {
            roots.push_back(read_root(row));
        }
        return roots;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::int64_t> allocate_event_seq(pqxx::work& tx, std::string_view sync_root_id) {
    try {
        // The row lock this takes is held to commit. Two concurrent writers
        // therefore serialize here, and the one that gets the lower number
        // also commits first -- which is exactly the property a cursor needs,
        // and what a plain SEQUENCE cannot give, because a sequence hands out
        // numbers without regard to commit order and leaves holes.
        const auto result = tx.exec(
            "UPDATE sync_roots SET event_counter = event_counter + 1 "
            "WHERE id = $1 RETURNING event_counter",
            pqxx::params{std::string{sync_root_id}});

        if (result.empty()) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::NotFound, "no such sync root", {}}};
        }
        return result[0][0].as<std::int64_t>();
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace sync_roots

namespace change_events {

DbResult<void> append(pqxx::work& tx, const models::ChangeEvent& event) {
    try {
        tx.exec(
            "INSERT INTO change_events "
            "(sync_root_id, event_seq, file_id, version_id, event_type, path, old_path) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7)",
            pqxx::params{event.sync_root_id, event.event_seq, event.file_id, event.version_id,
                         std::string{models::to_string(event.event_type)}, event.path, event.old_path});
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::ChangeEvent>> after(pqxx::work& tx, std::string_view sync_root_id,
                                                 std::int64_t cursor, int limit) {
    try {
        std::vector<models::ChangeEvent> events;
        const auto rows = tx.exec(
            "SELECT sync_root_id, event_seq, file_id, version_id, event_type, path, old_path, "
            "       extract(epoch from created_at)::bigint "
            "FROM change_events WHERE sync_root_id = $1 AND event_seq > $2 "
            "ORDER BY event_seq LIMIT $3",
            pqxx::params{std::string{sync_root_id}, cursor, limit});

        for (const auto& row : rows) {
            models::ChangeEvent event;
            event.sync_root_id = row[0].as<std::string>();
            event.event_seq = row[1].as<std::int64_t>();
            event.file_id = row[2].as<std::string>();
            if (!row[3].is_null()) event.version_id = row[3].as<std::string>();
            event.event_type =
                models::change_event_type_from_string(row[4].as<std::string>()).value_or(
                    models::ChangeEventType::Create);
            event.path = row[5].as<std::string>();
            if (!row[6].is_null()) event.old_path = row[6].as<std::string>();
            event.created_at = row[7].is_null() ? 0 : row[7].as<models::UnixSeconds>();
            events.push_back(std::move(event));
        }
        return events;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace change_events

namespace device_cursors {

DbResult<std::int64_t> get(pqxx::work& tx, std::string_view device_id,
                           std::string_view sync_root_id) {
    try {
        const auto result = tx.exec(
            "SELECT last_event_seq FROM device_cursors "
            "WHERE device_id = $1 AND sync_root_id = $2",
            pqxx::params{std::string{device_id}, std::string{sync_root_id}});
        if (result.empty()) return std::int64_t{0};  // Never synced: start at the beginning.
        return result[0][0].as<std::int64_t>();
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<void> advance(pqxx::work& tx, std::string_view device_id,
                       std::string_view sync_root_id, std::int64_t last_event_seq) {
    try {
        // GREATEST keeps the cursor monotonic. An acknowledgement that
        // arrives late must not rewind it and re-deliver changes the device
        // already applied.
        tx.exec(
            "INSERT INTO device_cursors (device_id, sync_root_id, last_event_seq) "
            "VALUES ($1, $2, $3) "
            "ON CONFLICT (device_id, sync_root_id) DO UPDATE "
            "SET last_event_seq = GREATEST(device_cursors.last_event_seq, EXCLUDED.last_event_seq), "
            "    updated_at = now()",
            pqxx::params{std::string{device_id}, std::string{sync_root_id}, last_event_seq});
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace device_cursors

}  // namespace syncbox::db
