// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Columns of tsvector and tsquery through the embedded API
// (docs/text_search_design.md, *Values and stored columns*): written, read,
// compared, grouped and joined as values; their DEFAULTs, kept as text;
// CREATE TABLE AS; and a damaged value. What PostgreSQL 17 gives for the same
// statements is compared in tests/functional/cases/postgresql/text_search.yaml
// and the proof machine.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"

import bytecask.sql.api;
import bytecask.sql.text;
import bytecask.sql.tests.util;

using namespace bytecask::sql;
using sql_test::bytes;

namespace {

using Lines = std::vector<std::string>;

// Each row's values as text, joined by |.
auto lines(const Rows& r) -> Lines {
  Lines out;
  for (const auto& row : r.rows) {
    auto& line = out.emplace_back();
    for (std::size_t i = 0; i < row.size(); ++i) {
      if (i > 0) line += "|";
      line += std::holds_alternative<std::monostate>(row[i]) ? "NULL" : to_text(row[i], r.types[i]);
    }
  }
  return out;
}

auto state_of(Database& db, std::string_view sql, const std::vector<Value>& params = {}) -> std::string {
  try {
    (void)db.execute(sql, params);
  } catch (const std::exception& e) {
    return std::string{sqlstate(e)};
  }
  return "ran";
}

// s (id, v tsvector, q tsquery, t text): 1 and 2 hold equal values written
// another way, 3 holds NULLs, 5 and 6 queries PostgreSQL's text shows alike.
auto stored(const sql_test::TempDir& dir) {
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE s (id INTEGER PRIMARY KEY, v tsvector, q tsquery, t TEXT)");
  (void)db->execute("INSERT INTO s VALUES (1, 'b:2A a:1', 'a & b', 'x'), (2, 'a:1 b:2A b', ' ''a''&''b'' ', 'y')");
  (void)db->execute("INSERT INTO s (id) VALUES (3)");
  (void)db->execute("INSERT INTO s SELECT 4, to_tsvector('english', 'fat cats'), to_tsquery('english', 'cats & (dogs | rats)'), 'z' FROM s WHERE id = 1");
  (void)db->execute("INSERT INTO s VALUES (5, $1, $2, NULL), (6, 'a b', 'a | (b | c)', NULL)", {bytes(""), bytes("a | b | c")});
  return db;
}

}  // namespace

TEST_CASE("text search columns: what is written is read back, by every way of writing it", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_columns"};
  const Lines whole{"1|'a':1 'b':2A|'a' & 'b'|x",
                    "2|'a':1 'b':2A|'a' & 'b'|y",
                    "3|NULL|NULL|NULL",
                    "4|'cat':2 'fat':1|'cat' & ( 'dog' | 'rat' )|z",
                    "5||'a' | 'b' | 'c'|NULL",
                    "6|'a' 'b'|'a' | 'b' | 'c'|NULL"};
  {
    auto db = stored(dir);
    const auto r = db->execute("SELECT * FROM s ORDER BY id");
    CHECK(r.types[1] == SqlType{SqlKind::TsVector});
    CHECK(r.types[2] == SqlType{SqlKind::TsQuery});
    CHECK(lines(r) == whole);
    CHECK(lines(db->execute("SELECT id FROM s WHERE v @@ q ORDER BY id")) == Lines{"1", "2", "6"});
    CHECK(lines(db->execute("SELECT v::text || '!', length(v), strip(v), numnode(q) FROM s WHERE id = 1")) ==
          Lines{"'a':1 'b':2A!|2|'a' 'b'|3"});
  }
  auto db = Database::open(dir.path());
  CHECK(lines(db->execute("SELECT * FROM s ORDER BY id")) == whole);
  // UPDATE: of a constant, a parameter, an expression of the row, another
  // column alone; and RETURNING.
  CHECK(lines(db->execute("UPDATE s SET v = 'z:3', q = $1 WHERE id = 3 RETURNING v, q", {bytes("!z")})) == Lines{"'z':3|!'z'"});
  CHECK(lines(db->execute("UPDATE s SET v = v || to_tsvector('english', t), t = 'new' WHERE id = 1 RETURNING v, q, t")) ==
        Lines{"'a':1 'b':2A 'x':3|'a' & 'b'|new"});
  CHECK(lines(db->execute("UPDATE s SET t = NULL WHERE id = 6 RETURNING v, q = 'a | (b | c)', q = 'a | b | c'")) == Lines{"'a' 'b'|t|f"});
  CHECK(lines(db->execute("DELETE FROM s WHERE q = 'a | (b | c)' RETURNING id")) == Lines{"6"});
  // A column of text takes PostgreSQL's text of a value, its shape or not.
  (void)db->execute("INSERT INTO s (id, t) VALUES (7, 'a | (b | c)'::tsquery), (8, 'b a'::tsvector)");
  (void)db->execute("UPDATE s SET t = 'x & (y & z)'::tsquery WHERE id = 5");
  CHECK(lines(db->execute("SELECT t FROM s WHERE id IN (5, 7, 8) ORDER BY id")) == Lines{"'x' & 'y' & 'z'", "'a' | 'b' | 'c'", "'a' 'b'"});
  // And a value of another type is none of theirs.
  for (auto wrong : {"INSERT INTO s (id, v) VALUES (9, 'x'::text)", "INSERT INTO s (id, v) VALUES (9, 5)", "UPDATE s SET v = t",
                     "UPDATE s SET v = q", "INSERT INTO s (id, q) VALUES (9, 'a'::tsvector)"}) {
    INFO(wrong);
    CHECK(state_of(*db, wrong) == "42804");
  }
  CHECK(state_of(*db, "INSERT INTO s (id, v) VALUES (9, 'a:')") == "42601");
  CHECK(state_of(*db, "INSERT INTO s (id, q) VALUES (9, $1)", {bytes("a &")}) == "42601");
}

