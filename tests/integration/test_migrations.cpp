#include "db_fixture.hpp"

#include <fstream>

using syncbox::db::Migrator;
using syncbox::testing::DatabaseTest;

TEST_F(DatabaseTest, SchemaIsCreated) {
    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());

    pqxx::nontransaction transaction{**lease};

    // Every table the schema document promises. Checked by name rather than
    // by count, so a missing table is named in the failure instead of
    // reported as "expected 11, got 10".
    for (const char* table : {"users", "devices", "refresh_tokens", "sync_roots", "blobs",
                              "files", "file_versions", "upload_sessions", "upload_chunks",
                              "change_events", "device_cursors", "schema_migrations"}) {
        const auto row = transaction.exec(
            "SELECT count(*) FROM information_schema.tables "
            "WHERE table_schema = 'public' AND table_name = $1",
            pqxx::params{std::string{table}});
        EXPECT_EQ(row.one_row()[0].as<int>(), 1) << "missing table: " << table;
    }
}

TEST_F(DatabaseTest, ApplyingTwiceIsANoOp) {
    // The fixture already migrated. A second run must do nothing rather than
    // fail on an existing table.
    auto again = Migrator::apply(*pool_, migrations_);
    ASSERT_TRUE(again.has_value()) << again.error().message;
    EXPECT_EQ(*again, 0);
}

TEST_F(DatabaseTest, StatusReportsNothingPending) {
    const auto status = Migrator::status(*pool_, migrations_);
    ASSERT_TRUE(status.has_value()) << status.error().message;

    EXPECT_TRUE(status->pending.empty());
    EXPECT_EQ(status->current_version, status->available_version);
    EXPECT_GT(status->current_version, 0);
}

TEST_F(DatabaseTest, EditingAnAppliedMigrationIsRefused) {
    // Rewriting history would leave two databases claiming the same version
    // with different schemas, so the migrator must refuse rather than skip.
    auto tampered = migrations_;
    ASSERT_FALSE(tampered.empty());
    tampered.front().checksum = std::string(64, 'a');

    const auto result = Migrator::apply(*pool_, tampered);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, syncbox::db::DbErrorKind::Config);
    EXPECT_NE(result.error().message.find("modified after it was applied"), std::string::npos);
}

TEST_F(DatabaseTest, PoolLendsAndReclaimsConnections) {
    const std::size_t total = pool_->size();
    ASSERT_GE(total, 2u);

    EXPECT_EQ(pool_->available(), total);
    {
        auto first = pool_->acquire();
        ASSERT_TRUE(first.has_value());
        EXPECT_EQ(pool_->available(), total - 1);

        auto second = pool_->acquire();
        ASSERT_TRUE(second.has_value());
        EXPECT_EQ(pool_->available(), total - 2);
    }
    EXPECT_EQ(pool_->available(), total);
}

TEST_F(DatabaseTest, ExhaustedPoolTimesOutRatherThanBlockingForever) {
    // A caller that waits forever turns database saturation into a hung
    // server, which is harder to diagnose than an error.
    std::vector<syncbox::db::Lease> held;
    for (std::size_t i = 0; i < pool_->size(); ++i) {
        auto lease = pool_->acquire();
        ASSERT_TRUE(lease.has_value());
        held.push_back(std::move(*lease));
    }

    const auto started = std::chrono::steady_clock::now();
    const auto refused = pool_->acquire();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().kind, syncbox::db::DbErrorKind::Timeout);
    EXPECT_LT(elapsed, std::chrono::seconds(30));
}

TEST_F(DatabaseTest, TransactionCommitsOnSuccess) {
    auto result = syncbox::db::with_transaction(*pool_, [](pqxx::work& tx) {
        tx.exec("CREATE TABLE commit_probe (id INT PRIMARY KEY)");
        tx.exec("INSERT INTO commit_probe VALUES (1)");
        return syncbox::db::DbResult<void>{};
    });
    ASSERT_TRUE(result.has_value()) << result.error().message;

    auto lease = pool_->acquire();
    pqxx::nontransaction read{**lease};
    EXPECT_EQ(read.exec("SELECT count(*) FROM commit_probe").one_row()[0].as<int>(), 1);
}

TEST_F(DatabaseTest, TransactionRollsBackWhenTheCallbackFails) {
    {
        auto lease = pool_->acquire();
        pqxx::nontransaction setup{**lease};
        setup.exec("CREATE TABLE rollback_probe (id INT PRIMARY KEY)");
    }

    auto result = syncbox::db::with_transaction(*pool_, [](pqxx::work& tx) {
        tx.exec("INSERT INTO rollback_probe VALUES (1)");
        return syncbox::db::DbResult<void>{syncbox::Unexpected<syncbox::db::DbError>{
            syncbox::db::DbError{syncbox::db::DbErrorKind::Conflict, "caller gave up", {}}}};
    });
    ASSERT_FALSE(result.has_value());

    auto lease = pool_->acquire();
    pqxx::nontransaction read{**lease};
    EXPECT_EQ(read.exec("SELECT count(*) FROM rollback_probe").one_row()[0].as<int>(), 0);
}

TEST_F(DatabaseTest, TransactionRollsBackWhenTheCallbackThrows) {
    {
        auto lease = pool_->acquire();
        pqxx::nontransaction setup{**lease};
        setup.exec("CREATE TABLE throw_probe (id INT PRIMARY KEY)");
    }

    auto result = syncbox::db::with_transaction(*pool_, [](pqxx::work& tx) {
        tx.exec("INSERT INTO throw_probe VALUES (1)");
        tx.exec("INSERT INTO throw_probe VALUES (1)");  // Duplicate key.
        return syncbox::db::DbResult<void>{};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, syncbox::db::DbErrorKind::Conflict);

    auto lease = pool_->acquire();
    pqxx::nontransaction read{**lease};
    EXPECT_EQ(read.exec("SELECT count(*) FROM throw_probe").one_row()[0].as<int>(), 0);
}

TEST(MigrationFilenames, ParseValidNames) {
    const auto parsed = Migrator::parse_filename("0001_initial_schema.sql");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->first, 1);
    EXPECT_EQ(parsed->second, "initial_schema");

    const auto wide = Migrator::parse_filename("0042_add_widgets.sql");
    ASSERT_TRUE(wide.has_value());
    EXPECT_EQ(wide->first, 42);
}

TEST(MigrationFilenames, RejectMalformedNames) {
    EXPECT_FALSE(Migrator::parse_filename("README.md").has_value());
    EXPECT_FALSE(Migrator::parse_filename("initial.sql").has_value());
    EXPECT_FALSE(Migrator::parse_filename("_name.sql").has_value());
    EXPECT_FALSE(Migrator::parse_filename("0001_.sql").has_value());
    EXPECT_FALSE(Migrator::parse_filename("00x1_name.sql").has_value());
    EXPECT_FALSE(Migrator::parse_filename("0000_name.sql").has_value());
    EXPECT_FALSE(Migrator::parse_filename("0001_name.txt").has_value());
}
