/// @file
/// The storage layer: name derivation, chunk handling, and the verification
/// that decides whether assembled bytes are allowed to become a blob.
///
/// These run against a real temporary directory rather than a mocked
/// filesystem. The behaviour worth testing here -- rename semantics, a
/// partial write, a missing part -- is the filesystem's, and a mock would
/// only assert that the mock behaves as assumed.

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>

#include "syncbox/models/uuid.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/utilities/sha256.hpp"

using syncbox::storage::BlobStore;
using syncbox::storage::chunk_filename;
using syncbox::storage::is_sha256_hex;
using syncbox::storage::StorageErrorKind;

namespace {

std::span<const std::byte> as_bytes(const std::string& text) {
    return std::span<const std::byte>{reinterpret_cast<const std::byte*>(text.data()),
                                      text.size()};
}

/// A store in a directory of its own, removed afterwards.
class BlobStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = std::filesystem::temp_directory_path() /
                ("syncbox-store-" + syncbox::generate_uuid());

        auto opened = BlobStore::open(root_);
        ASSERT_TRUE(opened.has_value()) << opened.error().message;
        store_ = std::make_unique<BlobStore>(std::move(*opened));

        user_ = syncbox::generate_uuid();
        session_ = syncbox::generate_uuid();
    }

    void TearDown() override {
        store_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    std::filesystem::path root_;
    std::unique_ptr<BlobStore> store_;
    std::string user_;
    std::string session_;
};

}  // namespace

// --- name derivation --------------------------------------------------------

TEST(BlobStoreNames, AcceptsExactlySixtyFourLowercaseHexCharacters) {
    EXPECT_TRUE(is_sha256_hex(std::string(64, 'a')));
    EXPECT_TRUE(is_sha256_hex(syncbox::utilities::sha256_string("anything")));

    EXPECT_FALSE(is_sha256_hex(""));
    EXPECT_FALSE(is_sha256_hex(std::string(63, 'a')));
    EXPECT_FALSE(is_sha256_hex(std::string(65, 'a')));
    EXPECT_FALSE(is_sha256_hex(std::string(64, 'g')));
    EXPECT_FALSE(is_sha256_hex("../" + std::string(61, 'a')));
}

TEST(BlobStoreNames, RejectsUppercaseRatherThanFoldingIt) {
    // Two spellings of one digest would be two files holding the same bytes,
    // with the refcount split between them.
    EXPECT_FALSE(is_sha256_hex(std::string(64, 'A')));
}

TEST(BlobStoreNames, ChunkFilenamesSortIntoAssemblyOrder) {
    EXPECT_EQ(chunk_filename(0), "000000.part");
    EXPECT_EQ(chunk_filename(7), "000007.part");
    EXPECT_EQ(chunk_filename(123456), "123456.part");
    EXPECT_LT(chunk_filename(9), chunk_filename(10));
}

TEST(BlobStoreNames, StorageKeysAreScopedByUserAndFanOutByDigest) {
    const std::string user = syncbox::generate_uuid();
    const std::string hash = syncbox::utilities::sha256_string("content");

    auto key = BlobStore::storage_key(user, hash);
    ASSERT_TRUE(key.has_value()) << key.error().message;
    EXPECT_EQ(*key, user + "/" + hash.substr(0, 2) + "/" + hash);
}

TEST(BlobStoreNames, RefusesToBuildAKeyFromAnythingUnvalidated) {
    const std::string hash = std::string(64, 'a');

    EXPECT_FALSE(BlobStore::storage_key("../../etc", hash).has_value());
    EXPECT_FALSE(BlobStore::storage_key("", hash).has_value());
    EXPECT_FALSE(BlobStore::storage_key(syncbox::generate_uuid(), "../passwd").has_value());
    EXPECT_FALSE(BlobStore::storage_key(syncbox::generate_uuid(), "").has_value());
}

TEST_F(BlobStoreTest, ABlobPathStaysUnderTheRoot) {
    const std::string hash = syncbox::utilities::sha256_string("x");
    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    auto path = store_->blob_path(*key);
    ASSERT_TRUE(path.has_value()) << path.error().message;

    const auto relative = std::filesystem::relative(*path, root_);
    EXPECT_FALSE(relative.empty());
    EXPECT_NE(relative.string().find("blobs"), std::string::npos);
    // No component may climb out of the root.
    for (const auto& part : relative) EXPECT_NE(part.string(), "..");
}

