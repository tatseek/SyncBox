#include "syncbox/watcher/event_debouncer.hpp"

#include <algorithm>

namespace syncbox::watcher {
namespace {

/// Key an event by the path it ultimately concerns. For a rename that is the
/// destination: the entry lives there now.
[[nodiscard]] const models::RelativePath* key_path(const FileEvent& event) {
    return event.path.has_value() ? &*event.path : nullptr;
}

}  // namespace

EventDebouncer::EventDebouncer(DebounceOptions options) : options_(options) {}

bool EventDebouncer::merge(Pending& slot, const FileEvent& incoming,
                           Clock::time_point now) {
    slot.last_seen = now;

    const EventKind was = slot.event.kind;
    const EventKind now_kind = incoming.kind;

    // A rename supersedes anything pending: the path moved, and that is the
    // most significant fact about it.
    if (now_kind == EventKind::Renamed) {
        slot.event = incoming;
        return true;
    }

    switch (was) {
        case EventKind::Created:
            if (now_kind == EventKind::Deleted) {
                // Created then deleted inside one window: the file never
                // survived long enough to matter. Dropping it avoids
                // propagating editor and compiler temp files.
                return false;
            }
            // Created + Modified is still a creation.
            return true;

        case EventKind::Modified:
            // Modified + anything (Modified, Deleted) takes the newer kind.
            slot.event.kind = now_kind;
            return true;

        case EventKind::Deleted:
            if (now_kind == EventKind::Created || now_kind == EventKind::Modified) {
                // The path exists again. It was not newly created from the
                // engine's point of view -- it was replaced.
                slot.event.kind = EventKind::Modified;
            }
            return true;

        case EventKind::Renamed:
            if (now_kind == EventKind::Deleted) {
                // Renamed then deleted: report the deletion at the new path.
                slot.event.kind = EventKind::Deleted;
                slot.event.old_path.reset();
            }
            // Renamed + Modified stays a rename; the engine re-reads content
            // regardless.
            return true;

        case EventKind::Overflow:
            // Never stored as pending.
            return true;
    }
    return true;
}

EventDebouncer::Clock::time_point EventDebouncer::deadline_of(
    const Pending& pending) const {
    const auto quiet_deadline = pending.last_seen + options_.quiet_period;
    const auto hard_deadline = pending.first_seen + options_.max_delay;
    return std::min(quiet_deadline, hard_deadline);
}

std::vector<FileEvent> EventDebouncer::offer(const FileEvent& event,
                                             Clock::time_point now) {
    const std::lock_guard lock{mutex_};

    if (event.kind == EventKind::Overflow) {
        // Emit everything pending before the overflow, so a delayed rescan
        // cannot cause a change to be lost in the meantime.
        std::vector<FileEvent> out;
        out.reserve(pending_.size() + 1);
        for (auto& [key, slot] : pending_) {
            out.push_back(std::move(slot.event));
        }
        pending_.clear();
        std::sort(out.begin(), out.end(), [](const FileEvent& a, const FileEvent& b) {
            return a.observed_at < b.observed_at;
        });
        out.push_back(event);
        return out;
    }

    const models::RelativePath* path = key_path(event);
    if (path == nullptr) {
        // Only Overflow legitimately lacks a path; anything else is
        // malformed and there is nothing useful to coalesce it against.
        return {};
    }

    const std::string key = path->normalized();
    const auto it = pending_.find(key);
    if (it == pending_.end()) {
        pending_.emplace(key, Pending{event, now, now});
        return {};
    }

    if (!merge(it->second, event, now)) {
        pending_.erase(it);
    }
    return {};
}

std::vector<FileEvent> EventDebouncer::poll(Clock::time_point now) {
    const std::lock_guard lock{mutex_};

    std::vector<FileEvent> ready;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (deadline_of(it->second) <= now) {
            ready.push_back(std::move(it->second.event));
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }

    // Stable order: unordered_map iteration order is unspecified, and a
    // caller that persists these wants reproducible output.
    std::sort(ready.begin(), ready.end(), [](const FileEvent& a, const FileEvent& b) {
        if (a.observed_at != b.observed_at) {
            return a.observed_at < b.observed_at;
        }
        const auto& pa = a.path.has_value() ? a.path->normalized() : std::string{};
        const auto& pb = b.path.has_value() ? b.path->normalized() : std::string{};
        return pa < pb;
    });
    return ready;
}

std::vector<FileEvent> EventDebouncer::drain() {
    const std::lock_guard lock{mutex_};

    std::vector<FileEvent> out;
    out.reserve(pending_.size());
    for (auto& [key, slot] : pending_) {
        out.push_back(std::move(slot.event));
    }
    pending_.clear();
    std::sort(out.begin(), out.end(), [](const FileEvent& a, const FileEvent& b) {
        if (a.observed_at != b.observed_at) {
            return a.observed_at < b.observed_at;
        }
        const auto& pa = a.path.has_value() ? a.path->normalized() : std::string{};
        const auto& pb = b.path.has_value() ? b.path->normalized() : std::string{};
        return pa < pb;
    });
    return out;
}

std::size_t EventDebouncer::pending() const {
    const std::lock_guard lock{mutex_};
    return pending_.size();
}

std::optional<EventDebouncer::Clock::time_point> EventDebouncer::next_deadline() const {
    const std::lock_guard lock{mutex_};
    if (pending_.empty()) {
        return std::nullopt;
    }
    auto earliest = Clock::time_point::max();
    for (const auto& [key, slot] : pending_) {
        earliest = std::min(earliest, deadline_of(slot));
    }
    return earliest;
}

}  // namespace syncbox::watcher
