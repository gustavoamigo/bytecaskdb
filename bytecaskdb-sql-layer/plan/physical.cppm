// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// physical.cppm — the physical plan (docs/planner_design.md, *The physical
// plan and codegen*): a tree of operators the search (search.cppm) builds
// and codegen (codegen.cppm) prints, each with its produce and consume.
// Every id, type and constant name the printer needs is here, so it never
// reads the catalog.
//
// The operators are Empty, the access paths, the joins (an index nested
// loop, a nested loop and a hash join), the choice points, Filter, Sort,
// Limit, Aggregate, GroupAggregate, Derived and the sinks: Emit for result rows,
// GroupEmit for a GroupAggregate's, Insert, Update, Delete. check()
// enforces what the types can't express.

module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.sql.physical;

export import bytecask.sql.logical;
import bytecask.sql.text;
import bytecask.sql.tsearch;

export namespace bytecask::sql::physical {

using logical::ColumnRef;
using logical::Expr;
using Op = ast::Compare::Op;

// One end of a scan, in key order, on the part after the prefix: open (the
// prefix's first or last entry), a value's key part (a parameter, or $n ± k),
// or the key part that holds NULL; as is, or its successor.
struct KeyBound {
  enum class Kind { Open, Value, NullPart };
  Kind kind{Kind::Open};
  std::optional<Expr> value;  // Value
  bool successor{false};

  friend auto operator==(const KeyBound&, const KeyBound&) -> bool = default;
};

struct Range {
  KeyBound lo, hi;
};

using ScanRest = std::variant<std::monostate, Range>;

// Whether a scan starts at its part's NULLs, ASC's first entries: its low
// end is open (a prefix alone, or no lower bound) or the NULL part as is.
[[nodiscard]] auto starts_at_nulls(const ScanRest& rest) -> bool {
  const auto* r = std::get_if<Range>(&rest);
  return r == nullptr || r->lo.kind == KeyBound::Kind::Open ||
         (r->lo.kind == KeyBound::Kind::NullPart && !r->lo.successor);
}

// `rest` started past its part's NULLs, at the NULL part's successor, where
// it starts at them; its high end kept. What MIN or MAX of a nullable part
// from the keys reads (KeyAggregates).
[[nodiscard]] auto past_nulls(ScanRest rest) -> ScanRest {
  if (!starts_at_nulls(rest)) return rest;
  auto r = std::holds_alternative<Range>(rest) ? std::get<Range>(rest) : Range{};
  r.lo = {KeyBound::Kind::NullPart, std::nullopt, true};
  return r;
}

// No rows, and nothing read: the input a conjunct always false leaves.
struct Empty {};

// One row of no columns, and nothing read: a SELECT without FROM's.
struct OneRow {};

// The whole primary key by equality, each part a parameter: at most one row.
struct PointGet {
  std::uint32_t table{0};
  std::vector<Expr> key;
  bool for_update{false};  // each row returned is guarded unchanged
};

// A scan of the table's primary key or of one of its indexes: every entry
// under an equality prefix of parameters, or a range of entries after it;
// forward, or in reverse. A full scan has no prefix and a range open at
// both ends.
struct Scan {
  std::uint32_t table{0};
  std::uint32_t object{0};                   // the table, or one of its indexes
  std::vector<Expr> prefix;                  // the equality prefix's parameters, in key order
  ScanRest rest;  // nothing more, or a range
  bool reverse{false};
  bool covering{false};    // every column read comes from the entry's key
  bool for_update{false};  // each row returned is guarded unchanged: never a covering scan
};

// An ordered scan whose first ordered part is a nullable ASC part: the key
// order puts its NULLs first, PostgreSQL last for ASC and first for DESC.
// So two ranges: `present`, the part's values (a Range from past the NULL
// part), and the NULL part. Forward: the values, then the NULLs; with
// present.reverse (DESC), the NULLs reversed, then the values reversed.
struct NullSplitScan {
  Scan present;
};

// COUNT answered from the keys: bc_count_range over the scan's range, which
// holds one entry per row counted. An access path that also produces the
// aggregate's row.
struct CountRange {
  Scan scan;
  bool emits{true};  // false under LIMIT 0
};

// Aggregates of one group of every row answered from a range's keys
// alone, `outputs` in the select list's order: COUNT(*) the count of
// `counted`'s range; MIN the first entry of `values`, `arg` being the ASC
// part after its prefix and its range starting past that part's NULLs; MAX
// its last, the first of the same range scanned in reverse. `values` is
// `counted` but for that start, and `arg`, held as an int64_t, is set where
// a MIN or MAX reads it.
struct KeyAggregates {
  Scan counted;
  Scan values;
  std::optional<ColumnRef> arg;
  std::vector<Expr> outputs;
  bool emits{true};  // false under LIMIT 0
};

struct Node;
using NodePtr = std::unique_ptr<Node>;

// An index nested loop: for each outer row, the inner table's row named by
// its whole primary key, each part a parameter or a column of the outer row.
// An outer row whose key column is NULL, or with no inner row, joins nothing.
// Left outer: it joins the inner row where there is one and every conjunct
// of `match` holds of the pair, and else a row of the inner table's NULLs
// (bc_null_row); a NULL key part, parameter or column, matches no row.
struct IndexJoin {
  NodePtr outer;
  std::uint32_t inner{0};
  std::vector<Expr> inner_key;  // in the inner primary key's order
  bool left_outer{false};
  std::vector<Expr> match;  // left outer: the conjuncts that make a pair; empty otherwise
};

// A nested loop whose inner side reads parameters alone: for each outer row,
// every row of the inner scan, under the filters on its own table and the
// join's, which compare its columns with the outer side's. Under an outer
// side of at most one row (a point lookup and lookups by key) the inner
// side is read at most once; under any other, once per outer row.
// Left outer: an outer row the inner side gives no row for, its filters
// the join's ON, is joined once to the inner table's NULLs (bc_null_row);
// where a parameter of `guard` is NULL the inner side gives none, as an
// inner join's plan checks before it reads anything.
struct NestedLoop {
  NodePtr outer;
  NodePtr inner;
  bool left_outer{false};
  std::vector<std::uint32_t> guard;  // left outer: the inner side's compared parameters
};

// One part of a hash join's key: a column of the build side's table and the
// probe side's column it equals, of one physical type, never a DOUBLE.
struct HashKey {
  ColumnRef build;
  ColumnRef probe;
};

// A hash join, a pipeline breaker: every row of `build` is put in a hash
// table (bc_hash_*) under the key of its `keys` columns, then for each row of
// `probe`, every row put under the same key. The key is built with
// bc_sort_key_* from the columns' values, so equal values give equal bytes;
// a row with a NULL key column is neither put nor probed, as `=` never holds
// for NULL. The build side reads one table in one loop, `held`, whose row the
// hash table holds; the probe side is any plan, and its order is the join's.
struct HashJoin {
  NodePtr build;
  NodePtr probe;
  std::vector<HashKey> keys;
  std::uint32_t held{0};
};

// A choice point (docs/planner_design.md, *Choosing at run time*): one
// table's rows by one of two plans, picked when the plan runs by
// bc_count_range over the first one's range, limited to the threshold. A
// count below it takes the first, `below`; one that reaches it, the second.
// Each is a scan under its filters, or such a scan sorted: the choice by the
// memory budget between a sort and a scan in the ORDER BY's order. Or, for
// the choice by the budget between a hash join and a plan without one, the
// hash join, counted by its build side's range, and the other plan of the
// same tables. A threshold of 0 always takes the second, and INT64_MAX the
// first (override_thresholds).
struct Choice {
  Scan counted;  // the range counted: the first plan's, its whole prefix for a NULL split
  std::int64_t threshold{0};
  NodePtr below;
  NodePtr at_or_above;
};

// The rows every conjunct holds for, run as soon as the row is read, in
// the order of `conjuncts`: a row stops at the first that is not true, and
// is tried against none after it. NULL on either side of a comparison
// rejects the row. A DOUBLE or REAL compares in PostgreSQL's float8 order,
// the row's value, never a key's.
struct Filter {
  NodePtr input;
  std::vector<Expr> conjuncts;
};

// $n ± k as the plan computes it once, before anything is read (Computed):
// an INTEGER Add or Sub of a parameter and a constant. The one test of the
// shape, shared by the search, the checker and codegen.
[[nodiscard]] inline auto is_computed(const Expr& e) -> bool {
  return (e.kind == Expr::Kind::Add || e.kind == Expr::Kind::Sub) && e.type.kind == SqlKind::Integer && e.args.size() == 2 &&
         e.args[0].kind == Expr::Kind::Param && e.args[1].kind == Expr::Kind::Const;
}

// Whether comparison c is a column against what a key may take and truth
// prints: a parameter of the column's type (or, a subquery's value or an
// outer row's column, a wider integer, which bounds no key), $n ± k of
// it, or another column of a type the comparison relates without
// rescaling. Any other comparison is evaluated (evaluated), never a key's
// bound: `d > $1::int` reads the parameter as an INTEGER and compares it
// with the DECIMAL at the DECIMAL's scale.
[[nodiscard]] inline auto column_compare(const Expr& c) -> bool {
  if (c.kind != Expr::Kind::Compare || c.args.size() != 2 || c.args[0].kind != Expr::Kind::Column) return false;
  const auto& col = c.args[0];
  const auto& o = c.args[1];
  auto integer = [](SqlType t) { return t.kind == SqlKind::SmallInt || t.kind == SqlKind::Integer || t.kind == SqlKind::BigInt; };
  switch (o.kind) {
    case Expr::Kind::Param:
      return o.type == col.type || (integer(o.type) && integer(col.type) &&
                                    key_part_of(o.type, false, false).width > key_part_of(col.type, false, false).width);
    case Expr::Kind::Add:
    case Expr::Kind::Sub: return is_computed(o) && o.type == col.type;
    case Expr::Kind::Column: {
      auto number = [](PhysType t) { return t == PhysType::I64 || t == PhysType::F64; };
      auto x = col.col.type;
      auto y = o.col.type;
      return (x == y || (number(x) && number(y))) && decimal_scale(col.type) == decimal_scale(o.type);
    }
    case Expr::Kind::Const:
    case Expr::Kind::Mul:
    case Expr::Kind::Div:
    case Expr::Kind::Compare:
    case Expr::Kind::Aggregate:
    case Expr::Kind::And:
    case Expr::Kind::Or:
    case Expr::Kind::Not:
    case Expr::Kind::IsNull:
    case Expr::Kind::Like:
    case Expr::Kind::Truth:
    case Expr::Kind::InSet:
    case Expr::Kind::Case:
    case Expr::Kind::Coalesce:
    case Expr::Kind::Concat:
    case Expr::Kind::Substr:
    case Expr::Kind::TextFn:
    case Expr::Kind::Extract:
    case Expr::Kind::Cast:
    case Expr::Kind::Jsonb:
    case Expr::Kind::Array:
    case Expr::Kind::ArrayAny:
    case Expr::Kind::ArrayFn:
    case Expr::Kind::Search:
    case Expr::Kind::GroupKey:
    case Expr::Kind::Mod:
    case Expr::Kind::Neg:
    case Expr::Kind::Abs:
    case Expr::Kind::Random: break;
  }
  return false;
}

// Whether truth prints e as one C condition: a comparison column_compare
// takes ($n ± k only as a conjunct of its own, `top`), IS NULL of a column,
// a text column LIKE parameters, a subquery's Truth or InSet of a column, a
// folded constant, and AND, OR and NOT of these.
[[nodiscard]] inline auto truth_prints(const Expr& e, bool top) -> bool {
  auto column = [](const Expr& x) { return x.kind == Expr::Kind::Column; };
  switch (e.kind) {
    case Expr::Kind::And:
    case Expr::Kind::Or:
    case Expr::Kind::Not: return std::ranges::all_of(e.args, [](const Expr& a) { return truth_prints(a, false); });
    case Expr::Kind::IsNull: return e.args.size() == 1 && column(e.args[0]);
    case Expr::Kind::Like:
      return e.args.size() >= 2 && column(e.args[0]) && e.args[0].col.type == PhysType::Bytes &&
             std::ranges::all_of(e.args.begin() + 1, e.args.end(), [](const Expr& a) { return a.kind == Expr::Kind::Param; });
    case Expr::Kind::InSet: return e.args.size() == 1 && column(e.args[0]);
    case Expr::Kind::Truth:
    case Expr::Kind::Const: return true;
    case Expr::Kind::Compare: return column_compare(e) && (top || !is_computed(e.args[1]));
    case Expr::Kind::Column:
    case Expr::Kind::Param:
    case Expr::Kind::Add:
    case Expr::Kind::Sub:
    case Expr::Kind::Mul:
    case Expr::Kind::Div:
    case Expr::Kind::Aggregate:
    case Expr::Kind::Case:
    case Expr::Kind::Coalesce:
    case Expr::Kind::Concat:
    case Expr::Kind::Substr:
    case Expr::Kind::TextFn:
    case Expr::Kind::Extract:
    case Expr::Kind::Cast:
    case Expr::Kind::Jsonb:
    case Expr::Kind::Array:
    case Expr::Kind::ArrayAny:
    case Expr::Kind::ArrayFn:
    case Expr::Kind::Search:
    case Expr::Kind::GroupKey:
    case Expr::Kind::Mod:
    case Expr::Kind::Neg:
    case Expr::Kind::Abs:
    case Expr::Kind::Random: break;
  }
  return false;
}

// Whether codegen prints conjunct c by eval, the select list's evaluator,
// as statements before its test, rather than as truth's condition: every
// conjunct truth_prints does not take. The search, the checker and codegen
// all ask this, so they never disagree on how a conjunct is printed.
[[nodiscard]] inline auto evaluated(const Expr& c) -> bool { return !truth_prints(c, true); }

// A result column that is an expression over the row's columns, parameters
// and constants, evaluated for each row (docs/planner_design.md,
// *Expressions over columns*). Never a bare column or parameter, which have
// targets of their own.
struct ExprTarget {
  Expr expr;
};

// One part of a sort key, in its direction, its NULLs first or last: a
// column of a row in hand, or an expression over the rows in hand (ORDER BY
// a + 5), evaluated as the row is added. A GROUP BY's sort of groups keys on
// its key columns, GroupKeys and aggregates, read from the group in hand.
struct SortPart {
  std::variant<ColumnRef, ExprTarget> key;
  bool desc{false};
  bool nulls_first{false};
};

// A pipeline breaker: every row of its input added to sorters, keyed by
// `keys` (bc_sort_key_*), then streamed in that order. A sorter holds one
// view per row, so there is one per loop of the input whose row is read
// above the Sort, each holding the row of its loop's table, `payloads`,
// outer first, all fed the same key; with none, one holds the keys alone. A
// sorter is stable, and a top-n one keeps the earliest of equal keys, so the
// sorters hold rows of the same input rows in the same order, and are read
// in step. The rows of tables read once before the first loop stay in hand,
// and a table looked up per row after it is looked up again above the Sort.
// Another loop's row is read only below it, its sort key built from it or
// from a covering scan's entry.
// With keep n > 0 each sorter holds only the first n (ORDER BY … LIMIT n); 0
// holds all. A row NULL in a column of `not_null` is not added: a hash
// join's probe key, which matches nothing. With `groups`, its input is a
// GroupAggregate's groups, under its HAVING: the sorter holds each group's
// key, its keys are GROUP BY columns, and `payloads` and `not_null` are
// empty.
struct Sort {
  NodePtr input;
  std::vector<SortPart> keys;
  std::int64_t keep{0};
  std::vector<std::uint32_t> payloads;
  std::vector<ColumnRef> not_null;
  bool groups{false};
};

// The first n rows of Emit's input, less the first `offset` of them, as
// logical::Limit.
struct Limit {
  NodePtr input;
  std::int64_t n{0};
  std::int64_t offset{0};
};

// A result column that is a parameter, the same in every row: a constant
// the binder made one.
struct ParamTarget {
  std::uint32_t param{0};
  PhysType type{PhysType::I64};
};
// A result column: a column, from the row or from the entry's key when the
// scan covers, a parameter, or an expression.
using EmitTarget = std::variant<ColumnRef, ParamTarget, ExprTarget>;

// Result rows: the targets of each row. No target is a row of no columns, as
// PostgreSQL's `SELECT FROM`.
struct Emit {
  NodePtr input;
  std::vector<EmitTarget> targets;
};

// One aggregate row, of COUNT(*), or COUNT, COUNT(DISTINCT) or SUM of an
// integer argument's non-NULL values, each held as an int64_t. Any other
// aggregate is a GroupAggregate's.
struct Aggregate {
  NodePtr input;
  Expr agg;
  bool emits{true};  // false under LIMIT 0
};

// A grouped aggregate (docs/planner_design.md, *Aggregates*): the
// input's rows in groups of equal `keys`, NULL equal to NULL, and over each
// group the aggregate calls `aggs`, each once; its rows are the groups. A
// pipeline breaker over bc_agg_*: each row's group found by its key, a sort
// key of its key columns, its values folded into the group's slots, then a
// loop over the groups in the order they first appeared. `streamed`: the
// input's rows come in groups, each group's rows together, so each group is
// kept in locals and given when the next one starts, with no structure.
// With no keys it is one group, given even over no rows, and is streamed. A
// An aggregate of DISTINCT values holds each group's distinct values either
// way; streamed, only the group in hand's. `dependent` are columns the keys determine,
// equal in every row of a group: each group gives its first row's, and
// they never key it. `exprs` are expression keys (GROUP BY lower(b)),
// computed for each row and keyed after the columns; a GroupKey above
// names one by its index here. No index orders an expression, so a
// GroupAggregate with one is never streamed (docs/planner_design.md, *Group
// keys and DISTINCT values of an expression*).
struct GroupAggregate {
  NodePtr input;
  std::vector<ColumnRef> keys;
  std::vector<Expr> aggs;
  bool streamed{false};
  std::vector<ColumnRef> dependent;
  std::vector<Expr> exprs;

