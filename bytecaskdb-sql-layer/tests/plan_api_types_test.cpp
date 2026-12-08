// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The plan API calls revisions 3 and 5 of docs/plan_api_design.md added or
// completed (#490, #487): empty scan bounds, key-part decoders, bc_raise and
// the duplicate-key path, the f64 and bool calls, the arithmetic helpers,
// the range delete and the guards, bc_row_key and bc_pin, and the fault
// path of each.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <fstream>
#include <limits>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"

import bytecask.sql.tests.fixture;

using bytecask::sql::kPublicSchema;
using bytecask::sql::QualifiedName;

using namespace sql_test;
using bytecask::sql::Bytes;
using bytecask::sql::PhysType;

namespace {

constexpr std::uint32_t kTbl = 1;
constexpr std::uint32_t kIdx = 3;
constexpr std::uint32_t kIdCol = 0, kNameCol = 1, kQtyCol = 2;

// A second table with the other physical types: m (k BIGINT PRIMARY KEY,
// x DOUBLE PRECISION, b BOOLEAN) with an index on x. Ids follow t's.
constexpr std::uint32_t kM = 4, kMByX = 6;
constexpr std::uint32_t kKCol = 0, kXCol = 1, kBCol = 2;

constexpr auto kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr auto kInf = std::numeric_limits<double>::infinity();
const bc_value kNull = std::monostate{};
constexpr std::array<PhysType, 1> kI64Row{PhysType::I64};
constexpr std::array<PhysType, 2> kNameIdRow{PhysType::Bytes, PhysType::I64};
constexpr std::array<PhysType, 2> kF64BoolRow{PhysType::F64, PhysType::Bool};

auto run(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, std::span<const PhysType> result = {},
         std::uint32_t retries = 0) -> int {
  auto ps = params(std::move(p));
  // Every column of every table declared, so the plans may name any.
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), type_codes(result), f.cat().version()};
  auto ref = sr.get();  // points into sr
  return bc_execute(f.cx, plan, &ref, &ps, {}, false, retries);
}

auto bits(double d) -> std::uint64_t { return std::bit_cast<std::uint64_t>(d); }

// Where a row's var_end table starts: the header's var_table, bytes 4 and 5.
auto var_table_of(const Bytes& row) -> std::size_t {
  return std::to_integer<std::size_t>(row[4]) | (std::to_integer<std::size_t>(row[5]) << 8);
}

// Runs `plan` with $1 = 1 and expects it to fail on damaged data.
void expect_corrupt(Fixture& f, bc_plan_fn plan, std::span<const PhysType> result = {}) {
  CHECK(run(f, plan, {std::int64_t{1}}, result) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CORRUPT);
}

void insert_t(bc_ctx* cx) {
  bc_row rb = bc_row_begin(cx, kTbl);
  bc_row_set_i64(cx, rb, kIdCol, bc_param_i64(cx, 0));
  if (bc_param_null(cx, 1)) {
    bc_row_set_null(cx, rb, kNameCol);
  } else {
    bc_row_set_bytes(cx, rb, kNameCol, bc_param_bytes(cx, 1));
  }
  bc_row_set_i64(cx, rb, kQtyCol, bc_param_i64(cx, 2));
  bc_insert(cx, kTbl, bc_row_end(cx, rb), 0);
}

void seed_t(Fixture& f) {
  REQUIRE(run(f, insert_t, {std::int64_t{3}, bytes("cherry"), std::int64_t{30}}) == BC_COMMITTED);
  REQUIRE(run(f, insert_t, {std::int64_t{1}, bytes("apple"), std::int64_t{10}}) == BC_COMMITTED);
  REQUIRE(run(f, insert_t, {std::int64_t{2}, kNull, std::int64_t{20}}) == BC_COMMITTED);
}

// Emits every id of t in scan order, the bounds empty: the whole table.
void scan_all_forward(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_key_part_i64(cx, kTbl, bc_scan_key(cx, c), 0));
    bc_emit_end(cx);
  }
}

void scan_all_reverse(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_REVERSE);
  while (bc_scan_next(cx, c)) {
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_col_i64(cx, bc_scan_row(cx, c), kIdCol));
    bc_emit_end(cx);
  }
}

void scan_flag_p(bc_ctx* cx) {
  bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), static_cast<uint32_t>(bc_param_i64(cx, 0)));
}

// A covering read of the index: (name, id) from the key alone.
void covering_index(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kIdx, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_view k = bc_scan_key(cx, c);
    bc_emit_begin(cx);
    if (bc_key_part_null(cx, kIdx, k, 0)) {
      bc_emit_null(cx);
    } else {
      bc_emit_bytes(cx, bc_key_part_bytes(cx, kIdx, k, 0));
    }
    bc_emit_i64(cx, bc_key_part_i64(cx, kIdx, k, 1));
    bc_emit_end(cx);
  }
}

void key_part_out_of_range(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kIdx, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_emit_count(cx, bc_key_part_i64(cx, kIdx, bc_scan_key(cx, c), 2));
}

void key_part_wrong_type(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kIdx, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_emit_count(cx, bc_key_part_i64(cx, kIdx, bc_scan_key(cx, c), 0));
}

void key_part_wrong_table(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kIdx, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_emit_count(cx, bc_key_part_i64(cx, kTbl, bc_scan_key(cx, c), 0));
}

}  // namespace

TEST_CASE("plan API: the symbol table names every plan-callable function of the headers", "[sql][algebra]") {
  std::set<std::string> declared;
  const std::regex decl{R"(^[A-Za-z_][A-Za-z0-9_ \*]*?\b(bc_[a-z0-9_]+)\()"};
  // A plan's header, and a procedure file's (docs/procedures_design.md).
  for (const auto* header : {"/bc_plan.h", "/bc_proc.h"}) {
    std::ifstream in{std::string{SQL_LAYER_ALGEBRA_DIR} + header};
    REQUIRE(in);
    for (std::string line; std::getline(in, line);) {
      std::smatch m;
      if (!std::regex_search(line, m, decl)) continue;
      auto name = m[1].str();
      if (name.starts_with("bc_ctx_") || name.starts_with("bc_txn_") || name.starts_with("bc_error") ||
          name == "bc_execute") {
        continue;
      }
      declared.insert(name);
    }
  }
  std::set<std::string> table;
  for (const auto& sym : plan_api_symbols()) {
    CHECK(sym.address != nullptr);
    CHECK(table.insert(sym.name).second);  // no duplicates
  }
  CHECK(declared == table);
  CHECK(declared.size() > 80);
}

