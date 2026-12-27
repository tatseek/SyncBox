#pragma once

/// @file
/// HTTP field storage, shared by the server and the client.
///
/// Field names are case-insensitive (RFC 9110 5.1). Storing them in a plain
/// std::map works until a client sends `content-type` instead of
/// `Content-Type`, so the comparator lives here, defined once, rather than
/// being written twice and getting it right once.

#include <map>
#include <string>
#include <string_view>

namespace syncbox {

/// ASCII case-insensitive ordering. Transparent, so a lookup by
/// std::string_view does not allocate.
///
/// Deliberately ASCII-only: HTTP field names are restricted to ASCII tokens,
/// and a locale-aware fold would make header lookup depend on the machine's
/// locale, which is a bug waiting for a non-English deployment.
struct CaseInsensitiveLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const;
};

using HeaderMap = std::map<std::string, std::string, CaseInsensitiveLess>;

}  // namespace syncbox
