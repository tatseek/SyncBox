#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "syncbox/watcher/file_watcher.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace syncbox::watcher {

std::string_view describe(WatchError error) noexcept {
    switch (error) {
        case WatchError::RootMissing:
            return "the watched directory does not exist";
        case WatchError::RootNotDirectory:
            return "the watched path is not a directory";
        case WatchError::AccessDenied:
            return "access to the watched directory was denied";
        case WatchError::AlreadyRunning:
            return "the watcher is already running";
        case WatchError::PlatformFailure:
            return "the platform notification API reported a failure";
        case WatchError::Unsupported:
            return "no filesystem watcher is implemented for this platform";
    }
    return "unknown watch error";
}

#if defined(_WIN32)

namespace {

/// Size of the kernel's notification buffer, in bytes.
///
/// Larger buffers survive longer bursts before overflowing. 64 KiB is the
/// documented ceiling for directories on network shares, so it is used
/// everywhere rather than branching on drive type.
constexpr DWORD kBufferBytes = 64 * 1024;

/// Changes worth hearing about. Deliberately excludes LAST_ACCESS, which
/// fires on reads and would turn every scan into a storm of events.
constexpr DWORD kNotifyFilter = FILE_NOTIFY_CHANGE_FILE_NAME |
                                FILE_NOTIFY_CHANGE_DIR_NAME |
                                FILE_NOTIFY_CHANGE_ATTRIBUTES |
                                FILE_NOTIFY_CHANGE_SIZE |
                                FILE_NOTIFY_CHANGE_LAST_WRITE |
                                FILE_NOTIFY_CHANGE_CREATION;

/// Converts a UTF-16 run of @p length_bytes to UTF-8.
/// The name in FILE_NOTIFY_INFORMATION is not null-terminated, so the length
/// must be carried explicitly.
[[nodiscard]] std::string to_utf8(const wchar_t* data, DWORD length_bytes) {
    const int wide_chars = static_cast<int>(length_bytes / sizeof(wchar_t));
    if (wide_chars <= 0) {
        return {};
    }
    const int needed =
        ::WideCharToMultiByte(CP_UTF8, 0, data, wide_chars, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, data, wide_chars, out.data(), needed, nullptr,
                          nullptr);
    return out;
}

/// Closes a HANDLE on scope exit. INVALID_HANDLE_VALUE and nullptr are both
/// treated as "nothing to close", since the two APIs disagree about which
/// they return on failure.
class HandleGuard {
  public:
    explicit HandleGuard(HANDLE handle = nullptr) noexcept : handle_(handle) {}
    ~HandleGuard() { reset(); }

    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
        handle_ = handle;
    }

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

  private:
    HANDLE handle_;
};

/// ReadDirectoryChangesW backend.
///
/// One recursive watch on the root, drained by a dedicated thread using
/// overlapped I/O. The thread waits on two objects at once: completion of the
/// read, and a manual-reset stop event, so stop() does not have to wait for
/// the next filesystem change to be noticed.
class WindowsFileWatcher final : public FileWatcher {
  public:
    explicit WindowsFileWatcher(std::filesystem::path root) : root_(std::move(root)) {}

    ~WindowsFileWatcher() override { stop(); }

    Expected<void, WatchError> start(EventCallback callback) override {
        if (running_.load(std::memory_order_acquire)) {
            return Unexpected<WatchError>{WatchError::AlreadyRunning};
        }

        std::error_code ec;
        if (!std::filesystem::exists(root_, ec) || ec) {
            return Unexpected<WatchError>{WatchError::RootMissing};
        }
        if (!std::filesystem::is_directory(root_, ec) || ec) {
            return Unexpected<WatchError>{WatchError::RootNotDirectory};
        }

        // FILE_LIST_DIRECTORY is the access right ReadDirectoryChangesW needs.
        // BACKUP_SEMANTICS is required for a directory handle; OVERLAPPED lets
        // the read be cancelled without waiting for a change to arrive.
        HANDLE directory = ::CreateFileW(
            root_.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);

        if (directory == INVALID_HANDLE_VALUE) {
            return Unexpected<WatchError>{::GetLastError() == ERROR_ACCESS_DENIED
                                              ? WatchError::AccessDenied
                                              : WatchError::PlatformFailure};
        }
        directory_.reset(directory);

        // Manual reset: once stop is signalled it stays signalled, so the
        // thread cannot miss it between wait calls.
        HANDLE stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_event == nullptr) {
            directory_.reset();
            return Unexpected<WatchError>{WatchError::PlatformFailure};
        }
        stop_event_.reset(stop_event);

        HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (io_event == nullptr) {
            stop_event_.reset();
            directory_.reset();
            return Unexpected<WatchError>{WatchError::PlatformFailure};
        }
        io_event_.reset(io_event);

        callback_ = std::move(callback);
        running_.store(true, std::memory_order_release);

        // Without this handshake, start() could return before the thread had
        // issued its first ReadDirectoryChangesW, and any change made in that
        // window would be missed. Callers are entitled to assume that once
        // start() returns, the directory is actually being watched.
        // shared_ptr rather than a reference to a local: the thread outlives
        // start(), and although the announced-once guard means it never
        // touches the promise again, shared ownership makes that safe by
        // construction instead of by argument.
        auto ready = std::make_shared<std::promise<bool>>();
        std::future<bool> ready_future = ready->get_future();
        thread_ = std::thread([this, ready] { run(ready); });
        if (!ready_future.get()) {
            running_.store(false, std::memory_order_release);
            if (thread_.joinable()) {
                thread_.join();
            }
            io_event_.reset();
            stop_event_.reset();
            directory_.reset();
            callback_ = nullptr;
            return Unexpected<WatchError>{WatchError::PlatformFailure};
        }
        return {};
    }

    void stop() override {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            // Still join: start() may have failed after spawning, and a second
            // stop() must remain safe.
            if (thread_.joinable()) {
                thread_.join();
            }
            return;
        }
        if (stop_event_.valid()) {
            ::SetEvent(stop_event_.get());
        }
        if (thread_.joinable()) {
            thread_.join();  // no callback can run after this returns
        }
        io_event_.reset();
        stop_event_.reset();
        directory_.reset();
        callback_ = nullptr;
    }

    [[nodiscard]] bool running() const noexcept override {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] const std::filesystem::path& root() const noexcept override {
        return root_;
    }

  private:
    /// Drains notifications until stop is signalled.
    ///
    /// @param ready satisfied once the first read is issued, or with false if
    ///              it could not be. start() blocks on it.
    void run(const std::shared_ptr<std::promise<bool>>& ready) {
        bool announced = false;
        const auto announce = [&ready, &announced](bool ok) {
            if (!announced) {
                announced = true;
                ready->set_value(ok);
            }
        };
        // DWORD-aligned, as ReadDirectoryChangesW requires. A vector of
        // DWORD gives that alignment without a custom allocator.
        std::vector<DWORD> buffer(kBufferBytes / sizeof(DWORD));

        while (running_.load(std::memory_order_acquire)) {
            OVERLAPPED overlapped{};
            overlapped.hEvent = io_event_.get();
            ::ResetEvent(io_event_.get());

            DWORD returned = 0;
            const BOOL issued = ::ReadDirectoryChangesW(
                directory_.get(), buffer.data(), kBufferBytes, TRUE /* subtree */,
                kNotifyFilter, &returned, &overlapped, nullptr);

            if (issued == FALSE) {
                // The buffer overflowed before the read was even issued.
                if (::GetLastError() == ERROR_NOTIFY_ENUM_DIR) {
                    announce(true);
                    emit(FileEvent::overflow());
                    continue;
                }
                announce(false);
                break;
            }
            announce(true);

            const HANDLE waits[] = {io_event_.get(), stop_event_.get()};
            const DWORD which =
                ::WaitForMultipleObjects(2, waits, FALSE /* any */, INFINITE);

            if (which != WAIT_OBJECT_0) {
                // Stop signalled, or the wait failed. Cancel the outstanding
                // read and wait for the kernel to finish with the buffer --
                // returning before that would free memory the kernel still
                // owns.
                ::CancelIoEx(directory_.get(), &overlapped);
                DWORD discarded = 0;
                ::GetOverlappedResult(directory_.get(), &overlapped, &discarded, TRUE);
                break;
            }

            DWORD bytes = 0;
            if (::GetOverlappedResult(directory_.get(), &overlapped, &bytes, FALSE) ==
                FALSE) {
                if (::GetLastError() == ERROR_NOTIFY_ENUM_DIR) {
                    emit(FileEvent::overflow());
                    continue;
                }
                break;
            }

            // Zero bytes with a successful read is the kernel's other way of
            // reporting overflow: the changes happened but did not fit.
            if (bytes == 0) {
                emit(FileEvent::overflow());
                continue;
            }

            process(buffer.data(), bytes);
        }
        announce(false);  // no-op if start() was already released
    }

    /// Walks the FILE_NOTIFY_INFORMATION chain and emits events.
    void process(const DWORD* raw, DWORD bytes) {
        const auto* base = reinterpret_cast<const std::byte*>(raw);
        DWORD offset = 0;

        // A rename arrives as OLD_NAME immediately followed by NEW_NAME.
        // The pair can straddle two buffers, so the pending half is a member
        // rather than a local.
        while (offset < bytes) {
            const auto* info =
                reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + offset);

            const std::string name = to_utf8(info->FileName, info->FileNameLength);
            auto path = models::RelativePath::make(name);

            switch (info->Action) {
                case FILE_ACTION_ADDED:
                    flush_pending_rename_as_delete();
                    emit_with_path(EventKind::Created, std::move(path));
                    break;
                case FILE_ACTION_REMOVED:
                    flush_pending_rename_as_delete();
                    emit_with_path(EventKind::Deleted, std::move(path));
                    break;
                case FILE_ACTION_MODIFIED:
                    flush_pending_rename_as_delete();
                    emit_with_path(EventKind::Modified, std::move(path));
                    break;
                case FILE_ACTION_RENAMED_OLD_NAME:
                    flush_pending_rename_as_delete();
                    pending_rename_ = path.has_value()
                                          ? std::optional<models::RelativePath>{*path}
                                          : std::nullopt;
                    has_pending_rename_ = true;
                    break;
                case FILE_ACTION_RENAMED_NEW_NAME: {
                    FileEvent event;
                    event.observed_at = std::chrono::steady_clock::now();
                    if (has_pending_rename_ && pending_rename_.has_value() &&
                        path.has_value()) {
                        event.kind = EventKind::Renamed;
                        event.old_path = std::move(pending_rename_);
                        event.path = *path;
                    } else {
                        // A move into the root has no OLD_NAME half. Reporting
                        // a Renamed with a missing source would break the
                        // contract, so it becomes a Created.
                        event.kind = EventKind::Created;
                        if (path.has_value()) {
                            event.path = *path;
                        }
                    }
                    has_pending_rename_ = false;
                    pending_rename_.reset();
                    if (event.path.has_value()) {
                        emit(event);
                    }
                    break;
                }
                default:
                    break;
            }

            if (info->NextEntryOffset == 0) {
                break;
            }
            offset += info->NextEntryOffset;
        }
    }

    /// A rename whose NEW_NAME never arrived means the entry left the root.
    void flush_pending_rename_as_delete() {
        if (!has_pending_rename_) {
            return;
        }
        if (pending_rename_.has_value()) {
            FileEvent event;
            event.kind = EventKind::Deleted;
            event.path = std::move(pending_rename_);
            event.observed_at = std::chrono::steady_clock::now();
            emit(event);
        }
        has_pending_rename_ = false;
        pending_rename_.reset();
    }

    void emit_with_path(EventKind kind,
                        Expected<models::RelativePath, models::PathError> path) {
        // A path the validator rejects cannot be synchronized, so there is
        // nothing useful to report about it (ADR-005). The periodic rescan
        // records it as an issue, which is where it belongs.
        if (!path.has_value()) {
            return;
        }
        FileEvent event;
        event.kind = kind;
        event.path = std::move(*path);
        event.observed_at = std::chrono::steady_clock::now();
        emit(event);
    }

    void emit(const FileEvent& event) {
        if (callback_) {
            callback_(event);
        }
    }

    std::filesystem::path root_;
    EventCallback callback_;
    HandleGuard directory_;
    HandleGuard stop_event_;
    HandleGuard io_event_;
    std::thread thread_;
    std::atomic<bool> running_{false};

    // Touched only by the watcher thread.
    std::optional<models::RelativePath> pending_rename_;
    bool has_pending_rename_{false};
};

}  // namespace

bool file_watcher_supported() noexcept { return true; }

Expected<std::unique_ptr<FileWatcher>, WatchError> make_file_watcher(
    const std::filesystem::path& root) {
    return std::unique_ptr<FileWatcher>{new WindowsFileWatcher{root}};
}

#else

bool file_watcher_supported() noexcept { return false; }

Expected<std::unique_ptr<FileWatcher>, WatchError> make_file_watcher(
    const std::filesystem::path&) {
    // inotify and FSEvents backends are planned (spec section 11.2).
    return Unexpected<WatchError>{WatchError::Unsupported};
}

#endif

}  // namespace syncbox::watcher
