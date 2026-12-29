#include <CLI/CLI.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>

#include "syncbox/filesystem/scan_json.hpp"
#include "syncbox/filesystem/scanner.hpp"
#include "syncbox/net/http_client.hpp"
#include "syncbox/sync/reconciler.hpp"
#include "syncbox/transfer/downloader.hpp"
#include "syncbox/state/local_store.hpp"
#include "syncbox/sync/engine.hpp"
#include "syncbox/transfer/uploader.hpp"
#include "syncbox/utilities/version.hpp"
#include "syncbox/watcher/event_debouncer.hpp"
#include "syncbox/watcher/file_watcher.hpp"

namespace {

namespace sbfs = syncbox::filesystem;

/// Reads an environment variable, returning an empty string when unset.
[[nodiscard]] std::string env_or_empty(const char* name) {
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&buffer, &size, name) != 0 || buffer == nullptr) return {};
    std::string value{buffer};
    std::free(buffer);
    return value;
#else
    const char* value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string{value};
#endif
}

/// Renders a byte count for humans. Scan summaries are read by people; the
/// JSON output carries the exact value for machines.
[[nodiscard]] std::string human_bytes(std::uint64_t bytes) {
    constexpr const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    auto value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(kUnits)) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), (unit == 0 ? "%.0f %s" : "%.1f %s"),
                  value, kUnits[unit]);
    return buffer;
}

int run_scan(const std::string& root, const std::string& output_path,
             bool no_hashes, bool no_identities, std::size_t block_size,
             bool quiet) {
    sbfs::ScanOptions options;
    options.compute_hashes = !no_hashes;
    options.read_identities = !no_identities;
    options.hash_block_size = block_size;

    if (!quiet) {
        spdlog::info("Scanning {}{}", root, no_hashes ? " (metadata only)" : "");
    }

    const sbfs::ScanResult result = sbfs::scan_directory(root, options);

    // A root that could not be opened at all yields no entries and one issue.
    const bool root_unusable = result.entries.empty() && result.issues.size() == 1 &&
                               result.stats.files == 0 &&
                               result.stats.directories == 0;

    const nlohmann::ordered_json document = sbfs::to_json(result);

    if (output_path.empty()) {
        std::cout << document.dump(2) << '\n';
    } else {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            spdlog::error("Could not open output file: {}", output_path);
            return 2;
        }
        out << document.dump(2) << '\n';
        if (!out) {
            spdlog::error("Failed while writing: {}", output_path);
            return 2;
        }
        if (!quiet) {
            spdlog::info("Scan written to {}", output_path);
        }
    }

    if (!quiet) {
        spdlog::info("{} files, {} directories, {} in {} ms", result.stats.files,
                     result.stats.directories, human_bytes(result.stats.total_bytes),
                     result.stats.duration.count());
        if (options.compute_hashes) {
            spdlog::info("hashed {} files ({})", result.stats.hashed_files,
                         human_bytes(result.stats.bytes_hashed));
        }
        for (const sbfs::ScanIssue& issue : result.issues) {
            spdlog::warn("{}: {}", issue.path, issue.reason);
        }
    }

    if (root_unusable) {
        return 2;
    }
    // Issues are reported but do not fail the scan: a locked file is a normal
    // condition, not a scan failure. Exit 1 signals "completed with issues"
    // so a script can distinguish it from a wholly clean run.
    return result.issues.empty() ? 0 : 1;
}

/// Loads a side of a diff: either a saved scan, or a directory to scan now.
[[nodiscard]] syncbox::Expected<sbfs::ScanResult, std::string> load_side(
    const std::string& target, bool compute_hashes) {
    std::error_code ec;
    if (std::filesystem::is_directory(target, ec) && !ec) {
        sbfs::ScanOptions options;
        options.compute_hashes = compute_hashes;
        return sbfs::scan_directory(target, options);
    }
    return sbfs::read_scan_file(target);
}

