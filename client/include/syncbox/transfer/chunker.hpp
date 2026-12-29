#pragma once

/// @file
/// Splitting a file into the chunks an upload session expects (spec 12.2).
///
/// The arithmetic is a free function over two numbers, with no file and no
/// socket in sight, because every off-by-one that matters lives here: the
/// size of the last chunk, the count for a size that divides exactly, and
/// the count for an empty file. A test can state all three as equalities
/// instead of uploading something and looking at what arrived.

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::transfer {

/// Server default (spec 12.2). The client takes the size from the session it
/// is given; this is only the value to assume before asking.
inline constexpr std::uint32_t kDefaultChunkSize = 4u * 1024u * 1024u;

struct ChunkSpec {
    int index{0};
    std::uint64_t offset{0};
    std::uint32_t size{0};
};

/// How a file of @p total_size divides at @p chunk_size.
struct ChunkPlan {
    std::uint64_t total_size{0};
    std::uint32_t chunk_size{kDefaultChunkSize};
    int chunk_count{0};

    /// The chunk at @p index, or a zero-size spec when it is out of range.
    [[nodiscard]] ChunkSpec at(int index) const;

    /// Every chunk, in order. Empty for an empty file.
    [[nodiscard]] std::vector<ChunkSpec> all() const;
};

/// @p chunk_size must be greater than zero; an empty file plans to zero
/// chunks, because there is nothing to send and a zero-length chunk would
/// exist only to be counted.
[[nodiscard]] ChunkPlan plan_chunks(std::uint64_t total_size, std::uint32_t chunk_size);

enum class ChunkReadError {
    OpenFailed,
    SeekFailed,
    ShortRead,  ///< The file is smaller than the plan says: it changed under us.
    ReadFailed,
};

[[nodiscard]] std::string_view describe(ChunkReadError error) noexcept;

/// Reads exactly `spec.size` bytes at `spec.offset`.
///
/// A short read is an error rather than a smaller chunk: the file was
/// modified while it was being uploaded, and sending what is left would
/// commit a version that never existed on disk.
[[nodiscard]] Expected<std::string, ChunkReadError> read_chunk(const std::filesystem::path& path,
                                                               const ChunkSpec& spec);

}  // namespace syncbox::transfer
