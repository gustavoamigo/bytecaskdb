// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Generated columns through the embedded API (docs/catalog_design.md,
// *Generated columns*): a column holds its expression over its row, whatever
// statement wrote the row; what a statement may give one; adding one to a
// table with rows, and against other writers; what a definition may hold; and
// the plan's part of the guarantee, which the runtime checks. The messages
// PostgreSQL 17 gives for the same statements are compared in
// tests/functional/cases/postgresql/generated_columns.yaml.

#include <catch2/catch_test_macros.hpp>

#include <pthread.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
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

// The SQLSTATE and the message `run` fails with, or "ran".
template <typename Run>
auto failure(Run&& run) -> std::string {
  try {
    (void)std::forward<Run>(run)();
  } catch (const std::exception& e) {
    return std::string{sqlstate(e)} + " " + e.what();
  }
  return "ran";
}

auto failure_of(Database& db, std::string_view sql, const std::vector<Value>& params = {}) -> std::string {
  return failure([&] { return db.execute(sql, params); });
}

auto state_of(Database& db, std::string_view sql, const std::vector<Value>& params = {}) -> std::string {
  return failure_of(db, sql, params).substr(0, 5);
}

// `run` on a thread with a stack of `bytes`.
void on_stack(std::size_t bytes, std::function<void()> run) {
  pthread_attr_t attributes;
  REQUIRE(pthread_attr_init(&attributes) == 0);
  REQUIRE(pthread_attr_setstacksize(&attributes, bytes) == 0);
  pthread_t thread;
  constexpr auto kRun = [](void* f) -> void* {
    (*static_cast<std::function<void()>*>(f))();
    return nullptr;
  };
  REQUIRE(pthread_create(&thread, &attributes, kRun, &run) == 0);
  REQUIRE(pthread_join(thread, nullptr) == 0);
  pthread_attr_destroy(&attributes);
}

constexpr std::string_view kGiven = "428C9 cannot insert a non-DEFAULT value into column \"g\"";
constexpr std::string_view kSet = "428C9 column \"g\" can only be updated to DEFAULT";

}  // namespace

TEST_CASE("generated columns: every way to write a row computes them, over the values as they are stored", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_writes"};
  {
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER GENERATED ALWAYS AS (a + b) STORED, a INTEGER, b INTEGER DEFAULT 5, "
                      "n NUMERIC(5,1), h NUMERIC(6,2) GENERATED ALWAYS AS (n * 2) STORED, c VARCHAR(10), u TEXT GENERATED ALWAYS AS (upper(c)) STORED)");
    auto run = [&](std::string_view sql, const std::vector<Value>& params = {}) { return lines(db->execute(sql, params)); };
    // Positional VALUES fill it too, as DEFAULT only; the columns after it are left out.
    CHECK(run("INSERT INTO t VALUES (1, DEFAULT, 1, 2, 1.25, DEFAULT, 'x', DEFAULT) RETURNING *") == Lines{"1|3|1|2|1.3|2.60|x|X"});
    CHECK(run("INSERT INTO t VALUES (2, DEFAULT, 3) RETURNING *") == Lines{"2|8|3|5|NULL|NULL|NULL|NULL"});
    CHECK(run("INSERT INTO t (a, id, g, b) VALUES ($1, 3, DEFAULT, $2) RETURNING g", {std::int64_t{10}, std::int64_t{20}}) == Lines{"30"});
    CHECK(run("INSERT INTO t (id, a, b) SELECT id + 10, b, a FROM t RETURNING id, g") == Lines{"11|3", "12|8", "13|30"});
    CHECK(run("UPDATE t SET b = NULL WHERE id = 11 RETURNING g, u") == Lines{"NULL|NULL"});
    CHECK(run("UPDATE t SET a = g, b = a, c = 'long' WHERE id = 1 RETURNING g, a, b, u") == Lines{"4|3|1|LONG"});
    CHECK(run("UPDATE t SET g = DEFAULT, a = 100 WHERE id = 1 RETURNING g") == Lines{"101"});
    CHECK(run("UPDATE t SET u = DEFAULT WHERE id = 1 RETURNING u") == Lines{"LONG"});
    CHECK(run("UPDATE t SET id = 50 WHERE id = 1 RETURNING g") == Lines{"101"});
    // ON CONFLICT DO UPDATE: from the row that holds the key, and from the
    // row proposed, whose own generated columns are computed.
    CHECK(run("INSERT INTO t (id, a) VALUES (50, 7) ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a RETURNING g") == Lines{"8"});
    CHECK(run("INSERT INTO t (id, a) VALUES (50, 9) ON CONFLICT (id) DO UPDATE SET b = t.g RETURNING g, a, b") == Lines{"15|7|8"});
    CHECK(run("INSERT INTO t (id, a) VALUES (50, 9), (51, 1) ON CONFLICT (id) DO UPDATE SET b = EXCLUDED.g, g = DEFAULT RETURNING g, a, b") ==
          Lines{"21|7|14", "6|1|5"});
    (void)db->execute("CREATE VIEW v AS SELECT id, a FROM t WHERE id > 0");
    (void)db->execute("INSERT INTO v VALUES (52, 2)");
    (void)db->execute("CREATE PROCEDURE p(k INTEGER) LANGUAGE plpgsql AS $$ BEGIN INSERT INTO t (id, a) VALUES (k, 3); "
                      "UPDATE t SET b = 1 WHERE id = k - 1; END $$");
    (void)db->call("p", {std::int64_t{53}});
    CHECK(run("SELECT id, g FROM t WHERE id > 51 ORDER BY id") == Lines{"52|3", "53|8"});
    CHECK(run("SELECT id FROM t WHERE g IS NOT NULL AND g <> a + b").empty());
    CHECK(run("DELETE FROM t WHERE g = 21 RETURNING u") == Lines{"LONG"});
  }
  auto db = Database::open(dir.path());
  CHECK(lines(db->execute("INSERT INTO t (id, a) VALUES (60, 1) RETURNING g")) == Lines{"6"});
  CHECK(lines(db->execute("SELECT column_name, is_generated, generation_expression FROM information_schema.columns WHERE table_name = 't' "
                          "ORDER BY ordinal_position")) ==
        Lines{"id|NEVER|NULL", "g|ALWAYS|a + b", "a|NEVER|NULL", "b|NEVER|NULL", "n|NEVER|NULL", "h|ALWAYS|n * 2", "c|NEVER|NULL",
              "u|ALWAYS|upper(c)"});
}

