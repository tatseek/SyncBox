#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include <CLI/CLI.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/routes/meta_routes.hpp"
#include "syncbox/utilities/version.hpp"

namespace {

/// Set from the signal handler, so it may only be a lock-free flag: anything
/// else (a mutex, a log call, a condition variable) is undefined behaviour
/// there. The waiting thread polls it.
std::atomic_flag g_shutdown_requested = ATOMIC_FLAG_INIT;

extern "C" void handle_signal(int) { g_shutdown_requested.test_and_set(); }

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"SyncBox synchronization server"};
    app.set_version_flag("-V,--version", std::string{syncbox::version::semantic()});

    syncbox::http::ServerConfig config;
    std::string log_level{"info"};
    bool print_routes{false};

    app.add_option("-p,--port", config.port, "HTTP listen port (0 picks a free one)")
        ->capture_default_str();
    app.add_option("-b,--bind", config.bind_address,
                   "Address to bind; loopback by default, widen deliberately")
        ->capture_default_str();
    app.add_option("-t,--threads", config.threads, "Worker threads (0 = hardware concurrency)")
        ->capture_default_str();
    app.add_option("--max-body", config.max_body_bytes, "Maximum request body in bytes")
        ->capture_default_str();
    app.add_option("--log-level", log_level, "trace, debug, info, warn, error, critical")
        ->capture_default_str();
    app.add_flag("--routes", print_routes, "Print the route table at startup");

    CLI11_PARSE(app, argc, argv);

    // Logs go to stderr so stdout stays free for machine-readable output,
    // matching the client.
    spdlog::set_default_logger(spdlog::stderr_color_mt("syncbox-server"));
    spdlog::set_level(spdlog::level::from_str(log_level));
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");

    auto router = std::make_shared<syncbox::http::Router>();
    try {
        syncbox::routes::register_meta_routes(*router);
    } catch (const std::exception& e) {
        spdlog::critical("route table is invalid: {}", e.what());
        return 2;
    }

    if (print_routes) {
        for (const auto& route : router->routes()) spdlog::info("route: {}", route);
    }

    spdlog::info("{} starting", syncbox::version::banner());

    syncbox::http::HttpServer server{config, router};
    if (auto started = server.start(); !started) {
        spdlog::critical("failed to start: {}", started.error());
        return 1;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    spdlog::info("ready on http://{}:{} -- press Ctrl+C to stop", config.bind_address,
                 server.local_port());

    while (!g_shutdown_requested.test()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    spdlog::info("shutdown requested");
    server.stop();
    return 0;
}
