/// @file
/// The endpoints the dashboard reads: account totals, the activity feed,
/// reported errors, and version restore (FR-08, spec 20).
///
/// These are read paths, which makes it tempting to test them loosely. They
/// are tested strictly instead, for two reasons. The overview's byte totals
/// are the only place deduplication is ever shown to a user, so a wrong
/// number there is a wrong claim about their storage. And the activity feed
/// pages across sync roots on a three-part cursor, which is exactly the kind
/// of thing that works on one page and silently drops a row on the second.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "db_fixture.hpp"

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/insight/insight_service.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/device_routes.hpp"
#include "syncbox/routes/insight_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/sync_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/sync/sync_service.hpp"
#include "syncbox/transfer/uploader.hpp"

namespace syncbox::testing {
namespace {

class DashboardApiTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        if (::testing::Test::IsSkipped()) return;

        work_ = std::filesystem::temp_directory_path() / ("syncbox-dash-" + generate_uuid());
        std::filesystem::create_directories(work_);

        auto opened = storage::BlobStore::open(work_ / "storage");
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        store_ = std::make_shared<storage::BlobStore>(std::move(*opened));

        auth::AuthConfig auth_config;
        auth_config.jwt_secret = std::string(48, 'd');
        auth_ = std::make_shared<auth::AuthService>(pool_, auth_config);

        transfer::TransferConfig transfer_config;
        transfer_config.chunk_size = 4096;
        uploads_ = std::make_shared<transfer::UploadService>(pool_, store_, transfer_config);
        sync_ = std::make_shared<sync::SyncService>(pool_);
        insight_ = std::make_shared<insight::InsightService>(pool_);

        auto router = std::make_shared<http::Router>();
        routes::register_auth_routes(*router, auth_);
        routes::register_device_routes(*router, auth_, pool_);
        routes::register_sync_root_routes(*router, auth_, pool_);
        routes::register_transfer_routes(*router, auth_, uploads_);
        routes::register_sync_routes(*router, auth_, sync_);
        routes::register_insight_routes(*router, auth_, insight_);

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

        token_ = register_account("dash@example.com", "laptop");
        root_id_ = create_root("docs");
    }

