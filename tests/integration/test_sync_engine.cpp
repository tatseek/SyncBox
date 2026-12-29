/// @file
/// Two devices synchronizing through a real server (spec 13, 17).
///
/// Each test runs two engines over two local directories and one sync root,
/// and asserts on what ends up on disk. That is the only level at which the
/// claim "the two directories agree" can actually be checked: every layer
/// below can be correct while the composition still loses a file.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "db_fixture.hpp"
#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/sync_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/state/local_store.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/sync/engine.hpp"
#include "syncbox/sync/sync_service.hpp"
#include "syncbox/transfer/upload_service.hpp"

namespace syncbox::testing {
namespace {

/// One simulated device: its own directory, its own state database, its own
/// HTTP client and engine.
struct Device {
    std::filesystem::path root;
    std::unique_ptr<state::LocalStore> store;
    std::unique_ptr<net::HttpClient> client;
    std::unique_ptr<sync::Engine> engine;

    [[nodiscard]] std::filesystem::path at(const std::string& relative) const {
        return root / std::filesystem::path{relative};
    }

    void write(const std::string& relative, const std::string& content) const {
        const auto path = at(relative);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    [[nodiscard]] std::string read(const std::string& relative) const {
        std::ifstream in{at(relative), std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    }

    [[nodiscard]] bool has(const std::string& relative) const {
        return std::filesystem::exists(at(relative));
    }

    /// Not [[nodiscard]]: many tests sync only to move the world forward
    /// and assert on the files afterwards.
    sync::PassStats sync() const {
        auto pass = engine->run_once();
        EXPECT_TRUE(pass.has_value())
            << (pass ? std::string{}
                     : std::string{to_string(pass.error().kind)} + ": " + pass.error().message);
        return pass ? *pass : sync::PassStats{};
    }
};

class SyncEngineTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        if (::testing::Test::IsSkipped()) return;

        work_ = std::filesystem::temp_directory_path() / ("syncbox-engine-" + generate_uuid());
        std::filesystem::create_directories(work_);

        auto opened = storage::BlobStore::open(work_ / "storage");
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        store_ = std::make_shared<storage::BlobStore>(std::move(*opened));

        auth::AuthConfig auth_config;
        auth_config.jwt_secret = std::string(48, 'e');
        auth_ = std::make_shared<auth::AuthService>(pool_, auth_config);

        transfer::TransferConfig transfer_config;
        transfer_config.chunk_size = 4096;
        uploads_ = std::make_shared<transfer::UploadService>(pool_, store_, transfer_config);
        sync_ = std::make_shared<sync::SyncService>(pool_);

        auto router = std::make_shared<http::Router>();
        routes::register_auth_routes(*router, auth_);
        routes::register_sync_root_routes(*router, auth_, pool_);
        routes::register_transfer_routes(*router, auth_, uploads_);
        routes::register_sync_routes(*router, auth_, sync_);

        http::ServerConfig server_config;
        server_config.port = 0;
        server_config.threads = 2;
        server_config.shutdown_grace = std::chrono::seconds{2};
        server_ = std::make_unique<http::HttpServer>(server_config, router);
        auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();

        // One client purely for setting the account up, so a test that
        // breaks the engine does not also break its own fixture.
        net::ClientConfig admin_config;
        admin_config.port = server_->local_port();
        admin_ = std::make_unique<net::HttpClient>(admin_config);

        token_a_ = register_account("engine@example.com", "laptop");
        root_id_ = create_root();
        token_b_ = login("engine@example.com", "desktop");

        alice_ = make_device("alice", token_a_, "laptop");
        bob_ = make_device("bob", token_b_, "desktop");
    }

    void TearDown() override {
        alice_.engine.reset();
        bob_.engine.reset();
        alice_.store.reset();
        bob_.store.reset();
        alice_.client.reset();
        bob_.client.reset();
        admin_.reset();
        if (server_) server_->stop();
        server_.reset();
        sync_.reset();
        uploads_.reset();
        auth_.reset();
        store_.reset();

        std::error_code ignored;
        std::filesystem::remove_all(work_, ignored);
        DatabaseTest::TearDown();
    }

