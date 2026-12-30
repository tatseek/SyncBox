/// @file
/// What happens when the world misbehaves (spec 18.3).
///
/// The scenarios here are the ones the specification names that no other
/// suite covers: a device working while the server is unreachable, the
/// server disappearing in the middle of an upload, and local input/output
/// that fails. Each asserts two things -- that nothing is lost, and that the
/// engine keeps working afterwards. A client that survives an error but
/// never retries has not recovered.

#include <chrono>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "syncbox/net/retry.hpp"
#include "system_fixture.hpp"

namespace syncbox::testing {
namespace {

/// Compressible content would be indistinguishable from a short file once
/// something along the way decided to be clever, so the payload is varied.
std::string payload_of(std::size_t bytes) {
    std::string out;
    out.reserve(bytes);
    for (std::size_t i = 0; i < bytes; ++i) {
        out.push_back(static_cast<char>((i * 31u + (i >> 8u)) & 0xFFu));
    }
    return out;
}

class RecoveryTest : public SystemTest {
protected:
    void SetUp() override {
        SystemTest::SetUp();
        if (::testing::Test::IsSkipped()) return;
        create_account();
    }

    [[nodiscard]] int count_chunks() {
        auto lease = pool_->acquire();
        if (!lease) return -1;
        pqxx::nontransaction transaction{**lease};
        return transaction.query_value<int>("SELECT count(*) FROM upload_chunks");
    }

    [[nodiscard]] int count_sessions(const std::string& relative_path) {
        auto lease = pool_->acquire();
        if (!lease) return -1;
        pqxx::nontransaction transaction{**lease};
        return transaction.query_value<int>(
            "SELECT count(*) FROM upload_sessions WHERE relative_path = " +
            transaction.quote(relative_path));
    }

    /// Blocks until the server has taken at least @p wanted chunks. Polling
    /// the database rather than sleeping a fixed time: the point is to stop
    /// the server once an upload is genuinely in progress, and a sleep would
    /// make that a coin toss on a loaded machine.
    [[nodiscard]] bool wait_for_chunks(int wanted, std::chrono::milliseconds limit) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < deadline) {
            if (count_chunks() >= wanted) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        return false;
    }
};

// --- the server is unreachable ---------------------------------------------

TEST_F(RecoveryTest, EditsMadeWhileTheServerIsDownConvergeWhenItReturns) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    alpha.write("before.txt", "written while connected");
    alpha.sync();
    beta.sync();
    ASSERT_TRUE(beta.has("before.txt"));

    stop_server();

    // Three edits with nowhere to go.
    alpha.write("offline-one.txt", "written in the dark");
    alpha.write("offline-two.txt", "also written in the dark");
    alpha.write("before.txt", "edited in the dark");

    auto attempted = alpha.try_sync();
    ASSERT_FALSE(attempted.has_value()) << "a pass against a stopped server should not succeed";
    EXPECT_EQ(attempted.error().kind, sync::EngineFailure::Transport);

    start_server();

    alpha.settle();
    beta.settle();

    EXPECT_EQ(beta.read("offline-one.txt"), "written in the dark");
    EXPECT_EQ(beta.read("offline-two.txt"), "also written in the dark");
    EXPECT_EQ(beta.read("before.txt"), "edited in the dark");
}

TEST_F(RecoveryTest, AFailedPassLeavesTheWorkQueuedRatherThanDroppingIt) {
    auto& alpha = join("alpha");

    stop_server();
    alpha.write("queued.txt", "this must not be forgotten");
    EXPECT_FALSE(alpha.try_sync().has_value());

    // The second attempt, still offline, must not decide the work is done.
    EXPECT_FALSE(alpha.try_sync().has_value());

    start_server();
    const auto recovered = alpha.settle();
    EXPECT_EQ(recovered.failed, 0u);

    auto& beta = join("beta");
    beta.settle();
    EXPECT_EQ(beta.read("queued.txt"), "this must not be forgotten");
}

// --- the server goes away mid-upload ---------------------------------------

