/// @file
/// The seven invariants listed in docs/04-database/schema.md.
///
/// These are the properties the schema cannot enforce on its own, and each
/// one guards a decision from ADR-005 through ADR-009. They are the reason
/// M3 is not finished when the tables exist.

#include "db_fixture.hpp"

#include <atomic>
#include <chrono>
#include <set>
#include <thread>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"

using namespace std::chrono_literals;
using syncbox::testing::DatabaseTest;
namespace db = syncbox::db;
namespace models = syncbox::models;

namespace {

/// A user, a device and a sync root, so each test starts from somewhere real.
struct Fixture {
    std::string user_id;
    std::string device_id;
    std::string sync_root_id;
};

Fixture seed(db::ConnectionPool& pool, const std::string& email = "owner@example.com") {
    Fixture fixture;
    auto committed = db::with_transaction(pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto user = db::users::create(tx, email, "$argon2id$placeholder");
        if (!user) return syncbox::Unexpected<db::DbError>{user.error()};

        auto device = db::devices::create(tx, user->id, "laptop", "windows");
        if (!device) return syncbox::Unexpected<db::DbError>{device.error()};

        auto root = db::sync_roots::create(tx, user->id, "Documents");
        if (!root) return syncbox::Unexpected<db::DbError>{root.error()};

        fixture.user_id = user->id;
        fixture.device_id = device->id;
        fixture.sync_root_id = root->id;
        return {};
    });
    EXPECT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);
    return fixture;
}

/// Registers a blob and a first version for @p file_id.
void add_version(db::ConnectionPool& pool, const Fixture& fixture, const std::string& file_id,
                 const std::string& content_hash, std::optional<std::string> base = std::nullopt) {
    auto committed = db::with_transaction(pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto created = db::blobs::ensure(tx, fixture.user_id, content_hash, 1024,
                                         "blob/" + content_hash);
        if (!created) return syncbox::Unexpected<db::DbError>{created.error()};

        auto version = db::file_versions::create(tx, file_id, fixture.user_id, content_hash, 1024,
                                                 fixture.device_id, base);
        if (!version) return syncbox::Unexpected<db::DbError>{version.error()};

        auto bumped = db::blobs::increment_refcount(tx, fixture.user_id, content_hash);
        if (!bumped) return syncbox::Unexpected<db::DbError>{bumped.error()};
        return {};
    });
    ASSERT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);
}

}  // namespace

// --- Invariant 1: a cursor never skips --------------------------------------

TEST_F(DatabaseTest, Invariant1_ConcurrentCommitsNeverLeaveAGapForAReader) {
    // The property ADR-006 rests on. Two writers commit concurrently; a
    // reader scanning `event_seq > cursor` must never see event N+1 before
    // event N, or the change it skipped is lost forever.
    //
    // A single-threaded test proves nothing here: the whole question is what
    // two real connections do under a row lock, so this needs real threads.
    const Fixture fixture = seed(*pool_);

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "notes.txt",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    std::atomic<bool> reading{true};
    std::atomic<int> gaps_observed{0};
    std::atomic<int> polls{0};

    std::thread reader([&] {
        while (reading.load()) {
            auto lease = pool_->acquire();
            if (!lease) continue;
            try {
                pqxx::work tx{**lease};
                auto events = db::change_events::after(tx, fixture.sync_root_id, 0, 100);
                tx.commit();
                if (events) {
                    polls.fetch_add(1);
                    // Visible sequence numbers must be 1..n with no hole.
                    for (std::size_t i = 0; i < events->size(); ++i) {
                        if ((*events)[i].event_seq != static_cast<std::int64_t>(i) + 1) {
                            gaps_observed.fetch_add(1);
                        }
                    }
                }
            } catch (...) {
                // A transient failure is not what this test is measuring.
            }
            std::this_thread::sleep_for(2ms);
        }
    });

    auto write_event = [&](std::chrono::milliseconds hold, const std::string& path) {
        auto lease = pool_->acquire();
        ASSERT_TRUE(lease.has_value());
        pqxx::work tx{**lease};

        auto seq = db::sync_roots::allocate_event_seq(tx, fixture.sync_root_id);
        ASSERT_TRUE(seq.has_value()) << seq.error().message;

        // Hold the lock, so the other writer is forced to wait and the
        // interleaving this test cares about actually happens.
        std::this_thread::sleep_for(hold);

        models::ChangeEvent event;
        event.sync_root_id = fixture.sync_root_id;
        event.event_seq = *seq;
        event.file_id = file_id;
        event.event_type = models::ChangeEventType::Update;
        event.path = path;

        auto appended = db::change_events::append(tx, event);
        ASSERT_TRUE(appended.has_value()) << appended.error().message;
        tx.commit();
    };

    std::thread slow([&] { write_event(250ms, "notes.txt"); });
    std::this_thread::sleep_for(40ms);
    std::thread fast([&] { write_event(0ms, "notes.txt"); });

    slow.join();
    fast.join();
    std::this_thread::sleep_for(30ms);
    reading.store(false);
    reader.join();

    EXPECT_GT(polls.load(), 10) << "the reader barely ran; the test proves little";
    EXPECT_EQ(gaps_observed.load(), 0)
        << "a reader saw a gap in the change feed: a change would have been lost";

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto final_events = db::change_events::after(tx, fixture.sync_root_id, 0, 100);
    ASSERT_TRUE(final_events.has_value());
    EXPECT_EQ(final_events->size(), 2u);
    EXPECT_EQ((*final_events)[0].event_seq, 1);
    EXPECT_EQ((*final_events)[1].event_seq, 2);
}

