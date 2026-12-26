#include "syncbox/models/relative_path.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace syncbox::models {
namespace {

/// Characters Win32 refuses in a filename. '/' and '\' are excluded because
/// they are handled as separators before this check runs.
constexpr std::string_view kIllegalCharacters = "<>:\"|?*";

/// Device names reserved by Win32 in every directory. A name matches when the
/// stem equals one of these, so "CON", "con.txt" and "Con.tar.gz" all match.
constexpr std::array<std::string_view, 22> kReservedNames{
    "CON", "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
    "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
    "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};

[[nodiscard]] char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] bool equals_ascii_ci(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(),
                      [](char x, char y) { return ascii_lower(x) == ascii_lower(y); });
}

/// Splits on '/' without collapsing anything: an empty component is an error
/// to report, not something to silently drop.
[[nodiscard]] std::vector<std::string_view> split(std::string_view path) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) {
            parts.push_back(path.substr(start));
            break;
        }
        parts.push_back(path.substr(start, slash - start));
        start = slash + 1;
    }
    return parts;
}

/// True if @p raw is rooted, or carries a Windows drive or UNC prefix.
[[nodiscard]] bool looks_absolute(std::string_view raw) noexcept {
    if (raw.empty()) {
        return false;
    }
    if (raw.front() == '/') {
        return true;
    }
    // "C:..." or "c:..." -- a drive-qualified path, relative or not.
    if (raw.size() >= 2 && raw[1] == ':' &&
        ((raw[0] >= 'A' && raw[0] <= 'Z') || (raw[0] >= 'a' && raw[0] <= 'z'))) {
        return true;
    }
    return false;
}

}  // namespace

std::string_view describe(PathError error) noexcept {
    switch (error) {
        case PathError::Empty:
            return "path is empty";
        case PathError::Absolute:
            return "path must be relative to the sync root";
        case PathError::DotComponent:
            return "path contains a '.' component";
        case PathError::TraversalComponent:
            return "path contains a '..' component";
        case PathError::EmptyComponent:
            return "path contains an empty component";
        case PathError::TrailingDotOrSpace:
            return "a path component ends with '.' or a space, which Windows strips";
        case PathError::ReservedName:
            return "a path component is a Windows reserved device name";
        case PathError::IllegalCharacter:
            return "path contains a character that is illegal on Windows";
        case PathError::TooLong:
            return "path exceeds the maximum supported length";
    }
    return "unknown path error";
}

std::string fold_case_ascii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char c : input) {
        out.push_back(ascii_lower(c));
    }
    return out;
}

bool is_reserved_device_name(std::string_view component) noexcept {
    // Compare the stem only: Win32 reserves "CON" in "CON.txt" as well.
    const std::size_t dot = component.find('.');
    const std::string_view stem = (dot == std::string_view::npos)
                                      ? component
                                      : component.substr(0, dot);
    return std::any_of(kReservedNames.begin(), kReservedNames.end(),
                       [stem](std::string_view reserved) {
                           return equals_ascii_ci(stem, reserved);
                       });
}

Expected<RelativePath, PathError> RelativePath::make(std::string_view raw) {
    if (raw.empty()) {
        return Unexpected<PathError>{PathError::Empty};
    }
    if (raw.size() > kMaxLength) {
        return Unexpected<PathError>{PathError::TooLong};
    }
    if (looks_absolute(raw)) {
        return Unexpected<PathError>{PathError::Absolute};
    }

    // Normalize separators first so every later rule sees one spelling.
    std::string unified{raw};
    std::replace(unified.begin(), unified.end(), '\\', '/');

    // A trailing slash is a formatting artefact, not an empty component.
    while (unified.size() > 1 && unified.back() == '/') {
        unified.pop_back();
    }
    if (unified.empty()) {
        return Unexpected<PathError>{PathError::Empty};
    }
    // Catches both "/" and a lone "\\", which converts to "/" above. Reporting
    // these as Absolute rather than Empty keeps the two spellings consistent.
    if (unified.front() == '/') {
        return Unexpected<PathError>{PathError::Absolute};
    }

    for (const std::string_view part : split(unified)) {
        if (part.empty()) {
            return Unexpected<PathError>{PathError::EmptyComponent};
        }
        if (part == ".") {
            return Unexpected<PathError>{PathError::DotComponent};
        }
        if (part == "..") {
            return Unexpected<PathError>{PathError::TraversalComponent};
        }
        if (part.back() == '.' || part.back() == ' ') {
            return Unexpected<PathError>{PathError::TrailingDotOrSpace};
        }
        if (is_reserved_device_name(part)) {
            return Unexpected<PathError>{PathError::ReservedName};
        }
        for (const char c : part) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || kIllegalCharacters.find(c) != std::string_view::npos) {
                return Unexpected<PathError>{PathError::IllegalCharacter};
            }
        }
    }

    std::string normalized = fold_case_ascii(unified);
    return RelativePath{std::move(unified), std::move(normalized)};
}

Expected<RelativePath, PathError> RelativePath::relative_to(
    const std::filesystem::path& absolute, const std::filesystem::path& root) {
    std::error_code ec;
    const std::filesystem::path rel = std::filesystem::relative(absolute, root, ec);
    if (ec || rel.empty()) {
        return Unexpected<PathError>{PathError::Absolute};
    }
    // relative() happily produces "../x" for a path outside root; make()
    // rejects that, which is the containment check (spec section 16.2).
    return make(rel.generic_string());
}

std::vector<std::string_view> RelativePath::components() const {
    return split(display_);
}

std::string_view RelativePath::filename() const noexcept {
    const std::size_t slash = display_.find_last_of('/');
    return (slash == std::string::npos)
               ? std::string_view{display_}
               : std::string_view{display_}.substr(slash + 1);
}

std::filesystem::path RelativePath::to_native(const std::filesystem::path& root) const {
    return root / std::filesystem::path{display_};
}

}  // namespace syncbox::models
