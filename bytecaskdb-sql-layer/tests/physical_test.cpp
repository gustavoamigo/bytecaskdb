// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// physical::check refuses each plan the types allow but codegen can't
// print: a compiler bug, raised as std::logic_error, never a plan.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

import bytecask.sql.physical;
import bytecask.sql.text;

using namespace bytecask::sql;
using physical::node;

namespace {

auto plan(physical::NodePtr root, std::vector<std::uint32_t> null_checks = {0, 1}, std::size_t params = 2)
    -> physical::Plan {
  physical::Plan p;
  p.root = std::move(root);
  p.constants = {{"TBL_1", 1, "t"}};
  p.catalog_version = 1;
  p.param_types = std::vector<PhysType>(params, PhysType::I64);
  p.null_checks = std::move(null_checks);
  return p;
}

auto p(std::uint32_t n) -> logical::Expr { return logical::param(n, SqlType{SqlKind::BigInt}); }

const logical::ColumnRef kId{1, 0, PhysType::I64, false};
const logical::ColumnRef kD{1, 1, PhysType::F64, true};
const logical::ColumnRef kV{1, 2, PhysType::I64, true};
const logical::ColumnRef kB{1, 3, PhysType::Bytes, false};

auto get(std::vector<logical::Expr> key, bool for_update = false) -> physical::NodePtr {
  return node(physical::PointGet{1, std::move(key), for_update});
}

// A forward scan of index 3.
auto scan(std::vector<logical::Expr> prefix, std::variant<std::monostate, physical::Range> rest, bool covering = false,
          bool for_update = false) -> physical::Scan {
  return {1, 3, std::move(prefix), std::move(rest), false, covering, for_update};
}

auto emit(physical::NodePtr in, std::vector<logical::ColumnRef> targets = {kId}) -> physical::NodePtr {
  return node(physical::Emit{std::move(in), {targets.begin(), targets.end()}});
}

auto value(logical::Expr e) -> physical::KeyBound { return {physical::KeyBound::Kind::Value, std::move(e), false}; }

// The rule check names, or "" if it accepts the plan.
auto refusal(const physical::Plan& plan) -> std::string {
  try {
    physical::check(plan);
  } catch (const std::logic_error& e) {
    return e.what();
  }
  return "";
}

void refused(const physical::Plan& plan, const std::string& rule) {
  auto why = refusal(plan);
  INFO(why);
  CHECK(why.find(rule) != std::string::npos);
}

}  // namespace

