/// @file
/// Integration tests for the HTTP transport (spec 18.2).
///
/// These bind a real socket on an ephemeral port and speak real HTTP over it.
/// They exist because the unit tests cannot see any of this: keep-alive reuse,
/// body limits, HEAD having no body, a malformed request line, or whether
/// stop() actually releases the port.

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/routes/meta_routes.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = boost::beast::http;
using tcp = boost::asio::ip::tcp;

using syncbox::http::HttpServer;
using syncbox::http::Request;
using syncbox::http::Response;
using syncbox::http::Router;
using syncbox::http::ServerConfig;

namespace {

/// A connection a test drives by hand, so it can issue two requests over one
/// socket and prove keep-alive actually works.
class TestConnection {
public:
    explicit TestConnection(std::uint16_t port) : stream_(io_) {
        tcp::resolver resolver{io_};
        const auto endpoints = resolver.resolve("127.0.0.1", std::to_string(port));
        stream_.connect(endpoints);
        stream_.expires_after(std::chrono::seconds(10));
    }

    ~TestConnection() {
        beast::error_code ec;
        stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
    }

    TestConnection(const TestConnection&) = delete;
    TestConnection& operator=(const TestConnection&) = delete;

    using ExtraHeaders = std::vector<std::pair<std::string, std::string>>;

    bhttp::response<bhttp::string_body> send(bhttp::verb method, const std::string& target,
                                             const std::string& body = {},
                                             bool keep_alive = true,
                                             const ExtraHeaders& extra = {}) {
        // A response to HEAD carries a Content-Length describing the entity
        // but no body. A parser that is not told this waits for bytes that
        // never arrive, so the client, not the server, is what hangs.
        const bool head = (method == bhttp::verb::head);
        bhttp::request<bhttp::string_body> request{method, target, 11};
        request.set(bhttp::field::host, "127.0.0.1");
        request.keep_alive(keep_alive);
        for (const auto& [name, value] : extra) request.set(name, value);
        if (!body.empty()) {
            request.body() = body;
            request.set(bhttp::field::content_type, "application/json");
        }
        request.prepare_payload();

        stream_.expires_after(std::chrono::seconds(10));
        bhttp::write(stream_, request);

        bhttp::response_parser<bhttp::string_body> parser;
        parser.skip(head);
        bhttp::read(stream_, buffer_, parser);
        return parser.release();
    }

    /// Writes raw bytes, for malformed input no library would produce.
    std::string send_raw(const std::string& bytes) {
        asio::write(stream_.socket(), asio::buffer(bytes));

        std::string out;
        char chunk[1024];
        beast::error_code ec;
        while (true) {
            const std::size_t n = stream_.socket().read_some(asio::buffer(chunk), ec);
            out.append(chunk, n);
            if (ec || n == 0) break;
            if (out.find("\r\n\r\n") != std::string::npos) break;
        }
        return out;
    }

private:
    asio::io_context io_;
    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
};

/// A server on an ephemeral port, torn down with the fixture.
class HttpServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        router_ = std::make_shared<Router>();
        syncbox::routes::register_meta_routes(*router_);

        router_->get("/echo/{value}", [](const Request& r) {
            return Response::json(200, {{"value", r.param("value").value_or("")}});
        });
        router_->post("/echo", [](const Request& r) {
            return Response::text(200, r.body);
        });
        router_->get("/boom", [](const Request&) -> Response {
            throw std::runtime_error("internal detail: secret-value-9000");
        });
        router_->get("/slow", [](const Request&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            return Response::text(200, "slow-done");
        });

        ServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;  // Ephemeral: tests must never collide on a fixed port.
        config.threads = 2;
        config.max_body_bytes = 4096;
        config.shutdown_grace = std::chrono::seconds(3);

        server_ = std::make_unique<HttpServer>(config, router_);
        const auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();
        ASSERT_NE(server_->local_port(), 0);
    }

    void TearDown() override {
        if (server_) server_->stop();
    }

    std::uint16_t port() const { return server_->local_port(); }

    std::shared_ptr<Router> router_;
    std::unique_ptr<HttpServer> server_;
};

}  // namespace

TEST_F(HttpServerTest, ServesHealthz) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz");

    EXPECT_EQ(response.result_int(), 200);
    const auto body = nlohmann::json::parse(response.body());
    EXPECT_EQ(body["status"], "ok");
    EXPECT_TRUE(body.contains("uptime_seconds"));
}

TEST_F(HttpServerTest, ServesReadyz) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/readyz");

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_EQ(nlohmann::json::parse(response.body())["status"], "ready");
}

