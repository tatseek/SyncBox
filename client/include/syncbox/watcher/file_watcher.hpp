#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "syncbox/utilities/expected.hpp"
#include "syncbox/watcher/file_event.hpp"

namespace syncbox::watcher {

/// Why a watcher could not start.
enum class WatchError {
    RootMissing,       ///< The directory does not exist.
    RootNotDirectory,  ///< The path exists but is not a directory.
    AccessDenied,      ///< The process may not watch this directory.
    AlreadyRunning,    ///< start() called on a running watcher.
    PlatformFailure,   ///< The platform API refused for another reason.
    Unsupported,       ///< No watcher backend exists for this platform.
};

[[nodiscard]] std::string_view describe(WatchError error) noexcept;

/// Watches a directory tree and reports changes.
///
/// The interface exists before any backend so the sync engine never depends on
/// a platform mechanism (spec section 11.2, ADR-001). Backends: Windows uses
/// ReadDirectoryChangesW; Linux inotify and macOS FSEvents are planned.
///
/// ## Contract
///
/// - `start()` begins delivery and returns immediately. Events arrive on a
///   background thread owned by the watcher, **not** the caller's thread.
/// - The callback must not block: it runs on the thread draining the
///   platform's notification buffer, and a slow callback causes the overflow
///   it would otherwise be told about. Hand work to a queue.
/// - The callback may be invoked until `stop()` returns. After `stop()`
///   returns, no further invocation occurs and it is safe to destroy
///   everything the callback captured.
/// - `stop()` is idempotent, and the destructor calls it.
/// - Events are hints. A watcher may emit `Overflow`, after which the only
///   correct response is a full rescan (spec section 11.3).
///
/// Implementations are not required to be thread-safe beyond this: `start()`
/// and `stop()` must be called from one thread.
class FileWatcher {
public:
    using EventCallback = std::function<void(const FileEvent&)>;

    virtual ~FileWatcher() = default;

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    /// Begins watching. @p callback is invoked for every event until stop().
    [[nodiscard]] virtual Expected<void, WatchError> start(EventCallback callback) = 0;

    /// Stops watching and joins the background thread. Idempotent. Blocks
    /// until no further callback can run.
    virtual void stop() = 0;

    /// True between a successful start() and a stop().
    [[nodiscard]] virtual bool running() const noexcept = 0;

    /// The directory being watched.
    [[nodiscard]] virtual const std::filesystem::path& root() const noexcept = 0;

protected:
    FileWatcher() = default;
};

/// Creates the watcher backend for this platform.
///
/// @returns a watcher for @p root, or WatchError::Unsupported where no backend
///          is implemented. The returned watcher is not started.
[[nodiscard]] Expected<std::unique_ptr<FileWatcher>, WatchError> make_file_watcher(
    const std::filesystem::path& root);

/// True when this build has a real watcher backend. Lets a caller decide at
/// startup whether to fall back to polling, rather than discovering it later.
[[nodiscard]] bool file_watcher_supported() noexcept;

}  // namespace syncbox::watcher
