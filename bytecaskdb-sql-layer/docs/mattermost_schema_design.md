# Loading Mattermost's schema

Status: **design, approved by the owner on 2026-12-08.** Phase 2 of the
Mattermost plan (#889). Built: 2a, cast `DEFAULT`s and `EXISTS` in a
select list (`frontend_design.md`, *The dialect*) and
`information_schema.tables` and `.columns` (`catalog_design.md`, *System
relations*); 2b, enum types (`types_design.md`, *Enums*); 2c, partial
indexes (`catalog_design.md`, *Partial indexes*); 2d, indexes on
`lower(col)` (`catalog_design.md`, *Expression indexes*), which the
planner does not read yet (#942); 2f, array columns of `text` and
`varchar(n)` (`types_design.md`, *Arrays*). Nothing else here is built.

## What Mattermost does at startup

Mattermost creates its schema with `morph`, which runs its numbered
migrations (`server/channels/db/migrations/postgres/*.up.sql`) and records
each in `db_migrations (version bigint PRIMARY KEY, name varchar)`. A
migration whose version is in that table is skipped. Before the migrations
Mattermost reads:

- `SHOW server_version_num` and `SHOW default_text_search_config` (phase 1,
  built);
- `SELECT EXISTS (SELECT 1 FROM information_schema.tables WHERE
  LOWER(table_name) = $1 AND table_schema = current_schema())`, for
  `db_migrations` and `systems`;
- `SELECT EXISTS (SELECT 1 FROM db_migrations WHERE Version >= $1)` and a
  row-value `IN` on `db_migrations` (phase 1c, built);
- `COALESCE(character_maximum_length, 0) FROM information_schema.columns`
  for the sizes of `posts.message`, `drafts.message` and
  `scheduledposts.message`.

`morph`'s own statements (`CREATE TABLE IF NOT EXISTS db_migrations …`, its
mutex table `db_lock`, `SELECT CURRENT_SCHEMA()`, `CURRENT_DATABASE()`)
already run on the layer.

The migrations themselves don't: 62 are PL/pgSQL `DO` blocks, others use
`CREATE INDEX CONCURRENTLY`, `ALTER COLUMN … TYPE`, `ALTER TYPE … ADD VALUE`
and `DROP CONSTRAINT`. Running them is not the goal of this phase.

## The approach: a flattened schema and a filled `db_migrations`

The layer ships the schema Mattermost's migrations end in, as one script,
with `db_migrations` filled with every migration of that release. Loaded
into an empty database before Mattermost's first start, it makes `morph`
skip every migration, and Mattermost starts on the schema it expects.

The script is generated, not written by hand:

1. Run the release's migrations on PostgreSQL 17 (`scripts/` gets the
   generator; CI doesn't run it).
2. `pg_dump --schema-only`, plus `SELECT version, name FROM db_migrations`.
3. Rewrite the dump into statements the layer takes, without changing what
   the schema means: primary keys, `UNIQUE` and foreign keys from
   `ALTER TABLE ONLY … ADD CONSTRAINT` moved into their `CREATE TABLE`;
   the dump's `SET` lines and `set_config('search_path', …)` dropped (each
   sets what the layer already does).
4. Check in the result under `bytecaskdb-sql-layer/compat/mattermost/`, named
   by the release (`v11.11.5`, the latest today), with the generator.

The rewrite moves statements; it never drops a column, a constraint or a
unique index. Two kinds of object are left out until their phase, and the
script says so in a comment at each:

- **GIN indexes** (12): ten `to_tsvector('english', …)` indexes (phase 7,
  text search) and two `jsonb_path_ops` indexes on
  `accesscontrolpolicies.data`. They change no result, only speed.
- **Materialized views** (7): `posts_by_team_day`, `bot_posts_by_team_day`,
  `poststats`, `file_stats` and the three attribute views (phase 5). What
  reads them (system console statistics, attribute-based access control)
  fails with 42P01 until then. Startup doesn't read them.

## What the layer must build

Measured by loading the PostgreSQL dump of Mattermost's master (245
migrations, 88 tables, 179 indexes) into the layer: 249 of 408 statements
refused. After the rewrite above, these remain. Each is a PR, in this
order.

