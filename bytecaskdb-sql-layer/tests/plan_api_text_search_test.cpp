// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The text search calls of plan API revisions 33 and 34
// (docs/text_search_design.md): bc_param_tsv/tsq, bc_tsv_of, bc_tsq_of,
// bc_tsv_in, bc_tsq_in, their texts, bc_ts_match, bc_translate,
// bc_sub_arg_tsv/tsq and bc_emit_tsv/tsq; bc_ts_config, bc_tsv_of_jsonb, the
// functions and operators over both types, bc_ts_rank and bc_ts_headline. A call
// given a handle of another form, or a configuration that is none, is
// BC_E_HANDLE, a handle dies with its row's step, PostgreSQL's errors are
// BC_E_DATA with their SQLSTATE, and a budget sweep gives 54000 or the whole
// result.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"

import bytecask.sql.tests.fixture;
import bytecask.sql.tsearch;

using bytecask::sql::Bytes;
using bytecask::sql::kPublicSchema;
using bytecask::sql::PhysType;
using bytecask::sql::SqlKind;
using bytecask::sql::SqlType;
namespace ts = bytecask::sql::tsearch;

using namespace sql_test;

namespace {

// d (k BIGINT PRIMARY KEY, doc TEXT): its id, set by make_d.
std::uint32_t g_d = 0;
std::uint32_t g_english = 0;
constexpr std::uint32_t kKCol = 0, kDocCol = 1;
constexpr std::array<PhysType, 1> kVectorRow{PhysType::TsVector};
constexpr std::array<PhysType, 1> kQueryRow{PhysType::TsQuery};
constexpr std::array<PhysType, 1> kBytesRow{PhysType::Bytes};
constexpr std::array<PhysType, 1> kIntRow{PhysType::I64};
constexpr std::array<PhysType, 1> kRealRow{PhysType::F64};

void make_d(Fixture& f) {
  auto col = [](std::string name, SqlType t, bool nullable) { return bytecask::sql::ColumnSpec{std::move(name), t, nullable, {}, {}}; };
  f.ddl(bytecask::sql::CreateTableDdl{
      {kPublicSchema, "d"}, {col("k", {SqlKind::BigInt}, false), col("doc", {SqlKind::Text}, true)}, {"k"}});
  g_d = f.cat().table({kPublicSchema, "d"})->id;
  g_english = static_cast<std::uint32_t>(*ts::config_named("english"));
}

auto run(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, std::span<const PhysType> result = {}, bc_budget budget = {})
    -> int {
  auto ps = params(std::move(p));
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), type_codes(result), f.cat().version()};
  auto ref = sr.get();
  return bc_execute(f.cx, plan, &ref, &ps, budget, false, 0);
}

auto text(const bc_value& v) -> std::string {
  const auto& b = std::get<Bytes>(v);
  return {reinterpret_cast<const char*>(b.data()), b.size()};
}

// The one value of a plan's one row.
auto value(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, std::span<const PhysType> result) -> bc_value {
  REQUIRE(run(f, plan, std::move(p), result) == BC_COMMITTED);
  auto rows = f.results(result);
  REQUIRE(rows.size() == 1);
  return rows[0][0];
}

template <typename Emit>
void row(bc_ctx* cx, Emit&& emit) {
  bc_emit_begin(cx);
  emit();
  bc_emit_end(cx);
}

void insert_d(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, g_d);
  bc_row_set_param(cx, r, kKCol, 0);
  bc_row_set_param(cx, r, kDocCol, 1);
  bc_insert(cx, g_d, bc_row_end(cx, r), 0);
}

// SELECT $1::tsvector, its text, and the same of a tsquery.
void param_tsv(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_param_tsv(cx, 0)); });
}
void param_tsq(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsq(cx, bc_param_tsq(cx, 0)); });
}
void text_of_tsv(bc_ctx* cx) {
  row(cx, [&] { bc_emit_bytes(cx, bc_tsv_text(cx, bc_tsv_in(cx, bc_param_bytes(cx, 0)))); });
}
void text_of_tsq(bc_ctx* cx) {
  row(cx, [&] { bc_emit_bytes(cx, bc_tsq_text(cx, bc_tsq_in(cx, bc_param_bytes(cx, 0), false))); });
}

