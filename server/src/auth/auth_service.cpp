#include "syncbox/auth/auth_service.hpp"

#include <array>
#include <map>
#include <mutex>
#include <utility>

#include <openssl/rand.h>
#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/auth/jwt.hpp"
#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::auth {
namespace {

/// A refresh token is 256 bits of CSPRNG output. It is a bearer credential
/// with no structure to verify, so its only defence is being unguessable.
constexpr std::size_t kRefreshTokenBytes = 32;

std::optional<std::string> generate_refresh_token() {
    std::array<unsigned char, kRefreshTokenBytes> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) return std::nullopt;
    return base64url_encode(
        std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

std::string hash_token(std::string_view token) { return utilities::sha256_string(token); }

/// Rejects addresses that cannot be real before they reach the database.
/// Deliberately permissive: the authoritative check is sending mail, and an
/// over-strict pattern rejects valid addresses.
bool looks_like_email(std::string_view email) {
    if (email.size() < 3 || email.size() > 320) return false;

    const std::size_t at = email.find('@');
    if (at == std::string_view::npos || at == 0) return false;
    if (email.find('@', at + 1) != std::string_view::npos) return false;

    const std::string_view domain = email.substr(at + 1);
    if (domain.size() < 3) return false;
    if (domain.find('.') == std::string_view::npos) return false;
    if (domain.front() == '.' || domain.back() == '.') return false;

    return email.find_first_of(" \t\r\n") == std::string_view::npos;
}

}  // namespace

std::string_view to_string(AuthFailure failure) {
    switch (failure) {
        case AuthFailure::InvalidCredentials: return "invalid_credentials";
        case AuthFailure::EmailTaken:         return "email_taken";
        case AuthFailure::WeakPassword:       return "weak_password";
        case AuthFailure::InvalidEmail:       return "invalid_email";
        case AuthFailure::TokenInvalid:       return "token_invalid";
        case AuthFailure::TokenExpired:       return "token_expired";
        case AuthFailure::TokenReused:        return "token_reused";
        case AuthFailure::DeviceRevoked:      return "device_revoked";
        case AuthFailure::NotAuthenticated:   return "not_authenticated";
        case AuthFailure::Internal:           return "internal";
    }
    return "internal";
}

// ---------------------------------------------------------------------------

struct AuthService::Impl {
    std::shared_ptr<db::ConnectionPool> pool;
    AuthConfig config;
    std::function<std::int64_t()> clock;

    /// device id -> {active, checked_at}. Per process, as ADR-008 records:
    /// with more than one server a revocation can take up to the TTL to be
    /// seen by the others.
    std::mutex cache_mutex;
    std::map<std::string, std::pair<bool, std::int64_t>> revocation_cache;

