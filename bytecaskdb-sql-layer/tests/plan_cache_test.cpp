// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The plan cache (docs/server_design.md, *The plan cache*): what the plans of
// the statements run by text hold is bounded, a dropped text compiles again,
// and a statement prepare() returned is kept. Each compiled plan keeps an
// executable mapping of the process, of which Linux allows 65,530 of any
// kind: without the bound, a server refused every new text after about
// 32,700.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "include/bytecask.hpp"

import bytecask.sql.api;
import bytecask.sql.tests.util;

using namespace bytecask::sql;

namespace {

using Grid = std::vector<std::vector<Value>>;

auto i(std::int64_t v) -> Value { return Value{v}; }

// The process's executable mappings, one of them per compiled plan alive;
// nullopt where there is no /proc.
auto executable_mappings() -> std::optional<std::size_t> {
  std::ifstream maps{"/proc/self/maps"};
  if (!maps) return std::nullopt;
  std::size_t n = 0;
  for (std::string line; std::getline(maps, line);) {
    const auto perms = line.find(' ') + 1;
    n += line.at(perms + 2) == 'x' ? 1 : 0;
  }
  return n;
}

// A bound a few small statements fill: each counts for 40 KB and its text.
constexpr std::uint64_t kSmall = 1u << 20;
constexpr std::size_t kMostSmall = kSmall / (40u << 10);

auto open_small(const sql_test::TempDir& dir, std::uint64_t bytes = kSmall) -> std::unique_ptr<Database> {
  auto db = Database::open(dir.path());
  db->plan_cache_bytes_for_testing(bytes);
  (void)db->execute("CREATE TABLE t (k BIGINT PRIMARY KEY, a BIGINT)");
  (void)db->execute("INSERT INTO t VALUES (1, 10), (2, 20)");
  return db;
}

// A text of its own for each `n`, and the rows it returns.
auto text(std::int64_t n) -> std::string { return "SELECT a + " + std::to_string(n) + " FROM t WHERE k = 1"; }
auto rows(std::int64_t n) -> Grid { return {{i(10 + n)}}; }

}  // namespace

TEST_CASE("plan cache: ever-new texts keep running, and the plans they leave are dropped", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_new"};
  auto db = open_small(dir);
  const auto before = executable_mappings();
  for (std::int64_t n = 0; n < 300; ++n) {
    REQUIRE(db->execute(text(n)).rows == rows(n));
    REQUIRE(db->cached_plans() <= kMostSmall);
  }
  CHECK(db->cached_plans() > 10);
  if (before) CHECK(*executable_mappings() <= *before + kMostSmall);
  // A dropped text compiles again, once, and returns what it did.
  const auto compiled = db->compilations();
  CHECK(db->execute(text(0)).rows == rows(0));
  CHECK(db->execute(text(0)).rows == rows(0));
  CHECK(db->compilations() == compiled + 1);
  // In a transaction, the texts it runs come and go in the same cache.
  auto t = db->begin();
  for (std::int64_t n = 1000; n < 1100; ++n) REQUIRE(t.execute(text(n)).rows == rows(n));
  CHECK(t.private_plans_for_testing() == 0);
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(db->cached_plans() <= kMostSmall);
}

TEST_CASE("plan cache: a database's own bound is 128 MiB", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_bound"};
  auto db = Database::open(dir.path());
  // Each counts for 16 bytes per byte of its text, 16 MiB, and 40 KiB more.
  for (std::int64_t n = 0; n < 12; ++n) {
    REQUIRE(db->execute("SELECT " + std::to_string(n) + std::string(1u << 20, ' ')).rows == Grid{{i(n)}});
    CHECK(db->cached_plans() == std::min<std::size_t>(static_cast<std::size_t>(n) + 1, 7));
  }
}