int run_diff(const std::string& before_target, const std::string& after_target,
             bool as_json, bool no_hashes, bool no_renames) {
    auto before = load_side(before_target, !no_hashes);
    if (!before.has_value()) {
        spdlog::error("{}", before.error());
        return 2;
    }
    auto after = load_side(after_target, !no_hashes);
    if (!after.has_value()) {
        spdlog::error("{}", after.error());
        return 2;
    }

    syncbox::sync::ReconcileOptions options;
    options.detect_renames = !no_renames;
    options.compare_hashes = !no_hashes;

    const syncbox::sync::ChangeSet changes =
        syncbox::sync::reconcile(*before, *after, options);

    if (as_json) {
        nlohmann::ordered_json items = nlohmann::ordered_json::array();
        for (const auto& change : changes.changes) {
            nlohmann::ordered_json item{
                {"type", syncbox::sync::to_string(change.type)},
                {"path", change.entry.path.display()},
                {"reason", change.reason}};
            if (change.old_path.has_value()) {
                item["old_path"] = change.old_path->display();
            }
            if (change.entry.type == sbfs::EntryType::File &&
                change.entry.content_hash.has_value()) {
                item["content_hash"] = *change.entry.content_hash;
                item["size_bytes"] = change.entry.size_bytes;
            }
            items.push_back(std::move(item));
        }
        const nlohmann::ordered_json document{
            {"stats",
             {{"unchanged", changes.stats.unchanged},
              {"created", changes.stats.created},
              {"modified", changes.stats.modified},
              {"deleted", changes.stats.deleted},
              {"renamed", changes.stats.renamed},
              {"type_changed", changes.stats.type_changed},
              {"indeterminate", changes.stats.indeterminate}}},
            {"changes", std::move(items)}};
        std::cout << document.dump(2) << '\n';
    } else {
        for (const auto& change : changes.changes) {
            if (change.old_path.has_value()) {
                spdlog::info("{:<12} {} -> {}", syncbox::sync::to_string(change.type),
                             change.old_path->display(), change.entry.path.display());
            } else {
                spdlog::info("{:<12} {}", syncbox::sync::to_string(change.type),
                             change.entry.path.display());
            }
        }
        spdlog::info("{} unchanged, {} changed ({} created, {} modified, {} deleted, "
                     "{} renamed, {} type changed)",
                     changes.stats.unchanged, changes.stats.total_changes(),
                     changes.stats.created, changes.stats.modified,
                     changes.stats.deleted, changes.stats.renamed,
                     changes.stats.type_changed);
        if (changes.stats.indeterminate > 0) {
            spdlog::warn("{} entries could not be compared and were assumed modified",
                         changes.stats.indeterminate);
        }
    }

    // 0 means identical, 1 means differences found -- the convention diff
    // tools use, so this composes in a script.
    return changes.empty() ? 0 : 1;
}

/// Set from the console control handler to unblock the watch loop.
std::atomic<bool> g_interrupted{false};
std::mutex g_wake_mutex;
std::condition_variable g_wake;

void request_stop() {
    g_interrupted.store(true, std::memory_order_release);
    g_wake.notify_all();
}