  // One group of every row: no key of either kind.
  [[nodiscard]] auto keyless() const -> bool { return keys.empty() && exprs.empty(); }

  // What a group gives of its rows' columns: its keys, then its dependent
  // columns.
  [[nodiscard]] auto columns() const -> std::vector<ColumnRef> {
    auto out = keys;
    out.insert(out.end(), dependent.begin(), dependent.end());
    return out;
  }
};

// Where a GroupAggregate keeps what it gives for a group, by bc_agg_* slots
// (group_layout, of its columns()): slot 0 counts its rows; a BIGINT-like
// column (an I64), a key or dependent, or a derived relation's BOOLEAN,
// takes a slot holding its value,
// folded once; any other is read from a row of its table, the group's
// first, held in a hash table under the group's key, one per such table
// (`held`); each aggregate takes
// a slot, AVG two (its sum, then its count), COUNT(*) slot 0; of a DOUBLE
// the sum, minimum and maximum are in the slot's double. An expression key
// takes a slot set from the group's first row, NULL left unset: an integer,
// date, time, DECIMAL or BOOLEAN in its int64_t (bc_agg_min_i64), a DOUBLE
// in its double (bc_agg_min_f64, -0.0 and NaN kept as they are), text in its
// held bytes (bc_agg_min_bytes). An aggregate of
// DISTINCT values also keeps a structure of its own, one per argument, a
// column or an expression, that the aggregates over that argument share:
// two arguments written alike (equal Exprs) are one.
struct GroupLayout {
  std::uint32_t slots{1};
  std::uint32_t beside{0};     // the aggregates held_beside
  std::uint32_t collected{0};  // the array_aggs of them
  std::vector<std::optional<std::uint32_t>> key_slot;  // per column: its slot, or nullopt for one read from a held row
  std::vector<std::uint32_t> agg_slot;                 // per aggregate
  std::vector<std::uint32_t> held;                     // the tables whose first row each group holds
  std::vector<Expr> distinct;                          // each DISTINCT aggregate's argument, once
  std::vector<std::uint32_t> expr_slot;                // per expression key
};

// Whether the aggregate's value is held beside its slot, in a stream in its
// holder: a MIN or MAX of text or of an array, or an array_agg.
[[nodiscard]] auto held_beside(const Expr& a) -> bool {
  if (a.fn == Expr::Fn::ArrayAgg) return true;
  return (a.fn == Expr::Fn::Min || a.fn == Expr::Fn::Max) &&
         (a.args[0].phys() == PhysType::Bytes || a.args[0].phys() == PhysType::TextArray);
}

[[nodiscard]] auto group_layout(const std::vector<ColumnRef>& columns, const std::vector<Expr>& aggs,
                                const std::vector<Expr>& exprs = {}) -> GroupLayout {
  GroupLayout l;
  for (const auto& k : columns) {
    // A derived relation's column is in a local, never a row: a BOOLEAN
    // takes a slot too, as 0 or 1.
    if (k.type == PhysType::I64 || (k.type == PhysType::Bool && Table::derived(k.table))) {
      l.key_slot.emplace_back(l.slots++);
      continue;
    }
    l.key_slot.emplace_back(std::nullopt);
    if (std::ranges::find(l.held, k.table) == l.held.end()) l.held.push_back(k.table);
  }
  for (std::size_t i = 0; i < exprs.size(); ++i) l.expr_slot.push_back(l.slots++);
  for (const auto& a : aggs) {
    if (a.fn == Expr::Fn::Count && a.args.empty()) {
      l.agg_slot.push_back(0);
      continue;
    }
    l.agg_slot.push_back(l.slots);
    l.beside += held_beside(a) ? 1 : 0;
    l.collected += a.fn == Expr::Fn::ArrayAgg ? 1 : 0;
    l.slots += a.fn == Expr::Fn::Avg ? 2 : 1;
    if (logical::keyed_distinct(a) && std::ranges::find(l.distinct, a.args[0]) == l.distinct.end()) l.distinct.push_back(a.args[0]);
  }
  return l;
}

// Result rows of a GroupAggregate's groups: each output a key column of the
// GroupAggregate below, a GroupKey of one of its expression keys, or one of
// its aggregates. Its input is the
// GroupAggregate under a Filter (HAVING), a Sort of its groups and a
// Limit, or a choice point between two such plans.
struct GroupEmit {
  NodePtr input;
  std::vector<Expr> outputs;
};

// A derived relation's rows (docs/planner_design.md, *Derived relations*):
// the groups of a grouped view's query, whose plan `input` is a GroupEmit,
// its i-th output columns[i], a column of `table` (Table::derived). Nothing
// is read or held: for each group the query gives, its outputs are bound to
// locals and the plan above runs on them, inside the query's loop over its
// groups: a grouped aggregate, or a join whose outer side it is, then an
// Emit. The query's choice points are the plan's.
struct Derived {
  NodePtr input;
  std::uint32_t table{0};
  std::vector<ColumnRef> columns;
};

// The columns given, in table order, each from a parameter; the rest keep
// the default bc_row_begin writes.
struct Insert {
  std::uint32_t table{0};
  std::vector<std::vector<std::pair<ColumnRef, Expr>>> rows;  // each row's columns, written in order
  std::vector<Expr> checks;  // logical::Insert's, evaluated over each row as written
  std::vector<Expr> returning;  // RETURNING's: one result row per row written, over the row as written
  std::optional<std::uint32_t> arbiter;  // logical::Insert's: its count is then the rows written
  // ON CONFLICT DO UPDATE's: a SET list per row, as Update's `set`, over the
  // row that holds the key, and one for all of them over the row proposed;
  // its count is then the rows inserted or updated.
  std::vector<std::vector<std::pair<ColumnRef, Expr>>> update;
  std::vector<std::pair<ColumnRef, Expr>> excluded;  // logical::Insert's
  std::vector<logical::ViewCheck> view_checks;  // logical::Insert's, over each row once written
  std::vector<logical::PartialIndex> partial;  // logical::Insert's: the membership mask each write passes
  logical::Generated generated;                // logical::Insert's, over the row being written
  logical::Generated update_generated;         // logical::Insert's
};

// INSERT … SELECT: each row its input, an Emit, gives, written as a row of
// the table, read from the snapshot the statement began on, so its own
// rows never feed back into it. The Emit's i-th target fills columns[i]: a
// NULL is set as NULL, never left to the column's default, and an integer
// meeting a DOUBLE or REAL column is converted. Each column carries its
// declared type and the SQL type of the query's value for it, which check
// proves assigns as the binder's rule says, so a plan never writes a value
// of another scale or kind than its column's. `fixed` and the defaults
// bc_row_begin writes fill the columns left out; `checks`, `returning` and
// `arbiter` are as Insert's. Its count is the rows written.
struct InsertFrom {
  struct Filled {
    ColumnRef column;
    SqlType declared;  // the column's
    SqlType value;     // the query's i-th output's
  };
  NodePtr input;
  std::uint32_t table{0};
  std::vector<Filled> columns;
  std::vector<std::pair<ColumnRef, Expr>> fixed;
  std::vector<Expr> checks;
  std::vector<Expr> returning;
  std::optional<std::uint32_t> arbiter;
  std::vector<logical::ViewCheck> view_checks;
  std::vector<logical::PartialIndex> partial;  // as Insert's
  logical::Generated generated;                // as Insert's
};

// UPDATE and DELETE write each row their input gives, read from the
// snapshot the statement began on.
struct Update {
  NodePtr input;
  std::uint32_t table{0};
  std::vector<std::pair<ColumnRef, Expr>> set;
  std::vector<Expr> checks;  // logical::Update's
  std::vector<Expr> returning;  // as Insert's, over the row as updated
  std::vector<logical::PartialIndex> partial;  // logical::Update's: over the row as read, and as written
  logical::Generated generated;                // logical::Update's
};

struct Delete {
  NodePtr input;
  std::uint32_t table{0};
  std::vector<Expr> returning;  // as Insert's, over the row as it was
};

struct Node {
  std::variant<Empty, OneRow, PointGet, Scan, NullSplitScan, CountRange, KeyAggregates, IndexJoin, NestedLoop, HashJoin, Choice,
               Filter, Sort, Limit, Emit, Aggregate, GroupAggregate, GroupEmit, Derived, Insert, InsertFrom, Update, Delete>
      op;
};

template <typename T>
[[nodiscard]] auto node(T op) -> NodePtr {
  return std::make_unique<Node>(Node{std::move(op)});
}

// The GroupAggregate whose groups a node gives, under its HAVING and a sort
// of its groups, or null.
[[nodiscard]] inline auto group_below(const Node& n) -> const GroupAggregate* {
  if (const auto* g = std::get_if<GroupAggregate>(&n.op)) return g;
  if (const auto* f = std::get_if<Filter>(&n.op)) return group_below(*f->input);
  if (const auto* o = std::get_if<Sort>(&n.op); o != nullptr && o->groups) return group_below(*o->input);
  return nullptr;
}

// Whether e is what a group of g gives: a key or dependent column, a
// GroupKey of one of its expression keys, or one of its aggregates.
[[nodiscard]] inline auto of_groups(const GroupAggregate& g, const Expr& e) -> bool {
  switch (e.kind) {
    case Expr::Kind::Column: return std::ranges::contains(g.columns(), e.col);
    case Expr::Kind::GroupKey: return e.constant >= 0 && std::cmp_less(e.constant, g.exprs.size()) &&
                                      e.type == g.exprs[static_cast<std::size_t>(e.constant)].type;
    case Expr::Kind::Aggregate: return std::ranges::find(g.aggs, e) != g.aggs.end();
    case Expr::Kind::Param:
    case Expr::Kind::Const:
    case Expr::Kind::Add:
    case Expr::Kind::Sub:
    case Expr::Kind::Mul:
    case Expr::Kind::Div:
    case Expr::Kind::Compare:
    case Expr::Kind::And:
    case Expr::Kind::Or:
    case Expr::Kind::Not:
    case Expr::Kind::IsNull:
    case Expr::Kind::Like:
    case Expr::Kind::Truth:
    case Expr::Kind::InSet:
    case Expr::Kind::Case:
    case Expr::Kind::Coalesce:
    case Expr::Kind::Concat:
    case Expr::Kind::Substr:
    case Expr::Kind::TextFn:
    case Expr::Kind::Extract:
    case Expr::Kind::Cast:
    case Expr::Kind::Jsonb:
    case Expr::Kind::Array:
    case Expr::Kind::ArrayAny:
    case Expr::Kind::ArrayFn:
    case Expr::Kind::Search:
    case Expr::Kind::Mod:
    case Expr::Kind::Neg:
    case Expr::Kind::Abs:
    case Expr::Kind::Random: break;
  }
  return false;
}

// $param + offset as an INTEGER, computed once before anything is read:
// BC_C_RANGE on `table` when it leaves INTEGER, as PostgreSQL's operator
// raises 22003.
struct Computed {
  std::uint32_t param{0};
  std::int64_t offset{0};
  std::uint32_t table{0};

