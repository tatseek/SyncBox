#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "syncbox/watcher/file_event.hpp"

namespace syncbox::watcher {

/// Timing for event coalescing.
struct DebounceOptions {
    /// Emit a path's pending event once this long has passed with no further
    /// event for it. Long enough to absorb an editor's write-then-rename
    /// dance; short enough that a save feels immediate.
    std::chrono::milliseconds quiet_period{300};

    /// Emit regardless once this long has passed since the path's *first*
    /// pending event, even if events keep arriving. Without it a file being
    /// appended to continuously -- a log, a download in progress -- would be
    /// held back forever.
    std::chrono::milliseconds max_delay{2000};
};

/// Collapses bursts of raw watcher events into one event per path.
///
/// Specification sections 7.1 and 11.3 require this. It is not an
/// optimization: a single file save on Windows produces at least two
/// notifications (`created` + `modified`, or `modified` twice), so without
/// coalescing every save would queue duplicate uploads.
///
/// ## Coalescing rules
///
/// State is kept per **normalized** path, so events for `README.md` and
/// `readme.md` collapse together -- on a case-insensitive filesystem they are
/// the same file (ADR-005).
///
/// | Pending  | Incoming  | Result                                      |
/// |----------|-----------|---------------------------------------------|
/// | Created  | Modified  | Created   (still a new file)                |
/// | Created  | Deleted   | *dropped* (a temp file that never survived) |
/// | Modified | Modified  | Modified                                    |
/// | Modified | Deleted   | Deleted                                     |
/// | Deleted  | Created   | Modified  (replaced, not new)               |
/// | any      | Renamed   | Renamed   (supersedes; the path moved)      |
///
/// Dropping a create-then-delete pair is the single biggest noise reduction
/// in practice: editors and compilers produce these constantly, and
/// propagating them would mean uploading files that no longer exist.
///
/// Precision is not the goal. Events are hints and the scanner is the source
/// of truth, so the engine will stat and hash the path regardless. The
/// debouncer only has to avoid *losing* a change, never to describe it
/// exactly.
///
/// ## Overflow
///
/// `Overflow` bypasses coalescing. Everything pending is emitted first so
/// nothing is lost, then the overflow itself -- its rescan supersedes the
/// detail, but emitting the pending events costs only duplicate work, while
/// dropping them could lose a change if the rescan is delayed.
///
/// ## Time
///
/// Time is a parameter, never read from a clock internally. That keeps the
/// rules testable without sleeping, and lets a caller drive it from whatever
/// timer it already has.
///
/// Thread-safe: the watcher thread calls `offer()` while another thread
/// calls `poll()`.
class EventDebouncer {
  public:
    using Clock = std::chrono::steady_clock;

    explicit EventDebouncer(DebounceOptions options = {});

    /// Accepts a raw event from a watcher.
    ///
    /// @param now the current time, by the same clock used for `poll()`.
    /// @returns events to emit immediately. Empty except when @p event is an
    ///          Overflow, which flushes everything pending.
    [[nodiscard]] std::vector<FileEvent> offer(const FileEvent& event, Clock::time_point now);

    /// Collects events whose quiet period or maximum delay has elapsed.
    /// Call periodically; `next_deadline()` says when it is worth calling.
    [[nodiscard]] std::vector<FileEvent> poll(Clock::time_point now);

    /// Emits everything pending regardless of timing. For shutdown, so queued
    /// work is persisted rather than discarded (spec section 17.5).
    [[nodiscard]] std::vector<FileEvent> drain();

    /// Number of paths currently holding a pending event.
    [[nodiscard]] std::size_t pending() const;

    /// When the earliest pending event becomes ready, or nullopt when nothing
    /// is pending. Lets a caller sleep until there is work instead of polling.
    [[nodiscard]] std::optional<Clock::time_point> next_deadline() const;

    [[nodiscard]] const DebounceOptions& options() const noexcept { return options_; }

  private:
    struct Pending {
        FileEvent event;
        Clock::time_point first_seen;
        Clock::time_point last_seen;
    };

    /// Merges @p incoming into @p slot. Returns false when the pair cancels
    /// out and the entry should be dropped.
    [[nodiscard]] static bool merge(Pending& slot, const FileEvent& incoming,
                                    Clock::time_point now);

    [[nodiscard]] Clock::time_point deadline_of(const Pending& pending) const;

    DebounceOptions options_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Pending> pending_;
};

}  // namespace syncbox::watcher