TEST_F(BlobStoreTest, AForgedKeyIsRejectedRatherThanFollowed) {
    const std::string hash = std::string(64, 'b');

    EXPECT_FALSE(store_->blob_path("../../windows/system32/" + hash).has_value());
    EXPECT_FALSE(store_->blob_path(user_ + "/../" + hash).has_value());
    EXPECT_FALSE(store_->blob_path(user_ + "/zz/" + hash).has_value());
    EXPECT_FALSE(store_->blob_path("not-a-uuid/bb/" + hash).has_value());
    EXPECT_FALSE(store_->blob_path(user_).has_value());
}

// --- chunks ----------------------------------------------------------------

TEST_F(BlobStoreTest, WritingAChunkReturnsItsDigest) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    const std::string payload = "hello chunk";
    auto written = store_->write_chunk(session_, 0, as_bytes(payload));
    ASSERT_TRUE(written.has_value()) << written.error().message;

    EXPECT_EQ(*written, syncbox::utilities::sha256_string(payload));
    EXPECT_TRUE(store_->has_chunk(session_, 0));
    EXPECT_FALSE(store_->has_chunk(session_, 1));
}

TEST_F(BlobStoreTest, ResendingAChunkReplacesItRatherThanFailing) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(std::string{"first"})).has_value());
    auto again = store_->write_chunk(session_, 0, as_bytes(std::string{"first"}));
    ASSERT_TRUE(again.has_value()) << again.error().message;
}

TEST_F(BlobStoreTest, AChunkCannotBeWrittenWithoutASession) {
    auto written = store_->write_chunk(syncbox::generate_uuid(), 0,
                                       as_bytes(std::string{"orphan"}));
    ASSERT_FALSE(written.has_value());
    EXPECT_EQ(written.error().kind, StorageErrorKind::NotFound);
}

TEST_F(BlobStoreTest, AnIdentifierThatIsNotAUuidIsRefused) {
    EXPECT_FALSE(store_->begin_session("../escape").has_value());
    EXPECT_FALSE(store_->write_chunk("../escape", 0, as_bytes(std::string{"x"})).has_value());
    EXPECT_FALSE(store_->discard_session("../escape").has_value());
    EXPECT_FALSE(store_->has_chunk("../escape", 0));
}

TEST_F(BlobStoreTest, ANegativeChunkIndexIsRefused) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());
    EXPECT_FALSE(store_->write_chunk(session_, -1, as_bytes(std::string{"x"})).has_value());
}

// --- assembly ---------------------------------------------------------------

TEST_F(BlobStoreTest, AssemblesChunksInOrderAndInstallsTheBlob) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    const std::string a = "part-one:";
    const std::string b = "part-two";
    const std::string whole = a + b;
    const std::string hash = syncbox::utilities::sha256_string(whole);

    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(a)).has_value());
    ASSERT_TRUE(store_->write_chunk(session_, 1, as_bytes(b)).has_value());

    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    auto assembled = store_->assemble(session_, 2, hash, whole.size(), *key);
    ASSERT_TRUE(assembled.has_value()) << assembled.error().message;
    EXPECT_EQ(assembled->content_hash, hash);
    EXPECT_EQ(assembled->size_bytes, whole.size());
    EXPECT_FALSE(assembled->already_present);

    EXPECT_TRUE(store_->blob_exists(*key));

    auto path = store_->blob_path(*key);
    ASSERT_TRUE(path.has_value());
    std::ifstream in{*path, std::ios::binary};
    const std::string stored{std::istreambuf_iterator<char>{in},
                             std::istreambuf_iterator<char>{}};
    EXPECT_EQ(stored, whole);
}

TEST_F(BlobStoreTest, ContentThatDoesNotMatchItsClaimedHashIsNeverStored) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    const std::string payload = "the real bytes";
    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(payload)).has_value());

    // The hash of something else entirely.
    const std::string lie = syncbox::utilities::sha256_string("a different file");
    auto key = BlobStore::storage_key(user_, lie);
    ASSERT_TRUE(key.has_value());

    auto assembled = store_->assemble(session_, 1, lie, payload.size(), *key);
    ASSERT_FALSE(assembled.has_value());
    EXPECT_EQ(assembled.error().kind, StorageErrorKind::HashMismatch);

    // A content-addressed store whose addresses can lie is not one.
    EXPECT_FALSE(store_->blob_exists(*key));
}

