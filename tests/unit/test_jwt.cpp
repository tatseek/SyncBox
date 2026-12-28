#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "syncbox/auth/jwt.hpp"

using syncbox::auth::AccessClaims;
using syncbox::auth::base64url_decode;
using syncbox::auth::base64url_encode;
using syncbox::auth::constant_time_equals;
using syncbox::auth::JwtError;
using syncbox::auth::peek_unverified;
using syncbox::auth::sign_access_token;
using syncbox::auth::verify_access_token;

namespace {

const std::string kSecret = "a-test-signing-key-of-at-least-32-bytes";
constexpr std::int64_t kNow = 1'700'000'000;

AccessClaims sample_claims() {
    AccessClaims claims;
    claims.subject = "11111111-1111-4111-8111-111111111111";
    claims.device_id = "22222222-2222-4222-8222-222222222222";
    claims.token_id = "33333333-3333-4333-8333-333333333333";
    claims.issued_at = kNow;
    claims.expires_at = kNow + 900;
    return claims;
}

}  // namespace

TEST(Base64Url, RoundTripsArbitraryBytes) {
    const std::string data{"\x00\x01\xFF\xFE binary \x7F", 18};
    const auto encoded = base64url_encode(data);
    const auto decoded = base64url_decode(encoded);

    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, data);
}

TEST(Base64Url, RoundTripsEveryLengthRemainder) {
    // The three tail cases (0, 1, 2 leftover bytes) are where encoders break.
    for (std::size_t length = 0; length < 16; ++length) {
        const std::string data(length, 'x');
        const auto decoded = base64url_decode(base64url_encode(data));
        ASSERT_TRUE(decoded.has_value()) << "length " << length;
        EXPECT_EQ(*decoded, data) << "length " << length;
    }
}

TEST(Base64Url, UsesTheUrlSafeAlphabetAndNoPadding) {
    const std::string data{"\xFB\xFF\xFE", 3};
    const auto encoded = base64url_encode(data);

    EXPECT_EQ(encoded.find('+'), std::string::npos);
    EXPECT_EQ(encoded.find('/'), std::string::npos);
    EXPECT_EQ(encoded.find('='), std::string::npos);
}

TEST(Base64Url, RejectsStandardBase64Characters) {
    // '+' and '/' belong to standard base64; accepting them would mean two
    // different encodings verify against the same signature.
    EXPECT_FALSE(base64url_decode("ab+c").has_value());
    EXPECT_FALSE(base64url_decode("ab/c").has_value());
    EXPECT_FALSE(base64url_decode("abc=").has_value());
}

TEST(Base64Url, RejectsImpossibleLength) {
    EXPECT_FALSE(base64url_decode("a").has_value());
    EXPECT_FALSE(base64url_decode("abcde").has_value());
}

TEST(ConstantTimeEquals, MatchesOnlyIdenticalStrings) {
    EXPECT_TRUE(constant_time_equals("abc", "abc"));
    EXPECT_TRUE(constant_time_equals("", ""));
    EXPECT_FALSE(constant_time_equals("abc", "abd"));
    EXPECT_FALSE(constant_time_equals("abc", "ab"));
    EXPECT_FALSE(constant_time_equals("", "a"));
}

TEST(Jwt, SignsAndVerifies) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    const auto verified = verify_access_token(*token, kSecret, kNow);
    ASSERT_TRUE(verified.has_value()) << static_cast<int>(verified.error());

    EXPECT_EQ(verified->subject, sample_claims().subject);
    EXPECT_EQ(verified->device_id, sample_claims().device_id);
    EXPECT_EQ(verified->token_id, sample_claims().token_id);
    EXPECT_EQ(verified->expires_at, kNow + 900);
}

TEST(Jwt, ProducesThreeSegments) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());
    EXPECT_EQ(std::count(token->begin(), token->end(), '.'), 2);
}

TEST(Jwt, RejectsAWrongSecret) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    const auto verified =
        verify_access_token(*token, "a-different-key-of-at-least-32-bytes!", kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::BadSignature);
}

TEST(Jwt, RejectsATamperedPayload) {
    auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    // Re-encode the payload with a different subject, keeping the original
    // signature. This is the attack the signature exists to stop.
    const std::size_t first = token->find('.');
    const std::size_t second = token->find('.', first + 1);

    AccessClaims forged = sample_claims();
    forged.subject = "99999999-9999-4999-8999-999999999999";
    const nlohmann::json payload{{"sub", forged.subject}, {"did", forged.device_id},
                                 {"jti", forged.token_id}, {"iat", forged.issued_at},
                                 {"exp", forged.expires_at}};

    const std::string tampered = token->substr(0, first + 1) +
                                 base64url_encode(payload.dump()) + token->substr(second);

    const auto verified = verify_access_token(tampered, kSecret, kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::BadSignature);
}

