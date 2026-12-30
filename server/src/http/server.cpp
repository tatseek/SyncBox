#include "syncbox/http/server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>
#include <spdlog/spdlog.h>

#include "syncbox/http/url.hpp"
#include "syncbox/utilities/version.hpp"

namespace syncbox::http {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = boost::beast::http;
using tcp = boost::asio::ip::tcp;

}  // namespace

class Session;

namespace {

/// Short, unique-enough token to correlate a client-visible failure with one
/// server log line. Not a security token and never used as one: a per-process
/// random prefix plus a counter, so it is unique within a run and cheap.
std::string make_request_id() {
    static const std::uint64_t prefix = [] {
        std::random_device rd;
        return (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
    }();
    static std::atomic<std::uint64_t> counter{0};

    const std::uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    char buffer[33];
    const int written = std::snprintf(buffer, sizeof(buffer), "%016llx%08llx",
                                      static_cast<unsigned long long>(prefix),
                                      static_cast<unsigned long long>(n & 0xFFFFFFFFull));
    return std::string{buffer, static_cast<std::size_t>(written < 0 ? 0 : written)};
}

/// Adds the CORS headers, when the request came from an allowed origin.
///
/// Applied to every response, including failures: a 401 the browser cannot
/// read is a 401 the dashboard cannot report, and the user is left looking
/// at a network error instead of "your session expired".
///
/// `Vary: Origin` is not optional here. The same URL answers differently
/// depending on the Origin header, and a cache that does not know that will
/// serve one origin's response to another.
void apply_cors(const Request& request, Response& response,
                const std::vector<std::string>& allowed) {
    if (allowed.empty()) return;

    const auto origin = request.headers.find("Origin");
    if (origin == request.headers.end()) return;

    response.with_header("Vary", "Origin");
    if (std::find(allowed.begin(), allowed.end(), origin->second) == allowed.end()) {
        // No Allow-Origin header: the browser blocks the read. Returning an
        // error instead would tell a page scanning for misconfigured hosts
        // the difference between "not allowed" and "no such server".
        return;
    }

    response.with_header("Access-Control-Allow-Origin", origin->second);

    // So the dashboard can quote the id from a failure in a bug report.
    response.with_header("Access-Control-Expose-Headers", "X-Request-Id");

    if (request.method != Method::Options) return;

    // Preflight. The router has already answered OPTIONS with an Allow
    // header naming the methods this path takes, so the allowed methods are
    // the route table's answer rather than a second list that could drift
    // out of step with it.
    const auto allow = response.headers.find("Allow");
    if (allow != response.headers.end()) {
        response.with_header("Access-Control-Allow-Methods", allow->second);
    }
    response.with_header("Access-Control-Allow-Headers",
                         "Authorization, Content-Type, Idempotency-Key, If-Match");

    // Ten minutes. Long enough that paging through a file list does not
    // preflight every request, short enough that changing the allowlist
    // takes effect while someone is still watching.
    response.with_header("Access-Control-Max-Age", "600");
}

std::string server_header() { return "SyncBox/" + std::string{syncbox::version::semantic()}; }

}  // namespace

// ---------------------------------------------------------------------------

struct detail::ServerState : std::enable_shared_from_this<detail::ServerState> {
    ServerConfig config;
    std::shared_ptr<const Router> router;

    asio::io_context io;
    tcp::acceptor acceptor;
    std::vector<std::thread> workers;

    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::atomic<std::uint16_t> bound_port{0};

    /// In-flight requests, so stop() can wait for them rather than cutting a
    /// response in half.
    std::atomic<int> active_requests{0};

    std::mutex mutex;
    std::condition_variable idle_cv;  ///< Signalled when active_requests hits zero.
    std::condition_variable stop_cv;  ///< Signalled when the server has stopped.

    /// Live connections, so an idle keep-alive one can be closed at shutdown
    /// instead of holding the whole grace period while blocked on a read.
    std::set<std::shared_ptr<Session>> sessions;

    ServerState(ServerConfig cfg, std::shared_ptr<const Router> r)
        : config(std::move(cfg)), router(std::move(r)), acceptor(io) {}

    void do_accept();
    void track(const std::shared_ptr<Session>& session);
    void forget(const std::shared_ptr<Session>& session);
};

// ---------------------------------------------------------------------------

/// One TCP connection. Lives as long as an operation is pending on it.
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(tcp::socket socket, std::shared_ptr<detail::ServerState> owner)
        : stream_(std::move(socket)), state_(std::move(owner)) {}

