# Foreign keys

Status: **built.** Phase 2e of the Mattermost plan (#889,
`mattermost_schema_design.md`), also needed by Campfire (#946). It builds
the enforcement #657 designed and the owner postponed on 2026-10-26, and
adds `ON DELETE CASCADE`, which Mattermost's schema declares on four keys.
Campfire's nine keys are single-column `NO ACTION` keys to a primary key.

## What PostgreSQL does

- A child row whose key has no NULL part needs a parent row holding that
  key: an `INSERT` or `UPDATE` that leaves one without is 23503.
- A `DELETE` of a parent row, or an `UPDATE` of its key, that leaves a
  child pointing at it is 23503 under `NO ACTION` (the default) and
  `RESTRICT`. Under `ON DELETE CASCADE` the children are deleted, and
  their own children by their keys' rules, recursively.
- Every action runs at the end of the statement (after triggers), so one
  statement may break a reference and repair it, as a delete of a whole
  self-referencing table does. `NO ACTION` may also be deferred to commit;
  `RESTRICT` may not.
- `DROP TABLE` of a referenced table, and `DROP INDEX` of the index a key
  references, are 2BP01 without `CASCADE`.
- A race is decided by row locks: the child's check takes `FOR KEY SHARE`
  on the parent row, so a concurrent delete of it waits, then fails.

## What the layer builds

### The catalog record

Each table's record gains its foreign keys, after its checks (records
without them stay readable):

- name, the child columns paired with the parent columns they reference,
  the parent table id, the parent key it references (the primary key or a
  unique index of every row, by id), `on_delete`: `NoAction`, `Restrict` or
  `Cascade`, and `on_update`: `NoAction` or `Restrict`. Any other action,
  `SET NULL`, `SET DEFAULT`, `MATCH FULL` or `PARTIAL` and `DEFERRABLE`
  stay refused (0A000). The section trails the record after its schema and
  is written only when the table has keys, so a table without one keeps
  the bytes it had; a key whose parent or parent key does not resolve when
  the catalog loads is refused as damage.
- an unnamed key is named as PostgreSQL names it, `<table>_<cols>_fkey`,
  with a number appended while a constraint of the table, or a `CHECK` or
  foreign key of the schema, has the name (not another table's `UNIQUE`:
  the catalog does not tell one from `CREATE UNIQUE INDEX`). A written name
  is refused (42710) only when another constraint of the same table has it.
- a table created before keys were kept has none, even if its `CREATE
  TABLE` had `REFERENCES`: it stays unenforced until it is created again.
- no index of its own, as in PostgreSQL (owner decision, 2026-12-24): the
  catalog and `pg_dump` show only the indexes the user made. A parent's
  children are found through the **child index**, any index the child
  table has that serves: its primary key, or a non-partial index of plain
  columns (no `lower(…)` part), whose leading parts are the key's child
  columns, in any order. The choice is made when a catalog version is published, so an
  index created or dropped later is picked up or let go, and `DROP INDEX`
  of it succeeds as in PostgreSQL. Where none serves, the child table is
  **scanned**, as it is for a key that names a child column twice
  (`FOREIGN KEY (a, a)`). Mattermost and Campfire declare such an index on most keys.

The in-memory catalog keeps the reverse map, parent table to the keys that
reference it, built when a version is published.

**Types.** PostgreSQL takes a key between any two types an equality
operator compares, `integer` to `real` or `numeric(8,0)` to `numeric(6,2)`
among them. The runtime compares a child's key with its parent's by their
encoded bytes, so it takes only pairs whose encodings agree: any two
integer types, any two of `text`, `varchar` and `name`, `timestamp` with `timestamptz`, and otherwise the same
type, a `numeric` of the same scale and an enum of the same type. Any
other pair PostgreSQL takes is 0A000 `a foreign key from type X to type Y
is not supported yet`; one it refuses keeps its 42804, and so does a
`char` column referencing a string key, which PostgreSQL takes. Before keys were
enforced those pairs were accepted and ignored, so this narrows what
`CREATE TABLE` accepts. An integer child value too wide for the parent's
column (a `bigint` past a `smallint` key) has no parent: 23503, unless
another part of the key is NULL. `CREATE TABLE` checks the types again
against the version it commits on, so a parent dropped and created again
with another type in between is a conflict.

