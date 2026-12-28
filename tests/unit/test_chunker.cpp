/// @file
/// The chunk plan: arithmetic only, no file and no socket.
///
/// These are the off-by-ones that decide whether an upload can ever
/// complete, so they are asserted as equalities rather than observed through
/// a transfer.

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>

#include "syncbox/transfer/chunker.hpp"

using syncbox::transfer::ChunkPlan;
using syncbox::transfer::ChunkReadError;
using syncbox::transfer::ChunkSpec;
using syncbox::transfer::kDefaultChunkSize;
using syncbox::transfer::plan_chunks;
using syncbox::transfer::read_chunk;

namespace {

/// A file holding @p content, removed when the fixture goes away.
class TemporaryFile {
public:
    explicit TemporaryFile(const std::string& content) {
        path_ = std::filesystem::temp_directory_path() /
                ("syncbox-chunker-" + std::to_string(++counter()) + ".bin");
        std::ofstream out{path_, std::ios::binary | std::ios::trunc};
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    ~TemporaryFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    static int& counter() {
        static int value = 0;
        return value;
    }

    std::filesystem::path path_;
};

}  // namespace

TEST(Chunker, AnEmptyFileHasNoChunks) {
    const ChunkPlan plan = plan_chunks(0, 1024);
    EXPECT_EQ(plan.chunk_count, 0);
    EXPECT_TRUE(plan.all().empty());
}

TEST(Chunker, AFileSmallerThanOneChunkIsOneChunk) {
    const ChunkPlan plan = plan_chunks(1, 1024);
    ASSERT_EQ(plan.chunk_count, 1);
    EXPECT_EQ(plan.at(0).offset, 0u);
    EXPECT_EQ(plan.at(0).size, 1u);
}

TEST(Chunker, AnExactMultipleDoesNotGainATrailingEmptyChunk) {
    const ChunkPlan plan = plan_chunks(4096, 1024);
    ASSERT_EQ(plan.chunk_count, 4);
    EXPECT_EQ(plan.at(3).offset, 3072u);
    EXPECT_EQ(plan.at(3).size, 1024u);
}

TEST(Chunker, TheLastChunkHoldsTheRemainder) {
    const ChunkPlan plan = plan_chunks(4097, 1024);
    ASSERT_EQ(plan.chunk_count, 5);
    EXPECT_EQ(plan.at(4).offset, 4096u);
    EXPECT_EQ(plan.at(4).size, 1u);
}

TEST(Chunker, OneByteShortOfAMultipleStillFits) {
    const ChunkPlan plan = plan_chunks(4095, 1024);
    ASSERT_EQ(plan.chunk_count, 4);
    EXPECT_EQ(plan.at(3).size, 1023u);
}

TEST(Chunker, EverySpecTogetherCoversExactlyTheFile) {
    for (const std::uint64_t size : {1ull, 1023ull, 1024ull, 1025ull, 99'999ull}) {
        const ChunkPlan plan = plan_chunks(size, 1024);
        const auto specs = plan.all();

        std::uint64_t total = 0;
        std::uint64_t offset = 0;
        for (const ChunkSpec& spec : specs) {
            EXPECT_EQ(spec.offset, offset) << "a gap or an overlap at index " << spec.index;
            offset += spec.size;
            total += spec.size;
        }
        EXPECT_EQ(total, size) << "the plan does not cover " << size << " bytes";
    }
}

TEST(Chunker, AnIndexOutsideThePlanIsAZeroSpecRatherThanAnOverrun) {
    const ChunkPlan plan = plan_chunks(100, 1024);
    EXPECT_EQ(plan.at(1).size, 0u);
    EXPECT_EQ(plan.at(-1).size, 0u);
    EXPECT_EQ(plan.at(999).size, 0u);
}

TEST(Chunker, AZeroChunkSizeFallsBackRatherThanDividingByZero) {
    const ChunkPlan plan = plan_chunks(10, 0);
    EXPECT_EQ(plan.chunk_size, kDefaultChunkSize);
    EXPECT_EQ(plan.chunk_count, 1);
}

TEST(Chunker, ALargeFileDoesNotOverflowTheCount) {
    // 4 GiB at the 4 MiB default: the count must come out as 1024, not as
    // something that wrapped through a 32-bit intermediate.
    const ChunkPlan plan = plan_chunks(4ull * 1024 * 1024 * 1024, kDefaultChunkSize);
    EXPECT_EQ(plan.chunk_count, 1024);
    EXPECT_EQ(plan.at(1023).offset, 4'290'772'992ull);
}

// --- reading ---------------------------------------------------------------

TEST(Chunker, ReadsTheBytesAtTheSpecifiedOffset) {
    const std::string content = "0123456789abcdef";
    const TemporaryFile file{content};

    const ChunkPlan plan = plan_chunks(content.size(), 4);
    ASSERT_EQ(plan.chunk_count, 4);

    auto third = read_chunk(file.path(), plan.at(2));
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(*third, "89ab");
}

TEST(Chunker, ReadsAShortFinalChunk) {
    const std::string content = "abcde";
    const TemporaryFile file{content};

    const ChunkPlan plan = plan_chunks(content.size(), 4);
    auto last = read_chunk(file.path(), plan.at(1));
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(*last, "e");
}

TEST(Chunker, AFileThatShrankIsAShortReadRatherThanASmallerChunk) {
    // The plan was made for 16 bytes; the file holds 4. Returning what is
    // there would upload a version that never existed on disk.
    const TemporaryFile file{"abcd"};

    ChunkSpec spec;
    spec.index = 0;
    spec.offset = 0;
    spec.size = 16;

    auto result = read_chunk(file.path(), spec);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ChunkReadError::ShortRead);
}

TEST(Chunker, AMissingFileReportsOpenFailed) {
    ChunkSpec spec;
    spec.size = 4;

    auto result = read_chunk("no-such-file-f7a3c1.bin", spec);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ChunkReadError::OpenFailed);
}
