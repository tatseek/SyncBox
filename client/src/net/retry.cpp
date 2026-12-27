#include "syncbox/net/retry.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>

namespace syncbox::net {

std::string_view to_string(Method method) {
    switch (method) {
        case Method::Get:    return "GET";
        case Method::Post:   return "POST";
        case Method::Put:    return "PUT";
        case Method::Patch:  return "PATCH";
        case Method::Delete: return "DELETE";
        case Method::Head:   return "HEAD";
    }
    return "GET";
}

bool is_idempotent(Method method) {
    switch (method) {
        case Method::Get:
        case Method::Put:
        case Method::Delete:
        case Method::Head:
            return true;
        case Method::Post:
        case Method::Patch:
            // PATCH is not idempotent in general: whether it is depends on the
            // patch document, which this layer cannot inspect.
            return false;
    }
    return false;
}

bool is_retryable_status(int status) {
    if (status == 408 || status == 429) return true;
    // 501 is a permanent "this server does not implement it".
    if (status == 501) return false;
    return status >= 500 && status < 600;
}

std::chrono::milliseconds backoff_delay(const RetryPolicy& policy, int attempt, double random01) {
    if (attempt <= 1) return std::chrono::milliseconds{0};

    const double multiplier = std::max(1.0, policy.multiplier);
    const double initial = static_cast<double>(policy.initial_delay.count());
    const double ceiling = static_cast<double>(policy.max_delay.count());

    // Cap before multiplying out: a long failure run would otherwise overflow
    // long before it reached the attempt limit.
    double nominal = initial;
    for (int i = 2; i < attempt && nominal < ceiling; ++i) nominal *= multiplier;
    nominal = std::min(nominal, ceiling);

    const double fraction = std::clamp(policy.jitter, 0.0, 1.0);
    const double clamped_random = std::clamp(random01, 0.0, 1.0);

    // Jitter removes between 0 and `fraction` of the delay, never adds: the
    // nominal value is the ceiling a caller reasoned about.
    const double jittered = nominal * (1.0 - fraction * clamped_random);

    return std::chrono::milliseconds{static_cast<long long>(std::llround(jittered))};
}

std::optional<std::chrono::milliseconds> parse_retry_after(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    if (value.empty()) return std::nullopt;

    long long seconds = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    const auto result = std::from_chars(begin, end, seconds);

    // Must consume the whole field: "120abc" and an HTTP-date both fail here.
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    if (seconds < 0) return std::nullopt;

    return std::chrono::milliseconds{seconds * 1000};
}

bool may_replay(Method method, bool has_idempotency_key) {
    return is_idempotent(method) || has_idempotency_key;
}

}  // namespace syncbox::net
