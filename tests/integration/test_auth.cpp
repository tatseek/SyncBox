/// @file
/// Authentication against a real database (ADR-008), including invariant 6
/// from docs/04-database/schema.md: refresh-token reuse must burn the chain
/// and the device.

#include "db_fixture.hpp"

#include <atomic>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/db/repositories.hpp"

using syncbox::auth::AuthConfig;
using syncbox::auth::AuthFailure;
using syncbox::auth::AuthService;
using syncbox::auth::PasswordPolicy;
using syncbox::testing::DatabaseTest;
namespace db = syncbox::db;

namespace {

constexpr const char* kSecret = "an-integration-test-signing-key-32+";
constexpr const char* kPassword = "a-long-enough-password-123";

class AuthTest : public DatabaseTest {
protected:
    void SetUp() override {
        DatabaseTest::SetUp();
        if (::testing::Test::IsSkipped()) return;

        AuthConfig config;
        config.jwt_secret = kSecret;
        // Argon2 at production cost would make this suite take minutes, and
        // the cost parameters are covered by the unit tests.
        config.password.time_cost = 1;
        config.password.memory_cost_kib = 1024;
        // No caching: these tests check revocation takes effect immediately.
        config.revocation_cache_ttl = std::chrono::seconds{0};

        now_ = 1'700'000'000;
        service_ = std::make_unique<AuthService>(pool_, config,
                                                 [this] { return now_.load(); });
    }

    std::unique_ptr<AuthService> service_;
    std::atomic<std::int64_t> now_{0};
};

}  // namespace

TEST_F(AuthTest, RegisterIssuesAUsableTokenPair) {
    auto pair = service_->register_user("new@example.com", kPassword, "laptop", "windows");
    ASSERT_TRUE(pair.has_value()) << static_cast<int>(pair.error());

    EXPECT_FALSE(pair->access_token.empty());
    EXPECT_FALSE(pair->refresh_token.empty());
    EXPECT_FALSE(pair->user_id.empty());
    EXPECT_FALSE(pair->device_id.empty());
    EXPECT_GT(pair->access_expires_at, now_.load());

    auto principal = service_->authenticate(pair->access_token);
    ASSERT_TRUE(principal.has_value());
    EXPECT_EQ(principal->user_id, pair->user_id);
    EXPECT_EQ(principal->device_id, pair->device_id);
}

TEST_F(AuthTest, RefreshTokenIsNeverStoredInPlaintext) {
    auto pair = service_->register_user("hash@example.com", kPassword, "laptop", "windows");
    ASSERT_TRUE(pair.has_value());

    // A database leak must not hand over usable credentials.
    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    const auto found = tx.exec("SELECT count(*) FROM refresh_tokens WHERE token_hash = $1",
                               pqxx::params{pair->refresh_token});
    EXPECT_EQ(found.one_row()[0].as<int>(), 0) << "the raw refresh token is in the database";
}

TEST_F(AuthTest, PasswordIsNeverStoredInPlaintext) {
    auto pair = service_->register_user("pw@example.com", kPassword, "laptop", "windows");
    ASSERT_TRUE(pair.has_value());

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    const auto row = tx.exec("SELECT password_hash FROM users WHERE id = $1",
                             pqxx::params{pair->user_id});
    const auto stored = row.one_row()[0].as<std::string>();

    EXPECT_NE(stored, kPassword);
    EXPECT_TRUE(stored.starts_with("$argon2id$"));
}

TEST_F(AuthTest, DuplicateRegistrationIsRejected) {
    ASSERT_TRUE(service_->register_user("dup@example.com", kPassword, "a", "windows").has_value());

    auto second = service_->register_user("DUP@example.com", kPassword, "b", "windows");
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), AuthFailure::EmailTaken);
}

TEST_F(AuthTest, ShortPasswordIsRejected) {
    auto result = service_->register_user("short@example.com", "tiny", "a", "windows");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), AuthFailure::WeakPassword);
}

TEST_F(AuthTest, MalformedEmailIsRejected) {
    for (const char* bad : {"no-at-sign", "@example.com", "a@b", "two@at@signs.com"}) {
        auto result = service_->register_user(bad, kPassword, "a", "windows");
        EXPECT_FALSE(result.has_value()) << "accepted: " << bad;
    }
}

