#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "syncbox/sync/reconciler.hpp"

namespace {

using syncbox::filesystem::EntryType;
using syncbox::filesystem::FileIdentity;
using syncbox::filesystem::ScanEntry;
using syncbox::sync::Change;
using syncbox::sync::ChangeSet;
using syncbox::sync::ChangeType;
using syncbox::sync::ReconcileOptions;
using syncbox::sync::reconcile;

[[nodiscard]] ScanEntry file(std::string_view path, std::string_view hash,
                             std::uint64_t size = 10,
                             std::int64_t mtime = 1000,
                             std::optional<FileIdentity> identity = std::nullopt) {
    ScanEntry entry{.path = *syncbox::models::RelativePath::make(path),
                    .type = EntryType::File};
    entry.size_bytes = size;
    entry.modified_unix_ns = mtime;
    if (!hash.empty()) {
        entry.content_hash = std::string{hash};
    }
    entry.identity = identity;
    return entry;
}

[[nodiscard]] ScanEntry dir(std::string_view path,
                            std::optional<FileIdentity> identity = std::nullopt) {
    ScanEntry entry{.path = *syncbox::models::RelativePath::make(path),
                    .type = EntryType::Directory};
    entry.modified_unix_ns = 1000;
    entry.identity = identity;
    return entry;
}

[[nodiscard]] const Change* find(const ChangeSet& set, std::string_view display) {
    const auto it = std::find_if(set.changes.begin(), set.changes.end(),
                                 [display](const Change& c) {
                                     return c.entry.path.display() == display;
                                 });
    return it == set.changes.end() ? nullptr : &*it;
}

// --- the simple cases ------------------------------------------------------

TEST(Reconciler, IdenticalScansProduceNoChanges) {
    const std::vector<ScanEntry> scan{file("a.txt", "aaa"), file("b.txt", "bbb"),
                                      dir("sub")};
    const auto result = reconcile(scan, scan);
    EXPECT_TRUE(result.empty());
    EXPECT_EQ(result.stats.unchanged, 3u);
    EXPECT_EQ(result.stats.total_changes(), 0u);
}

TEST(Reconciler, EmptyToPopulatedIsAllCreations) {
    const std::vector<ScanEntry> before;
    const std::vector<ScanEntry> after{file("a.txt", "aaa"), file("b.txt", "bbb")};
    const auto result = reconcile(before, after);
    EXPECT_EQ(result.stats.created, 2u);
    EXPECT_EQ(result.changes.size(), 2u);
}

TEST(Reconciler, PopulatedToEmptyIsAllDeletions) {
    const std::vector<ScanEntry> before{file("a.txt", "aaa"), file("b.txt", "bbb")};
    const std::vector<ScanEntry> after;
    const auto result = reconcile(before, after);
    EXPECT_EQ(result.stats.deleted, 2u);
}

TEST(Reconciler, DetectsModificationByHash) {
    const std::vector<ScanEntry> before{file("a.txt", "aaa")};
    const std::vector<ScanEntry> after{file("a.txt", "bbb")};
    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::Modified);
    EXPECT_EQ(result.changes[0].reason, "content hash differs");
}

TEST(Reconciler, IdenticalHashMeansUnchangedEvenIfTimestampMoved) {
    // Touching a file must not cause an upload: the content is what matters.
    const std::vector<ScanEntry> before{file("a.txt", "aaa", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "aaa", 10, 999999)};
    const auto result = reconcile(before, after);
    EXPECT_TRUE(result.empty());
    EXPECT_EQ(result.stats.unchanged, 1u);
}

// --- the metadata fallback -------------------------------------------------

TEST(Reconciler, FallsBackToSizeAndTimeWithoutHashes) {
    const std::vector<ScanEntry> before{file("a.txt", "", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "", 20, 1000)};
    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::Modified);
    EXPECT_EQ(result.changes[0].reason, "size or modification time differs");
}

TEST(Reconciler, DetectsTimestampChangeWithoutHashes) {
    const std::vector<ScanEntry> before{file("a.txt", "", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "", 10, 2000)};
    EXPECT_EQ(reconcile(before, after).stats.modified, 1u);
}

TEST(Reconciler, KnownLimitation_SameSizeAndTimeLooksUnchanged) {
    // Documents the heuristic's blind spot. A file edited in place with its
    // size and timestamp preserved is reported as unchanged. Only a hashing
    // rescan catches it (spec section 11.3), which is why compare_hashes
    // defaults on.
    const std::vector<ScanEntry> before{file("a.txt", "", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "", 10, 1000)};
    EXPECT_TRUE(reconcile(before, after).empty())
        << "if this now fails, the metadata heuristic was strengthened";
}

TEST(Reconciler, HashComparisonCanBeDisabled) {
    // Hashes present but ignored: falls back to metadata, which matches.
    const std::vector<ScanEntry> before{file("a.txt", "aaa", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "bbb", 10, 1000)};
    ReconcileOptions options;
    options.compare_hashes = false;
    EXPECT_TRUE(reconcile(before, after, options).empty());
    // With hashing on, the same pair is a modification.
    EXPECT_EQ(reconcile(before, after).stats.modified, 1u);
}

