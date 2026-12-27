#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include "syncbox/models/relative_path.hpp"

namespace syncbox::watcher {

/// What the operating system claims happened to a path.
///
/// These are **hints**, not facts (spec section 11.3). A watcher may coalesce
/// events, report them out of order, invent a Modified for an unchanged file,
/// or miss changes entirely when its buffer overflows. Nothing downstream may
/// assume an event is accurate; the scanner is the source of truth and the
/// periodic rescan is what makes the system correct.
enum class EventKind {
    Created,   ///< A path appeared.
    Modified,  ///< Content or metadata changed.
    Deleted,   ///< A path disappeared.
    Renamed,   ///< A path moved; `old_path` holds where it came from.

    /// The watcher lost events and cannot say which. The only valid response
    /// is a full rescan of the affected root (spec section 11.3).
    ///
    /// On Windows this is ERROR_NOTIFY_ENUM_DIR, raised when the kernel's
    /// notification buffer overflows during a burst. It is not an error
    /// condition to be logged and ignored -- ignoring it loses changes.
    Overflow,
};

[[nodiscard]] std::string_view to_string(EventKind kind) noexcept;

/// A single notification from a FileWatcher.
struct FileEvent {
    EventKind kind{EventKind::Modified};

    /// Path the event concerns, relative to the watched root. Absent only for
    /// Overflow, which concerns the whole root.
    std::optional<models::RelativePath> path;

    /// For Renamed, where the entry was before the move. Absent otherwise.
    ///
    /// Windows delivers a rename as a pair of records; the backend joins them
    /// before emitting. When only one half arrives -- which happens when a
    /// file moves across the root boundary -- the backend emits Created or
    /// Deleted instead, never a Renamed with a missing half.
    std::optional<models::RelativePath> old_path;

    /// When the watcher observed the event, by the local steady clock. Used
    /// for debouncing only. It is never a substitute for a server cursor,
    /// because device clocks disagree (spec section 13.3).
    std::chrono::steady_clock::time_point observed_at{};

    /// Convenience constructor for an overflow, which has no path.
    [[nodiscard]] static FileEvent overflow(
        std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now());
};

/// Human-readable rendering for logs. Never includes file contents.
[[nodiscard]] std::string describe(const FileEvent& event);

}  // namespace syncbox::watcher