| PR | Builds | Mattermost needs it for |
|---|---|---|
| 2a | `DEFAULT` of a cast constant (`''::character varying`, `'0'::bigint`, `NULL::character varying`); `EXISTS (…)` as a select-list value; `information_schema.tables` and `information_schema.columns`, read-only, over the catalog | 15 tables refused today; the startup reads above |
| 2b | `CREATE TYPE … AS ENUM`, `DROP TYPE`; enum columns, casts from and to text, comparison and order by declared position, keys | 8 types, 10 columns; `?::permission_level` and others in queries |
| 2c | Partial indexes, unique and not (`CREATE [UNIQUE] INDEX … WHERE pred`), and the conflict target `ON CONFLICT (cols) WHERE pred` | 16 indexes; 5 are unique, and `property_value_store` upserts through one |
| 2d | Expression indexes on `lower(col)`, with the operator class `text_pattern_ops` | 9 indexes; channel and user search |
| 2e | `ON DELETE CASCADE` on foreign keys | 4 keys (property field grants, retention policies, recaps) |
| 2f | Array columns of `varchar(n)` and `text` | `retentionidsfordeletion.ids` |
| 2g | The generated script, its `db_migrations` rows, a test that loads it into the layer, and a guide to running Mattermost on the layer | the phase's result |

Notes on each:

- **2a.** `information_schema.tables` gives `table_catalog`, `table_schema`,
  `table_name`, `table_type` (`BASE TABLE`, `VIEW`); `.columns` gives
  `table_catalog`, `table_schema`, `table_name`, `column_name`,
  `ordinal_position`, `column_default`, `is_nullable`, `data_type`,
  `character_maximum_length`, `numeric_precision`, `numeric_scale`, with PG
  17's values for the layer's types. Other columns of PG's views are
  refused (42703) rather than invented. Rows show what the session may see,
  as PG 17's do.
- **2b.** An enum value is stored as its position in the type (4 bytes, as
  PG's `oid` is), so order and keys follow the declaration. Wire type OID:
  the type's id. `ALTER TYPE … ADD VALUE` is not in this phase: the
  flattened schema has every value already; it becomes a gap for upgrades.
- **2c.** A row enters a partial index only when its predicate is true, on
  insert and on update (an update that makes it true or false adds or
  removes the entry). A unique partial index checks only rows in it. The
  planner uses a partial index only when the query's `WHERE` contains each
  conjunct of the predicate, as written after normalisation; PG proves
  more implications (`predtest.c`), and a query it would serve from the
  index here scans, with the same result. `ON CONFLICT (cols) WHERE pred`
  picks the unique index whose columns and predicate match, else 42P10 as
  PG.
- **2d.** The index key is the expression's value. `text_pattern_ops`
  orders text byte by byte, which is the order the layer's text keys already
  have (C collation), so it is accepted and changes nothing; other operator
  classes stay refused. The planner uses it for
  a comparison whose operand is the same expression; `LIKE 'x%'` on it is a
  range, as on a column.
- **2e.** A delete of a parent row deletes its children in the same
  statement and batch, recursively (`foreign_keys_design.md`): built, with
  the enforcement of every other key. Was phase 5;
  moved here because a schema without it would keep orphans PostgreSQL
  deletes.

## What this phase does not do

- Run Mattermost's migrations (an upgrade to a later release loads that
  release's script into a new database, or waits for the forms its new
  migrations use: `ALTER TYPE … ADD VALUE`, `ALTER COLUMN … TYPE`, `DO`).
- Make Mattermost's queries after startup run: phase 4.
- Accept `pg_dump`'s own form (`ALTER TABLE ADD CONSTRAINT`, its `SET`s):
  the generator rewrites it, so the layer doesn't add a table rewrite for
  `ADD PRIMARY KEY` now.

## Guarantees this phase adds to CONTRACT.md

Rows for partial indexes (membership and uniqueness), enum order, cascade
deletes and the `information_schema` views, each with its tests; named
"added" in the PR that builds it.
