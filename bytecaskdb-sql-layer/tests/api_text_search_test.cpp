// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Text search through the embedded API (docs/text_search_design.md): search
// values as parameters and results, the configuration a statement names or
// its session gives, a search query in FROM, notices from every way of
// running a statement, and what ends a text search early, while a statement
// compiles as while it runs. The results and errors themselves are compared with
// PostgreSQL in tests/functional/cases/postgresql/text_search.yaml and the
// proof machine.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"

import bytecask.sql.api;
import bytecask.sql.text;
import bytecask.sql.tests.util;

using namespace bytecask::sql;
using sql_test::bytes;

namespace {

constexpr auto kStopWords = "text-search query contains only stop words or doesn't contain lexemes, ignored";
constexpr auto kNoLexemes = "text-search query doesn't contain lexemes: \"\"";

auto i(std::int64_t v) -> Value { return v; }

auto messages(const Rows& r) -> std::vector<std::string> {
  std::vector<std::string> out;
  for (const auto& n : r.notices) out.push_back(n.message);
  return out;
}

auto one(const Rows& r) -> std::string {
  REQUIRE(r.rows.size() == 1);
  return to_text(r.rows[0].at(0), r.types.at(0));
}

// The SQLSTATE `run` fails with, or "ran".
template <typename Run>
auto state_of(Run&& run) -> std::string {
  try {
    run();
  } catch (const std::exception& e) {
    return std::string{sqlstate(e)};
  }
  return "ran";
}

auto documents(const sql_test::TempDir& dir, const DatabaseOptions& opts = {}) {
  auto db = Database::open(dir.path(), opts);
  (void)db->execute("CREATE TABLE d (id INTEGER PRIMARY KEY, doc TEXT, q TEXT)");
  (void)db->execute("INSERT INTO d VALUES (1, 'a fat cat', 'cat'), (2, 'the dogs', 'the'), (3, NULL, 'a'), (4, 'cats and dogs', '')");
  return db;
}

// A document PostgreSQL's parser reads for minutes.
auto slow_document() -> std::string {
  std::string out;
  for (int n = 0; n < 1'000'000; ++n) out += "a_";
  return out;
}

using Messages = std::vector<std::string>;

}  // namespace

TEST_CASE("embedded API: a tsvector and a tsquery are results and parameters as their text", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch"};
  auto db = documents(dir);
  auto r = db->execute("SELECT to_tsvector('english', doc), plainto_tsquery('english', q) FROM d WHERE id = 1");
  CHECK(r.types == std::vector<SqlType>{{SqlKind::TsVector}, {SqlKind::TsQuery}});
  CHECK(to_text(r.rows.at(0).at(0), r.types[0]) == "'cat':3 'fat':2");
  CHECK(to_text(r.rows.at(0).at(1), r.types[1]) == "'cat'");

  const auto& s = db->prepare("SELECT $1::tsvector @@ $2::tsquery");
  CHECK(s.param_types() == std::vector<PhysType>{PhysType::TsVector, PhysType::TsQuery});
  CHECK(one(db->execute(s, {bytes("cat:3 fat:2"), bytes("fat <-> cat")})) == "t");
  CHECK(db->execute(s, {bytes("cat:3"), Value{}}).rows.at(0).at(0) == Value{});
  CHECK(state_of([&] { (void)db->execute(s, {bytes("cat:"), bytes("cat")}); }) == "42601");
  CHECK(state_of([&] { (void)db->execute(s, {bytes("cat"), bytes("cat &")}); }) == "42601");
  CHECK(state_of([&] { (void)db->execute(s, {bytes("caf\xc3"), bytes("cat")}); }) == "22021");
  CHECK(state_of([&] { (void)db->execute(s, {bytes(std::string(2048, 'x')), bytes("cat")}); }) == "54000");
  CHECK_THROWS_AS(db->execute(s, {i(1), bytes("cat")}), ParamError);
  // A search text that does not parse fails the statement once a row reaches it.
  for (const auto& [sql, state] : {std::pair{"SELECT id FROM d WHERE to_tsvector('english', doc) @@ to_tsquery('english', $1)", "42601"},
                                   {"SELECT id FROM d WHERE $1::text = 'fat cat' OR to_tsvector(doc) @@ to_tsquery('english', $1)", "ran"},
                                   {"SELECT CASE WHEN id > 9 THEN to_tsquery('english', $1) END FROM d", "ran"},
                                   {"SELECT COALESCE('a'::tsquery, to_tsquery($1)) FROM d", "ran"},
                                   {"SELECT to_tsquery('english', $1) FROM d WHERE id = 9", "ran"}}) {
    INFO(sql);
    CHECK(state_of([&] { (void)db->execute(sql, {bytes("fat cat")}); }) == state);
  }
}

TEST_CASE("embedded API: @@ reads no text beside a NULL", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_null"};
  // Row 1's document is more than the statement may analyze, row 2's query
  // is a NOTICE.
  std::string words;
  for (int n = 0; n < 20'000; ++n) words += "w" + std::to_string(n) + " ";
  {
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE d (id INTEGER PRIMARY KEY, doc TEXT, q TEXT)");
    (void)db->execute("INSERT INTO d VALUES (1, $1, NULL), (2, NULL, 'the')", {bytes(words)});
  }
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 256u << 10});
  struct Case {
    std::string_view match;
    std::string text, null;  // how the statement ends with $1 a text, and NULL
  };
  for (const auto& [match, text, null] : {
           Case{"doc @@ q", "ran", "ran"},
           Case{"doc @@ $1", "54000", "ran"},
           Case{"doc @@ to_tsquery('english', $1)", "54000", "ran"},
           Case{"doc @@ plainto_tsquery('english', NULL)", "ran", "ran"},
           Case{"doc @@ NULL", "ran", "ran"},
           Case{"doc @@ NULL::tsquery", "ran", "ran"},
           Case{"$1 @@ q", "ran", "ran"},
           Case{"to_tsvector('english', $1) @@ to_tsquery('english', NULL)", "ran", "ran"},
           // A function reads its text whatever is beside it.
           Case{"to_tsvector('english', doc) @@ q::tsquery", "54000", "54000"},
           Case{"to_tsvector('english', doc) @@ to_tsquery('english', $1)", "54000", "54000"},
       }) {
    INFO(match);
    const auto sql = "SELECT id, " + std::string{match} + " FROM d WHERE id = 1";
    const auto takes = sql.contains('$') ? 1u : 0u;
    CHECK(state_of([&] { (void)db->execute(sql, std::vector<Value>(takes, bytes("cat"))); }) == text);
    CHECK(state_of([&] { (void)db->execute(sql, std::vector<Value>(takes, Value{})); }) == null);
    if (text != "ran" && null != "ran") continue;
    auto r = db->execute(sql, std::vector<Value>(takes, Value{}));
    CHECK(r.types.at(1) == SqlType{SqlKind::Boolean});
    CHECK(r.rows == std::vector<std::vector<Value>>{{i(1), Value{}}});
  }
  // Nor gives its NOTICE.
  for (auto unread : {"doc @@ q", "doc @@ 'the'", "doc @@ to_tsquery(NULL)", "NULL::text @@ q"}) {
    INFO(unread);
    auto r = db->execute("SELECT " + std::string{unread} + " FROM d WHERE id = 2");
    CHECK(r.rows == std::vector<std::vector<Value>>{{Value{}}});
    CHECK(messages(r).empty());
  }
  CHECK(messages(db->execute("SELECT 'cat' @@ q FROM d WHERE id = 2")) == Messages{kStopWords});
}

