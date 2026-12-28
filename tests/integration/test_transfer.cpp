/// @file
/// Chunked transfer end to end: a real HTTP server over a real PostgreSQL,
/// driven by the real client (spec 18.2).
///
/// Nothing here is mocked. The point of M5 is that two independently written
/// halves -- a server that accepts chunks and a client that sends them --
/// agree about chunk boundaries, digests, resume and idempotency. A test
/// with a fake server on either side would pass while they disagreed.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "db_fixture.hpp"

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/db/repositories.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/transfer/downloader.hpp"
#include "syncbox/transfer/uploader.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::testing {
namespace {

/// Small on purpose. A 4 MiB default would make a multi-chunk test move
/// tens of megabytes to prove something the arithmetic already settles; the
/// behaviour under test is "more than one chunk", not "a large file".
constexpr std::uint32_t kTestChunkSize = 1024;

std::string random_content(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::string content;
    content.reserve(size);
    // Not compressible and not repeating, so a chunk written at the wrong
    // offset produces a different hash rather than the same bytes.
    while (content.size() < size) {
        const auto value = rng();
        const auto* bytes = reinterpret_cast<const char*>(&value);
        content.append(bytes, std::min<std::size_t>(sizeof(value), size - content.size()));
    }
    return content;
}

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

/// The whole server stack, bound to an ephemeral port, over the fixture's
/// freshly migrated database.
class TransferTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        if (::testing::Test::IsSkipped()) return;

        work_ = std::filesystem::temp_directory_path() / ("syncbox-xfer-" + generate_uuid());
        std::filesystem::create_directories(work_);

        auto opened = storage::BlobStore::open(work_ / "storage");
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        store_ = std::make_shared<storage::BlobStore>(std::move(*opened));

        auth::AuthConfig auth_config;
        auth_config.jwt_secret = std::string(48, 'k');
        auth_ = std::make_shared<auth::AuthService>(pool_, auth_config);

        transfer::TransferConfig transfer_config;
        transfer_config.chunk_size = kTestChunkSize;
        transfer_config.max_file_bytes = 8u * 1024u * 1024u;
        uploads_ = std::make_shared<transfer::UploadService>(pool_, store_, transfer_config);

        auto router = std::make_shared<http::Router>();
        routes::register_auth_routes(*router, auth_);
        routes::register_sync_root_routes(*router, auth_, pool_);
        routes::register_transfer_routes(*router, auth_, uploads_);

        http::ServerConfig server_config;
        server_config.port = 0;
        server_config.threads = 2;
        server_config.shutdown_grace = std::chrono::seconds{2};
        server_ = std::make_unique<http::HttpServer>(server_config, router);

        auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();

        net::ClientConfig client_config;
        client_config.port = server_->local_port();
        client_config.request_timeout = std::chrono::seconds{30};
        client_ = std::make_unique<net::HttpClient>(client_config);

        register_account();
        create_sync_root();
    }

    void TearDown() override {
        client_.reset();
        if (server_) server_->stop();
        server_.reset();
        uploads_.reset();
        auth_.reset();
        store_.reset();

        std::error_code ignored;
        std::filesystem::remove_all(work_, ignored);

        DatabaseTest::TearDown();
    }

    void register_account() {
        const nlohmann::json body{{"email", "transfer@example.com"},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", "test-device"},
                                  {"platform", "windows"}};

        auto response = client_->post_json("/api/v1/auth/register", body, generate_uuid());
        ASSERT_TRUE(response.has_value()) << response.error().message;
        ASSERT_EQ(response->status, 201) << response->body;

        const auto json = response->json();
        ASSERT_TRUE(json.has_value());
        token_ = (*json)["access_token"].get<std::string>();
        ASSERT_FALSE(token_.empty());
    }

    void create_sync_root() {
        auto response = client_->post_json("/api/v1/sync-roots", nlohmann::json{{"name", "docs"}},
                                           generate_uuid(), authorized());
        ASSERT_TRUE(response.has_value()) << response.error().message;
        ASSERT_EQ(response->status, 201) << response->body;

        const auto json = response->json();
        ASSERT_TRUE(json.has_value());
        root_id_ = (*json)["id"].get<std::string>();
    }

    [[nodiscard]] syncbox::HeaderMap authorized() const {
        syncbox::HeaderMap headers;
        headers["Authorization"] = "Bearer " + token_;
        return headers;
    }

    /// Writes @p content locally and uploads it, returning the outcome.
    [[nodiscard]] Expected<transfer::UploadOutcome, transfer::UploadError> upload(
        const std::string& remote_path, const std::string& content,
        std::optional<std::string> base = std::nullopt) {
        const auto local = work_ / ("local-" + generate_uuid() + ".bin");
        write_file(local, content);

        transfer::Uploader uploader{*client_, token_};

        transfer::UploadRequest request;
        request.sync_root_id = root_id_;
        request.relative_path = remote_path;
        request.local_path = local;
        request.base_version_id = std::move(base);
        return uploader.upload(request);
    }

    std::filesystem::path work_;
    std::shared_ptr<storage::BlobStore> store_;
    std::shared_ptr<auth::AuthService> auth_;
    std::shared_ptr<transfer::UploadService> uploads_;
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<net::HttpClient> client_;
    std::string token_;
    std::string root_id_;
};

}  // namespace

