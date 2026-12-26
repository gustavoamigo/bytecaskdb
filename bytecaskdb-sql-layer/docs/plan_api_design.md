# Plan API: a physical algebra for generated plans

Status: **built**, revision 35 (revision 35 with columns of `tsvector` and
`tsquery`, their equality and sort keys (*Text search in the plan API*
below), and `bc_row_peek`, for generated columns (*Generated columns*
below); revision 34 with text search's ranks,
headlines, query operators and `bc_ts_config` (*Text search in the plan API*
below); revision 33 with text search, `bc_tsv` and
`bc_tsq` and their calls (*Text search in the plan API* below), and
`bc_translate`; revision 32 with arrays as key parts and in
aggregates, `bc_key_tarr`, `bc_key_part_tarr`, `bc_agg_min_tarr`,
`bc_agg_max_tarr`, `bc_agg_tarr`, `bc_agg_collect` and `bc_agg_collected`
(*Keys*, *Reads* and *Ephemeral structures* below); revision 31 with the array operators and
functions, `bc_tarr_concat` to `bc_tarr_split` (*Text arrays in the plan
API* below); revision 30 with `BC_SUB_UNNEST`, the rows
of `unnest` (*Text arrays in the plan API* below); revision 29 with
`bc_tarr_any` and `bc_sub_elements`, `ANY` and `ALL` of an array (*Text
arrays in the plan API* below); revision 28 with text arrays, `bc_tarr` and
its calls (*Text arrays in the plan API* below); revision 27 with partial indexes: the
membership masks of `bc_insert`, `bc_insert_on_conflict`,
`bc_insert_or_existing` and `bc_update` (*Partial indexes* below);
revision 26 with jsonb's comparison and
order, `bc_jsonb_cmp`, `bc_sort_key_jsonb` and `bc_sub_has_jsonb`, and
`bc_sort_key_col` of a jsonb column (`jsonb_design.md`, stage 2, *jsonb
comparison and order in the plan API* below); revision 25 with jsonb's containment,
existence, modification and construction, `bc_jsonb_contains`,
`bc_jsonb_exists`, `_exists_any`, `_exists_all`, `bc_jsonb_concat`,
`bc_jsonb_delete_key`, `_delete_index`, `_delete_keys`, `_delete_path`,
`bc_jsonb_set`, `bc_jsonb_set_lax`, `bc_jsonb_insert`,
`bc_jsonb_strip_nulls`, `bc_jsonb_pretty`, the `bc_jsonb_of_*` calls and
`bc_jsonb_build_array` and `_build_object` (`jsonb_design.md`, stage 4,
*jsonb modification and construction in the plan API* below); revision 24
with the cast helpers,
`enum bc_sql_type`, `bc_text_in_i64`, `_f64`, `_bool` and `_bytes`,
`bc_value_text` (which replaced `bc_number_text`), `bc_bytea_text`,
`bc_f64_to_int`, `bc_decimal_rescale`, `bc_decimal_to_f64`,
`bc_f64_to_decimal`, `bc_f64_to_f32`, `bc_i64_to_f32` and
`bc_temporal_cast`, for casts of any expression (#904, stage C1,
*Casts computed per row* below); revision 23 with `bc_agg_min_bytes`,
`bc_agg_max_bytes` and `bc_agg_bytes`, `MIN` and `MAX` of text (#904,
stage M1); revision 22 with jsonb's accessors and casts
out, `bc_jsonb_field`, `bc_jsonb_element`, `bc_jsonb_path` and their `_text`
forms, `bc_jsonb_path_in`, `bc_jsonb_path_add`, `bc_jsonb_typeof`,
`bc_jsonb_array_length` and `bc_jsonb_to_bool`, `_to_i64`, `_to_f64` and
`_to_num`, and `BC_BIGINT` (`jsonb_design.md`, stage 3, *jsonb accessors in
the plan API* below); revision 21 with `BC_T_JSONB`, the `bc_jsonb`
handle and its calls `bc_col_jsonb`, `bc_row_set_jsonb`, `bc_param_jsonb`,
`bc_jsonb_in`, `bc_jsonb_text` and `bc_emit_jsonb`, for the jsonb column
type (`jsonb_design.md`, stage 1, *jsonb in the plan API* below); revision 20 with `BC_E_DATA`, a SQLSTATE
packed in `bc_error_detail` for `BC_E_DATA` and `BC_E_ARITH` (`BC_SQLSTATE`),
and `bc_error_hint` and `bc_error_context`, so a runtime error carries
PostgreSQL's SQLSTATE, DETAIL, HINT and CONTEXT (`jsonb_design.md`, stage 0);
revision 19 with `BC_C_CHECK_OPTION`,
`bc_raise_row` and `bc_error_note`, for `WITH CHECK OPTION`; revision 18 with
`bc_insert_or_existing`, for `INSERT … ON CONFLICT DO UPDATE`; revision 17 with
`bc_insert_on_conflict`, for `INSERT … ON CONFLICT DO NOTHING`; revision 16 with `BC_T_NUM`,
`bc_num_quotient` and `bc_emit_num`, so an `AVG` of an integer or a
`DECIMAL` is one result column; revision 15 with `bc_sub_arg_*`, so a
subquery runs again with arguments, and `bc_sub_end` releasing what its run
made; revision 14 with `bc_concat`, `bc_number_text` and
`bc_substr`, for `||` and `SUBSTRING` of columns, and `algebra/bc_proc.h` for
procedures; revision 13 with the sort-key decoders,
`bc_sort_key_part_*`, for a set operation's `ORDER BY`; revision 11 with `bc_sub_*` and
`BC_E_CARDINALITY`, for subqueries; revision 10 with `bc_null_row`, for outer
joins; revision 9 with `bc_like` and
`BC_E_PATTERN`, for `LIKE`; revision 8 with the sort-key builder,
`bc_sort_key_*` (#579); revision 8 built the sorters, the hash tables and
the aggregates' slots, `bc_sorter_open`'s `keep`, and `bc_agg_null`, and
charged the write set to the statement budget as it grows; revision 7 added the lifetime rule of a loop's storage,
`planner_design.md`, *Memory*, and 64-bit handle generations). This
specifies the plan API of `bytecaskdb-sql-layer`: the calls a generated
plan makes, the guarantees they give, and the language plans are written
in. `algebra/` implements all of it. Nothing in the engine changes for it.

**Plans are only ever ours** (owner decision, 2026-10-20). The layer runs
only plans its own compiler generates, and nothing is designed for plan
text from anywhere else: there is no checker for the subset, and the
runtime runs only the compiler's plans. Plans written by hand for the
plan API's own tests are ours too, and are fine there. The runtime's checks (handles,
the budget, sticky errors, the arithmetic helpers, `BC_E_CORRUPT`) guard
against the compiler's own bugs and against damaged data.

## Purpose

A SQL compiler turns a statement into a physical plan: every access path,
join algorithm, sort and guard decided. This document specifies the API that
plan is written against, and the language the plan is written in. The plan
is a function in a restricted subset of C that calls these functions and
nothing else. The same file is the `EXPLAIN` output, the executable, and
the unit of test.

The API is the only boundary between the two halves of a SQL engine:

- Above it: parser, binder, optimizer, code generator. They read SQL and the
  catalog and write a plan file. Anything else that writes the same file is
  a peer.
- Below it: the engine, a catalog, a key codec, a row format, and this API.
  No planning happens here. A plan says `bc_scan_open` on an index; the
  executor opens that index.

The subset compiles with any C compiler. TinyCC, linked into the layer,
compiles each plan at run time (`plan/tcc_loader.cppm`), and the plan API's
tests link a few hand-written plans with clang (`plans/`). An interpreter,
should a target need one (a WASM build: TinyCC has no WASM backend), is not
built. The API and the guarantees are the same whatever compiles the plan.

What it is not: a general C API for the engine, a wire protocol, or a place
for SQL semantics. Collations, decimals and dates are the compiler's problem;
here every value is a 64-bit integer, a double, a boolean or bytes.

## The guarantee

A plan in the subset (*The language*, below), as the compiler generates
it, has these properties in every tier, whatever its logic does:

- **Memory safe.** It cannot read or write memory outside buffers the API
  manages, and it cannot read a buffer after its owner has released it.
  The plan holds no pointers; every reference is a checked handle.
- **Free of undefined behaviour.** No signed overflow, no division by zero,
  no out-of-range conversion, no uninitialized read, no unsequenced
  modification, no shift, no cast. Each is either impossible in the subset
  or routed through a helper that defines it.
- **Terminating and bounded.** Every loop is driven by an API iteration,
  there is no recursion and no counted loop, and the API enforces a work
  budget and a deadline. A plan ends within its budget whatever its shape.
- **Bounded in memory.** A statement's memory has a budget, the
  `max_bytes` of its `bc_budget`. Every byte the API allocates for the
  statement is charged to it, and passing it is an error, never a spill
  (*Memory*, below).
- **Effect-free until commit.** The only outputs are a write plan and a
  result buffer, both discarded on any error and committed only by the
  runtime after the plan returns.
- **Index-consistent.** A plan writes rows, never index entries. The
  runtime writes every entry of every index the table has when the plan
  runs, so a committed write leaves each index holding exactly one entry per
  row, whatever the plan does.

A wrong plan can therefore do two things: return an error code, or return
or write a wrong answer. The second is what the proof machine's comparison
with PostgreSQL exists to catch (`testing_design.md`). Neither crashes the server, corrupts the engine, or holds a snapshot
past the budget. The only code that can still fault is the API's own
implementation, which is ordinary C++ under the engine's sanitizer and test
regime, and a plan cannot steer it except through checked arguments.

## Decisions, not mechanics

**A plan carries decisions, not mechanics.** This rule is the test for
anything added to the API.

- *Decisions* stay in the plan text, one line each: the access path (a point
  lookup or an index scan), the bounds and the direction, covering read or
  fetch, joins, guards, and NULL semantics. They are what the optimizer
  chose, what `EXPLAIN` must show, and what a reader checks against the SQL.
- *Mechanics* live in the runtime: key encoding, index maintenance and the
  unique checks it needs, column positions, defaults and NULL markers. Each
  follows from the catalog and a decision already on the page, so writing
  it out adds lines a reader skims and a compiler can get wrong, and buys no
  optimization: every API call resolves its handles, checks its generation
  and the sticky error, and type-checks its part, whatever its size.

So a write is one call per row (`bc_insert`, `bc_update`, `bc_delete`), and
the runtime derives the index entries from the table the catalog has when
the plan runs. A key from consecutive parameters is one call
(`bc_key_params`), a column copied to the result one call (`bc_emit_col`),
NULL included. The fine-grained builders stay where the parts come from
several sources, as New-Order's order key, whose `o_id` is read from the
district row. The early return on a NULL parameter stays in the text: in
SQL `id = NULL` matches no row, while a key built from a NULL would match
the NULL entries of a nullable index. That is three-valued logic, a
decision the compiler makes.

## Model

**A plan is a pure function of its parameters and one snapshot.** It reads
only through the snapshot, and its only effects are appending to a write
plan and to a result buffer. It cannot commit, see the clock, draw
randomness or allocate ids. The runtime commits the write plan when the
function returns and, on a conflict, discards both buffers and runs the
function again on a fresh snapshot. Retry is sound because nothing a plan
does is visible until the commit.

**Errors are sticky and returns are neutral.** C has no exceptions and
generated code carries no error checks. When a call fails (I/O, CRC, a
memory bound, a stale handle, overflow, the budget) the context records the
first error, and every later call returns a value that ends the plan: cursor
steps report end of data, iterations report done, gets report not found,
arithmetic returns zero, writes are dropped. Because every loop condition is
an API iteration, the plan unwinds within one pass of each open loop. The
runtime reads `bc_error` after the function returns. No exception ever
crosses into a plan: the whole body of every call is inside one handler,
so an allocation that fails anywhere in a call, a message being built
included, is `BC_E_MEMORY` and not an unwind through the plan's frames,
which TinyCC compiles without unwind tables. A test fails each allocation
of a set of plans in turn and checks this.

**Handles are checked indices.** Cursors, sorters, hash tables, aggregates,
groups, key builders, row builders and views are indices into per-context
tables, each wrapped in its own struct type so the C compiler rejects a
cursor passed as a sorter, with a generation tag so the API rejects a handle
whose owner has moved on. A stale or foreign handle sets `BC_E_HANDLE`. The
generation is 64 bits, drawn once per handle from a counter the context
never resets, so it never repeats within a context: a stale handle never
matches a slot a later handle reuses. Another context's handle is not
checked for: plans are the compiler's, and use only their own context's
handles. Plans are regenerated from SQL, never stored, so the
handles' layout can change with the API.

**Views are handles with a lifetime the API tracks.** A view names bytes
the API owns: a cursor's current record, a parameter, a value returned by a
read, or something built. It lives as *Memory* below says: a view made in a
loop goes when that loop steps, a cursor's view also when that cursor
steps or closes, and a view made outside every loop lives until the context
is reset. Reading through an invalidated view is an error, not a read.
`bc_pin` copies a view to extend it to the reset. The zero handle is the
empty view: every neutral return yields it, and `bc_empty` makes one on
purpose.

**A row view knows its table.** A view returned by `bc_get` on a row key or
by `bc_scan_row` is a *stored* row of that key's table; a view returned by
`bc_row_end` is a *built* row of the builder's table; and one returned by
`bc_row_peek` or `bc_null_row` is a *draft*, which is read as the others are
and which no write takes. The column decoders
read only row views, and only columns of the view's table;
`bc_update` and `bc_delete` take only a stored row as the old one, so the
index entries they remove are the ones the snapshot holds. Any other view
passed as a row is `BC_E_HANDLE`.

**Views copy by default.** A cursor copies each entry's key and value into
buffers it owns as it steps; `bc_get` copies the record into the arena. The engine's own read API already copies into a caller buffer,
so this costs one copy per row, tens of nanoseconds against a record read
of several hundred, and makes a stale view fail its generation check rather
than touch a buffer-pool frame the engine may have released. Lending the
engine's buffers instead is an optimization behind the same calls, taken
only if the harness shows the copy.

**A constraint error is never retried.** `BC_E_CONSTRAINT`, with a detail
code, is a sticky error of its own family: the plan unwinds like any other
failure, and the runtime reports it and does not retry. `bc_insert` and
`bc_update` set it for a duplicate primary or unique key, and the row
builder for a value outside its column's declared type (`BC_C_RANGE`) and
for a NULL in a NOT NULL column (`BC_C_NOT_NULL`), both with the table's
id, since column ids are per table; the message names the column. A plan
sets it itself with `bc_raise`. This is how a duplicate reaches the client as an
error rather than as a conflict: the engine reports every failed
precondition of a batch as the same conflict, so the runtime checks the
snapshot first, raises if the key is taken, and keeps a guard for the race.
On a retry after a genuine race the check runs again on the fresh snapshot
and reports the duplicate correctly.

**A loop's step owns what it allocates.** This is the lifetime rule, the
contract every plan is written to:
- A loop is driven by an API iteration: `bc_scan_next` on a cursor,
  `bc_sorter_next` on a sorter, `bc_hash_next` on a hash table probe, or
  `bc_agg_next` on an aggregate. A step is from one call that moves the
  loop to an entry to the next call on it.
- What the API allocates for the plan during a step is the step's: views,
  key and row builders and what they hold, copies (`bc_get`'s records, keys
  from `bc_key_params` and `bc_key_successor`, `bc_row_key`'s, decoded key
  parts, `bc_col_key`'s), and cursors and hash table probes opened in it.
  A view of a structure's contents (`bc_sorter_next`'s, `bc_sorter_nth`'s,
  `bc_hash_next`'s, `bc_agg_next`'s group key) is a handle like any other:
  it reads the structure's copy, and goes with the step it was made in.
  A sorter's `bc_sorter_nth` view also goes at the next `bc_sorter_nth` on
  that sorter, which takes its slot, so a loop over `nth` holds one view.
- All of it goes when the loop steps again, reaches its end, or its cursor
  closes. Loops nest: an outer loop's step also ends every step inside it.
  So a key built for one probe, an inner row and a group key all go when
  the outer row moves on.
- What is made during a step is that step's, the innermost one's, whatever
  it was made from: `bc_col_key` on an outer row inside an inner loop
  makes a key of the inner step, which goes when the inner loop steps.
- A loop the plan can leave before its iteration reports the end (an `if`
  of one step, as MIN's first entry is, or a LIMIT's counter) is left on
  an entry, with its step still open. The plan closes its cursor right
  after such a loop, and codegen emits that `bc_scan_close`. Until the
  close, what the plan makes is still that step's, and goes with it.
- What outlives a step: pins (`bc_pin`), the contents of blocking
  structures (sorters, hash tables, aggregate groups, until
  `bc_agg_clear` drops them), the write set, and result rows. A view made outside every loop, such as a scan's bounds,
  lives until reset.

A handle used after its step ended is `BC_E_HANDLE`, not a read: each
handle carries a generation its entry holds, drawn from a counter the
context never resets.

**The rule assumes loops nest.** A loop's step is opened when its iteration
moves to an entry and closed when the loop moves again, and the open steps
are a stack: a step ending ends every step above it. Stepping an outer loop
inside an inner one, or two loops in turn, would end steps out of order,
and release what a loop still on its entry made. Plans are ours, and
codegen emits only nested loops, so nothing checks for interleaved stepping. Streaming operators therefore hold memory bounded by
the depth of the pipeline, not by the number of rows; only pins,
structures and results grow.

The API keeps this without the plan's help: it marks its handle tables and
its arena of 64 KiB chunks when a loop moves to an entry, and cuts them
back to the mark when the step ends. Pins go in an arena of their own.
The arena keeps one chunk across resets.

**Memory is the statement's, and charged to its budget.** Every byte the
API allocates for the statement is charged to its memory budget,
`bc_budget::max_bytes` (0: none), as `max_reads` charges work, and released
when its step ends or the context is reset:
- the keys it builds, as their parts are added, and the copies above;
- each row a builder finishes;
- a cursor's bounds and the entry it is on: its key, its value and an index
  entry's fetched row, released as it steps;
- each handle it gives the plan, a view, a pin, a key or row builder, a
  cursor or a hash table probe, a fixed amount per handle:
  `kViewEntryBytes`, `kKeyEntryBytes`, `kRowEntryBytes`, `kCursorEntryBytes`
  and `kHashIterEntryBytes` (`algebra/runtime.cppm`);
- each sorter, hash table and aggregate opened, `kSorterBytes`,
  `kHashBytes` or `kAggBytes`, and an aggregate a byte per slot for its
  slots' kinds;
- each aggregate group's key, `kGroupEntryBytes` for the aggregate's own
  node, and `kAggSlotBytes` per slot;
- each sorter entry's sort key and payload, and `kSortEntryBytes` for its
  node; a top-n sorter that replaces an entry is charged the difference in
  bytes, and one that refuses an entry nothing;
- each hash table payload, and `kHashEntryBytes` for its node, and each key
  once, when it is new to the table;
- each result row, with its 4-byte length;
- the write set, below.

It counts fixed amounts, not what the allocator reports, so the accounting
is deterministic: a plan holds the same bytes on every run over the same
data. The items above are charged the bytes requested and their fixed
amounts. The write set's items are charged a conservative bound instead:
each buffer at its capacity plus `kAllocBytes`, each slot at twice its
size, as listed below. One thing is not charged: **a row still
being built**, until `bc_row_end` finishes it.

**The write set is statement memory.** It is what the statement keeps until
commit: its effects (puts, deletes, range deletes and guards, FOR UPDATE's
included, and a unique index's range guards), its insert claims and its
locked rows, with the tables it writes. Beside it the statement keeps the
row keys, unique prefixes and ranges it wrote, to refuse a second write.
All of it is charged to the statement budget as the call adds it, before
the item is pushed, and a count the budget refuses leaves nothing charged
and nothing added. A copy of a view is counted by the view's size, its
capacity, before it is made. A key the runtime encoded is moved in and
charged its capacity just after it is encoded, so the budget can be passed
by the keys of the one write being made: a bounded overshoot, since a key
is bounded by the key ceiling. One helper, `push_write`, does the count and the push for
effects, claims and locks. A throw fails the statement, and a failed
statement's charges go at reset: none is released on the way out of a
throw. The reset clears the write set's vectors; one whose capacity is
above `kKeptWriteSlots` it frees, so a pooled context keeps none of a large
statement's slots, and one at or below it keeps its storage, uncharged, as
bounded scratch for the next statement.

The count is a conservative bound on the memory held, by fixed amounts
(`algebra/runtime.cppm`, which `plan_api.cpp` checks against what they
stand for), so it is the same on every build:
- each buffer, its capacity plus `kAllocBytes` for the allocator's header
  (`held_bytes`, the one size of a buffer, the overlay's included);
- each effect, claim and lock, its slot in its vector at twice its size
  (`kEffectSlotBytes`, `kClaimSlotBytes`, `kLockSlotBytes`), since a vector
  grows to at most that, and a table's first write `kTableSlotBytes`;
- each effect's entry in the commit's `WritePlan`, which copies its
  buffers: the copies, and its slot or node (`kPlanWriteSlotBytes`,
  `kPlanKeyGuardNodeBytes`, `kPlanRangeGuardSlotBytes`), and a table's
  first write the commit's guard on its record. The commit builds the plan
  while the effects, or a transaction's overlay and guards, are alive, so
  both are counted, and a plan that would pass the bound fails at the
  call that passes it, with nothing committed. In a transaction too, so its
  commit needs nothing its statements were not held to;
- in a transaction, each write's node in the overlay (`kOverlayNodeBytes`);
- each row, prefix or range written, its node (`kWrittenRowNodeBytes`,
  `kUniqueNodeBytes`, `kRangeNodeBytes`).

`effect_bytes`, `table_bytes`, `claim_bytes` and `lock_bytes` are the one
size of an item, for both bounds. In a transaction, `bc_txn_add` moves the
statement's write set to the transaction: it releases it from the statement
budget and adds it to what the transaction holds against
`TransactionOptions::max_bytes`, counted by the same functions
(`docs/transaction_design.md`, *Limits*). Each call of a transaction's
statement checks the transaction's room for the write set it would reach,
so `bc_txn_add` needs no check of its own. What the transaction holds
includes each item's entry in the commit's `WritePlan` (an overlay node
counts its own), so `bc_txn_commit` needs no check either: no transaction
fails at commit for memory its statements did not reserve.

There is no other bound on the write set. The engine refuses a write plan
over its 1 GiB batch limit at commit, with `std::invalid_argument`, which
is `BC_E_LIMIT` (SQLSTATE 54000) with nothing written; under the default
64 MiB budget a statement's write set never reaches it.

So a bulk write is bounded by the statement budget, as any other memory
is: an autocommit `UPDATE` holds about 720 bytes a row of 100 bytes until commit, and
one of 200K rows passes 64 MiB and fails with `BC_E_LIMIT` at the row that
passes it, with nothing committed. With the budget raised to 1 GiB, one of
1M rows runs. An autocommit `SELECT … FOR UPDATE` is bounded the same way,
by its guards.

A charge past the budget is `BC_E_LIMIT` (SQLSTATE 54000), a limit
the layer sets: checked before the bytes are allocated wherever their size
is known first, and otherwise right after, so a statement passes it by at
most one record. A real allocation failure, `std::bad_alloc`, stays
`BC_E_MEMORY` (53200). Either error is sticky, so nothing the statement
did is committed, and inside a transaction it aborts at `bc_txn_add`.
There is no spill. The embedded API passes `DatabaseOptions::
statement_memory_bytes`, 64 MiB by default.

**One cap across statements and transactions.** The context and the
transaction built on one database share its memory cap (`DatabaseOptions::
max_memory_bytes`; 0, none). Each charge that takes a statement past what it
reserved reserves more, in steps of 1 MiB, with one atomic operation, and a
charge the cap has no room for is `BC_E_MEMORY` (53200): an error like
`BC_E_LIMIT`, set before the allocation, sticky, and never a wait. A
statement returns its reservation when the context is reset. `bc_txn_add`
moves to the transaction what of it covers the write set the transaction
takes in, which the transaction returns when it is aborted or freed. Since
the statement reserved at least what it held, taking it in does not fail on
the cap. Should the count still grow by more than that reservation,
`bc_txn_add` reserves the difference as any charge does, and past the cap
fails with `BC_E_MEMORY` and aborts the transaction: the cap's count never
passes the cap unchecked.

**A cursor's copy is reserved too.** A cursor's pin (`bc_txn_overlay_pin`)
holds back the overlay as it stood, which the transaction's next write
copies; the transaction's bound counts it (`pinned_bytes`), and so does its
reservation of the cap, taken at the pin with one atomic operation:
`BC_E_MEMORY` there fails the `DECLARE` and aborts the transaction. A hold
cursor outlives the transaction and its reservation, so `bc_txn_hold` moves
its pin's share to the hold, which returns it when freed: the copy stays
counted until the cursor closes, and is counted once. Not counted, here as
for any transaction: the tree nodes and data files a snapshot keeps.

**The API meters the work.** `bc_ctx_begin` sets a budget in record reads
and cursor steps, a deadline and a cancel flag. Every read and every step
charges the budget, and every 64 the API checks the flag, which another
thread may set, and the deadline. Exhausting the budget, a set flag or a
passed deadline sets `BC_E_BUDGET` and the plan unwinds. Compute between API calls is
straight-line and finite, so the budget bounds the whole execution without
help from the compiler. An interpreter, if a target ever needs one, would
add a fuel counter on backward branches, which compiled plans do not need.

**One context, one thread.** A context is used by one thread at a time.
Contexts run concurrently on different threads; reads scale as the engine's
reads scale, and commits go through the engine's group commit. A plan never
blocks: reads are lock-free and the commit happens after it returns.

**Within a plan, reads see the snapshot, not the plan's own writes.** In a
transaction, "the snapshot" is the transaction's view: its snapshot plus
the writes of its earlier statements (`docs/transaction_design.md`). This
is SQL statement semantics: a statement sees the state before it began. The
runtime's unique checks read the snapshot too. A second write of a row the
plan already wrote is refused (`BC_E_HANDLE`): `bc_update` and `bc_delete`
derive the entries they remove from the snapshot's row, so a second write
would leave the first one's entries without a row. Only a wrong plan
reaches it, since one SQL statement affects each row at most once. The
exceptions are writes that put a new row at a key, a `bc_insert`, a
`bc_insert_on_conflict` or a `bc_update` that moves a row's primary key:
- into a key the plan already put a row at, it is `INSERT … VALUES (1, …),
  (1, …)`, a duplicate key, and raises `BC_C_UNIQUE` (SQLSTATE 23505, as
  PostgreSQL reports it), never retried; `bc_insert_on_conflict` with the
  key under its arbiter skips the row instead, as `ON CONFLICT DO NOTHING`
  skips the second of two rows with one key, and `bc_insert_or_existing`
  raises `BC_E_CARDINALITY` (21000), as `ON CONFLICT DO UPDATE` refuses to
  affect a row twice;
- into a key the plan vacated (it moved or deleted the row there), it takes
  the key, whatever the snapshot holds: the vacating write is in the plan,
  and the engine checks it for a concurrent change. That is PostgreSQL's
  row-by-row unique check, which lets `UPDATE t SET id = id - 1` move each
  row into the key the row before it left, and refuses `SET id = id + 1`
  when a row moves into a key a row not yet moved still holds.

The tracking spans the execution, every run between `bc_ctx_begin` and the
commit: those runs share the snapshot and the write plan, and each derives
the entries it removes from the snapshot's row, so a row written by one
run and again by a later one would keep both runs' entries. In a
transaction the tracking spans one statement: a later statement reads the
earlier one's row through the transaction's view and derives its entries
from that. The affected-row count is each run's own. Two writes of one
execution that give two rows one unique value are `BC_C_UNIQUE` too, or
under `bc_insert_on_conflict`'s arbiter a skip: the runtime records each
unique prefix the execution writes, which its snapshot can't see.
`bc_insert_on_conflict` reads these records and the view before it records
anything, so a row it skips leaves none; so does `bc_insert_or_existing`,
which gives the row that holds the key instead of skipping.
Read-your-own-writes across statements in an interactive transaction is an
overlay the reads and cursors read through: `docs/transaction_design.md`,
*The transaction's view*.

**A row a plan reads and then writes needs no guard.** The row's key is in
the write set, and the engine refuses a write plan with a snapshot when
any key it writes changed since that snapshot (the engine's `CONTRACT.md`). So
`UPDATE … SET qty = qty - 1` is first-committer-wins: a concurrent update
or delete of the row makes the commit a conflict, retried on a fresh
snapshot, and no update is lost or applied to a deleted row (tests: "plan
writes: concurrent read-then-write of one row loses no update", "… a delete
racing updates of one row has one outcome"). A guard
(`bc_guard_unchanged`, `bc_guard_range`) is needed only for what a plan
reads and does *not* write: another row whose value decided the write, a
range that decided which rows qualify, a key found absent. Without those
guards a plan has snapshot isolation; with them, serializable conflict
detection.

## Types and constants

```c
#include <stdint.h>
#include <stdbool.h>

typedef struct bc_ctx bc_ctx;                       /* opaque; one per executing plan */

/* Handles: an index and a generation, each in its own struct type. The
   generation is 64 bits: one is drawn per handle, and it never repeats
   within a context. */
typedef struct { uint32_t i; uint64_t g; } bc_view;   /* bytes the API owns */
typedef struct { uint32_t i; uint64_t g; } bc_cursor;
typedef struct { uint32_t i; uint64_t g; } bc_sorter;
typedef struct { uint32_t i; uint64_t g; } bc_hash;
typedef struct { uint32_t i; uint64_t g; } bc_hash_iter;
typedef struct { uint32_t i; uint64_t g; } bc_agg;
typedef struct { uint32_t i; uint64_t g; } bc_group;
typedef struct { uint32_t i; uint64_t g; } bc_key;    /* a key under construction */
typedef struct { uint32_t i; uint64_t g; } bc_row;    /* a row under construction */

typedef void (*bc_plan_fn)(bc_ctx *);               /* every plan has this signature */

enum bc_error_code {
  BC_OK = 0,
  BC_E_IO,          /* std::system_error from the engine */
  BC_E_CORRUPT,     /* CRC mismatch or unparseable record */
  BC_E_MEMORY,      /* an allocation failed (std::bad_alloc) */
  BC_E_BUDGET,      /* work budget or deadline exhausted, or the statement cancelled */
  BC_E_LIMIT,       /* key or value over the engine's limits, or the statement over its memory budget */
  BC_E_HANDLE,      /* stale, foreign or out-of-range handle, or a table, index or column the plan's
                       bc_schema_ref does not declare, or not of the type used: a plan bug */
  BC_E_ARITH,       /* integer overflow, division by zero, out-of-range conversion */
  BC_E_CONSTRAINT,  /* never retried; raised by the runtime (BC_C_UNIQUE from bc_insert and bc_update,
                       BC_C_RANGE and BC_C_NOT_NULL from the row builder) or by the plan with bc_raise */
  BC_E_LAYOUT,      /* plan incompatible with the live catalog, or a row violates its layout */
  BC_E_DEGRADED,    /* engine degraded; writes refused */
  BC_E_CLOSED,
  BC_E_UNKNOWN,     /* a commit failed and degraded the engine: its batch may have reached the data
                       file, so its outcome is unknown, never "nothing written" (SQLSTATE 08007) */
  BC_E_PATTERN,     /* bc_like reached a pattern's escape character at its end (SQLSTATE 22025) */
  BC_E_CARDINALITY, /* a BC_SUB_VALUE subquery emitted a second row (SQLSTATE 21000) */
  BC_E_READ_ONLY,   /* a write, guard or DDL in a transaction begun read-only (SQLSTATE 25006) */
  BC_E_DATA,        /* a value a call cannot take or make: its SQLSTATE in bc_error_detail
                       (BC_SQLSTATE), its DETAIL, HINT and CONTEXT in bc_error_note,
                       bc_error_hint and bc_error_context */
};

/* A SQLSTATE as bc_error_detail carries it for BC_E_DATA and BC_E_ARITH:
   PostgreSQL's MAKE_SQLSTATE, five characters of six bits each (the
   character less '0'), the first in the lowest bits, 30 bits in all. */
#define BC_SQLSTATE(c1, c2, c3, c4, c5) /* ... */

enum bc_scan_flags {
  BC_SCAN_FORWARD = 0,
  BC_SCAN_REVERSE = 1u << 0,
  BC_SCAN_PREFIX  = 1u << 3,   /* hi ignored: every key with lo as prefix */
};
/* Bits 1 and 2 were LO_EXCLUSIVE and HI_INCLUSIVE in revision 1; they stay
   unassigned so a plan that still passes them is refused, not misread. */
/* Bounds are always [lo, hi). There are no exclusive-lo or inclusive-hi
   flags: an index key carries the primary key after the bounded part, so an
   entry equal to a partial bound still sorts after it. "name > $1" is
   lo = bc_key_successor(key(name)); "name <= $2" is hi = successor. */

enum bc_constraint {   /* the detail of BC_E_CONSTRAINT; the compiler emits the object id with it */
  BC_C_UNIQUE = 1, BC_C_NOT_NULL, BC_C_CHECK, BC_C_FOREIGN_KEY,
  BC_C_RANGE,          /* a value outside its declared type: SMALLINT, INTEGER, REAL, TEXT and
                          VARCHAR(n) (UTF-8, n code points), DECIMAL(p, s), DATE, TIMESTAMP, TIME */
  BC_C_CHECK_OPTION,   /* a row written through a view WITH CHECK OPTION that a checked WHERE does not hold
                          true of; the object id is the view's (bc_raise_row) */
};

enum bc_layout_detail {  /* the detail of BC_E_LAYOUT; every BC_E_LAYOUT carries one */
  BC_L_ROW = 0,           /* a row written to a table it is not of, or a column its layout lacks */
  BC_L_INCOMPATIBLE = 1,  /* bc_ctx_run refused the plan's bc_schema_ref: recompile it */
  BC_L_PLAN = 2,          /* the plan or its bc_schema_ref is malformed, a compiler bug: an unknown result
                             type, a result row too wide, result rows emitted out of order or off their
                             declared types */
  BC_L_RETIRED = 3,       /* a stored row of a layout generation REBUILD retired */
};

enum bc_commit_result { BC_COMMITTED, BC_CONFLICT, BC_FAILED /* see bc_error */ };

typedef struct {
  uint64_t max_reads;       /* record reads and cursor steps, together; 0 = none */
  uint64_t max_bytes;       /* memory the statement holds, as bytes requested; 0 = none */
  uint64_t deadline_ns;     /* monotonic; 0 = none */
  const uint8_t *cancel;    /* nonzero once another thread cancels the statement, read with an
                               atomic load where deadline_ns is checked; null = none */
} bc_budget;

/* The runtime's objects, opaque to a plan: the open engine, the live
   catalog, and the parameters bound for one execution. */
typedef struct bc_db bc_db;
typedef struct bc_catalog bc_catalog;
typedef struct bc_params bc_params;

/* A column a plan reads or sets, as compiled: its table, its permanent
   column id, and its bc_type. No position: the runtime finds that. */
typedef struct { uint32_t table, col; uint8_t type; } bc_col_ref;

/* What a plan was compiled or last checked against, and the types of the
   rows it emits, in emit order. bc_ctx_run checks the objects and columns
   against the pinned catalog version (docs/catalog_design.md,
   *Compatibility*) on every run; the result layout is the plan's own and
   is not a catalog object. */
typedef struct {
  uint64_t catalog_version;                                     /* compiled or last checked against; for messages */
  const uint32_t   *objects_read;    uint32_t n_read;           /* tables and indexes it names */
  const uint32_t   *tables_written;  uint32_t n_written;        /* tables whose rows it writes */
  const bc_col_ref *cols;            uint32_t n_cols;           /* every column it reads or sets */
  const uint8_t    *result_types;    uint32_t n_result;         /* bc_type codes */
} bc_schema_ref;

enum bc_type { BC_T_I64 = 1, BC_T_F64 = 2, BC_T_BOOL = 3, BC_T_BYTES = 4, BC_T_NUM = 5, BC_T_JSONB = 6 };
```

`BC_T_NUM` is PostgreSQL's `numeric` as its text (`numeric_out`), held as a
view, as bytes are: a result or subquery column a plan computes and emits
(an `AVG` of an integer or a `DECIMAL`), or a column declared `NUMERIC`
without a precision, never a key's part. A column of it is read with
`bc_col_bytes` and set with `bc_row_set_bytes` or `bc_row_set_param`, which
store the text as PostgreSQL's `numeric_in` reads it, written back as
`numeric_out` writes it, and refuse text that is no number with
`BC_C_RANGE` (22P02, or 22003 past numeric's format). The
compiler refuses to key, compare or deduplicate one (`std::logic_error`),
and the runtime's key builders refuse one the same way.

`BC_T_JSONB` is a jsonb value: a column declared `jsonb` or a result, never
a key's part (*jsonb in the plan API*).

### jsonb in the plan API

Revision 21 (`jsonb_design.md`, *Plan API for jsonb*). A jsonb value in a
plan is a `bc_jsonb`, `typedef struct { uint32_t i; uint64_t g; }
bc_jsonb;`, a view of one node of the binary layout without its format
byte, in the same view table as a `bc_view`, its entry tagged as jsonb.
Only the calls below take or return one, so a plan that hands one to
`bc_emit_bytes`, `bc_concat`, `bc_like` or a `TEXT` column does not
compile. C still lets a plan forge one handle from the other's fields, so
the tag is checked both ways: every jsonb call refuses an untagged view,
and every bytes call (the generic `resolve()`) a tagged one, each with
`BC_E_HANDLE`. The empty handle is no jsonb value (`BC_E_HANDLE`); a NULL
is the plan's to test first, as for every type.

```c
bc_jsonb bc_param_jsonb(bc_ctx *, uint32_t i);
void     bc_emit_jsonb(bc_ctx *, bc_jsonb);
bc_jsonb bc_col_jsonb(bc_ctx *, bc_view row, uint32_t col);
void     bc_row_set_jsonb(bc_ctx *, bc_row, uint32_t col, bc_jsonb);
bc_jsonb bc_jsonb_in(bc_ctx *, bc_view text);
bc_view  bc_jsonb_text(bc_ctx *, bc_jsonb);
```

| Function | What it does |
|---|---|
| `bc_param_jsonb` | Parameter `i`'s text parsed as `jsonb_in` reads it, once per execution: the node is kept, pinned, until reset, and a second call returns the same handle. One a subquery or `bc_sub_arg_*` sets is parsed per call, the step's. Text that is no JSON is `BC_E_DATA` with jsonb_in's SQLSTATE, DETAIL and CONTEXT (22P02, 22P05, 22003, 22021, 54001). |
| `bc_col_jsonb` | A jsonb column's node: its format byte checked (`BC_E_CORRUPT` for one this build does not write), the node a sub-view with the row's lifetime, as `bc_col_bytes`. NULL gives the empty handle. `bc_col_bytes` of a jsonb column, and `bc_row_set_bytes` into one, are `BC_E_HANDLE`. |
| `bc_row_set_jsonb` | Sets a jsonb column from a node, after the full check of the layout (`BC_E_CORRUPT`), writing the format byte and the node; the bytes stay charged to the row until it is ended. |
| `bc_row_set_param` of a jsonb column | Parses the parameter's text into the column, as `bc_param_jsonb` reads it. |
| `bc_jsonb_in` | Text parsed as `bc_param_jsonb` parses it, into the step's storage: a cast of text to jsonb. |
| `bc_jsonb_text` | The node's text (`jsonb_out`'s) in a new view, the step's: a cast to text. Its length is computed first and charged before a byte is written; past 1 GiB - 1 it is `BC_E_DATA` 54000. |
| `bc_emit_jsonb`, `bc_emit_col` of a jsonb column | The value's text as the next result column; a `BC_T_JSONB` result column takes only these. |

Every call charges what it allocates to the statement's budget before it
allocates it (`BC_E_LIMIT` past it): the parser's node array, key index and
key pool, the encoded value, the walks' stacks and every text. A stored
value that breaks a decoding rule is `BC_E_CORRUPT` at the read that meets
it. The calls parse and print through `sql/jsonb.cppm`; a set operation's
sorter carries a jsonb through its text (`bc_jsonb_text`, read back with
`bc_jsonb_in`), and no other key, sort key, group key or subquery takes one
(`BC_E_HANDLE`, or `std::logic_error` in the compiler).

### jsonb accessors in the plan API

Revision 22 (`jsonb_design.md`, stage 3). Each call that can give SQL NULL
returns `false` for it and writes nothing to `*out`; a NULL `out` is
`BC_E_HANDLE`. A node found is a slice of its source, a `bc_jsonb` with the
source's lifetime (a row's dies with its step) and no copy. A lookup reads
only what it needs, bounds-checked as the full check reads it: a key by
binary search over the object's sorted keys (O(log n)), an index by one
table read (O(1)); a damaged value is `BC_E_CORRUPT` at the read that meets
it.

```c
bool     bc_jsonb_field(bc_ctx *, bc_jsonb j, bc_view key, bc_jsonb *out);
bool     bc_jsonb_field_text(bc_ctx *, bc_jsonb j, bc_view key, bc_view *out);
bool     bc_jsonb_element(bc_ctx *, bc_jsonb j, int64_t i, bc_jsonb *out);
bool     bc_jsonb_element_text(bc_ctx *, bc_jsonb j, int64_t i, bc_view *out);
bc_view  bc_jsonb_path_in(bc_ctx *, bc_view text);
bc_view  bc_jsonb_path_add(bc_ctx *, bc_view path, bc_view element, bool null);
bool     bc_jsonb_path(bc_ctx *, bc_jsonb j, bc_view path, bc_jsonb *out);
bool     bc_jsonb_path_text(bc_ctx *, bc_jsonb j, bc_view path, bc_view *out);
bc_view  bc_jsonb_typeof(bc_ctx *, bc_jsonb j);
int64_t  bc_jsonb_array_length(bc_ctx *, bc_jsonb j);
bool     bc_jsonb_to_bool(bc_ctx *, bc_jsonb j);
int64_t  bc_jsonb_to_i64(bc_ctx *, bc_jsonb j, uint32_t int_type, uint32_t object_id);
double   bc_jsonb_to_f64(bc_ctx *, bc_jsonb j, bool real);
bc_view  bc_jsonb_to_num(bc_ctx *, bc_jsonb j);
```

| Function | What it does |
|---|---|
| `bc_jsonb_field` | `j -> key`: NULL for no such key, or `j` no object. |
| `bc_jsonb_element` | `j -> i`, from the end when negative (-1 the last): NULL outside the array or for an object; a scalar is an array of itself. |
| `_text` forms | `->>`: NULL for a JSON null; a string's stored bytes, de-escaped, with no copy (checked UTF-8 without a NUL byte); any other value's text, `jsonb_out`'s, in the step's storage. |
| `bc_jsonb_path_in` | A `text[]`'s text read as `array_in` reads it, every dimension flat, as a path: a u32 count, then each element's u32 length (`0xFFFFFFFF` for NULL) and bytes, the step's. Its errors are `BC_E_DATA` with `array_in`'s SQLSTATE and DETAIL (22P02, 54000, 2202E). The empty view is the empty path. |
| `bc_jsonb_path_add` | The path with one more element (NULL when `null`): `ARRAY[…]`'s. |
| `bc_jsonb_path` | `j #> path`, as `jsonb_get_element` walks it: an object takes the element as a key, an array as an index (its text as `strtoint` reads it), a scalar, a NULL element or a missing step ends it with NULL; the empty path is `j`. A view that is no path is `BC_E_HANDLE`. |
| `bc_jsonb_typeof` | `jsonb_typeof`'s name of the value. |
| `bc_jsonb_array_length` | Its elements; a scalar or an object is `BC_E_DATA` 22023. |
| `bc_jsonb_to_bool`, `_to_i64`, `_to_f64`, `_to_num` | The casts out: a value of another type is `BC_E_DATA` 22023 (`cannot cast jsonb string to type integer`). `_to_i64` rounds half away from zero and, outside `int_type` (`BC_SMALLINT`, `BC_INTEGER`, `BC_BIGINT`), raises `BC_C_RANGE` on `object_id` as `bc_check_int` does; `_to_f64` reads the number's text as `float8in` (`float4in` for `real`, its `float`'s value), its range error `BC_E_DATA` 22003; `_to_num` is the number's text, `BC_T_NUM`. |

Every text these make, and every path, is charged to the statement's budget
before it is allocated (`BC_E_LIMIT` past it); a lookup allocates nothing
but its handle.

### jsonb modification and construction in the plan API

Revision 25 (`jsonb_design.md`, stage 4). Each call is PostgreSQL 17's
operator or function of the same meaning; its NULL rules are the plan's
(strict, but for `bc_jsonb_set_lax`'s value and treatment and the build
calls' arguments, which the call reads with their NULL marks). A value
built is a new node in the step's storage: what it does not change is
copied as byte ranges, its working buffers and its result are charged
before they are allocated (`BC_E_LIMIT` past the budget), and its depth
(past 10000, 54001) and size (past 2^28 - 1 bytes, 54000) are checked
before it is written. A call that changes nothing returns its input's own
handle. A path is one `bc_jsonb_path_in` or `bc_jsonb_path_add` made; any
other view is `BC_E_HANDLE`. Errors are `BC_E_DATA` with PostgreSQL's
SQLSTATE, message, DETAIL and HINT; a damaged value is `BC_E_CORRUPT`.

```c
bool     bc_jsonb_contains(bc_ctx *, bc_jsonb a, bc_jsonb b);
bool     bc_jsonb_exists(bc_ctx *, bc_jsonb j, bc_view key);
bool     bc_jsonb_exists_any(bc_ctx *, bc_jsonb j, bc_view path);
bool     bc_jsonb_exists_all(bc_ctx *, bc_jsonb j, bc_view path);
bc_jsonb bc_jsonb_concat(bc_ctx *, bc_jsonb a, bc_jsonb b);
bc_jsonb bc_jsonb_delete_key(bc_ctx *, bc_jsonb j, bc_view key);
bc_jsonb bc_jsonb_delete_index(bc_ctx *, bc_jsonb j, int64_t i);
bc_jsonb bc_jsonb_delete_keys(bc_ctx *, bc_jsonb j, bc_view path);
bc_jsonb bc_jsonb_delete_path(bc_ctx *, bc_jsonb j, bc_view path);
bc_jsonb bc_jsonb_set(bc_ctx *, bc_jsonb j, bc_view path, bc_jsonb value, bool create);
bc_jsonb bc_jsonb_set_lax(bc_ctx *, bc_jsonb j, bc_view path, bc_jsonb value, bool value_null, bool create, bc_view treatment,
                          bool treatment_null);
bc_jsonb bc_jsonb_insert(bc_ctx *, bc_jsonb j, bc_view path, bc_jsonb value, bool after);
bc_jsonb bc_jsonb_strip_nulls(bc_ctx *, bc_jsonb j);
bc_view  bc_jsonb_pretty(bc_ctx *, bc_jsonb j);
bc_jsonb bc_jsonb_of_i64(bc_ctx *, int64_t v, uint32_t sql_type, uint32_t scale);
bc_jsonb bc_jsonb_of_f64(bc_ctx *, double v, bool real, bool key);
bc_jsonb bc_jsonb_of_bool(bc_ctx *, bool v);
bc_jsonb bc_jsonb_of_text(bc_ctx *, bc_view text);
bc_jsonb bc_jsonb_of_num(bc_ctx *, bc_view numeric_text);
bc_jsonb bc_jsonb_build_array(bc_ctx *, uint32_t n, const bc_jsonb *args, const bool *nulls);
bc_jsonb bc_jsonb_build_object(bc_ctx *, uint32_t n, const bc_jsonb *args, const bool *nulls, const bool *composite);
```

| Function | What it does |
|---|---|
| `bc_jsonb_contains` | `a @> b` (and `b <@ a`), `JsonbDeepContains` walked iteratively: an object's pairs, an array's elements in any order, nested values contained, numbers by value; a top-level scalar is an array of itself to an array, never containing one. |
| `bc_jsonb_exists`, `_exists_any`, `_exists_all` | `?`, `?|`, `?&`: a top-level key or a string element; a path's NULL elements skipped. |
| `bc_jsonb_concat` | `a || b`: objects merged (`b`'s keys win), arrays joined, anything else an array of both. |
| `bc_jsonb_delete_key`, `_delete_index`, `_delete_keys`, `_delete_path` | `j - key`, `j - i`, `j - text[]`, `j #- path`; 22023 for a scalar or an object by index, 2202E for a path of two dimensions, 22004 for a NULL element the walk reaches, 22P02 for an array index that is no integer. |
| `bc_jsonb_set`, `bc_jsonb_insert` | `jsonb_set(j, path, value, create)` and `jsonb_insert(j, path, value, after)`, as `setPath`; 22023 `cannot set path in scalar`, `cannot replace existing key` with its HINT. |
| `bc_jsonb_set_lax` | `jsonb_set_lax`: with `value_null`, by the treatment (22023 for other text or `treatment_null`; 22004 with DETAIL and HINT for `raise_exception`). |
| `bc_jsonb_strip_nulls`, `bc_jsonb_pretty` | Every object pair whose value is null dropped; `jsonb_pretty`'s text. |
| `bc_jsonb_of_*` | `to_jsonb` of a value: an integer, DECIMAL (at `scale`), date, time, timetz, timestamp or timestamptz (`bc_sql_type`; ISO 8601 with a `T`); a float as a number, a string for NaN and the infinities, or, as an object's key, its `float8out` text; a boolean; text as a string; a NUMERIC's text as a number, a string for NaN and the infinities. |
| `bc_jsonb_build_array`, `_build_object` | At most 100 arguments, each converted or NULL (`nulls[i]`, a JSON null); an object's keys alternate with its values, the last of equal keys kept, 22023 for an odd count, a NULL key or a jsonb one (`composite[i]`). |

### jsonb comparison and order in the plan API

Revision 26 (`jsonb_design.md`, stage 2). One encoding orders jsonb: the
jsonb sort key (`jsonb_design.md`, *jsonb as a sort key and group key*),
whose `memcmp` order is PostgreSQL 17's `jsonb_ops` order in a C database
and whose byte equality is its equality (`1` = `1.0`, key order
irrelevant). It is charged before it is built, never decoded, and a
damaged value is `BC_E_CORRUPT`.

```c
int      bc_jsonb_cmp(bc_ctx *, bc_jsonb a, bc_jsonb b);
void     bc_sort_key_jsonb(bc_ctx *, bc_sort_key, bc_jsonb, uint32_t dir, uint32_t nulls);
bool     bc_sub_has_jsonb(bc_ctx *, uint32_t sub, bc_jsonb);
```

| Function | What it does |
|---|---|
| `bc_jsonb_cmp` | -1, 0 or 1 as `a < b`, `a = b` or `a > b`: `memcmp` of the two sort keys, each charged while it is held. What codegen prints for every jsonb comparison. |
| `bc_sort_key_jsonb` | Appends the value's sort key as the next part, inverted under `DESC`, charged its bound (the node's length plus one) before it is built. `bc_sort_key_col` of a jsonb column does the same from the row. A jsonb part has no `bc_sort_key_part_*` decoder: a plan carries the value in a payload part as its text (`bc_jsonb_text`, read back by `bc_jsonb_in`). |
| `bc_sub_has_jsonb` | Whether a `BC_SUB_SET` subquery of jsonb holds a value equal to this one: the set holds each row's sort key. A `BC_SUB_BOUNDS` subquery of jsonb keeps its extremes by their sort keys and sets their text; a `BC_SUB_VALUE` one sets its text; each read by `bc_param_jsonb`. |

A plan's constants are ids, emitted by the compiler from the catalog
(`Catalog::constants`) and named from ids too, so that no SQL name has to be
a C identifier:

| Constant | Value |
|---|---|
| `TBL_<t>` | the table id |
| `IDX_<i>` | the index id |
| `COL_<t>_<c>` | the column's permanent id `c` |
| `PART_<k>_<c>` | the position of column `c` in the key of table or index `k`, for the key-part decoders |

None is a position in a row. The runtime maps each column id the schema
reference declares to its offset or slot in the table's current layout,
when it verifies the reference (*Runtime*), so a layout generation never
reaches plan text. A column a plan names but its reference does not declare
is `BC_E_HANDLE` at the access, and so is a table or index it names but does
not declare, or a table it writes but does not list in `tables_written`: the
reference is complete by construction, and the compatibility check covers
every object and column the plan touches. A declared column's table must
be declared too (`BC_E_LAYOUT` with `BC_L_PLAN` otherwise), and an index
cursor hands out its table's rows only when the table is declared. Every
run has a reference: `bc_ctx_run` without one is `BC_E_HANDLE`.

### Text arrays in the plan API

A `text[]` or `varchar(n)[]` value is a `bc_tarr`, a handle of its own over
a view of its `array_out` text (`arrays_design.md`, *Storage and the plan's
value*): a `bc_view` given where an array is taken, or the reverse, is
`BC_E_HANDLE`. It lives as long as the row, parameter or text it was read
from.

```c
bc_tarr bc_param_tarr(bc_ctx *, uint32_t i);
bc_tarr bc_col_tarr(bc_ctx *, bc_view row, uint32_t col);
bc_tarr bc_tarr_in(bc_ctx *, bc_view text, uint32_t length);
bc_view bc_tarr_text(bc_ctx *, bc_tarr);
bc_tarr bc_tarr_build(bc_ctx *, uint32_t n, const bc_view *elements, const bool *nulls);
int     bc_tarr_cmp(bc_ctx *, bc_tarr a, bc_tarr b);
int32_t bc_tarr_any(bc_ctx *, int32_t op, bool x_null, bc_view x, bc_tarr a);
bc_tarr bc_tarr_concat(bc_ctx *, bc_tarr a, bc_tarr b);
bool    bc_tarr_contains(bc_ctx *, bc_tarr a, bc_tarr b);
bool    bc_tarr_overlaps(bc_ctx *, bc_tarr a, bc_tarr b);
bool    bc_tarr_element(bc_ctx *, bc_tarr a, int64_t i, bc_view *out);
int64_t bc_tarr_length(bc_ctx *, bc_tarr a);
int64_t bc_tarr_position(bc_ctx *, bc_tarr a, bool e_null, bc_view e);
bc_tarr bc_tarr_remove(bc_ctx *, bc_tarr a, bool e_null, bc_view e);
bc_tarr bc_tarr_replace(bc_ctx *, bc_tarr a, bool e_null, bc_view e, bool to_null, bc_view to);
bc_view bc_tarr_join(bc_ctx *, bc_tarr a, bc_view separator, bool null_null, bc_view null_text);
bc_tarr bc_tarr_split(bc_ctx *, bc_view s, bool separator_null, bc_view separator, bool null_null, bc_view null_text);
void    bc_sub_elements(bc_ctx *);
void    bc_sort_key_tarr(bc_ctx *, bc_sort_key, bc_tarr, uint32_t dir, uint32_t nulls);
void    bc_row_set_tarr(bc_ctx *, bc_row, uint32_t col, bc_tarr);
void    bc_emit_tarr(bc_ctx *, bc_tarr);
void    bc_sub_arg_tarr(bc_ctx *, uint32_t i, bc_tarr);
bool    bc_sub_has_tarr(bc_ctx *, uint32_t sub, bc_tarr);
```

| Call | What it does |
|---|---|
| `bc_param_tarr` | Parameter i, whose text is `array_out`'s: the API rewrites any other form before the plan runs. |
| `bc_tarr_in` | Text read as `array_in` reads it, each element cut to `length` characters (0: none cut), as a cast to `varchar(length)[]` cuts it. Its errors are `BC_E_DATA`: 22P02 with the DETAIL, 0A000 for a second dimension. |
| `bc_tarr_text` | Its text. |
| `bc_tarr_build` | `ARRAY[…]`: n elements, `nulls[i]` a NULL one. |
| `bc_tarr_cmp` | -1, 0 or 1, `memcmp` of the two array sort keys, which `bc_sort_key_tarr` writes, so `ORDER BY`, `GROUP BY` and `=` agree. A stored value that is no `array_out` text is `BC_E_CORRUPT`. |
| `bc_tarr_any` | `x op ANY (a)`, `op` a `bc_any_op`, `x` NULL where `x_null`: 1 where an element makes it true, else -1 (NULL) where an element is NULL, or `x` is and `a` is not empty, else 0. Elements compare bytewise. |
| `bc_tarr_concat` | `a \|\| b`: the elements of a, then b's. |
| `bc_tarr_contains`, `bc_tarr_overlaps` | `a @> b` and `a && b`. A NULL element matches none, so `a @> b` is false for a `b` with one. The searched array's elements are sorted, so a call costs (n + m) log n. |
| `bc_tarr_element` | `a[i]`, `i` from 1: false for NULL, outside the array or of a NULL element, and `out` is then not written. |
| `bc_tarr_length`, `bc_tarr_position` | How many elements; the first position, from 1, of `e`, 0 for none. |
| `bc_tarr_remove`, `bc_tarr_replace` | The array without each element equal to `e`, or with `to` in its place. |
| `bc_tarr_join`, `bc_tarr_split` | `array_to_string` and `string_to_array`. |
| An operand beside a flag (`x_null`, `e_null`, …) | It is NULL, and not read, where the flag is true. A NULL `e` equals a NULL element. |
| `bc_sub_elements` | Right after `bc_sub_begin` of a `BC_SUB_SET` or `BC_SUB_BOUNDS` of `BC_T_BYTES`: each row emitted is an array, and its elements are what is folded, a NULL array as one NULL. Anywhere else it is `BC_E_HANDLE`. |
| `bc_sub_begin` of `BC_SUB_UNNEST` | `unnest`: its `param` is no parameter but the id of an unnest relation (`arrays_design.md`, *How each form is planned*), its type `BC_T_TEXT_ARRAY`. The one row emitted is the array, and `bc_sub_end` makes its elements the relation's rows, none for NULL or no row, a second row `BC_E_CARDINALITY`. They are charged and live until reset. Reading the relation before, filling it twice, or another id or type is `BC_E_HANDLE`. |
| `bc_row_set_tarr` | A row's array column; an element past a `varchar(n)[]`'s n is `BC_C_RANGE`. |
| `bc_sub_arg_tarr`, `bc_sub_has_tarr` | A correlated subquery's argument, and membership of a set of arrays, by sort key. |

### Text search in the plan API

A `tsvector` is a `bc_tsv` and a `tsquery` a `bc_tsq`, each a handle of its
own over the bytes PostgreSQL stores for the type (`text_search_design.md`,
*Values and stored columns*): a handle of another kind given where one is
taken is `BC_E_HANDLE`. A value lives as long as the step it was made in, or
as the row or the subquery's result it was read from. Outside the plan it is
text, a parameter's and a result's. Inside it stays the value: in a row, a
sorter, a hash table, an aggregate, and a subquery's value and argument, so
none is parsed again.

```c
bc_tsv  bc_param_tsv(bc_ctx *, uint32_t i);
bc_tsq  bc_param_tsq(bc_ctx *, uint32_t i);
bc_tsv  bc_tsv_of(bc_ctx *, uint32_t config, bc_view text);
bc_tsq  bc_tsq_of(bc_ctx *, uint32_t from, uint32_t config, bc_view text);
bc_tsv  bc_tsv_in(bc_ctx *, bc_view text);
bc_tsq  bc_tsq_in(bc_ctx *, bc_view text);
bc_view bc_tsv_text(bc_ctx *, bc_tsv);
bc_view bc_tsq_text(bc_ctx *, bc_tsq);
bc_view bc_tsv_bytes(bc_ctx *, bc_tsv);
bc_view bc_tsq_bytes(bc_ctx *, bc_tsq);
bc_tsv  bc_tsv_of_bytes(bc_ctx *, bc_view bytes);
bc_tsq  bc_tsq_of_bytes(bc_ctx *, bc_view bytes);
int     bc_tsv_cmp(bc_ctx *, bc_tsv a, bc_tsv b);
int     bc_tsq_cmp(bc_ctx *, bc_tsq a, bc_tsq b);
void    bc_sort_key_tsv(bc_ctx *, bc_sort_key, bc_tsv, uint32_t dir, uint32_t nulls);
void    bc_sort_key_tsq(bc_ctx *, bc_sort_key, bc_tsq, uint32_t dir, uint32_t nulls);
bc_tsv  bc_col_tsv(bc_ctx *, bc_view row, uint32_t col);
bc_tsq  bc_col_tsq(bc_ctx *, bc_view row, uint32_t col);
void    bc_row_set_tsv(bc_ctx *, bc_row, uint32_t col, bc_tsv);
void    bc_row_set_tsq(bc_ctx *, bc_row, uint32_t col, bc_tsq);
bool    bc_sub_has_tsv(bc_ctx *, uint32_t sub, bc_tsv);
bool    bc_sub_has_tsq(bc_ctx *, uint32_t sub, bc_tsq);
bool    bc_ts_match(bc_ctx *, bc_tsv, bc_tsq);
void    bc_emit_tsv(bc_ctx *, bc_tsv);
void    bc_emit_tsq(bc_ctx *, bc_tsq);
void    bc_sub_arg_tsv(bc_ctx *, uint32_t i, bc_tsv);
void    bc_sub_arg_tsq(bc_ctx *, uint32_t i, bc_tsq);
uint32_t bc_ts_config(bc_ctx *, bc_view name);
bc_tsv  bc_tsv_of_jsonb(bc_ctx *, uint32_t config, bc_jsonb);
bc_tsv  bc_tsv_strip(bc_ctx *, bc_tsv);
int64_t bc_tsv_length(bc_ctx *, bc_tsv);
bc_tsv  bc_tsv_concat(bc_ctx *, bc_tsv a, bc_tsv b);
bc_tsv  bc_tsv_setweight(bc_ctx *, bc_tsv, bc_view weight);
bc_tsv  bc_tsv_setweight_of(bc_ctx *, bc_tsv, bc_view weight, bc_tarr lexemes);
int64_t bc_tsq_nodes(bc_ctx *, bc_tsq);
bc_view bc_tsq_tree(bc_ctx *, bc_tsq);
bc_tsq  bc_tsq_join(bc_ctx *, uint32_t join, bc_tsq a, bc_tsq b, int64_t distance);
bc_tsq  bc_tsq_not(bc_ctx *, bc_tsq);
double  bc_ts_rank(bc_ctx *, bool cover_density, bool weighted, bc_view weights, bc_tsv, bc_tsq, int64_t method);
bc_view bc_ts_headline(bc_ctx *, uint32_t config, bc_view text, bc_tsq, bool has_options, bc_view options);
```

| Call | What it does |
|---|---|
| `bc_tsv_of` | `to_tsvector(config, text)`. `config` is a number of the build's, which the binder or `bc_ts_config` gives; another is `BC_E_HANDLE`. |
| `bc_ts_config` | The number of the configuration a text names, read as `regconfigin` reads it: 42704 for none. |
| `bc_tsv_of_jsonb` | `to_tsvector(config, jsonb)`: of the strings it holds, in jsonb's order, a position apart. |
| `bc_tsq_of` | `to_tsquery` and its kin, by `from` (`enum bc_ts_query`). |
| `bc_tsv_in`, `bc_tsq_in` | Text read as `tsvectorin` and `tsqueryin` read it. |
| `bc_tsv_text`, `bc_tsq_text` | Its text, as `tsvectorout` and `tsqueryout` write it. |
| `bc_col_tsv`, `bc_col_tsq` | A column's value where it lies in the row, its bytes checked at each read: `BC_E_CORRUPT` for any PostgreSQL's code could not walk. |
| `bc_row_set_tsv`, `bc_row_set_tsq` | Sets a column to the value. `bc_row_set_param` sets one from a parameter's text. |
| `bc_tsv_bytes`, `bc_tsq_bytes` | The value's bytes, as a view of its lifetime, for a structure that holds bytes. |
| `bc_tsv_of_bytes`, `bc_tsq_of_bytes` | The value of such bytes, of the view's lifetime; `BC_E_HANDLE` for bytes that are none. |
| `bc_tsv_cmp`, `bc_tsq_cmp` | 0 for equal values, whose bytes are equal, and otherwise an order the SQL never shows. PostgreSQL's `=` of two `tsquery` values ignores a word's weights and prefix mark; this tells them apart (`text_search_design.md`, *Differences from PostgreSQL*). |
| `bc_sort_key_tsv`, `bc_sort_key_tsq` | A sort key's part: equal values, equal parts, in the order of `bc_tsv_cmp`. What `DISTINCT`, `GROUP BY` and set operations key on. |
| `bc_sub_has_tsv`, `bc_sub_has_tsq` | Membership of a `BC_SUB_SET` of the type. |
| `bc_ts_match` | `tsvector @@ tsquery`. |
| `bc_emit_tsv`, `bc_emit_tsq` | The value as the next result column: its text, or `tsvectorsend`'s or `tsquerysend`'s bytes in a column the caller reads in binary (`bc_ctx_set_result_formats`). A subquery's is the value itself. |
| `bc_tsv_strip`, `bc_tsv_length`, `bc_tsv_concat` | `strip`, `length` and `||`. |
| `bc_tsv_setweight`, `bc_tsv_setweight_of` | `setweight`, of every lexeme or of an array's. The weight is the view's first byte, or the byte `\101` names in octal; none of `A` to `D` is 22023. |
| `bc_tsq_nodes`, `bc_tsq_tree` | `numnode` and `querytree`. |
| `bc_tsq_join`, `bc_tsq_not` | `&&`, `||` and `<->` with its distance (`enum bc_ts_join`), and `!!`. Another `join` is `BC_E_HANDLE`. |
| `bc_ts_rank` | `ts_rank`, or `ts_rank_cd` for `cover_density`: a `REAL`, as a double. `weights` is an array's text, read only if `weighted`. |
| `bc_ts_headline` | `ts_headline`, with its options' text only if `has_options`. |
| `bc_param_tsv`, `bc_param_tsq` | Parameter i's text, read once per execution, with no NOTICE: `Database` read it as it bound the parameter. |

- **A query is made once.** The context keeps the last eight texts it made a
  query from, with their values, of up to 64 KB each and charged to the
  statement, so a query whose text no row changes is not parsed at every
  row, and a scan holds no more for more rows. A document's vector is not
  kept.
- PostgreSQL's errors are `BC_E_DATA` with its SQLSTATE, and its NOTICEs the
  statement's. What a call allocates counts towards the statement's memory
  while it runs, and it ends when the statement is cancelled or its time is
  up (`BC_E_BUDGET`).
- A set of either type has its bounds, by its values' bytes, which only
  tell whether it holds two different values (`<> ANY`): SQL has no order of
  them here.

## Function reference

Cost is counted in record reads, the engine's unit of work: a key directory
descent plus one read of the record, served from the buffer pool or the
page cache. Everything that is not a record read is a few nanoseconds,
including the handle and bounds checks.

### Runtime: creating, running and committing

Called by the server, never by a plan.

```c
bc_ctx *bc_ctx_new(bc_db *db, const bc_catalog *cat);
void    bc_ctx_free(bc_ctx *);
void    bc_ctx_begin(bc_ctx *, const bc_params *params, bc_budget budget);  /* takes the snapshot */
void    bc_ctx_run(bc_ctx *, bc_plan_fn plan, const bc_schema_ref *checked_against);
bool    bc_ctx_check(bc_ctx *, const bc_schema_ref *checked_against);      /* bc_ctx_run's verification alone */
enum bc_commit_result bc_ctx_commit(bc_ctx *, bool sync);
bool    bc_ctx_next_result(bc_ctx *, const uint8_t **row, uint32_t *len);     /* result rows, in emit order */
void    bc_ctx_reset(bc_ctx *);                                               /* drops snapshot, plan, arena */
void    bc_ctx_window(bc_ctx *, uint64_t skip, uint64_t limit);
bc_overlay *bc_txn_overlay_pin(bc_txn *);                    /* a cursor's frozen copy of the transaction's writes */
void    bc_txn_overlay_release(bc_overlay *);
void    bc_ctx_use_overlay(bc_ctx *, const bc_overlay *);        /* after bc_ctx_begin_txn: read through the pin */
bc_hold *bc_txn_hold(bc_txn *, const bc_overlay *);       /* a hold cursor's own snapshot clone, catalog and overlay */
void bc_txn_hold_free(bc_hold *);
void bc_ctx_begin_hold(bc_ctx *, const bc_hold *, const bc_params *, bc_budget);
uint64_t bc_ctx_emitted(const bc_ctx *);
bool    bc_ctx_stopped(const bc_ctx *);
enum bc_error_code bc_error(const bc_ctx *);
const char *bc_error_message(const bc_ctx *);
const char *bc_error_note(const bc_ctx *);                 /* the error's DETAIL line: bc_raise_row's failing row; "" for none */
const char *bc_error_hint(const bc_ctx *);                 /* the error's HINT line; "" for none */
const char *bc_error_context(const bc_ctx *);              /* the error's CONTEXT line; "" for none */
uint32_t bc_error_detail(const bc_ctx *);                  /* BC_E_CONSTRAINT: the bc_constraint in the high byte, the object id (below 2^24) in the low 24 bits; BC_E_LAYOUT: a bc_layout_detail;
                                                              BC_E_DATA, BC_E_ARITH: the SQLSTATE (BC_SQLSTATE), 0 for none */
int64_t bc_ctx_affected(const bc_ctx *);                   /* what the last run's bc_emit_count recorded, or -1 */
int     bc_execute(bc_ctx *, bc_plan_fn, const bc_schema_ref *, const bc_params *,
                   bc_budget, bool sync, uint32_t max_retries);               /* the retry loop */
```

| Function | What it does |
|---|---|
| `bc_ctx_new` | Allocates a context bound to an open engine and a catalog. Its memory is bounded per statement, by the `bc_budget` each begins with, not per context. |
| `bc_ctx_begin` | Pins a catalog version and takes a snapshot that agrees with it (no DDL committed between the two), binds the parameters, sets the budgets of work and memory. Clears the error. Must precede `bc_ctx_run`. |
| `bc_ctx_check` | Verifies a `bc_schema_ref` against the pinned version as `bc_ctx_run` does, and runs nothing. False with `BC_E_LAYOUT` where `bc_ctx_run` would refuse the plan. What a server calls to learn whether a cached plan still fits the catalog before it checks parameters against that plan. |
| `bc_ctx_run` | Verifies the plan's `bc_schema_ref` against the catalog version the context pinned at `bc_ctx_begin`, then calls the plan and returns when it returns. Compatible means: every table and index it names exists; every column it reads or sets exists in its table with the type it was compiled with; every table it writes exists. Verifying also maps each declared column to its offset or slot in the current layout. A null reference is `BC_E_HANDLE`. A plan that fails sets `BC_E_LAYOUT` and does not run; the server recompiles it from the SQL it cached. Adding a column or an index does not invalidate a plan, since the runtime maintains whatever indexes the table has, but for a partial index or a generated column of a table the plan writes: a plan evaluates their expressions, so it names each its table has. A drop invalidates the plans that name what it drops. There is no version-equality check. |
| `bc_ctx_commit` | Submits the write plan with `apply_batch`, guarded by `ensure_unchanged` on the catalog record of every table whose keys it writes, so a DDL on such a table committed since the snapshot makes it a conflict: the index entries the runtime wrote follow the pinned version's indexes, and a `CREATE INDEX` committed after the snapshot would otherwise miss the row. `BC_COMMITTED` on success. `BC_CONFLICT` when the engine reports a guard or write-write conflict: nothing was written. `BC_FAILED` when `bc_error` is set, including an error raised during the plan: nothing is committed. A plan with no writes commits nothing and returns `BC_COMMITTED`, whatever it guarded: guards protect writes, and what a read-only execution read is its snapshot's either way. |
| `bc_ctx_next_result` | Iterates the result buffer. Rows are in the row format of the layout the plan emitted. The runtime, not a plan, sees raw pointers here; valid until `bc_ctx_reset`. |
| `bc_ctx_window` | Runtime only. Set once, after `bc_ctx_begin*` and before `bc_ctx_run`: the run drops the first `skip` rows a top-level `bc_emit_end` ends (not encoded, not charged), keeps the next `limit`, and then stops. A stop fails nothing: the context is unwound as a failed one is (every call returns a neutral value), `bc_error` stays `BC_OK`, and `bc_txn_add` and `bc_ctx_commit` proceed. `limit` 0 stops the run after its verification, before the plan reads anything. Subquery rows are not counted. For reads: a stopped write plan has written what the rows it reached wrote. The replay cursor's runner (`cursor_design.md`, *The replay cursor*). | `bc_ctx_emitted` is the rows ended, skipped ones included; `bc_ctx_stopped` whether the run stopped at its limit. Both reset by `bc_ctx_reset`. |
| `bc_txn_overlay_pin`, `bc_txn_overlay_release`, `bc_ctx_use_overlay` | Runtime only. A pin shares the transaction's overlay (copy-on-write: `bc_txn_add` clones it before the first put or delete once a pin holds it) and reserves its bound against `max_bytes` until released; one that does not fit is `BC_E_LIMIT` and aborts the transaction. `bc_ctx_use_overlay`, after `bc_ctx_begin_txn`, makes the statement read the pin instead of the transaction's overlay: a read, writing nothing. Release every pin before `bc_txn_free`. `transaction_design.md`, *The transaction's view* and *Limits*; `cursor_design.md`, *What a cursor sees*. | `bc_txn_error` reports a failed pin. |
| `bc_txn_hold`, `bc_txn_hold_free`, `bc_ctx_begin_hold` | Runtime only. A hold is what a cursor that outlives its transaction reads: a clone of the transaction's snapshot (`Snapshot::clone`), its pinned catalog and the pin's overlay. It needs nothing of the transaction after the call, so the transaction's commit may move its own snapshot into the `WritePlan`. `bc_ctx_begin_hold` begins a context that belongs to no transaction on it; the statement must be a read. A hold pins the engine's snapshot until `bc_txn_hold_free`. `cursor_design.md`, *As built (phase 4)*. | `bc_txn_error` reports a failed `bc_txn_hold`. |
| `bc_ctx_reset` | Releases the snapshot, drops the write plan and result buffer, frees the statement's memory (the arena keeps one chunk) and its charge, and releases every handle, so every handle and view the plan held is invalid. |
| `bc_error_detail`, `bc_ctx_affected` | The constraint kind and object id of a raised error, for `BC_E_DATA` and `BC_E_ARITH` its SQLSTATE packed as `BC_SQLSTATE` packs it (0, for `BC_E_ARITH` alone, is 22003), or for `BC_E_LAYOUT` its class: `bc_ctx_run` refusing the reference (`BC_L_INCOMPATIBLE`, the only one a recompile cures), a row used with a table or column it is not of (`BC_L_ROW`), a malformed plan or reference (`BC_L_PLAN`), or a row of a retired layout generation (`BC_L_RETIRED`). The runtime sets every `BC_E_LAYOUT` with its detail; one without cannot be compiled; the affected-row count the last run recorded. Both read by the runtime after the plan returns. |
| `bc_error_note`, `bc_error_hint`, `bc_error_context` | The lines an error carries beside its message, PostgreSQL's DETAIL, HINT and CONTEXT, each `""` for none: the failing row of `bc_raise_row`, and a `BC_E_DATA` or `BC_E_ARITH` error's own. Cleared with the error by `bc_ctx_begin*`. A runtime call sets a `BC_E_DATA` or `BC_E_ARITH` error code and SQLSTATE first and its text after, so an allocation that fails while the text is built drops the message and every line, never the code or the SQLSTATE. The runtime raises the two codes only with a SQLSTATE: setting either without one does not compile inside the runtime (a `consteval` check). Read by the runtime after the plan returns. Revision 20 (`bc_error_note` 19). |
| `bc_execute` | `begin`, `run`, `commit`; on `BC_CONFLICT`, `reset` and repeat up to `max_retries`. A `BC_E_CONSTRAINT` raised by the plan is final: no retry. Returns the commit result of the last attempt, except that a last attempt's conflict on a key it inserted, taken by a concurrent commit, is the duplicate it is: `BC_FAILED` with `BC_C_UNIQUE` on the table or index, as a retry's own check would raise (`docs/transaction_design.md`, *Commit and conflicts*). This is the only place retry lives. |

**Verification runs on every execution.** `bc_ctx_run` checks the
reference against the version it pinned each time, and builds what the
run's calls look up: the declared objects and the written tables sorted
by id, the column map, the written tables' key slots. Each access a plan
makes is then a binary search or an index, not a scan of the reference.
The context keeps these buffers across runs, and rebuilds the result
layout only when the result types change. The check is a known cost, paid
by every execution: 42–104 ns for a point read's reference (2 columns, 1
object) and 0.97–1.26 µs for a New-Order-sized one (36 columns, 10
objects), measured by `sql_layer_bench`. Caching verified references is
deferred until a workload shows the need.

### Parameters and results

```c
int64_t  bc_param_i64(bc_ctx *, uint32_t i);
double   bc_param_f64(bc_ctx *, uint32_t i);
bool     bc_param_bool(bc_ctx *, uint32_t i);
bc_view  bc_param_bytes(bc_ctx *, uint32_t i);
bool     bc_param_null(bc_ctx *, uint32_t i);

void     bc_emit_begin(bc_ctx *);                     /* a row of the plan's result layout */
void     bc_emit_i64(bc_ctx *, int64_t);
void     bc_emit_f64(bc_ctx *, double);
void     bc_emit_bool(bc_ctx *, bool);
void     bc_emit_bytes(bc_ctx *, bc_view);
void     bc_emit_num(bc_ctx *, bc_view);              /* a BC_T_NUM column: numeric text, as bc_num_quotient's */
void     bc_emit_null(bc_ctx *);
void     bc_emit_col(bc_ctx *, bc_view row, uint32_t col);                /* the column, NULL as NULL */
void     bc_emit_key_part(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);   /* not a DOUBLE part: BC_E_HANDLE */
void     bc_emit_end(bc_ctx *);
void     bc_emit_count(bc_ctx *, int64_t affected);   /* write statements: the row count */
```

| Function | What it does |
|---|---|
| `bc_param_*` | Reads parameter `i` as bound by `bc_ctx_begin`. A wrong index or type is `BC_E_HANDLE` and a neutral value. A parameter view is a handle like any other: made in a loop, it goes with the step. |
| `bc_emit_begin` … `bc_emit_end` | Appends one result row, in the row format, with the types the plan's `bc_schema_ref` declares in `result_types`. Columns are emitted in that order; a count or type that does not match is `BC_E_LAYOUT`. A ref that declares no `result_types` allows rows of no columns (`SELECT FROM t`), unless it also lists tables written: a write plan returns no rows, and `bc_emit_begin` fails it with `BC_L_PLAN`. Called outside a run, where no ref is set, it is `BC_E_HANDLE`. The row is copied into the result buffer and charged to the memory budget. |
| `bc_emit_col` | Emits column `col` of a row view: its value, or NULL when the column is null or the row predates it; `BC_E_CORRUPT` for a column marked present that the row does not hold. The type is the column's, and must be the next result column's. One call where a nullable column took an `if` and two emits. |
| `bc_emit_key_part` | Emits part `part` of an encoded key of `table_or_index`, NULL as NULL: a covering read's column, from `bc_scan_key`, with no row read. A `DOUBLE` part is `BC_E_HANDLE`: the key canonicalises `-0.0` and NaN, so the value comes from the row. |
| `bc_emit_count` | Records the affected-row count a write statement reports. At most once per plan. |

### Arithmetic and conversion

The subset has no raw integer arithmetic (*The language*). These helpers
define the cases C leaves undefined. On failure they set `BC_E_ARITH` and
return zero, with the SQLSTATE in `bc_error_detail`: 22012 for a zero
divisor, `division by zero` (`bc_div`, `bc_mod`), and 22003 for an
overflow or a value out of range. `bc_substr`'s negative count is 22011
and `bc_random`'s lower bound above its upper 22023. The SQLSTATE, not the
message, is what SQL reports (*Errors* in `server_design.md`); until
revision 20 the API matched these three messages.

```c
int64_t bc_add(bc_ctx *, int64_t, int64_t);     /* overflow → error */
int64_t bc_sub(bc_ctx *, int64_t, int64_t);
int64_t bc_add_bigint(bc_ctx *, int64_t, int64_t, uint32_t object_id);  /* overflow: BC_C_RANGE on object_id */
int64_t bc_sub_bigint(bc_ctx *, int64_t, int64_t, uint32_t object_id);
int64_t bc_mul(bc_ctx *, int64_t, int64_t);
int64_t bc_div(bc_ctx *, int64_t, int64_t);     /* zero divisor, INT64_MIN / -1 → error */
int64_t bc_mod(bc_ctx *, int64_t, int64_t);
int64_t bc_neg(bc_ctx *, int64_t);              /* INT64_MIN → error */
int64_t bc_f64_to_i64(bc_ctx *, double);        /* NaN or out of range → error; truncates */
enum bc_int_type { BC_SMALLINT = 2, BC_INTEGER = 4, BC_BIGINT = 8 };  /* BC_BIGINT: every v (revision 22) */
int64_t bc_check_int(bc_ctx *, int64_t v, uint32_t int_type, uint32_t object_id);  /* outside the type: BC_C_RANGE */
double  bc_i64_to_f64(int64_t);                 /* always defined */
double  bc_add_f64(bc_ctx *, double, double);   /* PostgreSQL's float8 sum: finite operands that overflow → error */
double  bc_min_f64(double, double);             /* PostgreSQL's order: NaN above +inf; of equal values the second */
double  bc_max_f64(double, double);
int     bc_cmp_f64(double, double);              /* -1, 0 or 1: float8 order, -0.0 = 0.0, NaN = NaN above +inf */
bool    bc_bytes_eq(bc_ctx *, bc_view, bc_view);
int     bc_bytes_cmp(bc_ctx *, bc_view, bc_view);       /* memcmp order */
bool    bc_bytes_prefix(bc_ctx *, bc_view prefix, bc_view);
bc_view bc_concat(bc_ctx *, bc_view a, bc_view b);             /* a then b: new bytes the statement holds */
bc_view bc_value_text(bc_ctx *, int64_t v, uint32_t sql_type, uint32_t scale);  /* an integer, a DECIMAL at `scale`, a date
                                                   or time type or a BOOLEAN as PostgreSQL prints it (revision 24) */
bc_view bc_num_quotient(bc_ctx *, int64_t sum, int64_t count, uint32_t scale);  /* PostgreSQL's AVG of an integer or a
                                                   DECIMAL, numeric text (BC_T_NUM): numeric_div of sum, at `scale`,
                                                   by count at select_div_scale's scale, rounded half away from
                                                   zero; count < 1 or scale > 18 is BC_E_HANDLE */
bc_view bc_substr(bc_ctx *, bc_view s, int64_t from, int64_t count);  /* PostgreSQL's substring of UTF-8 text, in
                                                   characters; INT64_MAX: to the end; a negative count is
                                                   BC_E_ARITH (22011) */
bool    bc_like(bc_ctx *, bc_view text, bc_view pattern, int32_t escape);  /* PostgreSQL's LIKE of UTF-8 text:
                                                   _ one character, % any run, the escape (a code point, -1 for
                                                   none) quoting the next; an escape it reaches at the pattern's
                                                   end is BC_E_PATTERN */
```

The header implements the integer helpers on the compiler's overflow
builtins where available and on a portable compare otherwise, so a plan file
never depends on a C23 compiler. Double arithmetic stays plain: it is
defined for every input, and NaN and infinities propagate as SQL expects the
compiler to handle. Byte comparisons are for encoded or binary columns; the
compiler emits comparisons on sort keys it built, never on raw text, and on
TEXT and VARCHAR columns compared under `COLLATE "C"`, byte order.

`bc_like` is PostgreSQL's `LIKE` of UTF-8 text, case-sensitive, under
`COLLATE "C"`: `%` matches any run of characters, `_` one character (not
one byte), the escape (a code point; -1 for none, `ESCAPE ''`) the character
after it as written, any other character itself, byte for byte. It matches
greedily with one backtrack point, the last `%`, and allocates nothing. An
escape the match reaches with nothing after it sets `BC_E_PATTERN`
("LIKE pattern must not end with escape character", SQLSTATE 22025) and
returns false; as in PostgreSQL, one the match never reaches is no error.
`bc_ilike` is the same match with the ASCII letters of the pattern's
literals matching either case (ILIKE under `COLLATE "C"`); the escape is
compared before folding. `bc_like_escape` reads an `ESCAPE $n` at run time:
its code point, -1 for `''`, `BC_E_PATTERN` ("invalid escape string",
22025) for more than one character.

`bc_add_bigint` and `bc_sub_bigint` are `bc_add` and `bc_sub` for a value
that is stored in a BIGINT column (`SET col = col ± $n`): the only integer
type whose sum can leave `int64`. An overflow is the same range error
`bc_check_int` raises, on `object_id`, with PostgreSQL's words ("bigint out of
range", SQLSTATE 22003, #540), where `bc_add` stays `BC_E_ARITH` for
aggregates and intermediates.

`bc_add_f64`, `bc_min_f64` and `bc_max_f64` are the double aggregates'
accumulators for a plan that keeps one in a local (a stream), and what
`bc_agg_add_f64`, `bc_agg_min_f64` and `bc_agg_max_f64` fold by. `bc_add_f64`
is PostgreSQL's `float8pl` as the aggregate takes it: finite operands whose
sum is infinite are `BC_E_ARITH` ("value out of range: overflow"), an
infinity or NaN carries through. `bc_min_f64` and `bc_max_f64` order as
PostgreSQL's `float8` does, NaN above every number and `-0.0` equal to
`0.0`; of equal values they return the second, as `float8smaller` and
`float8larger` do. They allocate nothing and cannot fail.

`bc_cmp_f64` is PostgreSQL's `float8_cmp_internal`: -1, 0 or 1 in the same
order, so `-0.0` equals `0.0` and NaN equals NaN and is above every other
value. A filter on a DOUBLE or REAL column compares by it
(`bc_cmp_f64(a, b) < 0` for `a < b`); C's operators would make NaN equal to
nothing and below nothing. It allocates nothing and cannot fail.

#### Casts computed per row

Revision 24 (#904, stage C1; `planner_design.md`, *Plan API calls for
runtime casts*, whose table and as-built notes are the reference). Each is
a thin wrapper over a cast function of `sql/text.cppm`, the one the
binder's constant fold calls, so a constant and a row's value cast alike.

```c
enum bc_sql_type { BC_TYPE_SMALLINT = 1, /* … the layer's SqlKind codes … */ BC_TYPE_JSONB };
int64_t bc_text_in_i64(bc_ctx *, bc_view text, uint32_t sql_type, uint32_t precision, uint32_t scale, uint32_t object_id);
double  bc_text_in_f64(bc_ctx *, bc_view text, uint32_t sql_type);
bool    bc_text_in_bool(bc_ctx *, bc_view text);
bc_view bc_text_in_bytes(bc_ctx *, bc_view text, uint32_t sql_type);   /* BYTEA, or NAME cut to 63 bytes */
bc_view bc_value_text(bc_ctx *, int64_t v, uint32_t sql_type, uint32_t scale);
bc_view bc_bytea_text(bc_ctx *, bc_view b);
int64_t bc_f64_to_int(bc_ctx *, double v, uint32_t int_type, uint32_t object_id);
int64_t bc_decimal_rescale(bc_ctx *, int64_t v, uint32_t from_scale, uint32_t to_type, uint32_t precision, uint32_t to_scale,
                           uint32_t object_id);
double  bc_decimal_to_f64(bc_ctx *, int64_t v, uint32_t scale, bool real);
int64_t bc_f64_to_decimal(bc_ctx *, double v, bool real, uint32_t precision, uint32_t scale, uint32_t object_id);
double  bc_f64_to_f32(bc_ctx *, double v);
double  bc_i64_to_f32(int64_t v);
int64_t bc_temporal_cast(bc_ctx *, int64_t v, uint32_t from_type, uint32_t to_type);
```

An integer or DECIMAL result outside its type is `BC_E_CONSTRAINT`,
`BC_C_RANGE` on `object_id`, with PostgreSQL's message and a DECIMAL's
DETAIL in `bc_error_note`; any other error is `BC_E_DATA` with its
SQLSTATE, message and DETAIL. An input helper charges its text's size (twice
for `bc_text_in_bytes`) before it parses and releases it after; the views
it and the output helpers make are the step's arena's, charged.

`bc_check_int` is the range check of a computed integer: it returns `v` when it is inside the SQL type the
compiler resolved, `BC_SMALLINT` or `BC_INTEGER`, and otherwise sets
`BC_E_CONSTRAINT` with `BC_C_RANGE` on `object_id` and PostgreSQL's words
("integer out of range"), SQLSTATE 22003. Which type an operation is in is
the compiler's decision, so it shows in the plan text; the bounds are the
runtime's.

### Keys

Keys are built in the mem-comparable encoding of *Keys and
rows* below. A builder is finalized once; it and its view are its step's.

```c
bc_key   bc_key_begin(bc_ctx *, uint32_t table_or_index);
void     bc_key_i64(bc_ctx *, bc_key, int64_t);
void     bc_key_f64(bc_ctx *, bc_key, double);
void     bc_key_bool(bc_ctx *, bc_key, bool);
void     bc_key_bytes(bc_ctx *, bc_key, bc_view);
void     bc_key_tarr(bc_ctx *, bc_key, bc_tarr);      /* the array's sort key */
void     bc_key_null(bc_ctx *, bc_key);
void     bc_key_param(bc_ctx *, bc_key, uint32_t i);  /* parameter i as the next part, NULL included */
bc_view  bc_key_end(bc_ctx *, bc_key);
bool     bc_key_fits(bc_ctx *, bc_key);
bc_view  bc_key_params(bc_ctx *, uint32_t table_or_index, uint32_t first, uint32_t n);  /* parts from params first.. */
bc_view  bc_key_successor(bc_ctx *, bc_view key);     /* smallest key greater than every key with this prefix */
```

| Function | What it does |
|---|---|
| `bc_key_begin` | Starts a key for a table (its primary key) or an index. Writes the namespace byte and the 4-byte id. Returns a builder handle. |
| `bc_key_i64`, `bc_key_f64`, `bc_key_bool`, `bc_key_bytes`, `bc_key_tarr`, `bc_key_null` | Appends one part. Nullability and direction come from the catalog entry for `table_or_index`, so the builder knows whether to write a null marker and whether to invert the bytes. A part of the wrong type, or more parts than the key has, is `BC_E_HANDLE`. |
| `bc_key_param` | Appends parameter `i` as the next part: its value, or the null part when it is NULL. A type that is not the part's, or a NULL for a part that is not nullable, is `BC_E_HANDLE`. A `REAL` part is keyed as its float rounding. Whether the value is inside the column's type is checked before the plan runs, by the embedded API: every compared parameter has one SQL type, and a parameter compared with columns of two is refused at bind (`docs/types_design.md`). |
| `bc_key_end` | Finalizes and returns the key. A partial key (fewer parts than the index has) is legal and is a prefix the compiler uses as a scan bound. A key over the engine's hard ceiling (65,535 bytes) is `BC_E_LIMIT`, and so is one given an integer its part's width does not hold (`types_design.md`, *Key encoding*). |
| `bc_key_fits` | Whether the key built so far is within the engine's key ceiling, and each integer part within its width. A key past either names no row, so a join asks before `bc_key_end` and skips an outer row whose long value would make the inner key one: PostgreSQL finds no inner row there, where `bc_key_end` would fail the statement. |
| `bc_key_params` | The key, or prefix, of `table_or_index` whose first `n` parts are parameters `first` to `first + n - 1`, each as `bc_key_param` appends it: `bc_key_begin`, `n` parts and `bc_key_end` in one call. `(cx, TBL_9, 0, 3)` is a composite primary key `(w_id, d_id, c_id)`. The builder remains for keys whose parts come from anywhere else. |
| `bc_key_successor` | The exclusive upper bound of the prefix `key`: its last byte incremented, carrying. Turns a prefix into a half-open range where `BC_SCAN_PREFIX` does not fit. |

### Sort keys

A sort key is what a sorter orders by (`bc_sorter_add`), built from parts
the plan chooses, each with its own direction and NULL placement: `ORDER
BY a DESC, b` over any columns, whatever index the table has. `memcmp`
order on the key is PostgreSQL's `ORDER BY` order, part by part, for
every type the layer has, and equal values make equal keys, so the
sorter's stable sort keeps the rows PostgreSQL ties in the order added.
Text compares bytewise, the layer's one collation (`types_design.md`,
*Text is valid UTF-8*): the order of PostgreSQL's `COLLATE "C"`. The encoding is
`types_design.md`, *Sort keys*.

```c
enum bc_sort_dir   { BC_SORT_ASC = 0, BC_SORT_DESC = 1 };
enum bc_sort_nulls { BC_SORT_NULLS_LAST = 0, BC_SORT_NULLS_FIRST = 1 };
bc_sort_key bc_sort_key_begin(bc_ctx *);
void     bc_sort_key_i64(bc_ctx *, bc_sort_key, int64_t, uint32_t dir, uint32_t nulls);
void     bc_sort_key_f64(bc_ctx *, bc_sort_key, double, uint32_t dir, uint32_t nulls);   /* -0.0 is 0.0; NaN above +inf */
void     bc_sort_key_bool(bc_ctx *, bc_sort_key, bool, uint32_t dir, uint32_t nulls);
void     bc_sort_key_bytes(bc_ctx *, bc_sort_key, bc_view, uint32_t dir, uint32_t nulls);
void     bc_sort_key_null(bc_ctx *, bc_sort_key, uint32_t dir, uint32_t nulls);
void     bc_sort_key_col(bc_ctx *, bc_sort_key, bc_view row, uint32_t col, uint32_t dir, uint32_t nulls);  /* NULL included */
bc_view  bc_sort_key_end(bc_ctx *, bc_sort_key);

int64_t  bc_sort_key_part_i64(bc_ctx *, bc_view key, uint32_t part);
double   bc_sort_key_part_f64(bc_ctx *, bc_view key, uint32_t part);
bool     bc_sort_key_part_bool(bc_ctx *, bc_view key, uint32_t part);
bc_view  bc_sort_key_part_bytes(bc_ctx *, bc_view key, uint32_t part);
bool     bc_sort_key_part_null(bc_ctx *, bc_view key, uint32_t part);
```

| Function | What it does |
|---|---|
| `bc_sort_key_begin` | Starts an empty sort key: no namespace, no id and no layout. Returns a `bc_sort_key`, a handle type of its own, charged `kKeyEntryBytes` and owned by its step as a key builder is. |
| `bc_sort_key_i64`, `bc_sort_key_f64`, `bc_sort_key_bool`, `bc_sort_key_bytes`, `bc_sort_key_null` | Appends one part: a value, or NULL, with its direction and NULL placement. Every call of one part takes the same `dir` and `nulls`, a NULL's too, so the plan writes a part's placement once. A `DOUBLE` orders as PostgreSQL's `float8`: `-0.0` and `0.0` make one key, every NaN one key above `+∞`. Before a part is built it is charged the most it can take (a `BYTES` value with every byte escaped: its marker, twice its length and the terminator), and a part that could take the key past `UINT32_MAX` bytes, a view's length, is `BC_E_LIMIT`; once built, the key is charged the bytes it holds. A `dir` or `nulls` outside its enum is `BC_E_HANDLE`. |
| `bc_sort_key_col` | Appends a row's column as the next part, NULL included: what a plan uses for `ORDER BY col`; a jsonb column's part is its jsonb sort key (revision 26). A column the plan's `bc_schema_ref` does not declare is `BC_E_HANDLE`, as for every column decoder. |
| `bc_sort_key_end` | Finalizes the key and returns its view, the step's. The engine's key ceiling does not apply: a sort key never reaches the engine, and its bytes are bounded by the memory budget and the 4 GiB limit on its parts. |

| `bc_sort_key_part_*` | Reads part `part` back from a key built by `bc_sort_key_*`, or from a copy of its bytes: a sorter's payload, which is how a plan holds rows it can read back column by column when they are neither a table's rows nor an index's keys (a set operation's, `planner_design.md`, *Set operations*). `bc_sort_key_part_null` reports a NULL; a typed decoder of a NULL part returns zero or empty. The key holds no layout, so the parts are read in order, part 0 first, each part's type being learned when it is read (a `NULL` is known by its marker, a value by the decoder that read it): a plan calls `_null` and then the typed decoder of a part it does not know to be present, and reads each part again, if it needs to, as the type it read. A part read before its predecessor, or as another type than it was read as, is `BC_E_HANDLE`; a key that does not parse is `BC_E_CORRUPT`. Only `BC_SORT_ASC` parts decode (a `DESC` part is inverted, and reads as another value), and a `DOUBLE` reads back as the key holds it: `-0.0` is `0.0`, every NaN one NaN, so a plan that must keep a zero's sign carries it in a part of its own. A bytes part is unescaped into the arena, the step's, charged. Revision 13. |