TEST_CASE("physical: check refuses what codegen can't print", "[sql][physical]") {
  CHECK(refusal(plan(emit(get({p(0)})))).empty());
  CHECK(refusal(plan(emit(get({p(0)}), {}))).empty());
  refused(plan(emit(get({}))), "no key part");
  refused(plan(emit(get({p(2)}))), "past the statement's");
  refused(plan(emit(get({p(1)})), {0}), "does not check for NULL");

  refused(plan(emit(node(scan({}, {})))), "an equality prefix or a range");
  refused(plan(emit(node(scan({p(0)}, {}))), {}), "does not check for NULL");
  CHECK(refusal(plan(emit(node(scan({}, physical::Range{value(p(0)), {}}))), {0})).empty());
  CHECK(refusal(plan(emit(node(scan({p(0)}, physical::Range{value(p(1)), {}}))))).empty());
  refused(plan(emit(node(scan({}, physical::Range{{}, value(p(2))}))), {0}), "past the statement's");
  refused(plan(emit(node(scan({}, physical::Range{value(p(0)), {}}))), {}), "does not check for NULL");
  refused(plan(emit(node(scan({}, physical::Range{value(p(0)), {}}))), {0, 2}), "past the statement's");
  // $n ± k is computed once, before anything is read.
  auto sum = logical::binary(logical::Expr::Kind::Sub, p(0), logical::constant(20, SqlType{SqlKind::Integer}),
                             SqlType{SqlKind::Integer});
  auto by_sum = plan(emit(node(scan({}, physical::Range{value(sum), {}}))), {0});
  refused(by_sum, "does not compute");
  by_sum.computed.push_back({0, -20, 1});
  CHECK(refusal(by_sum).empty());

  CHECK(refusal(plan(emit(node(scan({p(0)}, {}, true))))).empty());
  refused(plan(emit(node(scan({p(0)}, {}, true)), {kD})), "DOUBLE column read from a key");
  // A full scan, of the primary key or of an index.
  CHECK(refusal(plan(emit(node(physical::Scan{1, 1, {}, physical::Range{}, false, false, false})), {})).empty());
  CHECK(refusal(plan(emit(node(scan({}, physical::Range{}))), {})).empty());
  refused(plan(emit(node(scan({p(0)}, {}, true, true)))), "FOR UPDATE scan that covers");
  CHECK(refusal(plan(emit(node(scan({p(0)}, {}, false, true))))).empty());
  // The NULL split's values start past the NULL part.
  refused(plan(emit(node(physical::NullSplitScan{scan({p(0)}, {})}))), "past the NULL part");
  auto past_nulls = physical::Range{{physical::KeyBound::Kind::NullPart, std::nullopt, true}, {}};
  CHECK(refusal(plan(emit(node(physical::NullSplitScan{scan({p(0)}, past_nulls)})))).empty());
  auto reverse = scan({p(0)}, past_nulls);
  reverse.reverse = true;
  // Aggregates from the keys: COUNT(*) of the range, MIN and MAX of the
  // one part after its prefix, from a forward scan past its NULLs.
  auto call = [](logical::Expr::Fn fn, std::optional<logical::ColumnRef> arg) {
    auto e = logical::expr(logical::Expr::Kind::Aggregate, SqlType{SqlKind::BigInt});
    e.fn = fn;
    if (arg) e.args.push_back(logical::column(*arg, SqlType{SqlKind::BigInt}));
    return e;
  };
  const auto count = call(logical::Expr::Fn::Count, std::nullopt);
  const auto min_id = call(logical::Expr::Fn::Min, kId);
  const auto max_id = call(logical::Expr::Fn::Max, kId);
  const auto counted = scan({p(0)}, {});
  const auto forward = scan({p(0)}, past_nulls);
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, forward, kId, {count, max_id, min_id}, true}))).empty());
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, counted, std::nullopt, {count}, true}))).empty());
  refused(plan(node(physical::KeyAggregates{counted, reverse, kId, {min_id}, true})), "reverse scan");
  refused(plan(node(physical::KeyAggregates{counted, forward, std::nullopt, {max_id}, true})), "MIN or MAX of its part");
  refused(plan(node(physical::KeyAggregates{counted, forward, kD, {max_id}, true})), "MIN or MAX of its part");
  auto other_range = scan({p(0), p(1)}, past_nulls);
  refused(plan(node(physical::KeyAggregates{counted, other_range, kId, {count, min_id}, true})), "another range");
  // Of a nullable part, the values' range starts past its NULLs whenever its
  // low end is open: a prefix alone, a full scan's Range{}, or an upper
  // bound alone would start at them.
  const auto min_v = call(logical::Expr::Fn::Min, kV);
  const auto max_v = call(logical::Expr::Fn::Max, kV);
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, forward, kV, {min_v, max_v}, true}))).empty());
  const auto upper_past_nulls = physical::Range{{physical::KeyBound::Kind::NullPart, std::nullopt, true}, value(p(1))};
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, scan({p(0)}, upper_past_nulls), kV, {min_v}, true}))).empty());
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, scan({p(0)}, physical::Range{value(p(1)), {}}), kV, {min_v},
                                                  true})))
            .empty());
  const auto at_nulls = physical::KeyBound{physical::KeyBound::Kind::NullPart, std::nullopt, false};
  for (const auto& open : {scan({p(0)}, {}), scan({p(0)}, physical::Range{}), scan({p(0)}, physical::Range{{}, value(p(1))}),
                           scan({p(0)}, physical::Range{at_nulls, {}}), scan({p(0)}, physical::Range{at_nulls, value(p(1))})}) {
    refused(plan(node(physical::KeyAggregates{counted, open, kV, {min_v}, true})), "starts at its part's NULLs");
    refused(plan(node(physical::KeyAggregates{counted, open, kV, {max_v}, true})), "starts at its part's NULLs");
    // past_nulls, what the search starts the values at, moves each past the
    // NULLs, keeping its high end.
    auto past = open;
    past.rest = physical::past_nulls(open.rest);
    CHECK(!physical::starts_at_nulls(past.rest));
    const auto* r = std::get_if<physical::Range>(&past.rest);
    REQUIRE(r != nullptr);
    CHECK(r->lo == physical::KeyBound{physical::KeyBound::Kind::NullPart, std::nullopt, true});
    const auto* was = std::get_if<physical::Range>(&open.rest);
    CHECK(r->hi == (was == nullptr ? physical::KeyBound{} : was->hi));
    CHECK(refusal(plan(node(physical::KeyAggregates{counted, past, kV, {min_v, max_v}, true}))).empty());
  }
  // A range that starts past the NULLs, or at a value, is kept as it is.
  CHECK(std::get<physical::Range>(physical::past_nulls(upper_past_nulls)).hi == value(p(1)));
  CHECK(std::get<physical::Range>(physical::past_nulls(physical::Range{value(p(1)), {}})).lo == value(p(1)));
  // Not nullable: no NULLs to skip.
  CHECK(refusal(plan(node(physical::KeyAggregates{counted, counted, kId, {min_id}, true}))).empty());
  // Each MIN or MAX is read into an int64_t: a column held otherwise is refused.
  const auto max_b = call(logical::Expr::Fn::Max, kB);
  refused(plan(node(physical::KeyAggregates{counted, counted, kB, {max_b}, true})), "not held as I64");
  // The aggregate row is COUNT's or SUM's; MIN and MAX are a GroupAggregate's.
  refused(plan(node(physical::Aggregate{node(scan({p(0)}, {})), min_id, true})), "other than COUNT or SUM");
  refused(plan(node(physical::Limit{get({p(0)}), 1})), "LIMIT not under");
  CHECK(refusal(plan(emit(node(physical::Limit{get({p(0)}), 1})))).empty());

  refused(plan(node(physical::Insert{1, {}})), "an insert of no row");
  refused(plan(node(physical::Insert{1, {{}}})), "sets no column");
  refused(plan(node(physical::Update{get({p(0)}), 1, {}})), "sets no column");
  // A SET value is any value over the row as read, held as its column is,
  // each column set once.
  auto d_minus = logical::binary(logical::Expr::Kind::Sub, logical::column(kD, SqlType{SqlKind::Double}), p(1),
                                 SqlType{SqlKind::Double});
  CHECK(refusal(plan(node(physical::Update{get({p(0)}), 1, {{kD, d_minus}}}))).empty());
  refused(plan(node(physical::Update{get({p(0)}), 1, {{kId, logical::column(kD, SqlType{SqlKind::Double})}}})),
          "held as another type");
  refused(plan(node(physical::Update{get({p(0)}), 1, {{kD, d_minus}, {kD, d_minus}}})), "sets a column twice");
  auto other = kD;
  other.table = 2;
  refused(plan(node(physical::Update{get({p(0)}), 1, {{other, p(1)}}})), "of another table");
  // INSERT … SELECT checks each value's SQL type against its column's
  // declared one, not only how both are held: a DECIMAL of another scale, a
  // DATE into an integer or TIMESTAMP into TIMESTAMPTZ (all I64) never reach
  // codegen.
  auto insert_from = [](SqlType declared, SqlType value, logical::ColumnRef from = kV) {
    auto to = kV;
    to.type = phys_type(declared);
    from.type = phys_type(value);
    return plan(node(physical::InsertFrom{emit(get({p(0)}), {from}), 1, {{to, declared, value}}, {}, {}, {}}));
  };
  const SqlType dec2{SqlKind::Decimal, 0, 10, 2};
  const SqlType dec3{SqlKind::Decimal, 0, 10, 3};
  // Stored as it is: an integer into another, which the row builder checks;
  // a string into another string type. The binder casts every other pair
  // to the column's own type (#904 S1).
  CHECK(refusal(insert_from(SqlType{SqlKind::Integer}, SqlType{SqlKind::BigInt})).empty());
  CHECK(refusal(insert_from(SqlType{SqlKind::Varchar, 5}, SqlType{SqlKind::Text}, kB)).empty());
  CHECK(refusal(insert_from(SqlType{SqlKind::Char, 3}, SqlType{SqlKind::Text}, kB)).empty());
  const auto no_convert = "of a type it does not convert to";
  refused(insert_from(dec2, SqlType{SqlKind::Decimal, 0, 6, 2}), no_convert);
  refused(insert_from(SqlType{SqlKind::Double}, SqlType{SqlKind::Integer}), no_convert);
  refused(insert_from(SqlType{SqlKind::Real}, SqlType{SqlKind::Double}, kD), no_convert);
  refused(insert_from(SqlType{SqlKind::Text}, SqlType{SqlKind::Char, 3}, kB), no_convert);
  refused(insert_from(dec3, dec2), no_convert);
  refused(insert_from(SqlType{SqlKind::Integer}, dec2), no_convert);
  refused(insert_from(SqlType{SqlKind::BigInt}, SqlType{SqlKind::Date}), no_convert);
  refused(insert_from(SqlType{SqlKind::TimestampTz}, SqlType{SqlKind::Timestamp}), no_convert);
  refused(insert_from(SqlType{SqlKind::Double}, dec2), no_convert);
  // A target held otherwise than its stated type says, or a column than its
  // declared type says.
  auto stated = insert_from(SqlType{SqlKind::BigInt}, SqlType{SqlKind::BigInt});
  std::get<physical::InsertFrom>(stated.root->op).columns[0].value = SqlType{SqlKind::Text};
  refused(stated, "of another type than it states");
  auto held = insert_from(SqlType{SqlKind::BigInt}, SqlType{SqlKind::BigInt});
  std::get<physical::InsertFrom>(held.root->op).columns[0].column.type = PhysType::F64;
  refused(held, "held as another type than it is declared");
  refused(plan(node(physical::Delete{get({}), 1})), "no key part");
  auto no_constants = plan(node(physical::Delete{get({p(0)}), 1}));
  no_constants.constants.clear();
  refused(no_constants, "no constants");
}