TEST_CASE("plan API: empty bounds scan the whole table, forward and reverse", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  CHECK(run(f, scan_all_forward, {}, kI64Row) == BC_COMMITTED);
  auto rows = f.results(kI64Row);
  REQUIRE(rows.size() == 3);
  CHECK(std::get<std::int64_t>(rows[0][0]) == 1);
  CHECK(std::get<std::int64_t>(rows[2][0]) == 3);
  CHECK(run(f, scan_all_reverse, {}, kI64Row) == BC_COMMITTED);
  rows = f.results(kI64Row);
  REQUIRE(rows.size() == 3);
  CHECK(std::get<std::int64_t>(rows[0][0]) == 3);
  CHECK(std::get<std::int64_t>(rows[2][0]) == 1);
  // Bits 1 and 2 were revision 1's LO_EXCLUSIVE and HI_INCLUSIVE: refused,
  // not read as another flag.
  for (std::int64_t flag : {std::int64_t{1} << 1, std::int64_t{1} << 2, std::int64_t{1} << 5}) {
    CHECK(run(f, scan_flag_p, {flag}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
  CHECK(run(f, scan_flag_p, {std::int64_t{BC_SCAN_PREFIX}}) == BC_COMMITTED);
  CHECK(run(f, scan_flag_p, {std::int64_t{BC_SCAN_REVERSE}}) == BC_COMMITTED);
}

TEST_CASE("plan API: key parts decode from an index scan without the row", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  CHECK(run(f, covering_index, {}, kNameIdRow) == BC_COMMITTED);
  auto rows = f.results(kNameIdRow);
  REQUIRE(rows.size() == 3);
  // Nulls first, then by name; the id is the primary-key part after the index column.
  CHECK(std::holds_alternative<std::monostate>(rows[0][0]));
  CHECK(std::get<std::int64_t>(rows[0][1]) == 2);
  CHECK(std::get<Bytes>(rows[1][0]) == bytes("apple"));
  CHECK(std::get<std::int64_t>(rows[1][1]) == 1);
  CHECK(std::get<Bytes>(rows[2][0]) == bytes("cherry"));
  CHECK(std::get<std::int64_t>(rows[2][1]) == 3);

  CHECK(run(f, key_part_out_of_range, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, key_part_wrong_type, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, key_part_wrong_table, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

namespace {
int g_runs = 0;

// An insert: the runtime checks the key on the snapshot and raises.
void unique_insert(bc_ctx* cx) {
  ++g_runs;
  bc_row rb = bc_row_begin(cx, kTbl);
  bc_row_set_i64(cx, rb, kIdCol, bc_param_i64(cx, 0));
  bc_insert(cx, kTbl, bc_row_end(cx, rb), 0);
  bc_emit_count(cx, 1);
}

void raise_p(bc_ctx* cx) {
  bc_raise(cx, static_cast<uint32_t>(bc_param_i64(cx, 0)), static_cast<uint32_t>(bc_param_i64(cx, 1)));
}

void raise_then_write(bc_ctx* cx) {
  bc_raise(cx, BC_C_NOT_NULL, 7);
  bc_row rb = bc_row_begin(cx, kTbl);
  bc_row_set_i64(cx, rb, kIdCol, 99);
  bc_insert(cx, kTbl, bc_row_end(cx, rb), 0);  // dropped: the error is sticky
  bc_emit_count(cx, 1);
}
}  // namespace

TEST_CASE("plan API: a raised constraint error is final: no retry, nothing committed", "[sql][algebra]") {
  Fixture f;
  g_runs = 0;
  CHECK(run(f, unique_insert, {std::int64_t{1}}, {}, 3) == BC_COMMITTED);
  CHECK(g_runs == 1);
  CHECK(bc_ctx_affected(f.cx) == 1);
  CHECK(run(f, unique_insert, {std::int64_t{1}}, {}, 3) == BC_FAILED);
  CHECK(g_runs == 2);  // not retried
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == ((std::uint32_t{BC_C_UNIQUE} << 24) | kTbl));
  CHECK(std::string{bc_error_message(f.cx)}.find("unique") != std::string::npos);
  CHECK(bc_ctx_affected(f.cx) == -1);

  // The detail has 8 bits for the kind and 24 for the id: wider is a plan bug.
  CHECK(run(f, raise_p, {std::int64_t{256}, std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, raise_p, {std::int64_t{0}, std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, raise_p, {std::int64_t{BC_C_CHECK}, std::int64_t{0x0100'0000}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, raise_p, {std::int64_t{BC_C_RANGE}, std::int64_t{0x00FF'FFFF}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == ((std::uint32_t{BC_C_RANGE} << 24) | 0x00FF'FFFFu));
  CHECK(std::string{bc_error_message(f.cx)}.find("out of range") != std::string::npos);

  CHECK(run(f, raise_then_write, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == ((std::uint32_t{BC_C_NOT_NULL} << 24) | 7u));
  // The id of a not-null violation is its table's (column ids are per table).
  CHECK(std::string{bc_error_message(f.cx)} == "null value violates a not-null constraint of table 7");
  Bytes key, out;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kTbl);
  REQUIRE(bytecask::sql::key_put_i64(key, 99, {PhysType::I64}));
  CHECK_FALSE(f.db->get({}, key, out));
  // The detail is cleared by the next execution.
  CHECK(run(f, scan_all_forward, {}, kI64Row) == BC_COMMITTED);
  CHECK(bc_error_detail(f.cx) == 0);
}

namespace {
// bc_raise_row(kind $1, id $2) of a row of t (id 5, name NULL, qty 7), built
// as a row of table $3.
void raise_row_p(bc_ctx* cx) {
  auto table = static_cast<uint32_t>(bc_param_i64(cx, 2));
  bc_row rb = bc_row_begin(cx, table);
  bc_row_set_i64(cx, rb, kIdCol, 5);
  if (table == kTbl) {
    bc_row_set_null(cx, rb, kNameCol);
    bc_row_set_i64(cx, rb, kQtyCol, 7);
  }
  bc_raise_row(cx, static_cast<uint32_t>(bc_param_i64(cx, 0)), static_cast<uint32_t>(bc_param_i64(cx, 1)), kTbl,
               bc_row_end(cx, rb));
}
}  // namespace

TEST_CASE("plan API: bc_raise_row raises with the failing row as the note, and refuses a bad kind, id or row", "[sql][algebra]") {
  Fixture f;
  auto raise_row = [&](std::int64_t kind, std::int64_t id, std::int64_t table) {
    return run(f, raise_row_p, {kind, id, table});
  };
  CHECK(raise_row(BC_C_CHECK_OPTION, 9, kTbl) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == ((std::uint32_t{BC_C_CHECK_OPTION} << 24) | 9u));
  CHECK(std::string{bc_error_note(f.cx)} == "Failing row contains (5, null, 7).");
  // The note is cleared by the next execution.
  CHECK(run(f, scan_all_forward, {}, kI64Row) == BC_COMMITTED);
  CHECK(std::string{bc_error_note(f.cx)}.empty());
  // An unknown kind or an id of 2^24 or more is a plan bug, with no note.
  CHECK(raise_row(0, 9, kTbl) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(std::string{bc_error_note(f.cx)}.empty());
  CHECK(raise_row(256, 9, kTbl) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(raise_row(BC_C_CHECK_OPTION, 0x0100'0000, kTbl) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(std::string{bc_error_note(f.cx)}.empty());
  // A row of another table.
  f.ddl(bytecask::sql::CreateTableDdl{{kPublicSchema, "o"}, {Fixture::col("k", PhysType::I64, false)}, {"k"}});
  auto other = f.cat().table({kPublicSchema, "o"})->id;
  CHECK(raise_row(BC_C_CHECK_OPTION, 9, other) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(std::string{bc_error_note(f.cx)}.empty());
}

namespace {
void create_m(Fixture& f) {
  f.ddl(bytecask::sql::CreateTableDdl{
      {kPublicSchema, "m"}, {Fixture::col("k", PhysType::I64, false), Fixture::col("x", PhysType::F64, true), Fixture::col("b", PhysType::Bool, true)},
      {"k"}});
  f.ddl(bytecask::sql::CreateIndexDdl{"m_by_x", {kPublicSchema, "m"}, {{"x"}}});
  REQUIRE(f.cat().table({kPublicSchema, "m"})->id == kM);
  REQUIRE(f.cat().index({kPublicSchema, "m_by_x"}).second->id == kMByX);
}

// INSERT INTO m VALUES ($1, $2, $3); the runtime writes the m_by_x entry.
void insert_m(bc_ctx* cx) {
  bc_row rb = bc_row_begin(cx, kM);
  bc_row_set_param(cx, rb, kKCol, 0);
  bc_row_set_param(cx, rb, kXCol, 1);
  bc_row_set_param(cx, rb, kBCol, 2);
  bc_insert(cx, kM, bc_row_end(cx, rb), 0);
}

// SELECT x, b FROM m WHERE k = $1, through bc_emit_col.
void select_m_emit_col(bc_ctx* cx) {
  bool found = false;
  bc_view row = bc_get(cx, bc_key_params(cx, kM, 0, 1), &found);
  if (!found) {
    return;
  }
  bc_emit_begin(cx);
  bc_emit_col(cx, row, kXCol);
  bc_emit_col(cx, row, kBCol);
  bc_emit_end(cx);
}

// SELECT x, b FROM m WHERE k = $1, through the typed decoders.
void select_m(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kM);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  bc_view row = bc_get(cx, bc_key_end(cx, kb), &found);
  if (!found) {
    return;
  }
  bc_emit_begin(cx);
  if (bc_col_null(cx, row, kXCol)) {
    bc_emit_null(cx);
  } else {
    bc_emit_f64(cx, bc_col_f64(cx, row, kXCol));
  }
  if (bc_col_null(cx, row, kBCol)) {
    bc_emit_null(cx);
  } else {
    bc_emit_bool(cx, bc_col_bool(cx, row, kBCol));
  }
  bc_emit_end(cx);
}

// SELECT x FROM m ORDER BY x: the order from the index, x from the row,
// since a DOUBLE key part is canonicalised.
void x_in_index_order(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kMByX, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_view k = bc_scan_key(cx, c);
    bc_view row = bc_scan_row(cx, c);
    bc_emit_begin(cx);
    if (bc_col_null(cx, row, kXCol)) {
      bc_emit_null(cx);
    } else {
      bc_emit_f64(cx, bc_col_f64(cx, row, kXCol));
    }
    bc_emit_bool(cx, bc_key_part_i64(cx, kMByX, k, 1) > 3);
    bc_emit_end(cx);
  }
}
// x read from the key: refused, by the typed decoder and by bc_emit_key_part.
void x_from_key(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kMByX, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  if (bc_scan_next(cx, c)) bc_emit_count(cx, static_cast<int64_t>(bc_key_part_f64(cx, kMByX, bc_scan_key(cx, c), 0)));
}
void x_emitted_from_key(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kMByX, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_emit_begin(cx);
    bc_emit_key_part(cx, kMByX, bc_scan_key(cx, c), 0);
    bc_emit_key_part(cx, kMByX, bc_scan_key(cx, c), 1);
    bc_emit_end(cx);
  }
}

void f64_part_on_i64_key(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kM);
  bc_key_f64(cx, kb, 1.0);
}

void bool_param_as_i64(bc_ctx* cx) { bc_emit_count(cx, bc_param_i64(cx, 0)); }
}  // namespace

TEST_CASE("plan API: f64 and bool flow through parameters, rows, keys and results", "[sql][algebra]") {
  Fixture f;
  create_m(f);
  const std::vector<bc_value> xs{-kInf, -1.5, -0.0, 0.0, 2.5, kNaN, kNull};
  for (std::int64_t k = 1; k <= std::ssize(xs); ++k) {
    REQUIRE(run(f, insert_m, {k, xs[static_cast<std::size_t>(k - 1)], k % 2 == 0 ? bc_value{true} : kNull}) ==
            BC_COMMITTED);
  }
  std::vector<std::vector<bc_value>> rows;
  // The typed decoders and bc_emit_col read the same values, NULL included.
  for (auto* reader : {select_m, select_m_emit_col}) {
    REQUIRE(run(f, reader, {std::int64_t{2}}, kF64BoolRow) == BC_COMMITTED);
    rows = f.results(kF64BoolRow);
    REQUIRE(rows.size() == 1);
    CHECK(bits(std::get<double>(rows[0][0])) == bits(-1.5));
    CHECK(std::get<bool>(rows[0][1]) == true);
    REQUIRE(run(f, reader, {std::int64_t{7}}, kF64BoolRow) == BC_COMMITTED);
    rows = f.results(kF64BoolRow);
    REQUIRE(rows.size() == 1);
    CHECK(std::holds_alternative<std::monostate>(rows[0][0]));
    CHECK(std::holds_alternative<std::monostate>(rows[0][1]));
    REQUIRE(run(f, reader, {std::int64_t{6}}, kF64BoolRow) == BC_COMMITTED);
    rows = f.results(kF64BoolRow);
    REQUIRE(rows.size() == 1);
    auto nan = std::get<double>(rows[0][0]);
    CHECK(nan != nan);
  }

  // Index order: null, -inf, -1.5, 0 (twice: -0.0 encodes as 0.0), 2.5, NaN;
  // the values from the rows, so -0.0 stays -0.0.
  REQUIRE(run(f, x_in_index_order, {}, kF64BoolRow) == BC_COMMITTED);
  rows = f.results(kF64BoolRow);
  REQUIRE(rows.size() == 7);
  CHECK(std::holds_alternative<std::monostate>(rows[0][0]));
  CHECK(std::get<bool>(rows[0][1]) == true);  // k = 7
  CHECK(bits(std::get<double>(rows[1][0])) == bits(-kInf));
  CHECK(bits(std::get<double>(rows[2][0])) == bits(-1.5));
  CHECK(bits(std::get<double>(rows[3][0])) == bits(-0.0));
  CHECK(bits(std::get<double>(rows[4][0])) == bits(0.0));
  CHECK(std::get<bool>(rows[3][1]) == false);  // k = 3 before k = 4 on the primary-key suffix
  CHECK(std::get<bool>(rows[4][1]) == true);
  CHECK(bits(std::get<double>(rows[5][0])) == bits(2.5));
  auto top = std::get<double>(rows[6][0]);
  CHECK(top != top);

  CHECK(run(f, f64_part_on_i64_key, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // A DOUBLE key part does not hold the column's value: never read from it.
  CHECK(run(f, x_from_key, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(std::string{bc_error_message(f.cx)}.find("read it from the row") != std::string::npos);
  CHECK(run(f, x_emitted_from_key, {}, std::array{PhysType::F64, PhysType::I64}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, bool_param_as_i64, {bc_value{true}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

namespace {
void add_p(bc_ctx* cx) { bc_emit_count(cx, bc_add(cx, bc_param_i64(cx, 0), bc_param_i64(cx, 1))); }
void mul_p(bc_ctx* cx) { bc_emit_count(cx, bc_mul(cx, bc_param_i64(cx, 0), bc_param_i64(cx, 1))); }
void div_p(bc_ctx* cx) { bc_emit_count(cx, bc_div(cx, bc_param_i64(cx, 0), bc_param_i64(cx, 1))); }
void mod_p(bc_ctx* cx) { bc_emit_count(cx, bc_mod(cx, bc_param_i64(cx, 0), bc_param_i64(cx, 1))); }
void neg_p(bc_ctx* cx) { bc_emit_count(cx, bc_neg(cx, bc_param_i64(cx, 0))); }
void trunc_p(bc_ctx* cx) { bc_emit_count(cx, bc_f64_to_i64(cx, bc_param_f64(cx, 0))); }
void bytes_p(bc_ctx* cx) {
  bc_view a = bc_param_bytes(cx, 0);
  bc_view b = bc_param_bytes(cx, 1);
  int64_t r = bc_bytes_cmp(cx, a, b);
  if (bc_bytes_eq(cx, a, b)) {
    r = bc_add(cx, r, 100);
  }
  if (bc_bytes_prefix(cx, a, b)) {
    r = bc_add(cx, r, 10);
  }
  bc_emit_count(cx, r);
}

constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
constexpr auto kMax = std::numeric_limits<std::int64_t>::max();

auto value(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p) -> std::int64_t {
  REQUIRE(run(f, plan, std::move(p)) == BC_COMMITTED);
  return bc_ctx_affected(f.cx);
}

void arith_error(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p) {
  CHECK(run(f, plan, std::move(p)) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_ARITH);
  CHECK(bc_ctx_affected(f.cx) == -1);
}
}  // namespace

namespace {
// $1 LIKE $2 with escape $3, as a one-column BOOL row.
void like_row(bc_ctx* cx) {
  auto escape = static_cast<std::int32_t>(bc_param_i64(cx, 2));
  bool m = bc_like(cx, bc_param_bytes(cx, 0), bc_param_bytes(cx, 1), escape);
  bc_emit_begin(cx);
  bc_emit_bool(cx, m);
  bc_emit_end(cx);
}
constexpr std::array<PhysType, 1> kBoolRow{PhysType::Bool};
}  // namespace

TEST_CASE("plan API: bc_like is PostgreSQL's LIKE of UTF-8 text", "[sql][algebra]") {
  Fixture f;
  auto like = [&](std::string_view text, std::string_view pattern, std::int64_t escape = '\\') -> bool {
    INFO(text << " LIKE " << pattern << " escape " << escape);
    REQUIRE(run(f, like_row, {bytes(text), bytes(pattern), escape}, kBoolRow) == BC_COMMITTED);
    auto rows = f.results(kBoolRow);
    REQUIRE(rows.size() == 1);
    return std::get<bool>(rows[0][0]);
  };
  CHECK(like("apple", "apple"));
  CHECK_FALSE(like("apple", "Apple"));  // case matters
  CHECK(like("apple", "a%"));
  CHECK(like("apple", "%le"));
  CHECK(like("apple", "%pp%"));
  CHECK(like("apple", "a_p_e"));
  CHECK_FALSE(like("apple", "a_p_"));
  CHECK(like("", ""));
  CHECK(like("", "%%"));
  CHECK_FALSE(like("", "_"));
  CHECK(like("aaa", "%a%a%a%"));
  CHECK_FALSE(like("aa", "%a%a%a%"));
  CHECK(like("abcabcabd", "%abd"));  // backtracks past a false start
  CHECK(like("mississippi", "m%iss%ppi"));
  // _ is one character, not one byte; literals compare byte for byte.
  CHECK(like("h\xc3\xa9llo", "h_llo"));
  CHECK_FALSE(like("h\xc3\xa9llo", "h__llo"));
  CHECK(like("w\xc3\xb6rld", "%\xc3\xb6%"));
  // The escape quotes the character after it.
  CHECK(like("100%", "100\\%"));
  CHECK_FALSE(like("1000", "100\\%"));
  CHECK(like("a_b", "a\\_b"));
  CHECK_FALSE(like("axb", "a\\_b"));
  CHECK(like("a\\b", "a\\\\b"));
  CHECK(like("100%", "100!%", '!'));
  CHECK(like("a\\b", "a\\b", -1));          // no escape: the backslash is itself
  CHECK(like("x\xc3\xa9", "x\xc3\xa9\xc3\xa9", 0xE9));                 // a two-byte escape: é quotes é
  CHECK_FALSE(like("x\xc3\xa9", "x\xc3\xa9\xc3\xa9", 0xE9 + 1));  // é not the escape: two of them
  // An escape at the pattern's end is an error only where the match gets
  // to it, as in PostgreSQL.
  CHECK_FALSE(like("apple", "x\\"));
  CHECK_FALSE(like("appl", "appl\\"));  // the text ends first
  REQUIRE(run(f, like_row, {bytes("apple"), bytes("appl\\"), std::int64_t{'\\'}}, kBoolRow) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_PATTERN);
}

namespace {
// EXTRACT(field $2 FROM $1) of source $3.
void extract_row(bc_ctx* cx) {
  auto v = bc_extract(cx, bc_param_i64(cx, 0), static_cast<std::uint32_t>(bc_param_i64(cx, 1)),
                      static_cast<std::uint32_t>(bc_param_i64(cx, 2)));
  bc_emit_begin(cx);
  bc_emit_i64(cx, v);
  bc_emit_end(cx);
}
}  // namespace

TEST_CASE("plan API: bc_extract is EXTRACT's scaled value; a field its source lacks is BC_E_HANDLE", "[sql][algebra]") {
  constexpr std::int64_t k20200304 = 18'325;  // days since 1970-01-01
  constexpr std::int64_t kMicrosPerSecond = 1'000'000;
  auto extract = [](std::int64_t v, std::int64_t field, std::int64_t source) -> std::int64_t {
    INFO("field " << field << " source " << source);
    Fixture f;
    REQUIRE(run(f, extract_row, {v, field, source}, kI64Row) == BC_COMMITTED);
    auto rows = f.results(kI64Row);
    REQUIRE(rows.size() == 1);
    return std::get<std::int64_t>(rows[0][0]);
  };
  CHECK(extract(k20200304, BC_FIELD_YEAR, BC_SOURCE_DATE) == 2020);
  CHECK(extract(k20200304, BC_FIELD_JULIAN, BC_SOURCE_DATE) == 2'458'913);
  auto ts = (k20200304 * 86'400 + 5 * 3'600 + 6 * 60 + 7) * kMicrosPerSecond + 500'000;  // 05:06:07.5
  CHECK(extract(ts, BC_FIELD_HOUR, BC_SOURCE_TIMESTAMPTZ) == 5);
  CHECK(extract(ts, BC_FIELD_SECOND, BC_SOURCE_TIMESTAMP) == 7'500'000);  // 7.500000
  CHECK(extract(ts, BC_FIELD_MILLISECONDS, BC_SOURCE_TIMESTAMP) == 7'500'000);  // 7500.000
  // HOUR of a DATE, codes outside the enums, and EPOCH and JULIAN of a
  // timestamp (not built) are refused, never computed.
  const std::array<std::array<std::int64_t, 2>, 7> refused{{
      {BC_FIELD_HOUR, BC_SOURCE_DATE},
      {0, BC_SOURCE_DATE},
      {99, BC_SOURCE_DATE},
      {BC_FIELD_YEAR, 0},
      {BC_FIELD_YEAR, 5},
      {BC_FIELD_JULIAN, BC_SOURCE_TIMESTAMP},
      {BC_FIELD_EPOCH, BC_SOURCE_TIMESTAMPTZ},
  }};
  for (const auto& [field, source] : refused) {
    INFO("field " << field << " source " << source);
    Fixture f;
    CHECK(run(f, extract_row, {ts, field, source}, kI64Row) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
}

namespace {
// $1 ILIKE $2 with escape $3, the escape's text given to bc_like_escape.
void ilike_row(bc_ctx* cx) {
  bool m = bc_ilike(cx, bc_param_bytes(cx, 0), bc_param_bytes(cx, 1), bc_like_escape(cx, bc_param_bytes(cx, 2)));
  bc_emit_begin(cx);
  bc_emit_bool(cx, m);
  bc_emit_end(cx);
}
}  // namespace

TEST_CASE("plan API: bc_ilike folds ASCII letters of literals; bc_like_escape reads one character", "[sql][algebra]") {
  Fixture f;
  auto ilike = [&](std::string_view text, std::string_view pattern, std::string_view escape = "\\") -> bool {
    INFO(text << " ILIKE " << pattern << " escape " << escape);
    REQUIRE(run(f, ilike_row, {bytes(text), bytes(pattern), bytes(escape)}, kBoolRow) == BC_COMMITTED);
    auto rows = f.results(kBoolRow);
    REQUIRE(rows.size() == 1);
    return std::get<bool>(rows[0][0]);
  };
  CHECK(ilike("Apple", "aPPLE"));
  CHECK(ilike("APPLE", "a%e"));
  CHECK_FALSE(ilike("\xc3\x89" "cole", "\xc3\xa9%"));  // É and é: not ASCII, COLLATE "C"
  CHECK(ilike("a_b", "A#_B", "#"));
  CHECK_FALSE(ilike("axb", "A#_B", "#"));
  // The escape is read before letters fold, as PostgreSQL's like_escape
  // runs before ILIKE: escape A quotes, a is a literal that matches A.
  CHECK(ilike("a_b", "AA#_b", "A") == false);
  CHECK(ilike("a_b", "A_b", "A") == false);  // A quotes _: the literal _, then b; "a_b" is longer
  CHECK(ilike("_b", "A_b", "A"));
  CHECK(ilike("Aa", "aa", "A"));
  CHECK(ilike("a\\b", "A\\B", ""));  // '': no escape
  REQUIRE(run(f, ilike_row, {bytes("a"), bytes("a"), bytes("ab")}, kBoolRow) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_PATTERN);
  CHECK(std::string{bc_error_message(f.cx)} == "invalid escape string");
}

namespace {
void substr_p(bc_ctx* cx) {
  bc_emit_count(cx, bc_char_length(cx, bc_substr(cx, bc_param_bytes(cx, 0), 1, bc_param_i64(cx, 1))));
}
void random_p(bc_ctx* cx) { bc_emit_count(cx, bc_random(cx, bc_param_i64(cx, 0), bc_param_i64(cx, 1))); }
// A runtime call's data error with every line (param 0 nonzero) or none,
// then a second error that the first keeps from being recorded.
void data_error_p(bc_ctx* cx) {
  if (bc_param_i64(cx, 0) != 0) {
    bc_ctx_fail_for_testing(cx, BC_E_DATA, bytecask::sql::kInvalidTextRepresentation,
                            "invalid input syntax for type json", "Token \"x\" is invalid.", "a hint",
                            "JSON data, line 1: x");
  } else {
    bc_ctx_fail_for_testing(cx, BC_E_DATA, bytecask::sql::kInvalidTextRepresentation, "m", "", "", "");
  }
  bc_ctx_fail_for_testing(cx, BC_E_ARITH, bytecask::sql::kDivisionByZero, "second", "d", "h", "c");
  (void)bc_div(cx, 1, 0);
  bc_emit_count(cx, 1);
}
void not_data_p(bc_ctx* cx) {
  bc_ctx_fail_for_testing(cx, BC_E_LIMIT, bytecask::sql::kInvalidTextRepresentation, "m", "", "", "");
}
}  // namespace

TEST_CASE("plan API: BC_SQLSTATE packs PostgreSQL's MAKE_SQLSTATE, and unpacks only a SQLSTATE", "[sql][algebra]") {
  using bytecask::sql::unpack_sqlstate;
  // Six bits a character less '0', the first lowest: PostgreSQL's numbers.
  STATIC_CHECK(BC_SQLSTATE('2', '2', '0', '1', '2') == ((2u) | (2u << 6) | (0u << 12) | (1u << 18) | (2u << 24)));
  STATIC_CHECK(BC_SQLSTATE('2', '2', 'P', '0', '2') == bytecask::sql::kInvalidTextRepresentation.packed());
  STATIC_CHECK(BC_SQLSTATE('X', 'X', '0', '0', '0') == bytecask::sql::kInternalError.packed());
  STATIC_CHECK(BC_SQLSTATE('5', '4', '0', '0', '1') < (1u << 30));
  for (auto s : {bytecask::sql::kDivisionByZero, bytecask::sql::kSubstringError, bytecask::sql::kInvalidParameterValue,
                 bytecask::sql::kNumericValueOutOfRange, bytecask::sql::kInvalidTextRepresentation,
                 bytecask::sql::kCharacterNotInRepertoire, bytecask::sql::kInternalError}) {
    auto back = unpack_sqlstate(s.packed());
    REQUIRE(back.has_value());
    CHECK(std::string_view{back->data(), back->size()} == s.view());
  }
  CHECK_FALSE(unpack_sqlstate(0).has_value());              // no SQLSTATE: BC_E_ARITH's 22003
  CHECK_FALSE(unpack_sqlstate(1u << 30).has_value());       // past 30 bits
  CHECK_FALSE(unpack_sqlstate(0x3Fu).has_value());          // 'o': no SQLSTATE character
  CHECK_FALSE(unpack_sqlstate(BC_SQLSTATE('2', '2', '0', '0', ':')).has_value());
}

TEST_CASE("plan API: BC_E_ARITH and BC_E_DATA carry their SQLSTATE, DETAIL, HINT and CONTEXT", "[sql][algebra]") {
  Fixture f;
  auto empty_notes = [&] {
    CHECK(std::string{bc_error_note(f.cx)}.empty());
    CHECK(std::string{bc_error_hint(f.cx)}.empty());
    CHECK(std::string{bc_error_context(f.cx)}.empty());
  };
  // The three errors whose SQLSTATE the API once read from their message.
  arith_error(f, substr_p, {bytes("abc"), std::int64_t{-1}});
  CHECK(std::string{bc_error_message(f.cx)} == "negative substring length not allowed");
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '1', '1'));
  empty_notes();
  arith_error(f, random_p, {std::int64_t{5}, std::int64_t{1}});
  CHECK(std::string{bc_error_message(f.cx)} == "lower bound must be less than or equal to upper bound");
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '2', '3'));
  empty_notes();
  arith_error(f, div_p, {std::int64_t{1}, std::int64_t{0}});
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '1', '2'));
  empty_notes();
  CHECK(value(f, substr_p, {bytes("abc"), std::int64_t{2}}) == 2);
  CHECK(value(f, random_p, {std::int64_t{3}, std::int64_t{3}}) == 3);

  // An error with every line, and one with none.
  CHECK(run(f, data_error_p, {std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_DATA);
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', 'P', '0', '2'));
  CHECK(std::string{bc_error_message(f.cx)} == "invalid input syntax for type json");
  CHECK(std::string{bc_error_note(f.cx)} == "Token \"x\" is invalid.");
  CHECK(std::string{bc_error_hint(f.cx)} == "a hint");
  CHECK(std::string{bc_error_context(f.cx)} == "JSON data, line 1: x");
  CHECK(bc_ctx_affected(f.cx) == -1);
  CHECK(run(f, data_error_p, {std::int64_t{0}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_DATA);
  CHECK(std::string{bc_error_message(f.cx)} == "m");
  empty_notes();
  // A context's next statement starts with none of the last one's lines.
  CHECK(value(f, add_p, {std::int64_t{2}, std::int64_t{3}}) == 5);
  CHECK(bc_error(f.cx) == BC_OK);
  CHECK(bc_error_detail(f.cx) == 0);
  CHECK(std::string{bc_error_message(f.cx)}.empty());
  empty_notes();
  // The seam itself takes only the codes that carry a SQLSTATE.
  CHECK(run(f, not_data_p, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

TEST_CASE("plan API: the arithmetic helpers define what C leaves undefined", "[sql][algebra]") {
  Fixture f;
  CHECK(value(f, add_p, {std::int64_t{2}, std::int64_t{3}}) == 5);
  arith_error(f, add_p, {kMax, std::int64_t{1}});
  arith_error(f, add_p, {kMin, std::int64_t{-1}});
  CHECK(value(f, mul_p, {std::int64_t{-4}, std::int64_t{3}}) == -12);
  arith_error(f, mul_p, {kMax, std::int64_t{2}});
  arith_error(f, mul_p, {kMin, std::int64_t{-1}});
  CHECK(value(f, div_p, {std::int64_t{-7}, std::int64_t{2}}) == -3);  // truncates toward zero
  // The runtime tells a zero divisor (SQLSTATE 22012) from an overflow
  // (22003) by the SQLSTATE in the detail, not by the message.
  arith_error(f, div_p, {std::int64_t{1}, std::int64_t{0}});
  CHECK(std::string{bc_error_message(f.cx)} == "division by zero");
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '1', '2'));
  arith_error(f, div_p, {kMin, std::int64_t{-1}});
  CHECK(std::string{bc_error_message(f.cx)} == "integer out of range");
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '0', '3'));
  CHECK(value(f, div_p, {kMin, std::int64_t{1}}) == kMin);
  CHECK(value(f, mod_p, {std::int64_t{-7}, std::int64_t{2}}) == -1);  // the dividend's sign
  CHECK(value(f, mod_p, {std::int64_t{7}, std::int64_t{-2}}) == 1);
  CHECK(value(f, mod_p, {kMin, std::int64_t{-1}}) == 0);
  arith_error(f, mod_p, {std::int64_t{1}, std::int64_t{0}});
  CHECK(std::string{bc_error_message(f.cx)} == "division by zero");
  CHECK(bc_error_detail(f.cx) == BC_SQLSTATE('2', '2', '0', '1', '2'));
  CHECK(value(f, neg_p, {std::int64_t{5}}) == -5);
  arith_error(f, neg_p, {kMin});
  CHECK(value(f, trunc_p, {-2.7}) == -2);
  CHECK(value(f, trunc_p, {2.7}) == 2);
  CHECK(value(f, trunc_p, {-9223372036854775808.0}) == kMin);
  arith_error(f, trunc_p, {9223372036854775808.0});
  arith_error(f, trunc_p, {kNaN});
  arith_error(f, trunc_p, {kInf});
  CHECK(bits(bc_i64_to_f64(kMax)) == bits(9223372036854775808.0));
  CHECK(value(f, bytes_p, {bytes("ab"), bytes("ab")}) == 110);  // equal, a prefix, cmp 0
  CHECK(value(f, bytes_p, {bytes("ab"), bytes("abc")}) == 9);   // less, a prefix
  CHECK(value(f, bytes_p, {bytes("b"), bytes("abc")}) == 1);
  CHECK(value(f, bytes_p, {Bytes{}, bytes("abc")}) == 9);
}

namespace {
void count_pk_range(bc_ctx* cx) {
  bc_key lo = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, lo, bc_param_i64(cx, 0));
  bc_key hi = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, hi, bc_param_i64(cx, 1));
  bc_emit_count(cx, bc_count_range(cx, kTbl, bc_key_end(cx, lo), bc_key_end(cx, hi), 100));
}
void count_all(bc_ctx* cx) { bc_emit_count(cx, bc_count_range(cx, kTbl, bc_empty(cx), bc_empty(cx), bc_param_i64(cx, 0))); }
void del_pk_range(bc_ctx* cx) {
  bc_del_range(cx, kTbl, bc_key_params(cx, kTbl, 0, 1), bc_key_params(cx, kTbl, 1, 1));
}
void del_open_lo(bc_ctx* cx) { bc_del_range(cx, kTbl, bc_empty(cx), bc_key_params(cx, kTbl, 0, 1)); }
void del_open_hi(bc_ctx* cx) { bc_del_range(cx, kTbl, bc_key_params(cx, kTbl, 0, 1), bc_empty(cx)); }
// A bound of another object: the index's first key.
void del_foreign_bound(bc_ctx* cx) { bc_del_range(cx, kTbl, bc_empty(cx), bc_key_params(cx, kIdx, 0, 1)); }
// A write for the guard plans to commit: a row with only its id, param 1.
void insert_id(bc_ctx* cx) {
  bc_row rb = bc_row_begin(cx, kTbl);
  bc_row_set_param(cx, rb, kIdCol, 1);
  bc_insert(cx, kTbl, bc_row_end(cx, rb), 0);
}
void guard_empty_range(bc_ctx* cx) {
  bc_view k = bc_key_params(cx, kTbl, 0, 1);
  bc_guard_range(cx, kTbl, k, k);
  insert_id(cx);
}
void guard_present_p(bc_ctx* cx) {
  bc_guard_present(cx, bc_key_params(cx, kTbl, 0, 1));
  insert_id(cx);
}
void guard_unchanged_p(bc_ctx* cx) {
  bc_guard_unchanged(cx, bc_key_params(cx, kTbl, 0, 1));
  insert_id(cx);
}
void guard_whole_table(bc_ctx* cx) {
  bc_guard_range(cx, kTbl, bc_empty(cx), bc_empty(cx));
  insert_id(cx);
}

auto pk_of(std::int64_t id) -> Bytes {
  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kTbl);
  REQUIRE(bytecask::sql::key_put_i64(key, id, {PhysType::I64}));
  return key;
}

// Runs a plan, changes the engine underneath it, then commits: the guard's
// test.
auto commit_after(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, auto&& between) -> int {
  auto ps = params(std::move(p));
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  bc_ctx_begin(f.cx, &ps, {});
  bc_ctx_run(f.cx, plan, &ref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  between();
  return bc_ctx_commit(f.cx, false);
}
}  // namespace

TEST_CASE("plan API: count_range, del_range and the guards reach the engine", "[sql][algebra]") {
  Fixture f;
  for (std::int64_t i = 1; i <= 5; ++i) {
    REQUIRE(run(f, insert_t, {i, bytes("n"), i}) == BC_COMMITTED);
  }
  CHECK(value(f, count_all, {std::int64_t{100}}) == 5);
  CHECK(value(f, count_all, {std::int64_t{2}}) == 2);
  CHECK(value(f, count_pk_range, {std::int64_t{2}, std::int64_t{4}}) == 2);
  CHECK(value(f, count_pk_range, {std::int64_t{4}, std::int64_t{2}}) == 0);
  CHECK(run(f, count_all, {std::int64_t{-1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);

  // An empty or inverted range deletes nothing and commits.
  CHECK(run(f, del_pk_range, {std::int64_t{3}, std::int64_t{3}}) == BC_COMMITTED);
  CHECK(run(f, del_pk_range, {std::int64_t{4}, std::int64_t{2}}) == BC_COMMITTED);
  CHECK(value(f, count_all, {std::int64_t{100}}) == 5);
  // A bound of another object would reach past the table: refused, and
  // nothing is deleted, the catalog included.
  CHECK(run(f, del_foreign_bound, {bytes("n")}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(value(f, count_all, {std::int64_t{100}}) == 5);
  REQUIRE(f.cat().table({kPublicSchema, "t"}) != nullptr);

  // The rows go with their index entries.
  CHECK(run(f, del_pk_range, {std::int64_t{2}, std::int64_t{4}}) == BC_COMMITTED);
  CHECK(value(f, count_all, {std::int64_t{100}}) == 3);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, kIdx) == 3);
  Bytes out;
  CHECK_FALSE(f.db->get({}, pk_of(2), out));
  CHECK(f.db->get({}, pk_of(4), out));

  // Each plan guards key $1 and inserts row $2.
  CHECK(run(f, guard_present_p, {std::int64_t{1}, std::int64_t{101}}) == BC_COMMITTED);
  CHECK(run(f, guard_present_p, {std::int64_t{2}, std::int64_t{102}}) == BC_CONFLICT);

  CHECK(commit_after(f, guard_unchanged_p, {std::int64_t{1}, std::int64_t{103}}, [] {}) == BC_COMMITTED);
  CHECK(commit_after(f, guard_unchanged_p, {std::int64_t{1}, std::int64_t{104}},
                     [&] { f.db->put({}, pk_of(1), bytes("changed")); }) == BC_CONFLICT);
  CHECK(commit_after(f, guard_empty_range, {std::int64_t{3}, std::int64_t{105}},
                     [&] { f.db->put({}, pk_of(3), bytes("x")); }) ==
        BC_COMMITTED);  // an empty range guards nothing, and the engine is not asked to
  CHECK(commit_after(f, guard_whole_table, {std::int64_t{0}, std::int64_t{106}}, [] {}) == BC_COMMITTED);
  CHECK(commit_after(f, guard_whole_table, {std::int64_t{0}, std::int64_t{107}},
                     [&] { f.db->put({}, pk_of(9), bytes("new")); }) == BC_CONFLICT);
  bc_ctx_reset(f.cx);
}

TEST_CASE("plan API: bc_del_range's empty bounds are its table's start and end", "[sql][algebra]") {
  Fixture f;
  for (std::int64_t i = 1; i <= 5; ++i) {
    REQUIRE(run(f, insert_t, {i, bytes("n"), i}) == BC_COMMITTED);
  }
  CHECK(run(f, del_open_lo, {std::int64_t{3}}) == BC_COMMITTED);  // [start, 3)
  CHECK(value(f, count_all, {std::int64_t{100}}) == 3);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, kIdx) == 3);
  CHECK(run(f, del_open_hi, {std::int64_t{4}}) == BC_COMMITTED);  // [4, end)
  CHECK(value(f, count_all, {std::int64_t{100}}) == 1);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, kIdx) == 1);
  Bytes out;
  CHECK(f.db->get({}, pk_of(3), out));
  REQUIRE(f.cat().table({kPublicSchema, "t"}) != nullptr);  // the catalog sorts before the table
}

namespace {
// Each row's primary key, rebuilt from its columns, equals its scan key; a
// pinned view survives the cursor's step.
void row_key_matches_key(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  bool first = true;
  bc_view previous = bc_empty(cx);
  int64_t ok = 0;
  while (bc_scan_next(cx, c)) {
    bc_view row = bc_scan_row(cx, c);
    if (bc_bytes_eq(cx, bc_row_key(cx, kTbl, row), bc_scan_key(cx, c))) {
      ok = bc_add(cx, ok, 1);
    }
    if (!first) {
      ok = bc_add(cx, ok, bc_col_i64(cx, previous, kIdCol));  // pinned: still readable
    }
    previous = bc_pin(cx, row);
    first = false;
  }
  bc_emit_count(cx, ok);
}
void row_key_wrong_table(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) bc_row_key(cx, kIdx, bc_scan_row(cx, c));
}
void row_begin_index(bc_ctx* cx) { (void)bc_row_begin(cx, kIdx); }
void emit_without_types(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_i64(cx, 1);
  bc_emit_end(cx);
}
void emit_wrong_type(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_bytes(cx, bc_empty(cx));
  bc_emit_end(cx);
}
void emit_too_few(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_end(cx);
}
void emit_begun_twice(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_begin(cx);
}
void emit_not_ended(bc_ctx* cx) {
  bc_emit_begin(cx);
  bc_emit_i64(cx, 1);
}
void key_too_long(bc_ctx* cx) {
  bc_key ib = bc_key_begin(cx, kIdx);
  bc_key_bytes(cx, ib, bc_param_bytes(cx, 0));
  bc_key_end(cx, ib);
}
void set_wrong_type(bc_ctx* cx) {
  bc_row rb = bc_row_begin(cx, kTbl);
  bc_row_set_f64(cx, rb, kIdCol, 1.0);
}
}  // namespace

TEST_CASE("plan API: bc_row_key rebuilds the scan key and bc_pin outlives the step", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  CHECK(value(f, row_key_matches_key, {}) == 3 + 1 + 2);  // three matches, then ids 1 and 2 read after the step
  // An index is not a table: naming one where a table goes is a plan bug,
  // BC_E_HANDLE, as for any object named wrongly.
  CHECK(run(f, row_key_wrong_table, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, row_begin_index, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

namespace {
// One row with no columns per row of t: SELECT FROM t.
void emit_empty_rows(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_emit_begin(cx);
    bc_emit_end(cx);
  }
}

// Like run, but the ref lists no table written: a SELECT's.
auto run_read_only(Fixture& f, bc_plan_fn plan) -> int {
  auto ps = params({});
  SchemaRef sr{all_objects(f.cat()), {}, all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  return bc_execute(f.cx, plan, &ref, &ps, {}, false, 0);
}

void emit_begin_outside_a_run(bc_ctx* cx) { bc_emit_begin(cx); }
}  // namespace

TEST_CASE("plan API: a read-only ref that declares no result types allows rows of no columns", "[sql][algebra]") {
  Fixture f;
  CHECK(run_read_only(f, emit_empty_rows) == BC_COMMITTED);
  CHECK(f.results({}).empty());
  seed_t(f);
  CHECK(run_read_only(f, emit_empty_rows) == BC_COMMITTED);
  CHECK(f.results({}) == std::vector<std::vector<bc_value>>(3));
  // The empty layout still has no column to emit against.
  CHECK(run_read_only(f, emit_without_types) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
}

TEST_CASE("plan API: a write plan returns no rows, and bc_emit_begin needs a running plan", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  // The ref lists tables written and no result types: an INSERT, UPDATE or DELETE.
  CHECK(run(f, emit_empty_rows, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
  // Outside bc_ctx_run no ref is set.
  auto ps = params({});
  bc_ctx_begin(f.cx, &ps, {});
  emit_begin_outside_a_run(f.cx);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  bc_ctx_reset(f.cx);
}

TEST_CASE("plan API: result rows follow the schema ref's types; limits and types are checked", "[sql][algebra]") {
  Fixture f;
  auto ps = params({});
  // A plan runs against a reference: none at all is a plan bug.
  bc_ctx_begin(f.cx, &ps, {});
  bc_ctx_run(f.cx, emit_without_types, nullptr);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  bc_ctx_reset(f.cx);
  // One that lists tables written and no result types: a write plan returns no rows.
  CHECK(run(f, emit_without_types, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
  // Every result-row misuse is the plan's: BC_L_PLAN, not a row error.
  for (auto* plan : {emit_wrong_type, emit_too_few, emit_begun_twice, emit_not_ended}) {
    CHECK(run(f, plan, {}, kI64Row) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_LAYOUT);
    CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
  }
  CHECK(run(f, key_too_long, {Bytes(70000, std::byte{'k'})}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LIMIT);
  CHECK(run(f, key_too_long, {Bytes(1000, std::byte{'k'})}) == BC_COMMITTED);
  CHECK(run(f, set_wrong_type, {}) == BC_FAILED);  // naming a column wrongly is a plan bug
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  const std::uint8_t bad_code[] = {9};
  bc_schema_ref ref{f.cat().version(), nullptr, 0, nullptr, 0, nullptr, 0, bad_code, 1};
  CHECK(bc_execute(f.cx, emit_without_types, &ref, &ps, {}, false, 0) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
}

namespace {
// Reads row $1's qty: NULL or the value, as the generated plans do.
void read_qty(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  bc_view row = bc_get(cx, bc_key_end(cx, kb), &found);
  if (!found) {
    return;
  }
  if (bc_col_null(cx, row, kQtyCol)) {
    bc_emit_count(cx, -2);
  } else {
    bc_emit_count(cx, bc_col_i64(cx, row, kIdCol));
  }
}
void slot_of_row(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  bc_view row = bc_get(cx, bc_key_end(cx, kb), &found);
  bc_col_bytes(cx, row, kNameCol);
}
void null_of_empty(bc_ctx* cx) { bc_col_null(cx, bc_empty(cx), kQtyCol); }
}  // namespace

TEST_CASE("plan API: a stored row that does not parse is BC_E_CORRUPT, never NULL", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kTbl);
  REQUIRE(bytecask::sql::key_put_i64(key, 1, {PhysType::I64}));
  Bytes good;
  REQUIRE(f.db->get({}, key, good));

  CHECK(value(f, read_qty, {std::int64_t{1}}) == 1);
  // A byte past the row's variable data: its last var_end is not its end.
  auto bad = good;
  bad.push_back(std::byte{0});
  f.db->put({}, key, bad);
  expect_corrupt(f, read_qty);
  expect_corrupt(f, slot_of_row);
  // A header that parses with a var_end entry past the row.
  auto bad_var = good;
  auto var_table = var_table_of(good);
  bad_var[var_table] = std::byte{0xFF};
  bad_var[var_table + 1] = std::byte{0xFF};
  f.db->put({}, key, bad_var);
  expect_corrupt(f, slot_of_row);
  // The empty view is no row: a plan bug.
  CHECK(run(f, null_of_empty, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

namespace {
void row_key_of_get(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  bc_view row = bc_get(cx, bc_key_end(cx, kb), &found);
  bc_row_key(cx, kTbl, row);
}
void row_from_get(bc_ctx* cx) {
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  bc_view row = bc_get(cx, bc_key_end(cx, kb), &found);
  bc_row_from(cx, kTbl, row);
}
// One read, then per scan step one unit and two counts of two units: the
// total moves 1, 6, 11, ... and first lands on a multiple of 64 at 256.
void step_by_five(bc_ctx* cx) {
  bool found = false;
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, 1);
  bc_get(cx, bc_key_end(cx, kb), &found);
  bc_cursor c = bc_scan_open(cx, kTbl, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  while (bc_scan_next(cx, c)) {
    bc_count_range(cx, kTbl, bc_empty(cx), bc_empty(cx), 1);
    bc_count_range(cx, kTbl, bc_empty(cx), bc_empty(cx), 1);
  }
}
}  // namespace

TEST_CASE("plan API: bc_row_key and bc_row_from report a damaged row as BC_E_CORRUPT", "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kTbl);
  REQUIRE(bytecask::sql::key_put_i64(key, 1, {PhysType::I64}));
  Bytes good;
  REQUIRE(f.db->get({}, key, good));
  auto bad = good;
  bad.push_back(std::byte{0});  // its last var_end is no longer its end
  f.db->put({}, key, bad);
  expect_corrupt(f, row_key_of_get);
  expect_corrupt(f, row_from_get);
  // A header that parses with a var_end past the row: row_from's full check.
  auto bad_var = good;
  auto var_table = var_table_of(good);
  bad_var[var_table] = std::byte{0xFF};
  bad_var[var_table + 1] = std::byte{0xFF};
  f.db->put({}, key, bad_var);
  expect_corrupt(f, row_from_get);
}

namespace {
// Columns ADD COLUMN gives t after seed_t's rows: x BIGINT and y TEXT.
constexpr std::uint32_t kXAdded = 3, kYAdded = 4;
auto get_t(bc_ctx* cx) -> bc_view {
  bc_key kb = bc_key_begin(cx, kTbl);
  bc_key_i64(cx, kb, bc_param_i64(cx, 0));
  bool found = false;
  return bc_get(cx, bc_key_end(cx, kb), &found);
}
void x_null(bc_ctx* cx) { bc_emit_count(cx, bc_col_null(cx, get_t(cx), kXAdded) ? 1 : 0); }
void x_value(bc_ctx* cx) { bc_emit_count(cx, bc_col_i64(cx, get_t(cx), kXAdded)); }
void y_bytes(bc_ctx* cx) { bc_col_bytes(cx, get_t(cx), kYAdded); }
void name_null(bc_ctx* cx) { bc_emit_count(cx, bc_col_null(cx, get_t(cx), kNameCol) ? 1 : 0); }
void emit_x(bc_ctx* cx) {
  bc_view row = get_t(cx);
  bc_emit_begin(cx);
  bc_emit_col(cx, row, kXAdded);
  bc_emit_end(cx);
}
void emit_name(bc_ctx* cx) {
  bc_view row = get_t(cx);
  bc_emit_begin(cx);
  bc_emit_col(cx, row, kNameCol);
  bc_emit_end(cx);
}
}  // namespace

TEST_CASE("plan API: a present column the row does not hold is BC_E_CORRUPT, never 0, empty or NULL",
          "[sql][algebra]") {
  Fixture f;
  seed_t(f);
  f.ddl(bytecask::sql::AddColumnDdl{{kPublicSchema, "t"}, {"x", {bytecask::sql::SqlKind::BigInt}, true, {}}});
  f.ddl(bytecask::sql::AddColumnDdl{{kPublicSchema, "t"}, {"y", {bytecask::sql::SqlKind::Text}, true, {}}});
  REQUIRE(f.cat().table(kTbl)->column("x")->id == kXAdded);
  REQUIRE(f.cat().table(kTbl)->column("y")->id == kYAdded);
  // Row 1 predates x and y: both read as NULL.
  CHECK(value(f, x_null, {std::int64_t{1}}) == 1);
  CHECK(value(f, x_value, {std::int64_t{1}}) == 0);
  CHECK(run(f, emit_x, {std::int64_t{1}}, kI64Row) == BC_COMMITTED);
  CHECK(f.results(kI64Row) == std::vector<std::vector<bc_value>>{{kNull}});

  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kTbl);
  REQUIRE(bytecask::sql::key_put_i64(key, 1, {PhysType::I64}));
  Bytes good;
  REQUIRE(f.db->get({}, key, good));
  // x's present bit set: the row predates x, so it lies past the fixed region.
  auto bad = good;
  bad[bytecask::sql::kRowHeaderBytes + kXAdded / 8] |= std::byte{1} << (kXAdded % 8);
  f.db->put({}, key, bad);
  expect_corrupt(f, x_null);
  expect_corrupt(f, x_value);
  expect_corrupt(f, emit_x, kI64Row);
  expect_corrupt(f, row_from_get);
  // y's present bit set: its slot is past the row's var_end table.
  bad = good;
  bad[bytecask::sql::kRowHeaderBytes + kYAdded / 8] |= std::byte{1} << (kYAdded % 8);
  f.db->put({}, key, bad);
  expect_corrupt(f, y_bytes);
  // A present variable column whose var_end runs past the row.
  bad = good;
  auto var_table = var_table_of(good);
  bad[var_table] = std::byte{0xFF};
  bad[var_table + 1] = std::byte{0xFF};
  f.db->put({}, key, bad);
  expect_corrupt(f, name_null);
  expect_corrupt(f, emit_name, std::array{PhysType::Bytes});
  expect_corrupt(f, slot_of_row);
}

namespace {
// A table of two variable columns, so the second's slot has a begin: its
// ids, set by the test that creates it.
std::uint32_t g_two = 0, g_two_b = 0;
auto get_two(bc_ctx* cx) -> bc_view {
  bool found = false;
  return bc_get(cx, bc_key_params(cx, g_two, 0, 1), &found);
}
void two_b_null(bc_ctx* cx) { bc_emit_count(cx, bc_col_null(cx, get_two(cx), g_two_b) ? 1 : 0); }
void two_b_bytes(bc_ctx* cx) { bc_col_bytes(cx, get_two(cx), g_two_b); }
}  // namespace

TEST_CASE("plan API: a variable column whose var_end entries are out of order is BC_E_CORRUPT", "[sql][algebra]") {
  Fixture f;
  f.ddl(bytecask::sql::CreateTableDdl{
      {kPublicSchema, "two"}, {Fixture::col("k", PhysType::I64, false), Fixture::col("a", PhysType::Bytes, true),
              Fixture::col("b", PhysType::Bytes, true)},
      {"k"}});
  auto cat = f.live->current();  // held: two points into it
  const auto& two = *cat->table({kPublicSchema, "two"});
  g_two = two.id;
  g_two_b = two.column("b")->id;
  bytecask::sql::RowWriter w{two.layout};
  REQUIRE(w.set_i64(two.column("k")->id, 1));
  REQUIRE(w.set_bytes(two.column("a")->id, bytes("aaaa")));
  REQUIRE(w.set_bytes(g_two_b, bytes("bb")));
  Bytes row, key;
  REQUIRE(w.finish(row));
  REQUIRE(bytecask::sql::encode_pk_from_row(two, row, key));
  f.db->put({}, key, row);
  CHECK(value(f, two_b_null, {std::int64_t{1}}) == 0);

  // a's end (2-byte entries: 6 bytes of variable data) above b's, which
  // still ends the row: b's begin is past its end.
  REQUIRE(two.layout.find(g_two_b)->pos == 1);
  auto var_table = var_table_of(row);
  REQUIRE(std::to_integer<int>(row[var_table + 2]) == 6);
  row[var_table] = std::byte{7};
  row[var_table + 1] = std::byte{0};
  f.db->put({}, key, row);
  expect_corrupt(f, two_b_null);
  expect_corrupt(f, two_b_bytes);
}

namespace {
// An INTEGER-keyed table, its 4-byte key part: its id, set by the test that
// creates it.
std::uint32_t g_narrow = 0;
void narrow_fits(bc_ctx* cx) {
  bc_key k = bc_key_begin(cx, g_narrow);
  bc_key_i64(cx, k, bc_param_i64(cx, 0));
  bc_emit_count(cx, bc_key_fits(cx, k) ? 1 : 0);
}
void narrow_end(bc_ctx* cx) {
  bc_key k = bc_key_begin(cx, g_narrow);
  bc_key_i64(cx, k, bc_param_i64(cx, 0));
  bool found = false;
  bc_get(cx, bc_key_end(cx, k), &found);
  bc_emit_count(cx, found ? 1 : 0);
}
void narrow_params(bc_ctx* cx) {
  bool found = false;
  bc_get(cx, bc_key_params(cx, g_narrow, 0, 1), &found);
  bc_emit_count(cx, found ? 1 : 0);
}
}  // namespace

TEST_CASE("plan API: an integer past its key part's width is no key: bc_key_fits is false, the key is refused, never truncated",
          "[sql][algebra]") {
  Fixture f;
  f.ddl(bytecask::sql::CreateTableDdl{
      {kPublicSchema, "narrow"}, {bytecask::sql::ColumnSpec{"k", {bytecask::sql::SqlKind::Integer}, false, {}}}, {"k"}});
  auto cat = f.live->current();
  g_narrow = cat->table({kPublicSchema, "narrow"})->id;
  // 2^32 + 5 would be 5 cut to 4 bytes: a row keyed 5 must not be found.
  bytecask::sql::RowWriter w{cat->table({kPublicSchema, "narrow"})->layout};
  REQUIRE(w.set_i64(cat->table({kPublicSchema, "narrow"})->column("k")->id, 5));
  Bytes row, key;
  REQUIRE(w.finish(row));
  REQUIRE(bytecask::sql::encode_pk_from_row(*cat->table({kPublicSchema, "narrow"}), row, key));
  CHECK(key.size() == bytecask::sql::kKeyPrefixBytes + 4);
  f.db->put({}, key, row);
  const auto past = (std::int64_t{1} << 32) + 5;

  CHECK(value(f, narrow_fits, {std::int64_t{5}}) == 1);
  CHECK(value(f, narrow_fits, {past}) == 0);
  CHECK(value(f, narrow_fits, {std::int64_t{INT32_MIN} - 1}) == 0);
  CHECK(value(f, narrow_end, {std::int64_t{5}}) == 1);
  // Built anyway, the key is refused at its end.
  CHECK(run(f, narrow_end, {past}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LIMIT);
  // A parameter past the part is no key either, the same BC_E_LIMIT.
  CHECK(value(f, narrow_params, {std::int64_t{5}}) == 1);
  CHECK(run(f, narrow_params, {past}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LIMIT);
}

TEST_CASE("plan API: a charge of several units does not step over the deadline check", "[sql][algebra]") {
  Fixture f;
  for (std::int64_t i = 1; i <= 30; ++i) REQUIRE(run(f, insert_t, {i, bytes("n"), i}) == BC_COMMITTED);
  auto ps = params({});
  // No read budget, and a deadline long past: the first check must fail.
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  CHECK(bc_execute(f.cx, step_by_five, &ref, &ps, {.max_reads = 0, .max_bytes = 0, .deadline_ns = 1}, false, 0) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_BUDGET);
  CHECK(std::string{bc_error_message(f.cx)}.find("statement timeout") != std::string::npos);
}

TEST_CASE("plan API: a second commit and a too-wide result are plan errors, not UB or corruption", "[sql][algebra]") {
  Fixture f;
  auto ps = params({std::int64_t{1}, bytes("a"), std::int64_t{5}});
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto tref = sr.get();
  bc_ctx_begin(f.cx, &ps, {});
  bc_ctx_run(f.cx, insert_t, &tref);
  CHECK(bc_ctx_commit(f.cx, false) == BC_COMMITTED);
  CHECK(bc_ctx_commit(f.cx, false) == BC_COMMITTED);  // nothing left to submit
  bc_ctx_reset(f.cx);
  auto ps2 = params({std::int64_t{2}, bytes("b"), std::int64_t{6}});
  bc_ctx_begin(f.cx, &ps2, {});
  bc_ctx_run(f.cx, insert_t, &tref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  bc_ctx_reset(f.cx);  // drops the snapshot and the write plan
  CHECK(bc_ctx_commit(f.cx, false) == BC_COMMITTED);  // reset dropped the effects too

  std::vector<std::uint8_t> wide(9000, BC_T_I64);
  bc_schema_ref ref{f.cat().version(), nullptr, 0, nullptr, 0, nullptr, 0, wide.data(),
                    static_cast<std::uint32_t>(wide.size())};
  auto none = params({});
  CHECK(bc_execute(f.cx, scan_all_forward, &ref, &none, {}, false, 0) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
}

TEST_CASE("plan API: a commit refused because the engine is a follower is BC_E_DEGRADED, not corruption", "[sql][algebra]") {
  Fixture f;
  f.db->set_mode(bytecask::Mode::Follower);
  CHECK(run(f, insert_t, {std::int64_t{1}, bytes("a"), std::int64_t{5}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_DEGRADED);
  f.db->set_mode(bytecask::Mode::Leader);
  CHECK(run(f, insert_t, {std::int64_t{1}, bytes("a"), std::int64_t{5}}) == BC_COMMITTED);
}

namespace {
// How many columns of t's and m's NULL rows are null, as a count.
void null_rows(bc_ctx* cx) {
  bc_view t = bc_null_row(cx, kTbl);
  bc_view m = bc_null_row(cx, kM);
  int64_t n = 0;
  for (uint32_t c : {kIdCol, kNameCol, kQtyCol}) n += bc_col_null(cx, t, c) ? 1 : 0;
  for (uint32_t c : {kKCol, kXCol, kBCol}) n += bc_col_null(cx, m, c) ? 1 : 0;
  bc_emit_count(cx, n);
}
}  // namespace

TEST_CASE("plan API: bc_null_row is a row of its table with every column NULL, a key column too", "[sql][algebra]") {
  Fixture f;
  create_m(f);
  CHECK(value(f, null_rows, {}) == 6);
}

namespace {
// A subquery of kind $1 over the values $2 (a list of up to three BIGINTs,
// NULL ending it early: $2, $3, $4) and the NULL rows $5 says, then each
// parameter it set, $6 on, as a row: VALUE and EXISTS one, BOUNDS four,
// SET two, then for SET whether it holds 3 and 9.
void sub_of_i64(bc_ctx* cx) {
  auto kind = static_cast<int32_t>(bc_param_i64(cx, 0));
  bc_sub_begin(cx, 7, kind, BC_T_I64, 5);
  for (uint32_t i = 1; i <= 3 && !bc_param_null(cx, i); ++i) {
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_param_i64(cx, i));
    bc_emit_end(cx);
  }
  for (int64_t n = bc_param_i64(cx, 4); n > 0; --n) {
    bc_emit_begin(cx);
    bc_emit_null(cx);
    bc_emit_end(cx);
  }
  bc_sub_end(cx);
  uint32_t set = kind == BC_SUB_BOUNDS ? 4 : kind == BC_SUB_SET ? 2 : 1;
  bc_emit_begin(cx);
  for (uint32_t i = 5; i < 9; ++i) {
    if (i >= 5 + set || bc_param_null(cx, i)) {
      bc_emit_null(cx);
    } else if (kind == BC_SUB_EXISTS || (kind == BC_SUB_BOUNDS && i >= 7) || kind == BC_SUB_SET) {
      bc_emit_i64(cx, bc_param_bool(cx, i) ? 1 : 0);
    } else {
      bc_emit_i64(cx, bc_param_i64(cx, i));
    }
  }
  if (kind == BC_SUB_SET) {
    bc_emit_i64(cx, bc_sub_has_i64(cx, 7, 3) ? 1 : 0);
    bc_emit_i64(cx, bc_sub_has_i64(cx, 7, 9) ? 1 : 0);
  } else {
    bc_emit_null(cx);
    bc_emit_null(cx);
  }
  bc_emit_end(cx);
}
constexpr std::array<PhysType, 6> kSubRow{PhysType::I64, PhysType::I64, PhysType::I64,
                                          PhysType::I64, PhysType::I64, PhysType::I64};

// A BC_SUB_SET of DOUBLEs 0.0 and NaN, then whether it holds -0.0, NaN and 1.
void sub_of_f64(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_SET, BC_T_F64, 0);
  for (double d : {0.0, std::numeric_limits<double>::quiet_NaN()}) {
    bc_emit_begin(cx);
    bc_emit_f64(cx, d);
    bc_emit_end(cx);
  }
  bc_sub_end(cx);
  bc_emit_begin(cx);
  bc_emit_i64(cx, bc_sub_has_f64(cx, 0, -0.0) ? 1 : 0);
  bc_emit_i64(cx, bc_sub_has_f64(cx, 0, -std::numeric_limits<double>::quiet_NaN()) ? 1 : 0);
  bc_emit_i64(cx, bc_sub_has_f64(cx, 0, 1.0) ? 1 : 0);
  bc_emit_null(cx);
  bc_emit_null(cx);
  bc_emit_null(cx);
  bc_emit_end(cx);
}

void sub_nested(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_I64, 0);
  bc_sub_begin(cx, 1, BC_SUB_VALUE, BC_T_I64, 0);
}

void sub_wrong_type(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_I64, 0);
  bc_emit_begin(cx);
  bc_emit_bool(cx, true);
}
}  // namespace

TEST_CASE("plan API: a subquery's rows fold into the parameters and the set its kind names", "[sql][algebra]") {
  Fixture f;
  const bc_value n = kNull;
  auto sub = [&](std::int32_t kind, std::vector<bc_value> values, std::int64_t nulls) -> std::vector<bc_value> {
    values.resize(3, kNull);
    std::vector<bc_value> p{std::int64_t{kind}};
    p.insert(p.end(), values.begin(), values.end());
    p.push_back(nulls);
    for (int i = 0; i < 4; ++i) p.push_back(kNull);
    INFO("kind " << kind);
    auto st = run(f, sub_of_i64, p, kSubRow);
    INFO(bc_error_message(f.cx));
    REQUIRE(st == BC_COMMITTED);
    auto rows = f.results(kSubRow);
    REQUIRE(rows.size() == 1);
    return rows[0];
  };
  using V = std::vector<bc_value>;
  auto i = [](std::int64_t v) -> bc_value { return v; };
  // VALUE: its row's value, NULL for none or a NULL row.
  CHECK(sub(BC_SUB_VALUE, {}, 0) == V{n, n, n, n, n, n});
  CHECK(sub(BC_SUB_VALUE, {i(5)}, 0) == V{i(5), n, n, n, n, n});
  CHECK(sub(BC_SUB_VALUE, {}, 1) == V{n, n, n, n, n, n});
  // EXISTS: whether it emitted a row, a NULL one too.
  CHECK(sub(BC_SUB_EXISTS, {}, 0) == V{i(0), n, n, n, n, n});
  CHECK(sub(BC_SUB_EXISTS, {}, 1) == V{i(1), n, n, n, n, n});
  // BOUNDS: largest, smallest, NULL if a row was NULL else FALSE, any row.
  CHECK(sub(BC_SUB_BOUNDS, {i(3), i(-2), i(7)}, 0) == V{i(7), i(-2), i(0), i(1), n, n});
  CHECK(sub(BC_SUB_BOUNDS, {i(3)}, 2) == V{i(3), i(3), n, i(1), n, n});
  CHECK(sub(BC_SUB_BOUNDS, {}, 1) == V{n, n, n, i(1), n, n});
  CHECK(sub(BC_SUB_BOUNDS, {}, 0) == V{n, n, i(0), i(0), n, n});
  // SET: its values, and the two flags.
  CHECK(sub(BC_SUB_SET, {i(3), i(4), i(3)}, 0) == V{i(0), i(1), n, n, i(1), i(0)});
  CHECK(sub(BC_SUB_SET, {}, 1) == V{n, i(1), n, n, i(0), i(0)});

  // A second row of a VALUE subquery: 21000's error.
  std::vector<bc_value> two{std::int64_t{BC_SUB_VALUE}, std::int64_t{1}, std::int64_t{2}, kNull, std::int64_t{0}};
  for (int k = 0; k < 4; ++k) two.push_back(kNull);
  CHECK(run(f, sub_of_i64, two, kSubRow) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CARDINALITY);

  // A DOUBLE set compares as PostgreSQL's =: -0.0 is 0.0, NaN is NaN.
  REQUIRE(run(f, sub_of_f64, {kNull, kNull}, kSubRow) == BC_COMMITTED);
  CHECK(f.results(kSubRow)[0] == V{i(1), i(1), i(0), n, n, n});

  // A plan bug is BC_E_HANDLE or BC_E_LAYOUT, never a result.
  CHECK(run(f, sub_nested, {kNull, kNull}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, sub_wrong_type, {kNull}, kSubRow) == BC_FAILED);
  CHECK(bc_error(f.cx) != BC_OK);
}

namespace {
// A subquery run three times, its argument $2 set to 1, 2 and 3 before each
// run, its value $3 that times $1; then a BC_SUB_SET run with 3 and again
// with 4. The count: the three values in base 100, then whether the set
// holds 3 and 4.
void sub_rerun(bc_ctx* cx) {
  int64_t out = 0;
  for (int64_t k = 1; k <= 3; ++k) {
    bc_sub_arg_i64(cx, 1, k);
    bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_I64, 2);
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_param_i64(cx, 1) * bc_param_i64(cx, 0));
    bc_emit_end(cx);
    bc_sub_end(cx);
    out = out * 100 + bc_param_i64(cx, 2);
  }
  for (int64_t k = 3; k <= 4; ++k) {
    bc_sub_arg_i64(cx, 1, k);
    bc_sub_begin(cx, 1, BC_SUB_SET, BC_T_I64, 3);
    bc_emit_begin(cx);
    bc_emit_i64(cx, bc_param_i64(cx, 1));
    bc_emit_end(cx);
    bc_sub_end(cx);
  }
  out = out * 100 + (bc_sub_has_i64(cx, 1, 3) ? 10 : 0) + (bc_sub_has_i64(cx, 1, 4) ? 1 : 0);
  bc_emit_count(cx, out);
}

std::vector<std::uint64_t> held_after_sub;  // NOLINT: the plans are captureless
bc_sorter sub_sorter{};                      // NOLINT: likewise

// For each of five entries of an outer sorter, a BC_SUB_SET subquery whose
// argument $1 is the entry's number, which opens a sorter, a hash table and
// an aggregate and fills each with ten entries of the bytes $5, then emits
// ten values from the argument on. What the context holds after each run.
void sub_releases(bc_ctx* cx) {
  bc_sorter outer = bc_sorter_open(cx, 0);
  for (int i = 0; i < 5; ++i) bc_sorter_add(cx, outer, bc_param_bytes(cx, 4), bc_param_bytes(cx, 4));
  int64_t k = 0;
  bc_view payload{};
  while (bc_sorter_next(cx, outer, &payload)) {
    bc_sub_arg_i64(cx, 0, k++);
    bc_sub_begin(cx, 0, BC_SUB_SET, BC_T_I64, 1);
    bc_sorter s = bc_sorter_open(cx, 0);
    bc_hash h = bc_hash_open(cx);
    bc_agg a = bc_agg_open(cx, 1);
    for (int64_t j = 0; j < 10; ++j) {
      bc_sorter_add(cx, s, bc_param_bytes(cx, 4), payload);
      bc_hash_put(cx, h, bc_param_bytes(cx, 4), payload);
      bc_agg_count(cx, bc_agg_group(cx, a, payload), 0);
      bc_emit_begin(cx);
      bc_emit_i64(cx, bc_param_i64(cx, 0) + j);
      bc_emit_end(cx);
    }
    sub_sorter = s;
    bc_sub_end(cx);
    held_after_sub.push_back(bc_ctx_held_for_testing(cx));
  }
  bc_emit_count(cx, bc_sub_has_i64(cx, 0, 4) && bc_sub_has_i64(cx, 0, 13) && !bc_sub_has_i64(cx, 0, 3) ? 1 : 0);
}

// The sorter a subquery opened, read after it ended.
void sub_sorter_after_end(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_EXISTS, BC_T_BOOL, 0);
  sub_sorter = bc_sorter_open(cx, 0);
  bc_sub_end(cx);
  bc_emit_count(cx, bc_sorter_count(cx, sub_sorter));
}

// The views of parameters set by bc_sub_arg_bytes and by a subquery, by
// mode $3: 0 reads only live ones; 1 reads an argument's view after the
// argument is set again; 2 reads a subquery's value's view after it runs
// again. The count: 1 if the live views read the bytes $1.
void sub_arg_views(bc_ctx* cx) {
  auto mode = bc_param_i64(cx, 2);
  bc_sub_arg_bytes(cx, 1, bc_param_bytes(cx, 0));
  bc_view v = bc_param_bytes(cx, 1);
  bc_sub_arg_bytes(cx, 1, v);  // from a view of itself: copied first
  bc_view w = bc_param_bytes(cx, 1);
  bool same = bc_bytes_eq(cx, w, bc_param_bytes(cx, 0));
  if (mode == 1) same = bc_bytes_eq(cx, v, w);
  for (int run = 0; run < 2; ++run) {
    bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_BYTES, 3);
    bc_emit_begin(cx);
    bc_emit_bytes(cx, bc_param_bytes(cx, 0));
    bc_emit_end(cx);
    bc_sub_end(cx);
    if (run == 0) v = bc_param_bytes(cx, 3);
  }
  same = same && bc_bytes_eq(cx, bc_param_bytes(cx, 3), bc_param_bytes(cx, 0));
  if (mode == 2) same = bc_bytes_eq(cx, v, w);
  bc_emit_count(cx, same ? 1 : 0);
}

// What the context holds as the bytes $1 are set as argument $2, set again,
// then set to NULL.
void sub_arg_held(bc_ctx* cx) {
  bc_view v = bc_param_bytes(cx, 0);
  held_after_sub.push_back(bc_ctx_held_for_testing(cx));
  bc_sub_arg_bytes(cx, 1, v);
  held_after_sub.push_back(bc_ctx_held_for_testing(cx));
  bc_sub_arg_bytes(cx, 1, v);
  held_after_sub.push_back(bc_ctx_held_for_testing(cx));
  bc_sub_arg_null(cx, 1);
  held_after_sub.push_back(bc_ctx_held_for_testing(cx));
}

// A subquery whose value parameter $1 the caller gave.
void sub_out_given(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_I64, 0);
  bc_emit_begin(cx);
  bc_emit_i64(cx, 1);
  bc_emit_end(cx);
  bc_sub_end(cx);
  bc_emit_count(cx, bc_param_i64(cx, 0));
}

// bc_sub_arg_i64 on parameter $1, which the caller gave, or past the last.
void sub_arg_given(bc_ctx* cx) { bc_sub_arg_i64(cx, 0, 1); }
void sub_arg_past(bc_ctx* cx) { bc_sub_arg_null(cx, 1); }

// A subquery begun on an outer sorter's entry that moves that sorter on.
void sub_moves_outer(bc_ctx* cx) {
  bc_sorter outer = bc_sorter_open(cx, 0);
  bc_sorter_add(cx, outer, bc_param_bytes(cx, 0), bc_param_bytes(cx, 0));
  bc_sorter_add(cx, outer, bc_param_bytes(cx, 0), bc_param_bytes(cx, 0));
  bc_view p{};
  (void)bc_sorter_next(cx, outer, &p);
  bc_sub_begin(cx, 0, BC_SUB_EXISTS, BC_T_BOOL, 1);
  (void)bc_sorter_next(cx, outer, &p);
  bc_sub_end(cx);
}
}  // namespace

TEST_CASE("plan API: a subquery runs again with new arguments, its set and parameters replaced", "[sql][algebra]") {
  Fixture f;
  CHECK(value(f, sub_rerun, {std::int64_t{5}, kNull, kNull, kNull, kNull}) == 510'15'01);
}

TEST_CASE("plan API: bc_sub_end releases what the subquery made, so a run per outer row holds one run's worth",
          "[sql][algebra]") {
  Fixture f;
  held_after_sub.clear();
  CHECK(value(f, sub_releases, {kNull, kNull, kNull, kNull, bc_value{Bytes(100, std::byte{'x'})}}) == 1);
  REQUIRE(held_after_sub.size() == 5);
  for (auto h : held_after_sub) CHECK(h == held_after_sub[0]);
  // What it opened is gone with it: its handles are stale.
  CHECK(run(f, sub_sorter_after_end, {kNull}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // A loop outside it that moves inside it is a plan bug.
  CHECK(run(f, sub_moves_outer, {bc_value{Bytes(3, std::byte{'a'})}, kNull}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

TEST_CASE("plan API: bc_sub_arg_* sets only a parameter the caller passed as NULL, and its old views go stale",
          "[sql][algebra]") {
  Fixture f;
  const bc_value abc = Bytes{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  CHECK(value(f, sub_arg_views, {abc, kNull, std::int64_t{0}, kNull}) == 1);
  for (std::int64_t mode : {1, 2}) {
    INFO("mode " << mode);
    CHECK(run(f, sub_arg_views, {abc, kNull, mode, kNull}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
  CHECK(run(f, sub_arg_given, {std::int64_t{7}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, sub_arg_past, {kNull}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // Nor does a subquery set its value into a parameter the caller gave.
  CHECK(run(f, sub_out_given, {std::int64_t{7}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
}

TEST_CASE("plan API: a parameter bc_sub_arg_* sets is charged its bytes, one value at a time", "[sql][algebra]") {
  Fixture f;
  constexpr std::uint64_t kSize = 1 << 20;
  const bc_value big = Bytes(kSize, std::byte{'x'});
  held_after_sub.clear();
  REQUIRE(run(f, sub_arg_held, {big, kNull}) == BC_COMMITTED);
  REQUIRE(held_after_sub.size() == 4);
  CHECK(held_after_sub[1] == held_after_sub[0] + kSize);
  CHECK(held_after_sub[2] == held_after_sub[1]);
  CHECK(held_after_sub[3] == held_after_sub[0]);
  // A budget with room for the rest but not the argument refuses it.
  auto ps = params({big, kNull});
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  const bc_budget tight{.max_reads = 0, .max_bytes = held_after_sub[0] + kSize / 2, .deadline_ns = 0};
  held_after_sub.clear();
  CHECK(bc_execute(f.cx, sub_arg_held, &ref, &ps, tight, false, 0) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LIMIT);
}
