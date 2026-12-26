#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "syncbox/utilities/sha256.hpp"

namespace {

using syncbox::utilities::HashError;
using syncbox::utilities::Sha256;
using syncbox::utilities::sha256_file;
using syncbox::utilities::sha256_string;

/// Creates files in a unique directory and removes them afterwards.
class TempDir {
  public:
    TempDir() {
        static std::atomic<int> counter{0};
        dir_ = std::filesystem::temp_directory_path() /
               ("syncbox_test_" + std::to_string(::_getpid()) + "_" +
                std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(dir_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return dir_; }

    std::filesystem::path write(std::string_view name, std::string_view content) {
        const auto p = dir_ / name;
        std::ofstream out(p, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        return p;
    }

  private:
    std::filesystem::path dir_;
};

// --- known-answer tests ----------------------------------------------------
// Vectors from FIPS 180-4 and RFC 6234. If these drift, the digest is wrong
// in a way no amount of internal consistency would reveal.

TEST(Sha256, EmptyInputMatchesKnownVector) {
    EXPECT_EQ(sha256_string(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(Sha256, AbcMatchesKnownVector) {
    EXPECT_EQ(sha256_string("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Sha256, LongerMessageMatchesKnownVector) {
    EXPECT_EQ(sha256_string("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(Sha256, MillionAsMatchesKnownVector) {
    // Exercises the multi-block path with a message far larger than one block.
    Sha256 hasher;
    const std::string chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) {
        hasher.update(chunk);
    }
    EXPECT_EQ(hasher.finish(),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

// --- streaming behaviour ---------------------------------------------------

TEST(Sha256, ChunkBoundariesDoNotAffectResult) {
    // The whole point of a streaming API: how input is split must be invisible.
    const std::string message = "The quick brown fox jumps over the lazy dog";
    const std::string expected = sha256_string(message);

    for (const std::size_t chunk : {1u, 2u, 7u, 16u, 43u, 100u}) {
        Sha256 hasher;
        for (std::size_t i = 0; i < message.size(); i += chunk) {
            hasher.update(std::string_view{message}.substr(
                i, std::min(chunk, message.size() - i)));
        }
        EXPECT_EQ(hasher.finish(), expected) << "with chunk size " << chunk;
    }
}

TEST(Sha256, EmptyUpdatesAreIgnored) {
    Sha256 hasher;
    hasher.update("");
    hasher.update("abc");
    hasher.update("");
    EXPECT_EQ(hasher.finish(), sha256_string("abc"));
}

TEST(Sha256, DigestIsAlwaysSixtyFourLowercaseHexCharacters) {
    for (const auto* text : {"", "a", "hello world", "\xff\xfe\x00\x01"}) {
        const std::string digest = sha256_string(text);
        EXPECT_EQ(digest.size(), Sha256::kHexLength);
        EXPECT_TRUE(std::all_of(digest.begin(), digest.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) << "digest was: " << digest;
    }
}

TEST(Sha256, HandlesBinaryDataIncludingNulBytes) {
    const std::string with_nuls("a\0b\0c", 5);
    EXPECT_EQ(with_nuls.size(), 5u);
    EXPECT_NE(sha256_string(with_nuls), sha256_string("abc"));
}

// --- file hashing ----------------------------------------------------------

TEST(Sha256File, MatchesInMemoryHash) {
    TempDir tmp;
    const auto file = tmp.write("hello.txt", "hello world");
    const auto result = sha256_file(file);
    ASSERT_TRUE(result.has_value()) << syncbox::utilities::describe(result.error());
    EXPECT_EQ(*result, sha256_string("hello world"));
}

TEST(Sha256File, EmptyFileHashesToTheEmptyDigest) {
    TempDir tmp;
    const auto file = tmp.write("empty.bin", "");
    const auto result = sha256_file(file);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result,
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(Sha256File, BlockSizeDoesNotAffectResult) {
    // A file deliberately larger than the smaller block sizes, so the
    // multi-read path is exercised and partial final blocks occur.
    TempDir tmp;
    std::string content;
    std::mt19937 rng{12345};
    content.reserve(100000);
    for (int i = 0; i < 100000; ++i) {
        content.push_back(static_cast<char>(rng() & 0xFF));
    }
    const auto file = tmp.write("blob.bin", content);
    const std::string expected = sha256_string(content);

    for (const std::size_t block : {1u, 7u, 512u, 4096u, 65536u, 1u << 20}) {
        const auto result = sha256_file(file, block);
        ASSERT_TRUE(result.has_value()) << "block size " << block;
        EXPECT_EQ(*result, expected) << "block size " << block;
    }
}

TEST(Sha256File, ZeroBlockSizeFallsBackToDefault) {
    TempDir tmp;
    const auto file = tmp.write("a.txt", "content");
    const auto result = sha256_file(file, 0);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, sha256_string("content"));
}

// --- error handling (spec 18.3: safe handling of denied/odd files) ---------

TEST(Sha256File, MissingFileReportsOpenFailed) {
    TempDir tmp;
    const auto result = sha256_file(tmp.path() / "does_not_exist.txt");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), HashError::OpenFailed);
}

TEST(Sha256File, DirectoryReportsNotARegularFile) {
    TempDir tmp;
    const auto result = sha256_file(tmp.path());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), HashError::NotARegularFile);
}

TEST(Sha256File, EveryErrorHasADescription) {
    for (const auto e : {HashError::OpenFailed, HashError::ReadFailed,
                         HashError::NotARegularFile, HashError::DigestFailed}) {
        EXPECT_FALSE(syncbox::utilities::describe(e).empty());
        EXPECT_NE(syncbox::utilities::describe(e), "unknown hashing error");
    }
}

}  // namespace
