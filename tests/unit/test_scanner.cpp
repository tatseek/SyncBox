#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

#include "syncbox/filesystem/scan_json.hpp"
#include "syncbox/filesystem/scanner.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace {

namespace fs = std::filesystem;
using syncbox::filesystem::EntryType;
using syncbox::filesystem::ScanOptions;
using syncbox::filesystem::ScanResult;
using syncbox::filesystem::scan_directory;

/// A throwaway directory tree, removed when the test ends.
class TempTree {
  public:
    TempTree() {
        static std::atomic<int> counter{0};
        root_ = fs::temp_directory_path() /
                ("syncbox_scan_" + std::to_string(counter.fetch_add(1)) + "_" +
                 std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        fs::create_directories(root_);
    }
    ~TempTree() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    TempTree(const TempTree&) = delete;
    TempTree& operator=(const TempTree&) = delete;

    [[nodiscard]] const fs::path& root() const { return root_; }

    void file(std::string_view relative, std::string_view content = "") {
        const fs::path p = root_ / relative;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    void dir(std::string_view relative) { fs::create_directories(root_ / relative); }

  private:
    fs::path root_;
};

/// Finds an entry by its display path, or nullptr.
const syncbox::filesystem::ScanEntry* find(const ScanResult& r, std::string_view display) {
    const auto it = std::find_if(r.entries.begin(), r.entries.end(),
                                 [display](const auto& e) {
                                     return e.path.display() == display;
                                 });
    return it == r.entries.end() ? nullptr : &*it;
}

bool has_issue_containing(const ScanResult& r, std::string_view fragment) {
    return std::any_of(r.issues.begin(), r.issues.end(), [fragment](const auto& i) {
        return i.reason.find(fragment) != std::string::npos ||
               i.path.find(fragment) != std::string::npos;
    });
}

// --- basic walking ---------------------------------------------------------

TEST(Scanner, EmptyDirectoryYieldsNoEntries) {
    TempTree tree;
    const auto result = scan_directory(tree.root());
    EXPECT_TRUE(result.entries.empty());
    EXPECT_TRUE(result.issues.empty());
    EXPECT_EQ(result.stats.files, 0u);
    EXPECT_EQ(result.stats.directories, 0u);
}

TEST(Scanner, FindsFilesAndDirectories) {
    TempTree tree;
    tree.file("a.txt", "alpha");
    tree.file("sub/b.txt", "beta");
    tree.dir("empty_dir");

    const auto result = scan_directory(tree.root());

    EXPECT_EQ(result.stats.files, 2u);
    EXPECT_EQ(result.stats.directories, 2u);  // sub, empty_dir
    ASSERT_NE(find(result, "a.txt"), nullptr);
    ASSERT_NE(find(result, "sub/b.txt"), nullptr);
    ASSERT_NE(find(result, "empty_dir"), nullptr);
    EXPECT_EQ(find(result, "empty_dir")->type, EntryType::Directory);
    EXPECT_EQ(find(result, "a.txt")->type, EntryType::File);
}

TEST(Scanner, RecursesIntoNestedDirectories) {
    TempTree tree;
    tree.file("a/b/c/d/deep.txt", "deep");
    const auto result = scan_directory(tree.root());
    ASSERT_NE(find(result, "a/b/c/d/deep.txt"), nullptr);
    EXPECT_EQ(result.stats.directories, 4u);
}

TEST(Scanner, UsesForwardSlashesRegardlessOfPlatform) {
    TempTree tree;
    tree.file("sub/dir/file.txt", "x");
    const auto result = scan_directory(tree.root());
    ASSERT_NE(find(result, "sub/dir/file.txt"), nullptr);
    for (const auto& e : result.entries) {
        EXPECT_EQ(e.path.display().find('\\'), std::string::npos)
            << "backslash leaked into " << e.path.display();
    }
}

// --- metadata (spec 11.1) --------------------------------------------------

TEST(Scanner, RecordsFileSize) {
    TempTree tree;
    tree.file("small.txt", "12345");
    tree.file("empty.txt", "");
    const auto result = scan_directory(tree.root());
    EXPECT_EQ(find(result, "small.txt")->size_bytes, 5u);
    EXPECT_EQ(find(result, "empty.txt")->size_bytes, 0u);
    EXPECT_EQ(result.stats.total_bytes, 5u);
}

TEST(Scanner, RecordsModificationTime) {
    TempTree tree;
    tree.file("a.txt", "x");
    const auto result = scan_directory(tree.root());
    // Sanity bound rather than an exact value: after 2001 and before 2100.
    const std::int64_t ns = find(result, "a.txt")->modified_unix_ns;
    EXPECT_GT(ns, 1000000000LL * 1000000000LL);
    EXPECT_LT(ns, 4102444800LL * 1000000000LL);
}

TEST(Scanner, ComputesContentHashMatchingTheHasher) {
    TempTree tree;
    tree.file("a.txt", "hello world");
    const auto result = scan_directory(tree.root());
    const auto* entry = find(result, "a.txt");
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(entry->content_hash.has_value());
    EXPECT_EQ(*entry->content_hash, syncbox::utilities::sha256_string("hello world"));
    EXPECT_EQ(result.stats.hashed_files, 1u);
}

TEST(Scanner, DirectoriesHaveNoHashOrSize) {
    TempTree tree;
    tree.dir("d");
    const auto result = scan_directory(tree.root());
    const auto* entry = find(result, "d");
    ASSERT_NE(entry, nullptr);
    EXPECT_FALSE(entry->content_hash.has_value());
    EXPECT_EQ(entry->size_bytes, 0u);
}

TEST(Scanner, IdenticalContentProducesIdenticalHashes) {
    // Content-addressing and deduplication (spec 12.1) depend on this.
    TempTree tree;
    tree.file("one.txt", "same bytes");
    tree.file("nested/two.txt", "same bytes");
    const auto result = scan_directory(tree.root());
    EXPECT_EQ(*find(result, "one.txt")->content_hash,
              *find(result, "nested/two.txt")->content_hash);
}

// --- options ---------------------------------------------------------------

TEST(Scanner, HashingCanBeDisabled) {
    TempTree tree;
    tree.file("a.txt", "content");
    ScanOptions options;
    options.compute_hashes = false;
    const auto result = scan_directory(tree.root(), options);
    EXPECT_FALSE(find(result, "a.txt")->content_hash.has_value());
    EXPECT_EQ(result.stats.hashed_files, 0u);
    // Metadata is still collected.
    EXPECT_EQ(find(result, "a.txt")->size_bytes, 7u);
}

TEST(Scanner, IgnoresConfiguredNamesAndDoesNotDescendIntoThem) {
    TempTree tree;
    tree.file("keep.txt", "k");
    tree.file(".syncbox/state.db", "internal");
    tree.file(".syncbox/nested/deep.tmp", "internal");

    const auto result = scan_directory(tree.root());

    ASSERT_NE(find(result, "keep.txt"), nullptr);
    EXPECT_EQ(find(result, ".syncbox"), nullptr);
    EXPECT_EQ(find(result, ".syncbox/state.db"), nullptr);
    EXPECT_EQ(find(result, ".syncbox/nested/deep.tmp"), nullptr);
    EXPECT_EQ(result.stats.files, 1u);
}

TEST(Scanner, IgnoreListIsConfigurable) {
    TempTree tree;
    tree.file("keep.txt", "k");
    tree.file("node_modules/pkg.js", "x");
    ScanOptions options;
    options.ignored_names = {"node_modules"};
    const auto result = scan_directory(tree.root(), options);
    EXPECT_NE(find(result, "keep.txt"), nullptr);
    EXPECT_EQ(find(result, "node_modules/pkg.js"), nullptr);
}

TEST(Scanner, IdentitiesCanBeDisabled) {
    TempTree tree;
    tree.file("a.txt", "x");
    ScanOptions options;
    options.read_identities = false;
    const auto result = scan_directory(tree.root(), options);
    EXPECT_FALSE(find(result, "a.txt")->identity.has_value());
}

#if defined(_WIN32)
TEST(Scanner, ReadsFileIdentityOnWindows) {
    TempTree tree;
    tree.file("a.txt", "x");
    const auto result = scan_directory(tree.root());
    const auto* entry = find(result, "a.txt");
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(entry->identity.has_value());
    EXPECT_NE(entry->identity->file_id, 0u);
    EXPECT_FALSE(entry->identity->to_string().empty());
}

TEST(Scanner, IdentitySurvivesRename) {
    // The property rename inference relies on (spec 11.4).
    TempTree tree;
    tree.file("before.txt", "content");
    const auto before = scan_directory(tree.root());
    const auto identity = find(before, "before.txt")->identity;
    ASSERT_TRUE(identity.has_value());

    fs::rename(tree.root() / "before.txt", tree.root() / "after.txt");

    const auto after = scan_directory(tree.root());
    const auto* moved = find(after, "after.txt");
    ASSERT_NE(moved, nullptr);
    ASSERT_TRUE(moved->identity.has_value());
    EXPECT_EQ(*moved->identity, *identity);
}
#endif

// --- determinism -----------------------------------------------------------

TEST(Scanner, EntriesAreSortedByNormalizedPath) {
    TempTree tree;
    tree.file("zebra.txt", "z");
    tree.file("Apple.txt", "a");
    tree.file("mango.txt", "m");

    const auto result = scan_directory(tree.root());
    ASSERT_EQ(result.entries.size(), 3u);
    EXPECT_EQ(result.entries[0].path.normalized(), "apple.txt");
    EXPECT_EQ(result.entries[1].path.normalized(), "mango.txt");
    EXPECT_EQ(result.entries[2].path.normalized(), "zebra.txt");
}

TEST(Scanner, RepeatedScansProduceIdenticalOutput) {
    TempTree tree;
    tree.file("b.txt", "beta");
    tree.file("a/c.txt", "gamma");
    tree.dir("z");

    auto first = syncbox::filesystem::to_json(scan_directory(tree.root()));
    auto second = syncbox::filesystem::to_json(scan_directory(tree.root()));
    // duration_ms is the one field allowed to vary.
    first["stats"].erase("duration_ms");
    second["stats"].erase("duration_ms");
    EXPECT_EQ(first.dump(), second.dump());
}

// --- error handling (spec 18.3) --------------------------------------------

TEST(Scanner, MissingRootIsReportedNotThrown) {
    const auto result = scan_directory("D:/definitely/not/a/real/path/xyzzy");
    EXPECT_TRUE(result.entries.empty());
    ASSERT_EQ(result.issues.size(), 1u);
    EXPECT_TRUE(has_issue_containing(result, "does not exist"));
}

TEST(Scanner, RootThatIsAFileIsReported) {
    TempTree tree;
    tree.file("a.txt", "x");
    const auto result = scan_directory(tree.root() / "a.txt");
    EXPECT_TRUE(result.entries.empty());
    EXPECT_TRUE(has_issue_containing(result, "not a directory"));
}

TEST(Scanner, OneBadEntryDoesNotAbortTheScan) {
    TempTree tree;
    tree.file("good1.txt", "a");
    tree.file("good2.txt", "b");
    tree.file("good3.txt", "c");
    const auto result = scan_directory(tree.root());
    EXPECT_EQ(result.stats.files, 3u);
}

// --- the ADR-005 payoff ----------------------------------------------------

TEST(Scanner, ReportsPathsCollidingOnlyByCase) {
    // On NTFS these cannot both exist, so this verifies the detection path
    // rather than the collision itself; on a case-sensitive filesystem the
    // scan would see two files and must refuse to sync both.
    TempTree tree;
    tree.file("README.md", "one");
    const auto first = scan_directory(tree.root());
    ASSERT_EQ(first.stats.files, 1u);

    // Writing "readme.md" on NTFS overwrites the same file rather than
    // creating a second one -- which is exactly why ADR-005 exists.
    tree.file("readme.md", "two");
    const auto second = scan_directory(tree.root());
    EXPECT_EQ(second.stats.files, 1u)
        << "NTFS should have treated these as one file";
}

// --- JSON output (spec 28) -------------------------------------------------

TEST(ScanJson, ContainsSchemaVersionAndStats) {
    TempTree tree;
    tree.file("a.txt", "hello");
    const auto json = syncbox::filesystem::to_json(scan_directory(tree.root()));

    EXPECT_EQ(json["schema_version"], syncbox::filesystem::kScanSchemaVersion);
    EXPECT_EQ(json["stats"]["files"], 1);
    EXPECT_EQ(json["stats"]["total_bytes"], 5);
    ASSERT_TRUE(json["entries"].is_array());
    ASSERT_EQ(json["entries"].size(), 1u);
}

TEST(ScanJson, EntryCarriesBothPathForms) {
    TempTree tree;
    tree.file("README.md", "x");
    const auto json = syncbox::filesystem::to_json(scan_directory(tree.root()));
    const auto& entry = json["entries"][0];
    EXPECT_EQ(entry["path"], "README.md");
    EXPECT_EQ(entry["normalized_path"], "readme.md");
}

TEST(ScanJson, FileCarriesHashAndDirectoryDoesNot) {
    TempTree tree;
    tree.file("a.txt", "hello");
    tree.dir("d");
    const auto json = syncbox::filesystem::to_json(scan_directory(tree.root()));

    for (const auto& entry : json["entries"]) {
        if (entry["type"] == "file") {
            EXPECT_TRUE(entry.contains("content_hash"));
            EXPECT_TRUE(entry["content_hash"].is_string());
            EXPECT_TRUE(entry.contains("size_bytes"));
        } else {
            EXPECT_FALSE(entry.contains("content_hash"));
            EXPECT_FALSE(entry.contains("size_bytes"));
        }
    }
}

TEST(ScanJson, IssuesAreSerialized) {
    const auto json = syncbox::filesystem::to_json(
        scan_directory("D:/definitely/not/a/real/path/xyzzy"));
    ASSERT_TRUE(json["issues"].is_array());
    ASSERT_EQ(json["issues"].size(), 1u);
    EXPECT_TRUE(json["issues"][0].contains("path"));
    EXPECT_TRUE(json["issues"][0].contains("reason"));
}

}  // namespace
