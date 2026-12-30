#include "syncbox/utilities/path_encoding.hpp"

namespace syncbox::utilities {
namespace {

/// char8_t and char are distinct types with identical representation, so
/// this is a reinterpretation and never a conversion. std::u8string exists
/// precisely to carry UTF-8 through the type system; std::string is what the
/// rest of the program, the protocol and SQLite all speak.
std::string narrow(const std::u8string& text) {
    return std::string{reinterpret_cast<const char*>(text.data()), text.size()};
}

}  // namespace

std::string to_utf8(const std::filesystem::path& path) { return narrow(path.u8string()); }

std::string generic_utf8(const std::filesystem::path& path) {
    return narrow(path.generic_u8string());
}

std::filesystem::path from_utf8(std::string_view text) {
    return std::filesystem::path{
        std::u8string{reinterpret_cast<const char8_t*>(text.data()), text.size()}};
}

}  // namespace syncbox::utilities