// SELECT to_tsvector('english', $1).
void to_tsv(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_of(cx, g_english, bc_param_bytes(cx, 0))); });
}
// SELECT to_tsquery('english', $1), or the function $2 names.
void to_tsq(bc_ctx* cx) {
  row(cx, [&] {
    bc_emit_tsq(cx, bc_tsq_of(cx, static_cast<std::uint32_t>(bc_param_i64(cx, 1)), g_english, bc_param_bytes(cx, 0)));
  });
}

// SELECT translate($1, $2, $3).
void translate(bc_ctx* cx) {
  row(cx, [&] { bc_emit_bytes(cx, bc_translate(cx, bc_param_bytes(cx, 0), bc_param_bytes(cx, 1), bc_param_bytes(cx, 2))); });
}

// SELECT count(*) FROM d WHERE to_tsvector('english', doc) @@ to_tsquery('english', $1).
void count_matches(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_d, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  std::int64_t n = 0;
  while (bc_scan_next(cx, c)) {
    bc_view r = bc_scan_row(cx, c);
    if (bc_col_null(cx, r, kDocCol)) continue;
    if (bc_ts_match(cx, bc_tsv_of(cx, g_english, bc_col_bytes(cx, r, kDocCol)), bc_tsq_of(cx, BC_TS_TO, g_english, bc_param_bytes(cx, 0)))) ++n;
  }
  row(cx, [&] { bc_emit_i64(cx, n); });
}

// Both types through a hidden parameter, as a correlated subquery takes them.
void through_an_argument(bc_ctx* cx) {
  bc_sub_arg_tsv(cx, 1, bc_tsv_of(cx, g_english, bc_param_bytes(cx, 0)));
  bc_sub_arg_tsq(cx, 2, bc_tsq_of(cx, BC_TS_PLAIN, g_english, bc_param_bytes(cx, 0)));
  row(cx, [&] { bc_emit_i64(cx, bc_ts_match(cx, bc_param_tsv(cx, 1), bc_param_tsq(cx, 2)) ? 1 : 0); });
}

// A scalar subquery of a tsvector, its value in a hidden parameter.
void through_a_subquery(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_VALUE, BC_T_TSVECTOR, 1);
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_in(cx, bc_param_bytes(cx, 0))); });
  bc_sub_end(cx);
  row(cx, [&] { bc_emit_tsv(cx, bc_param_tsv(cx, 1)); });
}

// The functions and operators, of $1 as a tsvector or a tsquery.
auto tsv(bc_ctx* cx, std::uint32_t n) -> bc_tsv { return bc_tsv_in(cx, bc_param_bytes(cx, n)); }
auto tsq(bc_ctx* cx, std::uint32_t n) -> bc_tsq { return bc_tsq_in(cx, bc_param_bytes(cx, n), false); }
void strip(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_strip(cx, tsv(cx, 0))); });
}
void length(bc_ctx* cx) {
  row(cx, [&] { bc_emit_i64(cx, bc_tsv_length(cx, tsv(cx, 0))); });
}
void concat(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_concat(cx, tsv(cx, 0), tsv(cx, 1))); });
}
void setweight(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_setweight(cx, tsv(cx, 0), bc_param_bytes(cx, 1))); });
}
void setweight_of(bc_ctx* cx) {
  row(cx, [&] {
    bc_emit_tsv(cx, bc_tsv_setweight_of(cx, tsv(cx, 0), bc_param_bytes(cx, 1), bc_tarr_in(cx, bc_param_bytes(cx, 2), 0)));
  });
}
void nodes(bc_ctx* cx) {
  row(cx, [&] { bc_emit_i64(cx, bc_tsq_nodes(cx, tsq(cx, 0))); });
}
void tree(bc_ctx* cx) {
  row(cx, [&] { bc_emit_bytes(cx, bc_tsq_tree(cx, tsq(cx, 0))); });
}
void join(bc_ctx* cx) {
  row(cx, [&] {
    bc_emit_tsq(cx, bc_tsq_join(cx, static_cast<std::uint32_t>(bc_param_i64(cx, 2)), tsq(cx, 0), tsq(cx, 1), bc_param_i64(cx, 3)));
  });
}
void negated(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsq(cx, bc_tsq_not(cx, tsq(cx, 0))); });
}
// SELECT ts_rank($3, $1, $2, $4), and ts_rank_cd without weights.
void rank(bc_ctx* cx) {
  row(cx, [&] { bc_emit_f64(cx, bc_ts_rank(cx, false, true, bc_param_bytes(cx, 2), tsv(cx, 0), tsq(cx, 1), bc_param_i64(cx, 3))); });
}
void rank_cd(bc_ctx* cx) {
  row(cx, [&] { bc_emit_f64(cx, bc_ts_rank(cx, true, false, bc_empty(cx), tsv(cx, 0), tsq(cx, 1), 0)); });
}
// SELECT ts_headline($3::regconfig, $1, $2 [, $4]).
void headline(bc_ctx* cx) {
  row(cx, [&] {
    bc_emit_bytes(cx, bc_ts_headline(cx, bc_ts_config(cx, bc_param_bytes(cx, 2)), bc_param_bytes(cx, 0), tsq(cx, 1),
                                     !bc_param_null(cx, 3), bc_param_null(cx, 3) ? bc_empty(cx) : bc_param_bytes(cx, 3)));
  });
}
// SELECT to_tsvector($2::regconfig, $1::jsonb).
void of_jsonb(bc_ctx* cx) {
  row(cx, [&] { bc_emit_tsv(cx, bc_tsv_of_jsonb(cx, bc_ts_config(cx, bc_param_bytes(cx, 1)), bc_jsonb_in(cx, bc_param_bytes(cx, 0)))); });
}