    std::int64_t now() const { return clock(); }
};

AuthService::AuthService(std::shared_ptr<db::ConnectionPool> pool, AuthConfig config,
                         std::function<std::int64_t()> clock)
    : impl_(std::make_unique<Impl>()) {
    impl_->pool = std::move(pool);
    impl_->config = std::move(config);
    impl_->clock = clock ? std::move(clock) : [] {
        return static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    };
}

AuthService::~AuthService() = default;

std::optional<std::string> AuthService::parse_bearer(std::string_view header_value) {
    constexpr std::string_view kPrefix = "Bearer ";
    if (header_value.size() <= kPrefix.size()) return std::nullopt;

    // The scheme is case-insensitive per RFC 9110.
    for (std::size_t i = 0; i < kPrefix.size(); ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(header_value[i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(kPrefix[i])));
        if (a != b) return std::nullopt;
    }

    std::string_view token = header_value.substr(kPrefix.size());
    while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
    while (!token.empty() && (token.back() == ' ' || token.back() == '\r')) token.remove_suffix(1);

    if (token.empty()) return std::nullopt;
    return std::string{token};
}

void AuthService::invalidate_device(std::string_view device_id) {
    std::lock_guard<std::mutex> lock(impl_->cache_mutex);
    impl_->revocation_cache.erase(std::string{device_id});
}

Expected<TokenPair, AuthFailure> AuthService::register_user(std::string_view email,
                                                            std::string_view password,
                                                            std::string_view device_name,
                                                            std::string_view platform) {
    if (!looks_like_email(email)) return Unexpected<AuthFailure>{AuthFailure::InvalidEmail};

    auto hashed = hash_password(password, impl_->config.password);
    if (!hashed) {
        return Unexpected<AuthFailure>{hashed.error() == PasswordError::HashingFailed
                                           ? AuthFailure::Internal
                                           : AuthFailure::WeakPassword};
    }

    auto refresh_token = generate_refresh_token();
    if (!refresh_token) return Unexpected<AuthFailure>{AuthFailure::Internal};

    const std::int64_t now = impl_->now();
    TokenPair pair;
    AuthFailure failure = AuthFailure::Internal;
    bool email_taken = false;

    // Account and first device in one transaction: an account with no device
    // cannot be signed in from, and a device with no account is orphaned.
    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto user = db::users::create(tx, email, *hashed);
        if (!user) {
            if (user.error().kind == db::DbErrorKind::Conflict) email_taken = true;
            return syncbox::Unexpected<db::DbError>{user.error()};
        }

        auto device = db::devices::create(tx, user->id, device_name, platform);
        if (!device) return syncbox::Unexpected<db::DbError>{device.error()};

        const std::int64_t refresh_expires =
            now + static_cast<std::int64_t>(impl_->config.refresh_ttl.count());

        auto stored = db::refresh_tokens::create(tx, user->id, device->id,
                                                 hash_token(*refresh_token), refresh_expires);
        if (!stored) return syncbox::Unexpected<db::DbError>{stored.error()};

        pair.user_id = user->id;
        pair.device_id = device->id;
        pair.refresh_expires_at = refresh_expires;
        return {};
    });

    if (!committed) {
        if (email_taken) return Unexpected<AuthFailure>{AuthFailure::EmailTaken};
        spdlog::error("registration failed: {}", committed.error().message);
        return Unexpected<AuthFailure>{failure};
    }

    AccessClaims claims;
    claims.subject = pair.user_id;
    claims.device_id = pair.device_id;
    claims.token_id = generate_uuid();
    claims.issued_at = now;
    claims.expires_at = now + static_cast<std::int64_t>(impl_->config.access_ttl.count());

    auto access = sign_access_token(claims, impl_->config.jwt_secret);
    if (!access) return Unexpected<AuthFailure>{AuthFailure::Internal};

    pair.access_token = *access;
    pair.refresh_token = *refresh_token;
    pair.access_expires_at = claims.expires_at;
    return pair;
}

Expected<TokenPair, AuthFailure> AuthService::login(std::string_view email,
                                                    std::string_view password,
                                                    std::string_view device_name,
                                                    std::string_view platform) {
    const std::int64_t now = impl_->now();

    std::optional<models::User> user;
    {
        auto lease = impl_->pool->acquire();
        if (!lease) return Unexpected<AuthFailure>{AuthFailure::Internal};
        try {
            pqxx::work tx{**lease};
            auto found = db::users::find_by_email(tx, email);
            tx.commit();
            if (!found) return Unexpected<AuthFailure>{AuthFailure::Internal};
            user = *found;
        } catch (const std::exception& e) {
            spdlog::error("login lookup failed: {}", e.what());
            return Unexpected<AuthFailure>{AuthFailure::Internal};
        }
    }

    // Hash against a dummy even when the address is unknown, so that the
    // response time does not reveal which addresses are registered. The
    // dummy is a real Argon2id hash, so the work done matches the hit path.
    static const std::string kDummyHash = [] {
        auto h = hash_password("timing-equalisation-placeholder", PasswordPolicy{});
        return h ? *h : std::string{};
    }();

    const std::string& stored = user ? user->password_hash : kDummyHash;
    const bool password_ok = verify_password(password, stored);

    if (!user || !password_ok) {
        // One failure for both cases: saying which was wrong turns the login
        // form into an account-enumeration oracle.
        return Unexpected<AuthFailure>{AuthFailure::InvalidCredentials};
    }

    auto refresh_token = generate_refresh_token();
    if (!refresh_token) return Unexpected<AuthFailure>{AuthFailure::Internal};

    TokenPair pair;
    pair.user_id = user->id;

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto device = db::devices::create(tx, user->id, device_name, platform);
        if (!device) return syncbox::Unexpected<db::DbError>{device.error()};

        const std::int64_t refresh_expires =
            now + static_cast<std::int64_t>(impl_->config.refresh_ttl.count());

        auto stored_token = db::refresh_tokens::create(tx, user->id, device->id,
                                                       hash_token(*refresh_token), refresh_expires);
        if (!stored_token) return syncbox::Unexpected<db::DbError>{stored_token.error()};

        pair.device_id = device->id;
        pair.refresh_expires_at = refresh_expires;
        return {};
    });

    if (!committed) {
        spdlog::error("login failed to register device: {}", committed.error().message);
        return Unexpected<AuthFailure>{AuthFailure::Internal};
    }

    AccessClaims claims;
    claims.subject = pair.user_id;
    claims.device_id = pair.device_id;
    claims.token_id = generate_uuid();
    claims.issued_at = now;
    claims.expires_at = now + static_cast<std::int64_t>(impl_->config.access_ttl.count());

    auto access = sign_access_token(claims, impl_->config.jwt_secret);
    if (!access) return Unexpected<AuthFailure>{AuthFailure::Internal};

    pair.access_token = *access;
    pair.refresh_token = *refresh_token;
    pair.access_expires_at = claims.expires_at;
    return pair;
}

