#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "syncbox/models/relative_path.hpp"

namespace {

using syncbox::models::PathError;
using syncbox::models::RelativePath;

// --- helpers ---------------------------------------------------------------

RelativePath ok(std::string_view raw) {
    auto r = RelativePath::make(raw);
    EXPECT_TRUE(r.has_value()) << "expected '" << raw << "' to be accepted";
    return *r;
}

void rejects(std::string_view raw, PathError expected) {
    auto r = RelativePath::make(raw);
    ASSERT_FALSE(r.has_value()) << "expected '" << raw << "' to be rejected";
    EXPECT_EQ(r.error(), expected) << "for input '" << raw << "'";
}

// --- acceptance ------------------------------------------------------------

TEST(RelativePath, AcceptsSimplePaths) {
    EXPECT_EQ(ok("file.txt").display(), "file.txt");
    EXPECT_EQ(ok("src/main.cpp").display(), "src/main.cpp");
    EXPECT_EQ(ok("a/b/c/d/e.bin").display(), "a/b/c/d/e.bin");
}

TEST(RelativePath, ConvertsBackslashesToForwardSlashes) {
    EXPECT_EQ(ok("src\\syncbox\\main.cpp").display(), "src/syncbox/main.cpp");
    EXPECT_EQ(ok("a\\b/c").display(), "a/b/c");
}

TEST(RelativePath, StripsTrailingSeparator) {
    EXPECT_EQ(ok("src/").display(), "src");
    EXPECT_EQ(ok("a/b/").display(), "a/b");
}

TEST(RelativePath, PreservesCaseInDisplayForm) {
    EXPECT_EQ(ok("README.md").display(), "README.md");
    EXPECT_EQ(ok("MyProject/SubDir/File.TXT").display(), "MyProject/SubDir/File.TXT");
}

// --- the ADR-005 decision --------------------------------------------------

TEST(RelativePath, NormalizedFormIsCaseFolded) {
    EXPECT_EQ(ok("README.md").normalized(), "readme.md");
    EXPECT_EQ(ok("MyProject/File.TXT").normalized(), "myproject/file.txt");
}

TEST(RelativePath, PathsDifferingOnlyByCaseAreTheSameLogicalFile) {
    // The central consequence of ADR-005: NTFS cannot hold both of these, so
    // the system must treat them as one file rather than losing one.
    EXPECT_EQ(ok("README.md"), ok("readme.md"));
    EXPECT_EQ(ok("README.md"), ok("ReAdMe.Md"));
    EXPECT_EQ(ok("Src/Main.cpp"), ok("src/main.cpp"));
}

TEST(RelativePath, DifferentPathsAreNotEqual) {
    EXPECT_NE(ok("a.txt"), ok("b.txt"));
    EXPECT_NE(ok("src/a.txt"), ok("doc/a.txt"));
}

TEST(RelativePath, OrderingIsCaseIndependent) {
    // Sorting must not interleave by case, or directory listings jump around
    // depending on how files happened to be named.
    std::vector<RelativePath> paths{ok("b.txt"), ok("A.txt"), ok("a.txt"), ok("B.txt")};
    std::sort(paths.begin(), paths.end());
    EXPECT_EQ(paths.front().normalized(), "a.txt");
    EXPECT_EQ(paths.back().normalized(), "b.txt");
}

// --- rejection at the boundary (spec 16.2) ---------------------------------

TEST(RelativePath, RejectsEmpty) {
    rejects("", PathError::Empty);
}

TEST(RelativePath, RejectsAbsolutePaths) {
    rejects("/etc/passwd", PathError::Absolute);
    rejects("C:/Windows/System32", PathError::Absolute);
    rejects("c:windows", PathError::Absolute);
    rejects("/", PathError::Absolute);
    rejects("\\", PathError::Absolute);
    // Single letter + ':' is a drive reference, not a filename with a colon.
    rejects("a:b.txt", PathError::Absolute);
    rejects("\\\\server\\share", PathError::Absolute);
}

TEST(RelativePath, RejectsTraversal) {
    rejects("../secrets.txt", PathError::TraversalComponent);
    rejects("a/../../b", PathError::TraversalComponent);
    rejects("a/b/..", PathError::TraversalComponent);
}

TEST(RelativePath, RejectsDotComponent) {
    rejects("./a.txt", PathError::DotComponent);
    rejects("a/./b", PathError::DotComponent);
}

TEST(RelativePath, RejectsEmptyComponent) {
    rejects("a//b", PathError::EmptyComponent);
    rejects("a\\\\b", PathError::EmptyComponent);
}

TEST(RelativePath, RejectsTrailingDotOrSpace) {
    // Win32 silently strips these, so "a.txt " and "a.txt" would collide
    // after the filesystem is done with them.
    rejects("a.txt ", PathError::TrailingDotOrSpace);
    rejects("name.", PathError::TrailingDotOrSpace);
    rejects("dir /file.txt", PathError::TrailingDotOrSpace);
}

TEST(RelativePath, RejectsWindowsReservedNames) {
    rejects("CON", PathError::ReservedName);
    rejects("nul", PathError::ReservedName);
    rejects("COM1", PathError::ReservedName);
    rejects("lpt9", PathError::ReservedName);
    rejects("src/AUX", PathError::ReservedName);
    // Reserved even with an extension -- a Win32 quirk that surprises people.
    rejects("con.txt", PathError::ReservedName);
    rejects("PRN.tar.gz", PathError::ReservedName);
}

TEST(RelativePath, AllowsNamesMerelyContainingAReservedWord) {
    EXPECT_TRUE(RelativePath::make("CONSOLE.txt").has_value());
    EXPECT_TRUE(RelativePath::make("console/log.txt").has_value());
    EXPECT_TRUE(RelativePath::make("COM10.txt").has_value());  // only COM1-9 reserved
}

TEST(RelativePath, RejectsCharactersIllegalOnWindows) {
    rejects("ab:c.txt", PathError::IllegalCharacter);
    rejects("a?b.txt", PathError::IllegalCharacter);
    rejects("a*b.txt", PathError::IllegalCharacter);
    rejects("a|b.txt", PathError::IllegalCharacter);
    rejects("a<b.txt", PathError::IllegalCharacter);
    rejects("a>b.txt", PathError::IllegalCharacter);
    rejects("a\"b.txt", PathError::IllegalCharacter);
    rejects(std::string{"a\x01"} + "b.txt", PathError::IllegalCharacter);
}

TEST(RelativePath, RejectsOverlongPaths) {
    rejects(std::string(RelativePath::kMaxLength + 1, 'a'), PathError::TooLong);
}

TEST(RelativePath, EveryErrorHasADescription) {
    for (const auto e : {PathError::Empty, PathError::Absolute, PathError::DotComponent,
                         PathError::TraversalComponent, PathError::EmptyComponent,
                         PathError::TrailingDotOrSpace, PathError::ReservedName,
                         PathError::IllegalCharacter, PathError::TooLong}) {
        EXPECT_FALSE(syncbox::models::describe(e).empty());
        EXPECT_NE(syncbox::models::describe(e), "unknown path error");
    }
}

// --- accessors -------------------------------------------------------------

TEST(RelativePath, ComponentsSplitsOnSeparator) {
    const auto p = ok("a/b/c.txt");
    const auto parts = p.components();
    ASSERT_EQ(parts.size(), 3u);
    EXPECT_EQ(parts[0], "a");
    EXPECT_EQ(parts[1], "b");
    EXPECT_EQ(parts[2], "c.txt");
}

TEST(RelativePath, FilenameReturnsFinalComponent) {
    EXPECT_EQ(ok("a/b/c.txt").filename(), "c.txt");
    EXPECT_EQ(ok("solo.txt").filename(), "solo.txt");
}

TEST(RelativePath, ToNativeJoinsUnderRoot) {
    const auto p = ok("src/main.cpp");
    const auto native = p.to_native(std::filesystem::path{"D:/SyncBox"});
    EXPECT_EQ(native.generic_string(), "D:/SyncBox/src/main.cpp");
}

// --- relative_to -----------------------------------------------------------

TEST(RelativePath, RelativeToComputesPathInsideRoot) {
    const auto r = RelativePath::relative_to("D:/root/sub/file.txt", "D:/root");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->display(), "sub/file.txt");
}

