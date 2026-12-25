// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Foreign keys through the embedded API (docs/foreign_keys_design.md): the
// errors PostgreSQL 17 gives, races decided at commit as 40001 with no orphan
// committed, the keys kept across a reopen, the end of the statement in a
// transaction, and ExecutionOptions::check_foreign_keys.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"

import bytecask.sql.api;
import bytecask.sql.tests.util;

using namespace bytecask::sql;

namespace {

auto count(Database& db, const std::string& sql) -> std::int64_t {
  return std::get<std::int64_t>(db.execute(sql).rows.at(0).at(0));
}

// The error a statement fails with.
template <typename Run>
auto failure(Run&& run) -> ExecError {
  try {
    run();
  } catch (const ExecError& e) {
    return e;
  }
  FAIL("the statement did not fail");
  return ExecError{"", BC_OK};
}

// The SQLSTATE a statement fails with, a DDL's refusal included.
template <typename Run>
auto state_of(Run&& run) -> std::string {
  try {
    run();
  } catch (const std::exception& e) {
    return std::string{sqlstate(e)};
  }
  return "none";
}

auto commit_conflicts(Transaction& t) -> bool {
  try {
    (void)t.commit();
  } catch (const SerializationFailure& e) {
    return e.conflict();
  }
  return false;
}

}  // namespace

TEST_CASE("foreign keys: a missing parent and a referenced parent are 23503 with PostgreSQL's message and DETAIL",
          "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, UNIQUE (a, b))");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p, y TEXT, x INTEGER, "
              "CONSTRAINT c_ab FOREIGN KEY (x, y) REFERENCES p (a, b) ON DELETE RESTRICT)");
  db->execute("INSERT INTO p VALUES (1, 10, 'k')");

  auto missing = failure([&] { db->execute("INSERT INTO c VALUES (1, 5, NULL, NULL)"); });
  CHECK(sqlstate(missing) == "23503");
  CHECK(missing.constraint()->constraint == BC_C_FOREIGN_KEY);
  CHECK(std::string{missing.what()} == R"(insert or update on table "c" violates foreign key constraint "c_pid_fkey")");
  CHECK(missing.note() == R"(Key (pid)=(5) is not present in table "p".)");
  auto pair = failure([&] { db->execute("INSERT INTO c VALUES (1, NULL, 'j', 10)"); });
  CHECK(pair.note() == R"(Key (x, y)=(10, j) is not present in table "p".)");

  db->execute("INSERT INTO c VALUES (1, 1, 'k', 10)");
  auto referenced = failure([&] { db->execute("DELETE FROM p WHERE id = 1"); });
  CHECK(sqlstate(referenced) == "23503");
  CHECK(std::string{referenced.what()} ==
        R"(update or delete on table "p" violates foreign key constraint "c_pid_fkey" on table "c")");
  CHECK(referenced.note() == R"(Key (id)=(1) is still referenced from table "c".)");
  db->execute("UPDATE c SET pid = NULL");
  auto restricted = failure([&] { db->execute("UPDATE p SET b = 'z'"); });
  CHECK(std::string{restricted.what()} ==
        R"(update or delete on table "p" violates foreign key constraint "c_ab" on table "c")");
  CHECK(restricted.note() == R"(Key (a, b)=(10, k) is still referenced from table "c".)");
  CHECK(count(*db, "SELECT count(*) FROM p") == 1);

  // A value is written whole, an empty one too, whatever the column's name.
  db->execute(R"(CREATE TABLE e (a TEXT, "b=c" TEXT, PRIMARY KEY (a, "b=c")))");
  db->execute(R"(CREATE TABLE f (x TEXT, "y=z" TEXT, FOREIGN KEY (x, "y=z") REFERENCES e))");
  const auto wide = std::string(100, 'w');
  auto empty = failure([&] { db->execute("INSERT INTO f VALUES ('', '" + wide + "')"); });
  CHECK(empty.note() == "Key (x, y=z)=(, " + wide + R"() is not present in table "e".)");
  db->execute("INSERT INTO e VALUES ('', '" + wide + "')");
  db->execute("INSERT INTO f VALUES ('', '" + wide + "')");
  auto held = failure([&] { db->execute("DELETE FROM e"); });
  CHECK(held.note() == "Key (a, b=c)=(, " + wide + R"() is still referenced from table "f".)");
}