Expected<TokenPair, AuthFailure> AuthService::refresh(std::string_view refresh_token) {
    if (refresh_token.empty()) return Unexpected<AuthFailure>{AuthFailure::TokenInvalid};

    const std::int64_t now = impl_->now();
    const std::string presented_hash = hash_token(refresh_token);

    auto new_token = generate_refresh_token();
    if (!new_token) return Unexpected<AuthFailure>{AuthFailure::Internal};

    TokenPair pair;
    AuthFailure failure = AuthFailure::TokenInvalid;
    bool failed = false;
    std::string reused_device;

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto found = db::refresh_tokens::find_by_hash(tx, presented_hash);
        if (!found) return syncbox::Unexpected<db::DbError>{found.error()};

        if (!found->has_value()) {
            failed = true;
            failure = AuthFailure::TokenInvalid;
            return {};
        }

        const models::RefreshToken& token = **found;

        // A token that was already rotated is coming from someone who should
        // not have it -- the legitimate holder would have the replacement.
        // There is no way to tell owner from thief, so burn everything.
        if (token.rotated() || token.revoked()) {
            auto revoked = db::refresh_tokens::revoke_all_for_device(tx, token.device_id);
            if (!revoked) return syncbox::Unexpected<db::DbError>{revoked.error()};

            auto device_revoked = db::devices::revoke(tx, token.user_id, token.device_id);
            if (!device_revoked) return syncbox::Unexpected<db::DbError>{device_revoked.error()};

            reused_device = token.device_id;
            failed = true;
            failure = AuthFailure::TokenReused;
            return {};
        }

        if (token.expires_at <= now) {
            failed = true;
            failure = AuthFailure::TokenExpired;
            return {};
        }

        auto active = db::devices::is_active(tx, token.device_id);
        if (!active) return syncbox::Unexpected<db::DbError>{active.error()};
        if (!*active) {
            failed = true;
            failure = AuthFailure::DeviceRevoked;
            return {};
        }

        const std::int64_t refresh_expires =
            now + static_cast<std::int64_t>(impl_->config.refresh_ttl.count());

        auto issued = db::refresh_tokens::create(tx, token.user_id, token.device_id,
                                                 hash_token(*new_token), refresh_expires);
        if (!issued) return syncbox::Unexpected<db::DbError>{issued.error()};

        auto rotated = db::refresh_tokens::mark_rotated(tx, token.id, issued->id);
        if (!rotated) return syncbox::Unexpected<db::DbError>{rotated.error()};

        auto touched = db::devices::touch_last_seen(tx, token.device_id);
        if (!touched) return syncbox::Unexpected<db::DbError>{touched.error()};

        pair.user_id = token.user_id;
        pair.device_id = token.device_id;
        pair.refresh_expires_at = refresh_expires;
        return {};
    });

    if (!committed) {
        spdlog::error("refresh failed: {}", committed.error().message);
        return Unexpected<AuthFailure>{AuthFailure::Internal};
    }
    if (failed) {
        if (!reused_device.empty()) {
            invalidate_device(reused_device);
            spdlog::warn("refresh token reuse detected; revoked device {}", reused_device);
        }
        return Unexpected<AuthFailure>{failure};
    }

    AccessClaims claims;
    claims.subject = pair.user_id;
    claims.device_id = pair.device_id;
    claims.token_id = generate_uuid();
    claims.issued_at = now;
    claims.expires_at = now + static_cast<std::int64_t>(impl_->config.access_ttl.count());

    auto access = sign_access_token(claims, impl_->config.jwt_secret);
    if (!access) return Unexpected<AuthFailure>{AuthFailure::Internal};

    pair.access_token = *access;
    pair.refresh_token = *new_token;
    pair.access_expires_at = claims.expires_at;
    return pair;
}