TEST_F(DatabaseTest, Invariant1b_CounterRollsBackWithTheTransaction) {
    // ADR-006 accepts gapless numbering: a rolled-back transaction returns
    // its number. Recorded here so the behaviour is deliberate, not assumed.
    const Fixture fixture = seed(*pool_);

    {
        auto lease = pool_->acquire();
        ASSERT_TRUE(lease.has_value());
        pqxx::work tx{**lease};
        auto seq = db::sync_roots::allocate_event_seq(tx, fixture.sync_root_id);
        ASSERT_TRUE(seq.has_value());
        EXPECT_EQ(*seq, 1);
        tx.abort();
    }

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto again = db::sync_roots::allocate_event_seq(tx, fixture.sync_root_id);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(*again, 1) << "the counter did not roll back with its transaction";
}

// --- Invariant 2: refcount matches reality ----------------------------------

TEST_F(DatabaseTest, Invariant2_RefcountEqualsTheNumberOfReferencingVersions) {
    const Fixture fixture = seed(*pool_);
    const std::string hash(64, 'a');

    std::string first_file;
    std::string second_file;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto a = db::files::create(tx, fixture.sync_root_id, "a.txt", models::EntryType::File);
            if (!a) return syncbox::Unexpected<db::DbError>{a.error()};
            auto b = db::files::create(tx, fixture.sync_root_id, "b.txt", models::EntryType::File);
            if (!b) return syncbox::Unexpected<db::DbError>{b.error()};
            first_file = a->id;
            second_file = b->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    // Two files with identical content: the blob is stored once.
    add_version(*pool_, fixture, first_file, hash);
    add_version(*pool_, fixture, second_file, hash);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};

    auto blob = db::blobs::find(tx, fixture.user_id, hash);
    ASSERT_TRUE(blob.has_value());
    ASSERT_TRUE(blob->has_value());
    EXPECT_EQ((*blob)->refcount, 2);

    const auto versions = tx.exec(
        "SELECT count(*) FROM file_versions WHERE user_id = $1 AND content_hash = $2",
        pqxx::params{fixture.user_id, hash});
    EXPECT_EQ(versions.one_row()[0].as<std::int64_t>(), (*blob)->refcount);
}

TEST_F(DatabaseTest, Invariant2b_RefcountCannotGoNegative) {
    // The CHECK is meant to fire: an unbalanced decrement must abort the
    // transaction rather than leave a live blob looking collectable.
    const Fixture fixture = seed(*pool_);
    const std::string hash(64, 'b');

    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto created = db::blobs::ensure(tx, fixture.user_id, hash, 10, "blob/b");
            if (!created) return syncbox::Unexpected<db::DbError>{created.error()};
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto decremented = db::blobs::decrement_refcount(tx, fixture.user_id, hash);
        if (!decremented) return syncbox::Unexpected<db::DbError>{decremented.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Integrity);
}

