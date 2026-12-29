/// @file
/// The client's durable state (spec 14.3, 17.1).
///
/// The queue's value is entirely in what survives a crash, so the tests
/// here are about persistence and idempotency rather than about SQL.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "syncbox/state/local_store.hpp"

namespace syncbox::state {
namespace {

[[nodiscard]] LocalStore make_store() {
    auto store = LocalStore::open_in_memory();
    EXPECT_TRUE(store.has_value()) << (store ? "" : store.error().message);
    return std::move(*store);
}

[[nodiscard]] LocalFile file_at(std::string path, std::string hash = "a") {
    LocalFile file;
    file.relative_path = path;
    file.normalized_path = path;
    file.content_hash = std::move(hash);
    file.size_bytes = 10;
    file.modified_unix_ns = 1700000000000000000;
    return file;
}

[[nodiscard]] NewOperation upload_of(std::string path, std::string hash = "a") {
    NewOperation operation;
    operation.operation_id = "op-" + path + "-" + hash;
    operation.type = OperationType::Upload;
    operation.sync_root_id = "root";
    operation.relative_path = std::move(path);
    operation.content_hash = std::move(hash);
    return operation;
}

/// A temporary directory that cleans itself up, for the on-disk tests.
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        path_ = std::filesystem::temp_directory_path() /
                ("syncbox-store-test-" +
                 std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        std::filesystem::create_directories(path_);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace

// --- opening --------------------------------------------------------------

TEST(LocalStore, CreatesTheFileAndItsParentDirectory) {
    TemporaryDirectory temporary;
    const auto path = temporary.path() / "nested" / "deeper" / "state.db";

    auto store = LocalStore::open(path);
    ASSERT_TRUE(store.has_value()) << (store ? "" : store.error().message);
    EXPECT_TRUE(std::filesystem::exists(path));

    auto version = store->schema_version();
    ASSERT_TRUE(version.has_value());
    EXPECT_EQ(*version, 1);
}

TEST(LocalStore, ReopeningKeepsWhatWasWritten) {
    TemporaryDirectory temporary;
    const auto path = temporary.path() / "state.db";

    {
        auto store = LocalStore::open(path);
        ASSERT_TRUE(store.has_value());
        ASSERT_TRUE(store->put_file(file_at("notes.txt", "deadbeef")).has_value());
        ASSERT_TRUE(store->enqueue(upload_of("notes.txt", "deadbeef")).has_value());
        ASSERT_TRUE(store->set_cursor("root", 42).has_value());
    }

    auto reopened = LocalStore::open(path);
    ASSERT_TRUE(reopened.has_value()) << (reopened ? "" : reopened.error().message);

    auto file = reopened->find_file("notes.txt");
    ASSERT_TRUE(file.has_value());
    ASSERT_TRUE(file->has_value());
    EXPECT_EQ((*file)->content_hash, "deadbeef");

    auto cursor = reopened->cursor("root");
    ASSERT_TRUE(cursor.has_value());
    EXPECT_EQ(*cursor, 42);

    auto queued = reopened->next_operation();
    ASSERT_TRUE(queued.has_value());
    ASSERT_TRUE(queued->has_value());
    EXPECT_EQ((*queued)->relative_path, "notes.txt");
}

// --- local_files ----------------------------------------------------------

TEST(LocalStore, AnUnknownFileIsAbsentRatherThanAnError) {
    auto store = make_store();
    auto found = store.find_file("nothing.txt");
    ASSERT_TRUE(found.has_value());
    EXPECT_FALSE(found->has_value());
}

TEST(LocalStore, PuttingTheSamePathTwiceUpdatesIt) {
    auto store = make_store();
    ASSERT_TRUE(store.put_file(file_at("a.txt", "one")).has_value());
    ASSERT_TRUE(store.put_file(file_at("a.txt", "two")).has_value());

    auto all = store.all_files();
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ(all->size(), 1u);
    EXPECT_EQ(all->front().content_hash, "two");
}

TEST(LocalStore, FilesComeBackInNormalizedPathOrder) {
    auto store = make_store();
    ASSERT_TRUE(store.put_file(file_at("c.txt")).has_value());
    ASSERT_TRUE(store.put_file(file_at("a.txt")).has_value());
    ASSERT_TRUE(store.put_file(file_at("b.txt")).has_value());

    auto all = store.all_files();
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ(all->size(), 3u);
    EXPECT_EQ((*all)[0].normalized_path, "a.txt");
    EXPECT_EQ((*all)[1].normalized_path, "b.txt");
    EXPECT_EQ((*all)[2].normalized_path, "c.txt");
}

TEST(LocalStore, MovingAFileKeepsItsRemoteIdentity) {
    auto store = make_store();
    auto file = file_at("old.txt");
    file.remote_file_id = "file-1";
    file.remote_version_id = "version-1";
    ASSERT_TRUE(store.put_file(file).has_value());

    ASSERT_TRUE(store.move_file("old.txt", "new.txt", "new.txt").has_value());

    auto gone = store.find_file("old.txt");
    ASSERT_TRUE(gone.has_value());
    EXPECT_FALSE(gone->has_value());

    auto moved = store.find_file("new.txt");
    ASSERT_TRUE(moved.has_value());
    ASSERT_TRUE(moved->has_value());
    EXPECT_EQ((*moved)->relative_path, "new.txt");
    EXPECT_EQ((*moved)->remote_file_id, "file-1");
    EXPECT_EQ((*moved)->remote_version_id, "version-1");
}

TEST(LocalStore, MovingOntoAnOccupiedPathIsRefused) {
    auto store = make_store();
    ASSERT_TRUE(store.put_file(file_at("a.txt")).has_value());
    ASSERT_TRUE(store.put_file(file_at("b.txt")).has_value());

    auto moved = store.move_file("a.txt", "b.txt", "b.txt");
    ASSERT_FALSE(moved.has_value());
    EXPECT_EQ(moved.error().kind, StoreErrorKind::Conflict);

    // Nothing was lost by the refusal.
    auto all = store.all_files();
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->size(), 2u);
}

TEST(LocalStore, AChangeOfCaseAloneIsNotACollisionWithItself) {
    // "Notes.txt" and "notes.txt" share a normalized path (ADR-005), so the
    // occupancy check must not see the row it is about to update.
    auto store = make_store();
    auto file = file_at("notes.txt");
    ASSERT_TRUE(store.put_file(file).has_value());

    ASSERT_TRUE(store.move_file("notes.txt", "Notes.txt", "notes.txt").has_value());

    auto found = store.find_file("notes.txt");
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->has_value());
    EXPECT_EQ((*found)->relative_path, "Notes.txt");
}

// --- the queue ------------------------------------------------------------

TEST(LocalStore, QueueingTheSameOperationTwiceDoesNotDuplicateIt) {
    auto store = make_store();
    auto first = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(first.has_value());
    auto second = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(second.has_value());

    EXPECT_EQ(*first, *second) << "the same logical operation was queued twice";

    auto all = store.operations();
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->size(), 1u);
}

