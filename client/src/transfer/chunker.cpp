#include "syncbox/transfer/chunker.hpp"

#include <algorithm>
#include <fstream>

namespace syncbox::transfer {

std::string_view describe(ChunkReadError error) noexcept {
    switch (error) {
        case ChunkReadError::OpenFailed: return "the file could not be opened";
        case ChunkReadError::SeekFailed: return "the file could not be positioned";
        case ChunkReadError::ShortRead:  return "the file is shorter than expected; it changed";
        case ChunkReadError::ReadFailed: return "reading the file failed";
    }
    return "reading the file failed";
}

ChunkPlan plan_chunks(std::uint64_t total_size, std::uint32_t chunk_size) {
    ChunkPlan plan;
    plan.total_size = total_size;
    // A zero chunk size would divide by zero and, taken literally, describe
    // an infinite number of empty chunks. Fall back rather than return an
    // error: there is one sensible value and no caller benefits from an
    // error branch here.
    plan.chunk_size = chunk_size == 0 ? kDefaultChunkSize : chunk_size;

    if (total_size == 0) {
        plan.chunk_count = 0;
        return plan;
    }

    const std::uint64_t size = plan.chunk_size;
    plan.chunk_count = static_cast<int>((total_size + size - 1) / size);
    return plan;
}

ChunkSpec ChunkPlan::at(int index) const {
    ChunkSpec spec;
    if (index < 0 || index >= chunk_count) return spec;

    spec.index = index;
    spec.offset = static_cast<std::uint64_t>(index) * chunk_size;
    spec.size = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(chunk_size, total_size - spec.offset));
    return spec;
}

std::vector<ChunkSpec> ChunkPlan::all() const {
    std::vector<ChunkSpec> specs;
    specs.reserve(static_cast<std::size_t>(chunk_count));
    for (int index = 0; index < chunk_count; ++index) specs.push_back(at(index));
    return specs;
}

Expected<std::string, ChunkReadError> read_chunk(const std::filesystem::path& path,
                                                 const ChunkSpec& spec) {
    std::ifstream in{path, std::ios::binary};
    if (!in) return Unexpected<ChunkReadError>{ChunkReadError::OpenFailed};

    in.seekg(static_cast<std::streamoff>(spec.offset), std::ios::beg);
    if (!in) return Unexpected<ChunkReadError>{ChunkReadError::SeekFailed};

    std::string buffer;
    buffer.resize(spec.size);
    if (spec.size > 0) {
        in.read(buffer.data(), static_cast<std::streamsize>(spec.size));
        if (in.bad()) return Unexpected<ChunkReadError>{ChunkReadError::ReadFailed};
        if (static_cast<std::uint32_t>(in.gcount()) != spec.size) {
            return Unexpected<ChunkReadError>{ChunkReadError::ShortRead};
        }
    }
    return buffer;
}

}  // namespace syncbox::transfer