TEST_CASE("plan cache: a text in use is kept while ever-new ones come and go", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_hot"};
  auto db = open_small(dir);
  constexpr auto kHot = "SELECT a FROM t WHERE k = $1";
  (void)db->execute(kHot, {i(1)});
  const auto compiled = db->compilations();
  for (std::int64_t n = 0; n < 300; ++n) {
    REQUIRE(db->execute(kHot, {i(2)}).rows == Grid{{i(20)}});
    REQUIRE(db->execute(text(n)).rows == rows(n));
  }
  CHECK(db->compilations() == compiled + 300);  // the new texts' alone
}

TEST_CASE("plan cache: a statement prepare() returned is kept until close(), replaced by a DDL or not",
          "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_held"};
  auto db = open_small(dir);
  const auto& point = db->prepare("SELECT a FROM t WHERE k = $1");
  const auto& star = db->prepare("SELECT * FROM t WHERE k = 1");
  const auto& ddl = db->prepare("CREATE TABLE later (k BIGINT PRIMARY KEY)");
  const auto churn = [&](std::int64_t from) {
    for (auto n = from; n < from + 100; ++n) REQUIRE(db->execute(text(n)).rows == rows(n));
  };
  churn(0);
  auto compiled = db->compilations();
  CHECK(db->execute(point, {i(1)}).rows == Grid{{i(10)}});
  CHECK(&db->prepare("SELECT a FROM t WHERE k = $1") == &point);
  CHECK(db->execute("SELECT a FROM t WHERE k = $1", {i(2)}).rows == Grid{{i(20)}});
  CHECK(db->compilations() == compiled);
  // More of them than the bound holds: none pushes the others out, nor
  // leaves the texts run by text no room.
  std::vector<const Statement*> many;
  for (std::int64_t n = 0; n < 60; ++n) many.push_back(&db->prepare(text(5000 + n)));
  churn(100);
  CHECK(db->cached_plans() > many.size() + 10);
  compiled = db->compilations();
  for (std::int64_t n = 0; n < 60; ++n) CHECK(db->execute(*many[static_cast<std::size_t>(n)], {}).rows == rows(5000 + n));
  CHECK(db->compilations() == compiled);
  // `star` is replaced in the cache by a statement of the new columns, and
  // still answers for itself.
  (void)db->execute("ALTER TABLE t ADD COLUMN b BIGINT");
  CHECK(db->execute("SELECT * FROM t WHERE k = 1").columns.size() == 3);
  churn(200);
  CHECK(star.columns().size() == 2);
  CHECK_THROWS_AS(db->execute(star, {}), FeatureNotSupported);
  const auto& again = db->prepare("SELECT * FROM t WHERE k = 1");
  CHECK(&again != &star);
  CHECK(again.columns().size() == 3);
  CHECK(db->execute(point, {i(1)}).rows == Grid{{i(10)}});
  (void)db->execute(ddl, {});
  CHECK(db->execute("SELECT * FROM later").rows.empty());
}

TEST_CASE("plan cache: what a DDL leaves behind is dropped: a replaced statement, a dropped procedure's plan",
          "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_ddl"};
  auto db = Database::open(dir.path());  // its own bound: nothing here comes near it
  const auto before = executable_mappings();
  if (!before) SKIP("no /proc/self/maps to count the plans in");
  SECTION("a text whose columns each DDL changes") {
    (void)db->execute("CREATE TABLE r (k BIGINT PRIMARY KEY)");
    for (auto n = 0; n < 100; ++n) {
      const auto wide = n % 2 == 0;
      (void)db->execute("DROP TABLE r");
      (void)db->execute(wide ? "CREATE TABLE r (k BIGINT PRIMARY KEY, v BIGINT)" : "CREATE TABLE r (k BIGINT PRIMARY KEY)");
      REQUIRE(db->execute("SELECT * FROM r").columns.size() == (wide ? 2u : 1u));
    }
  }
  SECTION("procedures created, called and dropped, each under its own name") {
    (void)db->execute("CREATE TABLE r (k BIGINT PRIMARY KEY)");
    for (auto n = 0; n < 100; ++n) {
      const auto name = "p" + std::to_string(n);
      (void)db->execute("CREATE PROCEDURE " + name + "(id BIGINT) LANGUAGE plpgsql AS $$ BEGIN INSERT INTO r VALUES (id); END $$");
      (void)db->call(name, {i(n)});
      (void)db->execute("DROP PROCEDURE " + name);
    }
    CHECK(db->execute("SELECT count(*) FROM r").rows == Grid{{i(100)}});
  }
  CHECK(*executable_mappings() <= *before + 10);
}