    std::string register_account(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "windows"}};
        auto response = admin_->post_json("/api/v1/auth/register", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << response->body;
        return (*response->json())["access_token"].get<std::string>();
    }

    std::string login(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "linux"}};
        auto response = admin_->post_json("/api/v1/auth/login", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return (*response->json())["access_token"].get<std::string>();
    }

    std::string create_root() {
        syncbox::HeaderMap headers;
        headers["Authorization"] = "Bearer " + token_a_;
        auto response = admin_->post_json("/api/v1/sync-roots", nlohmann::json{{"name", "docs"}},
                                          generate_uuid(), headers);
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << response->body;
        return (*response->json())["id"].get<std::string>();
    }

    Device make_device(const std::string& name, const std::string& token,
                       const std::string& label) {
        Device device;
        device.root = work_ / name;
        std::filesystem::create_directories(device.root);

        auto opened = state::LocalStore::open(device.root / ".syncbox" / "state.db");
        EXPECT_TRUE(opened.has_value()) << (opened ? "" : opened.error().message);
        device.store = std::make_unique<state::LocalStore>(std::move(*opened));

        net::ClientConfig config;
        config.port = server_->local_port();
        config.request_timeout = std::chrono::seconds{30};
        device.client = std::make_unique<net::HttpClient>(config);

        sync::EngineConfig engine_config;
        engine_config.root = device.root;
        engine_config.sync_root_id = root_id_;
        engine_config.access_token = token;
        engine_config.device_label = label;
        device.engine =
            std::make_unique<sync::Engine>(engine_config, *device.store, *device.client);
        EXPECT_TRUE(device.engine->prepare().has_value());
        return device;
    }

    std::filesystem::path work_;
    std::shared_ptr<storage::BlobStore> store_;
    std::shared_ptr<auth::AuthService> auth_;
    std::shared_ptr<transfer::UploadService> uploads_;
    std::shared_ptr<sync::SyncService> sync_;
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<net::HttpClient> admin_;
    std::string token_a_;
    std::string token_b_;
    std::string root_id_;
    Device alice_;
    Device bob_;
};

}  // namespace

// --- the basic round trip -------------------------------------------------

TEST_F(SyncEngineTest, AFileWrittenOnOneDeviceAppearsOnTheOther) {
    alice_.write("notes.txt", "hello from alice");

    const auto pushed = alice_.sync();
    EXPECT_EQ(pushed.uploaded, 1u);

    const auto pulled = bob_.sync();
    EXPECT_EQ(pulled.downloaded, 1u);

    ASSERT_TRUE(bob_.has("notes.txt"));
    EXPECT_EQ(bob_.read("notes.txt"), "hello from alice");
}

TEST_F(SyncEngineTest, NestedDirectoriesAreCreatedOnTheReceivingSide) {
    alice_.write("a/b/c/deep.txt", "down here");
    alice_.sync();
    bob_.sync();

    ASSERT_TRUE(bob_.has("a/b/c/deep.txt"));
    EXPECT_EQ(bob_.read("a/b/c/deep.txt"), "down here");
}

TEST_F(SyncEngineTest, APassWithNothingToDoDoesNothing) {
    alice_.write("notes.txt", "content");
    alice_.sync();
    bob_.sync();

    // The first pass after an upload still reads that upload's own event
    // back off the feed; it is the pass after that which must be silent.
    const auto settling = alice_.sync();
    EXPECT_EQ(settling.uploaded, 0u);
    EXPECT_EQ(settling.downloaded, 0u) << "a device re-downloaded its own upload";

    const auto quiet = alice_.sync();
    EXPECT_TRUE(quiet.idle()) << "an idle pass still found work: " << quiet.queued << " queued, "
                              << quiet.events_received << " events";
}

