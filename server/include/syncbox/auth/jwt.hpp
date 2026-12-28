#pragma once

/// @file
/// HS256 JSON Web Tokens (ADR-008).
///
/// Deliberately minimal: this issues and verifies exactly one algorithm and
/// refuses everything else. A general JWT library has to support the whole
/// algorithm registry, and that generality is where the classic
/// vulnerabilities live -- `alg: none`, and confusing an RS256 public key
/// for an HS256 shared secret. Neither is reachable here, because the
/// verifier never reads `alg` to decide what to do; it checks that the
/// header is exactly what this issuer produces.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::auth {

/// The claims SyncBox puts in an access token. Short by design: a token is
/// sent on every request, and anything in it is visible to anyone holding it.
struct AccessClaims {
    std::string subject;    ///< `sub` -- the user id.
    std::string device_id;  ///< `did` -- which device, so one can be revoked alone.
    std::string token_id;   ///< `jti` -- unique, for logging and future denylisting.
    std::int64_t issued_at{0};
    std::int64_t expires_at{0};
};

enum class JwtError {
    Malformed,        ///< Not three base64url segments, or not valid JSON.
    UnsupportedAlg,   ///< Anything but HS256, including `none`.
    BadSignature,
    Expired,
    NotYetValid,
    MissingClaim,
    WeakSecret,       ///< The signing key is too short to be safe.
};

std::string_view to_string(JwtError error);

/// Minimum signing-key length. HS256's security is bounded by the key, and a
/// short one is brute-forceable offline from a single captured token.
inline constexpr std::size_t kMinimumSecretLength = 32;

/// Signs @p claims into a compact-serialization JWT.
[[nodiscard]] Expected<std::string, JwtError> sign_access_token(const AccessClaims& claims,
                                                                std::string_view secret);

/// Verifies signature and expiry, and returns the claims.
///
/// @param now_unix Current time, passed in rather than read, so expiry logic
///                 is testable without waiting and without a fake clock.
/// @param leeway_seconds Tolerance for clock skew between issuer and verifier.
///
/// The signature is checked before anything in the payload is trusted, and
/// compared in constant time.
[[nodiscard]] Expected<AccessClaims, JwtError> verify_access_token(std::string_view token,
                                                                   std::string_view secret,
                                                                   std::int64_t now_unix,
                                                                   std::int64_t leeway_seconds = 30);

/// Reads the claims WITHOUT verifying anything. For logging a rejected
/// token only. Never use the result for an authorization decision.
[[nodiscard]] std::optional<AccessClaims> peek_unverified(std::string_view token);

// --- building blocks, exposed for testing -----------------------------------

[[nodiscard]] std::string base64url_encode(std::string_view data);
[[nodiscard]] std::optional<std::string> base64url_decode(std::string_view text);

/// Constant-time equality. Returns false immediately on a length mismatch,
/// which leaks only the length -- already visible on the wire.
[[nodiscard]] bool constant_time_equals(std::string_view a, std::string_view b);

}  // namespace syncbox::auth
