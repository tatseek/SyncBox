/// @file
/// Paths carry UTF-8, on every platform (syncbox/utilities/path_encoding.hpp).

#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "syncbox/utilities/path_encoding.hpp"

namespace syncbox::utilities {
namespace {

TEST(PathEncoding, AsciiIsUnchanged) {
    EXPECT_EQ(generic_utf8(std::filesystem::path{"notes/today.txt"}), "notes/today.txt");
    EXPECT_EQ(from_utf8("notes/today.txt"), std::filesystem::path{"notes/today.txt"});
}

TEST(PathEncoding, GenericFormUsesForwardSlashes) {
    const std::filesystem::path nested = std::filesystem::path{"a"} / "b" / "c.txt";
    EXPECT_EQ(generic_utf8(nested), "a/b/c.txt");
}

/// The case that used to throw: a name the Western code page cannot spell.
TEST(PathEncoding, ANameOutsideTheCodePageConverts) {
    const std::filesystem::path chinese{std::u8string{u8"\u4e2d\u6587.txt"}};
    EXPECT_EQ(generic_utf8(chinese), "\xe4\xb8\xad\xe6\x96\x87.txt");
}

TEST(PathEncoding, EveryScriptRoundTrips) {
    const std::string names[] = {
        "caf\xc3\xa9.txt",                                               // Latin-1 supplement
        "\xd1\x80\xd1\x83\xd1\x81\xd1\x81\xd0\xba\xd0\xb8\xd0\xb9.txt",  // Cyrillic
        "\xe4\xb8\xad\xe6\x96\x87/\xe6\x96\x87\xe4\xbb\xb6.txt",         // CJK, nested
        "emoji \xf0\x9f\x93\x81.txt",                    // outside the BMP: a surrogate pair
        "\xd8\xa7\xd9\x84\xd9\x85\xd9\x84\xd9\x81.txt",  // Arabic
    };

    for (const auto& name : names) {
        EXPECT_EQ(generic_utf8(from_utf8(name)), name) << "did not survive: " << name;
    }
}

/// A surrogate pair is one character to a user and two UTF-16 units to
/// Windows. Round-tripping it proves the conversion is not counting units.
TEST(PathEncoding, AnAstralCharacterSurvives) {
    const std::string folder = "\xf0\x9f\x93\x81";  // U+1F4C1
    const auto path = from_utf8(folder);
    EXPECT_EQ(generic_utf8(path), folder);
}

TEST(PathEncoding, EmptyIsEmpty) {
    EXPECT_EQ(generic_utf8(std::filesystem::path{}), "");
    EXPECT_TRUE(from_utf8("").empty());
}

/// to_utf8 keeps the platform's own separator; generic_utf8 does not. Both
/// are UTF-8, which is the only thing the rest of the program relies on.
TEST(PathEncoding, NativeFormKeepsThePlatformSeparator) {
    const std::filesystem::path nested = std::filesystem::path{"a"} / "b.txt";
    const std::string native = to_utf8(nested);
    EXPECT_NE(native.find("b.txt"), std::string::npos);
    EXPECT_EQ(generic_utf8(nested), "a/b.txt");
}

}  // namespace
}  // namespace syncbox::utilities
