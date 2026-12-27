#include "syncbox/sync/reconciler.hpp"

#include <algorithm>
#include <unordered_map>

namespace syncbox::sync {
namespace {

using filesystem::EntryType;
using filesystem::ScanEntry;

/// Outcome of comparing two entries known to sit at the same logical path.
enum class ContentVerdict { Same, Different, Unknown };

[[nodiscard]] ContentVerdict compare_content(const ScanEntry& before,
                                             const ScanEntry& after,
                                             const ReconcileOptions& options) {
    // A directory has no content of its own; its children are separate
    // entries and are compared in their own right.
    if (before.type == EntryType::Directory && after.type == EntryType::Directory) {
        return ContentVerdict::Same;
    }

    if (options.compare_hashes && before.content_hash.has_value() &&
        after.content_hash.has_value()) {
        return *before.content_hash == *after.content_hash ? ContentVerdict::Same
                                                           : ContentVerdict::Different;
    }

    // Fallback heuristic. Size is reliable; timestamps are not, because a
    // tool can preserve or forge them. Equality here means "probably
    // unchanged", not "certainly unchanged" -- the periodic hashing rescan
    // exists to catch what this misses (spec section 11.3).
    if (before.size_bytes != after.size_bytes) {
        return ContentVerdict::Different;
    }
    if (before.modified_unix_ns != after.modified_unix_ns) {
        return ContentVerdict::Different;
    }
    if (before.modified_unix_ns == 0 && after.modified_unix_ns == 0 &&
        before.size_bytes == 0) {
        // No hash, no timestamp, no size: nothing to go on.
        return ContentVerdict::Unknown;
    }
    return ContentVerdict::Same;
}

/// Sort key: deletions first so a path is freed before anything is created
/// at it, then by normalized path for reproducibility.
[[nodiscard]] int order_rank(ChangeType type) noexcept {
    switch (type) {
        case ChangeType::Deleted:
            return 0;
        case ChangeType::TypeChanged:
            return 1;
        case ChangeType::Renamed:
            return 2;
        case ChangeType::Created:
            return 3;
        case ChangeType::Modified:
            return 4;
    }
    return 5;
}

}  // namespace

std::string_view to_string(ChangeType type) noexcept {
    switch (type) {
        case ChangeType::Created:
            return "created";
        case ChangeType::Modified:
            return "modified";
        case ChangeType::Deleted:
            return "deleted";
        case ChangeType::Renamed:
            return "renamed";
        case ChangeType::TypeChanged:
            return "type_changed";
    }
    return "unknown";
}

ChangeSet reconcile(std::span<const ScanEntry> previous,
                    std::span<const ScanEntry> current,
                    const ReconcileOptions& options) {
    ChangeSet result;

    std::unordered_map<std::string, const ScanEntry*> before;
    before.reserve(previous.size());
    for (const ScanEntry& entry : previous) {
        before.emplace(entry.path.normalized(), &entry);
    }

    std::unordered_map<std::string, const ScanEntry*> after;
    after.reserve(current.size());
    for (const ScanEntry& entry : current) {
        after.emplace(entry.path.normalized(), &entry);
    }

    // Appearances and disappearances are held back: a pair of them may turn
    // out to be one rename.
    std::vector<const ScanEntry*> appeared;
    std::vector<const ScanEntry*> disappeared;

    for (const ScanEntry& entry : current) {
        const auto it = before.find(entry.path.normalized());
        if (it == before.end()) {
            appeared.push_back(&entry);
            continue;
        }
        const ScanEntry& was = *it->second;

        if (was.type != entry.type) {
            result.changes.push_back({.type = ChangeType::TypeChanged,
                                      .entry = entry,
                                      .old_path = std::nullopt,
                                      .reason = std::string{"was a "} +
                                                std::string{filesystem::to_string(was.type)} +
                                                ", is now a " +
                                                std::string{filesystem::to_string(entry.type)}});
            ++result.stats.type_changed;
            continue;
        }

        // Same logical path, different spelling: a case-only rename. ADR-005
        // treats this as a path change with no content change, so it must not
        // be reported as a delete plus a create.
        if (was.path.display() != entry.path.display()) {
            result.changes.push_back(
                {.type = ChangeType::Renamed,
                 .entry = entry,
                 .old_path = was.path,
                 .reason = "letter case changed at the same logical path"});
            ++result.stats.renamed;
            continue;
        }

        switch (compare_content(was, entry, options)) {
            case ContentVerdict::Same:
                ++result.stats.unchanged;
                break;
            case ContentVerdict::Different:
                result.changes.push_back(
                    {.type = ChangeType::Modified,
                     .entry = entry,
                     .old_path = std::nullopt,
                     .reason = (was.content_hash.has_value() &&
                                entry.content_hash.has_value())
                                   ? "content hash differs"
                                   : "size or modification time differs"});
                ++result.stats.modified;
                break;
            case ContentVerdict::Unknown:
                result.changes.push_back(
                    {.type = ChangeType::Modified,
                     .entry = entry,
                     .old_path = std::nullopt,
                     .reason = "content could not be compared; assuming modified"});
                ++result.stats.modified;
                ++result.stats.indeterminate;
                break;
        }
    }

    for (const ScanEntry& entry : previous) {
        if (!after.contains(entry.path.normalized())) {
            disappeared.push_back(&entry);
        }
    }

    // Pair disappearances with appearances that carry the same filesystem
    // identity: that is a move, not a delete and a create (spec section 11.4).
    std::vector<bool> appeared_claimed(appeared.size(), false);

    if (options.detect_renames) {
        std::unordered_map<std::string, std::size_t> by_identity;
        for (std::size_t i = 0; i < appeared.size(); ++i) {
            if (appeared[i]->identity.has_value()) {
                by_identity.emplace(appeared[i]->identity->to_string(), i);
            }
        }

        for (auto it = disappeared.begin(); it != disappeared.end();) {
            const ScanEntry& gone = **it;
            if (!gone.identity.has_value()) {
                ++it;
                continue;
            }
            const auto match = by_identity.find(gone.identity->to_string());
            if (match == by_identity.end() || appeared_claimed[match->second]) {
                ++it;
                continue;
            }

            const ScanEntry& arrived = *appeared[match->second];
            appeared_claimed[match->second] = true;
            result.changes.push_back({.type = ChangeType::Renamed,
                                      .entry = arrived,
                                      .old_path = gone.path,
                                      .reason = "matched by file identity " +
                                                gone.identity->to_string()});
            ++result.stats.renamed;
            it = disappeared.erase(it);
        }
    }

    for (std::size_t i = 0; i < appeared.size(); ++i) {
        if (appeared_claimed[i]) {
            continue;
        }
        result.changes.push_back({.type = ChangeType::Created,
                                  .entry = *appeared[i],
                                  .old_path = std::nullopt,
                                  .reason = "not present in the previous scan"});
        ++result.stats.created;
    }

    for (const ScanEntry* gone : disappeared) {
        result.changes.push_back({.type = ChangeType::Deleted,
                                  .entry = *gone,
                                  .old_path = std::nullopt,
                                  .reason = "present in the previous scan, absent now"});
        ++result.stats.deleted;
    }

    std::sort(result.changes.begin(), result.changes.end(),
              [](const Change& a, const Change& b) {
                  const int ra = order_rank(a.type);
                  const int rb = order_rank(b.type);
                  if (ra != rb) {
                      return ra < rb;
                  }
                  return a.entry.path.normalized() < b.entry.path.normalized();
              });

    return result;
}

ChangeSet reconcile(const filesystem::ScanResult& previous,
                    const filesystem::ScanResult& current,
                    const ReconcileOptions& options) {
    return reconcile(std::span{previous.entries}, std::span{current.entries}, options);
}

}  // namespace syncbox::sync
