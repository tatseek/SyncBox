# Database migrations

Forward-only, numbered SQL migrations for the PostgreSQL server schema
(spec section 14.1).

Naming: `NNNN_short_description.sql`, applied in ascending order.

| File | What it does |
|---|---|
| `0001_initial_schema.sql` | The eleven tables, constraints and indexes described in [../docs/04-database/schema.md](../docs/04-database/schema.md), consolidating ADR-005 through ADR-009. |
| `0002_upload_session_results.sql` | Records what an upload session produced, so completing it twice returns one version rather than creating two (ADR-015). |
| `0003_upload_conflict_policy.sql` | Lets a session say what to do when its base turns out to be stale: refuse, or keep both copies (ADR-016). |
| `0004_sync_errors.sql` | Adds the `sync_errors` table, where clients report failures the user needs to see, deduplicated while open; and an index on `change_events` for the dashboard's account-wide activity feed (ADR-017). |

## Rules

Migrations are **forward-only**. There is no down-migration: reversing a schema
change on a database holding real file metadata is a restore, not a script.

Each applied migration's SHA-256 is stored in `schema_migrations`. Editing a
file that has already been applied stops the server at startup rather than
letting two databases claim the same schema version with different shapes. If
a migration is wrong, write the next one.

```powershell
syncbox-server migrate-status   # exit 0 up to date, 1 pending
syncbox-server migrate          # apply everything pending
```

Application takes a session advisory lock, so two servers starting at once
cannot apply the same migration twice.
