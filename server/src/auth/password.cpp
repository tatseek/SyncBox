#include "syncbox/auth/password.hpp"

#include <argon2.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include <openssl/rand.h>

namespace syncbox::auth {
namespace {

/// Parses `$argon2id$v=19$m=19456,t=2,p=1$...` far enough to read the cost
/// parameters. Returns false when the string is not an Argon2id hash.
bool read_parameters(std::string_view encoded, std::uint32_t& memory_kib, std::uint32_t& time_cost,
                     std::uint32_t& parallelism) {
    if (!encoded.starts_with("$argon2id$")) return false;

    const std::size_t m = encoded.find("$m=");
    if (m == std::string_view::npos) return false;

    const std::string tail{encoded.substr(m + 3)};
    return std::sscanf(tail.c_str(), "%u,t=%u,p=%u", &memory_kib, &time_cost, &parallelism) == 3;
}

}  // namespace

std::string_view to_string(PasswordError error) {
    switch (error) {
        case PasswordError::TooShort: return "too_short";
        case PasswordError::TooLong: return "too_long";
        case PasswordError::HashingFailed: return "hashing_failed";
        case PasswordError::InvalidHashFormat: return "invalid_hash_format";
    }
    return "hashing_failed";
}

Expected<std::string, PasswordError> hash_password(std::string_view password,
                                                   const PasswordPolicy& policy) {
    if (password.size() < policy.min_password_length) {
        return Unexpected<PasswordError>{PasswordError::TooShort};
    }
    if (password.size() > policy.max_password_length) {
        return Unexpected<PasswordError>{PasswordError::TooLong};
    }

    std::vector<unsigned char> salt(policy.salt_length);
    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1) {
        // Never fall back to a weaker source: a predictable salt makes a
        // precomputed table viable across the whole user table.
        return Unexpected<PasswordError>{PasswordError::HashingFailed};
    }

    const std::size_t encoded_length =
        argon2_encodedlen(policy.time_cost, policy.memory_cost_kib, policy.parallelism,
                          policy.salt_length, policy.hash_length, Argon2_id);

    std::vector<char> encoded(encoded_length + 1, '\0');

    const int rc =
        argon2id_hash_encoded(policy.time_cost, policy.memory_cost_kib, policy.parallelism,
                              password.data(), password.size(), salt.data(), salt.size(),
                              policy.hash_length, encoded.data(), encoded.size());

    // The password is gone from our buffers; the salt is not secret, but
    // clearing it costs nothing and keeps the habit.
    std::fill(salt.begin(), salt.end(), 0);

    if (rc != ARGON2_OK) return Unexpected<PasswordError>{PasswordError::HashingFailed};

    return std::string{encoded.data()};
}

bool verify_password(std::string_view password, std::string_view encoded_hash) {
    if (password.empty() || encoded_hash.empty()) return false;

    // argon2id_verify needs a NUL-terminated encoded hash.
    const std::string encoded{encoded_hash};
    return argon2id_verify(encoded.c_str(), password.data(), password.size()) == ARGON2_OK;
}

bool needs_rehash(std::string_view encoded_hash, const PasswordPolicy& policy) {
    std::uint32_t memory_kib = 0;
    std::uint32_t time_cost = 0;
    std::uint32_t parallelism = 0;

    // An unparsable hash counts as needing a rehash: it cannot be verified
    // against current policy, and saying so is safer than assuming it is fine.
    if (!read_parameters(encoded_hash, memory_kib, time_cost, parallelism)) return true;

    return memory_kib < policy.memory_cost_kib || time_cost < policy.time_cost;
}

}  // namespace syncbox::auth
