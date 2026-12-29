#include "syncbox/db/migrator.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <map>
#include <sstream>

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/utilities/sha256.hpp"

namespace syncbox::db {
namespace {

/// Arbitrary but fixed: every SyncBox server uses this key, so they serialize
/// against each other and nothing else.
constexpr std::int64_t kAdvisoryLockKey = 0x5359'4E43'424F'5801;

DbError from_exception(const std::exception& e) {
    if (const auto* sql = dynamic_cast<const pqxx::sql_error*>(&e)) {
        const std::string state{sql->sqlstate()};
        return DbError{classify_sqlstate(state), sql->what(), state};
    }
    return DbError{DbErrorKind::Query, e.what(), {}};
}

}  // namespace

std::optional<std::pair<int, std::string>> Migrator::parse_filename(std::string_view filename) {
    if (!filename.ends_with(".sql")) return std::nullopt;
    filename.remove_suffix(4);

    const std::size_t underscore = filename.find('_');
    if (underscore == std::string_view::npos || underscore == 0) return std::nullopt;

    const std::string_view digits = filename.substr(0, underscore);
    if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }

    int version = 0;
    const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), version);
    if (result.ec != std::errc{}) return std::nullopt;
    if (version <= 0) return std::nullopt;

    const std::string name{filename.substr(underscore + 1)};
    if (name.empty()) return std::nullopt;

    return std::pair<int, std::string>{version, name};
}

DbResult<std::vector<Migration>> Migrator::load_from_directory(
    const std::filesystem::path& directory) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return Unexpected<DbError>{DbError{
            DbErrorKind::Config, "migration directory not found: " + directory.string(), {}}};
    }

    std::map<int, Migration> by_version;

    for (const auto& entry : std::filesystem::directory_iterator{directory, ec}) {
        if (!entry.is_regular_file()) continue;

        const std::string filename = entry.path().filename().string();
        const auto parsed = parse_filename(filename);
        if (!parsed) {
            // README.md and anything else non-matching is skipped silently;
            // only a .sql file that looks like a migration but is misnamed is
            // worth refusing over.
            if (filename.ends_with(".sql")) {
                return Unexpected<DbError>{
                    DbError{DbErrorKind::Config,
                            "migration file does not match NNNN_name.sql: " + filename,
                            {}}};
            }
            continue;
        }

        std::ifstream file{entry.path(), std::ios::binary};
        if (!file) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::Config, "cannot read migration " + filename, {}}};
        }
        std::ostringstream buffer;
        buffer << file.rdbuf();

        Migration migration;
        migration.version = parsed->first;
        migration.name = parsed->second;
        migration.sql = buffer.str();
        migration.checksum = syncbox::utilities::sha256_string(migration.sql);

        if (migration.sql.empty()) {
            return Unexpected<DbError>{
                DbError{DbErrorKind::Config, "migration is empty: " + filename, {}}};
        }

        if (const auto [it, inserted] = by_version.emplace(migration.version, migration);
            !inserted) {
            return Unexpected<DbError>{DbError{DbErrorKind::Config,
                                               "two migrations share version " +
                                                   std::to_string(migration.version) + ": " +
                                                   it->second.name + " and " + migration.name,
                                               {}}};
        }
    }

    std::vector<Migration> ordered;
    ordered.reserve(by_version.size());
    for (auto& [version, migration] : by_version) ordered.push_back(std::move(migration));
    return ordered;
}

DbResult<void> Migrator::ensure_bookkeeping_table(ConnectionPool& pool) {
    auto lease = pool.acquire();
    if (!lease) return Unexpected<DbError>{lease.error()};

    try {
        pqxx::work transaction{**lease};
        transaction.exec(
            "CREATE TABLE IF NOT EXISTS schema_migrations ("
            "  version    INTEGER     PRIMARY KEY,"
            "  name       TEXT        NOT NULL,"
            "  checksum   CHAR(64)    NOT NULL,"
            "  applied_at TIMESTAMPTZ NOT NULL DEFAULT now())");
        transaction.commit();
        return {};
    } catch (const std::exception& e) {
        return Unexpected<DbError>{from_exception(e)};
    }
}

