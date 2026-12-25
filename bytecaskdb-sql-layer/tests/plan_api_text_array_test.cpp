// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The text array calls (docs/arrays_design.md): of plan API revision 28,
// bc_param_tarr, bc_col_tarr, bc_row_set_tarr, bc_tarr_in, bc_tarr_text,
// bc_tarr_build, bc_tarr_cmp and bc_emit_tarr; of 29, bc_tarr_any and
// bc_sub_elements; of 30, BC_SUB_UNNEST. A call given a handle of another
// form is BC_E_HANDLE, a handle dies with its row's step, a damaged
// stored value is BC_E_CORRUPT where it is compared, and a budget sweep
// gives 54000 or the whole result.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"

import bytecask.sql.tests.fixture;

using bytecask::sql::Bytes;
using bytecask::sql::kPublicSchema;
using bytecask::sql::PhysType;
using bytecask::sql::SqlKind;
using bytecask::sql::SqlType;

using namespace sql_test;

namespace {

// at (k BIGINT PRIMARY KEY, a TEXT[], v VARCHAR(2)[]): its id, set by make_at.
std::uint32_t g_at = 0;
constexpr std::uint32_t kKCol = 0, kACol = 1, kVCol = 2;
constexpr std::uint32_t kUnnest = bytecask::sql::Table::unnest_id(0, true);
constexpr std::array<PhysType, 1> kArrayRow{PhysType::TextArray};
constexpr std::array<PhysType, 1> kBytesRow{PhysType::Bytes};
constexpr std::array<PhysType, 1> kIntRow{PhysType::I64};

void make_at(Fixture& f) {
  auto col = [](std::string name, SqlType t, bool nullable) { return bytecask::sql::ColumnSpec{std::move(name), t, nullable, {}, {}}; };
  f.ddl(bytecask::sql::CreateTableDdl{{kPublicSchema, "at"},
                                      {col("k", {SqlKind::BigInt}, false), col("a", {SqlKind::TextArray}, true),
                                       col("v", {SqlKind::TextArray, 2}, true)},
                                      {"k"}});
  g_at = f.cat().table({kPublicSchema, "at"})->id;
}

auto run(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, std::span<const PhysType> result = {}, bc_budget budget = {})
    -> int {
  auto ps = params(std::move(p));
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), type_codes(result), f.cat().version()};
  // The unnest relation the plans below fill, which no list of the catalog's has.
  sr.read.push_back(kUnnest);
  std::ranges::copy(table_cols(f.cat(), kUnnest), std::back_inserter(sr.cols));
  auto ref = sr.get();
  return bc_execute(f.cx, plan, &ref, &ps, budget, false, 0);
}

auto text(const bc_value& v) -> std::string {
  const auto& b = std::get<Bytes>(v);
  return {reinterpret_cast<const char*>(b.data()), b.size()};
}

// INSERT INTO at VALUES ($1, $2, $2::varchar(2)[] unchecked), $2's elements
// checked against v's by the row builder.
void insert_at(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, g_at);
  bc_row_set_param(cx, r, kKCol, 0);
  bc_row_set_param(cx, r, kACol, 1);
  bc_row_set_tarr(cx, r, kVCol, bc_param_tarr(cx, 1));
  bc_insert(cx, g_at, bc_row_end(cx, r), 0);
}

void emit(bc_ctx* cx, bc_tarr v) {
  bc_emit_begin(cx);
  bc_emit_tarr(cx, v);
  bc_emit_end(cx);
}

// SELECT a FROM at ORDER BY k.
void select_a(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) emit(cx, bc_col_tarr(cx, bc_scan_row(cx, c), kACol));
}

// SELECT $1::text::varchar(2)[], then its text.
void param_cut(bc_ctx* cx) { emit(cx, bc_tarr_in(cx, bc_param_bytes(cx, 0), 2)); }
void param_text(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_bytes(cx, bc_tarr_text(cx, bc_tarr_in(cx, bc_param_bytes(cx, 0), 0)));
  bc_emit_end(cx);
}