TEST_F(DatabaseTest, Invariant2c_ReachingZeroStampsZeroSince) {
    const Fixture fixture = seed(*pool_);
    const std::string hash(64, 'c');

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "c.txt",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }
    add_version(*pool_, fixture, file_id, hash);

    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto left = db::blobs::decrement_refcount(tx, fixture.user_id, hash);
        if (!left) return syncbox::Unexpected<db::DbError>{left.error()};
        EXPECT_EQ(*left, 0);
        return {};
    });
    ASSERT_TRUE(committed.has_value());

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    const auto row = tx.exec(
        "SELECT zero_since IS NOT NULL FROM blobs WHERE user_id = $1 AND content_hash = $2",
        pqxx::params{fixture.user_id, hash});
    EXPECT_TRUE(row.one_row()[0].as<bool>()) << "the collector has no grace period to wait out";
}

TEST_F(DatabaseTest, Invariant2d_DeduplicationDoesNotCrossUsers) {
    // ADR-009: sharing a blob between users would leak whether someone else
    // already holds a given file.
    const Fixture first = seed(*pool_, "first@example.com");
    const Fixture second = seed(*pool_, "second@example.com");
    const std::string hash(64, 'd');

    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto a = db::blobs::ensure(tx, first.user_id, hash, 10, "blob/first");
        if (!a) return syncbox::Unexpected<db::DbError>{a.error()};
        EXPECT_TRUE(*a);

        auto b = db::blobs::ensure(tx, second.user_id, hash, 10, "blob/second");
        if (!b) return syncbox::Unexpected<db::DbError>{b.error()};
        EXPECT_TRUE(*b) << "the second user reused the first user's blob row";
        return {};
    });
    ASSERT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);
}

// --- Invariant 3: path_generation ------------------------------------------

TEST_F(DatabaseTest, Invariant3_PathGenerationBumpsOnPathChangesOnly) {
    const Fixture fixture = seed(*pool_);

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "original.txt",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            EXPECT_EQ(file->path_generation, 0);
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    // A content change must NOT bump it: content and path are tracked apart
    // (ADR-007), and conflating them would make every save look like a move.
    add_version(*pool_, fixture, file_id, std::string(64, 'e'));
    {
        auto lease = pool_->acquire();
        pqxx::work tx{**lease};
        auto file = db::files::find_by_id(tx, file_id);
        ASSERT_TRUE(file.has_value());
        EXPECT_EQ((*file)->path_generation, 0) << "a content change bumped path_generation";
    }

    // A rename must bump it.
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            return db::files::rename(tx, file_id, "renamed.txt", 0);
        });
        ASSERT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);

        auto lease = pool_->acquire();
        pqxx::work tx{**lease};
        auto file = db::files::find_by_id(tx, file_id);
        EXPECT_EQ((*file)->path_generation, 1);
        EXPECT_EQ((*file)->relative_path, "renamed.txt");
    }

    // A delete must bump it too, or a rename racing a delete could win on a
    // stale generation.
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            return db::files::soft_delete(tx, file_id);
        });
        ASSERT_TRUE(committed.has_value());

        auto lease = pool_->acquire();
        pqxx::work tx{**lease};
        auto file = db::files::find_by_id(tx, file_id);
        EXPECT_EQ((*file)->path_generation, 2);
    }
}

TEST_F(DatabaseTest, Invariant3b_StaleGenerationIsRefused) {
    const Fixture fixture = seed(*pool_);

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "doc.txt",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    // Device A moves it.
    auto first = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        return db::files::rename(tx, file_id, "moved-by-a.txt", 0);
    });
    ASSERT_TRUE(first.has_value());

    // Device B still believes generation 0 and must lose rather than
    // silently overwrite A's move.
    auto second = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        return db::files::rename(tx, file_id, "moved-by-b.txt", 0);
    });
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().kind, db::DbErrorKind::Conflict);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto file = db::files::find_by_id(tx, file_id);
    EXPECT_EQ((*file)->relative_path, "moved-by-a.txt");
}

// --- Invariant 4: active paths unique, tombstones are not -------------------

