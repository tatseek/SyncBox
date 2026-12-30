#pragma once

/// @file
/// Shared setup for system tests (spec 18.3).
///
/// A system test runs several client instances against one server, over real
/// sockets, a real PostgreSQL and real files on disk. The difference from the
/// integration suite is what is allowed to move: here the server can be taken
/// away and brought back, a device can go offline and return, and a directory
/// can be made unwritable. The assertions are about what ends up on disk
/// afterwards, because that is the only level at which "the devices agree" is
/// a statement about the product rather than about one of its layers.
///
/// Skipped, not failed, when no database is configured -- same rule as the
/// integration suite, for the same reason.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "../integration/db_fixture.hpp"
#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/insight/insight_service.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/insight_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/sync_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/state/local_store.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/sync/engine.hpp"
#include "syncbox/sync/sync_service.hpp"
#include "syncbox/transfer/upload_service.hpp"
#include "syncbox/utilities/header_map.hpp"

namespace syncbox::testing {

/// One simulated machine: its own directory, state database, HTTP client and
/// engine. Separate instances share nothing but the server.
struct SystemDevice {
    std::string name;
    std::filesystem::path root;
    std::unique_ptr<state::LocalStore> store;
    std::unique_ptr<net::HttpClient> client;
    std::unique_ptr<sync::Engine> engine;

    /// Paths, not strings. On Windows a std::filesystem::path built from a
    /// narrow string is interpreted in the active code page, so passing UTF-8
    /// bytes through here would create a file with a mangled name and the
    /// Unicode fixture would be testing nothing. Callers with a non-ASCII
    /// name build the path from a u8string, where the encoding is defined.
    [[nodiscard]] std::filesystem::path at(const std::filesystem::path& relative) const {
        return root / relative;
    }

    void write(const std::filesystem::path& relative, std::string_view content) const {
        const auto path = at(relative);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    [[nodiscard]] std::string read(const std::filesystem::path& relative) const {
        std::ifstream in{at(relative), std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    }

    [[nodiscard]] bool has(const std::filesystem::path& relative) const {
        return std::filesystem::exists(at(relative));
    }

    /// A pass that is expected to succeed.
    sync::PassStats sync() const {
        auto pass = engine->run_once();
        EXPECT_TRUE(pass.has_value())
            << (pass ? std::string{}
                     : std::string{to_string(pass.error().kind)} + ": " + pass.error().message);
        return pass ? *pass : sync::PassStats{};
    }

    /// A pass that may fail, for the tests whose subject is the failure.
    [[nodiscard]] Expected<sync::PassStats, sync::EngineError> try_sync() const {
        return engine->run_once();
    }

    /// Passes until nothing moves, so a scenario does not depend on how many
    /// rounds convergence happens to need. Bounded, so a livelock fails the
    /// test instead of hanging the suite.
    sync::PassStats settle(int max_passes = 6) const {
        sync::PassStats last;
        for (int attempt = 0; attempt < max_passes; ++attempt) {
            last = sync();
            if (last.idle()) return last;
        }
        ADD_FAILURE() << name << " did not settle within " << max_passes << " passes";
        return last;
    }
};

class SystemTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        // Skipped means no database configured; a fatal failure means there
        // is one and it did not work. Either way there is nothing to set up,
        // and starting a server on top of a half-built fixture only buries
        // the real error under a second one.
        if (::testing::Test::IsSkipped() || ::testing::Test::HasFatalFailure()) return;

        work_ = std::filesystem::temp_directory_path() / ("syncbox-system-" + generate_uuid());
        std::filesystem::create_directories(work_);

        auto opened = storage::BlobStore::open(work_ / "storage");
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        blobs_ = std::make_shared<storage::BlobStore>(std::move(*opened));

        auth::AuthConfig auth_config;
        auth_config.jwt_secret = std::string(48, 's');
        auth_ = std::make_shared<auth::AuthService>(pool_, auth_config);

        // A small chunk so an ordinary test file still spans many chunks and
        // "interrupted halfway" is a real state rather than a hypothesis.
        transfer::TransferConfig transfer_config;
        transfer_config.chunk_size = 4096;
        uploads_ = std::make_shared<transfer::UploadService>(pool_, blobs_, transfer_config);
        sync_ = std::make_shared<sync::SyncService>(pool_);
        insight_ = std::make_shared<insight::InsightService>(pool_);

        router_ = std::make_shared<http::Router>();
        routes::register_auth_routes(*router_, auth_);
        routes::register_sync_root_routes(*router_, auth_, pool_);
        routes::register_transfer_routes(*router_, auth_, uploads_);
        routes::register_sync_routes(*router_, auth_, sync_);
        routes::register_insight_routes(*router_, auth_, insight_);

        start_server();

        net::ClientConfig admin_config;
        admin_config.port = port_;
        admin_ = std::make_unique<net::HttpClient>(admin_config);
    }