TEST(Reconciler, OneSidedHashFallsBackToMetadata) {
    const std::vector<ScanEntry> before{file("a.txt", "aaa", 10, 1000)};
    const std::vector<ScanEntry> after{file("a.txt", "", 10, 1000)};
    EXPECT_TRUE(reconcile(before, after).empty());
}

// --- rename detection (spec 11.4) ------------------------------------------

TEST(Reconciler, PairsDisappearanceAndAppearanceByFileIdentity) {
    const FileIdentity id{.volume_id = 1, .file_id = 42};
    const std::vector<ScanEntry> before{file("old.txt", "aaa", 10, 1000, id)};
    const std::vector<ScanEntry> after{file("new.txt", "aaa", 10, 1000, id)};

    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::Renamed);
    ASSERT_TRUE(result.changes[0].old_path.has_value());
    EXPECT_EQ(result.changes[0].old_path->display(), "old.txt");
    EXPECT_EQ(result.changes[0].entry.path.display(), "new.txt");
    EXPECT_EQ(result.stats.renamed, 1u);
    EXPECT_EQ(result.stats.created, 0u);
    EXPECT_EQ(result.stats.deleted, 0u);
}

TEST(Reconciler, FallsBackToDeletePlusCreateWithoutIdentity) {
    // Spec 11.4 requires exactly this fallback when identity is unavailable.
    const std::vector<ScanEntry> before{file("old.txt", "aaa")};
    const std::vector<ScanEntry> after{file("new.txt", "aaa")};
    const auto result = reconcile(before, after);
    EXPECT_EQ(result.stats.renamed, 0u);
    EXPECT_EQ(result.stats.created, 1u);
    EXPECT_EQ(result.stats.deleted, 1u);
}

TEST(Reconciler, RenameDetectionCanBeDisabled) {
    const FileIdentity id{.volume_id = 1, .file_id = 42};
    const std::vector<ScanEntry> before{file("old.txt", "aaa", 10, 1000, id)};
    const std::vector<ScanEntry> after{file("new.txt", "aaa", 10, 1000, id)};
    ReconcileOptions options;
    options.detect_renames = false;
    const auto result = reconcile(before, after, options);
    EXPECT_EQ(result.stats.renamed, 0u);
    EXPECT_EQ(result.stats.created, 1u);
    EXPECT_EQ(result.stats.deleted, 1u);
}

TEST(Reconciler, DifferentIdentitiesAreNotPaired) {
    const std::vector<ScanEntry> before{
        file("old.txt", "aaa", 10, 1000, FileIdentity{.volume_id = 1, .file_id = 1})};
    const std::vector<ScanEntry> after{
        file("new.txt", "aaa", 10, 1000, FileIdentity{.volume_id = 1, .file_id = 2})};
    const auto result = reconcile(before, after);
    EXPECT_EQ(result.stats.renamed, 0u);
    EXPECT_EQ(result.stats.created, 1u);
    EXPECT_EQ(result.stats.deleted, 1u);
}

TEST(Reconciler, OneIdentityIsClaimedByOnlyOneRename) {
    // Two files cannot both be the destination of one move.
    const FileIdentity id{.volume_id = 1, .file_id = 42};
    const std::vector<ScanEntry> before{file("old.txt", "aaa", 10, 1000, id)};
    const std::vector<ScanEntry> after{file("new1.txt", "aaa", 10, 1000, id),
                                       file("new2.txt", "aaa", 10, 1000, id)};
    const auto result = reconcile(before, after);
    EXPECT_EQ(result.stats.renamed, 1u);
    EXPECT_EQ(result.stats.created, 1u);
}

TEST(Reconciler, RenameAcrossDirectoriesIsDetected) {
    const FileIdentity id{.volume_id = 1, .file_id = 7};
    const std::vector<ScanEntry> before{file("a/deep/file.txt", "h", 10, 1000, id)};
    const std::vector<ScanEntry> after{file("b/file.txt", "h", 10, 1000, id)};
    const auto result = reconcile(before, after);
    ASSERT_EQ(result.stats.renamed, 1u);
    EXPECT_EQ(result.changes[0].old_path->display(), "a/deep/file.txt");
}

// --- the ADR-005 case ------------------------------------------------------

TEST(Reconciler, CaseOnlyRenameIsARenameNotADeleteAndCreate) {
    // ADR-005: same logical path, different spelling. Reporting this as a
    // delete plus a create would destroy and re-upload the file.
    const std::vector<ScanEntry> before{file("readme.md", "aaa")};
    const std::vector<ScanEntry> after{file("README.md", "aaa")};

    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::Renamed);
    EXPECT_EQ(result.changes[0].old_path->display(), "readme.md");
    EXPECT_EQ(result.changes[0].entry.path.display(), "README.md");
    EXPECT_EQ(result.changes[0].reason,
              "letter case changed at the same logical path");
    EXPECT_EQ(result.stats.created, 0u);
    EXPECT_EQ(result.stats.deleted, 0u);
}

