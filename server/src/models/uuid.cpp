#include "syncbox/models/uuid.hpp"

#include <array>
#include <cstdio>
#include <random>

namespace syncbox {
namespace {

/// Seeded once per process from the system entropy source. std::random_device
/// is used only for seeding: on some implementations it is slow, and on none
/// is it guaranteed fast enough to call per id.
std::mt19937_64& generator() {
    static thread_local std::mt19937_64 engine = [] {
        std::random_device device;
        std::seed_seq seed{device(), device(), device(), device(),
                           device(), device(), device(), device()};
        return std::mt19937_64{seed};
    }();
    return engine;
}

bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

char to_lower_hex(char c) {
    return (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c;
}

}  // namespace

std::string generate_uuid() {
    auto& engine = generator();
    std::uint64_t high = engine();
    std::uint64_t low = engine();

    // RFC 4122: version 4 in the high nibble of byte 6, variant 10xx in the
    // top bits of byte 8.
    high = (high & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;
    low = (low & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;

    std::array<char, 37> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>(high >> 32),
                  static_cast<unsigned>((high >> 16) & 0xFFFF),
                  static_cast<unsigned>(high & 0xFFFF),
                  static_cast<unsigned>(low >> 48),
                  static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFull));

    return std::string{buffer.data()};
}

bool is_uuid(std::string_view text) {
    if (text.size() != 36) return false;

    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool should_be_dash = (i == 8 || i == 13 || i == 18 || i == 23);
        if (should_be_dash) {
            if (text[i] != '-') return false;
        } else if (!is_hex(text[i])) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> normalize_uuid(std::string_view text) {
    if (!is_uuid(text)) return std::nullopt;

    std::string lowered;
    lowered.reserve(text.size());
    for (char c : text) lowered.push_back(to_lower_hex(c));
    return lowered;
}

}  // namespace syncbox