TEST(LocalStore, OperationsRunInTheOrderTheyWereQueued) {
    auto store = make_store();
    ASSERT_TRUE(store.enqueue(upload_of("first.txt")).has_value());
    ASSERT_TRUE(store.enqueue(upload_of("second.txt")).has_value());

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ((*next)->relative_path, "first.txt");
}

TEST(LocalStore, AnInProgressOperationIsNotHandedOutAgain) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::InProgress).has_value());

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    EXPECT_FALSE(next->has_value()) << "the same work was handed out twice";
}

TEST(LocalStore, StartingAnOperationCountsAnAttempt) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());

    ASSERT_TRUE(store.set_operation_state(*id, OperationState::InProgress).has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::Retryable, "no route")
                    .has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::InProgress).has_value());

    auto found = store.find_operation(upload_of("a.txt").operation_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->has_value());
    EXPECT_EQ((*found)->attempts, 2);
}

TEST(LocalStore, AFailureRecordsItsReason) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(
        store.set_operation_state(*id, OperationState::Failed, "the path was rejected")
            .has_value());

    auto failed = store.operations(OperationState::Failed);
    ASSERT_TRUE(failed.has_value());
    ASSERT_EQ(failed->size(), 1u);
    ASSERT_TRUE(failed->front().last_error.has_value());
    EXPECT_EQ(*failed->front().last_error, "the path was rejected");
}

TEST(LocalStore, RetryableWorkIsHandedOutAgain) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::Retryable, "timeout")
                    .has_value());

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ((*next)->id, *id);
}

TEST(LocalStore, FailedWorkIsNotHandedOutAgain) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::Failed, "rejected").has_value());

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    EXPECT_FALSE(next->has_value());
}

TEST(LocalStore, WorkInterruptedByACrashBecomesRetryable) {
    // The case the whole table exists for: the process died mid-upload.
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::InProgress).has_value());

    auto requeued = store.requeue_interrupted();
    ASSERT_TRUE(requeued.has_value());
    EXPECT_EQ(*requeued, 1);

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ((*next)->state, OperationState::Retryable);
}

TEST(LocalStore, CompletedWorkIsNotResurrectedByRecovery) {
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::Completed).has_value());

    auto requeued = store.requeue_interrupted();
    ASSERT_TRUE(requeued.has_value());
    EXPECT_EQ(*requeued, 0);
}

TEST(LocalStore, QueueingAfterCompletionStartsTheWorkAgain) {
    // The same file edited back to a content it had before produces the
    // same operation id. It is new work, not a replay.
    auto store = make_store();
    auto id = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(id.has_value());
    ASSERT_TRUE(store.set_operation_state(*id, OperationState::Completed).has_value());

    auto again = store.enqueue(upload_of("a.txt"));
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(*again, *id);

    auto next = store.next_operation();
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ((*next)->state, OperationState::Pending);
}