TEST_CASE("generated columns: a value given one is 428C9, after what else the statement does wrong", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_given"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, h INTEGER GENERATED ALWAYS AS (a * 2) STORED, "
                    "g INTEGER GENERATED ALWAYS AS (a + 1) STORED)");
  (void)db->execute("CREATE VIEW v AS SELECT id, a, g FROM t");
  for (auto given : {"INSERT INTO t (id, g) VALUES (1, 2)", "INSERT INTO t (id, g) VALUES (1, NULL)", "INSERT INTO t (id, g) VALUES (1, DEFAULT), (2, 3)",
                     "INSERT INTO t (id, g) SELECT 1, 2", "INSERT INTO t (id, g) SELECT id, NULL FROM t WHERE false",
                     "INSERT INTO t (id, g) VALUES (1, 2) ON CONFLICT DO NOTHING", "INSERT INTO v (id, g) VALUES (1, 2)"}) {
    INFO(given);
    CHECK(failure_of(*db, given) == kGiven);
  }
  CHECK(failure_of(*db, "INSERT INTO t (id, g) VALUES (1, $1)", {std::int64_t{1}}) == kGiven);
  for (auto set : {"UPDATE t SET g = 1", "UPDATE t SET g = NULL", "UPDATE t SET g = g", "UPDATE t SET a = 1, g = a WHERE false",
                   "INSERT INTO t (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET g = 1",
                   "INSERT INTO t (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET g = EXCLUDED.g",
                   "INSERT INTO t (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET g = EXCLUDED.a"}) {
    INFO(set);
    CHECK(failure_of(*db, set) == kSet);
  }
  // An UPDATE through a view is refused whatever it sets (#678).
  CHECK(state_of(*db, "UPDATE v SET g = 1") == "0A000");
  // The lowest-numbered column given one is named, in whatever order.
  CHECK(failure_of(*db, "INSERT INTO t (g, h, id) VALUES (1, 2, 3)") == "428C9 cannot insert a non-DEFAULT value into column \"h\"");
  CHECK(state_of(*db, "INSERT INTO t (id, g) VALUES (1, 'x')") == "22P02");
  CHECK(state_of(*db, "INSERT INTO t (id, g, g) VALUES (1, 2, 3)") == "42701");
  CHECK(state_of(*db, "UPDATE t SET g = 1, g = 2") == "42601");
  CHECK(state_of(*db, "UPDATE t SET g = 1, nosuch = 2") == "42703");
  CHECK(db->execute("SELECT * FROM t").rows.empty());
}

TEST_CASE("generated columns: computed before NOT NULL and CHECK are tested, over NULLs too", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_order"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER NOT NULL, b INTEGER, g INTEGER GENERATED ALWAYS AS (100 / a) STORED, "
                    "h INTEGER GENERATED ALWAYS AS (1 / b) STORED, n BOOLEAN GENERATED ALWAYS AS (a IS NULL) STORED, CHECK (g < 100))");
  CHECK(state_of(*db, "INSERT INTO t VALUES (1, NULL, 1)") == "23502");  // not 1 / 0 of the NULL's bytes
  CHECK(state_of(*db, "INSERT INTO t VALUES (1, NULL, 0)") == "22012");
  CHECK(state_of(*db, "INSERT INTO t VALUES (1, 0, 1)") == "22012");
  CHECK(state_of(*db, "INSERT INTO t VALUES (1, 1, 1)") == "23514");
  CHECK(lines(db->execute("INSERT INTO t VALUES (1, 2, NULL) RETURNING g, h, n")) == Lines{"50|NULL|f"});
  // Before the arbiter too, so a row that would be skipped raises.
  CHECK(state_of(*db, "INSERT INTO t VALUES (1, 0, 1) ON CONFLICT DO NOTHING") == "22012");
  CHECK(state_of(*db, "UPDATE t SET b = 0") == "22012");
  CHECK(state_of(*db, "UPDATE t SET a = NULL") == "23502");
  CHECK(state_of(*db, "UPDATE t SET a = 1") == "23514");
  // One the SET's columns don't reach is not computed again: h would raise nothing here.
  CHECK(lines(db->execute("UPDATE t SET a = 4 RETURNING g, h, n")) == Lines{"25|NULL|f"});
  // NOT NULL of the column itself, a range and a length of its type.
  (void)db->execute("CREATE TABLE r (id INTEGER PRIMARY KEY, a INTEGER, t TEXT, s SMALLINT NOT NULL GENERATED ALWAYS AS (a * 2) STORED, "
                    "v VARCHAR(3) GENERATED ALWAYS AS (t) STORED)");
  CHECK(state_of(*db, "INSERT INTO r VALUES (1, NULL)") == "23502");
  CHECK(state_of(*db, "INSERT INTO r VALUES (1, 20000)") == "22003");
  CHECK(state_of(*db, "INSERT INTO r VALUES (1, 1, 'long')") == "22001");
  CHECK(lines(db->execute("INSERT INTO r VALUES (1, 1, 'abc') RETURNING s, v")) == Lines{"2|abc"});
}

