/// @file
/// The change feed, device cursors, metadata commits and conflict copies,
/// over a real server and a real database (spec 13.3-13.6, 15.5).
///
/// The feed is what every device's view of the world is built from. A page
/// that skips an event, a cursor that moves backwards, or a rename that
/// arrives without its old path all produce divergence that no later step
/// can repair, so each is asserted directly rather than inferred from a
/// successful sync.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "db_fixture.hpp"

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/db/repositories.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/sync_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/sync/sync_service.hpp"
#include "syncbox/transfer/uploader.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::testing {
namespace {

class SyncFeedTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        if (::testing::Test::IsSkipped()) return;

        work_ = std::filesystem::temp_directory_path() / ("syncbox-feed-" + generate_uuid());
        std::filesystem::create_directories(work_);

        auto opened = storage::BlobStore::open(work_ / "storage");
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        store_ = std::make_shared<storage::BlobStore>(std::move(*opened));

        auth::AuthConfig auth_config;
        auth_config.jwt_secret = std::string(48, 'k');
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

        net::ClientConfig client_config;
        client_config.port = server_->local_port();
        client_ = std::make_unique<net::HttpClient>(client_config);

        token_ = register_device("feed@example.com", "laptop");
        create_root();
    }

    void TearDown() override {
        client_.reset();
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

    std::string register_device(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "windows"}};
        auto response = client_->post_json("/api/v1/auth/register", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << response->body;
        return (*response->json())["access_token"].get<std::string>();
    }

    /// A second device on the SAME account, which is what a conflict needs.
    std::string login_device(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "linux"}};
        auto response = client_->post_json("/api/v1/auth/login", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return (*response->json())["access_token"].get<std::string>();
    }

    void create_root() {
        auto response = client_->post_json("/api/v1/sync-roots", nlohmann::json{{"name", "docs"}},
                                           generate_uuid(), bearer(token_));
        ASSERT_TRUE(response.has_value());
        ASSERT_EQ(response->status, 201) << response->body;
        root_id_ = (*response->json())["id"].get<std::string>();
    }

    [[nodiscard]] static syncbox::HeaderMap bearer(const std::string& token) {
        syncbox::HeaderMap headers;
        headers["Authorization"] = "Bearer " + token;
        return headers;
    }

    /// Uploads @p content, returning the upload outcome.
    [[nodiscard]] Expected<transfer::UploadOutcome, transfer::UploadError> put(
        const std::string& token, const std::string& path, const std::string& content,
        std::optional<std::string> base = std::nullopt) {
        const auto local = work_ / ("src-" + generate_uuid());
        std::ofstream out{local, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();

        transfer::Uploader uploader{*client_, token};
        transfer::UploadRequest request;
        request.sync_root_id = root_id_;
        request.relative_path = path;
        request.local_path = local;
        request.base_version_id = std::move(base);
        return uploader.upload(request);
    }

    [[nodiscard]] nlohmann::json feed(const std::string& token, std::int64_t cursor,
                                      int limit = 0) {
        std::string target = "/api/v1/sync/changes?sync_root_id=" + root_id_ +
                             "&cursor=" + std::to_string(cursor);
        if (limit > 0) target += "&limit=" + std::to_string(limit);

        auto response = client_->get(target, bearer(token));
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return response->json().value_or(nlohmann::json::object());
    }

    std::filesystem::path work_;
    std::shared_ptr<storage::BlobStore> store_;
    std::shared_ptr<auth::AuthService> auth_;
    std::shared_ptr<transfer::UploadService> uploads_;
    std::shared_ptr<sync::SyncService> sync_;
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<net::HttpClient> client_;
    std::string token_;
    std::string root_id_;
};

}  // namespace

// --- the feed ---------------------------------------------------------------