TEST_F(SyncEngineTest, ADeviceDoesNotDownloadItsOwnUpload) {
    alice_.write("notes.txt", "mine");
    alice_.sync();

    // The change feed replays Alice's own event back to her. Acting on it
    // would re-download a file she already has, every pass, forever.
    const auto second = alice_.sync();
    EXPECT_EQ(second.downloaded, 0u);
    EXPECT_GE(second.remote_skipped + second.events_received, 0u);
    EXPECT_EQ(alice_.read("notes.txt"), "mine");
}

TEST_F(SyncEngineTest, SeveralFilesInOnePass) {
    for (int i = 0; i < 5; ++i) {
        alice_.write("f" + std::to_string(i) + ".txt", "content " + std::to_string(i));
    }

    const auto pushed = alice_.sync();
    EXPECT_EQ(pushed.uploaded, 5u);

    const auto pulled = bob_.sync();
    EXPECT_EQ(pulled.downloaded, 5u);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(bob_.read("f" + std::to_string(i) + ".txt"), "content " + std::to_string(i));
    }
}

// --- updates --------------------------------------------------------------

TEST_F(SyncEngineTest, AnEditPropagates) {
    alice_.write("notes.txt", "first");
    alice_.sync();
    bob_.sync();

    alice_.write("notes.txt", "second");
    const auto pushed = alice_.sync();
    EXPECT_EQ(pushed.uploaded, 1u);

    bob_.sync();
    EXPECT_EQ(bob_.read("notes.txt"), "second");
}

TEST_F(SyncEngineTest, AnEditIsCommittedAgainstTheVersionItWasBasedOn) {
    // Not an assertion about speed: an upload that forgets its base is
    // accepted blindly and silently overwrites a concurrent change.
    alice_.write("notes.txt", "first");
    alice_.sync();
    bob_.sync();

    alice_.write("notes.txt", "second");
    alice_.sync();
    bob_.sync();
    EXPECT_EQ(bob_.read("notes.txt"), "second");

    // Bob now edits from the version he actually holds, which is current.
    bob_.write("notes.txt", "third");
    const auto pushed = bob_.sync();
    EXPECT_EQ(pushed.uploaded, 1u);
    EXPECT_EQ(pushed.conflicts, 0u) << "an edit from the current version conflicted";

    alice_.sync();
    EXPECT_EQ(alice_.read("notes.txt"), "third");
}

TEST_F(SyncEngineTest, ChangesTravelInBothDirectionsInOnePass) {
    alice_.write("from-alice.txt", "a");
    bob_.write("from-bob.txt", "b");

    alice_.sync();
    bob_.sync();    // uploads bob's, downloads alice's
    alice_.sync();  // downloads bob's

    EXPECT_EQ(alice_.read("from-bob.txt"), "b");
    EXPECT_EQ(bob_.read("from-alice.txt"), "a");
}

// --- deletes --------------------------------------------------------------

TEST_F(SyncEngineTest, ADeleteOnOneDeviceRemovesTheFileOnTheOther) {
    alice_.write("gone.txt", "temporary");
    alice_.sync();
    bob_.sync();
    ASSERT_TRUE(bob_.has("gone.txt"));

    std::filesystem::remove(alice_.at("gone.txt"));
    const auto pushed = alice_.sync();
    EXPECT_EQ(pushed.remote_deleted, 1u);

    const auto pulled = bob_.sync();
    EXPECT_EQ(pulled.locally_removed, 1u);
    EXPECT_FALSE(bob_.has("gone.txt"));
}

TEST_F(SyncEngineTest, ADeleteDoesNotTakeALocalEditWithIt) {
    // Bob is mid-edit when Alice deletes. Removing his file here would
    // destroy work that no version of it has ever recorded.
    alice_.write("contested.txt", "shared");
    alice_.sync();
    bob_.sync();

    std::filesystem::remove(alice_.at("contested.txt"));
    alice_.sync();

    bob_.write("contested.txt", "bob was still working on this");
    const auto pulled = bob_.sync();

    EXPECT_EQ(pulled.locally_removed, 0u);
    ASSERT_TRUE(bob_.has("contested.txt"));
    EXPECT_EQ(bob_.read("contested.txt"), "bob was still working on this");
}