// SELECT ARRAY[$1, NULL, $1].
void build(bc_ctx* cx) {
  bc_view v = bc_param_bytes(cx, 0);
  bc_view elements[3] = {v, v, v};
  bool nulls[3] = {false, true, false};
  emit(cx, bc_tarr_build(cx, 3, elements, nulls));
}

// SELECT the order of $1 and $2.
void compare(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_i64(cx, bc_tarr_cmp(cx, bc_param_tarr(cx, 0), bc_param_tarr(cx, 1)));
  bc_emit_end(cx);
}

// SELECT $1 <op> ANY ($2) for each operator, as its three values.
void any_all_ops(bc_ctx* cx) {
  bool null = bc_param_null(cx, 0);
  bc_view x = null ? bc_empty(cx) : bc_param_bytes(cx, 0);
  for (std::int32_t op = BC_ANY_EQ; op <= BC_ANY_GE; ++op) {
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_tarr_any(cx, op, null, x, bc_param_tarr(cx, 1)));
    bc_emit_end(cx);
  }
}
void any_unknown_op(bc_ctx* cx) { (void)bc_tarr_any(cx, 6, false, bc_param_bytes(cx, 0), bc_param_tarr(cx, 1)); }

// $1 IN and $1 = the largest and the smallest of $2's elements, its flags in
// parameters 2 on.
void set_of_elements(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_SET, BC_T_BYTES, 2);
  bc_sub_elements(cx);
  bc_emit_begin(cx);
  if (bc_param_null(cx, 1)) bc_emit_null(cx);
  else bc_emit_tarr(cx, bc_param_tarr(cx, 1));
  bc_emit_end(cx);
  bc_sub_end(cx);
  bc_emit_begin(cx);
  bc_emit_i64(cx, (bc_sub_has_bytes(cx, 0, bc_param_bytes(cx, 0)) ? 1 : 0) + (bc_param_null(cx, 2) ? 2 : 0) + (bc_param_bool(cx, 3) ? 4 : 0));
  bc_emit_end(cx);
}
void bounds_of_elements(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_BOUNDS, BC_T_BYTES, 2);
  bc_sub_elements(cx);
  emit(cx, bc_param_tarr(cx, 1));
  bc_sub_end(cx);
  bc_emit_begin(cx);
  bc_emit_bytes(cx, bc_param_bytes(cx, 2));
  bc_emit_end(cx);
  bc_emit_begin(cx);
  bc_emit_bytes(cx, bc_param_bytes(cx, 3));
  bc_emit_end(cx);
}
// bc_sub_elements outside a subquery, of a kind that keeps no element, and
// after a row.
void elements_alone(bc_ctx* cx) { bc_sub_elements(cx); }
void elements_of_value(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_BYTES, 2);
  bc_sub_elements(cx);
}
void elements_after_a_row(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_SET, BC_T_BYTES, 2);
  bc_emit_begin(cx);
  bc_emit_bytes(cx, bc_param_bytes(cx, 0));
  bc_emit_end(cx);
  bc_sub_elements(cx);
}

// unnest($1) WITH ORDINALITY, its rows last first, then their count.
void fill(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_UNNEST, BC_T_TEXT_ARRAY, kUnnest);
  bc_emit_begin(cx);
  if (bc_param_null(cx, 0)) bc_emit_null(cx);
  else bc_emit_tarr(cx, bc_param_tarr(cx, 0));
  bc_emit_end(cx);
  bc_sub_end(cx);
}
void read_unnest(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kUnnest, bc_empty(cx), bc_empty(cx), BC_SCAN_REVERSE);
  while (bc_scan_next(cx, c)) {
    bc_view row = bc_scan_row(cx, c);
    bc_emit_begin(cx);
    if (bc_col_null(cx, row, 0)) bc_emit_null(cx);
    else bc_emit_bytes(cx, bc_col_bytes(cx, row, 0));
    bc_emit_i64(cx, bc_col_i64(cx, row, 1));
    bc_emit_end(cx);
  }
  bc_emit_begin(cx);
  bc_emit_null(cx);
  bc_emit_i64(cx, bc_count_range(cx, kUnnest, bc_empty(cx), bc_empty(cx), INT64_MAX));
  bc_emit_end(cx);
}
void unnest(bc_ctx* cx) {
  fill(cx);
  read_unnest(cx);
}
// Its rows filled twice, of a table, and of another type's rows.
void unnest_twice(bc_ctx* cx) {
  fill(cx);
  fill(cx);
}
void unnest_of_a_table(bc_ctx* cx) { bc_sub_begin(cx, 0, BC_SUB_UNNEST, BC_T_TEXT_ARRAY, g_at); }
void unnest_of_bytes(bc_ctx* cx) { bc_sub_begin(cx, 0, BC_SUB_UNNEST, BC_T_BYTES, kUnnest); }
void unnest_two_arrays(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_UNNEST, BC_T_TEXT_ARRAY, kUnnest);
  emit(cx, bc_param_tarr(cx, 0));
  emit(cx, bc_param_tarr(cx, 0));
}