TEST_F(AuthTest, LoginSucceedsWithCorrectPassword) {
    ASSERT_TRUE(service_->register_user("login@example.com", kPassword, "a", "windows")
                    .has_value());

    auto pair = service_->login("login@example.com", kPassword, "second-device", "linux");
    ASSERT_TRUE(pair.has_value()) << static_cast<int>(pair.error());
    EXPECT_FALSE(pair->access_token.empty());
}

TEST_F(AuthTest, WrongPasswordAndUnknownEmailGiveTheSameAnswer) {
    ASSERT_TRUE(service_->register_user("real@example.com", kPassword, "a", "windows")
                    .has_value());

    auto wrong_password = service_->login("real@example.com", "wrong-password-here", "d",
                                          "windows");
    auto unknown_email = service_->login("ghost@example.com", kPassword, "d", "windows");

    ASSERT_FALSE(wrong_password.has_value());
    ASSERT_FALSE(unknown_email.has_value());

    // Distinguishing them turns the login form into an account-enumeration
    // oracle.
    EXPECT_EQ(wrong_password.error(), AuthFailure::InvalidCredentials);
    EXPECT_EQ(unknown_email.error(), AuthFailure::InvalidCredentials);
}

TEST_F(AuthTest, RefreshRotatesTheToken) {
    auto first = service_->register_user("rot@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(first.has_value());

    auto second = service_->refresh(first->refresh_token);
    ASSERT_TRUE(second.has_value()) << static_cast<int>(second.error());

    EXPECT_NE(second->refresh_token, first->refresh_token);
    EXPECT_EQ(second->device_id, first->device_id);
    EXPECT_EQ(second->user_id, first->user_id);

    // The replacement works.
    auto third = service_->refresh(second->refresh_token);
    EXPECT_TRUE(third.has_value());
}

TEST_F(AuthTest, Invariant6_ReusingARotatedTokenBurnsTheChainAndTheDevice) {
    // The security property ADR-008 is built around. Presenting an
    // already-rotated token means it leaked; there is no way to tell the
    // thief from the owner, so everything for that device is revoked.
    auto first = service_->register_user("leak@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(first.has_value());

    auto second = service_->refresh(first->refresh_token);
    ASSERT_TRUE(second.has_value());

    // An attacker replays the stolen, already-rotated token.
    auto replay = service_->refresh(first->refresh_token);
    ASSERT_FALSE(replay.has_value());
    EXPECT_EQ(replay.error(), AuthFailure::TokenReused);

    // The legitimate holder's current token is dead too.
    auto legitimate = service_->refresh(second->refresh_token);
    ASSERT_FALSE(legitimate.has_value())
        << "the chain survived a detected leak";

    // And the access token stops working, because the device is revoked.
    auto principal = service_->authenticate(second->access_token);
    ASSERT_FALSE(principal.has_value());
    EXPECT_EQ(principal.error(), AuthFailure::DeviceRevoked);

    auto lease = pool_->acquire();
    pqxx::work tx{**lease};
    const auto live = tx.exec(
        "SELECT count(*) FROM refresh_tokens WHERE device_id = $1 AND revoked_at IS NULL",
        pqxx::params{first->device_id});
    EXPECT_EQ(live.one_row()[0].as<int>(), 0) << "a live refresh token survived";

    const auto device = tx.exec("SELECT revoked_at IS NOT NULL FROM devices WHERE id = $1",
                                pqxx::params{first->device_id});
    EXPECT_TRUE(device.one_row()[0].as<bool>()) << "the device was not revoked";
}

TEST_F(AuthTest, LeakDetectionDoesNotAffectOtherDevices) {
    auto first = service_->register_user("multi@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(first.has_value());
    auto other = service_->login("multi@example.com", kPassword, "b", "linux");
    ASSERT_TRUE(other.has_value());

    auto rotated = service_->refresh(first->refresh_token);
    ASSERT_TRUE(rotated.has_value());
    ASSERT_FALSE(service_->refresh(first->refresh_token).has_value());

    // Burning one device must not sign the user out everywhere: that would
    // make a single stolen token a denial of service on the whole account.
    auto still_valid = service_->authenticate(other->access_token);
    EXPECT_TRUE(still_valid.has_value());
    EXPECT_TRUE(service_->refresh(other->refresh_token).has_value());
}

TEST_F(AuthTest, ExpiredRefreshTokenIsRejected) {
    auto pair = service_->register_user("exp@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(pair.has_value());

    now_.store(pair->refresh_expires_at + 1);

    auto result = service_->refresh(pair->refresh_token);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), AuthFailure::TokenExpired);
}

TEST_F(AuthTest, UnknownRefreshTokenIsRejected) {
    auto result = service_->refresh("not-a-real-token");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), AuthFailure::TokenInvalid);
}

