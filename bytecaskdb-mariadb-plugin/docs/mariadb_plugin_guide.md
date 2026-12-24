# ByteCaskDB MariaDB Plugin — Code Guide

This document explains how the plugin is organized and how it works. Read it
when you open this directory for the first time or return after a break.

---

## What this is

A MariaDB pluggable storage engine. MariaDB loads `ha_bytecaskdb.so` at
runtime and routes `INSERT`, `SELECT`, `BEGIN`, `COMMIT`, etc. to it. The
plugin translates those calls into ByteCaskDB operations.

```
MariaDB server
  └── handler API  (write_row, rnd_next, index_read, external_lock, …)
        └── ha_bytecaskdb : public handler
              └── bytecask::DB  (one global instance for the whole server)
```

No MariaDB source tree is required to build it — just the development headers
(`mariadb-devel` on Fedora, `libmariadb-dev` on Debian) and the ByteCaskDB
static library built by the main xmake project.

---

## File map

```
bytecaskdb-mariadb-plugin/
├── bytecaskdb_plugin.cc   Plugin entry point. Opens the global DB,
│                          wires the handlerton callbacks (commit,
│                          rollback, show_status), owns the catalog
│                          in-memory cache.
│
├── ha_bytecaskdb.h        Handler class declaration + global extern
│   ha_bytecaskdb.cc       declarations. Contains the full handler class.
│
├── bytecaskdb_txn.h       Per-connection transaction state (MariaDBTxn).
│   bytecaskdb_txn.cc      Buffers writes, holds a snapshot, commits via
│                          WritePlan, implements read-your-own-writes.
│
├── catalog.h              Key-space encoding for the persistent catalog:
│   catalog.cc             key builders, TableMeta serialization,
│                          ColumnMeta, IndexMeta.
│
├── key_encoding.h         Primary key and secondary index key encoding.
│   key_encoding.cc        Wraps MariaDB's key_copy() + mem-comparable
│                          transformation + VARCHAR/BLOB fix.
│
├── row_encoding.h         Row serialization: MariaDB record buffer → bytes.
│   row_encoding.cc        Adds a 3-byte versioned envelope (format + schema
│                          version). Handles BLOB data encoding/decoding.
│
├── bytecask_view.h        Inline adapters between MariaDB's uint8_t*+size_t
│                          and bytecask's BytesView (std::span<const std::byte>).
│
├── degraded.h             abort_if_degraded(): what every engine write does
│                          when its failure left the engine degraded.
│
├── tests/
│   ├── unit/              Catch2 unit tests for pure helpers (key
│   │                      encoding, row encoding, catalog, txn buffer).
│   ├── functional/        Python-based integration tests against a live
│   │   ├── cases/*.yaml   MariaDB instance. YAML-driven test cases.
│   │   ├── conftest.py    Pytest fixtures (DB connection, server).
│   │   └── test_*.py      Test runners.
│   └── mtr/               MariaDB Test Runner suite overlay (rdiff-based).
│       └── storage_engine/  Tests + rdiff patches + disabled.def.
│
└── CMakeLists.txt         Out-of-tree build; finds MariaDB headers via
                           mariadb_config, links against libbytecask.a.
```

---

## Three core design decisions

### 1. One global ByteCaskDB instance for the entire server

`bytecaskdb_init()` opens a single `bytecask::DB` at `datadir/bytecaskdb/`.
Every schema, table, and index on the server shares it. Keys are namespaced
by a prefix byte so they never collide.

This is the same model as MyRocks. The benefit: a `WritePlan` with a single
`apply_batch()` can atomically commit writes to multiple tables and indexes
without any 2PC or distributed coordination.

The global DB pointer lives in `bytecaskdb_plugin.cc` and is declared
`extern` in `ha_bytecaskdb.h` so the handler can reach it.

### 2. Key-space layout

Every key stored in the DB starts with a 1-byte namespace tag:

```
0x01  Catalog   — TableMeta records and ID counters
0x02  Row data  — [table_id:4 BE][pk_packed]
0x03  Indexes   — [table_id:4 BE][index_id:2 BE][sec_key_packed][pk_packed]
0x04  Admin     — reserved
```

