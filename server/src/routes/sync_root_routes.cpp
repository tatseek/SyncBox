#include "syncbox/routes/sync_root_routes.hpp"

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/db/repositories.hpp"
#include "syncbox/routes/support.hpp"

namespace syncbox::routes {
namespace {

nlohmann::json to_json(const models::SyncRoot& root) {
    return nlohmann::json{
        {"id", root.id},
        {"name", root.name},
        {"event_counter", root.event_counter},
        {"created_at", root.created_at},
    };
}

}  // namespace

void register_sync_root_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                               std::shared_ptr<db::ConnectionPool> pool) {
    router.post("/api/v1/sync-roots", [auth, pool](const http::Request& request) {
        const auto principal = require_auth(*auth, request);
        const auto body = parse_json_object(request);
        const std::string name = require_string(body, "name", 255);

        auto lease = pool->acquire();
        if (!lease) throw http::HttpError{http::internal_error()};

        pqxx::work tx{**lease};
        auto created = db::sync_roots::create(tx, principal.user_id, name);
        if (!created) {
            spdlog::error("creating sync root failed: {}", created.error().message);
            throw http::HttpError{http::internal_error()};
        }
        tx.commit();

        return http::Response::json(201, to_json(*created));
    });

    router.get("/api/v1/sync-roots", [auth, pool](const http::Request& request) {
        const auto principal = require_auth(*auth, request);

        auto lease = pool->acquire();
        if (!lease) throw http::HttpError{http::internal_error()};

        pqxx::work tx{**lease};
        auto roots = db::sync_roots::list_for_user(tx, principal.user_id);
        tx.commit();

        if (!roots) {
            spdlog::error("listing sync roots failed: {}", roots.error().message);
            throw http::HttpError{http::internal_error()};
        }

        nlohmann::json items = nlohmann::json::array();
        for (const auto& root : *roots) items.push_back(to_json(root));

        return http::Response::json(200, nlohmann::json{{"sync_roots", items}});
    });
}

}  // namespace syncbox::routes