// --- the happy path ---------------------------------------------------------

TEST_F(TransferTest, UploadsAFileSmallerThanOneChunk) {
    const std::string content = "a short file";

    auto result = upload("notes.txt", content);
    ASSERT_TRUE(result.has_value())
        << to_string(result.error().kind) << ": " << result.error().message;

    EXPECT_EQ(result->chunk_count, 1);
    EXPECT_EQ(result->chunks_sent, 1);
    EXPECT_EQ(result->size_bytes, content.size());
    EXPECT_EQ(result->content_hash, utilities::sha256_string(content));
    EXPECT_FALSE(result->version_id.empty());
    EXPECT_FALSE(result->deduplicated);
}

TEST_F(TransferTest, UploadsAFileSpanningManyChunks) {
    // Deliberately not a multiple of the chunk size: the last chunk is short,
    // which is where an off-by-one would show.
    const std::string content = random_content(kTestChunkSize * 5 + 137, 1);

    auto result = upload("big.bin", content);
    ASSERT_TRUE(result.has_value())
        << to_string(result.error().kind) << ": " << result.error().message;

    EXPECT_EQ(result->chunk_count, 6);
    EXPECT_EQ(result->chunks_sent, 6);
    EXPECT_EQ(result->size_bytes, content.size());
    EXPECT_EQ(result->content_hash, utilities::sha256_string(content));
}

TEST_F(TransferTest, UploadsAnEmptyFileWithNoChunks) {
    auto result = upload("empty.txt", "");
    ASSERT_TRUE(result.has_value())
        << to_string(result.error().kind) << ": " << result.error().message;

    EXPECT_EQ(result->chunk_count, 0);
    EXPECT_EQ(result->chunks_sent, 0);
    EXPECT_EQ(result->size_bytes, 0u);
    EXPECT_FALSE(result->version_id.empty());
}

TEST_F(TransferTest, DownloadsWhatWasUploaded) {
    const std::string content = random_content(kTestChunkSize * 3 + 11, 2);

    auto uploaded = upload("round-trip.bin", content);
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    const auto destination = work_ / "downloaded.bin";

    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = uploaded->version_id;
    request.destination = destination;
    request.expected_hash = uploaded->content_hash;

    auto result = downloader.download(request);
    ASSERT_TRUE(result.has_value())
        << to_string(result.error().kind) << ": " << result.error().message;

    EXPECT_EQ(result->size_bytes, content.size());
    EXPECT_EQ(result->content_hash, utilities::sha256_string(content));
    EXPECT_FALSE(result->replaced_existing);
    EXPECT_EQ(read_file(destination), content);
}

TEST_F(TransferTest, ASecondVersionReplacesTheFirstOnlyWithTheRightBase) {
    const std::string first = "version one";
    auto one = upload("tracked.txt", first);
    ASSERT_TRUE(one.has_value()) << one.error().message;

    auto two = upload("tracked.txt", "version two", one->version_id);
    ASSERT_TRUE(two.has_value())
        << to_string(two.error().kind) << ": " << two.error().message;
    EXPECT_EQ(two->file_id, one->file_id);
    EXPECT_NE(two->version_id, one->version_id);
}

