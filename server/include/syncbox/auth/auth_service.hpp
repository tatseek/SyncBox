#pragma once

/// @file
/// Registration, login, token rotation and request authentication (ADR-008).
///
/// This is the layer route handlers talk to. It owns the rule that a leaked
/// refresh token must be detectable, and the decision about what a caller is
/// told when something fails.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "syncbox/auth/password.hpp"
#include "syncbox/db/connection_pool.hpp"
#include "syncbox/models/entities.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::auth {

enum class AuthFailure {
    InvalidCredentials,  ///< Wrong email or wrong password -- deliberately one case.
    EmailTaken,
    WeakPassword,
    InvalidEmail,
    TokenInvalid,
    TokenExpired,
    TokenReused,       ///< A rotated token came back: it leaked.
    DeviceRevoked,
    NotAuthenticated,  ///< No credential was presented at all.
    Internal,
};

std::string_view to_string(AuthFailure failure);

/// Who is making a request, once their token has been verified.
struct Principal {
    std::string user_id;
    std::string device_id;
    std::string token_id;
};

struct TokenPair {
    std::string access_token;
    std::string refresh_token;   ///< Returned once. Only its hash is stored.
    std::int64_t access_expires_at{0};
    std::int64_t refresh_expires_at{0};
    std::string device_id;
    std::string user_id;
};

struct AuthConfig {
    /// HS256 signing key, at least 32 bytes. Read from the environment, never
    /// defaulted: a built-in development secret eventually ships to
    /// production, and every deployment that has one is forgeable.
    std::string jwt_secret;

    /// Short on purpose. The access token cannot be revoked directly, so its
    /// lifetime bounds how long a revoked device keeps working in the worst
    /// case (ADR-008).
    std::chrono::seconds access_ttl{900};

    std::chrono::seconds refresh_ttl{std::chrono::hours{24 * 30}};

    /// How long a device's revocation status is trusted from cache. Zero
    /// disables caching and checks the database on every request.
    std::chrono::seconds revocation_cache_ttl{10};

    PasswordPolicy password;
};

class AuthService {
public:
    /// @param clock Returns the current Unix time. Injected so token expiry
    ///              can be tested without sleeping.
    AuthService(std::shared_ptr<db::ConnectionPool> pool, AuthConfig config,
                std::function<std::int64_t()> clock = {});
    ~AuthService();

    AuthService(const AuthService&) = delete;
    AuthService& operator=(const AuthService&) = delete;

    /// Creates the account and registers the first device in one transaction,
    /// so a crash cannot leave an account nobody can sign in from.
    [[nodiscard]] Expected<TokenPair, AuthFailure> register_user(std::string_view email,
                                                                 std::string_view password,
                                                                 std::string_view device_name,
                                                                 std::string_view platform);

    /// Verifies the password and issues a pair for a newly registered device.
    ///
    /// Runs the password hash even when the email is unknown, so the response
    /// time does not reveal which addresses exist.
    [[nodiscard]] Expected<TokenPair, AuthFailure> login(std::string_view email,
                                                         std::string_view password,
                                                         std::string_view device_name,
                                                         std::string_view platform);

    /// Exchanges a refresh token for a new pair, rotating it.
    ///
    /// Presenting an already-rotated token means it leaked: the whole token
    /// chain for that device is revoked and so is the device, because there
    /// is no way to tell the thief from the owner.
    [[nodiscard]] Expected<TokenPair, AuthFailure> refresh(std::string_view refresh_token);

    /// Revokes the presented refresh token. Idempotent: logging out twice is
    /// not an error, and reporting one would tell a caller whether a token
    /// they hold is live.
    [[nodiscard]] Expected<void, AuthFailure> logout(std::string_view refresh_token);

    /// Validates a bearer token and confirms the device is still active.
    [[nodiscard]] Expected<Principal, AuthFailure> authenticate(std::string_view bearer_token);

    /// Extracts the token from an `Authorization: Bearer ...` header value.
    [[nodiscard]] static std::optional<std::string> parse_bearer(std::string_view header_value);

    /// Drops the device-revocation cache. Called after revoking a device so
    /// the change takes effect at once in this process.
    void invalidate_device(std::string_view device_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace syncbox::auth