    void TearDown() override {
        devices_.clear();
        admin_.reset();
        if (server_) server_->stop();
        server_.reset();
        router_.reset();
        insight_.reset();
        sync_.reset();
        uploads_.reset();
        auth_.reset();
        blobs_.reset();

        std::error_code ignored;
        std::filesystem::remove_all(work_, ignored);
        DatabaseTest::TearDown();
    }

    /// The server goes away. Every device's next request fails to connect,
    /// which is what a dropped network looks like from the client's side --
    /// and, unlike a firewall rule, it is something a test can actually do.
    void stop_server() {
        if (!server_) return;
        server_->stop();
        server_.reset();
    }

    /// ...and comes back on the same port, so the clients reconnect to the
    /// address they already hold rather than being reconfigured. SO_REUSEADDR
    /// is set on the acceptor, so rebinding immediately is not a race.
    void start_server() {
        http::ServerConfig config;
        config.port = port_;  // 0 the first time; the bound port afterwards
        config.threads = 2;
        config.shutdown_grace = std::chrono::seconds{2};

        server_ = std::make_unique<http::HttpServer>(config, router_);
        auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();
        port_ = server_->local_port();
    }

    std::string register_account(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "windows"}};
        auto response = admin_->post_json("/api/v1/auth/register", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << (response ? response->body : std::string{});
        return response && response->json() ? (*response->json())["access_token"].get<std::string>()
                                            : std::string{};
    }

    std::string login(const std::string& email, const std::string& device) {
        const nlohmann::json body{{"email", email},
                                  {"password", "a-sufficiently-long-password"},
                                  {"device_name", device},
                                  {"platform", "linux"}};
        auto response = admin_->post_json("/api/v1/auth/login", body, generate_uuid());
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 200) << (response ? response->body : std::string{});
        return response && response->json() ? (*response->json())["access_token"].get<std::string>()
                                            : std::string{};
    }

    std::string create_root(const std::string& token, const std::string& name = "docs") {
        syncbox::HeaderMap headers;
        headers["Authorization"] = "Bearer " + token;
        auto response = admin_->post_json("/api/v1/sync-roots", nlohmann::json{{"name", name}},
                                          generate_uuid(), headers);
        EXPECT_TRUE(response.has_value());
        EXPECT_EQ(response->status, 201) << (response ? response->body : std::string{});
        return response && response->json() ? (*response->json())["id"].get<std::string>()
                                            : std::string{};
    }

    /// Registers the account and its sync root. The device created by
    /// registration is never used by a test -- every machine joins through
    /// join(), so each gets its own device row and its own token, which is
    /// what makes "who changed this" meaningful in the assertions.
    void create_account(const std::string& email = "system@example.com") {
        email_ = email;
        const std::string owner = register_account(email, "origin");
        root_id_ = create_root(owner);
    }

    /// Another machine joins the account: its own device row, its own token,
    /// its own directory and state database.
    SystemDevice& join(const std::string& name) {
        return add_device(name, login(email_, name), name);
    }

    /// Adds a device to the account. Owned by the fixture so that the engines
    /// are destroyed before the server they are talking to.
    SystemDevice& add_device(const std::string& name, const std::string& token,
                             const std::string& label) {
        auto device = std::make_unique<SystemDevice>();
        device->name = name;
        device->root = work_ / name;
        std::filesystem::create_directories(device->root);

        auto opened = state::LocalStore::open(device->root / ".syncbox" / "state.db");
        EXPECT_TRUE(opened.has_value()) << (opened ? "" : opened.error().message);
        device->store = std::make_unique<state::LocalStore>(std::move(*opened));

        net::ClientConfig config;
        config.port = port_;
        config.request_timeout = device_request_timeout_;
        device->client = std::make_unique<net::HttpClient>(config);

        sync::EngineConfig engine_config;
        engine_config.root = device->root;
        engine_config.sync_root_id = root_id_;
        engine_config.access_token = token;
        engine_config.device_label = label;
        device->engine =
            std::make_unique<sync::Engine>(engine_config, *device->store, *device->client);
        EXPECT_TRUE(device->engine->prepare().has_value());

        devices_.push_back(std::move(device));
        return *devices_.back();
    }

    std::filesystem::path work_;
    std::shared_ptr<storage::BlobStore> blobs_;
    std::shared_ptr<auth::AuthService> auth_;
    std::shared_ptr<transfer::UploadService> uploads_;
    std::shared_ptr<sync::SyncService> sync_;
    std::shared_ptr<insight::InsightService> insight_;
    std::shared_ptr<http::Router> router_;
    std::unique_ptr<http::HttpServer> server_;
    std::unique_ptr<net::HttpClient> admin_;
    /// How long one request may take before a device gives up on it. The
    /// default matches the client's own; a test that takes the server away
    /// mid-request lowers it, so the time it waits for the failure is a
    /// number the test chose rather than one it inherited.
    std::chrono::seconds device_request_timeout_{30};

    std::uint16_t port_{0};
    std::string email_;
    std::string root_id_;
    std::vector<std::unique_ptr<SystemDevice>> devices_;
};

}  // namespace syncbox::testing
