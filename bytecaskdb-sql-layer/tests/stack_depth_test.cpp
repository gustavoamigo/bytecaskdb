// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Statements too deep, or too long, for the stack of the thread they are
// given on (docs/planner_design.md, *Statements too deep for the stack*):
// each is run or refused with 54001, never followed off the stack's end. A
// walk that misses its check kills this binary, so each sweep steps through
// the depths around the one where a statement stops running.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <pthread.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"

import bytecask.sql.api;
import bytecask.sql.stack;
import bytecask.sql.tcc_loader;
import bytecask.sql.tests.util;

using namespace bytecask::sql;

namespace {

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define BYTECASK_WIDE_FRAMES
#endif
#if __has_feature(thread_sanitizer)
#define BYTECASK_THREAD_SANITIZER
#endif
#endif

// The stacks the sweeps run on: small ones and Linux's default. A
// sanitizer's build, some ten times slower and its frames some times wider,
// takes one between them.
#ifdef BYTECASK_WIDE_FRAMES
constexpr std::array kStacks{std::size_t{2} << 20};
#else
constexpr std::array kStacks{std::size_t{128} << 10, std::size_t{256} << 10, std::size_t{512} << 10, std::size_t{8} << 20};
#endif

// What a statement is prepared on, to be bound on less. The thread sanitizer
// follows 65,536 nested calls and writes past its own memory after them, then
// reports errors that are not there: 24 for each nested BEGIN freed, of which
// 8 MiB allow some 3,300.
#ifdef BYTECASK_THREAD_SANITIZER
constexpr auto kLarge = std::size_t{4} << 20;
#else
constexpr auto kLarge = std::size_t{8} << 20;
#endif

// Runs f on a thread whose stack has `bytes`, above a page none may touch.
// The memory is given, not asked for: glibc hands a new thread the larger
// stack of one that ended.
void on_stack(std::size_t bytes, std::function<void()> f) {
  constexpr std::size_t kGuard = 65536;
  auto* memory = mmap(nullptr, kGuard + bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(memory != MAP_FAILED);
  REQUIRE(mprotect(memory, kGuard, PROT_NONE) == 0);
  pthread_attr_t attr;
  REQUIRE(pthread_attr_init(&attr) == 0);
  REQUIRE(pthread_attr_setstack(&attr, static_cast<char*>(memory) + kGuard, bytes) == 0);
  pthread_t thread{};
  auto* run = +[](void* p) -> void* {
    (*static_cast<std::function<void()>*>(p))();
    return nullptr;
  };
  REQUIRE(pthread_create(&thread, &attr, run, &f) == 0);
  REQUIRE(pthread_join(thread, nullptr) == 0);
  REQUIRE(pthread_attr_destroy(&attr) == 0);
  REQUIRE(munmap(memory, kGuard + bytes) == 0);
}

// "" for a statement that ran, else its SQLSTATE.
auto outcome(const std::function<void()>& run) -> std::string {
  try {
    run();
    return "";
  } catch (const std::exception& e) {
    auto state = sqlstate(e);
    return state.empty() ? e.what() : std::string{state};
  }
}

auto times(std::size_t n, std::string_view s) -> std::string {
  std::string out;
  for (std::size_t i = 0; i < n; ++i) out += s;
  return out;
}

// `inner` in n pairs of `open` and `close`.
auto nested(std::size_t n, std::string_view open, std::string_view inner, std::string_view close) -> std::string {
  return times(n, open) + std::string{inner} + times(n, close);
}

// n of `item`, joined by `op`.
auto chain(std::size_t n, std::string_view item, std::string_view op) -> std::string {
  std::string out{item};
  for (std::size_t i = 1; i < n; ++i) {
    out += op;
    out += item;
  }
  return out;
}

// A statement of some depth or length n, and what drops what it created.
struct Shape {
  std::string_view name;
  std::function<std::string(std::size_t)> sql;
  std::string_view undo{};
};

auto from_t(const std::string& expr) -> std::string { return "SELECT " + expr + " FROM t"; }
auto where(const std::string& condition) -> std::string { return "SELECT id FROM t WHERE " + condition; }

// coalesce(coalesce(inner + k + …, 1) + k + …, 1), of n terms: a comma after
// each eight.
auto sums(std::size_t n, std::string_view inner) -> std::string {
  return nested(n / 8 + 1, "coalesce(", inner, times(8, " + k") + ", 1)");
}

auto shapes() -> std::vector<Shape> {
  return {
      {"a || a || …", [](auto n) { return from_t(chain(n, "s", " || ")); }},
      {"a + a + …", [](auto n) { return from_t(chain(n, "k", " + ")); }},
      {"1 + 1 + …", [](auto n) { return "SELECT " + chain(n, "1", " + "); }},
      // Keywords as names, none of which ends an operand.
      {"t.or + t.or + …", [](auto n) { return from_t(chain(n, "t.or", " + ")); }},
      {"t.case + t.end + …", [](auto n) { return from_t(chain(n, "t.k + t.case + t.end", " + ")); }},
      {"join(a) + a + …", [](auto n) { return from_t(chain(n, "join(k) + k", " + ")); }},
      // Labels that look like the start of a CASE, or hide its END or a UNION.
      {"COALESCE of (SELECT 1 case) + a + …", [](auto n) { return from_t(sums(n, "(SELECT 1 case)")); }},
      {"COALESCE of CASE … THEN t.as END + a + …", [](auto n) { return from_t(sums(n, "CASE WHEN b THEN t.as END")); }},
      {"UNION of items AS as", [](auto n) { return chain(n, "SELECT 1, 2 AS as", " UNION "); }},
      {"(a + (a + …))", [](auto n) { return from_t(nested(n, "(k + ", "k", ")")); }},
      {"lower(lower(…))", [](auto n) { return from_t(nested(n, "lower(", "s", ")")); }},
      {"lower of a constant", [](auto n) { return "SELECT " + nested(n, "lower(", "'A'", ")"); }},
      {"- - a", [](auto n) { return from_t(nested(n, "- ", "k", "")); }},
      {"NOT NOT a", [](auto n) { return from_t(nested(n, "NOT ", "b", "")); }},
      {"WHERE NOT NOT a", [](auto n) { return where(nested(n, "NOT ", "k = 1", "")); }},
      {"WHERE (a OR (b AND …))", [](auto n) { return where(nested(n, "(k = 1 OR (k = 2 AND ", "k = 3", "))")); }},
      {"(a OR (b AND …)) as a value", [](auto n) { return from_t(nested(n, "(b OR (b AND ", "b", "))")); }},
      {"((a AND b OR c) AND b OR c)", [](auto n) { return from_t(nested(n, "(", "b", " AND b OR b)")); }},
      {"(a[1] AND b OR c)[1]", [](auto n) { return from_t(nested(n, "(", "b", ")[1] AND b OR b")); }},
      {"((a[1])[1])", [](auto n) { return from_t(nested(n, "(", "a", ")[1]")); }},
      {"COALESCE", [](auto n) { return from_t(nested(n, "coalesce(", "s", ", 'x')")); }},
      {"NULLIF", [](auto n) { return from_t(nested(n, "nullif(", "s", ", 'x')")); }},
      {"CASE … ELSE CASE", [](auto n) { return from_t(nested(n, "CASE WHEN k = 5 THEN 1 ELSE ", "k", " END")); }},
      {"CASE … THEN CASE", [](auto n) { return from_t(nested(n, "CASE WHEN k > 0 THEN ", "k", " END")); }},
      {"CASE WHEN CASE", [](auto n) { return from_t(nested(n, "CASE WHEN ", "b", " THEN true ELSE false END")); }},
      {"CASE CASE … WHEN", [](auto n) { return from_t(nested(n, "CASE ", "k", " WHEN 1 THEN 2 ELSE 1 END")); }},
      {"::text::int", [](auto n) { return from_t("k" + times(n, "::text::int")); }},
      {"IS NULL IS NULL", [](auto n) { return from_t(nested(n, "(", "k", " IS NULL)")); }},
      {"jsonb ->", [](auto n) { return from_t("j" + times(n, " -> 'a'")); }},
      {"jsonb_build_array", [](auto n) { return from_t(nested(n, "jsonb_build_array(", "k", ")")); }},
      {"array ||", [](auto n) { return from_t(chain(n, "a", " || ")); }},
      {"parentheses", [](auto n) { return from_t(nested(n, "(", "k", ")")); }},
      {"(VALUES ((VALUES …", [](auto n) { return "SELECT " + nested(n, "(VALUES (", "1", "))"); }},
      {"(a, a, …) < (a, a, …)",
       [](auto n) {
         const auto row = chain(std::min(n, std::size_t{1700}), "k", ", ");
         return where("(" + row + ") < (" + row + ")");
       }},
      {"UNION", [](auto n) { return chain(n, "SELECT k FROM t", " UNION "); }},
      {"UNION ALL", [](auto n) { return chain(n, "SELECT k FROM t", " UNION ALL "); }},
      {"(UNION ALL (…))", [](auto n) { return nested(n, "SELECT k FROM t UNION ALL (", "SELECT k FROM t", ")"); }},
      {"EXISTS (… EXISTS", [](auto n) { return nested(n, "SELECT id FROM t WHERE EXISTS (", "SELECT 1", ")"); }},
      {"(SELECT (SELECT …))", [](auto n) { return "SELECT " + nested(n, "(SELECT ", "1", ")"); }},
      {"JOIN",
       [](auto n) {
         std::string sql = "SELECT 1 FROM t";
         for (std::size_t i = 0; i < n; ++i) sql += " JOIN t t" + std::to_string(i) + " ON true";
         return sql;
       }},
      {"GROUP BY a + a", [](auto n) { return from_t(chain(n, "k", " + ") + ", count(*)") + " GROUP BY " + chain(n, "k", " + "); }},
      {"ORDER BY a + a", [](auto n) { return "SELECT id FROM t ORDER BY " + chain(n, "k", " + "); }},
      {"sum(a + a)", [](auto n) { return from_t("sum(" + chain(n, "k", " + ") + ")"); }},
      {"UPDATE", [](auto n) { return "UPDATE t SET k = " + chain(n, "k", " - ") + " WHERE id = 0"; }},
      {"DELETE", [](auto n) { return "DELETE FROM t WHERE " + chain(n, "k", " + ") + " = -1"; }},
      {"CHECK", [](auto n) { return "CREATE TABLE c (k INT CHECK (" + chain(n, "k", " + ") + " > 0))"; }, "DROP TABLE c"},
      {"CHECK of AND and OR",
       [](auto n) { return "CREATE TABLE c (k INT CHECK (" + nested(n, "((", "k = 1", " AND k = 2) OR k = 3)") + "))"; }, "DROP TABLE c"},
      {"CREATE VIEW", [](auto n) { return "CREATE VIEW v AS " + from_t(chain(n, "k", " + ") + " AS s"); }, "DROP VIEW v"},
      {"CREATE SCHEMA … CREATE VIEW",
       [](auto n) { return "CREATE SCHEMA s CREATE VIEW v AS SELECT " + chain(n, "k", " + ") + " AS s FROM public.t"; },
       "DROP SCHEMA s CASCADE"},
      {"a = 1 OR a = 1 …", [](auto n) { return where(chain(n, "k + 1 = 7", " OR ")); }},
      {"a = 1 AND a = 1 …", [](auto n) { return where(chain(n, "k + 1 = 7", " AND ")); }},
      {"many WHENs", [](auto n) { return from_t("CASE" + times(n, " WHEN k = 9 THEN 1") + " END"); }},
      {"many items", [](auto n) { return from_t(chain(std::min(n, std::size_t{1600}), "k + 1", ", ")); }},
      {"many rows", [](auto n) { return "INSERT INTO t (id, k) VALUES " + chain(n, "(1, 1)", ", ") + " ON CONFLICT DO NOTHING"; }},
      {"nested IF in a procedure",
       [](auto n) {
         return "CREATE OR REPLACE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN " + nested(n, "IF true THEN ", "NULL;", " END IF;") + " END $$";
       }},
      {"nested BEGIN in a procedure",
       [](auto n) {
         return "CREATE OR REPLACE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN " + nested(n, "BEGIN ", "NULL;", " END;") + " END $$";
       }},
      {"nested BEGIN, its END written with an escape",
       [](auto n) {
         return "CREATE OR REPLACE PROCEDURE p() LANGUAGE plpgsql AS E'BEGIN " + nested(n, "BEGIN ", "NULL;", " \\x45ND;") + " END'";
       }},
      {"many ELSIFs in a procedure",
       [](auto n) {
         return "CREATE OR REPLACE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN IF true THEN NULL;" + times(n, " ELSIF false THEN NULL;") +
                " END IF; END $$";
       }},
  };
}

auto open_table(const sql_test::TempDir& dir) -> std::unique_ptr<Database> {
  auto db = Database::open(dir.path());
  (void)db->execute(
      "CREATE TABLE t (id INT PRIMARY KEY, k INT, s TEXT, b BOOLEAN, j JSONB, a TEXT[], \"or\" INT, \"case\" INT, \"end\" INT, "
      "\"as\" INT)");
  (void)db->execute("INSERT INTO t VALUES (1, 1, 'q', true, '{\"a\": 1}', '{x}', 0, 0, 0, 0)");
  return db;
}

// How deep `shape` is at the depth nearest the last that runs on this
// thread: 0 where the first is refused.
auto deepest(Database& db, const Shape& shape) -> std::size_t {
  auto runs = [&](std::size_t n) {
    if (!outcome([&] { (void)db.execute(shape.sql(n)); }).empty()) return false;
    if (!shape.undo.empty()) (void)db.execute(shape.undo);
    return true;
  };
  std::size_t low = 0;
  std::size_t high = 4096;
  for (std::size_t n = 4; n < high; n *= 2) (runs(n) ? low : high) = n;
  while (high - low > low / 8 + 1) {
    auto middle = low + (high - low) / 2;
    (runs(middle) ? low : high) = middle;
  }
  return low;
}

}  // namespace

TEST_CASE("a statement nested too deeply is 54001 on any stack, never a crash", "[sql][stack]") {
  sql_test::TempDir dir{"stack_depth"};
  auto db = open_table(dir);
  for (auto stack : kStacks) {
    for (const auto& shape : shapes()) {
      std::vector<std::string> got;
      on_stack(stack, [&] {
        auto run = [&](std::size_t n) {
          auto state = outcome([&] { (void)db->execute(shape.sql(n)); });
          if (state.empty() && !shape.undo.empty()) state = outcome([&] { (void)db->execute(shape.undo); });
          got.push_back(std::to_string(n) + ": " + state);
          return state == "54001";
        };
        // In large steps up to and past the first refusal, then between it
        // and the last depth that ran.
        std::size_t low = 4;
        std::size_t high = 0;
        for (std::size_t n = low; n <= 4096; n *= 2) {
          auto refused = run(n);
          if (high != 0) continue;
          (refused ? high : low) = n;
        }
        for (std::size_t k = 1; high != 0 && k < 6; ++k) (void)run(low + (high - low) * k / 6);
      });
      INFO(shape.name << " on a stack of " << stack);
      for (const auto& g : got) {
        INFO(g);
        const auto state = std::string_view{g}.substr(g.find(' ') + 1);
        // Else a limit of the grammar's or the layer's own, which a
        // statement this deep or long may meet first, a function that is
        // none (42883) or a subscript of no array (42804).
        CHECK((state.empty() || state == "54001" || state == "42601" || state == "0A000" || state == "54000" || state == "54011" ||
               state == "42883" || state == "42804"));
      }
    }
  }
}

// The parsed statement is kept, and bound again once a DDL has run: by a
// thread that did not parse it, so no walk may rely on the parser's having
// refused a deeper one. It is freed by the thread that closes the database.
TEST_CASE("a statement prepared on a large stack is bound and freed on a small one", "[sql][stack]") {
  constexpr auto kSmall = std::size_t{256} << 10;
  for (const auto& shape : shapes()) {
    sql_test::TempDir dir{"stack_rebind"};
    auto db = open_table(dir);
    INFO(shape.name);
    std::string sql;
    on_stack(kLarge, [&] { sql = shape.sql(deepest(*db, shape)); });
    if (outcome([&] { (void)db->execute(shape.sql(1)); }) != "") continue;  // it never runs
    if (!shape.undo.empty()) (void)db->execute(shape.undo);
    std::string first;
    std::string again;
    std::string block;
    auto ddl = [&](std::string_view name) { (void)db->execute("CREATE TABLE " + std::string{name} + " (i INT)"); };
    on_stack(kLarge, [&] { first = outcome([&] { (void)db->execute(sql); }); });
    CHECK(first.empty());
    if (!shape.undo.empty()) (void)db->execute(shape.undo);
    ddl("z1");
    on_stack(kSmall, [&] { again = outcome([&] { (void)db->execute(sql); }); });
    CHECK((again.empty() || again == "54001"));
    if (again.empty() && !shape.undo.empty()) (void)db->execute(shape.undo);
    ddl("z2");
    on_stack(kSmall, [&] {
      block = outcome([&] {
        auto txn = db->begin();
        (void)txn.execute("CREATE TABLE z3 (i INT)");
        (void)txn.execute(sql);
      });
    });
    CHECK((block.empty() || block == "54001"));
    on_stack(kSmall, [&] { db->close(); });
  }
}

#ifndef BYTECASK_WIDE_FRAMES
TEST_CASE("a statement nested 100 deep runs on a thread's default stack", "[sql][stack]") {
  sql_test::TempDir dir{"stack_100"};
  auto db = open_table(dir);
  for (const auto& shape : shapes()) {
    std::string state;
    on_stack(std::size_t{8} << 20, [&] { state = outcome([&] { (void)db->execute(shape.sql(100)); }); });
    if (state.empty() && !shape.undo.empty()) (void)db->execute(shape.undo);
    INFO(shape.name << ": " << state);
    CHECK(state != "54001");
  }
}
#endif

TEST_CASE("a plan's own frame is checked against the stack of the thread that runs it", "[sql][stack]") {
  sql_test::TempDir dir{"stack_frame"};
  auto db = open_table(dir);
  // A plan's frame has 48 bytes for each row, whatever depth the statement
  // has: 2 MB here, so more than the smallest stack of any build.
  const auto insert = "INSERT INTO t (id, k) VALUES " + [] {
    std::string rows;
    for (auto n = 100; n < 45100; ++n) rows += (n == 100 ? "(" : ", (") + std::to_string(n) + ", 1)";
    return rows;
  }();
  const auto small = kStacks.front();
  std::string on_small;
  std::string on_large;
  std::string again;
  on_stack(small, [&] { on_small = outcome([&] { (void)db->execute(insert); }); });
  CHECK(on_small == "54001");
  on_stack(std::size_t{16} << 20, [&] { on_large = outcome([&] { (void)db->execute(insert + " ON CONFLICT DO NOTHING"); }); });
  CHECK(on_large.empty());
  // The same plan, cached, on the small stack.
  on_stack(small, [&] { again = outcome([&] { (void)db->execute(insert + " ON CONFLICT DO NOTHING"); }); });
  CHECK(again == "54001");
  CHECK(db->execute("SELECT count(*) FROM t").rows[0][0] == Value{std::int64_t{45001}});

  const auto locals = [](std::size_t bytes) {
    return "#include \"bc_plan.h\"\nstatic void sub0(bc_ctx *cx) { char a[" + std::to_string(bytes) +
           "]; a[0] = 0; }\nvoid plan(bc_ctx *cx) { char a[" + std::to_string(bytes) + "]; a[0] = 0; sub0(cx); }\n";
  };
  on_stack(std::size_t{2} << 20, [&] {
    on_small = outcome([&] { TccPlan::compile(locals(std::size_t{700} << 10))->fn()(nullptr); });
    on_large = outcome([&] { TccPlan::compile(locals(std::size_t{1000} << 10))->fn()(nullptr); });
  });
  CHECK(on_small.empty());
  CHECK(on_large == "54001");  // each frame fits, the two together do not
}

TEST_CASE("a plan's text nested too deeply for TinyCC is 54001", "[sql][stack]") {
  const auto braces = "#include \"bc_plan.h\"\nvoid plan(bc_ctx *cx) {" + nested(100000, "if (cx) {", ";", "}") + "}\n";
  const auto parentheses = "#include \"bc_plan.h\"\nvoid plan(bc_ctx *cx) { int a = " + nested(100000, "(", "1", ")") + "; }\n";
  for (const auto& text : {braces, parentheses}) {
    std::string state;
    on_stack(std::size_t{8} << 20, [&] { state = outcome([&] { (void)TccPlan::compile(text); }); });
    CHECK(state == "54001");
  }
}

TEST_CASE("a plan of too much code is 54001, and a long UNION's is not", "[sql][stack]") {
  sql_test::TempDir dir{"stack_text"};
  auto db = open_table(dir);
  // Each of these joins prints what is above it twice, from another call. So
  // few joins and many items: the thread sanitizer keeps every path of calls
  // that allocates, which with twice the joins and one item is over 11 GB.
  auto sql = "SELECT " + chain(1600, "t.k + 1", ", ") + " FROM t";
  for (std::size_t i = 0; i < 12; ++i) sql += " LEFT JOIN t t" + std::to_string(i) + " ON t" + std::to_string(i) + ".k = t.k";
  std::string refused;
  std::string hint;
  CHECK(outcome([&] {
          try {
            (void)db->execute(sql);
          } catch (const ast::SqlError& e) {
            refused = e.what();
            hint = e.hint();
            throw;
          }
        }) == "54001");
  CHECK(refused.find("MiB of code") != std::string::npos);
  CHECK(hint.find("fewer rows") != std::string::npos);
  // One table for all of a UNION's arms, whichever are written together.
  const auto arms = chain(500, "SELECT k FROM t", " UNION ");
  CHECK(db->prepare(arms).plan_source().size() < std::size_t{1} << 20);
  CHECK(db->execute(arms).rows.size() == 1);
}

// The trees a plan's text is printed from exist before the text is measured.
TEST_CASE("a short text that repeats too many expressions is 54001", "[sql][stack]") {
  sql_test::TempDir dir{"stack_repeats"};
  auto db = open_table(dir);
  const auto sum = chain(100, "k", " + ");
  std::string values;
  for (auto i = 0; i < 3000; ++i) values += (i == 0 ? "" : ", ") + std::to_string(i);
  std::string rows;
  for (auto i = 0; i < 3000; ++i) rows += (i == 0 ? "(" : ", (") + std::to_string(i) + ", 0)";
  // Each view names the item of the one below it twice.
  (void)db->execute("CREATE VIEW v0 AS SELECT k + 1 AS k FROM t");
  for (auto i = 1; i < 12; ++i) {
    (void)db->execute("CREATE VIEW v" + std::to_string(i) + " AS SELECT k + k AS k FROM v" + std::to_string(i - 1));
  }
  // The text has an enum's cast alone, its plan each of the labels.
  std::string labels;
  for (auto i = 0; i < 1000; ++i) labels += (i == 0 ? "'" : ", '") + std::to_string(i) + "'";
  (void)db->execute("CREATE TYPE e AS ENUM (" + labels + ")");
  (void)db->execute("CREATE TABLE te (a e PRIMARY KEY)");
  const std::vector<std::pair<std::string, std::string>> refused{
      {"SELECT k FROM t WHERE " + sum + " IN (" + values + ")", "524288"},
      {"SELECT k FROM t WHERE (" + sum + ", k) IN (" + rows + ")", "524288"},
      {"SELECT a FROM te WHERE a::text IN (" + labels + ")", "2097152"},
  };
  for (const auto& [sql, most] : refused) {
    INFO(sql.substr(0, 80));
    std::string said;
    CHECK(outcome([&] {
            try {
              (void)db->execute(sql);
            } catch (const std::exception& e) {
              said = e.what();
              throw;
            }
          }) == "54001");
    CHECK(said.find("repeats more than " + most + " expressions") != std::string::npos);
  }
  // One that repeats less runs, and a column alone is not counted.
  CHECK(db->execute("SELECT k FROM t WHERE k + k IN (" + values + ")").rows.size() == 1);
  CHECK(db->execute("SELECT k FROM v11").rows.size() == 1);
  CHECK(db->execute("SELECT a FROM te WHERE a::text IN ('1', '2')").rows.empty());
  // A view may hold more than one IN does: what a query leaves out of it is
  // never planned.
  std::string items;
  for (auto i = 0; i < 70; ++i) items += ", k AS c" + std::to_string(i);
  (void)db->execute("CREATE VIEW wide AS SELECT 1 AS one" + items + " FROM v11");
  CHECK(db->execute("SELECT one FROM wide").rows.size() == 1);
}

// An item named or numbered in ORDER BY or GROUP BY is copied there, once.
TEST_CASE("a key given many times is one key", "[sql][stack]") {
  sql_test::TempDir dir{"stack_keys"};
  auto db = open_table(dir);
  const auto item = "coalesce(" + chain(1000, "k", ", ") + ")";
  for (const auto& sql : {"SELECT " + item + " AS x FROM t ORDER BY " + chain(3000, "x", ", "),
                          "SELECT " + item + " AS x FROM t ORDER BY " + chain(3000, "1", ", "),
                          "SELECT " + item + " FROM t ORDER BY " + chain(3000, "coalesce", ", "),
                          "SELECT " + item + " AS x, count(*) FROM t GROUP BY " + chain(3000, "x", ", "),
                          "SELECT " + item + " AS x, count(*) FROM t GROUP BY " + chain(3000, "1", ", ")}) {
    INFO(sql.substr(sql.size() - 20));
    CHECK(db->prepare(sql).plan_source().size() < std::size_t{1} << 20);
    CHECK(db->execute(sql).rows.size() == 1);
  }
}

// ORDER BY a name of a column and of its cast asks for the column's type, so
// a view of another asks for the other's columns, and that one for the
// next's: each view's are found once.
TEST_CASE("views that each order by a name of two items are bound in one pass", "[sql][stack]") {
  sql_test::TempDir dir{"stack_types"};
  auto db = open_table(dir);
  std::string from = "t";
  for (auto i = 0; i < 12; ++i) {
    std::string names = "k";
    for (auto c = 0; c < 20; ++c) names += ", c" + std::to_string(c);
    const auto view = "v" + std::to_string(i);
    (void)db->execute("CREATE VIEW " + view + " (" + names + ") AS SELECT k" + times(20, ", k::int") + " FROM " + from + " ORDER BY k");
    from = view;
  }
  CHECK(db->execute("SELECT k, c19 FROM " + from).rows.size() == 1);
}

TEST_CASE("brackets in a statement's text are not its depth", "[sql][stack]") {
  sql_test::TempDir dir{"stack_text"};
  auto db = open_table(dir);
  const auto open = times(200000, "(");
  std::string state;
  on_stack(std::size_t{8} << 20, [&] {
    state = outcome([&] {
      auto rows = db->execute("SELECT s || '" + open + "' FROM t /* " + open + " */").rows;
      if (rows.size() != 1 || rows[0][0] != Value{sql_test::bytes("q" + open)}) throw std::runtime_error{"another value"};
    });
  });
  CHECK(state.empty());
}

// What nests in no other expression takes nothing of the stack, so it is not
// taken for a depth that would.
#ifndef BYTECASK_WIDE_FRAMES
TEST_CASE("a long statement that nests nothing deep is not refused", "[sql][stack]") {
  sql_test::TempDir dir{"stack_flat"};
  auto db = open_table(dir);
  std::string elements;
  for (auto i = 0; i < 400; ++i) elements += " CREATE TABLE t" + std::to_string(i) + " (a INT, b INT NOT NULL)";
  std::string labelled;
  for (auto i = 0; i < 400; ++i) labelled += " CREATE VIEW v" + std::to_string(i) + " AS SELECT 1 case";
  const std::vector<std::string> flat{
      "SELECT k FROM t WHERE k = 1 " + times(20000, "/* c */ ") + "-- end",
      "SELECT " + nested(1500, "(", "k", ")") + " FROM t",
      "CREATE SCHEMA s" + elements,
      "SELECT " + chain(1000, "k AS or", ", ") + " FROM t",
      "SELECT k FROM t WHERE k IN (" + chain(20000, "1", ", ") + ")",
      "SELECT k FROM t WHERE " + chain(1000, "k BETWEEN 1 AND 2", " AND "),
      "SELECT " + chain(1000, "(SELECT 1 case)", ", ") + " FROM t",
      "CREATE SCHEMA s2" + labelled,
      // Each ELSIF stands beside the one before.
      "CREATE PROCEDURE p(INOUT x INT) LANGUAGE plpgsql AS $$ BEGIN IF x = 0 THEN x := 1;" +
          chain(1000, " ELSIF x > 9 THEN x := 2;", "") + " ELSE x := 3; END IF; END $$",
  };
  for (const auto& sql : flat) {
    std::string state;
    on_stack(std::size_t{2} << 20, [&] { state = outcome([&] { (void)db->execute(sql); }); });
    INFO(sql.substr(0, 80));
    CHECK(state.empty());
  }
  std::vector<std::vector<Value>> called;
  on_stack(std::size_t{2} << 20, [&] { called = db->call("p", {Value{std::int64_t{7}}}).rows; });
  CHECK(called == std::vector<std::vector<Value>>{{Value{std::int64_t{3}}}});
}
#endif

// What a thread's stack has left is a call's own: CREATE TABLE IF NOT EXISTS
// keeps what refuses its definition for a free name, but not that.
TEST_CASE("a stack too small for a definition is not kept as its refusal", "[sql][stack]") {
  sql_test::TempDir dir{"stack_refusal"};
  auto db = open_table(dir);
  std::string small;
  std::string large;
  // Refused at every depth past the first, so within its definition for some.
  for (std::size_t n = 1; n <= 400; n = n * 5 / 4 + 1) {
    const auto name = "c" + std::to_string(n);
    const auto sql = "CREATE TABLE IF NOT EXISTS " + name + " (k INT CHECK (" + chain(n, "k", " + ") + " > 0))";
    on_stack(kStacks.front(), [&] { small = outcome([&] { (void)db->execute(sql); }); });
    on_stack(std::size_t{64} << 20, [&] { large = outcome([&] { (void)db->execute(sql); }); });
    INFO(n << ": " << small);
    CHECK((small.empty() || small == "54001"));
    CHECK(large.empty());
  }
  CHECK(small == "54001");
}

// Off its thread's own stack, as a coroutine runs, how much is left cannot
// be told: a statement there is not refused for a limit that is not its.
#ifndef BYTECASK_WIDE_FRAMES
TEST_CASE("a stack that is not its thread's has no limit", "[sql][stack]") {
  static ucontext_t caller;
  static ucontext_t other;
  static std::size_t left;
  std::vector<char> stack(std::size_t{256} << 10);
  REQUIRE(getcontext(&other) == 0);
  other.uc_stack.ss_sp = stack.data();
  other.uc_stack.ss_size = stack.size();
  other.uc_link = &caller;
  makecontext(&other, +[] { left = stack_left(); }, 0);
  REQUIRE(swapcontext(&caller, &other) == 0);
  CHECK(left == std::numeric_limits<std::size_t>::max());
  CHECK(stack_left() < (std::size_t{1} << 40));
}
#endif

// The system reads a main thread's stack from /proc, which it cannot while
// the process is out of file descriptors. In a process of its own: the bounds
// are asked for once.
TEST_CASE("the main thread's stack is asked for again until the system answers", "[sql][stack]") {
  std::string binary = "/proc/self/exe";
  std::string child = "a main thread's stack while there is no descriptor to read it with";
  std::array<char*, 3> argv{binary.data(), child.data(), nullptr};
  pid_t pid = 0;
  REQUIRE(posix_spawn(&pid, binary.c_str(), nullptr, nullptr, argv.data(), environ) == 0);
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
}

TEST_CASE("a main thread's stack while there is no descriptor to read it with", "[.][stack_child]") {
  rlimit files{};
  REQUIRE(getrlimit(RLIMIT_NOFILE, &files) == 0);
  const rlimit none{0, files.rlim_max};
  REQUIRE(setrlimit(RLIMIT_NOFILE, &none) == 0);
  const auto unknown = stack_left();
  const auto still_unknown = stack_left();
  REQUIRE(setrlimit(RLIMIT_NOFILE, &files) == 0);
  const auto known = stack_left();
  CHECK(unknown > 0);
  CHECK(unknown < (std::size_t{1} << 20));
  CHECK(still_unknown <= unknown);
  rlimit stack{};
  REQUIRE(getrlimit(RLIMIT_STACK, &stack) == 0);
  CHECK((known > unknown || stack.rlim_cur < (std::size_t{2} << 20)));
  CHECK(known < std::numeric_limits<std::size_t>::max());
}