TEST_CASE("foreign keys: DROP SCHEMA CASCADE that would drop a key of a table outside the schema is 0A000",
          "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE SCHEMA s");
  db->execute("CREATE TABLE s.p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE s.c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES s.p)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES s.p)");
  CHECK(state_of([&] { db->execute("DROP SCHEMA s CASCADE"); }) == "0A000");
  CHECK(sqlstate(failure([&] { db->execute("INSERT INTO c VALUES (1, 1)"); })) == "23503");
  db->execute("DROP TABLE c");
  db->execute("DROP SCHEMA s CASCADE");  // the keys left are inside it
  CHECK(state_of([&] { db->execute("SELECT id FROM s.c"); }) == "42P01");
}

TEST_CASE("foreign keys: a child insert racing its parent's delete commits one of them, never an orphan",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
  db->execute("INSERT INTO p VALUES (1)");

  SECTION("the delete commits first") {
    auto child = db->begin();
    child.execute("INSERT INTO c VALUES (1, 1)");
    db->execute("DELETE FROM p WHERE id = 1");
    CHECK(commit_conflicts(child));
  }
  SECTION("the insert commits first") {
    auto parent = db->begin();
    parent.execute("DELETE FROM p WHERE id = 1");
    db->execute("INSERT INTO c VALUES (1, 1)");
    CHECK(commit_conflicts(parent));
    CHECK(count(*db, "SELECT count(*) FROM p") == 1);
  }
  CHECK(count(*db, "SELECT count(*) FROM c WHERE pid NOT IN (SELECT id FROM p)") == 0);
}

TEST_CASE("foreign keys: without a child index a parent delete conflicts with any write to the child table; with one, "
          "only with its children",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p, v INTEGER)");
  db->execute("INSERT INTO p VALUES (1), (2)");
  db->execute("INSERT INTO c VALUES (1, 2, 0)");
  const auto indexed = GENERATE(false, true);
  if (indexed) db->execute("CREATE INDEX c_pid ON c (pid)");
  auto parent = db->begin();
  parent.execute("DELETE FROM p WHERE id = 1");
  db->execute("UPDATE c SET v = 1 WHERE id = 1");  // a child of parent 2
  if (indexed) {
    CHECK(parent.commit() == CommitOutcome::Committed);
  } else {
    CHECK(commit_conflicts(parent));
  }
}

TEST_CASE("foreign keys: in a transaction each statement is checked when it ends, against the earlier ones' writes",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p ON DELETE CASCADE)");
  db->execute("CREATE TABLE d (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
  {
    auto t = db->begin();
    t.execute("INSERT INTO p VALUES (1)");
    t.execute("INSERT INTO c VALUES (1, 1), (2, 1)");
    t.execute("INSERT INTO d VALUES (1, 1)");
    CHECK(sqlstate(failure([&] { t.execute("DELETE FROM p WHERE id = 1"); })) == "23503");
  }
  CHECK(count(*db, "SELECT count(*) FROM p") == 0);
  auto t = db->begin();
  t.execute("INSERT INTO p VALUES (1)");
  t.execute("INSERT INTO c VALUES (1, 1), (2, 1)");
  t.execute("DELETE FROM p WHERE id = 1");
  CHECK(std::get<std::int64_t>(t.execute("SELECT count(*) FROM c").rows.at(0).at(0)) == 0);
  CHECK(t.commit() == CommitOutcome::Committed);
}

TEST_CASE("foreign keys: the keys survive a reopen", "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  {
    auto db = Database::open(dir.path());
    db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
    db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p ON DELETE CASCADE)");
    db->execute("CREATE TABLE plain (id INTEGER PRIMARY KEY)");
    db->execute("INSERT INTO p VALUES (1)");
    db->execute("INSERT INTO c VALUES (1, 1)");
  }
  auto db = Database::open(dir.path());
  CHECK(sqlstate(failure([&] { db->execute("INSERT INTO c VALUES (2, 9)"); })) == "23503");
  CHECK(state_of([&] { db->execute("DROP TABLE p"); }) == "2BP01");
  db->execute("DELETE FROM p");
  CHECK(count(*db, "SELECT count(*) FROM c") == 0);
  db->execute("INSERT INTO plain VALUES (1)");  // a record without keys reads as one
}