TEST_CASE("plan cache: a plan counts for what it holds, also once compiled again", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_bytes"};
  auto db = open_small(dir);
  const auto in_list = [](int count) {
    std::string out;
    for (auto n = 0; n < count; ++n) out += (n == 0 ? "" : ", ") + std::to_string(n);
    return "(" + out + ")";
  };
  std::string into;
  SECTION("of a query") {}
  SECTION("of a CREATE TABLE AS, whose plan is its query's") { into = "CREATE TABLE c AS "; }
  const auto compile = [&](std::int64_t n) {
    (void)db->refit(into + "SELECT a + " + std::to_string(n) + " AS x FROM v WHERE k = 1", ResultCheck::none());
  };
  (void)db->execute("CREATE VIEW v AS SELECT k, a FROM t WHERE k IN (1, 2)");
  for (std::int64_t n = 0; n < 10; ++n) compile(n);
  CHECK(db->cached_plans() >= 10);
  // The view made again with a longer condition: the same texts keep their
  // columns, so their plans are swapped in place, and fewer of them fit.
  (void)db->execute("DROP VIEW v");
  (void)db->execute("CREATE VIEW v AS SELECT k, a FROM t WHERE k IN " + in_list(500));
  for (std::int64_t n = 0; n < 10; ++n) compile(n);
  CHECK(db->cached_plans() < 5);
  // A statement larger than the whole bound runs, and is the only one left;
  // the next takes its place.
  const auto large = "SELECT k FROM t WHERE k IN " + in_list(2000) + " ORDER BY k LIMIT 1";
  CHECK(db->execute(large).rows == Grid{{i(1)}});
  CHECK(db->cached_plans() == 1);
  const auto compiled = db->compilations();
  CHECK(db->execute(large).rows == Grid{{i(1)}});
  CHECK(db->compilations() == compiled);
  CHECK(db->execute(text(1)).rows == rows(1));
  CHECK(db->cached_plans() == 1);
}

// With room for the newest statement only, what one step of a statement
// caches is gone by the next: each finds its text again, or keeps what it
// took.
TEST_CASE("plan cache: a statement dropped between its steps runs all the same", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_steps"};
  auto db = open_small(dir, 0);
  auto push_out = [&, n = std::int64_t{0}]() mutable {
    (void)db->execute(text(++n));
    CHECK(db->cached_plans() == 1);
  };
  SECTION("in autocommit") {
    constexpr auto kText = "UPDATE t SET a = a + $1 WHERE k = 1";
    const auto record = db->refit(kText, ResultCheck::none());
    CHECK(record.command == Command::Update);
    push_out();
    CHECK(db->refit(kText, ResultCheck::given(record)).params.size() == 1);
    push_out();
    CHECK(db->execute(kText, ResultCheck::given(record), {i(5)}).affected == 1);
    CHECK(db->execute("SELECT a FROM t WHERE k = 1").rows == Grid{{i(15)}});
    CHECK(db->execute("CREATE TABLE c AS SELECT k FROM t").affected == 2);
    CHECK(db->execute("CREATE TABLE d AS SELECT k FROM t", {}, {.isolation = Isolation::Serializable}).affected == 2);
    (void)db->execute("CREATE SCHEMA s CREATE TABLE e (k BIGINT PRIMARY KEY)");
    CHECK(db->execute("SELECT * FROM s.e").rows.empty());
  }
  SECTION("in a transaction") {
    constexpr auto kUpdate = "UPDATE t SET a = a + 1 WHERE CURRENT OF c";
    auto t = db->begin();
    auto s = t.prepare("SELECT a FROM t WHERE k = $1");
    push_out();
    CHECK(t.execute(s.sql(), s.check(), {i(1)}).rows == Grid{{i(10)}});
    auto [bound, reads] = t.bind_portal(kUpdate, ResultCheck::none());
    CHECK(bound.command == Command::Update);
    CHECK(bound.current_of == "c");
    CHECK(bound.current_of_table == "t");
    push_out();
    auto c = t.open_cursor("SELECT k, a FROM t", ResultCheck::none(), {});
    push_out();
    CHECK(c.fetch(1).rows == Grid{{i(1), i(10)}});
    CHECK(t.execute_current_of(kUpdate, ResultCheck::given(bound), {}, c).affected == 1);
    push_out();
    CHECK(c.fetch(10).rows == Grid{{i(2), i(20)}});
    // After its own DDL, plans of its own, from parses the cache no longer has.
    CHECK(t.execute("CREATE TABLE c2 AS SELECT k FROM t").affected == 2);
    push_out();
    CHECK(t.refit("CREATE TABLE c3 AS SELECT k FROM c2 WHERE k > $1", ResultCheck::none()).params.size() == 1);
    push_out();
    CHECK(t.execute("CREATE TABLE c3 AS SELECT k FROM c2 WHERE k > $1", {i(1)}).affected == 1);
    CHECK(t.execute("SELECT a FROM t WHERE k = 1").rows == Grid{{i(11)}});
    CHECK(t.commit() == CommitOutcome::Committed);
    CHECK(db->execute("SELECT k FROM c3").rows == Grid{{i(2)}});
  }
}