int run_watch(const std::string& root, bool quiet, bool raw,
              std::chrono::milliseconds quiet_period) {
    auto created = syncbox::watcher::make_file_watcher(root);
    if (!created.has_value()) {
        spdlog::error("Cannot watch {}: {}", root,
                      syncbox::watcher::describe(created.error()));
        return 2;
    }
    auto watcher = std::move(*created);

    std::atomic<std::uint64_t> raw_events{0};
    std::atomic<std::uint64_t> emitted{0};
    std::atomic<std::uint64_t> overflows{0};

    syncbox::watcher::DebounceOptions debounce_options;
    debounce_options.quiet_period = quiet_period;
    debounce_options.max_delay = std::max(quiet_period * 6,
                                          std::chrono::milliseconds{2000});
    syncbox::watcher::EventDebouncer debouncer{debounce_options};

    const auto report = [&](const syncbox::watcher::FileEvent& event) {
        emitted.fetch_add(1, std::memory_order_relaxed);
        if (event.kind == syncbox::watcher::EventKind::Overflow) {
            overflows.fetch_add(1, std::memory_order_relaxed);
            spdlog::warn("{} -- rescan required", syncbox::watcher::describe(event));
        } else if (!quiet) {
            spdlog::info("{}", syncbox::watcher::describe(event));
        }
    };

    const auto started = watcher->start([&](const syncbox::watcher::FileEvent& event) {
        // Runs on the watcher thread, so it must stay cheap: anything
        // expensive here causes the overflow it would be told about.
        raw_events.fetch_add(1, std::memory_order_relaxed);
        if (raw) {
            report(event);
            return;
        }
        for (const auto& ready :
             debouncer.offer(event, std::chrono::steady_clock::now())) {
            report(ready);
        }
        g_wake.notify_all();
    });

    if (!started.has_value()) {
        spdlog::error("Cannot watch {}: {}", root,
                      syncbox::watcher::describe(started.error()));
        return 2;
    }

    spdlog::info("Watching {}{} -- press Ctrl+C to stop", root,
                 raw ? " (raw, no debouncing)" : "");

    while (!g_interrupted.load(std::memory_order_acquire)) {
        {
            std::unique_lock lock{g_wake_mutex};
            if (const auto deadline = debouncer.next_deadline()) {
                // Sleep exactly until the earliest pending event matures,
                // rather than waking on a fixed tick and finding nothing.
                //
                // No predicate here on purpose: this wait must return when
                // the deadline passes, not only when a flag flips. A spurious
                // wake just causes one harmless extra poll.
                g_wake.wait_until(lock, *deadline);
            } else {
                // Nothing pending, so wait for work to arrive or for
                // shutdown. The predicate must include pending work --
                // without it, the watcher thread's notify_all() wakes this
                // thread, the predicate is still false, and it sleeps again
                // without ever polling.
                g_wake.wait(lock, [&] {
                    return g_interrupted.load(std::memory_order_acquire) ||
                           debouncer.pending() > 0;
                });
            }
        }

        for (const auto& ready : debouncer.poll(std::chrono::steady_clock::now())) {
            report(ready);
        }
    }

    watcher->stop();
    // Anything still held back is work the engine would otherwise lose
    // (spec section 17.5).
    for (const auto& ready : debouncer.drain()) {
        report(ready);
    }

    const auto in = raw_events.load(std::memory_order_relaxed);
    const auto out = emitted.load(std::memory_order_relaxed);
    spdlog::info("Stopped. {} raw events -> {} reported, {} overflows.", in, out,
                 overflows.load(std::memory_order_relaxed));
    if (!raw && in > 0) {
        spdlog::info("Debouncing removed {} of {} events ({:.0f}%).", in - out, in,
                     100.0 * static_cast<double>(in - out) / static_cast<double>(in));
    }
    return 0;
}

/// Checks that a SyncBox server is reachable and reports what it is.
///
/// This is the client's transport exercised end to end: connection, timeout,
/// retry and JSON decoding, with nothing else in the way. It is the first
/// thing to run when sync is not working.
int run_ping(const std::string& host, std::uint16_t port, int attempts, bool as_json) {
    syncbox::net::ClientConfig config;
    config.host = host;
    config.port = port;
    config.retry.max_attempts = std::max(1, attempts);
    config.user_agent = "SyncBox/" + std::string{syncbox::version::semantic()};

    syncbox::net::HttpClient client{config};

    const auto started = std::chrono::steady_clock::now();
    const auto result = client.get("/api/v1/meta/version");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    if (!result) {
        spdlog::error("cannot reach {}:{} ({}): {}", host, port,
                      syncbox::net::to_string(result.error().kind), result.error().message);
        if (as_json) {
            std::cout << nlohmann::json{{"reachable", false},
                                        {"error", syncbox::net::to_string(result.error().kind)},
                                        {"attempts", result.error().attempts}}
                             .dump(2)
                      << '\n';
        }
        return 2;
    }

    if (!result->ok()) {
        spdlog::error("{}:{} answered {} -- reachable but not healthy", host, port,
                      result->status);
        if (as_json) {
            std::cout << nlohmann::json{{"reachable", true}, {"status", result->status}}.dump(2)
                      << '\n';
        }
        return 1;
    }

    const auto body = result->json();
    if (as_json) {
        std::cout << nlohmann::json{{"reachable", true},
                                    {"status", result->status},
                                    {"attempts", result->attempts},
                                    {"latency_ms", elapsed.count()},
                                    {"server", body ? *body : nlohmann::json{}}}
                         .dump(2)
                  << '\n';
    } else {
        spdlog::info("{}:{} is up -- {} {} ({}), {} ms, {} attempt(s)", host, port,
                     body ? body->value("name", "unknown") : "unknown",
                     body ? body->value("version", "?") : "?",
                     body ? body->value("platform", "?") : "?", elapsed.count(),
                     result->attempts);
    }
    return 0;
}