A sort key and a table's or index's key do not mix: `bc_sort_key` and
`bc_key` are distinct handle types, so a plan that passes one to the
other's calls does not compile. The type of a part is the
plan's to keep the same in every row: the key holds no type tag.

### Reads

Every read goes through the context's snapshot and charges the budget.

```c
bc_view   bc_get(bc_ctx *, bc_view key, bool *found);
bool      bc_exists(bc_ctx *, bc_view key);

bc_cursor bc_scan_open(bc_ctx *, uint32_t table_or_index, bc_view lo, bc_view hi, uint32_t flags);
bool      bc_scan_next(bc_ctx *, bc_cursor);
bc_view   bc_scan_key(bc_ctx *, bc_cursor);
bc_view   bc_scan_row(bc_ctx *, bc_cursor);                   /* the entry's row; on an index, fetched */
void      bc_scan_close(bc_ctx *, bc_cursor);
bc_view   bc_empty(bc_ctx *);                                 /* the empty view, for an open bound */

/* Key-part decoders: read part `part` of an encoded key of `table_or_index`
   (index columns first, then the primary key's parts). What makes a
   covering index read possible: the columns an index key holds are read
   from bc_scan_key without fetching the row. */
int64_t   bc_key_part_i64(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);
double    bc_key_part_f64(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);  /* always BC_E_HANDLE: a DOUBLE part is canonicalised; read the row */
bool      bc_key_part_bool(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);
bc_view   bc_key_part_bytes(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);
bc_tarr   bc_key_part_tarr(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);
bool      bc_key_part_null(bc_ctx *, uint32_t table_or_index, bc_view key, uint32_t part);

int64_t   bc_count_range(bc_ctx *, uint32_t table_or_index, bc_view lo, bc_view hi, int64_t limit);
```

