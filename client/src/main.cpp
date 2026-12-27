#include <CLI/CLI.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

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
#include "syncbox/utilities/version.hpp"
#include "syncbox/watcher/file_watcher.hpp"

namespace {

namespace sbfs = syncbox::filesystem;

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

/// Set from the console control handler to unblock the watch loop.
std::atomic<bool> g_interrupted{false};
std::mutex g_wake_mutex;
std::condition_variable g_wake;

void request_stop() {
    g_interrupted.store(true, std::memory_order_release);
    g_wake.notify_all();
}

int run_watch(const std::string& root, bool quiet) {
    auto created = syncbox::watcher::make_file_watcher(root);
    if (!created.has_value()) {
        spdlog::error("Cannot watch {}: {}", root,
                      syncbox::watcher::describe(created.error()));
        return 2;
    }
    auto watcher = std::move(*created);

    std::atomic<std::uint64_t> seen{0};
    std::atomic<std::uint64_t> overflows{0};

    const auto started = watcher->start([&](const syncbox::watcher::FileEvent& event) {
        // Runs on the watcher thread, so it must stay cheap: anything
        // expensive here causes the overflow it would be told about. A real
        // sync engine hands off to a queue; printing is enough for now.
        seen.fetch_add(1, std::memory_order_relaxed);
        if (event.kind == syncbox::watcher::EventKind::Overflow) {
            overflows.fetch_add(1, std::memory_order_relaxed);
            spdlog::warn("{} -- rescan required", syncbox::watcher::describe(event));
            return;
        }
        if (!quiet) {
            spdlog::info("{}", syncbox::watcher::describe(event));
        }
    });

    if (!started.has_value()) {
        spdlog::error("Cannot watch {}: {}", root,
                      syncbox::watcher::describe(started.error()));
        return 2;
    }

    spdlog::info("Watching {} -- press Ctrl+C to stop", root);

    {
        std::unique_lock lock{g_wake_mutex};
        g_wake.wait(lock, [] { return g_interrupted.load(std::memory_order_acquire); });
    }

    watcher->stop();
    spdlog::info("Stopped. {} events observed, {} overflows.",
                 seen.load(std::memory_order_relaxed),
                 overflows.load(std::memory_order_relaxed));
    return 0;
}

}  // namespace

extern "C" void handle_signal(int) { request_stop(); }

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

    CLI11_PARSE(app, argc, argv);

    if (*watch) {
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
        return run_watch(watch_root, watch_quiet);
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
        "'syncbox-client watch <directory>', or --help.");
    return 0;
}
