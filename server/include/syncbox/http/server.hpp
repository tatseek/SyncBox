#pragma once

/// @file
/// The HTTP listener.
///
/// Boost.Beast lives entirely behind this interface: nothing else in the
/// server includes it. Handlers see only `Request` and `Response`, which is
/// what lets every route be tested without binding a socket.

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "syncbox/http/router.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::http {

namespace detail {
/// Shared state of a running server: the acceptor, the worker threads and the
/// live connections. Declared outside HttpServer because each connection holds
/// a handle to it, and a nested private type cannot be named from there.
struct ServerState;
}  // namespace detail

struct ServerConfig {
    /// Loopback by default. Binding 0.0.0.0 exposes an unauthenticated
    /// service to the network, so widening this has to be deliberate.
    std::string bind_address{"127.0.0.1"};

    /// 0 asks the OS for an ephemeral port; read it back with local_port().
    /// Tests rely on this so they never collide on a fixed port.
    std::uint16_t port{8080};

    /// 0 means hardware_concurrency(), with a floor of one.
    unsigned threads{0};

    /// Rejected with 413 beyond this. The default leaves room for one 4 MiB
    /// chunk (spec 12.2) plus headers, and nothing like a whole file.
    std::size_t max_body_bytes{8u * 1024u * 1024u};

    /// How long one request may take from first byte to last. A connection
    /// that stalls past this is dropped rather than held open.
    std::chrono::seconds request_timeout{30};

    /// How long stop() waits for in-flight requests before dropping them.
    std::chrono::seconds shutdown_grace{5};

    /// Browser origins allowed to call the API cross-origin, matched
    /// exactly: "http://localhost:5173".
    ///
    /// Empty by default, which means no `Access-Control-Allow-Origin` is
    /// ever sent and only a page served from this origin can call the API.
    /// That is the safe default and the production one: the dashboard is
    /// meant to be served by the same origin as the API, and this list
    /// exists for development, where it runs on Vite's port instead.
    ///
    /// An allowlist rather than a reflect-anything switch, and never `*`:
    /// the API answers with an account's whole file index, so the set of
    /// pages that may read it has to be named rather than guessed.
    std::vector<std::string> allowed_origins;
};

/// A running HTTP server. Movable by pointer only; start() is not reentrant.
class HttpServer {
public:
    HttpServer(ServerConfig config, std::shared_ptr<const Router> router);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    /// Binds, listens and starts the worker threads. Returns an error message
    /// rather than throwing, because a port already in use is an ordinary
    /// outcome that main() should report cleanly.
    ///
    /// On success the server is accepting connections when this returns: there
    /// is no window in which a caller can connect and be refused.
    [[nodiscard]] Expected<void, std::string> start();

    /// Stops accepting, lets in-flight requests finish up to the grace period,
    /// then closes everything and joins the workers. Safe to call twice, and
    /// safe to call from a signal handler's thread. Idempotent.
    void stop();

    /// Blocks until stop() has been called from another thread.
    void wait();

    /// The port actually bound. Only meaningful after a successful start();
    /// this is how a test started on port 0 learns where to connect.
    [[nodiscard]] std::uint16_t local_port() const noexcept;

    [[nodiscard]] bool running() const noexcept;

private:
    /// Shared rather than unique: the accept loop and every live connection
    /// hold a handle to it, so it must outlive this object if a callback is
    /// still in flight when the destructor runs.
    std::shared_ptr<detail::ServerState> state_;
};

}  // namespace syncbox::http
