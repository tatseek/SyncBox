#include <gtest/gtest.h>

#include "syncbox/net/retry.hpp"

using namespace std::chrono_literals;
using syncbox::net::backoff_delay;
using syncbox::net::is_idempotent;
using syncbox::net::is_retryable_status;
using syncbox::net::may_replay;
using syncbox::net::Method;
using syncbox::net::parse_retry_after;
using syncbox::net::RetryPolicy;

namespace {

/// Jitter off, so the schedule is exact and the growth curve is what is
/// actually being asserted.
RetryPolicy deterministic() {
    RetryPolicy policy;
    policy.initial_delay = 100ms;
    policy.max_delay = 10000ms;
    policy.multiplier = 2.0;
    policy.jitter = 0.0;
    return policy;
}

}  // namespace

TEST(RetryClassification, IdempotentMethods) {
    EXPECT_TRUE(is_idempotent(Method::Get));
    EXPECT_TRUE(is_idempotent(Method::Put));
    EXPECT_TRUE(is_idempotent(Method::Delete));
    EXPECT_TRUE(is_idempotent(Method::Head));
}

TEST(RetryClassification, NonIdempotentMethods) {
    EXPECT_FALSE(is_idempotent(Method::Post));
    // PATCH depends on the patch document, which this layer cannot inspect.
    EXPECT_FALSE(is_idempotent(Method::Patch));
}

TEST(RetryClassification, TransientStatusesAreRetryable) {
    EXPECT_TRUE(is_retryable_status(408));
    EXPECT_TRUE(is_retryable_status(429));
    EXPECT_TRUE(is_retryable_status(500));
    EXPECT_TRUE(is_retryable_status(502));
    EXPECT_TRUE(is_retryable_status(503));
    EXPECT_TRUE(is_retryable_status(504));
}

TEST(RetryClassification, PermanentFailuresAreNotRetried) {
    // Spec 17.2: retrying these only adds load and delays the real error.
    EXPECT_FALSE(is_retryable_status(400));
    EXPECT_FALSE(is_retryable_status(401));
    EXPECT_FALSE(is_retryable_status(403));
    EXPECT_FALSE(is_retryable_status(404));
    EXPECT_FALSE(is_retryable_status(409));
    EXPECT_FALSE(is_retryable_status(413));
    EXPECT_FALSE(is_retryable_status(422));
}

TEST(RetryClassification, SuccessIsNotRetryable) {
    EXPECT_FALSE(is_retryable_status(200));
    EXPECT_FALSE(is_retryable_status(201));
    EXPECT_FALSE(is_retryable_status(204));
}

TEST(RetryClassification, NotImplementedIsPermanent) {
    // 501 is in the 5xx range but means "this server never will".
    EXPECT_FALSE(is_retryable_status(501));
}

TEST(Backoff, FirstAttemptDoesNotWait) {
    EXPECT_EQ(backoff_delay(deterministic(), 1, 0.0), 0ms);
}

TEST(Backoff, GrowsGeometrically) {
    const auto policy = deterministic();
    EXPECT_EQ(backoff_delay(policy, 2, 0.0), 100ms);
    EXPECT_EQ(backoff_delay(policy, 3, 0.0), 200ms);
    EXPECT_EQ(backoff_delay(policy, 4, 0.0), 400ms);
    EXPECT_EQ(backoff_delay(policy, 5, 0.0), 800ms);
}

TEST(Backoff, IsCappedAtMaxDelay) {
    auto policy = deterministic();
    policy.max_delay = 500ms;

    EXPECT_EQ(backoff_delay(policy, 4, 0.0), 400ms);
    EXPECT_EQ(backoff_delay(policy, 5, 0.0), 500ms);
    EXPECT_EQ(backoff_delay(policy, 50, 0.0), 500ms);
}

TEST(Backoff, VeryLateAttemptDoesNotOverflow) {
    // Multiplying out 1000 attempts would overflow long before the cap if the
    // ceiling were applied only at the end.
    auto policy = deterministic();
    policy.max_delay = 8000ms;
    const auto delay = backoff_delay(policy, 1000, 0.0);

    EXPECT_EQ(delay, 8000ms);
    EXPECT_GE(delay.count(), 0);
}

