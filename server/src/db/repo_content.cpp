/// @file
/// Blobs, files and file versions (ADR-007, ADR-009).

#include <pqxx/pqxx>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/relative_path.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::db {
namespace {

DbError from_sql(const pqxx::sql_error& e) {
    const std::string state{e.sqlstate()};
    return DbError{classify_sqlstate(state), e.what(), state};
}

/// Both path forms, or an error the caller can turn into a 400.
/// Validation happens here rather than at the HTTP edge only, so a path that
/// reaches the database has already been checked for traversal and reserved
/// names (spec 16.2).
DbResult<std::pair<std::string, std::string>> both_path_forms(std::string_view raw) {
    auto path = models::RelativePath::make(raw);
    if (!path) {
        return Unexpected<DbError>{
            DbError{DbErrorKind::Integrity,
                    "invalid relative path: " + std::string{models::describe(path.error())}, {}}};
    }
    return std::pair{path->display(), path->normalized()};
}

template <typename Row>
models::FileRecord read_file(const Row& row) {
    models::FileRecord file;
    file.id = row[0].template as<std::string>();
    file.sync_root_id = row[1].template as<std::string>();
    if (!row[2].is_null()) file.parent_id = row[2].template as<std::string>();
    file.relative_path = row[3].template as<std::string>();
    file.relative_path_normalized = row[4].template as<std::string>();
    file.entry_type =
        models::entry_type_from_string(row[5].template as<std::string>()).value_or(models::EntryType::File);
    if (!row[6].is_null()) file.current_version_id = row[6].template as<std::string>();
    file.path_generation = row[7].template as<std::int64_t>();
    file.is_deleted = row[8].template as<bool>();
    return file;
}

constexpr const char* kFileColumns =
    "id, sync_root_id, parent_id, relative_path, relative_path_normalized, entry_type, "
    "current_version_id, path_generation, is_deleted";

template <typename Row>
models::FileVersion read_version(const Row& row) {
    models::FileVersion version;
    version.id = row[0].template as<std::string>();
    version.file_id = row[1].template as<std::string>();
    version.version_number = row[2].template as<std::int64_t>();
    version.user_id = row[3].template as<std::string>();
    version.content_hash = row[4].template as<std::string>();
    version.size_bytes = row[5].template as<std::int64_t>();
    if (!row[6].is_null()) version.created_by_device_id = row[6].template as<std::string>();
    if (!row[7].is_null()) version.base_version_id = row[7].template as<std::string>();
    version.created_at = row[8].is_null() ? 0 : row[8].template as<models::UnixSeconds>();
    return version;
}

constexpr const char* kVersionColumns =
    "id, file_id, version_number, user_id, content_hash, size_bytes, created_by_device_id, "
    "base_version_id, extract(epoch from created_at)::bigint";

}  // namespace

// --- blobs -----------------------------------------------------------------