    void TearDown() override {
        client_.reset();
        if (server_) server_->stop();
        server_.reset();
        insight_.reset();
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
        auto response = client_->post_json("/api/v1/auth/register", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << response->body;
        return (*response->json())["access_token"].get<std::string>();
    }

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

    std::string create_root(const std::string& name, const std::string& token = {}) {
        auto response = client_->post_json("/api/v1/sync-roots", nlohmann::json{{"name", name}},
                                           generate_uuid(), bearer(token.empty() ? token_ : token));
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << response->body;
        return (*response->json())["id"].get<std::string>();
    }

    [[nodiscard]] static syncbox::HeaderMap bearer(const std::string& token) {
        syncbox::HeaderMap headers;
        headers["Authorization"] = "Bearer " + token;
        return headers;
    }

    /// Uploads @p content into @p root, returning the outcome.
    [[nodiscard]] Expected<transfer::UploadOutcome, transfer::UploadError> put(
        const std::string& token, const std::string& root, const std::string& path,
        const std::string& content, std::optional<std::string> base = std::nullopt) {
        const auto local = work_ / ("src-" + generate_uuid());
        std::ofstream out{local, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();

        transfer::Uploader uploader{*client_, token};
        transfer::UploadRequest request;
        request.sync_root_id = root;
        request.relative_path = path;
        request.local_path = local;
        request.base_version_id = std::move(base);
        return uploader.upload(request);
    }

    [[nodiscard]] nlohmann::json overview(const std::string& token = {}) {
        auto response = client_->get("/api/v1/overview", bearer(token.empty() ? token_ : token));
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return response->json().value_or(nlohmann::json::object());
    }

    [[nodiscard]] nlohmann::json activity(const std::string& query = {},
                                          const std::string& token = {}) {
        auto response = client_->get("/api/v1/activity" + query,
                                     bearer(token.empty() ? token_ : token));
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return response->json().value_or(nlohmann::json::object());
    }

    [[nodiscard]] nlohmann::json errors(const std::string& query = {},
                                        const std::string& token = {}) {
        auto response = client_->get("/api/v1/errors" + query,
                                     bearer(token.empty() ? token_ : token));
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << response->body;
        return response->json().value_or(nlohmann::json::object());
    }

    /// Reports a failure. Everything but the message identifies it, so the
    /// defaults here are what a repeat has to match to be deduplicated.
    [[nodiscard]] net::Result report_error(
        const std::string& message, const std::string& path = "stuck.txt",
        const std::string& operation = "upload", const std::string& kind = "transport",
        const std::string& token = {}) {
        nlohmann::json body{{"operation", operation},
                            {"kind", kind},
                            {"message", message},
                            {"sync_root_id", root_id_}};
        if (!path.empty()) body["relative_path"] = path;
        return client_->post_json("/api/v1/errors", body, generate_uuid(),
                                  bearer(token.empty() ? token_ : token));
    }

    /// Every path on the activity feed, newest first, following `next` to
    /// the end. The page size is deliberately tiny so the paging is
    /// exercised rather than skipped.
    [[nodiscard]] std::vector<std::string> walk_activity(int page_size) {
        std::vector<std::string> paths;
        std::string query = "?limit=" + std::to_string(page_size);
        for (int guard = 0; guard < 50; ++guard) {
            const auto page = activity(query);
            for (const auto& entry : page["activity"]) {
                paths.push_back(entry["path"].get<std::string>());
            }
            if (!page.contains("next")) return paths;

            const auto& next = page["next"];
            query = "?limit=" + std::to_string(page_size) +
                    "&before_at=" + std::to_string(next["before_at"].get<std::int64_t>()) +
                    "&before_root=" + next["before_root"].get<std::string>() +
                    "&before_seq=" + std::to_string(next["before_seq"].get<std::int64_t>());
        }
        ADD_FAILURE() << "the activity feed never reached its end";
        return paths;
    }

    std::filesystem::path work_;
    std::shared_ptr<storage::BlobStore> store_;
    std::shared_ptr<auth::AuthService> auth_;
    std::shared_ptr<transfer::UploadService> uploads_;
    std::shared_ptr<sync::SyncService> sync_;
    std::shared_ptr<insight::InsightService> insight_;
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<net::HttpClient> client_;
    std::string token_;
    std::string root_id_;
};

}  // namespace

// --- the overview -----------------------------------------------------------

TEST_F(DashboardApiTest, AFreshAccountReportsZeroesAndOneRoot) {
    const auto body = overview();

    EXPECT_EQ(body["sync_roots"].get<int>(), 1);
    EXPECT_EQ(body["devices"].get<int>(), 1);
    EXPECT_EQ(body["revoked_devices"].get<int>(), 0);
    EXPECT_EQ(body["files"].get<int>(), 0);
    EXPECT_EQ(body["versions"].get<int>(), 0);
    EXPECT_EQ(body["stored_bytes"].get<std::int64_t>(), 0);
    EXPECT_EQ(body["open_errors"].get<int>(), 0);

    // No change has happened, so there is no timestamp to report. An absent
    // field rather than a zero: 1970 is a lie a dashboard would render.
    EXPECT_FALSE(body.contains("last_change_at"));
}

TEST_F(DashboardApiTest, FilesAndBytesAreCounted) {
    ASSERT_TRUE(put(token_, root_id_, "a.txt", std::string(300, 'a')).has_value());
    ASSERT_TRUE(put(token_, root_id_, "b.txt", std::string(700, 'b')).has_value());

    const auto body = overview();
    EXPECT_EQ(body["files"].get<int>(), 2);
    EXPECT_EQ(body["versions"].get<int>(), 2);
    EXPECT_EQ(body["stored_bytes"].get<std::int64_t>(), 1000);
    EXPECT_EQ(body["logical_bytes"].get<std::int64_t>(), 1000);
    EXPECT_EQ(body["deduplicated_bytes"].get<std::int64_t>(), 0);
    EXPECT_TRUE(body.contains("last_change_at"));
}

TEST_F(DashboardApiTest, DeduplicatedContentIsStoredOnceAndSaidToBe) {
    // The same bytes at two paths. This is the case the two byte totals
    // exist to tell apart: the user holds 2000 bytes of files and is
    // charged for 1000.
    const std::string content(1000, 'z');
    ASSERT_TRUE(put(token_, root_id_, "one.txt", content).has_value());
    ASSERT_TRUE(put(token_, root_id_, "two.txt", content).has_value());

    const auto body = overview();
    EXPECT_EQ(body["files"].get<int>(), 2);
    EXPECT_EQ(body["versions"].get<int>(), 2);
    EXPECT_EQ(body["stored_bytes"].get<std::int64_t>(), 1000)
        << "the same content was stored twice";
    EXPECT_EQ(body["logical_bytes"].get<std::int64_t>(), 2000);
    EXPECT_EQ(body["deduplicated_bytes"].get<std::int64_t>(), 1000);
}

TEST_F(DashboardApiTest, VersionsOfOneFileAreCountedSeparatelyFromFiles) {
    auto first = put(token_, root_id_, "notes.txt", "one");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(
        put(token_, root_id_, "notes.txt", "two", first->version_id).has_value());

    const auto body = overview();
    EXPECT_EQ(body["files"].get<int>(), 1) << "a second version made a second file";
    EXPECT_EQ(body["versions"].get<int>(), 2);
}

TEST_F(DashboardApiTest, ADeletedFileLeavesTheActiveCountAndKeepsItsTombstone) {
    auto made = put(token_, root_id_, "gone.txt", "bye");
    ASSERT_TRUE(made.has_value());

    auto deleted = client_->del("/api/v1/files/" + made->file_id, bearer(token_));
    ASSERT_TRUE(deleted.has_value());
    ASSERT_EQ(deleted->status, 200) << deleted->body;

    const auto body = overview();
    EXPECT_EQ(body["files"].get<int>(), 0);
    EXPECT_EQ(body["deleted_files"].get<int>(), 1);
    // The version survives the delete: history is kept, and a device that
    // was offline still needs to be able to fetch what it missed.
    EXPECT_EQ(body["versions"].get<int>(), 1);
}

TEST_F(DashboardApiTest, AnotherAccountsDataIsNotCounted) {
    ASSERT_TRUE(put(token_, root_id_, "mine.txt", std::string(500, 'm')).has_value());

    const auto stranger = register_account("stranger@example.com", "theirs");
    const auto body = overview(stranger);

    EXPECT_EQ(body["sync_roots"].get<int>(), 0);
    EXPECT_EQ(body["files"].get<int>(), 0);
    EXPECT_EQ(body["stored_bytes"].get<std::int64_t>(), 0);
}

TEST_F(DashboardApiTest, TheOverviewNeedsAToken) {
    auto response = client_->get("/api/v1/overview");
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 401) << response->body;
}