TEST_CASE("physical: a nested loop reads its inner scan once, under one outer row", "[sql][physical]") {
  const logical::ColumnRef inner_col{2, 1, PhysType::I64, true};
  const logical::ColumnRef other{3, 0, PhysType::I64, false};
  auto col = [](const logical::ColumnRef& c) { return logical::column(c, SqlType{SqlKind::BigInt}); };
  auto inner = [] { return node(physical::Scan{2, 4, {p(1)}, {}, false, false, false}); };
  auto loop = [](physical::NodePtr outer, physical::NodePtr in) {
    return emit(node(physical::NestedLoop{std::move(outer), std::move(in)}));
  };
  // The inner scan under a join conjunct: its column, then one of `c`'s.
  auto joined = [&](const logical::ColumnRef& c) {
    return node(physical::Filter{inner(), {logical::compare(ast::Compare::Op::Eq, col(inner_col), col(c))}});
  };
  CHECK(refusal(plan(loop(get({p(0)}), inner()))).empty());
  // Under an outer loop, read once per outer row: never with a count of its own.
  CHECK(refusal(plan(loop(node(scan({p(0)}, {})), inner()))).empty());
  auto counted = [&] {
    return node(physical::Choice{physical::Scan{2, 4, {p(1)}, {}, false, false, false}, 10, inner(), inner()});
  };
  CHECK(refusal(plan(loop(get({p(0)}), counted()))).empty());
  refused(plan(loop(node(scan({p(0)}, {})), counted())), "a choice point read once per outer row");
  refused(plan(loop(node(physical::Insert{1, {{{kId, p(0)}}}}), inner())), "neither one row nor a loop");
  refused(plan(loop(get({p(0)}), get({p(1)}))), "inner side is not a scan");
  // A join conjunct reads a column of the outer side: of its point lookup,
  // or of a table it looks up by key.
  CHECK(refusal(plan(loop(get({p(0)}), joined(kId)))).empty());
  refused(plan(loop(get({p(0)}), joined(other))), "reads a column of neither side");
  // Or another column of the inner scan's own row (ON f.pid = p.id AND f.a > f.b).
  CHECK(refusal(plan(loop(get({p(0)}), joined({2, 2, PhysType::I64, false})))).empty());
  CHECK(refusal(plan(loop(node(physical::IndexJoin{get({p(0)}), 3, {p(0)}}), joined(other)))).empty());
  // Its first column is the inner table's, read from the inner scan's row:
  // never another table's, and never over a scan that covers.
  auto outer_first = node(physical::Filter{inner(), {logical::compare(ast::Compare::Op::Eq, col(kId), col(inner_col))}});
  refused(plan(loop(get({p(0)}), std::move(outer_first))), "compares a column outside its inner side");
  auto covered = node(physical::Filter{node(physical::Scan{2, 4, {p(1)}, {}, false, true, false}),
                                       {logical::compare(ast::Compare::Op::Eq, col(inner_col), col(kId))}});
  refused(plan(loop(get({p(0)}), std::move(covered))), "reads the row of a covering scan");
}

TEST_CASE("physical: a choice point counts its first plan's range, and each plan is a scan of its table",
          "[sql][physical][choice]") {
  // Of index 3 by p0, or of index 5 by p1, each a scan of table 1.
  auto by = [](std::uint32_t object, std::uint32_t param) {
    return physical::Scan{1, object, {p(param)}, {}, false, false, false};
  };
  auto choice = [&](physical::Scan counted, physical::NodePtr below, physical::NodePtr at_or_above, std::int64_t t) {
    return emit(node(physical::Choice{std::move(counted), t, std::move(below), std::move(at_or_above)}));
  };
  CHECK(refusal(plan(choice(by(3, 0), node(by(3, 0)), node(by(5, 1)), 100))).empty());
  // Its thresholds overridden, as alternatives agree runs each plan.
  CHECK(refusal(plan(choice(by(3, 0), node(by(3, 0)), node(by(5, 1)), 0))).empty());
  refused(plan(choice(by(3, 0), node(by(3, 0)), node(by(5, 1)), -1)), "negative threshold");
  refused(plan(choice(by(5, 1), node(by(3, 0)), node(by(5, 1)), 100)), "counts another range");
  refused(plan(choice(by(3, 0), node(by(3, 0)), get({p(0)}), 100)), "plan is not a scan");
  auto other_table = by(5, 1);
  other_table.table = 2;
  refused(plan(choice(by(3, 0), node(by(3, 0)), node(other_table), 100)), "read another table");
  refused(plan(choice(by(3, 0), node(by(3, 0)), node(by(5, 2)), 100)), "past the statement's");
  // A DOUBLE target from a key, on either plan.
  auto covering = by(5, 1);
  covering.covering = true;
  refused(plan(emit(node(physical::Choice{by(3, 0), 100, node(by(3, 0)), node(covering)}), {kD})),
          "DOUBLE column read from a key");

  // The count is of the first plan's whole range: its prefix's parameters,
  // its bounds and its direction.
  auto ranged = [&](logical::Expr lo, bool successor, bool reverse) {
    auto s = physical::Scan{1, 3, {p(0)}, physical::Range{{physical::KeyBound::Kind::Value, std::move(lo), successor}, {}},
                            reverse, false, false};
    return s;
  };
  CHECK(refusal(plan(choice(ranged(p(1), false, false), node(ranged(p(1), false, false)), node(by(5, 1)), 9))).empty());
  refused(plan(choice(ranged(p(0), false, false), node(ranged(p(1), false, false)), node(by(5, 1)), 9)),
          "counts another range");
  refused(plan(choice(ranged(p(1), true, false), node(ranged(p(1), false, false)), node(by(5, 1)), 9)),
          "counts another range");
  refused(plan(choice(ranged(p(1), false, true), node(ranged(p(1), false, false)), node(by(5, 1)), 9)),
          "counts another range");
  refused(plan(choice(by(3, 1), node(by(3, 0)), node(by(5, 1)), 9)), "counts another range");
  refused(plan(choice(ranged(p(1), false, false), node(by(3, 0)), node(by(5, 1)), 9)), "counts another range");
  // A NULL split's count is of its whole prefix, which holds both its ranges.
  auto past_nulls = physical::Range{{physical::KeyBound::Kind::NullPart, std::nullopt, true}, {}};
  auto split = [&] { return node(physical::NullSplitScan{physical::Scan{1, 3, {p(0)}, past_nulls, false, false, false}}); };
  CHECK(refusal(plan(choice(by(3, 0), split(), node(by(5, 1)), 9))).empty());
  refused(plan(choice(physical::Scan{1, 3, {p(0)}, past_nulls, false, false, false}, split(), node(by(5, 1)), 9)),
          "counts another range");

  physical::Plan two = plan(choice(by(3, 0), node(by(3, 0)), node(by(5, 1)), 100));
  CHECK(physical::choices(two) == 1);
  physical::override_thresholds(two, {0});
  CHECK(std::get<physical::Choice>(std::get<physical::Emit>(two.root->op).input->op).threshold == 0);
  CHECK_THROWS_AS(physical::override_thresholds(two, {0, 0}), std::logic_error);
}