TEST_CASE("generated columns: a key, a unique column and a partial index of one follow its value", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_keys"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE k (a INTEGER, g INTEGER GENERATED ALWAYS AS (a * 2) STORED PRIMARY KEY)");
  (void)db->execute("INSERT INTO k VALUES (1), (2)");
  CHECK(state_of(*db, "INSERT INTO k VALUES (1)") == "23505");
  CHECK(state_of(*db, "INSERT INTO k VALUES (NULL)") == "23502");
  (void)db->execute("UPDATE k SET a = a + 10");
  CHECK(lines(db->execute("SELECT g, a FROM k WHERE g > 0 ORDER BY g")) == Lines{"22|11", "24|12"});
  CHECK(lines(db->execute("INSERT INTO k VALUES (11) ON CONFLICT (g) DO UPDATE SET a = 1 RETURNING g")) == Lines{"2"});

  (void)db->execute("CREATE TABLE u (id INTEGER PRIMARY KEY, t TEXT, l TEXT GENERATED ALWAYS AS (lower(t)) STORED UNIQUE)");
  (void)db->execute("CREATE INDEX u_long ON u (l) WHERE length(l) > 3");
  (void)db->execute("INSERT INTO u VALUES (1, 'Abc'), (2, 'LONGER')");
  CHECK(state_of(*db, "INSERT INTO u VALUES (3, 'aBC')") == "23505");
  CHECK(lines(db->execute("SELECT id FROM u WHERE length(l) > 3 ORDER BY l")) == Lines{"2"});
  (void)db->execute("UPDATE u SET t = t || 'DEF' WHERE id = 1");
  (void)db->execute("UPDATE u SET t = 'x' WHERE id = 2");
  CHECK(lines(db->execute("SELECT id, l FROM u WHERE length(l) > 3 ORDER BY l")) == Lines{"1|abcdef"});
  // A write whose WHERE no row meets runs, though it has no row to compute over.
  for (auto none : {"UPDATE u SET t = 'y' WHERE false", "DELETE FROM u WHERE false", "INSERT INTO u (id, t) SELECT id, t FROM u WHERE false",
                    "INSERT INTO u (id, t) SELECT id, t FROM u LIMIT 0", "UPDATE u SET t = 'y' WHERE id = 1 AND NULL RETURNING *"}) {
    INFO(none);
    CHECK(db->execute(none).affected == 0);
  }
  // A foreign key from one, whose parent's rows it follows.
  (void)db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  (void)db->execute("INSERT INTO p VALUES (1), (2)");
  (void)db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, a INTEGER, r INTEGER GENERATED ALWAYS AS (a % 10) STORED REFERENCES p (id) ON DELETE CASCADE)");
  (void)db->execute("INSERT INTO c VALUES (1, 11), (2, 22), (3, NULL)");
  CHECK(state_of(*db, "INSERT INTO c VALUES (4, 13)") == "23503");
  CHECK(state_of(*db, "UPDATE c SET a = 5 WHERE id = 1") == "23503");
  (void)db->execute("UPDATE c SET a = 32 WHERE id = 1");
  (void)db->execute("DELETE FROM p WHERE id = 2");
  CHECK(lines(db->execute("SELECT id FROM c")) == Lines{"3"});
}

