#include "syncbox/models/conflict_name.hpp"

#include <algorithm>
#include <cctype>

namespace syncbox::models {
namespace {

constexpr std::string_view kMarker = " (conflict ";

/// Characters Win32 forbids in a component, plus the separators and the
/// parentheses this scheme uses as delimiters.
///
/// Written with explicit escapes rather than a raw string: in a raw string
/// the closing parenthesis is the delimiter, so `)` silently drops out of
/// the set and conflict labels keep a stray bracket that unbalances the
/// marker.
bool is_forbidden(char c) {
    constexpr std::string_view forbidden = "<>:\"|?*/\\()";
    return forbidden.find(c) != std::string_view::npos;
}

bool is_space(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

/// A control character that is not whitespace. Tab and newline are handled
/// as whitespace instead, so they collapse to a space rather than vanishing
/// and running two words together.
bool is_control(char c) {
    return static_cast<unsigned char>(c) < 0x20 && !is_space(c);
}

}  // namespace

std::string sanitize_label(std::string_view label, std::size_t max_length) {
    std::string cleaned;
    cleaned.reserve(std::min(label.size(), max_length));

    bool pending_space = false;
    for (const char c : label) {
        // Whitespace first: a tab is both whitespace and a control
        // character, and dropping it outright would turn "tab\there" into
        // "tabhere".
        if (is_space(c)) {
            // Collapse rather than drop, so "my  laptop" becomes
            // "my laptop" and not "mylaptop".
            pending_space = !cleaned.empty();
            continue;
        }
        if (is_control(c) || is_forbidden(c)) continue;

        // Collapse runs of dots. Stripping "/" from "../../etc" would
        // otherwise leave "....etc" embedded in a filename -- harmless,
        // because RelativePath rejects ".." only as a whole component and
        // the marker text surrounds it, but there is no reason to carry a
        // traversal attempt into a name a user will read.
        if (c == '.' && !cleaned.empty() && cleaned.back() == '.') continue;

        if (pending_space) {
            if (cleaned.size() + 1 >= max_length) break;
            cleaned.push_back(' ');
            pending_space = false;
        }
        if (cleaned.size() >= max_length) break;
        cleaned.push_back(c);
    }

    // A leading dot would make the label look like the start of a hidden
    // file to anyone reading the name.
    std::size_t first = 0;
    while (first < cleaned.size() && cleaned[first] == '.') ++first;
    cleaned.erase(0, first);

    // A trailing '.' or ' ' is silently stripped by Win32, which would make
    // the name we store differ from the name on disk.
    while (!cleaned.empty() && (cleaned.back() == '.' || cleaned.back() == ' ')) {
        cleaned.pop_back();
    }
    return cleaned;
}

Expected<RelativePath, PathError> make_conflict_path(const RelativePath& original,
                                                     std::string_view device_label,
                                                     std::string_view content_hash,
                                                     std::string_view fallback_id) {
    std::string label = sanitize_label(device_label);
    if (label.empty()) label = sanitize_label(fallback_id);
    if (label.empty()) label = "device";

    // Eight hex characters: enough that two different edits from one device
    // do not collide in practice, short enough to stay readable.
    std::string discriminator{content_hash.substr(0, std::min<std::size_t>(8, content_hash.size()))};
    if (discriminator.empty()) discriminator = "00000000";

    const std::string& display = original.display();

    // Split off the directory part, which is untouched: a conflict copy sits
    // beside the file it conflicts with.
    const auto slash = display.find_last_of('/');
    const std::string directory =
        slash == std::string::npos ? std::string{} : display.substr(0, slash + 1);
    const std::string filename =
        slash == std::string::npos ? display : display.substr(slash + 1);

    // The extension is the last dot that is not the first character, so a
    // dotfile like ".gitignore" keeps its name intact rather than being read
    // as an empty stem with a "gitignore" extension.
    const auto dot = filename.find_last_of('.');
    const bool has_extension = dot != std::string::npos && dot > 0;
    const std::string stem = has_extension ? filename.substr(0, dot) : filename;
    const std::string extension = has_extension ? filename.substr(dot) : std::string{};

    const std::string candidate =
        directory + stem + std::string{kMarker} + label + " " + discriminator + ")" + extension;

    // Back through the same validation as any other path: the label came
    // from the user, and sanitising is not a substitute for checking.
    return RelativePath::make(candidate);
}

bool looks_like_conflict_copy(std::string_view path) noexcept {
    const auto marker = path.rfind(kMarker);
    if (marker == std::string_view::npos) return false;
    // The closing parenthesis has to come after the marker, in the same
    // component.
    const auto close = path.find(')', marker);
    if (close == std::string_view::npos) return false;
    return path.find('/', marker) == std::string_view::npos;
}

}  // namespace syncbox::models