DbResult<int> Migrator::apply(ConnectionPool& pool, const std::vector<Migration>& migrations) {
    if (auto ready = ensure_bookkeeping_table(pool); !ready) {
        return Unexpected<DbError>{ready.error()};
    }

    auto lease = pool.acquire();
    if (!lease) return Unexpected<DbError>{lease.error()};

    int applied_count = 0;

    try {
        // Serialize against any other server starting at the same moment.
        // Session-scoped, so it survives the per-migration transactions below
        // and is released when this connection goes back to the pool.
        {
            pqxx::nontransaction lock_transaction{**lease};
            lock_transaction.exec("SELECT pg_advisory_lock(" + std::to_string(kAdvisoryLockKey) +
                                  ")");
        }

        std::map<int, std::pair<std::string, std::string>> already;  // version -> {name, checksum}
        {
            pqxx::nontransaction read{**lease};
            for (const auto& row :
                 read.exec("SELECT version, name, checksum FROM schema_migrations")) {
                already.emplace(row[0].as<int>(),
                                std::pair{row[1].as<std::string>(), row[2].as<std::string>()});
            }
        }

        // Editing an applied migration is history rewriting: two databases
        // would claim the same version with different schemas.
        for (const auto& migration : migrations) {
            const auto it = already.find(migration.version);
            if (it == already.end()) continue;
            if (it->second.second != migration.checksum) {
                pqxx::nontransaction unlock{**lease};
                unlock.exec("SELECT pg_advisory_unlock(" + std::to_string(kAdvisoryLockKey) + ")");
                return Unexpected<DbError>{DbError{
                    DbErrorKind::Config,
                    "migration " + std::to_string(migration.version) + " (" + migration.name +
                        ") was modified after it was applied; the database and the files "
                        "disagree about what version " +
                        std::to_string(migration.version) + " means",
                    {}}};
            }
        }

        for (const auto& migration : migrations) {
            if (already.count(migration.version) != 0) continue;

            spdlog::info("applying migration {:04d}_{}", migration.version, migration.name);

            // PostgreSQL has transactional DDL, so a failure here leaves the
            // schema exactly as it was before this file.
            pqxx::work transaction{**lease};
            transaction.exec(migration.sql);
            transaction.exec(
                "INSERT INTO schema_migrations (version, name, checksum) VALUES ($1, $2, $3)",
                pqxx::params{migration.version, migration.name, migration.checksum});
            transaction.commit();

            ++applied_count;
        }

        {
            pqxx::nontransaction unlock{**lease};
            unlock.exec("SELECT pg_advisory_unlock(" + std::to_string(kAdvisoryLockKey) + ")");
        }
    } catch (const std::exception& e) {
        lease->discard();  // State is unknown; do not hand this to the next caller.
        return Unexpected<DbError>{from_exception(e)};
    }

    if (applied_count == 0) {
        spdlog::info("database schema is up to date");
    } else {
        spdlog::info("applied {} migration(s)", applied_count);
    }
    return applied_count;
}

DbResult<MigrationStatus> Migrator::status(ConnectionPool& pool,
                                           const std::vector<Migration>& migrations) {
    if (auto ready = ensure_bookkeeping_table(pool); !ready) {
        return Unexpected<DbError>{ready.error()};
    }

    auto lease = pool.acquire();
    if (!lease) return Unexpected<DbError>{lease.error()};

    MigrationStatus status;
    for (const auto& migration : migrations) {
        status.available_version = std::max(status.available_version, migration.version);
    }

    try {
        pqxx::nontransaction read{**lease};
        std::vector<int> applied;
        for (const auto& row : read.exec("SELECT version FROM schema_migrations")) {
            applied.push_back(row[0].as<int>());
        }

        for (int version : applied) {
            status.current_version = std::max(status.current_version, version);
        }
        for (const auto& migration : migrations) {
            if (std::find(applied.begin(), applied.end(), migration.version) == applied.end()) {
                status.pending.push_back(migration.version);
            }
        }
    } catch (const std::exception& e) {
        return Unexpected<DbError>{from_exception(e)};
    }

    std::sort(status.pending.begin(), status.pending.end());
    return status;
}

}  // namespace syncbox::db
