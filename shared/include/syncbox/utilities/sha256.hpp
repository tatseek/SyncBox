#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::utilities {

/// Why hashing failed.
enum class HashError {
    OpenFailed,       ///< The file could not be opened (missing, locked, denied).
    ReadFailed,       ///< An I/O error occurred part-way through.
    NotARegularFile,  ///< The target is a directory, device or similar.
    DigestFailed,     ///< The underlying digest implementation reported an error.
};

[[nodiscard]] std::string_view describe(HashError error) noexcept;

/// Incremental SHA-256.
///
/// Feed data with update() in any sized pieces, then call finish() once.
/// Deliberately streaming: a file is never held in memory in order to hash it
/// (NFR-03), which matters because SyncBox is expected to handle files larger
/// than RAM.
///
/// Not thread-safe. Move-only: a digest in progress has unique ownership of
/// its underlying context.
class Sha256 {
public:
    /// Length of a hex digest: 32 bytes, two characters each.
    static constexpr std::size_t kHexLength = 64;

    Sha256();
    ~Sha256();

    Sha256(Sha256&&) noexcept;
    Sha256& operator=(Sha256&&) noexcept;
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    /// Adds @p data to the digest. May be called any number of times.
    void update(std::span<const std::byte> data);

    /// Convenience overload for text.
    void update(std::string_view text);

    /// Completes the digest and returns it as 64 lowercase hex characters.
    /// The object must not be used afterwards.
    [[nodiscard]] std::string finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Hashes a whole file by streaming it in fixed-size blocks.
///
/// @param path      file to read.
/// @param block_size bytes per read. The default balances syscall overhead
///                  against cache pressure; benchmark before changing it
///                  (spec section 19).
/// @returns 64 lowercase hex characters, or why it failed.
[[nodiscard]] Expected<std::string, HashError> sha256_file(const std::filesystem::path& path,
                                                           std::size_t block_size = 64 * 1024);

/// Hashes a buffer already in memory. For tests and small payloads.
[[nodiscard]] std::string sha256_bytes(std::span<const std::byte> data);

/// Hashes text already in memory. For tests and small payloads.
[[nodiscard]] std::string sha256_string(std::string_view text);

}  // namespace syncbox::utilities