// --- deduplication (ADR-009) ------------------------------------------------

TEST_F(TransferTest, IdenticalContentAtAnotherPathTransfersNothing) {
    const std::string content = random_content(kTestChunkSize * 2, 3);

    auto first = upload("original.bin", content);
    ASSERT_TRUE(first.has_value()) << first.error().message;
    EXPECT_EQ(first->chunks_sent, 2);

    auto second = upload("copy.bin", content);
    ASSERT_TRUE(second.has_value())
        << to_string(second.error().kind) << ": " << second.error().message;

    EXPECT_TRUE(second->deduplicated);
    EXPECT_EQ(second->chunks_sent, 0) << "the server already had these bytes";
    EXPECT_FALSE(second->version_id.empty());
    EXPECT_NE(second->file_id, first->file_id);
}

TEST_F(TransferTest, DeduplicatedContentIsStillDownloadable) {
    const std::string content = "shared across two paths";

    auto first = upload("a.txt", content);
    ASSERT_TRUE(first.has_value()) << first.error().message;
    auto second = upload("b.txt", content);
    ASSERT_TRUE(second.has_value()) << second.error().message;
    ASSERT_TRUE(second->deduplicated);

    const auto destination = work_ / "from-dedup.txt";

    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = second->version_id;
    request.destination = destination;

    auto result = downloader.download(request);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(read_file(destination), content);
}

TEST_F(TransferTest, ACommittedSessionReportsNothingMissing) {
    // The deduplicating create commits the session without ever receiving a
    // chunk. If it still listed the chunks it never got as "missing", a
    // client would try to send them and every PUT would be refused with 409.
    const std::string content = random_content(kTestChunkSize * 2, 11);

    auto first = upload("listed-a.bin", content);
    ASSERT_TRUE(first.has_value()) << first.error().message;

    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "listed-b.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    ASSERT_EQ(opened->status, 200) << opened->body;

    const auto json = opened->json();
    ASSERT_TRUE(json.has_value());
    EXPECT_EQ((*json)["status"].get<std::string>(), "committed");
    EXPECT_TRUE((*json)["deduplicated"].get<bool>());
    EXPECT_TRUE((*json)["missing_chunks"].get<std::vector<int>>().empty())
        << "a committed session asked for chunks it will refuse";
}

// --- resume and idempotency (spec 16.3, 17.3) -------------------------------

TEST_F(TransferTest, AnInterruptedUploadResumesFromWhatTheServerHas) {
    const std::string content = random_content(kTestChunkSize * 4, 4);
    const std::string hash = utilities::sha256_string(content);

    // Open the session and send only the first two chunks, as a client that
    // died halfway would have left it.
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "resumed.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", hash}};

    const std::string key = generate_uuid();
    auto opened = client_->post_json("/api/v1/uploads", create, key, authorized());
    ASSERT_TRUE(opened.has_value()) << opened.error().message;
    ASSERT_EQ(opened->status, 201) << opened->body;

    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    for (int index = 0; index < 2; ++index) {
        const std::string chunk = content.substr(static_cast<std::size_t>(index) * kTestChunkSize,
                                                 kTestChunkSize);
        auto headers = authorized();
        headers["Content-SHA256"] = utilities::sha256_string(chunk);

        auto put = client_->put_bytes(
            "/api/v1/uploads/" + session + "/chunks/" + std::to_string(index), chunk, headers);
        ASSERT_TRUE(put.has_value()) << put.error().message;
        ASSERT_EQ(put->status, 200) << put->body;
    }

    // Progress must say exactly what is left.
    auto progress = client_->get("/api/v1/uploads/" + session, authorized());
    ASSERT_TRUE(progress.has_value());
    ASSERT_EQ(progress->status, 200) << progress->body;

    const auto missing = (*progress->json())["missing_chunks"].get<std::vector<int>>();
    ASSERT_EQ(missing.size(), 2u);
    EXPECT_EQ(missing[0], 2);
    EXPECT_EQ(missing[1], 3);

    // Now the real client, with the same idempotency key: it must find this
    // session rather than open a second one, and send only chunks 2 and 3.
    const auto local = work_ / "resumed-source.bin";
    write_file(local, content);

    transfer::Uploader uploader{*client_, token_};
    transfer::UploadRequest request;
    request.sync_root_id = root_id_;
    request.relative_path = "resumed.bin";
    request.local_path = local;
    request.idempotency_key = key;

    auto finished = uploader.upload(request);
    ASSERT_TRUE(finished.has_value())
        << to_string(finished.error().kind) << ": " << finished.error().message;

    EXPECT_EQ(finished->session_id, session) << "a second session was opened";
    EXPECT_EQ(finished->chunks_sent, 2) << "chunks already held were sent again";
    EXPECT_EQ(finished->content_hash, hash);
}