    void run() {
        asio::dispatch(stream_.get_executor(),
                       beast::bind_front_handler(&Session::do_read, shared_from_this()));
    }

    /// Closes an idle connection at shutdown. A connection in the middle of a
    /// request is left alone here; stop() waits for it separately.
    void cancel_if_idle() {
        auto self = shared_from_this();
        asio::post(stream_.get_executor(), [self] {
            if (!self->in_request_.load(std::memory_order_acquire)) self->close();
        });
    }

    void force_close() {
        auto self = shared_from_this();
        asio::post(stream_.get_executor(), [self] { self->close(); });
    }

private:
    void do_read() {
        // A fresh parser per message: a parser cannot be reused, and reusing
        // one silently truncates the second request on a keep-alive connection.
        parser_.emplace();
        parser_->body_limit(state_->config.max_body_bytes);

        buffer_.clear();
        stream_.expires_after(state_->config.request_timeout);

        bhttp::async_read(stream_, buffer_, *parser_,
                          beast::bind_front_handler(&Session::on_read, shared_from_this()));
    }

    void on_read(beast::error_code ec, std::size_t /*bytes*/) {
        if (ec == bhttp::error::end_of_stream) return close();

        if (ec == bhttp::error::body_limit) {
            // The body was never fully read, so the connection cannot be
            // reused: answer, then close.
            keep_alive_ = false;
            return send(payload_too_large("Request body exceeds the configured limit")
                            .to_response(make_request_id()));
        }

        // A parse failure is the client's fault and deserves an answer. The
        // stream is desynchronised afterwards, so the connection cannot be
        // reused: reply, then close. Comparing the category catches every
        // bad_method / bad_target / bad_version / bad_field variant at once.
        // The error_code is held, not just its category. category() hands
        // back a reference to a static singleton and is safe either way, but
        // GCC cannot see that through a temporary and reports a dangling
        // reference; keeping the code alive costs nothing and says so.
        static const auto parse_error = bhttp::make_error_code(bhttp::error::bad_method);
        static const auto& parse_category = parse_error.category();
        if (ec.category() == parse_category) {
            spdlog::debug("rejecting malformed request: {}", ec.message());
            keep_alive_ = false;
            return send(bad_request("Malformed HTTP request").to_response(make_request_id()));
        }

        if (ec) {
            if (ec != asio::error::operation_aborted) {
                spdlog::debug("read failed: {}", ec.message());
            }
            return close();
        }

        in_request_.store(true, std::memory_order_release);
        state_->active_requests.fetch_add(1, std::memory_order_acq_rel);

        handle(parser_->release());
    }

    void handle(bhttp::request<bhttp::string_body>&& beast_request) {
        const auto started = std::chrono::steady_clock::now();

        Request request;
        request.request_id = make_request_id();
        request.target = std::string{beast_request.target()};
        keep_alive_ =
            beast_request.keep_alive() && !state_->stopping.load(std::memory_order_acquire);

        const auto method = method_from_string(std::string{beast_request.method_string()});
        const auto target = parse_target(request.target);

        // Copied before the dispatch branch rather than inside it, so that a
        // request rejected for a bad method or a malformed target still
        // carries its Origin and can be given CORS headers. Otherwise the
        // browser reports those two as opaque network failures.
        for (const auto& field : beast_request) {
            request.headers[std::string{field.name_string()}] = std::string{field.value()};
        }
        if (method) request.method = *method;

        Response response = [&]() -> Response {
            if (!method) {
                return not_implemented("Unsupported method " +
                                       std::string{beast_request.method_string()})
                    .to_response(request.request_id);
            }
            if (!target) {
                return bad_request("Malformed request target").to_response(request.request_id);
            }

            request.path = target->path;
            request.query = target->query;
            request.body = std::move(beast_request.body());

            return state_->router->dispatch(request);
        }();

        apply_cors(request, response, state_->config.allowed_origins);

        const auto elapsed = std::chrono::steady_clock::now() - started;
        const double ms =
            std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(elapsed).count();

        // The target is logged raw and the body never is: a body can hold a
        // password or a token (spec 16.4).
        spdlog::info("[{}] {} {} -> {} {}B {:.1f}ms", request.request_id,
                     method ? to_string(*method) : std::string_view{"?"}, request.target,
                     response.status, response.content_length(), ms);

        response.with_header("X-Request-Id", request.request_id);
        head_only_ = (method && *method == Method::Head);
        send(std::move(response));
    }