### Who checks, and when

The runtime, against the pinned catalog: no plan API change, so every
plan, old or new, enforces every key. As in PostgreSQL, the actions run
**at the end of the statement**: a write only queues what it owes, and
the queue is worked when the statement's plan returns, before its effects
commit (`bc_ctx_commit`) or join the transaction (`bc_txn_add`, which each
statement of a procedure goes through too). One statement may
so break a reference and repair it.

- **Queued by a child write** (`bc_insert`, the upserts, `bc_update` when a
  key column changes): for each key whose child columns have no NULL, the
  key and the parent key the row names.
- **Queued by a parent write** (`bc_delete`, `del_range`, `bc_update` when
  a referenced column changes): for each key referencing the table, the
  key and the old parent key.

At the end of the statement, in queue order, each entry is worked at its
own place, never earlier with another of its key: a `CASCADE` queued before
a `NO ACTION` check may take the child it would find. Each is checked
against the view with the statement's own writes applied:

- **A parent entry, `CASCADE` on delete:** the children of the old key are
  deleted as `bc_delete` deletes a row, which queues their own entries, so
  the cascade runs breadth first until the queue is empty. A row is
  deleted once, so a cycle of `CASCADE` keys, a self-reference included,
  ends; it is not refused.
- **A parent entry, `NO ACTION`:** a child still pointing at the old key is
  `BC_C_FOREIGN_KEY` (23503, with the constraint's name and PostgreSQL's
  detail), unless the statement wrote a parent row with that key again.
  `RESTRICT` is the same without that exception, as in PostgreSQL. A key
  update of a parent with children is 23503 (`ON UPDATE CASCADE` is not
  built).
- **A child entry:** the parent key must be present: absent is
  `BC_C_FOREIGN_KEY`. Present pushes `GuardPresent` on it, so a commit
  after the parent's concurrent delete fails with 40001. A child row the
  statement deleted again owes nothing.

Finding a parent's children: one probe of the child index per old key, or,
without one, **one scan of the child table per key**, for every entry of it
queued by then: a `DELETE` of many parents reads the child table once, not
once per parent. The scan keeps the children of the later entries by row
key, and each entry acts on its own when its turn comes, if they are still
there. Entries a cascade queues after a scan need another, so a cascade
down a self-reference scans once per level.

**Conflicts.** A parent check or cascade pushes `GuardRange` over what it
read, so a concurrent commit that adds a child loses (40001). With a child
index that is the old key's prefix of it. Without one it is the whole
child table: a parent delete then also retries (40001) when a concurrent
commit wrote any row of the child table, the price of the scan. The engine
takes one precondition per key and refuses a second that differs, so a
commit drops the `GuardPresent` of a key it also guards unchanged (`SELECT
… FOR UPDATE` of the parent), which says more; a range several statements
of a transaction guard is planned once.

At `SERIALIZABLE` these reads join the read set, as a point or a range,
in place of the guards (`transaction_design.md`, *What each read
records*): one a failed statement made, or one rolled back to a savepoint,
still counts.

**DDL.** The delete rests on which keys reference the parent and how their
children are found, so DDL that changes either is a conflict too: a parent
write guards the child table's catalog record, which `DROP INDEX` of the
child index rewrites, and `CREATE TABLE` with a key writes the parent's
record again, unchanged, which every write of the parent guards.

**The writer stall.** The engine checks a range guard under its write lock
when a write reached the range since the plan was made. With no child index
that is a walk of the whole child table, and every writer of the database
waits for it, once per attempt: 115 to 240 ms at worst for 100,000 child rows
in a release build, while another session inserted children. An index on the
child columns avoids it.

