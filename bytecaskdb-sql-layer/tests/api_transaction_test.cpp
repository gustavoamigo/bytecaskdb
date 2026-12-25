// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The embedded API's transactions (docs/transaction_design.md, *Shape*):
// Database::begin's handle runs statements that read the transaction's own
// earlier writes, commits them as one batch or nothing, aborts on a failed
// statement with 25P02 after it, reports a conflict at commit as a
// serialization failure (40001), bounds its buffer (54000), rolls back when
// destroyed and is ended by close(); and handles on different threads run
// concurrently.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"
#include "tests/alloc_faults.h"

import bytecask.sql.api;
import bytecask.sql.text;
import bytecask.sql.tests.util;

using namespace bytecask::sql;

namespace {

auto open_db(const sql_test::TempDir& dir) -> std::unique_ptr<Database> {
  auto db = Database::open(dir.path());
  db->execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal BIGINT NOT NULL)");
  return db;
}

auto balance(Database& db, std::int64_t id) -> std::optional<std::int64_t> {
  auto r = db.execute("SELECT bal FROM acct WHERE id = $1", {id});
  if (r.rows.empty()) return std::nullopt;
  return std::get<std::int64_t>(r.rows[0][0]);
}

auto txn_balance(Transaction& t, std::int64_t id) -> std::optional<std::int64_t> {
  auto r = t.execute("SELECT bal FROM acct WHERE id = $1", {id});
  if (r.rows.empty()) return std::nullopt;
  return std::get<std::int64_t>(r.rows[0][0]);
}

}  // namespace

TEST_CASE("embedded API: a transaction reads its own writes and commits them as one batch", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{0}});
  t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{60}});
  t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{2}, std::int64_t{40}});
  CHECK(txn_balance(t, 1) == 60);
  CHECK(txn_balance(t, 2) == 40);
  // Nothing is visible outside before the commit.
  CHECK(balance(*db, 1) == 100);
  CHECK(balance(*db, 2) == std::nullopt);
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK_FALSE(t.is_open());
  CHECK(balance(*db, 1) == 60);
  CHECK(balance(*db, 2) == 40);
  CHECK_THROWS_AS(t.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), std::logic_error);
}

TEST_CASE("embedded API: a failed statement aborts the transaction: 25P02 until it ends, nothing written",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{1}});
  CHECK_THROWS_AS(t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{2}}), ExecError);
  CHECK(t.is_aborted());
  CHECK_THROWS_AS(t.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), TransactionAborted);
  // commit() rolls it back, as PostgreSQL's COMMIT does, and says so.
  CHECK(t.commit() == CommitOutcome::RolledBack);
  CHECK_FALSE(t.is_open());
  CHECK(balance(*db, 1) == std::nullopt);
  // A statement refused before it ran aborts it too.
  auto u = db->begin();
  CHECK_THROWS_AS(u.execute("SELECT bal FROM acct WHERE id = $1", std::vector<Value>{sql_test::bytes("x")}), ParamError);
  CHECK_THROWS_AS(u.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), TransactionAborted);
  u.rollback();
  CHECK_FALSE(u.is_open());
}

TEST_CASE("embedded API: a statement cached before a DDL is recompiled for a transaction", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  CHECK(balance(*db, 1) == 100);  // cached for this catalog version
  db->execute("DROP TABLE acct");
  db->execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal BIGINT NOT NULL)");
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{7}});
  CHECK(txn_balance(t, 1) == 7);
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, 1) == 7);
}

TEST_CASE("embedded API: in an aborted transaction a statement that does not parse is a syntax error, not 25P02",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  CHECK_THROWS_AS(t.execute("SELECT bal FROM nope WHERE id = $1", {std::int64_t{1}}), ast::SqlError);
  REQUIRE(t.is_aborted());
  CHECK_THROWS_AS(t.execute("SELEC bal"), ast::SqlError);
  CHECK_THROWS_AS(t.execute("SELECT bal FROM nope WHERE id = $1", {std::int64_t{1}}), TransactionAborted);
  CHECK(t.is_aborted());
}

TEST_CASE("embedded API: a conflict at commit is a serialization failure, and nothing is written", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  auto a = db->begin();
  auto b = db->begin();
  a.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{90}});
  a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{10}});
  b.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{50}});
  CHECK(b.commit() == CommitOutcome::Committed);
  try {
    (void)a.commit();
    FAIL("the second commit did not conflict");
  } catch (const SerializationFailure& e) {
    CHECK(e.conflict());
  }
  CHECK_FALSE(a.is_open());
  CHECK(balance(*db, 1) == 50);
  CHECK(balance(*db, 2) == std::nullopt);
}

TEST_CASE("embedded API: a transaction past its buffer bound is BC_E_LIMIT and aborted", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin({.max_bytes = 512});
  auto refused = false;
  for (std::int64_t i = 0; i < 100 && !refused; ++i) {
    try {
      t.execute("INSERT INTO acct VALUES ($1, $2)", {i, i});
    } catch (const ExecError& e) {
      CHECK(e.code() == BC_E_LIMIT);
      refused = true;
    }
  }
  CHECK(refused);
  CHECK(t.is_aborted());
  t.rollback();
  CHECK(balance(*db, 0) == std::nullopt);
}

TEST_CASE("embedded API: a transaction statement whose write set passes the transaction's bound is 54000 at the "
          "statement",
          "[sql][api][txn][memory]") {
  sql_test::TempDir dir{"api_txn_ws"};
  auto db = open_db(dir);
  for (std::int64_t i = 1; i <= 200; ++i) db->execute("INSERT INTO acct VALUES ($1, $2)", {i, i});
  auto t = db->begin({.max_bytes = 16u << 10});
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1000}, std::int64_t{1}});
  // One UPDATE of 200 rows: its write set passes 16 KiB as it grows, and the
  // statement fails there, the transaction with it.
  try {
    (void)t.execute("UPDATE acct SET bal = bal + 1 WHERE id >= $1", {std::int64_t{1}});
    FAIL("the statement passed the transaction's bound");
  } catch (const ExecError& e) {
    CHECK(e.code() == BC_E_LIMIT);
    CHECK(sqlstate(e) == std::string_view{"54000"});
  }
  CHECK(t.is_aborted());
  CHECK(t.commit() == CommitOutcome::RolledBack);
  CHECK(balance(*db, 1000) == std::nullopt);
  CHECK(balance(*db, 1) == 1);
  CHECK(balance(*db, 200) == 200);
  // Ten rows fit.
  auto u = db->begin({.max_bytes = 16u << 10});
  u.execute("UPDATE acct SET bal = bal + 1 WHERE id >= $1", {std::int64_t{191}});
  CHECK(u.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, 200) == 201);
}

TEST_CASE("embedded API: a statement over its memory budget is 54000 and leaves nothing behind, alone or in a transaction",
          "[sql][api][txn][memory]") {
  CHECK_THROWS_AS(Database::open(sql_test::TempDir{"api_mem0"}.path(), {.statement_memory_bytes = 0}),
                  std::invalid_argument);
  sql_test::TempDir dir{"api_mem"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 4096});
  db->execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal BIGINT NOT NULL)");
  for (std::int64_t i = 1; i <= 200; ++i) db->execute("INSERT INTO acct VALUES ($1, $2)", {i, i});
  auto state = [](auto&& run) -> std::string {
    try {
      run();
    } catch (const std::exception& e) {
      return std::string{sqlstate(e)};
    }
    return "00000";
  };
  // 200 result rows pass 4 KiB: a result row is held until the statement ends.
  CHECK(state([&] { (void)db->execute("SELECT id, bal FROM acct WHERE id >= $1", {std::int64_t{1}}); }) == "54000");
  // So do 200 rows updated: each built row goes when its scan step ends, but
  // the write set it joins is held until commit. Nothing is committed.
  CHECK(state([&] { (void)db->execute("UPDATE acct SET bal = bal + 1 WHERE id >= $1", {std::int64_t{1}}); }) ==
        "54000");
  CHECK(balance(*db, 1) == 1);
  CHECK(balance(*db, 200) == 200);
  // Two rows do not.
  CHECK(state([&] { (void)db->execute("UPDATE acct SET bal = bal + 1 WHERE id >= $1", {std::int64_t{199}}); }) ==
        "00000");
  CHECK(balance(*db, 200) == 201);
  // In a transaction it aborts the transaction: the earlier statement's write goes too.
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1000}, std::int64_t{1}});
  CHECK(state([&] { (void)t.execute("SELECT id, bal FROM acct WHERE id >= $1", {std::int64_t{1}}); }) == "54000");
  CHECK(t.is_aborted());
  CHECK(t.commit() == CommitOutcome::RolledBack);
  CHECK(balance(*db, 1000) == std::nullopt);
  CHECK(balance(*db, 1) == 1);
  // The budget is each statement's: one under it runs.
  CHECK(db->execute("SELECT id, bal FROM acct WHERE id >= $1", {std::int64_t{191}}).rows.size() == 10);
}

