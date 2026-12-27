#include "syncbox/watcher/file_event.hpp"

namespace syncbox::watcher {

std::string_view to_string(EventKind kind) noexcept {
    switch (kind) {
        case EventKind::Created:
            return "created";
        case EventKind::Modified:
            return "modified";
        case EventKind::Deleted:
            return "deleted";
        case EventKind::Renamed:
            return "renamed";
        case EventKind::Overflow:
            return "overflow";
    }
    return "unknown";
}

FileEvent FileEvent::overflow(std::chrono::steady_clock::time_point at) {
    FileEvent event;
    event.kind = EventKind::Overflow;
    event.observed_at = at;
    return event;
}

std::string describe(const FileEvent& event) {
    std::string out{to_string(event.kind)};
    if (event.kind == EventKind::Renamed && event.old_path.has_value() &&
        event.path.has_value()) {
        out += " '" + event.old_path->display() + "' -> '" + event.path->display() + "'";
    } else if (event.path.has_value()) {
        out += " '" + event.path->display() + "'";
    } else if (event.kind == EventKind::Overflow) {
        out += " (events were lost; a full rescan is required)";
    }
    return out;
}

}  // namespace syncbox::watcher