TEST_F(HttpServerTest, ServesVersion) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/api/v1/meta/version");

    EXPECT_EQ(response.result_int(), 200);
    const auto body = nlohmann::json::parse(response.body());
    EXPECT_EQ(body["name"], "syncbox-server");
    EXPECT_EQ(body["api_version"], "v1");
    EXPECT_FALSE(body["version"].get<std::string>().empty());
}

TEST_F(HttpServerTest, EveryResponseCarriesServerAndRequestId) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz");

    EXPECT_NE(response[bhttp::field::server].find("SyncBox/"), std::string::npos);
    EXPECT_FALSE(response["X-Request-Id"].empty());
}

TEST_F(HttpServerTest, RequestIdDiffersBetweenRequests) {
    TestConnection connection{port()};
    const auto first = connection.send(bhttp::verb::get, "/healthz");
    const auto second = connection.send(bhttp::verb::get, "/healthz");

    EXPECT_NE(first["X-Request-Id"], second["X-Request-Id"]);
}

TEST_F(HttpServerTest, KeepAliveServesTwoRequestsOnOneConnection) {
    // The parser is recreated per message; reusing one truncates the second
    // request, which is invisible to any single-request test.
    TestConnection connection{port()};

    const auto first = connection.send(bhttp::verb::get, "/echo/one");
    EXPECT_EQ(first.result_int(), 200);
    EXPECT_EQ(nlohmann::json::parse(first.body())["value"], "one");

    const auto second = connection.send(bhttp::verb::get, "/echo/two");
    EXPECT_EQ(second.result_int(), 200);
    EXPECT_EQ(nlohmann::json::parse(second.body())["value"], "two");
}

TEST_F(HttpServerTest, PathParametersArriveDecoded) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/echo/hello%20world");

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_EQ(nlohmann::json::parse(response.body())["value"], "hello world");
}

TEST_F(HttpServerTest, PostBodyIsDeliveredIntact) {
    TestConnection connection{port()};
    const std::string payload = R"({"key":"value with spaces & symbols"})";
    const auto response = connection.send(bhttp::verb::post, "/echo", payload);

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_EQ(response.body(), payload);
}

TEST_F(HttpServerTest, UnknownPathIs404) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/no/such/route");

    EXPECT_EQ(response.result_int(), 404);
    EXPECT_EQ(nlohmann::json::parse(response.body())["error"]["code"], "not_found");
}

TEST_F(HttpServerTest, WrongMethodIs405WithAllowHeader) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::delete_, "/healthz");

    EXPECT_EQ(response.result_int(), 405);
    EXPECT_EQ(response["Allow"], "GET");
}

TEST_F(HttpServerTest, HeadReturnsHeadersButNoBody) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::head, "/healthz");

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_TRUE(response.body().empty());
    // Content-Length still describes the entity that a GET would return.
    EXPECT_FALSE(response[bhttp::field::content_length].empty());
    EXPECT_NE(response[bhttp::field::content_length], "0");
}

TEST_F(HttpServerTest, OptionsReportsAllowedMethods) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::options, "/healthz");

    EXPECT_EQ(response.result_int(), 204);
    EXPECT_EQ(response["Allow"], "GET, OPTIONS");
}

TEST_F(HttpServerTest, OversizedBodyIs413) {
    TestConnection connection{port()};
    const std::string huge(8192, 'x');  // Twice the configured 4 KiB limit.
    const auto response = connection.send(bhttp::verb::post, "/echo", huge);

    EXPECT_EQ(response.result_int(), 413);
    EXPECT_EQ(nlohmann::json::parse(response.body())["error"]["code"], "payload_too_large");
}

TEST_F(HttpServerTest, BodyAtTheLimitIsAccepted) {
    TestConnection connection{port()};
    const std::string at_limit(4096, 'x');
    const auto response = connection.send(bhttp::verb::post, "/echo", at_limit);

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_EQ(response.body().size(), 4096u);
}

TEST_F(HttpServerTest, HandlerExceptionIs500AndLeaksNothing) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/boom");

    EXPECT_EQ(response.result_int(), 500);
    EXPECT_EQ(response.body().find("secret-value-9000"), std::string::npos);
    EXPECT_EQ(nlohmann::json::parse(response.body())["error"]["code"], "internal_error");
}

TEST_F(HttpServerTest, ServerSurvivesAHandlerThatThrew) {
    TestConnection connection{port()};
    EXPECT_EQ(connection.send(bhttp::verb::get, "/boom").result_int(), 500);

    // A thrown handler must not take the connection or the server with it.
    EXPECT_EQ(connection.send(bhttp::verb::get, "/healthz").result_int(), 200);
}

