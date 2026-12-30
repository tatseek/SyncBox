#pragma once

/// @file
/// The client's HTTP transport.
///
/// Blocking, with real timeouts, connection reuse and bounded retry. Boost is
/// confined to the implementation, exactly as on the server side, so sync-engine
/// code never sees it.
///
/// Why blocking rather than asynchronous, when spec 17.4 asks for an event
/// loop: the sync engine is a serialized state machine per file, and its calls
/// are naturally sequential — upload a chunk, check the result, upload the
/// next. Expressed as callbacks that becomes a chain whose error and retry
/// paths are hard to follow; expressed as blocking calls on a bounded worker
/// pool, which 17.4 also provides for, it reads as the procedure it is. The
/// timeouts are still enforced by Asio, so a blocking call cannot hang.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "syncbox/net/retry.hpp"
#include "syncbox/utilities/expected.hpp"
#include "syncbox/utilities/header_map.hpp"

namespace syncbox::net {

/// An outbound request.
struct Request {
    Method method{Method::Get};

    /// Origin-form target, query included, e.g. `/api/v1/sync/changes?cursor=7`.
    /// Already percent-encoded by the caller: this layer does not guess.
    std::string target{"/"};

    HeaderMap headers;
    std::string body;

    /// A stable id for the logical operation (spec 17.3). Sent as
    /// `Idempotency-Key`, and what allows a POST to be replayed at all.
    std::optional<std::string> idempotency_key;
};

/// A response that arrived. A 4xx or 5xx is a Response, not an error: the
/// server was reached and answered, which is a different situation from not
/// reaching it, and the caller has to tell them apart.
struct Response {
    int status{0};
    HeaderMap headers;
    std::string body;

    /// How many attempts this took, including the one that succeeded.
    int attempts{1};

    [[nodiscard]] bool ok() const noexcept { return status >= 200 && status < 300; }

    /// Parses the body as JSON. Returns nullopt rather than throwing, because
    /// a malformed body from a peer is an expected condition, not a bug.
    [[nodiscard]] std::optional<nlohmann::json> json() const;
};

/// Why a request never produced a response.
enum class TransportErrorKind : std::uint8_t {
    Resolve,       ///< The host name did not resolve.
    Connect,       ///< No connection could be established.
    Timeout,       ///< Exceeded connect_timeout or request_timeout.
    Protocol,      ///< The peer's bytes were not valid HTTP.
    TooLarge,      ///< The response exceeded max_response_bytes.
    Io,            ///< The connection failed mid-exchange.
    Configuration  ///< The request or config could not be used at all.
};

std::string_view to_string(TransportErrorKind kind);

struct TransportError {
    TransportErrorKind kind{TransportErrorKind::Io};
    std::string message;
    int attempts{1};
};

using Result = Expected<Response, TransportError>;

/// The outcome of streaming a response straight to disk.
///
/// `body` holds the response only when the status was NOT 2xx: an error is
/// small and the caller needs to read it, while a success may be gigabytes
/// and the whole point was not to hold it in memory.
struct DownloadResponse {
    int status{0};
    HeaderMap headers;
    std::string body;
    std::uint64_t bytes_written{0};
    int attempts{1};

    [[nodiscard]] bool ok() const noexcept { return status >= 200 && status < 300; }
};

using DownloadResult = Expected<DownloadResponse, TransportError>;

struct ClientConfig {
    std::string host{"127.0.0.1"};
    std::uint16_t port{8080};

    /// Enforced, which required making the connect asynchronous: Beast's
    /// stream timeouts do nothing for a synchronous call.
    ///
    /// Set it above the platform's own refusal latency -- about 2 seconds
    /// on Windows loopback, where the stack retries the SYN before
    /// reporting that the port is closed. Below that, a refused connection
    /// is reported as a timeout, which is literally correct and rarely what
    /// the caller meant.
    std::chrono::milliseconds connect_timeout{10000};

    /// The longest any single read or write on the socket may block, set as
    /// SO_RCVTIMEO and SO_SNDTIMEO once the connection is up.
    ///
    /// Per operation rather than per request, deliberately. A whole-request
    /// deadline cannot be enforced around a blocking call -- nothing is
    /// watching the clock while it blocks -- and the failure this guards
    /// against is a peer that goes silent without closing, where a
    /// per-operation bound is exactly the right instrument.
    std::chrono::milliseconds request_timeout{30000};

    /// A larger response is abandoned rather than buffered. Nothing the sync
    /// protocol returns is big; file content is fetched by a separate path
    /// that streams to disk (spec 12.4), not through here.
    std::size_t max_response_bytes{16u * 1024u * 1024u};

    /// Ceiling for a streamed download. 0 means no limit. A limit still
    /// matters when the bytes go to disk: without one, a server that keeps
    /// sending fills the volume.
    std::uint64_t max_download_bytes{0};

    RetryPolicy retry;

    std::string user_agent{"SyncBox"};
};

/// Counters for diagnostics and tests.
struct ClientStats {
    std::uint64_t requests{0};  ///< Logical requests issued.
    std::uint64_t attempts{0};  ///< Including retries.
    std::uint64_t retries{0};
    std::uint64_t connects{0};  ///< New TCP connections opened.
    std::uint64_t reused{0};    ///< Requests served on an existing connection.
};

/// One client per server, reused across requests.
///
/// Not thread-safe: it owns a single connection, and two threads sharing one
/// would interleave on the wire. Give each worker its own, or guard it.
class HttpClient {
public:
    explicit HttpClient(ClientConfig config);
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    /// Sends, retrying per the policy. Never throws for a network condition.
    ///
    /// A retry happens only when the failure is retryable *and* the request
    /// may be replayed: a POST without an idempotency key is returned as it
    /// failed rather than risking a duplicate (spec 17.3).
    [[nodiscard]] Result send(const Request& request);

    [[nodiscard]] Result get(std::string target, HeaderMap headers = {});

    /// Sends @p payload as JSON. An idempotency key is required, not optional:
    /// a POST without one cannot be retried, and every POST in this protocol
    /// creates something.
    [[nodiscard]] Result post_json(std::string target, const nlohmann::json& payload,
                                   std::string idempotency_key, HeaderMap headers = {});

    [[nodiscard]] Result put_bytes(std::string target, std::string body, HeaderMap headers = {});

    [[nodiscard]] Result del(std::string target, HeaderMap headers = {});

    /// GETs @p target and writes the body to @p destination as it arrives.
    ///
    /// The file is truncated at the start of every attempt, so a retry
    /// cannot append to a partial body from the attempt before. @p
    /// destination should be a temporary name the caller renames into place
    /// only after verifying the content (spec 12.4) -- this function makes no
    /// claim about what it wrote beyond the byte count.
    ///
    /// A non-2xx response leaves @p destination removed rather than holding
    /// an error page under the name of a file.
    [[nodiscard]] DownloadResult download_to_file(std::string target,
                                                  const std::filesystem::path& destination,
                                                  HeaderMap headers = {});

    /// Drops the pooled connection. The next request opens a new one.
    void close();

    [[nodiscard]] const ClientStats& stats() const noexcept;
    void reset_stats();

    [[nodiscard]] const ClientConfig& config() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace syncbox::net