| Function | What it does | Returns and lifetime | Cost |
|---|---|---|---|
| `bc_get` | Reads the record at `key`. On a row key the view is a stored row of that table. | The value; `*found` false and an empty view when absent. The step's. | 1 record read |
| `bc_exists` | Whether `key` is present. | `bool`. | 1 record read (the blind key directory confirms a key from its record) |
| `bc_scan_open` | Opens a cursor over `[lo, hi)` on a table (primary key order) or an index, direction per `flags`. An empty `lo` (`bc_empty`) means the start of the table or index, an empty `hi` the end. With `BC_SCAN_PREFIX`, `hi` is ignored and the range is every key having `lo` as a prefix. Positioned before the first entry. | A cursor handle. Released with the step it was opened in, or by `bc_ctx_reset`; `bc_scan_close` releases its entry early. | 0 |
| `bc_scan_next` | Advances in the scan's direction, charging one unit of budget. Ends the step: the cursor's views, and everything the step allocated, go. | `true` while an entry is available; `false` at the end, on error, or when the budget is spent. | 1 record read (the key directory holds no key bytes, so each step reads the entry's record; on a table scan the same read yields the value) |
| `bc_scan_key` | The current entry's full encoded key. | View valid until the cursor steps or closes. | 0 |
| `bc_scan_row` | The current entry's row, a stored row of the cursor's table. On a table scan it is the entry's value. On a secondary index the runtime builds the row key from the entry's primary-key suffix and reads it, once per entry however often it is asked: the fetch of a non-covering read. An index entry whose row is missing is `BC_E_CORRUPT`, never skipped: the runtime keeps every entry paired with its row, so a missing one is damage. | View valid until the cursor steps or closes. | 0 on a table, 1 record read on an index |
| `bc_empty` | The empty view. | The zero handle, valid always. | 0 |
| `bc_key_part_*` | Decodes one part of an encoded key, by position in the key's catalog layout. On a secondary index the index columns come first, then the primary key's parts. `bc_key_part_null` reports a null part; the typed decoders return zero or empty for one. A part number or type that disagrees with the layout is `BC_E_HANDLE`, and so is `bc_key_part_f64` on any part: the key canonicalises a `DOUBLE` (`-0.0` is `0.0`, every NaN one NaN), so it is read from the row. A key that does not parse is `BC_E_CORRUPT`. | Values; a bytes part is unescaped, and an array's text written, into the arena, the step's, charged. | 0 |
| `bc_count_range` | Counts the live entries in `[lo, hi)` without walking them, stopping at `limit`. Compiles to `Snapshot::count_keys`. The planner's cardinality source and `COUNT(*)` over a key range. | `min(count, limit)`. | at most 2 record reads, whatever the range holds |

A range scan on a secondary index with a fetch of each row costs one read
per step plus one per `bc_scan_row`. A covering read, where the plan reads
the columns it needs from `bc_scan_key` with `bc_emit_key_part` or
`bc_key_part_*`, costs one. Covering or fetch is the optimizer's decision,
and the text shows which: a plan that never calls `bc_scan_row` reads no
row. A `DOUBLE` column is never read from a key: the encoding writes `-0.0`
as `0.0` and every NaN as one, so only the row holds the exact value.

### Rows and columns

Rows use the format in *Keys and rows*. A plan names a column by its permanent
id (`COL_<t>_<c>`), and only the columns its `bc_schema_ref` declares; the
runtime maps the id to the offset or slot in the row's layout generation,
from the map it built when it verified the reference. A decoder resolves the
view, checks it is a row of the column's table and that its header parses,
then loads, bounds-checked against the row. A column the reference does not
declare, of another table than the row's, or of another type than the call's
is `BC_E_HANDLE` and a neutral value; a row that does not parse is
`BC_E_CORRUPT`.

```c
bool     bc_col_null(bc_ctx *, bc_view row, uint32_t col);   /* the bitmap bit: clear means null, or a column the row predates;
                                                                set for a column the row does not hold, or whose value
                                                                runs past the row, BC_E_CORRUPT */
int64_t  bc_col_i64(bc_ctx *, bc_view row, uint32_t col);
double   bc_col_f64(bc_ctx *, bc_view row, uint32_t col);
bool     bc_col_bool(bc_ctx *, bc_view row, uint32_t col);
bc_view  bc_col_bytes(bc_ctx *, bc_view row, uint32_t col); /* a sub-view; same lifetime as row; a NUMERIC's text */
bc_view  bc_col_key(bc_ctx *, bc_view row, uint32_t col);   /* the value as a mem-comparable key part */
bc_view  bc_row_key(bc_ctx *, uint32_t table, bc_view row);  /* the row's primary key, from its columns */

bc_row   bc_row_begin(bc_ctx *, uint32_t table);
bc_row   bc_row_from(bc_ctx *, uint32_t table, bc_view old);  /* copy, then overwrite columns */
void     bc_row_set_i64(bc_ctx *, bc_row, uint32_t col, int64_t);
void     bc_row_set_f64(bc_ctx *, bc_row, uint32_t col, double);
void     bc_row_set_bool(bc_ctx *, bc_row, uint32_t col, bool);
void     bc_row_set_bytes(bc_ctx *, bc_row, uint32_t col, bc_view);  /* a NUMERIC column: text read as numeric_in */
void     bc_row_set_null(bc_ctx *, bc_row, uint32_t col);
void     bc_row_set_param(bc_ctx *, bc_row, uint32_t col, uint32_t i);   /* parameter i, NULL included */
bc_view  bc_row_peek(bc_ctx *, bc_row);              /* the row as set so far, to compute a generated column from */
bc_view  bc_row_end(bc_ctx *, bc_row);
bc_view  bc_pin(bc_ctx *, bc_view);                 /* a copy that lives until reset */
bc_view  bc_null_row(bc_ctx *, uint32_t table);     /* a row of the table's layout, every column NULL: an outer
                                                       join's inner side where it matches nothing; lives until reset */
```

| Function | What it does |
|---|---|
| `bc_col_null` | True if column `col`'s bit in the bitmap is clear. The bitmap says *present*: a column set null and a column the row predates both have the bit clear, so one test covers both (`docs/types_design.md`, *Row format*). A set bit for a column the row does not hold, or a variable column whose two `var_end` words are out of order or past the row, is `BC_E_CORRUPT`: it reads the column through the one decoder every reader uses, so it never disagrees with them. A variable column's bytes are viewed, not copied. The compiler emits it in one place: an `UPDATE` that assigns from a nullable column (`SET c = src`, `SET c = src - $n`), before it reads `src`. |
| `bc_col_i64`, `bc_col_f64`, `bc_col_bool` | Loads the column at its declared width and widens it: an integer sign-extended to 64 bits, a `REAL` to the `double` it was rounded from (`types_design.md`, *Row format*). A null column, or one a shorter row predates, reads as zero; `bc_col_null` decides first and reports both as null. A column marked present that the row does not hold is `BC_E_CORRUPT`. Little-endian in the row. |
| `bc_col_bytes` | The variable-length column, as a view with the row's lifetime. A column marked present whose slot the row does not hold, or whose `var_end` runs past the row, is `BC_E_CORRUPT`. |
| `bc_col_key` | The column's value, NULL included, encoded as an ascending nullable key part of its type: equal values give equal bytes, a DOUBLE's `-0.0` and `0.0` and every NaN alike. A group key for `bc_agg_group`, so it has no key ceiling. It is the innermost step's, whichever row it was read from, so a scan holds one entry's at a time, and an outer row's key read in an inner loop goes when the inner loop steps. |
| `bc_row_key` | The table's full primary key (namespace, table id, parts), encoded from the row's columns: for a `bc_get`, a guard, or a scan bound reached from a row. Built in the arena, the step's. |
| `bc_row_begin` | Starts a row of `table`'s current layout with every column at its default: the catalog's default for a column that has one, null for the rest. A plan compiled before a column was added writes the column's default without naming it. |
| `bc_row_from` | Starts a row of `table` as a copy of `old`, a row of that table and of its current layout generation (otherwise as for the writes below: `BC_L_ROW`, `BC_L_RETIRED` or `BC_E_CORRUPT`; a `REBUILD`, #503, widens this to any generation). The `UPDATE` pattern: copy, set the assigned columns, end. |
| `bc_row_set_*`, `bc_row_set_null` | Sets column `col`, which must be of the builder's table. Setting twice keeps the last value. A value outside the column's declared type is `BC_E_CONSTRAINT` with `BC_C_RANGE` and the table's id, and sets nothing: a SMALLINT or INTEGER out of range, a REAL that overflows or underflows float, a TEXT or VARCHAR that is not UTF-8 or holds a NUL, a VARCHAR(n) of more than n code points, a DECIMAL(p, s) of more than p digits, a DATE, TIMESTAMP or TIME outside PostgreSQL's range for it (a TIME from 00:00 to 24:00). A NULL for a NOT NULL column is set, and refused by `bc_row_end`. |
| `bc_row_set_param` | Sets column `col` to parameter `i`: its value, or null when it is NULL. One call where a nullable column took an `if` and two sets. A parameter whose type is not the column's is `BC_E_HANDLE`; one outside the column's declared type is `BC_C_RANGE`, as above. |
| `bc_row_peek` | A copy of the row as it stands, a draft row of the builder's table: a column that was set has its value, any other its default or NULL, and NOT NULL is not checked. A later set does not change it, so a plan reads every generated column's operands from one. Charged, the step's; no write takes it (`BC_E_HANDLE`). A row over the engine's value limit is `BC_E_LIMIT`. |
| `bc_row_end` | Finalizes the row and returns its view, a built row of the builder's table. The row is held with its builder, the step's, and charged to the memory budget; a write copies it into the write set, and it is released with its step. A NOT NULL column that is null, set so or never set and with no default, is `BC_E_CONSTRAINT` with `BC_C_NOT_NULL` and the table's id: checked here, after every value set passed its range check, so a row holding both is `BC_C_RANGE`, as PostgreSQL reports it. A row over the engine's value limit is `BC_E_LIMIT`. |
| `bc_pin` | Copies a view, charged, so it outlives its step and its cursor and lives until reset, keeping what it is: a pinned row is still a row of its table. The compiler emits it where a plan keeps a step's bytes across the next. |
| `bc_null_row` | A row of the table, every column NULL, a key column and a NOT NULL one too: what an outer join's inner side reads where it matches no row. Charged, it lives until reset; no write takes it (`BC_E_HANDLE`). A table the schema ref does not declare is `BC_E_HANDLE`, as any read of one. |

### Ephemeral structures

All three copy their inputs and charge them to the statement's memory
budget: past it, `BC_E_LIMIT` (SQLSTATE 54000), never a spill. Their
contents outlive the steps that added them and live until reset. Iterating
one is a loop, whose steps own what they allocate (*Memory*): a view
`bc_sorter_next` or `bc_hash_next` returns lives until that loop's next
step, and one `bc_sorter_nth` returns lives until the next
`bc_sorter_nth` on that sorter, or until the step it was made in ends.
Iteration order is deterministic: insertion order for hash tables,
first-appearance order for aggregate groups, sort order for sorters.

```c
bc_sorter bc_sorter_open(bc_ctx *, int64_t keep);       /* keep the first `keep` in sort order; 0 = all */
void      bc_sorter_add(bc_ctx *, bc_sorter, bc_view sort_key, bc_view payload);
int64_t   bc_sorter_count(bc_ctx *, bc_sorter);
bc_view   bc_sorter_nth(bc_ctx *, bc_sorter, int64_t n);
bool      bc_sorter_next(bc_ctx *, bc_sorter, bc_view *payload);

bc_hash      bc_hash_open(bc_ctx *);
void         bc_hash_put(bc_ctx *, bc_hash, bc_view key, bc_view payload);
bc_hash_iter bc_hash_find(bc_ctx *, bc_hash, bc_view key);
bool         bc_hash_next(bc_ctx *, bc_hash_iter, bc_view *payload);

bc_agg    bc_agg_open(bc_ctx *, uint32_t slots);
bc_group  bc_agg_group(bc_ctx *, bc_agg, bc_view group_key);
void      bc_agg_clear(bc_ctx *, bc_agg);
void      bc_agg_add_i64(bc_ctx *, bc_group, uint32_t slot, int64_t);   /* overflow → BC_E_ARITH */
void      bc_agg_add_f64(bc_ctx *, bc_group, uint32_t slot, double);
void      bc_agg_min_i64(bc_ctx *, bc_group, uint32_t slot, int64_t);
void      bc_agg_max_i64(bc_ctx *, bc_group, uint32_t slot, int64_t);
void      bc_agg_min_f64(bc_ctx *, bc_group, uint32_t slot, double);
void      bc_agg_max_f64(bc_ctx *, bc_group, uint32_t slot, double);
void      bc_agg_min_bytes(bc_ctx *, bc_group, uint32_t slot, bc_view);
void      bc_agg_max_bytes(bc_ctx *, bc_group, uint32_t slot, bc_view);
void      bc_agg_min_tarr(bc_ctx *, bc_group, uint32_t slot, bc_tarr);
void      bc_agg_max_tarr(bc_ctx *, bc_group, uint32_t slot, bc_tarr);
void      bc_agg_collect(bc_ctx *, bc_group, uint32_t slot, bool null, bc_view v, bc_view key);
void      bc_agg_count(bc_ctx *, bc_group, uint32_t slot);
bool      bc_agg_next(bc_ctx *, bc_agg, bc_view *group_key, bc_group *g);
int64_t   bc_agg_i64(bc_ctx *, bc_group, uint32_t slot);
double    bc_agg_f64(bc_ctx *, bc_group, uint32_t slot);
bc_view   bc_agg_bytes(bc_ctx *, bc_group, uint32_t slot);
bc_tarr   bc_agg_tarr(bc_ctx *, bc_group, uint32_t slot);
bc_tarr   bc_agg_collected(bc_ctx *, bc_group, uint32_t slot, bool distinct);
bool      bc_agg_null(bc_ctx *, bc_group, uint32_t slot);
```

| Function | What it does |
|---|---|
| `bc_sorter_open` | A sorter for `ORDER BY` the plan cannot get from an index. With `keep` n above 0 it holds at most the first n entries in sort order: `ORDER BY … LIMIT n` (with `OFFSET m`, `keep` is n + m), held in n entries whatever the input. An entry that sorts after the last of n held is neither copied nor charged; one before it takes the last one's place. `keep` 0 holds every entry, so `LIMIT 0` is the plan's to answer without a sorter; a negative `keep` is `BC_E_HANDLE`. |
| `bc_sorter_add` | Adds a row with its sort key. Entries are ordered by the sort key's bytes, `memcmp` order. Plans build sort keys with `bc_sort_key_*` (*Sort keys*), whose order is PostgreSQL's `ORDER BY` order with each part's direction and NULL placement. Equal keys keep the order they were added in: the sort is stable, and a top-n sorter keeps the earliest of equal keys. Both are copied; a payload that is a row view comes back from the sorter a row of its table, as `bc_pin` keeps it one. |
| `bc_sorter_count` | The entries held: those added, or at most `keep`. |
| `bc_sorter_nth` | The payload of the `n`-th entry in sort order, zero-based; out of range is `BC_E_HANDLE` and an empty view. The view lives until the next `bc_sorter_nth` on the same sorter, which takes its slot, so a loop over `nth` holds one view. The first `nth` or `next` sorts; adding after that is `BC_E_HANDLE`. |
| `bc_sorter_next` | Streams payloads in sort order, once: a loop, each step its own. Each call charges one unit of budget. A plan runs it to its end; one it leaves early keeps its step open until reset, as a scan left without `bc_scan_close` does. |
| `bc_hash_open`, `bc_hash_put` | A multimap for the build side of a hash join. Keys are compared as bytes. Duplicate keys are kept: a key holds every payload put under it. |
| `bc_hash_find`, `bc_hash_next` | Probes: `find` makes a probe, a handle of the step it is made in, charged `kHashIterEntryBytes`; `next` iterates every payload stored under `key`, in the order put, a loop whose steps own what they allocate. A key never put finds none. Each `next` charges one unit. |
| `bc_agg_open` | Grouped accumulators with `slots` numeric slots per group (0 for `COUNT(DISTINCT)`, which needs only the groups), for `GROUP BY` the plan cannot get from index order. Ungrouped aggregates use one group with an empty key. Opening one charges `kAggBytes` and a byte per slot, as `bc_sorter_open` charges `kSorterBytes` and `bc_hash_open` `kHashBytes`: past the budget, the open is `BC_E_LIMIT`. Each group's key is held once, and a new group charges its key's bytes, `kGroupEntryBytes` and `kAggSlotBytes` per slot. |
| `bc_agg_group` | Finds or creates the group for `group_key`, a mem-comparable byte string. Slots start at zero, with no value folded in. |
| `bc_agg_add_*`, `bc_agg_min_*`, `bc_agg_max_*`, `bc_agg_count` | Folds a value into a slot: `SUM`, `MIN`, `MAX`, `COUNT`; `AVG` is a sum slot and a count slot divided at emit. A slot's first fold fixes its kind, the same for every group; a fold of another kind, or a slot past `slots`, is `BC_E_HANDLE`. An integer sum, or a count, that overflows is `BC_E_ARITH` ("bigint out of range"); a double sum that overflows from finite values is `BC_E_ARITH` ("value out of range: overflow"), as PostgreSQL's `float8` sum, and an infinite or NaN input carries through. |
| `bc_agg_min_bytes`, `bc_agg_max_bytes` | `MIN` and `MAX` of text (#904): the slot keeps a copy of the least or greatest value folded, bytewise (`bytes_cmp`, the order of `bc_bytes_cmp` and sort keys), beside the slot. The first value in an aggregate makes its vector of held values, charged its block (`kAllocBytes` and its size); each value held is charged its bytes and `kAggHeldBytes`. A replacement takes the new value's size before it copies and releases the old one's after: past the budget it is `BC_E_LIMIT` (54000), and a failed take or copy leaves the old value held and charged. |
| `bc_agg_bytes` | A bytes slot's value, as a copy in the step's arena, so it outlives a later fold that replaces the held value; the empty view when none was folded (`bc_agg_null`). Of another kind's slot, `BC_E_HANDLE`. |
| `bc_agg_min_tarr`, `bc_agg_max_tarr`, `bc_agg_tarr` | `MIN` and `MAX` of an array: the slot holds the least or greatest array's sort key as `bc_agg_min_bytes` holds a text, charged alike, and `bc_agg_tarr` decodes it. |
| `bc_agg_collect` | `array_agg`: adds an element to the slot, NULL where `null` (`v` is then not read), with the sort key that places it, the empty view for none. The key and the element are copied into the slot's one buffer, which at least doubles as it grows; its capacity is charged, and both buffers while the elements move. |
| `bc_agg_collected` | A `bc_agg_collect` slot's elements as an array, in the order of their keys, equal keys in the order added; `distinct` keeps the first of each key. The group is left as it was, and the array is the step's, charged with the working memory that sorts it. |
| `bc_agg_next` | Iterates groups in first-appearance order, one unit each. |
| `bc_agg_clear` | Drops every group and releases what each was charged, its key, `kGroupEntryBytes` and its slots, and every held bytes value; the slots keep their kinds. The groups' indices start again at 0, under a new generation of the aggregate's groups, so a handle of a dropped group is stale (`BC_E_HANDLE`), never another group's, and the limit of 2^32 groups (`BC_E_LIMIT`) counts the groups held, not every group ever made. A streamed `COUNT(DISTINCT)` clears its values' aggregate as each group ends, so it holds only the current group's (`planner_design.md`, *Aggregates*). Once `bc_agg_next` has started on it, `BC_E_HANDLE`. |
| `bc_agg_i64`, `bc_agg_f64` | Reads a slot: `bc_agg_f64` a double sum, minimum or maximum, `bc_agg_i64` any other but a bytes, array or collected one. A slot read as another type is `BC_E_HANDLE`; one never folded reads zero either way. |
| `bc_agg_null` | True when no value was folded into the slot in this group, of any kind; a slot past `slots` is `BC_E_HANDLE`. |

**PostgreSQL's NULLs are the plan's.** The slots hold numbers, never
NULL, so a plan keeps PostgreSQL's semantics this way:
- A NULL input is skipped: the plan tests `bc_col_null` and folds nothing
  for it, as `SUM`, `MIN`, `MAX` and `COUNT(col)` ignore NULLs.
  `COUNT(*)` counts every row.
- `SUM`, `MIN`, `MAX` and `AVG` of a group no value reached are NULL. The
  plan emits NULL where `bc_agg_null` is true for the slot; no count slot
  is needed for it. `AVG` still divides its sum slot by a count slot.
  `COUNT` of such a group is 0.
- An aggregate without `GROUP BY` returns one row over no input. The
  compiler keeps its one group in locals, not in an aggregate, and emits
  the row after the loop, whether or not a row arrived (`planner_design.md`,
  *Aggregates*); a plan that kept it in an aggregate would make the
  group, with the empty key, before the loop. With `GROUP BY`, no input is
  no groups and no rows.
- `SUM` of a `BIGINT` is a `numeric` in PostgreSQL and never overflows;
  here an integer sum past 64 bits is `BC_E_ARITH`, SQLSTATE 22003. `SUM`
  of a `SMALLINT` or `INTEGER` is a `bigint` in both, and overflows alike.

Ordered aggregation, where the scan's order groups the keys, needs none of
this: the compiler keeps accumulators in locals and emits when the group key
changes.

### Writes

A plan writes rows; the runtime writes what follows from them. Each call
appends to the write plan, and nothing reaches the engine until
`bc_ctx_commit`. The index entries are those of every index the table has
in the pinned catalog version, so an index created after the plan was
compiled is maintained by it, and `bc_ctx_commit`'s guard on the table's
catalog record makes a commit that raced a `CREATE INDEX` a conflict.

```c
void    bc_insert(bc_ctx *, uint32_t table, bc_view row, uint64_t partial_in);
bool    bc_insert_on_conflict(bc_ctx *, uint32_t table, bc_view row, uint32_t arbiter, uint64_t partial_in);  /* or BC_ARBITER_ANY */
bool    bc_insert_or_existing(bc_ctx *, uint32_t table, bc_view row, uint32_t arbiter, uint64_t partial_in, bc_view *existing);
void    bc_update(bc_ctx *, uint32_t table, bc_view old, bc_view row, uint64_t old_in, uint64_t new_in);
void    bc_delete(bc_ctx *, uint32_t table, bc_view old);
void    bc_del_range(bc_ctx *, uint32_t table, bc_view lo, bc_view hi);
```

| Function | What it does | Reads | Engine operations |
|---|---|---|---|
| `bc_insert` | Inserts `row`, a row of `table`'s current layout. Checks on the snapshot that its primary key is free and that, for each unique index, no entry has the row's index parts (skipped when one of them is null: nulls are distinct); a duplicate is `BC_E_CONSTRAINT` with `BC_C_UNIQUE` and the table's or the index's id. Then writes the row and one entry per index, and a range guard over each checked unique prefix for the race. | 1, plus 1 per unique index | `put` per row and entry, `ensure_range_unchanged` per unique index |
| `bc_insert_on_conflict` | `INSERT … ON CONFLICT DO NOTHING`: `bc_insert` of `row`, unless its key under `arbiter` is taken, when it writes nothing and returns false. `arbiter` is `table` (its primary key), one of its unique indexes, or `BC_ARBITER_ANY` (both); another object is `BC_E_HANDLE`. A named one stands for every unique key over its columns, as a set, as PostgreSQL makes each matching index an arbiter. Taken, in this order: a row this execution wrote holds the primary key (skip); this execution vacated it (insert); the view holds it (skip); an arbiter index prefix this execution gave a row, or one the view holds (skip). A key with a null part is never taken. The decision takes no claim; at SERIALIZABLE each arbiter key or prefix it probes is recorded as a read (`transaction_design.md`, owner's question 1). An inserted row's arbiter keys take no insert claim, so a concurrent commit of one is `BC_CONFLICT`, never `BC_C_UNIQUE`; an arbiter index keeps its range guard. The other unique keys are checked as `bc_insert` checks them. Returns false once an error is set: the plan's `bc_row_end` (NOT NULL) and `CHECK` come first, and their error is sticky. Revision 17. | as `bc_insert`, plus 1 per arbiter key it skips on | as `bc_insert`; none when it skips |
| `bc_insert_or_existing` | `INSERT … ON CONFLICT DO UPDATE`: as `bc_insert_on_conflict`, but where the row's key under `arbiter` is taken it sets `*existing` to the row the view holds at that key and returns false; the plan builds the new row from it (`bc_row_from`) and writes it with `bc_update`. The holder is looked for under the primary key first, then under each arbiter index in order. A key a row this execution wrote holds, or an arbiter prefix whose holder in the view is a row this execution wrote and that kept the prefix, is `BC_E_CARDINALITY` ("ON CONFLICT DO UPDATE command cannot affect row a second time"): one statement affects a row once. A primary key this execution vacated is free, and so is a unique prefix, of an arbiter or another index, a `bc_update` of this execution took from its row (the execution records each such prefix, since the view still shows the row's old entry); the row is inserted. `*existing` is the empty view when the row is inserted or an error is set. The holder's row key is the one the commit checks, through the `bc_update` that writes it, so a concurrent change of the row is `BC_CONFLICT`. Revision 18. | as `bc_insert_on_conflict`, plus 1 for the holder's row | as `bc_insert`, or none (the plan's `bc_update` writes) |
| `bc_update` | Replaces `old`, a stored row of `table`, with `row`. Writes the row; for each index, compares the entry `old` has with the one `row` has and, only where they differ, deletes the old and writes the new. An index none of whose columns changed encoding is not encoded at all, nor is the new primary key when its columns did not change, so an update of unindexed columns builds no index key. A unique index is checked, as for `bc_insert`, only when its prefix changed, so a row never collides with itself. A changed primary key moves the row: the old key deleted, the new one checked and written, and every entry moved, since each carries the primary key. | 1 per unique index whose prefix changed, plus 1 if the primary key changed | `put`, `del` |
| `bc_delete` | Deletes `old`, a stored row of `table`, and its entry in every index. | 0 | `del` per row and entry |
| `bc_del_range` | Deletes the rows of `table` whose primary keys are in `[lo, hi)`, row keys or prefixes of `table` (empty: its start or its end), with their index entries. `lo >= hi` deletes nothing. A table with no secondary index takes one range delete whatever the range holds; otherwise the runtime scans the range to delete each row's entries. | 0 without secondary indexes; else 1 per row in the range, plus 1 for the record that ends it, each charged before it is read | `del_range`, then `del` per entry |

`old` must be a stored row, read in this execution by `bc_get`,
`bc_scan_row` or `bc_insert_or_existing`: the entries removed are derived from it, so a row the plan
built would remove entries the snapshot does not hold and leave its real
ones behind. Anything else is `BC_E_HANDLE`, and so is a second write of a
row key this plan already wrote, for the same reason. A `bc_del_range` is a
write of every row in its range: it is refused over a row the plan already
wrote or a range it already deleted, and a later write of a row in its range
is refused. A row of another table is `BC_E_LAYOUT` with `BC_L_ROW`. A row
not of its table's current layout generation is `BC_E_LAYOUT` with
`BC_L_RETIRED` when `REBUILD` (#503) retired that generation, and
`BC_E_CORRUPT` when the table never had it: that row is damage, not a
stale plan. Neither is cured by a recompile, which only `BC_L_INCOMPATIBLE`
asks for.

Every key a write touches is in the write plan, and the engine checks each
one for a change since the snapshot, so a concurrent writer of the same
row, entry or range makes the commit a conflict without a guard. That
includes a concurrent insert of the same primary key: `bc_insert` writes no
`ensure_absent` for it, since a key absent in the snapshot and present at
commit is a change (test: "plan writes: a concurrent insert of the same key
conflicts with no absent guard"). The unique indexes need their range
guards, because a concurrent duplicate is another row's entry, a key this
plan never writes. A key a duplicate would be reported on carries an insert
claim, which turns that conflict into `BC_C_UNIQUE` at commit; an arbiter
key of `bc_insert_on_conflict` carries none, so its conflict stays a
conflict, and an autocommit retry reads the row and skips it.

A row `bc_insert_on_conflict` skips because the snapshot holds its key is
not guarded: a concurrent commit that deletes that row does not make the
commit a conflict, and the skip stands (owner decision, a known difference
from PostgreSQL, whose `READ COMMITTED` and `REPEATABLE READ` insert the row: test "plan writes:
a conflicting row a concurrent commit deletes is still skipped (a known
difference)").

#### Partial indexes

A partial index (`catalog_design.md`, *Partial indexes*) holds a row only
when its predicate is true of it, and only a plan can evaluate the
predicate. So each insert and update takes the row's membership: bit k of
`partial_in` (and of `old_in` and `new_in`, the row as read and as written)
is whether the predicate of the table's k-th partial index, in its index
order, is true; a table with none takes 0. The runtime writes and checks an
entry only for an index the row is in: an insert writes it where the bit is
set, and checks uniqueness and the arbiters among those rows alone; an
update deletes the old entry where `old_in` has the bit, writes the new one
where `new_in` has it, and checks a unique key the row enters or whose
prefix changed. A delete, which takes no mask, deletes the row's entry from
every index, so a partial index the row was not in gets a delete of an
absent key. A bit past the table's partial indexes is `BC_E_HANDLE`.

A named arbiter of every row stands for the unique keys of every row over
its columns; a named partial index stands for itself, since the binder
chose it by its predicate. `BC_ARBITER_ANY` covers each unique index the
row is in.

A write plan names each partial index of its table among the objects it
reads (`bc_schema_ref::objects_read`), and `bc_ctx_run` refuses a plan that
writes a table with a partial index it does not name as incompatible
(`BC_E_LAYOUT`, `BC_L_INCOMPATIBLE`): it was compiled before the index and
never evaluates its predicate. An index of every row needs no such rule,
since the runtime derives its entries alone (test: "plan writes: a partial
index holds the rows its mask says and checks uniqueness among them alone").
Revision 27.

#### Generated columns

A generated column (`catalog_design.md`, *Generated columns*) holds an
expression over its row, and only a plan can evaluate one. The plan sets the
row's other columns, reads the operands from `bc_row_peek`, and sets each
generated column as it sets any other; `bc_row_end` then checks NOT NULL.

So a plan that writes a table names each of the table's generated columns
among its columns (`bc_schema_ref::cols`), and `bc_ctx_run` refuses one that
does not as incompatible (`BC_E_LAYOUT`, `BC_L_INCOMPATIBLE`): it was
compiled before the column and would leave it NULL. A `DELETE`'s plan names
them too, for one rule (test: "plan writes: a table's generated columns are
named by the plan that writes it, and computed from a copy of the row").
Revision 35.

Raw `bc_put` and `bc_del` are gone from the language. The plan's keyspace
holds rows and index entries, and both are written only through the calls
above; the catalog's namespace is written only by DDL. A namespace added
later gets calls of its own, decided by the same rule.

### Subqueries

A plan runs each uncorrelated subquery of its statement first, as a
function of its own, and what that function emits between `bc_sub_begin`
and `bc_sub_end` is folded, never a result row (`planner_design.md`,
*Subqueries*). A subquery can run again, with arguments the plan sets
first in parameters of its own (`bc_sub_arg_*`): a correlated subquery,
one run per outer row (`planner_design.md`, *Subqueries*):

```c
enum bc_sub_kind { BC_SUB_VALUE = 0, BC_SUB_EXISTS = 1, BC_SUB_BOUNDS = 2, BC_SUB_SET = 3, BC_SUB_UNNEST = 4 };
void bc_sub_begin(bc_ctx *, uint32_t sub, int32_t kind, int32_t type, uint32_t param);  /* type: a bc_type */
void bc_sub_elements(bc_ctx *);  /* text arrays, above */
void bc_sub_end(bc_ctx *);
bool bc_sub_has_i64(bc_ctx *, uint32_t sub, int64_t);
bool bc_sub_has_f64(bc_ctx *, uint32_t sub, double);
bool bc_sub_has_bool(bc_ctx *, uint32_t sub, bool);
bool bc_sub_has_bytes(bc_ctx *, uint32_t sub, bc_view);
void bc_sub_arg_null(bc_ctx *, uint32_t i);
void bc_sub_arg_i64(bc_ctx *, uint32_t i, int64_t);
void bc_sub_arg_f64(bc_ctx *, uint32_t i, double);
void bc_sub_arg_bool(bc_ctx *, uint32_t i, bool);
void bc_sub_arg_bytes(bc_ctx *, uint32_t i, bc_view);  /* copied */
void bc_sub_arg_jsonb(bc_ctx *, uint32_t i, bc_jsonb);  /* as its text (revision 26) */
```

| Function | What it does |
|---|---|
| `bc_sub_begin` | Starts subquery `sub`: until `bc_sub_end`, each row emitted is one column of `type`, folded as `kind` says, or, for `BC_SUB_EXISTS`, a row of any columns, counted. One at a time. Its parameters, from `param` on, must be ones the caller passed as NULL, so `bc_sub_end` never overwrites a value the caller gave; one that is not is `BC_E_HANDLE`, before the run starts. An id run before runs again: its set starts empty and what the last run's set was charged is released. |
| `bc_sub_end` | Sets its parameters, which every `bc_param_*` reads from then on until reset. `BC_SUB_VALUE`: its row's value, NULL for none; a second row fails the plan with `BC_E_CARDINALITY`. `BC_SUB_EXISTS`: a BOOL, whether a row came. `BC_SUB_BOUNDS`: the largest non-NULL value, then the smallest (NULL for none), then NULL if a row was NULL else FALSE, then whether a row came. `BC_SUB_SET`: the last two. `BC_SUB_UNNEST`: none, but the relation's rows. Then it releases what the run made, as the end of a loop's step does: the handles (views, keys, rows, cursors, probes) and copies made since `bc_sub_begin`, and the sorters, hash tables and aggregates opened since, with their charge; a handle of one is stale. A subquery that sorts, hashes or groups therefore holds one run's worth however often it runs. A loop outside the subquery that moved on inside it is `BC_E_HANDLE`. |
| `bc_sub_has_*` | Whether a `BC_SUB_SET` subquery's non-NULL values hold the value, as PostgreSQL's `=` compares: bytes bytewise, a DOUBLE's -0.0 equal to 0.0 and NaN to NaN. The set is charged and lives until reset or until `sub` runs again; a `sub` not run is `BC_E_HANDLE`. |
| `bc_sub_arg_*` | Sets parameter `i` to the value, for the subquery's next run to read with `bc_param_*`, until it is set again. `i` must be a parameter the caller passed as NULL: a value the caller gave is never overwritten, and another `i` is `BC_E_HANDLE`. Bytes are copied and charged; a jsonb is set as its text (`jsonb_out`'s), which `bc_param_jsonb` parses back (revision 26); the parameter is charged its current value only, so setting it again releases the old one. Each write of a parameter, by `bc_sub_arg_*` or by `bc_sub_end`, makes a `bc_param_bytes` view of its old value stale: reading it is `BC_E_HANDLE`, never a dangling read. |

Values order as the layer compares them: integers and BOOLs numerically,
bytes bytewise (`COLLATE "C"`), DOUBLEs with NaN above every other value.
A misuse, a subquery begun inside another, a row begun when one starts or
ends, an unknown kind or type, parameters past the ones given or ones the caller gave, is
`BC_E_HANDLE`, a plan bug.

### Guards and raised errors

Each appends to the write plan; a failed guard is reported by the commit,
not by the call.

```c
void bc_guard_unchanged(bc_ctx *, bc_view key);
void bc_guard_row(bc_ctx *, uint32_t table, bc_view row);
void bc_guard_range(bc_ctx *, uint32_t table_or_index, bc_view lo, bc_view hi);
void bc_guard_present(bc_ctx *, bc_view key);
void bc_guard_absent(bc_ctx *, bc_view key);
void bc_raise(bc_ctx *, uint32_t constraint, uint32_t object_id);   /* a user error: unwinds, never retried */
void bc_raise_row(bc_ctx *, uint32_t constraint, uint32_t object_id, uint32_t table, bc_view row);
```

| Function | What it does | Engine operation |
|---|---|---|
| `bc_guard_unchanged` | The commit fails if `key` changed since the snapshot. Keys the plan writes are checked by the engine without a guard. No generated plan emits it: SERIALIZABLE's reads are recorded by the runtime (below). | `ensure_unchanged` |
| `bc_guard_row` | `bc_guard_unchanged` on the primary key of `row`, a row of `table`, encoded into the guard without the arena: what `SELECT … FOR UPDATE` emits for each row it returns, however many. | `ensure_unchanged` |
| `bc_guard_range` | The commit fails if any key in `[lo, hi)` changed; it covers phantoms. Empty bounds are the start and end of `table_or_index`, as for `bc_scan_open`; `lo >= hi` guards nothing. A backfill's rows are guarded this way; no generated plan emits it. | `ensure_range_unchanged` |
| `bc_guard_present`, `bc_guard_absent` | Existence preconditions on a key the plan reads and does not write. A presence guard on a key also guarded unchanged is dropped at commit: the other says more. | `ensure_present`, `ensure_absent` |
| `bc_raise` | Sets `BC_E_CONSTRAINT` with a `bc_constraint` kind and the id of the constraint, column or index concerned, as the compiler emitted them; an unknown kind or an id of 2^24 or more is `BC_E_HANDLE`. The plan unwinds; the runtime reports it and does not retry. A `CHECK` the compiler evaluates is raised this way, with the table's id, after `bc_row_end` and before `bc_insert` or `bc_update`. | none: nothing reaches the engine |
| `bc_raise_row` | `bc_raise`, naming `row`, a built row of `table` (another table's row is `BC_E_LAYOUT`): `bc_error_note` is then PostgreSQL's DETAIL for it, `Failing row contains (…).`, each column a statement can name in the table's order as its text output cut to 64 bytes (before a UTF-8 sequence it would split, then `...`), NULL as `null`. With `BC_C_CHECK_OPTION` the message is PostgreSQL's, `new row violates check option for view "v"`, the view named by `object_id` in the pinned catalog. A check option's `WHERE` (`docs/catalog_design.md`, *WITH CHECK OPTION*) is raised this way, with the view's id, after `bc_insert` and before the row's `RETURNING` output. Revision 19. | none: nothing reaches the engine |

A plan has no isolation level: the same text runs at every level. At
SERIALIZABLE the runtime's read calls record what they read
(`docs/transaction_design.md`, *Mechanism: the transaction's read set*):
`bc_get`, `bc_exists` and `bc_scan_row` on an index record the key read,
a cursor the range it covered up to where it stopped (k⁺ after its last
key, forward; that key, in reverse; its whole range when it ran out), and
`bc_count_range`, a unique check and an `ON CONFLICT` arbiter probe their
range or key. A transaction's commit that writes submits them as
`ensure_unchanged` and `ensure_range_unchanged`, with a guard on the
catalog version. The context's level is `bc_ctx_set_isolation`'s for an
autocommit execution, and the transaction's (`bc_txn_new`,
`bc_txn_set_mode`, refused once `bc_txn_queried` or a savepoint is open)
for a statement of one; a transaction begun read-only
records nothing and refuses every write, guard and DDL with
`BC_E_READ_ONLY` (25006).
The write plan is charged to the statement budget as it grows (*The write
set is statement memory*), and the engine refuses one over its 1 GiB plan
limit at commit; either is `BC_E_LIMIT`.

## The language

A plan file is a program in a subset of C. The rules below are the
language's definition, and the compiler generates only plans inside it; the
C compiler is a backend for those plans. The checker this design proposed,
a type checker that would refuse other text before any tier compiled it, is
not planned: only the compiler's plans are supported.

**Structure.** Three `//` comment lines: the SQL text, the isolation level
and schema version the plan was compiled against, and the objects its
constants stand for, every byte of user text outside printable ASCII (and
`\` and `?`) written as `\xNN` so none can end or splice a line; `#include "bc_plan.h"` and nothing else; one `enum` of
catalog constants; one function `void plan(bc_ctx *cx)`. A plan file is its
own compilation unit, and `plan` is the only symbol it exports; a loader
compiles one file per plan, and a build that links several plans into one
binary renames the symbol per file (`-Dplan=plan_<name>`), as the
tests' clang-linked plans do. No other
declarations: no globals, no `static`, no other functions, no macros, no
`typedef`.

**Types.** Locals are `int64_t`, `double`, `bool`, `bc_view` or one of the
handle types. There is one integer type; narrow columns are stored at their
declared widths and widened by their decoders. No pointers, arrays, structs of the plan's own, unions, enums
other than the constants block, or `uint32_t` outside the constants.

**Declarations.** Every local is initialized where declared. Each is
assigned only by a plain `=` statement, never inside an expression.

**Expressions.** Comparisons on integers and doubles; `&& || !` on booleans;
`+ - * /` on doubles; calls to header functions with arguments of the
declared types; integer and `bool` literals; constants from the block. No
raw integer `+ - * / % ~ << >>`, no unary minus on integers, no casts, no
`?:`, no comma operator, no `++ --`, no compound assignment, no string or
character literals, no `sizeof`.

**Statements.** `if` / `else`, `while`, `break`, `continue`, `return`, and
expression statements that are calls. A `while` condition is exactly a call
to `bc_scan_next`, `bc_sorter_next`, `bc_hash_next` or `bc_agg_next`,
optionally conjoined with a boolean local. No `for`, `do`, `switch`,
`goto`, labels, or blocks that are not the body of one of these.

**Why each rule.** No pointers and no casts: every memory access is a
checked API call. No raw integer arithmetic: overflow and division by zero
are undefined in C and defined by the helpers. Loops only on iteration
calls, no counted loops, no recursion: termination follows from finite
cursors and bounded structures, and the budget bounds the total. Initialized
locals, no nested assignment, no `++`: no uninitialized read and no
unsequenced modification. Handles in distinct struct types: the C compiler
itself rejects a handle of the wrong kind.

**Tiers.** Every tier runs plans produced by the SQL compiler; the C
compiler is trusted as the engine's own compiler is. Nothing runs
user-supplied plans; hand-written ones exist only in the plan API's tests.
An interpreter for the compiler's plans, with a fuel counter on loop
back-edges, stays possible for a target the C compiler lacks (WASM), and is
not built.

### Example

Payment's customer lookup by last name:

```c
// SELECT c_id, c_first, c_balance FROM customer WHERE c_w_id = $1 AND c_d_id = $2 AND c_last = $3 ORDER BY c_first LIMIT 1 OFFSET (count / 2)
// schema: catalog v7
// objects: TBL_7 customer, IDX_12 customer_i2, COL_7_0 customer.c_id, COL_7_3 customer.c_first, COL_7_16 customer.c_balance
#include "bc_plan.h"
enum { TBL_7 = 7, IDX_12 = 12, COL_7_0 = 0, COL_7_3 = 3, COL_7_16 = 16 };

void plan(bc_ctx *cx) {
  if (bc_param_null(cx, 0) || bc_param_null(cx, 1) || bc_param_null(cx, 2)) {
    return;
  }
  bc_view prefix = bc_key_params(cx, IDX_12, 0, 3);

  bc_sorter s = bc_sorter_open(cx, 0);
  bc_cursor c = bc_scan_open(cx, IDX_12, prefix, prefix, BC_SCAN_PREFIX);
  while (bc_scan_next(cx, c)) {                                   /* 1 read per step */
    bc_view row = bc_scan_row(cx, c);                             /* 1 read */
    bc_sorter_add(cx, s, bc_col_bytes(cx, row, COL_7_3), row);
  }

  int64_t n = bc_sorter_count(cx, s);
  if (n == 0) {
    return;
  }
  bc_view mid = bc_sorter_nth(cx, s, bc_div(cx, n, 2));
  bc_emit_begin(cx);
  bc_emit_col(cx, mid, COL_7_0);
  bc_emit_col(cx, mid, COL_7_3);
  bc_emit_col(cx, mid, COL_7_16);
  bc_emit_end(cx);
}
```

A reader sees the index, the direction, one record read per entry plus one
per row, the sort and its bound, and the result. At SERIALIZABLE the
runtime records the scan's prefix range and each row's key as it reads
them; the text is the same. The cost model
is on the page, and nothing on it can fault.

## Keys and rows

Every key is `namespace(1) table_or_index_id(4, big-endian) parts…`, with
parts encoded so that `memcmp` order is the typed order and a key parses back
into its parts without a length prefix. A secondary index key is the index
columns followed by the primary key's parts, which `bc_scan_row` turns into
the row's key. Namespaces: `0x01` catalog, `0x02` table rows, `0x03` index
entries, as in the MariaDB plugin. Rows carry a header (layout generation,
bitmap size, the variable region's table, length), a null bitmap indexed by
permanent column id, fixed columns and variable data, and a row shorter than
its layout reads the missing columns as null.

Both formats are specified in full, with their reasons, in
`types_design.md` (*Key encoding*, *Row format*).

## Source layout

`bytecaskdb-sql-layer/algebra/` holds `bc_plan.h` and its C++
implementation; `codec/` the key and row codecs; `catalog/` the catalog
(`catalog_design.md`); `plans/` the hand-written plans the tests link with
clang, each with its SQL in the header comment; `sql/` the parser transformer and binder; `plan/` the
planner, code generator and loader; `api/` the embedded API; `tests/` the property tests, fault tests, the harness and the
TPROC-C schema fixture (`tests/tprocc_schema.cppm`). Files
marked `// prototype:` are disposable and are replaced in place. The C++ is
organized as C++23 modules (`bytecask.sql.*`), as the engine is; `bc_plan.h`
is a header because C reads it. The only other headers would be ones
another toolchain consumes: a C ABI for the bindings, and a header bridge
for the plugin, the counterpart of `include/bytecask.hpp`. The catalog, transaction and codec directories are the half the
MariaDB plugin links: the plugin depends on the sql-layer, never the
reverse, and nothing under `bytecaskdb-sql-layer/` includes a MariaDB header.
The plugin keeps its own key and row codecs, and would adopt the shared
ones through its per-table format versions (`types_design.md`, *What the
plugin adopts*; #488).

## Procedures

A stored procedure's file adds `algebra/bc_proc.h` to this header: `proc()`,
its statements as `s<i>`, and the calls that begin and end a statement and
set the procedure's variables (`procedures_design.md`, *The procedure
language*). A plan file is unchanged by it.

## Deferred

- **Several schema versions served at once.** The row format and the
  permanent column ids are its storage half; the rest is the catalog's
  (`catalog_design.md`, *Several schema versions*).
- **Sequence allocation.** Auto-increment is a runtime service invoked at
  commit, outside the plan, so the plan stays pure. Until then ids come from
  rows the plan reads and guards.
- **Streaming results.** The result buffer is charged to the statement's
  memory budget, so a result set is bounded by it. A statement that returns
  more is `BC_E_LIMIT`. Streaming rows to the client as they are emitted is
  part of the transport design (#487, *Next*), behind the same `bc_emit_*`
  calls.
- **Spilling sorters and hash tables.** Bounds without spill are right for
  OLTP (`planner_design.md`, *Memory*). An analytic workload would add a
  spilling variant behind the same calls.