/// Builds a client configured for transfers.
///
/// The request timeout is raised well above the default: one chunk of a
/// slow link legitimately takes longer than a metadata call, and timing it
/// out would turn a slow upload into a failing one.
[[nodiscard]] syncbox::net::ClientConfig transfer_client_config(const std::string& host,
                                                                 std::uint16_t port) {
    syncbox::net::ClientConfig config;
    config.host = host;
    config.port = port;
    config.request_timeout = std::chrono::minutes{5};
    config.user_agent = "SyncBox/" + std::string{syncbox::version::semantic()};
    return config;
}

int run_upload(const std::string& host, std::uint16_t port, const std::string& token,
               const std::string& sync_root_id, const std::string& local_path,
               const std::string& relative_path, const std::string& base_version,
               bool as_json, bool quiet) {
    if (token.empty()) {
        spdlog::error(
            "no access token: pass --token or set SYNCBOX_ACCESS_TOKEN (get one from "
            "POST /api/v1/auth/login)");
        return 2;
    }

    syncbox::net::HttpClient client{transfer_client_config(host, port)};
    syncbox::transfer::Uploader uploader{client, token};

    if (!quiet && !as_json) {
        uploader.on_progress([](int done, int total, std::uint64_t bytes) {
            if (total > 0) {
                spdlog::info("chunk {}/{} ({} sent)", done, total, human_bytes(bytes));
            }
        });
    }

    syncbox::transfer::UploadRequest request;
    request.sync_root_id = sync_root_id;
    request.local_path = local_path;
    // Default the remote name to the local filename, which is what someone
    // uploading a single file almost always means.
    request.relative_path = relative_path.empty()
                                ? std::filesystem::path{local_path}.filename().string()
                                : relative_path;
    if (!base_version.empty()) request.base_version_id = base_version;

    const auto started = std::chrono::steady_clock::now();
    auto result = uploader.upload(request);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    if (!result) {
        spdlog::error("upload failed ({}): {}",
                      syncbox::transfer::to_string(result.error().kind),
                      result.error().message);
        if (as_json) {
            std::cout << nlohmann::json{
                             {"ok", false},
                             {"error", syncbox::transfer::to_string(result.error().kind)},
                             {"message", result.error().message},
                             {"status", result.error().status}}
                             .dump(2)
                      << '\n';
        }
        // 1 for a refusal the user can act on, 2 for anything else.
        return result.error().kind == syncbox::transfer::UploadFailure::Conflict ? 1 : 2;
    }

    if (as_json) {
        std::cout << nlohmann::json{{"ok", true},
                                    {"upload_session_id", result->session_id},
                                    {"version_id", result->version_id},
                                    {"file_id", result->file_id},
                                    {"content_hash", result->content_hash},
                                    {"size_bytes", result->size_bytes},
                                    {"chunks_sent", result->chunks_sent},
                                    {"chunk_count", result->chunk_count},
                                    {"deduplicated", result->deduplicated},
                                    {"elapsed_ms", elapsed.count()}}
                         .dump(2)
                  << '\n';
    } else {
        spdlog::info("uploaded {} as version {} ({}, {} of {} chunk(s), {} ms){}",
                     request.relative_path, result->version_id,
                     human_bytes(result->size_bytes), result->chunks_sent,
                     result->chunk_count, elapsed.count(),
                     result->deduplicated ? " -- content was already stored" : "");
    }
    return 0;
}

