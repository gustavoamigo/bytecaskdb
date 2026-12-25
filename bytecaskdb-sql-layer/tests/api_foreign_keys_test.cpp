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