  friend auto operator==(const Computed&, const Computed&) -> bool = default;
};

// A result column as PostgreSQL names and types it.
struct ResultColumn {
  std::string name;
  SqlType sql;
  // The code points a value is padded to with spaces: a CHAR(n)'s n, and
  // MIN's or MAX's of a CHAR(n) column, a CHAR of no length whose value
  // PostgreSQL prints padded to the column's n. 0: none.
  std::uint32_t pad{0};
};

// A result column of `o`, its pad as ResultColumn says.
[[nodiscard]] auto result_column(const logical::Output& o) -> ResultColumn {
  const auto& e = o.expr;
  auto pad = e.type.kind == SqlKind::Char ? e.type.length : 0;
  if (e.kind == Expr::Kind::Aggregate && e.type.kind == SqlKind::Char && e.args.size() == 1 &&
      e.args[0].type.kind == SqlKind::Char) {
    pad = e.args[0].type.length;
  }
  return {o.name, e.type, pad};
}

struct Plan;

// A set operation's plan (docs/planner_design.md, *Set operations*): a tree
// whose leaves are SELECTs searched alone, each a plan whose root is an Emit.
// `types` are the columns of the rows the node gives, which a leaf's rows are
// converted to.
struct SetPlan {
  logical::SetOp::Kind kind{logical::SetOp::Kind::Union};
  bool all{false};
  std::shared_ptr<const SetPlan> left, right;  // both, or neither for a leaf
  std::shared_ptr<const Plan> select;          // a leaf's
  std::vector<SqlType> types;
};

// A subquery's plan: its rows folded as `kind` says into the parameters
// from `param` on, and for a Set into the set InSet tests by its index here
// (logical::Subquery). Uncorrelated, it runs before the statement's own;
// correlated (`args`), before each conjunct that tests it, for the row in
// hand, its arguments set from that row's columns.
struct Sub {
  std::shared_ptr<const Plan> plan;
  logical::Subquery::Kind kind{logical::Subquery::Kind::Value};
  SqlType type{};
  std::uint32_t param{0};
  std::vector<logical::Subquery::Arg> args;
  bool elements{false};  // folded: each row's text[]'s elements
};

struct Plan {
  NodePtr root;  // null for a set operation
  // A set operation's rows, its arms' plans streamed into it, under the
  // statement's LIMIT. The arms hold no subqueries of their own: this plan's
  // `subs` are the statement's.
  std::shared_ptr<const SetPlan> set;
  std::optional<std::int64_t> set_limit;
  // ORDER BY of the combined rows, by the columns of the root's `types`.
  std::vector<logical::SetOp::Order> set_order;
  std::vector<Sub> subs;  // run in order, before anything else
  std::vector<Catalog::PlanConstant> constants;  // its tables', in the catalog's order
  // Of the table a write writes, its partial indexes and generated columns:
  // the plan names each, whether or not it has a row to evaluate it for, so
  // that one created later makes the plan incompatible
  // (docs/plan_api_design.md, *Partial indexes*).
  struct Maintained {
    std::vector<std::uint32_t> partial;
    std::vector<ColumnRef> generated;
  };
  Maintained maintained;
  std::uint64_t catalog_version{0};
  std::vector<PhysType> param_types;
  // The parameters a NULL of which matches no row: the plan ends before it
  // reads anything, with what the sink gives for no rows.
  std::vector<std::uint32_t> null_checks;
  std::vector<Computed> computed;    // what the statement's $n ± k evaluate to
  std::vector<ResultColumn> result;  // empty for a write
  // What the cost model predicts the plan charges the work budget: record
  // reads plus cursor steps (docs/planner_design.md, *The cost model*).
  double cost{0};
};

// $n ± k, as the Computed it evaluates to, compared with a column of `table`.
[[nodiscard]] auto computed_of(const Expr& e, std::uint32_t table) -> Computed {
  auto k = e.args[1].constant;
  return {e.args[0].param, e.kind == Expr::Kind::Add ? k : -k, table};
}

// Checks what the types can't express. Throws std::logic_error naming the
// broken rule: a compiler bug, never a refusal of the statement.
void check(const Plan& p);

// The number of choice points in the plan.
[[nodiscard]] auto choices(const Plan& p) -> std::size_t;

// Sets each choice point's threshold, outer first, to the one at its place
// in `t`: the test seam that runs any combination of branches (*Tests*,
// alternatives agree). 0 takes a choice point's second plan, INT64_MAX its
// first. `t` holds one per choice point.
void override_thresholds(Plan& p, const std::vector<std::int64_t>& t);

}  // namespace bytecask::sql::physical

namespace bytecask::sql::physical {

namespace {

[[noreturn]] void broken(const std::string& rule) { throw std::logic_error{"physical plan: " + rule}; }

// Whether a value of type `from` is stored into a column declared `to` as
// it is, as SET and INSERT … SELECT store it (codegen's one store): of its
// own type, or of its family, which the row builder range- or
// length-checks (an integer into another integer; a string into TEXT,
// VARCHAR(n), NAME or CHAR(n), but a CHAR(n)'s only into a CHAR). Every
// other assignment the binder (Binder::assignment) makes a cast, whose
// type is the column's.
auto assigns(SqlType from, SqlType to) -> bool {
  auto family = [](SqlKind k) {
    if (k == SqlKind::SmallInt || k == SqlKind::Integer || k == SqlKind::BigInt) return 1;
    if (k == SqlKind::Text || k == SqlKind::Varchar || k == SqlKind::Name || k == SqlKind::Char) return 2;
    return 0;
  };
  if (from == to) return true;
  if (from.kind == SqlKind::Char) return to.kind == SqlKind::Char;
  if (from.kind == SqlKind::Decimal || to.kind == SqlKind::Decimal) return false;  // a DECIMAL(p, s) is cast to its own
  if (from.kind == to.kind) return phys_type(from) == phys_type(to);
  return family(from.kind) != 0 && family(from.kind) == family(to.kind);
}

// A SELECT without FROM's plan, Emit over OneRow under its LIMIT: the one
// plan that names no table, and so has no constants.
auto of_no_table(const Node& root) -> bool {
  const auto* e = std::get_if<Emit>(&root.op);
  if (e == nullptr) return false;
  const auto* n = e->input.get();
  if (const auto* l = std::get_if<Limit>(&n->op)) n = l->input.get();
  return std::holds_alternative<OneRow>(n->op);
}

class Checker {
public:
  explicit Checker(const Plan& p) : p_{p}, subs_{p.subs} {}
  // A set operation's arm: its InSet tests a set of the statement's subqueries.
  Checker(const Plan& p, const std::vector<Sub>& subs) : p_{p}, subs_{subs} {}

  void plan() {
    if (p_.set) {
      if (p_.root || !p_.null_checks.empty() || !p_.computed.empty()) broken("a set operation with a pipeline of its own");
      if (p_.set_limit && *p_.set_limit < 0) broken("a negative LIMIT");
      for (const auto& o : p_.set_order) {
        if (o.column >= p_.set->types.size()) broken("a set operation ordered by a column it does not have");
        if (!ordered(phys_type(p_.set->types[o.column]))) broken("a set operation ordered by a value no sort key orders");
      }
      // Columns it does not return are ORDER BY keys only.
      if (p_.result.size() > p_.set->types.size() || (p_.result.size() < p_.set->types.size() && p_.set_order.empty())) {
        broken("a set operation returning other columns than it orders and gives");
      }
      subqueries();
      arms(*p_.set);
      return;
    }
    if (p_.constants.empty() && !of_no_table(*p_.root)) broken("a plan with no constants");
    if (!p_.root) broken("a plan with no operator");
    for (auto n : p_.null_checks) param(n);
    subqueries();
    // Each combination of the choice points' branches is checked as the plan
    // it runs: what one branch's covering scan reads from a key says nothing
    // of the other's.
    std::vector<const Choice*> all;
    each_choice(*p_.root, all);
    for (std::uint64_t pick = 0; pick < (std::uint64_t{1} << all.size()); ++pick) {
      second_.clear();
      for (std::size_t i = 0; i < all.size(); ++i) {
        if ((pick >> i & 1) != 0) second_.push_back(all[i]);
      }
      covering_.clear();
      covering_tables(*p_.root);
      hashes_ = 0;
      node(*p_.root, nullptr);
    }
  }

private:
  void param(std::uint32_t n) const {
    if (n >= p_.param_types.size()) broken("a parameter past the statement's");
  }

  void subqueries() const {
    for (const auto& s : p_.subs) {
      if (!s.plan || !s.plan->subs.empty()) broken("a subquery with no plan, or one of its own");
      auto n = logical::Subquery::params(s.kind);
      if (s.kind == logical::Subquery::Kind::Unnest) {
        if (!Table::unnest(s.param) || phys_type(s.type) != PhysType::TextArray || !s.args.empty()) {
          broken("an unnest of other than a row-independent array, or of no unnest relation");
        }
      } else if (std::uint64_t{s.param} + n > p_.param_types.size()) broken("a subquery's parameters past the statement's");
      // An argument is a parameter of its own, of its column's type: a
      // conjunct's run sets it from the row in hand.
      for (const auto& a : s.args) {
        param(a.param);
        if (p_.param_types[a.param] != a.col.type) broken("a subquery argument of other than its column's type");
        if (a.param >= s.param && a.param < s.param + n) broken("a subquery argument among the parameters it sets");
      }
      check(*s.plan);
    }
  }

  // Each leaf is a SELECT whose rows are the node's columns, as many as its
  // Emit has; the operation's two sides give as many as it does.
  void arms(const SetPlan& n) const {
    if (n.types.empty()) broken("a set operation of no columns");
    if (!n.select) {
      if (!n.left || !n.right || n.left->types.size() != n.types.size() || n.right->types.size() != n.types.size()) {
        broken("a set operation whose sides differ in their columns");
      }
      arms(*n.left);
      arms(*n.right);
      return;
    }
    if (n.left || n.right) broken("a set operation leaf with sides");
    const auto& leaf = *n.select;
    if (!leaf.root || !std::holds_alternative<Emit>(leaf.root->op) || !leaf.subs.empty() || leaf.set) {
      broken("a set operation arm that is not a SELECT of rows with no subquery of its own");
    }
    if (std::get<Emit>(leaf.root->op).targets.size() != n.types.size()) broken("a set operation arm of other columns");
    Checker{leaf, p_.subs}.plan();
  }