TEST_F(TransferTest, CompletingTwiceReturnsTheSameVersion) {
    const std::string content = "completed more than once";

    auto first = upload("idempotent.txt", content);
    ASSERT_TRUE(first.has_value()) << first.error().message;

    // Replay the completion of the very same session.
    auto again = client_->post_json("/api/v1/uploads/" + first->session_id + "/complete",
                                    nlohmann::json::object(), generate_uuid(), authorized());
    ASSERT_TRUE(again.has_value()) << again.error().message;
    ASSERT_EQ(again->status, 200) << again->body;

    const auto json = again->json();
    ASSERT_TRUE(json.has_value());
    EXPECT_EQ((*json)["version"]["id"].get<std::string>(), first->version_id)
        << "a second version was created by replaying complete";
}

TEST_F(TransferTest, ReplayingCreateReturnsTheSameSession) {
    const std::string content = "created more than once";
    const nlohmann::json body{{"sync_root_id", root_id_},
                              {"relative_path", "replayed.txt"},
                              {"size_bytes", content.size()},
                              {"content_hash", utilities::sha256_string(content)}};

    const std::string key = generate_uuid();

    auto first = client_->post_json("/api/v1/uploads", body, key, authorized());
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(first->status, 201) << first->body;

    auto second = client_->post_json("/api/v1/uploads", body, key, authorized());
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ(second->status, 201) << second->body;

    EXPECT_EQ((*first->json())["upload_session_id"], (*second->json())["upload_session_id"]);
}

TEST_F(TransferTest, ResendingAChunkIsAcceptedRatherThanRefused) {
    const std::string content = random_content(kTestChunkSize * 2, 5);
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "resent.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    const std::string chunk = content.substr(0, kTestChunkSize);
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", chunk,
                                      authorized());
        ASSERT_TRUE(put.has_value());
        EXPECT_EQ(put->status, 200) << put->body;
    }

    auto progress = client_->get("/api/v1/uploads/" + session, authorized());
    ASSERT_TRUE(progress.has_value());
    EXPECT_EQ((*progress->json())["received_chunks"].get<int>(), 1)
        << "a resent chunk was counted twice";
}

// --- refusals ---------------------------------------------------------------

TEST_F(TransferTest, AChunkThatDoesNotMatchItsDigestIsRefused) {
    const std::string content = random_content(kTestChunkSize * 2, 6);
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "corrupt.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    std::string chunk = content.substr(0, kTestChunkSize);
    auto headers = authorized();
    headers["Content-SHA256"] = utilities::sha256_string(chunk);
    chunk[0] = static_cast<char>(chunk[0] ^ 0xFF);  // Corrupt it after the digest was taken.

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", chunk, headers);
    ASSERT_TRUE(put.has_value());
    EXPECT_EQ(put->status, 422) << put->body;

    // And nothing was recorded.
    auto progress = client_->get("/api/v1/uploads/" + session, authorized());
    ASSERT_TRUE(progress.has_value());
    EXPECT_EQ((*progress->json())["received_chunks"].get<int>(), 0);
}

TEST_F(TransferTest, AChunkOfTheWrongLengthIsRefused) {
    const std::string content = random_content(kTestChunkSize * 2, 7);
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "short.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0",
                                 content.substr(0, 10), authorized());
    ASSERT_TRUE(put.has_value());
    EXPECT_EQ(put->status, 422) << put->body;
}