namespace {
// A table `wide` of `rows` rows of about 100 bytes, n = id, seeded through
// the engine in the layer's own encoding: a million INSERT statements would
// cost a test far more than the UPDATE it is about.
void seed_wide(Database& db, std::int64_t rows) {
  db.execute("CREATE TABLE wide (id BIGINT PRIMARY KEY, n BIGINT NOT NULL, pad VARCHAR(100) NOT NULL)");
  auto cat = db.live_catalog_for_testing().current();
  const auto* t = cat->table({kPublicSchema, "wide"});
  REQUIRE(t != nullptr);
  const auto part = cat->key_layout(t->id)->parts[0];
  const auto pad = sql_test::bytes(std::string(64, 'p'));
  auto encoded = true;
  std::size_t row_bytes = 0;
  for (std::int64_t first = 0; first < rows; first += 10'000) {
    bytecask::WritePlan plan;
    for (auto id = first; id < std::min(rows, first + 10'000); ++id) {
      RowWriter w{t->layout};
      Bytes row, key;
      encoded = encoded && w.set_i64(0, id) && w.set_i64(1, id) && w.set_bytes(2, pad) && w.finish(row);
      row_bytes = row.size();
      key_put_prefix(key, kNsRow, t->id);
      encoded = encoded && key_put_i64(key, id, part);
      plan.put(key, row);
    }
    REQUIRE(db.engine_for_testing().apply_batch({.sync = false}, std::move(plan)));
  }
  REQUIRE(encoded);
  CHECK(row_bytes >= 90);
  CHECK(row_bytes <= 110);
}

auto n_of(Database& db, std::int64_t id) -> std::int64_t {
  auto row = db.execute("SELECT n FROM wide WHERE id = $1", {id});
  REQUIRE(row.rows.size() == 1);
  return std::get<std::int64_t>(row.rows[0][0]);
}
}  // namespace

// A debug build, as the sanitizers run, takes a tenth of the rows under a
// tenth of the budget in the bulk tests: the same ratio of rows to
// budget, at a minute's less work. An optimised build, as CI's release run,
// runs them as stated.
#ifdef NDEBUG
constexpr std::int64_t kBulkScale = 1;
#else
constexpr std::int64_t kBulkScale = 10;
#endif

TEST_CASE("embedded API: a sort compiled while its table was small gives way, as the table grows, to the index in its "
          "order",
          "[sql][api][memory]") {
  sql_test::TempDir dir{"api_mem_grow"};
  // A sorter of n rows holds at least 192 + 128 n bytes: past 511 rows, 64 KiB.
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE g (id BIGINT PRIMARY KEY, x BIGINT NOT NULL, y BIGINT NOT NULL)");
  db->execute("CREATE INDEX g_x ON g (x)");
  auto insert = [&](std::int64_t from, std::int64_t to) {
    for (auto i = from; i <= to; ++i) db->execute("INSERT INTO g VALUES ($1, $2, $3)", {i, (i * 7919) % 1000, i % 2});
  };
  insert(1, 10);
  // Compiled at 10 rows: the full scan, filtered and sorted, costs less than
  // g_x's scan, which fetches each row. The table's count picks between them
  // each time the plan runs.
  const auto& st = db->prepare("SELECT id FROM g WHERE y >= $1 ORDER BY x, id");
  auto compiled = db->compilations();
  auto in_order = [&] {
    auto rows = db->execute(st, {std::int64_t{0}}).rows;
    std::vector<std::pair<std::int64_t, std::int64_t>> got;
    for (const auto& r : rows) {
      auto id = std::get<std::int64_t>(r[0]);
      got.emplace_back((id * 7919) % 1000, id);
    }
    return got.size() == rows.size() && std::ranges::is_sorted(got) ? got.size() : std::size_t{0};
  };
  CHECK(in_order() == 10);
  REQUIRE(st.plan_source().find("int64_t count0 = bc_count_range(cx, TBL_") != std::string::npos);
  // 1,000 rows: sorted, they would pass the budget (54000); the count takes
  // g_x's scan, which holds a row at a time. Nothing recompiled.
  insert(11, 1000);
  CHECK(in_order() == 1000);
  CHECK(db->compilations() == compiled);
}

TEST_CASE("embedded API: a hash join's choice by the budget counts each row's and key's bytes, so the build fits",
          "[sql][api][memory][hash]") {
  sql_test::TempDir dir{"api_mem_hash"};
  // A row of b holds at least 8 + 4 + 9 x 8 = 84 bytes (its header, a
  // 4-byte bitmap, nine BIGINTs) and its key 9, so a hash table of n of them
  // at least 192 + n x (240 + 84 + 9): past 64 KiB from 197 rows. A threshold of the entries alone, 240 bytes each, would be
  // 273.
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE b (id BIGINT PRIMARY KEY, g BIGINT NOT NULL, j BIGINT, c1 BIGINT, c2 BIGINT, c3 BIGINT, "
              "c4 BIGINT, c5 BIGINT, c6 BIGINT)");
  db->execute("CREATE INDEX b_g ON b (g)");
  db->execute("CREATE TABLE pr (id BIGINT PRIMARY KEY, v BIGINT)");
  auto insert = [&](std::int64_t from, std::int64_t to) {
    for (auto i = from; i <= to; ++i) {
      db->execute("INSERT INTO b VALUES ($1, $2, $1, $1, $1, $1, $1, $1, $1)", {i, std::int64_t{1}});
    }
  };
  insert(1, 20);
  for (std::int64_t i = 1; i <= 30; ++i) db->execute("INSERT INTO pr VALUES ($1, $1)", {i});
  // Compiled at 20 rows of b: the hash join built on b's range, which the
  // plan counts against 197 when it runs.
  const std::string sql = "SELECT b.id, pr.id FROM b, pr WHERE b.g = $1 AND pr.v = b.j";
  const auto& st = db->prepare(sql);
  auto compiled = db->compilations();
  CHECK(db->execute(st, {std::int64_t{1}}).rows.size() == 20);
  REQUIRE(st.plan_source().find("bc_hash_open") != std::string::npos);
  REQUIRE(st.plan_source().find(", 197);") != std::string::npos);
  // 230 rows: the hash join would pass the budget; the count takes pr read
  // once per row of b, which holds a row at a time. Nothing recompiled.
  insert(21, 230);
  CHECK(db->execute(st, {std::int64_t{1}}).rows.size() == 30);
  CHECK(db->compilations() == compiled);
  // The hash join's branch, as a threshold of 273 would take it: 54000.
  try {
    (void)db->alternatives_for_testing(sql, {std::int64_t{1}});
    FAIL("every plan ran");
  } catch (const ExecError& e) {
    CHECK(e.code() == BC_E_LIMIT);
  }
}

TEST_CASE("embedded API: a bulk UPDATE of 200K rows passes the default memory budget, is 54000 and commits nothing",
          "[sql][api][memory]") {
  constexpr std::int64_t kRows = 200'000 / kBulkScale;
  sql_test::TempDir dir{"api_bulk_over"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = DatabaseOptions{}.statement_memory_bytes / kBulkScale});
  seed_wide(*db, kRows);
  // Each built row goes when its step ends, but the write set holds every
  // row it puts until commit, about 540 bytes a row: 200K of them pass
  // 64 MiB.
  try {
    (void)db->execute("UPDATE wide SET n = n + 1 WHERE id >= $1", {std::int64_t{0}});
    FAIL("the UPDATE ran within the statement budget");
  } catch (const ExecError& e) {
    CHECK(e.code() == BC_E_LIMIT);
    CHECK(sqlstate(e) == std::string_view{"54000"});
  }
  for (std::int64_t id : {std::int64_t{0}, kRows / 2, kRows - 1}) CHECK(n_of(*db, id) == id);
}

TEST_CASE("embedded API: a bulk UPDATE of 1M rows of 100 bytes runs with the memory budget raised to 1 GiB",
          "[sql][api][memory]") {
  constexpr std::int64_t kRows = 1'000'000 / kBulkScale;
  sql_test::TempDir dir{"api_bulk"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = (std::uint64_t{1} << 30) / kBulkScale});
  seed_wide(*db, kRows);
  auto r = db->execute("UPDATE wide SET n = n + 1 WHERE id >= $1", {std::int64_t{0}});
  CHECK(r.affected == kRows);
  for (std::int64_t id : {std::int64_t{0}, kRows / 2, kRows - 1}) CHECK(n_of(*db, id) == id + 1);
}

TEST_CASE("embedded API: a commit past the engine's 1 GiB batch limit is 54000 and commits nothing",
          "[sql][api][memory]") {
  // 260 rows of a value just under the engine's 4 MiB value limit: one
  // UPDATE putting all of them is a write plan over 1 GiB. The statement
  // budget and the transaction's bound are raised past it and the plan's
  // copy of it, so the engine's own limit is what refuses it, at commit.
  // The engine's limit does not scale, so a debug build, as the sanitizers
  // run, which takes a tenth of the bulk tests, skips it: it holds over
  // 2 GiB.
  if (kBulkScale != 1) SKIP("runs in optimised builds only: the engine's 1 GiB batch limit does not scale");
  constexpr std::int64_t kRows = 260;
  constexpr std::uint64_t kRoom = std::uint64_t{3} << 30;
  sql_test::TempDir dir{"api_batch_limit"};
  auto db = Database::open(dir.path(), {.sync = SyncMode::AtFileRotation, .statement_memory_bytes = kRoom});
  db->execute("CREATE TABLE big (id BIGINT PRIMARY KEY, v BYTEA NOT NULL)");
  for (std::int64_t id = 0; id < kRows; ++id) db->execute("INSERT INTO big VALUES ($1, $2)", {id, sql_test::bytes("v")});
  const Value value = sql_test::bytes(std::string((std::size_t{4} << 20) - 1024, 'v'));
  auto expect_54000 = [](auto&& run) {
    try {
      run();
      FAIL("the engine took a write plan over 1 GiB");
    } catch (const ExecError& e) {
      CHECK(e.code() == BC_E_LIMIT);
      CHECK(sqlstate(e) == std::string_view{"54000"});
      CHECK(std::string_view{e.what()}.find("exceeds the limit of 1073741824 bytes per write") !=
            std::string_view::npos);
    }
  };
  auto untouched = [&] {
    auto rows = db->execute("SELECT id, v FROM big WHERE id >= $1", {std::int64_t{0}});
    CHECK(std::ssize(rows.rows) == kRows);
    for (const auto& row : rows.rows) CHECK(row[1] == Value{sql_test::bytes("v")});
  };
  expect_54000([&] { (void)db->execute("UPDATE big SET v = $1 WHERE id >= $2", {value, std::int64_t{0}}); });
  untouched();
  // A transaction's commit is refused alike, and rolled back.
  auto t = db->begin({.max_bytes = kRoom});
  t.execute("UPDATE big SET v = $1 WHERE id >= $2", {value, std::int64_t{0}});
  expect_54000([&] { (void)t.commit(); });
  untouched();
}

TEST_CASE("embedded API: a join over many outer rows runs in a small memory budget (#551)", "[sql][api][memory]") {
  sql_test::TempDir dir{"api_join"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE ol (w BIGINT, id BIGINT, item BIGINT NOT NULL, PRIMARY KEY (w, id))");
  db->execute("CREATE TABLE st (i BIGINT, w BIGINT, pad VARCHAR(300) NOT NULL, PRIMARY KEY (i, w))");
  constexpr std::int64_t kItems = 10;
  constexpr std::int64_t kOuter = 5000;
  const Value pad = sql_test::bytes(std::string(300, 's'));
  for (std::int64_t i = 0; i < kItems; ++i) db->execute("INSERT INTO st VALUES ($1, $2, $3)", {i, std::int64_t{1}, pad});
  for (std::int64_t first = 0; first < kOuter; first += 1000) {
    auto t = db->begin();
    for (auto id = first; id < first + 1000; ++id) {
      t.execute("INSERT INTO ol VALUES ($1, $2, $3)", {std::int64_t{1}, id, id % kItems});
    }
    REQUIRE(t.commit() == CommitOutcome::Committed);
  }
  // Each outer row reads an inner row of over 300 bytes, and builds its key
  // and a group key: 5,000 of them pass 1.5 MB, the budget is 64 KiB.
  auto r = db->execute("SELECT COUNT(DISTINCT st.i) FROM ol, st WHERE ol.w = $1 AND st.i = ol.item AND st.w = $1",
                       {std::int64_t{1}});
  REQUIRE(r.rows.size() == 1);
  CHECK(std::get<std::int64_t>(r.rows[0][0]) == kItems);
}

TEST_CASE("embedded API: a self-join, a chain of joins and a join on a comparison run in a small memory budget",
          "[sql][api][memory][join]") {
  sql_test::TempDir dir{"api_join_forms"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE m (id BIGINT PRIMARY KEY, g BIGINT NOT NULL, pad VARCHAR(200) NOT NULL)");
  db->execute("CREATE INDEX m_g ON m (g)");
  constexpr std::int64_t kRows = 3000;
  const Value pad = sql_test::bytes(std::string(200, 'p'));
  for (std::int64_t first = 0; first < kRows; first += 1000) {
    auto t = db->begin();
    for (auto id = first; id < first + 1000; ++id) t.execute("INSERT INTO m VALUES ($1, $2, $3)", {id, id % 50, pad});
    REQUIRE(t.commit() == CommitOutcome::Committed);
  }
  auto count = [&](std::string_view sql, std::vector<Value> params = {}) {
    auto r = db->execute(sql, params);
    REQUIRE(r.rows.size() == 1);
    return std::get<std::int64_t>(r.rows[0][0]);
  };
  // Each row a loop reads is 200 bytes and more; 3,000 of them, never mind their pairs, are 600 KB against a
  // 64 KiB budget, so no side is held. A self-join on the key, on a column, and on a comparison, whose pairs
  // are the product of the sides, only counted.
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON x.id = y.id") == kRows);
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON x.g = y.g WHERE x.id < $1", {std::int64_t{10}}) == 10 * kRows / 50);
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON x.id < y.id WHERE x.id >= $1", {kRows - 100}) == 99 * 100 / 2);
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON x.id <> y.id WHERE x.id < $1 AND y.id < $2",
              {std::int64_t{40}, std::int64_t{60}}) == 40 * 60 - 40);
  // A chain of three tables, inner and left, and a predicate over both sides of a pair.
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON y.id = x.id JOIN m z ON z.id = y.id") == kRows);
  CHECK(count("SELECT count(*) FROM m x LEFT JOIN m y ON y.id = x.id LEFT JOIN m z ON z.id = y.id") == kRows);
  CHECK(count("SELECT count(*) FROM m x LEFT JOIN m y ON y.id = x.g LEFT JOIN m z ON z.id = y.g WHERE x.id < $1",
              {std::int64_t{100}}) == 100);
  CHECK(count("SELECT count(*) FROM m x JOIN m y ON NOT (x.id = y.id) AND x.g = y.g WHERE x.id < $1",
              {std::int64_t{10}}) == 10 * (kRows / 50 - 1));
  // The pairs of a join with no key at all are a product the statement does not hold, whatever the budget.
  CHECK(count("SELECT count(*) FROM m x, m y WHERE x.id < $1 AND y.id < $1", {std::int64_t{200}}) == 200 * 200);
}