TEST_CASE("embedded API: one text is another query to each function and configuration", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_one_text"};
  auto db = Database::open(dir.path());
  auto r = db->execute(
      "SELECT plainto_tsquery('english', $1), plainto_tsquery('simple', $1), phraseto_tsquery('english', $1), websearch_to_tsquery('english', $1), "
      "plainto_tsquery('english', $1)",
      {bytes("the fat rats")});
  std::vector<std::string> queries;
  for (std::size_t n = 0; n < r.types.size(); ++n) queries.push_back(to_text(r.rows.at(0).at(n), r.types[n]));
  CHECK(queries == std::vector<std::string>{"'fat' & 'rat'", "'the' & 'fat' & 'rats'", "'fat' <-> 'rat'", "'fat' & 'rat'", "'fat' & 'rat'"});
}

TEST_CASE("embedded API: a parameter beside a NULL argument is a text", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_null_argument"};
  auto db = Database::open(dir.path());
  for (auto function : {"to_tsvector", "to_tsquery", "plainto_tsquery", "phraseto_tsquery", "websearch_to_tsquery"}) {
    for (auto name : {"NULL", "NULL::regconfig"}) {
      const auto sql = "SELECT " + std::string{function} + "(" + name + ", $1)";
      INFO(sql);
      const auto& s = db->prepare(sql);
      CHECK(s.params().at(0).type == SqlType{SqlKind::Text});
      CHECK(s.columns().at(0).type.kind == (std::string_view{function} == "to_tsvector" ? SqlKind::TsVector : SqlKind::TsQuery));
      CHECK(db->execute(s, {bytes("the")}).rows == std::vector<std::vector<Value>>{{Value{}}});
      CHECK(messages(db->execute(s, {bytes("the")})).empty());
    }
  }
}

TEST_CASE("embedded API: a search value asked for in binary is the value's own form, from every way of running a statement",
          "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_binary"};
  auto db = documents(dir);
  using namespace std::string_view_literals;
  // tsquerysend's of a | (b | c), whose text reads back as (a | b) | c, and
  // tsvectorsend's of a:1A b.
  const auto search = bytes("\0\0\0\5\2\3\2\3\1\0\0c\0\1\0\0b\0\1\0\0a\0"sv);
  const auto vector = bytes("\0\0\0\2a\0\0\1\xc0\1b\0\0\0"sv);
  constexpr std::int16_t kBinary[]{1}, kMixed[]{0, 1, 0, 1};
  const ExecutionOptions binary{.result_formats = kBinary}, mixed{.result_formats = kMixed};
  using Values = std::vector<std::vector<Value>>;

  constexpr auto kBoth = "SELECT 'b a:1A'::tsvector, 'b a:1A'::tsvector, to_tsquery('simple', $1), to_tsquery('simple', $1)";
  const std::vector<Value> param{bytes("a | (b | c)")};
  const auto vector_text = bytes("'a':1A 'b'"), search_text = bytes("'a' | 'b' | 'c'");
  CHECK(db->execute(kBoth, param, binary).rows == Values{{vector, vector, search, search}});
  CHECK(db->execute(kBoth, param, mixed).rows == Values{{vector_text, vector, search_text, search}});
  // A run's formats are its own.
  CHECK(db->execute(kBoth, param).rows == Values{{vector_text, vector_text, search_text, search_text}});

  constexpr auto kRow = "SELECT id, to_tsquery('simple', $1) FROM d WHERE id < 3";
  CHECK(db->execute(kRow, param, binary).rows == Values{{i(1), search}, {i(2), search}});
  CHECK(db->execute("INSERT INTO d VALUES (9, 'x', 'y') RETURNING id, to_tsquery('simple', $1)", param, binary).rows == Values{{i(9), search}});
  // A value with no form a client could send back is refused before the
  // write is committed.
  const std::vector<Value> far{bytes("cat <9000> the <9000> dog")};
  CHECK(state_of([&] { (void)db->execute("INSERT INTO d VALUES (10, 'x', 'y') RETURNING to_tsquery('english', $1)", far, binary); }) == "22023");
  CHECK(db->execute("SELECT count(*) FROM d WHERE id = 10").rows == Values{{i(0)}});
  // A constant's shape is kept, folded or cast.
  CHECK(db->execute("SELECT 'a | (b | c)'::tsquery, to_tsquery('simple', 'a | (b | c)'), 'a'::tsquery || 'b | c'::tsquery", {}, binary).rows ==
        Values{{search, search, search}});
  CHECK(db->execute("SELECT ('a | (b | c)'::tsquery)::text, 'a' || ('b <2> c'::tsquery)::text").rows ==
        Values{{search_text, bytes("a'b' <2> 'c'")}});
  // A subquery's value is the statement's, not the client's.
  CHECK(db->execute("SELECT 'c'::tsvector @@ (SELECT 'a | (b | c)'::tsquery), (SELECT 'a:1A b'::tsvector)", {}, binary).rows ==
        Values{{true, vector}});
  auto t = db->begin();
  CHECK(t.execute(kRow, param, binary).rows == Values{{i(1), search}, {i(2), search}});
  const auto& s = db->prepare(kRow);
  auto cursor = t.open_cursor(s, param);
  CHECK(cursor.fetch(1, binary).rows == Values{{i(1), search}});
  CHECK(cursor.fetch(1).rows == Values{{i(2), search_text}});
  auto held = t.open_cursor(s, param, Holdability::Hold);
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(held.fetch(1, binary).rows == Values{{i(1), search}});
  CHECK(held.fetch(1).rows == Values{{i(2), search_text}});
}