TEST_CASE("physical: a DOUBLE column is never read from a key, wherever codegen reads it", "[sql][physical]") {
  const logical::ColumnRef other{2, 0, PhysType::I64, false};
  auto col = [](const logical::ColumnRef& c, SqlKind k = SqlKind::BigInt) { return logical::column(c, SqlType{k}); };
  auto covering = [] { return node(scan({p(0)}, {}, true)); };
  // The inner key of an index join, built from the outer row.
  CHECK(refusal(plan(emit(node(physical::IndexJoin{node(scan({p(0)}, {})), 2, {col(kD, SqlKind::Double)}}), {other})))
            .empty());
  refused(plan(emit(node(physical::IndexJoin{covering(), 2, {col(kD, SqlKind::Double)}}), {other})),
          "DOUBLE column read from a key");
  // A filter's operand, a column of another table.
  auto by_double = logical::compare(ast::Compare::Op::Eq, col(other), col(kD, SqlKind::Double));
  refused(plan(emit(node(physical::Filter{node(physical::IndexJoin{covering(), 2, {p(1)}}), {by_double}}), {other})),
          "DOUBLE column read from a key");
  // An aggregate's argument.
  auto count_d = logical::expr(logical::Expr::Kind::Aggregate, SqlType{SqlKind::BigInt});
  count_d.fn = logical::Expr::Fn::Count;
  count_d.args.push_back(col(kD, SqlKind::Double));
  CHECK(refusal(plan(node(physical::Aggregate{node(scan({p(0)}, {})), count_d, true}))).empty());
  refused(plan(node(physical::Aggregate{covering(), count_d, true})), "DOUBLE column read from a key");
  // An expression as the argument: one eval prints, of DISTINCT values too
  // (keyed by its value, #904 G2), but not one no sort key holds or of CHAR type.
  auto sum_e = logical::expr(logical::Expr::Kind::Aggregate, SqlType{SqlKind::BigInt});
  sum_e.fn = logical::Expr::Fn::Sum;
  sum_e.args.push_back(logical::binary(logical::Expr::Kind::Add, col(kId), col(kV), SqlType{SqlKind::BigInt}));
  CHECK(refusal(plan(node(physical::Aggregate{node(scan({p(0)}, {})), sum_e, true}))).empty());
  auto count_e = sum_e;
  count_e.fn = logical::Expr::Fn::Count;
  count_e.distinct = true;
  CHECK(refusal(plan(node(physical::Aggregate{node(scan({p(0)}, {})), count_e, true}))).empty());
  auto count_n = count_e;
  count_n.args[0].type = SqlType{SqlKind::Numeric};
  refused(plan(node(physical::Aggregate{node(scan({p(0)}, {})), count_n, true})), "DISTINCT values no sort key holds");
  auto count_c = count_e;
  count_c.args[0] = logical::expr(logical::Expr::Kind::Coalesce, SqlType{SqlKind::Char, 3});
  count_c.args[0].args = {col(kV, SqlKind::Char), col(kV, SqlKind::Char)};
  refused(plan(node(physical::Aggregate{node(scan({p(0)}, {})), count_c, true})), "DISTINCT values of a CHAR expression");
  auto nested = sum_e;
  nested.args[0] = count_d;
  refused(plan(node(physical::Aggregate{node(scan({p(0)}, {})), nested, true})), "does not print");
}

TEST_CASE("physical: a sort holds the row of each of its input's loops read above it, keyed by columns in hand",
          "[sql][physical]") {
  auto by_id = std::vector<physical::SortPart>{{kId, true, true}};
  auto sort = [&](physical::NodePtr in, std::vector<physical::SortPart> keys, std::int64_t keep,
                  std::vector<std::uint32_t> payloads, std::vector<logical::ColumnRef> not_null = {},
                  std::vector<logical::ColumnRef> targets = {kId}) {
    return emit(node(physical::Sort{std::move(in), std::move(keys), keep, std::move(payloads), std::move(not_null)}),
                std::move(targets));
  };
  CHECK(refusal(plan(sort(node(scan({p(0)}, {})), by_id, 0, {1}))).empty());
  CHECK(refusal(plan(sort(node(scan({p(0)}, {})), by_id, 5, {1}))).empty());
  refused(plan(sort(node(scan({p(0)}, {})), {}, 0, {1})), "a sort with no key");
  refused(plan(sort(node(scan({p(0)}, {})), by_id, -1, {1})), "negative number of rows");
  refused(plan(sort(get({p(0)}), by_id, 0, {1})), "sorters hold other rows than its loops'");
  refused(plan(sort(node(scan({p(0)}, {})), by_id, 0, {2}, {}, {})), "sorters hold other rows than its loops'");
  refused(plan(sort(node(scan({p(0)}, {}, true)), by_id, 0, {1})), "a sort over a covering scan");
  // A choice by the budget: the sort in its first plan, a covering scan in
  // the order in its second. Each plan is checked as it runs, so the second's
  // key is no reason to refuse the first's sort; a sort over a covering scan
  // in its own branch still is.
  auto by_budget = [&](bool sort_covers) {
    auto sorted = node(physical::Sort{node(scan({p(0)}, {}, sort_covers)), by_id, 0, {1}, {}});
    auto in_order = node(physical::Scan{1, 5, {p(1)}, {}, false, true, false});
    return emit(node(physical::Choice{scan({p(0)}, {}, sort_covers), 9, std::move(sorted), std::move(in_order)}));
  };
  CHECK(refusal(plan(by_budget(false))).empty());
  refused(plan(by_budget(true)), "a sort over a covering scan");
  refused(plan(sort(node(scan({p(0)}, {})), {{logical::ColumnRef{2, 0, PhysType::I64, false}, false, false}}, 0, {1})),
          "a sort key outside its input's tables");
  // An expression key (ORDER BY id + id) reads its columns as a column key
  // does: of its input's tables.
  auto plus = [](logical::ColumnRef c) {
    const auto big = SqlType{SqlKind::BigInt};
    return physical::ExprTarget{logical::binary(logical::Expr::Kind::Add, logical::column(c, big), logical::column(c, big), big)};
  };
  CHECK(refusal(plan(sort(node(scan({p(0)}, {})), {{plus(kId), true, false}}, 0, {1}))).empty());
  refused(plan(sort(node(scan({p(0)}, {})), {{plus({2, 0, PhysType::I64, false}), false, false}}, 0, {1})),
          "a sort key outside its input's tables");
  // Two loops, one inside the other: a sorter per loop read above the sort,
  // outer first.
  auto two_loops = [](bool inner_covers = false) {
    return node(physical::NestedLoop{node(scan({p(0)}, {})),
                                     node(physical::Scan{2, 4, {p(1)}, {}, false, inner_covers, false})});
  };
  const logical::ColumnRef u_v{2, 1, PhysType::I64, true};
  const logical::ColumnRef u_d{2, 2, PhysType::F64, true};
  CHECK(refusal(plan(sort(two_loops(), by_id, 0, {1, 2}))).empty());
  CHECK(refusal(plan(sort(two_loops(), by_id, 0, {1}))).empty());
  CHECK(refusal(plan(sort(two_loops(), by_id, 0, {2}, {}, {u_v}))).empty());
  refused(plan(sort(two_loops(), by_id, 0, {2})), "a column read above a sort from a loop no sorter holds");
  refused(plan(sort(two_loops(), by_id, 0, {2, 1})), "sorters hold other rows than its loops'");
  // With none read above it, one sorter holds the keys alone.
  CHECK(refusal(plan(sort(two_loops(), by_id, 0, {}, {}, {}))).empty());
  refused(plan(sort(two_loops(), by_id, 0, {})), "a column read above a sort from a loop no sorter holds");
  // A loop no sorter holds may cover: its sort key is built from the entry,
  // never a DOUBLE.
  CHECK(refusal(plan(sort(two_loops(true), {{u_v, false, false}}, 0, {1}))).empty());
  refused(plan(sort(two_loops(true), {{u_d, false, false}}, 0, {1})), "DOUBLE column read from a key");
  // A lookup by key repeated above the sort reads a held row.
  auto again = [&](std::vector<std::uint32_t> payloads) {
    auto sorted = node(physical::Sort{two_loops(), by_id, 0, std::move(payloads), {}});
    return emit(node(physical::IndexJoin{std::move(sorted), 3, {logical::column(u_v, SqlType{SqlKind::BigInt})}}), {});
  };
  CHECK(refusal(plan(again({2}))).empty());
  refused(plan(again({1})), "a column read above a sort from a loop no sorter holds");
  // A left outer lookup repeated above the sort reads a held row for its
  // ON too, not only its key (#838).
  auto outer_again = [&](std::vector<std::uint32_t> payloads) {
    auto sorted = node(physical::Sort{two_loops(), by_id, 0, std::move(payloads), {}});
    const logical::ColumnRef w_v{3, 1, PhysType::I64, true};
    const auto big = SqlType{SqlKind::BigInt};
    auto on = logical::compare(ast::Compare::Op::Eq, logical::column(w_v, big), logical::column(u_v, big));
    return emit(node(physical::IndexJoin{std::move(sorted), 3, {p(0)}, true, {std::move(on)}}), {});
  };
  CHECK(refusal(plan(outer_again({2}))).empty());
  refused(plan(outer_again({1})), "a column read above a sort from a loop no sorter holds");
  refused(plan(sort(node(physical::NestedLoop{node(scan({p(0)}, {})),
                                              node(physical::Scan{2, 4, {p(1)}, {}, false, true, false})}),
                    by_id, 0, {1, 2})),
          "a sort over a covering scan");
  // Under one row read once, the inner scan's loop.
  auto once = node(physical::NestedLoop{get({p(0)}), node(physical::Scan{2, 4, {p(1)}, {}, false, false, false})});
  CHECK(refusal(plan(sort(std::move(once), by_id, 0, {2}))).empty());
  // A NULL test before a row is added reads a column of its input's tables.
  CHECK(refusal(plan(sort(node(scan({p(0)}, {})), by_id, 0, {1}, {kId}))).empty());
  refused(plan(sort(node(scan({p(0)}, {})), by_id, 0, {1}, {{2, 0, PhysType::I64, true}})),
          "a sort's NULL test outside its input's tables");
}