TEST_CASE("embedded API: destroying an open transaction rolls it back; close() ends the open ones",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  {
    auto t = db->begin();
    t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{1}});
  }
  CHECK(balance(*db, 1) == std::nullopt);
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{1}});
  auto moved = std::move(t);  // the handle moves; the transaction is the same
  CHECK_FALSE(t.is_open());
  CHECK(moved.is_open());
  db->close();
  CHECK_FALSE(moved.is_open());
  CHECK_THROWS_AS((void)moved.commit(), DbClosed);
  CHECK_THROWS_AS(db->begin(), DbClosed);
  moved.rollback();  // ended already: nothing to do
  auto again = Database::open(dir.path());
  CHECK(balance(*again, 1) == std::nullopt);
}

TEST_CASE("embedded API: transactions on different threads run concurrently and lose no update", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  constexpr int kThreads = 8, kEach = 25;
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{0}, std::int64_t{0}});
  for (std::int64_t i = 1; i <= kThreads; ++i) db->execute("INSERT INTO acct VALUES ($1, $2)", {i, std::int64_t{0}});
  // Prepared once, before the threads: a transaction's statements only read
  // the prepared statement.
  const auto& read = db->prepare("SELECT bal FROM acct WHERE id = $1");
  const auto& write = db->prepare("UPDATE acct SET bal = $2 WHERE id = $1");
  std::atomic<int> conflicts{0};
  std::vector<std::thread> threads;
  for (int n = 1; n <= kThreads; ++n) {
    threads.emplace_back([&, n] {
      for (int done = 0; done < kEach;) {
        auto t = db->begin();
        // Each moves one unit from the shared row 0's counter onto its own.
        auto shared = std::get<std::int64_t>(t.execute(read, {std::int64_t{0}}).rows.at(0).at(0));
        auto own = std::get<std::int64_t>(t.execute(read, {std::int64_t{n}}).rows.at(0).at(0));
        t.execute(write, {std::int64_t{0}, shared + 1});
        t.execute(write, {std::int64_t{n}, own + 1});
        try {
          if (t.commit() == CommitOutcome::Committed) ++done;
        } catch (const SerializationFailure&) {
          ++conflicts;
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK(balance(*db, 0) == kThreads * kEach);
  for (std::int64_t i = 1; i <= kThreads; ++i) CHECK(balance(*db, i) == kEach);
  INFO("conflicts " << conflicts.load());
}

TEST_CASE("embedded API: a moved-from transaction has ended", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  auto u = std::move(t);
  CHECK_FALSE(t.is_open());  // NOLINT(bugprone-use-after-move): what a moved-from handle does is the test
  CHECK_FALSE(t.is_aborted());
  CHECK_THROWS_AS(t.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), std::logic_error);
  CHECK_THROWS_AS((void)t.commit(), std::logic_error);
  t.rollback();
  u.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{1}});
  t = std::move(u);  // u is moved from now, t the open one
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, 1) == 1);
}

TEST_CASE("embedded API: a transaction may outlive its database, and close() racing it ends it", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  std::optional<Transaction> t;
  {
    auto db = open_db(dir);
    t.emplace(db->begin());
    t->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{1}});
  }  // the database is destroyed, and closed, with the transaction open
  CHECK_FALSE(t->is_open());
  CHECK_THROWS_AS(t->execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), DbClosed);
  t->rollback();
  t.reset();
  auto db = Database::open(dir.path());
  CHECK(balance(*db, 1) == std::nullopt);
  // close() from another thread while a transaction runs statements: each
  // statement either runs or is refused, and the transaction ends, never
  // left looking open.
  auto u = db->begin();
  std::atomic<bool> started{false};
  std::thread worker{[&] {
    for (std::int64_t i = 0;; ++i) {
      try {
        (void)u.execute("SELECT bal FROM acct WHERE id = $1", {i});
        started = true;
      } catch (const DbClosed&) {
        return;
      } catch (const std::logic_error&) {
        return;
      }
    }
  }};
  while (!started) std::this_thread::yield();
  db->close();
  worker.join();
  CHECK_FALSE(u.is_open());
}

TEST_CASE("embedded API: a transaction reads a table dropped and created again after its pin as at the pin",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  auto t = db->begin();
  CHECK(txn_balance(t, 1) == 100);  // the first statement pins the catalog
  db->execute("DROP TABLE acct");
  db->execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal BIGINT NOT NULL)");
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{7}});
  CHECK(balance(*db, 1) == 7);  // the shared statement, bound again at the live catalog
  // The transaction binds only against the catalog it pinned: its snapshot
  // holds the old table's rows, and it reads them. The shared plan, bound
  // at the live catalog, is not run; a private one is compiled at the pin.
  auto compiled = db->compilations();
  CHECK(txn_balance(t, 1) == 100);
  CHECK(db->compilations() == compiled + 1);
  CHECK(t.private_plans_for_testing() == 1);
  CHECK(t.commit() == CommitOutcome::Committed);  // it only read
  compiled = db->compilations();
  auto u = db->begin();
  CHECK(txn_balance(u, 1) == 7);
  CHECK(u.commit() == CommitOutcome::Committed);
  CHECK(db->compilations() == compiled);
}

TEST_CASE("embedded API: transactions commit concurrently while other threads prepare and run autocommit statements",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  constexpr int kCommitters = 4, kEach = 30, kPrepares = 40;
  for (std::int64_t i = 0; i < kCommitters; ++i) db->execute("INSERT INTO acct VALUES ($1, $2)", {i, std::int64_t{0}});
  std::atomic<int> done{0};
  std::vector<std::thread> threads;
  for (std::int64_t n = 0; n < kCommitters; ++n) {
    threads.emplace_back([&, n] {
      for (int i = 0; i < kEach; ++i) {
        auto t = db->begin();
        auto bal = txn_balance(t, n).value();
        t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {n, bal + 1});
        // Each writes its own row: none conflicts.
        CHECK(t.commit() == CommitOutcome::Committed);
      }
      ++done;
    });
  }
  threads.emplace_back([&] {
    // Distinct texts: each prepare is a cache miss and a compile.
    for (int i = 0; i < kPrepares; ++i) {
      (void)db->prepare("SELECT bal FROM acct WHERE id = $1" + std::string(static_cast<std::size_t>(i) + 1, ' '));
    }
  });
  threads.emplace_back([&] {
    while (done.load() < kCommitters) (void)balance(*db, 0);
  });
  for (auto& th : threads) th.join();
  for (std::int64_t i = 0; i < kCommitters; ++i) CHECK(balance(*db, i) == kEach);
}

TEST_CASE("embedded API: an allocation failure in commit() never changes its outcome", "[sql][api][txn][alloc]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  // A conflicting commit, then one that would succeed: each allocation of the
  // commit failed in turn.
  for (auto conflicting : {true, false}) {
    INFO((conflicting ? "conflicting" : "succeeding") << " commit");
    auto unknowns = 0;
    for (long nth = 1;; ++nth) {
      sql_test::TempDir dir{"api_txn"};
      std::optional<std::int64_t> stored;
      std::string outcome;
      auto fired = false;
      {
        auto db = open_db(dir);
        db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
        auto a = db->begin();
        a.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{90}});
        if (conflicting) {
          auto b = db->begin();
          b.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{50}});
          REQUIRE(b.commit() == CommitOutcome::Committed);
        }
        {
          bytecask::testing::ScopedAllocFaults faults{nth, false};
          try {
            (void)a.commit();
            outcome = "committed";
          } catch (const SerializationFailure&) {
            outcome = "conflict";
          } catch (const TransactionResolutionUnknown&) {
            outcome = "unknown";
          } catch (const ExecError& e) {
            outcome = e.code() == BC_E_MEMORY ? "memory" : "error";
          } catch (const std::bad_alloc&) {
            outcome = "bad_alloc";
          }
          fired = faults.report().fired;
        }
        INFO("allocation " << nth << ": " << outcome);
        CHECK_FALSE(a.is_open());
        // Unknown exactly when the failure degraded the engine: the batch
        // may be in the data file.
        CHECK(db->engine_for_testing().is_degraded() == (outcome == "unknown"));
        if (outcome == "unknown") {
          CHECK_FALSE(conflicting);  // a conflict is found before anything is written
        } else {
          CHECK((outcome == (conflicting ? "conflict" : "committed") || outcome == "memory"));
          stored = balance(*db, 1);
        }
      }
      if (outcome == "unknown") {
        // Whichever way it went, it went whole, as a reopen finds it.
        auto db = Database::open(dir.path());
        auto bal = balance(*db, 1);
        CHECK((bal == 100 || bal == 90));
        ++unknowns;
      } else {
        CHECK(stored == (outcome == "committed" ? 90 : conflicting ? 50 : 100));
      }
      if (!fired) break;
    }
    // The sweep reaches failures after the batch is in the data file.
    if (!conflicting) CHECK(unknowns > 0);
  }
}

TEST_CASE("embedded API: an allocation failure in an autocommit statement never changes its outcome",
          "[sql][api][alloc]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  const auto& insert = db->prepare("INSERT INTO acct VALUES ($1, $2)");
  const auto& update = db->prepare("UPDATE acct SET bal = $2 WHERE id = $1");
  // A duplicate key, a conflict on every retry, and a new row: every
  // allocation of the call failed in turn. The outcome is the call's own,
  // BC_E_MEMORY with nothing written, or, exactly when the failure left the
  // engine degraded after the batch may have reached it, 08007.
  // std::bad_alloc only from the call's first allocations, the parameters'
  // copy, before anything runs: never once the plan has run, when it would
  // hide the outcome.
  enum class Case { Duplicate, Conflict, Insert };
  for (auto which : {Case::Duplicate, Case::Conflict, Case::Insert}) {
    db->conflict_on_every_commit_for_testing(which == Case::Conflict);
    auto ran = false;
    auto unknowns = 0;
    for (long nth = 1;; ++nth) {
      // Built before the faults are armed; each insert's row its own.
      const std::vector<Value> params{which == Case::Insert ? std::int64_t{1000} + nth : std::int64_t{1},
                                      std::int64_t{7}};
      std::string outcome;
      auto fired = false;
      {
        bytecask::testing::ScopedAllocFaults faults{nth, false};
        try {
          (void)db->execute(which == Case::Conflict ? update : insert, params);
          outcome = "ran";
        } catch (const TransactionResolutionUnknown&) {
          outcome = "unknown";
        } catch (const ExecError& e) {
          outcome = e.conflict()                     ? "conflict"
                    : e.code() == BC_E_MEMORY        ? "memory"
                    : e.code() == BC_E_CONSTRAINT    ? "duplicate"
                    : e.code() == BC_E_DEGRADED      ? "degraded"
                                                     : "error";
        } catch (const std::bad_alloc&) {
          outcome = "bad_alloc";
        }
        fired = faults.report().fired;
      }
      INFO("case " << static_cast<int>(which) << ", allocation " << nth << ": " << outcome);
      auto degraded = db->engine_for_testing().is_degraded();
      if (outcome == "bad_alloc") {
        CHECK_FALSE(ran);
      } else {
        ran = true;
        switch (which) {
          case Case::Duplicate:
            CHECK((outcome == "duplicate" || outcome == "memory"));
            CHECK_FALSE(degraded);
            break;
          case Case::Conflict:
            // The test's own conflict hook writes before the commit: a
            // failed allocation there can degrade the engine, and the
            // commit is then refused, with nothing written; never unknown.
            CHECK((outcome == "conflict" || outcome == "memory" || (degraded && outcome == "degraded")));
            break;
          case Case::Insert:
            CHECK((outcome == "ran" || outcome == "memory" || outcome == "unknown"));
            CHECK(degraded == (outcome == "unknown"));
            if (outcome == "memory") CHECK(balance(*db, std::int64_t{1000} + nth) == std::nullopt);
            if (outcome == "unknown") ++unknowns;
            break;
        }
      }
      if (degraded) db->engine_for_testing().resume();
      if (!fired) break;
    }
    if (which == Case::Insert) CHECK(unknowns > 0);  // the sweep reaches failures after the append
  }
  db->conflict_on_every_commit_for_testing(false);
  CHECK(balance(*db, 1) == 100);
}