TEST(Backoff, JitterOnlySubtracts) {
    auto policy = deterministic();
    policy.jitter = 0.5;

    // Nominal for attempt 3 is 200 ms; jitter removes up to half.
    EXPECT_EQ(backoff_delay(policy, 3, 0.0), 200ms);   // no reduction
    EXPECT_EQ(backoff_delay(policy, 3, 1.0), 100ms);   // maximum reduction
    EXPECT_EQ(backoff_delay(policy, 3, 0.5), 150ms);
}

TEST(Backoff, JitterNeverProducesANegativeOrExcessiveDelay) {
    auto policy = deterministic();
    policy.jitter = 1.0;

    for (double r = 0.0; r <= 1.0; r += 0.1) {
        const auto delay = backoff_delay(policy, 4, r);
        EXPECT_GE(delay.count(), 0);
        EXPECT_LE(delay, 400ms);
    }
}

TEST(Backoff, OutOfRangeRandomIsClamped) {
    auto policy = deterministic();
    policy.jitter = 0.5;

    EXPECT_EQ(backoff_delay(policy, 3, -5.0), 200ms);
    EXPECT_EQ(backoff_delay(policy, 3, 5.0), 100ms);
}

TEST(Backoff, MultiplierBelowOneIsTreatedAsNoGrowth) {
    auto policy = deterministic();
    policy.multiplier = 0.1;  // Would otherwise shrink the delay each attempt.

    EXPECT_EQ(backoff_delay(policy, 2, 0.0), 100ms);
    EXPECT_EQ(backoff_delay(policy, 5, 0.0), 100ms);
}

TEST(RetryAfter, ParsesDelaySeconds) {
    EXPECT_EQ(parse_retry_after("120"), 120000ms);
    EXPECT_EQ(parse_retry_after("0"), 0ms);
    EXPECT_EQ(parse_retry_after("  5  "), 5000ms);
}

TEST(RetryAfter, RejectsHttpDateForm) {
    // Honouring a date needs a trusted clock at both ends; a skewed one would
    // produce an arbitrary wait.
    EXPECT_FALSE(parse_retry_after("Wed, 21 Oct 2026 07:28:00 GMT").has_value());
}

TEST(RetryAfter, RejectsMalformedValues) {
    EXPECT_FALSE(parse_retry_after("").has_value());
    EXPECT_FALSE(parse_retry_after("   ").has_value());
    EXPECT_FALSE(parse_retry_after("abc").has_value());
    EXPECT_FALSE(parse_retry_after("12abc").has_value());
    EXPECT_FALSE(parse_retry_after("1.5").has_value());
    EXPECT_FALSE(parse_retry_after("-5").has_value());
}

TEST(Replay, IdempotentMethodsAlwaysReplayable) {
    EXPECT_TRUE(may_replay(Method::Get, false));
    EXPECT_TRUE(may_replay(Method::Put, false));
    EXPECT_TRUE(may_replay(Method::Delete, false));
    EXPECT_TRUE(may_replay(Method::Head, false));
}

TEST(Replay, PostNeedsAnIdempotencyKey) {
    // Spec 17.3: replaying a keyless POST is how one timeout becomes two
    // uploads.
    EXPECT_FALSE(may_replay(Method::Post, false));
    EXPECT_TRUE(may_replay(Method::Post, true));
}

TEST(Replay, PatchNeedsAnIdempotencyKey) {
    EXPECT_FALSE(may_replay(Method::Patch, false));
    EXPECT_TRUE(may_replay(Method::Patch, true));
}

TEST(MethodNames, AreTheWireSpelling) {
    EXPECT_EQ(syncbox::net::to_string(Method::Get), "GET");
    EXPECT_EQ(syncbox::net::to_string(Method::Post), "POST");
    EXPECT_EQ(syncbox::net::to_string(Method::Put), "PUT");
    EXPECT_EQ(syncbox::net::to_string(Method::Patch), "PATCH");
    EXPECT_EQ(syncbox::net::to_string(Method::Delete), "DELETE");
    EXPECT_EQ(syncbox::net::to_string(Method::Head), "HEAD");
}
