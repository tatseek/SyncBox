# ADR-011: Client retry and idempotency

## Status

Accepted — 2026-12-28. Implemented in milestone M2.

## Context

The specification asks for bounded exponential backoff with jitter (§17.2) and
a stable operation id so that replaying after a timeout cannot duplicate work
(§17.3). Both are one sentence in the spec and several decisions in practice.

The hard case is specific. A client uploads a chunk, the connection drops
before the response arrives, and the client cannot tell which happened:

- the request never reached the server, so retrying is free; or
- the server processed it and the *response* was lost, so retrying does it
  twice.

For a file synchronizer, doing it twice means a duplicate version — exactly
the corruption §17.3 exists to prevent.

## Decision

**A non-2xx response is a `Response`, not an error.** Only a failure to obtain
a response at all is a `TransportError`. These are different situations —
"the server said no" versus "there was no server" — and collapsing them into
one error type pushes the distinction into every call site.

**Retry is gated on two independent questions, both of which must be yes:**

1. *Is the failure transient?* 408, 429 and 5xx except 501 are. Other 4xx are
   not: a rejected path or a bad credential will be rejected identically next
   time, and retrying only adds load while delaying the error the user needs
   to see.
2. *May this request be replayed?* GET, PUT, DELETE and HEAD always may, being
   idempotent by definition (RFC 9110 9.2.2). POST and PATCH may only when the
   caller supplied an idempotency key.

A keyless POST that fails transiently is therefore returned as it failed. The
client does not guess. `post_json()` takes the key as a required parameter
rather than an optional one, so the unsafe case cannot be reached by
forgetting an argument.

PATCH is treated as non-idempotent. Whether a given patch is idempotent
depends on the patch document, which this layer cannot inspect.

**Jitter only subtracts.** The computed delay is the ceiling a caller
reasoned about; jitter removes up to `jitter` of it. Jitter is not decoration:
without it every client knocked offline by one server restart retries in
lockstep and recreates the outage it was waiting out.

**The exponential is capped before it is multiplied out**, not after, so a long
failure run cannot overflow on its way to a bound it would have hit anyway.

**`Retry-After` is honoured but clamped** to `max_delay`, and only in its
delay-seconds form. The HTTP-date form is ignored: acting on it requires a
trusted clock at both ends, and a skewed one yields an arbitrary wait. The
clamp means a broken or hostile server cannot park the client indefinitely.

**The client is blocking.** §17.4 asks for an event loop for network I/O and
also provides for a bounded worker pool for blocking work; this takes the
second. The sync engine is a serialized state machine per file and its calls
are naturally sequential — upload a chunk, check the result, upload the next.
As callbacks that becomes a chain whose retry and error paths are hard to
follow. Timeouts are still enforced by Asio, so a blocking call cannot hang.

## Alternatives considered

**Retrying every POST.** Simplest, and what a naive client does. Rejected: it
is precisely the duplicate-version bug in §17.3.

**Never retrying any POST.** Safe but needlessly fragile — chunk upload across
a flaky link would fail constantly when the operation is in fact replayable.
The idempotency key is what makes the difference, so the key is what the
decision keys on.

**An async callback or coroutine client.** A better fit for many concurrent
transfers, and where this will likely end up if throughput demands it. Rejected
now because the caller does not exist yet: designing its concurrency model
before writing it would be guessing.

**Full jitter (`random * delay`, per the AWS architecture blog).** Spreads
retries better. Rejected because it makes the effective delay unpredictable in
both directions, and a test can then only assert a range. Decorrelated jitter
is worth revisiting with real contention data.

## Consequences

The retry logic is a set of pure functions in
[`retry.hpp`](../../client/include/syncbox/net/retry.hpp) — no clock is read,
no random number is drawn, no socket is touched. A policy's schedule is fully
determined by its arguments, so the 21 unit tests assert exact millisecond
values rather than observing wall-clock delays and guessing. This is the same
discipline that made the event debouncer testable.

**The client is not thread-safe.** It owns one connection; two threads sharing
it would interleave on the wire. One client per worker, or guard it.

**Responses are fully buffered**, capped at `max_response_bytes` (16 MiB).
File content is not fetched through this path: §12.4 requires downloading to a
temporary file and verifying before rename, which means streaming to disk.
That path is built in M5.

**A retry is invisible to the caller** except through `Response::attempts` and
`ClientStats`. Both are exposed so that a sync run can report how much of its
time went to retrying rather than working.

## References

- Specification §17.2 (retry policy), §17.3 (idempotency), §17.4 (concurrency)
- [ADR-010](ADR-010-http-transport-and-handler-interface.md) — the server side
- RFC 9110 §9.2.2 (idempotent methods), §10.2.3 (`Retry-After`)
