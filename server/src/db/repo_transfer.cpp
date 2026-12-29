/// @file
/// Upload sessions and their chunks (spec 12.2).

#include <pqxx/pqxx>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::db {
namespace {

DbError from_sql(const pqxx::sql_error& e) {
    const std::string state{e.sqlstate()};
    return DbError{classify_sqlstate(state), e.what(), state};
}

constexpr const char* kSessionColumns =
    "id, user_id, device_id, file_id, sync_root_id, relative_path, base_version_id, "
    "expected_size, expected_hash, chunk_size, chunk_count, status, idempotency_key, "
    "committed_version_id, extract(epoch from created_at)::bigint, "
    "extract(epoch from expires_at)::bigint, on_conflict";

template <typename Row>
models::UploadSession read_session(const Row& row) {
    models::UploadSession session;
    session.id = row[0].template as<std::string>();
    session.user_id = row[1].template as<std::string>();
    session.device_id = row[2].template as<std::string>();
    if (!row[3].is_null()) session.file_id = row[3].template as<std::string>();
    session.sync_root_id = row[4].template as<std::string>();
    session.relative_path = row[5].template as<std::string>();
    if (!row[6].is_null()) session.base_version_id = row[6].template as<std::string>();
    session.expected_size = row[7].template as<std::int64_t>();
    session.expected_hash = row[8].template as<std::string>();
    session.chunk_size = row[9].template as<std::int32_t>();
    session.chunk_count = row[10].template as<std::int32_t>();
    session.status = models::upload_status_from_string(row[11].template as<std::string>())
                         .value_or(models::UploadStatus::Failed);
    if (!row[12].is_null()) session.idempotency_key = row[12].template as<std::string>();
    if (!row[13].is_null()) session.committed_version_id = row[13].template as<std::string>();
    session.created_at = row[14].is_null() ? 0 : row[14].template as<models::UnixSeconds>();
    session.expires_at = row[15].is_null() ? 0 : row[15].template as<models::UnixSeconds>();
    session.on_conflict = row[16].template as<std::string>();
    return session;
}

}  // namespace