TEST_CASE("foreign keys: check_foreign_keys false checks and cascades nothing, in or out of a transaction",
          "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p ON DELETE CASCADE)");
  db->execute("INSERT INTO p VALUES (1)");
  db->execute("INSERT INTO c VALUES (1, 1)");
  ExecutionOptions replica;
  replica.check_foreign_keys = false;
  db->execute("INSERT INTO c VALUES (2, 9)", std::vector<Value>{}, replica);
  db->execute("DELETE FROM p", std::vector<Value>{}, replica);
  CHECK(count(*db, "SELECT count(*) FROM c") == 2);
  auto t = db->begin();
  t.execute("INSERT INTO c VALUES (3, 8)", std::vector<Value>{}, replica);
  CHECK(sqlstate(failure([&] { t.execute("INSERT INTO c VALUES (4, 8)"); })) == "23503");
}

// A parent delete or key update and the write that would orphan a child, in
// both commit orders, for each way a child or a parent is found: the second
// commit is 40001, and no child is left without its parent.
TEST_CASE("foreign keys: no race of a parent's removal and a child's insert leaves an orphan, however the keys are found",
          "[sql][api][fk][txn]") {
  struct Case {
    const char* name;
    std::vector<std::string> setup;
    std::string remove;
    std::string add;
    bool cascade{false};
  };
  const std::vector<Case> cases{
      {"a child index",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)", "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p)",
        "CREATE INDEX c_k ON c (k)"},
       "DELETE FROM p WHERE id = 1", "INSERT INTO c VALUES (1, 1)"},
      {"the child's primary key",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)", "CREATE TABLE c (k INTEGER REFERENCES p, id INTEGER, PRIMARY KEY (k, id))"},
       "DELETE FROM p WHERE id = 1", "INSERT INTO c VALUES (1, 1)"},
      {"a parent UNIQUE key",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)", "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p (u))"},
       "DELETE FROM p WHERE id = 1", "INSERT INTO c VALUES (1, 1)"},
      {"a parent key update",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)", "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p)"},
       "UPDATE p SET id = 7 WHERE id = 1", "INSERT INTO c VALUES (1, 1)"},
      {"a parent UNIQUE key update, a child index",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)", "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p (u))",
        "CREATE INDEX c_k ON c (k)"},
       "UPDATE p SET u = 7 WHERE id = 1", "INSERT INTO c VALUES (1, 1)"},
      {"CASCADE",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)",
        "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p ON DELETE CASCADE)"},
       "DELETE FROM p WHERE id = 1", "INSERT INTO c VALUES (1, 1)", true},
      {"CASCADE, a child index",
       {"CREATE TABLE p (id INTEGER PRIMARY KEY, u INTEGER UNIQUE)",
        "CREATE TABLE c (id INTEGER PRIMARY KEY, k INTEGER REFERENCES p ON DELETE CASCADE)", "CREATE INDEX c_k ON c (k)"},
       "DELETE FROM p WHERE id = 1", "INSERT INTO c VALUES (1, 1)", true},
  };
  const auto level = GENERATE(Isolation::Snapshot, Isolation::Serializable);
  for (const auto& c : cases) {
    for (const auto removal_first : {true, false}) {
      INFO(c.name << (removal_first ? ", the removal commits first" : ", the insert commits first"));
      sql_test::TempDir dir{"api_fk"};
      auto db = Database::open(dir.path());
      for (const auto& sql : c.setup) db->execute(sql);
      db->execute("INSERT INTO p VALUES (1, 1), (2, 2)");
      if (c.cascade) db->execute("INSERT INTO c VALUES (9, 1)");
      TransactionOptions opts;
      opts.isolation = level;
      auto open = db->begin(opts);
      open.execute(removal_first ? c.add : c.remove);
      db->execute(removal_first ? c.remove : c.add);
      CHECK(commit_conflicts(open));
      const auto key = c.setup[1].contains("p (u)") ? "u" : "id";
      CHECK(count(*db, std::string{"SELECT count(*) FROM c WHERE k NOT IN (SELECT "} + key + " FROM p)") == 0);
    }
  }
}

TEST_CASE("foreign keys: a parent delete conflicts with DDL that changes how its children are found, never an orphan",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("INSERT INTO p VALUES (1), (2)");
  SECTION("CREATE TABLE of a new child") {
    auto parent = db->begin();
    parent.execute("DELETE FROM p WHERE id = 1");
    db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
    db->execute("INSERT INTO c VALUES (1, 1)");
    CHECK(commit_conflicts(parent));
  }
  SECTION("DROP INDEX of the child index") {
    db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
    db->execute("CREATE INDEX c_pid ON c (pid)");
    auto parent = db->begin();
    parent.execute("DELETE FROM p WHERE id = 1");
    db->execute("DROP INDEX c_pid");
    db->execute("INSERT INTO c VALUES (1, 1)");
    CHECK(commit_conflicts(parent));
  }
  CHECK(count(*db, "SELECT count(*) FROM c WHERE pid NOT IN (SELECT id FROM p)") == 0);
}

