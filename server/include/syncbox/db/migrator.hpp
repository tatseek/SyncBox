#pragma once

/// @file
/// Forward-only schema migrations.
///
/// Files are named `NNNN_description.sql` and applied in numeric order, each
/// in its own transaction. What has been applied is recorded in
/// `schema_migrations`, together with a checksum of the SQL that ran.

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "syncbox/db/connection_pool.hpp"
#include "syncbox/db/database_error.hpp"

namespace syncbox::db {

struct Migration {
    int version{0};
    std::string name;
    std::string sql;
    std::string checksum;  ///< SHA-256 of `sql`, hex.
};

struct MigrationStatus {
    int current_version{0};
    int available_version{0};
    std::vector<int> pending;
};

class Migrator {
public:
    /// Reads `NNNN_*.sql` from @p directory, sorted by version.
    ///
    /// Fails on a duplicate version number or an unparsable name rather than
    /// guessing: a migration that silently does not run is worse than a
    /// server that refuses to start.
    static DbResult<std::vector<Migration>> load_from_directory(
        const std::filesystem::path& directory);

    /// Applies everything not yet recorded. Returns how many ran.
    ///
    /// Takes a PostgreSQL advisory lock first, so two servers starting
    /// together do not both try to create the same table. Each migration runs
    /// in its own transaction: PostgreSQL has transactional DDL, so a failure
    /// leaves the schema exactly as it was before that file.
    ///
    /// Refuses to proceed when an already-applied migration's checksum no
    /// longer matches the file on disk. That means someone edited history,
    /// and continuing would leave two databases claiming the same version
    /// with different schemas.
    static DbResult<int> apply(ConnectionPool& pool, const std::vector<Migration>& migrations);

    static DbResult<MigrationStatus> status(ConnectionPool& pool,
                                            const std::vector<Migration>& migrations);

    /// Parses `0007_add_widgets.sql` into {7, "add_widgets"}. Exposed for
    /// testing; returns nullopt when the name does not fit the pattern.
    static std::optional<std::pair<int, std::string>> parse_filename(std::string_view filename);

private:
    static DbResult<void> ensure_bookkeeping_table(ConnectionPool& pool);
};

}  // namespace syncbox::db