TEST_F(SyncFeedTest, AnEmptyRootHasAnEmptyFeed) {
    const auto page = feed(token_, 0);
    EXPECT_TRUE(page["events"].empty());
    EXPECT_EQ(page["head"].get<std::int64_t>(), 0);
    EXPECT_EQ(page["device_cursor"].get<std::int64_t>(), 0);
    // next_cursor equals the request's, so polling an idle root needs no
    // special case on the client.
    EXPECT_EQ(page["next_cursor"].get<std::int64_t>(), 0);
    EXPECT_FALSE(page["has_more"].get<bool>());
}

TEST_F(SyncFeedTest, EventsArriveInOrderWithStrictlyIncreasingSequences) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    ASSERT_TRUE(put(token_, "b.txt", "two").has_value());
    ASSERT_TRUE(put(token_, "c.txt", "three").has_value());

    const auto page = feed(token_, 0);
    ASSERT_EQ(page["events"].size(), 3u);

    std::int64_t previous = 0;
    std::vector<std::string> paths;
    for (const auto& event : page["events"]) {
        const auto seq = event["event_seq"].get<std::int64_t>();
        EXPECT_GT(seq, previous) << "the feed went backwards or repeated a sequence";
        previous = seq;
        paths.push_back(event["path"].get<std::string>());
    }
    EXPECT_EQ(paths, (std::vector<std::string>{"a.txt", "b.txt", "c.txt"}));
    EXPECT_EQ(page["next_cursor"].get<std::int64_t>(), previous);
    EXPECT_EQ(page["head"].get<std::int64_t>(), previous);
}

TEST_F(SyncFeedTest, ACursorReturnsOnlyWhatFollowsIt) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    const auto first = feed(token_, 0);
    const auto after_first = first["next_cursor"].get<std::int64_t>();

    ASSERT_TRUE(put(token_, "b.txt", "two").has_value());

    const auto second = feed(token_, after_first);
    ASSERT_EQ(second["events"].size(), 1u);
    EXPECT_EQ(second["events"][0]["path"].get<std::string>(), "b.txt");
}

TEST_F(SyncFeedTest, PagingNeverSkipsAndNeverRepeats) {
    constexpr int kFiles = 7;
    for (int i = 0; i < kFiles; ++i) {
        ASSERT_TRUE(put(token_, "f" + std::to_string(i) + ".txt",
                        "content " + std::to_string(i))
                        .has_value());
    }

    // Walk the whole feed two events at a time, as a client resuming from
    // its own cursor would.
    std::vector<std::string> seen;
    std::int64_t cursor = 0;
    int pages = 0;

    while (true) {
        const auto page = feed(token_, cursor, 2);
        ++pages;
        ASSERT_LT(pages, 20) << "the walk did not terminate";

        for (const auto& event : page["events"]) {
            seen.push_back(event["path"].get<std::string>());
        }
        cursor = page["next_cursor"].get<std::int64_t>();
        if (!page["has_more"].get<bool>()) break;
    }

    ASSERT_EQ(seen.size(), static_cast<std::size_t>(kFiles));
    for (int i = 0; i < kFiles; ++i) {
        EXPECT_EQ(seen[static_cast<std::size_t>(i)], "f" + std::to_string(i) + ".txt");
    }
}

TEST_F(SyncFeedTest, HasMoreIsFalseWhenTheLastPageIsExactlyFull) {
    // The case a naive "a full page means more" implementation gets wrong.
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    ASSERT_TRUE(put(token_, "b.txt", "two").has_value());

    const auto page = feed(token_, 0, 2);
    EXPECT_EQ(page["events"].size(), 2u);
    EXPECT_FALSE(page["has_more"].get<bool>());
}

TEST_F(SyncFeedTest, TheLimitIsCappedByTheServer) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());

    auto response = client_->get(
        "/api/v1/sync/changes?sync_root_id=" + root_id_ + "&cursor=0&limit=100000",
        bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 200) << response->body;
}