    void send(Response response) {
        if (response.streams_file() && !head_only_) return send_file(std::move(response));

        auto message = std::make_shared<bhttp::response<bhttp::string_body>>(
            static_cast<bhttp::status>(response.status), 11);

        message->set(bhttp::field::server, server_header());
        for (const auto& [name, value] : response.headers) message->set(name, value);

        // Content-Length must describe the entity even for HEAD, where the
        // body itself is omitted -- and for a HEAD of a file response, where
        // the file is never opened at all.
        const auto length = response.content_length();
        if (!head_only_) message->body() = std::move(response.body);
        message->content_length(length);
        message->keep_alive(keep_alive_);

        stream_.expires_after(state_->config.request_timeout);
        bhttp::async_write(stream_, *message,
                           beast::bind_front_handler(&Session::on_write, shared_from_this(),
                                                     std::static_pointer_cast<void>(message)));
    }

    /// Streams a blob straight from disk. Beast's file_body reads it in
    /// blocks as the socket drains, so the server's memory use does not grow
    /// with the size of the file being served (ADR-014).
    void send_file(Response response) {
        beast::error_code open_ec;
        bhttp::file_body::value_type body;
        body.open(response.file_path->string().c_str(), beast::file_mode::scan, open_ec);

        if (open_ec) {
            // The metadata says the blob is there and the filesystem says it
            // is not. That is a server fault, and the client is told nothing
            // beyond "it failed" (spec 16.4).
            spdlog::error("cannot open blob {} for reading: {}", response.file_path->string(),
                          open_ec.message());
            Response failure = internal_error().to_response();
            for (const auto& [name, value] : response.headers) {
                if (name == "X-Request-Id") failure.with_header(name, value);
            }
            return send(std::move(failure));
        }

        auto message = std::make_shared<bhttp::response<bhttp::file_body>>(
            std::piecewise_construct, std::make_tuple(std::move(body)),
            std::make_tuple(static_cast<bhttp::status>(response.status), 11));

        message->set(bhttp::field::server, server_header());
        for (const auto& [name, value] : response.headers) message->set(name, value);
        message->content_length(message->body().size());
        message->keep_alive(keep_alive_);

        // No request_timeout here: a large download legitimately takes longer
        // than one request's worth of time, and cutting it off at 30 seconds
        // would make big files impossible to fetch. The write still fails
        // promptly if the peer stops reading.
        stream_.expires_never();
        bhttp::async_write(stream_, *message,
                           beast::bind_front_handler(&Session::on_write, shared_from_this(),
                                                     std::static_pointer_cast<void>(message)));
    }

    void on_write(std::shared_ptr<void> /*keepalive*/, beast::error_code ec,
                  std::size_t /*bytes*/) {
        if (in_request_.exchange(false, std::memory_order_acq_rel)) {
            if (state_->active_requests.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(state_->mutex);
                state_->idle_cv.notify_all();
            }
        }

        if (ec) {
            if (ec != asio::error::operation_aborted) {
                spdlog::debug("write failed: {}", ec.message());
            }
            return close();
        }

        if (!keep_alive_) return close();
        do_read();
    }

    void close() {
        if (closed_.exchange(true)) return;

        beast::error_code ec;
        stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
        stream_.close();
        state_->forget(shared_from_this());
    }

    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
    std::optional<bhttp::request_parser<bhttp::string_body>> parser_;
    std::shared_ptr<detail::ServerState> state_;

    std::atomic<bool> in_request_{false};
    std::atomic<bool> closed_{false};
    bool keep_alive_{true};
    bool head_only_{false};
};

// ---------------------------------------------------------------------------

void detail::ServerState::track(const std::shared_ptr<Session>& session) {
    std::lock_guard<std::mutex> lock(mutex);
    sessions.insert(session);
}

void detail::ServerState::forget(const std::shared_ptr<Session>& session) {
    std::lock_guard<std::mutex> lock(mutex);
    sessions.erase(session);
}

void detail::ServerState::do_accept() {
    acceptor.async_accept(asio::make_strand(io),
                          [self = shared_from_this()](beast::error_code ec, tcp::socket socket) {
                              if (ec) {
                                  if (ec != asio::error::operation_aborted) {
                                      spdlog::warn("accept failed: {}", ec.message());
                                      self->do_accept();  // Transient: keep listening.
                                  }
                                  return;
                              }

                              if (self->stopping.load(std::memory_order_acquire)) return;

                              auto session = std::make_shared<Session>(std::move(socket), self);
                              self->track(session);
                              session->run();

                              self->do_accept();
                          });
}

