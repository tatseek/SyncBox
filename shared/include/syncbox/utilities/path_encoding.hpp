#pragma once

/// @file
/// The one narrow encoding this project uses for paths: UTF-8.
///
/// `std::filesystem::path` holds wide characters on Windows, and its
/// `string()` and `generic_string()` convert to the process's **active code
/// page**. That is lossy, locale-dependent, and for any character the code
/// page cannot represent it does not round-trip -- it throws. A Chinese or
/// Cyrillic filename on a Western Windows install is enough:
///
///     std::filesystem::path p = L"\u4e2d\u6587.txt";
///     p.generic_string();   // throws std::system_error
///
/// The reverse is worse, because it is silent: `path{some_utf8_string}`
/// reads those bytes in the code page too, so a correct UTF-8 path arriving
/// from the server becomes a file with a mangled name rather than an error.
///
/// Every conversion between a path and a narrow string goes through these
/// four functions, so neither mistake has a place left to happen. They are
/// trivial on platforms whose native narrow encoding is already UTF-8, and
/// correct on the one whose is not.

#include <filesystem>
#include <string>
#include <string_view>

namespace syncbox::utilities {

/// The path as UTF-8, in its native form (backslashes on Windows).
[[nodiscard]] std::string to_utf8(const std::filesystem::path& path);

/// The path as UTF-8, in generic form (always forward slashes). This is the
/// form the protocol and the state database use, so it is the common case.
[[nodiscard]] std::string generic_utf8(const std::filesystem::path& path);

/// A path from UTF-8 bytes, whatever the platform's narrow encoding is.
[[nodiscard]] std::filesystem::path from_utf8(std::string_view text);

}  // namespace syncbox::utilities
