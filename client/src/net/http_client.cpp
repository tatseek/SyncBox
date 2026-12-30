#include "syncbox/net/http_client.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <random>
#include <thread>
#include <utility>

#include "syncbox/utilities/path_encoding.hpp"

#ifndef _WIN32
// setsockopt's POSIX spelling: struct timeval, socklen_t, errno. Asio pulls
// these in on most platforms, but the socket options below are ours, not
// Asio's, so the includes are stated rather than inherited.
#include <cerrno>

#include <sys/socket.h>
#include <sys/time.h>
#endif

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <spdlog/spdlog.h>

namespace syncbox::net {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = boost::beast::http;
using tcp = boost::asio::ip::tcp;

/// Most of an error body a streamed download will keep.
constexpr std::size_t kMaxErrorBody = 64 * 1024;

/// Bounds every synchronous read and write on the socket.
///
/// Asio has no portable wrapper for SO_RCVTIMEO and SO_SNDTIMEO, and the two
/// platforms disagree about the value: Windows wants milliseconds in a DWORD,
/// POSIX a `struct timeval`. Hence setsockopt on the native handle rather
/// than a socket option type.
///
/// This is a per-operation deadline, not a whole-request one: no single recv
/// or send waits longer than @p timeout. That is what stops a silent peer
/// from blocking the client, which a whole-request deadline on a synchronous
/// call cannot do, because nothing is watching the clock while it blocks.
void apply_socket_timeouts(tcp::socket& socket, std::chrono::milliseconds timeout,
                           beast::error_code& ec) {
    ec = {};
    if (timeout.count() <= 0) return;

    const auto handle = socket.native_handle();

#ifdef _WIN32
    const DWORD value = static_cast<DWORD>(timeout.count());
    const char* data = reinterpret_cast<const char*>(&value);
    const int size = static_cast<int>(sizeof(value));
#else
    timeval value{};
    value.tv_sec = static_cast<decltype(value.tv_sec)>(timeout.count() / 1000);
    value.tv_usec = static_cast<decltype(value.tv_usec)>((timeout.count() % 1000) * 1000);
    const void* data = &value;
    const socklen_t size = static_cast<socklen_t>(sizeof(value));
#endif

    for (const int option : {SO_RCVTIMEO, SO_SNDTIMEO}) {
        if (::setsockopt(handle, SOL_SOCKET, option, data, size) != 0) {
#ifdef _WIN32
            ec.assign(::WSAGetLastError(), asio::error::get_system_category());
#else
            ec.assign(errno, asio::error::get_system_category());
#endif
            return;
        }
    }
}

bhttp::verb to_beast_verb(Method method) {
    switch (method) {
        case Method::Get: return bhttp::verb::get;
        case Method::Post: return bhttp::verb::post;
        case Method::Put: return bhttp::verb::put;
        case Method::Patch: return bhttp::verb::patch;
        case Method::Delete: return bhttp::verb::delete_;
        case Method::Head: return bhttp::verb::head;
    }
    return bhttp::verb::get;
}

/// Maps a Beast error to the kind a caller can act on. The distinction that
/// matters is "never reached the server" versus "reached it and something
/// went wrong mid-exchange", because only the first is unambiguously safe to
/// replay without an idempotency key.
TransportErrorKind classify(const beast::error_code& ec, bool connected) {
    if (ec == beast::error::timeout) return TransportErrorKind::Timeout;
    if (ec == asio::error::timed_out) return TransportErrorKind::Timeout;
    if (ec == bhttp::error::body_limit) return TransportErrorKind::TooLarge;

    static const auto& parse_category = bhttp::make_error_code(bhttp::error::bad_method).category();
    if (ec.category() == parse_category) return TransportErrorKind::Protocol;

    if (!connected) return TransportErrorKind::Connect;
    return TransportErrorKind::Io;
}

}  // namespace