TEST_CASE("generated columns: adding one computes it for every row, or changes nothing", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_add"};
  {
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, d TEXT)");
    const auto& insert = db->prepare("INSERT INTO t VALUES ($1, $2, $3)");
    for (std::int64_t id = 1; id <= 300; ++id) (void)db->execute(insert, {id, id % 7 == 0 ? Value{} : Value{id}, bytes(std::format("Word {}", id))});
    // Prepared before the column is there, run after it.
    const auto& update = db->prepare("UPDATE t SET a = $2 WHERE id = $1");
    CHECK(db->execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (a * 2) STORED").affected == 0);
    CHECK(lines(db->execute("SELECT count(*), count(g), sum(g - a) FROM t")) == Lines{"300|258|38829"});
    (void)db->execute(insert, {std::int64_t{301}, std::int64_t{5}, Value{}});
    (void)db->execute(update, {std::int64_t{1}, std::int64_t{50}});
    CHECK(lines(db->execute("SELECT g FROM t WHERE id IN (1, 301) ORDER BY id")) == Lines{"100", "10"});
    // A row it cannot be computed for, or whose value the column does not take.
    CHECK(failure_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER NOT NULL GENERATED ALWAYS AS (a) STORED") ==
          "23502 column \"h\" of relation \"t\" contains null values");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (1 / (id - 200)) STORED") == "22012");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h SMALLINT GENERATED ALWAYS AS (id * 1000) STORED") == "22003");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (g) STORED") == "42P17");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (h) STORED") == "42P17");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN a INTEGER GENERATED ALWAYS AS (id) STORED") == "42701");
    CHECK(state_of(*db, "SELECT h FROM t") == "42703");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER NOT NULL GENERATED ALWAYS AS (coalesce(a, 0)) STORED") == "ran");
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN v tsvector GENERATED ALWAYS AS (to_tsvector('english', d)) STORED") == "ran");
    // Its NOTICEs: those of a constant once, as the column is made.
    const auto made = db->execute("ALTER TABLE t ADD COLUMN q tsquery GENERATED ALWAYS AS (to_tsquery('english', 'the')) STORED");
    CHECK(made.notices.size() == 1);
  }
  auto db = Database::open(dir.path());
  CHECK(lines(db->execute("SELECT count(*) FROM t WHERE (g = a * 2 OR g IS NULL AND a IS NULL) AND h = coalesce(a, 0)")) == Lines{"301"});
  CHECK(lines(db->execute("SELECT id FROM t WHERE v @@ to_tsquery('english', '17 & words')")) == Lines{"17"});
}