TEST_CASE("physical: a hash join holds the row of its build side's one loop, keyed by columns of one type",
          "[sql][physical][hash]") {
  // t (table 1) built from its scan of index 3, probed by u's (table 2)
  // scan of index 4.
  const logical::ColumnRef t_v{1, 2, PhysType::I64, true};
  const logical::ColumnRef u_v{2, 1, PhysType::I64, true};
  const logical::ColumnRef u_b{2, 2, PhysType::Bytes, true};
  const logical::ColumnRef u_d{2, 3, PhysType::F64, true};
  auto u_scan = [](bool covering = false) {
    return node(physical::Scan{2, 4, {p(1)}, {}, false, covering, false});
  };
  auto hash = [&](physical::NodePtr build, physical::NodePtr probe, std::vector<physical::HashKey> keys,
                  std::uint32_t held = 1) {
    return emit(node(physical::HashJoin{std::move(build), std::move(probe), std::move(keys), held}), {kId, u_v});
  };
  CHECK(refusal(plan(hash(node(scan({p(0)}, {})), u_scan(), {{t_v, u_v}}))).empty());
  // The probe side's key may come from a covering scan's entry; the build
  // side's row is the one held.
  CHECK(refusal(plan(hash(node(scan({p(0)}, {})), u_scan(true), {{t_v, u_v}}))).empty());
  refused(plan(hash(node(scan({p(0)}, {}, true)), u_scan(), {{t_v, u_v}})), "holds a covering scan's entry");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {})), "with no key");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {{t_v, u_v}}, 2)), "not one loop over the table it holds");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {{u_v, t_v}})), "outside the table held");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {{t_v, t_v}})), "outside the probe side");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {{t_v, u_b}})), "of two types");
  refused(plan(hash(node(scan({p(0)}, {})), u_scan(), {{kD, u_d}})), "on a DOUBLE column");
  // A left outer loop's inner side reads rows: its row of NULLs is not an entry.
  auto outer_loop = [&](bool covering) {
    return emit(node(physical::NestedLoop{node(scan({p(0)}, {})), u_scan(covering), true, {}}), {kId, u_v});
  };
  CHECK(refusal(plan(outer_loop(false))).empty());
  refused(plan(outer_loop(true)), "a left outer nested loop whose inner scan covers");
  // One table read once per row of the other, as a build side: two loops.
  auto twice = node(physical::NestedLoop{node(scan({p(0)}, {})), u_scan()});
  refused(plan(hash(std::move(twice), u_scan(), {{t_v, u_v}})), "not one loop");
  // A choice by the budget counts the build side's range; its other plan
  // reads the same tables.
  auto choice = [&](physical::Scan counted, physical::NodePtr other) {
    auto first = node(physical::HashJoin{node(scan({p(0)}, {})), u_scan(), {{t_v, u_v}}, 1});
    return emit(node(physical::Choice{std::move(counted), 41, std::move(first), std::move(other)}), {kId, u_v});
  };
  auto loop = [&] { return node(physical::NestedLoop{node(scan({p(0)}, {})), u_scan()}); };
  CHECK(refusal(plan(choice(scan({p(0)}, {}), loop()))).empty());
  refused(plan(choice(physical::Scan{2, 4, {p(1)}, {}, false, false, false}, loop())),
          "counts another range than its build side's");
  refused(plan(choice(scan({p(0)}, {}), node(scan({p(0)}, {})))), "whose other plan reads other tables");
}

