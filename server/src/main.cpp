#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include <CLI/CLI.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/auth/jwt.hpp"
#include "syncbox/db/connection_pool.hpp"
#include "syncbox/db/migrator.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/http/server.hpp"
#include "syncbox/insight/insight_service.hpp"
#include "syncbox/routes/auth_routes.hpp"
#include "syncbox/routes/device_routes.hpp"
#include "syncbox/routes/insight_routes.hpp"
#include "syncbox/routes/meta_routes.hpp"
#include "syncbox/routes/sync_root_routes.hpp"
#include "syncbox/routes/sync_routes.hpp"
#include "syncbox/routes/transfer_routes.hpp"
#include "syncbox/storage/blob_store.hpp"
#include "syncbox/sync/sync_service.hpp"
#include "syncbox/transfer/upload_service.hpp"
#include "syncbox/utilities/version.hpp"

namespace {

/// Set from the signal handler, so it may only be a lock-free flag: anything
/// else there is undefined behaviour. The main thread polls it.
std::atomic_flag g_shutdown_requested = ATOMIC_FLAG_INIT;

extern "C" void handle_signal(int) { g_shutdown_requested.test_and_set(); }

/// Reads an environment variable, returning an empty string when unset.
std::string env_or_empty(const char* name) {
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

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"SyncBox synchronization server"};
    app.set_version_flag("-V,--version", std::string{syncbox::version::semantic()});
    app.require_subcommand(0, 1);

    syncbox::http::ServerConfig http_config;
    std::string log_level{"info"};
    bool print_routes{false};

    std::string database_url = env_or_empty("DATABASE_URL");
    std::string jwt_secret = env_or_empty("SYNCBOX_JWT_SECRET");
    std::string migrations_path{"migrations"};
    std::string storage_path = env_or_empty("SYNCBOX_STORAGE_ROOT");
    std::size_t pool_size{8};
    bool migrate_on_start{false};

    syncbox::transfer::TransferConfig transfer_config;
    std::uint32_t chunk_size_kib = transfer_config.chunk_size / 1024;
    std::uint64_t max_file_mib = transfer_config.max_file_bytes / (1024 * 1024);

    app.add_option("-p,--port", http_config.port, "HTTP listen port (0 picks a free one)")
        ->capture_default_str();
    app.add_option("-b,--bind", http_config.bind_address,
                   "Address to bind; loopback by default, widen deliberately")
        ->capture_default_str();
    app.add_option("--allow-origin", http_config.allowed_origins,
                   "Browser origin allowed to call the API cross-origin; repeatable. "
                   "Needed only when the dashboard is served from somewhere else, as it is "
                   "in development")
        ->take_all();
    app.add_option("-t,--threads", http_config.threads, "Worker threads (0 = hardware concurrency)")
        ->capture_default_str();
    app.add_option("--database-url", database_url,
                   "PostgreSQL connection URI (default: $DATABASE_URL)");
    app.add_option("--pool-size", pool_size, "Database connections to hold open")
        ->capture_default_str();
    app.add_option("--migrations", migrations_path, "Directory holding NNNN_*.sql")
        ->capture_default_str();
    app.add_flag("--migrate", migrate_on_start, "Apply pending migrations before serving");
    app.add_option("--storage", storage_path,
                   "Directory for blobs and upload scratch space (default: $SYNCBOX_STORAGE_ROOT)");
    app.add_option("--chunk-size-kib", chunk_size_kib, "Upload chunk size, in KiB")
        ->capture_default_str();
    app.add_option("--max-file-mib", max_file_mib, "Largest file accepted, in MiB")
        ->capture_default_str();
    app.add_option("--log-level", log_level, "trace, debug, info, warn, error, critical")
        ->capture_default_str();
    app.add_flag("--routes", print_routes, "Print the route table at startup");

    auto* migrate_command = app.add_subcommand("migrate", "Apply pending migrations and exit");
    auto* status_command =
        app.add_subcommand("migrate-status", "Report the schema version and exit");

    CLI11_PARSE(app, argc, argv);

    spdlog::set_default_logger(spdlog::stderr_color_mt("syncbox-server"));
    spdlog::set_level(spdlog::level::from_str(log_level));
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");

    if (database_url.empty()) {
        spdlog::critical(
            "no database configured: set DATABASE_URL or pass --database-url");
        return 2;
    }

    syncbox::db::PoolConfig pool_config;
    pool_config.connection_string = database_url;
    pool_config.size = pool_size;

    auto pool = syncbox::db::ConnectionPool::create(pool_config);
    if (!pool) {
        // The connection string may embed a password, so it is never logged.
        spdlog::critical("cannot reach the database: {}", pool.error().message);
        return 2;
    }

    const bool wants_migration = static_cast<bool>(*migrate_command) || migrate_on_start;