All multi-byte integers in keys are big-endian so `memcmp` order matches
numeric order — required for range scans and `del_range` boundaries.

This means `del_range({0x02,tid}, {0x02,tid+1})` atomically drops all rows
for a table in a single disk append, regardless of how many rows it has.

Key encoding lives in `key_encoding.h/cc` (primary and secondary keys) and
`catalog.h/cc` (catalog keys and metadata serialization).

#### Mem-comparable key encoding

MariaDB's `key_copy()` produces key bytes that are not always
lexicographically sortable. The plugin encodes it (`encode_key_parts`, one
pass over the key's parts) into a byte sequence where `memcmp` ordering
matches the column's logical ordering:

- **Signed integers** (TINY, SHORT, INT24, LONG, LONGLONG): bytes are
  reversed from LE to BE, then the MSB is flipped (XOR 0x80) so negative
  values sort before positive.
- **Unsigned LE fixed-width types** (DATE, NEWDATE, DATETIME, TIMESTAMP,
  TIME, YEAR, SET, ENUM): bytes are reversed from LE to BE. No sign flip.
- **FLOAT and DOUBLE** (IEEE 754): bytes are reversed from LE to BE, then
  an IEEE 754 sign transformation is applied: if the sign bit is set
  (negative), flip ALL bits; if clear (positive/zero), flip only the sign
  bit. This produces correct ordering for all float values including
  negative numbers and zero.
- **New temporal types** (DATETIME2, TIMESTAMP2, TIME2): already stored
  big-endian by `key_copy()` — no transformation needed.
- **CHAR, VARCHAR and TEXT parts under a non-binary charset** (format 2):
  stored as the collation's sort key, `strnxfrm`, the bytes filesort sorts
  by. Keys then compare as the collation does: under `utf8mb4_general_ci`
  `'a'` and `'A'` are one key, `'é'` sorts with `'E'`, and a UNIQUE index
  refuses the second. The slot is the null byte, `strnxfrmlen(length)`
  weight bytes and, under NO PAD, the weights' own length, big-endian.
  Under PAD SPACE the weights are padded with the space's weight, so values
  equal up to trailing spaces make equal bytes; under NO PAD they are
  padded with zeros, and the length orders a value before a longer one
  that extends it. `encode_key_parts` writes such a slot straight from
  `key_copy()`'s, and transforms every other part in place; since the
  widths differ, `key_copy()` writes behind the stored slot, in the output
  buffer's tail, so no bound on a key's `key_copy()` size is assumed.
  Offsets into a stored key (the PK suffix of a secondary entry,
  `ref_length`, search keys, the AUTO_INCREMENT seed's slot) count the
  stored width, `stored_length`, not `key_length`. A build opening a table
  whose `key_format` is newer than it knows refuses it
  (`HA_ERR_INCOMPATIBLE_DEFINITION`) rather than size its keys wrong. A part stored as weights cannot be restored: rows carry
  every column, so nothing reads a value back from a key but the
  key-only read, which leaves such parts to the row fetch, and a
  commit-time duplicate-key message renders the row the INSERT tried to
  write. A UCA collation reserves 16 bytes a character for each of its
  levels, so a key can outgrow the `key_copy()` bytes the server limits
  it by: `create()` refuses, with `ER_TOO_LONG_KEY`, a table whose
  longest stored key would pass the engine's 65,535-byte ceiling.
- **VARCHAR and BLOB prefix keys, secondary indexes** (binary strings, and
  every string before format 2): the 2-byte LE length prefix is stripped
  (`strip_varlen_length`) and the data left-justified,
  padded to the slot's width. The PK suffix tells apart values that differ
  only in trailing padding.
- **VARCHAR and BLOB prefix keys, primary key** (the same): the key must
  keep `'a'` and `'a\0'` apart, so the length stays, but
  `move_length_last` moves it behind the padded bytes, big-endian, in
  the same slot. The part then sorts by value.
- **Padding** follows the collation. A PAD SPACE collation compares a
  shorter value as if padded with spaces, so `'a\0b'` sorts before `'a'`:
  such a part is padded with spaces, its trailing spaces having been
  trimmed already, so equal padded bytes mean equal values. Both trimming
  and padding work in whole spaces of the column's charset (`00 20` in
  `ucs2`/`utf16`, `00 00 00 20` in `utf32`), read once from the charset;
  trimming `0x20` bytes, as format 0 does, would cut a `U+2020` in two.
  Under NO PAD or a binary collation the part is padded with zero bytes,
  and the PK's length puts the shorter of `'a'` and `'a\0'` first, as the
  server does. A LIKE
  range's synthetic lower bound (zero bytes to the full length under a
  non-binary PAD SPACE collation) then lands where the server expects it.
