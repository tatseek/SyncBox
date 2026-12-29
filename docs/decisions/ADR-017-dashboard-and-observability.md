# ADR-017: The dashboard — what the server tells it, and what it is allowed to do

## Status

Accepted.

## Context

M6 (spec numbering) is the web dashboard: a browser interface for watching
an account that is otherwise invisible. FR-08 asks for devices and their
status, file metadata and recent activity, version history, and
synchronization errors. Spec 20 adds an overview with storage usage, and
restore actions on the versions page.

Most of that reads tables the server already has. Three things did not
exist at all, and each raised a question worth recording.

1. **Synchronization errors have nowhere to live.** The engine logs a
   failure and moves on (ADR-016). A log line on a machine the user is not
   sitting at answers nothing, and "is anything stuck?" is the main reason
   someone opens a dashboard at all.
2. **Activity has no total order.** `change_events` is keyed by
   `(sync_root_id, event_seq)`, and the counter is per root by design
   (ADR-006). An account-wide feed newest-first has no single column to
   page on.
3. **Restore has no defined meaning.** Spec 20 lists it; nothing says
   whether it rewinds history or extends it.

A fourth question was forced by the browser rather than the spec: the
dashboard runs on its own origin in development, and the API had no CORS
of any kind.

## Decision

### Clients report their own failures, and the rows are deduplicated

A new `sync_errors` table (migration 0004), written through
`POST /api/v1/errors`. The reporting device comes from the access token,
never from the body, so a client cannot file its failures against another
machine.

Rows are deduplicated while open, on
`(user, device, root, path, operation, kind)`, with `attempts` counting
repeats. A device retrying a doomed upload every few seconds would
otherwise write thousands of rows and bury the one error worth reading;
instead the page shows one row saying it has now failed four hundred
times, which is both smaller and more informative.

The unique index is declared `NULLS NOT DISTINCT`. Three of those columns
are nullable — a pull failure names no path, an unauthenticated one names
no root — and under PostgreSQL's default semantics `null <> null`, so
every such report would be a distinct row and the deduplication would
silently fail exactly where it is needed most.

The same endpoint closes an error: `"status": "recovered"` resolves the
open row matching an operation that has since succeeded. The client that
reported the problem is the one that knows it is over, and without this
the page would fill with stale failures that nobody can tell apart from
live ones.

A resolved row is never reopened. The partial index covers only unresolved
rows, so the same failure happening again after the user dealt with it
opens a fresh row with a fresh count. Resurrecting the old one would
rewrite the history of something they already acted on.

### Activity pages on a three-part keyset cursor

`(created_at, sync_root_id, event_seq)`, compared as a row against the
same triple the `ORDER BY` uses, and handed to the client as an opaque
`next` object.

Timestamp alone is not unique. `event_seq` alone does not order across
roots. An `OFFSET` would be simpler and would quietly skip or repeat rows
whenever a sync lands between two page requests — which, on a page about
synchronization, is not a rare case but the expected one.

The cursor carries microseconds rather than seconds, because that is what
PostgreSQL stores. Rounding the boundary row's timestamp to a second
places it on the wrong side of the comparison and drops up to a second of
history at every page break. The timestamp is rebuilt in SQL by integer
arithmetic on an interval rather than `to_timestamp()`, which takes a
double and reintroduces the same rounding.

Pages are fetched one row over the limit, so `has_more` is a fact rather
than the inference that a full page implies another — wrong precisely when
the last page is exactly full.

### Restore appends; it never rewinds

`POST /api/v1/files/{id}/restore` creates a **new** version carrying the
chosen version's content, with the current version as its base. The
versions in between are kept.

Deleting them would make restore a destructive action sitting one click
away from a history page, and an accidental restore would become the one
mistake this system cannot undo. Appending means restoring is itself
undoable, by restoring again.

No bytes move. The old version's blob is still stored and still referenced,
so a restore costs one reference and one row (ADR-009). The event it emits
is an ordinary `update`: to every other device this is new content at a
known path, which is what an update already means, and a `restore` event
type would mean teaching every client a fourth way to do what it can
already do.

### CORS is an explicit allowlist, off by default

`ServerConfig::allowed_origins`, empty unless `--allow-origin` says
otherwise, matched exactly and never reflected or wildcarded.

The API answers with an account's entire file index, so the set of pages
allowed to read it has to be named rather than guessed. The headers go on
every response including failures: a 401 the browser blocks is a 401 the
dashboard cannot report, leaving the user with an unexplained network
error instead of "your session expired".

In development the Vite dev server proxies `/api` instead, so the common
case involves no CORS at all. The flag exists for the other case — pointing
the app at a server elsewhere — and for that case only.

### The dashboard holds its access token in memory

The access token lives in a module variable; only the refresh token goes to
`localStorage`.

Keeping the short-lived credential out of storage means a reload cannot
hand it to anything, and the stored one is the token the server already
rotates and burns on reuse (ADR-008). The alternative — no storage at all —
would make every page reload a login, which is not a trade a dashboard can
make. Refreshes are shared through a single in-flight promise: several
requests meeting a 401 together would otherwise each rotate the token, and
the server treats a reused refresh token as a leak and revokes the device,
so that race would sign the user out rather than keep them in.

### The dashboard registers as a device

Signing in registers the browser under the name `dashboard`. The server has
no notion of a caller that is not a device — a token belongs to one — and
inventing a second kind of principal for a read-only client would touch
every authorization path for no gain. The cost is a row on the devices
page, which is honest: the browser can read the account, so it should be
revocable like anything else that can.

## Consequences

The dashboard shows an account's real state and can act on it in exactly
three ways: restore a version, revoke a device, and dismiss an error.
Everything else is read-only, which keeps spec 20's rule that it must not
become a substitute for the client.

Deduplication savings are visible, because `stored_bytes` and
`logical_bytes` are reported separately. This is the only place a user ever
sees that ADR-009 is doing anything.

What is deliberately not here:

- **No live updates.** The pages fetch on navigation; there is no polling
  and no WebSocket, because `/events` does not exist (ADR-016). A user
  watching a sync refreshes.
- **No file content.** The dashboard shows metadata and hashes, never
  bytes. Downloading through it would need the blob endpoint and a
  content-disposition story that the C++ client already has.
- **No account management** beyond signing out: no password change, no
  email change, no account deletion. Those are endpoints the server does
  not have, not pages the dashboard is missing.
- **No sync root creation.** The client creates one on first run, which is
  the only moment the name matters.
- **The client does not yet report errors.** The endpoint, the table and
  the page are all live and tested, but `sync::Engine` still only logs.
  Wiring it in is a small change to `drain()` and belongs with the next
  piece of client work rather than with the dashboard.
- **Last-seen is only stamped on token refresh.** A device synchronizing
  steadily with a valid access token does not update it, so the devices
  page can show a last-seen older than the device's own activity. The
  activity feed is the accurate answer to "is this machine working", and
  it is on the page next to it.