namespace {

// Every allocation of an execute of `sql`, with $1 = 1, failed in turn:
// BC_E_MEMORY, or the rows of a run no failure reached; bad_alloc only before
// the plan runs. Its plan holds `structure`. Compiled only where the seam
// is, which a sanitizer runtime defining operator new leaves out.
void sweep_plan_allocations(Database& db, const std::string& sql, std::string_view structure) {
#ifdef BYTECASK_NO_ALLOC_FAULTS
  (void)db;
  (void)sql;
  (void)structure;
#else
  INFO(sql);
  const auto& st = db.prepare(sql);
  const std::vector<Value> params{std::int64_t{1}};
  auto want = db.execute(st, params).rows;
  REQUIRE(st.plan_source().find(structure) != std::string::npos);
  auto failed = 0;
  for (long nth = 1;; ++nth) {
    REQUIRE(nth < 100000);
    std::string outcome;
    std::optional<decltype(want)> got;
    auto fired = false;
    {
      bytecask::testing::ScopedAllocFaults faults{nth, false};
      try {
        got = db.execute(st, params).rows;
        outcome = "ran";
      } catch (const ExecError& e) {
        outcome = e.code() == BC_E_MEMORY ? "memory" : "error";
      } catch (const std::bad_alloc&) {
        outcome = "bad_alloc";
      }
      fired = faults.report().fired;
    }
    INFO("allocation " << nth << ": " << outcome);
    CHECK((outcome == "ran" || outcome == "memory" || outcome == "bad_alloc"));
    if (got) CHECK(*got == want);
    if (!fired) {
      CHECK(outcome == "ran");
      break;
    }
    ++failed;
  }
  CHECK(failed > 0);
#endif
}

// acct and owner, 12 rows each: owner.acct NULL in every fourth row, and
// equal in several.
auto open_owners(const sql_test::TempDir& dir) -> std::unique_ptr<Database> {
  auto db = open_db(dir);
  db->execute("CREATE TABLE owner (id BIGINT PRIMARY KEY, acct BIGINT, name BYTEA)");
  for (std::int64_t k = 1; k <= 12; ++k) {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {k, (k * 7) % 5});
    db->execute("INSERT INTO owner VALUES ($1, $2, $3)",
                {k, k % 4 == 0 ? Value{} : Value{(k * 5) % 13}, Value{std::vector<std::byte>(static_cast<std::size_t>(k % 3), std::byte{'x'})}});
  }
  return db;
}

}  // namespace

TEST_CASE("embedded API: an allocation failure in a sorted plan is BC_E_MEMORY or its rows", "[sql][api][alloc]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  sql_test::TempDir dir{"api_sort_faults"};
  auto db = open_owners(dir);
  // Each a plan the compiler sorts: a full scan or a range, under a LIMIT or
  // not, on a join, FOR UPDATE; then a join of two scans, a sorter per loop.
  for (const auto* sql : {
           "SELECT id, bal FROM acct WHERE bal >= $1 ORDER BY bal DESC, id",
           "SELECT id FROM owner WHERE id > $1 ORDER BY acct NULLS FIRST, name DESC LIMIT 3",
           "SELECT owner.id, bal FROM owner, acct WHERE owner.id > $1 AND acct.id = owner.acct ORDER BY bal, owner.id",
           "SELECT id, bal FROM acct WHERE id > $1 ORDER BY bal LIMIT 4 FOR UPDATE",
       }) {
    sweep_plan_allocations(*db, sql, "bc_sorter_open");
  }
  sweep_plan_allocations(
      *db, "SELECT owner.id, acct.id FROM owner, acct WHERE owner.id > $1 AND acct.bal >= $1 ORDER BY acct.bal, owner.id",
      "bc_sorter_nth");
}

TEST_CASE("embedded API: an allocation failure in a hash join plan is BC_E_MEMORY or its rows", "[sql][api][alloc]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  sql_test::TempDir dir{"api_hash_faults"};
  auto db = open_owners(dir);
  // Joined on a column no key holds, NULL in some rows and equal in several:
  // a hash join, alone, sorted on its probe side, and under a LIMIT.
  for (const auto* sql : {
           "SELECT owner.id, acct.id FROM owner, acct WHERE owner.id > $1 AND acct.bal = owner.acct",
           "SELECT owner.id, acct.id FROM owner, acct WHERE owner.id > $1 AND acct.bal = owner.acct ORDER BY acct.id DESC",
           "SELECT count(DISTINCT owner.name) FROM owner, acct WHERE acct.bal > $1 AND owner.acct = acct.bal",
           "SELECT acct.id FROM owner, acct WHERE owner.id > $1 AND acct.bal = owner.acct LIMIT 2",
       }) {
    sweep_plan_allocations(*db, sql, "bc_hash_open");
  }
  // Sorted above the join, a sorter of each table's rows.
  sweep_plan_allocations(*db,
                         "SELECT owner.id, acct.id FROM owner, acct WHERE owner.id > $1 AND acct.bal = owner.acct "
                         "ORDER BY acct.id DESC, owner.id LIMIT 5",
                         "bc_sorter_nth");
}

TEST_CASE("embedded API: a DDL whose commit may have reached the engine is 08007", "[sql][api][alloc]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  auto unknowns = 0;
  for (long nth = 1;; ++nth) {
    sql_test::TempDir dir{"api_ddl_unknown"};
    std::string outcome;
    auto fired = false;
    {
      auto db = open_db(dir);
      for (std::int64_t i = 0; i < 8; ++i) db->execute("INSERT INTO acct VALUES ($1, $2)", {i, i});
      const auto& ddl = db->prepare("CREATE INDEX acct_bal ON acct (bal)");
      {
        bytecask::testing::ScopedAllocFaults faults{nth, false};
        try {
          (void)db->execute(ddl, {});
          outcome = "ran";
        } catch (const TransactionResolutionUnknown&) {
          outcome = "unknown";
        } catch (const std::bad_alloc&) {
          outcome = "failed";
        } catch (const std::exception&) {
          outcome = "failed";
        }
        fired = faults.report().fired;
      }
      INFO("allocation " << nth << ": " << outcome);
      CHECK(db->engine_for_testing().is_degraded() == (outcome == "unknown"));
      if (outcome == "unknown") ++unknowns;
    }
    // Whichever way it went, it went whole: the index is there or not, the
    // rows as they were. A failure that was not 08007 wrote nothing.
    auto db = Database::open(dir.path());
    auto has_index = db->catalog()->index({kPublicSchema, "acct_bal"}).second != nullptr;
    if (outcome == "ran") CHECK(has_index);
    if (outcome == "failed") CHECK_FALSE(has_index);
    for (std::int64_t i = 0; i < 8; ++i) CHECK(balance(*db, i) == i);
    if (!fired) break;
  }
  CHECK(unknowns > 0);
}

TEST_CASE("embedded API: a statement runs only on the database that prepared it", "[sql][api][txn]") {
  sql_test::TempDir d1{"api_txn"}, d2{"api_txn"};
  auto db1 = open_db(d1);
  auto db2 = open_db(d2);
  const auto& stmt = db1->prepare("SELECT bal FROM acct WHERE id = $1");
  auto cached = db2->cached_plans();
  CHECK_THROWS_AS(db2->execute(stmt, {std::int64_t{1}}), std::logic_error);
  auto t = db2->begin();
  CHECK_THROWS_AS(t.execute(stmt, {std::int64_t{1}}), std::logic_error);
  CHECK(t.is_open());
  CHECK_FALSE(t.is_aborted());  // a misuse of the handle, not a failed statement
  CHECK(db2->cached_plans() == cached);
  CHECK(t.commit() == CommitOutcome::Committed);
}

TEST_CASE("embedded API: a DDL that finds another in progress is 40001 at once", "[sql][api]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  std::string second;
  // The first DDL is held mid-commit while a second runs on another thread.
  db->live_catalog_for_testing().set_commit_hook_for_testing([&] {
    std::thread other{[&] {
      try {
        db->execute("CREATE TABLE other (id BIGINT PRIMARY KEY)");
        second = "ran";
      } catch (const SerializationFailure&) {
        second = "40001";
      }
    }};
    other.join();
  });
  db->execute("CREATE INDEX acct_bal ON acct (bal)");
  db->live_catalog_for_testing().set_commit_hook_for_testing({});
  CHECK(second == "40001");
  CHECK(db->catalog()->table({kPublicSchema, "other"}) == nullptr);
  db->execute("CREATE TABLE other (id BIGINT PRIMARY KEY)");  // retried, it runs
  CHECK(db->catalog()->table({kPublicSchema, "other"}) != nullptr);
}

TEST_CASE("embedded API: a DDL racing a transaction's first statement re-pins it, not 40001", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{100}});
  CHECK(balance(*db, 1) == 100);
  // Right after the first statement pins the catalog, a DDL replaces the
  // table and the shared statement is recompiled for it: the pin is older
  // than the plan, and the statement has read nothing.
  auto raced = false;
  db->after_txn_pin_for_testing([&] {
    if (raced) return;
    raced = true;
    std::thread other{[&] {
      db->execute("DROP TABLE acct");
      db->execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal BIGINT NOT NULL)");
      db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{7}});
      CHECK(balance(*db, 1) == 7);
    }};
    other.join();
  });
  auto t = db->begin();
  CHECK(txn_balance(t, 1) == 7);  // pinned again, on the live catalog and a new snapshot
  db->after_txn_pin_for_testing({});
  CHECK(raced);
  CHECK(t.commit() == CommitOutcome::Committed);
}