// The order of a stored a and '{a}'.
void compare_stored(bc_ctx* cx) {
  bc_tarr p = bc_param_tarr(cx, 0);
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_tarr_cmp(cx, bc_col_tarr(cx, bc_scan_row(cx, c), kACol), p);
}
void any_of_stored(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) (void)bc_tarr_any(cx, BC_ANY_EQ, false, bc_param_bytes(cx, 0), bc_col_tarr(cx, bc_scan_row(cx, c), kACol));
}

// Forged handles, and calls of another type's on an array column.
void array_as_bytes(bc_ctx* cx) {
  bc_tarr a = bc_param_tarr(cx, 0);
  bc_view v;
  v.i = a.i;
  v.g = a.g;
  bc_emit_begin(cx);
  bc_emit_bytes(cx, v);
  bc_emit_end(cx);
}
void bytes_as_array(bc_ctx* cx) {
  bc_view v = bc_param_bytes(cx, 0);
  bc_tarr a;
  a.i = v.i;
  a.g = v.g;
  emit(cx, a);
}
void column_as_bytes(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_col_bytes(cx, bc_scan_row(cx, c), kACol);
}
void bytes_into_column(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, g_at);
  bc_row_set_i64(cx, r, kKCol, 9);
  bc_row_set_bytes(cx, r, kACol, bc_param_bytes(cx, 0));
}
void past_its_step(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  bc_scan_next(cx, c);
  bc_tarr kept = bc_col_tarr(cx, bc_scan_row(cx, c), kACol);
  bc_scan_next(cx, c);
  emit(cx, kept);
}

// A stored row of at whose a holds `value` as it is.
void put_raw(Fixture& f, std::int64_t k, const Bytes& value) {
  const auto* t = f.cat().table(g_at);
  bytecask::sql::RowWriter w{t->layout};
  REQUIRE(w.set_i64(kKCol, k));
  REQUIRE(w.set_bytes(kACol, value));
  Bytes row;
  REQUIRE(w.finish(row));
  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, g_at);
  REQUIRE(bytecask::sql::key_put_i64(key, k, {PhysType::I64}));
  f.db->put({}, key, row);
}

}  // namespace

