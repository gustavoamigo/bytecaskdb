// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Text search through the embedded API (docs/text_search_design.md): search
// values as parameters and results, notices from every way of running a
// statement, and what ends a text search early, while a statement compiles
// as while it runs. The results and errors themselves are compared with
// PostgreSQL in tests/functional/cases/postgresql/text_search.yaml and the
// proof machine.

#include <catch2/catch_test_macros.hpp>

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
  // A value with no binary form a client could send back is refused before
  // the write is committed.
  const std::vector<Value> deep{bytes([] {
    std::string s;
    for (int n = 0; n < 33; ++n) s += "!(";
    return s + "a" + std::string(33, ')');
  }())};
  CHECK(state_of([&] { (void)db->execute("INSERT INTO d VALUES (10, 'x', 'y') RETURNING to_tsquery('simple', $1)", deep, binary); }) == "54000");
  CHECK(db->execute("SELECT count(*) FROM d WHERE id = 10").rows == Values{{i(0)}});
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
}

TEST_CASE("embedded API: what a text search is refused in, until its stage lands", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_refused"};
  auto db = documents(dir);
  auto state = [&](std::string_view sql) { return state_of([&] { (void)db->execute(std::string{sql}); }); };
  CHECK(state("CREATE TABLE v (id INTEGER PRIMARY KEY, v tsvector)") == "0A000");
  CHECK(state("CREATE TABLE v AS SELECT id, to_tsvector('english', doc) AS v FROM d") == "0A000");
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
  for (auto absent : {"'a'::tsquery && 'b'::tsquery", "to_tsquery(q) && 'b'", "'a'::tsquery || 'b'::tsquery", "'a'::tsquery @> 'b'::tsquery",
                      "to_tsquery(q) <@ 'b'", "!! to_tsquery(q)", "to_tsquery(q) <-> to_tsquery(q)", "'a b'::tsvector || 'c'::tsvector",
                      "doc @@ ANY(ARRAY['cat', 'dog'])", "ts_rank(to_tsvector(doc), to_tsquery(q))",
                      "ts_headline(doc, to_tsquery(q))", "setweight(to_tsvector(doc), 'A')", "strip(to_tsvector(doc))",
                      "array_agg(to_tsvector(doc))"}) {
    INFO(absent);
    CHECK(state("SELECT " + std::string{absent} + " FROM d") == "0A000");
  }
  CHECK(state("SELECT id FROM d WHERE doc @@ ALL (SELECT q FROM d)") == "0A000");
  CHECK(state("SELECT * FROM unnest('a b'::tsvector)") == "0A000");
  CHECK(state("SELECT unnest('a b'::tsvector)") == "0A000");
  CHECK(state("CREATE TEXT SEARCH CONFIGURATION mine (COPY = pg_catalog.english)") == "0A000");
  CHECK(state("SELECT to_tsvector(q::regconfig, doc) FROM d") == "0A000");
  CHECK(state("SELECT DISTINCT to_tsvector('english', doc) FROM d") == "0A000");
  CHECK(state("SELECT id FROM d ORDER BY to_tsvector('english', doc)") == "0A000");
  CHECK(state("SELECT to_tsvector('klingon', doc) FROM d") == "42704");
  // In a CHECK the predicate is evaluated per write, so it is taken.
  CHECK(state("CREATE TABLE c (id INTEGER PRIMARY KEY, doc TEXT CHECK (to_tsvector('english', doc) @@ 'cat'::tsquery))") == "ran");
  CHECK(state("INSERT INTO c VALUES (1, 'cats')") == "ran");
  CHECK(state("INSERT INTO c VALUES (2, 'dogs')") == "23514");
}