TEST_CASE("text search columns: equal values are one value to =, IN, DISTINCT, GROUP BY, set operations and joins",
          "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_equal"};
  auto db = stored(dir);
  auto run = [&](std::string_view sql, const std::vector<Value>& params = {}) { return lines(db->execute(sql, params)); };
  CHECK(run("SELECT id FROM s WHERE v = 'b:2A a:1' ORDER BY id") == Lines{"1", "2"});
  CHECK(run("SELECT id FROM s WHERE v = $1 AND q = $2 ORDER BY id", {bytes("b:2A a:1"), bytes("a&b")}) == Lines{"1", "2"});
  CHECK(run("SELECT id FROM s WHERE v <> 'b:2A a:1' ORDER BY id") == Lines{"4", "5", "6"});
  CHECK(run("SELECT id FROM s WHERE v IN ('', 'a b') ORDER BY id") == Lines{"5", "6"});
  // A weight, a prefix mark and a grouping tell two queries apart.
  CHECK(run("SELECT 'a'::tsvector = 'a:1', 'a'::tsquery = 'a:*', 'a'::tsquery = 'a:A', 'a|(b|c)'::tsquery = 'a|b|c', 'a&b'::tsquery = '(a)&b'") ==
        Lines{"f|f|f|f|t"});
  CHECK(run("SELECT count(DISTINCT v), count(DISTINCT q) FROM s") == Lines{"4|4"});
  CHECK(run("SELECT count(*) FROM s GROUP BY v ORDER BY 1") == Lines{"1", "1", "1", "1", "2"});
  CHECK(run("SELECT v, count(*) FROM s WHERE id < 4 GROUP BY v ORDER BY 2") == Lines{"NULL|1", "'a':1 'b':2A|2"});
  CHECK(run("SELECT strip(v), min(id) FROM s GROUP BY strip(v) ORDER BY 2") == Lines{"'a' 'b'|1", "NULL|3", "'cat' 'fat'|4", "|5"});
  CHECK(run("SELECT DISTINCT q FROM s WHERE id <= 3").size() == 2);
  CHECK(run("SELECT v FROM s INTERSECT SELECT strip(v) FROM s").size() == 3);
  CHECK(run("SELECT q FROM s EXCEPT SELECT q FROM s WHERE id <> 6") == Lines{"'a' | 'b' | 'c'"});
  CHECK(run("SELECT a.id, b.id FROM s a JOIN s b ON a.v = b.v AND a.id < b.id") == Lines{"1|2"});
  CHECK(run("SELECT a.id, b.id FROM s a LEFT JOIN s b ON a.q = b.q AND a.id <> b.id WHERE a.id <= 3 ORDER BY a.id") ==
        Lines{"1|2", "2|1", "3|NULL"});
  CHECK(run("SELECT id FROM s WHERE v IN (SELECT v FROM s WHERE id = 1) ORDER BY id") == Lines{"1", "2"});
  CHECK(run("SELECT id FROM s WHERE q = (SELECT q FROM s WHERE id = 1) ORDER BY id") == Lines{"1", "2"});
  // <> ANY, = ALL and their like, over 0, 1 and 2 values, and a NULL.
  CHECK(run("SELECT id FROM s WHERE v <> ANY (SELECT v FROM s WHERE id > 9)").empty());
  CHECK(run("SELECT id FROM s WHERE v <> ANY (SELECT v FROM s WHERE id = 1) ORDER BY id") == Lines{"4", "5", "6"});
  CHECK(run("SELECT id FROM s WHERE v <> ANY (SELECT v FROM s WHERE id >= 5) ORDER BY id") == Lines{"1", "2", "4", "5", "6"});
  CHECK(run("SELECT id FROM s WHERE v = ALL (SELECT v FROM s WHERE id <= 2) ORDER BY id") == Lines{"1", "2"});
  CHECK(run("SELECT id FROM s WHERE v = ALL (SELECT v FROM s WHERE id <= 3)").empty());
  CHECK(run("SELECT id FROM s WHERE v <> ALL (SELECT v FROM s WHERE id IN (1, 6)) ORDER BY id") == Lines{"4", "5"});
  // A literal beside a value is read as one, whichever comes first.
  CHECK(run("SELECT NULLIF(v, 'a b'), NULLIF('b  a', v), CASE v WHEN ' b a ' THEN 'yes' END FROM s WHERE id IN (1, 6) ORDER BY id") ==
        Lines{"'a':1 'b':2A|'a' 'b'|NULL", "NULL|NULL|yes"});
  (void)db->execute("CREATE TABLE j (id INTEGER PRIMARY KEY, j JSONB)");
  (void)db->execute("INSERT INTO j VALUES (1, '[2]')");
  CHECK(run("SELECT NULLIF('[1 ]', j) FROM j") == Lines{"[1]"});
  // Their bytes are no order: none is given.
  for (auto ordered : {"SELECT strip(v) FROM s GROUP BY strip(v) ORDER BY strip(v)", "SELECT strip(v) AS w FROM s GROUP BY 1 ORDER BY w",
                       "SELECT DISTINCT strip(v) FROM s ORDER BY 1", "SELECT DISTINCT q FROM s ORDER BY q",
                       "SELECT v FROM s GROUP BY v ORDER BY v"}) {
    INFO(ordered);
    CHECK(state_of(*db, ordered) == "0A000");
  }
}

