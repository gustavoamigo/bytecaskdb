// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The text array calls (docs/arrays_design.md): of plan API revision 28,
// bc_param_tarr, bc_col_tarr, bc_row_set_tarr, bc_tarr_in, bc_tarr_text,
// bc_tarr_build, bc_tarr_cmp and bc_emit_tarr; of 29, bc_tarr_any and
// bc_sub_elements; of 30, BC_SUB_UNNEST; of 31, the array functions, from
// bc_tarr_concat to bc_tarr_split; of 32, the array key parts and the
// aggregates that give an array. A call given a handle of another
// form is BC_E_HANDLE, a handle dies with its row's step, a damaged
// stored value is BC_E_CORRUPT where it is read, and a budget sweep
// gives 54000 or the whole result.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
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
// Its index at_a (a DESC, k), set by make_at.
std::uint32_t g_at_a = 0;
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
  f.ddl(bytecask::sql::CreateIndexDdl{"at_a", {kPublicSchema, "at"}, {{"a", true}, {"k"}}});
  const auto* t = f.cat().table({kPublicSchema, "at"});
  g_at = t->id;
  g_at_a = t->indexes.at(0).id;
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

// INSERT INTO at (k, a) VALUES ($1, $2).
void insert_a(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, g_at);
  bc_row_set_param(cx, r, kKCol, 0);
  bc_row_set_param(cx, r, kACol, 1);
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

// The functions giving an array, of $1 and $2 with $3 and $4 their text
// operands, NULL as they are.
void array_functions(bc_ctx* cx) {
  bc_tarr a = bc_param_tarr(cx, 0);
  bool en = bc_param_null(cx, 2), tn = bc_param_null(cx, 3);
  bc_view e = en ? bc_empty(cx) : bc_param_bytes(cx, 2);
  bc_view t = tn ? bc_empty(cx) : bc_param_bytes(cx, 3);
  emit(cx, bc_tarr_concat(cx, a, bc_param_tarr(cx, 1)));
  emit(cx, bc_tarr_remove(cx, a, en, e));
  emit(cx, bc_tarr_replace(cx, a, en, e, tn, t));
}
// The ones giving an integer or a boolean, of the same operands.
void array_tests(bc_ctx* cx) {
  bc_tarr a = bc_param_tarr(cx, 0), b = bc_param_tarr(cx, 1);
  bool en = bc_param_null(cx, 2);
  bc_view e = en ? bc_empty(cx) : bc_param_bytes(cx, 2);
  for (auto v : {std::int64_t{bc_tarr_contains(cx, a, b)}, std::int64_t{bc_tarr_overlaps(cx, a, b)}, bc_tarr_length(cx, a),
                 bc_tarr_position(cx, a, en, e)}) {
    bc_emit_begin(cx);
    bc_emit_i64(cx, v);
    bc_emit_end(cx);
  }
}
// $1[$2], a row where it is no NULL.
void element(bc_ctx* cx) {
  bc_view v = bc_empty(cx);
  if (!bc_tarr_element(cx, bc_param_tarr(cx, 0), bc_param_i64(cx, 1), &v)) return;
  bc_emit_begin(cx);
  bc_emit_bytes(cx, v);
  bc_emit_end(cx);
}
// array_to_string($1, $2, $3), and string_to_array($1, $2, $3).
void join(bc_ctx* cx) {
  bool null = bc_param_null(cx, 2);
  bc_view v = null ? bc_empty(cx) : bc_param_bytes(cx, 2);
  bc_view out = bc_tarr_join(cx, bc_param_tarr(cx, 0), bc_param_bytes(cx, 1), null, v);
  bc_emit_begin(cx);
  bc_emit_bytes(cx, out);
  bc_emit_end(cx);
}
void split(bc_ctx* cx) {
  bool sn = bc_param_null(cx, 1), null = bc_param_null(cx, 2);
  bc_view sep = sn ? bc_empty(cx) : bc_param_bytes(cx, 1);
  bc_view v = null ? bc_empty(cx) : bc_param_bytes(cx, 2);
  emit(cx, bc_tarr_split(cx, bc_param_bytes(cx, 0), sn, sep, null, v));
}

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