  void params(const Expr& e) const {
    if (e.kind == Expr::Kind::Param) param(e.param);
    for (const auto& a : e.args) params(a);
  }

  // A NULL parameter matches nothing: the plan must end before it encodes
  // one into a key.
  void null_checked(const Expr& e) const {
    if (e.kind != Expr::Kind::Param) return;
    param(e.param);
    if (std::ranges::contains(guarded_, e.param)) return;  // an outer join's inner side guards it
    if (std::ranges::find(p_.null_checks, e.param) == p_.null_checks.end()) {
      broken("a compared parameter the plan does not check for NULL");
    }
  }

  // $n ± k is computed before anything is read.
  void operand(const Expr& e, std::uint32_t table) const {
    params(e);
    if (e.kind != Expr::Kind::Add && e.kind != Expr::Kind::Sub) return;
    if (std::ranges::find(p_.computed, computed_of(e, table)) == p_.computed.end()) broken("a $n ± k the plan does not compute");
  }

  // A comparison of two columns: of one physical type, or an integer with a
  // float, which compares as float8, and a DECIMAL at one scale, which the
  // comparison does not rescale.
  void compared_columns(const Expr& c) const {
    if (c.args[0].kind != Expr::Kind::Column || c.args[1].kind != Expr::Kind::Column) return;
    auto number = [](PhysType t) { return t == PhysType::I64 || t == PhysType::F64; };
    auto x = c.args[0].col.type;
    auto y = c.args[1].col.type;
    if ((x != y && !(number(x) && number(y))) || decimal_scale(c.args[0].type) != decimal_scale(c.args[1].type)) {
      broken("a comparison of two columns of types it does not relate");
    }
  }

  // A column codegen reads, from the row or, for a table a covering scan
  // reads, from the entry's key: never a DOUBLE from a key, whose encoding
  // writes -0.0 as 0.0 and every NaN as one NaN.
  void read(const ColumnRef& c) const {
    if (c.type == PhysType::F64 && std::ranges::find(covering_, c.table) != covering_.end()) {
      broken("a DOUBLE column read from a key");
    }
  }
  void reads(const Expr& e) const {
    if (e.kind == Expr::Kind::Column) read(e.col);
    for (const auto& a : e.args) reads(a);
  }

  // An aggregate call's argument: none (COUNT(*)) or one, a value codegen's
  // eval prints, evaluated once per row. Of DISTINCT values, a column is
  // keyed by its row's part, an expression by its evaluated value; neither
  // may be of a type no sort key holds.
  void argument(const Expr& a) const {
    if (a.fn == Expr::Fn::ArrayAgg) {
      collected(a);
      return;
    }
    if (a.args.size() > 1) broken("an aggregate call of more than one argument");
    if (!a.order.empty()) broken("an ORDER BY in other than an array_agg");
    if (a.args.empty()) return;
    if (a.distinct && !sortable(a.args[0].phys())) broken("an aggregate of DISTINCT values no sort key holds");
    if (a.distinct && a.args[0].kind != Expr::Kind::Column && a.args[0].type.kind == SqlKind::Char) {
      broken("an aggregate of DISTINCT values of a CHAR expression");
    }
    // MIN and MAX fold an int64_t, a double, bytes (bc_agg_min_bytes) or an array.
    const auto t = a.args[0].phys();
    if ((a.fn == Expr::Fn::Min || a.fn == Expr::Fn::Max) && t != PhysType::I64 && t != PhysType::F64 && t != PhysType::Bytes &&
        t != PhysType::TextArray) {
      broken("MIN or MAX of other than an integer, a double, bytes or an array");
    }
    value(a.args[0]);
    params(a.args[0]);
  }

  // An array_agg's value, a text, and its ORDER BY keys, each of a type a sort
  // key holds. Its DISTINCT values are told apart by those keys, so each is
  // the value.
  void collected(const Expr& a) const {
    if (a.args.empty() || a.order.size() != a.args.size() - 1) broken("an array_agg without a value, or a key without its order");
    if (a.phys() != PhysType::TextArray || a.args[0].phys() != PhysType::Bytes) broken("an array_agg of other than text");
    const auto keys = std::span{a.args}.subspan(1);
    if (a.distinct && (keys.empty() || !std::ranges::all_of(keys, [&](const Expr& k) { return k == a.args[0]; }))) {
      broken("an array_agg of DISTINCT values ordered by other than its value");
    }
    for (const auto& k : keys) {
      if (!ordered(k.phys()) || (k.kind != Expr::Kind::Column && k.type.kind == SqlKind::Char)) {
        broken("an array_agg ordered by a value no sort key orders");
      }
    }
    for (const auto& x : a.args) {
      value(x);
      params(x);
    }
  }

  // An UPDATE's SET list, or ON CONFLICT DO UPDATE's, or a write's generated
  // columns: each column of `table` once (the binder orders them by column),
  // from a value over `table`'s columns alone (the row as read, or as built so
  // far), held as the column is.
  void set_list(std::uint32_t table, const std::vector<std::pair<ColumnRef, Expr>>& set) const {
    for (std::size_t i = 0; i < set.size(); ++i) {
      const auto& [col, e] = set[i];
      if (col.table != table) broken("an update of a column of another table");
      if (std::ranges::any_of(set.begin(), set.begin() + static_cast<std::ptrdiff_t>(i), [&](const auto& x) { return x.first == col; })) {
        broken("an update that sets a column twice");
      }
      if (phys_type(e.type) != col.type) broken("a column set from a value held as another type");
      value(e);
      params(e);
      std::vector<ColumnRef> cols;
      logical::columns_of(e, cols);
      if (std::ranges::any_of(cols, [&](const ColumnRef& c) { return c.table != table; })) {
        broken("a value set over a column of another table than the one written");
      }
    }
  }

  // A write that sets no column is one of a table with a generated column: the
  // statement gave that alone, as DEFAULT.
  void sets_none(const std::string& write) const {
    if (p_.maintained.generated.empty()) broken("an " + write + " that sets no column");
  }

  // A write's partial predicates: BOOLEAN values, at most
  // kMaxPartialIndexes, one bit each of the mask.
  void partial(const std::vector<logical::PartialIndex>& list) const {
    if (list.size() > kMaxPartialIndexes) broken("a write with more partial predicates than a mask holds");
    for (const auto& p : list) {
      if (p.predicate.type.kind != SqlKind::Boolean) broken("a partial index predicate that is not BOOLEAN");
      params(p.predicate);
    }
  }

  // A check option's conjuncts: BOOLEAN values, as codegen's eval prints
  // them, of a view's id; never with ON CONFLICT, which a view refuses.
  void view_checks(const std::vector<logical::ViewCheck>& list, const std::optional<std::uint32_t>& arbiter) const {
    if (!list.empty() && arbiter) broken("a check option on an insert with an arbiter");
    for (const auto& c : list) {
      if (c.view == 0 || c.where.type.kind != SqlKind::Boolean) broken("a check option that is no view's BOOLEAN");
      value(c.where);
      params(c.where);
    }
  }

  // RETURNING's expressions: values over columns of the table written, the
  // row in hand when it is written.
  void returned(std::uint32_t table, const std::vector<Expr>& list) const {
    if (!list.empty() && p_.result.size() != list.size()) broken("a RETURNING list that is not the plan's result");
    for (const auto& e : list) {
      value(e);
      params(e);
      std::vector<ColumnRef> cols;
      logical::columns_of(e, cols);
      if (std::ranges::any_of(cols, [&](const ColumnRef& c) { return c.table != table; })) {
        broken("a RETURNING column of another table than the one written");
      }
    }
  }

  // A result column's expression: what codegen's eval prints, each operator
  // with its operands.
  void value(const Expr& e) const {
    auto operands = [&](std::size_t at_least, std::size_t at_most) {
      if (e.args.size() < at_least || e.args.size() > at_most) broken("an operator of the wrong number of operands");
    };
    switch (e.kind) {
      case Expr::Kind::Column:
      case Expr::Kind::Param:
      case Expr::Kind::Const: operands(0, 0); break;
      case Expr::Kind::Add:
      case Expr::Kind::Sub:
      case Expr::Kind::Mul:
      case Expr::Kind::Div:
      case Expr::Kind::Mod: operands(2, 2); break;
      case Expr::Kind::Compare:
        // eval compares two values held alike; a DECIMAL's scale it brings up.
        operands(2, 2);
        {
          auto held = [](const Expr& x) { return x.kind == Expr::Kind::Column ? x.col.type : x.phys(); };
          if (held(e.args[0]) != held(e.args[1])) broken("a comparison of values of types it does not relate");
          // But a bound of a subquery's values, which is in the plan's own order: x <> ANY (…).
          if (e.op != logical::Op::Eq && !ordered(held(e.args[0])) && e.args[1].kind != Expr::Kind::Param) {
            broken("an order of values that have none");
          }
        }
        break;
      case Expr::Kind::IsNull:
      case Expr::Kind::Not:
      case Expr::Kind::Neg:
      case Expr::Kind::Abs: operands(1, 1); break;
      case Expr::Kind::Cast: {
        // A cast the shared table has and the layer takes: a relabel makes
        // a node only over a cast, whose type is what it computes; no other
        // cast is generated.
        operands(1, 1);
        auto kind = cast_kind(e.args[0].type, e.type);
        auto relabel_ok = kind == CastKind::Relabel && e.args[0].kind == Expr::Kind::Cast && e.args[0].type != e.type;
        if (kind == CastKind::None || (kind == CastKind::Relabel && !relabel_ok) ||
            cast_refusal(e.args[0].type, e.type) != CastRefusal::None) {
          broken("a cast of no cast, a relabel, or one not taken (" + sql_type_name(e.args[0].type) + " to " +
                 sql_type_name(e.type) + ")");
        }
        break;
      }
      case Expr::Kind::Jsonb: jsonb_value(e); break;
      case Expr::Kind::ArrayFn: array_function(e); break;
      case Expr::Kind::ArrayAny:
        operands(2, 2);
        if (e.type.kind != SqlKind::Boolean || e.args[0].phys() != PhysType::Bytes || e.args[1].phys() != PhysType::TextArray) {
          broken("an ANY of other than a text and an array of them");
        }
        break;
      case Expr::Kind::Array:
        operands(1, e.args.size());
        if (e.phys() != PhysType::TextArray) broken("an ARRAY of other than an array type");
        for (const auto& a : e.args) {
          if (a.phys() != PhysType::Bytes) broken("an ARRAY element that is not text");
        }
        break;
      case Expr::Kind::And:
      case Expr::Kind::Or: operands(2, e.args.size()); break;
      case Expr::Kind::Coalesce: operands(2, e.args.size()); break;
      case Expr::Kind::Concat:
        operands(2, 2);
        for (const auto& a : e.args) {
          if (a.phys() != PhysType::Bytes && a.phys() != PhysType::I64) broken("a || operand that is not text or an exact number");
        }
        break;
      case Expr::Kind::Random:
        operands(2, 2);
        if (e.args[0].phys() != PhysType::I64 || e.args[1].phys() != PhysType::I64) broken("random of other than integers");
        break;
      case Expr::Kind::Extract: {
        operands(1, 1);
        auto source = e.args[0].type.kind;
        auto field = static_cast<DateField>(e.constant);
        if ((source != SqlKind::Date && source != SqlKind::Time && source != SqlKind::Timestamp && source != SqlKind::TimestampTz) ||
            e.constant < 1 || e.constant > static_cast<std::int64_t>(DateField::TimezoneMinute) || !date_field_built(field, source) ||
            e.type.kind != SqlKind::Decimal || decimal_scale(e.type) != date_field_scale(field, source)) {
          broken("EXTRACT of a field its operand's type has no value for, or of the wrong scale");
        }
        break;
      }
      case Expr::Kind::Search: search_value(e); break;
      case Expr::Kind::TextFn:
        if (e.text == Expr::Text::Translate) {
          operands(3, 3);
        } else {
          operands(1, 2);
        }
        for (const auto& a : e.args) {
          if (a.phys() != PhysType::Bytes) broken("a string function of other than text");
        }
        break;
      case Expr::Kind::Substr:
        operands(2, 3);
        if (e.args[0].phys() != PhysType::Bytes || e.args[1].phys() != PhysType::I64 ||
            (e.args.size() == 3 && e.args[2].phys() != PhysType::I64)) {
          broken("a substring of other than text, from and for integers");
        }
        break;
      case Expr::Kind::Case: {
        operands(2, e.args.size());
        for (std::size_t i = 0; i + 1 < e.args.size(); i += 2) {
          if (e.args[i].phys() != PhysType::Bool) broken("a CASE condition that is not a BOOLEAN");
        }
        break;
      }
      case Expr::Kind::Like:
        operands(2, 3);
        for (const auto& a : e.args) {
          if (a.phys() != PhysType::Bytes) broken("LIKE of other than text");
        }
        break;
      case Expr::Kind::Truth:
        if (e.args.size() != 1 || e.args[0].kind != Expr::Kind::Param || e.args[0].phys() != PhysType::Bool) {
          broken("a truth of other than a BOOLEAN parameter");
        }
        break;
      case Expr::Kind::InSet: in_set(e); break;
      case Expr::Kind::Aggregate: broken("a result column of an expression codegen does not print");
      case Expr::Kind::GroupKey: broken("a group key outside the rows of its groups");
    }
    // A branch is of the expression's type; a numeric may be of a finer scale
    // below it, which eval brings up, never a coarser one, which would lose digits.
    if (e.kind == Expr::Kind::Coalesce || e.kind == Expr::Kind::Case) {
      for (std::size_t i = 0; i < e.args.size(); ++i) {
        if (e.kind == Expr::Kind::Case && i % 2 == 0 && i + 1 < e.args.size()) continue;  // a WHEN
        const auto& b = e.args[i];
        auto finer = decimal_scale(b.type) > decimal_scale(e.type) || (b.type.kind == SqlKind::Decimal && e.type.kind != SqlKind::Decimal);
        if (b.phys() != e.phys() || finer) broken("a CASE or COALESCE branch of another type than its result");
      }
    }
    for (const auto& a : e.args) value(a);
  }