TEST_CASE("embedded API: a constant search text's error is raised as PostgreSQL's, as the statement is planned",
          "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_folded"};
  auto db = documents(dir);
  auto state = [&](std::string_view sql) { return state_of([&] { (void)db->execute(std::string{sql}); }); };
  CHECK(state("SELECT to_tsquery('english', 'a &') FROM d WHERE id = 9") == "42601");
  // Not in a branch the constants beside it leave out.
  CHECK(one(db->execute("SELECT false AND to_tsvector('a') @@ to_tsquery('a b')")) == "f");
  CHECK(one(db->execute("SELECT true OR 'a'::tsvector @@ 'a b'::text::tsquery")) == "t");
  CHECK(state("SELECT true AND to_tsvector('a') @@ to_tsquery('a b')") == "42601");
  auto taken = db->execute("SELECT CASE WHEN true THEN to_tsquery('cat') ELSE to_tsquery('a b') END");
  CHECK(taken.types == std::vector<SqlType>{{SqlKind::TsQuery}});
  CHECK(one(taken) == "'cat'");
  CHECK(state("SELECT CASE WHEN false THEN to_tsquery('cat') ELSE to_tsquery('a b') END") == "42601");
  CHECK(one(db->execute("SELECT COALESCE('a'::tsquery, to_tsquery('a b'))")) == "'a'");
  CHECK(state("SELECT COALESCE(NULL::tsquery, to_tsquery('a b'))") == "42601");
  // Nor its notice; nor a text's beside a NULL, which @@ never reads.
  CHECK(messages(db->execute("SELECT CASE WHEN true THEN to_tsquery('cat') ELSE to_tsquery('the') END")).empty());
  CHECK(messages(db->execute("SELECT CASE WHEN false THEN to_tsquery('cat') ELSE to_tsquery('the') END")) == Messages{kStopWords});
  CHECK(messages(db->execute("SELECT NULL::text @@ 'the'")).empty());
  // CREATE TABLE AS looks for the name first.
  auto skipped = db->execute("CREATE TABLE IF NOT EXISTS d AS SELECT to_tsquery('english', 'a &')::text AS q");
  CHECK(messages(skipped) == Messages{"relation \"d\" already exists, skipping"});
  CHECK(state("CREATE TABLE d AS SELECT to_tsquery('english', 'a <99999> b')::text AS q") == "42P07");
  CHECK(state("CREATE TABLE e AS SELECT to_tsquery('english', 'a &')::text AS q") == "42601");
  {
    auto t = db->begin();
    CHECK(messages(t.execute("CREATE TABLE IF NOT EXISTS d AS SELECT to_tsquery('english', 'a &')::text AS q")) ==
          Messages{"relation \"d\" already exists, skipping"});
  }
}

TEST_CASE("embedded API: ranks, headlines and the functions of both types, of constants as of columns and parameters",
          "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_functions"};
  auto db = documents(dir);
  (void)db->execute("CREATE TABLE f (id INTEGER PRIMARY KEY, v TEXT, q TEXT, w TEXT, c TEXT, o TEXT)");
  (void)db->execute("INSERT INTO f VALUES (1, 'big:2A bigger cat:1,5B dog:3', 'cat & dog', 'C', 'english', "
                    "'StartSel=<,StopSel=>')");
  // One call three ways: `$v` is a tsvector, `$q` a tsquery, and so on.
  struct Call {
    std::string_view sql, out;
  };
  constexpr std::array<std::array<std::string_view, 4>, 6> kNames{{{"$v", "'big:2A bigger cat:1,5B dog:3'::tsvector", "v::tsvector", "$1::tsvector"},
                                                                   {"$q", "'cat & dog'::tsquery", "q::tsquery", "$2::tsquery"},
                                                                   {"$w", "'C'", "w::\"char\"", "$3"},
                                                                   {"$r", "'{0.1,0.2,0.4,1}'", "'{0.1,0.2,0.4,1}'::real[]", "$4"},
                                                                   {"$c", "'english'", "c::regconfig", "$5"},
                                                                   {"$o", "'StartSel=<,StopSel=>'", "o", "$6"}}};
  const std::vector<Value> kParams{bytes("big:2A bigger cat:1,5B dog:3"), bytes("cat & dog"), bytes("C"), bytes("{0.1,0.2,0.4,1}"),
                                   bytes("english"), bytes("StartSel=<,StopSel=>")};
  for (const auto& c : {Call{"strip($v)", "'big' 'bigger' 'cat' 'dog'"}, Call{"length($v)", "4"},
                        Call{"setweight($v, $w)", "'big':2C 'bigger' 'cat':1C,5C 'dog':3C"},
                        Call{"$v || $v", "'big':2A,7A 'bigger' 'cat':1,5B,6,10B 'dog':3,8"}, Call{"numnode($q)", "3"},
                        Call{"querytree($q)", "'cat' & 'dog'"}, Call{"$q && $q", "'cat' & 'dog' & 'cat' & 'dog'"},
                        Call{"$q || $q", "'cat' & 'dog' | 'cat' & 'dog'"}, Call{"!! $q", "!( 'cat' & 'dog' )"},
                        Call{"$q <-> $q", "( 'cat' & 'dog' ) <-> ( 'cat' & 'dog' )"},
                        Call{"tsquery_phrase($q, $q, 2)", "( 'cat' & 'dog' ) <2> ( 'cat' & 'dog' )"}, Call{"ts_rank($v, $q)", "0.2760977"},
                        Call{"ts_rank($r, $v, $q, 3)", "0.021361835"}, Call{"ts_rank_cd($v, $q)", "0.13"},
                        Call{"ts_headline($c, 'A dog and cats', $q, $o)", "A <dog> and <cats>"},
                        Call{"to_tsvector($c, '[\"cats\", {\"cat\": \"dogs\"}]'::jsonb)", "'cat':1 'dog':3"}}) {
    for (std::size_t way = 1; way < 4; ++way) {
      std::string sql{c.sql};
      auto params = way == 3 ? kParams : std::vector<Value>{};
      for (const auto& name : kNames) {
        for (auto at = sql.find(name[0]); at != std::string::npos; at = sql.find(name[0], at)) {
          sql.replace(at, 2, name[way]);
          at += name[way].size();
        }
      }
      if (way == 3) {  // a statement takes the parameters it names, from $1
        std::vector<Value> used;
        for (std::size_t n = 0; n < kParams.size(); ++n) {
          const auto written = "$" + std::to_string(n + 1);
          if (!sql.contains(written)) continue;
          used.push_back(kParams[n]);
          for (auto at = sql.find(written); at != std::string::npos; at = sql.find(written, at)) {
            sql.replace(at, 2, "@" + std::to_string(used.size()));
          }
        }
        std::ranges::replace(sql, '@', '$');
        params = std::move(used);
      }
      sql = "SELECT " + sql + " FROM f";
      INFO(sql);
      CHECK(one(db->execute(sql, params)) == c.out);
      // Of a NULL, NULL: each of them is strict.
      if (way == 3) CHECK(db->execute(sql, std::vector<Value>(params.size())).rows.at(0).at(0) == Value{});
    }
  }
}