TEST(RelativePath, RelativeToRejectsPathOutsideRoot) {
    // Containment check: relative() yields "../escape.txt", which make()
    // rejects as traversal.
    const auto r = RelativePath::relative_to("D:/escape.txt", "D:/root");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), PathError::TraversalComponent);
}

// --- documented limitation (ADR-005) ---------------------------------------

TEST(RelativePath, KnownLimitation_NonAsciiCaseIsNotFolded) {
    // Documents current behaviour rather than desired behaviour. Folding
    // non-ASCII case needs Unicode tables; see ADR-005. When that lands this
    // test should be inverted, not deleted.
    const auto upper = ok("\xC3\x89t\xC3\xA9.txt");  // "Été.txt" in UTF-8
    const auto lower = ok("\xC3\xA9t\xC3\xA9.txt");  // "été.txt" in UTF-8
    EXPECT_NE(upper, lower) << "if this now passes, ADR-005's Unicode gap was "
                               "closed -- invert this test";
}

TEST(RelativePath, KnownLimitation_UnicodeFormsAreNotNormalized) {
    // "é" as a single code point (NFC) versus "e" + combining acute (NFD).
    // macOS historically produces the latter. Until NFC normalization lands
    // these are two distinct logical files.
    const auto nfc = ok("caf\xC3\xA9.txt");
    const auto nfd = ok("cafe\xCC\x81.txt");
    EXPECT_NE(nfc, nfd) << "if this now passes, NFC normalization landed -- "
                           "invert this test";
}

TEST(RelativePath, AcceptsNonAsciiFilenames) {
    // Not folded, but not rejected either -- they round-trip intact.
    EXPECT_EQ(ok("\xC3\xA9t\xC3\xA9.txt").display(), "\xC3\xA9t\xC3\xA9.txt");
    EXPECT_EQ(ok("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E/a.txt").filename(), "a.txt");
}

}  // namespace