  // A text search function or operator: its operands as codegen prints them,
  // and a configuration this build has, or one an operand gives.
  void search_value(const Expr& e) const {
    using S = Expr::Search;
    using P = PhysType;
    const auto n = e.args.size();
    // The function's operands, `optional` of the last ones left out or not.
    auto takes = [&](std::initializer_list<P> operands, P result, std::size_t optional = 0) {
      if (n > operands.size() || n + optional < operands.size() || e.phys() != result) return false;
      return std::ranges::equal(e.args, operands | std::views::take(n), {}, &Expr::phys);
    };
    // One that reads a configuration: a number of this build's, or its last operand.
    auto reads = [&](std::vector<P> operands, P result, std::size_t optional = 0) {
      if (e.constant == 0) {
        if (n == 0 || e.args.back().phys() != P::I64) return false;
        operands.resize(std::min(operands.size(), n - 1));
        operands.push_back(P::I64);
      } else if (!std::in_range<std::uint8_t>(e.constant) || tsearch::config_name(static_cast<tsearch::Config>(e.constant)).empty()) {
        return false;
      }
      return n <= operands.size() && n + optional >= operands.size() && e.phys() == result &&
             std::ranges::equal(e.args, operands | std::views::take(n), {}, &Expr::phys);
    };
    auto ok = false;
    switch (e.search) {
      case S::ToTsvector: ok = reads({P::Bytes}, P::TsVector); break;
      case S::JsonbToTsvector: ok = reads({P::Jsonb}, P::TsVector); break;
      case S::ToTsquery:
      case S::PlaintoTsquery:
      case S::PhrasetoTsquery:
      case S::WebsearchToTsquery: ok = reads({P::Bytes}, P::TsQuery); break;
      case S::Headline: ok = reads({P::Bytes, P::TsQuery, P::Bytes}, P::Bytes, 1); break;
      case S::Config: ok = takes({P::Bytes}, P::I64); break;
      case S::Match: {
        // A text in place of either, in the configuration the last operand gives.
        auto side = [&](std::size_t i, P value) { return e.args[i].phys() == value || (n == 3 && e.args[i].phys() == P::Bytes); };
        ok = (n == 2 || (n == 3 && e.args[2].phys() == P::I64)) && side(0, P::TsVector) && side(1, P::TsQuery) && e.phys() == P::Bool;
        break;
      }
      case S::Strip: ok = takes({P::TsVector}, P::TsVector); break;
      case S::Length: ok = takes({P::TsVector}, P::I64); break;
      case S::SetWeight: ok = takes({P::TsVector, P::Bytes}, P::TsVector); break;
      case S::SetWeightOf: ok = takes({P::TsVector, P::Bytes, P::TextArray}, P::TsVector); break;
      case S::Concat: ok = takes({P::TsVector, P::TsVector}, P::TsVector); break;
      case S::NumNode: ok = takes({P::TsQuery}, P::I64); break;
      case S::QueryTree: ok = takes({P::TsQuery}, P::Bytes); break;
      case S::And:
      case S::Or: ok = takes({P::TsQuery, P::TsQuery}, P::TsQuery); break;
      case S::Not: ok = takes({P::TsQuery}, P::TsQuery); break;
      case S::Phrase: ok = takes({P::TsQuery, P::TsQuery, P::I64}, P::TsQuery); break;
      case S::Rank:
      case S::RankCd: ok = takes({P::TsVector, P::TsQuery, P::I64, P::Bytes}, P::F64, 1); break;
    }
    if (!ok) broken("a text search function of other operands than its own, or of no known configuration");
  }

  // A jsonb accessor or function: its operands as codegen prints them.
  void jsonb_value(const Expr& e) const {
    using J = Expr::Jsonb;
    auto n = e.args.size();
    auto is = [&](std::size_t i, PhysType t) { return n > i && e.args[i].phys() == t; };
    // A path: a folded one's parameter, or PathIn or PathArray.
    auto path = [&](std::size_t i) {
      if (!is(i, PhysType::Bytes)) return false;
      const auto& p = e.args[i];
      return p.kind == Expr::Kind::Param || (p.kind == Expr::Kind::Jsonb && (p.jsonb == J::PathIn || p.jsonb == J::PathArray));
    };
    // A value to_jsonb converts: any type but CHAR(n), whose padded text no
    // value holds.
    auto convertible = [](const Expr& a) { return a.type.kind != SqlKind::Char; };
    auto ok = false;
    auto result = PhysType::Jsonb;
    switch (e.jsonb) {
      case J::Field:
      case J::FieldText: ok = n == 2 && is(0, PhysType::Jsonb) && is(1, PhysType::Bytes); break;
      case J::Element:
      case J::ElementText: ok = n == 2 && is(0, PhysType::Jsonb) && is(1, PhysType::I64); break;
      case J::Path:
      case J::PathText: ok = n == 2 && is(0, PhysType::Jsonb) && path(1); break;
      case J::Typeof:
      case J::ArrayLength:
      case J::StripNulls:
      case J::Pretty: ok = n == 1 && is(0, PhysType::Jsonb); break;
      case J::PathIn: ok = n == 1 && is(0, PhysType::Bytes); break;
      case J::PathArray:
        ok = n > 0 && std::ranges::all_of(e.args, [](const Expr& a) { return a.phys() == PhysType::Bytes; });
        break;
      case J::Contains:
      case J::Concat: ok = n == 2 && is(0, PhysType::Jsonb) && is(1, PhysType::Jsonb); break;
      case J::Exists:
      case J::DeleteKey: ok = n == 2 && is(0, PhysType::Jsonb) && is(1, PhysType::Bytes); break;
      case J::DeleteIndex: ok = n == 2 && is(0, PhysType::Jsonb) && is(1, PhysType::I64); break;
      case J::ExistsAny:
      case J::ExistsAll:
      case J::DeleteKeys:
      case J::DeletePath: ok = n == 2 && is(0, PhysType::Jsonb) && path(1); break;
      case J::Set:
      case J::Insert:
        ok = (n == 3 || (n == 4 && is(3, PhysType::Bool))) && is(0, PhysType::Jsonb) && path(1) && is(2, PhysType::Jsonb);
        break;
      case J::SetLax:
        ok = n == 5 && is(0, PhysType::Jsonb) && path(1) && is(2, PhysType::Jsonb) && is(3, PhysType::Bool) && is(4, PhysType::Bytes);
        break;
      case J::ToJsonb: ok = n == 1 && convertible(e.args[0]); break;
      case J::BuildArray:
      case J::BuildObject: ok = n <= 100 && std::ranges::all_of(e.args, convertible); break;
    }
    switch (e.jsonb) {
      case J::FieldText:
      case J::ElementText:
      case J::PathText:
      case J::Typeof:
      case J::PathIn:
      case J::PathArray:
      case J::Pretty: result = PhysType::Bytes; break;
      case J::ArrayLength: result = PhysType::I64; break;
      case J::Contains:
      case J::Exists:
      case J::ExistsAny:
      case J::ExistsAll: result = PhysType::Bool; break;
      case J::Field:
      case J::Element:
      case J::Path:
      case J::Concat:
      case J::DeleteKey:
      case J::DeleteIndex:
      case J::DeleteKeys:
      case J::DeletePath:
      case J::Set:
      case J::SetLax:
      case J::Insert:
      case J::StripNulls:
      case J::ToJsonb:
      case J::BuildArray:
      case J::BuildObject: result = PhysType::Jsonb; break;
    }
    if (!ok || e.phys() != result) broken("a jsonb accessor or function of operands codegen does not print");
  }

  // An array function's result and operands, each of the type its call takes.
  void array_function(const Expr& e) const {
    using A = Expr::Array;
    using P = PhysType;
    auto takes = [&](PhysType result, std::initializer_list<PhysType> operands) {
      return e.phys() == result && std::ranges::equal(e.args, operands, {}, &Expr::phys);
    };
    auto ok = false;
    switch (e.array) {
      case A::Contains:
      case A::Overlaps: ok = takes(P::Bool, {P::TextArray, P::TextArray}); break;
      case A::Concat: ok = takes(P::TextArray, {P::TextArray, P::TextArray}); break;
      case A::Element: ok = takes(P::Bytes, {P::TextArray, P::I64}); break;
      case A::Length: ok = takes(P::I64, {P::TextArray, P::I64}); break;
      case A::Cardinality: ok = takes(P::I64, {P::TextArray}); break;
      case A::Position: ok = takes(P::I64, {P::TextArray, P::Bytes}); break;
      case A::Remove: ok = takes(P::TextArray, {P::TextArray, P::Bytes}); break;
      case A::Replace: ok = takes(P::TextArray, {P::TextArray, P::Bytes, P::Bytes}); break;
      case A::Join: ok = takes(P::Bytes, {P::TextArray, P::Bytes, P::Bytes}); break;
      case A::Split: ok = takes(P::TextArray, {P::Bytes, P::Bytes, P::Bytes}); break;
    }
    if (!ok) broken("an array function of operands codegen does not print");
  }

  // IN of a subquery: of a column of its subquery's set's type.
  void in_set(const Expr& e) const {
    auto i = static_cast<std::size_t>(e.constant);
    if (e.args.size() != 1 || e.args[0].kind != Expr::Kind::Column || e.constant < 0 || i >= subs_.size() ||
        subs_[i].kind != logical::Subquery::Kind::Set || phys_type(subs_[i].type) != e.args[0].col.type) {
      broken("IN of a subquery of other than a column of its set's type");
    }
  }

  // A conjunct eval prints (evaluated): a BOOLEAN value as a result
  // column's is checked, of the tables in hand, with no aggregate and no
  // random(), whose rows a replay cursor could not read again.
  void evaluated_conjunct(const Expr& c, const std::vector<std::uint32_t>& here) const {
    if (c.phys() != PhysType::Bool) broken("a filter that is not a BOOLEAN");
    std::function<void(const Expr&)> pure = [&](const Expr& e) {
      if (e.kind == Expr::Kind::Random) broken("a filter of random()");
      for (const auto& a : e.args) pure(a);
    };
    pure(c);
    in_hand(c, here);
    value(c);
    params(c);
    reads(c);
  }

  // Every column e reads is of the tables `here` gives rows to or of the
  // loops outside it (outer_).
  void in_hand(const Expr& e, const std::vector<std::uint32_t>& here) const {
    std::vector<ColumnRef> cols;
    logical::columns_of(e, cols);
    for (const auto& c : cols) {
      if (std::ranges::find(here, c.table) == here.end() && std::ranges::find(outer_, c.table) == outer_.end()) {
        broken("a predicate that reads a column of a table not in hand");
      }
    }
  }

  // A predicate filter: AND, OR and NOT of comparisons of a column with a
  // parameter, a constant or a column (compared_columns), and
  // IS NULL of a column. It reads rows in hand: the tables `here` gives rows
  // to, and those of the loops outside it (outer_).
  void predicate(const Expr& e, const std::vector<std::uint32_t>& here) const {
    in_hand(e, here);
    predicate_of(e);
  }

