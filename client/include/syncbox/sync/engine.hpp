#pragma once

/// @file
/// The client synchronization engine (spec 13, 17).
///
/// One pass of the engine is:
///
///   1. **Pull**  -- read the change feed from the device's cursor, and for
///      each event bring the local tree into line: download a new version,
///      move a renamed file, remove a deleted one. Acknowledge only what was
///      actually applied.
///   2. **Scan**  -- walk the sync root and reconcile it against what the
///      store believes, producing local creates, modifications, renames and
///      deletions.
///   3. **Push**  -- queue those as durable operations, then drain the queue.
///
/// Pull runs before push so that a local change is always decided against
/// the newest remote state the client can see; the reverse order would turn
/// every ordinary edit into a stale-base conflict.
///
/// The engine is single-threaded. Section 17.4 asks for serialized state
/// transitions per sync root, and a single thread is the cheapest way to
/// have that be true rather than hoped for.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/net/http_client.hpp"
#include "syncbox/state/local_store.hpp"
#include "syncbox/transfer/downloader.hpp"
#include "syncbox/transfer/uploader.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::sync {

enum class EngineFailure : std::uint8_t {
    Configuration,  ///< The root or the store is unusable.
    Unauthorized,   ///< The token was rejected; retrying will not help.
    Transport,      ///< The server could not be reached.
    Protocol,       ///< The server answered, but not as the protocol says.
    LocalIo,        ///< The local tree could not be read or written.
    StateStore,     ///< The local database refused a write.
};

[[nodiscard]] std::string_view to_string(EngineFailure failure) noexcept;

struct EngineError {
    EngineFailure kind{EngineFailure::Transport};
    std::string message;
};

/// What one pass did. Reported rather than only logged so that tests and a
/// future dashboard can assert on it (spec 19.1).
struct PassStats {
    std::uint64_t events_received{0};
    std::uint64_t downloaded{0};
    std::uint64_t locally_renamed{0};
    std::uint64_t locally_removed{0};
    std::uint64_t remote_skipped{0};  ///< Already matched what is on disk.

    std::uint64_t local_changes{0};
    std::uint64_t queued{0};
    std::uint64_t uploaded{0};
    std::uint64_t remote_deleted{0};
    std::uint64_t remote_renamed{0};
    std::uint64_t conflicts{0};  ///< Preserved as a copy rather than lost.
    std::uint64_t failed{0};

    std::int64_t cursor_before{0};
    std::int64_t cursor_after{0};

    [[nodiscard]] bool idle() const noexcept {
        return events_received == 0 && local_changes == 0 && queued == 0;
    }
};

struct EngineConfig {
    std::filesystem::path root;   ///< The local directory being synchronized.
    std::string sync_root_id;     ///< Its id on the server.
    std::string access_token;     ///< Held in memory only (spec 14.3).

    /// A label for conflict copies made on this device's behalf. The server
    /// uses the registered device name; this is only a fallback.
    std::string device_label;

    /// How many change events to ask for at once.
    int page_size{100};

    /// An operation that has failed this many times stops being retried and
    /// is parked as `failed`, so one poisoned file cannot block the queue
    /// forever (spec 17.2).
    std::int64_t max_attempts{5};

    /// Keep a local edit when it collides with a remote one, instead of
    /// letting the upload fail. Off means the operation is parked and the
    /// user decides (spec 13.4).
    bool preserve_conflicts{true};

    /// Pause between passes in run().
    std::chrono::milliseconds poll_interval{std::chrono::seconds{5}};
};

/// Drives one sync root. Construct, then call run_once() or run().
class Engine {
public:
    Engine(EngineConfig config, state::LocalStore& store, net::HttpClient& client);

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// Called after each pass with its stats, for logging or a UI.
    void on_pass(std::function<void(const PassStats&)> callback) {
        on_pass_ = std::move(callback);
    }

    /// Recovers anything a previous run left `in_progress` (spec 17.5) and
    /// records the root in `client_config`. Safe to call more than once.
    [[nodiscard]] Expected<void, EngineError> prepare();

    /// Pull, scan, push. Returns what it did.
    [[nodiscard]] Expected<PassStats, EngineError> run_once();

    /// Repeats run_once() until stop() is called. A transport failure is
    /// logged and retried on the next pass rather than ending the loop:
    /// a client that exits when the network blinks is not a sync client.
    /// Unauthorized does end it, because waiting cannot fix it.
    [[nodiscard]] Expected<void, EngineError> run();

    /// Asks run() to finish the pass it is in and return. Callable from
    /// another thread or a signal handler.
    void stop() noexcept { stopping_.store(true, std::memory_order_relaxed); }

    [[nodiscard]] bool stopping() const noexcept {
        return stopping_.load(std::memory_order_relaxed);
    }

private:
    struct RemoteEvent {
        std::int64_t seq{0};
        std::string type;
        std::string file_id;
        std::string path;
        std::string old_path;
        std::string version_id;
        std::string content_hash;
        std::uint64_t size_bytes{0};
        std::int64_t path_generation{0};
        std::string device_id;
    };

    [[nodiscard]] Expected<PassStats, EngineError> pull(PassStats& stats);
    [[nodiscard]] Expected<void, EngineError> apply(const RemoteEvent& event, PassStats& stats);
    [[nodiscard]] Expected<void, EngineError> scan_and_queue(PassStats& stats);
    [[nodiscard]] Expected<void, EngineError> drain(PassStats& stats);
    [[nodiscard]] Expected<void, EngineError> run_operation(const state::Operation& operation,
                                                            PassStats& stats);

    [[nodiscard]] std::filesystem::path absolute_path(std::string_view relative) const;
    [[nodiscard]] syncbox::HeaderMap authorized() const;

    EngineConfig config_;
    state::LocalStore& store_;
    net::HttpClient& client_;
    transfer::Uploader uploader_;
    transfer::Downloader downloader_;
    std::function<void(const PassStats&)> on_pass_;
    std::atomic<bool> stopping_{false};
};

}  // namespace syncbox::sync
