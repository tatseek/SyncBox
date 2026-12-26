# Database migrations

Forward-only, numbered SQL migrations for the PostgreSQL server schema
(spec section 14.1).

Naming: `NNNN_short_description.sql`, applied in ascending order.

The schema is not written yet. Four questions in
[../docs/06-engineering/spec-open-questions.md](../docs/06-engineering/spec-open-questions.md)
must be settled first, because each of them changes it:

- how renames are versioned (item 1)
- how the change-event cursor avoids gaps (item 2)
- the uniqueness index over active paths (item 3)
- the refresh-token table (item 4)