TEST_F(SyncEngineTest, DeletingAFileThatNeverReachedTheServerIsLocalOnly) {
    alice_.write("ephemeral.txt", "created and removed before a pass");
    std::filesystem::remove(alice_.at("ephemeral.txt"));

    const auto pass = alice_.sync();
    EXPECT_EQ(pass.uploaded, 0u);
    EXPECT_EQ(pass.remote_deleted, 0u);
    EXPECT_EQ(pass.failed, 0u);
}

// --- renames --------------------------------------------------------------

TEST_F(SyncEngineTest, ARenameIsSentAsAMoveAndNotAReupload) {
    alice_.write("old.txt", "unchanged content");
    alice_.sync();
    bob_.sync();

    std::filesystem::rename(alice_.at("old.txt"), alice_.at("new.txt"));
    const auto pushed = alice_.sync();

    EXPECT_EQ(pushed.remote_renamed, 1u);
    EXPECT_EQ(pushed.uploaded, 0u) << "a move re-uploaded the whole file";

    const auto pulled = bob_.sync();
    EXPECT_EQ(pulled.locally_renamed, 1u);
    EXPECT_FALSE(bob_.has("old.txt"));
    ASSERT_TRUE(bob_.has("new.txt"));
    EXPECT_EQ(bob_.read("new.txt"), "unchanged content");
}

TEST_F(SyncEngineTest, TwoRenamesInARowBothSucceed) {
    // The second needs the generation the first produced; a client that
    // does not record it sends a stale value and is refused.
    alice_.write("one.txt", "content");
    alice_.sync();

    std::filesystem::rename(alice_.at("one.txt"), alice_.at("two.txt"));
    ASSERT_EQ(alice_.sync().remote_renamed, 1u);

    std::filesystem::rename(alice_.at("two.txt"), alice_.at("three.txt"));
    const auto second = alice_.sync();
    EXPECT_EQ(second.remote_renamed, 1u);
    EXPECT_EQ(second.failed, 0u);

    bob_.sync();
    EXPECT_TRUE(bob_.has("three.txt"));
    EXPECT_FALSE(bob_.has("two.txt"));
}

TEST_F(SyncEngineTest, AMoveIntoASubdirectoryIsStillARename) {
    alice_.write("top.txt", "content");
    alice_.sync();

    std::filesystem::create_directories(alice_.at("sub"));
    std::filesystem::rename(alice_.at("top.txt"), alice_.at("sub/top.txt"));

    const auto pushed = alice_.sync();
    EXPECT_EQ(pushed.remote_renamed, 1u);

    bob_.sync();
    EXPECT_TRUE(bob_.has("sub/top.txt"));
}

// --- conflicts ------------------------------------------------------------

TEST_F(SyncEngineTest, ConcurrentEditsKeepBothSides) {
    alice_.write("shared.txt", "the original");
    alice_.sync();
    bob_.sync();

    // Both edit from the same version, neither having seen the other.
    alice_.write("shared.txt", "alice's version");
    bob_.write("shared.txt", "bob's version");

    ASSERT_EQ(alice_.sync().uploaded, 1u);

    const auto loser = bob_.sync();
    EXPECT_EQ(loser.conflicts, 1u) << "the losing edit was not preserved";

    // Alice's edit holds the path; Bob's survives beside it.
    alice_.sync();
    EXPECT_EQ(alice_.read("shared.txt"), "alice's version");

    bool found_copy = false;
    for (const auto& entry : std::filesystem::recursive_directory_iterator{alice_.root}) {
        if (!entry.is_regular_file()) continue;
        const auto name = entry.path().filename().string();
        if (name.find("conflict") == std::string::npos) continue;
        found_copy = true;
        std::ifstream in{entry.path(), std::ios::binary};
        const std::string content{std::istreambuf_iterator<char>{in},
                                  std::istreambuf_iterator<char>{}};
        EXPECT_EQ(content, "bob's version");
    }
    EXPECT_TRUE(found_copy) << "no conflict copy reached the other device";
}