TEST_F(HttpServerTest, MalformedRequestLineIsRejected) {
    TestConnection connection{port()};
    const std::string raw = connection.send_raw("NOT-HTTP\r\n\r\n");

    // The server must say why rather than dropping the connection without a
    // word, which leaves a client unable to tell a bug from a network fault.
    ASSERT_FALSE(raw.empty());
    EXPECT_NE(raw.find("400"), std::string::npos) << raw;
}

TEST_F(HttpServerTest, UnsupportedMethodIs501) {
    TestConnection connection{port()};
    const std::string raw =
        connection.send_raw("TRACE /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");

    ASSERT_FALSE(raw.empty());
    EXPECT_NE(raw.find("501"), std::string::npos) << raw;
}

TEST_F(HttpServerTest, ConcurrentRequestsAreAllServed) {
    constexpr int kClients = 12;
    std::vector<std::thread> threads;
    std::atomic<int> succeeded{0};

    for (int i = 0; i < kClients; ++i) {
        threads.emplace_back([this, &succeeded] {
            try {
                TestConnection connection{port()};
                if (connection.send(bhttp::verb::get, "/healthz").result_int() == 200) {
                    succeeded.fetch_add(1);
                }
            } catch (...) {
                // Counted as a failure by the assertion below.
            }
        });
    }
    for (auto& thread : threads) thread.join();

    EXPECT_EQ(succeeded.load(), kClients);
}

TEST_F(HttpServerTest, StopIsIdempotent) {
    server_->stop();
    EXPECT_FALSE(server_->running());
    EXPECT_NO_THROW(server_->stop());
}

TEST_F(HttpServerTest, StopWaitsForAnInFlightRequest) {
    // Start a slow request, then stop the server while it is still running.
    // A graceful stop must let it finish rather than cut the response.
    std::atomic<int> status{0};
    std::thread caller([this, &status] {
        try {
            TestConnection connection{port()};
            status.store(connection.send(bhttp::verb::get, "/slow").result_int());
        } catch (...) {
            status.store(-1);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    server_->stop();
    caller.join();

    EXPECT_EQ(status.load(), 200);
}

TEST(HttpServerLifecycle, ReportsBindFailureWithoutThrowing) {
    auto router = std::make_shared<Router>();
    syncbox::routes::register_meta_routes(*router);

    ServerConfig first_config;
    first_config.port = 0;
    first_config.threads = 1;
    HttpServer first{first_config, router};
    ASSERT_TRUE(first.start().has_value());

    ServerConfig clashing;
    clashing.port = first.local_port();  // Already taken.
    clashing.threads = 1;
    HttpServer second{clashing, router};

    const auto started = second.start();
    EXPECT_FALSE(started.has_value());
    EXPECT_NE(started.error().find("bind"), std::string::npos);

    first.stop();
}

TEST(HttpServerLifecycle, RejectsInvalidBindAddress) {
    auto router = std::make_shared<Router>();
    ServerConfig config;
    config.bind_address = "not-an-address";
    config.threads = 1;

    HttpServer server{config, router};
    const auto started = server.start();

    EXPECT_FALSE(started.has_value());
    EXPECT_NE(started.error().find("invalid bind address"), std::string::npos);
}

TEST(HttpServerLifecycle, PortIsReleasedAfterStop) {
    auto router = std::make_shared<Router>();
    syncbox::routes::register_meta_routes(*router);

    ServerConfig config;
    config.port = 0;
    config.threads = 1;

    std::uint16_t released_port = 0;
    {
        HttpServer server{config, router};
        ASSERT_TRUE(server.start().has_value());
        released_port = server.local_port();
        server.stop();
    }

    // Rebinding the same port proves stop() actually closed the acceptor.
    ServerConfig reuse;
    reuse.port = released_port;
    reuse.threads = 1;
    HttpServer again{reuse, router};
    const auto started = again.start();
    EXPECT_TRUE(started.has_value()) << started.error();
    again.stop();
}

// --- CORS -------------------------------------------------------------------
//
// The dashboard is served from its own origin in development, so these
// headers are the difference between a working dev setup and a browser
// refusing every request. They are also the one place a mistake hands an
// arbitrary page the right to read an account's whole file index, so the
// allowlist is tested from both sides.

namespace {

/// A server that trusts exactly one browser origin.
class CorsTest : public ::testing::Test {
protected:
    void SetUp() override {
        router_ = std::make_shared<Router>();
        syncbox::routes::register_meta_routes(*router_);
        router_->post("/echo", [](const Request& r) { return Response::text(200, r.body); });

        ServerConfig config;
        config.port = 0;
        config.threads = 2;
        config.shutdown_grace = std::chrono::seconds(3);
        config.allowed_origins = {"http://localhost:5173"};

        server_ = std::make_unique<HttpServer>(config, router_);
        const auto started = server_->start();
        ASSERT_TRUE(started.has_value()) << started.error();
    }

    void TearDown() override {
        if (server_) server_->stop();
    }

    std::uint16_t port() const { return server_->local_port(); }

    std::shared_ptr<Router> router_;
    std::unique_ptr<HttpServer> server_;
};

}  // namespace

TEST_F(CorsTest, AnAllowedOriginIsEchoedBack) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz", {}, true,
                                          {{"Origin", "http://localhost:5173"}});

    EXPECT_EQ(response.result_int(), 200);
    EXPECT_EQ(response["Access-Control-Allow-Origin"], "http://localhost:5173");

    // Without this a shared cache can serve one origin's response, headers
    // and all, to a page from another.
    EXPECT_EQ(response["Vary"], "Origin");
}

TEST_F(CorsTest, AnUnknownOriginGetsNoAllowHeader) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz", {}, true,
                                          {{"Origin", "http://evil.example"}});

    // The request still succeeds -- the browser, not the server, is what
    // enforces this -- but with no Allow-Origin the page cannot read it.
    EXPECT_EQ(response.result_int(), 200);
    EXPECT_TRUE(response["Access-Control-Allow-Origin"].empty());
}

