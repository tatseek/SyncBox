#pragma once

/// @file
/// Retry classification and backoff (spec 17.2, 17.3).
///
/// Everything here is a pure function: no clock is read, no random number is
/// drawn, no socket is touched. The schedule a policy produces is therefore
/// fully determined by its arguments and can be asserted exactly, instead of
/// a test having to observe wall-clock delays and guess.

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace syncbox::net {

/// Bounded exponential backoff with jitter.
struct RetryPolicy {
    /// Total attempts including the first. 1 disables retrying.
    int max_attempts{4};

    std::chrono::milliseconds initial_delay{250};

    /// Ceiling for a single wait. Also caps a server-supplied `Retry-After`,
    /// so a broken or hostile server cannot park the client indefinitely.
    std::chrono::milliseconds max_delay{8000};

    double multiplier{2.0};

    /// Fraction of the computed delay that is randomised away, in [0, 1].
    /// 0.5 means the actual wait lands in [50%, 100%] of the nominal delay.
    ///
    /// Jitter is not decoration: without it, every client knocked offline by
    /// one server restart retries in lockstep and recreates the outage.
    double jitter{0.5};
};

/// Methods the client can issue.
enum class Method : std::uint8_t { Get, Post, Put, Patch, Delete, Head };

std::string_view to_string(Method method);

/// True when the method is idempotent by definition (RFC 9110 9.2.2), so
/// replaying it cannot create a second effect.
[[nodiscard]] bool is_idempotent(Method method);

/// True when a response status is worth retrying.
///
/// 408, 429 and 5xx other than 501 qualify: the request may simply not have
/// been processed. 4xx otherwise does not — a rejected path or a bad
/// credential will be rejected identically next time, and retrying it only
/// adds load and delays the error the user needs to see (spec 17.2).
[[nodiscard]] bool is_retryable_status(int status);

/// The wait before attempt number @p attempt, where the first retry is
/// attempt 2.
///
/// @param random01 A value in [0, 1). Supplied by the caller so the schedule
///                 is reproducible in a test; the client passes a real draw.
///
/// Growth is capped at max_delay *before* jitter is applied, so a long run of
/// failures cannot overflow the multiplication.
[[nodiscard]] std::chrono::milliseconds backoff_delay(const RetryPolicy& policy, int attempt,
                                                      double random01);

/// Parses a `Retry-After` header. Only the delay-seconds form is accepted;
/// the HTTP-date form is ignored, because honouring it needs a trusted clock
/// on both ends and a skewed one would produce an arbitrary wait.
///
/// Returns nullopt when absent, malformed, or negative.
[[nodiscard]] std::optional<std::chrono::milliseconds> parse_retry_after(std::string_view value);

/// Whether a request that failed in a retryable way may actually be replayed.
///
/// An idempotent method always may. A POST may only when it carries an
/// idempotency key, because replaying one without a key is how a timeout
/// turns into two uploads (spec 17.3).
[[nodiscard]] bool may_replay(Method method, bool has_idempotency_key);

}  // namespace syncbox::net
