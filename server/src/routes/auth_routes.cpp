#include "syncbox/routes/auth_routes.hpp"

#include <utility>

#include "syncbox/routes/support.hpp"

namespace syncbox::routes {
namespace {

/// The response body for a successful credential exchange.
///
/// The refresh token appears here and nowhere else: only its hash is stored,
/// so this is the single moment it exists outside the client.
nlohmann::json to_json(const auth::TokenPair& pair) {
    return nlohmann::json{
        {"access_token", pair.access_token},
        {"refresh_token", pair.refresh_token},
        {"token_type", "Bearer"},
        {"expires_at", pair.access_expires_at},
        {"refresh_expires_at", pair.refresh_expires_at},
        {"user_id", pair.user_id},
        {"device_id", pair.device_id},
    };
}

/// Platforms a device may claim. Validated here rather than relying on the
/// database CHECK, so a bad value is a clear 422 instead of a 500.
bool is_known_platform(const std::string& platform) {
    return platform == "windows" || platform == "linux" || platform == "macos";
}

std::string require_platform(const nlohmann::json& body) {
    const std::string platform = optional_string(body, "platform", "windows", 32);
    if (!is_known_platform(platform)) {
        throw http::HttpError{http::unprocessable(
            "unknown platform",
            nlohmann::json{{"field", "platform"},
                           {"allowed", nlohmann::json::array({"windows", "linux", "macos"})}})};
    }
    return platform;
}

}  // namespace

void register_auth_routes(http::Router& router, std::shared_ptr<auth::AuthService> service) {
    router.post("/api/v1/auth/register", [service](const http::Request& request) {
        const auto body = parse_json_object(request);
        const std::string email = require_string(body, "email", 320);
        const std::string password = require_string(body, "password", 1024);
        const std::string device_name = optional_string(body, "device_name", "unnamed device", 128);
        const std::string platform = require_platform(body);

        auto pair = service->register_user(email, password, device_name, platform);
        if (!pair) throw http::HttpError{to_problem(pair.error())};

        return http::Response::json(201, to_json(*pair));
    });

    router.post("/api/v1/auth/login", [service](const http::Request& request) {
        const auto body = parse_json_object(request);
        const std::string email = require_string(body, "email", 320);
        const std::string password = require_string(body, "password", 1024);
        const std::string device_name = optional_string(body, "device_name", "unnamed device", 128);
        const std::string platform = require_platform(body);

        auto pair = service->login(email, password, device_name, platform);
        if (!pair) throw http::HttpError{to_problem(pair.error())};

        return http::Response::json(200, to_json(*pair));
    });

    router.post("/api/v1/auth/refresh", [service](const http::Request& request) {
        const auto body = parse_json_object(request);
        const std::string token = require_string(body, "refresh_token", 512);

        auto pair = service->refresh(token);
        if (!pair) throw http::HttpError{to_problem(pair.error())};

        return http::Response::json(200, to_json(*pair));
    });

    router.post("/api/v1/auth/logout", [service](const http::Request& request) {
        const auto body = parse_json_object(request);
        const std::string token = require_string(body, "refresh_token", 512);

        // Idempotent by design: logging out a token that is already gone
        // succeeds, because reporting otherwise tells a caller whether a
        // token they hold is live.
        auto done = service->logout(token);
        if (!done) throw http::HttpError{to_problem(done.error())};

        return http::Response::no_content();
    });
}

}  // namespace syncbox::routes