std::string_view to_string(TransportErrorKind kind) {
    switch (kind) {
        case TransportErrorKind::Resolve: return "resolve";
        case TransportErrorKind::Connect: return "connect";
        case TransportErrorKind::Timeout: return "timeout";
        case TransportErrorKind::Protocol: return "protocol";
        case TransportErrorKind::TooLarge: return "too_large";
        case TransportErrorKind::Io: return "io";
        case TransportErrorKind::Configuration: return "configuration";
    }
    return "io";
}

std::optional<nlohmann::json> Response::json() const {
    auto parsed = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded()) return std::nullopt;
    return parsed;
}

// ---------------------------------------------------------------------------

struct HttpClient::Impl {
    ClientConfig config;
    ClientStats stats;

    asio::io_context io;
    std::optional<beast::tcp_stream> stream;
    bool connected{false};

    std::mt19937_64 rng{std::random_device{}()};

    explicit Impl(ClientConfig cfg) : config(std::move(cfg)) {}

    double next_random01() { return std::uniform_real_distribution<double>{0.0, 1.0}(rng); }

    void disconnect() {
        if (stream) {
            beast::error_code ec;
            stream->socket().shutdown(tcp::socket::shutdown_both, ec);
            stream->close();
        }
        stream.reset();
        connected = false;
    }

    /// Ensures a usable connection, reusing the pooled one when present.
    Expected<void, TransportError> ensure_connected() {
        if (connected && stream) {
            ++stats.reused;
            return {};
        }

        beast::error_code ec;
        tcp::resolver resolver{io};
        const auto endpoints = resolver.resolve(config.host, std::to_string(config.port), ec);
        if (ec) {
            return Unexpected<TransportError>{
                TransportError{TransportErrorKind::Resolve,
                               "cannot resolve " + config.host + ": " + ec.message(), 1}};
        }

        stream.emplace(io);

        // async_connect, not connect, and the difference is the whole
        // point: beast::basic_stream's timeouts apply to asynchronous
        // operations only. expires_after before a *synchronous* connect
        // arms a timer nothing ever consults, which is how connect_timeout
        // came to be decorative. Running the io_context here keeps the call
        // blocking from the caller's point of view while letting the timer
        // fire.
        //
        // It costs nothing in latency: a refused loopback connection takes
        // about 2 s to be reported on Windows either way -- that is the
        // platform retrying the SYN, not the choice of API. It does mean
        // connect_timeout must be set above that, or a refusal arrives as a
        // timeout, which is the right answer to "give up after less time
        // than the refusal takes" but a surprising one.
        io.restart();
        stream->expires_after(config.connect_timeout);
        ec = asio::error::would_block;
        stream->async_connect(
            endpoints, [&ec](beast::error_code result, const tcp::endpoint&) { ec = result; });
        io.run();
        if (ec) {
            stream.reset();
            return Unexpected<TransportError>{TransportError{classify(ec, /*connected=*/false),
                                                             "cannot connect to " + config.host +
                                                                 ":" + std::to_string(config.port) +
                                                                 ": " + ec.message(),
                                                             1}};
        }

        // Everything after the connect is synchronous, so Beast's timer is
        // no help there either. The socket's own receive and send timeouts
        // are, and they bound every path at once -- including the download
        // loop, which reads the body in pieces. Without them a peer that
        // stops answering without closing blocks the client forever.
        apply_socket_timeouts(stream->socket(), config.request_timeout, ec);
        if (ec) {
            stream.reset();
            return Unexpected<TransportError>{TransportError{
                TransportErrorKind::Connect, "cannot set socket timeouts: " + ec.message(), 1}};
        }

        connected = true;
        ++stats.connects;
        return {};
    }