// Calls that are no plan's: one type's handle where another's is read, a
// configuration and a function that are none, a handle past its row's step.
void vector_as_query(bc_ctx* cx) {
  bc_tsv v = bc_param_tsv(cx, 0);
  bc_tsq q;
  q.i = v.i;
  q.g = v.g;
  row(cx, [&] { bc_emit_tsq(cx, q); });
}
void vector_as_bytes(bc_ctx* cx) {
  bc_tsv v = bc_param_tsv(cx, 0);
  bc_view b;
  b.i = v.i;
  b.g = v.g;
  row(cx, [&] { bc_emit_bytes(cx, b); });
}
void query_as_bytes(bc_ctx* cx) {
  bc_tsq q = bc_param_tsq(cx, 0);
  bc_view b;
  b.i = q.i;
  b.g = q.g;
  bc_octet_length(cx, b);
}
void bytes_as_vector(bc_ctx* cx) {
  bc_view b = bc_param_bytes(cx, 0);
  bc_tsv v;
  v.i = b.i;
  v.g = b.g;
  bc_ts_match(cx, v, bc_param_tsq(cx, 0));
}
void no_vector(bc_ctx* cx) { bc_ts_match(cx, bc_tsv{}, bc_param_tsq(cx, 0)); }
void no_config(bc_ctx* cx) { bc_tsv_of(cx, 0, bc_param_bytes(cx, 0)); }
void config_past_the_last(bc_ctx* cx) { bc_tsq_of(cx, BC_TS_TO, 256 + g_english, bc_param_bytes(cx, 0)); }
void no_function(bc_ctx* cx) { bc_tsq_of(cx, 0, g_english, bc_param_bytes(cx, 0)); }
// A zero bc_view is the empty text, so none is one past the last.
auto no_view() -> bc_view {
  bc_view v{};
  v.i = 1u << 20;
  return v;
}
void no_join(bc_ctx* cx) { bc_tsq_join(cx, 0, tsq(cx, 0), tsq(cx, 0), 0); }
void no_vector_to_strip(bc_ctx* cx) { bc_tsv_strip(cx, bc_tsv{}); }
void no_vector_to_count(bc_ctx* cx) { bc_tsv_length(cx, bc_tsv{}); }
void no_second_vector(bc_ctx* cx) { bc_tsv_concat(cx, tsv(cx, 0), bc_tsv{}); }
void no_vector_to_weigh(bc_ctx* cx) { bc_tsv_setweight(cx, bc_tsv{}, bc_param_bytes(cx, 0)); }
void no_lexemes(bc_ctx* cx) { bc_tsv_setweight_of(cx, tsv(cx, 0), bc_param_bytes(cx, 0), bc_tarr{}); }
void no_query_to_count(bc_ctx* cx) { bc_tsq_nodes(cx, bc_tsq{}); }
void no_query_to_write(bc_ctx* cx) { bc_tsq_tree(cx, bc_tsq{}); }
void no_query_to_join(bc_ctx* cx) { bc_tsq_join(cx, BC_TS_AND, tsq(cx, 0), bc_tsq{}, 0); }
void no_query_to_negate(bc_ctx* cx) { bc_tsq_not(cx, bc_tsq{}); }
void no_query_to_rank(bc_ctx* cx) { bc_ts_rank(cx, false, false, bc_empty(cx), tsv(cx, 0), bc_tsq{}, 0); }
void no_weights(bc_ctx* cx) { bc_ts_rank(cx, false, true, no_view(), tsv(cx, 0), tsq(cx, 0), 0); }
void no_query_to_show(bc_ctx* cx) { bc_ts_headline(cx, g_english, bc_param_bytes(cx, 0), bc_tsq{}, false, bc_empty(cx)); }
void no_config_to_show(bc_ctx* cx) { bc_ts_headline(cx, 0, bc_param_bytes(cx, 0), tsq(cx, 0), false, bc_empty(cx)); }
void no_options(bc_ctx* cx) { bc_ts_headline(cx, g_english, bc_param_bytes(cx, 0), tsq(cx, 0), true, no_view()); }
void no_document(bc_ctx* cx) { bc_tsv_of_jsonb(cx, g_english, bc_jsonb{}); }
void no_config_name(bc_ctx* cx) { bc_ts_config(cx, no_view()); }
void past_its_step(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, g_d, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  bc_scan_next(cx, c);
  bc_tsv kept = bc_tsv_of(cx, g_english, bc_col_bytes(cx, bc_scan_row(cx, c), kDocCol));
  bc_scan_next(cx, c);
  row(cx, [&] { bc_emit_tsv(cx, kept); });
}
void a_set(bc_ctx* cx) {
  bc_sub_begin(cx, 0, BC_SUB_SET, BC_T_TSVECTOR, 1);
  row(cx, [&] { bc_emit_tsv(cx, bc_param_tsv(cx, 0)); });
  bc_sub_end(cx);
}

}  // namespace