// SELECT a FROM at WHERE a = $1 from at_a's entries, the key built from the
// value; then the count under bc_key_param's key.
void index_lookup(bc_ctx* cx) {
  bc_key k = bc_key_begin(cx, g_at_a);
  if (bc_param_null(cx, 0)) bc_key_null(cx, k);
  else bc_key_tarr(cx, k, bc_param_tarr(cx, 0));
  bc_view lo = bc_key_end(cx, k);
  bc_cursor c = bc_scan_open(cx, g_at_a, lo, bc_key_successor(cx, lo), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_view key = bc_scan_key(cx, c);
    bc_emit_begin(cx);
    if (bc_key_part_null(cx, g_at_a, key, 0)) bc_emit_null(cx);
    else bc_emit_tarr(cx, bc_key_part_tarr(cx, g_at_a, key, 0));
    bc_emit_i64(cx, bc_key_part_i64(cx, g_at_a, key, 1));
    bc_emit_end(cx);
    bc_emit_begin(cx);
    bc_emit_key_part(cx, g_at_a, key, 0);
    bc_key p = bc_key_begin(cx, g_at_a);
    bc_key_param(cx, p, 0);
    lo = bc_key_end(cx, p);
    bc_emit_i64(cx, bc_count_range(cx, g_at_a, lo, bc_key_successor(cx, lo), INT64_MAX));
    bc_emit_end(cx);
  }
}
// An array key part given bytes, and an integer part given an array.
void bytes_as_key(bc_ctx* cx) { bc_key_bytes(cx, bc_key_begin(cx, g_at_a), bc_param_bytes(cx, 0)); }
void array_as_int_key(bc_ctx* cx) { bc_key_tarr(cx, bc_key_begin(cx, g_at), bc_param_tarr(cx, 0)); }

