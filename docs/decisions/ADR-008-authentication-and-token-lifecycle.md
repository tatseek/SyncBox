# ADR-008: Authentication, token lifecycle and device revocation

## Status

Accepted — 2026-12-28

## Context

FR-01 says tokens "can expire and be revoked". FR-02 says "a user can revoke a
device". §15.1 defines `/auth/refresh` and `/auth/logout`. §16.1 asks for
"short-lived access tokens and a deliberate refresh/revocation design".

The schema in §14.1 contains **no table** supporting any of it. There is
nowhere to record an issued refresh token, so revocation is unimplementable as
specified, and `/auth/refresh` has nothing to validate against.

A second question follows: revocation is only meaningful if it takes effect.
A stateless access token cannot be withdrawn before it expires, so the choice
of access-token format decides whether FR-02 is actually satisfied or merely
claimed.

## Decision

### Passwords

Argon2id, as §16.1 requires, via the `argon2` library already in `vcpkg.json`.
Parameters are stored alongside the hash so they can be raised later without
invalidating existing passwords.

### Access tokens: short-lived JWT, checked against device state

A JWT with a 15-minute lifetime, carrying `sub` (user id), `did` (device id),
`iat`, `exp` and `jti`. Signed with HS256 using a secret from the environment
(§16.4 — never committed).

On every authenticated request the server checks that the device is not
revoked, against an in-memory map invalidated when a revocation happens. That
makes revocation effective immediately while costing a hash lookup rather than
a database round trip.

### Refresh tokens: stored, hashed, rotated

```sql
CREATE TABLE refresh_tokens (
    id          UUID        PRIMARY KEY,
    user_id     UUID        NOT NULL REFERENCES users(id)   ON DELETE CASCADE,
    device_id   UUID        NOT NULL REFERENCES devices(id) ON DELETE CASCADE,
    token_hash  CHAR(64)    NOT NULL UNIQUE,   -- SHA-256 of a 256-bit random token
    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at  TIMESTAMPTZ NOT NULL,
    revoked_at  TIMESTAMPTZ NULL,
    replaced_by UUID        NULL REFERENCES refresh_tokens(id)
);

CREATE INDEX refresh_tokens_device_idx ON refresh_tokens (device_id)
    WHERE revoked_at IS NULL;
```

Only the **hash** is stored. A leaked database therefore does not yield usable
tokens, for the same reason passwords are hashed. Tokens are 256 bits from a
cryptographic source, so a plain SHA-256 is sufficient — unlike a password,
there is no low-entropy guess to accelerate.

Refresh **rotates**: each use issues a new token, sets `replaced_by` on the old
one, and revokes it. Refresh tokens live 30 days.

### Reuse of a rotated token is treated as theft

If a token that already has `replaced_by` set is presented, two parties hold
it: the legitimate client and an attacker. The server cannot tell which is
which, so it revokes **the whole rotation chain and the device**, forcing a
fresh login. This is the standard OAuth 2.0 refresh-token-rotation response and
it is the reason to rotate at all.

### Revocation paths

| Action | Effect |
|---|---|
| `DELETE /devices/{id}` | `devices.revoked_at` set; cache invalidated; refresh tokens revoked |
| `POST /auth/logout` | that device's refresh tokens revoked |
| Reuse detected | chain revoked **and** device revoked |
| Password change | all refresh tokens for the user revoked |

## Alternatives considered

- **Opaque access tokens validated in the database on every request.**
  Revocation is inherently immediate and there is no signing key to protect.
  Rejected: it puts a database round trip in front of every request, including
  every chunk upload, which is the hot path of the whole system.
- **Plain JWT with no revocation check.** Fastest, and common. Rejected: a
  revoked device keeps working until its token expires, which does not satisfy
  FR-02 in any honest reading.
- **Long-lived access tokens with a denylist.** Rejected: a denylist grows
  without bound and must be consulted anyway, so it has the cost of the
  revocation check without the benefit of short expiry.
- **Storing refresh tokens in plaintext.** Rejected for the obvious reason;
  noted only because the schema would otherwise look simpler.

## Consequences

**Improves**

- FR-01 and FR-02 become implementable rather than aspirational.
- Token theft is detectable, not merely survivable.
- No credential material is recoverable from a database dump.

**Becomes more complex**

- The revocation cache is **per process**. With more than one server instance,
  a revocation on one is invisible to the others until their caches expire.
  The first release runs a single instance (§21), so this is correct today and
  wrong the moment it is scaled. Multi-instance deployment needs a shared
  invalidation channel, and that must be solved before horizontal scaling, not
  after. Recorded here so it is not discovered in production.
- The 15-minute access-token lifetime is a trade-off, not a law. Shorter means
  more refresh traffic; longer widens the window if the cache check is ever
  bypassed.
- Rotation means a client that loses the response to a refresh has an unusable
  token and must log in again. Acceptable, and preferable to tolerating reuse.
- The signing secret becomes a deployment input that must exist before the
  server starts, and rotating it invalidates every access token at once.

## References

- `docs/PROJECT_SPECIFICATION.md` FR-01, FR-02, §15.1, §16.1, §16.4, §21
- `docs/06-engineering/spec-open-questions.md` item 4