Expected<void, AuthFailure> AuthService::logout(std::string_view refresh_token) {
    if (refresh_token.empty()) return Unexpected<AuthFailure>{AuthFailure::TokenInvalid};

    const std::string presented_hash = hash_token(refresh_token);

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto found = db::refresh_tokens::find_by_hash(tx, presented_hash);
        if (!found) return syncbox::Unexpected<db::DbError>{found.error()};
        if (!found->has_value()) return {};  // Already gone: not an error.

        auto revoked = db::refresh_tokens::revoke_by_id(tx, (*found)->id);
        if (!revoked) return syncbox::Unexpected<db::DbError>{revoked.error()};
        return {};
    });

    if (!committed) return Unexpected<AuthFailure>{AuthFailure::Internal};
    return {};
}

Expected<Principal, AuthFailure> AuthService::authenticate(std::string_view bearer_token) {
    if (bearer_token.empty()) return Unexpected<AuthFailure>{AuthFailure::NotAuthenticated};

    const std::int64_t now = impl_->now();

    auto claims = verify_access_token(bearer_token, impl_->config.jwt_secret, now);
    if (!claims) {
        return Unexpected<AuthFailure>{claims.error() == JwtError::Expired
                                           ? AuthFailure::TokenExpired
                                           : AuthFailure::TokenInvalid};
    }

    // A valid signature is not enough: the device may have been revoked
    // since the token was issued, and the token itself cannot be withdrawn
    // (ADR-008).
    const std::int64_t ttl = impl_->config.revocation_cache_ttl.count();
    if (ttl > 0) {
        std::lock_guard<std::mutex> lock(impl_->cache_mutex);
        const auto it = impl_->revocation_cache.find(claims->device_id);
        if (it != impl_->revocation_cache.end() && now - it->second.second < ttl) {
            if (!it->second.first) return Unexpected<AuthFailure>{AuthFailure::DeviceRevoked};
            return Principal{claims->subject, claims->device_id, claims->token_id};
        }
    }

    bool active = false;
    {
        auto lease = impl_->pool->acquire();
        if (!lease) return Unexpected<AuthFailure>{AuthFailure::Internal};
        try {
            pqxx::work tx{**lease};
            auto result = db::devices::is_active(tx, claims->device_id);
            tx.commit();
            if (!result) return Unexpected<AuthFailure>{AuthFailure::Internal};
            active = *result;
        } catch (const std::exception& e) {
            spdlog::error("device check failed: {}", e.what());
            return Unexpected<AuthFailure>{AuthFailure::Internal};
        }
    }

    if (ttl > 0) {
        std::lock_guard<std::mutex> lock(impl_->cache_mutex);
        impl_->revocation_cache[claims->device_id] = {active, now};
    }

    if (!active) return Unexpected<AuthFailure>{AuthFailure::DeviceRevoked};

    return Principal{claims->subject, claims->device_id, claims->token_id};
}

}  // namespace syncbox::auth