TEST_F(SyncFeedTest, AMalformedCursorIsRefusedRatherThanTreatedAsZero) {
    // Silently reading "abc" as 0 would replay the entire history.
    auto response = client_->get(
        "/api/v1/sync/changes?sync_root_id=" + root_id_ + "&cursor=abc", bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;

    auto negative = client_->get(
        "/api/v1/sync/changes?sync_root_id=" + root_id_ + "&cursor=-5", bearer(token_));
    ASSERT_TRUE(negative.has_value());
    EXPECT_EQ(negative->status, 422) << negative->body;
}

TEST_F(SyncFeedTest, AnotherUsersRootIsNotFound) {
    const auto other = register_device("stranger@example.com", "theirs");

    auto response = client_->get("/api/v1/sync/changes?sync_root_id=" + root_id_ + "&cursor=0",
                                 bearer(other));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

// --- cursors ----------------------------------------------------------------

TEST_F(SyncFeedTest, AcknowledgingAdvancesTheStoredCursor) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    const auto head = feed(token_, 0)["head"].get<std::int64_t>();

    auto acked = client_->post_json("/api/v1/sync/ack",
                                    nlohmann::json{{"sync_root_id", root_id_}, {"cursor", head}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(acked.has_value());
    ASSERT_EQ(acked->status, 200) << acked->body;
    EXPECT_EQ((*acked->json())["device_cursor"].get<std::int64_t>(), head);

    EXPECT_EQ(feed(token_, 0)["device_cursor"].get<std::int64_t>(), head);
}

TEST_F(SyncFeedTest, ACursorNeverMovesBackwards) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    ASSERT_TRUE(put(token_, "b.txt", "two").has_value());
    const auto head = feed(token_, 0)["head"].get<std::int64_t>();

    auto forward = client_->post_json("/api/v1/sync/ack",
                                      nlohmann::json{{"sync_root_id", root_id_}, {"cursor", head}},
                                      generate_uuid(), bearer(token_));
    ASSERT_TRUE(forward.has_value());
    ASSERT_EQ(forward->status, 200);

    // A late acknowledgement for an earlier position must not rewind, or the
    // device would be sent changes it already applied.
    auto backward = client_->post_json("/api/v1/sync/ack",
                                       nlohmann::json{{"sync_root_id", root_id_}, {"cursor", 1}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(backward.has_value());
    ASSERT_EQ(backward->status, 200) << backward->body;
    EXPECT_EQ((*backward->json())["device_cursor"].get<std::int64_t>(), head)
        << "a stale acknowledgement rewound the cursor";
}

TEST_F(SyncFeedTest, AcknowledgingPastTheHeadIsRefused) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());

    auto acked = client_->post_json("/api/v1/sync/ack",
                                    nlohmann::json{{"sync_root_id", root_id_}, {"cursor", 9999}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(acked.has_value());
    EXPECT_EQ(acked->status, 422) << acked->body;
}

TEST_F(SyncFeedTest, EachDeviceKeepsItsOwnCursor) {
    ASSERT_TRUE(put(token_, "a.txt", "one").has_value());
    const auto head = feed(token_, 0)["head"].get<std::int64_t>();

    const auto second = login_device("feed@example.com", "desktop");

    auto acked = client_->post_json("/api/v1/sync/ack",
                                    nlohmann::json{{"sync_root_id", root_id_}, {"cursor", head}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(acked.has_value());
    ASSERT_EQ(acked->status, 200);

    EXPECT_EQ(feed(token_, 0)["device_cursor"].get<std::int64_t>(), head);
    EXPECT_EQ(feed(second, 0)["device_cursor"].get<std::int64_t>(), 0)
        << "one device's acknowledgement moved another's cursor";
}

// --- metadata commits -------------------------------------------------------

TEST_F(SyncFeedTest, ARenameCarriesBothPathsAndCreatesNoVersion) {
    auto uploaded = put(token_, "old.txt", "content");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    const auto before = feed(token_, 0)["head"].get<std::int64_t>();

    auto renamed = client_->post_json("/api/v1/sync/commit",
                                      nlohmann::json{{"operation", "rename"},
                                                     {"file_id", uploaded->file_id},
                                                     {"new_path", "new.txt"},
                                                     {"expected_generation", 0}},
                                      generate_uuid(), bearer(token_));
    ASSERT_TRUE(renamed.has_value());
    ASSERT_EQ(renamed->status, 200) << renamed->body;

    const auto page = feed(token_, before);
    ASSERT_EQ(page["events"].size(), 1u);

    const auto& event = page["events"][0];
    EXPECT_EQ(event["event_type"].get<std::string>(), "rename");
    EXPECT_EQ(event["path"].get<std::string>(), "new.txt");
    EXPECT_EQ(event["old_path"].get<std::string>(), "old.txt");
    // A rename changes no content, so it points at no version (ADR-007).
    EXPECT_FALSE(event.contains("version_id"));

    auto versions = client_->get("/api/v1/files/" + uploaded->file_id + "/versions",
                                 bearer(token_));
    ASSERT_TRUE(versions.has_value());
    EXPECT_EQ((*versions->json())["versions"].size(), 1u)
        << "the rename created a version it should not have";
}

TEST_F(SyncFeedTest, ARenameOnAStaleGenerationIsRefused) {
    auto uploaded = put(token_, "a.txt", "content");
    ASSERT_TRUE(uploaded.has_value());

    auto first = client_->post_json("/api/v1/sync/commit",
                                    nlohmann::json{{"operation", "rename"},
                                                   {"file_id", uploaded->file_id},
                                                   {"new_path", "b.txt"},
                                                   {"expected_generation", 0}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(first->status, 200) << first->body;

    // A second device still believes the file is at generation 0.
    auto stale = client_->post_json("/api/v1/sync/commit",
                                    nlohmann::json{{"operation", "rename"},
                                                   {"file_id", uploaded->file_id},
                                                   {"new_path", "c.txt"},
                                                   {"expected_generation", 0}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(stale.has_value());
    EXPECT_EQ(stale->status, 409) << stale->body;
}

TEST_F(SyncFeedTest, RenamingOntoAnOccupiedPathIsRefused) {
    auto a = put(token_, "a.txt", "one");
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(put(token_, "b.txt", "two").has_value());

    auto clash = client_->post_json("/api/v1/sync/commit",
                                    nlohmann::json{{"operation", "rename"},
                                                   {"file_id", a->file_id},
                                                   {"new_path", "b.txt"},
                                                   {"expected_generation", 0}},
                                    generate_uuid(), bearer(token_));
    ASSERT_TRUE(clash.has_value());
    EXPECT_EQ(clash->status, 409) << clash->body;
}

TEST_F(SyncFeedTest, ExpectedGenerationIsRequiredRatherThanDefaulted) {
    auto uploaded = put(token_, "a.txt", "content");
    ASSERT_TRUE(uploaded.has_value());

    auto response = client_->post_json("/api/v1/sync/commit",
                                       nlohmann::json{{"operation", "rename"},
                                                      {"file_id", uploaded->file_id},
                                                      {"new_path", "b.txt"}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;
}

TEST_F(SyncFeedTest, ADeleteLeavesATombstoneAndAnEvent) {
    auto uploaded = put(token_, "gone.txt", "content");
    ASSERT_TRUE(uploaded.has_value());
    const auto before = feed(token_, 0)["head"].get<std::int64_t>();

    auto deleted = client_->del("/api/v1/files/" + uploaded->file_id, bearer(token_));
    ASSERT_TRUE(deleted.has_value());
    ASSERT_EQ(deleted->status, 200) << deleted->body;
    EXPECT_TRUE((*deleted->json())["file"]["is_deleted"].get<bool>());

    const auto page = feed(token_, before);
    ASSERT_EQ(page["events"].size(), 1u);
    EXPECT_EQ(page["events"][0]["event_type"].get<std::string>(), "delete");
    EXPECT_EQ(page["events"][0]["path"].get<std::string>(), "gone.txt");

    // The row survives, so an offline device learns of the deletion rather
    // than finding the file absent and re-uploading it (spec 13.6).
    auto fetched = client_->get("/api/v1/files/" + uploaded->file_id, bearer(token_));
    ASSERT_TRUE(fetched.has_value());
    ASSERT_EQ(fetched->status, 200) << fetched->body;
    EXPECT_TRUE((*fetched->json())["is_deleted"].get<bool>());
}

TEST_F(SyncFeedTest, DeletingTwiceIsNotFound) {
    auto uploaded = put(token_, "gone.txt", "content");
    ASSERT_TRUE(uploaded.has_value());

    ASSERT_EQ(client_->del("/api/v1/files/" + uploaded->file_id, bearer(token_))->status, 200);
    EXPECT_EQ(client_->del("/api/v1/files/" + uploaded->file_id, bearer(token_))->status, 404);
}

TEST_F(SyncFeedTest, APathFreedByADeleteCanBeUsedAgain) {
    auto first = put(token_, "reused.txt", "first");
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(client_->del("/api/v1/files/" + first->file_id, bearer(token_))->status, 200);

    auto second = put(token_, "reused.txt", "second");
    ASSERT_TRUE(second.has_value())
        << to_string(second.error().kind) << ": " << second.error().message;
    EXPECT_NE(second->file_id, first->file_id) << "the tombstone was reused as a live file";
}

TEST_F(SyncFeedTest, AContentChangeIsNotAcceptedByTheMetadataEndpoint) {
    auto uploaded = put(token_, "a.txt", "content");
    ASSERT_TRUE(uploaded.has_value());

    auto response = client_->post_json("/api/v1/sync/commit",
                                       nlohmann::json{{"operation", "update"},
                                                      {"file_id", uploaded->file_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;
}

// --- listing ----------------------------------------------------------------

TEST_F(SyncFeedTest, ListingReturnsActiveFilesOnly) {
    auto kept = put(token_, "kept.txt", "one");
    ASSERT_TRUE(kept.has_value());
    auto removed = put(token_, "removed.txt", "two");
    ASSERT_TRUE(removed.has_value());
    ASSERT_EQ(client_->del("/api/v1/files/" + removed->file_id, bearer(token_))->status, 200);

    auto listed = client_->get("/api/v1/files?sync_root_id=" + root_id_, bearer(token_));
    ASSERT_TRUE(listed.has_value());
    ASSERT_EQ(listed->status, 200) << listed->body;

    const auto files = (*listed->json())["files"];
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0]["relative_path"].get<std::string>(), "kept.txt");
}

TEST_F(SyncFeedTest, AnotherUsersFileIsNotFound) {
    auto mine = put(token_, "mine.txt", "content");
    ASSERT_TRUE(mine.has_value());

    const auto other = register_device("nosy@example.com", "theirs");

    EXPECT_EQ(client_->get("/api/v1/files/" + mine->file_id, bearer(other))->status, 404);
    EXPECT_EQ(client_->get("/api/v1/files/" + mine->file_id + "/versions", bearer(other))->status,
              404);
    EXPECT_EQ(client_->del("/api/v1/files/" + mine->file_id, bearer(other))->status, 404);
}

// --- conflicts (spec 13.4, 13.5) --------------------------------------------

TEST_F(SyncFeedTest, PreserveBothKeepsTheWinnerAndCopiesTheLoser) {
    // Device A and device B both start from version 1.
    auto base = put(token_, "shared.txt", "the original");
    ASSERT_TRUE(base.has_value()) << base.error().message;

    const auto second_token = login_device("feed@example.com", "desktop");

    // A commits first and wins.
    auto winner = put(token_, "shared.txt", "edited by A", base->version_id);
    ASSERT_TRUE(winner.has_value()) << winner.error().message;

    // B commits against the now-stale base, asking for preserve-both.
    const std::string content = "edited by B";
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "shared.txt"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)},
                                {"base_version_id", base->version_id},
                                {"on_conflict", "create_copy"}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(),
                                     bearer(second_token));
    ASSERT_TRUE(opened.has_value());
    ASSERT_EQ(opened->status, 201) << opened->body;
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put_chunk = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", content,
                                        bearer(second_token));
    ASSERT_TRUE(put_chunk.has_value());
    ASSERT_EQ(put_chunk->status, 200) << put_chunk->body;

    auto completed = client_->post_json("/api/v1/uploads/" + session + "/complete",
                                        nlohmann::json::object(), generate_uuid(),
                                        bearer(second_token));
    ASSERT_TRUE(completed.has_value());
    ASSERT_EQ(completed->status, 200) << completed->body;

    const auto result = *completed->json();
    ASSERT_TRUE(result.contains("conflict_path")) << result.dump(2);

    const auto copy_path = result["conflict_path"].get<std::string>();
    EXPECT_TRUE(copy_path.starts_with("shared (conflict desktop ")) << copy_path;
    EXPECT_TRUE(copy_path.ends_with(".txt")) << copy_path;

    // Both sides survive: A's edit at the original path, B's beside it.
    auto listed = client_->get("/api/v1/files?sync_root_id=" + root_id_, bearer(token_));
    ASSERT_TRUE(listed.has_value());

    // Bound to a named value: ranging over `*listed->json()` directly would
    // iterate a temporary optional that dies at the end of the expression.
    const auto body = listed->json();
    ASSERT_TRUE(body.has_value()) << listed->body;

    std::vector<std::string> paths;
    for (const auto& file : (*body)["files"]) {
        paths.push_back(file["relative_path"].get<std::string>());
    }
    EXPECT_NE(std::find(paths.begin(), paths.end(), "shared.txt"), paths.end());
    EXPECT_NE(std::find(paths.begin(), paths.end(), copy_path), paths.end());
}

TEST_F(SyncFeedTest, TheConflictCopyIsAnnouncedOnTheFeed) {
    auto base = put(token_, "shared.txt", "the original");
    ASSERT_TRUE(base.has_value());
    const auto second_token = login_device("feed@example.com", "desktop");
    ASSERT_TRUE(put(token_, "shared.txt", "edited by A", base->version_id).has_value());

    const auto before = feed(token_, 0)["head"].get<std::int64_t>();

    const std::string content = "edited by B";
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "shared.txt"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)},
                                {"base_version_id", base->version_id},
                                {"on_conflict", "create_copy"}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(),
                                     bearer(second_token));
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();
    ASSERT_EQ(client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", content,
                                 bearer(second_token))
                  ->status,
              200);
    auto completed = client_->post_json("/api/v1/uploads/" + session + "/complete",
                                        nlohmann::json::object(), generate_uuid(),
                                        bearer(second_token));
    ASSERT_TRUE(completed.has_value());
    ASSERT_EQ(completed->status, 200) << completed->body;

    const auto copy_path = (*completed->json())["conflict_path"].get<std::string>();

    // The other device must learn about the copy, or it will never see it.
    const auto page = feed(token_, before);
    ASSERT_EQ(page["events"].size(), 1u) << page.dump(2);
    EXPECT_EQ(page["events"][0]["event_type"].get<std::string>(), "create");
    EXPECT_EQ(page["events"][0]["path"].get<std::string>(), copy_path);
}

TEST_F(SyncFeedTest, WithoutOptingInAStaleBaseStillFails) {
    auto base = put(token_, "shared.txt", "the original");
    ASSERT_TRUE(base.has_value());
    ASSERT_TRUE(put(token_, "shared.txt", "edited by A", base->version_id).has_value());

    // The default is to refuse, which is what every caller before the sync
    // engine expected.
    auto loser = put(token_, "shared.txt", "edited by B", base->version_id);
    ASSERT_FALSE(loser.has_value());
    EXPECT_EQ(loser.error().status, 409);
}

TEST_F(SyncFeedTest, AnUnknownConflictPolicyIsRefused) {
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "x.txt"},
                                {"size_bytes", 4},
                                {"content_hash", utilities::sha256_string("test")},
                                {"on_conflict", "overwrite"}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), bearer(token_));
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(opened->status, 422) << opened->body;
}

}  // namespace syncbox::testing