TEST_F(TransferTest, AChunkIndexOutsideTheUploadIsRefused) {
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "one-chunk.bin"},
                                {"size_bytes", 10},
                                {"content_hash", utilities::sha256_string("ten bytes!")}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/5", "ten bytes!",
                                 authorized());
    ASSERT_TRUE(put.has_value());
    EXPECT_EQ(put->status, 404) << put->body;
}

TEST_F(TransferTest, ContentThatDoesNotMatchItsDeclaredHashNeverBecomesAVersion) {
    const std::string real = random_content(kTestChunkSize, 8);
    const std::string claimed = utilities::sha256_string("something else entirely");

    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "lying.bin"},
                                {"size_bytes", real.size()},
                                {"content_hash", claimed}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    ASSERT_EQ(opened->status, 201) << opened->body;
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    // No Content-SHA256, so the lie survives until assembly.
    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", real, authorized());
    ASSERT_TRUE(put.has_value());
    ASSERT_EQ(put->status, 200) << put->body;

    auto completed = client_->post_json("/api/v1/uploads/" + session + "/complete",
                                        nlohmann::json::object(), generate_uuid(), authorized());
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(completed->status, 422) << completed->body;

    // No file was created at that path.
    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());
    pqxx::work tx{**lease};
    auto found = db::files::find_active_by_path(tx, root_id_, "lying.bin");
    ASSERT_TRUE(found.has_value());
    EXPECT_FALSE(found->has_value()) << "a failed upload left a file behind";
}

TEST_F(TransferTest, AnUploadThatFailsAtCommitDoesNotLeaveItsChunksOnDisk) {
    // A multi-gigabyte upload that loses a stale-base race would otherwise
    // hold its chunks until the reaper's timeout -- a day of storage for a
    // request that already failed.
    auto first = upload("left-behind.txt", "the original");
    ASSERT_TRUE(first.has_value()) << first.error().message;
    auto second = upload("left-behind.txt", "a newer edit", first->version_id);
    ASSERT_TRUE(second.has_value()) << second.error().message;

    const std::string content = "an edit from a device that never saw the second";
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "left-behind.txt"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)},
                                {"base_version_id", first->version_id}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    ASSERT_EQ(opened->status, 201) << opened->body;
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0", content,
                                  authorized());
    ASSERT_TRUE(put.has_value());
    ASSERT_EQ(put->status, 200) << put->body;
    ASSERT_TRUE(store_->has_chunk(session, 0));

    auto completed = client_->post_json("/api/v1/uploads/" + session + "/complete",
                                        nlohmann::json::object(), generate_uuid(), authorized());
    ASSERT_TRUE(completed.has_value());
    ASSERT_EQ(completed->status, 409) << completed->body;

    EXPECT_FALSE(store_->has_chunk(session, 0))
        << "a session that failed at commit kept its chunks";
}

TEST_F(TransferTest, CompletingBeforeEveryChunkArrivedIsRefused) {
    const std::string content = random_content(kTestChunkSize * 3, 9);
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "incomplete.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0",
                                 content.substr(0, kTestChunkSize), authorized());
    ASSERT_TRUE(put.has_value());
    ASSERT_EQ(put->status, 200);

    auto completed = client_->post_json("/api/v1/uploads/" + session + "/complete",
                                        nlohmann::json::object(), generate_uuid(), authorized());
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(completed->status, 409) << completed->body;

    // The session stays open, so the client can go on sending.
    auto progress = client_->get("/api/v1/uploads/" + session, authorized());
    ASSERT_TRUE(progress.has_value());
    EXPECT_EQ((*progress->json())["status"].get<std::string>(), "open");
}

TEST_F(TransferTest, AStaleBaseIsRefusedRatherThanOverwriting) {
    auto first = upload("contested.txt", "the original");
    ASSERT_TRUE(first.has_value()) << first.error().message;

    auto second = upload("contested.txt", "a newer edit", first->version_id);
    ASSERT_TRUE(second.has_value()) << second.error().message;

    // A third upload still naming the FIRST version as its base: that device
    // never saw the second edit.
    auto stale = upload("contested.txt", "an edit from a stale device", first->version_id);
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error().kind, transfer::UploadFailure::Conflict);
    EXPECT_EQ(stale.error().status, 409);
}