namespace blobs {

DbResult<bool> ensure(pqxx::work& tx, std::string_view user_id, std::string_view content_hash,
                      std::int64_t size_bytes, std::string_view storage_key) {
    try {
        // ON CONFLICT DO NOTHING makes this the deduplication point: a second
        // upload of identical content for the same user finds the row already
        // present and adds no storage.
        const auto result = tx.exec(
            "INSERT INTO blobs (user_id, content_hash, size_bytes, storage_key) "
            "VALUES ($1, $2, $3, $4) ON CONFLICT (user_id, content_hash) DO NOTHING",
            pqxx::params{std::string{user_id}, std::string{content_hash}, size_bytes,
                         std::string{storage_key}});
        return result.affected_rows() > 0;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::Blob>> find(pqxx::work& tx, std::string_view user_id,
                                           std::string_view content_hash) {
    try {
        const auto result = tx.exec(
            "SELECT user_id, content_hash, size_bytes, storage_key, refcount "
            "FROM blobs WHERE user_id = $1 AND content_hash = $2",
            pqxx::params{std::string{user_id}, std::string{content_hash}});
        if (result.empty()) return std::optional<models::Blob>{};

        const auto& row = result[0];
        models::Blob blob;
        blob.user_id = row[0].as<std::string>();
        blob.content_hash = row[1].as<std::string>();
        blob.size_bytes = row[2].as<std::int64_t>();
        blob.storage_key = row[3].as<std::string>();
        blob.refcount = row[4].as<std::int64_t>();
        return std::optional<models::Blob>{blob};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::int64_t> increment_refcount(pqxx::work& tx, std::string_view user_id,
                                          std::string_view content_hash) {
    try {
        const auto result = tx.exec(
            "UPDATE blobs SET refcount = refcount + 1, zero_since = NULL "
            "WHERE user_id = $1 AND content_hash = $2 RETURNING refcount",
            pqxx::params{std::string{user_id}, std::string{content_hash}});
        if (result.empty()) {
            return Unexpected<DbError>{DbError{DbErrorKind::NotFound, "no such blob", {}}};
        }
        return result[0][0].as<std::int64_t>();
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::int64_t> decrement_refcount(pqxx::work& tx, std::string_view user_id,
                                          std::string_view content_hash) {
    try {
        // zero_since starts the deletion grace period (ADR-009). The CHECK
        // constraint turns an unbalanced decrement into a failed transaction
        // rather than a negative count that would make a live blob look
        // collectable.
        const auto result = tx.exec(
            "UPDATE blobs SET refcount = refcount - 1, "
            "  zero_since = CASE WHEN refcount - 1 = 0 THEN now() ELSE NULL END "
            "WHERE user_id = $1 AND content_hash = $2 RETURNING refcount",
            pqxx::params{std::string{user_id}, std::string{content_hash}});
        if (result.empty()) {
            return Unexpected<DbError>{DbError{DbErrorKind::NotFound, "no such blob", {}}};
        }
        return result[0][0].as<std::int64_t>();
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace blobs

// --- files -----------------------------------------------------------------

namespace files {

DbResult<models::FileRecord> create(pqxx::work& tx, std::string_view sync_root_id,
                                    std::string_view relative_path, models::EntryType type) {
    auto forms = both_path_forms(relative_path);
    if (!forms) return Unexpected<DbError>{forms.error()};

    try {
        const std::string id = generate_uuid();
        const auto result = tx.exec(
            "INSERT INTO files (id, sync_root_id, relative_path, relative_path_normalized, "
            "                   entry_type) VALUES ($1, $2, $3, $4, $5) RETURNING " +
                std::string{kFileColumns},
            pqxx::params{id, std::string{sync_root_id}, forms->first, forms->second,
                         std::string{models::to_string(type)}});
        return read_file(result.one_row());
    } catch (const pqxx::sql_error& e) {
        auto error = from_sql(e);
        if (error.kind == DbErrorKind::Conflict) {
            error.message = "a file already exists at that path";
        }
        return Unexpected<DbError>{error};
    }
}

DbResult<std::optional<models::FileRecord>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::FileRecord>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kFileColumns} + " FROM files WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::FileRecord>{};
        return std::optional<models::FileRecord>{read_file(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::FileRecord>> find_active_by_path(pqxx::work& tx,
                                                                std::string_view sync_root_id,
                                                                std::string_view relative_path) {
    auto forms = both_path_forms(relative_path);
    if (!forms) return Unexpected<DbError>{forms.error()};

    try {
        const auto result = tx.exec(
            "SELECT " + std::string{kFileColumns} +
                " FROM files WHERE sync_root_id = $1 AND relative_path_normalized = $2 "
                "AND is_deleted = false",
            pqxx::params{std::string{sync_root_id}, forms->second});
        if (result.empty()) return std::optional<models::FileRecord>{};
        return std::optional<models::FileRecord>{read_file(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::FileRecord>> list_active(pqxx::work& tx,
                                                      std::string_view sync_root_id) {
    try {
        std::vector<models::FileRecord> files;
        for (const auto& row :
             tx.exec("SELECT " + std::string{kFileColumns} +
                         " FROM files WHERE sync_root_id = $1 AND is_deleted = false "
                         "ORDER BY relative_path_normalized",
                     pqxx::params{std::string{sync_root_id}})) {
            files.push_back(read_file(row));
        }
        return files;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<void> rename(pqxx::work& tx, std::string_view file_id,
                      std::string_view new_relative_path, std::int64_t expected_generation) {
    auto forms = both_path_forms(new_relative_path);
    if (!forms) return Unexpected<DbError>{forms.error()};

    try {
        // The generation predicate is the whole stale-base check (ADR-007):
        // if another device moved this file since the caller read it, zero
        // rows match and the rename is refused instead of silently winning.
        const auto result = tx.exec(
            "UPDATE files SET relative_path = $2, relative_path_normalized = $3, "
            "  path_generation = path_generation + 1, updated_at = now() "
            "WHERE id = $1 AND path_generation = $4 AND is_deleted = false",
            pqxx::params{std::string{file_id}, forms->first, forms->second,
                         expected_generation});

        if (result.affected_rows() == 0) {
            return Unexpected<DbError>{DbError{
                DbErrorKind::Conflict,
                "the file was moved or deleted by another device since it was read", {}}};
        }
        return {};
    } catch (const pqxx::sql_error& e) {
        auto error = from_sql(e);
        if (error.kind == DbErrorKind::Conflict) {
            error.message = "a file already exists at the destination path";
        }
        return Unexpected<DbError>{error};
    }
}

DbResult<void> soft_delete(pqxx::work& tx, std::string_view file_id) {
    try {
        // Bumping path_generation here matters: a delete frees the path, and
        // a rename racing against it must not succeed afterwards on a stale
        // generation.
        const auto result = tx.exec(
            "UPDATE files SET is_deleted = true, deleted_at = now(), "
            "  path_generation = path_generation + 1, updated_at = now() "
            "WHERE id = $1 AND is_deleted = false",
            pqxx::params{std::string{file_id}});

        if (result.affected_rows() == 0) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::NotFound, "no such active file", {}}};
        }
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace files

// --- file versions ----------------------------------------------------------

namespace file_versions {

DbResult<models::FileVersion> create(pqxx::work& tx, std::string_view file_id,
                                     std::string_view user_id, std::string_view content_hash,
                                     std::int64_t size_bytes,
                                     std::optional<std::string> device_id,
                                     std::optional<std::string> expected_base) {
    try {
        // Lock the file row first, so two concurrent commits cannot both read
        // the same current_version_id and both believe their base is fresh.
        const auto current = tx.exec(
            "SELECT current_version_id, entry_type FROM files WHERE id = $1 AND is_deleted = false "
            "FOR UPDATE",
            pqxx::params{std::string{file_id}});

        if (current.empty()) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::NotFound, "no such active file", {}}};
        }
        if (current[0][1].as<std::string>() == "directory") {
            return Unexpected<DbError>{
                DbError{DbErrorKind::Integrity, "a directory has no content to version", {}}};
        }

        const std::optional<std::string> actual_base =
            current[0][0].is_null() ? std::nullopt
                                    : std::optional<std::string>{current[0][0].as<std::string>()};

        if (actual_base != expected_base) {
            return Unexpected<DbError>{DbError{
                DbErrorKind::Conflict,
                "the file changed since the base version was read", {}}};
        }

        const auto next = tx.exec(
            "SELECT coalesce(max(version_number), 0) + 1 FROM file_versions WHERE file_id = $1",
            pqxx::params{std::string{file_id}});
        const std::int64_t version_number = next[0][0].as<std::int64_t>();

        const std::string id = generate_uuid();
        const auto inserted = tx.exec(
            "INSERT INTO file_versions (id, file_id, version_number, user_id, content_hash, "
            "  size_bytes, created_by_device_id, base_version_id) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8) RETURNING " +
                std::string{kVersionColumns},
            pqxx::params{id, std::string{file_id}, version_number, std::string{user_id},
                         std::string{content_hash}, size_bytes, device_id, expected_base});

        tx.exec("UPDATE files SET current_version_id = $2, updated_at = now() WHERE id = $1",
                pqxx::params{std::string{file_id}, id});

        return read_version(inserted.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::FileVersion>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::FileVersion>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kVersionColumns} + " FROM file_versions WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::FileVersion>{};
        return std::optional<models::FileVersion>{read_version(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::FileVersion>> list_for_file(pqxx::work& tx,
                                                         std::string_view file_id) {
    if (!is_uuid(file_id)) return std::vector<models::FileVersion>{};
    try {
        std::vector<models::FileVersion> versions;
        for (const auto& row : tx.exec("SELECT " + std::string{kVersionColumns} +
                                           " FROM file_versions WHERE file_id = $1 "
                                           "ORDER BY version_number DESC",
                                       pqxx::params{std::string{file_id}})) {
            versions.push_back(read_version(row));
        }
        return versions;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace file_versions

}  // namespace syncbox::db