TEST_CASE("plan API text search: values made, matched and given as text", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  CHECK(text(value(f, param_tsv, {bytes("b a:1A")}, kVectorRow)) == "'a':1A 'b'");
  CHECK(text(value(f, param_tsq, {bytes("b & !a:*")}, kQueryRow)) == "'b' & !'a':*");
  CHECK(text(value(f, text_of_tsv, {bytes("b a:1A")}, kBytesRow)) == "'a':1A 'b'");
  CHECK(text(value(f, text_of_tsq, {bytes("a<->b")}, kBytesRow)) == "'a' <-> 'b'");
  CHECK(text(value(f, to_tsv, {bytes("The Fat Rats")}, kVectorRow)) == "'fat':2 'rat':3");
  for (const auto& [from, in, out] : {std::tuple{BC_TS_TO, "fat & rats", "'fat' & 'rat'"}, {BC_TS_PLAIN, "fat rats", "'fat' & 'rat'"},
                                      {BC_TS_PHRASE, "fat rats", "'fat' <-> 'rat'"}, {BC_TS_WEB, "fat -rats", "'fat' & !'rat'"}}) {
    CHECK(text(value(f, to_tsq, {bytes(in), std::int64_t{from}}, kQueryRow)) == out);
  }
  CHECK(text(value(f, translate, {bytes("héllo-wörld"), bytes("-lé"), bytes(" L")}, kBytesRow)) == "hLLo wörLd");
  CHECK(std::get<std::int64_t>(value(f, through_an_argument, {bytes("Fat rats"), {}, {}}, kIntRow)) == 1);
  CHECK(text(value(f, through_a_subquery, {bytes("b a:1A"), {}}, kVectorRow)) == "'a':1A 'b'");

  const std::array docs{"a fat cat", "the dogs", "cats and dogs"};
  for (std::int64_t k = 0; k < 40; ++k) {
    REQUIRE(run(f, insert_d, {k, bytes(docs[static_cast<std::size_t>(k) % docs.size()])}) == BC_COMMITTED);
  }
  REQUIRE(run(f, insert_d, {std::int64_t{40}, {}}) == BC_COMMITTED);
  CHECK(std::get<std::int64_t>(value(f, count_matches, {bytes("cat")}, kIntRow)) == 27);
  CHECK(std::get<std::int64_t>(value(f, count_matches, {bytes("cat & !dogs")}, kIntRow)) == 14);
}

