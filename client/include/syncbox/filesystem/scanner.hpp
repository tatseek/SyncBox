#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "syncbox/filesystem/file_identity.hpp"
#include "syncbox/models/relative_path.hpp"

namespace syncbox::filesystem {

/// What a scanned entry is. Only regular files and directories participate in
/// synchronization; anything else is reported as an issue and skipped.
enum class EntryType { File, Directory };

[[nodiscard]] std::string_view to_string(EntryType type) noexcept;

/// One entry observed during a scan (spec section 11.1).
struct ScanEntry {
    models::RelativePath path;
    EntryType type{EntryType::File};

    /// Size in bytes. Always 0 for directories.
    std::uint64_t size_bytes{0};

    /// Last modification time as nanoseconds since the Unix epoch, UTC.
    /// Stored as a plain integer so the scan output is portable and does not
    /// depend on the local clock's representation.
    std::int64_t modified_unix_ns{0};

    /// SHA-256 of the content, lowercase hex. Absent for directories, when
    /// hashing is disabled, or when the file could not be read.
    std::optional<std::string> content_hash;

    /// Platform file identity, where available (spec section 11.4).
    std::optional<FileIdentity> identity;
};

/// Why a path present on disk did not become a ScanEntry.
///
/// A scan never aborts because of one bad entry: an unreadable or unsupported
/// file is recorded here and the walk continues (spec section 18.3).
struct ScanIssue {
    /// Path as encountered, relative to the root where that is possible. It
    /// may be a path that RelativePath rejected, so it is kept as free text.
    std::string path;
    std::string reason;
};

/// Controls a scan.
struct ScanOptions {
    /// Compute SHA-256 for each regular file. Disabling this makes a scan
    /// dramatically faster and is useful for a structure-only pass.
    bool compute_hashes{true};

    /// Read platform file identity for each entry. Needed for rename
    /// inference; costs one open per entry.
    bool read_identities{true};

    /// Bytes per read while hashing (spec section 19: benchmark before tuning).
    std::size_t hash_block_size{64 * 1024};

    /// Directory and file names skipped wherever they appear. Defaults to
    /// SyncBox's own state directory, which must never synchronize itself
    /// (spec section 11.3).
    std::vector<std::string> ignored_names{".syncbox"};
};

/// Totals for one scan. Reported rather than logged so callers can assert on
/// them and benchmarks can record them (spec section 19.1).
struct ScanStats {
    std::uint64_t files{0};
    std::uint64_t directories{0};
    std::uint64_t total_bytes{0};
    std::uint64_t hashed_files{0};
    std::uint64_t bytes_hashed{0};
    std::uint64_t skipped{0};
    std::chrono::milliseconds duration{0};
};

/// The outcome of a scan.
struct ScanResult {
    std::filesystem::path root;
    /// Entries ordered by normalized path, so two scans of identical trees
    /// produce byte-identical output regardless of directory iteration order.
    std::vector<ScanEntry> entries;
    std::vector<ScanIssue> issues;
    ScanStats stats;
};

/// Recursively scans @p root, collecting metadata and content hashes.
///
/// Behaviour that matters:
///   - Symbolic links are never followed; each is recorded as an issue and
///     skipped (spec section 11.3).
///   - Paths that fail validation are recorded as issues, not synchronized.
///   - Two entries whose normalized paths collide are reported as an issue:
///     on a case-insensitive filesystem only one of them can exist, so the
///     collision must surface rather than silently resolve (ADR-005).
///   - A failure on one entry never aborts the scan.
///
/// @returns the result. A root that does not exist or is not a directory
///          yields an empty entry list and a single issue.
[[nodiscard]] ScanResult scan_directory(const std::filesystem::path& root,
                                        const ScanOptions& options = {});

}  // namespace syncbox::filesystem
