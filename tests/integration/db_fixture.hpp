#pragma once

/// @file
/// Shared setup for tests that need a real PostgreSQL.
///
/// These are integration tests (spec 18.2) and are skipped, not failed, when
/// no database is configured: a developer without Docker running should still
/// be able to run the unit suite. CI sets the variable, so the skip cannot
/// quietly become permanent there.
///
///   $env:SYNCBOX_TEST_DATABASE_URL = "postgresql://syncbox:pw@127.0.0.1:5432/syncbox"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include <pqxx/pqxx>

#include "syncbox/db/connection_pool.hpp"
#include "syncbox/db/migrator.hpp"

namespace syncbox::testing {

inline std::string test_database_url() {
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&buffer, &size, "SYNCBOX_TEST_DATABASE_URL") != 0 || buffer == nullptr) {
        return {};
    }
    std::string value{buffer};
    std::free(buffer);
    return value;
#else
    const char* value = std::getenv("SYNCBOX_TEST_DATABASE_URL");
    return value == nullptr ? std::string{} : std::string{value};
#endif
}

/// Locates the repository's migrations directory by walking up from the
/// working directory, so the tests run from a build tree or the repo root.
inline std::filesystem::path migrations_directory() {
    auto directory = std::filesystem::current_path();
    for (int depth = 0; depth < 6; ++depth) {
        const auto candidate = directory / "migrations";
        if (std::filesystem::is_directory(candidate)) return candidate;
        if (!directory.has_parent_path() || directory.parent_path() == directory) break;
        directory = directory.parent_path();
    }
    return {};
}

/// A pool against a schema that has been dropped and rebuilt.
///
/// Every test starts from an empty, fully migrated database. Sharing state
/// between tests is how a suite starts passing only in one order.
class DatabaseTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::string url = test_database_url();
        if (url.empty()) {
            GTEST_SKIP() << "SYNCBOX_TEST_DATABASE_URL is not set; skipping database tests";
        }

        db::PoolConfig config;
        config.connection_string = url;
        config.size = 4;

        auto pool = db::ConnectionPool::create(config);
        ASSERT_TRUE(pool.has_value()) << pool.error().message;
        pool_ = *pool;

        reset_schema();

        const auto directory = migrations_directory();
        ASSERT_FALSE(directory.empty()) << "cannot locate the migrations directory";

        auto migrations = db::Migrator::load_from_directory(directory);
        ASSERT_TRUE(migrations.has_value()) << migrations.error().message;
        migrations_ = *migrations;

        auto applied = db::Migrator::apply(*pool_, migrations_);
        ASSERT_TRUE(applied.has_value()) << applied.error().message;
    }

    void TearDown() override {
        if (pool_) pool_->close();
    }

    /// Drops everything. `DROP SCHEMA public CASCADE` is deliberate: it
    /// removes tables this build does not know about, so an old column from
    /// a previous branch cannot make a test pass or fail for the wrong reason.
    void reset_schema() {
        auto lease = pool_->acquire();
        ASSERT_TRUE(lease.has_value()) << lease.error().message;

        pqxx::nontransaction transaction{**lease};
        transaction.exec("DROP SCHEMA IF EXISTS public CASCADE");
        transaction.exec("CREATE SCHEMA public");
    }

    std::shared_ptr<db::ConnectionPool> pool_;
    std::vector<db::Migration> migrations_;
};

}  // namespace syncbox::testing
