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
- the id of the **child index** that finds a parent's children with one
  range probe, so a parent delete costs the same however large the child
  table is. PostgreSQL makes no such index and scans the child table when
  none exists. The key **reuses an index the table already has** when one
  serves: a non-partial index of plain columns (no `lower(…)` part) whose
  leading parts are the key's child columns, in any order. Mattermost and
  Campfire declare one on most keys, so most keys add nothing to a write.
  Only where none serves is a **hidden index** created with the constraint
  in the same batch. No statement names a hidden index: `DROP INDEX` can't
  reach it, and the planner may read it as any index.
- `DROP INDEX` of an index a key reuses succeeds, as in PostgreSQL: the
  drop creates the key's hidden index in its own batch, a backfill of the
  child table bounded as `CREATE INDEX`'s is (`catalog_design.md`). An
  index created after the key is not adopted: the hidden one stays.

The in-memory catalog keeps the reverse map, parent table to the keys that
reference it, built when a version is published.

### Who checks

The runtime, at each write, against the pinned catalog: no plan API
change, so every plan, old or new, enforces every key.

- **Child write** (`bc_insert`, the upserts, `bc_update` when a key column
  changes): each key whose child columns have no NULL reads the parent key
  in the view. Absent is `BC_C_FOREIGN_KEY` (23503, with the constraint's
  name and PostgreSQL's detail). Present pushes `GuardPresent` on it, so a
  commit after the parent's concurrent delete fails with 40001.
- **Parent write** (`bc_delete`, `del_range`, `bc_update` when a
  referenced column changes): each key referencing the table probes the
  hidden index for the old key's children in the view.
  - `NO ACTION` and `RESTRICT`: a child is `BC_C_FOREIGN_KEY`. None pushes
    `GuardRange` over the probe, so a concurrent child insert loses (40001).
  - `CASCADE` on delete: each child is deleted as `bc_delete` deletes a
    row, its own keys applied in turn, depth first. A key update of a
    parent with children is 23503 (`ON UPDATE CASCADE` is not built).

### Differences from PostgreSQL

- **Every check is immediate.** The layer checks each row as it is written,
  where PostgreSQL checks at the end of the statement. The
  layer refuses more, never less: one statement that writes a child before
  its parent (a multi-row `INSERT` into a self-referencing table), or
  deletes a parent before its children, is 23503 here and succeeds there.
- **A cycle of `CASCADE` keys is refused** when the key that closes it is
  created (0A000), a self-referencing one included: an immediate cascade
  could reach a row the statement's own scan has yet to delete. Mattermost
  has none.
- **Races are 40001**, as #657 chose: the commit-time guards decide them,
  where PostgreSQL makes the second writer wait.

### DDL

- `CREATE TABLE` with a key: the checks it has today, then the key and its
  hidden index are kept. A table created in a transaction is empty, so no
  existing row is checked.
- `DROP TABLE` of a table another table's key references is 2BP01, a
  self-reference excepted; dropping the child drops its keys.
- `DROP INDEX` of a unique index a key references is 2BP01. `DROP INDEX` of
  the child index a key reuses is taken (*The catalog record*).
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
- Child index choice: a key over columns an index already leads with adds
  no index; one without gets a hidden one; dropping the reused index
  creates it, and parent deletes still find the children.
- A reopen test: the keys and hidden indexes survive, and an old record
  without keys reads.

## Guarantees

`CONTRACT.md` gains a referential integrity row and a cascade row. The
"FOREIGN KEY is not enforced" difference is removed. Each is named in its
PR: added.