TEST_F(SyncEngineTest, AConflictDoesNotWedgeTheQueue) {
    alice_.write("shared.txt", "the original");
    alice_.sync();
    bob_.sync();

    alice_.write("shared.txt", "alice's version");
    bob_.write("shared.txt", "bob's version");
    alice_.sync();
    ASSERT_EQ(bob_.sync().conflicts, 1u);

    // Everything queued behind the conflict must still go through.
    bob_.write("unrelated.txt", "nothing to do with it");
    const auto after = bob_.sync();
    EXPECT_EQ(after.failed, 0u);
    EXPECT_GE(after.uploaded, 1u);

    alice_.sync();
    EXPECT_TRUE(alice_.has("unrelated.txt"));
}

// --- durability -----------------------------------------------------------

TEST_F(SyncEngineTest, StateSurvivesRestartingTheEngine) {
    alice_.write("notes.txt", "content");
    alice_.sync();
    bob_.sync();

    // A new engine over the same directory and database: a restart.
    auto reopened = make_device("bob", token_b_, "desktop");

    const auto pass = reopened.sync();
    EXPECT_TRUE(pass.idle()) << "a restart re-did work that was already done: " << pass.queued
                             << " queued, " << pass.uploaded << " uploaded";
    EXPECT_EQ(reopened.read("notes.txt"), "content");
}

TEST_F(SyncEngineTest, TheCursorOnlyAdvancesOverAppliedEvents) {
    alice_.write("a.txt", "one");
    alice_.sync();

    const auto before = bob_.sync();
    EXPECT_GT(before.cursor_after, before.cursor_before);

    auto stored = bob_.store->cursor(root_id_);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(*stored, before.cursor_after);

    const auto again = bob_.sync();
    EXPECT_EQ(again.events_received, 0u) << "the cursor did not stick";
}

TEST_F(SyncEngineTest, WorkInterruptedByAShutdownIsRetriedOnStartup) {
    alice_.write("notes.txt", "content");

    // Queue the work, then simulate a crash by leaving it in_progress.
    auto queued = alice_.store->enqueue(state::NewOperation{.operation_id = "stuck",
                                                            .type = state::OperationType::Upload,
                                                            .sync_root_id = root_id_,
                                                            .relative_path = "notes.txt",
                                                            .target_path = std::nullopt,
                                                            .remote_file_id = std::nullopt,
                                                            .base_version_id = std::nullopt,
                                                            .content_hash = std::nullopt});
    ASSERT_TRUE(queued.has_value());
    ASSERT_TRUE(
        alice_.store->set_operation_state(*queued, state::OperationState::InProgress).has_value());

    auto restarted = make_device("alice", token_a_, "laptop");  // prepare() recovers it

    auto recovered = restarted.store->find_operation("stuck");
    ASSERT_TRUE(recovered.has_value());
    ASSERT_TRUE(recovered->has_value());
    EXPECT_NE((*recovered)->state, state::OperationState::InProgress);

    restarted.sync();
    bob_.sync();
    EXPECT_EQ(bob_.read("notes.txt"), "content");
}

TEST_F(SyncEngineTest, TheStateDatabaseIsNotItselfSynchronized) {
    alice_.write("notes.txt", "content");
    alice_.sync();
    bob_.sync();

    // Bob has his own database, not a copy of Alice's; if the directory
    // were synchronized, her state would have landed on top of his and
    // each device would be acting on the other's cursor.
    EXPECT_FALSE(alice_.has(".syncbox/state.db.syncbox"));

    auto listed = alice_.store->all_files();
    ASSERT_TRUE(listed.has_value());
    for (const auto& file : *listed) {
        EXPECT_EQ(file.normalized_path.find(".syncbox"), std::string::npos)
            << "the client is synchronizing its own state: " << file.relative_path;
    }
}

TEST_F(SyncEngineTest, ARejectedTokenIsReportedRatherThanRetried) {
    Device broken = make_device("broken", "not-a-token", "nobody");
    broken.write("notes.txt", "content");

    auto pass = broken.engine->run_once();
    ASSERT_FALSE(pass.has_value());
    EXPECT_EQ(pass.error().kind, sync::EngineFailure::Unauthorized);
}

}  // namespace syncbox::testing
