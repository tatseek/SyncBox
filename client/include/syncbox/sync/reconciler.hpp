#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/filesystem/scanner.hpp"

namespace syncbox::sync {

/// What happened to a path between two observations of the tree.
enum class ChangeType {
    Created,      ///< Present now, absent before.
    Modified,     ///< Present in both, content differs.
    Deleted,      ///< Absent now, present before.
    Renamed,      ///< Same entry, different path (matched by file identity,
                  ///< or by a change of letter case at the same logical path).
    TypeChanged,  ///< A file became a directory, or the reverse.
};

[[nodiscard]] std::string_view to_string(ChangeType type) noexcept;

/// One difference between two observations.
struct Change {
    ChangeType type{ChangeType::Modified};

    /// The entry as it is now. For Deleted this is the entry as it was,
    /// since there is nothing current to describe.
    filesystem::ScanEntry entry;

    /// Where the entry used to be. Set only for Renamed.
    std::optional<models::RelativePath> old_path;

    /// Why the reconciler reached this conclusion, e.g. "content hash
    /// differs" or "matched by file identity". Carried so that a surprising
    /// change set can be explained without re-running under a debugger, and
    /// so tests can assert on the reasoning rather than only the verdict.
    std::string reason;
};

/// Totals for one reconciliation.
struct ReconcileStats {
    std::uint64_t unchanged{0};
    std::uint64_t created{0};
    std::uint64_t modified{0};
    std::uint64_t deleted{0};
    std::uint64_t renamed{0};
    std::uint64_t type_changed{0};

    /// Entries whose content could not be compared because neither a hash
    /// nor usable metadata was available on one side. These are reported as
    /// Modified, because assuming "unchanged" risks losing a change.
    std::uint64_t indeterminate{0};

    [[nodiscard]] std::uint64_t total_changes() const noexcept {
        return created + modified + deleted + renamed + type_changed;
    }
};

struct ChangeSet {
    /// Ordered deterministically: deletions first, then by normalized path.
    /// Deletions lead so that a consumer applying the set in order frees a
    /// path before anything is created at it.
    std::vector<Change> changes;
    ReconcileStats stats;

    [[nodiscard]] bool empty() const noexcept { return changes.empty(); }
};

struct ReconcileOptions {
    /// Pair a disappearance with an appearance when they share a file
    /// identity, instead of reporting an unrelated delete and create
    /// (spec section 11.4).
    bool detect_renames{true};

    /// Compare content hashes when both sides have one. Disabling this
    /// forces the size-and-timestamp heuristic, which is what a scan taken
    /// with `--no-hashes` has to rely on.
    bool compare_hashes{true};
};

/// Computes what changed between two observations of the same tree.
///
/// Both inputs are ordinary scan results, so the previous state can be a scan
/// saved to disk; no database is required (spec section 14.3 will persist this
/// in SQLite later).
///
/// ## How equality is decided
///
/// Entries are matched by **normalized** path, so a change of letter case is
/// a rename of one file rather than a delete and a create (ADR-005).
///
/// Content is compared by SHA-256 when both sides carry one. Otherwise the
/// reconciler falls back to size and modification time, which is a
/// **heuristic**: a file edited in place without changing either would be
/// reported as unchanged. That is why specification section 11.3 requires a
/// periodic full rescan with hashing, and why `compare_hashes` defaults on.
///
/// When neither comparison is possible the entry is reported as Modified and
/// counted in `stats.indeterminate`. Reporting a change that did not happen
/// costs an upload; missing one loses data.
[[nodiscard]] ChangeSet reconcile(std::span<const filesystem::ScanEntry> previous,
                                  std::span<const filesystem::ScanEntry> current,
                                  const ReconcileOptions& options = {});

/// Convenience overload for two scan results.
[[nodiscard]] ChangeSet reconcile(const filesystem::ScanResult& previous,
                                  const filesystem::ScanResult& current,
                                  const ReconcileOptions& options = {});

}  // namespace syncbox::sync