- **Formats.** Tables keep the encoding they were created with: the catalog
  records a `key_format` per table. One created before it existed
  (format 0) keeps the length-prefixed PK, which sorts by length first, and
  zero-padded secondary keys, trimmed by `0x20` byte, until
  `ALTER TABLE t FORCE` rebuilds it (#459). A format 0 or 1 table keeps
  string keys in bytes, so under a case- or accent-insensitive collation,
  or `utf16le` (whose bytes are not in code-point order), it sorts, matches
  and enforces uniqueness by byte, not by the collation, until it is
  rebuilt into format 2 (#468). A rebuild of a table holding values its
  collation calls equal, `'a'` and `'A'` in one UNIQUE index, fails with a
  duplicate-key error, as it would on InnoDB.
- **DESC key parts** (`HA_REVERSE_SORT`): after the transform above, every
  byte of the part, null indicator included, is inverted. The server reads
  a DESC part as descending, NULLs last, and expects `index_first` /
  `index_next` and every seek to follow that order; inverting the bytes
  makes the stored order match it. Search keys go through the same
  transform, so ranges and ordered scans need nothing else. A table with
  DESC parts created before this encoding stored them ascending: rebuild it
  with `ALTER TABLE t FORCE` (its rows hold every column, so the copy reads
  them correctly).

The inverse exists for fixed-width parts only (`undo_fixed_width_part`):
the AUTO_INCREMENT seed reads the counter's integer column back from the
largest key with it. No VARCHAR, BLOB or weights part is ever restored.

The type dispatch uses `Field::real_type()` (not `Field::type()`) to
correctly distinguish new temporal types (which are already BE) from old
temporal types (which need reversal), and to identify SET/ENUM fields
(whose `type()` returns MYSQL_TYPE_STRING).

### 3. MariaDBTxn — the per-connection transaction

MariaDB calls `external_lock(F_WRLCK)` when a statement begins and
`external_lock(F_UNLCK)` when it ends (for autocommit). Explicit `BEGIN` /
`COMMIT` / `ROLLBACK` come through `hton->commit` / `hton->rollback`.

`MariaDBTxn` sits in the per-THD slot (`thd_get_ha_data` / `thd_set_ha_data`)
and handles all of this:

- **Snapshot** — taken at the first read or write of the statement (or at
  `begin_if_needed()` for an explicit transaction) and held to its end.
  Reads and the commit-time conflict check use the same snapshot, so an
  autocommit read-modify-write cannot overwrite a concurrent commit.
  The exception is the deferred-INSERT path (`begin_deferred_insert`):
  a plain autocommit INSERT on a table whose only unique constraint is
  the PK takes no snapshot and carries an `ensure_absent` guard per row
  instead.
- **Write buffer** — `write_row`, `update_row`, `delete_row` all call
  `buffer_put` / `buffer_del` rather than writing directly to the DB.
- **Duplicate probes** — `exists`, `index_prefix_exists` and the bulk-copy
  probes return a `Probe`: `Present`, `Absent`, or `Failed` when the read
  throws (an I/O or CRC error, an allocation). A failed probe is never
  taken as absent, which would let the INSERT, UPDATE or bulk copy write
  over the row it could not read: the statement fails with
  `HA_ERR_GENERIC`, as a failed point read in `index_read` and `rnd_pos`
  does. The probe and the point read log
  the engine's message with `sql_print_error`, since the client only sees a
  generic error. Probes verify checksums
  whatever `bytecaskdb_verify_checksums` says, since with it off a record
  whose key bytes are damaged compares unequal and reads as absent. A row
  that a secondary index names but that cannot be read is `HA_ERR_GENERIC`
  too, not `HA_ERR_KEY_NOT_FOUND`, so an UPDATE or DELETE does not skip it.
  CHECK TABLE reports an index entry it cannot read as corruption (#524).
- **Failed scans** — an exception from the engine or from `decode_row` stops
  at the handler entry point the server called (`read_failed`), which logs it
  and returns `HA_ERR_GENERIC`. Past it, the exception would end the server.
  `decode_row` throws on a value shorter than the row it should hold. An
  index entry whose row does not exist is logged and is `HA_ERR_GENERIC`
  too: the server takes `HA_ERR_KEY_NOT_FOUND` from a scan as its end, and
  would return the rows before it as the whole result.
- **CHECK TABLE** — reads and decodes every row, compares its key with the
  one its columns give, looks it up in every secondary index, then compares each index's entry count with the row
  count, which finds entries that name no row.
- **Read-your-own-writes** — `get()` checks the buffer first, then the
  snapshot. `MergeIterator` merge-walks buffer + snapshot so scans also
  see buffered writes.
- **Commit** — builds a `WritePlan` from the buffer in insertion order and
  calls `db->apply_batch()`. If that returns `nullopt` (W-W conflict),
  commit returns `HA_ERR_LOCK_DEADLOCK`; the client sees error 1213 and
  must redo the transaction. The server does not retry.
- **Unique indexes** — an index entry ends with the row's primary key, so
  two transactions that write one unique value write different keys. Each
  such entry carries `ensure_range_unchanged` over the value's prefix, so
  the second to commit is a conflict, error 1213, in autocommit too. The
  hash index behind a `UNIQUE` on a BLOB carries it as well: the server
  checks that one against the snapshot only.
- **Duplicate checks** come before the first buffered write of a row.
  `INSERT IGNORE`, `UPDATE IGNORE` and `ALTER IGNORE` go on after a refused
  row and commit what was buffered.
- **DELETE without WHERE** deletes row by row in the write buffer, which
  holds every deleted key until commit. `delete_all_rows()` is not
  implemented, since the server would call it for this statement and a range
  delete applied at once could not be rolled back. `TRUNCATE` is one range
  delete (`truncate()`).
- **Rollback** — a session rollback discards the buffer and releases the
  snapshot. A statement rollback inside a transaction (a failed statement
  after `BEGIN`) rewinds only that statement: the op log is truncated to
  the mark recorded when the statement was registered, and the row
  counters are restored to the checkpoint taken at the same time.
- **Savepoints** — each `SAVEPOINT` records the op-log mark and a
  row-counter checkpoint in `MariaDBTxn` under an id that only grows; the
  server's savepoint slot holds the id. `ROLLBACK TO` restores both and
  drops the savepoints with later ids. They are not a stack: when a name is
  set again the server releases the old savepoint and keeps those set after
  it. An id the transaction does not hold fails the `ROLLBACK TO`.

The dual-structure buffer (`ops_` ordered log + `lookup_` sorted map) is
the core of `bytecaskdb_txn.h`. `ops_` preserves causality for commit;
`lookup_` gives O(log n) RYOW lookups.

#### Bulk-copy mode (large ALTER / CREATE INDEX)

`ALTER TABLE ... ALGORITHM=COPY` — which is how `CREATE INDEX`, `DROP INDEX`,
add/change column, and any non-inplace ALTER run — copies every row into a
hidden `#sql-xxx` table row by row. Buffering all of that in `ops_`/`lookup_`
and committing it in one `apply_batch` costs ~1 GB of RAM per million rows and
one enormous `fdatasync`.

The `#sql-xxx` keyspace is invisible to every other transaction until the final
catalog rename (under an exclusive metadata lock), so it is safe to commit it
in pieces. When `write_row` detects it is the destination of such a copy
(`is_alter_copy_target()` — a `#sql-` table path plus an ALTER/CREATE INDEX/DROP
INDEX statement), the txn enters **bulk-copy mode**:

- Puts go to a dedicated `bulk_plan_` (a snapshot-less `WritePlan`), **never**
  `ops_`/`lookup_`/`snap_` — the source-table scan runs on the *same per-THD
  txn* and holds a live `MergeIterator` over `snap_`+`lookup_` that must not be
  disturbed.
- Every `bytecaskdb_bulk_copy_flush_bytes` (system variable, default 64 MiB) the
  batch is flushed with one `apply_batch({.sync=false})` and `bulk_plan_` is
  reset. `end_bulk_insert` does the final flush with `sync=true`.
- Duplicate probes (`bulk_pk_exists`, `bulk_unique_prefix_exists`) check the
  current unflushed batch (`bulk_seen_`) plus the DB directly — the stale
  pre-ALTER snapshot would miss rows flushed by earlier batches. A probe
  that fails to read fails the copy, as any duplicate probe does.

Peak plugin memory during a copy-ALTER is therefore ~2× the flush threshold,
independent of table size. There is no separate "activation" step: the existing
`rename_table` + `delete_table` swap that `mysql_alter_table` performs is the
activation. A crash mid-copy leaves an invisible orphan `#sql-` keyspace;
MariaDB's `ddl_log` reclaims it on restart via `delete_table` → O(1)
`del_range`. On an in-process ALTER failure the same `delete_table` runs, and
`MariaDBTxn::rollback` discards any unflushed batch.

---

## Request traces

### INSERT INTO t VALUES (1, 'alice')

```
MariaDB calls:
  external_lock(thd, F_WRLCK)
    → txn->begin_if_needed()       captures db->snapshot()
    → trans_register_ha(thd, ...)  registers with MariaDB coordinator

  write_row(record_buf)
    → encode_current_pk(buf)       [0x02 | table_id | key_copy(PK)]
    → encode_row(buf)              [version:1][schema_version:2][raw reclength bytes]
    → txn->buffer_put(pk, row)     added to ops_ + lookup_

  external_lock(thd, F_UNLCK)   [autocommit]
    → txn->commit()
        WritePlan plan{std::move(*snap_)};
        for op in ops_: plan.put(key, val)
        db->apply_batch({.sync=true}, std::move(plan))
```

### SELECT * FROM t WHERE id = 1

```
MariaDB calls:
  external_lock(thd, F_RDLCK)
    → txn->begin_if_needed()       captures snapshot (if not held)

  index_read_map(buf, key, ...)
    → encode index key from `key` param
    → txn->get(pk, out)
        1. lookup_.find(pk) → check buffer
        2. snap_->get({}, pk, out) → read from snapshot
    → decode_row(out, buf)         fills MariaDB record buffer

  external_lock(thd, F_UNLCK)
    → read-only, no buffer → no commit needed
```

### Full table scan (SELECT * FROM t)

```
  rnd_init(scan=true)
    → txn->iter_prefix(lo=[0x02,tid], hi=[0x02,tid+1], table_id)
         returns MergeIterator that two-pointer walks:
           snapshot iter (from db snapshot)
           buffer iter   (from lookup_ map, lower_bound lo)
         buffer wins on ties; tombstones suppress snapshot keys

  rnd_next(buf) repeatedly
    → merge_scan_->valid() ? advance and decode : HA_ERR_END_OF_FILE

  rnd_end()
    → merge_scan_.reset()
```

---

## Catalog

The catalog is stored inside the same ByteCaskDB instance under the `0x01`
prefix. At plugin init, `catalog_init()` scans `[0x01|0x02, 0x01|0x03)` and
rebuilds two in-memory maps:

- `s_name_to_id` — `"db\0table\0"` → `table_id`
- `s_id_to_meta` — `table_id` → `TableMeta`

An entry that cannot be decoded, because it is damaged or a newer plugin
wrote it, is logged by table name and stops the plugin from loading. A
table left out of the maps would read as absent: `DROP` would report success
and leave its rows, and `CREATE` would write over its entry. A counting read
that fails is only logged, since the row count feeds the optimizer alone.

When the plugin does not load, MariaDB starts without it and every statement
that reads or writes its tables fails with error 1286. `DROP TABLE` and
`DROP DATABASE` do not fail: the server removes the `.frm` and reports
success, the rows stay, and once the plugin loads again a `CREATE TABLE` of
that name fails with handler error 156. Do not drop tables while the plugin is not
loaded. Load it with `--bytecaskdb=FORCE` to stop the server from starting
instead.

Only `DROP FOREIGN KEY` and a column rename are inplace `ALTER`s, together
or alone. An `ALTER` that does anything else as well copies the table. The
server refuses to copy a table when a foreign key's column is renamed, so
such an `ALTER` fails with error 1845 or 1846: rename the column alone, then
make the other change.

### Tables refused at open

`open()` compares the columns and indexes in `TableMeta` with MariaDB's
definition of the table and refuses with `HA_ERR_INCOMPATIBLE_DEFINITION`
(handler error 190) if they differ, since rows decoded by another definition give
wrong values with no error.

Earlier builds of the plugin ran an `ALTER` that renamed a column or dropped
a foreign key inplace whatever else it did, and left the rows as they were.
Such a table is refused if a column's type, length, nullability or charset,
or an index, changed. To recover it, load the build that ran the `ALTER`. If
the rows still read correctly there, as after `RENAME COLUMN ..., DROP
INDEX`, run `ALTER TABLE t FORCE, ALGORITHM=COPY` and change builds again.

The check cannot see a change that `TableMeta` does not record: `ENUM` or
`SET` members put in another order, or columns of one type that swapped
places. Those tables open and read wrong values.

`delete_table()` returns `HA_ERR_NO_SUCH_TABLE` for a table the catalog does
not hold. The server asks every engine in turn to drop a table that has no
`.frm`, and stops at the first that reports success.

Protected by `s_catalog_mu` (a plain mutex; catalog mutations are DDL, rare).

`catalog_alloc_table_id()` uses a snapshot + `WritePlan` CAS loop against
the counter key so two concurrent `CREATE TABLE` statements never get the
same ID. In practice MariaDB's MDL serializes DDL, so the CAS never retries.

The catalog functions are defined in `bytecaskdb_plugin.cc` (where the
in-memory caches live) and declared `extern` in `ha_bytecaskdb.h` so the
handler can call them from `create()`, `delete_table()`, `rename_table()`.

---

## Row format

Rows are stored as a 3-byte envelope followed by the fields in table
order, optionally followed by BLOB data:

```
byte 0:     format version (currently 0x02)
byte 1-2:   schema_version LE u16  (bumped on ALTER TABLE)
byte 3..:   null bitmap, then each field:
              multi-byte-charset CHAR:  [actual_len LE u16][data] (trailing
                                        spaces stripped)
              everything else:          pack_length() bytes as in record[0]
              BLOB:                     the length/pointer slot; data follows
then:       concatenated BLOB field data (if any)
```

The schema version lets the decoder apply defaults for added columns or skip
dropped columns on rows written before the ALTER.

### BLOB handling

BLOB and TEXT fields are stored specially because MariaDB's record buffer
only contains a length field and a pointer — not the actual data. At encode
time, the encoder iterates all BLOB fields, dereferences the data pointer,
and appends the actual data after the record bytes. At decode time, the
decoder patches the BLOB pointer fields to point into the value buffer.

This requires that the value buffer (`row_value_buf_`) outlives any
MariaDB operation that reads BLOB data. The handler copies the raw value
into `row_value_buf_` before advancing the scan iterator, ensuring BLOB
pointers remain valid until the next row is materialized.

The maximum value size is set to 16 MiB (MEDIUMBLOB). LONGBLOB (4 GiB) is
not supported.

`row_encoding.h/cc` handles all of this.

---

## Build

```bash
cd bytecaskdb-mariadb-plugin
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

CMake finds MariaDB headers via `mariadb_config --include` and expects
`libbytecask.a` to be built already by the parent xmake project.

To run the unit tests:

```bash
cd build && ctest --output-on-failure
```

See `SMOKE_TEST.md` for the end-to-end MariaDB test procedure.

---

## System variables

Declared in `bytecaskdb_plugin.cc`; the user-facing table with defaults and
ranges is in the plugin `README.md`. Two kinds:

- **Read-only** (`bytecaskdb_io_backend`, `bytecaskdb_max_file_bytes`) feed
  `bytecask::Options` in `bytecaskdb_init()` and need a server restart.
- **Dynamic** (`verify_checksums`, the three `vacuum_*` variables,
  `bulk_copy_flush_bytes`) are read from hot paths on query and vacuum
  threads while `SET GLOBAL` writes them from another. MariaDB writes the
  sysvar's backing variable itself, so each dynamic variable has an update
  callback that also publishes the value into a `std::atomic` in
  `namespace bytecaskdb`; readers only ever load the atomic
  (`plugin_read_options()`, `catalog_bulk_copy_flush_bytes()`, and
  `vacuum_loop`). This keeps the plain backing variable for `SHOW VARIABLES`
  and keeps cross-thread reads race-free.

`plugin_read_options()` is the single source of `bytecask::ReadOptions` for
every read in `MariaDBTxn`; the two key-only scans in `ha_bytecaskdb.cc`
pass `{}` because `verify_checksums` only affects value reads.

---

## When a write fails

A write the engine cannot complete — a failed `fdatasync`, an I/O error on
an append, a full disk — degrades it: reads go on, writes are refused until
`resume()` or a reopen. The plugin does not call `resume()`. Every engine
write it makes is followed, on a throw, by `abort_if_degraded()`: if the
engine is degraded, the reason goes to the error log and the server aborts,
as MyRocks does on a write I/O error and InnoDB on a failed `fsync`.
Recovery runs at restart, in `DB::open`, which reads back and syncs a file
the last process may not have synced and truncates a torn tail. A throw that
leaves the engine healthy — a conflict, a bad argument — fails the statement
as usual. A full disk aborts too; the restart fails the same way until space
is freed (#294).

---

## Implementation status

| Phase | Description | Status |
|-------|-------------|--------|
| A | Persistent catalog, DDL (CREATE/DROP/RENAME) | Done |
| B | Full PK CRUD (INSERT/UPDATE/DELETE, index scans) | Done |
| C | MariaDBTxn: BEGIN/COMMIT/ROLLBACK, RYOW, OCC | Done |
| D | Handlerton MVCC flags, store_lock no-op | Partial |
| E | Secondary indexes (write + read path) | Done |
| F | Isolation levels (RC, RR, Serializable) | Partial |
| G | `del_range`-backed DDL (O(1) DROP TABLE) | Done |
| H | Vacuum, degraded engine, replication hooks, backup | Partial (H.1, H.2 done) |

### Feature matrix

| Feature | Status | Notes |
|---------|--------|-------|
| Integer index ordering (all widths) | Done | Mem-comparable encoding with sign-flip |
| Temporal index ordering (DATE, DATETIME, TIMESTAMP, TIME, YEAR) | Done | LE→BE reversal; new temporals (DATETIME2 etc.) pass through |
| SET/ENUM index ordering | Done | `real_type()` dispatch for correct type identification |
| VARCHAR/CHAR index ordering | Done | Collation weights (`strnxfrm`), `key_format` 2; tables created before it compare bytes until `ALTER TABLE t FORCE` (#468) |
| BLOB/TEXT prefix indexes | Done | `HA_BLOB_PART` handling in `encode_key_parts` (weights, or `strip_varlen_length` for binary) |
| BLOB/TEXT storage | Done | Encode appends data; decode patches pointers into value buffer |
| MEDIUMBLOB support (16 MiB) | Done | `max_value_bytes = 16 MiB` |
| Virtual/generated columns | Done | `HA_CAN_VIRTUAL_COLUMNS` flag |
| AUTO_INCREMENT (single PK) | Done | Monotonic counter via catalog |
| AUTO_INCREMENT (composite PK) | Done | Per-row allocation avoids gaps |
| AUTO_INCREMENT after a restart | Done | Seeded from the column's largest value in its index: one end of the index when the column leads it, one scan of the index when it does not, PK or not |
| CHECKSUM TABLE EXTENDED | Done | Inherited `handler::calculate_checksum()` full-scan |
| SHOW ENGINE STATUS | Done | Exposes `g_db->stats()` counters |
| `HA_READ_PREFIX_LAST` (reverse PK prefix scan) | Done | Used by composite PK auto-increment |
| Negative integer ordering | Done | Sign-bit flip (XOR 0x80) on MSB after BE conversion |
| FLOAT/DOUBLE index ordering | Done | IEEE 754 mem-comparable encoding (LE→BE + sign transform) |
| DESC key parts (`PRIMARY KEY (id DESC)`, `INDEX (c DESC)`) | Done | Part's bytes inverted after the mem-comparable transform |
| `HA_READ_AFTER_KEY` (loose index scan) | Done | Used by SELECT DISTINCT / GROUP BY on secondary indexes |
| Batched ALTER / CREATE INDEX on large tables | Done | Bulk-copy mode flushes the copy in `bytecaskdb_bulk_copy_flush_bytes` batches (default 64 MiB); bounded memory regardless of row count |

### Supported data types in indexes

| Type | Index support |
|------|--------------|
| TINYINT, SMALLINT, MEDIUMINT, INT, BIGINT (signed/unsigned) | Full |
| DATE, DATETIME, TIMESTAMP, TIME, YEAR | Full |
| SET, ENUM | Full |
| CHAR, VARCHAR | Full |
| BLOB, TEXT (with prefix length) | Full |
| FLOAT, DOUBLE | Full |
| SPATIAL | Not supported |
| FULLTEXT | Not supported |

Phases A–E and G are functional. The engine handles standard OLTP workloads:
multi-statement transactions, secondary indexes, DDL that survives restart.
80 functional tests pass across all supported features. Phase H (operational
features) is the remaining gap before production use.

---

## Key invariants

- **No writes bypass `MariaDBTxn`.** Every `write_row`, `update_row`,
  `delete_row` goes through `buffer_put` / `buffer_del`. Direct `db->put()`
  is only called from DDL paths (catalog writes from `create()`, `delete_table()`).

- **Snapshot held for the life of the statement, not per-row.** A snapshot
  is taken once in `begin_if_needed()`. All reads in that statement see the
  same consistent state.

- **`apply_batch` returning `nullopt` is not a fatal error.** It means W-W
  conflict: two transactions modified the same key concurrently. The commit
  path maps it to `HA_ERR_LOCK_DEADLOCK`. The application must re-read the
  affected data and rebuild the transaction from scratch — a plain retry of
  the same writes will conflict again.

- **No pointer into the catalog cache escapes `s_catalog_mu`.**
  `catalog_copy_meta` copies `TableMeta` out under the lock; handlers cache
  the index list at `open()` and DML paths use that copy.

- **The catalog in-memory cache is the source of truth for reads; the DB is
  the source of truth for recovery.** At startup, `catalog_init()` rebuilds
  the cache from the DB. DDL updates both atomically (DB write first, then
  cache update under `s_catalog_mu`).

- **Value buffer must outlive BLOB pointer access.** `decode_row` sets BLOB
  field pointers directly into the value buffer. The handler copies the raw
  value bytes into `row_value_buf_` before advancing the scan iterator.
  Never advance an iterator or reuse the value buffer while MariaDB may
  still be reading BLOB data through those pointers.

- **The integer transforms do not apply to VARCHAR/BLOB key parts.**
  `encode_key_parts` dispatches per part: a weights part to
  `write_weights`, a binary one in a secondary key to
  `strip_varlen_length`. Applying the integer transforms to them would corrupt data by
  misinterpreting the `store_length - length` bytes as null indicators. It
  does move a primary-key part's length behind its bytes when the plan says
  so (`varlen_length_last`), and inverts a DESC part whatever its type.