**Switching checks off.** `ExecutionOptions::check_foreign_keys` (default
on) skips the queue for an execution; the server sets it from
`session_replication_role`, off under `replica`, as PostgreSQL skips its
key triggers there. Campfire loads fixtures and seeds under `SET LOCAL
session_replication_role = replica`, and its default seed holds an
orphaned message on purpose. Rows written so are never checked later.

**Cost.** The queue holds one entry per key per row written that has
work to do, charged to the execution's budget as its effects are; a
single-row write queues one or two. The reads are the ones an immediate
check makes, moved later, plus a lookup of the statement's own writes.

### Differences from PostgreSQL

- **Races are 40001**, as #657 chose: the commit-time guards decide them,
  where PostgreSQL makes the second writer wait (`FOR KEY SHARE`). Without
  a child index, a parent delete also conflicts with any concurrent write
  to the child table, and stalls other writers (*Who checks, and when*).
- **A parent committed after the snapshot** is not seen: in a transaction,
  a child insert naming it is 23503, and a retry of the statement in the
  same transaction gives the same. PostgreSQL's check reads the latest
  committed rows at `READ COMMITTED`.
- **A parent's other columns at `SERIALIZABLE`.** The check of a key to a
  primary key records the parent's row, so a concurrent update of any column
  of it makes the child insert 40001. PostgreSQL commits both, as the layer
  does at the other levels.
- **The order of the actions in one statement** is the queue's. PostgreSQL
  fires one trigger per row in event order too; a difference would show
  only in which of two 23503s is reported.

### DDL

- `CREATE TABLE` with a key: the checks it has today, then the key is
  kept. A table created in a transaction is empty, so no
  existing row is checked.
- `DROP TABLE` of a table another table's key references is 2BP01, a
  self-reference excepted; dropping the child drops its keys.
- `DROP INDEX` of a unique index a key references is 2BP01. `DROP INDEX` of
  a child index is taken: the key scans the child table from then on.
- `DROP SCHEMA … CASCADE` of a schema holding a table another schema's
  table references is 0A000: PostgreSQL drops the key and keeps the child,
  and the layer has no `ALTER TABLE … DROP CONSTRAINT` to do that with.
- `ALTER TABLE … ADD CONSTRAINT … FOREIGN KEY` stays refused: it would
  check every existing row.

## Tests

- Functional cases recorded from PostgreSQL 17: child insert and update
  without a parent, parent delete and key update with children under each
  action, a three-level cascade, `DROP TABLE` and `DROP INDEX` of a
  referenced object, and the `ddl.yaml` case #657 left marked.
- The transaction tests: a child insert racing its parent's delete, and a
  parent delete racing a child insert, each loser 40001 and no orphan
  committed.
- End of statement, recorded from PostgreSQL 17: a multi-row `INSERT` into
  a self-referencing table with a child before its parent, a `DELETE` of a
  whole self-referencing table, a parent deleted and inserted again in one
  statement under `NO ACTION` (taken) and `RESTRICT` (23503), a cycle of
  `CASCADE` keys.
- Child index: the same parent deletes with an index on the child columns,
  without one, and after `DROP INDEX` of it, give the same results; the
  conflict test without one: a parent delete racing a write to an
  unrelated child row is 40001.
- A reopen test: the keys survive, and an old record without keys reads.

Built as: `tests/functional/cases/postgresql/foreign_keys.yaml` (the
recorded cases), `tests/api_foreign_keys_test.cpp` (the races, the
conflict with and without a child index, the DDL races, `FOR UPDATE` of a
parent, the `SERIALIZABLE` reads, a reopen, `check_foreign_keys`),
and the proof machine's `test_a_foreign_key_is_checked_when_created_and_enforced`.

## Guarantees

`CONTRACT.md` has a referential integrity row and a cascade row, both
added, and the row on `CREATE TABLE`'s keys is narrowed by the type rule
above. The "FOREIGN KEY is not enforced" difference is removed.