TEST_CASE("generated columns: adding one in a transaction sees its rows, and a rollback takes both away", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_txn"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)");
  (void)db->execute("INSERT INTO t VALUES (1, 10)");
  {
    auto t = db->begin();
    (void)t.execute("INSERT INTO t VALUES (2, 20)");
    (void)t.execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (a + 1) STORED");
    (void)t.execute("INSERT INTO t VALUES (3, 30)");
    (void)t.execute("UPDATE t SET a = 11 WHERE id = 1");
    CHECK(lines(t.execute("SELECT id, g FROM t ORDER BY id")) == Lines{"1|12", "2|21", "3|31"});
    t.rollback();
  }
  CHECK(lines(db->execute("SELECT * FROM t")) == Lines{"1|10"});
  {
    // A failure to compute it aborts the transaction, so none commits the column without its values.
    auto t = db->begin();
    CHECK(failure([&] { return t.execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (1 / (a - 10)) STORED"); }).starts_with("22012"));
    CHECK(failure([&] { return t.execute("SELECT 1"); }).starts_with("25P02"));
    t.rollback();
  }
  {
    auto t = db->begin();
    t.savepoint("s");
    CHECK(failure([&] { return t.execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (1 / (a - 10)) STORED"); }).starts_with("22012"));
    t.rollback_to("s");
    (void)t.execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (a + 2) STORED");
    t.savepoint("s2");
    (void)t.execute("ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (a + 3) STORED");
    (void)t.execute("INSERT INTO t VALUES (4, 40)");
    t.rollback_to("s2");
    (void)t.execute("INSERT INTO t VALUES (5, 50)");
    CHECK(t.commit() == CommitOutcome::Committed);
  }
  CHECK(lines(db->execute("SELECT * FROM t ORDER BY id")) == Lines{"1|10|12", "5|50|52"});
}

TEST_CASE("generated columns: a row written while one is added has it, or its writer gets 40001", "[sql][api][generated]") {
  // An empty table included: ADD COLUMN has then no row to rewrite, and a row
  // committed meanwhile would keep a NULL for good.
  for (const auto rows : {0, 2}) {
    CAPTURE(rows);
    sql_test::TempDir dir{"api_generated_race"};
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)");
    for (std::int64_t id = 1; id <= rows; ++id) (void)db->execute("INSERT INTO t VALUES ($1, $1)", {id});
    const auto wrong = "SELECT count(*) FROM t WHERE g IS NULL OR g <> a * 2";
    // Another writer commits a row after ADD COLUMN's snapshot, `races` times.
    std::int64_t next = 100;
    auto races = 2;
    db->after_txn_pin_for_testing([&] {
      if (races == 0) return;
      --races;
      (void)db->execute("INSERT INTO t (id, a) VALUES ($1, 1)", {next++});
    });
    (void)db->execute("ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (a * 2) STORED");
    CHECK(next == 102);
    CHECK(lines(db->execute(wrong)) == Lines{"0"});
    // At every attempt: 40001, and no column.
    races = 100;
    CHECK(state_of(*db, "ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (a * 3) STORED") == "40001");
    races = 0;
    db->after_txn_pin_for_testing({});
    CHECK(state_of(*db, "SELECT h FROM t") == "42703");
    {
      // In a transaction the client runs it again.
      auto t = db->begin();
      (void)t.execute("ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (a * 3) STORED");
      (void)db->execute("INSERT INTO t (id, a) VALUES (200, 7)");
      CHECK(failure([&] { return t.commit(); }).starts_with("40001"));
    }
    {
      // A writer whose snapshot is before the column's commit.
      auto t = db->begin();
      (void)t.execute("INSERT INTO t (id, a) VALUES (201, 8)");
      (void)db->execute("ALTER TABLE t ADD COLUMN h INTEGER GENERATED ALWAYS AS (a * 3) STORED");
      CHECK(failure([&] { return t.commit(); }).starts_with("40001"));
    }
    CHECK(lines(db->execute(wrong)) == Lines{"0"});
    CHECK(lines(db->execute("SELECT count(*) FROM t WHERE h IS NULL OR h <> a * 3")) == Lines{"0"});
    CHECK(lines(db->execute("SELECT count(*) FROM t WHERE id = 200")) == Lines{"1"});
  }
}

TEST_CASE("generated columns: adding one to a table larger than a statement's memory", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_memory"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, d TEXT)");
  // 80 MiB of rows, past the 64 MiB a statement or a transaction may hold.
  const auto& insert = db->prepare("INSERT INTO t VALUES ($1, $2)");
  for (std::int64_t id = 0; id < 80; ++id) (void)db->execute(insert, {id, bytes(std::string(std::size_t{1} << 20, 'x'))});
  {
    auto t = db->begin();
    CHECK(failure([&] { return t.execute("ALTER TABLE t ADD COLUMN n INTEGER GENERATED ALWAYS AS (length(d)) STORED"); }).starts_with("54000"));
  }
  CHECK(failure_of(*db, "ALTER TABLE t ADD COLUMN n INTEGER GENERATED ALWAYS AS (length(d)) STORED") == "ran");
  CHECK(lines(db->execute("SELECT count(*), sum(n) FROM t")) == Lines{std::format("80|{}", 80 << 20)});
  // Past what a backfill may hold nothing is changed.
  db->live_catalog_for_testing().set_backfill_limit_for_testing(16 << 20);
  const auto version = db->catalog()->version();
  CHECK(failure_of(*db, "ALTER TABLE t ADD COLUMN m INTEGER GENERATED ALWAYS AS (length(d)) STORED").starts_with("54000"));
  CHECK(db->catalog()->version() == version);
  CHECK(state_of(*db, "SELECT m FROM t") == "42703");
}

TEST_CASE("generated columns: an expression that could give a row another value later is 42P17, one the row does not hold is refused",
          "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_expressions"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TYPE mood AS ENUM ('sad', 'ok')");
  auto made = [&](std::string_view type, std::string_view expression) {
    auto out = state_of(*db, std::format("CREATE TABLE t (id INTEGER PRIMARY KEY, i INTEGER, t TEXT, d DATE, ts TIMESTAMP, tz TIMESTAMPTZ, j JSONB, "
                                         "ta TEXT[], e mood, v tsvector, q tsquery, g {} GENERATED ALWAYS AS ({}) STORED)",
                                         type, expression));
    if (out == "ran") (void)db->execute("DROP TABLE t");
    return out;
  };
  using Case = std::pair<std::string_view, std::string_view>;
  for (const auto& [type, e] : {Case{"TIMESTAMPTZ", "now()"},
                                {"DATE", "current_date"},
                                {"TEXT", "current_user"},
                                {"INTEGER", "i + random(1, 2)"},
                                {"BOOLEAN", "now() IS NULL"},
                                {"DATE", "tz::date"},
                                {"TIMESTAMPTZ", "ts::timestamptz"},
                                {"TEXT", "d::text"},
                                {"TEXT", "e::text"},
                                {"TEXT", "coalesce(ta::text, 'x')"},
                                {"DATE", "t::date"},
                                {"NUMERIC(8,2)", "extract(year FROM tz)"},
                                {"TEXT", "'a' || '2020-01-01'::date"},
                                {"TEXT", "'2020-01-01'::date::text"},
                                {"JSONB", "to_jsonb(i)"},
                                {"TEXT", "array_to_string(ta, ',')"},
                                {"tsvector", "to_tsvector(t)"},
                                {"tsvector", "to_tsvector('a b')"},
                                {"tsquery", "plainto_tsquery(t)"},
                                {"TEXT", "ts_headline(t, q)"},
                                {"BOOLEAN", "t @@ q"},
                                {"tsvector", "to_tsvector(t::regconfig, t)"},
                                {"BOOLEAN", "'2020-01-01'::date < '2020-01-01'::timestamptz"}}) {
    INFO(e);
    CHECK(made(type, e) == "42P17");
  }
  for (const auto& [type, e] : {Case{"DATE", "tz"},
                                {"TEXT", "tz"},
                                {"TEXT", "ta"},
                                {"TEXT", "e"},
                                {"TIMESTAMPTZ", "d"},
                                {"DATE", "date '2020-01-01'"},
                                {"mood", "'sad'::mood"},
                                {"TEXT", "1::text"},
                                {"DATE", "ts::date"},
                                {"BOOLEAN", "e < e"},
                                {"BOOLEAN", "tz > '2020-01-01'"},
                                {"JSONB", "j #> ta"},
                                {"TEXT[]", "string_to_array(t, ',')"},
                                {"JSONB", "to_jsonb(null::int)"},
                                {"tsvector", "to_tsvector('english', t)"},
                                {"tsvector", "to_tsvector('english'::regconfig, t)"},
                                {"BOOLEAN", "v @@ 'a'"},
                                {"REAL", "ts_rank(v, q)"},
                                {"INTEGER", "i / 0"}}) {
    INFO(e);
    CHECK(made(type, e) == "ran");
  }
  for (const auto& [e, state] : {Case{"(SELECT 1)", "0A000"},
                                 {"sum(i)", "42803"},
                                 {"$1", "42P02"},
                                 {"unnest(ta)", "0A000"},
                                 {"DEFAULT", "42601"},
                                 {"g", "42P17"},
                                 {"nosuch", "42703"},
                                 {"other.i", "42P01"},
                                 {"t", "42804"},
                                 {"1 / 0", "22012"},
                                 {"i, i", "42601"},
                                 {"i FROM t", "42601"},
                                 {"", "42601"}}) {
    INFO(e);
    CHECK(made("INTEGER", e) == state);
  }
}

TEST_CASE("generated columns: the text between its parentheses is kept as written, from its first token to its last, and means the same after a reopen",
          "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_text"};
  auto texts = [](Database& db) {
    return lines(db.execute("SELECT generation_expression FROM information_schema.columns WHERE table_name = 't' AND is_generated = 'ALWAYS' "
                            "ORDER BY ordinal_position"));
  };
  const Lines written{"E'\\')(é' || t", "$$)$$ /* ) */ || t", "(t)", "coalesce(\"Odd (\", ')')"};
  {
    auto db = Database::open(dir.path());
    (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, t TEXT DEFAULT 'é)', \"Odd (\" TEXT, a TEXT GENERATED ALWAYS AS (E'\\')(é' || t) STORED, "
                      "b TEXT GENERATED ALWAYS AS ( $$)$$ /* ) */ || t /* ) */ ) STORED, c TEXT GENERATED ALWAYS AS ((t) -- the end )\n) STORED, "
                      "d TEXT GENERATED ALWAYS AS (coalesce(\"Odd (\", ')')) STORED NOT NULL)");
    CHECK(texts(*db) == written);
  }
  auto db = Database::open(dir.path());
  CHECK(texts(*db) == written);
  CHECK(lines(db->execute("INSERT INTO t (id, t) VALUES (1, 'x') RETURNING a, b, c, d")) == Lines{"')(éx|)x|x|)"});
}

TEST_CASE("generated columns: an enum type an expression names is one a column of the table has", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_enum"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TYPE mood AS ENUM ('sad', 'ok')");
  // Else DROP TYPE would leave the text naming none, or another of the name.
  CHECK(state_of(*db, "CREATE TABLE t (id INTEGER PRIMARY KEY, g BOOLEAN GENERATED ALWAYS AS ('ok'::mood > 'sad'::mood) STORED)") == "0A000");
  CHECK(state_of(*db, "CREATE TABLE t (id INTEGER PRIMARY KEY, CHECK ('ok'::mood > 'sad'::mood))") == "0A000");
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, e mood, g BOOLEAN GENERATED ALWAYS AS (e = 'ok'::mood) STORED, "
                    "o mood GENERATED ALWAYS AS (coalesce(e, 'sad')) STORED, CHECK (e <> 'sad'::mood))");
  CHECK(state_of(*db, "CREATE TYPE other AS ENUM ('a')") == "ran");
  CHECK(state_of(*db, "CREATE INDEX i ON t (id) WHERE 'a'::other = 'a'::other") == "0A000");
  CHECK(state_of(*db, "CREATE INDEX i ON t (id) WHERE e = 'ok'::mood") == "ran");
  CHECK(lines(db->execute("INSERT INTO t (id, e) VALUES (1, 'ok'), (2, NULL) RETURNING g, o")) == Lines{"t|ok", "NULL|sad"});
  CHECK(state_of(*db, "DROP TYPE mood") == "2BP01");
}