TEST_CASE("plan API text search: the functions and operators over both types", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  constexpr auto kDoc = "big:2A bigger cat:1,5B dog:3";
  CHECK(text(value(f, strip, {bytes(kDoc)}, kVectorRow)) == "'big' 'bigger' 'cat' 'dog'");
  CHECK(std::get<std::int64_t>(value(f, length, {bytes(kDoc)}, kIntRow)) == 4);
  CHECK(text(value(f, concat, {bytes(kDoc), bytes("cat:1A cow")}, kVectorRow)) == "'big':2A 'bigger' 'cat':1,5B,6A 'cow' 'dog':3");
  CHECK(text(value(f, setweight, {bytes(kDoc), bytes("C")}, kVectorRow)) == "'big':2C 'bigger' 'cat':1C,5C 'dog':3C");
  CHECK(text(value(f, setweight_of, {bytes(kDoc), bytes("a"), bytes("{dog,NULL,cow,cat}")}, kVectorRow)) ==
        "'big':2A 'bigger' 'cat':1A,5A 'dog':3A");
  CHECK(std::get<std::int64_t>(value(f, nodes, {bytes("(a & !b) | c")}, kIntRow)) == 6);
  CHECK(text(value(f, tree, {bytes("a & !b")}, kBytesRow)) == "'a'");
  for (const auto& [how, distance, out] :
       {std::tuple{BC_TS_AND, 0, "( 'a' | 'b' ) & 'c'"}, {BC_TS_OR, 0, "'a' | 'b' | 'c'"}, {BC_TS_FOLLOWED, 3, "( 'a' | 'b' ) <3> 'c'"}}) {
    CHECK(text(value(f, join, {bytes("a | b"), bytes("c"), std::int64_t{how}, std::int64_t{distance}}, kQueryRow)) == out);
  }
  CHECK(text(value(f, negated, {bytes("a | b")}, kQueryRow)) == "!( 'a' | 'b' )");
  CHECK(std::get<double>(value(f, rank, {bytes(kDoc), bytes("cat & dog"), bytes("{0.1,0.2,0.4,1}"), std::int64_t{3}}, kRealRow)) ==
        static_cast<double>(0.021361835F));
  CHECK(std::get<double>(value(f, rank_cd, {bytes(kDoc), bytes("cat & dog")}, kRealRow)) == static_cast<double>(0.13F));
  CHECK(text(value(f, headline, {bytes("The fat cats"), bytes("cat"), bytes("pg_catalog.english"), {}}, kBytesRow)) == "The fat <b>cats</b>");
  CHECK(text(value(f, headline, {bytes("The fat cats"), bytes("cat"), bytes("english"), bytes("StartSel=<,StopSel=>")}, kBytesRow)) ==
        "The fat <cats>");
  CHECK(text(value(f, of_jsonb, {bytes(R"({"b": "sat on dogs", "a": ["The fat cats", 1]})"), bytes("english")}, kVectorRow)) ==
        "'cat':3 'dog':7 'fat':2 'sat':5");
}