    /// One attempt. A non-2xx answer is still a success here: it arrived.
    Result attempt_once(const Request& request) {
        if (auto ready = ensure_connected(); !ready) {
            return Unexpected<TransportError>{ready.error()};
        }

        bhttp::request<bhttp::string_body> message{to_beast_verb(request.method), request.target,
                                                   11};
        message.set(bhttp::field::host, config.host + ":" + std::to_string(config.port));
        message.set(bhttp::field::user_agent, config.user_agent);
        for (const auto& [name, value] : request.headers) message.set(name, value);
        if (request.idempotency_key) {
            message.set("Idempotency-Key", *request.idempotency_key);
        }
        message.body() = request.body;
        message.prepare_payload();

        beast::error_code ec;
        stream->expires_after(config.request_timeout);
        bhttp::write(*stream, message, ec);
        if (ec) {
            const auto kind = classify(ec, connected);
            disconnect();
            return Unexpected<TransportError>{
                TransportError{kind, "write failed: " + ec.message(), 1}};
        }

        beast::flat_buffer buffer;
        bhttp::response_parser<bhttp::string_body> parser;
        parser.body_limit(config.max_response_bytes);
        parser.skip(request.method == Method::Head);

        bhttp::read(*stream, buffer, parser, ec);
        if (ec) {
            const auto kind = classify(ec, connected);
            disconnect();
            return Unexpected<TransportError>{
                TransportError{kind, "read failed: " + ec.message(), 1}};
        }

        auto beast_response = parser.release();

        Response response;
        response.status = static_cast<int>(beast_response.result_int());
        for (const auto& field : beast_response) {
            response.headers[std::string{field.name_string()}] = std::string{field.value()};
        }
        response.body = std::move(beast_response.body());

        // The server decides whether the connection survives; honouring it is
        // what makes reuse safe.
        if (!beast_response.keep_alive()) disconnect();

        return response;
    }

