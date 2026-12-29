#include <gtest/gtest.h>

#include "syncbox/auth/password.hpp"

using syncbox::auth::hash_password;
using syncbox::auth::needs_rehash;
using syncbox::auth::PasswordError;
using syncbox::auth::PasswordPolicy;
using syncbox::auth::verify_password;

namespace {

/// Argon2id at the real cost takes ~50 ms per call, which would make this
/// suite slow for no benefit: the parameters are not what is under test here.
PasswordPolicy fast_policy() {
    PasswordPolicy policy;
    policy.time_cost = 1;
    policy.memory_cost_kib = 1024;
    return policy;
}

}  // namespace

TEST(Password, HashesAndVerifies) {
    const auto hashed = hash_password("correct horse battery staple", fast_policy());
    ASSERT_TRUE(hashed.has_value());

    EXPECT_TRUE(verify_password("correct horse battery staple", *hashed));
    EXPECT_FALSE(verify_password("wrong horse battery staple", *hashed));
}

TEST(Password, ProducesPhcFormat) {
    const auto hashed = hash_password("a-sufficiently-long-password", fast_policy());
    ASSERT_TRUE(hashed.has_value());
    EXPECT_TRUE(hashed->starts_with("$argon2id$"));
}

TEST(Password, SaltsEveryHashDifferently) {
    // Identical passwords must not produce identical hashes, or one cracked
    // password reveals every account that shares it.
    const auto first = hash_password("the-same-password-twice", fast_policy());
    const auto second = hash_password("the-same-password-twice", fast_policy());

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(*first, *second);

    EXPECT_TRUE(verify_password("the-same-password-twice", *first));
    EXPECT_TRUE(verify_password("the-same-password-twice", *second));
}

TEST(Password, RejectsShortPasswords) {
    const auto hashed = hash_password("short", fast_policy());
    ASSERT_FALSE(hashed.has_value());
    EXPECT_EQ(hashed.error(), PasswordError::TooShort);
}

TEST(Password, RejectsAbsurdlyLongPasswords) {
    // Hashing is deliberately expensive, so an unbounded password is a
    // denial-of-service input.
    const std::string huge(5000, 'x');
    const auto hashed = hash_password(huge, fast_policy());
    ASSERT_FALSE(hashed.has_value());
    EXPECT_EQ(hashed.error(), PasswordError::TooLong);
}

TEST(Password, AcceptsNonAsciiPasswords) {
    const std::string passphrase =
        "pa\xC3\x9F"
        "wort-mit-umlauten-123";
    const auto hashed = hash_password(passphrase, fast_policy());
    ASSERT_TRUE(hashed.has_value());
    EXPECT_TRUE(verify_password(passphrase, *hashed));
}

TEST(Password, VerifyRejectsGarbageWithoutThrowing) {
    EXPECT_FALSE(verify_password("anything", ""));
    EXPECT_FALSE(verify_password("anything", "not-a-hash"));
    EXPECT_FALSE(verify_password("anything", "$argon2id$truncated"));
    EXPECT_FALSE(verify_password("", "$argon2id$v=19$m=1024,t=1,p=1$c2FsdA$aGFzaA"));
}

TEST(Password, NeedsRehashWhenParametersAreWeaker) {
    const auto weak = hash_password("a-sufficiently-long-password", fast_policy());
    ASSERT_TRUE(weak.has_value());

    PasswordPolicy stronger;
    stronger.memory_cost_kib = 19456;
    stronger.time_cost = 2;

    EXPECT_TRUE(needs_rehash(*weak, stronger));
    EXPECT_FALSE(needs_rehash(*weak, fast_policy()));
}

TEST(Password, UnparsableHashCountsAsNeedingRehash) {
    EXPECT_TRUE(needs_rehash("not-a-hash", fast_policy()));
    EXPECT_TRUE(needs_rehash("", fast_policy()));
    EXPECT_TRUE(needs_rehash("$2y$10$bcrypt-style-hash", fast_policy()));
}
