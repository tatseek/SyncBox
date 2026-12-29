#pragma once

/// @file
/// Password hashing with Argon2id (ADR-008, spec 16.1).
///
/// Argon2id rather than bcrypt or PBKDF2 because it is memory-hard: an
/// attacker with a GPU or an ASIC gains far less against it, since the cost
/// is dominated by memory bandwidth rather than arithmetic.

#include <cstdint>
#include <string>
#include <string_view>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::auth {

/// Cost parameters. The defaults follow the OWASP Password Storage Cheat
/// Sheet's Argon2id recommendation (19 MiB, 2 iterations, 1 lane).
///
/// They are stored inside the encoded hash, so raising them later does not
/// invalidate existing passwords: an old hash still verifies with its own
/// parameters, and can be re-hashed on the next successful login.
struct PasswordPolicy {
    std::uint32_t time_cost{2};            ///< Iterations.
    std::uint32_t memory_cost_kib{19456};  ///< 19 MiB.
    std::uint32_t parallelism{1};
    std::uint32_t salt_length{16};
    std::uint32_t hash_length{32};

    /// Shortest password accepted. Length is the only rule: composition
    /// rules push people toward predictable substitutions without adding
    /// real entropy.
    std::size_t min_password_length{12};

    /// Longest accepted. A cap is required: hashing is deliberately
    /// expensive, so an unbounded password is a denial-of-service input.
    std::size_t max_password_length{1024};
};

enum class PasswordError {
    TooShort,
    TooLong,
    HashingFailed,
    InvalidHashFormat,
};

std::string_view to_string(PasswordError error);

/// Hashes @p password, returning the PHC-format encoded string that goes in
/// `users.password_hash`. The salt is drawn fresh from the system CSPRNG.
[[nodiscard]] Expected<std::string, PasswordError> hash_password(std::string_view password,
                                                                 const PasswordPolicy& policy = {});

/// Verifies @p password against @p encoded_hash.
///
/// Returns false for a wrong password and for a malformed stored hash alike;
/// the caller must not distinguish them to the user, because "that hash is
/// corrupt" tells an attacker the account exists.
///
/// The comparison inside Argon2 is constant-time.
[[nodiscard]] bool verify_password(std::string_view password, std::string_view encoded_hash);

/// True when @p encoded_hash was produced with weaker parameters than
/// @p policy, so the caller should re-hash after a successful login.
[[nodiscard]] bool needs_rehash(std::string_view encoded_hash, const PasswordPolicy& policy = {});

}  // namespace syncbox::auth