TEST(LocalStore, PruningKeepsTheNewestCompletedWorkAndNothingElse) {
    auto store = make_store();
    for (int i = 0; i < 5; ++i) {
        auto id = store.enqueue(upload_of("f" + std::to_string(i) + ".txt"));
        ASSERT_TRUE(id.has_value());
        ASSERT_TRUE(store.set_operation_state(*id, OperationState::Completed).has_value());
    }
    auto pending = store.enqueue(upload_of("live.txt"));
    ASSERT_TRUE(pending.has_value());

    auto removed = store.prune_completed(2);
    ASSERT_TRUE(removed.has_value());
    EXPECT_EQ(*removed, 3);

    auto all = store.operations();
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->size(), 3u) << "pruning touched work that was not completed";

    auto still_queued = store.next_operation();
    ASSERT_TRUE(still_queued.has_value());
    ASSERT_TRUE(still_queued->has_value());
    EXPECT_EQ((*still_queued)->relative_path, "live.txt");
}

// --- cursors and transfers ------------------------------------------------

TEST(LocalStore, AnUnreadRootHasCursorZero) {
    auto store = make_store();
    auto cursor = store.cursor("never-read");
    ASSERT_TRUE(cursor.has_value());
    EXPECT_EQ(*cursor, 0);
}

TEST(LocalStore, ACursorNeverMovesBackwards) {
    auto store = make_store();
    ASSERT_TRUE(store.set_cursor("root", 10).has_value());
    ASSERT_TRUE(store.set_cursor("root", 3).has_value());

    auto cursor = store.cursor("root");
    ASSERT_TRUE(cursor.has_value());
    EXPECT_EQ(*cursor, 10) << "a late write rewound the cursor and would replay changes";
}

TEST(LocalStore, EachRootKeepsItsOwnCursor) {
    auto store = make_store();
    ASSERT_TRUE(store.set_cursor("a", 5).has_value());
    ASSERT_TRUE(store.set_cursor("b", 9).has_value());

    EXPECT_EQ(*store.cursor("a"), 5);
    EXPECT_EQ(*store.cursor("b"), 9);
}

TEST(LocalStore, ATransferCanBeRecordedUpdatedAndCleared) {
    auto store = make_store();
    TransferState transfer;
    transfer.operation_id = "op-1";
    transfer.session_id = "session-1";
    transfer.content_hash = "abc";
    transfer.size_bytes = 1024;
    transfer.chunk_size = 256;
    transfer.chunks_total = 4;
    transfer.chunks_done = 1;
    {
        auto stored = store.put_transfer(transfer);
        ASSERT_TRUE(stored.has_value()) << stored.error().message;
    }

    transfer.chunks_done = 3;
    ASSERT_TRUE(store.put_transfer(transfer).has_value());

    auto found = store.find_transfer("op-1");
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->has_value());
    EXPECT_EQ((*found)->chunks_done, 3);
    EXPECT_EQ((*found)->session_id, "session-1");

    ASSERT_TRUE(store.clear_transfer("op-1").has_value());
    auto gone = store.find_transfer("op-1");
    ASSERT_TRUE(gone.has_value());
    EXPECT_FALSE(gone->has_value());
}

// --- config ---------------------------------------------------------------

TEST(LocalStore, ConfigRoundTripsAndOverwrites) {
    auto store = make_store();
    ASSERT_TRUE(store.set_config("local_root", "D:/work").has_value());
    ASSERT_TRUE(store.set_config("local_root", "D:/other").has_value());

    auto value = store.config("local_root");
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ(**value, "D:/other");
}

TEST(LocalStore, AnUnsetConfigKeyIsAbsent) {
    auto store = make_store();
    auto value = store.config("nothing");
    ASSERT_TRUE(value.has_value());
    EXPECT_FALSE(value->has_value());
}

// --- transactions ---------------------------------------------------------

TEST(LocalStore, AFailedTransactionLeavesNothingBehind) {
    auto store = make_store();
    auto result = store.in_transaction([&]() -> Expected<void, StoreError> {
        if (auto queued = store.enqueue(upload_of("a.txt")); !queued) {
            return syncbox::Unexpected(queued.error());
        }
        return syncbox::Unexpected(StoreError{StoreErrorKind::Query, "deliberate"});
    });

    ASSERT_FALSE(result.has_value());

    auto all = store.operations();
    ASSERT_TRUE(all.has_value());
    EXPECT_TRUE(all->empty()) << "a rolled-back transaction left work in the queue";
}

TEST(LocalStore, ASuccessfulTransactionCommitsEverythingInIt) {
    auto store = make_store();
    auto result = store.in_transaction([&]() -> Expected<void, StoreError> {
        if (auto queued = store.enqueue(upload_of("a.txt")); !queued) {
            return syncbox::Unexpected(queued.error());
        }
        if (auto queued = store.enqueue(upload_of("b.txt")); !queued) {
            return syncbox::Unexpected(queued.error());
        }
        return {};
    });

    ASSERT_TRUE(result.has_value());
    auto all = store.operations();
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->size(), 2u);
}

}  // namespace syncbox::state