    /// One download attempt.
    ///
    /// Uses a buffer_body rather than Beast's file_body because the decision
    /// of where the bytes go cannot be made until the status line has been
    /// read: a 404's body belongs in a string the caller can print, not in
    /// the file it asked for. buffer_body hands over the body in pieces and
    /// lets this function choose, which file_body -- bound to a path before
    /// the first byte arrives -- cannot.
    Expected<DownloadResponse, TransportError> attempt_download(
        const Request& request, const std::filesystem::path& destination) {
        if (auto ready = ensure_connected(); !ready) {
            return Unexpected<TransportError>{ready.error()};
        }

        bhttp::request<bhttp::empty_body> message{to_beast_verb(request.method), request.target,
                                                  11};
        message.set(bhttp::field::host, config.host + ":" + std::to_string(config.port));
        message.set(bhttp::field::user_agent, config.user_agent);
        for (const auto& [name, value] : request.headers) message.set(name, value);
        message.prepare_payload();

        beast::error_code ec;
        stream->expires_after(config.request_timeout);
        bhttp::write(*stream, message, ec);
        if (ec) {
            const auto kind = classify(ec, connected);
            disconnect();
            return Unexpected<TransportError>{
                TransportError{kind, "write failed: " + ec.message(), 1}};
        }

        beast::flat_buffer buffer;
        bhttp::response_parser<bhttp::buffer_body> parser;
        parser.body_limit(boost::none);  // The ceiling is enforced below, against the file.

        bhttp::read_header(*stream, buffer, parser, ec);
        if (ec) {
            const auto kind = classify(ec, connected);
            disconnect();
            return Unexpected<TransportError>{
                TransportError{kind, "reading the response header failed: " + ec.message(), 1}};
        }

        DownloadResponse response;
        response.status = static_cast<int>(parser.get().result_int());
        for (const auto& field : parser.get()) {
            response.headers[std::string{field.name_string()}] = std::string{field.value()};
        }

        const bool to_file = response.ok();

        std::ofstream out;
        if (to_file) {
            out.open(destination, std::ios::binary | std::ios::trunc);
            if (!out) {
                disconnect();
                return Unexpected<TransportError>{TransportError{
                    TransportErrorKind::Configuration,
                    "cannot open " + utilities::to_utf8(destination) + " for writing", 1}};
            }
        }

        std::array<char, 256 * 1024> block{};
        while (!parser.is_done()) {
            parser.get().body().data = block.data();
            parser.get().body().size = block.size();

            bhttp::read(*stream, buffer, parser, ec);

            // need_buffer just means "the block is full, drain it" -- it is
            // the normal end of every iteration, not a failure.
            if (ec == bhttp::error::need_buffer) ec = {};
            if (ec) {
                const auto kind = classify(ec, connected);
                disconnect();
                if (to_file) {
                    out.close();
                    std::error_code ignored;
                    std::filesystem::remove(destination, ignored);
                }
                return Unexpected<TransportError>{
                    TransportError{kind, "reading the response body failed: " + ec.message(), 1}};
            }

            const std::size_t written = block.size() - parser.get().body().size;
            if (written == 0) continue;

            response.bytes_written += written;

            if (config.max_download_bytes > 0 &&
                response.bytes_written > config.max_download_bytes) {
                disconnect();
                out.close();
                std::error_code ignored;
                std::filesystem::remove(destination, ignored);
                return Unexpected<TransportError>{TransportError{
                    TransportErrorKind::TooLarge, "the response exceeded max_download_bytes", 1}};
            }

            if (to_file) {
                out.write(block.data(), static_cast<std::streamsize>(written));
                if (!out) {
                    disconnect();
                    out.close();
                    std::error_code ignored;
                    std::filesystem::remove(destination, ignored);
                    return Unexpected<TransportError>{TransportError{
                        TransportErrorKind::Io,
                        "writing " + utilities::to_utf8(destination) + " failed", 1}};
                }
            } else if (response.body.size() < kMaxErrorBody) {
                // Keep enough of an error to be readable and no more: a
                // server that answers an error with a gigabyte should not be
                // able to make the client buffer it.
                response.body.append(block.data(),
                                     std::min(written, kMaxErrorBody - response.body.size()));
            }
        }

        if (to_file) {
            out.flush();
            const bool good = static_cast<bool>(out);
            out.close();
            if (!good) {
                std::error_code ignored;
                std::filesystem::remove(destination, ignored);
                return Unexpected<TransportError>{
                    TransportError{TransportErrorKind::Io,
                                   "flushing " + utilities::to_utf8(destination) + " failed", 1}};
            }
        } else {
            // Nothing was written, so nothing should be left behind under a
            // name the caller may be about to rename into place.
            std::error_code ignored;
            std::filesystem::remove(destination, ignored);
        }

        if (!parser.get().keep_alive()) disconnect();
        return response;
    }
};

// ---------------------------------------------------------------------------

HttpClient::HttpClient(ClientConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

HttpClient::~HttpClient() { impl_->disconnect(); }

Result HttpClient::send(const Request& request) {
    auto& impl = *impl_;
    ++impl.stats.requests;

    const int max_attempts = std::max(1, impl.config.retry.max_attempts);
    const bool replayable = may_replay(request.method, request.idempotency_key.has_value());

    TransportError last_error{TransportErrorKind::Io, "no attempt was made", 0};

    /// Carried from one attempt to the next: a `Retry-After` on the response
    /// that failed governs the wait before the following try.
    std::string pending_retry_after;

    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        if (attempt > 1) {
            auto delay = backoff_delay(impl.config.retry, attempt, impl.next_random01());

            // A server that said how long to wait overrides the computed
            // backoff, but never past max_delay.
            if (!pending_retry_after.empty()) {
                if (const auto hinted = parse_retry_after(pending_retry_after)) {
                    delay = std::min(*hinted, impl.config.retry.max_delay);
                }
                pending_retry_after.clear();
            }

            ++impl.stats.retries;
            spdlog::debug("retrying {} {} in {} ms (attempt {}/{})", to_string(request.method),
                          request.target, delay.count(), attempt, max_attempts);
            std::this_thread::sleep_for(delay);
        }

        ++impl.stats.attempts;
        Result result = impl.attempt_once(request);

        if (result) {
            result->attempts = attempt;

            if (attempt < max_attempts && replayable && is_retryable_status(result->status)) {
                if (const auto* value = [&]() -> const std::string* {
                        const auto it = result->headers.find("Retry-After");
                        return it == result->headers.end() ? nullptr : &it->second;
                    }()) {
                    pending_retry_after = *value;
                }
                last_error = TransportError{TransportErrorKind::Io,
                                            "status " + std::to_string(result->status), attempt};
                continue;
            }
            return result;
        }

        last_error = result.error();
        last_error.attempts = attempt;

        // A transport failure is only replayed when the method allows it.
        // Otherwise the caller gets the failure and decides, because this
        // layer cannot know whether the server already acted on the request.
        if (!replayable) return Unexpected<TransportError>{last_error};
    }

    return Unexpected<TransportError>{last_error};
}