TEST_F(TransferTest, APathOutsideTheSyncRootIsRefused) {
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "../../etc/passwd"},
                                {"size_bytes", 4},
                                {"content_hash", utilities::sha256_string("evil")}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(opened->status, 422) << opened->body;
}

TEST_F(TransferTest, AFileBeyondTheConfiguredLimitIsRefused) {
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "huge.bin"},
                                {"size_bytes", 9ull * 1024ull * 1024ull},
                                {"content_hash", std::string(64, 'a')}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(opened->status, 413) << opened->body;
}

TEST_F(TransferTest, AnotherUsersSyncRootIsNotFound) {
    const nlohmann::json create{{"sync_root_id", generate_uuid()},
                                {"relative_path", "sneaky.txt"},
                                {"size_bytes", 4},
                                {"content_hash", utilities::sha256_string("test")}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    EXPECT_EQ(opened->status, 404) << opened->body;
}

TEST_F(TransferTest, EveryTransferEndpointRequiresAToken) {
    auto created = client_->post_json("/api/v1/uploads", nlohmann::json::object(),
                                      generate_uuid());
    ASSERT_TRUE(created.has_value());
    EXPECT_EQ(created->status, 401);

    auto progress = client_->get("/api/v1/uploads/" + generate_uuid());
    ASSERT_TRUE(progress.has_value());
    EXPECT_EQ(progress->status, 401);

    auto downloaded = client_->get("/api/v1/downloads/" + generate_uuid());
    ASSERT_TRUE(downloaded.has_value());
    EXPECT_EQ(downloaded->status, 401);
}

// --- cancellation -----------------------------------------------------------

TEST_F(TransferTest, ACancelledSessionAcceptsNothingMore) {
    const std::string content = random_content(kTestChunkSize * 2, 10);
    const nlohmann::json create{{"sync_root_id", root_id_},
                                {"relative_path", "abandoned.bin"},
                                {"size_bytes", content.size()},
                                {"content_hash", utilities::sha256_string(content)}};

    auto opened = client_->post_json("/api/v1/uploads", create, generate_uuid(), authorized());
    ASSERT_TRUE(opened.has_value());
    const auto session = (*opened->json())["upload_session_id"].get<std::string>();

    auto put = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/0",
                                 content.substr(0, kTestChunkSize), authorized());
    ASSERT_TRUE(put.has_value());
    ASSERT_EQ(put->status, 200);

    auto cancelled = client_->del("/api/v1/uploads/" + session, authorized());
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled->status, 204) << cancelled->body;

    auto again = client_->put_bytes("/api/v1/uploads/" + session + "/chunks/1",
                                   content.substr(kTestChunkSize), authorized());
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->status, 409) << again->body;

    EXPECT_FALSE(store_->has_chunk(session, 0)) << "cancelling left the chunks on disk";
}

TEST_F(TransferTest, ACommittedSessionCannotBeCancelled) {
    auto uploaded = upload("final.txt", "already committed");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    auto cancelled = client_->del("/api/v1/uploads/" + uploaded->session_id, authorized());
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled->status, 409) << cancelled->body;
}

// --- downloads (spec 12.4) --------------------------------------------------

TEST_F(TransferTest, AFailedVerificationLeavesTheDestinationUntouched) {
    auto uploaded = upload("precious.txt", "the new content");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    const auto destination = work_ / "precious.txt";
    const std::string original = "DO NOT LOSE THIS";
    write_file(destination, original);

    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = uploaded->version_id;
    request.destination = destination;
    // An expectation the content cannot satisfy.
    request.expected_hash = std::string(64, 'f');

    auto result = downloader.download(request);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, transfer::DownloadFailure::HashMismatch);

    EXPECT_EQ(read_file(destination), original)
        << "a download that failed verification replaced the existing file";
}

TEST_F(TransferTest, NoPartialFilesAreLeftBesideTheDestination) {
    auto uploaded = upload("tidy.txt", "content");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    const auto directory = work_ / "tidy";
    std::filesystem::create_directories(directory);

    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = uploaded->version_id;
    request.destination = directory / "tidy.txt";
    request.expected_hash = std::string(64, 'f');

    auto result = downloader.download(request);
    ASSERT_FALSE(result.has_value());

    int leftovers = 0;
    for (const auto& entry : std::filesystem::directory_iterator{directory}) {
        ++leftovers;
        ADD_FAILURE() << "left behind: " << entry.path().filename().string();
    }
    EXPECT_EQ(leftovers, 0);
}