int run_download(const std::string& host, std::uint16_t port, const std::string& token,
                 const std::string& version_id, const std::string& destination,
                 const std::string& expected_hash, bool as_json) {
    if (token.empty()) {
        spdlog::error("no access token: pass --token or set SYNCBOX_ACCESS_TOKEN");
        return 2;
    }

    syncbox::net::HttpClient client{transfer_client_config(host, port)};
    syncbox::transfer::Downloader downloader{client, token};

    syncbox::transfer::DownloadRequest request;
    request.version_id = version_id;
    request.destination = destination;
    if (!expected_hash.empty()) request.expected_hash = expected_hash;

    const auto started = std::chrono::steady_clock::now();
    auto result = downloader.download(request);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    if (!result) {
        spdlog::error("download failed ({}): {}",
                      syncbox::transfer::to_string(result.error().kind),
                      result.error().message);
        if (as_json) {
            std::cout << nlohmann::json{
                             {"ok", false},
                             {"error", syncbox::transfer::to_string(result.error().kind)},
                             {"message", result.error().message},
                             {"status", result.error().status}}
                             .dump(2)
                      << '\n';
        }
        return result.error().kind == syncbox::transfer::DownloadFailure::NotFound ? 1 : 2;
    }

    if (as_json) {
        std::cout << nlohmann::json{{"ok", true},
                                    {"version_id", result->version_id},
                                    {"path", result->path.string()},
                                    {"content_hash", result->content_hash},
                                    {"size_bytes", result->size_bytes},
                                    {"replaced_existing", result->replaced_existing},
                                    {"elapsed_ms", elapsed.count()}}
                         .dump(2)
                  << '\n';
    } else {
        spdlog::info("wrote {} ({}, verified, {} ms){}", result->path.string(),
                     human_bytes(result->size_bytes), elapsed.count(),
                     result->replaced_existing ? " -- replaced the existing file" : "");
    }
    return 0;
}

/// The running engine, so the console handler can ask it to stop. Set and
/// cleared on the main thread around the one call that uses it.
std::atomic<syncbox::sync::Engine*> g_engine{nullptr};

}  // namespace

extern "C" void handle_engine_signal(int);