TEST_CASE("embedded API: the configuration of a search is a statement's, a row's or its session's", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_config"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE d (id INTEGER PRIMARY KEY, doc TEXT, lang TEXT)");
  (void)db->execute("INSERT INTO d VALUES (1, 'die Katzen', 'german'), (2, 'the cats', 'english'), (3, 'the cats', NULL), (4, 'the cats', 'pg_catalog.simple')");
  auto column = [](const Rows& r) {
    std::vector<std::string> out;
    for (const auto& row : r.rows) out.push_back(row.at(0) == Value{} ? "NULL" : to_text(row.at(0), r.types.at(0)));
    return out;
  };
  CHECK(column(db->execute("SELECT to_tsvector(lang::regconfig, doc) FROM d ORDER BY id")) ==
        std::vector<std::string>{"'katz':2", "'cat':2", "NULL", "'cats':2 'the':1"});
  CHECK(column(db->execute("SELECT id FROM d WHERE to_tsvector(lang::regconfig, doc) @@ plainto_tsquery(lang::regconfig, 'cats') ORDER BY id")) ==
        std::vector<std::string>{"2", "4"});
  CHECK(state_of([&] { (void)db->execute("SELECT to_tsvector(doc::regconfig, doc) FROM d"); }) == "42602");
  CHECK(state_of([&] { (void)db->execute("SELECT to_tsvector(doc::regconfig, doc) FROM d WHERE id > 9"); }) == "ran");
  // A parameter's, whose name is read whether or not a row reaches it.
  constexpr auto kNamed = "SELECT to_tsvector($1, doc) FROM d WHERE id = $2";
  CHECK(one(db->execute(kNamed, {bytes("simple"), i(2)})) == "'cats':2 'the':1");
  CHECK(state_of([&] { (void)db->execute(kNamed, {bytes("klingon"), i(9)}); }) == "42704");

  // The session's, of a call that names none: a plan reads it at each run.
  constexpr auto kDefault = "SELECT to_tsvector(doc) FROM d WHERE id = 2";
  const ExecutionOptions simple{.text_search_config = "simple"};
  CHECK(one(db->execute(kDefault)) == "'cat':2");
  CHECK(one(db->execute(kDefault, {}, simple)) == "'cats':2 'the':1");
  CHECK(one(db->execute(kDefault, {}, {.text_search_config = "pg_catalog.german"})) == "'cat':2 'the':1");
  CHECK(one(db->execute(kDefault)) == "'cat':2");
  CHECK(state_of([&] { (void)db->execute(kDefault, {}, {.text_search_config = "klingon"}); }) == "42704");
  CHECK(one(db->execute("SELECT to_tsvector('the cats')", {}, simple)) == "'cats':2 'the':1");
  CHECK(one(db->execute("SELECT doc @@ 'cats' FROM d WHERE id = 2", {}, simple)) == "t");
  CHECK(one(db->execute("SELECT ts_headline(doc, 'cats'::tsquery) FROM d WHERE id = 2", {}, simple)) == "the <b>cats</b>");
  CHECK(one(db->execute("SELECT ts_headline(doc, 'cats'::tsquery) FROM d WHERE id = 2")) == "the cats");
  auto t = db->begin();
  CHECK(one(t.execute(kDefault, {}, simple)) == "'cats':2 'the':1");
  // A cursor's is its session's as it opens.
  const auto& all = db->prepare("SELECT to_tsvector(doc) FROM d WHERE id > 1 ORDER BY id");
  for (auto hold : {Holdability::Plain, Holdability::Hold}) {
    auto c = t.open_cursor(all, {}, hold, Scrolling::Any, "simple");
    CHECK(column(c.fetch(1)) == std::vector<std::string>{"'cats':2 'the':1"});
    CHECK(column(c.fetch(1, {})) == std::vector<std::string>{"'cats':2 'the':1"});
  }
  t.rollback();
  // A procedure's is its caller's.
  (void)db->execute(R"(CREATE PROCEDURE lexemes(word TEXT, INOUT n BIGINT) LANGUAGE plpgsql AS $$
BEGIN
  SELECT length(to_tsvector(word)) INTO n FROM d WHERE id = 1;
END $$)");
  CHECK(db->call("lexemes", {bytes("the cats"), i(0)}).rows == std::vector<std::vector<Value>>{{i(1)}});
  CHECK(db->call("lexemes", {bytes("the cats"), i(0)}, simple).rows == std::vector<std::vector<Value>>{{i(2)}});
  // Read by a declaration, an expression and a condition, among constants
  // and variables.
  (void)db->execute(R"(CREATE PROCEDURE counts(word TEXT, INOUT n BIGINT) LANGUAGE plpgsql AS $$
DECLARE
  a BIGINT := 41;
  b BIGINT := length(to_tsvector('the cats dogs'));
BEGIN
  IF n = 0 THEN n := b; ELSE n := length(to_tsvector(word)) + 100; END IF;
  IF 3 < 4 AND 'the' @@ 'the' THEN n := n + 1000; END IF;
END $$)");
  auto counts = [&](std::string_view word, std::int64_t n, const ExecutionOptions& opts = {}) {
    return db->call("counts", {bytes(word), i(n)}, opts).rows.at(0).at(0);
  };
  CHECK(counts("cats", 0) == i(2));
  CHECK(counts("the cats dogs mice", 1) == i(103));
  CHECK(counts("the cats", 0, simple) == i(1003));
  CHECK(counts("the cats", 1, simple) == i(1102));
  // A CHECK's is its writer's, as PostgreSQL's.
  (void)db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, doc TEXT CHECK (to_tsvector(doc) @@ 'cats'::tsquery))");
  CHECK(state_of([&] { (void)db->execute("INSERT INTO c VALUES (1, 'the cats')", {}, simple); }) == "ran");
  CHECK(state_of([&] { (void)db->execute("INSERT INTO c VALUES (2, 'the cats')"); }) == "23514");
}