TEST_F(DatabaseTest, Invariant4_DeletedAndRecreatedAtTheSamePathCoexist) {
    const Fixture fixture = seed(*pool_);

    std::string original_id;
    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto file = db::files::create(tx, fixture.sync_root_id, "reused.txt",
                                      models::EntryType::File);
        if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
        original_id = file->id;

        auto deleted = db::files::soft_delete(tx, file->id);
        if (!deleted) return syncbox::Unexpected<db::DbError>{deleted.error()};

        // The partial unique index is what allows this: a tombstone must not
        // block the path forever.
        auto recreated = db::files::create(tx, fixture.sync_root_id, "reused.txt",
                                           models::EntryType::File);
        if (!recreated) return syncbox::Unexpected<db::DbError>{recreated.error()};
        EXPECT_NE(recreated->id, original_id);
        return {};
    });
    ASSERT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    const auto total = tx.exec("SELECT count(*) FROM files WHERE relative_path = 'reused.txt'");
    EXPECT_EQ(total.one_row()[0].as<int>(), 2);

    auto active = db::files::find_active_by_path(tx, fixture.sync_root_id, "reused.txt");
    ASSERT_TRUE(active.has_value());
    ASSERT_TRUE(active->has_value());
    EXPECT_NE((*active)->id, original_id);
}

TEST_F(DatabaseTest, Invariant4b_TwoActiveFilesCannotShareAPath) {
    const Fixture fixture = seed(*pool_);

    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto first = db::files::create(tx, fixture.sync_root_id, "dup.txt",
                                       models::EntryType::File);
        if (!first) return syncbox::Unexpected<db::DbError>{first.error()};
        auto second = db::files::create(tx, fixture.sync_root_id, "dup.txt",
                                        models::EntryType::File);
        if (!second) return syncbox::Unexpected<db::DbError>{second.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Conflict);
}

TEST_F(DatabaseTest, Invariant4c_PathsCollideCaseInsensitively) {
    // ADR-005: Windows and macOS would treat these as one file, so the
    // server must too, or a sync would be impossible to apply.
    const Fixture fixture = seed(*pool_);

    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto first = db::files::create(tx, fixture.sync_root_id, "Report.txt",
                                       models::EntryType::File);
        if (!first) return syncbox::Unexpected<db::DbError>{first.error()};
        auto second = db::files::create(tx, fixture.sync_root_id, "report.TXT",
                                        models::EntryType::File);
        if (!second) return syncbox::Unexpected<db::DbError>{second.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Conflict);
}

// --- Invariant 5: a directory never has a version ---------------------------

TEST_F(DatabaseTest, Invariant5_DirectoriesCannotBeVersioned) {
    const Fixture fixture = seed(*pool_);

    std::string directory_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto directory = db::files::create(tx, fixture.sync_root_id, "src",
                                               models::EntryType::Directory);
            if (!directory) return syncbox::Unexpected<db::DbError>{directory.error()};
            EXPECT_FALSE(directory->current_version_id.has_value());
            directory_id = directory->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto created = db::blobs::ensure(tx, fixture.user_id, std::string(64, 'f'), 1, "blob/f");
        if (!created) return syncbox::Unexpected<db::DbError>{created.error()};

        auto version = db::file_versions::create(tx, directory_id, fixture.user_id,
                                                 std::string(64, 'f'), 1, fixture.device_id,
                                                 std::nullopt);
        if (!version) return syncbox::Unexpected<db::DbError>{version.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Integrity);
}

// --- Invariant 6: refresh-token reuse burns the chain -----------------------
//   Covered end to end in test_auth.cpp, which exercises it through the
//   AuthService where the rule actually lives.

// --- Invariant 7: a case-only rename ----------------------------------------