namespace {

/// Where a sync root keeps its state. Inside the root so that moving the
/// directory moves its history with it, and under the name the scanner
/// already ignores so the database never synchronizes itself.
[[nodiscard]] std::filesystem::path state_path(const std::filesystem::path& root) {
    return root / ".syncbox" / "state.db";
}

int run_sync(const std::string& host, std::uint16_t port, const std::string& token,
             const std::string& root, const std::string& sync_root_id,
             const std::string& device_label, bool once, bool keep_conflicts,
             std::chrono::milliseconds interval, bool as_json) {
    if (token.empty()) {
        spdlog::error("no access token: pass --token or set SYNCBOX_ACCESS_TOKEN");
        return 2;
    }

    const std::filesystem::path local_root{root};
    auto store = syncbox::state::LocalStore::open(state_path(local_root));
    if (!store) {
        spdlog::error("cannot open the local state database: {}", store.error().message);
        return 2;
    }

    syncbox::net::HttpClient client{transfer_client_config(host, port)};

    syncbox::sync::EngineConfig config;
    config.root = local_root;
    config.sync_root_id = sync_root_id;
    config.access_token = token;
    config.device_label = device_label;
    config.preserve_conflicts = keep_conflicts;
    config.poll_interval = interval;

    syncbox::sync::Engine engine{config, *store, client};

    if (auto prepared = engine.prepare(); !prepared) {
        spdlog::error("cannot start: {}", prepared.error().message);
        return 2;
    }

    // The engine is on this thread, so the handler only sets a flag; the
    // pass in progress finishes and its state is persisted (spec 17.5).
    g_engine = &engine;
    std::signal(SIGINT, handle_engine_signal);
    std::signal(SIGTERM, handle_engine_signal);

    if (!once) {
        engine.on_pass([](const syncbox::sync::PassStats& stats) {
            if (stats.idle()) return;  // Say nothing when nothing happened.
            spdlog::info("pass: {} event(s), {} downloaded, {} uploaded, {} deleted, "
                         "{} renamed, {} conflict(s), {} failed (cursor {} -> {})",
                         stats.events_received, stats.downloaded, stats.uploaded,
                         stats.remote_deleted, stats.remote_renamed, stats.conflicts,
                         stats.failed, stats.cursor_before, stats.cursor_after);
        });

        auto ran = engine.run();
        g_engine = nullptr;
        if (!ran) {
            spdlog::error("stopped: {}", ran.error().message);
            return 2;
        }
        spdlog::info("stopped cleanly");
        return 0;
    }

    auto pass = engine.run_once();
    g_engine = nullptr;
    if (!pass) {
        if (as_json) {
            std::cout << nlohmann::json{{"ok", false},
                                        {"error", syncbox::sync::to_string(pass.error().kind)},
                                        {"message", pass.error().message}}
                             .dump(2)
                      << '\n';
        } else {
            spdlog::error("sync failed ({}): {}", syncbox::sync::to_string(pass.error().kind),
                          pass.error().message);
        }
        return pass.error().kind == syncbox::sync::EngineFailure::Unauthorized ? 2 : 1;
    }

    if (as_json) {
        std::cout << nlohmann::json{{"ok", true},
                                    {"events_received", pass->events_received},
                                    {"downloaded", pass->downloaded},
                                    {"locally_renamed", pass->locally_renamed},
                                    {"locally_removed", pass->locally_removed},
                                    {"remote_skipped", pass->remote_skipped},
                                    {"local_changes", pass->local_changes},
                                    {"queued", pass->queued},
                                    {"uploaded", pass->uploaded},
                                    {"remote_deleted", pass->remote_deleted},
                                    {"remote_renamed", pass->remote_renamed},
                                    {"conflicts", pass->conflicts},
                                    {"failed", pass->failed},
                                    {"cursor_before", pass->cursor_before},
                                    {"cursor_after", pass->cursor_after}}
                         .dump(2)
                  << '\n';
    } else {
        spdlog::info("{} event(s) in, {} downloaded, {} uploaded, {} deleted, {} renamed, "
                     "{} conflict(s), {} failed",
                     pass->events_received, pass->downloaded, pass->uploaded,
                     pass->remote_deleted, pass->remote_renamed, pass->conflicts,
                     pass->failed);
    }

    // A pass that could not finish every operation is reported as such, so
    // a script can tell "nothing left to do" from "some of it did not go".
    return pass->failed == 0 ? 0 : 1;
}

}  // namespace

extern "C" void handle_signal(int) { request_stop(); }

void handle_engine_signal(int) {
    if (auto* engine = g_engine.load(std::memory_order_acquire)) engine->stop();
}

