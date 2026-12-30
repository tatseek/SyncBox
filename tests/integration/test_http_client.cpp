/// @file
/// Integration tests for the HTTP client, driven against the real server.
///
/// Using our own server rather than a mock means the two halves of M2 are
/// tested against each other: a disagreement about keep-alive, HEAD or status
/// handling shows up here rather than in M4.

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/routes/meta_routes.hpp"

using namespace std::chrono_literals;

using syncbox::net::ClientConfig;
using syncbox::net::HttpClient;
using syncbox::net::TransportErrorKind;

namespace {

class HttpClientTest : public ::testing::Test {
protected:
    void SetUp() override {
        router_ = std::make_shared<syncbox::http::Router>();
        syncbox::routes::register_meta_routes(*router_);

        router_->get("/ok", [](const syncbox::http::Request&) {
            return syncbox::http::Response::json(200, {{"ok", true}});
        });

        // Fails twice, then succeeds: the shape of a server restarting.
        router_->get("/flaky", [this](const syncbox::http::Request&) {
            const int n = flaky_calls_.fetch_add(1) + 1;
            if (n <= 2) return syncbox::http::Response::json(503, {{"try", n}});
            return syncbox::http::Response::json(200, {{"try", n}});
        });

        router_->get("/always-500", [this](const syncbox::http::Request&) {
            always_500_calls_.fetch_add(1);
            return syncbox::http::Response::json(500, {{"nope", true}});
        });

        router_->get("/always-404", [this](const syncbox::http::Request&) {
            always_404_calls_.fetch_add(1);
            return syncbox::http::Response::json(404, {{"nope", true}});
        });

        // Reflects what the server actually received.
        router_->post("/reflect", [](const syncbox::http::Request& r) {
            nlohmann::json headers = nlohmann::json::object();
            for (const auto& [name, value] : r.headers) headers[name] = value;
            return syncbox::http::Response::json(200, {{"headers", headers}, {"body", r.body}});
        });

        // Always fails, and counts how many times it was actually invoked.
        router_->post("/count-posts", [this](const syncbox::http::Request&) {
            post_calls_.fetch_add(1);
            return syncbox::http::Response::json(503, {{"nope", true}});
        });

        router_->get("/retry-after", [this](const syncbox::http::Request&) {
            const int n = retry_after_calls_.fetch_add(1) + 1;
            if (n == 1) {
                return syncbox::http::Response::json(503, {{"try", n}})
                    .with_header("Retry-After", "1");
            }
            return syncbox::http::Response::json(200, {{"try", n}});
        });

        router_->get("/large", [](const syncbox::http::Request&) {
            return syncbox::http::Response::text(200, std::string(64 * 1024, 'x'));
        });

        syncbox::http::ServerConfig server_config;
        server_config.port = 0;
        server_config.threads = 2;
        server_ = std::make_unique<syncbox::http::HttpServer>(server_config, router_);
        const auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();
    }

    void TearDown() override {
        if (server_) server_->stop();
    }

    /// Short delays: these tests assert the retry *count*, not the wall clock.
    ClientConfig client_config() const {
        ClientConfig config;
        config.host = "127.0.0.1";
        config.port = server_->local_port();
        config.retry.initial_delay = 5ms;
        config.retry.max_delay = 20ms;
        return config;
    }

    std::shared_ptr<syncbox::http::Router> router_;
    std::unique_ptr<syncbox::http::HttpServer> server_;

    std::atomic<int> flaky_calls_{0};
    std::atomic<int> always_500_calls_{0};
    std::atomic<int> always_404_calls_{0};
    std::atomic<int> post_calls_{0};
    std::atomic<int> retry_after_calls_{0};
};

}  // namespace

TEST_F(HttpClientTest, GetSucceeds) {
    HttpClient client{client_config()};
    const auto result = client.get("/ok");

    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->status, 200);
    EXPECT_TRUE(result->ok());
    EXPECT_EQ(result->attempts, 1);

    const auto body = result->json();
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["ok"], true);
}

TEST_F(HttpClientTest, ReachesTheServerThroughItsOwnHealthEndpoint) {
    HttpClient client{client_config()};
    const auto result = client.get("/healthz");

    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ((*result->json())["status"], "ok");
}

