# Foreign keys

Status: **design, for the owner's review.** Phase 2e of the Mattermost plan
(#889, `mattermost_schema_design.md`). It builds the enforcement #657
designed and the owner postponed on 2026-10-26, and adds `ON DELETE
CASCADE`, which Mattermost's schema declares on four keys. Nothing here is
built. Today a `FOREIGN KEY` is checked when its table is created and then
dropped (`frontend_design.md`, *Known differences*).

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

- name, the child columns in order, the parent table id, the parent key
  it references (the primary key or a unique index of every row, by id),
  and `on_delete`: `NoAction`, `Restrict` or `Cascade`. `ON UPDATE` stays
  `NO ACTION` or `RESTRICT`; any other action, `SET NULL`, `SET DEFAULT`,
  `MATCH FULL` or `PARTIAL` and `DEFERRABLE` stay refused (0A000).
- no index of its own, as in PostgreSQL (owner decision, 2026-12-24): the
  catalog and `pg_dump` show only the indexes the user made. A parent's
  children are found through the **child index**, any index the child
  table has that serves: a non-partial index of plain columns (no
  `lower(…)` part) whose leading parts are the key's child columns, in any
  order. The choice is made when a catalog version is published, so an
  index created or dropped later is picked up or let go, and `DROP INDEX`
  of it succeeds as in PostgreSQL. Where none serves, the child table is
  **scanned**. Mattermost and Campfire declare such an index on most keys.

The in-memory catalog keeps the reverse map, parent table to the keys that
reference it, built when a version is published.

### Who checks, and when

The runtime, against the pinned catalog: no plan API change, so every
plan, old or new, enforces every key. As in PostgreSQL, the actions run
**at the end of the statement**: a write only queues what it owes, and
the queue is worked when the statement's plan returns (in `bc_ctx_run`,
and after each statement of a procedure, which runs without it), before
the statement's effects join the transaction or commit. One statement may
so break a reference and repair it.

- **Queued by a child write** (`bc_insert`, the upserts, `bc_update` when a
  key column changes): for each key whose child columns have no NULL, the
  key and the parent key the row names.
- **Queued by a parent write** (`bc_delete`, `del_range`, `bc_update` when
  a referenced column changes): for each key referencing the table, the
  key and the old parent key.

At the end of the statement, in queue order, each entry is checked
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
without one, **one scan of the child table per key and statement**,
matching each row against the statement's old keys as a set: a `DELETE`
of many parents reads the child table once, not once per parent.

**Conflicts.** A parent check or cascade pushes `GuardRange` over what it
read, so a concurrent commit that adds a child loses (40001). With a child
index that is the old key's prefix of it. Without one it is the whole
child table: a parent delete then also retries (40001) when a concurrent
commit wrote any row of the child table, the price of the scan.

**Cost.** The queue holds one entry per key per row written that has
work to do, charged to the execution's budget as its effects are; a
single-row write queues one or two. The reads are the ones an immediate
check makes, moved later, plus a lookup of the statement's own writes.

### Differences from PostgreSQL

- **Races are 40001**, as #657 chose: the commit-time guards decide them,
  where PostgreSQL makes the second writer wait (`FOR KEY SHARE`). Without
  a child index, a parent delete also conflicts with any concurrent write
  to the child table.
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

## Guarantees

`CONTRACT.md` gains a referential integrity row and a cascade row. The
"FOREIGN KEY is not enforced" difference is removed. Each is named in its
PR: added.