  void predicate_of(const Expr& e) const {
    switch (e.kind) {
      case Expr::Kind::And:
      case Expr::Kind::Or:
        if (e.args.size() < 2) broken("an AND or OR of fewer than two");
        for (const auto& a : e.args) predicate_of(a);
        return;
      case Expr::Kind::Not:
        if (e.args.size() != 1) broken("a NOT of other than one");
        predicate_of(e.args[0]);
        return;
      case Expr::Kind::IsNull:
        if (e.args.size() != 1 || e.args[0].kind != Expr::Kind::Column) broken("IS NULL of other than a column");
        reads(e);
        return;
      case Expr::Kind::Like:
        if (e.args.size() < 2 || e.args.size() > 3 || e.args[0].kind != Expr::Kind::Column || e.args[0].col.type != PhysType::Bytes ||
            e.args[1].kind != Expr::Kind::Param || (e.args.size() == 3 && e.args[2].kind != Expr::Kind::Param)) {
          broken("LIKE of other than a text column and parameters");
        }
        for (std::size_t i = 1; i < e.args.size(); ++i) params(e.args[i]);
        reads(e);
        return;
      case Expr::Kind::Compare:
        if (e.args[0].kind != Expr::Kind::Column ||
            (e.args[1].kind != Expr::Kind::Param && e.args[1].kind != Expr::Kind::Const &&
             e.args[1].kind != Expr::Kind::Column)) {
          broken("a predicate's comparison other than of a column with a parameter, a constant or a column");
        }
        compared_columns(e);
        params(e.args[1]);
        reads(e);
        return;
      case Expr::Kind::Const: return;  // a comparison folded
      case Expr::Kind::Truth:
        if (e.args.size() != 1 || e.args[0].kind != Expr::Kind::Param || e.args[0].phys() != PhysType::Bool) {
          broken("a truth of other than a BOOLEAN parameter");
        }
        params(e);
        return;
      case Expr::Kind::InSet:
        in_set(e);
        reads(e);
        return;
      case Expr::Kind::Column:
      case Expr::Kind::Param:
      case Expr::Kind::Add:
      case Expr::Kind::Sub:
      case Expr::Kind::Mul:
      case Expr::Kind::Div:
      case Expr::Kind::Aggregate:
      case Expr::Kind::Case:
      case Expr::Kind::Coalesce:
      case Expr::Kind::Concat:
      case Expr::Kind::Substr:
      case Expr::Kind::TextFn:
      case Expr::Kind::Extract:
      case Expr::Kind::Cast:
      case Expr::Kind::Jsonb:
      case Expr::Kind::Array:
      case Expr::Kind::ArrayAny:
      case Expr::Kind::ArrayFn:
      case Expr::Kind::Search:
      case Expr::Kind::GroupKey:
      case Expr::Kind::Mod:
      case Expr::Kind::Neg:
      case Expr::Kind::Abs:
      case Expr::Kind::Random: break;
    }
    broken("a predicate of an expression codegen does not print");
  }

  void scan(const Scan& s) const {
    if (s.prefix.empty() && std::holds_alternative<std::monostate>(s.rest)) {
      broken("a scan needs an equality prefix or a range");
    }
    for (const auto& e : s.prefix) {
      if (e.kind != Expr::Kind::Param) broken("a scan prefix part that is not a parameter");
      null_checked(e);
    }
    // FOR UPDATE guards each row by its key, read from the row.
    if (s.covering && s.for_update) broken("a FOR UPDATE scan that covers");
    if (const auto* r = std::get_if<Range>(&s.rest)) {
      for (const auto* b : {&r->lo, &r->hi}) {
        if ((b->kind == KeyBound::Kind::Value) != b->value.has_value()) broken("a key bound's value");
        if (!b->value) continue;
        operand(*b->value, s.table);
        null_checked(*b->value);
      }
    }
  }

  // The scan an operator's rows come from, or null; a GroupAggregate's,
  // its input's.
  static auto scan_below(const Node& n) -> const Scan* {
    if (const auto* s = std::get_if<Scan>(&n.op)) return s;
    if (const auto* s = std::get_if<NullSplitScan>(&n.op)) return &s->present;
    if (const auto* f = std::get_if<Filter>(&n.op)) return scan_below(*f->input);
    if (const auto* l = std::get_if<Limit>(&n.op)) return scan_below(*l->input);
    if (const auto* o = std::get_if<Sort>(&n.op)) return scan_below(*o->input);
    if (const auto* g = std::get_if<GroupAggregate>(&n.op)) return scan_below(*g->input);
    return nullptr;
  }

  static auto split_below(const Node& n) -> bool {
    if (std::holds_alternative<NullSplitScan>(n.op)) return true;
    if (const auto* f = std::get_if<Filter>(&n.op)) return split_below(*f->input);
    if (const auto* o = std::get_if<Sort>(&n.op)) return split_below(*o->input);
    return false;
  }

  // The hash join a node's rows come from, under the filters on its pairs, a
  // sort of them, and the joins it is the outer side of; or null. A plan holds
  // one (node).
  static auto hash_below(const Node& n) -> const HashJoin* {
    if (const auto* h = std::get_if<HashJoin>(&n.op)) return h;
    if (const auto* f = std::get_if<Filter>(&n.op)) return hash_below(*f->input);
    if (const auto* o = std::get_if<Sort>(&n.op)) return hash_below(*o->input);
    if (const auto* j = std::get_if<IndexJoin>(&n.op)) return hash_below(*j->outer);
    if (const auto* j = std::get_if<NestedLoop>(&n.op)) return hash_below(*j->outer);
    return nullptr;
  }

  // The plans a node's rows may come from: a choice point's two, or itself.
  static auto branches(const Node& n) -> std::vector<const Node*> {
    if (const auto* c = std::get_if<Choice>(&n.op)) return {c->below.get(), c->at_or_above.get()};
    return {&n};
  }

  // The tables of a side of at most one row, read once: a point lookup, then
  // lookups by key. nullopt for any other side.
  static auto one_row_tables(const Node& n) -> std::optional<std::vector<std::uint32_t>> {
    if (const auto* g = std::get_if<PointGet>(&n.op)) return std::vector<std::uint32_t>{g->table};
    if (const auto* j = std::get_if<IndexJoin>(&n.op)) {
      auto out = one_row_tables(*j->outer);
      if (out) out->push_back(j->inner);
      return out;
    }
    if (const auto* f = std::get_if<Filter>(&n.op)) return one_row_tables(*f->input);
    return std::nullopt;
  }

  // Each table whose rows a node gives.
  static void tables_of(const Node& n, std::vector<std::uint32_t>& out) {
    if (const auto* g = std::get_if<PointGet>(&n.op)) out.push_back(g->table);
    if (const auto* s = std::get_if<Scan>(&n.op)) out.push_back(s->table);
    if (const auto* s = std::get_if<NullSplitScan>(&n.op)) out.push_back(s->present.table);
    if (const auto* f = std::get_if<Filter>(&n.op)) tables_of(*f->input, out);
    if (const auto* l = std::get_if<Limit>(&n.op)) tables_of(*l->input, out);
    if (const auto* o = std::get_if<Sort>(&n.op)) tables_of(*o->input, out);
    if (const auto* c = std::get_if<Choice>(&n.op)) tables_of(*c->below, out);
    if (const auto* j = std::get_if<IndexJoin>(&n.op)) {
      tables_of(*j->outer, out);
      out.push_back(j->inner);
    }
    if (const auto* j = std::get_if<NestedLoop>(&n.op)) {
      tables_of(*j->outer, out);
      tables_of(*j->inner, out);
    }
    if (const auto* h = std::get_if<HashJoin>(&n.op)) {
      tables_of(*h->probe, out);
      tables_of(*h->build, out);
    }
    if (const auto* g = std::get_if<GroupAggregate>(&n.op)) tables_of(*g->input, out);
    if (const auto* d = std::get_if<Derived>(&n.op)) out.push_back(d->table);
  }

  // Whether a node's rows are a derived relation's, which no row holds.
  static auto of_derived(const Node& n) -> bool {
    return std::ranges::any_of(tables_of(n), [](std::uint32_t t) { return Table::derived(t); });
  }
  static auto tables_of(const Node& n) -> std::vector<std::uint32_t> {
    std::vector<std::uint32_t> out;
    tables_of(n, out);
    return out;
  }

  // The tables whose rows the loops over a cursor or a sorter that a node's
  // rows come from bind, one loop inside another, outer first; a sort's loop
  // binds each of its sorters' rows.
  static auto loops(const Node& n) -> std::vector<std::uint32_t> {
    if (const auto* s = scan_below(n); s != nullptr && !std::holds_alternative<Sort>(n.op)) return {s->table};
    if (const auto* o = std::get_if<Sort>(&n.op)) return o->payloads;
    if (const auto* f = std::get_if<Filter>(&n.op)) return loops(*f->input);
    if (const auto* l = std::get_if<Limit>(&n.op)) return loops(*l->input);
    if (const auto* c = std::get_if<Choice>(&n.op)) return loops(*c->below);
    if (const auto* d = std::get_if<Derived>(&n.op)) return {d->table};
    if (const auto* j = std::get_if<IndexJoin>(&n.op)) return loops(*j->outer);
    if (const auto* j = std::get_if<NestedLoop>(&n.op)) {
      auto out = loops(*j->outer);
      auto inner = loops(*j->inner);
      out.insert(out.end(), inner.begin(), inner.end());
      return out;
    }
    // The probe side's loops, and inside them the loop over a probe's rows.
    if (const auto* h = std::get_if<HashJoin>(&n.op)) {
      auto out = loops(*h->probe);
      out.push_back(h->held);
      return out;
    }
    return {};
  }