TEST_CASE("physical: a plan holds one hash join, and a predicate over two tables reads rows in hand",
          "[sql][physical][hash][join]") {
  const logical::ColumnRef t_v{1, 2, PhysType::I64, true};
  const logical::ColumnRef u_v{2, 1, PhysType::I64, true};
  const logical::ColumnRef w_v{3, 1, PhysType::I64, true};
  const logical::ColumnRef u_b{2, 2, PhysType::Bytes, true};
  auto scan_of = [](std::uint32_t table) { return node(physical::Scan{table, 4, {p(1)}, {}, false, false, false}); };
  auto hash = [&](physical::NodePtr build, physical::NodePtr probe, logical::ColumnRef b, logical::ColumnRef pr,
                  std::uint32_t held) {
    return node(physical::HashJoin{std::move(build), std::move(probe), {{b, pr}}, held});
  };
  auto with = [&](physical::NodePtr rows) {
    auto plan_of = plan(emit(std::move(rows), {kId, u_v}));
    return plan_of;
  };
  // Two hash joins, one the other's probe side: the choice by the budget counts one build side.
  refused(with(hash(scan_of(3), hash(node(scan({p(0)}, {})), scan_of(2), t_v, u_v, 1), w_v, u_v, 3)),
          "a plan with more than one hash join");
  // One hash join under a nested loop and an index join is a plan.
  auto under = [&] {
    return node(physical::NestedLoop{hash(node(scan({p(0)}, {})), scan_of(2), t_v, u_v, 1), scan_of(3)});
  };
  CHECK(refusal(with(under())).empty());
  // A predicate over columns of two tables: both rows must be in hand where it is evaluated.
  auto both_columns = [&](logical::ColumnRef a, logical::ColumnRef b) {
    auto eq = logical::compare(ast::Compare::Op::Eq, logical::column(a, SqlType{SqlKind::BigInt}),
                               logical::column(b, SqlType{SqlKind::BigInt}));
    return logical::predicate_of(logical::Expr::Kind::Not, {std::move(eq)});
  };
  auto over = [&](logical::ColumnRef a, logical::ColumnRef b) {
    return node(physical::Filter{hash(node(scan({p(0)}, {})), scan_of(2), t_v, u_v, 1), {both_columns(a, b)}});
  };
  CHECK(refusal(with(over(t_v, u_v))).empty());
  refused(with(over(t_v, w_v)), "a predicate that reads a column of a table not in hand");
  // Two columns of one physical type, or an integer with a float; DECIMALs at one scale.
  refused(with(over(t_v, u_b)), "types it does not relate");
  auto scaled = [&](std::uint8_t a, std::uint8_t b) {
    auto lt = logical::column(t_v, SqlType{SqlKind::Decimal, 10, a, a});
    auto rt = logical::column(u_v, SqlType{SqlKind::Decimal, 10, b, b});
    auto lt_eq = logical::compare(ast::Compare::Op::Eq, std::move(lt), std::move(rt));
    auto f = node(physical::Filter{hash(node(scan({p(0)}, {})), scan_of(2), t_v, u_v, 1),
                                   {logical::predicate_of(logical::Expr::Kind::Not, {std::move(lt_eq)})}});
    return with(std::move(f));
  };
  CHECK(refusal(scaled(2, 2)).empty());
  // At two scales, eval's (physical::evaluated), which brings both to one.
  CHECK(refusal(scaled(2, 1)).empty());
  // The inner side of a nested loop reads the outer side's rows too: as a left outer join's match does.
  auto inner = [&](logical::ColumnRef a, logical::ColumnRef b) {
    auto filtered = node(physical::Filter{scan_of(2), {both_columns(a, b)}});
    return node(physical::NestedLoop{node(scan({p(0)}, {})), std::move(filtered), true, {}});
  };
  CHECK(refusal(with(inner(t_v, u_v))).empty());
  refused(with(inner(t_v, w_v)), "a predicate that reads a column of a table not in hand");
}

TEST_CASE("physical: check refuses an expression result column codegen can't print", "[sql][physical]") {
  using Kind = logical::Expr::Kind;
  using Op = ast::Compare::Op;
  const auto big = SqlType{SqlKind::BigInt};
  auto id = logical::column(kId, big);
  auto emitting = [&](logical::Expr e) {
    std::vector<physical::EmitTarget> targets;
    targets.emplace_back(physical::ExprTarget{std::move(e)});
    return plan(node(physical::Emit{get({p(0)}), std::move(targets)}));
  };
  // An operator over a column and a parameter; a comparison; a negated NULL test.
  CHECK(refusal(emitting(logical::binary(Kind::Add, id, p(1), big))).empty());
  CHECK(refusal(emitting(logical::compare(Op::Lt, logical::binary(Kind::Mul, id, p(1), big), p(0)))).empty());
  auto is_null = logical::expr(Kind::IsNull, SqlType{SqlKind::Boolean});
  is_null.args.push_back(id);
  CHECK(refusal(emitting(logical::predicate_of(Kind::Not, {is_null}))).empty());
  // What eval does not print, an operator of the wrong operands, a parameter past the statement's.
  refused(emitting(logical::expr(Kind::Aggregate, big)), "does not print");
  auto lone = logical::expr(Kind::Add, big);
  lone.args.push_back(id);
  refused(emitting(lone), "wrong number of operands");
  refused(emitting(logical::predicate_of(Kind::And, {is_null})), "wrong number of operands");
  refused(emitting(logical::binary(Kind::Div, id, p(2), big)), "past the statement's");
  // A DOUBLE column an expression reads from a covering scan's key.
  std::vector<physical::EmitTarget> from_key;
  from_key.emplace_back(physical::ExprTarget{logical::binary(Kind::Add, logical::column(kD, SqlType{SqlKind::Double}), p(1),
                                                              SqlType{SqlKind::Double})});
  refused(plan(node(physical::Emit{node(scan({p(0)}, {}, true)), std::move(from_key)})), "DOUBLE column read from a key");

  // CASE and COALESCE: a branch of the result's type, a numeric branch no finer than it, a BOOLEAN WHEN.
  const auto text = SqlType{SqlKind::Text};
  const auto d2 = SqlType{SqlKind::Decimal, 0, 0, 2};
  auto when = logical::compare(Op::Lt, id, p(1));
  auto searched = logical::expr(Kind::Case, big);
  searched.args = {when, id, p(1)};
  CHECK(refusal(emitting(searched)).empty());
  auto coalesced = logical::expr(Kind::Coalesce, big);
  coalesced.args = {id, p(1)};
  CHECK(refusal(emitting(coalesced)).empty());
  auto not_boolean = searched;
  not_boolean.args[0] = id;
  refused(emitting(not_boolean), "not a BOOLEAN");
  auto other_type = logical::expr(Kind::Case, text);
  other_type.args = {when, id};
  refused(emitting(other_type), "another type than its result");
  auto finer = logical::expr(Kind::Case, big);
  finer.args = {when, logical::param(1, d2)};
  refused(emitting(finer), "another type than its result");
  auto lone_branch = logical::expr(Kind::Coalesce, big);
  lone_branch.args = {id};
  refused(emitting(lone_branch), "wrong number of operands");

  // EXTRACT: a field its operand's type has, at the field's scale.
  auto extract = [](DateField f, SqlType of, std::uint8_t scale) {
    auto e = logical::expr(Kind::Extract, SqlType{SqlKind::Decimal, 0, 0, scale});
    e.constant = static_cast<std::int64_t>(f);
    e.args.push_back(logical::param(1, of));
    return e;
  };
  const auto date = SqlType{SqlKind::Date};
  CHECK(refusal(emitting(extract(DateField::Year, date, 0))).empty());
  CHECK(refusal(emitting(extract(DateField::Second, SqlType{SqlKind::Time}, 6))).empty());
  refused(emitting(extract(DateField::Hour, date, 0)), "EXTRACT of a field");
  refused(emitting(extract(DateField::Year, date, 6)), "EXTRACT of a field");
  refused(emitting(extract(DateField::Year, big, 0)), "EXTRACT of a field");
  refused(emitting(extract(DateField::Julian, SqlType{SqlKind::Timestamp}, 0)), "EXTRACT of a field");  // not built
  auto past = extract(DateField::Year, date, 0);
  past.constant = 99;
  refused(emitting(past), "EXTRACT of a field");
}

