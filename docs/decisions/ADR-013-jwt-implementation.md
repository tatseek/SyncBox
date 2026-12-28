# ADR-013: Writing the JWT implementation rather than taking a library

## Status

Accepted — 2026-12-28. Implemented in milestone M3/M4.

## Context

[ADR-008](ADR-008-authentication-and-token-lifecycle.md) specified HS256
access tokens. Implementing that meant either adding a JWT library
(`jwt-cpp` is the usual choice and is in vcpkg) or writing roughly 200 lines
over OpenSSL's HMAC.

Writing cryptographic code is normally the wrong instinct, and that deserves
stating plainly before the decision that follows.

## Decision

Write it, confined to [`jwt.cpp`](../../server/src/auth/jwt.cpp), on these
terms:

**No primitive is implemented here.** The only cryptography is a call to
OpenSSL's `HMAC(EVP_sha256(), ...)`. What this file contains is base64url,
JSON assembly, and comparison — encoding and plumbing, not algorithms. The
line that matters is: this project implements no cipher, no hash and no MAC.

**Exactly one algorithm, checked by equality rather than by dispatch.** The
verifier does not parse `alg` and choose a path. It compares the decoded
header against the exact bytes this issuer emits:

```cpp
constexpr std::string_view kHeaderJson = R"({"alg":"HS256","typ":"JWT"})";
if (*header != kHeaderJson) return Unexpected{JwtError::UnsupportedAlg};
```

This is the core of the argument. The two classic JWT vulnerabilities —
`alg: none`, and verifying an RS256 token's signature using the public key as
an HMAC secret — both require the verifier to take the token's word for which
algorithm to use. There is no such branch here, so neither is reachable.
A general-purpose library must support the algorithm registry, and that
generality is precisely where those CVEs have historically lived.

**Signature before payload, always.** Nothing in the claims is parsed until
the HMAC matches, and the comparison is constant-time.

**A minimum key length is enforced.** Signing or verifying with fewer than 32
bytes is refused outright, because HS256's security is bounded by the key and
a short one is brute-forceable offline from a single captured token.

## Alternatives considered

**`jwt-cpp`.** Mature, header-only, widely used, and would have taken an hour
instead of a day. The honest counterweight: it is another dependency to track
for advisories, it pulls in a larger surface than one algorithm needs, and
configuring it to accept *only* HS256 is itself a step that can be got wrong
— the same step this design removes by construction.

This is a close call and could reasonably have gone the other way. It went
this way because the scope is genuinely small, the dangerous generality is
the thing being avoided, and the result is auditable in one sitting.

**Opaque random session tokens in the database.** Simpler and revocable
instantly, with no signature logic at all. Rejected in ADR-008: it puts a
database read on every single request. Worth revisiting if the revocation
cache's staleness becomes a problem.

## Consequences

**The attack is tested, not assumed.** `test_jwt.cpp` forges an `alg: none`
token, an `HS512` token, and a token with a swapped payload and the original
signature; each is rejected, and the test names say which attack they
represent.

**A second algorithm means rewriting this**, not configuring it. That is the
intended trade: adding RS256 should be a deliberate change with its own
review, not a parameter.

**Base64url is ours, so it is tested as such** — every length remainder, the
URL-safe alphabet, rejection of standard-base64 `+`, `/` and `=` padding.
Accepting padded input would mean two encodings verify against one signature.

**This file deserves re-reading before any release.** It is the one place in
SyncBox where a subtle mistake is silently exploitable rather than noisily
broken.

## References

- [ADR-008](ADR-008-authentication-and-token-lifecycle.md) — token lifecycle
- RFC 7519 (JWT), RFC 7515 §10.7 and Appendix C (algorithm confusion, unpadded base64url)
- Specification §16.1 (authentication), §16.4 (secrets and logging)
