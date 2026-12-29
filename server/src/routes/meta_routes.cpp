#include "syncbox/routes/meta_routes.hpp"

#include <chrono>
#include <utility>

#include "syncbox/utilities/version.hpp"

namespace syncbox::routes {
namespace {

std::chrono::steady_clock::time_point process_start() {
    static const auto start = std::chrono::steady_clock::now();
    return start;
}

std::int64_t uptime_seconds() {
    const auto elapsed = std::chrono::steady_clock::now() - process_start();
    return std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
}

}  // namespace

void register_meta_routes(http::Router& router, MetaOptions options) {
    process_start();  // Anchor the clock at wiring time, not at first request.

    router.get("/healthz", [](const http::Request&) {
        // Liveness answers one question: is this process running. It must not
        // consult a dependency, or a database blip restarts a healthy server.
        return http::Response::json(200, {{"status", "ok"}, {"uptime_seconds", uptime_seconds()}});
    });

    router.get("/readyz", [ready = std::move(options.is_ready)](const http::Request&) {
        const bool ok = ready && ready();
        return http::Response::json(ok ? 200 : 503, {{"status", ok ? "ready" : "not_ready"}});
    });

    router.get("/api/v1/meta/version", [](const http::Request&) {
        return http::Response::json(200, {
                                             {"name", "syncbox-server"},
                                             {"version", std::string{version::semantic()}},
                                             {"platform", std::string{version::platform()}},
                                             {"api_version", "v1"},
                                         });
    });
}

}  // namespace syncbox::routes