TEST(Jwt, RejectsTheAlgNoneAttack) {
    // The classic JWT forgery: swap the header to {"alg":"none"} and drop the
    // signature. The verifier must not consult `alg` at all.
    const nlohmann::json header{{"alg", "none"}, {"typ", "JWT"}};
    const nlohmann::json payload{{"sub", "attacker"}, {"did", "d"}, {"jti", "j"},
                                 {"iat", kNow},       {"exp", kNow + 900}};

    const std::string forged =
        base64url_encode(header.dump()) + "." + base64url_encode(payload.dump()) + ".";

    const auto verified = verify_access_token(forged, kSecret, kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::UnsupportedAlg);
}

TEST(Jwt, RejectsAnUnexpectedAlgorithm) {
    const nlohmann::json header{{"alg", "HS512"}, {"typ", "JWT"}};
    const nlohmann::json payload{{"sub", "x"}, {"did", "d"}, {"jti", "j"},
                                 {"iat", kNow}, {"exp", kNow + 900}};
    const std::string forged =
        base64url_encode(header.dump()) + "." + base64url_encode(payload.dump()) + ".sig";

    const auto verified = verify_access_token(forged, kSecret, kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::UnsupportedAlg);
}

TEST(Jwt, RejectsAnExpiredToken) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    const auto verified = verify_access_token(*token, kSecret, kNow + 901 + 31);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::Expired);
}

TEST(Jwt, AllowsClockSkewWithinLeeway) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    // Ten seconds past expiry, inside the default 30-second leeway.
    EXPECT_TRUE(verify_access_token(*token, kSecret, kNow + 910).has_value());
}

TEST(Jwt, RejectsATokenFromTheFuture) {
    AccessClaims claims = sample_claims();
    claims.issued_at = kNow + 10000;
    claims.expires_at = kNow + 20000;

    const auto token = sign_access_token(claims, kSecret);
    ASSERT_TRUE(token.has_value());

    const auto verified = verify_access_token(*token, kSecret, kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::NotYetValid);
}

TEST(Jwt, RejectsMalformedTokens) {
    EXPECT_EQ(verify_access_token("", kSecret, kNow).error(), JwtError::Malformed);
    EXPECT_EQ(verify_access_token("abc", kSecret, kNow).error(), JwtError::Malformed);
    EXPECT_EQ(verify_access_token("a.b", kSecret, kNow).error(), JwtError::Malformed);
    EXPECT_EQ(verify_access_token("a.b.c.d", kSecret, kNow).error(), JwtError::Malformed);
}

TEST(Jwt, RefusesAShortSecret) {
    // HS256's strength is bounded by the key; a short one is brute-forceable
    // offline from a single captured token.
    const auto signed_token = sign_access_token(sample_claims(), "short");
    ASSERT_FALSE(signed_token.has_value());
    EXPECT_EQ(signed_token.error(), JwtError::WeakSecret);

    const auto verified = verify_access_token("a.b.c", "short", kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::WeakSecret);
}

TEST(Jwt, RejectsAPayloadSwappedForOneMissingClaims) {
    // A token whose payload was replaced with an incomplete one. It is
    // rejected at the signature, before the claim check is ever reached --
    // which is the correct order: nothing in the payload is trusted until
    // the signature verifies.
    //
    // The MissingClaim branch itself is unreachable from outside, because
    // producing a validly signed token with absent claims would require the
    // signing key and a hand-built payload. Adding a test seam to the
    // production API for one defensive branch would be a worse trade than
    // leaving it covered by inspection.
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    const std::size_t first = token->find('.');
    const std::size_t second = token->find('.', first + 1);

    const nlohmann::json incomplete{{"sub", "x"}};  // No did/jti/iat/exp.
    const std::string swapped = token->substr(0, first + 1) +
                                base64url_encode(incomplete.dump()) + token->substr(second);

    const auto verified = verify_access_token(swapped, kSecret, kNow);
    ASSERT_FALSE(verified.has_value());
    EXPECT_EQ(verified.error(), JwtError::BadSignature);
}

TEST(Jwt, PeekReadsClaimsWithoutVerifying) {
    const auto token = sign_access_token(sample_claims(), kSecret);
    ASSERT_TRUE(token.has_value());

    const auto peeked = peek_unverified(*token);
    ASSERT_TRUE(peeked.has_value());
    EXPECT_EQ(peeked->subject, sample_claims().subject);

    // The point of peek: it works even when verification would fail, which is
    // exactly why it must never drive an authorization decision.
    const auto garbage = peek_unverified("not.a.token");
    EXPECT_FALSE(garbage.has_value());
}