TEST_CASE("embedded API: a key a transaction inserted that a concurrent commit took is 23505 at commit unless an earlier statement's row changed",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("CREATE TABLE person (id BIGINT PRIMARY KEY, email VARCHAR(32))");
  db->execute("CREATE UNIQUE INDEX person_email ON person (email)");
  auto cat = db->catalog();
  auto acct_id = cat->table({kPublicSchema, "acct"})->id;
  auto email_id = cat->index({kPublicSchema, "person_email"}).second->id;
  auto duplicate = [](Transaction& t) -> std::optional<ConstraintDetail> {
    try {
      (void)t.commit();
    } catch (const SerializationFailure&) {
      return std::nullopt;
    } catch (const ExecError& e) {
      CHECK_FALSE(e.conflict());
      CHECK(e.code() == BC_E_CONSTRAINT);
      CHECK_FALSE(t.is_open());
      return e.constraint();
    }
    FAIL("the second commit did not fail");
    return std::nullopt;
  };
  SECTION("a primary key: the error names the table") {
    auto a = db->begin();
    auto b = db->begin();
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    b.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{20}});
    CHECK(b.commit() == CommitOutcome::Committed);
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->constraint == BC_C_UNIQUE);
    CHECK(d->object_id == acct_id);
    CHECK(balance(*db, 1) == 20);
  }
  SECTION("a unique index value, under another key: the error names the index") {
    auto a = db->begin();
    auto b = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    b.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    CHECK(b.commit() == CommitOutcome::Committed);
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->constraint == BC_C_UNIQUE);
    CHECK(d->object_id == email_id);
    CHECK(db->table_rows("person").rows.size() == 1);
  }
  SECTION("an autocommit insert raced the same way reports the same") {
    auto b = db->begin();
    b.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{20}});
    CHECK(b.commit() == CommitOutcome::Committed);
    try {
      (void)db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
      FAIL("the duplicate committed");
    } catch (const ExecError& e) {
      REQUIRE(e.constraint());
      CHECK(e.constraint()->constraint == BC_C_UNIQUE);
      CHECK(e.constraint()->object_id == acct_id);
    }
  }
  SECTION("a conflict on a row the transaction updated, not inserted, is 40001") {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    auto a = db->begin();
    a.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{0}});
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{12}});
    CHECK_FALSE(duplicate(a));
    CHECK(balance(*db, 2) == std::nullopt);
  }
  // New-Order's race (#552): PostgreSQL's second transaction stops at the
  // row the first changed, before its INSERT, and never reports 23505.
  auto take = [&](Transaction& t, std::int64_t key, bool for_update) {
    if (for_update) (void)t.execute("SELECT bal FROM acct WHERE id = $1 FOR UPDATE", {std::int64_t{1}});
    t.execute("UPDATE acct SET bal = bal + $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{1}});
    t.execute("INSERT INTO acct VALUES ($1, $2)", {key, std::int64_t{0}});
  };
  SECTION("a row an earlier statement locked or wrote, changed by the commit that took the key: 40001") {
    for (auto for_update : {true, false}) {
      db->execute("DELETE FROM acct WHERE id = $1", {std::int64_t{2}});
      db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
      auto a = db->begin();
      auto b = db->begin();
      take(a, 2, for_update);
      take(b, 2, for_update);
      CHECK(b.commit() == CommitOutcome::Committed);
      CHECK_FALSE(duplicate(a));
      CHECK(balance(*db, 1) == 11);
      db->execute("DELETE FROM acct WHERE id = $1", {std::int64_t{1}});
    }
  }
  SECTION("an earlier locked row a concurrent commit left alone: still 23505") {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    auto a = db->begin();
    (void)a.execute("SELECT bal FROM acct WHERE id = $1 FOR UPDATE", {std::int64_t{1}});
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{0}});
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{5}});
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == acct_id);
  }
  SECTION("an earlier locked row rewritten with the same bytes counts as unchanged: 23505") {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    auto a = db->begin();
    (void)a.execute("SELECT bal FROM acct WHERE id = $1 FOR UPDATE", {std::int64_t{1}});
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{0}});
    auto b = db->begin();
    b.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{10}});
    b.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{5}});
    CHECK(b.commit() == CommitOutcome::Committed);
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == acct_id);
  }
  SECTION("an UPDATE moving a row to a unique value a commit took while changing the row: 40001") {
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("a@b")});
    auto a = db->begin();
    a.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("v@w")});
    auto b = db->begin();
    b.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("c@d")});
    b.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("v@w")});
    CHECK(b.commit() == CommitOutcome::Committed);
    CHECK_FALSE(duplicate(a));
  }
  SECTION("an insert before the changed row: the duplicate comes first, 23505") {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    auto a = db->begin();
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{0}});
    a.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    auto b = db->begin();
    take(b, 2, false);
    CHECK(b.commit() == CommitOutcome::Committed);
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == acct_id);
  }
  // #537: a unique check guards the commit only while the final writes
  // still put the entry it checked.
  SECTION("a unique value a later statement moved away claims and guards nothing: commits") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("z@w")});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    CHECK(a.commit() == CommitOutcome::Committed);
    CHECK(db->table_rows("person").rows.size() == 2);
  }
  SECTION("a unique value a later statement deleted with its row: commits") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("DELETE FROM person WHERE id = $1", {std::int64_t{1}});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    CHECK(a.commit() == CommitOutcome::Committed);
    CHECK(db->table_rows("person").rows.size() == 1);
  }
  SECTION("a unique value moved away and back keeps its guard: 23505") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("z@w")});
    a.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("x@y")});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == email_id);
    CHECK(db->table_rows("person").rows.size() == 1);
  }
  SECTION("an insert whose row a later statement updated but kept the value of keeps its guard: 23505") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("UPDATE person SET email = email WHERE id = $1", {std::int64_t{1}});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == email_id);
  }
  SECTION("a value deleted with its row, the same value inserted under another key: 23505") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("DELETE FROM person WHERE id = $1", {std::int64_t{1}});
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{5}, sql_test::bytes("x@y")});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == email_id);
  }
  SECTION("a value moved away, then taken by another row of the transaction: that row's check guards it") {
    auto a = db->begin();
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("x@y")});
    a.execute("DELETE FROM person WHERE id = $1", {std::int64_t{1}});
    a.execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{3}, sql_test::bytes("x@y")});
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("x@y")});
    auto d = duplicate(a);
    REQUIRE(d);
    CHECK(d->object_id == email_id);
    CHECK(db->table_rows("person").rows.size() == 1);
  }
  SECTION("two updates of one row to one unique value: the conflict on the row, 40001") {
    db->execute("INSERT INTO person VALUES ($1, $2)", {std::int64_t{1}, sql_test::bytes("a@b")});
    auto a = db->begin();
    a.execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("x@y")});
    db->execute("UPDATE person SET email = $2 WHERE id = $1", {std::int64_t{1}, sql_test::bytes("x@y")});
    // The entry that took "x@y" is the row's own: not a duplicate.
    CHECK_FALSE(duplicate(a));
  }
  SECTION("deleting and reinserting a row a concurrent commit updates is 40001") {
    db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
    auto a = db->begin();
    a.execute("DELETE FROM acct WHERE id = $1", {std::int64_t{1}});
    a.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{99}});
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{12}});
    CHECK_FALSE(duplicate(a));
    CHECK(balance(*db, 1) == 12);
  }
}

TEST_CASE("embedded API: CREATE TABLE AS given to a transaction commits with its rows, or not at all",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  CHECK(t.execute("CREATE TABLE copy AS SELECT id FROM acct").affected == 1);
  CHECK(db->catalog()->table({kPublicSchema, "copy"}) == nullptr);
  t.rollback();
  CHECK(db->catalog()->table({kPublicSchema, "copy"}) == nullptr);
  CHECK(balance(*db, 1) == std::nullopt);
  // SELECT … INTO is CREATE TABLE AS too.
  auto u = db->begin();
  u.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  CHECK(u.execute("SELECT id INTO copy FROM acct").affected == 1);
  CHECK(u.commit() == CommitOutcome::Committed);
  CHECK(db->execute("SELECT id FROM copy").rows.size() == 1);
  CHECK(balance(*db, 1) == 10);
}

TEST_CASE("embedded API: a DDL on a table an open transaction wrote makes its commit 40001; one it read does not",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  db->execute("CREATE TABLE other (id BIGINT PRIMARY KEY)");
  auto wrote = db->begin();
  auto read = db->begin();
  wrote.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{20}});
  CHECK(txn_balance(read, 1) == 10);
  read.execute("INSERT INTO other VALUES ($1)", {std::int64_t{1}});
  // The DDL commits at once, with both transactions open.
  db->execute("CREATE INDEX acct_bal ON acct (bal)");
  CHECK_THROWS_AS(wrote.commit(), SerializationFailure);
  CHECK(read.commit() == CommitOutcome::Committed);
  // A reader that took FOR UPDATE rows a DDL then rewrote conflicts:
  // PostgreSQL would make the DDL wait for its row locks; never waiting, the
  // reader gets 40001 instead.
  auto locked = db->begin();
  CHECK(locked.execute("SELECT bal FROM acct WHERE id = $1 FOR UPDATE", {std::int64_t{1}}).rows.size() == 1);
  db->execute("ALTER TABLE acct ADD COLUMN tag BIGINT DEFAULT 5");
  CHECK_THROWS_AS(locked.commit(), SerializationFailure);
  CHECK(balance(*db, 2) == std::nullopt);
  CHECK(db->table_rows("other").rows.size() == 1);
  // The index holds every row: the one the conflicting transaction wrote
  // never reached the table without its entry.
  CHECK(db->execute("SELECT id FROM acct WHERE bal = $1", {std::int64_t{10}}).rows.size() == 1);
}

TEST_CASE("embedded API: SELECT … FOR UPDATE makes the commit 40001 if a row it returned changed", "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("CREATE INDEX acct_bal ON acct (bal)");
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{20}});
  constexpr auto kLock = "SELECT bal FROM acct WHERE id = $1 FOR UPDATE";
  // Write skew: each reads a row the other writes. Without FOR UPDATE both commit.
  SECTION("without FOR UPDATE, a read row changed by another commit is not a conflict") {
    auto t = db->begin();
    CHECK(txn_balance(t, 1) == 10);
    t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{2}, std::int64_t{21}});
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    CHECK(t.commit() == CommitOutcome::Committed);
    CHECK(balance(*db, 2) == 21);
  }
  SECTION("with FOR UPDATE on the primary key, it is") {
    auto t = db->begin();
    CHECK(t.execute(kLock, {std::int64_t{1}}).rows.size() == 1);
    t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{2}, std::int64_t{21}});
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    CHECK_THROWS_AS(t.commit(), SerializationFailure);
    CHECK(balance(*db, 2) == 20);
  }
  SECTION("with FOR UPDATE over an index range, a deleted row is a change too") {
    auto t = db->begin();
    CHECK(t.execute("SELECT id FROM acct WHERE bal >= $1 FOR UPDATE", {std::int64_t{15}}).rows.size() == 1);
    t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    db->execute("DELETE FROM acct WHERE id = $1", {std::int64_t{2}});
    CHECK_THROWS_AS(t.commit(), SerializationFailure);
    CHECK(balance(*db, 1) == 10);
  }
  SECTION("a transaction that only read FOR UPDATE still conflicts on a row it returned") {
    // In PostgreSQL the other writer would wait for this one; never waiting,
    // the writer commits and this transaction gets the conflict.
    auto t = db->begin();
    CHECK(t.execute(kLock, {std::int64_t{1}}).rows.size() == 1);
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
    CHECK_THROWS_AS(t.commit(), SerializationFailure);
    // A transaction that read the row unchanged commits, writing nothing.
    auto u = db->begin();
    CHECK(u.execute(kLock, {std::int64_t{1}}).rows.size() == 1);
    CHECK(u.commit() == CommitOutcome::Committed);
    CHECK(balance(*db, 1) == 11);
  }
  SECTION("on a follower: an autocommit FOR UPDATE reads, a transaction that used one fails at commit") {
    db->engine_for_testing().set_mode(bytecask::Mode::Follower);
    // Autocommit: the statement's commit writes nothing and is not asked of
    // the engine.
    auto r = db->execute(kLock, {std::int64_t{2}});
    REQUIRE(r.rows.size() == 1);
    CHECK(std::get<std::int64_t>(r.rows[0][0]) == 20);
    // A read-only transaction without FOR UPDATE commits.
    auto plain = db->begin();
    CHECK(txn_balance(plain, 1) == 10);
    CHECK(plain.commit() == CommitOutcome::Committed);
    // With it, its guards need the engine's check, which a follower refuses,
    // as it refuses a write: nothing is written.
    auto t = db->begin();
    CHECK(t.execute(kLock, {std::int64_t{1}}).rows.size() == 1);
    try {
      (void)t.commit();
      FAIL("a follower committed a guarded transaction");
    } catch (const ExecError& e) {
      CHECK_FALSE(e.conflict());
      CHECK(e.code() == BC_E_DEGRADED);
    }
    db->engine_for_testing().set_mode(bytecask::Mode::Leader);
  }
  SECTION("a row FOR UPDATE returned that no one changed commits, and the guard blocks no writer") {
    auto t = db->begin();
    CHECK(t.execute(kLock, {std::int64_t{1}}).rows.size() == 1);
    db->execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{2}, std::int64_t{22}});
    t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{12}});
    CHECK(t.commit() == CommitOutcome::Committed);
    CHECK(balance(*db, 1) == 12);
    CHECK(balance(*db, 2) == 22);
  }
  SECTION("an autocommit SELECT … FOR UPDATE returns its rows") {
    auto r = db->execute(kLock, {std::int64_t{2}});
    REQUIRE(r.rows.size() == 1);
    CHECK(std::get<std::int64_t>(r.rows[0][0]) == 20);
  }
}

namespace {

auto text_of(const Value& v) -> std::string {
  const auto& b = std::get<std::vector<std::byte>>(v);
  return {reinterpret_cast<const char*>(b.data()), b.size()};  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
}

}  // namespace