    if (wants_migration || static_cast<bool>(*status_command)) {
        auto migrations = syncbox::db::Migrator::load_from_directory(migrations_path);
        if (!migrations) {
            spdlog::critical("{}", migrations.error().message);
            return 2;
        }

        if (static_cast<bool>(*status_command)) {
            auto status = syncbox::db::Migrator::status(**pool, *migrations);
            if (!status) {
                spdlog::critical("{}", status.error().message);
                return 2;
            }
            spdlog::info("schema version {} of {}; {} pending", status->current_version,
                         status->available_version, status->pending.size());
            for (int version : status->pending) spdlog::info("  pending: {:04d}", version);
            return status->pending.empty() ? 0 : 1;
        }

        auto applied = syncbox::db::Migrator::apply(**pool, *migrations);
        if (!applied) {
            spdlog::critical("migration failed: {}", applied.error().message);
            return 2;
        }
        if (static_cast<bool>(*migrate_command)) return 0;
    }

    // --- serving requires a signing key -------------------------------------
    if (jwt_secret.empty()) {
        spdlog::critical(
            "SYNCBOX_JWT_SECRET is not set. Generate one with at least {} bytes; there is "
            "deliberately no default, because a built-in secret makes every token forgeable.",
            syncbox::auth::kMinimumSecretLength);
        return 2;
    }
    if (jwt_secret.size() < syncbox::auth::kMinimumSecretLength) {
        spdlog::critical("SYNCBOX_JWT_SECRET is {} bytes; at least {} are required",
                         jwt_secret.size(), syncbox::auth::kMinimumSecretLength);
        return 2;
    }

    // --- serving requires somewhere to put content --------------------------
    if (storage_path.empty()) storage_path = "storage";

    transfer_config.chunk_size = chunk_size_kib * 1024u;
    transfer_config.max_file_bytes = max_file_mib * 1024ull * 1024ull;

    if (transfer_config.chunk_size == 0) {
        spdlog::critical("--chunk-size-kib must be greater than zero");
        return 2;
    }
    // The transport buffers one chunk in memory before the handler sees it,
    // so a chunk larger than the body limit could never be delivered. Caught
    // here rather than as a puzzling 413 on the first upload.
    if (transfer_config.chunk_size > http_config.max_body_bytes) {
        spdlog::critical("chunk size {} KiB exceeds the {} KiB request body limit", chunk_size_kib,
                         http_config.max_body_bytes / 1024);
        return 2;
    }

    auto blob_store = syncbox::storage::BlobStore::open(storage_path);
    if (!blob_store) {
        spdlog::critical("storage is unusable: {}", blob_store.error().message);
        return 2;
    }
    spdlog::info("storage root: {}", blob_store->root().string());

    auto store = std::make_shared<syncbox::storage::BlobStore>(std::move(*blob_store));

    syncbox::auth::AuthConfig auth_config;
    auth_config.jwt_secret = jwt_secret;
    auto auth_service = std::make_shared<syncbox::auth::AuthService>(*pool, auth_config);
    auto upload_service =
        std::make_shared<syncbox::transfer::UploadService>(*pool, store, transfer_config);
    auto sync_service = std::make_shared<syncbox::sync::SyncService>(*pool);
    auto insight_service = std::make_shared<syncbox::insight::InsightService>(*pool);

    // Sweep once at startup: a crash mid-upload leaves scratch directories
    // that nothing else will ever claim.
    if (auto reaped = upload_service->reap_expired(); !reaped) {
        spdlog::warn("could not reap expired uploads at startup");
    }

    auto router = std::make_shared<syncbox::http::Router>();
    try {
        syncbox::routes::MetaOptions meta;
        // Readiness now means something: a server whose database is gone
        // reports 503 rather than accepting work it cannot finish.
        meta.is_ready = [pool = *pool] {
            auto lease = pool->acquire();
            return lease.has_value();
        };
        syncbox::routes::register_meta_routes(*router, std::move(meta));
        syncbox::routes::register_auth_routes(*router, auth_service);
        syncbox::routes::register_device_routes(*router, auth_service, *pool);
        syncbox::routes::register_sync_root_routes(*router, auth_service, *pool);
        syncbox::routes::register_transfer_routes(*router, auth_service, upload_service);
        syncbox::routes::register_sync_routes(*router, auth_service, sync_service);
        syncbox::routes::register_insight_routes(*router, auth_service, insight_service);
    } catch (const std::exception& e) {
        spdlog::critical("route table is invalid: {}", e.what());
        return 2;
    }

    if (print_routes) {
        for (const auto& route : router->routes()) spdlog::info("route: {}", route);
    }

    spdlog::info("{} starting", syncbox::version::banner());

    syncbox::http::HttpServer server{http_config, router};
    if (auto started = server.start(); !started) {
        spdlog::critical("failed to start: {}", started.error());
        return 1;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    spdlog::info("ready on http://{}:{} -- press Ctrl+C to stop", http_config.bind_address,
                 server.local_port());

    while (!g_shutdown_requested.test()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    spdlog::info("shutdown requested");
    server.stop();
    (*pool)->close();
    return 0;
}
