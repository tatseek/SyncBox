# Database migrations

Forward-only, numbered SQL migrations for the PostgreSQL server schema
(spec section 14.1).

Naming: `NNNN_short_description.sql`, applied in ascending order.

No migrations written yet. The target schema is settled and documented in
[../docs/04-database/schema.md](../docs/04-database/schema.md), which
consolidates the decisions from ADR-005 through ADR-009; writing the migrations
is transcription rather than design.

That document also lists seven invariants the schema cannot enforce by itself,
each of which needs a test before M3 is complete.