int main(int argc, char** argv) {
    // Diagnostics go to stderr so stdout carries only the machine-readable
    // result. Without this, `syncbox-client scan dir > out.json` writes log
    // lines into the middle of the JSON document.
    spdlog::set_default_logger(spdlog::stderr_color_mt("syncbox"));

    CLI::App app{"SyncBox synchronization client"};
    app.set_version_flag("-V,--version", std::string{syncbox::version::semantic()});
    app.require_subcommand(0, 1);

    // --- scan ---------------------------------------------------------------
    auto* scan = app.add_subcommand(
        "scan", "Recursively scan a directory and emit a machine-readable result");

    std::string root;
    scan->add_option("root", root, "Directory to scan")
        ->required()
        ->check(CLI::ExistingDirectory);

    std::string output_path;
    scan->add_option("-o,--output", output_path,
                     "Write JSON here instead of standard output");

    bool no_hashes = false;
    scan->add_flag("--no-hashes", no_hashes,
                   "Skip SHA-256 computation (much faster, metadata only)");

    bool no_identities = false;
    scan->add_flag("--no-identities", no_identities,
                   "Skip reading platform file identities");

    std::size_t block_size = 64 * 1024;
    scan->add_option("--block-size", block_size, "Bytes per read while hashing")
        ->capture_default_str();

    bool quiet = false;
    scan->add_flag("-q,--quiet", quiet, "Suppress progress and summary logging");

    // --- watch --------------------------------------------------------------
    auto* watch = app.add_subcommand(
        "watch", "Watch a directory and report filesystem events until interrupted");

    std::string watch_root;
    watch->add_option("root", watch_root, "Directory to watch")
        ->required()
        ->check(CLI::ExistingDirectory);

    bool watch_quiet = false;
    watch->add_flag("-q,--quiet", watch_quiet,
                    "Report only overflows and the final summary");

    bool watch_raw = false;
    watch->add_flag("--raw", watch_raw,
                    "Report every event as the OS delivers it, without debouncing");

    std::uint64_t quiet_ms = 300;
    watch->add_option("--quiet-period", quiet_ms,
                      "Milliseconds of silence before an event is reported")
        ->capture_default_str();

    // --- diff ---------------------------------------------------------------
    auto* diff = app.add_subcommand(
        "diff", "Compare two observations of a tree and report what changed");

    std::string diff_before;
    diff->add_option("before", diff_before,
                     "Baseline: a saved scan JSON file, or a directory to scan")
        ->required();

    std::string diff_after;
    diff->add_option("after", diff_after,
                     "Current state: a saved scan JSON file, or a directory to scan")
        ->required();

    bool diff_json = false;
    diff->add_flag("--json", diff_json, "Emit the change set as JSON on stdout");

    bool diff_no_hashes = false;
    diff->add_flag("--no-hashes", diff_no_hashes,
                   "Compare by size and timestamp only (faster, less reliable)");

    bool diff_no_renames = false;
    diff->add_flag("--no-renames", diff_no_renames,
                   "Report moves as a deletion and a creation");

    // --- ping ---------------------------------------------------------------
    auto* ping = app.add_subcommand("ping", "Check that a SyncBox server is reachable");

    std::string ping_host{"127.0.0.1"};
    ping->add_option("host", ping_host, "Server host")->capture_default_str();

    std::uint16_t ping_port{8080};
    ping->add_option("-p,--port", ping_port, "Server port")->capture_default_str();

    int ping_attempts{3};
    ping->add_option("--attempts", ping_attempts, "Attempts before giving up")
        ->capture_default_str();

    bool ping_json{false};
    ping->add_flag("--json", ping_json, "Emit the result as JSON on stdout");

    // --- upload -------------------------------------------------------------
    const std::string token_from_env = env_or_empty("SYNCBOX_ACCESS_TOKEN");

    auto* upload = app.add_subcommand("upload", "Upload a file to a sync root");

    std::string upload_file;
    upload->add_option("file", upload_file, "Local file to upload")
        ->required()
        ->check(CLI::ExistingFile);

    std::string upload_root_id;
    upload->add_option("-r,--sync-root", upload_root_id, "Sync root id")->required();

    std::string upload_as;
    upload->add_option("--as", upload_as,
                       "Path inside the sync root (defaults to the file's name)");

    std::string upload_base;
    upload->add_option("--base-version", upload_base,
                       "Version this edit replaces; omit when creating the file");

    std::string upload_host{"127.0.0.1"};
    upload->add_option("--host", upload_host, "Server host")->capture_default_str();

    std::uint16_t upload_port{8080};
    upload->add_option("-p,--port", upload_port, "Server port")->capture_default_str();

    std::string upload_token = token_from_env;
    upload->add_option("--token", upload_token,
                       "Bearer access token (default: $SYNCBOX_ACCESS_TOKEN)");

    bool upload_json{false};
    upload->add_flag("--json", upload_json, "Emit the result as JSON on stdout");

    bool upload_quiet{false};
    upload->add_flag("-q,--quiet", upload_quiet, "Suppress per-chunk progress");

    // --- download -------------------------------------------------------------
    auto* download = app.add_subcommand(
        "download", "Download a version, verify it, and put it in place atomically");

    std::string download_version;
    download->add_option("version", download_version, "Version id to download")->required();

    std::string download_to;
    download->add_option("destination", download_to, "Where to write it")->required();

    std::string download_hash;
    download->add_option("--expect-hash", download_hash,
                         "Refuse the file unless it hashes to this");

    std::string download_host{"127.0.0.1"};
    download->add_option("--host", download_host, "Server host")->capture_default_str();

    std::uint16_t download_port{8080};
    download->add_option("-p,--port", download_port, "Server port")->capture_default_str();

    std::string download_token = token_from_env;
    download->add_option("--token", download_token,
                         "Bearer access token (default: $SYNCBOX_ACCESS_TOKEN)");

    bool download_json{false};
    download->add_flag("--json", download_json, "Emit the result as JSON on stdout");

    // --- sync -----------------------------------------------------------------
    auto* sync = app.add_subcommand(
        "sync", "Keep a local directory and a server sync root in step");

    std::string sync_root;
    sync->add_option("directory", sync_root, "The local directory to synchronize")->required();

    std::string sync_root_id;
    sync->add_option("--sync-root-id", sync_root_id, "Its id on the server")->required();

    std::string sync_host{"127.0.0.1"};
    sync->add_option("--host", sync_host, "Server host")->capture_default_str();

    std::uint16_t sync_port{8080};
    sync->add_option("-p,--port", sync_port, "Server port")->capture_default_str();

    std::string sync_token = token_from_env;
    sync->add_option("--token", sync_token,
                     "Bearer access token (default: $SYNCBOX_ACCESS_TOKEN)");

    // The machine's own name is what a person will recognise in a conflict
    // copy's filename; a generic default tells them nothing.
    std::string sync_device = env_or_empty("COMPUTERNAME");
    if (sync_device.empty()) sync_device = env_or_empty("HOSTNAME");
    if (sync_device.empty()) sync_device = "device";
    sync->add_option("--device-label", sync_device,
                     "Name used in conflict copies if the server has none")
        ->capture_default_str();

    bool sync_once{false};
    sync->add_flag("--once", sync_once, "Run a single pass and exit");

    bool sync_fail_on_conflict{false};
    sync->add_flag("--fail-on-conflict", sync_fail_on_conflict,
                   "Park a conflicting change instead of keeping both copies");

    std::uint32_t sync_interval_ms{5000};
    sync->add_option("--interval-ms", sync_interval_ms, "Pause between passes")
        ->capture_default_str();

    bool sync_json{false};
    sync->add_flag("--json", sync_json, "With --once, emit the pass stats as JSON on stdout");

    CLI11_PARSE(app, argc, argv);

    if (*sync) {
        return run_sync(sync_host, sync_port, sync_token, sync_root, sync_root_id, sync_device,
                        sync_once, !sync_fail_on_conflict,
                        std::chrono::milliseconds{sync_interval_ms}, sync_json);
    }

    if (*upload) {
        return run_upload(upload_host, upload_port, upload_token, upload_root_id, upload_file,
                          upload_as, upload_base, upload_json, upload_quiet);
    }

    if (*download) {
        return run_download(download_host, download_port, download_token, download_version,
                            download_to, download_hash, download_json);
    }

    if (*ping) {
        return run_ping(ping_host, ping_port, ping_attempts, ping_json);
    }

    if (*diff) {
        return run_diff(diff_before, diff_after, diff_json, diff_no_hashes,
                        diff_no_renames);
    }

    if (*watch) {
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
        return run_watch(watch_root, watch_quiet, watch_raw,
                         std::chrono::milliseconds{quiet_ms});
    }

    if (*scan) {
        if (quiet) {
            spdlog::set_level(spdlog::level::err);
        }
        return run_scan(root, output_path, no_hashes, no_identities, block_size, quiet);
    }

    spdlog::info("{}", syncbox::version::banner());
    spdlog::info(
        "No command given. Try 'syncbox-client scan <directory>', "
        "'syncbox-client watch <directory>', 'syncbox-client diff <a> <b>', "
        "'syncbox-client ping <host>', 'syncbox-client upload <file> -r <root>', "
        "'syncbox-client download <version> <path>', or --help.");
    return 0;
}