TEST_F(DatabaseTest, Invariant7_CaseOnlyRenameChangesDisplayNotIdentity) {
    const Fixture fixture = seed(*pool_);

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "readme.md",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }
    add_version(*pool_, fixture, file_id, std::string(64, '7'));

    std::int64_t versions_before = 0;
    {
        auto lease = pool_->acquire();
        pqxx::work tx{**lease};
        auto versions = db::file_versions::list_for_file(tx, file_id);
        versions_before = static_cast<std::int64_t>(versions->size());
    }

    // Renaming README.md over readme.md must not collide with itself.
    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        return db::files::rename(tx, file_id, "README.md", 0);
    });
    ASSERT_TRUE(committed.has_value()) << (committed ? "" : committed.error().message);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto file = db::files::find_by_id(tx, file_id);
    ASSERT_TRUE(file.has_value());

    EXPECT_EQ((*file)->relative_path, "README.md") << "the display form must follow the user";
    EXPECT_EQ((*file)->relative_path_normalized, "readme.md")
        << "the normalized form is identity and must not move";
    EXPECT_EQ((*file)->path_generation, 1);

    auto versions_after = db::file_versions::list_for_file(tx, file_id);
    EXPECT_EQ(static_cast<std::int64_t>(versions_after->size()), versions_before)
        << "a rename created a version; a version is a content state (spec 13.1)";
}

// --- supporting behaviour ---------------------------------------------------

TEST_F(DatabaseTest, DeviceCursorNeverMovesBackward) {
    const Fixture fixture = seed(*pool_);

    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto first = db::device_cursors::advance(tx, fixture.device_id, fixture.sync_root_id, 10);
        if (!first) return syncbox::Unexpected<db::DbError>{first.error()};

        // A late acknowledgement must not rewind the cursor and re-deliver
        // changes the device already applied.
        auto late = db::device_cursors::advance(tx, fixture.device_id, fixture.sync_root_id, 4);
        if (!late) return syncbox::Unexpected<db::DbError>{late.error()};
        return {};
    });
    ASSERT_TRUE(committed.has_value());

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto cursor = db::device_cursors::get(tx, fixture.device_id, fixture.sync_root_id);
    ASSERT_TRUE(cursor.has_value());
    EXPECT_EQ(*cursor, 10);
}

TEST_F(DatabaseTest, UnknownCursorStartsAtZero) {
    const Fixture fixture = seed(*pool_);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    auto cursor = db::device_cursors::get(tx, fixture.device_id, fixture.sync_root_id);
    ASSERT_TRUE(cursor.has_value());
    EXPECT_EQ(*cursor, 0) << "a device that never synced must receive the whole history";
}

TEST_F(DatabaseTest, StaleContentBaseIsRefused) {
    const Fixture fixture = seed(*pool_);

    std::string file_id;
    {
        auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, "shared.txt",
                                          models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            file_id = file->id;
            return {};
        });
        ASSERT_TRUE(committed.has_value());
    }

    add_version(*pool_, fixture, file_id, std::string(64, '1'));

    // A second device still believes the file has no version.
    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto created = db::blobs::ensure(tx, fixture.user_id, std::string(64, '2'), 1, "blob/2");
        if (!created) return syncbox::Unexpected<db::DbError>{created.error()};

        auto version = db::file_versions::create(tx, file_id, fixture.user_id,
                                                 std::string(64, '2'), 1, fixture.device_id,
                                                 std::nullopt);
        if (!version) return syncbox::Unexpected<db::DbError>{version.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Conflict);
}

TEST_F(DatabaseTest, EmailLookupIsCaseInsensitive) {
    seed(*pool_, "Mixed.Case@Example.COM");

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};

    auto found = db::users::find_by_email(tx, "mixed.case@example.com");
    ASSERT_TRUE(found.has_value());
    EXPECT_TRUE(found->has_value());
    EXPECT_EQ((*found)->email, "Mixed.Case@Example.COM") << "the typed form must be preserved";
}

TEST_F(DatabaseTest, DuplicateEmailIsAConflict) {
    seed(*pool_, "taken@example.com");

    auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto user = db::users::create(tx, "TAKEN@example.com", "$argon2id$x");
        if (!user) return syncbox::Unexpected<db::DbError>{user.error()};
        return {};
    });

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, db::DbErrorKind::Conflict);
}

TEST_F(DatabaseTest, InvalidPathsAreRejectedBeforeReachingSql) {
    const Fixture fixture = seed(*pool_);

    for (const char* bad : {"../escape.txt", "C:/absolute.txt", "con.txt", ""}) {
        auto result = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
            auto file = db::files::create(tx, fixture.sync_root_id, bad, models::EntryType::File);
            if (!file) return syncbox::Unexpected<db::DbError>{file.error()};
            return {};
        });
        EXPECT_FALSE(result.has_value()) << "accepted a dangerous path: " << bad;
    }
}
