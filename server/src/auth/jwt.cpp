#include "syncbox/auth/jwt.hpp"

#include <array>
#include <cstring>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/hmac.h>

namespace syncbox::auth {
namespace {

constexpr std::string_view kAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/// The exact header this issuer emits. The verifier compares against this
/// rather than parsing `alg` and dispatching, so `alg: none` and algorithm
/// confusion are not reachable: a token whose header differs at all fails.
constexpr std::string_view kHeaderJson = R"({"alg":"HS256","typ":"JWT"})";

std::optional<int> decode_char(char c) {
    const std::size_t index = kAlphabet.find(c);
    if (index == std::string_view::npos) return std::nullopt;
    return static_cast<int>(index);
}

/// HMAC-SHA256 over @p message, returned as raw bytes.
std::optional<std::string> hmac_sha256(std::string_view key, std::string_view message) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;

    const unsigned char* result = HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                                       reinterpret_cast<const unsigned char*>(message.data()),
                                       message.size(), digest.data(), &length);

    if (result == nullptr || length == 0) return std::nullopt;
    return std::string{reinterpret_cast<const char*>(digest.data()), length};
}

}  // namespace

std::string_view to_string(JwtError error) {
    switch (error) {
        case JwtError::Malformed: return "malformed";
        case JwtError::UnsupportedAlg: return "unsupported_alg";
        case JwtError::BadSignature: return "bad_signature";
        case JwtError::Expired: return "expired";
        case JwtError::NotYetValid: return "not_yet_valid";
        case JwtError::MissingClaim: return "missing_claim";
        case JwtError::WeakSecret: return "weak_secret";
    }
    return "malformed";
}

std::string base64url_encode(std::string_view data) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);

    std::size_t i = 0;
    while (i + 2 < data.size()) {
        const auto a = static_cast<unsigned char>(data[i]);
        const auto b = static_cast<unsigned char>(data[i + 1]);
        const auto c = static_cast<unsigned char>(data[i + 2]);
        out.push_back(kAlphabet[a >> 2]);
        out.push_back(kAlphabet[((a & 0x03) << 4) | (b >> 4)]);
        out.push_back(kAlphabet[((b & 0x0F) << 2) | (c >> 6)]);
        out.push_back(kAlphabet[c & 0x3F]);
        i += 3;
    }

    // No '=' padding: base64url in JWT is unpadded (RFC 7515 Appendix C).
    if (i + 1 == data.size()) {
        const auto a = static_cast<unsigned char>(data[i]);
        out.push_back(kAlphabet[a >> 2]);
        out.push_back(kAlphabet[(a & 0x03) << 4]);
    } else if (i + 2 == data.size()) {
        const auto a = static_cast<unsigned char>(data[i]);
        const auto b = static_cast<unsigned char>(data[i + 1]);
        out.push_back(kAlphabet[a >> 2]);
        out.push_back(kAlphabet[((a & 0x03) << 4) | (b >> 4)]);
        out.push_back(kAlphabet[(b & 0x0F) << 2]);
    }

    return out;
}

std::optional<std::string> base64url_decode(std::string_view text) {
    if (text.size() % 4 == 1) return std::nullopt;  // Impossible length.

    std::string out;
    out.reserve(text.size() / 4 * 3);

    int buffer = 0;
    int bits = 0;
    for (char c : text) {
        const auto value = decode_char(c);
        if (!value) return std::nullopt;  // Including '=' and standard-base64 '+' or '/'.
        buffer = (buffer << 6) | *value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
        }
    }

    return out;
}

bool constant_time_equals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;

    // Accumulated as unsigned int, not unsigned char: the operands promote
    // to int before the XOR, so a narrower accumulator would be narrowing
    // every iteration. Still branch-free, which is the whole point here.
    unsigned int difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference |= static_cast<unsigned int>(static_cast<unsigned char>(a[i])) ^
                      static_cast<unsigned int>(static_cast<unsigned char>(b[i]));
    }
    return difference == 0;
}