TEST_CASE("embedded API: a function in FROM is a value beside each row", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_from"};
  auto db = documents(dir);
  auto ids = [&](std::string_view sql, const std::vector<Value>& params = {}) {
    std::vector<std::int64_t> out;
    for (const auto& row : db->execute(std::string{sql}, params).rows) out.push_back(std::get<std::int64_t>(row.at(0)));
    return out;
  };
  auto state = [&](std::string_view sql) { return state_of([&] { (void)db->execute(std::string{sql}); }); };
  using Ids = std::vector<std::int64_t>;
  CHECK(ids("SELECT id, ts_rank(to_tsvector(doc), query) AS rank FROM d, to_tsquery('cat | dog') query "
            "WHERE query @@ to_tsvector(doc) ORDER BY rank DESC, id LIMIT 2") == Ids{4, 1});
  CHECK(ids("SELECT id FROM d, to_tsquery($1) AS query WHERE to_tsvector(doc) @@ query ORDER BY id", {bytes("cat")}) == Ids{1, 4});
  CHECK(ids("SELECT id FROM d CROSS JOIN LATERAL to_tsvector(doc) v(lexemes) JOIN to_tsquery('dog') ON lexemes @@ to_tsquery ORDER BY id") ==
        Ids{2, 4});
  CHECK(ids("SELECT id FROM d WHERE EXISTS (SELECT 1 FROM d e, to_tsquery('fat') z WHERE e.id = d.id AND to_tsvector(e.doc) @@ z)") == Ids{1});
  auto star = db->execute("SELECT * FROM to_tsquery('cat') q, d, length('abc') n WHERE d.id = 2");
  CHECK(star.columns == std::vector<std::string>{"q", "id", "doc", "q", "n"});
  CHECK(star.rows.at(0).at(4) == i(3));
  CHECK(one(db->execute("SELECT x FROM upper('abc') x")) == "ABC");
  // As a view's, a name is read where it is written.
  (void)db->execute("CREATE VIEW found AS SELECT id, query::text AS q FROM d, to_tsquery('english', 'cat') query WHERE to_tsvector('english', doc) @@ query");
  CHECK(ids("SELECT id FROM found ORDER BY id") == Ids{1, 4});
  (void)db->execute("INSERT INTO d SELECT id + 10, doc, 'x' FROM d, to_tsquery('fat') f WHERE to_tsvector(doc) @@ f");
  CHECK(ids("SELECT id FROM d WHERE q = 'x'") == Ids{11});

  CHECK(state("SELECT q FROM d, to_tsquery('cat') q") == "42702");
  CHECK(state("SELECT z.nope FROM d, to_tsquery('cat') z") == "42703");
  CHECK(state("SELECT z FROM to_tsquery('cat') z(a, b)") == "42P10");
  CHECK(state("SELECT v FROM to_tsvector(doc) v, d") == "42703");
  CHECK(state("SELECT v FROM to_tsvector(d.doc) v, d") == "42P01");
  CHECK(state("SELECT z FROM nope, to_tsquery('cat') z") == "42P01");
  CHECK(state("SELECT id, z FROM d, length(doc) z FOR UPDATE OF z") == "0A000");
  CHECK(state("SELECT id, z FROM d, length(doc) z FOR UPDATE OF d") == "ran");
  // A chain whose every item names the one before it three times.
  auto chain = [](int items) {
    std::string sql = "SELECT v" + std::to_string(items) + " FROM d, lower(doc) v0";
    for (int n = 1; n <= items; ++n) {
      const auto before = "v" + std::to_string(n - 1);
      sql += ", translate(" + before + ", " + before + ", " + before + ") v" + std::to_string(n);
    }
    return sql;
  };
  CHECK(state(chain(5)) == "ran");
  CHECK(state(chain(12)) == "54001");
  // The bound is the statement's: of all its arms and subqueries, and of the
  // chains of the views it reads.
  std::string doubling = "FROM length('ab') a0";
  for (int n = 1; n <= 11; ++n) {
    const auto before = "a" + std::to_string(n - 1);
    doubling += ", abs(" + before + " - " + before + ") a" + std::to_string(n);
  }
  auto arms = [&](int count) {
    std::string sql = "SELECT a11 " + doubling;
    for (int n = 1; n < count; ++n) sql += " UNION ALL SELECT a11 " + doubling;
    return sql;
  };
  CHECK(ids(arms(2)) == Ids{0, 0});
  CHECK(state(arms(32)) == "54001");
  CHECK(state("SELECT id FROM d WHERE id IN (" + arms(16) + ") OR id IN (" + arms(16) + ")") == "54001");
  (void)db->execute("CREATE VIEW chained AS SELECT id, a11 AS v FROM d, " + doubling.substr(5));
  CHECK(ids("SELECT v FROM chained WHERE id = 1") == Ids{0});
  std::string over_view = "SELECT b9 FROM chained, abs(v) b0";
  for (int n = 1; n <= 9; ++n) {
    const auto before = "b" + std::to_string(n - 1);
    over_view += ", abs(" + before + " - " + before + ") b" + std::to_string(n);
  }
  CHECK(state(over_view) == "54001");
  CHECK(state("SELECT d.id FROM to_tsquery('cat') z, d JOIN d e ON to_tsvector(e.doc) @@ z") == "42703");
  for (auto refused : {"SELECT id, z FROM d LEFT JOIN to_tsquery('cat') z ON true", "SELECT id, z FROM to_tsquery('cat') z LEFT JOIN d ON true",
                       "SELECT id, z FROM d FULL JOIN to_tsquery('cat') z ON true", "SELECT id FROM d, to_tsquery('cat') z",
                       "SELECT z, ordinality FROM to_tsquery('cat') WITH ORDINALITY z", "SELECT z FROM random() z", "SELECT z FROM now() z",
                       "SELECT z FROM to_tsquery('cat') z(word)", "SELECT z FROM to_tsquery((SELECT 'a')) z",
                       "SELECT id FROM d, to_tsvector(doc) v WHERE EXISTS (SELECT 1 FROM d e WHERE v @@ to_tsquery(e.q))"}) {
    INFO(refused);
    CHECK(state(refused) == "0A000");
  }
}

TEST_CASE("embedded API: a function in FROM that is not taken is refused as itself", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_from_refused"};
  auto db = Database::open(dir.path());
  for (auto sql : {"CREATE TABLE t (id INTEGER PRIMARY KEY, title TEXT, n INTEGER)", "INSERT INTO t VALUES (1, 'the cats', 3), (2, 'a dog', 1)",
                   "CREATE TABLE u (id INTEGER PRIMARY KEY, x TEXT, m INTEGER)", "INSERT INTO u VALUES (1, 'cat', 8), (2, 'dog', 1)"}) {
    (void)db->execute(sql);
  }
  auto failure = [&](std::string_view sql) -> std::string {
    try {
      (void)db->execute(std::string{sql});
    } catch (const std::exception& e) {
      return std::string{sqlstate(e)} + " " + e.what();
    }
    return "ran";
  };
  struct Refused {
    std::string_view sql, why;
  };
  for (const auto& r : {
           // A join that gives the function's row NULLs, or joins by its column.
           Refused{"SELECT t.id, k, u.id FROM t CROSS JOIN length('abc') k RIGHT JOIN u ON u.id = t.id", "an outer join of a function in FROM"},
           Refused{"SELECT id, k FROM t JOIN length('abc') k(id) USING (id)", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT k.id, title FROM t NATURAL JOIN length('ab') k(id)", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT title, z.id FROM abs(2) z(id) JOIN t USING (id)", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT title, z.id FROM abs(2) z(id) NATURAL JOIN t", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT t.id, q.m FROM t CROSS JOIN abs(8) q(m) NATURAL JOIN u", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT t.id, u.id FROM t CROSS JOIN abs(8) q(m) JOIN u USING (id, m)", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT id, b FROM length('zz') AS b JOIN u USING (id)", "USING or NATURAL join of a function in FROM"},
           Refused{"SELECT t.id, u.id FROM t, length(title) k LEFT JOIN u ON u.id = k", "an outer join of a function in FROM"},
           Refused{"SELECT t.id, w.id FROM t, length(title) k CROSS JOIN u LEFT JOIN u w ON w.id = u.id AND w.m = k",
                   "the ON of an outer join that reads a function in FROM of an item before the join"},
           Refused{"SELECT * FROM length('abc') k CROSS JOIN t JOIN u USING (id)", "a * over USING or NATURAL and a function before it in FROM"},
           // A subquery beside one.
           Refused{"SELECT id, (SELECT x FROM u WHERE u.id = j) FROM t, length(title) k, abs(k) j",
                   "a subquery that reads a function in FROM of a row's columns"},
           Refused{"SELECT id FROM u WHERE EXISTS (SELECT 1 FROM length(x) k, u z WHERE z.m = k)",
                   "a function in FROM that reads a column of the query around it, whose name a later item of its FROM has,"},
           Refused{"SELECT x FROM length('abc') x(c)", "the name of a function in FROM as its row, for the name of its column"},
       }) {
    INFO(r.sql);
    CHECK(failure(r.sql) == "0A000 " + std::string{r.why} + " is not supported yet");
  }
  CHECK(failure("CREATE INDEX px ON t (id) WHERE id IN (SELECT k FROM length('abc') k)") == "0A000 cannot use subquery in index predicate");
  (void)db->execute("CREATE PROCEDURE p(INOUT n BIGINT) LANGUAGE plpgsql AS $$ BEGIN SELECT k INTO n FROM t, length(title) k WHERE id = 1; END $$");
  CHECK(state_of([&] { (void)db->call("p", {i(0)}); }) == "0A000");
  // A view has no parameters, a function's arguments among them.
  CHECK(failure("CREATE VIEW v AS SELECT id, k FROM t, length($1) k") == "42P02 there is no parameter $1");
}

