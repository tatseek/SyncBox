/// @file
/// Naming a conflict copy (spec 13.5).
///
/// The property that matters is determinism: the same device committing the
/// same content against the same stale base must produce the same name every
/// time, or a client retrying through a flaky link fills the directory with
/// near-identical files.

#include <gtest/gtest.h>

#include <string>

#include "syncbox/models/conflict_name.hpp"

using syncbox::models::looks_like_conflict_copy;
using syncbox::models::make_conflict_path;
using syncbox::models::RelativePath;
using syncbox::models::sanitize_label;

namespace {

RelativePath path(std::string_view text) {
    auto made = RelativePath::make(text);
    EXPECT_TRUE(made.has_value()) << "test fixture path is invalid: " << text;
    return *made;
}

constexpr std::string_view kHash = "3f9a1c22deadbeef0011223344556677"
                                   "8899aabbccddeeff00112233445566aa";

}  // namespace

TEST(ConflictName, PutsTheMarkerBeforeTheExtension) {
    auto result = make_conflict_path(path("notes/report.txt"), "laptop", kHash, "fallback");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "notes/report (conflict laptop 3f9a1c22).txt");
}

TEST(ConflictName, KeepsTheCopyBesideTheOriginal) {
    auto result = make_conflict_path(path("a/b/c/deep.md"), "pc", kHash, "fallback");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "a/b/c/deep (conflict pc 3f9a1c22).md");
}

TEST(ConflictName, IsDeterministic) {
    // The same inputs twice. A name built from the clock would differ here,
    // and every retry would leave another copy behind.
    auto first = make_conflict_path(path("x.bin"), "laptop", kHash, "id");
    auto second = make_conflict_path(path("x.bin"), "laptop", kHash, "id");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first->display(), second->display());
}

TEST(ConflictName, DifferentContentFromOneDeviceGetsDifferentNames) {
    const std::string other = "aabbccdd" + std::string(56, '0');
    auto first = make_conflict_path(path("x.bin"), "laptop", kHash, "id");
    auto second = make_conflict_path(path("x.bin"), "laptop", other, "id");
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(first->display(), second->display());
}

TEST(ConflictName, HandlesAFileWithNoExtension) {
    auto result = make_conflict_path(path("Makefile"), "laptop", kHash, "id");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "Makefile (conflict laptop 3f9a1c22)");
}

TEST(ConflictName, LeavesADotfileNameIntact) {
    // ".gitignore" is a name, not an empty stem with a "gitignore" extension.
    auto result = make_conflict_path(path(".gitignore"), "laptop", kHash, "id");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), ".gitignore (conflict laptop 3f9a1c22)");
}

TEST(ConflictName, UsesOnlyTheLastDotAsTheExtension) {
    auto result = make_conflict_path(path("archive.tar.gz"), "laptop", kHash, "id");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "archive.tar (conflict laptop 3f9a1c22).gz");
}

TEST(ConflictName, FallsBackWhenTheDeviceNameSanitisesToNothing) {
    auto result = make_conflict_path(path("x.txt"), "////", kHash, "device-7");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "x (conflict device-7 3f9a1c22).txt");
}

TEST(ConflictName, FallsBackAgainWhenEvenTheIdIsUnusable) {
    auto result = make_conflict_path(path("x.txt"), "", kHash, "");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->display(), "x (conflict device 3f9a1c22).txt");
}

TEST(ConflictName, TheResultIsAValidRelativePath) {
    // A device name is user-supplied text on its way to becoming a filename.
    for (const std::string_view label : {"../../etc", "C:\\windows", "CON", "a\"b|c?d*e",
                                         "trailing...", "   "}) {
        auto result = make_conflict_path(path("dir/file.txt"), label, kHash, "id");
        ASSERT_TRUE(result.has_value()) << "rejected for label: " << label;

        // Validation happens inside make_conflict_path, so anything it
        // returns is already a valid RelativePath. What these assert is the
        // narrower property that matters here: the copy lands beside the
        // original and nowhere else.
        EXPECT_TRUE(result->display().starts_with("dir/")) << result->display();
        EXPECT_EQ(result->display().find('\\'), std::string::npos);

        // Exactly two components: the directory and the file. A label that
        // smuggled in a separator would make more.
        EXPECT_EQ(result->components().size(), 2u) << result->display();

        // And no component is a traversal, which is the real danger a
        // ".." in the label would pose.
        for (const auto part : result->components()) {
            EXPECT_NE(part, "..") << result->display();
            EXPECT_NE(part, ".") << result->display();
        }
    }
}

TEST(ConflictName, ALongDeviceNameIsTruncatedRatherThanRejected) {
    const std::string long_name(300, 'z');
    auto result = make_conflict_path(path("x.txt"), long_name, kHash, "id");
    ASSERT_TRUE(result.has_value());
    EXPECT_LT(result->display().size(), 120u);
}

// --- sanitising -------------------------------------------------------------

TEST(SanitizeLabel, StripsForbiddenCharacters) {
    EXPECT_EQ(sanitize_label("a<b>c:d\"e|f?g*h"), "abcdefgh");
    EXPECT_EQ(sanitize_label("a/b\\c"), "abc");
    EXPECT_EQ(sanitize_label("paren(the)tical"), "parenthetical");
}

TEST(SanitizeLabel, CollapsesWhitespaceRatherThanDroppingIt) {
    EXPECT_EQ(sanitize_label("my   laptop"), "my laptop");
    EXPECT_EQ(sanitize_label("  padded  "), "padded");
    EXPECT_EQ(sanitize_label("tab\there"), "tab here");
}

TEST(SanitizeLabel, TrimsTrailingDotsAndSpacesWin32WouldStrip) {
    EXPECT_EQ(sanitize_label("name..."), "name");
    EXPECT_EQ(sanitize_label("name   "), "name");
}

TEST(SanitizeLabel, ReturnsEmptyWhenNothingUsableRemains) {
    EXPECT_TRUE(sanitize_label("").empty());
    EXPECT_TRUE(sanitize_label("///").empty());
    EXPECT_TRUE(sanitize_label("   ").empty());
}

TEST(SanitizeLabel, RespectsTheLengthCap) {
    EXPECT_EQ(sanitize_label(std::string(100, 'a'), 10).size(), 10u);
}

// --- recognition ------------------------------------------------------------

TEST(ConflictName, RecognisesItsOwnOutput) {
    auto result = make_conflict_path(path("dir/file.txt"), "laptop", kHash, "id");
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(looks_like_conflict_copy(result->display()));
}

TEST(ConflictName, DoesNotMistakeAnOrdinaryPathForACopy) {
    EXPECT_FALSE(looks_like_conflict_copy("notes/report.txt"));
    EXPECT_FALSE(looks_like_conflict_copy("conflict.txt"));
    EXPECT_FALSE(looks_like_conflict_copy("a (conflict with reality.txt"));
    // The marker must be in the final component, not a parent directory.
    EXPECT_FALSE(looks_like_conflict_copy("x (conflict a 1)/inner.txt"));
}