TEST_CASE("generated columns: over random statements each holds its expression over its row", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_generated_random"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, n NUMERIC(5,1), r REAL, s VARCHAR(8), j JSONB, "
                    "g1 INTEGER GENERATED ALWAYS AS (coalesce(a, 0) - id) STORED, g2 NUMERIC(7,2) GENERATED ALWAYS AS (n + n) STORED, "
                    "g3 VARCHAR(20) GENERATED ALWAYS AS (upper(s) || '!') STORED, g4 REAL GENERATED ALWAYS AS (r) STORED, "
                    "g5 JSONB GENERATED ALWAYS AS (j -> 'k') STORED, g6 tsvector GENERATED ALWAYS AS (to_tsvector('english', coalesce(s, ''))) STORED)");
  // The columns added on the way, each with its expression.
  std::vector<std::pair<std::string, std::string>> generated{{"g1", "coalesce(a, 0) - id"}, {"g2", "(n + n)::numeric(7,2)"}, {"g3", "upper(s) || '!'"},
                                                             {"g4", "r"}, {"g5", "j -> 'k'"}, {"g6", "to_tsvector('english', coalesce(s, ''))"}};
  std::mt19937 rng{20261226};
  auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  auto a = [&] { return pick(5) == 0 ? std::string{"NULL"} : std::to_string(pick(1000)); };
  auto n = [&] { return pick(5) == 0 ? std::string{"NULL"} : std::format("{}.{:02}", pick(999), pick(100)); };
  auto s = [&] { return pick(5) == 0 ? std::string{"NULL"} : std::format("'{}s {}'", std::array{"cat", "dog", "fox", "owl"}[static_cast<std::size_t>(pick(4))], pick(9)); };
  auto j = [&] { return pick(5) == 0 ? std::string{"NULL"} : std::format("'{{\"k\": [{0}, \"{0}\"], \"l\": 1}}'", pick(50)); };
  for (auto step = 0; step < 600; ++step) {
    std::string sql;
    switch (pick(9)) {
      case 0:
      case 1: sql = std::format("INSERT INTO t VALUES ({}, {}, {}, 0.1, {}, {}, DEFAULT) ON CONFLICT DO NOTHING", pick(80), a(), n(), s(), j()); break;
      case 2:
        sql = std::format("INSERT INTO t (g3, id, a, s) VALUES (DEFAULT, {0}, {1}, {2}), (DEFAULT, {3}, {1}, {4}) ON CONFLICT (id) DO UPDATE "
                          "SET a = EXCLUDED.g1, s = EXCLUDED.s, g1 = DEFAULT",
                          pick(80), a(), s(), 100 + pick(80), s());
        break;
      case 3: sql = std::format("INSERT INTO t (id, a, n, r, s) SELECT id + 100, a, n, r, s FROM t WHERE id < {} ON CONFLICT DO NOTHING", pick(30)); break;
      case 4: sql = std::format("UPDATE t SET a = {}, n = {} WHERE id = {}", a(), n(), pick(180)); break;
      case 5: sql = std::format("UPDATE t SET a = g1, s = {}, j = {} WHERE id > {}", s(), j(), pick(180)); break;
      case 6: sql = std::format("UPDATE t SET r = n, id = id + 1000 WHERE id = {}", pick(180)); break;
      case 7: sql = std::format("DELETE FROM t WHERE g1 > {} AND id > {}", pick(900), pick(180)); break;
      case 8:
        if (generated.size() < 9 && pick(8) == 0) {
          const auto name = "g" + std::to_string(generated.size() + 1);
          const auto e = std::format("id * {} + coalesce(length(s), 0)", generated.size());
          sql = std::format("ALTER TABLE t ADD COLUMN {} BIGINT GENERATED ALWAYS AS ({}) STORED", name, e);
          generated.emplace_back(name, e);
        } else {
          sql = std::format("UPDATE t SET s = {} WHERE g2 IS NULL", s());
        }
        break;
      default: break;
    }
    INFO(sql);
    const auto state = failure_of(*db, sql);
    // An UPDATE that moves a row onto another's key is the one refusal.
    REQUIRE((state == "ran" || state.starts_with("23505")));
    if (step % 20 != 19) continue;
    if (step % 200 == 199) {
      db.reset();
      db = Database::open(dir.path());
    }
    for (const auto& [name, e] : generated) {
      INFO(name);
      const auto differ = std::format("SELECT count(*) FROM t WHERE {0} IS NULL AND {1} IS NOT NULL OR {0} IS NOT NULL AND {1} IS NULL OR {0} <> {1}", name, "(" + e + ")");
      REQUIRE(lines(db->execute(differ)) == Lines{"0"});
    }
  }
  CHECK(generated.size() == 9);
  CHECK(lines(db->execute("SELECT id FROM t")).size() > 50);
}

