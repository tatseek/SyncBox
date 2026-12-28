#pragma once

/// @file
/// Transport-independent HTTP request and response types.
///
/// Handlers are written against these rather than against Boost.Beast types.
/// That keeps every route unit-testable without a socket, and keeps one HTTP
/// library from spreading through the whole server.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "syncbox/utilities/header_map.hpp"

namespace syncbox::http {

/// The methods this server routes. Anything else is answered 501.
enum class Method : std::uint8_t { Get, Post, Put, Patch, Delete, Head, Options };

/// Lowercase spelling, e.g. Method::Get -> "GET".
std::string_view to_string(Method method);

/// Parses an uppercase method name. Returns nullopt for anything unrouted.
std::optional<Method> method_from_string(std::string_view name);

/// Field storage. Defined in shared/ because the client needs the same
/// case-insensitive behaviour; see syncbox::CaseInsensitiveLess.
using HeaderMap = syncbox::HeaderMap;

/// A parsed inbound request.
struct Request {
    Method method{Method::Get};
    std::string target;                                       ///< Raw, exactly as received.
    std::string path;                                         ///< Decoded, no query.
    std::vector<std::pair<std::string, std::string>> query;   ///< Decoded, in order.
    HeaderMap headers;
    std::string body;
    std::map<std::string, std::string> params;  ///< Filled by the router from `{name}` segments.
    std::string request_id;                     ///< Assigned per connection-request, echoed in logs.

    /// Returns the header value, or nullptr when absent.
    [[nodiscard]] const std::string* header(std::string_view name) const;

    /// Returns the first value for @p key, or nullopt. A repeated key keeps
    /// every occurrence in `query`; this accessor deliberately exposes only
    /// the first, so a caller that wants them all has to say so.
    [[nodiscard]] std::optional<std::string> query_value(std::string_view key) const;

    /// Returns every value for @p key, in order.
    [[nodiscard]] std::vector<std::string> query_values(std::string_view key) const;

    /// Returns the router-captured path parameter, or nullopt.
    [[nodiscard]] std::optional<std::string> param(std::string_view name) const;
};

/// An outbound response. Construct through the factories below rather than
/// filling fields by hand, so the content type is never forgotten.
struct Response {
    int status{200};
    HeaderMap headers;
    std::string body;

    /// When set, the transport streams this file instead of `body`, which
    /// stays empty.
    ///
    /// Buffering a blob into `body` would mean a 4 GiB download needs 4 GiB
    /// of server memory, and eight concurrent ones need 32 GiB. The path is
    /// always one the server derived from a storage key, never anything a
    /// client sent (ADR-014).
    std::optional<std::filesystem::path> file_path;

    /// Length of `file_path`, read when the response was built. Carried
    /// rather than re-stat'ed at send time so `Content-Length` and the
    /// handler's own view of the blob cannot disagree.
    std::uint64_t file_size{0};

    static Response json(int status, const nlohmann::json& payload);
    static Response text(int status, std::string body);
    static Response no_content();

    /// Streams @p path as the body.
    ///
    /// @param size         bytes the file held when the caller checked.
    /// @param content_type defaults to octet-stream: content the server
    ///                     stores on a user's behalf is never served with a
    ///                     type a browser will execute or render inline.
    static Response file(int status, std::filesystem::path path, std::uint64_t size,
                         std::string content_type = "application/octet-stream");

    /// True when this response is served from a file rather than from `body`.
    [[nodiscard]] bool streams_file() const noexcept { return file_path.has_value(); }

    /// Bytes the entity holds, from whichever source it uses.
    [[nodiscard]] std::uint64_t content_length() const noexcept {
        return file_path ? file_size : static_cast<std::uint64_t>(body.size());
    }

    /// Sets or replaces a header. Returns *this so calls can chain.
    Response& with_header(std::string name, std::string value);
};

/// The reason phrase for a status code, e.g. 404 -> "Not Found".
/// Returns "Unknown" for a code this server never emits.
std::string_view reason_phrase(int status);

}  // namespace syncbox::http