TEST_CASE("plan API text search: a query made from a text again is the same value, however many texts come between",
          "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  // More texts in one step than a statement keeps, each twice.
  auto plan = [](bc_ctx* cx) {
    auto n = std::int64_t{0};
    for (int round = 0; round < 2; ++round) {
      for (std::uint32_t i = 0; i < 24; ++i) {
        auto word = bc_param_bytes(cx, i);
        if (bc_ts_match(cx, bc_tsv_in(cx, word), bc_tsq_in(cx, word, false))) ++n;
        if (bc_ts_match(cx, bc_tsv_in(cx, word), bc_tsq_in(cx, bc_param_bytes(cx, (i + 1) % 24), false))) n += 1000;
      }
    }
    row(cx, [&] { bc_emit_i64(cx, n); });
  };
  std::vector<bc_value> words;
  for (int i = 0; i < 24; ++i) words.push_back(bytes("w" + std::to_string(i)));
  CHECK(std::get<std::int64_t>(value(f, plan, std::move(words), kIntRow)) == 48);
}

TEST_CASE("plan API text search: a scan's memory is what one row's texts take, whatever the number of rows",
          "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  // Each row another document of 24 KB: 64 of them hold 1.5 MB, as text
  // alone. Its words are long, so a query of them all nests no deeper than a
  // sanitizer's frames leave room for.
  for (std::int64_t k = 0; k < 64; ++k) {
    std::string doc;
    while (doc.size() < 24u << 10) doc += "w" + std::to_string(k) + "x" + std::to_string(doc.size()) + std::string(500, 'y') + " ";
    REQUIRE(run(f, insert_d, {k, bytes(doc)}) == BC_COMMITTED);
  }
  auto matches_itself = [](bc_ctx* cx) {
    bc_cursor c = bc_scan_open(cx, g_d, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
    std::int64_t n = 0;
    while (bc_scan_next(cx, c)) {
      bc_view doc = bc_col_bytes(cx, bc_scan_row(cx, c), kDocCol);
      bc_tsq q = bc_tsq_of(cx, BC_TS_PLAIN, g_english, doc);
      if (bc_ts_match(cx, bc_tsv_in(cx, doc), q)) ++n;
    }
    row(cx, [&] { bc_emit_i64(cx, n); });
  };
  REQUIRE(run(f, matches_itself, {}, kIntRow, {.max_bytes = 1u << 20}) == BC_COMMITTED);
  CHECK(std::get<std::int64_t>(f.results(kIntRow).at(0).at(0)) == 64);
}

TEST_CASE("plan API text search: what analyzing a text takes counts as it runs, however small the value", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  std::string same;  // 100,000 words, one lexeme
  for (int i = 0; i < 100'000; ++i) same += "a ";
  REQUIRE(run(f, to_tsv, {bytes(same)}, kVectorRow, {.max_bytes = 64u << 20}) == BC_COMMITTED);
  CHECK(run(f, to_tsv, {bytes(same)}, kVectorRow, {.max_bytes = 1u << 20}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LIMIT);
  // And no longer than it runs.
  auto often = [](bc_ctx* cx) {
    std::int64_t n = 0;
    for (; n < 50; ++n) (void)bc_tsv_of(cx, g_english, bc_param_bytes(cx, 0));
    row(cx, [&] { bc_emit_i64(cx, n); });
  };
  CHECK(run(f, often, {bytes(same.substr(0, 20'000))}, kIntRow, {.max_bytes = 4u << 20}) == BC_COMMITTED);
}

TEST_CASE("plan API text search: an empty query's NOTICE comes from reading a text, not a value carried as one",
          "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  auto notices = [&](bc_plan_fn plan, std::vector<bc_value> p) {
    ts::Scope scope{{}};
    CHECK(run(f, plan, std::move(p), kQueryRow) == BC_COMMITTED);
    return scope.take_notices().size();
  };
  CHECK(notices([](bc_ctx* cx) { row(cx, [&] { bc_emit_tsq(cx, bc_tsq_in(cx, bc_param_bytes(cx, 0), false)); }); }, {bytes(" ")}) == 1);
  CHECK(notices([](bc_ctx* cx) { row(cx, [&] { bc_emit_tsq(cx, bc_tsq_in(cx, bc_param_bytes(cx, 0), true)); }); }, {bytes(" ")}) == 0);
  CHECK(notices(param_tsq, {bytes(" ")}) == 0);
  // The same text read both ways in one statement.
  auto both = [](bc_ctx* cx) {
    (void)bc_tsq_in(cx, bc_param_bytes(cx, 0), true);
    bc_sub_arg_tsq(cx, 1, bc_param_tsq(cx, 0));
    (void)bc_param_tsq(cx, 1);
    row(cx, [&] { bc_emit_tsq(cx, bc_tsq_in(cx, bc_param_bytes(cx, 0), false)); });
  };
  CHECK(notices(both, {bytes(""), {}}) == 1);
}

TEST_CASE("plan API text search: PostgreSQL's errors are BC_E_DATA with their SQLSTATE", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  constexpr auto kSyntax = BC_SQLSTATE('4', '2', '6', '0', '1');
  for (auto* plan : {param_tsv, param_tsq, text_of_tsv, text_of_tsq}) {
    CHECK(run(f, plan, {bytes("a ' b")}, plan == param_tsv ? std::span<const PhysType>{kVectorRow}
                                         : plan == param_tsq ? std::span<const PhysType>{kQueryRow}
                                                             : std::span<const PhysType>{kBytesRow}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_DATA);
    CHECK(bc_error_detail(f.cx) == kSyntax);
  }
  CHECK(run(f, to_tsq, {bytes("fat rats"), std::int64_t{BC_TS_TO}}, kQueryRow) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == kSyntax);

  constexpr auto kInvalid = BC_SQLSTATE('2', '2', '0', '2', '3');
  auto fails = [&](bc_plan_fn plan, std::vector<bc_value> p, std::span<const PhysType> result) {
    CHECK(run(f, plan, std::move(p), result) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_DATA);
    return bc_error_detail(f.cx);
  };
  CHECK(fails(setweight, {bytes("a:1"), bytes("x")}, kVectorRow) == kInvalid);
  CHECK(fails(setweight_of, {bytes("a:1"), bytes("x"), bytes("{a}")}, kVectorRow) == kInvalid);
  for (std::int64_t distance : {-1, 16385}) {
    CHECK(fails(join, {bytes("a"), bytes("b"), std::int64_t{BC_TS_FOLLOWED}, distance}, kQueryRow) == kInvalid);
  }
  for (const auto& [weights, state] :
       {std::pair{"{0.1,0.2,0.4}", BC_SQLSTATE('2', '2', '0', '2', 'E')}, {"{{0.1,0.2,0.4,1}}", BC_SQLSTATE('0', 'A', '0', '0', '0')},
        {"{0.1,0.2,0.4,NULL}", BC_SQLSTATE('2', '2', '0', '0', '4')}, {"{0.1,0.2,0.4,1.1}", kInvalid},
        {"{0.1,0.2,0.4,x}", BC_SQLSTATE('2', '2', 'P', '0', '2')}, {"{0.1,0.2,0.4,1e99}", BC_SQLSTATE('2', '2', '0', '0', '3')}}) {
    INFO(weights);
    CHECK(fails(rank, {bytes("a:1"), bytes("a"), bytes(weights), std::int64_t{0}}, kRealRow) == state);
  }
  CHECK(fails(headline, {bytes("a"), bytes("a"), bytes("simple"), bytes("foo=1")}, kBytesRow) == kInvalid);
  CHECK(fails(headline, {bytes("a"), bytes("a"), bytes("klingon"), {}}, kBytesRow) == BC_SQLSTATE('4', '2', '7', '0', '4'));
}

TEST_CASE("plan API text search: a call no plan makes is BC_E_HANDLE", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  REQUIRE(run(f, insert_d, {std::int64_t{1}, bytes("a")}) == BC_COMMITTED);
  REQUIRE(run(f, insert_d, {std::int64_t{2}, bytes("b")}) == BC_COMMITTED);
  struct Case {
    const char* what;
    bc_plan_fn plan;
    std::span<const PhysType> result;
  };
  for (const auto& c : {Case{"vector_as_query", vector_as_query, kQueryRow}, Case{"vector_as_bytes", vector_as_bytes, kBytesRow},
                        Case{"query_as_bytes", query_as_bytes, {}}, Case{"bytes_as_vector", bytes_as_vector, {}},
                        Case{"no_vector", no_vector, {}}, Case{"no_config", no_config, {}},
                        Case{"config_past_the_last", config_past_the_last, {}}, Case{"no_function", no_function, {}},
                        Case{"past_its_step", past_its_step, kVectorRow},
                        Case{"no_join", no_join, {}}, Case{"no_vector_to_strip", no_vector_to_strip, {}},
                        Case{"no_vector_to_count", no_vector_to_count, {}}, Case{"no_second_vector", no_second_vector, {}},
                        Case{"no_vector_to_weigh", no_vector_to_weigh, {}}, Case{"no_lexemes", no_lexemes, {}},
                        Case{"no_query_to_count", no_query_to_count, {}}, Case{"no_query_to_write", no_query_to_write, {}},
                        Case{"no_query_to_join", no_query_to_join, {}}, Case{"no_query_to_negate", no_query_to_negate, {}},
                        Case{"no_query_to_rank", no_query_to_rank, {}}, Case{"no_weights", no_weights, {}},
                        Case{"no_query_to_show", no_query_to_show, {}}, Case{"no_config_to_show", no_config_to_show, {}},
                        Case{"no_options", no_options, {}}, Case{"no_document", no_document, {}},
                        Case{"no_config_name", no_config_name, {}}}) {
    INFO(c.what);
    CHECK(run(f, c.plan, {bytes("a")}, c.result) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
  // The types have no equality, so no set and no bounds.
  CHECK(run(f, a_set, {bytes("a"), {}, {}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_PLAN);
}

TEST_CASE("plan API text search: a budget sweep gives 54000 or the whole result", "[sql][algebra][tsearch]") {
  Fixture f;
  make_d(f);
  std::string big;  // of long words, as above
  for (int i = 0; i < 50; ++i) big += "word" + std::to_string(i) + std::string(60, 'y') + " ";
  std::string query = "word", array = "{word1", json = "[\"" + big + "\"";
  for (int i = 0; i < 40; ++i) query += " | word" + std::to_string(i);
  for (int i = 0; i < 400; ++i) array += ",word" + std::to_string(i);
  for (int i = 0; i < 40; ++i) json += ", \"word" + std::to_string(i) + "\"";
  array += "}";
  json += "]";
  struct Case {
    bc_plan_fn plan;
    std::vector<bc_value> params;
    std::span<const PhysType> result;
  };
  for (const auto& c : {Case{param_tsv, {bytes(big)}, kVectorRow}, Case{text_of_tsv, {bytes(big)}, kBytesRow},
                        Case{to_tsv, {bytes(big)}, kVectorRow}, Case{to_tsq, {bytes(big), std::int64_t{BC_TS_PLAIN}}, kQueryRow},
                        Case{translate, {bytes(big), bytes("wo"), bytes("x")}, kBytesRow},
                        Case{through_an_argument, {bytes(big), {}, {}}, kIntRow}, Case{through_a_subquery, {bytes(big), {}}, kVectorRow},
                        Case{strip, {bytes(big)}, kVectorRow}, Case{concat, {bytes(big), bytes(big)}, kVectorRow},
                        Case{setweight, {bytes(big), bytes("A")}, kVectorRow},
                        Case{setweight_of, {bytes("word1:1"), bytes("A"), bytes(array)}, kVectorRow},
                        Case{join, {bytes(query), bytes(query), std::int64_t{BC_TS_FOLLOWED}, std::int64_t{1}}, kQueryRow},
                        Case{rank, {bytes(big), bytes(query), bytes("{0.1,0.2,0.4,1}"), std::int64_t{0}}, kRealRow},
                        Case{headline, {bytes(big), bytes("word7"), bytes("english"), {}}, kBytesRow},
                        Case{of_jsonb, {bytes(json), bytes("english")}, kVectorRow}}) {
    REQUIRE(run(f, c.plan, c.params, c.result) == BC_COMMITTED);
    auto whole = f.results(c.result);
    auto limits = 0;
    for (std::uint64_t max = 1;; max += 1021) {  // 0 is no budget
      bc_budget budget{};
      budget.max_bytes = max;
      if (run(f, c.plan, c.params, c.result, budget) == BC_COMMITTED) break;
      REQUIRE(bc_error(f.cx) == BC_E_LIMIT);
      ++limits;
    }
    CHECK(limits > 0);
    CHECK(f.results(c.result) == whole);
  }
}
