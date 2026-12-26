#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace syncbox::filesystem {

/// A filesystem's own identifier for a file, stable across renames.
///
/// Specification section 11.4 infers a rename by matching identity before
/// falling back to delete-plus-create. Identity is only meaningful within one
/// volume and only for as long as the file exists; it must never be used as a
/// durable key, and it is not comparable across machines.
struct FileIdentity {
    std::uint64_t volume_id{0};
    std::uint64_t file_id{0};

    [[nodiscard]] friend bool operator==(const FileIdentity&,
                                         const FileIdentity&) noexcept = default;

    /// Compact "volume:file" rendering, both hexadecimal. For logs and for the
    /// machine-readable scan output.
    [[nodiscard]] std::string to_string() const;
};

/// Reads the filesystem identity of @p path.
///
/// Does not follow symbolic links: the identity returned is that of the link
/// itself (spec section 11.3). Works for directories as well as files.
///
/// @returns the identity, or nullopt when the platform cannot supply one or
///          the file could not be opened. A missing identity is not an error;
///          the caller falls back to delete-plus-create.
[[nodiscard]] std::optional<FileIdentity> read_file_identity(
    const std::filesystem::path& path);

/// True when this platform can supply file identities at all. Lets callers
/// log the degraded mode once rather than per file.
[[nodiscard]] bool file_identity_supported() noexcept;

}  // namespace syncbox::filesystem