TEST_CASE("INSERT VALUES: an expression over parameters, assigned to its column as SET assigns one", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_insert_expressions"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, d TEXT, v tsvector, n SMALLINT, w VARCHAR(3), at TIMESTAMPTZ, CHECK (n < 1000))");
  auto run = [&](std::string_view sql, const std::vector<Value>& params = {}) { return lines(db->execute(sql, params)); };
  CHECK(run("INSERT INTO t (id, d, v) VALUES ($1, $2, to_tsvector('english', $2)) RETURNING v", {std::int64_t{1}, bytes("The quick foxes")}) ==
        Lines{"'fox':3 'quick':2"});
  CHECK(run("INSERT INTO t (id, d, n) VALUES (2, lower($1) || '!', length($1) * 2), (3, 'x', $2 + 1) RETURNING d, n", {bytes("ABC"), std::int64_t{4}}) ==
        Lines{"abc!|6", "x|5"});
  CHECK(run("INSERT INTO t (id, at) VALUES (4, coalesce(NULL, now())) RETURNING at = now()") == Lines{"t"});
  CHECK(run("INSERT INTO t (id, d) VALUES (5, CASE WHEN $1 > 3 THEN 'big' ELSE 'small' END) RETURNING d", {std::int64_t{4}}) == Lines{"big"});
  // Its value is what EXCLUDED gives, computed once.
  CHECK(run("INSERT INTO t (id, d, v) VALUES (1, 'new', to_tsvector('english', $1)), (6, 'n', to_tsvector('simple', $1)) "
            "ON CONFLICT (id) DO UPDATE SET v = EXCLUDED.v, d = t.d || '.', n = EXCLUDED.id RETURNING id, d, v, n",
            {bytes("lazy dogs")}) == Lines{"1|The quick foxes.|'dog':2 'lazi':1|1", "6|n|'dogs':2 'lazy':1|NULL"});
  (void)db->execute("CREATE TABLE r (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)");
  (void)db->execute("INSERT INTO r VALUES (1, 0, 0)");
  CHECK(run("INSERT INTO r VALUES (1, random(1, 1000000000)) ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a, b = EXCLUDED.a RETURNING a = b") == Lines{"t"});
  CHECK(run("INSERT INTO t (id, d) VALUES (1, 'x') ON CONFLICT (id) DO UPDATE SET d = EXCLUDED.id RETURNING d") == Lines{"1"});

  auto fails = [&](std::string_view sql, const std::vector<Value>& params = {}) { return failure_of(*db, sql, params); };
  CHECK(fails("INSERT INTO t (id, d) VALUES (9, d || 'x')") == "42703 column \"d\" does not exist");
  CHECK(fails("INSERT INTO t (id, d) VALUES (9, t.d)") == "42P01 invalid reference to FROM-clause entry for table \"t\"");
  CHECK(fails("INSERT INTO t (id, d) VALUES (9, u.d)") == "42P01 missing FROM-clause entry for table \"u\"");
  CHECK(fails("INSERT INTO t (id, n) VALUES (9, count(*))") == "42803 aggregate functions are not allowed in VALUES");
  CHECK(fails("INSERT INTO t (id, n) VALUES (9, lower($1))", {bytes("x")}).starts_with("42804"));
  CHECK(fails("INSERT INTO t (id, n) VALUES (9, $1 * 2)", {std::int64_t{20000}}).starts_with("22003"));
  CHECK(fails("INSERT INTO t (id, n) VALUES (9, 1 / $1)", {std::int64_t{0}}).starts_with("22012"));
  CHECK(fails("INSERT INTO t (id, n) VALUES (9, $1 * 2)", {std::int64_t{500}}).starts_with("23514"));
  CHECK(fails("INSERT INTO t (id, w) VALUES (9, $1 || 'cd')", {bytes("ab")}).starts_with("22001"));
  CHECK(fails("INSERT INTO t (id) VALUES (nullif(length($1), 1))", {bytes("x")}).starts_with("23502"));
  CHECK(run("SELECT count(*) FROM t WHERE id = 9") == Lines{"0"});
}

