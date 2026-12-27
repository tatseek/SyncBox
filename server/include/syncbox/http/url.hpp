#pragma once

/// @file
/// URL parsing helpers: percent-decoding, path splitting and query strings.
///
/// These are deliberately free of any HTTP library type so they can be unit
/// tested without a socket. Everything here operates on bytes, not on text in
/// a particular encoding: percent-decoding yields raw octets, which for a
/// conforming client are UTF-8.

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace syncbox::http {

/// Decodes `%XX` escapes. When @p plus_is_space is true, `+` becomes a space,
/// which is correct for a query string but never for a path.
///
/// Returns nullopt when the input is malformed: a `%` not followed by two
/// hexadecimal digits. A decoded NUL byte is also rejected, because every
/// consumer downstream treats strings as NUL-free.
std::optional<std::string> percent_decode(std::string_view input, bool plus_is_space = false);

/// Splits a decoded path into its non-empty segments.
///
/// `/a/b/` and `/a//b` both yield {"a", "b"}: empty segments carry no meaning
/// in this API, and collapsing them here means the router never has to.
std::vector<std::string> split_path(std::string_view path);

/// A request target split into its path and query parts.
struct TargetParts {
    std::string path;                                             ///< Decoded, with escapes resolved.
    std::vector<std::pair<std::string, std::string>> query;       ///< Decoded, in order of appearance.
};

/// Splits a raw request target such as `/api/v1/files?cursor=12&limit=50`.
///
/// Returns nullopt when the target does not begin with `/`, or when any
/// percent-escape in it is malformed. An absolute-form target (`http://...`)
/// is rejected: this server is not a proxy.
///
/// A key with no `=` yields an empty value; a repeated key is kept twice,
/// because silently dropping one hides a client bug.
std::optional<TargetParts> parse_target(std::string_view target);

}  // namespace syncbox::http