/// The scenario specification 18.3 calls "restart the server during an
/// upload and verify recovery".
///
/// This test is also what found that the client had no working timeout at
/// all: `beast::basic_stream`'s timeouts apply to asynchronous operations
/// only, and every read and write here is synchronous, so
/// `request_timeout` was a timer nothing consulted. Stopping an in-process
/// server leaves the connection half-open -- the socket is released when the
/// process exits, which in a test it does not -- and the client waited on it
/// indefinitely. It now waits for SO_RCVTIMEO, which is why the bound below
/// is an assertion rather than a hope.
TEST_F(RecoveryTest, TheServerRestartingMidUploadResumesRatherThanStartingOver) {
    // Short, because this test deliberately kills the server under an
    // in-flight request and then waits for the client to notice.
    device_request_timeout_ = std::chrono::seconds{3};

    auto& alpha = join("alpha");
    auto& beta = join("beta");

    // 8 MiB against a 4 KiB chunk size is 2048 chunks. Sized so that the
    // upload is still running when the server is taken away: with a smaller
    // file the whole transfer finishes first on an idle machine, and the
    // test passes while interrupting nothing.
    constexpr int kChunkSize = 4096;
    constexpr std::size_t kSize = 8u * 1024u * 1024u;
    constexpr int kTotalChunks = static_cast<int>(kSize / kChunkSize);

    const std::string payload = payload_of(kSize);
    alpha.write("large.bin", payload);

    // The pass runs on its own thread with a deadline. A client whose server
    // disappears must give up within a bounded time; hanging here would stop
    // the whole suite and tell us nothing, so the wait is an assertion.
    Expected<sync::PassStats, sync::EngineError> outcome{sync::PassStats{}};
    std::thread uploading{[&alpha, &outcome] { outcome = alpha.try_sync(); }};

    const bool reached = wait_for_chunks(kTotalChunks / 8, std::chrono::seconds{60});
    const int chunks_before = count_chunks();
    const auto cut_off = std::chrono::steady_clock::now();
    stop_server();
    uploading.join();
    const auto gave_up_after = std::chrono::steady_clock::now() - cut_off;

    ASSERT_TRUE(reached) << "the upload never got far enough to interrupt";
    ASSERT_LT(chunks_before, kTotalChunks)
        << "the upload finished before it could be interrupted; nothing was tested";
    EXPECT_FALSE(outcome.has_value()) << "a pass cut off mid-upload should report failure";

    // The budget the client was given, not a round number: one request may
    // take request_timeout, and the policy allows four attempts. Anything
    // beyond that means a wait nobody configured.
    const auto budget = device_request_timeout_ * (net::RetryPolicy{}.max_attempts + 1);
    EXPECT_LT(gave_up_after, budget)
        << "the client waited "
        << std::chrono::duration_cast<std::chrono::seconds>(gave_up_after).count()
        << "s to notice the server had gone, against a budget of " << budget.count() << "s";

    start_server();
    alpha.settle();
    beta.settle();

    EXPECT_EQ(beta.read("large.bin"), payload);

    // One session, not two. The client replays the same idempotency key --
    // derived from the root, the path and the content hash -- so the server
    // hands back the session it already has, with the chunks it already took.
    EXPECT_EQ(count_sessions("large.bin"), 1)
        << "a second session means the upload started over instead of resuming";
}

// --- local input/output fails ----------------------------------------------

#ifdef _WIN32
TEST_F(RecoveryTest, AFileLockedByAnotherProcessIsReportedAndTheRestStillSyncs) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    alpha.write("locked.txt", "held open by someone else");
    alpha.write("free.txt", "nothing is holding this");

    // Exactly what an editor or a virus scanner does: opens the file with no
    // sharing. std::filesystem::permissions cannot express this on Windows --
    // it only toggles the read-only attribute, which does not block a read.
    const auto locked_path = alpha.at("locked.txt");
    HANDLE handle = ::CreateFileW(locked_path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE) << "could not lock the fixture file";

    auto blocked = alpha.try_sync();
    ASSERT_TRUE(blocked.has_value()) << "one unreadable file must not fail the whole pass";
    EXPECT_GE(blocked->failed, 1u) << "the locked file should be reported as a failure";

    ::CloseHandle(handle);

    alpha.settle();
    beta.settle();

    // Both arrive: the one that was never blocked, and the one that was.
    EXPECT_EQ(beta.read("free.txt"), "nothing is holding this");
    EXPECT_EQ(beta.read("locked.txt"), "held open by someone else");
}
#endif

TEST_F(RecoveryTest, ADownloadBlockedByTheLocalTreeDoesNotLoseTheServerCopy) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    alpha.write("report.txt", "the server's copy");
    alpha.sync();

    // A directory standing exactly where the file has to be written. This is
    // the shape of every local-write failure the engine can meet -- no space,
    // no permission, something already there -- without needing a full disk.
    std::filesystem::create_directories(beta.at("report.txt"));

    auto blocked = beta.try_sync();
    if (blocked.has_value()) {
        EXPECT_GE(blocked->failed + blocked->remote_skipped, 1u)
            << "the blocked download should be reported, not counted as applied";
    }

    // Nothing was lost: the server still has it, and once the obstruction is
    // gone the next pass brings it down.
    std::filesystem::remove(beta.at("report.txt"));
    beta.settle();

    EXPECT_TRUE(std::filesystem::is_regular_file(beta.at("report.txt")));
    EXPECT_EQ(beta.read("report.txt"), "the server's copy");
}

}  // namespace
}  // namespace syncbox::testing