TEST_CASE("physical: check refuses a grouped aggregate codegen can't print", "[sql][physical][group]") {
  const logical::ColumnRef name{1, 2, PhysType::Bytes, true};
  auto count = logical::expr(logical::Expr::Kind::Aggregate, SqlType{SqlKind::BigInt});
  auto rows = [] { return node(scan({p(0)}, std::monostate{})); };
  auto grouped = [&](std::vector<logical::ColumnRef> keys, bool streamed, std::vector<logical::Expr> outputs) {
    auto g = node(physical::GroupAggregate{rows(), std::move(keys), {count}, streamed, {}});
    return plan(node(physical::GroupEmit{std::move(g), std::move(outputs)}), {0});
  };
  auto key = logical::column(kId, SqlType{SqlKind::BigInt});
  CHECK(refusal(grouped({kId}, true, {key, count})).empty());
  CHECK(refusal(grouped({kId}, false, {key, count})).empty());
  CHECK(refusal(grouped({}, true, {count})).empty());
  refused(grouped({}, false, {count}), "a structure of groups with no key");
  refused(grouped({name}, true, {count}), "a streamed GROUP BY key held in no local");
  refused(grouped({kId}, true, {logical::column(name, SqlType{SqlKind::Bytea})}), "no key or aggregate of its groups");
  // A key not an I64 is read from the row its group holds: never a covering
  // scan's entry.
  auto covered = node(physical::GroupAggregate{node(scan({p(0)}, std::monostate{}, true)), {name}, {count}, false, {}});
  refused(plan(node(physical::GroupEmit{std::move(covered), {count}}), {0}), "holds a covering scan's entry");
  // A HAVING compares a key or an aggregate of the groups with a parameter.
  auto having = [&](logical::Expr lhs) {
    auto g = node(physical::GroupAggregate{rows(), {kId}, {count}, false, {}});
    auto f = node(physical::Filter{std::move(g), {logical::compare(ast::Compare::Op::Gt, std::move(lhs), p(1))}});
    return plan(node(physical::GroupEmit{std::move(f), {count}}), {0});
  };
  CHECK(refusal(having(count)).empty());
  refused(having(logical::column(name, SqlType{SqlKind::Bytea})), "compares no key or aggregate");
  // A sort holds a structure's groups, by its keys.
  auto sorted = [&](bool streamed, logical::ColumnRef by) {
    auto g = node(physical::GroupAggregate{rows(), {kId}, {count}, streamed, {}});
    auto s = node(physical::Sort{std::move(g), {{by, false, false}}, 0, {}, {}, true});
    return plan(node(physical::GroupEmit{std::move(s), {count}}), {0});
  };
  CHECK(refusal(sorted(false, kId)).empty());
  refused(sorted(true, kId), "a sort of groups not over a structure of them");
  refused(sorted(false, name), "a sort of groups by other than a key or an aggregate of them");
  // A sort of groups keys on its keys and aggregates, never an expression of
  // columns, which no group holds a row for.
  {
    const auto big = SqlType{SqlKind::BigInt};
    auto g = node(physical::GroupAggregate{rows(), {kId}, {count}, false, {}});
    auto key = physical::ExprTarget{logical::binary(logical::Expr::Kind::Add, logical::column(kId, big), logical::column(kId, big), big)};
    auto s = node(physical::Sort{std::move(g), {{std::move(key), false, false}}, 0, {}, {}, true});
    refused(plan(node(physical::GroupEmit{std::move(s), {count}}), {0}), "a sort of groups by other than a key or an aggregate of them");
  }
  // A stream holds no row: its BOOLEAN key read from a covering scan's
  // entry, as an I64's is. A structure reads it from the row it holds.
  const logical::ColumnRef flag{1, 3, PhysType::Bool, true};
  auto over_entry = [&](bool streamed) {
    auto g = node(physical::GroupAggregate{node(scan({p(0)}, std::monostate{}, true)), {flag}, {count}, streamed, {}});
    return plan(node(physical::GroupEmit{std::move(g), {count}}), {0});
  };
  CHECK(refusal(over_entry(true)).empty());
  refused(over_entry(false), "holds a covering scan's entry");
  // A dependent column is given, sorted by and compared like a key, and is
  // none: a group of every row has none.
  auto dependent = [&](std::vector<logical::ColumnRef> keys, std::vector<logical::ColumnRef> dep, bool streamed) {
    auto g = node(physical::GroupAggregate{rows(), std::move(keys), {count}, streamed, std::move(dep)});
    auto s = streamed ? std::move(g) : node(physical::Sort{std::move(g), {{name, false, false}}, 0, {}, {}, true});
    return plan(node(physical::GroupEmit{std::move(s), {logical::column(name, SqlType{SqlKind::Bytea}), count}}), {0});
  };
  CHECK(refusal(dependent({kId}, {name}, false)).empty());
  refused(dependent({kId}, {name}, true), "a streamed GROUP BY key held in no local");
  refused(dependent({}, {name}, true), "a dependent column of one group of every row");
  refused(dependent({kId, name}, {name}, false), "a dependent column that is a key");
}

TEST_CASE("physical: check takes an expression key in a structure only, read by GroupKey (#904 G1)", "[sql][physical][group]") {
  using Kind = logical::Expr::Kind;
  const logical::ColumnRef name{1, 2, PhysType::Bytes, true};
  const auto text = SqlType{SqlKind::Text};
  auto count = logical::expr(Kind::Aggregate, SqlType{SqlKind::BigInt});
  auto lower = logical::expr(Kind::TextFn, text);
  lower.text = logical::Expr::Text::Lower;
  lower.args.push_back(logical::column(name, text));
  auto rows = [] { return node(scan({p(0)}, std::monostate{})); };
  auto grouped = [&](std::vector<logical::Expr> exprs, bool streamed, std::vector<logical::Expr> outputs) {
    auto g = node(physical::GroupAggregate{rows(), {}, {count}, streamed, {}, std::move(exprs)});
    return plan(node(physical::GroupEmit{std::move(g), std::move(outputs)}), {0});
  };
  CHECK(refusal(grouped({lower}, false, {logical::group_key(0, text), count})).empty());
  // No index orders an expression: never streamed.
  refused(grouped({lower}, true, {count}), "a streamed GROUP BY key that is an expression");
  // A GroupKey names a key of the groups below, of its type.
  refused(grouped({lower}, false, {logical::group_key(1, text)}), "no key or aggregate of its groups");
  refused(grouped({lower}, false, {logical::group_key(0, SqlType{SqlKind::BigInt})}), "no key or aggregate of its groups");
  // A key a sort key holds and groups as PostgreSQL's, never random()'s.
  // A NUMERIC is none; a jsonb is, by its jsonb sort key (jsonb stage 2).
  auto numeric = logical::column({1, 3, PhysType::Num, true}, SqlType{SqlKind::Numeric});
  auto either = logical::expr(Kind::Coalesce, SqlType{SqlKind::Numeric});
  either.args = {numeric, numeric};
  refused(grouped({either}, false, {count}), "an expression key of a type no sort key groups");
  auto jsonb = logical::column({1, 3, PhysType::Jsonb, true}, SqlType{SqlKind::Jsonb});
  auto field = logical::expr(Kind::Jsonb, SqlType{SqlKind::Jsonb});
  field.jsonb = logical::Expr::Jsonb::Field;
  field.args = {jsonb, logical::param(1, text)};
  CHECK(refusal(grouped({field}, false, {logical::group_key(0, SqlType{SqlKind::Jsonb}), count})).empty());
  auto random = logical::binary(Kind::Random, p(0), p(1), SqlType{SqlKind::BigInt});
  refused(grouped({random}, false, {count}), "an expression key of random()");
  refused(grouped({logical::column(name, text)}, false, {count}), "an expression key that is a column");
  // A GroupKey outside the rows of groups is no value.
  auto emit = node(physical::Emit{rows(), {physical::ExprTarget{logical::group_key(0, text)}}});
  refused(plan(std::move(emit), {0}), "a group key outside the rows of its groups");
  // A HAVING and a sort of the groups read it; a sort by AVG is refused.
  const auto big = SqlType{SqlKind::BigInt};
  auto plus = logical::binary(Kind::Add, logical::column(kId, big), logical::column(kId, big), big);
  auto sorted = [&](logical::Expr by) {
    auto g = node(physical::GroupAggregate{rows(), {}, {count}, false, {}, {plus}});
    auto f = node(physical::Filter{std::move(g), {logical::compare(ast::Compare::Op::Gt, logical::group_key(0, big), p(1))}});
    auto o = node(physical::Sort{std::move(f), {{physical::ExprTarget{std::move(by)}, true, false}}, 0, {}, {}, true});
    return plan(node(physical::GroupEmit{std::move(o), {logical::group_key(0, big), count}}), {0});
  };
  CHECK(refusal(sorted(logical::group_key(0, big))).empty());
  CHECK(refusal(sorted(count)).empty());
  auto avg = logical::expr(Kind::Aggregate, SqlType{SqlKind::Numeric});
  avg.fn = logical::Expr::Fn::Avg;
  refused(sorted(avg), "a sort of groups by other than a key or an aggregate of them");
}