// --- type changes ----------------------------------------------------------

TEST(Reconciler, FileBecomingDirectoryIsReported) {
    const std::vector<ScanEntry> before{file("thing", "aaa")};
    const std::vector<ScanEntry> after{dir("thing")};
    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::TypeChanged);
    EXPECT_EQ(result.changes[0].reason, "was a file, is now a directory");
}

TEST(Reconciler, DirectoryBecomingFileIsReported) {
    const std::vector<ScanEntry> before{dir("thing")};
    const std::vector<ScanEntry> after{file("thing", "aaa")};
    const auto result = reconcile(before, after);
    ASSERT_EQ(result.changes.size(), 1u);
    EXPECT_EQ(result.changes[0].type, ChangeType::TypeChanged);
}

TEST(Reconciler, DirectoriesCompareByExistenceOnly) {
    // A directory's mtime changes whenever a child changes; that is not a
    // change to the directory itself.
    std::vector<ScanEntry> before{dir("sub")};
    std::vector<ScanEntry> after{dir("sub")};
    after[0].modified_unix_ns = 999999;
    EXPECT_TRUE(reconcile(before, after).empty());
}

// --- ordering --------------------------------------------------------------

TEST(Reconciler, DeletionsComeFirstSoPathsAreFreedBeforeReuse) {
    const std::vector<ScanEntry> before{file("gone.txt", "aaa"), file("keep.txt", "k")};
    const std::vector<ScanEntry> after{file("new.txt", "bbb"),
                                       file("keep.txt", "changed")};
    const auto result = reconcile(before, after);
    ASSERT_GE(result.changes.size(), 3u);
    EXPECT_EQ(result.changes.front().type, ChangeType::Deleted);
}

TEST(Reconciler, OutputIsDeterministic) {
    const std::vector<ScanEntry> before{file("z.txt", "1"), file("a.txt", "1")};
    const std::vector<ScanEntry> after{file("z.txt", "2"), file("a.txt", "2"),
                                       file("m.txt", "3")};
    const auto first = reconcile(before, after);
    const auto second = reconcile(before, after);
    ASSERT_EQ(first.changes.size(), second.changes.size());
    for (std::size_t i = 0; i < first.changes.size(); ++i) {
        EXPECT_EQ(first.changes[i].type, second.changes[i].type);
        EXPECT_EQ(first.changes[i].entry.path.display(),
                  second.changes[i].entry.path.display());
    }
}

// --- combined --------------------------------------------------------------

TEST(Reconciler, HandlesAMixedChangeSet) {
    const FileIdentity moved{.volume_id = 1, .file_id = 99};
    const std::vector<ScanEntry> before{
        file("unchanged.txt", "same"), file("edited.txt", "old"),
        file("removed.txt", "bye"),    file("src/old_name.txt", "m", 5, 1, moved),
        dir("olddir")};
    const std::vector<ScanEntry> after{
        file("unchanged.txt", "same"), file("edited.txt", "new"),
        file("added.txt", "hello"),    file("src/new_name.txt", "m", 5, 1, moved),
        dir("olddir")};

    const auto result = reconcile(before, after);

    EXPECT_EQ(result.stats.unchanged, 2u);  // unchanged.txt, olddir
    EXPECT_EQ(result.stats.modified, 1u);
    EXPECT_EQ(result.stats.created, 1u);
    EXPECT_EQ(result.stats.deleted, 1u);
    EXPECT_EQ(result.stats.renamed, 1u);
    EXPECT_EQ(result.stats.total_changes(), 4u);

    ASSERT_NE(find(result, "edited.txt"), nullptr);
    EXPECT_EQ(find(result, "edited.txt")->type, ChangeType::Modified);
    ASSERT_NE(find(result, "added.txt"), nullptr);
    EXPECT_EQ(find(result, "added.txt")->type, ChangeType::Created);
    ASSERT_NE(find(result, "removed.txt"), nullptr);
    EXPECT_EQ(find(result, "removed.txt")->type, ChangeType::Deleted);
    ASSERT_NE(find(result, "src/new_name.txt"), nullptr);
    EXPECT_EQ(find(result, "src/new_name.txt")->type, ChangeType::Renamed);
}

TEST(Reconciler, EveryChangeTypeHasAName) {
    for (const auto t : {ChangeType::Created, ChangeType::Modified,
                         ChangeType::Deleted, ChangeType::Renamed,
                         ChangeType::TypeChanged}) {
        EXPECT_FALSE(syncbox::sync::to_string(t).empty());
        EXPECT_NE(syncbox::sync::to_string(t), "unknown");
    }
}

TEST(Reconciler, EveryChangeCarriesAReason) {
    const std::vector<ScanEntry> before{file("a.txt", "1"), file("gone.txt", "x")};
    const std::vector<ScanEntry> after{file("a.txt", "2"), file("new.txt", "y")};
    for (const auto& change : reconcile(before, after).changes) {
        EXPECT_FALSE(change.reason.empty())
            << "no reason for " << change.entry.path.display();
    }
}

}  // namespace
