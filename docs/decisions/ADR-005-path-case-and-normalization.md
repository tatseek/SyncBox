# ADR-005: Logical path model, case handling and normalization

## Status

Accepted — 2026-12-27

## Context

Specification §14.1 defers case sensitivity: "Handle case sensitivity
consistently across supported platforms." It cannot be deferred, for two
reasons.

First, ADR-001 makes Windows the initial target. NTFS is **case-insensitive and
case-preserving**: a directory physically cannot contain both `README.md` and
`readme.md`. ext4 can. If the server accepts both as distinct logical files, the
first Windows client to sync that directory must silently drop one — a data-loss
path, which §25 forbids leaving unaddressed.

Second, the uniqueness index on `files` (open question 3) must be expressed over
*something*. Choosing that column is the same decision as choosing the case
rule, so the schema cannot be written until this is settled.

A logical path also has to survive a round trip between filesystems that
disagree about far more than case: Unicode normalization form, trailing dots and
spaces, reserved device names, and the set of legal characters.

## Decision

A logical path is stored in **two forms**, both derived at the point a path
enters the system:

| Form | Purpose |
|---|---|
| `relative_path` | Case-preserving, exactly as the user created it. Used for display and for materialising the file on disk. |
| `relative_path_normalized` | Case-folded and Unicode-normalized. Carries the uniqueness constraint. Never shown to users. |

Rules:

1. **Separator** — `/` always, in both forms. Windows `\` is converted on
   entry. The separator is a wire and storage detail, not a platform detail.
2. **Case folding** — the normalized form is case-folded. Two paths differing
   only by case are **the same logical file**. The first writer's casing is
   preserved in `relative_path`; a later write with different casing updates
   content but does not create a second file.
3. **Unicode form** — the normalized form is NFC. macOS has historically
   produced NFD, so without this the same filename arrives as two distinct byte
   sequences.
4. **Uniqueness** — enforced on `(sync_root_id, relative_path_normalized)`,
   as a partial index over `is_deleted = false` (open question 3).
5. **Rejected at the boundary** — absolute paths, `.` and `..` components,
   empty components, trailing dots or spaces in any component, Windows reserved
   device names (`CON`, `PRN`, `AUX`, `NUL`, `COM1`–`COM9`, `LPT1`–`LPT9`, with
   or without an extension), and characters illegal on Windows
   (`< > : " | ? *` and control characters 0–31).

Validation lives in `shared/`, not in the client, because §16.1 forbids trusting
client-supplied input: the server re-validates every path it receives.

### Deliberate limitation in the first implementation

Case folding is **ASCII-only** for now, and NFC normalization is **not yet
applied**. Both require Unicode tables; doing them properly means a dependency
such as ICU, which is a decision of its own and is not worth taking before there
is a server to validate against.

This is recorded in code as an explicit limitation with tests that pin the
current behaviour, including tests that document what does *not* yet work. It
must be resolved before any non-ASCII filename is treated as production-ready;
until then the system is correct for ASCII paths and under-normalizes others —
it may create two logical files where one was intended. It will not lose data.

## Alternatives considered

- **Case-sensitive paths, as on Linux.** Simplest model and matches the
  specification's Linux-first assumption. Rejected: guarantees data loss on the
  primary target platform.
- **Case-insensitive, fold on storage, discard original casing.** Removes the
  second column. Rejected: users notice when `MyProject` comes back as
  `myproject`, and the specification's §12.4 safe-application flow assumes the
  destination name is the one the user chose.
- **Let each sync root declare its own case sensitivity.** Most faithful to the
  underlying filesystems, and what some commercial products do. Rejected as too
  much machinery for a first release — it makes every path comparison depend on
  loading root configuration first.
- **Normalize only on the server.** Rejected: the client must detect locally
  that `README.md` and `readme.md` collide, before uploading, or it will send
  work the server can only reject.

## Consequences

**Improves**

- The collision is detected once, at the boundary, in code both client and
  server share.
- The uniqueness index has an unambiguous column to sit on, unblocking the
  schema.
- Rejecting Windows-hostile names up front means the Linux client cannot create
  files the Windows client is unable to materialise.

**Becomes more complex**

- Every path is stored twice, and the two must be derived together or they
  drift. They are therefore produced by one constructor and the normalized form
  is not separately settable.
- A rename that only changes case (`readme.md` → `README.md`) is **not** a
  content change and does not create a file version. It updates
  `relative_path`. Open question 1 (how renames are versioned) must account for
  this case.
- Paths legal on Linux are rejected: a file named `a:b` or `aux.txt` cannot be
  synchronized. This is intentional and must be surfaced as a clear,
  actionable error rather than a silent skip (§FR-04).
- ASCII-only folding is a known gap, tracked above.

## References

- `docs/PROJECT_SPECIFICATION.md` §11.1, §14.1, §16.2, §25, FR-04
- `docs/06-engineering/spec-open-questions.md` items 1, 3, 7
- `shared/include/syncbox/models/relative_path.hpp`