TEST_CASE("text: numeric_in reads a number as PostgreSQL's numeric_in, numeric_out writes it back", "[sql][api][numeric]") {
  // The scale is kept, as numeric_out keeps it; an exponent moves it.
  CHECK(numeric_in("1.50") == "1.50");
  CHECK(numeric_in(" 1e2 ") == "100");
  CHECK(numeric_in("1.50e1") == "15.0");
  CHECK(numeric_in("0.0001e4") == "1");
  CHECK(numeric_in("+.5e-3") == "0.0005");
  CHECK(numeric_in("00012.3400") == "12.3400");
  CHECK(numeric_in("5.") == "5");
  CHECK(numeric_in("-0") == "0");
  CHECK(numeric_in("-0.00") == "0.00");
  CHECK(numeric_in("1_000.000_5") == "1000.0005");
  CHECK(numeric_in("1e1_0") == "10000000000");
  CHECK(numeric_in("123456789012345678901234567890.123") == "123456789012345678901234567890.123");
  // Integers in hex, octal and binary, of any size, as PostgreSQL 16 reads them.
  CHECK(numeric_in("0x1F") == "31");
  CHECK(numeric_in("-0X_1f") == "-31");
  CHECK(numeric_in("0o17") == "15");
  CHECK(numeric_in("0b101") == "5");
  CHECK(numeric_in("-0x0") == "0");
  CHECK(numeric_in("0x8000000000000000000000") == "154742504910672534362390528");
  // NaN takes no sign; the infinities do.
  CHECK(numeric_in("nan ") == "NaN");
  CHECK(numeric_in("  -Infinity") == "-Infinity");
  CHECK(numeric_in("+inf") == "Infinity");
  // numeric's format: 131072 digits before the point, 16383 after.
  CHECK(numeric_in("1e131071").size() == 131072);
  CHECK(numeric_in("1e-16383").size() == 16385);
  auto refused = [](std::string_view text) -> std::string {
    try {
      (void)numeric_in(text);
    } catch (const TextError& e) {
      return std::string{e.sqlstate()} + " " + e.what();
    }
    return "accepted";
  };
  for (auto bad : {"", "   ", "abc", ".", "1e", "1_", "_1", "1__0", "1._5", "1_.5", "1e+_5", "+NaN", "infinityx", "0x", "0x1F_",
                   "0x1.5", "00x1", "5 5"}) {
    CHECK(refused(bad) == "22P02 invalid input syntax for type numeric: \"" + std::string{bad} + "\"");
  }
  for (auto past : {"1e131072", "1e-16384", "0.0e-16383", "1.5e-16383", "0e1073741824", "1e-1073741822"}) {
    CHECK(refused(past) == "22003 value overflows numeric format");
  }
}

TEST_CASE("embedded API: a NUMERIC column stores its value as numeric_out writes it", "[sql][api][numeric]") {
  sql_test::TempDir dir{"api_numeric"};
  auto db = open_db(dir);
  db->execute("CREATE TABLE n (k BIGINT PRIMARY KEY, v NUMERIC, w DECIMAL DEFAULT 1.50, x DEC)");
  // A literal of any digits, a string, a parameter's text: each spelling
  // stored as numeric_out writes it, the scale kept.
  db->execute("INSERT INTO n VALUES (1, 123456789012345678901234567890.10, '  2e3 ', -0.00)");
  db->execute("INSERT INTO n (k, v) VALUES ($1, $2)", {std::int64_t{2}, sql_test::bytes("0x1F")});
  db->execute("INSERT INTO n (k, v, x) SELECT 3, v, w FROM n WHERE k = 1");
  db->execute("UPDATE n SET x = $1 WHERE k = 2", {sql_test::bytes("NaN")});
  db->execute("ALTER TABLE n ADD COLUMN y NUMERIC NOT NULL DEFAULT 1e1");
  auto r = db->execute("SELECT k, v, w, x, y FROM n WHERE k >= $1 ORDER BY k", {std::int64_t{1}});
  REQUIRE(r.rows.size() == 3);
  CHECK(r.types[1].kind == SqlKind::Numeric);
  CHECK(text_of(r.rows[0][1]) == "123456789012345678901234567890.10");
  CHECK(text_of(r.rows[0][2]) == "2000");
  CHECK(text_of(r.rows[0][3]) == "0.00");
  CHECK(text_of(r.rows[1][1]) == "31");
  CHECK(text_of(r.rows[1][2]) == "1.50");  // its DEFAULT
  CHECK(text_of(r.rows[1][3]) == "NaN");
  CHECK(text_of(r.rows[2][1]) == "123456789012345678901234567890.10");
  CHECK(text_of(r.rows[2][3]) == "2000");
  CHECK(text_of(r.rows[2][4]) == "10");  // ADD COLUMN's DEFAULT
  auto ret = db->execute("UPDATE n SET v = $1 WHERE k = 2 RETURNING v", {sql_test::bytes(" -1.250 ")});
  REQUIRE(ret.rows.size() == 1);
  CHECK(text_of(ret.rows[0][0]) == "-1.250");
  // A view's column, IS NULL and COUNT carry it.
  db->execute("CREATE VIEW nv AS SELECT k, v FROM n");
  CHECK(text_of(db->execute("SELECT v FROM nv WHERE k = 2").rows.at(0).at(0)) == "-1.250");
  CHECK(std::get<std::int64_t>(db->execute("SELECT count(v) FROM n WHERE v IS NOT NULL").rows.at(0).at(0)) == 3);

  auto state = [&](std::string_view sql, std::vector<Value> params = {}) -> std::string {
    try {
      (void)db->execute(sql, std::move(params));
    } catch (const std::exception& e) {
      return std::string{sqlstate(e)};
    }
    return "00000";
  };
  // Text that is no number, or past numeric's format: numeric_in's errors.
  CHECK(state("INSERT INTO n (k, v) VALUES (4, 'abc')") == "22P02");
  CHECK(state("INSERT INTO n (k, v) VALUES ($1, $2)", {std::int64_t{4}, sql_test::bytes("1.5.")}) == "22P02");
  CHECK(state("INSERT INTO n (k, v) VALUES ($1, $2)", {std::int64_t{4}, sql_test::bytes("1e200000")}) == "22003");
  CHECK(state("INSERT INTO n (k, v) VALUES (4, TRUE)") == "42804");
  CHECK(state("CREATE TABLE m (k BIGINT PRIMARY KEY, v NUMERIC DEFAULT 'x')") == "22P02");
  CHECK(state("CREATE TABLE m (k BIGINT PRIMARY KEY, v NUMERIC DEFAULT TRUE)") == "42804");
  CHECK(state("ALTER TABLE n ADD COLUMN z NUMERIC DEFAULT FALSE") == "42804");
  // Bytes that are not UTF-8: 22021, as a TEXT column, before numeric_in.
  CHECK(state("INSERT INTO n (k, v) VALUES ($1, $2)", {std::int64_t{4}, sql_test::bytes("\xff" "1")}) == "22021");
  // Compared with a value of no number type: no such operator (42883); a
  // string literal that is no number: 22P02. Both before the 0A000.
  CHECK(state("SELECT k FROM n WHERE v = TRUE") == "42883");
  CHECK(state("SELECT k FROM n WHERE v = DATE '2020-01-01'") == "42883");
  CHECK(state("SELECT k FROM n WHERE v = 'x'") == "22P02");
  CHECK(state("SELECT k FROM n WHERE v = '1.5'") == "0A000");
  // Not a key, not compared, ordered, grouped, computed, aggregated or cast yet.
  CHECK(state("CREATE TABLE m (v NUMERIC PRIMARY KEY)") == "0A000");
  CHECK(state("CREATE TABLE m (k BIGINT PRIMARY KEY, v NUMERIC UNIQUE)") == "0A000");
  CHECK(state("CREATE INDEX n_v ON n (v)") == "0A000");
  CHECK(state("CREATE TABLE m (k BIGINT PRIMARY KEY, v NUMERIC REFERENCES n (k))") == "0A000");
  CHECK(state("SELECT k FROM n WHERE v = 1.5") == "0A000");
  CHECK(state("SELECT k FROM n WHERE v = $1", {sql_test::bytes("1.5")}) == "0A000");
  CHECK(state("SELECT k FROM n WHERE v = x") == "0A000");
  CHECK(state("SELECT v FROM n ORDER BY v") == "0A000");
  CHECK(state("SELECT DISTINCT v FROM n") == "0A000");
  CHECK(state("SELECT v FROM n GROUP BY v") == "0A000");
  CHECK(state("SELECT v + 1 FROM n") == "0A000");
  CHECK(state("SELECT sum(v) FROM n") == "0A000");
  // To text it is its numeric_out text; to any other type, not yet.
  CHECK(text_of(db->execute("SELECT v::text FROM n WHERE k = $1", {std::int64_t{1}}).rows.at(0).at(0)) ==
        "123456789012345678901234567890.10");
  CHECK(state("SELECT v::integer FROM n") == "0A000");
  CHECK(state("SELECT x::text::numeric FROM n") == "0A000");
  CHECK(state("SELECT v FROM n UNION SELECT x FROM n") == "0A000");
  CHECK(state("SELECT CAST('1.5' AS NUMERIC)") == "0A000");
  CHECK(state("SELECT $1::numeric", {sql_test::bytes("1.5")}) == "0A000");
  CHECK(state("UPDATE n SET v = k") == "0A000");

  // The catalog keeps the type, and the rows their text, across a reopen.
  db->close();
  auto again = Database::open(dir.path());
  auto kept = again->execute("SELECT v, w FROM n WHERE k = 1");
  REQUIRE(kept.rows.size() == 1);
  CHECK(kept.types[0].kind == SqlKind::Numeric);
  CHECK(text_of(kept.rows[0][0]) == "123456789012345678901234567890.10");
  CHECK(text_of(kept.rows[0][1]) == "2000");
}

TEST_CASE("embedded API: AVG is PostgreSQL's numeric quotient, at the scale its division takes", "[sql][api][group]") {
  // numeric_div's scale: 16 significant digits at least, more for a quotient
  // under 1, the argument's scale at least; rounded half away from zero.
  // Each as PostgreSQL 16 prints it.
  CHECK(average_text(3, 2, 0) == "1.5000000000000000");
  CHECK(average_text(4, 3, 0) == "1.3333333333333333");
  CHECK(average_text(5, 3, 0) == "1.6666666666666667");
  CHECK(average_text(1, 2, 0) == "0.50000000000000000000");
  CHECK(average_text(0, 2, 0) == "0.00000000000000000000");
  CHECK(average_text(-3, 2, 0) == "-1.5000000000000000");
  CHECK(average_text(-1, 3, 0) == "-0.33333333333333333333");
  CHECK(average_text(200000, 2, 0) == "100000.000000000000");
  CHECK(average_text(125, 1, 2) == "1.25000000000000000000");
  CHECK(average_text(-310, 4, 2) == "-0.77500000000000000000");
  CHECK(average_text(INT64_MIN, 1, 0) == "-9223372036854775808");
  CHECK(average_text(INT64_MAX, 3, 0) == "3074457345618258602");

  sql_test::TempDir dir{"api_group"};
  auto db = open_db(dir);
  db->execute("CREATE TABLE g (k BIGINT PRIMARY KEY, a BIGINT, d NUMERIC(6,2))");
  for (std::int64_t k = 1; k <= 7; ++k) {
    db->execute("INSERT INTO g VALUES ($1, $2, $3)", {k, k % 3 == 0 ? Value{} : Value{k % 2}, Value{k * 125}});
  }
  auto r = db->execute("SELECT a, count(*), avg(k), avg(d) FROM g WHERE k >= $1 GROUP BY a ORDER BY a NULLS FIRST",
                       {std::int64_t{1}});
  REQUIRE(r.rows.size() == 3);
  CHECK(std::holds_alternative<std::monostate>(r.rows[0][0]));  // k = 3, 6
  CHECK(text_of(r.rows[0][2]) == "4.5000000000000000");
  CHECK(text_of(r.rows[0][3]) == "5.6250000000000000");
  CHECK(std::get<std::int64_t>(r.rows[1][0]) == 0);  // k = 2, 4
  CHECK(text_of(r.rows[1][2]) == "3.0000000000000000");
  CHECK(std::get<std::int64_t>(r.rows[2][1]) == 3);  // k = 1, 5, 7
  // AVG is a NUMERIC, its value its text; a DECIMAL's value, a SUM's
  // among them, is always its scaled integer.
  CHECK(r.types[2].kind == SqlKind::Numeric);
  CHECK(r.types[3].kind == SqlKind::Numeric);
  auto sums = db->execute("SELECT sum(d), avg(d) FROM g WHERE k >= $1", {std::int64_t{1}});
  REQUIRE(sums.rows.size() == 1);
  CHECK(sums.types[0].kind == SqlKind::Decimal);
  CHECK(std::get<std::int64_t>(sums.rows[0][0]) == 3500);
  CHECK(sums.types[1].kind == SqlKind::Numeric);
  CHECK(text_of(sums.rows[0][1]) == "5.0000000000000000");
  // A NUMERIC between other columns is one value of the row; the columns
  // after it are where they belong.
  auto mixed = db->execute("SELECT avg(k), count(*), avg(d), a FROM g WHERE k >= $1 GROUP BY a ORDER BY a NULLS FIRST",
                           {std::int64_t{1}});
  REQUIRE(mixed.rows.size() == 3);
  REQUIRE(mixed.rows[1].size() == 4);
  CHECK(text_of(mixed.rows[1][0]) == "3.0000000000000000");
  CHECK(std::get<std::int64_t>(mixed.rows[1][1]) == 2);
  CHECK(text_of(mixed.rows[1][2]) == "3.7500000000000000");
  CHECK(std::get<std::int64_t>(mixed.rows[1][3]) == 0);
  // No rows: no groups; without GROUP BY, one row, COUNT 0 and AVG NULL.
  CHECK(db->execute("SELECT a, avg(k) FROM g WHERE k > $1 GROUP BY a", {std::int64_t{7}}).rows.empty());
  auto none = db->execute("SELECT count(*), avg(k) FROM g WHERE k > $1", {std::int64_t{7}});
  REQUIRE(none.rows.size() == 1);
  CHECK(std::get<std::int64_t>(none.rows[0][0]) == 0);
  CHECK(std::holds_alternative<std::monostate>(none.rows[0][1]));
  // A NULL WHERE parameter matches no row, so the one row still comes, if
  // its HAVING holds of it.
  CHECK(db->execute("SELECT count(*) FROM g WHERE k > $1 HAVING count(*) < $2", {Value{}, std::int64_t{1}}).rows.size() == 1);
  CHECK(db->execute("SELECT count(*) FROM g WHERE k > $1 HAVING count(*) > $2", {Value{}, std::int64_t{1}}).rows.empty());
}