TEST_CASE("foreign keys: SELECT FOR UPDATE of a parent and an insert of its child commit together, in either order",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY, v INTEGER)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
  db->execute("INSERT INTO p VALUES (1, 0)");
  TransactionOptions opts;
  opts.isolation = GENERATE(Isolation::Snapshot, Isolation::Serializable);
  const auto lock_first = GENERATE(true, false);
  const auto lock = "SELECT id FROM p WHERE id = 1 FOR UPDATE";
  const auto insert = "INSERT INTO c VALUES (1, 1)";
  {
    auto t = db->begin(opts);
    t.execute(lock_first ? lock : insert);
    t.execute(lock_first ? insert : lock);
    CHECK(t.commit() == CommitOutcome::Committed);
  }
  // The lock still counts: a concurrent update of the parent is a conflict.
  auto t = db->begin(opts);
  t.execute(lock);
  t.execute("INSERT INTO c VALUES (2, 1)");
  db->execute("UPDATE p SET v = 1");
  CHECK(commit_conflicts(t));
}

TEST_CASE("foreign keys: at SERIALIZABLE a key check that failed under a savepoint is a read the commit checks",
          "[sql][api][fk][txn]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p)");
  db->execute("CREATE TABLE log (id INTEGER PRIMARY KEY)");
  TransactionOptions opts;
  opts.isolation = Isolation::Serializable;
  SECTION("a missing parent") {
    auto t = db->begin(opts);
    t.savepoint("a");
    CHECK(sqlstate(failure([&] { t.execute("INSERT INTO c VALUES (1, 5)"); })) == "23503");
    t.rollback_to("a");
    t.execute("INSERT INTO log VALUES (5)");
    db->execute("INSERT INTO p VALUES (5)");
    CHECK(commit_conflicts(t));
  }
  SECTION("a parent whose children were looked for") {
    db->execute("INSERT INTO p VALUES (5)");
    auto t = db->begin(opts);
    t.savepoint("a");
    t.execute("DELETE FROM p WHERE id = 5");
    t.rollback_to("a");
    t.execute("INSERT INTO log VALUES (5)");
    db->execute("INSERT INTO c VALUES (1, 5)");
    CHECK(commit_conflicts(t));
  }
}

TEST_CASE("foreign keys: a parent key at the engine's key limit is deleted through a child index of longer keys",
          "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE p (id TEXT PRIMARY KEY)");
  db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid TEXT REFERENCES p)");
  db->execute("CREATE INDEX c_pid ON c (pid)");
  std::size_t longest = 0;
  for (std::size_t n = 4070; n <= 4096; ++n) {
    if (state_of([&] { db->execute("INSERT INTO p VALUES ('" + std::string(n, 'k') + "')"); }) == "none") longest = n;
  }
  REQUIRE(longest > 4080);
  auto t = db->begin();
  t.execute("DELETE FROM p WHERE id = '" + std::string(longest, 'k') + "'");
  CHECK(t.commit() == CommitOutcome::Committed);
}

TEST_CASE("foreign keys: the check of a multi-row child insert holds no copy of its rows", "[sql][api][fk]") {
  sql_test::TempDir dir{"api_fk"};
  {
    auto db = Database::open(dir.path());
    db->execute("CREATE TABLE p (id INTEGER PRIMARY KEY)");
    db->execute("CREATE TABLE plain (id INTEGER PRIMARY KEY, pid INTEGER, v TEXT)");
    db->execute("CREATE TABLE c (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p, v TEXT)");
    db->execute("INSERT INTO p VALUES (1)");
  }
  // 200 KB of rows, under a statement budget of `bytes`.
  auto insert = [&](const std::string& table, std::uint64_t bytes) {
    DatabaseOptions opts;
    opts.statement_memory_bytes = bytes;
    auto db = Database::open(dir.path(), opts);
    auto sql = "INSERT INTO " + table + " VALUES ";
    for (auto i = 0; i < 100; ++i) sql += (i == 0 ? "(" : ", (") + std::to_string(i) + ", 1, '" + std::string(2000, 'v') + "')";
    return state_of([&] { db->execute(sql); });
  };
  std::uint64_t bytes = 100'000;
  while (insert("plain", bytes) != "none") {
    bytes += 50'000;
    REQUIRE(bytes < 5'000'000);
  }
  CHECK(insert("c", bytes + 100'000) == "none");
}
