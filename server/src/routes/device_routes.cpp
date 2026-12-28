#include "syncbox/routes/device_routes.hpp"

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/routes/support.hpp"

namespace syncbox::routes {
namespace {

nlohmann::json to_json(const models::Device& device) {
    nlohmann::json json{
        {"id", device.id},
        {"device_name", device.device_name},
        {"platform", device.platform},
        {"created_at", device.created_at},
        {"revoked", device.revoked()},
    };
    if (device.last_seen_at) json["last_seen_at"] = *device.last_seen_at;
    if (device.revoked_at) json["revoked_at"] = *device.revoked_at;
    return json;
}

}  // namespace

void register_device_routes(http::Router& router, std::shared_ptr<auth::AuthService> service,
                            std::shared_ptr<db::ConnectionPool> pool) {
    router.get("/api/v1/devices", [service, pool](const http::Request& request) {
        const auto principal = require_auth(*service, request);

        const bool include_revoked = request.query_value("include_revoked").value_or("") == "true";

        auto lease = pool->acquire();
        if (!lease) throw http::HttpError{http::internal_error()};

        pqxx::work tx{**lease};
        auto devices = db::devices::list_for_user(tx, principal.user_id, include_revoked);
        tx.commit();

        if (!devices) {
            spdlog::error("listing devices failed: {}", devices.error().message);
            throw http::HttpError{http::internal_error()};
        }

        nlohmann::json items = nlohmann::json::array();
        for (const auto& device : *devices) {
            nlohmann::json entry = to_json(device);
            // Let a client mark "this is you" without comparing ids itself.
            entry["current"] = (device.id == principal.device_id);
            items.push_back(std::move(entry));
        }

        return http::Response::json(200, nlohmann::json{{"devices", items}});
    });

    router.del("/api/v1/devices/{deviceId}", [service, pool](const http::Request& request) {
        const auto principal = require_auth(*service, request);

        const std::string device_id = request.param("deviceId").value_or("");
        if (!is_uuid(device_id)) {
            throw http::HttpError{http::bad_request("deviceId is not a UUID")};
        }

        bool revoked = false;
        auto committed = db::with_transaction(*pool, [&](pqxx::work& tx) -> db::DbResult<void> {
            // Scoped to the caller's own user id, so one account cannot
            // revoke another's device by guessing an id.
            auto result = db::devices::revoke(tx, principal.user_id, device_id);
            if (!result) return syncbox::Unexpected<db::DbError>{result.error()};
            revoked = *result;

            if (revoked) {
                // Burn the refresh chain too. Leaving it live would let the
                // revoked device mint a fresh access token immediately.
                auto tokens = db::refresh_tokens::revoke_all_for_device(tx, device_id);
                if (!tokens) return syncbox::Unexpected<db::DbError>{tokens.error()};
            }
            return {};
        });

        if (!committed) {
            spdlog::error("revoking device failed: {}", committed.error().message);
            throw http::HttpError{http::internal_error()};
        }

        if (!revoked) {
            // Already revoked, or not this user's. One answer for both, so
            // the endpoint cannot be used to discover another user's ids.
            throw http::HttpError{http::not_found("no such active device")};
        }

        // Drop the cached "active" verdict so the next request from that
        // device is rejected now rather than when the cache expires.
        service->invalidate_device(device_id);
        spdlog::info("device {} revoked by user {}", device_id, principal.user_id);

        return http::Response::no_content();
    });
}

}  // namespace syncbox::routes