TEST_CASE("physical: a derived relation is its query's groups, read by a grouped aggregate alone", "[sql][physical]") {
  using Kind = logical::Expr::Kind;
  const auto big = SqlType{SqlKind::BigInt};
  const auto d = Table::kDerivedBase;
  const logical::ColumnRef dk{d, 0, PhysType::I64, true};
  const logical::ColumnRef dn{d, 1, PhysType::I64, false};
  auto count = logical::expr(Kind::Aggregate, big);
  count.fn = logical::Expr::Fn::Count;
  // The view's query: SELECT id, COUNT(*) FROM t GROUP BY id, over a scan.
  auto groups = [&] {
    auto rows = node(scan({}, physical::Range{}));
    auto g = node(physical::GroupAggregate{std::move(rows), {kId}, {count}, false, {}});
    return node(physical::GroupEmit{std::move(g), {logical::column(kId, big), count}});
  };
  auto sum = logical::expr(Kind::Aggregate, big);
  sum.fn = logical::Expr::Fn::Sum;
  sum.args.push_back(logical::column(dk, big));
  // SELECT SUM(k) FROM v WHERE n > $0: the outer query's one group, streamed.
  auto outer = [&](physical::NodePtr input, std::vector<logical::ColumnRef> columns) {
    auto rows = node(physical::Derived{std::move(input), d, std::move(columns)});
    rows = node(physical::Filter{std::move(rows), {logical::compare(ast::Compare::Op::Gt, logical::column(dn, big), p(0))}});
    auto g = node(physical::GroupAggregate{std::move(rows), {}, {sum}, true, {}});
    return node(physical::GroupEmit{std::move(g), {sum}});
  };
  CHECK(refusal(plan(outer(groups(), {dk, dn}), {})).empty());
  // Its columns are its query's outputs, in order and of their types.
  refused(plan(outer(groups(), {dk}), {}), "other columns than its query gives");
  refused(plan(outer(groups(), {dn, dk}), {}), "not its query's output");
  refused(plan(outer(emit(get({p(0)})), {dk}), {0}), "not a GroupEmit's");
  // Its rows are emitted from its locals, as a join's outer side; no row holds it: nothing
  // sorts, holds or looks up a row of it.
  CHECK(refusal(plan(emit(node(physical::Derived{groups(), d, {dk, dn}}), {dk}), {})).empty());
  refused(plan(emit(node(physical::IndexJoin{node(physical::Derived{groups(), d, {dk, dn}}), d, {logical::column(dk, big)}}), {dk}), {}),
          "a derived relation looked up by key");
  {
    physical::HashJoin hj;
    hj.build = node(physical::Derived{groups(), d, {dk, dn}});
    hj.probe = node(scan({}, physical::Range{}));
    hj.keys = {{dk, kId}};
    hj.held = d;
    refused(plan(emit(node(std::move(hj)), {dk}), {}), "holds a derived relation's rows");
  }
  const logical::ColumnRef text{d, 0, PhysType::Bytes, true};
  auto by_text = node(physical::GroupAggregate{node(physical::Derived{groups(), d, {dk, dn}}), {text}, {count}, false, {}});
  refused(plan(node(physical::GroupEmit{std::move(by_text), {count}}), {}), "holds a row of a derived relation");
  // A BOOLEAN key of a derived relation takes a slot, as an integer does.
  const logical::ColumnRef flag{d, 2, PhysType::Bool, true};
  CHECK(physical::group_layout({flag}, {}).key_slot[0].has_value());
  CHECK_FALSE(physical::group_layout({{1, 4, PhysType::Bool, true}}, {}).key_slot[0].has_value());
}

TEST_CASE("physical: an evaluated filter is a BOOLEAN of rows in hand, of no random(); evaluated agrees with the search",
          "[sql][physical]") {
  using Kind = logical::Expr::Kind;
  using Op = ast::Compare::Op;
  const auto big = SqlType{SqlKind::BigInt};
  const auto integer = SqlType{SqlKind::Integer};
  auto id = logical::column(kId, big);
  auto v = logical::column(kV, big);
  auto filtered = [&](logical::Expr c) {
    return plan(emit(node(physical::Filter{get({p(0)}), {std::move(c)}})));
  };
  // v * $2 > $1 is printed by eval, a BOOLEAN over the row in hand.
  auto times = logical::compare(Op::Gt, logical::binary(Kind::Mul, v, p(1), big), p(0));
  CHECK(physical::evaluated(times));
  CHECK(refusal(filtered(times)).empty());
  // Not a BOOLEAN; a column of a table not in hand; random().
  refused(filtered(logical::binary(Kind::Add, v, p(1), big)), "not a BOOLEAN");
  auto stray = logical::compare(Op::Gt, logical::binary(Kind::Add, logical::column({9, 0, PhysType::I64, true}, big), p(1), big), p(0));
  refused(filtered(stray), "not in hand");
  auto dice = logical::compare(Op::Eq, logical::binary(Kind::Random, p(0), p(1), big), v);
  refused(filtered(dice), "random()");
  // A column against a parameter of its type, or $n ± k of an INTEGER,
  // is truth's; of another type (d > $1::int) or $n ± k under OR, eval's.
  CHECK_FALSE(physical::evaluated(logical::compare(Op::Eq, v, p(0))));
  auto d = logical::column({1, 4, PhysType::I64, true}, SqlType{SqlKind::Decimal, 0, 10, 2});
  auto cast = logical::compare(Op::Gt, d, logical::param(0, integer));
  CHECK(physical::evaluated(cast));
  CHECK_FALSE(physical::column_compare(cast));
  auto n = logical::column({1, 5, PhysType::I64, true}, integer);
  auto sum = logical::binary(Kind::Add, logical::param(0, integer), logical::constant(1, integer), integer);
  CHECK(physical::is_computed(sum));
  CHECK_FALSE(physical::evaluated(logical::compare(Op::Eq, n, sum)));
  CHECK(physical::evaluated(logical::predicate_of(Kind::Or, {logical::compare(Op::Eq, n, sum), logical::compare(Op::Eq, v, p(1))})));
  // b = a + 1 is no $n ± k, whatever its kind.
  CHECK_FALSE(physical::is_computed(logical::binary(Kind::Add, n, logical::constant(1, integer), integer)));
}