TEST_CASE("INSERT VALUES: thousands of computed rows are one statement, whose stack does not grow with them", "[sql][api][generated]") {
  sql_test::TempDir dir{"api_insert_many"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, s TEXT, g INTEGER GENERATED ALWAYS AS (a * 2) STORED)");
  constexpr int kRows = 12'000;
  // Row `wrong` divides by zero, none at -1.
  auto insert = [](int wrong) {
    std::string sql = "INSERT INTO t VALUES ";
    for (int i = 0; i < kRows; ++i) {
      std::format_to(std::back_inserter(sql), "{}({}, 7 / ($1 - {}), lower(coalesce(nullif($2::text, ''), 'none')) || '{}')", i > 0 ? ", " : "", i, i == wrong ? 1 : 0, i);
    }
    return sql;
  };
  const std::vector<Value> params{std::int64_t{1}, bytes("ROW ")};
  CHECK(failure_of(*db, insert(kRows - 1), params).starts_with("22012"));
  CHECK(lines(db->execute("SELECT count(*) FROM t")) == Lines{"0"});
  // Every row's locals together are several times this stack.
  std::string inserted;
  on_stack(1 << 20, [&] { inserted = failure([&] { return db->execute(insert(-1), params); }); });
  CHECK(inserted == "ran");
  const Lines all{std::format("{}|{}|{}", kRows, 7 * kRows, 14 * kRows)};
  CHECK(lines(db->execute("SELECT count(*), sum(a), sum(g) FROM t")) == all);
  CHECK(lines(db->execute("SELECT s FROM t WHERE id IN (0, 11999) ORDER BY id")) == Lines{"row 0", "row 11999"});
  // Each row's own count, whether inserted, updated or skipped, and its RETURNING.
  CHECK(db->execute(insert(-1) + " ON CONFLICT DO NOTHING", params).affected == 0);
  (void)db->execute("DELETE FROM t WHERE id >= 6000");
  CHECK(db->execute(insert(-1) + " ON CONFLICT DO NOTHING", params).affected == kRows / 2);
  const auto updated = db->execute(insert(-1) + " ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a RETURNING id, g", params);
  CHECK(updated.affected == kRows);
  REQUIRE(updated.rows.size() == kRows);
  CHECK(lines(updated).back() == "11999|14");
  CHECK(lines(db->execute("SELECT count(*), sum(a), sum(g) FROM t")) == all);
}

TEST_CASE("INSERT VALUES and SET: a procedure's variable is of its declared type in an expression", "[sql][api][procedure]") {
  sql_test::TempDir dir{"api_procedure_values"};
  auto db = Database::open(dir.path());
  (void)db->execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, s TEXT, n NUMERIC(8,2), g INTEGER GENERATED ALWAYS AS (a * 2) STORED)");
  (void)db->execute(R"(CREATE PROCEDURE put(k INTEGER, x INTEGER, w TEXT, m NUMERIC(6,2)) LANGUAGE plpgsql AS $$ BEGIN
    INSERT INTO t (id, a, s, n) VALUES (k, k + x, k || w, m + m), (k + x, x - k, w || k, k * m);
    UPDATE t SET a = k * x, s = w || '?', n = m * k WHERE id = k; END $$)");
  (void)db->call("put", {std::int64_t{3}, std::int64_t{4}, bytes("w"), std::int64_t{150}});
  CHECK(lines(db->execute("SELECT * FROM t ORDER BY id")) == Lines{"3|12|w?|4.50|24", "7|1|w3|4.50|2"});
  // What PostgreSQL's operators do not take of the types is refused as a client's statement is.
  (void)db->execute("CREATE PROCEDURE wrong(k INTEGER, w TEXT) LANGUAGE plpgsql AS $$ BEGIN INSERT INTO t (id, a) VALUES (k, k + w); END $$");
  CHECK(failure([&] { return db->call("wrong", {std::int64_t{1}, bytes("w")}); }).starts_with("42883"));
}