  // Every choice point under n, outer first.
  static void each_choice(const Node& n, std::vector<const Choice*>& out) {
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, Choice>) {
            out.push_back(&op);
            each_choice(*op.below, out);
            each_choice(*op.at_or_above, out);
          } else if constexpr (std::is_same_v<T, IndexJoin>) {
            each_choice(*op.outer, out);
          } else if constexpr (std::is_same_v<T, NestedLoop>) {
            each_choice(*op.outer, out);
            each_choice(*op.inner, out);
          } else if constexpr (std::is_same_v<T, HashJoin>) {
            each_choice(*op.build, out);
            each_choice(*op.probe, out);
          } else if constexpr (requires { op.input; }) {
            each_choice(*op.input, out);
          }
        },
        n.op);
  }

  // The branch of a choice point the combination being checked takes.
  auto taken(const Choice& c) const -> const Node& {
    return std::ranges::find(second_, &c) == second_.end() ? *c.below : *c.at_or_above;
  }

  // The tables whose rows come from a covering scan's key, not a row, in the
  // branches taken.
  void covering_tables(const Node& n) {
    if (const auto* s = scan_below(n); s != nullptr && s->covering) covering_.push_back(s->table);
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, KeyAggregates>) {
            if (op.arg && op.values.covering) covering_.push_back(op.values.table);
          } else if constexpr (std::is_same_v<T, IndexJoin>) {
            covering_tables(*op.outer);
          } else if constexpr (std::is_same_v<T, NestedLoop>) {
            covering_tables(*op.outer);
            covering_tables(*op.inner);
          } else if constexpr (std::is_same_v<T, HashJoin>) {
            covering_tables(*op.build);
            covering_tables(*op.probe);
          } else if constexpr (std::is_same_v<T, Choice>) {
            covering_tables(taken(op));
          } else if constexpr (requires { op.input; }) {
            covering_tables(*op.input);
          }
        },
        n.op);
  }

  // The sort a node's rows come from, through the lookups by key repeated
  // above it, in the branches taken; or null.
  auto sort_below(const Node& n) const -> const Sort* {
    if (const auto* o = std::get_if<Sort>(&n.op)) return o;
    if (const auto* f = std::get_if<Filter>(&n.op)) return sort_below(*f->input);
    if (const auto* l = std::get_if<Limit>(&n.op)) return sort_below(*l->input);
    if (const auto* j = std::get_if<IndexJoin>(&n.op)) return sort_below(*j->outer);
    if (const auto* c = std::get_if<Choice>(&n.op)) return sort_below(taken(*c));
    return nullptr;
  }

  // A column read above the sort `n`'s rows come from is of a row in hand:
  // never of a loop no sorter holds, whose row the sorter loop has not.
  void held_above(const Node& n, const ColumnRef& c) const {
    const auto* o = sort_below(n);
    if (o == nullptr || std::ranges::find(o->payloads, c.table) != o->payloads.end()) return;
    auto in = loops(*o->input);
    if (std::ranges::find(in, c.table) != in.end()) broken("a column read above a sort from a loop no sorter holds");
  }

  // The scans of a left outer nested loop's inner side, outer first: one, or
  // a group's (docs/planner_design.md, *Joins*), inner nested loops of each
  // other, all NULL-extended where the innermost gives no row.
  static auto group_scans(const Node& inner) -> std::vector<const Node*> {
    const auto* j = std::get_if<NestedLoop>(&inner.op);
    if (j == nullptr) return {&inner};
    if (j->left_outer) broken("a nested loop whose inner side holds an outer join");
    auto out = group_scans(*j->outer);
    out.push_back(j->inner.get());
    return out;
  }

  // The inner side of a nested loop, one of its plans: a scan under filters
  // that each compare a column of the scan's table, read from its row, with
  // a parameter or a column of the outer side, or of a loop outside it
  // (outer_): a group's scans read the rows before the group.
  // `left_outer`: the join's ON may also compare the outer side's columns
  // alone, which decides the pairs.
  void inner_side(const Node& inner, const std::vector<std::uint32_t>& outer_side, bool left_outer) const {
    const auto* sc = scan_below(inner);
    if (sc == nullptr || std::holds_alternative<Sort>(inner.op)) broken("a nested loop whose inner side is not a scan");
    auto outer = outer_side;
    outer.insert(outer.end(), outer_.begin(), outer_.end());
    auto of_outer = [&](const Expr& e) { return e.kind == Expr::Kind::Column && std::ranges::contains(outer, e.col.table); };
    for (const auto* in = &inner; const auto* f = std::get_if<Filter>(&in->op); in = f->input.get()) {
      for (const auto& c : f->conjuncts) {
        // An evaluated conjunct reads what it reads, the Filter's check.
        if (c.kind != Expr::Kind::Compare || evaluated(c)) continue;
        if (left_outer && of_outer(c.args[0]) && (c.args[1].kind != Expr::Kind::Column || of_outer(c.args[1]))) continue;
        if (c.args[0].kind != Expr::Kind::Column || c.args[0].col.table != sc->table) {
          broken("a nested loop whose inner filter compares a column outside its inner side");
        }
        if (sc->covering) broken("a nested loop whose inner filter reads the row of a covering scan");
        if (c.args[1].kind == Expr::Kind::Column && std::ranges::find(outer, c.args[1].col.table) == outer.end()) {
          broken("a nested loop whose inner filter reads a column outside its outer side");
        }
      }
    }
  }

  // A choice point counts exactly its first plan's range: its object, its
  // prefix's parameters, its bounds and its direction; for a NULL split,
  // the whole prefix, which holds both of its ranges, or with no prefix the
  // whole object.
  static void counts_first(const Choice& c, const Scan& first, bool split) {
    auto same_range = [&] {
      // A NULL split's whole prefix; of none, the whole object.
      if (split && !first.prefix.empty()) return std::holds_alternative<std::monostate>(c.counted.rest);
      if (split) {
        const auto* r = std::get_if<Range>(&c.counted.rest);
        return r != nullptr && r->lo == KeyBound{} && r->hi == KeyBound{};
      }
      const auto* a = std::get_if<Range>(&c.counted.rest);
      const auto* b = std::get_if<Range>(&first.rest);
      if (a == nullptr || b == nullptr) return a == b;
      return a->lo == b->lo && a->hi == b->hi;
    };
    if (c.counted.object != first.object || c.counted.prefix != first.prefix || c.counted.reverse != first.reverse ||
        !same_range()) {
      broken("a choice point that counts another range than its first plan's");
    }
  }

  void node(const Node& n, const Node* parent) const {
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, Empty>) {
            // Reads nothing.
          } else if constexpr (std::is_same_v<T, PointGet>) {
            if (op.key.empty()) broken("a point lookup with no key part");
            for (const auto& e : op.key) null_checked(e);
          } else if constexpr (std::is_same_v<T, Scan>) {
            scan(op);
          } else if constexpr (std::is_same_v<T, NullSplitScan>) {
            scan(op.present);
            const auto* r = std::get_if<Range>(&op.present.rest);
            if (r == nullptr || r->lo.kind != KeyBound::Kind::NullPart || !r->lo.successor) {
              broken("a NULL split whose values do not start past the NULL part");
            }
          } else if constexpr (std::is_same_v<T, CountRange>) {
            scan(op.scan);
          } else if constexpr (std::is_same_v<T, KeyAggregates>) {
            // Each output COUNT(*), or MIN or MAX of the one part `arg`.
            auto counts = false;
            for (const auto& o : op.outputs) {
              if (o.kind != Expr::Kind::Aggregate || o.distinct) broken("an aggregate from the keys that is not a plain call");
              if (o.fn == Expr::Fn::Count && o.args.empty()) {
                counts = true;
              } else if ((o.fn != Expr::Fn::Min && o.fn != Expr::Fn::Max) || o.args.size() != 1 || !op.arg ||
                         o.args[0].kind != Expr::Kind::Column || o.args[0].col != *op.arg) {
                broken("an aggregate from the keys other than COUNT(*), or MIN or MAX of its part");
              }
            }
            if (op.outputs.empty()) broken("aggregates from the keys with no output");
            if (counts) scan(op.counted);
            if (op.arg) {
              scan(op.values);
              // Each is read into an int64_t.
              if (op.arg->type != PhysType::I64) broken("MIN or MAX from the keys of a column not held as I64");
              if (op.values.reverse) broken("MIN or MAX from the first entry of a reverse scan");
              if (op.arg->nullable && starts_at_nulls(op.values.rest)) {
                broken("MIN or MAX from a range that starts at its part's NULLs");
              }
              if (op.values.object != op.counted.object || op.values.prefix != op.counted.prefix) {
                broken("MIN or MAX from another range than the one counted");
              }
              if (op.values.covering) read(*op.arg);
            }
          } else if constexpr (std::is_same_v<T, IndexJoin>) {
            if (op.inner_key.empty()) broken("a join whose inner key has no part");
            if (Table::derived(op.inner)) broken("a derived relation looked up by key");
            if (!op.left_outer && !op.match.empty()) broken("an inner index join with match conjuncts");
            for (const auto& e : op.inner_key) {
              if (op.left_outer) {
                params(e);  // a NULL part matches nothing: codegen does not probe
              } else {
                null_checked(e);
              }
              reads(e);
              if (e.kind == Expr::Kind::Column) held_above(*op.outer, e.col);
            }
            // Left outer: its ON, the pair's, as a filter's conjuncts are.
            auto here = tables_of(*op.outer);
            here.push_back(op.inner);
            for (const auto& c : op.match) {
              std::vector<ColumnRef> cols;
              logical::columns_of(c, cols);
              for (const auto& col : cols) held_above(*op.outer, col);
              if (evaluated(c)) {
                evaluated_conjunct(c, here);
                continue;
              }
              if (logical::is_predicate(c)) {
                predicate(c, here);
                continue;
              }
              if (c.kind != Expr::Kind::Compare) continue;
              compared_columns(c);
              operand(c.args[1], c.args[0].col.table);
              reads(c);
            }
            node(*op.outer, &n);
          } else if constexpr (std::is_same_v<T, NestedLoop>) {
            auto outer = one_row_tables(*op.outer);
            if (!outer) {
              // Read once per outer row: no count of its own per row.
              if (loops(*op.outer).empty()) broken("a nested loop whose outer side is neither one row nor a loop");
              if (std::holds_alternative<Choice>(op.inner->op)) broken("a choice point read once per outer row");
              outer = tables_of(*op.outer);
            }
            // A group's scans check their own joins, the first one this one's.
            const auto group = group_scans(*op.inner);
            if (group.size() > 1 && !op.left_outer) broken("an inner nested loop whose inner side is a join");
            for (const auto* b : branches(*group[0])) inner_side(*b, *outer, op.left_outer);
            // Left outer: its row of NULLs is a row, so the inner side reads rows.
            for (const auto* g : group) {
              for (const auto* b : branches(*g)) {
                if (const auto* sc = scan_below(*b); op.left_outer && sc != nullptr && sc->covering) {
                  broken("a left outer nested loop whose inner scan covers");
                }
              }
            }
            if (!op.left_outer && !op.guard.empty()) broken("an inner nested loop with a guard");
            node(*op.outer, &n);
            // Left outer: the inner side's parameters are its guard's.
            auto before = guarded_.size();
            guarded_.insert(guarded_.end(), op.guard.begin(), op.guard.end());
            for (auto g : op.guard) param(g);
            // The inner side reads the outer side's rows too.
            auto outside = outer_.size();
            for (auto t : *outer) outer_.push_back(t);
            node(*op.inner, &n);
            outer_.resize(outside);
            guarded_.resize(before);
          } else if constexpr (std::is_same_v<T, HashJoin>) {
            // One hash table per plan: the choice by the budget counts one build side.
            if (++hashes_ > 1) broken("a plan with more than one hash join");
            if (op.keys.empty()) broken("a hash join with no key");
            // The hash table holds the row of the build side's one loop.
            if (loops(*op.build) != std::vector<std::uint32_t>{op.held}) {
              broken("a hash join whose build side is not one loop over the table it holds");
            }
            if (std::ranges::find(covering_, op.held) != covering_.end()) broken("a hash join that holds a covering scan's entry");
            if (Table::derived(op.held)) broken("a hash join that holds a derived relation's rows");
            auto probed = tables_of(*op.probe);
            if (std::ranges::find(probed, op.held) != probed.end()) broken("a hash join that holds a table its probe side reads");
            for (const auto& k : op.keys) {
              if (k.build.table != op.held) broken("a hash key outside the table held");
              if (std::ranges::find(probed, k.probe.table) == probed.end()) broken("a hash key outside the probe side");
              if (k.build.type != k.probe.type) broken("a hash key of two types");
              if (k.build.type == PhysType::F64) broken("a hash key on a DOUBLE column");
              read(k.probe);
            }
            node(*op.build, &n);
            node(*op.probe, &n);
          } else if constexpr (std::is_same_v<T, Choice>) {
            scan(op.counted);
            if (op.threshold < 0) broken("a choice point with a negative threshold");
            if (!op.below || !op.at_or_above) broken("a choice point without two plans");
            // The choice by the budget at a hash join counts its build side's
            // range; its other plan reads the same tables.
            if (const auto* h = hash_below(*op.below)) {
              const auto* built = scan_below(*h->build);
              if (built == nullptr || built->table != op.counted.table) {
                broken("a choice point at a hash join that counts another range than its build side's");
              }
              counts_first(op, *built, split_below(*h->build));
              // A table looked up again above a sort is read twice.
              auto distinct = [](std::vector<std::uint32_t> v) {
                std::ranges::sort(v);
                v.erase(std::ranges::unique(v).begin(), v.end());
                return v;
              };
              if (distinct(tables_of(*op.below)) != distinct(tables_of(*op.at_or_above))) {
                broken("a choice point at a hash join whose other plan reads other tables");
              }
              node(taken(op), &n);
              return;
            }
            // The choice by the budget at a grouped aggregate counts its
            // input's range; its other plan, streamed, reads the same tables.
            if (const auto* g = group_below(*op.below)) {
              const auto* other = group_below(*op.at_or_above);
              const auto* counted = scan_below(*g->input);
              if (g->streamed || other == nullptr || !other->streamed) {
                broken("a choice point at a grouped aggregate whose plans are not a structure and a stream");
              }
              if (counted == nullptr || counted->table != op.counted.table) {
                broken("a choice point at a grouped aggregate that counts another range than its input's");
              }
              counts_first(op, *counted, split_below(*g->input));
              auto a = tables_of(*op.below);
              auto b = tables_of(*op.at_or_above);
              std::ranges::sort(a);
              std::ranges::sort(b);
              if (a != b || g->keys != other->keys || g->exprs != other->exprs || g->dependent != other->dependent || g->aggs != other->aggs) {
                broken("a choice point at a grouped aggregate whose other plan groups other rows");
              }
              node(taken(op), parent);
              return;
            }
            const auto* first = scan_below(*op.below);
            const auto* second = scan_below(*op.at_or_above);
            if (first == nullptr || second == nullptr) {
              broken("a choice point whose plan is not a scan");
            }
            if (first->table != op.counted.table || second->table != op.counted.table) {
              broken("a choice point whose plans read another table than the one counted");
            }
            counts_first(op, *first, split_below(*op.below));
            node(taken(op), &n);
          } else if constexpr (std::is_same_v<T, Filter>) {
            // A HAVING compares a key or an aggregate of the groups below.
            if (const auto* g = group_below(*op.input)) {
              for (const auto& c : op.conjuncts) {
                if (c.kind != Expr::Kind::Compare || c.args.size() != 2 || !of_groups(*g, c.args[0]) ||
                    c.args[1].kind != Expr::Kind::Param) {
                  broken("a HAVING that compares no key or aggregate of its groups");
                }
                params(c);
              }
              node(*op.input, &n);
              return;
            }
            const auto here = tables_of(*op.input);
            for (const auto& c : op.conjuncts) {
              if (evaluated(c)) {
                evaluated_conjunct(c, here);
                continue;
              }
              if (logical::is_predicate(c)) {
                predicate(c, here);
                continue;
              }
              if (c.kind != Expr::Kind::Compare) continue;
              compared_columns(c);
              operand(c.args[1], c.args[0].col.table);
              reads(c);
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Sort>) {
            if (op.keys.empty()) broken("a sort with no key");
            if (op.keep < 0) broken("a sort that keeps a negative number of rows");
            if (op.groups) {
              // The sorter holds each group's key: the groups of a structure.
              const auto* g = group_below(*op.input);
              if (g == nullptr || g->streamed) broken("a sort of groups not over a structure of them");
              const auto columns = g->columns();
              for (const auto& k : op.keys) {
                const auto* c = std::get_if<ColumnRef>(&k.key);
                const auto* x = std::get_if<ExprTarget>(&k.key);
                auto known = c != nullptr ? std::ranges::find(columns, *c) != columns.end()
                                          : x->expr.kind != Expr::Kind::Column && of_groups(*g, x->expr);
                // An AVG's quotient is no value a sort key holds.
                if (!known || (x != nullptr && x->expr.kind == Expr::Kind::Aggregate && x->expr.fn == Expr::Fn::Avg)) {
                  broken("a sort of groups by other than a key or an aggregate of them");
                }
                if (!ordered(c != nullptr ? c->type : x->expr.phys())) broken("a sort of groups by a value no sort key orders");
              }
              node(*op.input, &n);
              return;
            }
            if (of_derived(*op.input)) broken("a sort of a derived relation's rows, which no sorter holds");
            // A sorter per loop it holds, outer first, each holding its
            // loop's row; a covering scan's entry has none.
            auto held = op.payloads.begin();
            for (auto t : loops(*op.input)) {
              if (held != op.payloads.end() && *held == t) ++held;
            }
            if (held != op.payloads.end()) broken("a sort whose sorters hold other rows than its loops'");
            for (auto t : op.payloads) {
              if (std::ranges::find(covering_, t) != covering_.end()) broken("a sort over a covering scan");
            }
            auto in = tables_of(*op.input);
            for (const auto& k : op.keys) {
              std::vector<ColumnRef> cols;
              if (const auto* c = std::get_if<ColumnRef>(&k.key)) {
                if (!ordered(c->type)) broken("a sort by a value no sort key orders");
                cols.push_back(*c);
              } else {
                const auto& x = std::get<ExprTarget>(k.key).expr;
                if (!ordered(x.phys())) broken("a sort by a value no sort key orders");
                value(x);
                params(x);
                logical::columns_of(x, cols);
              }
              for (const auto& c : cols) {
                if (std::ranges::find(in, c.table) == in.end()) broken("a sort key outside its input's tables");
                read(c);
              }
            }
            // A row's NULL is tested before it is added, from a row in hand.
            for (const auto& c : op.not_null) {
              if (std::ranges::find(in, c.table) == in.end()) broken("a sort's NULL test outside its input's tables");
              read(c);
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Limit>) {
            if (parent == nullptr || (!std::holds_alternative<Emit>(parent->op) && !std::holds_alternative<GroupEmit>(parent->op))) {
              broken("a LIMIT not under the rows emitted");
            }
            if (op.offset < 0 || op.offset > op.n) broken("a LIMIT whose OFFSET is negative or past it");
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Emit>) {
            for (const auto& t : op.targets) {
              if (const auto* c = std::get_if<ColumnRef>(&t)) {
                read(*c);
                held_above(*op.input, *c);
              } else if (const auto* x = std::get_if<ExprTarget>(&t)) {
                value(x->expr);
                params(x->expr);
                std::vector<ColumnRef> cols;
                logical::columns_of(x->expr, cols);
                for (const auto& c : cols) {
                  read(c);
                  held_above(*op.input, c);
                }
              }
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Aggregate>) {
            if (op.agg.kind != Expr::Kind::Aggregate) broken("an aggregate that is not an aggregate call");
            if (op.agg.fn != Expr::Fn::Count && op.agg.fn != Expr::Fn::Sum) {
              broken("an aggregate row of other than COUNT or SUM");
            }
            if ((op.agg.fn != Expr::Fn::Count || op.agg.distinct) && op.agg.args.empty()) {
              broken("SUM or COUNT(DISTINCT) with no argument");
            }
            if (op.agg.fn == Expr::Fn::Sum && (op.agg.distinct || op.agg.args[0].phys() != PhysType::I64)) {
              broken("an aggregate row of a SUM of DISTINCT values or of other than an integer");
            }
            argument(op.agg);
            reads(op.agg);
            if (of_derived(*op.input)) broken("an aggregate row over a derived relation, which only a grouped aggregate reads");
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, GroupAggregate>) {
            // Over Empty no row is read: a key or an argument of a table the
            // constant-false WHERE or ON emptied names a column of no row.
            auto in = tables_of(*op.input);
            const auto no_rows = std::holds_alternative<Empty>(op.input->op);
            auto of_input = [&](const ColumnRef& c) { return no_rows || std::ranges::find(in, c.table) != in.end(); };
            if (!op.streamed && op.keyless()) broken("a structure of groups with no key");
            if (op.keyless() && !op.dependent.empty()) broken("a dependent column of one group of every row");
            // An expression key: computed per row, so never streamed; of a
            // type a sort key holds and equality groups as PostgreSQL's (no
            // CHAR, open question 9); never an aggregate's or random()'s.
            if (op.streamed && !op.exprs.empty()) broken("a streamed GROUP BY key that is an expression");
            for (const auto& x : op.exprs) {
              if (x.kind == Expr::Kind::Column) broken("an expression key that is a column");
              if (!sortable(x.phys()) || x.type.kind == SqlKind::Char) broken("an expression key of a type no sort key groups");
              std::function<bool(const Expr&)> random = [&](const Expr& e) {
                return e.kind == Expr::Kind::Random || std::ranges::any_of(e.args, random);
              };
              if (random(x)) broken("an expression key of random()");
              value(x);
              params(x);
              std::vector<ColumnRef> cols;
              logical::columns_of(x, cols);
              for (const auto& col : cols) {
                if (!of_input(col)) broken("a GROUP BY key outside its input's tables");
                if (Table::derived(col.table)) broken("an expression key of a derived relation's columns");
                read(col);
                held_above(*op.input, col);
              }
            }
            const auto columns = op.columns();
            for (const auto& k : columns) {
              if (!of_input(k)) broken("a GROUP BY key outside its input's tables");
              if (op.streamed && k.type != PhysType::I64 && k.type != PhysType::Bool) broken("a streamed GROUP BY key held in no local");
              read(k);
              held_above(*op.input, k);
            }
            for (const auto& d : op.dependent) {
              if (std::ranges::find(op.keys, d) != op.keys.end()) broken("a dependent column that is a key");
            }
            // A structure holds a row per group for each column it reads
            // from one; a stream holds no row.
            if (!op.streamed) {
              for (auto t : group_layout(columns, op.aggs).held) {
                if (std::ranges::find(covering_, t) != covering_.end()) broken("a structure of groups that holds a covering scan's entry");
                if (Table::derived(t)) broken("a structure of groups that holds a row of a derived relation");
              }
            }
            for (const auto& a : op.aggs) {
              if (a.kind != Expr::Kind::Aggregate) broken("an aggregate that is not an aggregate call");
              if ((a.fn != Expr::Fn::Count || a.distinct) && a.args.empty()) broken("an aggregate call with no argument");
              argument(a);
              std::vector<ColumnRef> cols;
              logical::columns_of(a, cols);
              for (const auto& c : cols) {
                if (!of_input(c)) broken("an aggregate's argument outside its input's tables");
                held_above(*op.input, c);
              }
              reads(a);
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, GroupEmit>) {
            // Each output a key or an aggregate of the groups of every plan
            // the rows may come from.
            std::vector<const Node*> below{op.input.get()};
            if (const auto* l = std::get_if<Limit>(&op.input->op)) below = {l->input.get()};
            if (const auto* c = std::get_if<Choice>(&below[0]->op)) below = {c->below.get(), c->at_or_above.get()};
            for (const auto* b : below) {
              const auto* g = group_below(*b);
              if (g == nullptr) broken("rows of groups over no grouped aggregate");
              for (const auto& o : op.outputs) {
                if (!of_groups(*g, o)) broken("a grouped output that is no key or aggregate of its groups");
              }
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Derived>) {
            // Its columns are its query's outputs, in order, each of the
            // output's type: what codegen binds to a local of that type.
            if (!Table::derived(op.table)) broken("a derived relation with the id of a table");
            const auto* e = std::get_if<GroupEmit>(&op.input->op);
            if (e == nullptr) broken("a derived relation whose query's rows are not a GroupEmit's");
            if (e->outputs.size() != op.columns.size()) broken("a derived relation of other columns than its query gives");
            for (std::size_t i = 0; i < op.columns.size(); ++i) {
              const auto& c = op.columns[i];
              const auto& o = e->outputs[i];
              if (c.table != op.table || c.col != i || o.type.kind == SqlKind::Numeric || c.type != o.phys()) {
                broken("a derived relation's column that is not its query's output");
              }
            }
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Insert>) {
            if (op.rows.empty()) broken("an insert of no row");
            for (const auto& row : op.rows) {
              if (row.empty()) sets_none("insert");
              set_list(op.table, row);
              std::vector<ColumnRef> read;
              for (const auto& [col, e] : row) logical::columns_of(e, read);
              if (!read.empty()) broken("an insert of a value over a column");
            }
            for (const auto& c : op.checks) params(c);
            partial(op.partial);
            view_checks(op.view_checks, op.arbiter);
            returned(op.table, op.returning);
            if (!op.update.empty()) {
              if (!op.arbiter) broken("an insert's update with no arbiter");
              if (op.update.size() != op.rows.size()) broken("an insert's update lists not one per row");
              for (const auto& set : op.update) {
                if (set.empty() && op.excluded.empty()) sets_none("update");
                set_list(op.table, set);
                if (std::ranges::any_of(set, [&](const auto& s) { return std::ranges::contains(op.excluded, s.first, &std::pair<ColumnRef, Expr>::first); })) {
                  broken("an insert's update that sets a column twice");
                }
              }
            } else if (!op.excluded.empty()) {
              broken("an insert's columns from the row proposed with no update");
            }
            set_list(op.table, op.excluded);
            set_list(op.table, op.generated);
            set_list(op.table, op.update_generated);
          } else if constexpr (std::is_same_v<T, InsertFrom>) {
            if (parent != nullptr) broken("an insert of a query's rows under another operator");
            const auto* e = std::get_if<Emit>(&op.input->op);
            if (e == nullptr) broken("an insert of a query's rows that are not an Emit's");
            if (e->targets.size() != op.columns.size()) broken("an insert of a query of other columns than it fills");
            for (std::size_t i = 0; i < op.columns.size(); ++i) {
              const auto& [to, declared, value] = op.columns[i];
              if (to.table != op.table) broken("an insert into a column of another table");
              if (phys_type(declared) != to.type) broken("an insert into a column held as another type than it is declared");
              // The target gives the value as its SQL type says: an
              // expression of that type, a column or parameter held as it.
              const auto given = std::visit(
                  [&](const auto& t) -> bool {
                    using U = std::decay_t<decltype(t)>;
                    if constexpr (std::is_same_v<U, ExprTarget>) {
                      return t.expr.type == value;
                    } else {
                      return t.type == phys_type(value);
                    }
                  },
                  e->targets[i]);
              if (!given) broken("an insert of a query's value of another type than it states");
              if (!assigns(value, declared)) broken("an insert of a value into a column of a type it does not convert to");
            }
            for (const auto& [col, x] : op.fixed) {
              if (x.kind != Expr::Kind::Param) broken("an insert's fixed column set from other than a parameter");
              param(x.param);
            }
            for (const auto& c : op.checks) params(c);
            set_list(op.table, op.generated);
            partial(op.partial);
            view_checks(op.view_checks, op.arbiter);
            returned(op.table, op.returning);
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Update>) {
            returned(op.table, op.returning);
            for (const auto& c : op.checks) params(c);
            partial(op.partial);
            if (op.set.empty()) sets_none("update");
            set_list(op.table, op.set);
            set_list(op.table, op.generated);
            node(*op.input, &n);
          } else if constexpr (std::is_same_v<T, Delete>) {
            returned(op.table, op.returning);
            node(*op.input, &n);
          }
        },
        n.op);
  }

  const Plan& p_;
  const std::vector<Sub>& subs_;  // the statement's: an arm's InSet reads them
  std::vector<const Choice*> second_;    // the choice points whose second plan is taken
  std::vector<std::uint32_t> covering_;  // every table a covering scan reads, in the branches taken
  // The parameters an outer nested loop's guard checks, while its inner
  // side is checked.
  mutable std::vector<std::uint32_t> guarded_;
  // The tables of the loops outside the inner side being checked.
  mutable std::vector<std::uint32_t> outer_;
  mutable std::size_t hashes_{0};  // the hash joins of the combination being checked
};

}  // namespace

