# ADR-010: HTTP transport and handler interface

## Status

Accepted — 2026-12-28. Implemented in milestone M2.

## Context

Milestone M2 introduces the server's HTTP surface. The specification fixes the
endpoints (§15) but not how they are served. Three decisions had to be made
before the first route existed, because each is expensive to reverse once
twenty endpoints depend on it:

1. Which HTTP library, and how far through the codebase it is allowed to
   spread.
2. What a route handler is, and therefore what a route test needs.
3. How failures are represented on the wire.

[ADR-001](ADR-001-language-and-framework.md) already chose Boost.Beast over
cpp-httplib and Crow, for the same reason it chose Boost.Asio: the client needs
asynchronous I/O anyway, and one event loop for both sides is less to learn and
less to get wrong than two. That part is settled. What was open is how much of
the server knows about it.

## Decision

**Boost.Beast is confined to one translation unit.** `server/src/http/server.cpp`
is the only file that includes it. Its interface,
[`server.hpp`](../../server/include/syncbox/http/server.hpp), names no Boost
type; the shared state is forward-declared as `detail::ServerState`.

**Handlers are `Response(const Request&)`**, over plain structs declared in
[`http_types.hpp`](../../server/include/syncbox/http/http_types.hpp). A handler
receives a decoded path, decoded query pairs, a case-insensitive header map,
the body as a string, and the router's captured path parameters. It cannot
reach the socket, so it cannot write a partial response or block the event
loop by accident.

**Routing is a separate, transport-free component.** `Router` matches
`/files/{fileId}/versions/{versionId}`-style patterns against decoded paths.
Three rules are load-bearing:

- A placeholder matches exactly one segment, never across `/`. A path
  parameter therefore cannot smuggle extra segments into a route, which is the
  shape most path-traversal bugs in routers take.
- A literal segment outranks a placeholder regardless of registration order,
  so `/files/search` is reachable even though `/files/{fileId}` is registered.
- Two routes that no request could tell apart are rejected at registration
  with `std::invalid_argument`, which stops the server at startup rather than
  picking one at random on the first request.

**One error shape, everywhere:**

```json
{ "error": { "code": "not_found", "message": "...", "request_id": "..." } }
```

`code` is stable and safe to branch on; `message` is for a human and may be
reworded. `internal_error` is the one failure a caller cannot describe: the
detail is logged and discarded, because a message built from an internal
exception is exactly how paths, SQL fragments and library versions reach
someone else's logs (§16.4).

**Every request carries a correlation id**, returned as `X-Request-Id` and
echoed inside error bodies, so a user reporting a failure can quote one token
that finds the matching log line. It is not a security token and is never used
as one.

## Alternatives considered

**Handlers taking Beast types directly.** One less layer, no copy of the body,
and full access to streaming — which chunk upload will eventually want. Rejected
for now because it makes every route test require a socket, and because it
would put Boost's include surface in every route file. The cost is real and
recorded under Consequences.

**A routing trie instead of a linear scan.** Faster, and the usual choice.
Rejected as premature: the route table is under fifty entries, matching is a
handful of string comparisons per request, and the linear version is short
enough to verify by reading. Worth revisiting only if a profile says so.

**RFC 7807 `application/problem+json`.** The standard error format. Rejected
because the one client is our own, `application/json` keeps the content type
uniform across every response, and the field names here are a strict subset of
what 7807 would carry — adopting it later is additive.

**A thread per connection.** Simpler to reason about. Rejected: the spec's
concurrency model (§17.4) is an event loop, and the client needs one regardless.

## Consequences

Route handlers are testable with no socket, which is why 27 router tests and
21 URL tests run in milliseconds and the integration suite only has to cover
what sockets actually add: keep-alive reuse, body limits, HEAD, parse errors,
graceful shutdown.

Swapping the HTTP library later means rewriting one file. That is cheap
insurance for a library whose Windows support is the least-tested part of the
stack.

**The body is fully buffered in memory before a handler runs.** `max_body_bytes`
defaults to 8 MiB, which fits one 4 MiB chunk (§12.2) and nothing like a whole
file; past it the server answers 413. This is adequate for chunked upload as
specified and inadequate for streaming a large body straight to disk. When
upload lands in M5, either chunks stay within this bound or this interface
grows a streaming variant — the single translation unit is what keeps that
change contained.

**HEAD is served by the GET handler** with the body discarded by the transport,
so the handler is unaware. `Content-Length` still describes the entity a GET
would return, per RFC 9110.

**Graceful shutdown is implemented but bounded.** `stop()` closes the acceptor,
closes connections sitting idle on a keep-alive read, then waits up to
`shutdown_grace` (5 s) for in-flight requests to finish before dropping them.
A request still running at the deadline is cut; this is logged.

**Loopback is the default bind address.** The service has no authentication
until M4, so binding `0.0.0.0` has to be deliberate.

## References

- Specification §15 (API design), §16.4 (secrets and logging), §17.4–17.5
  (concurrency and shutdown)
- [ADR-001](ADR-001-language-and-framework.md) — library selection
- RFC 9110 §9.3.2 (HEAD), §15.5.6 (405 and `Allow`)
