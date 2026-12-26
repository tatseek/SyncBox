#include "syncbox/filesystem/scanner.hpp"

#include <algorithm>
#include <string>
#include <system_error>
#include <unordered_map>

#include "syncbox/utilities/sha256.hpp"

namespace syncbox::filesystem {
namespace {

namespace fs = std::filesystem;

/// Converts a filesystem timestamp to nanoseconds since the Unix epoch.
///
/// file_clock's epoch is unspecified and differs by platform (on Windows it
/// is 1601-01-01), so a conversion through system_clock is required rather
/// than a raw duration cast.
[[nodiscard]] std::int64_t to_unix_nanoseconds(fs::file_time_type stamp) {
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(stamp);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               sys.time_since_epoch())
        .count();
}

[[nodiscard]] bool is_ignored(const std::string& name,
                              const std::vector<std::string>& ignored) {
    return std::find(ignored.begin(), ignored.end(), name) != ignored.end();
}

}  // namespace

std::string_view to_string(EntryType type) noexcept {
    switch (type) {
        case EntryType::File:
            return "file";
        case EntryType::Directory:
            return "directory";
    }
    return "unknown";
}

ScanResult scan_directory(const fs::path& root, const ScanOptions& options) {
    const auto started = std::chrono::steady_clock::now();

    ScanResult result;
    result.root = root;

    std::error_code ec;
    if (!fs::exists(root, ec) || ec) {
        result.issues.push_back({root.generic_string(), "sync root does not exist"});
        return result;
    }
    if (!fs::is_directory(root, ec) || ec) {
        result.issues.push_back({root.generic_string(), "sync root is not a directory"});
        return result;
    }

    // Tracks normalized path -> display path, so a case collision can name
    // both participants rather than just reporting that one occurred.
    std::unordered_map<std::string, std::string> seen_normalized;

    // skip_permission_denied keeps the walk alive across unreadable
    // directories; each is still surfaced through the error_code below.
    auto iterator = fs::recursive_directory_iterator{};
    iterator = fs::recursive_directory_iterator(
        root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        result.issues.push_back({root.generic_string(),
                                 "could not open sync root: " + ec.message()});
        return result;
    }

    for (auto it = iterator; it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        if (ec) {
            result.issues.push_back({root.generic_string(),
                                     "directory iteration failed: " + ec.message()});
            ec.clear();
            break;
        }

        const fs::path& absolute = it->path();
        const std::string name = absolute.filename().generic_string();

        if (is_ignored(name, options.ignored_names)) {
            // Do not descend into an ignored directory either.
            if (it->is_directory(ec) && !ec) {
                it.disable_recursion_pending();
            }
            ec.clear();
            ++result.stats.skipped;
            continue;
        }

        // symlink_status does not follow the link, so a link to a directory
        // is seen as a link rather than as its target (spec section 11.3).
        const fs::file_status status = fs::symlink_status(absolute, ec);
        if (ec) {
            result.issues.push_back(
                {absolute.generic_string(), "could not stat: " + ec.message()});
            ec.clear();
            ++result.stats.skipped;
            continue;
        }

        if (fs::is_symlink(status)) {
            it.disable_recursion_pending();
            result.issues.push_back(
                {absolute.generic_string(), "symbolic links are not synchronized"});
            ++result.stats.skipped;
            continue;
        }

        const bool is_dir = fs::is_directory(status);
        if (!is_dir && !fs::is_regular_file(status)) {
            result.issues.push_back({absolute.generic_string(),
                                     "not a regular file or directory"});
            ++result.stats.skipped;
            continue;
        }

        auto relative = models::RelativePath::relative_to(absolute, root);
        if (!relative.has_value()) {
            if (is_dir) {
                it.disable_recursion_pending();
            }
            result.issues.push_back(
                {absolute.generic_string(),
                 std::string{models::describe(relative.error())}});
            ++result.stats.skipped;
            continue;
        }

        // ADR-005: on a case-insensitive filesystem two entries cannot share a
        // normalized path, so a collision here means the tree came from a
        // case-sensitive filesystem and cannot be represented faithfully.
        const auto [existing, inserted] =
            seen_normalized.try_emplace(relative->normalized(), relative->display());
        if (!inserted) {
            result.issues.push_back(
                {relative->display(),
                 "path differs only by case from '" + existing->second +
                     "'; both cannot exist on a case-insensitive filesystem"});
            ++result.stats.skipped;
            continue;
        }

        ScanEntry entry{.path = *relative,
                        .type = is_dir ? EntryType::Directory : EntryType::File};

        if (options.read_identities) {
            entry.identity = read_file_identity(absolute);
        }

        const auto modified = fs::last_write_time(absolute, ec);
        if (ec) {
            // A missing timestamp is not fatal; record it and keep the entry.
            result.issues.push_back({relative->display(),
                                     "could not read modification time: " + ec.message()});
            ec.clear();
        } else {
            entry.modified_unix_ns = to_unix_nanoseconds(modified);
        }

        if (is_dir) {
            ++result.stats.directories;
        } else {
            const auto size = fs::file_size(absolute, ec);
            if (ec) {
                result.issues.push_back(
                    {relative->display(), "could not read size: " + ec.message()});
                ec.clear();
            } else {
                entry.size_bytes = size;
                result.stats.total_bytes += size;
            }

            if (options.compute_hashes) {
                auto digest = utilities::sha256_file(absolute, options.hash_block_size);
                if (digest.has_value()) {
                    entry.content_hash = std::move(*digest);
                    ++result.stats.hashed_files;
                    result.stats.bytes_hashed += entry.size_bytes;
                } else {
                    // The entry is still reported, without a hash: the sync
                    // engine needs to know the file exists even if it is
                    // currently locked by another process.
                    result.issues.push_back(
                        {relative->display(),
                         "could not hash: " +
                             std::string{utilities::describe(digest.error())}});
                }
            }
            ++result.stats.files;
        }

        result.entries.push_back(std::move(entry));
    }

    // Deterministic order: identical trees must produce identical output,
    // whatever order the filesystem handed entries back in.
    std::sort(result.entries.begin(), result.entries.end(),
              [](const ScanEntry& a, const ScanEntry& b) { return a.path < b.path; });
    std::sort(result.issues.begin(), result.issues.end(),
              [](const ScanIssue& a, const ScanIssue& b) {
                  return std::tie(a.path, a.reason) < std::tie(b.path, b.reason);
              });

    result.stats.duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    return result;
}

}  // namespace syncbox::filesystem