// --- the activity feed ------------------------------------------------------

TEST_F(DashboardApiTest, ActivityIsNewestFirstAndNamesTheDevice) {
    ASSERT_TRUE(put(token_, root_id_, "first.txt", "1").has_value());
    ASSERT_TRUE(put(token_, root_id_, "second.txt", "2").has_value());

    const auto body = activity();
    ASSERT_EQ(body["activity"].size(), 2u);

    EXPECT_EQ(body["activity"][0]["path"].get<std::string>(), "second.txt");
    EXPECT_EQ(body["activity"][1]["path"].get<std::string>(), "first.txt");

    const auto& newest = body["activity"][0];
    EXPECT_EQ(newest["event_type"].get<std::string>(), "create");
    EXPECT_EQ(newest["sync_root_name"].get<std::string>(), "docs");
    EXPECT_EQ(newest["device_name"].get<std::string>(), "laptop");
    EXPECT_EQ(newest["size_bytes"].get<std::int64_t>(), 1);
    EXPECT_FALSE(body["has_more"].get<bool>());
}

TEST_F(DashboardApiTest, ActivitySpansEveryRootTheUserOwns) {
    const auto other_root = create_root("photos");
    ASSERT_TRUE(put(token_, root_id_, "doc.txt", "d").has_value());
    ASSERT_TRUE(put(token_, other_root, "pic.txt", "p").has_value());

    const auto body = activity();
    ASSERT_EQ(body["activity"].size(), 2u);

    std::set<std::string> roots;
    for (const auto& entry : body["activity"]) {
        roots.insert(entry["sync_root_name"].get<std::string>());
    }
    EXPECT_EQ(roots, (std::set<std::string>{"docs", "photos"}));
}