TEST_CASE("text search columns: a DEFAULT, a CHECK, NOT NULL and a partial index of one", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_default"};
  // 3 pairs of parentheses with 29 NOTs before each: PostgreSQL reads it, and
  // so does a sanitizer build, whose frames are several times as large.
  std::string deep = "a";
  for (int n = 0; n < 3; ++n) deep = std::string(29, '!') + "(a | " + deep + ")";
  {
    auto db = Database::open(dir.path());
    const auto made = db->execute(
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v tsvector NOT NULL DEFAULT 'b a:1A', q tsquery DEFAULT 'a | (b | c)', "
        "e tsquery DEFAULT '', CHECK (length(v) > 1))");
    // Read once, as the table is made, and by no INSERT.
    REQUIRE(made.notices.size() == 1);
    CHECK(made.notices[0].message == "text-search query doesn't contain lexemes: \"\"");
    CHECK(state_of(*db, "CREATE INDEX t_v ON t (id) WHERE length(v) > 2") == "ran");
    CHECK(db->execute("INSERT INTO t (id) VALUES (1)").notices.empty());
    CHECK(state_of(*db, "INSERT INTO t VALUES (2, NULL)") == "23502");
    CHECK(state_of(*db, "INSERT INTO t VALUES (2, 'a')") == "23514");
    CHECK(state_of(*db, "UPDATE t SET v = strip(v) || 'a', id = 2 WHERE id = 1") == "ran");
    CHECK(state_of(*db, "UPDATE t SET v = 'a'") == "23514");
    auto t = db->begin();
    CHECK(t.execute("ALTER TABLE t ADD COLUMN f tsquery DEFAULT ' '").notices.size() == 1);
    t.rollback();
    CHECK(db->execute("CREATE SCHEMA x CREATE TABLE y (id INTEGER PRIMARY KEY, q tsquery DEFAULT '')").notices.size() == 1);
    (void)db->execute("ALTER TABLE t ADD COLUMN d tsquery DEFAULT '" + deep + "'");
    (void)db->execute("INSERT INTO t (id, v) VALUES (3, 'a b c')");
    (void)db->execute("UPDATE t SET v = v || 'd e' WHERE id = 2");
    (void)db->execute("UPDATE t SET v = 'a b' WHERE id = 3");
    CHECK(lines(db->execute("SELECT id FROM t WHERE length(v) > 2")) == Lines{"2"});
  }
  auto db = Database::open(dir.path());
  CHECK(lines(db->execute("INSERT INTO t (id) VALUES (4) RETURNING v, q = 'a | (b | c)', e, d = $1", {bytes(deep)})) == Lines{"'a':1A 'b'|t||t"});
  CHECK(lines(db->execute("SELECT column_default FROM information_schema.columns WHERE table_name = 't' AND column_name IN ('v', 'q') "
                          "ORDER BY ordinal_position")) == Lines{"'''a'':1A ''b'''::tsvector", "'''a'' | ''b'' | ''c'''::tsquery"});
  for (auto wrong : {"v tsvector DEFAULT 5", "v tsvector DEFAULT 'a'::text", "v tsvector DEFAULT 'a'::tsquery", "n INTEGER DEFAULT 'a'::tsvector"}) {
    INFO(wrong);
    CHECK(state_of(*db, "CREATE TABLE w (id INTEGER PRIMARY KEY, " + std::string{wrong} + ")") == "42804");
  }
  CHECK(state_of(*db, "CREATE TABLE w (id INTEGER PRIMARY KEY, v tsvector DEFAULT 'a:')") == "42601");
  CHECK(state_of(*db, "CREATE TABLE w (id INTEGER PRIMARY KEY, v tsvector(5))") == "42601");
  CHECK(state_of(*db, "CREATE DOMAIN w AS tsvector") == "0A000");
}