TEST_CASE("plan cache: threads that push each other's statements out all get their rows", "[sql][api][plan_cache]") {
  sql_test::TempDir dir{"plan_cache_threads"};
  auto db = open_small(dir, 200u << 10);  // three or four statements
  const auto& held = db->prepare("SELECT a FROM t WHERE k = $1");
  std::atomic<int> wrong{0};
  std::atomic<bool> stop{false};
  const auto work = [&](std::int64_t thread) {
    for (std::int64_t n = 0; n < 40; ++n) {
      try {
        // Texts the threads share, and one of its own.
        if (db->execute(text(n % 7)).rows != rows(n % 7)) ++wrong;
        if (db->execute(text(1000 * (thread + 1) + n)).rows != rows(1000 * (thread + 1) + n)) ++wrong;
        if (db->execute(held, {i(2)}).rows != Grid{{i(20)}}) ++wrong;
        // Prepared by every thread at once, and run by text too.
        const auto& shared = db->prepare(text(500 + n % 5));
        if (db->execute(text(500 + (n + 1) % 5)).rows != rows(500 + (n + 1) % 5)) ++wrong;
        if (db->execute(shared, {}).rows != rows(500 + n % 5)) ++wrong;
        auto t = db->begin();
        auto c = t.open_cursor(text(n % 5), ResultCheck::none(), {});
        if (c.fetch(2).rows != rows(n % 5)) ++wrong;
        (void)t.commit();
      } catch (const SerializationFailure&) {
        // The DDL's: a statement or a transaction may lose to it.
      } catch (const std::exception&) {
        ++wrong;
      }
    }
  };
  std::vector<std::thread> threads;
  for (std::int64_t n = 0; n < 4; ++n) threads.emplace_back(work, n);
  // Each DDL has every cached text bound again, and the shape of `r` its one replaced.
  std::thread ddl{[&] {
    try {
      for (auto n = 0; !stop.load(); ++n) {
        (void)db->execute(n % 2 == 0 ? "CREATE TABLE r (k BIGINT PRIMARY KEY)" : "CREATE TABLE r (k BIGINT PRIMARY KEY, v BIGINT)");
        (void)db->execute("SELECT * FROM r");
        (void)db->execute("DROP TABLE r");
      }
    } catch (const std::exception&) {
      ++wrong;
    }
  }};
  for (auto& t : threads) t.join();
  stop.store(true);
  ddl.join();
  CHECK(wrong.load() == 0);
  CHECK(db->cached_plans() <= 6 + 5);
}