TEST_CASE("embedded API: a structure of groups compiled while its table was small streams by the count as it runs",
          "[sql][api][group][memory]") {
  sql_test::TempDir dir{"api_group_budget"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE g (k BIGINT PRIMARY KEY, a BIGINT, v BIGINT)");
  db->execute("CREATE INDEX g_a ON g (a)");
  for (std::int64_t k = 1; k <= 10; ++k) db->execute("INSERT INTO g VALUES ($1, $2, $3)", {k, k, k});
  // Compiled at 10 rows: the structure, below a count of k's range at which
  // its groups would pass 64 KiB; from it, g_a's order, streamed.
  const auto& by_a = db->prepare("SELECT a, count(*) FROM g WHERE k >= $1 GROUP BY a HAVING count(*) > $2");
  CHECK(by_a.plan_source().find("bc_count_range") != std::string::npos);
  CHECK(db->execute(by_a, {std::int64_t{1}, std::int64_t{0}}).rows.size() == 10);
  for (std::int64_t k = 11; k <= 2000; ++k) db->execute("INSERT INTO g VALUES ($1, $2, $3)", {k, k, k});
  // 2,000 groups would hold more than 64 KiB: the count takes the stream.
  CHECK(db->execute(by_a, {std::int64_t{1}, std::int64_t{1}}).rows.empty());
  // Grouped by v, which no index orders, the structure runs, and past the
  // budget is 54000.
  try {
    (void)db->execute("SELECT v, count(*) FROM g WHERE k >= $1 GROUP BY v HAVING count(*) > $2",
                      {std::int64_t{1}, std::int64_t{1}});
    FAIL("ran past the budget");
  } catch (const std::exception& e) {
    CHECK(sqlstate(e) == "54000");
  }
}

TEST_CASE("embedded API: a count of groups that hold values beside their slots streams before they pass the budget",
          "[sql][api][group][memory][array]") {
  sql_test::TempDir dir{"api_group_held_budget"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE g (k BIGINT PRIMARY KEY, a BIGINT, s TEXT)");
  db->execute("CREATE INDEX g_a ON g (a)");
  for (std::int64_t k = 1; k <= 10; ++k) db->execute("INSERT INTO g VALUES ($1, $1, '')", {k});
  std::vector<std::string> grouped;
  for (const std::string having : {"array_agg(s) = '{x}'", "max(s) = 'x'", "max(s) = 'x' AND array_agg(s) = '{x}'"}) {
    grouped.push_back("SELECT a FROM g WHERE k <= $1 GROUP BY a HAVING " + having);
    CHECK(db->prepare(grouped.back()).plan_source().find("bc_count_range") != std::string::npos);
  }
  for (std::int64_t k = 11; k <= 400; ++k) db->execute("INSERT INTO g VALUES ($1, $1, '')", {k});
  // An empty text is the least a group holds. The structure's groups fit up
  // to 140 or 200 rows, and to 220 or 270 for a count that leaves out what is
  // held beside the slots.
  for (std::int64_t k = 210; k <= 400; ++k) {
    for (const auto& sql : grouped) CHECK(db->execute(sql, {k}).rows.empty());
  }
}

TEST_CASE("embedded API: a GROUP BY or DISTINCT of an expression of many groups is 54000 past the budget (#904 G1)",
          "[sql][api][group][memory]") {
  sql_test::TempDir dir{"api_group_expr_budget"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE g (k BIGINT PRIMARY KEY, a BIGINT, s TEXT)");
  db->execute("CREATE INDEX g_a ON g (a)");
  for (std::int64_t k = 1; k <= 2000; ++k) db->execute("INSERT INTO g VALUES ($1, $1, $2)", {k, sql_test::bytes("S" + std::to_string(k))});
  // No index orders an expression key, g_a's included: each runs in the
  // structure, whose 2,000 groups pass 64 KiB. Its HAVING keeps no group,
  // so the groups alone take it past.
  auto past = [&](const std::string& sql) {
    try {
      (void)db->execute(sql, {std::int64_t{1}, std::int64_t{1}});
    } catch (const std::exception& e) {
      return std::string{sqlstate(e)};
    }
    return std::string{"ran"};
  };
  CHECK(past("SELECT lower(s), count(*) FROM g WHERE k >= $1 GROUP BY lower(s) HAVING count(*) > $2") == "54000");
  CHECK(past("SELECT a + 0, count(*) FROM g WHERE k >= $1 GROUP BY 1 HAVING count(*) > $2") == "54000");
  CHECK(past("SELECT DISTINCT lower(s) FROM g WHERE k >= $1 AND a >= $2") == "54000");
  // Over few groups the same statements run in the budget.
  CHECK(db->execute("SELECT lower(s), count(*) FROM g WHERE k >= $1 AND k < 20 GROUP BY lower(s) HAVING count(*) > $2",
                    {std::int64_t{1}, std::int64_t{0}}).rows.size() == 19);
  CHECK(db->execute("SELECT DISTINCT a % 3 FROM g WHERE k >= $1 AND a >= $2", {std::int64_t{1}, std::int64_t{1}}).rows.size() == 3);
}

TEST_CASE("embedded API: a streamed COUNT(DISTINCT) holds only its group's values; a structure's count takes their bytes",
          "[sql][api][group][memory]") {
  sql_test::TempDir dir{"api_group_distinct"};
  auto db = Database::open(dir.path(), {.statement_memory_bytes = 64u << 10});
  db->execute("CREATE TABLE g (k BIGINT PRIMARY KEY, a BIGINT, v BIGINT)");
  db->execute("CREATE INDEX g_a ON g (a)");
  auto insert = [&](std::int64_t from, std::int64_t to) {
    for (auto k = from; k <= to; ++k) db->execute("INSERT INTO g VALUES ($1, $1, $1)", {k});
  };
  insert(1, 10);
  // Compiled at 10 rows: the structure below a count of k's range of 137,
  // each row at least a group and a value of 476 bytes; from it g_a's order,
  // streamed. The fixed amounts alone would count against 232.
  // HAVING keeps the groups of more than $2 values: none at 1, so no result
  // row is held.
  const std::string sql = "SELECT a, count(DISTINCT v) FROM g WHERE k >= $1 GROUP BY a HAVING count(DISTINCT v) > $2";
  const auto& st = db->prepare(sql);
  REQUIRE(st.plan_source().find(", lo0, hi0, 137);") != std::string::npos);
  CHECK(db->execute(st, {std::int64_t{1}, std::int64_t{0}}).rows.size() == 10);
  // 200 rows, each its own group and value, hold about 100 KB in the
  // structure: the count takes the stream.
  insert(11, 200);
  CHECK(db->execute(st, {std::int64_t{1}, std::int64_t{0}}).rows.size() == 200);
  // 2,000: the stream clears its values as each group ends, so it holds
  // one group's, where every group's pairs would pass 64 KiB.
  insert(201, 2000);
  CHECK(db->execute(st, {std::int64_t{1}, std::int64_t{1}}).rows.empty());
  // The structure's branch, forced: 54000.
  try {
    (void)db->alternatives_for_testing(sql, {std::int64_t{1}, std::int64_t{1}});
    FAIL("every plan ran");
  } catch (const ExecError& e) {
    CHECK(e.code() == BC_E_LIMIT);
  }
}

TEST_CASE("embedded API: an allocation failure in a grouped plan is BC_E_MEMORY or its rows", "[sql][api][alloc][group]") {
  if (!bytecask::testing::kAllocFaultsAvailable) SKIP("no allocation faults in this build");
  sql_test::TempDir dir{"api_group_faults"};
  auto db = open_owners(dir);
  // In a structure: a nullable key, a key read from a held row, with
  // COUNT(DISTINCT), HAVING, a sort of the groups and a LIMIT, over a hash
  // join; and streamed.
  sweep_plan_allocations(*db, "SELECT acct, count(*), sum(id), avg(id), max(id) FROM owner WHERE id > $1 GROUP BY acct",
                         "bc_agg_open");
  sweep_plan_allocations(*db,
                         "SELECT name, count(DISTINCT acct) FROM owner WHERE id >= $1 GROUP BY name HAVING count(*) > $1 "
                         "ORDER BY name LIMIT 2",
                         "bc_hash_open");
  sweep_plan_allocations(*db,
                         "SELECT acct.bal, count(*) FROM owner, acct WHERE owner.id > $1 AND acct.bal = owner.acct "
                         "GROUP BY acct.bal",
                         "bc_agg_open");
  sweep_plan_allocations(*db, "SELECT id, max(bal), count(DISTINCT bal) FROM acct WHERE id >= $1 GROUP BY id", "bool st0");
}

TEST_CASE("embedded API: a statement that would take what every statement and transaction holds past max_memory_bytes "
          "is 53200 and aborts its transaction; what each holds is returned when it ends",
          "[sql][api][txn][memory]") {
  sql_test::TempDir dir{"api_cap"};
  {
    auto db = Database::open(dir.path());
    seed_wide(*db, 40'000);
    // No cap by default: a transaction holding about 9.6 MB runs.
    auto t = db->begin();
    (void)t.execute("UPDATE wide SET n = n + 1 WHERE id < $1", {std::int64_t{10'000}});
    t.rollback();
  }
  // Measured on this table: a SELECT holds about 108 bytes a row, an UPDATE
  // about 962 while it runs, and its transaction about 709 after. Every
  // case below is at least 0.5 MB from the cap.
  constexpr std::uint64_t kCap = 6u << 20;
  auto db = Database::open(dir.path(), {.max_memory_bytes = kCap});
  auto failure = [](auto&& run) -> std::pair<std::string, std::string> {
    try {
      run();
    } catch (const ExecError& e) {
      return {std::string{sqlstate(e)}, e.what()};
    }
    return {"00000", ""};
  };
  constexpr auto kSelect = "SELECT id, n, pad FROM wide WHERE id < $1";
  auto select = [&](std::int64_t rows) { (void)db->execute(kSelect, {rows}); };
  auto n_of = [&](std::int64_t id) {
    return std::get<std::int64_t>(db->execute("SELECT n FROM wide WHERE id = $1", {id}).rows.at(0).at(0));
  };

  // Alone, 40,000 rows (4.3 MB) fit, again and again: each statement
  // returns what it held when it ends.
  for (int run = 0; run < 20; ++run) CHECK(failure([&] { select(40'000); }).first == "00000");

  // A transaction past the cap on its own fails on the statement that
  // passes it, is aborted, and commits nothing.
  {
    auto t = db->begin();
    const auto [state, message] = failure([&] { (void)t.execute("UPDATE wide SET n = n + 1 WHERE id < $1", {std::int64_t{10'000}}); });
    CHECK(state == "53200");
    CHECK(message ==
          "out of memory: the statements and transactions in progress would hold more than the memory cap of 6291456 bytes");
    CHECK(t.is_aborted());
    CHECK(t.commit() == CommitOutcome::RolledBack);
    CHECK(n_of(0) == 0);
  }

  // The cap is shared: an open transaction's writes (about 3.5 MB) leave
  // room for a 20,000-row SELECT but not a 40,000-row one, which fails
  // without touching the transaction.
  auto t = db->begin();
  (void)t.execute("UPDATE wide SET n = n + 1 WHERE id < $1", {std::int64_t{5'000}});
  CHECK(failure([&] { select(20'000); }).first == "00000");
  CHECK(failure([&] { select(40'000); }).first == "53200");
  CHECK_FALSE(t.is_aborted());
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(n_of(0) == 1);
  CHECK(n_of(5'000) == 5'000);
  // Committed, the transaction returned what it held.
  CHECK(failure([&] { select(40'000); }).first == "00000");

  // So does a rolled-back one.
  auto r = db->begin();
  (void)r.execute("UPDATE wide SET n = n + 1 WHERE id < $1", {std::int64_t{5'000}});
  CHECK(failure([&] { select(40'000); }).first == "53200");
  r.rollback();
  CHECK(failure([&] { select(40'000); }).first == "00000");
}

TEST_CASE("embedded API: a cursor's copy of its transaction's writes counts against max_memory_bytes, and a hold "
          "cursor's after the commit, until it closes",
          "[sql][api][txn][memory][cursor]") {
  sql_test::TempDir dir{"api_cap_cursor"};
  {
    auto db = Database::open(dir.path());
    seed_wide(*db, 40'000);
  }
  // 3,500 rows updated in statements of 100, so that no statement holds
  // much beside what the transaction has taken in.
  auto update = [](Transaction& t) {
    for (std::int64_t lo = 0; lo < 3'500; lo += 100) {
      (void)t.execute("UPDATE wide SET n = n + 1 WHERE id >= $1 AND id < $2", {lo, lo + 100});
    }
  };
  constexpr auto kScan = "SELECT id FROM wide WHERE id < $1";
  std::uint64_t writes = 0;  // what the transaction reserves for its writes
  std::uint64_t copy = 0;    // what a cursor's pin reserves for its copy
  {
    // A cap far above it all, to read what each holds.
    auto db = Database::open(dir.path(), {.max_memory_bytes = 1ull << 30});
    const auto& scan = db->prepare(kScan);
    auto t = db->begin();
    update(t);
    writes = db->memory_used_for_testing();
    REQUIRE(writes > 0);
    auto c = t.open_cursor(scan, {std::int64_t{10}}, Holdability::Hold);
    copy = db->memory_used_for_testing() - writes;  // reserved at the DECLARE, with no statement after it
    REQUIRE(copy > 0);
    CHECK(t.commit() == CommitOutcome::Committed);
    // The transaction returned its writes; the hold cursor kept its copy.
    CHECK(db->memory_used_for_testing() == copy);
    CHECK(c.fetch(100).rows.size() == 10);  // a fetch returns what it reserved
    CHECK(db->memory_used_for_testing() == copy);
    c.close();
    CHECK(db->memory_used_for_testing() == 0);

    // A plain cursor's copy goes with its transaction.
    auto u = db->begin();
    update(u);
    auto p = u.open_cursor(scan, {std::int64_t{10}});
    CHECK(db->memory_used_for_testing() > writes);
    u.rollback();
    CHECK(db->memory_used_for_testing() == 0);
    db->close();
  }
  INFO("writes " << writes << " bytes, the cursor's copy " << copy << " bytes");
  // A cap one byte short of both: the writes fit, the DECLARE does not, and
  // the transaction aborts.
  auto db = Database::open(dir.path(), {.max_memory_bytes = writes + copy - 1});
  const auto& scan = db->prepare(kScan);
  auto t = db->begin();
  update(t);
  auto state = [](auto&& run) -> std::string {
    try {
      run();
    } catch (const ExecError& e) {
      return std::string{sqlstate(e)};
    }
    return "00000";
  };
  CHECK(state([&] { (void)t.open_cursor(scan, {std::int64_t{10}}, Holdability::Hold); }) == "53200");
  CHECK(t.is_aborted());
  CHECK(t.commit() == CommitOutcome::RolledBack);
  CHECK(db->memory_used_for_testing() == 0);
}

TEST_CASE("embedded API: ON CONFLICT DO NOTHING in a transaction skips its own rows, and a key a concurrent commit "
          "took is 40001",
          "[sql][api][txn]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  constexpr auto kInsert = "INSERT INTO acct VALUES ($1, $2) ON CONFLICT (id) DO NOTHING";
  auto a = db->begin();
  CHECK(a.execute(kInsert, {std::int64_t{1}, std::int64_t{10}}).affected == 1);
  CHECK(a.execute(kInsert, {std::int64_t{1}, std::int64_t{11}}).affected == 0);  // the transaction's own row
  (void)a.execute("DELETE FROM acct WHERE id = $1", {std::int64_t{1}});
  CHECK(a.execute(kInsert, {std::int64_t{1}, std::int64_t{12}}).affected == 1);  // free again in its view
  CHECK(a.execute(kInsert, {std::int64_t{2}, std::int64_t{20}}).affected == 1);
  // A concurrent commit takes key 2: the arbiter took no claim, so the
  // commit is a conflict, not 23505.
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{99}});
  try {
    (void)a.commit();
    FAIL("the commit did not conflict");
  } catch (const SerializationFailure& e) {
    CHECK(e.conflict());
  }
  CHECK(balance(*db, 1) == std::nullopt);
  CHECK(balance(*db, 2) == 99);
  // An autocommit statement raced the same way retries and skips: here the
  // row is already there, and the statement skips it.
  CHECK(db->execute(kInsert, {std::int64_t{2}, std::int64_t{0}}).affected == 0);
  CHECK(balance(*db, 2) == 99);
}

TEST_CASE("embedded API: ON CONFLICT DO NOTHING arbitrates every unique index over its target's columns",
          "[sql][api][txn]") {
  // (a, b) and (b, a) are both arbiters of ON CONFLICT (a, b), as in
  // PostgreSQL: a concurrent commit of the key is 40001, never 23505.
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  db->execute("CREATE TABLE pair (id BIGINT PRIMARY KEY, a BIGINT, b BIGINT)");
  db->execute("CREATE UNIQUE INDEX pair_ab ON pair (a, b)");
  db->execute("CREATE UNIQUE INDEX pair_ba ON pair (b, a)");
  auto t = db->begin();
  (void)t.execute("SELECT count(*) FROM pair");
  db->execute("INSERT INTO pair VALUES (7, 7, 7)");
  CHECK(t.execute("INSERT INTO pair VALUES (8, 7, 7) ON CONFLICT (a, b) DO NOTHING").affected == 1);
  try {
    (void)t.commit();
    FAIL("the commit did not conflict");
  } catch (const SerializationFailure& e) {
    CHECK(e.conflict());
  }
  CHECK(db->execute("INSERT INTO pair VALUES (8, 7, 7) ON CONFLICT (b, a) DO NOTHING").affected == 0);
  CHECK(db->execute("SELECT id FROM pair").rows.size() == 1);
}

TEST_CASE("embedded API: rollback_to undoes the statements since a savepoint, which stays; release keeps them",
          "[sql][api][txn][savepoint]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  t.savepoint("a");
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{20}});
  t.savepoint("b");
  t.execute("UPDATE acct SET bal = $2 WHERE id = $1", {std::int64_t{1}, std::int64_t{11}});
  CHECK(txn_balance(t, 1) == 11);
  t.rollback_to("b");
  CHECK(txn_balance(t, 1) == 10);
  CHECK(txn_balance(t, 2) == 20);
  t.rollback_to("a");  // past b, which goes
  CHECK(txn_balance(t, 2) == std::nullopt);
  CHECK_THROWS_AS(t.release("b"), ast::SqlError);  // 3B001, and it aborts as any failed statement
  CHECK(t.is_aborted());
  t.rollback_to("a");  // a stayed: the abort is undone
  CHECK_FALSE(t.is_aborted());
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{3}, std::int64_t{30}});
  t.savepoint("a");  // a name taken again hides the older
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{4}, std::int64_t{40}});
  t.release("a");    // the newer: the write since stays
  t.rollback_to("a");  // the older
  CHECK(txn_balance(t, 3) == std::nullopt);
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{5}, std::int64_t{50}});
  t.release("a");
  CHECK_THROWS_AS(t.rollback_to("a"), ast::SqlError);
  CHECK(t.commit() == CommitOutcome::RolledBack);  // the failed rollback_to aborted it
  CHECK(balance(*db, 1) == std::nullopt);
  auto u = db->begin();
  u.savepoint("s");
  u.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{6}, std::int64_t{60}});
  u.release("s");
  CHECK(u.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, 6) == 60);
  auto v = db->begin();
  try {
    v.rollback_to("nope");
    FAIL("an unknown savepoint was rolled back to");
  } catch (const ast::SqlError& e) {
    CHECK(sqlstate(e) == "3B001");
    CHECK(std::string_view{e.what()} == "savepoint \"nope\" does not exist");
  }
}

TEST_CASE("embedded API: a failed statement after a savepoint aborts the transaction, and rollback_to reopens it "
          "on the same snapshot",
          "[sql][api][txn][savepoint]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  auto t = db->begin();
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{10}});
  t.savepoint("s");
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{2}, std::int64_t{20}});
  SECTION("a statement that fails as it runs") {
    CHECK_THROWS_AS(t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{1}, std::int64_t{2}}), ExecError);
  }
  SECTION("a statement refused before it runs") {
    CHECK_THROWS_AS(t.execute("SELECT bal FROM nope"), ast::SqlError);
  }
  SECTION("an error the caller raised") { t.fail(); }
  REQUIRE(t.is_aborted());
  CHECK_THROWS_AS(t.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{1}}), TransactionAborted);
  CHECK_THROWS_AS(t.savepoint("t"), TransactionAborted);
  CHECK_THROWS_AS(t.release("s"), TransactionAborted);
  db->execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{9}, std::int64_t{90}});  // after the snapshot
  t.rollback_to("s");
  CHECK(txn_balance(t, 1) == 10);
  CHECK(txn_balance(t, 2) == std::nullopt);
  CHECK(txn_balance(t, 9) == std::nullopt);  // the snapshot is the one the first statement took
  t.execute("INSERT INTO acct VALUES ($1, $2)", {std::int64_t{3}, std::int64_t{30}});
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, 1) == 10);
  CHECK(balance(*db, 2) == std::nullopt);
  CHECK(balance(*db, 3) == 30);
}

TEST_CASE("embedded API: a savepoint charges nothing; the first write after it keeps a copy charged to max_bytes",
          "[sql][api][txn][savepoint]") {
  sql_test::TempDir dir{"api_txn"};
  auto db = open_db(dir);
  // How many rows a transaction of this bound holds.
  constexpr std::uint64_t kBound = 16384;
  auto fit = std::int64_t{0};
  {
    auto p = db->begin(TransactionOptions{kBound});
    try {
      for (;; ++fit) p.execute("INSERT INTO acct VALUES ($1, $2)", {fit, fit});
    } catch (const ExecError& e) {
      REQUIRE(e.code() == BC_E_LIMIT);
    }
  }
  REQUIRE(fit >= 5);
  auto t = db->begin(TransactionOptions{kBound});
  const auto n = fit * 4 / 5;
  for (std::int64_t i = 0; i < n; ++i) t.execute("INSERT INTO acct VALUES ($1, $2)", {i, i});
  for (auto i = 0; i < 100; ++i) t.savepoint("s");  // none charges
  t.execute("SELECT bal FROM acct WHERE id = $1", {std::int64_t{0}});  // a read keeps no copy
  try {
    t.execute("INSERT INTO acct VALUES ($1, $2)", {n, n});
    FAIL("the copy for the savepoints fits");
  } catch (const ExecError& e) {
    CHECK(e.code() == BC_E_LIMIT);
    CHECK(sqlstate(e) == "54000");
  }
  t.rollback_to("s");
  for (auto i = 0; i < 100; ++i) t.release("s");
  t.execute("INSERT INTO acct VALUES ($1, $2)", {n, n});  // no copy kept: it fits
  CHECK(t.commit() == CommitOutcome::Committed);
  CHECK(balance(*db, n) == n);
}