TEST_F(HttpClientTest, ConnectionIsReusedAcrossRequests) {
    HttpClient client{client_config()};

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(client.get("/ok").has_value());
    }

    // One connection, four reuses: keep-alive is actually in effect.
    EXPECT_EQ(client.stats().connects, 1u);
    EXPECT_EQ(client.stats().reused, 4u);
    EXPECT_EQ(client.stats().requests, 5u);
}

TEST_F(HttpClientTest, CloseForcesANewConnection) {
    HttpClient client{client_config()};

    ASSERT_TRUE(client.get("/ok").has_value());
    client.close();
    ASSERT_TRUE(client.get("/ok").has_value());

    EXPECT_EQ(client.stats().connects, 2u);
}

TEST_F(HttpClientTest, NonSuccessStatusIsAResponseNotAnError) {
    // Reaching the server and being told "no" is a different situation from
    // not reaching it, and the caller has to be able to tell them apart.
    HttpClient client{client_config()};
    const auto result = client.get("/always-404");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, 404);
    EXPECT_FALSE(result->ok());
}

TEST_F(HttpClientTest, PermanentFailureIsNotRetried) {
    HttpClient client{client_config()};
    const auto result = client.get("/always-404");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(always_404_calls_.load(), 1);
    EXPECT_EQ(result->attempts, 1);
    EXPECT_EQ(client.stats().retries, 0u);
}

TEST_F(HttpClientTest, TransientFailureIsRetriedUntilItSucceeds) {
    HttpClient client{client_config()};
    const auto result = client.get("/flaky");

    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->status, 200);
    EXPECT_EQ(result->attempts, 3);
    EXPECT_EQ(flaky_calls_.load(), 3);
    EXPECT_EQ(client.stats().retries, 2u);
}

TEST_F(HttpClientTest, RetriesAreBoundedByMaxAttempts) {
    auto config = client_config();
    config.retry.max_attempts = 3;

    HttpClient client{config};
    const auto result = client.get("/always-500");

    // The last response is returned rather than an error: the server did
    // answer, and the caller needs to see what it said.
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, 500);
    EXPECT_EQ(result->attempts, 3);
    EXPECT_EQ(always_500_calls_.load(), 3);
}

TEST_F(HttpClientTest, RetryCanBeDisabled) {
    auto config = client_config();
    config.retry.max_attempts = 1;

    HttpClient client{config};
    const auto result = client.get("/always-500");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(always_500_calls_.load(), 1);
    EXPECT_EQ(client.stats().retries, 0u);
}

TEST_F(HttpClientTest, PostWithoutAnIdempotencyKeyIsNeverReplayed) {
    // The core of spec 17.3. The server fails transiently, which for a GET
    // would mean a retry; for a keyless POST it must not, because this layer
    // cannot know whether the server already acted.
    syncbox::net::Request request;
    request.method = syncbox::net::Method::Post;
    request.target = "/count-posts";
    request.body = "{}";

    HttpClient client{client_config()};
    const auto result = client.send(request);

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, 503);
    EXPECT_EQ(post_calls_.load(), 1) << "a keyless POST was replayed";
    EXPECT_EQ(client.stats().retries, 0u);
}

TEST_F(HttpClientTest, PostWithAnIdempotencyKeyIsReplayed) {
    auto config = client_config();
    config.retry.max_attempts = 3;

    HttpClient client{config};
    const auto result = client.post_json("/count-posts", nlohmann::json{{"a", 1}}, "operation-42");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(post_calls_.load(), 3);
    EXPECT_EQ(result->attempts, 3);
}

TEST_F(HttpClientTest, IdempotencyKeyReachesTheServer) {
    HttpClient client{client_config()};
    const auto result = client.post_json("/reflect", nlohmann::json{{"x", 1}}, "operation-7");

    ASSERT_TRUE(result.has_value()) << result.error().message;
    const auto body = result->json();
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["headers"]["Idempotency-Key"], "operation-7");
}

TEST_F(HttpClientTest, SendsAUserAgentAndHost) {
    HttpClient client{client_config()};
    const auto result = client.post_json("/reflect", nlohmann::json::object(), "op-1");

    ASSERT_TRUE(result.has_value());
    const auto headers = (*result->json())["headers"];
    EXPECT_EQ(headers["User-Agent"], "SyncBox");
    EXPECT_FALSE(headers["Host"].get<std::string>().empty());
}

TEST_F(HttpClientTest, JsonBodyArrivesIntact) {
    HttpClient client{client_config()};
    const nlohmann::json payload{{"path", "src/main.cpp"}, {"size", 1048576}};
    const auto result = client.post_json("/reflect", payload, "op-2");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(nlohmann::json::parse((*result->json())["body"].get<std::string>()), payload);
}