TEST_F(DashboardApiTest, ActivityCanBeNarrowedToOneRoot) {
    const auto other_root = create_root("photos");
    ASSERT_TRUE(put(token_, root_id_, "doc.txt", "d").has_value());
    ASSERT_TRUE(put(token_, other_root, "pic.txt", "p").has_value());

    const auto body = activity("?sync_root_id=" + other_root);
    ASSERT_EQ(body["activity"].size(), 1u);
    EXPECT_EQ(body["activity"][0]["path"].get<std::string>(), "pic.txt");
}

TEST_F(DashboardApiTest, PagingNeverSkipsAndNeverRepeats) {
    // Across two roots, so the cursor's sync_root_id component is actually
    // doing something: a cursor of timestamp alone would be ambiguous here.
    const auto other_root = create_root("photos");
    std::vector<std::string> expected;
    for (int i = 0; i < 9; ++i) {
        const std::string name = "file-" + std::to_string(i) + ".txt";
        const auto& root = (i % 2 == 0) ? root_id_ : other_root;
        ASSERT_TRUE(put(token_, root, name, std::to_string(i)).has_value());
        expected.push_back(name);
    }
    std::reverse(expected.begin(), expected.end());  // newest first

    const auto walked = walk_activity(2);
    EXPECT_EQ(walked, expected) << "paging dropped, repeated or reordered an entry";
}

TEST_F(DashboardApiTest, HasMoreIsFalseWhenTheLastPageIsExactlyFull) {
    ASSERT_TRUE(put(token_, root_id_, "a.txt", "a").has_value());
    ASSERT_TRUE(put(token_, root_id_, "b.txt", "b").has_value());

    // Exactly as many entries as the limit. The naive implementation --
    // "a full page means there is more" -- is wrong precisely here, and
    // sends the dashboard back for an empty page every time.
    const auto body = activity("?limit=2");
    EXPECT_EQ(body["activity"].size(), 2u);
    EXPECT_FALSE(body["has_more"].get<bool>());
    EXPECT_FALSE(body.contains("next"));
}

TEST_F(DashboardApiTest, ARenameShowsBothPathsAndNoDevice) {
    auto made = put(token_, root_id_, "old.txt", "x");
    ASSERT_TRUE(made.has_value());

    const nlohmann::json body{{"operation", "rename"},
                              {"file_id", made->file_id},
                              {"new_path", "new.txt"},
                              {"expected_generation", 0}};
    auto renamed = client_->post_json("/api/v1/sync/commit", body, generate_uuid(),
                                      bearer(token_));
    ASSERT_TRUE(renamed.has_value());
    ASSERT_EQ(renamed->status, 200) << renamed->body;

    const auto page = activity();
    ASSERT_GE(page["activity"].size(), 1u);
    const auto& newest = page["activity"][0];

    EXPECT_EQ(newest["event_type"].get<std::string>(), "rename");
    EXPECT_EQ(newest["path"].get<std::string>(), "new.txt");
    EXPECT_EQ(newest["old_path"].get<std::string>(), "old.txt");

    // A rename creates no version, so there is no device and no size to
    // report. Absent rather than null or zero: the feed records what
    // happened, and inventing an author would be worse than saying nothing.
    EXPECT_FALSE(newest.contains("device_name"));
    EXPECT_FALSE(newest.contains("size_bytes"));
}

