#include "syncbox/http/url.hpp"

#include <cctype>

namespace syncbox::http {
namespace {

std::optional<int> hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return std::nullopt;
}

}  // namespace

std::optional<std::string> percent_decode(std::string_view input, bool plus_is_space) {
    std::string out;
    out.reserve(input.size());

    for (std::size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '%') {
            if (i + 2 >= input.size()) return std::nullopt;
            const auto hi = hex_value(input[i + 1]);
            const auto lo = hex_value(input[i + 2]);
            if (!hi || !lo) return std::nullopt;
            const int byte = (*hi << 4) | *lo;
            if (byte == 0) return std::nullopt;  // NUL is never legitimate here.
            out.push_back(static_cast<char>(byte));
            i += 2;
        } else if (c == '+' && plus_is_space) {
            out.push_back(' ');
        } else if (c == '\0') {
            return std::nullopt;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::vector<std::string> split_path(std::string_view path) {
    std::vector<std::string> segments;
    std::size_t start = 0;

    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = (slash == std::string_view::npos) ? path.size() : slash;
        if (end > start) segments.emplace_back(path.substr(start, end - start));
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return segments;
}

std::optional<TargetParts> parse_target(std::string_view target) {
    if (target.empty() || target.front() != '/') return std::nullopt;

    // Strip a fragment: a conforming client never sends one, but a
    // non-conforming one must not be able to smuggle bytes past the router.
    if (const std::size_t hash = target.find('#'); hash != std::string_view::npos) {
        target = target.substr(0, hash);
    }

    std::string_view raw_path = target;
    std::string_view raw_query;
    if (const std::size_t q = target.find('?'); q != std::string_view::npos) {
        raw_path = target.substr(0, q);
        raw_query = target.substr(q + 1);
    }

    auto decoded_path = percent_decode(raw_path, /*plus_is_space=*/false);
    if (!decoded_path) return std::nullopt;

    TargetParts parts;
    parts.path = std::move(*decoded_path);

    std::size_t start = 0;
    while (start < raw_query.size()) {
        std::size_t amp = raw_query.find('&', start);
        if (amp == std::string_view::npos) amp = raw_query.size();

        const std::string_view pair = raw_query.substr(start, amp - start);
        start = amp + 1;
        if (pair.empty()) continue;

        const std::size_t eq = pair.find('=');
        const std::string_view raw_key = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        const std::string_view raw_val =
            (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);

        auto key = percent_decode(raw_key, /*plus_is_space=*/true);
        auto val = percent_decode(raw_val, /*plus_is_space=*/true);
        if (!key || !val) return std::nullopt;

        parts.query.emplace_back(std::move(*key), std::move(*val));
    }

    return parts;
}

}  // namespace syncbox::http