TEST_CASE("text search columns: a table made from a query holds its values, whatever form its results are asked in", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_ctas"};
  auto db = stored(dir);
  auto same = [&](std::string_view table) {
    return lines(db->execute("SELECT count(*) FROM s JOIN " + std::string{table} + " c ON c.id = s.id AND c.v = s.v AND c.q = s.q"));
  };
  for (const std::int16_t format : {std::int16_t{0}, std::int16_t{1}}) {
    INFO(format);
    const auto n = std::to_string(format);
    const std::array formats{format};
    ExecutionOptions opts;
    opts.result_formats = formats;
    CHECK(db->execute("CREATE TABLE a" + n + " AS SELECT id, v, q FROM s", {}, opts).affected == 6);
    CHECK(same("a" + n) == Lines{"5"});
    (void)db->execute("SELECT id, v, q INTO b" + n + " FROM s", {}, opts);
    CHECK(same("b" + n) == Lines{"5"});
    auto t = db->begin();
    (void)t.execute("CREATE TABLE c" + n + " AS SELECT id, v, q FROM s", {}, opts);
    CHECK(t.commit() == CommitOutcome::Committed);
    CHECK(same("c" + n) == Lines{"5"});
    auto z = db->begin({.isolation = Isolation::Serializable});
    (void)z.execute("CREATE TABLE e" + n + " AS SELECT id, v, q FROM s", {}, opts);
    CHECK(z.commit() == CommitOutcome::Committed);
    CHECK(same("e" + n) == Lines{"5"});
  }
}

TEST_CASE("text search columns: a value that is none is BC_E_CORRUPT wherever it is read", "[sql][api][tsearch]") {
  sql_test::TempDir dir{"api_tsearch_corrupt"};
  {
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER, v tsvector, q tsquery, CHECK (n > 0))");
    (void)db->execute("INSERT INTO t VALUES (1, 1, 'word:1', NULL), (2, 2, NULL, 'word & last')");
  }
  {
    // The count of words, the first four bytes of a value, past its end.
    auto engine = bytecask::DB::open(dir.path());
    std::vector<std::pair<Bytes, Bytes>> rows;
    for (const auto& [key, value] : engine.iter_from({}, Bytes{})) {
      const std::string_view text{reinterpret_cast<const char*>(value.data()), value.size()};
      const auto at = text.rfind("word");
      if (at == std::string_view::npos || std::to_integer<int>(key[0]) != 2) continue;  // kNsRow
      rows.emplace_back(Bytes(key.begin(), key.end()), Bytes(value.begin(), value.end()));
    }
    for (auto& [key, value] : rows) {
      const std::string_view text{reinterpret_cast<const char*>(value.data()), value.size()};
      const auto at = text.rfind("word") - (text.contains("last") ? 4 + 3 * 12 : 4 + 4);
      if (at < value.size()) value[at] = std::byte{0x7F};
      engine.put({}, key, value);
    }
    engine.close();
  }
  auto db = Database::open(dir.path());
  auto code = [&](std::string_view sql) {
    try {
      (void)db->execute(sql);
    } catch (const ExecError& e) {
      return static_cast<int>(e.code());
    }
    return 0;
  };
  for (auto read : {"SELECT v FROM t WHERE id = 1", "SELECT * FROM t WHERE id = 1", "SELECT length(v) FROM t WHERE id = 1", "SELECT q FROM t WHERE id = 2",
                    "SELECT count(*) FROM t WHERE v = 'a'", "SELECT v FROM t GROUP BY v", "UPDATE t SET n = 5 WHERE id = 1 RETURNING v",
                    "CREATE TABLE c AS SELECT q FROM t"}) {
    INFO(read);
    CHECK(code(read) == BC_E_CORRUPT);
  }
  // Another column of the row still reads, and the row's failing CHECK shows
  // the value as one that does not.
  CHECK(lines(db->execute("SELECT n FROM t WHERE id = 1")) == Lines{"1"});
  try {
    (void)db->execute("UPDATE t SET n = -1");
    FAIL("a CHECK that is false held");
  } catch (const ExecError& e) {
    CHECK(sqlstate(e) == "23514");
  }
}