TEST_CASE("embedded API: a long chain of search operators is one value", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_chain"};
  auto db = documents(dir);
  auto chain = [](std::string_view op, int terms, auto&& term) {
    std::string out = term(0);
    for (int n = 1; n < terms; ++n) out += std::string{op} + term(n);
    return out;
  };
  auto constant = [](int n) { return "to_tsquery('simple', 'w" + std::to_string(n) + "')"; };
  auto param = [](int n) { return "to_tsquery('simple', $" + std::to_string(n + 1) + ")"; };
  constexpr auto kTerms = 200;
  std::vector<Value> words;
  std::string document;
  for (int n = 0; n < kTerms; ++n) {
    words.push_back(bytes("w" + std::to_string(n)));
    document += "w" + std::to_string(n) + " ";
  }
  for (auto op : {" && ", " || "}) {
    INFO(op);
    CHECK(one(db->execute("SELECT numnode(" + chain(op, kTerms, constant) + ")")) == std::to_string(2 * kTerms - 1));
    CHECK(one(db->execute("SELECT numnode(" + chain(op, kTerms, param) + ")", words)) == std::to_string(2 * kTerms - 1));
  }
  auto with_document = words;
  with_document.push_back(bytes(document));
  CHECK(one(db->execute("SELECT to_tsvector('simple', $" + std::to_string(kTerms + 1) + ") @@ (" + chain(" && ", kTerms, param) + ")",
                        with_document)) == "t");
  // Left to right, whatever the types are: the third operand joins texts.
  CHECK(one(db->execute("SELECT to_tsvector('simple', doc) || to_tsvector('simple', q) || q FROM d WHERE id = 1")) ==
        "'a':1 'cat':3,4 'fat':2cat");
  CHECK(one(db->execute("SELECT " + chain(" || ", kTerms, [](int) { return "to_tsvector('simple', q)"; }) + " @@ 'cat' FROM d WHERE id = 1")) == "t");
}

TEST_CASE("embedded API: ranks on two threads read the weights of their own statement", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_rank_threads"};
  auto db = documents(dir);
  const auto& s = db->prepare("SELECT ts_rank($1, 'cat:1A,2B,3C,4'::tsvector, 'cat'::tsquery), "
                              "ts_rank_cd($1, 'cat:1A dog:2B'::tsvector, 'cat & dog'::tsquery)");
  auto ranks = [&](std::string_view weights) { return db->execute(s, {bytes(weights)}).rows.at(0); };
  constexpr std::string_view kFirst = "{0.1,0.2,0.4,1}", kSecond = "{1,0.9,0.3,0.05}";
  const auto first = ranks(kFirst), second = ranks(kSecond);
  REQUIRE(first != second);
  std::atomic<int> wrong{0};
  {
    std::vector<std::jthread> threads;
    for (auto [weights, expected] : {std::pair{kFirst, &first}, std::pair{kSecond, &second}}) {
      threads.emplace_back([&, weights, expected] {
        for (int n = 0; n < 300; ++n) wrong += ranks(weights) == *expected ? 0 : 1;
      });
    }
  }
  CHECK(wrong == 0);
}

TEST_CASE("embedded API: a text search's notices come with its statement, each once", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_notices"};
  auto db = documents(dir);
  // A constant's at every run, not only the one that compiled it.
  constexpr auto kConstant = "SELECT id FROM d WHERE to_tsvector('english', doc) @@ to_tsquery('english', 'the')";
  CHECK(messages(db->execute(kConstant)) == Messages{kStopWords});
  CHECK(messages(db->execute(kConstant)) == Messages{kStopWords});
  const auto& prepared = db->prepare(kConstant);
  CHECK(messages(db->execute(prepared, {})) == Messages{kStopWords});
  // A parameter's, and those of rows, however many raise them.
  constexpr auto kParam = "SELECT id FROM d WHERE to_tsvector('english', doc) @@ to_tsquery('english', $1)";
  CHECK(messages(db->execute(kParam, {bytes("the")})) == Messages{kStopWords});
  CHECK(messages(db->execute(kParam, {bytes("dogs")})).empty());
  CHECK(messages(db->execute("SELECT id, to_tsquery('english', q) FROM d")) == Messages{kStopWords, kNoLexemes});
  // An empty query a sort or a subquery carries is not read again.
  CHECK(messages(db->execute("SELECT id, to_tsquery('english', q) FROM d WHERE id <> 4 UNION ALL SELECT 9, 'zz'::tsquery ORDER BY id DESC")) ==
        Messages{kStopWords});
  CHECK(messages(db->execute("SELECT id FROM d WHERE to_tsvector('english', doc) @@ (SELECT to_tsquery('english', q) FROM d WHERE id = 2)")) ==
        Messages{kStopWords});
  auto long_word = db->execute("SELECT to_tsvector('english', $1)", {bytes("a " + std::string(2048, 'x'))});
  REQUIRE(long_word.notices.size() == 1);
  CHECK(long_word.notices[0].sqlstate == "54000");
  CHECK(long_word.notices[0].detail == "Words longer than 2047 characters are ignored.");

  // In a transaction, from a cursor, a procedure and CREATE TABLE AS.
  {
    auto t = db->begin();
    CHECK(messages(t.execute(kParam, {bytes("the")})) == Messages{kStopWords});
    auto c = t.open_cursor(db->prepare(kConstant), {});
    CHECK(messages(c.describe()) == Messages{kStopWords});
    CHECK(messages(c.fetch(10)).empty());
    auto rows = t.open_cursor(db->prepare("SELECT to_tsquery('english', q) FROM d ORDER BY id"), {});
    CHECK(messages(rows.describe()).empty());
    CHECK(messages(rows.fetch(1)).empty());
    CHECK(messages(rows.fetch(3)) == Messages{kStopWords, kNoLexemes});
    // A fetch runs the rows before its own again; their notices were given.
    CHECK(messages(rows.fetch(1)).empty());
    auto held = t.open_cursor(db->prepare("SELECT to_tsquery('english', q) FROM d ORDER BY id"), {}, Holdability::Hold);
    CHECK(messages(held.fetch(2)) == Messages{kStopWords});
    CHECK(messages(held.fetch(1)).empty());
    CHECK(messages(held.fetch(1)) == Messages{kNoLexemes});
    CHECK(t.commit() == CommitOutcome::Committed);
  }
  (void)db->execute(R"(CREATE PROCEDURE find(word TEXT, INOUT n BIGINT) LANGUAGE plpgsql AS $$
BEGIN
  SELECT count(*) INTO n FROM d WHERE to_tsvector('english', doc) @@ plainto_tsquery('english', word);
END $$)");
  auto called = db->call("find", {bytes("the"), i(0)});
  CHECK(messages(called) == Messages{kStopWords});
  CHECK(called.rows == std::vector<std::vector<Value>>{{i(0)}});
  // The constants of a body's own expressions are read as it compiles: their
  // notices come with every CALL.
  (void)db->execute(R"(CREATE PROCEDURE never(INOUT n BIGINT) LANGUAGE plpgsql AS $$
BEGIN
  IF to_tsvector('english', 'cats') @@ to_tsquery('english', 'the') THEN n := 1; END IF;
END $$)");
  for (int run = 0; run < 2; ++run) {
    called = db->call("never", {i(7)});
    CHECK(messages(called) == Messages{kStopWords});
    CHECK(called.rows == std::vector<std::vector<Value>>{{i(7)}});
  }
  auto made = db->execute("CREATE TABLE q AS SELECT id, to_tsquery('english', q)::text AS q FROM d");
  CHECK(made.affected == 4);
  CHECK(messages(made) == Messages{kStopWords, kNoLexemes});
}