TEST_F(HttpClientTest, RetryAfterHeaderIsHonoured) {
    auto config = client_config();
    config.retry.max_delay = 50ms;  // Caps the server's 1-second hint.

    HttpClient client{config};
    const auto started = std::chrono::steady_clock::now();
    const auto result = client.get("/retry-after");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->status, 200);
    EXPECT_EQ(result->attempts, 2);

    // A hostile or broken server must not be able to park the client: the
    // 1-second hint is clamped to the configured 50 ms ceiling.
    EXPECT_LT(elapsed, 900ms);
}

TEST_F(HttpClientTest, LargeResponseIsReadWhole) {
    HttpClient client{client_config()};
    const auto result = client.get("/large");

    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->body.size(), 64u * 1024u);
}

TEST_F(HttpClientTest, ResponseOverTheLimitIsRejected) {
    auto config = client_config();
    config.max_response_bytes = 1024;
    config.retry.max_attempts = 1;

    HttpClient client{config};
    const auto result = client.get("/large");

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, TransportErrorKind::TooLarge);
}

TEST_F(HttpClientTest, MalformedJsonBodyReturnsNulloptNotAThrow) {
    HttpClient client{client_config()};
    const auto result = client.get("/large");  // Plain text, not JSON.

    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result->json().has_value());
}

TEST_F(HttpClientTest, DeleteAndPutReachTheServer) {
    router_->del("/thing", [](const syncbox::http::Request&) {
        return syncbox::http::Response::no_content();
    });
    router_->put("/thing", [](const syncbox::http::Request& r) {
        return syncbox::http::Response::text(200, r.body);
    });

    HttpClient client{client_config()};

    const auto put = client.put_bytes("/thing", "chunk-bytes");
    ASSERT_TRUE(put.has_value()) << put.error().message;
    EXPECT_EQ(put->body, "chunk-bytes");

    const auto removed = client.del("/thing");
    ASSERT_TRUE(removed.has_value()) << removed.error().message;
    EXPECT_EQ(removed->status, 204);
}

TEST_F(HttpClientTest, StatsCanBeReset) {
    HttpClient client{client_config()};
    ASSERT_TRUE(client.get("/ok").has_value());
    ASSERT_GT(client.stats().requests, 0u);

    client.reset_stats();
    EXPECT_EQ(client.stats().requests, 0u);
    EXPECT_EQ(client.stats().attempts, 0u);
}

TEST(HttpClientOffline, ConnectionRefusedIsATransportError) {
    ClientConfig config;
    config.host = "127.0.0.1";
    config.port = 1;  // Nothing listens here.
    config.retry.max_attempts = 2;
    config.retry.initial_delay = 5ms;
    // Comfortably above the platform's own refusal latency, which on Windows
    // loopback is about two seconds: the stack retries the SYN before
    // reporting a closed port. connect_timeout is enforced now, so a shorter
    // value here would report a timeout -- correctly, but this test is about
    // the refusal.
    config.connect_timeout = 8000ms;

    HttpClient client{config};
    const auto result = client.get("/ok");

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, TransportErrorKind::Connect) << result.error().message;
    EXPECT_EQ(result.error().attempts, 2) << "a GET should have been retried";
    EXPECT_FALSE(result.error().message.empty());
}

TEST(HttpClientOffline, KeylessPostIsNotRetriedAgainstADeadServer) {
    ClientConfig config;
    config.host = "127.0.0.1";
    config.port = 1;
    config.retry.max_attempts = 4;
    config.retry.initial_delay = 5ms;
    // Above the refusal latency, as above: this test is about the retry
    // count, and it should not depend on which of the two finishes first.
    config.connect_timeout = 8000ms;

    syncbox::net::Request request;
    request.method = syncbox::net::Method::Post;
    request.target = "/x";

    HttpClient client{config};
    const auto result = client.send(request);

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().attempts, 1);
}

TEST(HttpClientOffline, UnresolvableHostIsReportedAsResolve) {
    ClientConfig config;
    config.host = "no-such-host.invalid";  // .invalid is reserved, never resolves.
    config.port = 80;
    config.retry.max_attempts = 1;

    HttpClient client{config};
    const auto result = client.get("/");

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, TransportErrorKind::Resolve);
}