// ---------------------------------------------------------------------------

HttpServer::HttpServer(ServerConfig config, std::shared_ptr<const Router> router)
    : state_(std::make_shared<detail::ServerState>(std::move(config), std::move(router))) {}

HttpServer::~HttpServer() { stop(); }

Expected<void, std::string> HttpServer::start() {
    auto& impl = *state_;

    if (impl.running.load()) return Unexpected<std::string>{"server is already running"};
    if (impl.router == nullptr) return Unexpected<std::string>{"router is null"};

    beast::error_code ec;
    const auto address = asio::ip::make_address(impl.config.bind_address, ec);
    if (ec) {
        return Unexpected<std::string>{"invalid bind address '" + impl.config.bind_address +
                                       "': " + ec.message()};
    }

    const tcp::endpoint endpoint{address, impl.config.port};

    impl.acceptor.open(endpoint.protocol(), ec);
    if (ec) return Unexpected<std::string>{"open failed: " + ec.message()};

    // No SO_REUSEADDR on Windows: there it permits a second process to bind
    // the same port outright, which would let one server silently steal
    // another's traffic.
#ifndef _WIN32
    impl.acceptor.set_option(asio::socket_base::reuse_address(true), ec);
    if (ec) return Unexpected<std::string>{"set reuse_address failed: " + ec.message()};
#endif

    impl.acceptor.bind(endpoint, ec);
    if (ec) {
        return Unexpected<std::string>{"bind to " + impl.config.bind_address + ":" +
                                       std::to_string(impl.config.port) +
                                       " failed: " + ec.message()};
    }

    impl.acceptor.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) return Unexpected<std::string>{"listen failed: " + ec.message()};

    impl.bound_port.store(impl.acceptor.local_endpoint().port());
    impl.stopping.store(false);
    impl.running.store(true);

    // Accepting starts before the workers do, so the listen backlog already
    // holds any connection made the instant start() returns.
    impl.do_accept();

    const unsigned threads = impl.config.threads > 0
                                 ? impl.config.threads
                                 : std::max(1u, std::thread::hardware_concurrency());

    impl.workers.reserve(threads);
    for (unsigned i = 0; i < threads; ++i) {
        impl.workers.emplace_back([shared = state_] { shared->io.run(); });
    }

    spdlog::info("listening on {}:{} with {} worker thread(s)", impl.config.bind_address,
                 impl.bound_port.load(), threads);
    return {};
}

void HttpServer::stop() {
    if (!state_) return;
    auto& impl = *state_;

    if (!impl.running.exchange(false)) return;
    impl.stopping.store(true, std::memory_order_release);

    beast::error_code ec;
    impl.acceptor.close(ec);

    // Close connections sitting idle on a keep-alive read. Without this they
    // would block until the grace period expires even though they have no
    // work in progress.
    {
        std::vector<std::shared_ptr<Session>> snapshot;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            snapshot.assign(impl.sessions.begin(), impl.sessions.end());
        }
        for (const auto& session : snapshot) session->cancel_if_idle();
    }

    // Let whatever is mid-request finish and be written out.
    {
        std::unique_lock<std::mutex> lock(impl.mutex);
        const bool drained = impl.idle_cv.wait_for(lock, impl.config.shutdown_grace, [&] {
            return impl.active_requests.load(std::memory_order_acquire) == 0;
        });
        if (!drained) {
            spdlog::warn("shutdown grace expired with {} request(s) still in flight; dropping",
                         impl.active_requests.load());
        }
    }

    {
        std::vector<std::shared_ptr<Session>> snapshot;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            snapshot.assign(impl.sessions.begin(), impl.sessions.end());
        }
        for (const auto& session : snapshot) session->force_close();
    }

    impl.io.stop();
    for (auto& worker : impl.workers) {
        if (worker.joinable()) worker.join();
    }
    impl.workers.clear();

    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.sessions.clear();
    }

    impl.stop_cv.notify_all();
    spdlog::info("server stopped");
}

void HttpServer::wait() {
    if (!state_) return;
    std::unique_lock<std::mutex> lock(state_->mutex);
    state_->stop_cv.wait(lock, [this] { return !state_->running.load(); });
}

std::uint16_t HttpServer::local_port() const noexcept {
    return state_ ? state_->bound_port.load() : 0;
}

bool HttpServer::running() const noexcept { return state_ && state_->running.load(); }

}  // namespace syncbox::http