TEST_CASE("embedded API: a slow text search ends at its cancel flag and its deadline, while it compiles as while it runs",
          "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_cancel"};
  auto db = documents(dir, {.statement_memory_bytes = 1u << 30});
  auto slow = slow_document();
  auto as_constant = "SELECT to_tsvector('english', '" + slow + "')";
  constexpr auto kAsParam = "SELECT to_tsvector('english', $1)";
  auto in = [](int ms) { return ExecutionOptions{.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{ms}}; };
  CHECK(state_of([&] { (void)db->execute(as_constant, {}, in(50)); }) == "57014");
  CHECK(state_of([&] { (void)db->execute(kAsParam, {bytes(slow)}, in(50)); }) == "57014");
  // The calls that take no options, under bound_search's.
  {
    const auto bound = db->bound_search(in(50));
    CHECK(state_of([&] { (void)db->prepare(as_constant); }) == "57014");
  }
  {
    auto t = db->begin();
    const auto& s = db->prepare(kAsParam);
    const auto bound = db->bound_search(in(50));
    CHECK(state_of([&] { (void)t.open_cursor(s, {bytes(slow)}).fetch(1, in(50)); }) == "57014");
    CHECK(t.is_aborted());
  }
  {
    // A parameter that is a tsquery is read as the cursor opens, by a parser
    // quadratic in its operands.
    std::string words = "a";
    for (int n = 0; n < 200'000; ++n) words += "&a";
    auto t = db->begin();
    const auto& s = db->prepare("SELECT $1::tsquery");
    const auto bound = db->bound_search(in(50));
    CHECK(state_of([&] { (void)t.open_cursor(s, {bytes(words)}); }) == "57014");
  }
  CancelFlag flag;
  std::jthread other{[&] {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    flag.cancel();
  }};
  CHECK(state_of([&] { (void)db->execute(kAsParam, {bytes(slow)}, {.cancel = &flag}); }) == "57014");
}