TEST_F(CorsTest, TheOriginIsMatchedExactlyAndNotByPrefix) {
    TestConnection connection{port()};

    // A prefix or suffix match would let `http://localhost:5173.evil.test`
    // through, which is a domain an attacker can simply register.
    const auto response = connection.send(bhttp::verb::get, "/healthz", {}, true,
                                          {{"Origin", "http://localhost:5173.evil.test"}});
    EXPECT_TRUE(response["Access-Control-Allow-Origin"].empty());
}

TEST_F(CorsTest, APreflightNamesTheMethodsAndHeadersTheRouteTakes) {
    TestConnection connection{port()};
    const auto response =
        connection.send(bhttp::verb::options, "/echo", {}, true,
                        {{"Origin", "http://localhost:5173"},
                         {"Access-Control-Request-Method", "POST"}});

    EXPECT_EQ(response.result_int(), 204);
    EXPECT_EQ(response["Access-Control-Allow-Origin"], "http://localhost:5173");

    // Taken from the router's own Allow header, so the two cannot drift.
    EXPECT_EQ(response["Access-Control-Allow-Methods"], response["Allow"]);
    EXPECT_NE(response["Access-Control-Allow-Methods"].find("POST"), std::string_view::npos);

    // Without Authorization on this list every authenticated request from
    // the dashboard fails preflight.
    EXPECT_NE(response["Access-Control-Allow-Headers"].find("Authorization"),
              std::string_view::npos);
    EXPECT_FALSE(response["Access-Control-Max-Age"].empty());
}

TEST_F(CorsTest, AFailureIsStillReadableByThePage) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/no/such/route", {}, true,
                                          {{"Origin", "http://localhost:5173"}});

    // A 404 the browser blocks is a 404 the dashboard cannot report, and
    // the user sees an unexplained network error instead.
    EXPECT_EQ(response.result_int(), 404);
    EXPECT_EQ(response["Access-Control-Allow-Origin"], "http://localhost:5173");
}

TEST_F(CorsTest, TheRequestIdIsExposedToThePage) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz", {}, true,
                                          {{"Origin", "http://localhost:5173"}});

    // A cross-origin page can read only a handful of headers unless they
    // are listed here, and the request id is what a bug report quotes.
    EXPECT_NE(response["Access-Control-Expose-Headers"].find("X-Request-Id"),
              std::string_view::npos);
}

TEST_F(CorsTest, ARequestWithNoOriginIsUntouched) {
    TestConnection connection{port()};
    const auto response = connection.send(bhttp::verb::get, "/healthz");

    // The C++ client sends no Origin. Adding CORS headers to its responses
    // would be noise, and `Vary: Origin` would needlessly fragment caches.
    EXPECT_EQ(response.result_int(), 200);
    EXPECT_TRUE(response["Access-Control-Allow-Origin"].empty());
    EXPECT_TRUE(response["Vary"].empty());
}