TEST_F(BlobStoreTest, ALengthThatDoesNotMatchIsRefusedBeforeTheHashIsBlamed) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    const std::string payload = "twelve bytes";
    const std::string hash = syncbox::utilities::sha256_string(payload);
    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(payload)).has_value());

    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    auto assembled = store_->assemble(session_, 1, hash, payload.size() + 1, *key);
    ASSERT_FALSE(assembled.has_value());
    EXPECT_EQ(assembled.error().kind, StorageErrorKind::SizeMismatch);
    EXPECT_FALSE(store_->blob_exists(*key));
}

TEST_F(BlobStoreTest, AMissingChunkStopsAssemblyRatherThanJoiningAroundIt) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());
    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(std::string{"first"})).has_value());
    // Index 1 is never written.

    const std::string hash = std::string(64, 'c');
    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    auto assembled = store_->assemble(session_, 2, hash, 10, *key);
    ASSERT_FALSE(assembled.has_value());
    EXPECT_EQ(assembled.error().kind, StorageErrorKind::NotFound);
}

TEST_F(BlobStoreTest, AnExistingBlobIsKeptRatherThanRewritten) {
    const std::string payload = "shared content";
    const std::string hash = syncbox::utilities::sha256_string(payload);
    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    ASSERT_TRUE(store_->begin_session(session_).has_value());
    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(payload)).has_value());
    ASSERT_TRUE(store_->assemble(session_, 1, hash, payload.size(), *key).has_value());

    const std::string second = syncbox::generate_uuid();
    ASSERT_TRUE(store_->begin_session(second).has_value());
    ASSERT_TRUE(store_->write_chunk(second, 0, as_bytes(payload)).has_value());

    auto again = store_->assemble(second, 1, hash, payload.size(), *key);
    ASSERT_TRUE(again.has_value()) << again.error().message;
    EXPECT_TRUE(again->already_present);
}

TEST_F(BlobStoreTest, AnEmptyFileAssemblesToAnEmptyBlob) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    const std::string hash = syncbox::utilities::sha256_string("");
    auto key = BlobStore::storage_key(user_, hash);
    ASSERT_TRUE(key.has_value());

    auto assembled = store_->assemble(session_, 0, hash, 0, *key);
    ASSERT_TRUE(assembled.has_value()) << assembled.error().message;
    EXPECT_EQ(assembled->size_bytes, 0u);
    EXPECT_TRUE(store_->blob_exists(*key));
}

TEST_F(BlobStoreTest, DiscardingASessionRemovesItsChunks) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());
    ASSERT_TRUE(store_->write_chunk(session_, 0, as_bytes(std::string{"x"})).has_value());
    ASSERT_TRUE(store_->has_chunk(session_, 0));

    ASSERT_TRUE(store_->discard_session(session_).has_value());
    EXPECT_FALSE(store_->has_chunk(session_, 0));

    // Removing it twice is not an error: the job is to make it gone.
    EXPECT_TRUE(store_->discard_session(session_).has_value());
}

TEST_F(BlobStoreTest, RemovingAnAbsentBlobSucceeds) {
    auto key = BlobStore::storage_key(user_, std::string(64, 'd'));
    ASSERT_TRUE(key.has_value());
    EXPECT_TRUE(store_->remove_blob(*key).has_value());
}

TEST_F(BlobStoreTest, AFreshSessionIsNotYetStale) {
    ASSERT_TRUE(store_->begin_session(session_).has_value());

    auto stale = store_->stale_sessions(std::chrono::hours{1});
    ASSERT_TRUE(stale.has_value()) << stale.error().message;
    EXPECT_TRUE(stale->empty());

    // With a zero cutoff everything made before now qualifies.
    auto all = store_->stale_sessions(std::chrono::seconds{0});
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->size(), 1u);
    EXPECT_EQ(all->front(), session_);
}

TEST_F(BlobStoreTest, ADirectoryNotNamedLikeASessionIsLeftAlone) {
    const auto intruder = root_ / "tmp" / "uploads" / "important-do-not-delete";
    std::filesystem::create_directories(intruder);

    auto stale = store_->stale_sessions(std::chrono::seconds{0});
    ASSERT_TRUE(stale.has_value());
    EXPECT_TRUE(stale->empty());
    EXPECT_TRUE(std::filesystem::exists(intruder));
}