Expected<std::string, JwtError> sign_access_token(const AccessClaims& claims,
                                                  std::string_view secret) {
    if (secret.size() < kMinimumSecretLength) {
        return Unexpected<JwtError>{JwtError::WeakSecret};
    }

    const nlohmann::json payload{
        {"sub", claims.subject},   {"did", claims.device_id},  {"jti", claims.token_id},
        {"iat", claims.issued_at}, {"exp", claims.expires_at},
    };

    const std::string signing_input =
        base64url_encode(kHeaderJson) + "." + base64url_encode(payload.dump());

    const auto signature = hmac_sha256(secret, signing_input);
    if (!signature) return Unexpected<JwtError>{JwtError::BadSignature};

    return signing_input + "." + base64url_encode(*signature);
}

Expected<AccessClaims, JwtError> verify_access_token(std::string_view token,
                                                     std::string_view secret, std::int64_t now_unix,
                                                     std::int64_t leeway_seconds) {
    if (secret.size() < kMinimumSecretLength) {
        return Unexpected<JwtError>{JwtError::WeakSecret};
    }

    const std::size_t first = token.find('.');
    if (first == std::string_view::npos) return Unexpected<JwtError>{JwtError::Malformed};
    const std::size_t second = token.find('.', first + 1);
    if (second == std::string_view::npos) return Unexpected<JwtError>{JwtError::Malformed};
    if (token.find('.', second + 1) != std::string_view::npos) {
        return Unexpected<JwtError>{JwtError::Malformed};
    }

    const std::string_view header_segment = token.substr(0, first);
    const std::string_view signature_segment = token.substr(second + 1);
    const std::string_view signing_input = token.substr(0, second);

    // The header must be byte-identical to what this issuer produces. This
    // is what makes `alg: none` and HS256/RS256 confusion unreachable: there
    // is no branch on the token's own claim about its algorithm.
    const auto header = base64url_decode(header_segment);
    if (!header) return Unexpected<JwtError>{JwtError::Malformed};
    if (*header != kHeaderJson) return Unexpected<JwtError>{JwtError::UnsupportedAlg};

    const auto expected = hmac_sha256(secret, signing_input);
    if (!expected) return Unexpected<JwtError>{JwtError::BadSignature};

    const auto provided = base64url_decode(signature_segment);
    if (!provided) return Unexpected<JwtError>{JwtError::Malformed};

    // Signature first: nothing in the payload is trusted until this passes.
    if (!constant_time_equals(*expected, *provided)) {
        return Unexpected<JwtError>{JwtError::BadSignature};
    }

    const auto payload_bytes = base64url_decode(token.substr(first + 1, second - first - 1));
    if (!payload_bytes) return Unexpected<JwtError>{JwtError::Malformed};

    const auto payload = nlohmann::json::parse(*payload_bytes, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) {
        return Unexpected<JwtError>{JwtError::Malformed};
    }

    for (const char* required : {"sub", "did", "jti", "iat", "exp"}) {
        if (!payload.contains(required)) return Unexpected<JwtError>{JwtError::MissingClaim};
    }
    if (!payload["exp"].is_number_integer() || !payload["iat"].is_number_integer()) {
        return Unexpected<JwtError>{JwtError::Malformed};
    }

    AccessClaims claims;
    claims.subject = payload["sub"].get<std::string>();
    claims.device_id = payload["did"].get<std::string>();
    claims.token_id = payload["jti"].get<std::string>();
    claims.issued_at = payload["iat"].get<std::int64_t>();
    claims.expires_at = payload["exp"].get<std::int64_t>();

    if (now_unix > claims.expires_at + leeway_seconds) {
        return Unexpected<JwtError>{JwtError::Expired};
    }
    if (now_unix + leeway_seconds < claims.issued_at) {
        return Unexpected<JwtError>{JwtError::NotYetValid};
    }

    return claims;
}

std::optional<AccessClaims> peek_unverified(std::string_view token) {
    const std::size_t first = token.find('.');
    if (first == std::string_view::npos) return std::nullopt;
    const std::size_t second = token.find('.', first + 1);
    if (second == std::string_view::npos) return std::nullopt;

    const auto payload_bytes = base64url_decode(token.substr(first + 1, second - first - 1));
    if (!payload_bytes) return std::nullopt;

    const auto payload = nlohmann::json::parse(*payload_bytes, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) return std::nullopt;

    AccessClaims claims;
    claims.subject = payload.value("sub", "");
    claims.device_id = payload.value("did", "");
    claims.token_id = payload.value("jti", "");
    claims.issued_at = payload.value("iat", std::int64_t{0});
    claims.expires_at = payload.value("exp", std::int64_t{0});
    return claims;
}

}  // namespace syncbox::auth