TEST_F(DashboardApiTest, AHalfCursorIsRefused) {
    // Two of the three parts describe a position that does not exist.
    // Guessing the third would return a plausible, wrong page.
    auto response = client_->get("/api/v1/activity?before_at=123&before_seq=1", bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;
}

TEST_F(DashboardApiTest, AMalformedLimitIsRefusedRatherThanIgnored) {
    auto response = client_->get("/api/v1/activity?limit=plenty", bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;
}

TEST_F(DashboardApiTest, AnotherAccountsRootIsNotFound) {
    const auto stranger = register_account("nosy@example.com", "theirs");

    // Not 403: telling a stranger that a root id is real, just not theirs,
    // is more than they should be able to learn.
    auto response = client_->get("/api/v1/activity?sync_root_id=" + root_id_, bearer(stranger));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

TEST_F(DashboardApiTest, ActivityDoesNotLeakAnotherAccount) {
    ASSERT_TRUE(put(token_, root_id_, "private.txt", "secret").has_value());

    const auto stranger = register_account("other@example.com", "theirs");
    const auto body = activity("", stranger);
    EXPECT_TRUE(body["activity"].empty());
}

// --- reported errors --------------------------------------------------------

TEST_F(DashboardApiTest, AReportedErrorIsListed) {
    auto reported = report_error("the connection was reset");
    ASSERT_TRUE(reported.has_value());
    ASSERT_EQ(reported->status, 200) << reported->body;

    const auto body = errors();
    ASSERT_EQ(body["errors"].size(), 1u);

    const auto& only = body["errors"][0];
    EXPECT_EQ(only["operation"].get<std::string>(), "upload");
    EXPECT_EQ(only["kind"].get<std::string>(), "transport");
    EXPECT_EQ(only["message"].get<std::string>(), "the connection was reset");
    EXPECT_EQ(only["relative_path"].get<std::string>(), "stuck.txt");
    EXPECT_EQ(only["attempts"].get<int>(), 1);
    EXPECT_FALSE(only["resolved"].get<bool>());
}

TEST_F(DashboardApiTest, RepeatingAFailureBumpsTheCountInsteadOfAddingARow) {
    // This is the whole reason the table deduplicates. A device retrying a
    // doomed upload every few seconds must not be able to bury every other
    // error on the page.
    for (int i = 0; i < 5; ++i) {
        auto reported = report_error("attempt " + std::to_string(i));
        ASSERT_TRUE(reported.has_value());
        ASSERT_EQ(reported->status, 200) << reported->body;
    }

    const auto body = errors();
    ASSERT_EQ(body["errors"].size(), 1u);
    EXPECT_EQ(body["errors"][0]["attempts"].get<int>(), 5);

    // The newest message wins: the same failure can carry a different
    // detail each time, and the latest is the one worth reading.
    EXPECT_EQ(body["errors"][0]["message"].get<std::string>(), "attempt 4");
}

TEST_F(DashboardApiTest, DifferentFailuresAreDifferentRows) {
    ASSERT_TRUE(report_error("one", "a.txt").has_value());
    ASSERT_TRUE(report_error("two", "b.txt").has_value());
    ASSERT_TRUE(report_error("three", "a.txt", "download").has_value());
    ASSERT_TRUE(report_error("four", "a.txt", "upload", "local_io").has_value());

    const auto body = errors();
    EXPECT_EQ(body["errors"].size(), 4u);
}

TEST_F(DashboardApiTest, AnErrorWithNoPathDeduplicatesWithItself) {
    // The null-path case. Under PostgreSQL's default null semantics every
    // one of these would be a distinct row, because null never equals null.
    ASSERT_TRUE(report_error("pull failed", "", "pull").has_value());
    ASSERT_TRUE(report_error("pull failed again", "", "pull").has_value());

    const auto body = errors();
    ASSERT_EQ(body["errors"].size(), 1u);
    EXPECT_EQ(body["errors"][0]["attempts"].get<int>(), 2);
    EXPECT_FALSE(body["errors"][0].contains("relative_path"));
}

TEST_F(DashboardApiTest, AnErrorCanBeResolvedAndThenHidden) {
    auto reported = report_error("stuck");
    ASSERT_TRUE(reported.has_value());
    const auto id = (*reported->json())["id"].get<std::string>();

    auto cleared = client_->del("/api/v1/errors/" + id, bearer(token_));
    ASSERT_TRUE(cleared.has_value());
    ASSERT_EQ(cleared->status, 200) << cleared->body;
    EXPECT_TRUE((*cleared->json())["resolved"].get<bool>());

    EXPECT_TRUE(errors()["errors"].empty());
    EXPECT_EQ(errors("?include_resolved=true")["errors"].size(), 1u);
}

TEST_F(DashboardApiTest, ResolvingTwiceIsNotFound) {
    auto reported = report_error("stuck");
    ASSERT_TRUE(reported.has_value());
    const auto id = (*reported->json())["id"].get<std::string>();

    ASSERT_TRUE(client_->del("/api/v1/errors/" + id, bearer(token_)).has_value());

    auto again = client_->del("/api/v1/errors/" + id, bearer(token_));
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->status, 404) << again->body;
}

TEST_F(DashboardApiTest, AResolvedErrorHappeningAgainOpensAFreshRow) {
    auto first = report_error("stuck");
    ASSERT_TRUE(first.has_value());
    const auto id = (*first->json())["id"].get<std::string>();
    ASSERT_TRUE(client_->del("/api/v1/errors/" + id, bearer(token_)).has_value());

    auto second = report_error("stuck again");
    ASSERT_TRUE(second.has_value());

    // A new row with a count of one, not the old row resurrected with a
    // count of two. The user dealt with the first occurrence; the history
    // of that must not be rewritten.
    const auto body = errors();
    ASSERT_EQ(body["errors"].size(), 1u);
    EXPECT_EQ(body["errors"][0]["attempts"].get<int>(), 1);
    EXPECT_NE(body["errors"][0]["id"].get<std::string>(), id);
}

TEST_F(DashboardApiTest, AClientReportingSuccessClosesItsOwnError) {
    ASSERT_TRUE(report_error("the connection was reset").has_value());
    ASSERT_EQ(errors()["errors"].size(), 1u);

    const nlohmann::json recovery{{"status", "recovered"},
                                  {"operation", "upload"},
                                  {"kind", "transport"},
                                  {"sync_root_id", root_id_},
                                  {"relative_path", "stuck.txt"}};
    auto response = client_->post_json("/api/v1/errors", recovery, generate_uuid(),
                                       bearer(token_));
    ASSERT_TRUE(response.has_value());
    ASSERT_EQ(response->status, 200) << response->body;
    EXPECT_EQ((*response->json())["resolved"].get<int>(), 1);

    EXPECT_TRUE(errors()["errors"].empty());
}

TEST_F(DashboardApiTest, ReportingSuccessWithNothingToClearIsStillFine) {
    const nlohmann::json recovery{{"status", "recovered"},
                                  {"operation", "upload"},
                                  {"kind", "transport"},
                                  {"sync_root_id", root_id_},
                                  {"relative_path", "never-failed.txt"}};
    auto response = client_->post_json("/api/v1/errors", recovery, generate_uuid(),
                                       bearer(token_));
    ASSERT_TRUE(response.has_value());

    // The client is reporting a success. "There was no error to clear" is
    // the good case, not a failure of the request.
    EXPECT_EQ(response->status, 200) << response->body;
    EXPECT_EQ((*response->json())["resolved"].get<int>(), 0);
}

TEST_F(DashboardApiTest, EverythingCanBeDismissedAtOnce) {
    ASSERT_TRUE(report_error("one", "a.txt").has_value());
    ASSERT_TRUE(report_error("two", "b.txt").has_value());
    ASSERT_TRUE(report_error("three", "c.txt").has_value());

    auto cleared = client_->del("/api/v1/errors", bearer(token_));
    ASSERT_TRUE(cleared.has_value());
    ASSERT_EQ(cleared->status, 200) << cleared->body;
    EXPECT_EQ((*cleared->json())["resolved"].get<int>(), 3);

    EXPECT_TRUE(errors()["errors"].empty());
}

TEST_F(DashboardApiTest, AnErrorIsFiledAgainstTheCallersOwnDevice) {
    // Even though the body says nothing about a device, the row carries
    // one: it comes from the token. A client must not be able to make
    // another machine look broken.
    const auto second = login_device("dash@example.com", "desktop");
    ASSERT_TRUE(report_error("from the laptop", "a.txt", "upload", "transport", token_)
                    .has_value());
    ASSERT_TRUE(report_error("from the desktop", "a.txt", "upload", "transport", second)
                    .has_value());

    const auto body = errors();
    ASSERT_EQ(body["errors"].size(), 2u) << "the two devices were treated as one";

    std::set<std::string> devices;
    for (const auto& error : body["errors"]) {
        devices.insert(error["device_id"].get<std::string>());
    }
    EXPECT_EQ(devices.size(), 2u);
}

TEST_F(DashboardApiTest, AnUnknownKindIsRefused) {
    auto response = report_error("what", "a.txt", "upload", "gremlins");
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 422) << response->body;
}

TEST_F(DashboardApiTest, AnErrorAgainstAnotherAccountsRootIsNotFound) {
    const auto stranger = register_account("sneaky@example.com", "theirs");

    const nlohmann::json body{{"operation", "upload"},
                              {"kind", "transport"},
                              {"message", "pinning this on someone else"},
                              {"sync_root_id", root_id_}};
    auto response = client_->post_json("/api/v1/errors", body, generate_uuid(),
                                       bearer(stranger));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

TEST_F(DashboardApiTest, OpenErrorsShowOnTheOverview) {
    ASSERT_TRUE(report_error("one", "a.txt").has_value());
    ASSERT_TRUE(report_error("two", "b.txt").has_value());
    EXPECT_EQ(overview()["open_errors"].get<int>(), 2);

    ASSERT_TRUE(client_->del("/api/v1/errors", bearer(token_)).has_value());
    EXPECT_EQ(overview()["open_errors"].get<int>(), 0);
}

// --- restore ----------------------------------------------------------------

TEST_F(DashboardApiTest, AnOldVersionCanBeMadeCurrentAgain) {
    auto first = put(token_, root_id_, "notes.txt", "original");
    ASSERT_TRUE(first.has_value());
    auto second = put(token_, root_id_, "notes.txt", "replacement", first->version_id);
    ASSERT_TRUE(second.has_value());

    auto restored = client_->post_json("/api/v1/files/" + first->file_id + "/restore",
                                       nlohmann::json{{"version_id", first->version_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(restored.has_value());
    ASSERT_EQ(restored->status, 200) << restored->body;

    const auto body = restored->json();
    ASSERT_TRUE(body.has_value());

    // A NEW version carrying the old content, not the old version made
    // current again. Rewinding would throw away the version in between.
    EXPECT_EQ((*body)["version"]["version_number"].get<int>(), 3);
    EXPECT_NE((*body)["version"]["id"].get<std::string>(), first->version_id);
    EXPECT_EQ((*body)["file"]["current_version_id"].get<std::string>(),
              (*body)["version"]["id"].get<std::string>());
}

TEST_F(DashboardApiTest, RestoringKeepsTheHistoryItRestoredPast) {
    auto first = put(token_, root_id_, "notes.txt", "original");
    ASSERT_TRUE(first.has_value());
    auto second = put(token_, root_id_, "notes.txt", "replacement", first->version_id);
    ASSERT_TRUE(second.has_value());

    ASSERT_TRUE(client_
                    ->post_json("/api/v1/files/" + first->file_id + "/restore",
                                nlohmann::json{{"version_id", first->version_id}},
                                generate_uuid(), bearer(token_))
                    .has_value());

    auto listed = client_->get("/api/v1/files/" + first->file_id + "/versions", bearer(token_));
    ASSERT_TRUE(listed.has_value());
    const auto body = listed->json();
    ASSERT_TRUE(body.has_value());

    // All three: a restore is an append. The version that was restored past
    // is still there, so restoring was itself undoable.
    EXPECT_EQ((*body)["versions"].size(), 3u);
}

TEST_F(DashboardApiTest, RestoringCostsNoNewBytes) {
    auto first = put(token_, root_id_, "notes.txt", std::string(800, 'o'));
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(put(token_, root_id_, "notes.txt", std::string(400, 'n'), first->version_id)
                    .has_value());

    const auto before = overview()["stored_bytes"].get<std::int64_t>();

    ASSERT_TRUE(client_
                    ->post_json("/api/v1/files/" + first->file_id + "/restore",
                                nlohmann::json{{"version_id", first->version_id}},
                                generate_uuid(), bearer(token_))
                    .has_value());

    // The blob was already stored and already referenced. A restore adds a
    // reference, not a copy.
    EXPECT_EQ(overview()["stored_bytes"].get<std::int64_t>(), before);
    EXPECT_EQ(overview()["versions"].get<int>(), 3);
}

TEST_F(DashboardApiTest, ARestoreAppearsOnTheFeedAsAnUpdate) {
    auto first = put(token_, root_id_, "notes.txt", "original");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(put(token_, root_id_, "notes.txt", "replacement", first->version_id).has_value());

    auto restored = client_->post_json("/api/v1/files/" + first->file_id + "/restore",
                                       nlohmann::json{{"version_id", first->version_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(restored.has_value());
    const auto event_seq = (*restored->json())["event_seq"].get<std::int64_t>();

    auto page = client_->get("/api/v1/sync/changes?sync_root_id=" + root_id_ + "&cursor=" +
                                 std::to_string(event_seq - 1),
                             bearer(token_));
    ASSERT_TRUE(page.has_value());
    const auto body = page->json();
    ASSERT_TRUE(body.has_value());
    ASSERT_GE((*body)["events"].size(), 1u);

    // An update, not an event type of its own. To every other device this
    // is new content at a known path, which is what an update already means.
    EXPECT_EQ((*body)["events"][0]["event_type"].get<std::string>(), "update");
    EXPECT_EQ((*body)["events"][0]["path"].get<std::string>(), "notes.txt");
}

TEST_F(DashboardApiTest, RestoringTheCurrentVersionIsRefused) {
    auto only = put(token_, root_id_, "notes.txt", "original");
    ASSERT_TRUE(only.has_value());

    auto response = client_->post_json("/api/v1/files/" + only->file_id + "/restore",
                                       nlohmann::json{{"version_id", only->version_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 409) << response->body;
}

TEST_F(DashboardApiTest, AVersionOfAnotherFileCannotBeGraftedOn) {
    auto one = put(token_, root_id_, "one.txt", "content one");
    ASSERT_TRUE(one.has_value());
    auto two = put(token_, root_id_, "two.txt", "content two");
    ASSERT_TRUE(two.has_value());

    // Both are the caller's own, so ownership is not what refuses this. The
    // version simply does not belong to that file, and without the check
    // one file's content would land on the other's path.
    auto response = client_->post_json("/api/v1/files/" + one->file_id + "/restore",
                                       nlohmann::json{{"version_id", two->version_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

TEST_F(DashboardApiTest, AnotherAccountCannotRestore) {
    auto first = put(token_, root_id_, "notes.txt", "original");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(put(token_, root_id_, "notes.txt", "replacement", first->version_id).has_value());

    const auto stranger = register_account("thief@example.com", "theirs");
    auto response = client_->post_json("/api/v1/files/" + first->file_id + "/restore",
                                       nlohmann::json{{"version_id", first->version_id}},
                                       generate_uuid(), bearer(stranger));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

TEST_F(DashboardApiTest, ADeletedFileCannotBeRestoredThisWay) {
    auto made = put(token_, root_id_, "gone.txt", "bye");
    ASSERT_TRUE(made.has_value());
    ASSERT_TRUE(client_->del("/api/v1/files/" + made->file_id, bearer(token_)).has_value());

    // Undeleting has to prove the path is still free, which restore does
    // not do. Refusing beats resurrecting a file onto an occupied path.
    auto response = client_->post_json("/api/v1/files/" + made->file_id + "/restore",
                                       nlohmann::json{{"version_id", made->version_id}},
                                       generate_uuid(), bearer(token_));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 404) << response->body;
}

}  // namespace syncbox::testing
