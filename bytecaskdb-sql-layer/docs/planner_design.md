# The planner: a logical algebra, a search, and compiled pipelines

Status: **built** (design approved by the owner, 2026-10-24). Slice by
slice: the pipeline (#571); System R's search and the cost model (#574);
the memory budget and the lifetime rule, with #551 (PRs #570, #573, #578
and #584; `plan_api_design.md`, revision 7); the choice points (#582); the plan
API's sorters, hash tables, aggregate slots and sort keys (#577, #581);
full scans and sorts (#591, closing #533); hash joins (#600) and `GROUP
BY` (#609); then the closing PR, which fixed #609's last review findings
and wrote this document as built; then joins of up to eight tables, a table
read twice and joins on any comparison (#663, *Joins of several tables*);
then a correlated subquery, run per outer row (#714, *Subqueries*); then
joins of up to 32 tables, every order tried up to 12 (*Joins of several
tables*).
The first of the post-MVP designs (#487, *Next*). The parser, the plan API
and TinyCC are unchanged by it; the binder's output changed. The rest of
the dialect is #534's (*Slices*). *Expressions in casts, group keys,
DISTINCT, SET and text MIN/MAX (#904)* is approved (2026-11-22) and
built, every stage (M1, C0, C1, S1, G0, G1, G2).

## Why

The MVP's planner matched a bound statement against a fixed set of
physical shapes, each printed by one template, with no logical algebra, no
rewrite and no search. The shapes didn't compose: three tables needed a
new join shape, an `ORDER BY` an index couldn't give had nowhere to put a
sort (#533), a choice between two selective indexes was a rule a person
wrote, and a join held every inner row and key until the statement ended
(#551), because per-row storage had no owner.

## Standing rules

- **Plans are ours.** The compiler generates every plan as a program in
  the C subset of `plan_api_design.md` (*The language*), and only those
  plans are supported.
- **PostgreSQL decides semantics, not design.** Results, errors and NULL
  placement follow PostgreSQL 17, and the proof machine compares them.
  How the planner is built does not follow PostgreSQL.
- **Never wait.** No plan blocks on a lock or on memory.
- **Refuse rather than guess.** A statement the planner can't plan is
  refused with 0A000 before anything runs.

## The pipeline

```
SQL ─▶ libpg_query ─▶ AST ─▶ binder ─▶ logical plan ─▶ rewrites ─▶ search ─▶ physical plan ─▶ codegen ─▶ C ─▶ TinyCC
                                  (names, types)          (fixed set)  (System R)              (produce/consume)
```

Each stage has one job and one test seam:
- **The binder** resolves names and types and builds the logical plan
  directly. There is no separate bound tree.
- **Rewrites** turn one logical plan into an equivalent one, the same plan
  every time.
- **The search** picks a physical plan using costs.
- **Codegen** prints a physical plan, with no choices of its own.

| Stage | Module |
|---|---|
| Binder | `sql/binder.cppm`: DDL to the catalog's statement values, DML to the logical plan |
| Logical plan | `plan/logical.cppm` |
| Rewrites | `plan/rewrite.cppm` |
| Search | `plan/search.cppm` |
| Physical plan and `check()` | `plan/physical.cppm` |
| Codegen | `plan/codegen.cppm` |

## The logical plan

A tree of relational operators over typed expressions. It says what to
compute, not how.

| Operator | Meaning |
|---|---|
| `Get(table)` | every row of a table |
| `OneRow` | one row of no columns: a `SELECT` without `FROM` |
| `Filter(input, predicate)` | the rows for which the predicate is true |
| `Project(input, exprs)` | one output row per input row, of these expressions |
| `Join(left, right, predicate, left_outer)` | inner, or left outer: each left row, with a right row of NULLs where the predicate matches none |
| `Aggregate(input, group_by, aggs)` | `COUNT`, `COUNT(DISTINCT)`, `SUM`, `MIN`, `MAX`, `AVG`; no `group_by` means one row |
| `Sort(input, keys)` | each key with its direction and its NULL placement |
| `Limit(input, n)` | the first n rows |
| `Derived(plan, table)` | the rows of a grouped view's query, one per group, as a relation (*Derived relations*) |
| `Insert`, `InsertFrom`, `Update`, `Delete` | writes, over the rows their input gives |

Each expression carries its SQL type, which the binder resolves. The
dialect's expressions are columns, parameters, integer constants, `+ - * /`,
comparisons, their conjunction and aggregate calls. A literal is a
parameter by then: the binder folds it and the API binds it after the
statement's own (`frontend_design.md`, *Literals*). A predicate (`And`,
`Or`, `Not` of comparisons, and `IsNull` of a column) is a conjunct of its
own: the search keeps a table's predicates apart from its comparisons
(`Rel::preds`), no access path takes one, and each is a filter after the
path's. A comparison of two columns of one table is kept with them
(`columns_compared`): a filter of its rows, never a key bound, from a
`WHERE` or from a join's `ON` on one side alone. Codegen prints one as two C conditions, true and false, SQL's
three-valued logic with unknown neither. In a select list the same kinds
are values (*Expressions over columns*). The
binder's own rules are the frontend's: one SQL type per `$n`, and the
errors it raises.

**What the binder builds.**
- A `SELECT` is `Limit? → Project → Sort? → Filter? → the tables`, the
  tables a `Get`, or a left-deep tree of `Join`s over `Get`s, one per `FROM`
  item (*Joins of several tables*). A `Project`'s outputs are
  columns, constants' parameters and expressions over columns. A `SELECT` without `FROM` is `Limit?
  → Project → OneRow`.
- An aggregated `SELECT` is `Limit? → Sort? → Filter? → Aggregate →
  Filter? → the tables`: the `Filter` above the `Aggregate` is its
  `HAVING`, and the `Sort` orders the groups. The `Aggregate`'s outputs are
  the select list, grouped columns and aggregate calls in its order; its
  `group_by` holds each column of the `GROUP BY` once, as written. A column
  not grouped whose table's whole primary key is grouped, which every row
  of a group holds the same value of, is in `dependent`
  (`frontend_design.md`, *GROUP BY and HAVING*): a group gives it, and it
  never keys one.
- Every `WHERE` conjunct, a join's `ON` among them, is in one `Filter`
  above the tables, in the order written. Pushdown moves it.
- `UPDATE` and `DELETE` are over `Filter? → Get`; `INSERT … VALUES` is
  rows of parameters, and `INSERT … SELECT` an `InsertFrom` over its
  query's `SELECT` (*INSERT … SELECT*).
- A `Sort` key takes `NULLS FIRST` or `NULLS LAST` as written, else
  PostgreSQL's default for its direction: `ASC NULLS LAST`, `DESC NULLS
  FIRST`. A key is a column, or in a query that is not aggregated an
  expression over the rows' columns (`ORDER BY a + 5`), which the binder
  binds as a select item; a constant key orders nothing and is dropped.
- `FOR UPDATE` is a flag on the `Get` it locks, carried to the physical
  access path, which guards each row it returns.

## Rewrites

A fixed list, applied in order, each to a fixpoint. None needs a cost.
1. **Constant folding.** An expression of constants becomes a constant,
   and `AND`, `OR` and `NOT` drop or settle on a `TRUE` or `FALSE` operand
   (`a OR TRUE` is `TRUE`, `a AND TRUE` is `a`); a conjunct that is always
   true is dropped. Two constants compare by their
   SQL types: exact numbers at the larger of their scales, a `BOOLEAN`,
   `DATE`, `TIMESTAMP` or `TIME` only with one of its own type, anything
   else not at all; two add only when both are in the result's
   representation. A conjunct always false replaces its `Filter`, and what
   it reads, with an `Empty` naming the tables it replaced; a `Join` with an
   `Empty` side is `Empty`, but for a left outer join's right side, which
   leaves the left rows NULL-extended. The search plans it as no rows, read from
   nothing. A left outer join's `ON` that is always false empties nothing:
   the constant stays in its predicate, and the search makes it a filter of
   the right table's rows (a conjunct of no table, which no rel's mask
   names), so each left row finds no pair and is NULL-extended. A
   `WHERE` or `ON` of `TRUE`, `FALSE` or `NULL` (`frontend_design.md`,
   *The dialect*) and comparisons of constants are what it folds.
2. **Predicate pushdown.** A conjunct moves to the lowest operator whose
   columns it reads: onto the table it reads, or onto the `Join` that has
   every table it reads, whether it compares two columns or is a predicate
   over both sides. Over a left outer join, only a conjunct on the
   left side alone moves below it: one on the right side filters the joined
   rows, NULL-extended ones too, so it stays above. Of the join's own
   predicate, a conjunct on the right side alone moves onto that side's
   table; one on the left side alone stays, deciding which left rows find a
   pair. A predicate that reads no column, a subquery's `EXISTS` or its
   flags (*Subqueries*), holds of every row or of none: above a join it
   filters the left side, in an outer join's predicate the right one. Two
   `Filter`s in a row become one, the lower
   one's conjuncts first, so a `Get` has at most one.
3. **Projection pruning.** Each operator keeps only the columns something
   above it reads. A read is covering when every column the operators above
   take is in the key; a column only a key bound reads need not be.

Subquery decorrelation is not among them: a correlated subquery runs once
per outer row (*Subqueries*). The two
rewrites of TPROC-C statements (`testing_design.md`, *The TPROC-C
statements*) are made by hand in the statement text.

## The search

System R-style bottom-up dynamic programming over access paths and join
orders (owner, 2026-10-23), on the plans' costs (*The cost model*).

**The source.** The search flattens what the statement reads into its
tables, in `FROM` order, each with the conjuncts on it, and the join's
conjuncts between two of them. One validator, `use_of`, decides what the
search can use, for a table's `Filter` and a `Join`'s predicate alike: a
column of the table compared with a parameter or with `$n ± k`, or with a
column of another table only in a `Join`'s predicate and only when that
table is on the `Join`'s other side. A predicate conjunct that compares a
column with a parameter goes to its table, as pushdown would put it.
Anything else is refused (*What the search refuses*).

**Access paths, per table.**
- **A point lookup** when the whole primary key is compared for equality.
  It gives any order and any grouping: it returns at most one row.
- **A scan** of the primary key and of each index whose first part is
  compared: the equality prefix, then a range on the next part, forward or
  reverse. Of two bounds on one side, the first in `WHERE` order is the key
  bound and the other a residual. It covers when no filter reads its rows
  and its key holds every column read from them: result and aggregate
  columns, `ORDER BY` columns a sort key builds from the entry, and join
  columns that a key built from the row or a filter on the pair reads. A
  covered column is read from the entry's key wherever a row's would be.
  A scan of the whole primary key by equality is the point lookup, not
  built twice.
- **A partial index** (`catalog_design.md`, *Partial indexes*) is a path
  only for a table whose `logical::Get` names it. The binder names it when
  each conjunct of its predicate, bound as a `WHERE` of the table, is one
  of the statement's own conjuncts on that table: the same tree, each
  constant of equal value (`Binder::usable_partial`). A row the index
  lacks fails that conjunct, so the scan loses no row the statement
  returns. The conjuncts compared are the `WHERE`'s and an inner join's
  `ON`; a table an outer join NULL-extends reads no partial index. A
  parameter (`d = $1`) or a clock reading matches nothing, and nothing is
  proved by implication (`d = 0` does not make `d >= 0` hold), as
  PostgreSQL's `predtest.c` would: such a statement scans another path,
  with the same rows. An `UPDATE` or `DELETE` uses its `WHERE` the same way.
- **A full scan** of the primary key when nothing bounds the table, costed
  at the table's rows: ordinary costing, not a refusal (#533). A full scan
  of an index only where its order gives the `ORDER BY` (its NULLs placed
  as asked) or the `GROUP BY`'s groups. Each is budgeted as every read,
  guards each row under `FOR UPDATE`, and serves `UPDATE` and `DELETE`.
  The plan text is `bc_scan_open(cx, TBL_n, bc_empty, bc_empty, …)`.
- **Answered from the keys**, a plan beside the loop over the same scan,
  costs deciding: `COUNT(*)` or `COUNT` of a column that can't be NULL in
  the range, over a scan with no filter, is `bc_count_range`; `COUNT(*)`,
  `MIN` and `MAX` of one group are `KeyAggregates` (*Aggregates*).

**Joins.** Left-deep, bottom up over sets of tables: each set of k tables
from each set of k − 1 and one more table, read one of four ways:
- **by its whole primary key**, from parameters and the columns of the
  tables already read: an index nested loop (`IndexJoin`), one lookup per
  outer row. Only an equality keys it;
- **by its own scan, once**, from parameters alone, when the tables
  already read give at most one row (a point lookup, then lookups by key):
  a `NestedLoop` that reads it once, and not at all when that row is
  missing;
- **by its own scan, once per outer row**: a `NestedLoop` of two scans,
  whose inner cursor is `c<d>`. Costs make it the plan only over an outer
  side of a row or two, or where nothing else joins (no equality between
  the sides);
- **by a hash join** (*Hash joins*), where the table is joined by an
  equality between the sides, no key reaches it from the other rows, and
  the outer side is not at most one row.

The join's conjuncts between the new table and those already read filter
its rows, or the pairs, a DOUBLE or REAL column's alike (*Filters on DOUBLE
and REAL columns*). Bushy
trees and merge joins wait for a workload that needs them. Sets are bit
masks of up to 32 tables, which the front end takes; the search tries
every order up to 12 of them, and joins more in `FROM` order (*Joins of
several tables*).

The search keeps the cheapest plan per set of tables, per row count (at
most one, or more), per order (the `ORDER BY`'s, or none) and per grouping
(rows that come in the `GROUP BY`'s groups, or not), the first of equals,
so `FROM` order breaks ties. The whole statement's plans are all finished,
emitted under `LIMIT`, aggregated or sorted, before they are compared,
since a `LIMIT` or a sort changes which is cheaper. Where the statement
sorts a plan not in its order, the candidate is kept and pruned at the cost
of the plan it becomes: each loop a sorter holds reading rows, at 2 reads
per entry of an index.

**Interesting orders.** A plan whose output is ordered as a `Sort` above it
needs is kept even when it costs more, because the sort it saves may cost
more than the difference. That matters here more than usual: an index
order is often the cheapest way to answer `ORDER BY … LIMIT`.
- A plan's order is its first table's scan's; lookups by key keep it, and
  a hash join gives its probe side's (*Hash joins*). A point lookup gives
  any order.
- The order includes NULL placement (*NULLs in an ordered part*).
- A plan not in the order is sorted (*Sorts*).

**Groups.** A plan's rows come in groups (`Access::grouped`,
`Candidate::streams`) when its first table's scan has the `GROUP BY`'s
columns, but those its `WHERE` makes constant, as its parts after its
equality prefix, in any order and direction, NULLs split or not, and each
table after it is a lookup by key; or when it has at most one row. With no
`GROUP BY` there is no such order: every plan gives the one group, and no
full scan is built for it.

**Where filters run.** Each conjunct the key expresses becomes a bound.
Every other conjunct is a residual, run on the row as soon as its loop
reaches it, before anything is counted, emitted, guarded, held or written:
S2's `s_quantity < $4` runs on each `stock` row the join fetches.

**Writes inside a statement.** An `UPDATE` or `DELETE` of many rows writes
each row as its scan reaches it. The statement reads the transaction's view
as it stood at the statement's start (`transaction_design.md`,
*Statements inside a transaction*), so its own writes never feed back into
its scan.

### NULLs in an ordered part

The key codec sorts the NULL marker first (`types_design.md`), so an `ASC`
index part gives `NULLS FIRST` and a `DESC` part `NULLS LAST`, the other way
round in a reverse scan. PostgreSQL's defaults are the reverse. A part
whose requested placement is its key order needs nothing. A part the
`WHERE` compares, by equality or a range, holds no NULLs in the rows it
can match, and counts as `NOT NULL`. The other placement is given without
a sort only for one nullable part, the first ordered part after the
equality prefix, an `ASC` index part, with every later ordered part `NOT
NULL`: `NullSplitScan`, the present values and the NULL part as two
ranges in PostgreSQL's order, with one `LIMIT` across both. Every other
placement is sorted.

TPROC-C's ordered columns are `c_first` (P6, O2), `o_id` (O4) and
`no_o_id` (D1). `c_first` is nullable in the fixture, as in HammerDB's
MySQL schema, so P6's and O2's golden plans show the two-range form;
HammerDB's default PostgreSQL schema declares it `NOT NULL`, and the plan
doesn't rely on either. No TPROC-C index has a `DESC` part.

### The cost model

The unit is the one the work budget meters: record reads plus cursor steps
(`bc_budget::max_reads`). A plan's cost predicts what it will charge.

| Plan | Cost |
|---|---|
| A point lookup | 1 |
| A scan | its entries; twice that for an index scan that fetches each row |
| `COUNT` by `bc_count_range` | 2 (`kCountCost`) |
| `KeyAggregates` | `kCountCost` with a `COUNT(*)`, and 1 per `MIN` or `MAX`, 2 where the scan does not cover |
| A join by key | the outer plan's cost, plus 1 per outer row |
| A join read once | the outer plan's cost, plus the inner scan's |
| A nested loop of two scans | the outer plan's cost, plus the outer rows × the inner scan's |
| A hash join | the build side's cost and its rows held × (1 + 0.3), the probe side's cost, and 1 per pair (`bc_hash_next`) |
| A sort | its input's cost, unreduced by a `LIMIT`, plus each row held × (1 + 0.5), plus 1 per lookup by key repeated above it |
| A sort of several loops | 1 + 0.5 per pair in its first sorter, 0.5 per pair in each further one (`bc_sorter_nth` steps no cursor) |
| `COUNT(DISTINCT)` | its input's, plus 1 per row |
| A structure of groups | its input's cost, each row held × (1 + 0.3), then 1 per group |
| A streamed `GROUP BY` | its input's cost |
| A sort of the groups | each group × (1 + 0.5) |
| Under `LIMIT n` | the cost × n / the rows (or groups kept), when there are more than n; a hash build, a sorted probe side and a structure are not cut |
| A choice point | the plan's, as compiled, plus `kCountCost` for the count |

- **Entries.** A scan reaches the table's rows × 1/10 per equality-compared
  part × 1/3 per range bound (`kEqSelectivity`, `kRangeSelectivity`). It
  reaches at most 1 when the prefix covers a unique index's columns, and at
  least 1.
- **Rows.** A plan's entries, or 1 for a point lookup, × 1/10 per filter by
  `=` and 1/3 per other filter. A join's rows are the outer plan's × the
  inner side's (1 for a lookup by key), its join conjuncts counted as
  filters; a hash join's pairs are the two sides' rows × 1/10 per key
  equality.
- **Groups.** The rows × 1/10 per key the `WHERE` does not make constant,
  at least 1; 1 with no key. A `HAVING` keeps them at a filter's
  selectivity per conjunct.
- **A table's rows** are counted when the plan is compiled: `Database`
  counts each table's primary key on one snapshot, as `bc_count_range`
  does, at most two record reads each. Every `WHERE` operand in today's
  dialect is `$n` or `$n ± k`, so the whole table is the only constant
  bound; bounds that depend on `$n` are chosen at run time (*Choosing at
  run time*). A plan compiled with no database, as the golden plans are,
  costs a table at 1,000,000 rows (`kUncountedRows`), large enough that a
  key read beats a loop. Counts read at compile time age as tables grow:
  that's accepted (*Decisions*, 10), since the choices that matter in OLTP
  depend on `$n`.

**The constants, measured** (*Decisions*, 9), on the harness's
two-warehouse load.
- **Selectivities.** The fraction of a table's rows each TPROC-C key bound
  keeps, its parameter drawn as a row's own value:

  | Bound | Statements | Rows | Kept | Per conjunct |
  |---|---|---:|---:|---:|
  | `new_order (w, d)` | D1, D2 | 18,000 | 5.0e-2 | 0.224 |
  | `orders (w, d)` | O4 | 60,000 | 5.0e-2 | 0.224 |
  | `order_line (w, d)` | S2 | 600,251 | 5.0e-2 | 0.224 |
  | `customer (w, d, c_last)` | O1, O2, P5, P6 | 60,000 | 1.6e-4 | 0.055 |
  | `order_line (w, d, o_id)` | D5, D6, O5 | 600,251 | 1.8e-5 | 0.026 |
  | `orders (w, d, o_c_id)` | O4 | 60,000 | 1.7e-5 | 0.026 |
  | `ol_o_id` in `[next − 20, next)`, within `(w, d)` | S2 | 600,251 | 6.6e-3 | 0.081 per bound |
  | `s_quantity < 10..20` | S2's filter | 200,000 | 5.6e-2 | 0.056 |

  An equality keeps 0.087 per conjunct by the geometric mean, close to
  1/10; a range far less than 1/3 (0.081 per bound, 0.056 for the filter).
  The constants stay System R's 1/10 and 1/3: with the measured values in
  their place, no golden plan moves. A range's 1/3 is the number to revisit
  when a workload's choice turns on it.
- **A sort's weight, 0.5** (`kSortWeight`). `order_line` by `(ol_w_id,
  ol_d_id)`, 20 ranges of about 30,000 rows, each statement run seven
  times, median per run: one unit (a cursor step and its row read, as
  `SELECT sum(ol_quantity)` spends it) 700 to 750 ns; a row through a sort
  (`ORDER BY ol_amount, ol_o_id` against the same `SELECT` unsorted) 920 to
  1,100 ns; a `VARCHAR(24)` key, `ORDER BY ol_dist_info DESC`, 1,070 to
  1,150 ns. That is 1.23 to 1.58 units per row held, its `bc_sorter_next`
  step included: a weight of 0.23 to 0.58 beyond it.
- **A hash build's weight, 0.3** (`kHashWeight`). The same ranges, six
  runs: one unit 730 to 830 ns; a row held (the range built, probed by
  `stock`'s two rows of `s_i_id < 2` on `ol_i_id = s_i_id`) 1.09 to 1.46
  units beyond the `SELECT sum`, median 1.26; a row probed (`district`'s ten
  rows built, probed by the range on `ol_o_id = d_next_o_id`, which no row
  matches) 0.16 to 0.36 units. That is a weight of 0.09 to 0.46 beyond the
  one unit per row held. The cost counts a pair, not a probe: a probe with
  no pair costs about a quarter of the unit that already counts its row,
  and leaving it out favours a hash join over a nested loop by that much
  per probe row. A structure of groups takes the same weight.

### Choosing at run time

The owner's choice of three options (2026-10-23); the others were a generic
plan from heuristics, or a custom plan per execution as PostgreSQL makes
for a statement's first runs. A plan is a program, so it can contain two
alternatives and pick one with `bc_count_range` when it runs: one compiled
plan per statement, nothing re-planned, and nothing in the plan cache
depending on the parameters. A choice point is `Choice(counted, threshold,
below, at_or_above)` in the physical plan, chosen by `choose` in the
search. There are two kinds, by costs and by the memory budget (*Memory*),
at most 4 per plan (`kMaxChoices`, *Decisions*, 11); past that, the search
keeps its compile-time choice.

**By costs.** Every bound in today's dialect depends on `$n`, so every
scan's count is unknown at compile time.
- **Where.** At each table a plan reads by a scan whose bounds depend on
  `$n`: the first table's access, or a table read once under one row. Never
  at a point lookup, a lookup by key, a table read once per outer row, a
  scan whose bounds name at most one row (a unique index's whole key),
  either side of a hash join, or a full scan, whose count no parameter
  changes; and no full scan is a second plan. One per table.
- **The two plans.** The plan's access path is the first plan; the second
  is another range of the same table, from its access paths, the cheapest
  at the estimates of those whose costs cross the first one's. A plan in
  the `ORDER BY`'s order takes a second plan in the order; one streaming
  groups, a second that gives them too. In a sorted plan, the second plan of
  a loop a sorter holds reads rows, as its first does.
- **The threshold.** Each plan's cost is the whole statement's, as the cost
  model finishes it, with the first plan's count as the variable: the
  threshold is the least count, from 1 to the table's rows, from which the
  first plan costs more than the second. The two ranges' counts are related
  where their bounds are: a range whose bounds take only conjuncts the
  other's take holds the other's rows. Costs that only meet, cross only past
  the table's rows, or at a count of 1, get no choice point: under `LIMIT 1`
  a scan with no filter costs its first entry whatever its count.
  `crossing()` finds the threshold by binary search and checks, in every
  build, that the first plan costs more from one count on, at counts spread
  over the range (1, 2, 3, 4, 6, 9, … and the table's rows); a sorted cost
  and the clamps on entries can cross twice, and such a pair gets no choice
  point.
- `WHERE a = $1 AND b = $2`, indexes on `a` and on `b`, 10,000 rows: each
  scan reaches 1,000 entries and fetches each row, 2,000. Past 1,000 of
  `a`'s entries its scan costs more than `b`'s: threshold 1,001.

**The plan text.** The count is of the first plan's range, its key built
once and the first plan's scan opened on it; for a NULL split, its whole
prefix, or with no prefix its whole index, a `Range` of two open bounds. It
is limited to the threshold, so it costs no more than it must, and its two
record reads are charged like any read. The consumer, from a join's lookup
to the sink, is printed once per branch. Each plan's parameters are checked
for NULL and its `$n ± k` computed before anything is read.

```c
bc_view lo0 = …;                      /* the first plan's range */
bc_view hi0 = …;
int64_t count0 = bc_count_range(cx, IDX_6, lo0, hi0, 50001);
if (count0 < 50001) {
  /* the first plan's scan, opened on lo0 and hi0, its filters, then the consumer */
} else {
  /* the second plan's, then the consumer again */
}
```

None of TPROC-C's golden plans has one: O1 and P5 count `customer`'s range
by `bc_count_range`, whose cost is 2 at any count, and O4's two costs under
`LIMIT 1` never cross. The fixture's `choice_pk_or_index`,
`choice_read_once` and `choice_update` show one alone, read once under a
point lookup, and in an `UPDATE`; `no_choice_under_limit` the `LIMIT` case.

## The physical plan and codegen

The physical plan's operators:
- `Empty`, no rows and no read: the sink reports what it gives for none.
  A `GroupAggregate` over it (a `WHERE FALSE` under a `GROUP BY`,
  `DISTINCT`, `MIN` or `MAX`) gives one group of NULLs and zero counts
  with no key and no group with one; its keys and arguments name columns
  of no row, so the checker does not ask that its input read their tables;
- `OneRow`, one row of no columns and no read: its consumer runs once. A
  plan of `Emit` over it is the one that names no table, so it has no
  constants;
- the access paths `PointGet`, `Scan` and `NullSplitScan`;
- `CountRange` and `KeyAggregates`, access paths that also produce the
  aggregate;
- the joins `IndexJoin`, `NestedLoop` and `HashJoin`;
- `Filter`, `Sort`, `Limit` and `Choice`;
- `Aggregate` (one row of `COUNT`, `COUNT(DISTINCT)` or an integer `SUM`) and
  `GroupAggregate`;
- the sinks: `Emit`, `GroupEmit`, `Insert`, `Update` and `Delete`. An
  `Emit` target is a column or a parameter, a constant's, the same in
  every row.

The plan also lists the parameters a NULL of which ends it before it reads
(`null_checks`), the `$n ± k` values computed before anything is read, and
its result columns as PostgreSQL names and types them. The plan's own
column for a result column is the physical type of its SQL type, one
each: a `NUMERIC` (an `AVG`) is `Num`, its numeric text.

**`check()`** enforces what the types can't express. A failure is a
compiler bug, a `std::logic_error`, never a plan. It checks each
combination of the plan's choice-point branches as the plan it runs, and
refuses:
- a key part or bound whose parameter the plan doesn't check for NULL, or
  past the statement's parameters, or a `$n ± k` it does not compute;
- a scan with neither a prefix nor a range; a covering scan under `FOR
  UPDATE`; a NULL split whose values don't start past the NULL part;
- a `DOUBLE` read from a key, wherever codegen reads one: a result column,
  an index join's inner key, a filter's operands, an aggregate's argument,
  a sort key part, a `KeyAggregates` value;
- a `LIMIT` not under the rows emitted; a write that sets no column, or
  sets one from another type;
- a choice point without two plans, with a negative threshold, at a table
  read once per outer row, or that counts another range than its first
  plan's (its object, prefix parameters, bounds and direction; a NULL
  split's whole prefix), each plan a scan of the counted table; at a hash
  join, one that counts another range than its build side's, or whose
  other plan reads other tables; at a grouped aggregate, one whose plans
  are not a structure and a stream of the same rows, counting the
  structure's input's range;
- a nested loop whose outer side is neither one row nor a loop, or whose
  inner side is not a scan (or a choice of two); an inner filter that
  compares a column outside the inner table, reads a covering scan's row,
  or reads a column outside the outer side;
- a hash join with no key, whose build side is not one loop over the table
  held, holds a covering scan's entry, or holds a table its probe side
  reads; a key that is not a column of the held table and one of the probe
  side, of one type, never `DOUBLE`;
- a sort with no key, over a covering scan, keeping a negative number of
  rows, or whose sorters hold other rows than its loops' (a sorter per loop
  of its input read above it, outer first, each over a row read); a column
  read above it from a loop no sorter holds, a left outer lookup's match's
  among them; a sort key or NULL test
  outside its input's tables, an expression key's columns among them;
- an `Aggregate` of other than `COUNT` or `SUM`; an aggregate call of more
  than one argument, of one `eval` does not print, or of `DISTINCT` values
  of other than a column;
- `KeyAggregates` whose outputs are other than `COUNT(*)`, or `MIN` or
  `MAX` of its one argument; whose argument is not held as `I64`; whose
  values are read by a reverse scan, from another object or prefix than the
  one counted, or, the argument nullable, from a range whose low end is
  open or the NULL part itself (it would start at the NULLs);
- a structure of groups with no key, or that holds a covering scan's entry
  (a stream may read an I64 or BOOLEAN key from one); a streamed key of a
  type no local holds; a key or argument outside its input's tables; a
  dependent column that is a key, or of a group of no key; a `HAVING`, a
  sort of the groups or an output that names other than the groups' columns
  and aggregates (an expression key among them); a sort of groups not over a
  structure of them.

**Codegen is produce/consume** (Neumann, "Efficiently Compiling Efficient
Query Plans for Modern Hardware", VLDB 2011; HyPer, then Umbra), each
consume passed to the input's produce as a continuation. A leaf's produce
prints the loop over its cursor, or the one `bc_get`, and runs its
parent's consume inside. A filter's consume prints an `if` that
`continue`s; a join's prints the inner probe. Everything between two
pipeline breakers becomes one nested loop, with the row's values in
locals. A row that fails a `Filter`, or a key that names no row, goes to
the next row in a loop; on a single row it ends the plan with what the sink
gives for no rows. Under `LIMIT 0` codegen prints an empty plan, the
computed `$n ± k` aside.

A pipeline breaker (`Sort`, a hash build, a structure of groups) consumes
by adding to its structure, then produces by looping over it:

```c
while (bc_scan_next(cx, c)) {           /* order_line, bounded by the prefix */
  /* filter, project */
  bc_sorter_add(cx, s, sort_key, payload);
}
while (bc_sorter_next(cx, s, &p)) {     /* the sort's produce */
  /* limit counter; emit */
}
```

**Why produce/consume.** The plan language has no structs, arrays or
pointers, and a `while` condition is exactly one of the API's iteration
calls. Volcano iterators would need iterator objects, and vectorized
execution batches of rows; neither can be written in the subset without
widening it. Produce/consume generates what the subset allows: nested
loops over API cursors, composed per operator. Its costs: two codegen
methods per operator; plan text, and TinyCC's compile time, grow with the
query, which is fine at OLTP sizes; and a choice point prints its consumer
once per branch. The generated C stays readable, and it is `EXPLAIN`'s
output.

**How each construct maps to the plan API.** Every pattern uses calls
`bc_plan.h` declares.

| Construct | Physical operator | Plan text |
|---|---|---|
| A whole primary key by equality | `PointGet` | `bc_key_params` (consecutive parameters) or `bc_key_begin` / `bc_key_*` / `bc_key_end`; `bc_get` |
| An equality prefix | `Scan`, its `prefix` | `bc_scan_open(lo = hi = prefix, BC_SCAN_PREFIX)` |
| A prefix and a range | `Scan`, its `rest` a `Range` | bounds from `bc_key_*`; an exclusive `lo` or an inclusive `hi` through `bc_key_successor` (`bc_plan.h`, *bounds*); with no lower bound on a nullable `ASC` part, `lo` past the NULL part |
| A full scan | `Scan`, its `rest` a `Range` of two open bounds | `bc_scan_open(bc_empty, bc_empty)` |
| `DESC` order | `Scan::reverse` | `BC_SCAN_REVERSE` |
| A nullable ordered part, its NULLs placed as PostgreSQL places them | `NullSplitScan` | two `bc_scan_open`s. Present values: `lo = bc_key_successor(prefix + NULL)`, `hi = bc_key_successor(prefix)`, no `BC_SCAN_PREFIX`. NULL part: `bc_scan_open(prefix + NULL, prefix + NULL, BC_SCAN_PREFIX)`, `prefix + NULL` the prefix's key with `bc_key_null` appended. `ASC`: present values forward, then the NULL part; `DESC`: the NULL part reversed, then the present values reversed. One loop body, one `LIMIT` counter |
| A covering read | `Scan::covering` | `bc_key_part_*` on `bc_scan_key`; otherwise `bc_scan_row` |
| A residual filter | `Filter` | `bc_col_*` on the row, compared in an `if` that `continue`s; a NULL operand rejects the row |
| `+` / `-` | an `Add` or `Sub` expression | `bc_add` / `bc_sub`; compared, computed once before anything is read and range-checked (below) |
| `SET col = col + $1` | `Update::set` | `bc_row_from`, `bc_row_set_*` with the sum, `bc_update`; on a BIGINT read, the sum by `bc_add_bigint` / `bc_sub_bigint`, which raise "bigint out of range" |
| UPDATE or DELETE of many rows | `Update`, `Delete` over a `Scan` | the scan, with `bc_update` / `bc_delete` per row; `bc_emit_count` with the rows written |
| `ORDER BY` an access path gives | none | the search picks a path in that order |
| Any other `ORDER BY` | `Sort` | `bc_sorter_*` (*Sorts*) |
| `LIMIT` | `Limit` | an `int64_t` counter in the loop's condition, so the cursor never steps past the limit. Under `OFFSET o`, `LIMIT l` is `Limit` n = o + l (every row without a `LIMIT`) with offset o: what is below sees n, and the loop passes on a row only once the counter reaches o. A one-row aggregate under an offset emits nothing; a plan with an offset is never resumed, which would skip its rows again |
| `COUNT(*)`, `COUNT(col NOT NULL)`, no residual | `CountRange` | `bc_count_range` over the access path's range |
| `COUNT`, `SUM` otherwise | `Aggregate` | an accumulator local, `bc_add`; a "seen" `bool` for SUM's NULL. Over at most one row no accumulator: its input's misses are the condition its row is emitted under |
| `COUNT(DISTINCT x)`, one row | `Aggregate` | `bc_agg_group` keyed by the column (`bc_col_key`), or by an expression's value (a sort key of one part), then a count of `bc_agg_next` |
| `COUNT(*)`, `MIN`, `MAX` from the keys | `KeyAggregates` | `bc_count_range`, and one step per `MIN` or `MAX` (*Aggregates*) |
| `MIN`, `MAX`, `AVG`, several aggregates, `GROUP BY` | `GroupAggregate` | a structure (`bc_agg_*`) or a stream (locals) (*Aggregates*) |
| A join by key | `IndexJoin` | the inner key built from the outer row: `bc_key_*` of `bc_col_*`; nested in the outer loop |
| A join read once, or once per outer row | `NestedLoop` | the inner scan nested in the outer loop, opened once when the outer side is at most one row |
| A hash join | `HashJoin` | `bc_hash_*` (*Hash joins*) |
| `FOR UPDATE` | the access path's `for_update`, from the `Get`'s | `bc_guard_row` on each returned row: `bc_guard_unchanged` on its primary key |
| Targets | `Emit`, `GroupEmit`, or the aggregate's row | `bc_emit_col`, `bc_emit_key_part`; a constant's parameter, `bc_emit_<type>` of `bc_param_<type>` or `bc_emit_null`; for an aggregate, `bc_emit_i64` (every aggregate is held as an `int64_t`), and `bc_emit_null` for NULL |

A NULL that a key needs means no row can match, since `=` and the range
operators reject NULL: a parameter ends the plan before any read
(`null_checks`); an outer row's column in a join's inner key skips that
outer row.

**The range check on computed values.** `ol_o_id >= $3 - 20` computes an
`integer` that never reaches a row builder, and PostgreSQL raises 22003 when
such an operation leaves its type. `bc_add` / `bc_sub` check only `int64_t`,
and the row builder checks only what it stores, so the plan calls
`bc_check_int` with the value and the SQL type the compiler resolved, which
sets `BC_C_RANGE` when the value is outside it. Which type an operation is
in is the compiler's decision, so it shows in the plan text as one call;
the type's bounds are the runtime's, with the row builder's.
- Assignments need no call: the row builder checks the stored value
  (`CONTRACT.md`, values outside their declared type).
- `SET col = col ± $n` on a BIGINT: the sum itself can leave `int64_t`, so
  the plan adds with `bc_add_bigint` / `bc_sub_bigint`, which raise
  "bigint out of range". The type is the column read's, which the binder
  gives the `Add` or `Sub`, as PostgreSQL's operator takes its result type
  from its operands. The binder takes a BIGINT and a `DECIMAL` of scale 0
  as one type: a `DECIMAL(p, 0)` read cannot leave `int64_t`, its operand
  held to 18 digits, so its overflow is the assigned column's ("numeric
  field overflow") (`test_column_plus_parameter_across_bigint_and_scale_0_decimal`).
- `$n ± k` in a `WHERE`: `$n` is checked as an `INTEGER` before the plan
  runs, so `bc_add` cannot overflow `int64_t`
  (`test_a_computed_bound_past_integer_is_22003_before_the_plan_runs`).

### Sorts

A plan whose rows are not in the `ORDER BY`'s order is wrapped in a `Sort`
over `bc_sorter_*`, and compared with the plans in the order.
- The sort key is built with `bc_sort_key_*` per part, in its direction and
  NULL placement (`plan_api_design.md`, *Sort keys*). A part read from a
  covering scan's entry is `bc_sort_key_<type>` of `bc_key_part_<type>`,
  `bc_sort_key_null` where the entry's part is NULL; never a `DOUBLE`,
  which the key does not hold exactly.
- An expression key (`physical::SortPart` holds a column or an
  `ExprTarget`) is evaluated over the rows in hand as each row is added, as
  an expression result column is (*Expressions over columns*), into
  `bc_sort_key_<type>` of its value, or `bc_sort_key_null`; an error it
  raises (22003, 22012) fails the statement. Its columns are read below the
  sort, from rows or a covering scan's entry, like a column key's. No access
  path gives an expression's order, nor the order of the keys after one, so
  such an `ORDER BY` is always sorted, and a hash join never sorts its probe
  side for it. A `GROUP BY`'s sort of groups keys on columns alone.
- `ORDER BY … LIMIT n` opens the sorter with `keep = n` (`OFFSET`'s rows
  included), and its loop keeps the `LIMIT`'s counter. `LIMIT 0` needs no order and sorts nothing.
- A sorter holds one view per row, so there is a sorter per loop of the
  plan whose row is read above the sort, by the result or by a lookup by key
  repeated there (its key, or a left outer one's match, *Outer joins*), each holding that loop's table's row, all fed the same
  sort key, built once per row. A sorter is stable and a top-n sorter keeps
  the earliest of equal keys, so sorters fed the same keys in the same order
  hold the rows of the same pairs, in the same order, and under `LIMIT n`
  all keep n. The sorter loop steps the first with `bc_sorter_next` and
  reads each other at the same place with `bc_sorter_nth`. A hash join's
  loops are its probe side's and the one over the rows it holds.
- A loop a sorter holds reads rows, never a covering scan's entries. A loop
  whose row nothing above the sort reads has no sorter: it is read only
  below it, and its access may cover. Where no loop's row is read above
  it, one sorter holds the keys alone, its payload `bc_empty`.
- Rows of tables read once before the first loop stay in hand. Tables
  looked up by key after the first loop are looked up again above the sort,
  from the row held: the same key on the same snapshot, so the same row,
  its filters held already. The null row a left join puts in place of its
  loop's row counts as that loop's: a table looked up after it is not one
  read before the first loop.

```c
/* SELECT t.id, p.a … ORDER BY p.v: both loops' rows read above the sort */
bc_sorter s0 = bc_sorter_open(cx, 0);
bc_sorter s1 = bc_sorter_open(cx, 0);
/* the outer loop, then the inner one */
    bc_sort_key sk = bc_sort_key_begin(cx);
    bc_sort_key_col(cx, sk, row1, COL_4_2, BC_SORT_ASC, BC_SORT_NULLS_LAST);
    bc_view skv = bc_sort_key_end(cx, sk);
    bc_sorter_add(cx, s0, skv, row);
    bc_sorter_add(cx, s1, skv, row1);
bc_view p0 = bc_empty(cx);
int64_t r1 = 0;
while (bc_sorter_next(cx, s0, &p0)) {
  bc_view p1 = bc_sorter_nth(cx, s1, r1);
  ++r1;
  /* lookups by key again; emit */
}
```

### Hash joins

**Where.** A candidate where the table a plan adds is joined to it by an
equality between the sides, no key reaches it from the other rows, and the
outer side is not at most one row. The inner side is one table's access
path from parameters alone, read once: the tree stays left-deep. The
join's equalities key the hash table; its other conjuncts, which the binder
does not take yet, would filter the pairs. The nested loop reading the
table once per outer row is a candidate beside it, and the costs pick.

**The build side.** Either side is costed as the one the hash table holds:
the inner table, or the outer one when the plan so far is that table's
access alone. A row held costs more than a row probed, so the cheaper plan
builds on the smaller side by the cost model's estimate. Where an `ORDER
BY` of one side's columns sorts that side before it probes, the other side
is built, larger or not. The plan text names the side: `bc_hash h0 =
bc_hash_open(cx);  // built on TBL_1's rows`.

**The key.** Each row's key is a sort key of its join columns' values in
order, each `bc_sort_key_<type>` of the value read, ascending. A join
compares columns of one type (the binder), so equal SQL values are equal
physical values, and a part of one physical type gives equal values equal
bytes, read from a row or from a covering scan's entry. A row with a NULL
in any join column is neither put nor probed, since `=` never holds for
NULL; a probe side sorted before it probes drops it before the sorter, so
it is neither copied nor charged. An equality of DOUBLE PRECISION or REAL
columns is no hash key: float8's `=` holds `-0.0` equal to `0.0` and every
NaN equal, which bytes don't. It filters the pairs, as any other conjunct
does, and a join with no other equality is no hash join.

**Codegen.** The build side's loop, in a block of its own, builds each
row's key and puts the row. Then the probe side's loop builds its key,
finds, and loops over the rows held under it, the held one bound as
`b<i>`. A `LIMIT`'s counter is the probe loop's and the hash loop's, never
the build's.

```c
bc_hash h0 = bc_hash_open(cx);  // built on TBL_1's rows
{
  /* the build side's loop */
    if (bc_col_null(cx, row, COL_1_2)) continue;
    bc_sort_key hk0 = bc_sort_key_begin(cx);
    bc_sort_key_i64(cx, hk0, bc_col_i64(cx, row, COL_1_2), BC_SORT_ASC, BC_SORT_NULLS_FIRST);
    bc_hash_put(cx, h0, bc_sort_key_end(cx, hk0), row);
}
/* the probe side's loop */
  bc_sort_key hk0 = bc_sort_key_begin(cx);
  bc_sort_key_i64(cx, hk0, bc_col_i64(cx, row, COL_4_3), BC_SORT_ASC, BC_SORT_NULLS_FIRST);
  bc_hash_iter q0 = bc_hash_find(cx, h0, bc_sort_key_end(cx, hk0));
  bc_view b0 = bc_empty(cx);
  while (bc_hash_next(cx, q0, &b0)) {
    /* the consumer */
  }
```

**Order.** A hash join's rows come in its probe side's order, each probe
row's pairs in the order their rows were put, so it gives the `ORDER BY`
where its probe side's access does. Otherwise, where every `ORDER BY`
column but those the `WHERE` makes constant is the probe side's table's,
the probe side can be sorted before it probes, every row kept (the join may
drop any of them), the `LIMIT` counted above. That is decided before any
loop is made to read rows: the probe side's sorter holds its row, so its
loop reads rows, and nothing else does for it. Any plan can instead be
sorted above the join (*Sorts*).

### Joins of several tables

**The tree.** A `FROM` of tables is a left-deep tree of `Join`s, one per
item after the first: `a JOIN b … JOIN c …`, a comma list, or both, an
inner join in parentheses flattened into the list by the parser. The binder
checks each `ON` against the items of its own join, up to its own (a later
table is 42P01, one before a join in parentheses or after a comma 42P01 or
42703, as PostgreSQL). Such an `ON` reads none of the items before its
join, so the chain's left side under it pairs its rows with every row
before, as PostgreSQL's tree does, a `LEFT JOIN` after a comma included. An inner join's `ON` goes with the `WHERE`'s conjuncts and
pushdown moves it to the lowest `Join` that has its tables; an outer join's
stays its own. The front end takes at most 32 tables (`kMaxFrom`), the
width of the search's bit masks; a 33rd is refused, 0A000 `joins of more
than 32 tables are not supported` (PostgreSQL has no cap:
`frontend_design.md`, *Known differences*).

**How many orders are tried.** Up to 12 tables (`kExhaustiveJoin`) the
search is a pass over the subsets of them, each extended by each table
left: 4,095 sets at 12, every left-deep order costed. Past 12, the tables
join in `FROM` order: each next table joined to the plan of those before
it (a derived relation first), its access path and join method (a probe
by key, a scan read once or per outer row, a hash join) still chosen by
cost at each step, and the plans still kept per row count, order and
grouping. A join with an outer join is in `FROM` order at any size, as
above. The cut is at 12 because the pass grows as 2^n: planning a
statement (`generate_plan`, the search and the printing of its source,
release build, a 2.1 GHz Xeon, every table costed at 1,000 rows) took

| Tables | Chain (`jN.k = jN-1.v`) | Star (each keyed by `j0.v`) | Every pair joined (`ji.v = jj.v`) |
|---|---|---|---|
| 8 | 2.0 ms | 1.6 ms | 5.5 ms |
| 10 | 12 ms | 11 ms | 36 ms |
| 11 | 29 ms | 26 ms | 91 ms |
| 12 | 54 ms | 48 ms | 233 ms |
| 13, `FROM` order | 0.4 ms | 0.3 ms | 1.4 ms |
| 32, `FROM` order | 1.0 ms | 0.9 ms | 8.9 ms |

Each table past 11 doubles to triples it, so 13 tables tried every way
would take most of a second and 16 tens of seconds, against a statement
whose first run compiles its plan with TinyCC in milliseconds. In `FROM`
order the pass is linear in the tables, so the order written is the
order joined: a table whose key the tables before it reach is looked up.
A table no `WHERE` or `ON` joins to a table written before it is crossed
with all of them, so the rows before the join that filters them are the
product of those tables' row counts. A star of 13 tables of 4 rows each,
the centre `c0` written last (`FROM c1, …, c12, c0 WHERE c1.id = c0.id AND
… AND c12.id = c0.id`), crosses 4^12 rows: 29 s, and 101 s at 14 tables,
where PostgreSQL answers at once; the same star with `c0` written first
takes under 0.1 s. That is the price of the cap: past 12, write the tables
in an order each is joined to one before it. PostgreSQL bounds its search too: from 12
tables (`geqo_threshold`) it searches orders genetically; the layer takes
the order written instead, which is predictable and which the author
controls.

**A table read twice.** `ColumnRef::table` names a table by id, and the plan
reads by it, so two uses of a table need two ids. The binder gives each use
named by an alias, and each repeat, an *instance*: a copy of the `Table`
under the name the query gives it, with an id at or above
`Table::kInstanceBase` and `Table::source`, the id of the table whose rows it
reads. The bound statement owns the instances (`bound::Bound::instances`).
The logical and physical plans see two tables; the plan text names each
instance's constants by its own id, whose values are the one table's
(`TBL_1073741825 = 1`), so codegen has nothing to know. What the rest of
the system reads by the table's id reads `storage_id()`: the constants
(`Catalog::constants`), the table's row counts, the table a failed range
check names, and the objects and columns a plan declares to the runtime
(`Writer::storage`), so a plan that reads a table twice is refused and
recompiled when the table's ids change, as one that reads it once. An index
and the parts of its key are named by the index, so two instances share
those constants. A parser keeps an alias only where a table is named twice;
elsewhere it rewrites the alias to the table (*the dialect*,
`frontend_design.md`). Two views of one table, merged into the query under
one name, are refused.

**Outer joins in a chain.** A query with an outer join is planned in `FROM`
order, each table joined to those before it, since a join's right side
cannot move before its left. `Rel::outer` marks the right side of a left
outer join; each outer table is read under the rows before it by a lookup
on its key or a scan (*Outer joins*), and each inner join after it the usual
ways, but never hashed. A column of a table an outer join may NULL-extend is
NULL-able in the `ON` of every later join and everywhere above (the binder
marks it; a key a later join builds from it keeps the mark, so a row of
NULLs is a miss and never a key of whatever the column's bytes hold). So an
inner join after an outer one drops the rows it NULL-extended where its `ON`
reads them, and one before it does not. `RIGHT JOIN` is a left join of its
sides swapped: as the first join, of its two tables; after it, of its table
and a group, the items of its own join before it (*Outer joins*). Its table
comes first in the plan's order, then the group, so the chain stays
left-deep. `USING` and `NATURAL` at any join are its
equalities, bound by the binder to the left side's merged column and the
right table's: the planner sees an inner join's as `WHERE` conjuncts and an
outer join's as its `ON`, like any.

**A comparison, and a predicate over both sides.** Any comparison of a
column of each table joins them, as `=` does: `use_of` takes it, and where
no equality keys the inner table, the comparison filters the pairs of a
nested loop. A predicate over two tables' columns (`NOT (a.x = b.y)`, `OR`,
`IS NULL` among comparisons) is a `Cross`: a filter of the pairs, run by the
step that reads the last of its tables, or an outer join's `ON`, by that
join's own step, as a match. `physical::check` takes such a predicate only over rows in hand
(the loops' tables and the outer side's), so a plan that evaluated it early
would not be printed.

**What bounds each form.** Memory: a nested loop, an index join and an
outer join hold the rows of one step per loop and nothing per row of
either side (*Memory*), so a self-join, a chain and a join on a comparison
run in a small budget whatever the tables hold
(`embedded API: a join over many outer rows runs in a small memory
budget`, and `… a self-join, a chain of joins and a join on a comparison run
in a small memory budget`). A hash join holds its build side
in the budget as before, and a plan holds at most one (`check`: `a plan with
more than one hash join`): the choice by the budget (*Memory*) counts one
build side and falls back to a plan with none, so a second hash table would
be bounded by the budget alone (#696). The other joins of such a plan are
nested loops. Time: a join no key reaches, a comparison among them, reads the
inner table once per outer row, so its reads are the product of the sides,
as a cross join's always were; the work budget (`max_reads`, off by
default) is what bounds it. The statement's result is buffered, and its
bytes count against the memory budget, so a join that returns a product
fails with 54000 where PostgreSQL streams it.

### Outer joins

A left outer join (`RIGHT JOIN` is one of its sides swapped, by the binder)
is planned in one order: its left tables first, by any access path, and its
right table under them, by a lookup on its key or a scan, read once per left
row; in a chain, each right table under the rows before it (*Joins of
several tables*). It is never hashed, as a build of the right side would
lose the left rows it matches nothing of. Under each left row the plan sets a matched
flag; after the right side's loop, a row nothing matched is joined to
`bc_null_row`'s row of NULLs, every column of the right table NULL, and the
plan goes on with it as with any other.

**A group as the right side.** A `RIGHT JOIN` after the first join keeps
its table's rows against the join before it, from the first item of its own
join (after a comma, the comma's items are joined to its rows by no `ON`,
since its `ON` reads none of them). The binder (`join_steps`) puts its table
first and those items after it as one right side, a group: a left-deep tree
of their inner joins under a `Filter` of their own `ON`s, which stay inside
the group, since they decide which rows it has and the `RIGHT JOIN`'s `ON`
which of them match. The search marks every rel of the group outer
(`Rel::group`, its first rel) and reads each by its own scan, never by a
lookup on its key (a point lookup becomes the scan of its key's prefix) nor
hashed: the plan is a left outer `NestedLoop` whose inner side is the
group's scans, inner nested loops of each other. The matched flag is set
at the group's innermost loop, so a row of the table nothing matched is
joined to a row of NULLs of each table of the group. A conjunct of the
`RIGHT JOIN`'s `ON` filters the step of the group that reads the last of
its tables; the group's parameters are its guard. Never probed nor
hashed, a group costs O(|kept| × |g1| × |g2| …) rows read: each of its
tables but a point lookup is scanned in full under each row of the kept
table and of every group table before it, where the same joins written as
a `LEFT JOIN` chain probe by key. Probing a group's tables is #837. A group that holds an
outer join is not supported yet (42601), so neither is a second `RIGHT
JOIN` over a join that has one.

The join's predicate is the right side's key and filters; a conjunct on
the left side alone is a filter of the right side's rows too, which reads
the left row. The `WHERE` conjuncts on the right side's columns filter the
joined rows, before any sort, so `LIMIT` counts the rows they keep. Above
the join every column of the right table is nullable, its declaration
aside: the binder marks it, and the plan tests the NULL. A conjunct of the
`ON` that reads both sides and is no comparison with a key is the pair's
match, tested after the row is read.

The right side's `ON` equalities make none of its columns constant, as a
`WHERE` equality would: a row the join NULL-extends holds NULL there. So an
`ORDER BY` or `GROUP BY` on such a column keeps it, a sort key or a group
key (#838). In a sorted plan the right side looked up by key after the first
loop is looked up again above the sort (*Sorts*), its match tested there
too: a sorter holds every loop whose columns that match reads.

A NULL parameter of the right side's key matches no row: it is that side's
guard, which skips its loop and leaves the left row NULL-extended, where an
inner join's plan would end with no rows. Probed by key, the right side is
looked up only when no part is NULL and the key fits: a NULL, or a left
value too long for any key, is a miss, and the left row goes on.

### FULL JOIN

`a FULL JOIN b ON p` as the whole `FROM` is bound (`Binder::full_join`) as
a `UNION ALL` of two arms, each a `SELECT` of the statement's select list
and `WHERE`:

- the left arm, `a LEFT JOIN b ON p`: every pair `p` makes and every row
  of `a` it makes none for, `b` NULL-extended;
- the right arm, an anti-join, `a RIGHT JOIN b ON p` under `a`'s primary key
  `IS NULL`: the rows of `b` it pairs with no row of `a`, `a` NULL-extended.
  The probe is the `ON` alone. A row's primary key is never NULL (a table
  declared without one has its hidden row id), so the conjunct holds of
  the NULL-extended rows and of no pair.

Each arm is an outer join planned as *Outer joins* says, so each side is
read once by its arm's outer loop and probed by the other's. The `WHERE`
sits above each arm's join with the anti-join's conjunct, so it filters
the rows after NULL-extension: pushdown moves a conjunct on the preserved
side below the join, as it does for any outer join, which keeps the same
rows. A `USING` column is the left table's in the left arm and the right
table's in the right, the side that has a row, which is PostgreSQL's
`COALESCE`; the arms' types resolve as a set operation's.

The rest is a set operation's (*Set operations*): the arms stream, `LIMIT`
is the set operation's, and an `ORDER BY` key the select list has orders
by that column. Any other key is a hidden column (`logical::SetOp::hidden`):
appended to both arms' select lists, held in the sorter's payload like the
others and never emitted, so the plan's result columns are the statement's.
Rows come left arm first, without an order of their own.

The `ON` is checked as PostgreSQL plans a full join, by a merge or hash join
only: one of its conjuncts that reads columns is an equality of an expression of each
side, or none reads a column (`ON TRUE`); else 0A000. Each `NOT` is pushed
down first, as PostgreSQL's `negate_clause` does: `NOT (a <> b)` is `a = b`,
and `NOT (x OR y)` is `NOT x AND NOT y`. A bare `$n` `ORDER BY` key orders
nothing; it stays an `ORDER BY` item of both arms, where it is bound as a
plain query binds one, so the statement declares the parameter. Not in this cut
(42601): a `FULL JOIN` in a chain, in parentheses or after a comma (#712),
which needs a set operation as a join's side; an aggregate, `GROUP BY` or
`DISTINCT` over it, which the set operation's sink does not feed; an
`OFFSET`, which a set operation does not count; `INSERT … SELECT` of it,
one as an arm of a set operation, and a grouped view as either side.
`FOR UPDATE` is 0A000, as in PostgreSQL.

### Subqueries

An uncorrelated subquery is a statement of its own, run once before the
statement's plan, on its snapshot and in its transaction: the binder binds
its `SELECT` as any, and lists it beside the logical plan
(`logical::Subquery`) with what its rows are folded into, in hidden
parameters after the constants', NULL until it runs:

| Kind | From | Its parameters |
|---|---|---|
| Value | `col op (SELECT …)`, `(SELECT …)` in a select list | its row's value; NULL for none, 21000 for a second |
| Exists | `EXISTS` | a BOOLEAN, whether it gave a row; it reads one at most, under a `LIMIT 1` |
| Bounds | `op ANY` and `op ALL` of other than `=` and `<>` `ALL` | its largest and smallest non-NULL values; then NULL if a row was NULL, else FALSE; then whether it gave a row |
| Set | `IN`, `= ANY`, `<> ALL` | the two flags; its non-NULL values are a set the runtime holds |

A Value is a parameter to the plan as a caller's is: it keys a lookup or
bounds a range, and the plan ends when it is NULL. The others are a
predicate the binder writes over two leaves: `Truth`, a BOOLEAN parameter,
NULL as unknown; and `InSet`, whether a column's value is in a Set's set.
`x op ANY S` is `(core OR f1) AND f2`, `core` being `x < max` (`<`, `<=`),
`x > min` (`>`, `>=`), `x < max OR x > min` (`<>`) or `x InSet S` (`=`), `f1`
the NULL flag and `f2` whether S gave a row: true where a value makes `x op`
it true, NULL where none does and a row was NULL or x is, false otherwise
and over no rows. `x op ALL S` is `NOT (x op' ANY S)`, `op'` the negation
of `op`. So each outer row costs one comparison or one set lookup, whatever
the subquery's size. Its value is compared as a parameter, of a type the
column compares with: integers of any width with integers, a key encoding
each as 64 bits (an out-of-range value matches nothing and bounds a range
where it falls), a DECIMAL of the column's scale, strings with strings.

Each subquery is searched alone, its cheapest plan kept for every plan of
the statement (`physical::Sub`), and printed as a function of its own,
`sub<i>`, so a miss in it returns from it. The statement's plan calls each
first, between `bc_sub_begin` and `bc_sub_end`, which fold what it emits
into its parameters and set (`plan_api_design.md`, *Subqueries*); then its
computed values, NULL checks and pipeline run as without one.

A correlated subquery (`frontend_design.md`, *Correlated subqueries*, the
slice built) is listed the same way, with its arguments
(`logical::Subquery::args`): each column of the outer query's one table it
reads becomes a hidden parameter of its own, NULL in the constants, which
the subquery compares with its column as it would a caller's `$n`. So
`b = a` keys the subquery's scan or lookup of `b`, and a NULL `a` ends its
run before it reads, with what its sink gives for no rows (`COUNT` 0). It
is searched alone as any subquery is. Its predicate in the outer `WHERE`
is the same `Truth` or `InSet` wrap, never a comparison of its own, so its
parameters are never a key bound or a NULL check of the outer plan, which
runs before the arguments are set: they are a filter of the outer row.

The run is not printed first. The outer `Filter` prints its conjuncts in
written order (*Expression filters (stage P)*), and for one that tests a
correlated subquery, the run for the row in hand just before its test:
each argument set from the row's column (`bc_sub_arg_*`,
`bc_sub_arg_null` for a NULL), then `bc_sub_begin`, `sub<i>` and
`bc_sub_end`, as above. A row the earlier conjuncts reject runs nothing,
and a conjunct written after it is not tried on a row it rejects. Over a one-row aggregate's single row, whose misses join a
condition instead of ending the plan, the run is in an `if` of that
condition, so it runs only for a row that is there and has passed. The plan
API releases what each run sorted, hashed or grouped at its `bc_sub_end`,
so one run per outer row holds one run's worth, and reads the statement's
snapshot, never the rows a write has written so far. A set operation's arms
are printed apart from the statement's subqueries, so the binder refuses a
correlated subquery in one.

Not planned yet: a correlated subquery but that slice (#836), so no
decorrelation into a semi-join or anti-join; one inside another, one in `FROM`
(a derived table, but the grouped view of *Derived relations*), and `IN
(SELECT …)` as a semi-join that probes the outer table's key per value,
which #659 tracks.

### Derived relations

A query that aggregates over a grouped view reads the view's groups as
rows of a relation of its own (`frontend_design.md`, *Views*): `SELECT
SUM(c) FROM v`, `v` being `SELECT a, MIN(b) AS c FROM t GROUP BY a`. The
binder gives it a table with no storage (`Table::derived`, an id from
`kDerivedBase`), whose columns are the view query's outputs, and the
logical plan reads it by `Derived(plan, table)`, a leaf whose `plan` is the
view query's own, an `Aggregate` under any `HAVING`. To the plan around it
the relation is a table: its `WHERE` is a `Filter` over the leaf, and its
`GROUP BY`, aggregates and `HAVING` are an `Aggregate` above.

- **Rewrites.** The view's query is rewritten alone, first; the leaf is
  then a table to pushdown and pruning. An `Empty` the outer query folds to
  names the tables the view's query reads, so the plan still depends on
  them.
- **The search.** An aggregated query over a derived relation takes the
  grouped route (`group_select`), even for one `COUNT` or integer `SUM`. The
  view's query is searched alone, by a search of its own over the same
  catalog, counts, budget and `all` (`derived_rows`), through its
  `group_select` too, so a view with no `GROUP BY` also gives its row by a
  `GroupEmit` (never by one aggregate row or the keys' answer). Each plan of
  it, every one when the search returns them all, becomes a
  `physical::Derived` under the query's `WHERE`; above it the outer groups
  are in a structure, or, with no `GROUP BY`, one group streamed, never a
  stream by key: the relation's rows come in no order to group by. An
  `ORDER BY` sorts the groups. The view's constants join the statement's,
  and its NULL-checked parameters and `$n ± k` are the statement's: with a
  `GROUP BY`, a NULL that matches no row gives no group, so no row of the
  relation, which is what the statement gives when it ends before reading.
  A view of one group of every row gives that group over no rows too, so
  its plans that may end before reading (a point lookup, or a parameter
  checked for NULL that may be NULL) are not taken, and none left is `no
  plan` (#833). A constant that is not NULL (`Bound::fixed`, which
  `search` takes as `never_null`) never ends a plan, so a filter or a
  key's range on constants is taken; a NULL constant or a subquery's value
  (NULL until the subquery runs) may. The
  outer `WHERE` compares the relation's columns with parameters, constants
  or each other, or is a predicate; `$n ± k` there is refused.
- **A join of it.** A grouped view joined with a table is a relation of
  the join (`Rel` is a `Get` or a `Derived`), read only as the plan's
  first loop: every candidate starts from it (`derived_rel`), by its one
  access path (`DerivedRows`, every conjunct on it a filter), and each
  table after it is looked up by key, scanned per group, or hashed, the
  hash table built on the table, never on the groups. An outer join keeps
  it on the left, in FROM order; the binder refuses it on the
  NULL-extended side, and the search refuses a second one. Its entries are
  its query's estimate of its groups (`Finished::rows`: the rows its plan
  reads, grouped by the cost model's 1/10 per key, kept by its `HAVING`).
  The statement is searched once per plan of the view's query it takes
  (`with_derived`): the cheapest, or every one when the search returns
  them all, each costed by that plan's estimate and its cost. The plans
  are built with a placeholder, a `physical::Derived` with no input, which
  then takes a copy of the query's plan, its NULL checks and `$n ± k`
  (`derived_filled`); a plan of one hash join only (`check`), so where the
  query's plan holds one the statement's plans that do are dropped.
  `ORDER BY` over the join, whose sorters would hold the view's rows, is
  `no plan` (#834); an aggregate over it the binder refuses (#835).
- **The physical plan.** `Derived(input, table, columns)`: `input` is the
  view query's plan, a `GroupEmit` whose i-th output is `columns[i]`. Its
  choice points are the plan's, counted, checked and overridden as any
  (`choices`, `override_thresholds`). `check` holds its columns to its
  outputs, each of the output's physical type, never a `NUMERIC`, and keeps
  no row of it anywhere: no one-row `Aggregate` or row `Sort` reads it, no
  structure of groups or hash table holds it, and no `IndexJoin` looks it
  up; an `Emit` and a join's outer side read its locals, a loop of
  `loops()`. A
  structure keys its groups by a column of it held as `I64` or `BOOLEAN`
  (0 or 1 in a slot), never one read from a held row; the binder refuses
  the other types (#833).
- **Codegen.** The view's plan is printed in place, in a block, and where
  its `GroupEmit` would emit a group, each output is bound to a local,
  `d<i>_v<j>` and `d<i>_n<j>` (its NULL), and the plan above runs on them
  inside `do { … } while (0)`: a filter's miss is `continue`, which leaves
  it for the next group wherever the view gives it (in its loop over its
  groups, in its input's loop, or after it). A column read, a `NULL` test,
  a sort key part, a hash or index key and an `Emit`'s column of the
  relation read the locals. The statement's `LIMIT` counts the outer
  groups or rows, never the view's: `limit_` is cleared around the view's
  plan, and the plan above runs for a group only while the `LIMIT` is not
  met, so a join's lookup by key per group, which no loop of its own
  stops, emits no row past it. Nothing is held per row of the relation; the
  outer structure of groups is charged to the budget as any.

```c
/* SELECT sum(c) FROM v */
int64_t x0_0 = 0;  /* the outer group, streamed */
bool xs0_0 = false;
{
  bc_agg a1 = bc_agg_open(cx, 2);
  /* the view's loop, folding t's rows into a1 */
  while (bc_agg_next(cx, a1, &gk1, 0)) {
    bc_group g1 = bc_agg_group(cx, a1, gk1);
    bool d0_n1 = bc_agg_null(cx, g1, 1);
    int64_t d0_v1 = INT64_C(0);
    if (!d0_n1) d0_v1 = bc_agg_i64(cx, g1, 1);
    do {
      if (!d0_n1) { x0_0 = bc_add(cx, x0_0, d0_v1); xs0_0 = true; }
    } while (0);
  }
}
/* the one group emitted */
```

### Set operations

`UNION`, `INTERSECT` and `EXCEPT`, each with `ALL` or `DISTINCT`, are a
`logical::SetOp` of two queries, each a `SELECT` or another set operation,
under the statement's `LIMIT`. PostgreSQL's precedence is the parser's:
`INTERSECT` is the inner node of `a UNION b INTERSECT c`. The binder binds
each arm alone, as a `SELECT` of its own, and resolves the columns the arms
give pair by pair (`frontend_design.md`, *Set operations*); the rewrites
treat each arm as a statement. The search plans each arm alone and keeps its
cheapest plan, as it does a subquery's (`physical::SetPlan`: a tree whose
leaves are arm plans whose root is an `Emit`); an arm that is not a plain
`SELECT` (a group, an aggregate, `DISTINCT`) is refused by the binder. An
arm's uncorrelated subqueries are the statement's: they run once before
the arms, and an arm's `IN (SELECT …)` tests the statement's set by its
index, which the plan checker reads from the statement's plan, not the arm's.

Codegen prints one function. Each arm is a block of it, its pipeline as
alone with every result row going to a sink instead of `bc_emit_*`, and
what the sink does is the operation's part. Nothing is collected: a row is
returned while it is in hand, so the plan holds only what telling duplicates
apart needs. A row's key is a sort key of its columns, each ascending, NULL
last (`bc_sort_key_*`), so two rows are alike where each column is equal and
NULL equals NULL, and the key goes to a `bc_agg` as its group key:

| Operation | Streams | Holds |
|---|---|---|
| `UNION ALL` | both arms, left first, to the parent | nothing |
| `UNION [DISTINCT]` | both arms through one aggregate: a row is returned the first time its group is seen. A `UNION`, `ALL` or not, that is an arm of it needs none of its own, as in PostgreSQL | the keys of the rows returned |
| `EXCEPT [DISTINCT]` | the right arm into the aggregate, then the left: returned if its group holds no right row, once | the keys of the right rows, then of the left |
| `EXCEPT ALL` | the same: slot 0 counts the right rows, slot 1 the left rows they cancelled; a left row cancels one while slot 1 < slot 0, else it is returned | as above |
| `INTERSECT [DISTINCT]` | the left arm into the aggregate, then the right: returned if its group holds a left row, once | the keys of the left rows, then of the right |
| `INTERSECT ALL` | the same: a right row is returned while the left rows of its key are not used up | as above |

So `ALL` returns `max(l − r, 0)` copies for `EXCEPT` and `min(l, r)` for
`INTERSECT`, as PostgreSQL does, and a set operation of several arms nests
these: the rows of an inner node are the stream its parent's sink reads,
converted to the parent's column types (an integer meeting a `DOUBLE
PRECISION` is read as one: `bc_i64_to_f64`). The sort key makes `-0.0`
equal to `0.0` and NaN equal to NaN, as PostgreSQL's set operations compare.

**Memory.** The structures are charged to the statement's budget like any
group (*Memory*). What bounds them is the arm held: for `UNION` the distinct
rows returned, for `EXCEPT` and `INTERSECT` the held side's distinct rows
and then the other's, since a probe adds its row's group too. It is
unbounded in the tables' size, like `GROUP BY` of a high-cardinality
column, and past the budget the statement fails with 54000, never spilling.
Which side is held is the plan's fixed choice (the right of `EXCEPT`, the
left of `INTERSECT`); no row count decides it. Choosing the smaller side
needs `bc_count_range` per arm, which is a choice point (*Choosing at run
time*) the first slice does not build (#682).

**`ORDER BY`.** The `ORDER BY` of the combined rows names the operation's
columns, by the first arm's names or by position (`frontend_design.md`),
so its keys are known when the plan is printed: `logical::SetOp::order`,
the root's alone, becomes `physical::Plan::set_order`. The plan holds the
rows in one `bc_sorter`. Every row the arms give, as it is in hand, is
added with two sort keys: the sorter's key, of the `ORDER BY` columns in
their directions and NULL placements (NULLS LAST for `ASC` and FIRST for
`DESC` unless the statement says), and the payload, a sort key of all the
columns, each ascending. After the arms a loop over the sorter reads each
payload back part by part with `bc_sort_key_part_*` (`plan_api_design.md`)
and emits the row, less a `FULL JOIN`'s hidden `ORDER BY` columns
(*FULL JOIN*). The payload is a second key rather than the sorter's key
because the sorter's key has the `ORDER BY`'s directions, which the
decoders do not read. A `DOUBLE` column is two parts in the payload, the
value and a flag for a negative zero, since the key holds `-0.0` as `0.0`;
a NaN comes back as the one NaN, as PostgreSQL has one. The arms are all read
whole (no arm stops at a `LIMIT`, since a later row may sort first).
`DISTINCT` and `ALL` arms feed the sorter the same rows they would
return: the sink above still tells duplicates apart.

*Memory:* the sorter's entries are charged to the statement's budget like any
sort's (*Sorts*, *Memory*): without a `LIMIT` it holds every row of the
combined arms, one key and one payload each, plus what an operation that
tells duplicates apart already holds, and past the budget the statement
fails with 54000, never spilling. With a `LIMIT n` it is a top-n sorter
(`bc_sorter_open(cx, n)`), which holds at most the first n rows in order and
copies none that sorts after them, so the rows held are bounded by n, not
by the tables.

**`LIMIT`.** Without an `ORDER BY`, a `LIMIT` over the combined rows is a counter in the plan,
`setcount`: the sink of the stream that reaches the statement returns a row
only while `setcount < n`, and every loop of those arms also stops at it,
so `... UNION ALL ... LIMIT 1` reads one row. The arm whose rows only fill a
structure is read whole. With an `ORDER BY` it is the sorter's `keep`, above.

**A miss skips an arm, not the plan.** A point lookup that finds no row, or
a NULL parameter a key needs, ends an ordinary plan; an arm's code is
wrapped in an `if` at the place, so the rest of the arm is skipped and the
next one runs.

**Not built.** `ORDER BY` of a parenthesised set operation inside another,
and a `LIMIT` on one. An arm that groups, aggregates or is `DISTINCT` (#682);
`FOR UPDATE`; a literal of no type meeting another type; `DECIMAL` of two
scales, or with an integer; an integer with `REAL`; `DATE` with `TIMESTAMP`.

### INSERT … SELECT

`INSERT … SELECT` is a `logical::InsertFrom` over the query, a `SELECT`
whose root is a `Project` (under a `Sort` and a `Limit`): the binder bound
its select list as the values of the columns written (`frontend_design.md`,
*INSERT … SELECT*), and `columns[i]` is the column its i-th output fills.
The rewrites treat the query as a `SELECT`; pruning keeps what its
`Project` reads. The search plans the query as it plans a `SELECT`, every
alternative of it, and puts a `physical::InsertFrom` over each plan's
`Emit`. A query whose plan ends in another sink (`GroupEmit`, `Aggregate`,
`CountRange`, `KeyAggregates`) or that is a set operation is refused by
the binder (#682), and an `InsertFrom` over no `Emit` is a broken plan
(`physical::check`). Each of its columns carries its declared `SqlType`
and the `SqlType` of the `Project` output that fills it, and
`physical::check` proves the pair assigns by the binder's rule, not only
by `PhysType`: the `Emit` target gives the value as its type says, and the
value is held as the column is, at its scale and of its kind or family, or
is a float or an integer into a float. A `DECIMAL` of another scale, a
`DATE` into an integer column or a `TIMESTAMP` into a `TIMESTAMPTZ` one,
each an `I64` on both sides, is a broken plan, should the binder ever let
one through.

Codegen prints the query's pipeline with the `Emit`'s rows going to a sink,
as a set operation's arm does: each row, in hand, is written in a block of
its own as `INSERT … VALUES` writes one (`bc_row_begin`, a column set per
output, the `CHECK`s, `bc_insert`, `RETURNING` over the row written), then
counted in `inserted`, a counter of its own beside a `LIMIT`'s `n`. A NULL
output is set with `bc_row_set_null`, so a column with a default is
written NULL, as PostgreSQL writes it; an integer output into a `DOUBLE`
or `REAL` column is converted with `bc_i64_to_f64`, the one conversion
the plan makes. A miss in a single-row query skips the rest in an `if`, as
in an arm. The count is emitted after the query: 0 for an empty query, a
`LIMIT 0` (which prints no pipeline) or a NULL parameter a key needs.

The scans read the snapshot the statement began on and the writes go to
the transaction's batch, so the query never reads a row the statement
wrote: `INSERT INTO t SELECT * FROM t` doubles `t` once. A row that fails
(a key, a `CHECK`, a value out of its column's range) raises a sticky
error, so the rows after it are not written and the statement writes
nothing.

### Expressions over columns

A select-list item such as `a + b`, `a * 2 > c` or `a + a IS NULL` is a
`logical::Expr` tree in the `Project`: columns, parameters (a constant or a
subquery's value is one, hidden), `Add`, `Sub`, `Mul`, `Div`, `Compare`,
`IsNull`, `Not`, `And`, `Or`, `Case` and `Coalesce`, each typed by the binder
(`frontend_design.md`, *Expressions over columns*). It is **one evaluator**:

- **Search.** `emit_targets` makes a `physical::ExprTarget` of any output
  that is neither a column nor a parameter; the columns it reads are the
  `Project`'s needs like any other, so projection pruning, the choice of a
  covering index and the rows a sorter holds (`q.above`) include them. The
  checks are the Emit's: each column read is of a table in hand, never a
  DOUBLE from a key. Nothing else in the search sees the tree.
- **Codegen.** `Gen::eval(expr)` prints the expression for the row in hand
  and returns its NULL test and value as C. Each operator's result is a
  local (`v<i>`, with `n<i>` its NULL), so an operand prints once however
  deep the tree. Arithmetic is the plan API's helpers (`bc_add`, `bc_sub`,
  `bc_mul`, `bc_div`, `bc_add_bigint`, `bc_check_int`), called only for a
  row whose operands are not NULL, so a NULL column raises nothing. A
  `DECIMAL` is its scaled `int64_t`; an operand at a coarser scale is
  multiplied by a power of ten first (`bc_mul`), which the binder has kept
  inside 18 digits. `AND` and `OR` evaluate each operand in an `if (!settled)`
  block, so an operand an earlier one settles is not evaluated and raises
  nothing. `Emit` evaluates every expression of a row before `bc_emit_begin`,
  then emits each by its type; in a set operation's arm the value goes to
  the sink as any column does.
- **`CASE` and `COALESCE`.** `Case` holds WHEN, THEN, … and an ELSE if
  there is one; `Coalesce` its arguments. A simple `CASE` and `NULLIF` are
  built by the binder from `Compare` and `Case`, under a `Let` of the value
  they test (*Statements too deep for the stack*).
  Each is a result local (`v<i>`, `n<i>`, NULL until a branch gives a value) and each
  branch is evaluated inside an `if`, as `AND` is: a WHEN only while no
  earlier one was true, its THEN only when its WHEN is (a NULL condition is
  not true), a COALESCE argument only while the result is NULL. So an
  untaken branch raises nothing. A numeric branch is multiplied up to the
  result's scale when it is finer-bound (the binder keeps it within 18
  digits); the Emit check refuses a branch of another type than its
  result, a coarser numeric one, or a WHEN that is not BOOLEAN. Text and
  floats go through the same locals (`bc_view`, `double`).
- **What plugs in.** The string functions (#671) are more `Kind`s of the
  same tree and more cases in `eval`.
- **Cost.** A plan with no such output prints exactly what it printed
  before. An expression adds locals and a call per operator to each row it
  is evaluated for; no performance claim is made.

### Expression filters (stage P)

Status: **P1a built (written conjunct order); P1b, P2 and P3 design,
approved by the owner on 2026-11-22.** The dialect is
`frontend_design.md`, *Expressions in WHERE, ON and HAVING (stage P)*:
which forms, their types, and the order conjuncts are tried in. This
section is how the planner and codegen run them. **A conjunct whose
operands are expressions of columns, or of another type than the column
they are compared with, is a filter on each row a plan reads, never a
key's bound**, evaluated by the select list's evaluator (*Expressions
over columns*).

#### The logical plan of an expression filter

No new `Kind`. A conjunct is a BOOLEAN `logical::Expr`: a `Compare`,
`IsNull`, `Like` or `And`/`Or`/`Not` whose operands are any value
expression, or (open question 2) a BOOLEAN value standing alone. The
comment at `plan/logical.cppm:60-69` changes: `And`, `Or`, `Not`, `IsNull`
and `Like` are values over any operands in a filter as in a select list.
`Like`'s first two arguments become any text expressions. P1b adds one
field, `bool in_list` on `logical::Expr`, set only on the `Or` an `IN`
list's no-column items make (`frontend_design.md`, *Evaluation order*,
step 3): the cost reads it, and an explicit `OR` of the same shape is
costed as written.

The rewrites (`plan/rewrite.cppm`): `fold` folds constants, and
`push_down` (:347) already decides where a conjunct goes by the tables it
reads (`reads_only`, :329), whatever its form. **`reads_none` (:323)
changes:** today it requires `is_predicate`, so `WHERE $1 = $2` over a
join stays above it and the search refuses it (`no plan: a conjunct that
reads no column`, `search.cppm:990-995`), and an inner join's `ON`
conjunct of no column reaches `use_of`'s `NoColumn` (:1090-1093). Stage
P1a drops the `is_predicate` test, so any conjunct of no column is a
filter of the leftmost side, every row alike. P1b adds `normalise`, run
on each `Filter`'s and join predicate's conjuncts before the search: `NOT`
moved inward (a marked `in_list` unit kept whole) and nested `AND`s
flattened into conjuncts.

#### The search: a filter, never a key's bound

- **Where a conjunct goes** (`flatten`, `plan/search.cppm:947-1090`). A
  conjunct `use_of` (:262-295) accepts stays a key candidate as today.
  Every other conjunct of one table, where `use_of` returns `Operand` or
  `NoColumn` or the conjunct is no `Compare`, goes to `Rel::preds` (:550),
  where `is_predicate` conjuncts and same-table column pairs go today,
  instead of the `no_plan` refusal (:1006-1012). Of several tables, it is a
  join filter (`q.cross`, :1074-1084), as a multi-table predicate is today.
- **`use_of` checks types (B1).** Today it returns `Ok` for any `Param`
  operand, and codegen's `comparison()` reads the parameter as the
  column's type (`param(lhs.type, …)`, `codegen.cppm:~918`) without
  rescaling (`compare_text`, :508-524). That is safe only because every
  column-against-parameter conjunct has the parameter typed as the
  column; `d > $1::int` (`d` DECIMAL(10,2)) would compare the raw 500
  with 5, and as a key would bound by 0.05. `use_of` returns `Ok` only when
  the operand's `SqlType` equals the column's, or in the wider-integer
  subquery case (`subquery_param_type`); every other conjunct is
  evaluated.
- **One `$n ± k` predicate (B2).** `add_computed` (:229-233) is called on
  every compare filter (:1666, access filters and `preds`; :1769, probe
  filters; :1881, `q.post`) and `computed_of` (`physical.cppm:529-532`)
  reads `args[0].param` and `args[1].constant` of any `Add`/`Sub`. With
  stage P, `b = a + 1` reaches it and records a bogus `{param 0, offset
  0}`, whose code reads an unrelated parameter as an INTEGER (a spurious
  22003). One predicate, `is_computed(e)` (an INTEGER `Add`/`Sub` of a
  `Param` and a `Const`), is used by `use_of`, `add_computed`,
  `comparison()` and `Checker::operand`.
- **Its columns are the plan's needs.** `columns_of` the conjunct joins the
  `Rel`'s needed columns, so projection pruning and a covering index's
  choice include them, and a column read only by a filter is read from the
  row, a DOUBLE never from a key (*Filters on DOUBLE and REAL columns*).
- **Beside a key on the same column.** `id = $1 AND id * 2 = 10`: the key
  is the point lookup, the expression a filter of the one row read. `id >
  5 AND lower(s) = 'x'`: a range scan from 6, filtered. `id + 0 = 500`:
  no key, a full scan with the filter (PG 17 also scans: `id + 0 = 500`,
  `id * 2 = 1000`, `-id = -500` are all `Seq Scan … Filter`). An `OR` with
  an expression among its operands is one filter, as any `OR` is.
- **The order of the filter** (`residual`, :578-585). Today the conjuncts
  the key leaves, in written order, then `preds`. P1a records each
  conjunct's written place in `flatten` and returns the residual in
  written order. P1b stably sorts it by `filter_cost`, and a join filter
  and a `HAVING`'s conjuncts the same way. `filter_cost` is one function
  in `plan/search.cppm` over `logical::Expr`, in half calls
  (`frontend_design.md`, *Evaluation order*, step 4):
  - 0 for a subtree that reads no column, no clock parameter and no
    `Random`; the clock parameters are the logical plan's clock slots,
    which `filter_cost` is given (a clock reading is a fixed `Param`,
    `clock_reading`, `binder.cppm:2563`);
  - otherwise a call for each `Add`, `Sub`, `Mul`, `Div`, `Mod`, `Neg`,
    `Abs`, `Compare`, `Concat`, `Substr`, `TextFn`, `Extract`, `Like`,
    `Random` and clock parameter; two for a `Cast` to or from text,
    one for stage 3's casts from jsonb to a number or BOOLEAN;
  - an `in_list` `Or`: its left operand's cost once plus half a call per
    item;
  - an `InSet` under `Not` or `Or`: one call; a top-level `InSet`
    conjunct, or a quantified conjunct over a subquery's `Bounds`: after
    every other conjunct; a `Truth`: nothing;
  - nothing for the rest.
- **Selectivity.** An expression conjunct is costed as a range's
  (`selectivity`, :215-218), as a predicate is.
- **Refused** only as before: more than 32 tables, and the rest of *What
  the search refuses*. The two `use_of` messages of :1006-1012 and the
  `reads no column` refusal of :990-995 go.

#### Outer joins, NULL-extended rows, LIMIT and cursors

Examples are PG 17 over `jz_t(a, b)` = (0,1), (1,NULL), (2,3), (NULL,4),
(-1,0) and `jz_u(x, y)` = (1,10), (2,0), (3,5), (5,1).

- **An `ON` of a left join.** A conjunct reading only the right side is a
  filter of the right table's rows (`push_down`, as today), tried on each
  inner row the loop reads; one reading only the left side, or both, stays
  in the join's predicate and is tried per pair: a pair it rejects is not
  a match, and a left row no pair matches is NULL-extended. `jz_t LEFT
  JOIN jz_u ON t.a > 0 AND u.x = t.a`: the rows with `a` of -1, 0 and NULL
  come back NULL-extended, the rest matched; in a `WHERE` the same
  conjunct drops them. `ON t.a + 1 = u.x` returns 5 rows: (-1, NULL), (0,
  1), (1, 2), (2, 3), (NULL, NULL) as `(t.a, u.x)`.
- **A `WHERE` above a left join** that reads the right side stays above it
  (`push_down`'s left-outer branch, `plan/rewrite.cppm:347-400`) and is
  evaluated on NULL-extended rows, whose right columns read NULL (`eval`
  reads a NULL-extended side's columns as NULL, as the select list does).
  PG 17 reduces the join to an inner join when the `WHERE` is strict
  (`frontend_design.md`, *Differences*, open question 8).
- **A `FULL JOIN`'s two arms** (*FULL JOIN*) take the `ON` as each arm's
  outer join does. The layer accepts and refuses as PG 17 does: an `ON`
  with an equality of an expression of each side is taken, with any
  further conjuncts beside it (`ON t.a + 1 = u.x AND t.a > 0` and `… AND
  t.a < u.y` each return 7 rows); an `ON` with no equality across the two
  sides is 0A000 `FULL JOIN is only supported with merge-joinable or
  hash-joinable join conditions` (`ON t.a < u.x`, `ON lower(t.s) = 'x'`,
  `ON t.a + u.x = 3`; PG 17's `joinrels.c:992`). A functional case for
  each.
- **`LIMIT`.** The filter is below the `Limit`, so rows after the limit's
  last are never read or evaluated; under a `Sort` every row is filtered
  before it is sorted. PG 17's plans do the same for the same order.
- **Cursors.** A filter of no `random()` is deterministic, so a replay
  cursor reads the same rows and an error recurs at the same row
  (`cursor_design.md`, *The replay cursor*); this is why `random()` is
  refused in a filter.
- **`UPDATE` and `DELETE`.** The filter is applied to each row read before
  `bc_update` or `bc_delete`; an error raised ends the statement, whose
  writes are rolled back as for any run-time error. `SELECT … FOR UPDATE`
  locks the rows the filter keeps, as for a column filter today.

#### A row-independent operand computed once (stage P2)

An operand that reads no column and is not `random()` (`$1 - 100` beside a
BIGINT, `$1::bigint - 100`, `lower($1)`, `abs($1) + 1`, the clock) is the
same for every row. P2 generalises `physical::Computed`
(`plan/physical.cppm:464-470`, today `$param + offset` as an INTEGER) to
any such `logical::Expr` of the column's type, printed by `eval` before
the plan's first read, and lets `use_of` return `Ok` for it, so `createat
> $1 - 100` bounds a range scan as `ol_o_id >= $3 - 20` does today. A NULL
value bounds nothing and the conjunct keeps no row, as a NULL parameter
does today. An error it raises is raised before any row is read, empty
table or not, as PG 17's custom plan does (`a = 1/$1` with 0 on an empty
table: 22012). A conjunct of no column is a test made once at the same
place (PG 17's one-time filter): false or NULL, and the plan reads
nothing. Such an operand costs nothing in `filter_cost`, as in PG 17's
custom plan, so a conjunct a key takes costs 1, or 2 beside the clock.

#### The physical check of an expression filter

`Checker::predicate_of` (`plan/physical.cppm:873-943`) keeps today's
leaves and, for any other conjunct, checks it with `value()` (:771-857),
the Emit's validator: BOOLEAN, every column read of a table in hand at the
filter, no `Aggregate` outside a `HAVING`, no `Random`. One function,
`physical::evaluated(const Expr&)`, says whether a conjunct is printed by
`truth` (today's leaves, with the operand typed as the column or
`is_computed`, the same test as `use_of`'s) or by `eval` (anything else);
the checker and codegen both call it, so they never disagree. The
`Filter` check (:1398-1424) takes an evaluated conjunct wherever a
predicate may be. In P3 a `HAVING` conjunct is an evaluated one over the
group's keys and aggregates (:1400-1410).

#### Codegen of an expression filter

- **One evaluator.** For an `evaluated` conjunct, codegen prints `eval(c)`
  and tests `n || !v`, the CHECK constraint's pattern (`checked_row`,
  :2849-2860). A conjunct that `truth` prints today prints exactly as
  before.
- **Every conjunct-test site prints per conjunct (B3).** `eval` prints
  statements, so a conjunct test can no longer be one C expression
  spliced into a condition string. The sites are: `produce(physical::
  Filter)` (:1523-1565) through `miss()`; a Filter over a one-row
  aggregate's row (`*hit_ += " && !(" + fails(c) + ")"`, :1553, where
  `hit_` is set by `PointGet` without a miss, :973); `outer_index_join`'s
  match (`matched = found && !(fails(c))`, :1270); `HAVING`'s
  `group_fails` chain (:1529); and the probe, nested-loop and cross
  filters. At the condition-string sites the test becomes a block per
  conjunct: `bool m = found; if (m) { <eval c1>; m = !(n1 || !v1); } if (m)
  { <eval c2>; … }`. So no conjunct's code runs before `found` is tested
  (`eval` reads a NOT NULL column with no null test, which over
  `bc_empty` is UB) or after an earlier conjunct rejects the row:
  `SELECT count(a) FROM t WHERE id = $1 AND 10/a > 0` with no such id,
  and `t LEFT JOIN u ON u.id = t.k AND 10/u.y > 0` for a left row with no
  match, raise nothing, and `HAVING 100/sum(v) > 0 AND sum(v) <> 0` runs
  under P1b's order as in PG 17. `fails()` keeps returning a C
  expression for `truth` conjuncts only; `physical::check` rejects an
  evaluated conjunct at any site that has not moved to blocks.
- **Inside a conjunct**, `eval_connective`, `eval_case` and
  `eval_coalesce` evaluate an operand only while the result is unsettled,
  in written order.
- **What `eval` gains** (:1711-1715): `Like` (`bc_like`/`bc_ilike` of two
  `bc_view`s and the escape, as `truth` prints it today), `Truth` and
  `InSet` over a column (a subquery's flag and `bc_sub_has_*`), so a
  conjunct holding them beside an expression is one `eval`. `Aggregate`
  in P3, reading the group's folded value as `group_fails` (:2296) does.
- **Errors** need nothing new: `bc_add`, `bc_mul`, `bc_div` and kin raise
  `BC_E_ARITH` (22003, 22012); the casts, `substring`, `LIKE`'s escape and
  jsonb raise `BC_E_DATA` with their SQLSTATE (`jsonb_design.md`, stage 0).
  A helper is called only for a row whose operands are not NULL, so a NULL
  or a NULL-extended row raises nothing.
- **An `IN` list's left operand** is printed once per `=` the parser made
  of it (`lower(s) IN ($1 … $100)` calls `lower` up to 100 times per row).
  Evaluating it once is a follow-up; results and errors do not change.
- **Memory.** A filter's text values (`bc_text_case`, `bc_trim`,
  `bc_jsonb_text`) are allocated in the loop's arena level and released at
  its next step (*Memory*, "a view returned inside a loop lives until that
  loop's next step"), charged to the statement's budget like any
  allocation: a filter's memory is bounded by one row's expressions, not
  by the rows read. A P2 value is allocated before the loops and lives for
  the statement.
- **Cost.** A plan with no expression filter prints what it printed before,
  but for the order of its filter conjuncts. An expression filter costs a
  call per operator per row it is evaluated on; no performance claim is
  made, so no benchmark is required.

#### What jsonb stage 3 gets from stage P

Stage 3 adds `->`, `->>`, `#>`, `#>>`, `jsonb_typeof`,
`jsonb_array_length` and the casts from jsonb as kinds of `eval` for the
select list. After P1a, each is also a filter with no further work:
`WHERE props->>'k' = $1` (`$1` typed text by its peer), `WHERE
Timezone->>'useAutomaticTimezone' = 'true'`, `WHERE props->'a' IS NULL`, `WHERE LOWER(Attrs->>$1) LIKE LOWER($2)`,
`IN` lists and `BETWEEN` of them, in `ON`, `UPDATE` and `DELETE`; after
P3, in `HAVING`. Its `filter_cost` (P1b) is a call per operator, as PG 17
counts `jsonb_object_field_text`, and a call for a cast from jsonb to a
number or BOOLEAN. A cast of an accessor's text, `WHERE (props->>'n')::int
> 5`, is #904's stage C1 (a cast of any expression), built after stage 3:
it is a filter once C1 is. Comparing two jsonb values (`Data->'k' = $1::jsonb`)
is a filter too since stage 2, by `bc_jsonb_cmp`. Stage 3's tests add a `WHERE` step to each
operator's functional case.

#### Tests of stage P (planner and proof)

- `tests/search_test.cpp`: an expression conjunct goes to `preds`, never a
  key's bound, beside a key on the same column (`id = $1 AND id * 2 = 10`
  is a point lookup and a filter); `id + 0 = 500` a full scan; `d >
  $1::int` a filter, no key; `b = a + 1` records no computed value; the
  residual in written order (P1a) and in cost order, ties as written
  (P1b); its columns among the needs and a covering index's; `WHERE $1 =
  $2` over a join, and in an inner and a left `ON`, a filter of the
  leftmost side; a left join's `ON` expression a right-side filter or a
  join filter by what it reads; P2: `c > $1 - 100` a range bound.
- `tests/rewrite_test.cpp` (P1b): `normalise` moves `NOT` inward, keeps an
  `in_list` unit whole, and flattens a `BETWEEN`'s `AND`.
- `tests/physical_test.cpp`: an evaluated conjunct of a non-BOOLEAN, of a
  column of a table not in hand, of `Random`, broken; `evaluated` and
  `use_of` agree on `d > $1::int`.
- `tests/codegen_test.cpp`: a filter printed by `eval`; a later conjunct's
  locals after the earlier's `continue`; the block per conjunct at the
  `hit_`, `outer_index_join` and `group_fails` sites, no `eval` before
  `found`; `truth`-printed filters unchanged.
- `tests/api_test.cpp`: `embedded API: an expression filter raises only for
  rows it evaluates` (`1/a > 0 OR a = 0` 22012; a `DELETE` raising 22012
  deletes nothing; `count(a) … WHERE id = $1 AND 10/a > 0` with no such
  id, and a left index join's unmatched row, raise nothing; P1b: `1/a > 0
  AND a <> 0` rows).
- **The proof machines** (`tests/proof/test_sql_machine.py`).
  `KeylessMachine.draw_predicate` (:1728; the class is at :1632) draws,
  beside today's column operand, an expression operand from a new
  `draw_value(t, depth)`: over integer columns `+`, `-`, `*` with small
  literals, `abs`, `COALESCE`, `CASE`; over text columns `lower`, `upper`,
  `||`, `btrim`, `substring`; compared with a literal or a `$n`, under `IS
  NULL`, `LIKE`, `IN` and `BETWEEN`, and now and then a column on both
  sides. `SqlMachine.write` and `join_on` take `(column, operator, value)`
  triples (:589, :662), so the keyed machine gets one new rule,
  `select_with_expression`, which adds a drawn expression conjunct as SQL
  text to a keyed `select`'s `WHERE`, and none in `write` or `join_on`;
  it draws no `/` or overflowing `*`, so neither side can raise. From
  P1b, the keyless machine also draws `/` and overflowing `*`, and `NOT`
  over them, in single-table `WHERE`s with no subquery only (where the
  layer and PG 17 both scan one table and *Differences* do not apply),
  and asserts the two sides return the same rows or the same SQLSTATE:
  the check that the conjunct order matches. P3 extends `draw_having`
  (:835). A fixed case, `proof:
  test_a_cheaper_conjunct_guards_a_division` (P1b), runs the PG 17
  examples of *Evaluation order* on both sides; reverting the cost sort
  fails it.

### Aggregates

**One row of `COUNT` or `SUM`.** A lone `COUNT`, `COUNT(DISTINCT)` or
`SUM` of an integer or `DECIMAL`, with no `GROUP BY` or `HAVING`, is an
`Aggregate` over its input: a `CountRange` where the keys answer it, else
the loop with an accumulator. Everything else aggregated, a lone `MIN` or
`MAX`, a `SUM` of `DISTINCT` values or of a `DOUBLE` among it, is a
`GroupAggregate`, one route, and where its aggregates allow it also
answered from the keys.

**The argument.** An aggregate call's argument is none (`COUNT(*)`), a
column, or an expression of its input's columns. Codegen prints it with
`eval` where the row is in hand, once per row and aggregate, and skips the
row where its NULL test holds; a call of a column reads the column as
before. The planner holds the argument's columns (`columns_of`) as it
holds a column argument's: read by the plan, in its input's tables, kept
above a sort's rows. Two calls alike are one aggregate, found by their
bound expressions, a `HAVING`'s among them. `CountRange` and
`KeyAggregates` take a column argument only. `DISTINCT` values of a
column are keyed by its encoding, of an expression by its evaluated value
(*Group keys and DISTINCT values of an expression*, #904 stage G2).

**Answered from the keys.** One group of every row, no `HAVING`, whose
outputs are each `COUNT(*)`, or `MIN` or `MAX` of one column held as
`I64`, the `ASC` part after the scan's equality prefix, with nothing
filtering a row after the range: `KeyAggregates(counted, values, arg,
outputs)`. `COUNT(*)` is `bc_count_range` of `counted`. `MIN` is the first
entry of `values`, which is `counted` started past the part's NULLs
wherever it starts at them (`physical::starts_at_nulls`: its low end open,
with no range on the part, an upper bound alone or a full scan, or the NULL
part as is) and the argument is nullable; `MAX` is its last, read as
the first entry of `values` scanned in reverse. Each `MIN` or `MAX` is read
once into `kv<i>`, NULL while `kn<i>`, by one step in a block of its own,
the cursor closed after it; then the row is emitted. A `DESC` part, another
aggregate, a second column, a residual filter, a `GROUP BY` or a `HAVING`
reads every row.

```c
/* SELECT min(b) FROM p WHERE a = $1 */
int64_t kv0 = 0;
bool kn0 = true;
{
  bc_view lo = bc_key_params(cx, TBL_4, 0, 1);
  bc_cursor c = bc_scan_open(cx, TBL_4, lo, lo, BC_SCAN_PREFIX);
  if (bc_scan_next(cx, c)) {
    kv0 = bc_key_part_i64(cx, TBL_4, bc_scan_key(cx, c), PART_4_1);
    kn0 = false;
  }
  bc_scan_close(cx, c);
}
bc_emit_begin(cx);
if (kn0) {
  bc_emit_null(cx);
} else {
  bc_emit_i64(cx, kv0);
}
bc_emit_end(cx);
```

A `MAX` is the same with `BC_SCAN_REVERSE`; with `COUNT(*)` beside them,
`int64_t n = bc_count_range(…)` comes first (`aggregates_from_keys`).

**`GroupAggregate(input, keys, aggs, streamed, dependent)`**, its rows the
groups; above it a `Filter` of its `HAVING`, a `Sort` of its groups
(holding each group's key), a `Limit`, and the sink, `GroupEmit`, whose
outputs are its keys, dependent columns and aggregates. Its columns are its
keys, then its dependent columns: a `HAVING`, a sort and the outputs may
name any of them, but only the keys make the group's key or start a
streamed group. A `HAVING` is an `if` block in either form. A `LIMIT`'s
counter is the loop over the groups or the sorter, never the input's.

**In a structure** (`streamed` false): each input row's group is found by
its key, a sort key of its key columns (`bc_sort_key_col`, ascending, NULLs
first, so equal values, `-0.0` and `0.0`, and NULLs give equal bytes), and
its values folded into the group's slots; then a loop over the groups in
the order they first appeared. Where it keeps what it gives for a group
(`GroupLayout`):
- slot 0 counts the group's rows, `COUNT(*)` among them; on the group's
  first row `bc_agg_null` of slot 0 is true;
- a key or dependent column held as `I64` has a slot, folded once, on the
  group's first row, by `bc_agg_min_i64`, NULL as `bc_agg_null`;
- any other (BOOLEAN, DOUBLE, a string) is read from the group's first row
  of its table, put in a hash table of the table's under the group's key:
  the plan API has no slot for it, and a group key's bytes decode as no
  table's. So that table's loop reads rows, and a choice point's second
  plan there reads rows too;
- each aggregate a slot: `COUNT` by `bc_agg_count`, `SUM` by
  `bc_agg_add_i64`, `MIN` and `MAX` by `bc_agg_min_i64` and
  `bc_agg_max_i64`, `AVG` two, its sum and its count; NULL inputs skipped,
  and `SUM`, `MIN`, `MAX` and `AVG` NULL where `bc_agg_null`. Of a DOUBLE
  they are `bc_agg_add_f64`, `bc_agg_min_f64` and `bc_agg_max_f64`, and the
  slot is read by `bc_agg_f64`;
- the aggregates of `DISTINCT` values over one argument, a column or an
  expression (`COUNT`, `SUM`, `AVG`), share an aggregate of their own, one
  slot, keyed by the group's key and the value: a pair new to it is folded into each of them, once, so
  `SUM(DISTINCT v)` beside `COUNT(DISTINCT v)` sees each value once.
  `MIN(DISTINCT v)` and `MAX(DISTINCT v)` are
  bound without the quantifier: the extremes of the distinct values are
  those of all.

A group's handle is found again by its key (`bc_agg_group` finds an
existing group and charges nothing), since a plan's locals are initialized
where declared and no call gives an empty group. A `Sort` of the groups
adds each one's key as its payload, and its loop finds the group again by
it.

```c
bc_agg a0 = bc_agg_open(cx, 3);
{
  /* the input's loop */
    bc_sort_key gb0 = bc_sort_key_begin(cx);
    bc_sort_key_col(cx, gb0, row, COL_1_2, BC_SORT_ASC, BC_SORT_NULLS_FIRST);
    bc_view gr0 = bc_sort_key_end(cx, gb0);
    bc_group gg0 = bc_agg_group(cx, a0, gr0);
    if (bc_agg_null(cx, gg0, 0)) {
      if (!bc_col_null(cx, row, COL_1_2)) bc_agg_min_i64(cx, gg0, 1, bc_col_i64(cx, row, COL_1_2));
    }
    bc_agg_count(cx, gg0, 0);
    bc_agg_max_i64(cx, gg0, 2, bc_col_i64(cx, row, COL_1_0));
}
bc_view gk0 = bc_empty(cx);
while (bc_agg_next(cx, a0, &gk0, 0)) {
  bc_group g0 = bc_agg_group(cx, a0, gk0);
  /* HAVING, then the consumer: emit, or a sort of the groups */
}
```

**Streamed** (`streamed` true), where the input's rows come with each
group's together (*The search*, *Groups*): the group is kept in locals,
each key's value and NULL and each aggregate's accumulator, and given to
the consumer inside the input's loop when a row of another group starts
the next, then after the loop for the last. A dependent column is read from
each row and kept beside the keys. Its columns are I64 and BOOLEAN, the
types a local holds, read from a row or from a covering scan's entry: a
stream holds no row, so it may cover where a structure may not. Nothing is
held but the group in hand's distinct values: each argument's
aggregate is keyed by the value alone and cleared (`bc_agg_clear`) as each
group ends, so a stream's memory does not grow with its groups. With no key
it is one group, given after the input, over no rows too, and its no-rows
form (a NULL parameter, a point lookup that misses) is the row of no rows,
each `COUNT` 0 and every other aggregate NULL, under its `HAVING`.

```c
bool st0 = false;
int64_t kv0_0 = 0;
int64_t x0_0 = 0;
bc_agg d0_0 = bc_agg_open(cx, 1);  // DISTINCT values seen per group
/* the input's loop, in a's order */
    int64_t rk0_0 = bc_col_i64(cx, row, COL_4_0);
    if (st0 && (rk0_0 != kv0_0)) {
      /* the group given */
      x0_0 = 0;
      bc_agg_clear(cx, d0_0);
    }
    kv0_0 = rk0_0;
    st0 = true;
    /* v's key alone, new to d0_0: ++x0_0 */
```

**Which form.** Every plan of the input may hold its groups in a
structure, sorted above where it does not give the `ORDER BY`; a plan whose
rows come in groups may also stream them, and only in the `ORDER BY`'s
order, since nothing holds its groups to sort them. A streamed plan gives
its groups in its rows' order and a structure in the order of their first
rows, which is also its rows' order, so either gives an `ORDER BY` of
grouped columns where its rows come in that order. Each plan is finished
as any plan is: choice points by costs (a streamed plan's second plan also
giving the groups), and at a hash join the choice by the budget at its
build. The cheapest plan without a hash join is that choice's second plan,
reading rows where the structure holds them; where the hash join gives the
`ORDER BY` by its order, that plan sorts its rows by it, every row kept,
its sorters holding the rows of each table the groups read, and it is made
ready under its own copy of the query's sort columns, which its build
reads. `SELECT a, count(*) FROM g GROUP BY a`, 1,000 rows, an index on a:
streamed in its order, covering, 1,000; the structure over any scan costs
more by 1,000 × 1.3 + 100.

**DOUBLE aggregates.** `SUM`, `AVG`, `MIN` and `MAX` of a DOUBLE column
are `double precision`. A stream keeps them in `double` locals and folds
them with `bc_add_f64` (the float8 sum: finite operands that overflow
are `BC_E_ARITH`, an infinity or NaN carries) and `bc_min_f64` and
`bc_max_f64` (PostgreSQL's order, NaN above every number; of equal values,
`-0.0` and `0.0`, the second, as `float8smaller` keeps it); a structure's
slot is the same through `bc_agg_*_f64`. `AVG` is the float8 quotient,
emitted by the plan as one `F64` column: the sum over the count converted
by `bc_i64_to_f64`. A DOUBLE is never read from a key (`bc_key_part_f64`
is `BC_E_HANDLE`), so these read the row, and are never answered from the
keys.

**`ARRAY_AGG`** (`Fn::ArrayAgg`) folds with `bc_agg_collect` into a
structure's slot, one per group, also where the rest of the query streams,
as `MIN` and `MAX` of text do. Its arguments after the first are its own
`ORDER BY` keys, written per row as a sort key; its `DISTINCT` is settled
when the group is read, so it needs none of the keyed values that
`COUNT(DISTINCT)` holds (`logical::keyed_distinct`). `arrays_design.md`,
*How each form is planned*.

**AVG** of an integer or DECIMAL is PostgreSQL's `numeric`: `numeric_div` of the sum by the count
at the scale `select_div_scale` chooses, 16 significant digits or more,
rounded half away from zero, which can pass 64 bits. So the plan divides
the group's sum slot by its count slot into the quotient's text
(`bc_num_quotient`, `average_text`) and emits it as one column of
`PhysType::Num` (`BC_T_NUM`): PostgreSQL's `numeric_out` text, held as
bytes are. A plan carries a `Num` as a value, through a Sort, a
materialization and a set operation's ORDER BY sorter (whose payload holds
it as bytes), and emits it; it never keys, hashes, compares or deduplicates
one. Codegen throws `std::logic_error` at exactly those sites: an index or
covering-scan key part, a subquery's IN set, a hash join's key, a sort key
part (ORDER BY, GROUP BY, DISTINCT), a set operation's ORDER BY key or its
dedupe group key, a comparison, and a procedure variable. Its SQL type
is a kind of its own, `SqlKind::Numeric`, PostgreSQL's numeric of no
declared precision, the type of a NUMERIC column declared without one
(`types_design.md`, *NUMERIC without a precision*), which CREATE TABLE AS
does not map an AVG to yet; a result row carries its value as
its text, and every reader of `Rows` (the Python binding, `pg_text`, the
harness) decides by the kind. Its sum is an
integer sum, as `SUM`'s, with its 64-bit limit (`frontend_design.md`,
*Known differences*).

### Expressions in casts, group keys, DISTINCT, SET and text MIN/MAX (#904)

Status: **approved** by the owner on 2026-11-22, with every recommendation
in *Open questions on #904*; tracking issue #904. Stage M1 (*MIN and MAX
of text*) is built, with the as-built notes there; stage C0, the text input
fixes `from_text` shares (`integer_from`, `float_from`'s `real`,
`decimal_from`'s NaN and infinities), is built, with its as-built notes in
`frontend_design.md`: the runtime cast helpers below inherit them, so
`bc_text_in_*` and `bc_f64_to_decimal` need no input code of their own.
Stage C1, casts of any expression, is built, with its as-built notes under
*Plan API calls for runtime casts*, and so is stage S1, expressions in
`UPDATE … SET`, with its as-built notes under *UPDATE SET of an
expression*. Stage G0, `GROUP BY` positions and output names of column
items, is built in the parser and binder alone: its keys are columns, so
nothing here changed (its notes are `frontend_design.md`'s **As built
(G0)**). Stage G1, `GROUP BY` and `SELECT DISTINCT` of expressions, is
built, with its as-built notes under *Group keys and DISTINCT values of an
expression*, and so is stage G2, aggregates of `DISTINCT` values of an
expression, with its as-built notes there too. The dialect, PG 17's behaviour, the
refusals, the stages (M1, C0, C1, S1, G0, G1, G2) and the open questions are
`frontend_design.md`, *Expressions in casts, GROUP BY, DISTINCT, SET and
MIN/MAX of text (#904)*. This section is how the plan, the search, the
check, codegen and the plan API run them. Code citations are to
`gustavoamigo/sql-jsonb-accessors` at bf22be05.

#### The logical plan of #904

- **`Kind::Cast`** replaces `Kind::JsonbCast` (`plan/logical.cppm:71-72`,
  :103-105): one argument, the operand; `type` is the target `SqlType`
  with its precision, scale and length; the source is `args[0].type`.
  jsonb's casts out are the pairs whose source is jsonb, and
  `jsonb_cast` (`sql/binder.cppm:3936`) becomes a case of the binder's one
  cast path. A relabel makes no node: the binder returns the operand
  retyped, as today. `rewrite.cppm:190`, `physical.cppm:266/307/830/906`,
  `search.cppm:296/2374` and `codegen.cppm:897/946/1733` follow the rename;
  a cast is a computed operand, never a condition and never a key's bound.
- **`Aggregate::group_by`** (`logical.cppm:241-256`) holds columns or
  expressions; its comment says so.
- **`Kind::GroupKey`** (C1 has no use for it; G1 adds it): a reference to
  `Aggregate::group_by[i]`, typed as that key. It is legal only in the
  Aggregate's outputs, in a `HAVING` `Filter` directly above it and in a
  `Sort` of its groups. The binder writes a select item, `ORDER BY` key or
  `HAVING` operand that matches key `i` as `GroupKey(i)`, never as a copy
  of the key's tree. A copy would be an expression over columns in a place
  with no row in hand: evaluated there, it reads a column of `bc_empty`,
  and a NOT NULL column read without a NULL test is undefined (the hazard
  named under *Codegen of an expression filter*). With `GroupKey`, misuse is a
  `physical::check` failure, and rewrite's constant fold, which folds
  outputs and not `group_by`, cannot make the two differ.
- **`Update::set`** (`logical.cppm:336`) is unchanged: its `Expr` may be any
  typed value. The binder orders it by column number (frontend open
  question 10).

The rewrites change only in what they must never do: `push_down` does not
move a conjunct holding a `GroupKey` below its Aggregate (stage P3 moves an
aggregate-free `HAVING` conjunct by substituting the key's expression, not
by moving the reference), and projection pruning already collects
`columns_of(group_by)` (:454-460), expressions included.

#### Casts in the search, the check and codegen

- **Search.** No change beyond the rename. A cast is `Use::Operand`
  (`search.cppm:296`), so `id = $1::text::int` is a filter and the plan
  scans; stage P2's computed operand makes it a bound.
- **Check** (`Checker::value`, `physical.cppm:906`). The pair list
  becomes the shared `cast_kind(from, to)` (`frontend_design.md`, *Casts of an
  expression*): a `Cast` whose pair is a relabel (the binder never makes one)
  or none is broken, as is one to NUMERIC of no precision other than from
  jsonb, to `VARCHAR(n)`/`CHAR(n)`, or of a float to text. `cast_kind`
  lives in `sql/text.cppm` (`bytecask.sql.text`), beside `from_text`,
  which the binder, the checker and codegen all import already, so none
  of the three keeps its own list.
- **Codegen** (`Gen::eval`, `codegen.cppm:1733`). `Cast` dispatches on
  `(args[0].phys, e.phys)` and the two `SqlType`s, always inside
  `guarded()` (:2052), so a NULL operand calls nothing. Pure C where no
  failure or allocation is possible: integer widening is the value,
  integer to float `bc_i64_to_f64`, real to double precision the value,
  boolean to integer `v ? 1 : 0`, integer to boolean `v != 0`, timestamp
  to timestamptz and back the value (a function cast to PG, unchanged in
  a UTC session), CHAR(n) to text, varchar or name the operand's view
  shortened past its trailing spaces (PG's `rtrim1`; no copy, so correct
  whether or not the value was normalised). **Integer narrowing** (int8 to
  int4 or int2, int4 to int2) is the existing `bc_check_int(cx, v,
  BC_INTEGER or BC_SMALLINT, 0)`: 22003 `integer out of range` /
  `smallint out of range`, never a wrapped value. Every other pair calls
  one plan API helper below. `bc_f64_to_i64` truncates and is **not** a
  cast; float to integer is the new `bc_f64_to_int`.
- **Cost.** PG costs a `CoerceViaIO` (every cast to or from text) as 2
  calls, a function cast 1 (timestamp to timestamptz and CHAR to text
  included, though they leave the value as it is), a relabel 0. That is
  stage P1b's `filter_cost`, not built; P1b adds the cost to `cast_kind`'s
  answer, and C1 carries no field nothing reads.

#### Plan API calls for runtime casts

Each is declared in `algebra/bc_plan.h`, implemented in
`algebra/plan_api.cpp` over the **same** `sql/text.cppm` functions the
binder's constant fold calls (`integer_from`, `float_from`,
`decimal_from`, `bool_from`, the date and time `*_from`, `bytea_from`,
`to_text`), and registered for TCC in `algebra/runtime.cppm`'s symbol
table (:480-506), with a `tests/tcc_test.cpp` case for each.

The text inputs are **one helper per physical result**, each a thin
wrapper over `sql::from_text(text, SqlType, assigned_only)`
(`text.cppm:1006-1031`), the function the binder's constant fold and the
server's parameter reader (`server/pg_text.cppm:38`) already call. There is
then one list of input pairs, and a constant, a parameter and a runtime
cast cannot read a string differently. The SQL type crosses the C boundary
as a new `enum bc_sql_type` in `bc_plan.h` (one value per `SqlKind`,
`BC_TYPE_SMALLINT` … `BC_TYPE_TIMETZ`, the codes `bc_date_source` lacks),
with a typmod that carries a DECIMAL's precision and scale; an integer
width is `enum bc_int_type`, as `bc_check_int` takes it.

| Call | Does | Fails |
|---|---|---|
| `int64_t bc_text_in_i64(bc_ctx*, bc_view, uint32_t sql_type, uint8_t precision, uint8_t scale)` | `from_text` to an integer (`pg_strtoint`: spaces, sign, `0x`/`0o`/`0b`, `_`), a DECIMAL (`numeric_in`, then the typmod, half away from zero) or a date or time type (`date_in` … `timetz_in`, UTC) | 22P02, 22007, 22008; 22003 as below |
| `double bc_text_in_f64(bc_ctx*, bc_view, uint32_t sql_type)` | `float8in`, or `float4in` (`strtof`, real's message) for `BC_TYPE_REAL` | 22P02, 22003 |
| `bool bc_text_in_bool(bc_ctx*, bc_view)` | `boolin` | 22P02 |
| `bc_view bc_text_in_bytes(bc_ctx*, bc_view, uint32_t sql_type)` | `byteain`, or `namein` (cut to 63 bytes) for `BC_TYPE_NAME`, into the step's arena | 22P02, 54000 |
| `bc_view bc_value_text(bc_ctx*, int64_t, uint32_t sql_type, uint8_t scale)` | the output function of an integer, DECIMAL, boolean, date or time type, into the step's arena (subsumes `bc_number_text`) | `BC_E_MEMORY`, 54000 |
| `bc_view bc_bytea_text(bc_ctx*, bc_view)` | `byteaout` (`\x…`), into the step's arena | 54000 |
| `int64_t bc_f64_to_int(bc_ctx*, double, uint32_t int_type)` | `rint`, then `int_type`'s range | 22003 `integer out of range` (NaN, infinity, past it) |
| `int64_t bc_decimal_rescale(bc_ctx*, int64_t, uint8_t from_scale, uint32_t to_type, uint8_t precision, uint8_t to_scale)` | half away from zero to `to_scale`; `to_type` `BC_TYPE_DECIMAL` checks the precision, an integer type rounds to scale 0 and checks that type's range | 22003 `numeric field overflow` and DETAIL, or `smallint`/`integer`/`bigint out of range` |
| `double bc_decimal_to_f64(bc_ctx*, int64_t, uint8_t scale)` | its decimal text read by `strtod` | none |
| `int64_t bc_f64_to_decimal(bc_ctx*, double, bool real, uint8_t precision, uint8_t scale)` | `%.15g` (`%.6g` for real), then `decimal_from` | 22003 as above; an infinity 22003 with DETAIL `… cannot hold an infinite value.`; NaN 22003 with DETAIL `… cannot hold NaN.` (PG returns NaN: a listed difference) |
| `float bc_f64_to_f32(bc_ctx*, double)` | nearest real | 22003 `value out of range: overflow` / `underflow` |
| `int64_t bc_temporal_cast(bc_ctx*, int64_t, uint32_t from_type, uint32_t to_type)` | date to timestamp(tz) (midnight), timestamp(tz) to date or time, time to timetz (`+00`) and timetz to time | 22008 `date out of range for timestamp` |

**The error class of a range error** is stated once in `bc_plan.h`: an
integer or DECIMAL value outside its target type (`bc_text_in_i64`,
`bc_f64_to_int`, `bc_decimal_rescale`, `bc_check_int`) is `BC_E_CONSTRAINT`,
`BC_C_RANGE`, SQLSTATE 22003, on the object id codegen passes (0, or the
updated table in `SET`), as `bc_check_int`, `bc_jsonb_to_i64` and the row
builder raise it today; so `b::int`, `'3e9'::text::int` and
`(j->>'x')::int` out of range surface alike in the embedded API, each with
its own PG message. Every other cast error (22P02, 22007, 22008, a float's
22003) is `BC_E_DATA` with its SQLSTATE, as `bc_jsonb_to_f64`'s is.

Text to jsonb is stage 1's `bc_jsonb_in`, and jsonb's casts out are stage
3's calls, as today.

**Errors.** A helper catches every `TextError` itself and fails with
`cx->raise(BC_C_RANGE, object_id, e.what())` for an integer or DECIMAL
range error (above), else
`cx->fail(BC_E_DATA, e.sqlstate(), e.what(), {detail, hint, context})`,
as `bc_jsonb_in` does (`plan_api.cpp:4738`). One that escaped would reach
`BC_GUARD_END`'s `fail_classified` (:1051-1074) as a `std::exception` and
be reported as `BC_E_CORRUPT`: a malformed `'12x'` is not corruption. The
SQLSTATE passes through exactly (22P02, 22003, 22007, 22008), so the API
maps no message. A test asserts each helper's SQLSTATE and message for a
bad input.

**As built (C1).** Plan API revision 24. The calls are as the table says,
but for these, each found while building them:

- Each call that can raise `BC_C_RANGE` (`bc_text_in_i64`, `bc_f64_to_int`,
  `bc_decimal_rescale`, `bc_f64_to_decimal`) takes the `object_id` as its
  last argument; codegen passes 0 (S1 passes the table).
- Widths are `uint32_t`, as the rest of the API's codes; a REAL travels as
  a double (`bc_f64_to_f32` returns the nearest REAL as a double, as a
  REAL is held everywhere else), and `bc_decimal_to_f64` takes a `real`
  flag, so a DECIMAL to `real` is `float4in` of its text, rounded once.
- `bc_i64_to_f32` (no context, it cannot fail): an integer's nearest REAL,
  rounded once; through `bc_i64_to_f64` an `int8` past 2^53 would round
  twice.
- `bc_value_text` writes a BOOLEAN as `booltext` (`true`) at scale 0 and
  `boolout` (`t`) at scale 1, the I/O cast to `name`. It replaced
  `bc_number_text`, which `||` of a number now calls in its place.
- A DECIMAL range error raises `BC_C_RANGE` with numeric's DETAIL in
  `bc_error_note`; `bc_ctx::raise` takes the note. An integer input's own
  range message (`value "…" is out of range for type integer`) is mapped
  to 22003 by `range_sqlstate`.
- A relabel over a cast (`bo::name::text`) is a `Cast` node whose pair
  `cast_kind` calls a relabel; codegen gives its operand's value. The
  checker takes such a node over a `Cast` only.
- The cast helpers' values come from `sql/text.cppm`'s cast functions
  (`cast_from_text`, `cast_to_text`, `rescale_decimal`, …), which the
  binder's constant fold calls too.
- Tests: `tests/plan_api_casts_test.cpp` (each helper's values and errors,
  the charge taken before a parse and released after, an allocation sweep
  over the allocating helpers), `tests/binder_test.cpp` (*a cast of an
  expression binds by the cast table*), `tests/api_test.cpp` (*casts of
  expressions give PostgreSQL 17's values and errors*), the functional
  cases in `casts.yaml`, `where_expressions.yaml` and `jsonb.yaml`, and
  the proof's range-message test, which now reaches the cast's message.
  The proof's `SqlMachine` draws casts of a column of each type, and of
  expressions over it, for one row (`cast_a_column`: integers, floats,
  booleans, DECIMALs and bytes to and from text, between integers and
  DECIMALs, valid and invalid strings), compared on SQLSTATE where either
  side raises; not text to a float or a DECIMAL, whose hexadecimal forms
  are a listed difference. The keyless machine draws no casts yet.

**Undefined behaviour avoided.** A double out of `int64_t`'s range is
checked before any `static_cast` (as `integer_of` checks it); rounding
negates through the unsigned magnitude, so `INT64_MIN` is defined; a power
of ten is indexed by a scale the binder keeps at 18 or below, and the
helper checks it (`BC_E_HANDLE` past it).

**DECIMAL to float goes through text.** `scaled / 10^s` in double rounds
twice, once for `10^s` and once for the quotient, and can miss the nearest
double in its last digit; `strtod` of the decimal's text is correctly
rounded, as PG 17's `numeric_float8` is (`1.23456789012345678::numeric(20,17)
::float8` is `1.2345678901234567` there).

#### Memory of a runtime cast

A result whose size depends on its input (text out of a number, date or
bytea; bytea out of text) is allocated in the step's arena through
`ArenaOut`, charged **before** it is allocated, and released when the loop
steps, as `bc_jsonb_text`'s is. `from_text` and `to_text` also build heap
temporaries as large as their input (`bytea_from`'s `Bytes`,
`numeric_in`'s and `decimal_from`'s digit strings, `text_bytes`), and
`kMaxText` (`jsonb.cppm:61`) bounds nothing here, every stored value being
under it already. So each helper whose input is a view **takes** the
statement's budget for its input's size before calling `from_text` (twice
that for `bc_text_in_bytes`, which holds the temporary and its arena copy
at once) and releases it when the call returns, success or failure: a
budget too small for the temporary is 54000 before it is built, never an
uncharged copy of a 1 GiB value on the heap. The output helpers
(`bc_value_text`, `bc_bytea_text`) write straight into `ArenaOut`, as
`jsonb::to_text` does (`plan_api.cpp:4751-4753`), and build no temporary;
a scalar's text is at most a few dozen bytes. Each cast of fixed size
(integers, floats, dates) allocates nothing.

#### Group keys and DISTINCT values of an expression

- **Search** (`group_select`, `search.cppm:2742-2965`). A key is a column
  or an expression (`std::vector<GroupKeyRef>`, one or the other).
  **An expression key never streams**: `candidates()` is given no
  `Grouping` when any key is an expression, constant or not, `stream` is
  null, and the structure is the plan. Listing only the column keys would let
  an index on `a` stream `GROUP BY a, lower(b)` and split its groups:
  wrong rows. With no streamed plan there is no choice point by count
  (:2918-2945), so a structure past the budget fails with 54000.
  `may_cover` takes `columns_of(key)` for an expression key: an index
  that covers those columns covers the key, which is evaluated from the
  index entry. `of_group` accepts a
  `GroupKey` in outputs, `HAVING` and `ORDER BY`; `OrderItem` gains a
  `GroupKey` alternative, which no candidate's order gives, so the groups
  are sorted. The three `std::get<ColumnRef>` that assume a column key
  (`search.cppm:2723` in `group_past`, :2907 in `avoiding_ordered`,
  `codegen.cppm:2526`) take the variant; an expression key there would
  throw `bad_variant_access` today. **`avoiding_ordered` is not built when
  an ordered item is a `GroupKey`** (`search.cppm:2929-2936` sorts the
  rows by the `ORDER BY` before grouping, and a rows sorter cannot key on
  an expression of groups without evaluating it per row): the groups are
  sorted instead, `avoiding_unordered` still offered.
- **Keys the same for every row.** A constant, a parameter, or an
  expression of them (`GROUP BY 1+1`, `GROUP BY $1`, a position naming
  `1`) is a key like any other: the binder never drops it, rewrite's
  constant fold does not touch `group_by`, and codegen evaluates it and
  appends it as a key part. Every row then finds the one group, and no
  row makes none, so over no rows the query returns nothing, as PG 17
  does. Dropping it would leave an Aggregate with no keys, which
  `physical.cppm:404-410` defines as one group given even over no rows:
  `count(*)` would return 0 where PG returns no row. A binder test asserts
  the key stays in `group_by`, and the embedded tests run each form over
  an empty table. `GroupCost` counts an expression key
  as a key. `group_past`'s lower bound on a key's bytes is taken by
  `PhysType`: an expression key may be NULL (1 byte); a DISTINCT value is
  never NULL (2 for bytes, 8 for I64 or F64, 1 for Bool).
- **Physical** (`GroupAggregate`, `physical.cppm:414-428`): `keys` holds
  columns or expressions. `group_layout` (:441-471) gives an expression
  key a value to emit: I64 and Bool a slot, set once on the group's first
  row (`bc_agg_min_i64` on an empty slot); F64 a slot set once
  (`bc_agg_min_f64` on an empty slot stores the value exactly, `-0.0` and
  NaN included, which the plan API documents); Bytes no slot and no held
  row, its value decoded from the group's key, which is exact since text
  equality is bytewise. `GroupLayout::distinct` holds each DISTINCT
  argument once, as an `Expr` compared with `==` (the aggregates share one
  bound copy); that, the DISTINCT value appended as a key part and the
  one-row Aggregate's fold below are G2's (built, its notes below). `check` refuses: an expression key that is streamed, holds
  an aggregate or `random()`, or has no sort-key suffix (jsonb, NUMERIC,
  CHAR); a `GroupKey` outside a `GroupEmit`'s outputs, a `HAVING` filter
  over the `GroupAggregate` or a sort of its groups, or past the keys; and
  it runs `value()` and `params()` over each key, with `held_above` for its
  columns, as it does for an aggregate's argument (:1741-1751). The
  DISTINCT-is-a-column refusal (:833) goes.
- **Codegen.** `fold_into_structure` (:2566-2602) evaluates every
  expression key with `eval` **before** `bc_sort_key_begin`, since `eval`
  prints statements and must not run inside an open key builder; then each
  key's part: a column by `sort_key_part`, an expression by
  `bc_sort_key_null` or `bc_sort_key_<suffix>(v)`, ascending, NULLs first.
  On a group's first row it fills the I64, Bool and F64 key slots, skipping
  a NULL. When any key is Bytes, `in_group` (:2546) decodes the group key's
  parts once per group, in order up to the last one needed (out of order
  is `BC_E_HANDLE`), into locals that live until the groups loop steps.
  `group_value`, `emit_group`, `group_fails` and `group_sort_part` each
  read a `GroupKey` from its slot or decoded local. A DISTINCT argument is
  evaluated once per row, its NULL skipped, its value appended as a key
  part after the group's (`bc_sort_key_f64` folds `-0.0` and NaN as PG's
  equality does), and the evaluated value folded, not `read_col`; the
  one-row `Aggregate`'s fold (:2271) keys an expression by its value and a
  column by `bc_col_key` as today.
- **Plan API.** Nothing new: the sort-key builders and decoders
  (`bc_plan.h:499-523`) and the i64/f64 slots cover integer, date, time,
  DECIMAL, boolean, double and text keys.

As built (G1), where it departs from the above:

- `physical::GroupAggregate` keeps `keys` as columns and gains `exprs`, the
  expression keys, keyed after the columns; `keyless()` is neither. The
  search splits `Aggregate::group_by` into the two and renumbers each
  `GroupKey(i)`, which the binder numbers by `group_by`, to its place in
  `exprs`; a key that binds to a column is a column key, so a `GroupKey`
  always names an expression. No variant key type was needed.
- Every expression key takes a slot, Bytes included: its value is set on
  the group's first row by `bc_agg_min_bytes` on the empty slot, as I64,
  Bool (`bc_agg_min_i64`) and F64 (`bc_agg_min_f64`) are, and read with
  `bc_agg_bytes`. Nothing decodes the group's key, so `in_group` needs no
  prologue; the held copy is charged as a text `MIN` is.
- A plan with an expression key takes no covering scan (`may_cover` is
  false): the key is evaluated from the row in hand.
- `avoiding_ordered` is built only when every ordered item is a column;
  `group_past` counts an expression key's part, and a sort part of a
  `GroupKey` or an aggregate, at its marker byte alone.
- `ORDER BY` an aggregate other than `AVG` (`frontend_design.md`, **As built
  (G1)**) is a sort part of the groups (`physical::ExprTarget` of the
  aggregate), read by `group_value` as a `HAVING` reads it; the search adds
  the call to the group's aggregates. `check` refuses an `AVG` there.
- `check` (`physical::of_groups`) takes a `GroupKey` in a `GroupEmit`, a
  `HAVING` over its groups and a sort of them when it names one of the
  `exprs` of its type, and refuses one anywhere else (`value()`), a
  streamed expression key, one of random(), of a type no sort key holds or
  of CHAR type, or over a derived relation's columns.
- Tests: `physical: check takes an expression key in a structure only,
  read by GroupKey (#904 G1)`, `search: an expression key is held in a
  structure, never streamed, its groups sorted (#904 G1)`, `binder: GROUP
  BY and DISTINCT of expressions, matched as written (#904 G1)`, `parser:
  GROUP BY takes any value expression (#904 G1)`, `embedded API: GROUP BY
  and DISTINCT of expressions give PostgreSQL 17's groups (#904 G1)`, the
  allocation sweep's `a structure keyed by an expression, its value in a
  slot` (`tests/plan_alloc_faults_test.cpp`), `proof:
  group_by_an_expression` in `tests/proof/test_sql_machine.py`, and
  `tests/functional/cases/postgresql/aggregates.yaml`. No golden plan.

As built (G2), where it departs from the above or adds to it:

- `GroupLayout::distinct` is a `std::vector<Expr>`, each `DISTINCT`
  argument once by `==`. The binder makes arguments written alike one
  bound copy (`aggregate_arg`, per query): a literal binds to a parameter
  of its own each time it is written, so two bindings of `a + 1` would
  not be equal and would key their values twice. An argument that draws
  `random()` keeps a copy per call (PG shares no volatile aggregate), so
  each call keys its own draws in a structure of its own.
- Codegen's `fold_distinct`, shared by a structure and a stream, evaluates
  each argument once per row with `eval` before any key builder opens,
  skips its NULL, and `distinct_value` appends a column's part by
  `sort_key_part` (as before) or an expression's by
  `bc_sort_key_<suffix>(v)`; the folds take the evaluated value. The
  one-row `Aggregate`'s `fold` keys a column by `bc_col_key` as before and
  an expression by a one-part sort key of its value (`dvk`); over at most
  one row (`emit_one_row`) a `COUNT(DISTINCT expr)` is its row's 0 or 1.
- `check` (`argument`) takes an expression argument of `DISTINCT` values
  and refuses one of a type no sort key holds (jsonb, NUMERIC) or of CHAR
  type other than a column (the binder's 0A000); the search's no-plan refusal of one goes.
  `group_past` counts a distinct value's part by its `PhysType`
  (`least_part_bytes`), never NULL.
- A plan with an aggregate of `DISTINCT` values takes no covering scan, as
  before, so the argument is evaluated from the row in hand.
- Tests: `binder: COUNT, SUM and AVG of DISTINCT values of an expression
  (#904 G2)`, `embedded API: COUNT, SUM and AVG of DISTINCT values of an
  expression give PostgreSQL 17's (#904 G2)` (one structure for two calls
  over one argument, from the plan's source), the expression lines of the
  `DISTINCT` memory test (54000), `physical: a DOUBLE column is never read
  from a key, wherever codegen reads it` (the check's refusals), `proof:
  test_sql_machine` (rule `aggregate_of_distinct_expression`), and the functional case in
  `aggregates.yaml`. No golden plan.
#### UPDATE SET of an expression

- **Search**: none; `op.set` is copied into `physical::Update`
  (`search.cppm:888-892`) and the row is read whole, as today.
- **Check** (`Checker::set_list`, `physical.cppm:841-851`): each value
  passes `value()` and `params()` as `returned()` does (:866), reads only
  the updated table's columns, and `assigns(value.type, declared)` holds
  for the column's declared `SqlType`, which `physical::Update` gains per
  item as `InsertFrom::Filled` has it.
- **Codegen** (`set()`, `codegen.cppm:3170-3220`): a `$n` keeps its fast
  path (`bc_row_set_param`); any other value is `eval`ed with the row
  source `{table, "old"}`, so it reads the row before the update, then
  stored by type through **one** store shared with `INSERT … SELECT`'s
  sink (:3090-3100): `bc_row_set_null` for NULL, else the type's
  `bc_row_set_*`, with C1's conversion helpers between the value's type and
  the column's. Items run in column order. While it generates a `SET`
  value, `eval` passes the updated table's id as the object id of every
  range error it raises (`bc_add_bigint`, `bc_check_int`, the cast
  helpers), so `BC_C_RANGE` names the table as today's SET path does
  (`codegen.cppm:3190-3193`); elsewhere it stays 0. A folded constant's
  error the binder recorded on an item is raised at bind, by the first
  such item in column order. `eval`'s views (into `old` and
  the step arena) are consumed by `bc_row_set_*` before `bc_update`, and
  the row builder copies them; none is kept past it. The row builder's
  range, length and UTF-8 checks (`catalog.cppm:1681-1750`) give 22003 and
  22001 as today. `ON CONFLICT DO UPDATE` calls the same `set()` with
  `{table, "old"}` (:3041-3050).

As built (S1), where it departs from the above:

- `physical::Update` keeps its `(ColumnRef, Expr)` pairs and gains no
  declared type: the binder makes every value either one the row builder
  stores as it is (its column's type, an integer into an integer, a
  string into a string type) or a `Cast` to the column's type, so
  `set_list` checks that each value is held as its column is, reads only
  the updated table's columns, passes `value()` and `params()`, and sets
  each column once. `physical::assigns`, which `InsertFrom` still checks
  with its declared types, is that same rule.
- Codegen has one `store(w, col, v)`, which `set()` and `INSERT …
  SELECT`'s sink both call: `bc_row_set_null` for a NULL, else the
  column's `bc_row_set_*`. Its integer-to-float conversion went into the
  binder's `Cast`. `set()` evaluates with the row source `{table, "old"}`
  and `range_object_` set to the table, which `eval` passes to
  `bc_add_bigint`, `bc_sub_bigint`, `bc_check_int`, `bc_jsonb_to_i64` and
  the cast helpers, `0` elsewhere.
- `col ± $n` is now `eval`'s arithmetic: the golden plans of the TPROC-C
  updates evaluate the sum into a local before the store, and a constant
  operand (`d_next_o_id + 1`) is a fixed parameter. A SMALLINT or INTEGER
  sum is checked by `bc_check_int` on the table, as the row builder
  checked it.

#### MIN and MAX of text

- **Plan API.** `void bc_agg_min_bytes(bc_ctx*, bc_agg, bc_group, uint32_t
  slot, bc_view)`, `bc_agg_max_bytes(…)` and `bc_view bc_agg_bytes(bc_ctx*,
  bc_agg, bc_group, uint32_t slot)`, with slot kinds `MinBytes` and
  `MaxBytes`. The bytes live beside the slot, in a vector of the `Agg`
  indexed by the slot's `i`, so `Slot` stays a POD and `kAggSlotBytes` does
  not grow for every aggregate. Values compare with `bytes_cmp`, the
  comparison `bc_bytes_cmp` and the sort keys use, so `MIN`/`MAX` agree with
  `ORDER BY`. `bc_agg_bytes` returns a **copy** in the step's arena: a view
  into the held bytes would dangle when a later row replaces them.
- **Charging.** A replacement takes the new value's size before it copies,
  then releases the old one's; a take that fails is 54000 (or
  `BC_E_MEMORY`) and leaves the old value held and charged. `bc_agg_clear`
  and the context's reset release every held value, tracked per group so
  exactly what was taken is released. "Indexed by the slot's `i`": a
  bytes slot's `Slot::i` (`plan_api.cpp:844`), which holds a sum or a
  minimum for the other kinds, holds the index of its value in the `Agg`'s
  vector of held bytes.
- **Streams.** A streamed group, and every group of no key, keeps its
  accumulators in C locals and has no slot. It opens a one-group `bc_agg`
  as its holder, as a stream already opens one for DISTINCT values
  (`codegen.cppm:~2764`), finds the group by the empty key on each row
  (charging nothing once it exists), folds there, reads with
  `bc_agg_bytes` when the group is given, then clears. The holder is never
  iterated with `bc_agg_next`, after which a clear is refused.
- **Binder and check.** `aggregate_support` takes `MIN`/`MAX` of Text,
  Varchar, Char and Name; the call is typed `text` for Varchar and Name,
  CHAR with no length for a CHAR(n) column (Describe's typmod -1), the
  output carrying the column's `n` as its display width so the result
  writer pads to it; a CHAR-typed expression argument is 0A000. `check`
  allows `MIN`/`MAX` of Bytes in a `GroupAggregate` and in a stream; the
  holder is codegen's, not a field of the physical plan, so it is proved
  by codegen's goldens and the fault sweep, not by `check`. A `HAVING`
  comparison of one compares bytes as a column's does. `KeyAggregates`
  stays I64-only; reading a text `MIN` from an index's first key is a
  later optimisation (`bc_key_part_bytes`).

As built (M1), where it departs from the above:

- The calls take no `bc_agg`: `bc_agg_min_bytes(bc_ctx*, bc_group, uint32_t
  slot, bc_view)`, `bc_agg_max_bytes(…)` and `bc_agg_bytes(bc_ctx*,
  bc_group, uint32_t slot)`, as the integer and double folds do; the group
  handle names its aggregate. `bc_agg_i64` or `bc_agg_f64` of a bytes slot,
  and `bc_agg_bytes` of another kind's, is `BC_E_HANDLE`.
- The held values are a vector the `Agg` makes on its first bytes value
  (`std::unique_ptr<std::vector<Bytes>>`), so `Agg` keeps the size
  `kAggBytes` charges and an aggregate of no text `MIN` or `MAX` is charged
  nothing more. Charges: the vector, once made, its block
  (`kAllocBytes` and its size); each value its bytes and `kAggHeldBytes`
  (80: its block's header and its place in the vector, at twice its size).
  A replacement takes the new size, copies, then releases the old size; a
  failed take or copy leaves the old value held and its charge as it was.
- A stream's holder is `h<i>_0`, one group under the empty key, `hg<i>_0`,
  found once per group rather than on each row: when the stream opens it,
  and again after the clear that ends a group. The group of no key is given
  once, so its holder is never cleared; the reset releases it.
- Each result column carries `pad` (`physical::ResultColumn`), the code
  points a value is padded to: a `CHAR(n)`'s `n`, and for `MIN` or `MAX` of
  a `CHAR(n)` column that column's. `Compiled::column_pads` keeps it and
  `Database::padded` pads by it, so the result type stays `CHAR` of no
  length for Describe (1042, typmod -1).
- Tests: `tests/plan_api_text_minmax_test.cpp` (order, NULL, a read that
  is a copy, kinds, exact charges, a budget sweep and an allocation sweep
  that each assert the transitions they end), `codegen: MIN and MAX of text
  fold into a slot's bytes in a structure, into a holder in a stream`, the
  binder and embedded API cases, `proof: test_text_min_max_agree_with_postgresql`
  and `tests/functional/cases/postgresql/aggregates.yaml`. No golden plan:
  the golden schema has no text column, and adding one would change every
  golden plan's catalog version.

#### Memory of #904

No new structure escapes the statement's budget. Per-row values (a cast's
text, an evaluated key or DISTINCT value, its sort key, a `SET` value)
live in the step's arena and are released each row. A group's key is
charged by `bc_agg_group`, its decoded bytes per group step, a DISTINCT
value per (group, value), a text `MIN`/`MAX` by its held bytes as above.
A `GROUP BY` or `DISTINCT` of an expression has no streamed alternative,
so past the budget it is 54000, as `CONTRACT.md:311` lists.

#### Tests of #904 (planner, plan API and proof)

- `tests/physical_test.cpp`: `check` refuses a `Cast` of no cast, a
  streamed expression key, a `GroupKey` outside its places or past the
  keys, a jsonb, NUMERIC or CHAR expression key, a `SET` value of a pair
  `assigns` refuses or reading another table, an expression key over a derived
  relation's columns.
- `tests/search_test.cpp`: an expression key never streams over an index on
  a column key beside it; no choice point; `GroupKey` ordering sorts the
  groups and builds no `avoiding_ordered`; a constant key keeps the query
  grouped; an index covering an expression key's columns covers it.
- `tests/codegen_test.cpp` and golden plans (`tests/golden/*.sql|.c`): a cast
  in a select list, a `WHERE` and an `ORDER BY`, an integer narrowing
  through `bc_check_int`, a CHAR(n) to text trimming its view;
  `group_by_expression`, `group_by_constant`,
  `distinct_expression`, `count_distinct_expression` (evaluate-before-builder,
  the decode prologue, the slot fills); an `UPDATE` with expression `SET`
  items in column order, a range error on the table's id; a text `MAX` in
  a structure and a keyless stream with its holder.
- `tests/plan_api_types_test.cpp`, `tests/plan_api_test.cpp`: each cast
  helper's results and each SQLSTATE, message and DETAIL, NULL never
  reaching one, `INT64_MIN`, NaN, infinity, a scale of 18; each range
  error's class (`BC_C_RANGE` for an integer or DECIMAL target, on the
  object id given, `BC_E_DATA` otherwise); `bc_decimal_rescale` to each
  integer type; `bc_temporal_cast`'s 22008; an input helper over a budget
  smaller than its input failing 54000 before it parses; the text slot's
  order, NULL, replace, clear releasing its charge, a stale handle.
- `tests/plan_sort_key_test.cpp`: decoding mixed i64, bytes and f64 parts in
  order, and `BC_E_HANDLE` out of order.
- `tests/plan_alloc_faults_test.cpp`, per the fault-sweep rule in
  `tests/CLAUDE.md`: each arena-allocating cast helper and each input
  helper's charge for its temporaries (taken, released on success and on
  a failed parse), a structure with
  expression keys and DISTINCT expression values, and the text slot's
  every transition (first value, a longer replacement, a shorter one, a
  clear, a stream holder's group end), the sweep counting that each
  happened in a call an injected failure or a budget at each byte boundary
  then ended, and asserting the old value stays held and charged.
- Proof, `tests/proof/test_sql_machine.py` (gated on
  `BYTECASK_SQL_ORACLE`), text columns `COLLATE "C"`: draws casts of
  columns and accessors (integer, float, boolean, date and DECIMAL to and
  from text, with valid and invalid strings, compared on SQLSTATE where
  either raises); `GROUP BY` and `DISTINCT` of drawn expressions and of
  positions; `COUNT`/`SUM`/`AVG(DISTINCT expr)`; `UPDATE … SET` of drawn
  expressions with two failing items; `MIN`/`MAX` of text, varchar, char
  and `->>`, per group and over no rows. `tests/proof/oracle.py` gains the
  cast pairs. The keyless machine draws casts in filters, where both
  sides scan.

## Statements too deep for the stack

The parser, the binder, the search, codegen, TinyCC and libpg_query each
recurse once per level of a statement, and a plan keeps every value it
computes in one C frame. So a statement deep or long enough uses up the
stack of the thread it is given on, whose size is the caller's: 8 MiB for a
Linux main thread, less where a client sets it.

**It is refused, 54001 `stack depth limit exceeded`**, PostgreSQL's
SQLSTATE and message, with a HINT of its own (PostgreSQL's names
`max_stack_depth`, a setting the layer has none of). There is no fixed
number of levels: the limit is the stack, so a thread with a larger one
takes a deeper statement. Past some 10,000 levels libpg_query's grammar
refuses the text first, with PostgreSQL's 42601 `memory exhausted`.

`stack_left()` (`sql/stack.cppm`) says what a thread's stack has left, less
a reserve for the calls below a check: 512 KiB, as PostgreSQL keeps, or an
eighth of a stack smaller than 4 MiB, but never less than 64 KiB. The
longest chain of calls below a check takes some 42 KB in a debug build, so a
thread with a stack of 64 KiB or less is refused every statement. One of 128
KiB runs a point lookup and little more, in a release build too; from 160 KiB
on, only joins of over 30 tables are refused of what the functional suite
runs. A thread's
bounds are asked for once. For the main thread glibc reads them from
`/proc`, which fails while the process is out of file descriptors: until it
answers, `stack_left()` takes the thread to have 1 MiB below the first call,
and asks again at each one.

It cannot tell in two cases. On a stack that is not the thread's own, a
coroutine's, it says there is no limit. And a program that lowers its own
`RLIMIT_STACK` once its main thread has run a statement is still measured by
the old one.

Four kinds of code use the stack, and each has its check:

- **The layer's own walks.** `ast::check_stack()` throws when nothing is
  left. Every function that recurses once per level of a statement, or of
  its logical or physical plan, calls it first, however small its frame: a
  walk called at each level of another one starts where that one has used
  the stack. A logical expression is copied and compared by recursion too,
  so its base, `EachLevel`, checks there. Destructors check nothing: one
  takes less stack than the walk that built the value. Only a parsed
  statement is freed by another thread than the one that built it: the cache
  keeps it, for a DDL to bind again, until `close()`. `kept()`
  (`api/database.cppm`) notes the stack its parse took, and a thread with
  less left than that has another thread free it.
- **libpg_query and protobuf-c**, which write and read the parse tree by
  recursion that checks no limit. The nesting is counted before each is
  called: `nodes_nested` (`sql/parser.cppm`) gives the most the text's
  tokens can make, `messages_nested` what the packed tree has, and
  `blocks_in` (`sql/plpgsql.cppm`) the most blocks a procedure's body can
  hold. Each count times the stack one level takes, measured and rounded
  up, must fit. The counts are upper bounds, so a statement that would just
  fit can be refused. What nests in nothing is not counted: comments, the
  operands of one list, parentheses straight inside others, and each element
  of `CREATE SCHEMA`, a statement of its own. A chain of `AND`, or of `OR`,
  is one node around its operands, however long. A keyword may be a name:
  after a dot or `AS`, or as a label without `AS` (`SELECT 1 case`). So a
  `CASE` with no `END` where its brackets end was one, and what followed it
  is counted in what is around it.
- **TinyCC's parser**, which recurses per bracket of the plan's text.
  `TccPlan::build` counts the brackets, and codegen refuses a block deeper
  than that before it prints the rest (`Writer::open`). A procedure's
  `ELSIF` is a block beside the one before it, not in its `else`, so any
  number of them is one level.
- **The plan's frame**, which grows with the statement's length, not its
  depth. Each row of `VALUES` takes 48 bytes in a plain `INSERT`, and 128 to
  640 in one with `ON CONFLICT DO UPDATE` or `RETURNING`, by its columns: on
  an 8 MiB stack, about 160,000 plain rows, or 12,000 to 60,000 of the
  others. A `CHECK` that compares a `TEXT` column adds some 90 bytes a row.
  TinyCC does not say what a function takes, so
  its package is built with one function more, `tcc_frame_bytes()`
  (`xmake.lua` has the patch, and the package's build fails if the patch no
  longer applies). `TccPlan::fn()` compares that with the stack of the
  thread about to call the plan: a cached plan may run on another thread
  than the one that compiled it.

**A plan's text is at most 128 MiB** (`Writer::kMostText`), 54001 past it:
it takes up to eight times its size in memory until it is compiled. A short
statement can ask for any amount, since a `LEFT JOIN` prints what reads its
rows twice, once for a match and once for the row without one: 20 of them
would be a gigabyte, and 13 to 16 are refused, the fewer the more columns are
selected. Only one that looks the joined table up by its whole primary key
prints it once; a `UNIQUE` column's does not. An `INSERT` prints each row, and
a `CHECK` is code of its own there: a range of an `INTEGER` column takes some
700 bytes a row, so a table with 24 of those takes 7,600 rows in a statement,
or 3,700 with `ON CONFLICT DO UPDATE`, and one with 9 takes 20,000 or 9,700.

**A statement repeats a bounded number of expressions** (`ast::Repeats`),
54001 past it. The text's limit is checked while the plan is printed, after
the trees it is printed from exist, and a short statement can ask for any
amount of those too. The parser and the binder each count what they copy
before they copy it, a column or a constant alone as nothing:

- **The parser, 524,288:** `IN` copies its left side into the comparison with
  each value. All of it is bound and planned as well, and a gigabyte in all.
- **The binder, 2,097,152:** a query over a view copies the view's item for
  each reference to it, so ten views that each name an item of the one below
  twice copy the first 1,024 times. A view is expanded whole, whatever the
  query names of it, and what it does not name is never planned: a report of
  six views over each other, of 72 columns, copies 530,000 for a query of one
  column and takes 0.4 s. An enum cast to text counts ten for each of its
  labels, a `WHEN` each, since an `IN` repeats those too.

A name or a position in `ORDER BY` or `GROUP BY` stands for a copy of its
item. A key given again is dropped, as PostgreSQL drops it (`KeysSeen`,
`sql/parser.cppm`), so each item is copied at most twice.

The tests (`tests/stack_depth_test.cpp`) run each recursive shape of
statement on small stacks at depths around the one where it stops running.
A walk without its check kills the test binary.

**A value tested several times is computed once.** `NULLIF(x, y)` reads `x`
in its comparison and as its result, and `CASE x WHEN …` once per `WHEN`.
PostgreSQL evaluates `x` once. The logical tree has `Let`, a value and a
body, and `Local`, the value of the nearest `Let` around it: the binder
binds `x` once and builds `Let(x, CASE WHEN Local = y THEN NULL ELSE Local
END)`. Codegen holds the value in a C local. So `NULLIF(random(1, 3), 2)`
is never 2, and nested `NULLIF`s take work in proportion to their depth,
not 2 to its power. A tested column, parameter or constant needs no `Let`:
reading it again gives the same value. An enum expression cast to text, a
`CASE` over its labels, is bound the same way. Nor does a value no `Local` reads,
each `WHEN` folded to NULL: it is not evaluated, as PostgreSQL drops such a
`WHEN`.

## Memory

**One memory budget per statement, charged the way the work budget is**
(owner, 2026-10-23), 64 MiB by default and configurable per database
(*Decisions*, 7). It replaced the arena's size and the byte bound each
blocking structure declared at open. PostgreSQL's `work_mem` is per
operator, so a plan with several sorts can use several times the setting;
one number per statement is simpler to state and to enforce.

**What is charged.** Every byte the plan API allocates for the statement:
keys and rows it builds or reads; the contents of sorters, hash tables and
aggregate groups; pinned values; the result rows it buffers; and the write
set, what the statement keeps until commit, or in a transaction until it
ends, when it moves to the transaction's own bound (`plan_api_design.md`,
*The write set is statement memory*). So a bulk write is bounded by the
budget like any other statement. It counts fixed amounts, not what the
allocator reports, so the accounting is deterministic and the
allocation-fault sweep can test it: scratch copies, results and structure
entries are charged the bytes requested plus a fixed amount per node; the
write set a conservative bound, each buffer at its capacity plus
`kAllocBytes`, each slot at twice its size, each node in full
(`plan_api_design.md`).

**Ownership decides what is held.** A view returned inside a loop lives
until that loop's next step, unless it is pinned or added to a structure:
a key built for one probe, an inner row and a group key all go when the
outer row moves on (#551). What outlives a step: pins, the contents of
blocking structures, result rows and the write set. The API marks the arena
per loop level (`plan_api_design.md`, *A loop's step owns what it
allocates*). Streaming operators therefore use memory bounded by the depth
of the pipeline, not by the number of rows; only pipeline breakers, results
and writes grow.

**Past the budget, an error, never a spill.** SQLSTATE 54000
(`program_limit_exceeded`), a limit the layer sets, not the machine running
out (*Decisions*, 8). PostgreSQL spills sorts and hashes to disk instead: a
known difference, listed in the contract. Spilling (an external sort, a
partitioned hash join) is a separate design for when a workload needs it.

**The planner uses the budget.** The search is given the statement's
budget (`bc_budget::max_bytes`). Where another plan avoids a sort, a hash
build or a structure of groups, the structure's size is an unknown count,
and the two plans are a choice point (*Choosing at run time*): the count of
the range the structure's input reads, a full scan's the whole table
(`bc_count_range` over `bc_empty` and `bc_empty`), limited to a count past
which the structure may not fit; below it the structure, from it the other
plan. The filters only make the count an upper bound on the rows held. No
count read at compile time decides it, so a plan compiled while its table
was small still answers once the table has grown. The first plan's branch
holds the structure; the choice point is over the whole plan, and checked
as reading the same tables in both branches.

Each threshold is `least_past(max_bytes, fixed, per row)`: (`max_bytes` −
fixed) / per row + 1, 0 for a budget under the fixed amount. Per row it
counts the least the API can charge: a row at least `least_row_bytes` (its
header, bitmap and fixed columns in the smallest layout its table's rows
may have), a key part at least `least_part_bytes` (its marker where it may
be NULL, else the marker and its least value: 8 bytes for an integer, 1 for
a BOOLEAN, 2 for an empty string). So a structure under the count fits
whenever its rows and keys are no larger than those bounds. Where it counts
a key per row, as if no two rows shared one, it is conservative: where rows
share keys, groups or values, it switches at fewer rows than would fail,
never at more.
- **A sort** of a plan of one table, where another plan of it gives the
  `ORDER BY`: fixed `kSorterBytes` (192), per row `kSortEntryBytes` (128).
  The other plan is the cheapest that gives the order, which may be a full
  scan of an index, and may cover. None under a `LIMIT` the budget holds.
  `SELECT k FROM w WHERE y >= $1 ORDER BY x`, an index on x, compiled at 10
  rows under 100,000 bytes: the full scan, filtered and sorted, costs 10 +
  3.3 × 1.5, less than the index's 2 × 10, and the plan counts `w` against
  780 when it runs.
- **A hash join** where another plan of the statement avoids the hash
  table: fixed `kHashBytes` (192), per row `kHashEntryBytes` (240), the row
  and its key. The other plan is the cheapest without a hash join, found
  once per statement and only where some plan has one, sorted where the
  statement's order needs it. `SELECT u.k FROM t, u WHERE t.name = $1 AND
  u.v = t.qty`, t at 40 rows and u at 100, under 10,000 bytes: the hash join
  built on t's range costs 8 + 4 × 1.3 + 100 + 40; a row of t holds at least
  36 bytes and a key 9, so the plan counts that range against 35. A sorted
  probe side, or a sort above the join, is not a choice by the budget. A
  plan holds one hash table (*Joins of several tables*); the joins above or
  below it in a join of three tables or more are streams, and both plans of
  the choice read the same tables.
- **A structure of groups** over one table's range, where a streamed plan
  avoids it: fixed `kAggBytes` and a byte per slot, `kHashBytes` per table
  whose rows its groups hold, `kAggBytes` + 1 per column with `DISTINCT` aggregates, and
  `kSorterBytes` where it sorts its groups; per row, as if each started a
  group and gave each `DISTINCT` column a new value, what `bc_agg_group`,
  `bc_hash_put` and `bc_sorter_add` charge: the group's key,
  `kGroupEntryBytes` and `kAggSlotBytes` per slot; per `MIN` or `MAX` of
  text or an array and per `array_agg`, `kAggHeldBytes`, an `array_agg`'s
  element 8 more (their vector's block is fixed); per held table its row,
  `kHashEntryBytes` and the group's key; per `DISTINCT` column a key of the
  group's key, as a byte-string part, and the value's part,
  `kGroupEntryBytes` and one slot; in a sort the sort key, the group's key
  as payload and `kSortEntryBytes`. The other plan is the cheapest streamed
  plan that is not a hash join, compared by the cost of the plan the choice
  point builds, which takes no choice point of its own. `SELECT a,
  count(*) FROM g WHERE k < $1 GROUP BY a` under 10,000 bytes: 322 fixed
  and 233 per row, so k's range counts against 42; `SELECT a,
  count(DISTINCT v) …`: 644 fixed and per row 281 for the group and 195 for
  a value, against 20.

A structure known not to fit (a budget under its fixed amount) or a range
of at most one row, where one row may not fit, is left out where another
plan avoids it; one known to fit takes no choice point. Where nothing
avoids it, it runs, and past the budget fails with 54000.

**Not covered.** Memory across statements and sessions, a global cap,
belongs with the thread-model design, and so does the result buffer.
Results are buffered until the plan returns, because plans are effect-free
until commit, so a large result set counts against the budget. Streaming
results to the client is part of the transport design.

## What the plan API gained and lost

- **Lost:** the `bytes` argument of `bc_sorter_open`, `bc_hash_open` and
  `bc_agg_open`; `bc_ctx_new`'s `arena_bytes`, now a memory field in
  `bc_budget`, beside `max_reads`.
- **Gained:** the lifetime rule above; working `bc_sorter_*` and
  `bc_hash_*` calls and aggregate slots, which `bc_plan.h` declared and
  which set `BC_E_HANDLE` until slices 4 and 5 built them
  (`plan_api_design.md`, revision 8); a `keep` argument for
  `bc_sorter_open`, where 0 keeps every entry: a top-n sorter holds at most
  the first n in sort order, and an entry that sorts after the n held is
  not copied; `bc_sorter_nth`; and `bc_agg_clear`, which drops every group
  and releases its bytes, for a stream's `COUNT(DISTINCT)`.

Plans are only ever ours and are regenerated from SQL, so changing these
signatures broke no stored plan.

## Filters on DOUBLE and REAL columns

A comparison on a DOUBLE PRECISION or REAL column that no key takes is a
filter, of the row's value: in a `WHERE`, an `ON`, a predicate, a join's
pairs, an outer join's match and a `HAVING` (a grouped REAL or DOUBLE PRECISION column, or
`SUM`, `MIN` or `MAX` of a DOUBLE PRECISION one: those aggregates of a REAL
are refused). Codegen prints it as `bc_cmp_f64(a, b) op 0`, which
is PostgreSQL's `float8_cmp_internal`: `-0.0` equals `0.0`, NaN equals NaN
and is above every other value, `+inf` included; one `compare_text` helper
prints it for a filter, a predicate, a `HAVING` and a comparison as a value.
`compare_text` takes the operands' SQL types: an integer beside a float, two
columns of one table (*The pipeline*), is cast to double, PostgreSQL's cast
to float8. `physical::check` takes two columns of one physical type or an
integer with a float, and of one `DECIMAL` scale: the comparison does not
rescale, so the binder refuses two scales.
A key range compares in the same order, as the key encoding writes `-0.0`
as `0.0` and every NaN as one, so a key and a filter agree.

What stays out: a DOUBLE as a hash key (*Hash joins*), and a DOUBLE read
from a key (a covering scan reads its row: the key's `-0.0` is `0.0` and its
NaN canonical). A REAL compares the float its operand rounds to, as
PostgreSQL types the operand float4: the binder rounds a constant
(`Binder::fixed`), and the API a `$n` compared with a REAL column
(`Database::plan_params`), so `real_col = $1` with `$1 = 0.1` matches the
row written with 0.1. A subquery's set (`bc_sub_has_f64`) keys `-0.0` as
`0.0` and every NaN as one, the same equality.

## What the search refuses

Every statement of the dialect has a plan: every table has a full scan, a
join a nested loop, and every conjunct no key takes is a filter, a DOUBLE
or REAL one included (*Filters on DOUBLE and REAL columns*). The search
keeps no failed plans.

The planner's refusal is a `FeatureNotSupported`, SQLSTATE 0A000, whose message
starts `no plan:`, raised after binding and before anything runs. It
carries no position: the search works on the logical plan, which keeps
none. A logical plan the search can't use, which today's binder never
builds, is refused the same way, never with another exception and never
with uncompilable C:
- an operator where the search plans another (`no plan: a Filter over a
  Filter where the search plans a table`, `an Empty where …`, `… where the
  search plans an Aggregate`);
- a conjunct of a shape no binder builds (`no plan: a conjunct on <table>
  compares two columns outside a join` (a column of another table on a
  table's `Filter`), `a join conjunct that does not compare a column of
  each side`, `a conjunct that reads no column` left above a Join, `a
  predicate (…) that reads no column` in a Join's predicate); any other
  conjunct `use_of` does not take is a filter (*Expression filters (stage
  P)*);
  a table read twice with no instance for each use; a left outer join whose
  right side holds an outer join; more than 32 tables;
- a result column that is not an expression of columns of the statement's
  tables; an aggregate, `GROUP BY` or `ORDER BY` column that is not a
  column of them; an output or `ORDER BY` key not grouped; a
  `HAVING` conjunct that does not compare a grouped column or an aggregate
  with a parameter;
- a derived relation of one group whose view query's every plan may end
  before it reads, or whose `WHERE` compares a column with other than a
  parameter, a constant or a column and is no evaluated filter (*Derived
  relations*).

A table no key reaches, an `ORDER BY` no index gives, an `ORDER BY` on a
join, any NULL placement, a join no key reaches and an `ORDER BY` over a
plan of two loops are planned.

## Tests

- **Golden plans** (`tests/golden/`, `golden_test`). Every TPROC-C
  statement and each fixture statement has its plan text; a golden diff
  shows every plan a change moves, and each is explained in its PR. Slice 1
  regenerated every MVP plan byte for byte, so the new pipeline started at
  the MVP's reads. The fixture covers choice points (`choice_*`,
  `no_choice_under_limit`), full scans (`full_scan*`, `update_full_scan`,
  `delete_full_scan`), orders and sorts (`order_full_index`,
  `order_read_once`, `sort_parts`, `sort_top_n`, `sort_full_scan`,
  `sort_double`, `sort_join`, `sort_read_once`, `sort_cross_join`,
  `sort_keys_alone`), hash joins (`hash_join`, `hash_join_two_keys`,
  `hash_join_limit`, `hash_join_limit_zero`, `hash_join_sorted`,
  `hash_join_sorted_both`, `hash_join_sorted_null_key`,
  `hash_join_distinct`, `nested_loop_limit`), aggregates from the keys
  (`min_first_key`, `max_last_key`, `aggregates_from_keys`,
  `min_loop_nullable`, `min_desc_covering`, `max_desc_part`) and `GROUP BY`
  (`group_by_hash`, `group_by_stream`, `group_by_stream_limit`,
  `group_by_held_row`, `group_by_having`, `group_by_sorted`,
  `group_by_distinct`, `group_by_join`, `group_by_double`,
  `group_by_dependent`, `group_by_dependent_held`, `aggregates_ungrouped`)
  and set operations (`set_union_distinct`, `set_union_all_limit`,
  `set_union_all_scan_limit`, `set_except_all`, `set_intersect_double`,
  `set_precedence`, `set_subquery`) and joins of several tables
  (`join_three_tables`, `join_self`, `join_left_chain`, `join_less_than`,
  `join_not_equal`).
- **Alternatives agree.** `search_all` returns every plan the search
  costed, none pruned, cheapest first. `generate_alternatives` prints each
  once per combination of its choice points' branches, 2^k for k choice
  points, k at most 4, its thresholds overridden
  (`physical::override_thresholds`, one per choice point: INT64_MAX takes
  the first plan, 0 the second). `Database::alternatives_for_testing` (the
  test build) runs each on its own snapshot. The proof machine runs them
  after every `SELECT`, aggregate, join and `GROUP BY` it compares with
  PostgreSQL, in autocommit, and checks each plan's rows as it checks the
  layer's; an embedded-API test does the same in C++. This catches a wrong
  rewrite or a wrong access path without a reference result, and runs both
  branches of every choice point.
- **The search** (`search_test`) with fixed counts: the join order; `COUNT`
  from the keys or by a loop; a plan in the `ORDER BY`'s order against a
  cheaper one sorted, and a `LIMIT`; a point lookup against a unique
  index's entry, a covering scan against a fetching one; a table read once,
  covering, filtered by the join's conjuncts; a refusal naming the failure
  of a plan of every table; a choice point's threshold, and none where one
  range lies inside the other, under a `LIMIT` its first entry ends, at a
  unique index or a point lookup, or where two costs cross more than once;
  full scans; a hash join against the nested loop, its build side, a
  sorted probe side, sorters per loop and their access; a structure against
  a stream, a key the `WHERE` makes constant, a dependent column, a BOOLEAN
  key; the choice by the budget for a sort, a hash join and a structure, its
  threshold, left out where known not to fit, a grouped hash join's choice;
  `COUNT(*)`, `MIN` and `MAX` from the keys, a lone `MIN` and a lone `MAX`
  by one route, and a loop where they don't apply; under `LIMIT 0` no plan
  reads anything; joins of three tables in any order, one hash table at
  most, a chain of left joins in `FROM` order with a row of NULLs for each,
  a predicate over two tables filtering where the last is read, and the
  constants of a table's two instances. Every plan the tests cost passes
  `check` in every combination of its branches.
- **`physical::check`** (`physical_test`): each refusal of *The physical
  plan and codegen*, with a plan that passes beside it; among them a plan of
  two hash joins, and a predicate over two tables read outside the loops that
  hold their rows, and a
  `KeyAggregates` of a nullable argument whose range starts at the NULLs
  (no range, a full scan's, an upper bound alone, the NULL part itself),
  and of an argument not held as `I64`.
- **Codegen** (`codegen_test`): bound forms, writes of many rows, `MIN`
  from its first entry past the NULLs or by a loop as one group, `SUM` by a
  loop, `DOUBLE` columns read from rows and compared by `bc_cmp_f64`,
  refusals with their messages, and `FOR UPDATE`.
- **The budget at run time** (`api_transaction_test`): a sort compiled at
  10 rows under 64 KiB, run at 1,000, takes the index in its order; a hash
  join compiled at 20 rows of its build side counts its range by its rows'
  and keys' least bytes, reads the other table once per row past it, and
  its forced branch fails with 54000; a structure compiled at 10 rows, run
  at 2,000 groups, takes the stream, and grouped by a column no index
  orders fails with 54000; a streamed `COUNT(DISTINCT)` of 2,000 groups
  runs under 64 KiB. A statement past the budget fails with 54000 and
  leaves nothing behind; a join over many outer rows stays within a small
  budget (#551).
- **The allocation-fault sweep** fails each allocation of compiled sorted,
  hash join and grouped plans in turn (`embedded API: an allocation failure
  in a sorted plan`, `… in a hash join plan`, `… in a grouped plan is
  BC_E_MEMORY or its rows`).
- **The proof machine against PostgreSQL** generates full scans, `UPDATE`
  and `DELETE` over them; `ORDER BY` on any columns, mixed directions,
  `NULLS FIRST`/`LAST` and `LIMIT`; NaN and infinities, compared as
  PostgreSQL orders them; joins by key, read once (`join_read_once`,
  `join_read_once_on_keys`) and with no key (`join_no_key`), with
  `insert_a_match` putting NULLs and duplicates in join columns; `GROUP BY`
  of one or two columns of any type, every aggregate, `HAVING` of keys and
  aggregates, a `HAVING` reusing the `WHERE`'s `$n` on an integral column,
  a `NUMERIC(18, 0)` among them (`having_reuses_a_parameter`); no `GROUP
  BY` with several aggregates; and grouped joins (`group_by`,
  `group_by_join`). Every statement it draws is planned: a planner refusal
  fails the step. A DOUBLE or REAL is filtered on as any column is
  (`test_filters_on_double_and_real_agree_with_postgresql`: NaN, `-0.0`,
  infinities and a REAL's rounded `$n`, by key, by filter, joined and
  grouped).
  Fixed cases: `test_joins_of_several_tables_with_themselves_and_on_any_comparison`
  (three or more tables, a table with itself, any comparison, a chain of
  left joins, through the layer, the server and every costed plan), `test_both_plans_of_a_choice_point_agree`,
  `test_hash_joins`, `test_group_by`,
  `test_a_grouped_hash_join_and_its_other_plan_both_order_the_groups`,
  `test_a_having_parameter_typed_by_the_where`.
- **The harness** (`sql_layer_tprocc`, 2 warehouses, 4 threads, 30 s): the
  consistency conditions hold after the run and in `check`, and its
  statements' plans are the golden ones.
- **`AVG`**: `average_text` against PostgreSQL's digits, `bc_num_quotient`
  and `bc_emit_num` through the plan API (one `BC_T_NUM` column), and
  through the API and the server's text.

## Slices

Each slice was one PR, or a few, with its tests.
1. **The new pipeline at parity.** The logical plan, the rewrites, a search
   with only the MVP's paths, the physical plan and produce/consume
   codegen; every MVP plan unchanged; the old IR, planner and codegen
   removed in the same PR.
2. **Costs and choices.** The cost model, cardinalities from
   `bc_count_range`, interesting orders and choice points.
3. **Memory.** The statement budget, the lifetime rule, and #551.
4. **Sorts and full scans.** `bc_sorter_*`, and #533's refusals lifted.
5. **Hash joins and `GROUP BY`**, with `HAVING`, `MAX`, `AVG` and several
   aggregates in one select list.

The rest of the dialect stays in #534: aliases of a join and of columns,
expressions, correlated subqueries beyond *Subqueries*' slice,
`FULL JOIN` but as the whole `FROM` (*FULL JOIN*), `FOR UPDATE` on joins, and `EXPLAIN`. The serializable guards,
the plan cache and procedures (#495) keep their own designs.

## Decisions

The owner's answers in the planner discussion (2026-10-23):
1. A logical algebra after binding: the operators above.
2. A small fixed set of rewrites: constant folding, predicate pushdown,
   projection pruning.
3. System R-style bottom-up search with interesting orders.
4. Produce/consume code generation (Neumann, VLDB 2011).
5. Choosing at run time with `bc_count_range` for choices that depend on
   `$n`: one compiled plan per statement, with no re-planning.
6. One memory budget per statement, with per-row storage released per loop
   step, and an error past the budget rather than a spill.

The owner's answers to the open questions (2026-10-24):
7. **The default memory budget** is 64 MiB per statement, configurable per
   database.
8. **Past the budget, SQLSTATE 54000** (`program_limit_exceeded`): a limit
   the layer sets, not the machine running out of memory.
9. **The cost weights** (the per-row weight of a sort or hash build, and the
   fixed selectivities) are measured once on the harness and stated here:
   *The cost model*, *The constants, measured*.
10. **No recompiling when counts age**, until a workload shows a plan going
    stale.
11. **At most 4 choice points per plan.**

The owner's, 2026-11-18:
12. **Joins of up to 32 tables, every order tried up to 12, `FROM` order
    beyond** (*Joins of several tables*); a 33rd table is 0A000.