TEST_CASE("embedded API: a slow rank and a slow headline end at their cancel flag and their deadline", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_cancel_rank"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 1u << 30});
  // 64 words with the same 40 prefixes, each at the most positions a word
  // keeps, and a query of those prefixes: ts_rank compares the positions of
  // every word of a prefix with those of the prefixes before it.
  std::string words, query;
  for (int n = 0; n < 64 * 255; ++n) words += std::string(40, 'a') + std::to_string(n % 64) + " ";
  for (std::size_t n = 1; n <= 40; ++n) query += (n == 1 ? "" : " & ") + std::string(n, 'a') + ":*";
  std::string pairs;
  for (int n = 0; n < 160'000; ++n) pairs += "a b ";
  struct Slow {
    const char* sql;
    const char* before_loops;  // the same text through what comes before them: the parser, the words' positions
    std::vector<Value> params;
  };
  const Slow kSlow[] = {{"SELECT ts_rank(to_tsvector('simple', $1), to_tsquery('simple', $2))",
                         "SELECT to_tsvector('simple', $1) IS NULL, to_tsquery('simple', $2) IS NULL", {bytes(words), bytes(query)}},
                        {"SELECT ts_headline('simple', $1, 'a <-> b'::tsquery, 'MaxFragments=2000000000, MaxWords=2, MinWords=1, ShortWord=0')",
                         "SELECT ts_headline('simple', $1, 'c'::tsquery)", {bytes(pairs)}}};
  for (const auto& slow : kSlow) {
    INFO(slow.sql);
    auto now = std::chrono::steady_clock::now;
    const auto started = now();
    (void)db->execute(slow.before_loops, slow.params);
    const auto in_loops = 2 * (now() - started) + std::chrono::milliseconds{50};
    const auto& s = db->prepare(slow.sql);
    CHECK(state_of([&] { (void)db->execute(s, slow.params, {.deadline = now() + in_loops}); }) == "57014");
    CancelFlag flag;
    std::jthread other{[&] {
      std::this_thread::sleep_for(in_loops);
      flag.cancel();
    }};
    CHECK(state_of([&] { (void)db->execute(s, slow.params, {.cancel = &flag}); }) == "57014");
  }
}

TEST_CASE("embedded API: a slow constant ends at its deadline in a transaction DDL has passed too", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_cancel_ddl"};
  auto db = documents(dir, {.statement_memory_bytes = 1u << 30});  // the deadline comes first, not the memory's bound
  (void)db->execute("CREATE PROCEDURE slow(INOUT n INTEGER) LANGUAGE plpgsql AS $$ BEGIN IF to_tsvector('english', '" + slow_document() +
                    "') @@ 'x'::tsquery THEN n := 1; END IF; END $$");
  // In a transaction whose catalog another session's DDL has passed: no
  // catalog changes how a cancel, a deadline or a limit ends a statement, so
  // none is 40001.
  auto passed = [&](auto&& run) {
    auto t = db->begin();
    CHECK(t.execute("SELECT id FROM d WHERE id = 1").rows.size() == 1);  // pinned
    (void)db->execute("CREATE TABLE other (id INTEGER PRIMARY KEY)");
    auto out = state_of([&] { run(t); });
    t.rollback();
    (void)db->execute("DROP TABLE other");
    return out;
  };
  auto soon = [] { return ExecutionOptions{.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{50}}; };
  CHECK(passed([&](Transaction& t) { (void)t.execute("SELECT to_tsvector('english', '" + slow_document() + "') FROM d", {}, soon()); }) == "57014");
  CHECK(passed([&](Transaction& t) { (void)t.call("slow", {std::int64_t{0}}, soon()); }) == "57014");
  CHECK(passed([](Transaction& t) { (void)t.execute("SELECT '" + std::string(5000, 'a') + "'::tsvector FROM d"); }) == "54000");
  CHECK(passed([](Transaction& t) { (void)t.execute("SELECT nosuch FROM d"); }) == "40001");
}

TEST_CASE("embedded API: a text search counts towards its statement's memory", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_memory"};
  auto db = documents(dir, {.statement_memory_bytes = 256u << 10});
  std::string words;
  for (int n = 0; n < 20'000; ++n) words += "w" + std::to_string(n) + " ";
  constexpr auto kAsParam = "SELECT to_tsvector('english', $1)";
  CHECK(state_of([&] { (void)db->execute(kAsParam, {bytes(words)}); }) == "54000");
  CHECK(state_of([&] { (void)db->execute("SELECT to_tsvector('english', '" + words + "')"); }) == "54000");
  CHECK(state_of([&] { (void)db->execute(kAsParam, {bytes("a few words")}); }) == "ran");
  // ts_headline's options, which it keeps while it reads them.
  std::string options;
  for (int n = 0; n < 5'000; ++n) options += "MaxWords=9,";
  constexpr auto kHeadline = "SELECT ts_headline('simple', 'a b', 'a'::tsquery, $1)";
  CHECK(state_of([&] { (void)db->execute(kHeadline, {bytes(options + "MinWords=3")}); }) == "54000");
  CHECK(state_of([&] { (void)db->execute(kHeadline, {bytes("MaxWords=9,MinWords=3")}); }) == "ran");
}

TEST_CASE("embedded API: what a text search is refused in, until its stage lands", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_refused"};
  auto db = documents(dir);
  auto state = [&](std::string_view sql) { return state_of([&] { (void)db->execute(std::string{sql}); }); };
  // A column of either type is no key and has no order.
  CHECK(state("CREATE TABLE v (id INTEGER PRIMARY KEY, v tsvector, q tsquery)") == "ran");
  for (auto key : {"v tsvector PRIMARY KEY", "id INTEGER PRIMARY KEY, q tsquery UNIQUE", "id INTEGER PRIMARY KEY, v tsvector, UNIQUE (id, v)"}) {
    INFO(key);
    CHECK(state("CREATE TABLE k (" + std::string{key} + ")") == "0A000");
  }
  CHECK(state("CREATE INDEX v_v ON v (v)") == "0A000");
  CHECK(state("CREATE INDEX v_q ON v (id, q)") == "0A000");
  for (auto ordered : {"SELECT id FROM v WHERE v < 'a'", "SELECT v >= 'a' FROM v", "SELECT id FROM v WHERE q BETWEEN 'a' AND 'b'",
                       "SELECT 'a'::tsvector > 'b'", "SELECT id FROM v WHERE v <= ANY (SELECT v FROM v)", "SELECT id FROM v ORDER BY v",
                       "SELECT q FROM v UNION SELECT q FROM v ORDER BY 1", "SELECT array_agg(id::text ORDER BY v) FROM v",
                       "SELECT v FROM v GROUP BY v HAVING v > 'a'"}) {
    INFO(ordered);
    CHECK(state(ordered) == "0A000");
  }
  CHECK(state("SELECT min(v) FROM v") == "42883");
  // An index of a search, or of the rows one keeps, a constant's included,
  // of a table without rows too, where a predicate is otherwise taken.
  CHECK(state("CREATE TABLE empty (id INTEGER PRIMARY KEY, doc TEXT, q TEXT)") == "ran");
  CHECK(state("CREATE INDEX e_id ON empty (id) WHERE id > 0") == "ran");
  for (auto index : {"USING gin (to_tsvector('english', doc))", "USING gist (to_tsvector('english', doc))",
                     "(to_tsvector('english', doc))", "(id) WHERE to_tsvector('english', doc) @@ 'cat'::tsquery",
                     "(id) WHERE to_tsvector('cats') @@ 'cat'::tsquery", "(id) WHERE id > 0 AND doc @@ 'cat'",
                     "(id) WHERE 'cats' @@ 'cat'"}) {
    INFO(index);
    CHECK(state("CREATE INDEX d_doc ON d " + std::string{index}) == "0A000");
    CHECK(state("CREATE INDEX e_doc ON empty " + std::string{index}) == "0A000");
  }
  for (auto absent : {"'a'::tsquery @> 'b'::tsquery", "to_tsquery(q) <@ 'b'", "doc @@ ANY(ARRAY['cat', 'dog'])",
                      "ts_rewrite(to_tsquery(q), 'a', 'b')", "ts_delete(to_tsvector(doc), 'a')", "ts_filter(to_tsvector(doc), '{a}')",
                      "ts_lexize('english_stem', doc)", "tsvector_to_array(to_tsvector(doc))", "array_to_tsvector('{a}')",
                      "ts_headline('english', '{}'::jsonb, 'a')", "json_to_tsvector('english', '{}', '\"all\"')",
                      "to_tsvector(3734, doc)", "to_tsvector('13000'::regconfig, doc)", "to_tsvector('-', doc)",
                      "to_tsvector(id::regconfig, doc)", "array_agg(to_tsvector(doc))"}) {
    INFO(absent);
    CHECK(state("SELECT " + std::string{absent} + " FROM d") == "0A000");
  }
  CHECK(state("SELECT id FROM d WHERE doc @@ ALL (SELECT q FROM d)") == "0A000");
  CHECK(state("SELECT * FROM unnest('a b'::tsvector)") == "0A000");
  CHECK(state("SELECT unnest('a b'::tsvector)") == "0A000");
  CHECK(state("CREATE TEXT SEARCH CONFIGURATION mine (COPY = pg_catalog.english)") == "0A000");
  CHECK(state("SELECT DISTINCT to_tsvector('english', doc) FROM d") == "ran");
  CHECK(state("SELECT id FROM d ORDER BY to_tsvector('english', doc)") == "0A000");
  CHECK(state("SELECT to_tsvector('klingon', doc) FROM d") == "42704");
  // In a CHECK the predicate is evaluated per write, so it is taken.
  CHECK(state("CREATE TABLE c (id INTEGER PRIMARY KEY, doc TEXT CHECK (to_tsvector('english', doc) @@ 'cat'::tsquery))") == "ran");
  CHECK(state("INSERT INTO c VALUES (1, 'cats')") == "ran");
  CHECK(state("INSERT INTO c VALUES (2, 'dogs')") == "23514");
}