TEST_F(AuthTest, ExpiredAccessTokenIsRejected) {
    auto pair = service_->register_user("aexp@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(pair.has_value());

    now_.store(pair->access_expires_at + 120);

    auto principal = service_->authenticate(pair->access_token);
    ASSERT_FALSE(principal.has_value());
    EXPECT_EQ(principal.error(), AuthFailure::TokenExpired);
}

TEST_F(AuthTest, RevokedDeviceCannotAuthenticateEvenWithAValidToken) {
    // The reason an access token alone is not enough (ADR-008): it cannot be
    // withdrawn, so the device is checked on every request.
    auto pair = service_->register_user("rev@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(pair.has_value());
    ASSERT_TRUE(service_->authenticate(pair->access_token).has_value());

    auto committed = db::with_transaction(*pool_, [&](pqxx::work& tx) -> db::DbResult<void> {
        auto revoked = db::devices::revoke(tx, pair->user_id, pair->device_id);
        if (!revoked) return syncbox::Unexpected<db::DbError>{revoked.error()};
        return {};
    });
    ASSERT_TRUE(committed.has_value());
    service_->invalidate_device(pair->device_id);

    auto principal = service_->authenticate(pair->access_token);
    ASSERT_FALSE(principal.has_value());
    EXPECT_EQ(principal.error(), AuthFailure::DeviceRevoked);
}

TEST_F(AuthTest, LogoutRevokesTheRefreshToken) {
    auto pair = service_->register_user("out@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(pair.has_value());

    ASSERT_TRUE(service_->logout(pair->refresh_token).has_value());

    auto after = service_->refresh(pair->refresh_token);
    ASSERT_FALSE(after.has_value());
    // A revoked token presented again is still treated as a leak signal.
    EXPECT_EQ(after.error(), AuthFailure::TokenReused);
}

TEST_F(AuthTest, LogoutIsIdempotent) {
    auto pair = service_->register_user("twice@example.com", kPassword, "a", "windows");
    ASSERT_TRUE(pair.has_value());

    EXPECT_TRUE(service_->logout(pair->refresh_token).has_value());
    // Reporting an error the second time would reveal whether a token is live.
    EXPECT_TRUE(service_->logout(pair->refresh_token).has_value());
    EXPECT_TRUE(service_->logout("never-existed").has_value());
}

TEST_F(AuthTest, GarbageBearerTokensAreRejected) {
    for (const char* bad : {"", "garbage", "a.b.c", "Bearer x"}) {
        EXPECT_FALSE(service_->authenticate(bad).has_value()) << "accepted: " << bad;
    }
}

TEST(BearerParsing, AcceptsTheSchemeInAnyCase) {
    EXPECT_EQ(AuthService::parse_bearer("Bearer abc").value(), "abc");
    EXPECT_EQ(AuthService::parse_bearer("bearer abc").value(), "abc");
    EXPECT_EQ(AuthService::parse_bearer("BEARER abc").value(), "abc");
    EXPECT_EQ(AuthService::parse_bearer("Bearer   abc  ").value(), "abc");
}

TEST(BearerParsing, RejectsOtherSchemesAndEmptyTokens) {
    EXPECT_FALSE(AuthService::parse_bearer("Basic abc").has_value());
    EXPECT_FALSE(AuthService::parse_bearer("Bearer").has_value());
    EXPECT_FALSE(AuthService::parse_bearer("Bearer ").has_value());
    EXPECT_FALSE(AuthService::parse_bearer("").has_value());
    EXPECT_FALSE(AuthService::parse_bearer("abc").has_value());
}