void check(const Plan& p) { Checker{p}.plan(); }

namespace {

// Each choice point under n, outer first.
template <typename F>
void each_choice(Node& n, const F& f) {
  std::visit(
      [&](auto& op) {
        using T = std::decay_t<decltype(op)>;
        if constexpr (std::is_same_v<T, Choice>) {
          f(op);
          each_choice(*op.below, f);
          each_choice(*op.at_or_above, f);
        } else if constexpr (std::is_same_v<T, IndexJoin>) {
          each_choice(*op.outer, f);
        } else if constexpr (std::is_same_v<T, NestedLoop>) {
          each_choice(*op.outer, f);
          each_choice(*op.inner, f);
        } else if constexpr (std::is_same_v<T, HashJoin>) {
          each_choice(*op.build, f);
          each_choice(*op.probe, f);
        } else if constexpr (requires { op.input; }) {
          each_choice(*op.input, f);
        }
      },
      n.op);
}

}  // namespace

auto choices(const Plan& p) -> std::size_t {
  if (!p.root) return 0;
  std::size_t n = 0;
  each_choice(*p.root, [&](const Choice&) { ++n; });
  return n;
}

void override_thresholds(Plan& p, const std::vector<std::int64_t>& t) {
  if (t.size() != choices(p)) throw std::logic_error{"physical plan: a threshold per choice point"};
  std::size_t i = 0;
  each_choice(*p.root, [&](Choice& c) { c.threshold = t[i++]; });
}

}  // namespace bytecask::sql::physical