namespace upload_sessions {

DbResult<models::UploadSession> create(pqxx::work& tx, const models::UploadSession& session) {
    try {
        const auto result = tx.exec(
            "INSERT INTO upload_sessions (id, user_id, device_id, file_id, sync_root_id, "
            "    relative_path, base_version_id, expected_size, expected_hash, chunk_size, "
            "    chunk_count, status, idempotency_key, expires_at, on_conflict) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, "
            "        to_timestamp($14::bigint), $15) "
            "RETURNING " +
                std::string{kSessionColumns},
            pqxx::params{session.id, session.user_id, session.device_id, session.file_id,
                         session.sync_root_id, session.relative_path, session.base_version_id,
                         session.expected_size, session.expected_hash, session.chunk_size,
                         session.chunk_count, std::string{models::to_string(session.status)},
                         session.idempotency_key, static_cast<std::int64_t>(session.expires_at),
                         session.on_conflict});
        return read_session(result.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::UploadSession>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::UploadSession>{};
    try {
        const auto result = tx.exec(
            "SELECT " + std::string{kSessionColumns} + " FROM upload_sessions WHERE id = $1",
            pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::UploadSession>{};
        return std::optional<models::UploadSession>{read_session(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::UploadSession>> find_by_idempotency_key(pqxx::work& tx,
                                                                       std::string_view user_id,
                                                                       std::string_view key) {
    if (key.empty()) return std::optional<models::UploadSession>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kSessionColumns} +
                        " FROM upload_sessions WHERE user_id = $1 AND idempotency_key = $2",
                    pqxx::params{std::string{user_id}, std::string{key}});
        if (result.empty()) return std::optional<models::UploadSession>{};
        return std::optional<models::UploadSession>{read_session(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<bool> transition(pqxx::work& tx, std::string_view id, models::UploadStatus expected,
                          models::UploadStatus next) {
    try {
        const auto result =
            tx.exec("UPDATE upload_sessions SET status = $3 WHERE id = $1 AND status = $2",
                    pqxx::params{std::string{id}, std::string{models::to_string(expected)},
                                 std::string{models::to_string(next)}});
        return result.affected_rows() > 0;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<void> mark_committed(pqxx::work& tx, std::string_view id, std::string_view file_id,
                              std::string_view version_id) {
    try {
        const auto result = tx.exec(
            "UPDATE upload_sessions SET status = 'committed', file_id = $2, "
            "  committed_version_id = $3 WHERE id = $1",
            pqxx::params{std::string{id}, std::string{file_id}, std::string{version_id}});
        if (result.affected_rows() == 0) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::NotFound, "no such upload session", {}}};
        }
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<int> expire_due(pqxx::work& tx) {
    try {
        const auto result = tx.exec(
            "UPDATE upload_sessions SET status = 'expired' "
            "WHERE status = 'open' AND expires_at < now()");
        return static_cast<int>(result.affected_rows());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace upload_sessions

namespace upload_chunks {

DbResult<void> record(pqxx::work& tx, std::string_view session_id, int index,
                      std::string_view chunk_hash, int size_bytes) {
    try {
        tx.exec(
            "INSERT INTO upload_chunks (upload_session_id, chunk_index, chunk_hash, size_bytes) "
            "VALUES ($1, $2, $3, $4) "
            "ON CONFLICT (upload_session_id, chunk_index) DO UPDATE "
            "  SET chunk_hash = EXCLUDED.chunk_hash, size_bytes = EXCLUDED.size_bytes, "
            "      received_at = now()",
            pqxx::params{std::string{session_id}, index, std::string{chunk_hash}, size_bytes});
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::UploadChunk>> list(pqxx::work& tx, std::string_view session_id) {
    if (!is_uuid(session_id)) return std::vector<models::UploadChunk>{};
    try {
        std::vector<models::UploadChunk> chunks;
        for (const auto& row :
             tx.exec("SELECT upload_session_id, chunk_index, chunk_hash, size_bytes, "
                     "       extract(epoch from received_at)::bigint "
                     "FROM upload_chunks WHERE upload_session_id = $1 ORDER BY chunk_index",
                     pqxx::params{std::string{session_id}})) {
            models::UploadChunk chunk;
            chunk.upload_session_id = row[0].as<std::string>();
            chunk.chunk_index = row[1].as<std::int32_t>();
            chunk.chunk_hash = row[2].as<std::string>();
            chunk.size_bytes = row[3].as<std::int32_t>();
            chunk.received_at = row[4].is_null() ? 0 : row[4].as<models::UnixSeconds>();
            chunks.push_back(std::move(chunk));
        }
        return chunks;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<int>> received_indexes(pqxx::work& tx, std::string_view session_id) {
    if (!is_uuid(session_id)) return std::vector<int>{};
    try {
        std::vector<int> indexes;
        for (const auto& row :
             tx.exec("SELECT chunk_index FROM upload_chunks WHERE upload_session_id = $1 "
                     "ORDER BY chunk_index",
                     pqxx::params{std::string{session_id}})) {
            indexes.push_back(row[0].as<int>());
        }
        return indexes;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<Received> summary(pqxx::work& tx, std::string_view session_id) {
    if (!is_uuid(session_id)) return Received{};
    try {
        const auto result = tx.exec(
            "SELECT count(*)::int, coalesce(sum(size_bytes), 0)::bigint "
            "FROM upload_chunks WHERE upload_session_id = $1",
            pqxx::params{std::string{session_id}});

        Received received;
        received.count = result[0][0].as<int>();
        received.bytes = result[0][1].as<std::int64_t>();
        return received;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace upload_chunks

}  // namespace syncbox::db