TEST_F(TransferTest, DownloadReplacesAnExistingFileAtomically) {
    auto uploaded = upload("replaced.txt", "the replacement");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    const auto destination = work_ / "replaced.txt";
    write_file(destination, "the old content");

    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = uploaded->version_id;
    request.destination = destination;

    auto result = downloader.download(request);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->replaced_existing);
    EXPECT_EQ(read_file(destination), "the replacement");
}

TEST_F(TransferTest, AnUnknownVersionIsNotFound) {
    transfer::Downloader downloader{*client_, token_};
    transfer::DownloadRequest request;
    request.version_id = generate_uuid();
    request.destination = work_ / "nothing.bin";

    auto result = downloader.download(request);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, transfer::DownloadFailure::NotFound);
    EXPECT_FALSE(std::filesystem::exists(request.destination));
}

TEST_F(TransferTest, AnotherUsersVersionIsNotFound) {
    auto uploaded = upload("mine.txt", "my content");
    ASSERT_TRUE(uploaded.has_value()) << uploaded.error().message;

    // A second account, with its own token.
    const nlohmann::json body{{"email", "intruder@example.com"},
                              {"password", "another-long-enough-password"},
                              {"device_name", "other"},
                              {"platform", "linux"}};
    auto registered = client_->post_json("/api/v1/auth/register", body, generate_uuid());
    ASSERT_TRUE(registered.has_value());
    ASSERT_EQ(registered->status, 201) << registered->body;
    const auto other_token = (*registered->json())["access_token"].get<std::string>();

    transfer::Downloader downloader{*client_, other_token};
    transfer::DownloadRequest request;
    request.version_id = uploaded->version_id;
    request.destination = work_ / "stolen.txt";

    auto result = downloader.download(request);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, transfer::DownloadFailure::NotFound)
        << "one user could read another's content";
}

// --- the change feed (ADR-006) ----------------------------------------------

TEST_F(TransferTest, CommittingAnUploadAppendsAChangeEvent) {
    auto first = upload("feed.txt", "first");
    ASSERT_TRUE(first.has_value()) << first.error().message;
    auto second = upload("feed.txt", "second", first->version_id);
    ASSERT_TRUE(second.has_value()) << second.error().message;

    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());
    pqxx::work tx{**lease};

    auto events = db::change_events::after(tx, root_id_, 0, 100);
    ASSERT_TRUE(events.has_value()) << events.error().message;
    ASSERT_EQ(events->size(), 2u);

    EXPECT_EQ((*events)[0].event_type, models::ChangeEventType::Create);
    EXPECT_EQ((*events)[0].path, "feed.txt");
    EXPECT_EQ((*events)[0].version_id, first->version_id);

    EXPECT_EQ((*events)[1].event_type, models::ChangeEventType::Update);
    EXPECT_EQ((*events)[1].version_id, second->version_id);
    EXPECT_GT((*events)[1].event_seq, (*events)[0].event_seq);
}

TEST_F(TransferTest, TheBlobRefcountMatchesTheNumberOfVersions) {
    const std::string content = "counted content";
    const std::string hash = utilities::sha256_string(content);

    auto first = upload("count-a.txt", content);
    ASSERT_TRUE(first.has_value()) << first.error().message;
    auto second = upload("count-b.txt", content);
    ASSERT_TRUE(second.has_value()) << second.error().message;

    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());
    pqxx::work tx{**lease};

    const auto row = tx.exec(
        "SELECT b.refcount, (SELECT count(*) FROM file_versions v "
        "                    WHERE v.user_id = b.user_id AND v.content_hash = b.content_hash) "
        "FROM blobs b WHERE b.content_hash = $1",
        pqxx::params{hash});

    ASSERT_EQ(row.size(), 1u);
    EXPECT_EQ(row[0][0].as<std::int64_t>(), 2);
    EXPECT_EQ(row[0][0].as<std::int64_t>(), row[0][1].as<std::int64_t>());
}

}  // namespace syncbox::testing