// MIN and MAX of at.a, and its v's first elements collected: as given, by k
// descending, and the distinct ones by their value; then again after a clear.
void aggregates(bc_ctx* cx) {
  bc_agg a = bc_agg_open(cx, 5);
  for (int round = 0; round < 2; ++round) {
    bc_group g = bc_agg_group(cx, a, bc_empty(cx));
    bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
    while (bc_scan_next(cx, c)) {
      bc_view row = bc_scan_row(cx, c);
      bc_view e = bc_empty(cx);
      bool null = bc_col_null(cx, row, kACol);
      if (!null) {
        bc_tarr v = bc_col_tarr(cx, row, kACol);
        bc_agg_min_tarr(cx, g, 0, v);
        bc_agg_max_tarr(cx, g, 1, v);
        null = !bc_tarr_element(cx, v, 1, &e);
      }
      bc_sort_key by_k = bc_sort_key_begin(cx);
      bc_sort_key_col(cx, by_k, row, kKCol, BC_SORT_DESC, BC_SORT_NULLS_LAST);
      bc_sort_key by_e = bc_sort_key_begin(cx);
      if (null) bc_sort_key_null(cx, by_e, BC_SORT_ASC, BC_SORT_NULLS_LAST);
      else bc_sort_key_bytes(cx, by_e, e, BC_SORT_ASC, BC_SORT_NULLS_LAST);
      bc_agg_collect(cx, g, 2, null, e, bc_empty(cx));
      bc_agg_collect(cx, g, 3, null, e, bc_sort_key_end(cx, by_k));
      bc_agg_collect(cx, g, 4, null, e, bc_sort_key_end(cx, by_e));
    }
    if (round == 0) bc_agg_clear(cx, a);
  }
  bc_group g = bc_agg_group(cx, a, bc_empty(cx));
  emit(cx, bc_agg_tarr(cx, g, 0));
  emit(cx, bc_agg_tarr(cx, g, 1));
  emit(cx, bc_agg_collected(cx, g, 2, false));
  emit(cx, bc_agg_collected(cx, g, 3, false));
  emit(cx, bc_agg_collected(cx, g, 4, true));
}
// A collected slot read as an array's, an array's as collected, and an
// array's slot given bytes.
void collected_as_array(bc_ctx* cx) {
  bc_group g = bc_agg_group(cx, bc_agg_open(cx, 1), bc_empty(cx));
  bc_agg_collect(cx, g, 0, true, bc_empty(cx), bc_empty(cx));
  bc_agg_tarr(cx, g, 0);
}
void array_as_collected(bc_ctx* cx) {
  bc_group g = bc_agg_group(cx, bc_agg_open(cx, 1), bc_empty(cx));
  bc_agg_min_tarr(cx, g, 0, bc_param_tarr(cx, 0));
  bc_agg_collected(cx, g, 0, false);
}
void bytes_into_array_slot(bc_ctx* cx) {
  bc_group g = bc_agg_group(cx, bc_agg_open(cx, 1), bc_empty(cx));
  bc_agg_min_tarr(cx, g, 0, bc_param_tarr(cx, 0));
  bc_agg_min_bytes(cx, g, 0, bc_param_bytes(cx, 0));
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

// A function of each stored a, one for each call that reads elements.
template <int kCall>
void function_of_stored(bc_ctx* cx) {
  bc_tarr p = bc_param_tarr(cx, 0);
  bc_view x = bc_empty(cx);
  bc_cursor c = bc_scan_open(cx, g_at, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_tarr a = bc_col_tarr(cx, bc_scan_row(cx, c), kACol);
    if constexpr (kCall == 0) (void)bc_tarr_concat(cx, a, p);
    if constexpr (kCall == 1) (void)bc_tarr_contains(cx, p, a);
    if constexpr (kCall == 2) (void)bc_tarr_overlaps(cx, a, p);
    if constexpr (kCall == 3) (void)bc_tarr_element(cx, a, 1, &x);
    if constexpr (kCall == 4) (void)bc_tarr_length(cx, a);
    if constexpr (kCall == 5) (void)bc_tarr_position(cx, a, false, x);
    if constexpr (kCall == 6) (void)bc_tarr_remove(cx, a, false, x);
    if constexpr (kCall == 7) (void)bc_tarr_replace(cx, a, false, x, true, x);
    if constexpr (kCall == 8) (void)bc_tarr_join(cx, a, x, false, x);
  }
}
constexpr std::array<bc_plan_fn, 9> kFunctionsOfStored{function_of_stored<0>, function_of_stored<1>, function_of_stored<2>,
                                                      function_of_stored<3>, function_of_stored<4>, function_of_stored<5>,
                                                      function_of_stored<6>, function_of_stored<7>, function_of_stored<8>};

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

TEST_CASE("plan API text arrays: the array functions, NULL elements and operands among them", "[sql][algebra][array]") {
  Fixture f;
  using S = std::vector<std::string>;
  using V = std::vector<std::int64_t>;
  auto arrays = [&](const char* a, const char* b, bc_value e, bc_value t) {
    REQUIRE(run(f, array_functions, {bytes(a), bytes(b), std::move(e), std::move(t)}, kArrayRow) == BC_COMMITTED);
    S out;
    for (const auto& r : f.results(kArrayRow)) out.push_back(text(r[0]));
    return out;
  };
  CHECK(arrays("{a,NULL,\"x y\",a}", "{b,\"\"}", bytes("a"), bytes("NULL")) ==
        S{"{a,NULL,\"x y\",a,b,\"\"}", "{NULL,\"x y\"}", "{\"NULL\",NULL,\"x y\",\"NULL\"}"});
  CHECK(arrays("{a,NULL}", "{}", bc_value{}, bytes("n")) == S{"{a,NULL}", "{a}", "{a,n}"});
  CHECK(arrays("{}", "{a}", bytes("a"), bc_value{}) == S{"{a}", "{}", "{}"});
  CHECK(arrays("{a}", "{}", bytes("a"), bc_value{}) == S{"{a}", "{}", "{NULL}"});

  // Contains, overlaps, the length, the position.
  auto tests = [&](const char* a, const char* b, bc_value e) {
    REQUIRE(run(f, array_tests, {bytes(a), bytes(b), std::move(e)}, kIntRow) == BC_COMMITTED);
    V out;
    for (const auto& r : f.results(kIntRow)) out.push_back(std::get<std::int64_t>(r[0]));
    return out;
  };
  CHECK(tests("{a,NULL,b}", "{b,a,b}", bytes("b")) == V{1, 1, 3, 3});
  CHECK(tests("{a,NULL,b}", "{NULL}", bc_value{}) == V{0, 0, 3, 2});
  CHECK(tests("{a}", "{a,c}", bytes("c")) == V{0, 1, 1, 0});
  CHECK(tests("{}", "{}", bc_value{}) == V{1, 0, 0, 0});
  CHECK(tests("{\"NULL\"}", "{NULL}", bc_value{}) == V{0, 0, 1, 0});

  auto at = [&](const char* a, std::int64_t i) -> std::string {
    REQUIRE(run(f, element, {bytes(a), i}, kBytesRow) == BC_COMMITTED);
    auto rows = f.results(kBytesRow);
    return rows.empty() ? "no element" : text(rows[0][0]);
  };
  CHECK(at("{a,\"\",NULL}", 1) == "a");
  CHECK(at("{a,\"\",NULL}", 2).empty());
  for (auto i : {std::int64_t{3}, std::int64_t{4}, std::int64_t{0}, std::int64_t{-1}, INT64_MAX, INT64_MIN}) CHECK(at("{a,\"\",NULL}", i) == "no element");

  auto joined = [&](const char* a, const char* sep, bc_value null) {
    REQUIRE(run(f, join, {bytes(a), bytes(sep), std::move(null)}, kBytesRow) == BC_COMMITTED);
    return text(f.results(kBytesRow)[0][0]);
  };
  CHECK(joined("{NULL,a,NULL,b}", ", ", bc_value{}) == "a, b");
  CHECK(joined("{NULL,a,NULL,b}", ", ", bytes("*")) == "*, a, *, b");
  CHECK(joined("{\"\",\"\"}", "-", bc_value{}) == "-");
  CHECK(joined("{}", "-", bytes("*")).empty());

  auto parts = [&](const char* s, bc_value sep, bc_value null) {
    REQUIRE(run(f, split, {bytes(s), std::move(sep), std::move(null)}, kArrayRow) == BC_COMMITTED);
    return text(f.results(kArrayRow)[0][0]);
  };
  CHECK(parts("a--b---", bytes("--"), bc_value{}) == "{a,b,-}");
  CHECK(parts("a,,b,", bytes(","), bytes("")) == "{a,NULL,b,NULL}");
  CHECK(parts("a\xc3\xa9" "b", bc_value{}, bytes("b")) == "{a,\xc3\xa9,NULL}");
  CHECK(parts("a,b", bytes(""), bc_value{}) == "{\"a,b\"}");
  CHECK(parts("", bytes(","), bytes("")) == "{}");
  CHECK(parts("NULL", bytes(","), bc_value{}) == "{\"NULL\"}");
}

TEST_CASE("plan API text arrays: an array keys an index, and reads back from its entry", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  const std::vector<bc_value> arrays{bytes("{a}"), bytes("{a,NULL}"), bytes("{\"a b\",\"q\\\"\"}"), bytes("{}"), bc_value{}, bytes("{a}")};
  for (std::size_t i = 0; i < arrays.size(); ++i) {
    REQUIRE(run(f, insert_a, {static_cast<std::int64_t>(i), arrays[i]}) == BC_COMMITTED);
  }
  constexpr std::array<PhysType, 2> kRow{PhysType::TextArray, PhysType::I64};
  for (std::size_t i = 0; i < arrays.size(); ++i) {
    INFO(i);
    const auto same = std::ranges::count(arrays, arrays[i]);
    REQUIRE(run(f, index_lookup, {arrays[i]}, kRow) == BC_COMMITTED);
    const auto rows = f.results(kRow);
    REQUIRE(std::ssize(rows) == 2 * same);
    for (std::size_t r = 0; r < rows.size(); ++r) {
      CHECK(rows[r][0] == arrays[i]);
      if (r % 2 == 1) CHECK(rows[r][1] == bc_value{std::int64_t{same}});
    }
  }
}

TEST_CASE("plan API text arrays: MIN, MAX and the arrays collected of a group, after a clear too", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  const std::vector<bc_value> arrays{bytes("{b,x}"), bytes("{a}"), bc_value{}, bytes("{b}"), bytes("{NULL}"), bytes("{\"\"}")};
  for (std::size_t i = 0; i < arrays.size(); ++i) {
    REQUIRE(run(f, insert_a, {static_cast<std::int64_t>(i), arrays[i]}) == BC_COMMITTED);
  }
  REQUIRE(run(f, aggregates, {}, kArrayRow) == BC_COMMITTED);
  std::vector<std::string> got;
  for (const auto& row : f.results(kArrayRow)) got.push_back(text(row[0]));
  CHECK(got == std::vector<std::string>{"{\"\"}", "{NULL}", "{b,a,NULL,b,NULL,\"\"}", "{\"\",NULL,b,NULL,a,b}", "{\"\",a,b,NULL}"});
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
                        Case{column_as_bytes, {}, {}}, Case{bytes_into_column, {bytes("{a}")}, {}}, Case{past_its_step, {}, kArrayRow},
                        Case{bytes_as_key, {bytes("{a}")}, {}}, Case{array_as_int_key, {bytes("{a}")}, {}},
                        Case{collected_as_array, {}, {}}, Case{array_as_collected, {bytes("{a}")}, {}},
                        Case{bytes_into_array_slot, {bytes("{a}")}, {}}}) {
    CHECK(run(f, c.plan, c.params, c.result) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
}

TEST_CASE("plan API text arrays: a stored value that is no array_out text is BC_E_CORRUPT where it is read",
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
    for (auto* function : kFunctionsOfStored) {
      // Concat joins the two texts between their braces, not reading the elements.
      if (function == kFunctionsOfStored[0] && std::string_view{damaged} == "{\"a}") continue;
      CHECK(run(f, function, {bytes("{a}")}) == BC_FAILED);
      CHECK(bc_error(f.cx) == BC_E_CORRUPT);
    }
  }
}

TEST_CASE("plan API text arrays: a budget sweep gives 54000 or the whole result", "[sql][algebra][array]") {
  Fixture f;
  make_at(f);
  std::string big = "{";
  for (int i = 0; i < 200; ++i) big += (i == 0 ? "\"" : ",\"") + std::string(40, ' ') + "\"";
  big += "}";
  constexpr std::array<PhysType, 2> kUnnestRow{PhysType::Bytes, PhysType::I64};
  for (auto k : {1, 2, 3}) REQUIRE(run(f, insert_a, {std::int64_t{k}, bytes(k == 2 ? "{b}" : "{\"" + std::string(400, 'a') + "\"}")}) == BC_COMMITTED);
  for (auto* plan : {param_cut, param_text, build, compare, any_all_ops, set_of_elements, unnest, array_functions, array_tests, join, split, aggregates}) {
    auto limits = 0;
    std::span<const PhysType> result = plan == param_text || plan == join ? std::span<const PhysType>{kBytesRow}
                                       : plan == unnest ? std::span<const PhysType>{kUnnestRow}
                                       : plan == compare || plan == any_all_ops || plan == set_of_elements || plan == array_tests ? std::span<const PhysType>{kIntRow}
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