Result HttpClient::get(std::string target, HeaderMap headers) {
    Request request;
    request.method = Method::Get;
    request.target = std::move(target);
    request.headers = std::move(headers);
    return send(request);
}

Result HttpClient::post_json(std::string target, const nlohmann::json& payload,
                             std::string idempotency_key, HeaderMap headers) {
    Request request;
    request.method = Method::Post;
    request.target = std::move(target);
    request.headers = std::move(headers);
    request.headers["Content-Type"] = "application/json; charset=utf-8";
    request.body = payload.dump();
    request.idempotency_key = std::move(idempotency_key);
    return send(request);
}

Result HttpClient::put_bytes(std::string target, std::string body, HeaderMap headers) {
    Request request;
    request.method = Method::Put;
    request.target = std::move(target);
    request.headers = std::move(headers);
    request.body = std::move(body);
    return send(request);
}

Result HttpClient::del(std::string target, HeaderMap headers) {
    Request request;
    request.method = Method::Delete;
    request.target = std::move(target);
    request.headers = std::move(headers);
    return send(request);
}

DownloadResult HttpClient::download_to_file(std::string target,
                                            const std::filesystem::path& destination,
                                            HeaderMap headers) {
    auto& impl = *impl_;
    ++impl.stats.requests;

    Request request;
    request.method = Method::Get;
    request.target = std::move(target);
    request.headers = std::move(headers);

    const int max_attempts = std::max(1, impl.config.retry.max_attempts);

    TransportError last_error{TransportErrorKind::Io, "no attempt was made", 0};

    // A GET is idempotent, and every attempt truncates the file before it
    // writes, so retrying cannot produce a spliced body.
    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        if (attempt > 1) {
            const auto delay = backoff_delay(impl.config.retry, attempt, impl.next_random01());
            ++impl.stats.retries;
            spdlog::debug("retrying download {} in {} ms (attempt {}/{})", request.target,
                          delay.count(), attempt, max_attempts);
            std::this_thread::sleep_for(delay);
        }

        ++impl.stats.attempts;
        auto result = impl.attempt_download(request, destination);

        if (result) {
            result->attempts = attempt;
            if (attempt < max_attempts && is_retryable_status(result->status)) {
                last_error = TransportError{TransportErrorKind::Io,
                                            "status " + std::to_string(result->status), attempt};
                continue;
            }
            return result;
        }

        last_error = result.error();
        last_error.attempts = attempt;

        // TooLarge is a verdict, not a transient fault: trying again would
        // download the same oversized body and reach the same limit.
        if (last_error.kind == TransportErrorKind::TooLarge ||
            last_error.kind == TransportErrorKind::Configuration) {
            return Unexpected<TransportError>{last_error};
        }
    }

    return Unexpected<TransportError>{last_error};
}

void HttpClient::close() { impl_->disconnect(); }

const ClientStats& HttpClient::stats() const noexcept { return impl_->stats; }

void HttpClient::reset_stats() { impl_->stats = ClientStats{}; }

const ClientConfig& HttpClient::config() const noexcept { return impl_->config; }

}  // namespace syncbox::net