TEST_CASE("plan API text arrays: stored, read, cast, built and compared", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  REQUIRE(run(f, insert_at, {std::int64_t{1}, bytes("{ab,NULL}")}) == BC_COMMITTED);
  REQUIRE(run(f, insert_at, {std::int64_t{2}, bytes("{}")}) == BC_COMMITTED);
  CHECK(run(f, insert_at, {std::int64_t{3}, bytes("{abc}")}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  REQUIRE(run(f, select_a, {}, kArrayRow) == BC_COMMITTED);
  auto rows = f.results(kArrayRow);
  REQUIRE(rows.size() == 2);
  CHECK(text(rows[0][0]) == "{ab,NULL}");
  CHECK(text(rows[1][0]) == "{}");

  REQUIRE(run(f, param_cut, {bytes("{ abc, \"d\" }")}, kArrayRow) == BC_COMMITTED);
  CHECK(text(f.results(kArrayRow)[0][0]) == "{ab,d}");
  REQUIRE(run(f, param_text, {bytes("{ abc, \"d\" }")}, kBytesRow) == BC_COMMITTED);
  CHECK(text(f.results(kBytesRow)[0][0]) == "{abc,d}");
  REQUIRE(run(f, build, {bytes("a \"b")}, kArrayRow) == BC_COMMITTED);
  CHECK(text(f.results(kArrayRow)[0][0]) == "{\"a \\\"b\",NULL,\"a \\\"b\"}");
  for (const auto& [text_in, state] : {std::pair{"{a", BC_SQLSTATE('2', '2', 'P', '0', '2')}, {"{{a}}", BC_SQLSTATE('0', 'A', '0', '0', '0')}}) {
    CHECK(run(f, param_text, {bytes(text_in)}, kBytesRow) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_DATA);
    CHECK(bc_error_detail(f.cx) == state);
  }

  auto order = [&](const char* a, const char* b) {
    REQUIRE(run(f, compare, {bytes(a), bytes(b)}, kIntRow) == BC_COMMITTED);
    return std::get<std::int64_t>(f.results(kIntRow)[0][0]);
  };
  CHECK(order("{a}", "{a}") == 0);
  CHECK(order("{a}", "{a,\"\"}") == -1);
  CHECK(order("{NULL}", "{zz,zz}") == 1);
  CHECK(order("{NULL}", "{NULL}") == 0);
}

TEST_CASE("plan API text arrays: ANY of an array, and a subquery's rows folded by their elements", "[sql][algebra][array]") {
  Fixture f;
  using V = std::vector<std::int64_t>;
  // =, <>, <, <=, >, >= in order.
  auto any = [&](bc_value x, const char* array) {
    REQUIRE(run(f, any_all_ops, {std::move(x), bytes(array)}, kIntRow) == BC_COMMITTED);
    V out;
    for (const auto& r : f.results(kIntRow)) out.push_back(std::get<std::int64_t>(r[0]));
    return out;
  };
  CHECK(any(bytes("b"), "{a,b}") == V{1, 1, 0, 1, 1, 1});
  CHECK(any(bytes("b"), "{b}") == V{1, 0, 0, 1, 0, 1});
  CHECK(any(bytes("b"), "{NULL,a}") == V{-1, 1, -1, -1, 1, 1});
  CHECK(any(bytes("NULL"), "{NULL}") == V(6, -1));
  CHECK(any(bytes("NULL"), "{\"NULL\"}") == V{1, 0, 0, 1, 0, 1});
  CHECK(any(bytes("\xc3\xa9"), "{z}") == V{0, 1, 0, 0, 1, 1});  // as unsigned bytes
  CHECK(any(bytes("b"), "{}") == V(6, 0));
  CHECK(any(bc_value{}, "{a}") == V(6, -1));
  CHECK(any(bc_value{}, "{}") == V(6, 0));

  // Bit 0: in the set; bit 1: a NULL was seen; bit 2: an element was.
  auto in_set = [&](const char* x, bc_value array) {
    REQUIRE(run(f, set_of_elements, {bytes(x), std::move(array), bc_value{}, bc_value{}}, kIntRow) == BC_COMMITTED);
    return std::get<std::int64_t>(f.results(kIntRow)[0][0]);
  };
  CHECK(in_set("a", bytes("{b,a,a}")) == 5);
  CHECK(in_set("c", bytes("{b,NULL}")) == 6);
  CHECK(in_set("a", bytes("{}")) == 0);
  CHECK(in_set("a", bc_value{}) == 6);
  REQUIRE(run(f, bounds_of_elements, {bytes(""), bytes("{b,NULL,c,a}"), bc_value{}, bc_value{}, bc_value{}, bc_value{}}, kBytesRow) ==
          BC_COMMITTED);
  auto bounds = f.results(kBytesRow);
  CHECK(text(bounds[0][0]) == "c");
  CHECK(text(bounds[1][0]) == "a");

  for (auto* plan : {any_unknown_op, elements_alone, elements_of_value, elements_after_a_row}) {
    CHECK(run(f, plan, {bytes("a"), bytes("{a}"), bc_value{}, bc_value{}}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
}

TEST_CASE("plan API text arrays: an unnest relation holds an array's elements for one execution", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  constexpr std::array<PhysType, 2> kRow{PhysType::Bytes, PhysType::I64};
  // Each element and its position, last first, then the count.
  auto rows = [&](bc_value array) {
    auto ran = run(f, unnest, {std::move(array)}, kRow);
    INFO(bc_error_message(f.cx));
    REQUIRE(ran == BC_COMMITTED);
    std::string out;
    for (const auto& r : f.results(kRow)) {
      out += (std::holds_alternative<std::monostate>(r[0]) ? "-" : text(r[0])) + std::to_string(std::get<std::int64_t>(r[1])) + " ";
    }
    return out;
  };
  CHECK(rows(bytes("{b,NULL,\"\",b}")) == "b4 3 -2 b1 -4 ");
  CHECK(rows(bytes("{a}")) == "a1 -1 ");  // the execution before's rows are gone
  CHECK(rows(bytes("{}")) == "-0 ");
  CHECK(rows(bc_value{}) == "-0 ");
  for (auto* plan : {read_unnest, unnest_twice, unnest_of_a_table, unnest_of_bytes}) {
    CHECK(run(f, plan, {bytes("{a}")}, kRow) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
  CHECK(run(f, unnest_two_arrays, {bytes("{a}")}, kRow) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CARDINALITY);
}

TEST_CASE("plan API text arrays: a handle of another form, or past its row's step, is BC_E_HANDLE", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  REQUIRE(run(f, insert_at, {std::int64_t{1}, bytes("{a}")}) == BC_COMMITTED);
  REQUIRE(run(f, insert_at, {std::int64_t{2}, bytes("{b}")}) == BC_COMMITTED);
  struct Case {
    bc_plan_fn plan;
    std::vector<bc_value> params;
    std::span<const PhysType> result;
  };
  for (const auto& c : {Case{array_as_bytes, {bytes("{a}")}, kBytesRow}, Case{bytes_as_array, {bytes("{a}")}, kArrayRow},
                        Case{column_as_bytes, {}, {}}, Case{bytes_into_column, {bytes("{a}")}, {}}, Case{past_its_step, {}, kArrayRow}}) {
    CHECK(run(f, c.plan, c.params, c.result) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
}

TEST_CASE("plan API text arrays: a stored value that is no array_out text is BC_E_CORRUPT where it is compared",
          "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  for (const auto* damaged : {"", "a", "{a", "{\"a}"}) {
    INFO(damaged);
    put_raw(f, 1, bytes(damaged));
    CHECK(run(f, compare_stored, {bytes("{a}")}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_CORRUPT);
    CHECK(run(f, any_of_stored, {bytes("a")}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_CORRUPT);
  }
}

TEST_CASE("plan API text arrays: a budget sweep gives 54000 or the whole result", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  std::string big = "{";
  for (int i = 0; i < 200; ++i) big += (i == 0 ? "\"" : ",\"") + std::string(40, ' ') + "\"";
  big += "}";
  constexpr std::array<PhysType, 2> kUnnestRow{PhysType::Bytes, PhysType::I64};
  for (auto* plan : {param_cut, param_text, build, compare, any_all_ops, set_of_elements, unnest}) {
    auto limits = 0;
    std::span<const PhysType> result = plan == param_text ? std::span<const PhysType>{kBytesRow}
                                       : plan == unnest ? std::span<const PhysType>{kUnnestRow}
                                       : plan == compare || plan == any_all_ops || plan == set_of_elements ? std::span<const PhysType>{kIntRow}
                                                          : std::span<const PhysType>{kArrayRow};
    for (std::uint64_t max = 1;; max += 509) {  // 0 is no budget
      bc_budget budget{};
      budget.max_bytes = max;
      if (run(f, plan, {bytes(big), bytes(big), bc_value{}, bc_value{}}, result, budget) == BC_COMMITTED) break;
      REQUIRE(bc_error(f.cx) == BC_E_LIMIT);
      ++limits;
    }
    CHECK(limits > 0);
  }
}
