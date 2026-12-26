// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The table-level writes of plan API revision 5 (docs/plan_api_design.md,
// *Writes*): bc_insert, bc_update, bc_delete and bc_del_range keep every
// index exact, unique, DESC and nullable parts included; a duplicate is
// BC_E_CONSTRAINT and never retried, as is a NULL for a NOT NULL column;
// an update rewrites only the indexes whose columns changed; an index
// created after a plan was compiled is maintained by it; bc_scan_row finds
// a missing row as damage;
// a covering read reads no row; and the reads each call is charged.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"
#include "include/bytecask.hpp"

import bytecask.sql.tests.fixture;

using bytecask::sql::kPublicSchema;
using bytecask::sql::QualifiedName;

using namespace sql_test;
using bytecask::sql::Bytes;
using bytecask::sql::BytesView;
using bytecask::sql::PhysType;

namespace {

// w (id BIGINT PRIMARY KEY, a BIGINT, b BYTEA, c BIGINT NOT NULL) with
//   w_a   (a)             nullable
//   w_b   UNIQUE (b DESC) nullable, inverted
//   w_ca  UNIQUE (c, a DESC)
// Ids follow t's (1-3): w is 4, its layout 5, the indexes 6, 7 and 8.
constexpr std::uint32_t kW = 4, kWA = 6, kWB = 7, kWCA = 8;
constexpr std::uint32_t kId = 0, kA = 1, kB = 2, kC = 3;

void create_w(Fixture& f) {
  f.ddl(bytecask::sql::CreateTableDdl{{kPublicSchema, "w"},
                                      {Fixture::col("id", PhysType::I64, false), Fixture::col("a", PhysType::I64, true),
                                       Fixture::col("b", PhysType::Bytes, true), Fixture::col("c", PhysType::I64, false)},
                                      {"id"}});
  f.ddl(bytecask::sql::CreateIndexDdl{"w_a", {kPublicSchema, "w"}, {{"a"}}});
  f.ddl(bytecask::sql::CreateIndexDdl{"w_b", {kPublicSchema, "w"}, {{"b", true}}, true});
  f.ddl(bytecask::sql::CreateIndexDdl{"w_ca", {kPublicSchema, "w"}, {{"c"}, {"a", true}}, true});
  REQUIRE(f.cat().table({kPublicSchema, "w"})->id == kW);
  REQUIRE(f.cat().index({kPublicSchema, "w_ca"}).second->id == kWCA);
}

int g_runs = 0;

// INSERT INTO w VALUES ($1, $2, $3, $4)
void insert_w(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_param(cx, r, kA, 1);
  bc_row_set_param(cx, r, kB, 2);
  bc_row_set_param(cx, r, kC, 3);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
  bc_emit_count(cx, 1);
}

// UPDATE w SET id = $2, a = $3, b = $4, c = $5 WHERE id = $1
void update_w(bc_ctx* cx) {
  ++g_runs;
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_row r = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r, kId, 1);
  bc_row_set_param(cx, r, kA, 2);
  bc_row_set_param(cx, r, kB, 3);
  bc_row_set_param(cx, r, kC, 4);
  bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
  bc_emit_count(cx, 1);
}

// DELETE FROM w WHERE id = $1
void delete_w(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_delete(cx, kW, old);
  bc_emit_count(cx, 1);
}

auto run(Fixture& f, bc_plan_fn plan, std::vector<bc_value> p, bc_budget budget = {}, std::uint32_t retries = 0)
    -> int {
  auto ps = params(std::move(p));
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  return bc_execute(f.cx, plan, &ref, &ps, budget, false, retries);
}

auto unique_on(std::uint32_t object) -> std::uint32_t { return (std::uint32_t{BC_C_UNIQUE} << 24) | object; }
auto not_null_on(std::uint32_t table) -> std::uint32_t { return (std::uint32_t{BC_C_NOT_NULL} << 24) | table; }

// INSERT INTO w (id, c) VALUES ($1, NULL)
void insert_null_c(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_null(cx, r, kC);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
}

// c set NULL, then to $2: the last set is the row's, and NOT NULL is
// checked by bc_row_end, not by the set.
void insert_null_then_c(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_null(cx, r, kC);
  bc_row_set_param(cx, r, kC, 1);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
}

// INSERT INTO w (id) VALUES ($1): c, NOT NULL with no default, never set
void insert_without_c(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
}

std::uint32_t g_col_d = 0;

// INSERT INTO w (id, c, d) VALUES ($1, $2, $3)
void insert_with_d(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_param(cx, r, kC, 1);
  bc_row_set_param(cx, r, g_col_d, 2);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
}

// Every index of every table holds exactly the entries its rows derive, and
// no unique index holds two entries under one prefix without a null part:
// the physical invariant, read straight from the engine.
void check_indexes_exact(Fixture& f) {
  const auto& cat = f.cat();
  for (const auto& [tid, t] : cat.tables()) {
    std::map<std::uint32_t, std::set<Bytes>> expected;
    Bytes prefix;
    bytecask::sql::key_put_prefix(prefix, bytecask::sql::kNsRow, tid);
    for (const auto& e : f.db->iter_from({}, prefix)) {
      if (!std::ranges::equal(BytesView{e.key}.first(std::min(e.key.size(), prefix.size())), prefix)) break;
      for (const auto& ix : t.indexes) {
        Bytes key;
        REQUIRE(bytecask::sql::encode_index_key_from_row(t, ix, e.value, key));
        expected[ix.id].insert(key);
      }
    }
    for (const auto& ix : t.indexes) {
      Bytes ip;
      bytecask::sql::key_put_prefix(ip, bytecask::sql::kNsIndex, ix.id);
      std::set<Bytes> actual;
      for (const auto& k : f.db->keys_from({}, ip)) {
        if (!std::ranges::equal(BytesView{k}.first(std::min(k.size(), ip.size())), ip)) break;
        actual.insert(Bytes(k.begin(), k.end()));
      }
      INFO("index " << ix.name);
      CHECK(actual == expected[ix.id]);
    }
  }
}

// The model: id -> (a, b, c), NULL as nullopt.
struct Row {
  std::optional<std::int64_t> a;
  std::optional<std::string> b;
  std::int64_t c;
};

auto opt_i(std::optional<std::int64_t> v) -> bc_value { return v ? bc_value{*v} : bc_value{std::monostate{}}; }
auto opt_b(const std::optional<std::string>& v) -> bc_value { return v ? bc_value{bytes(*v)} : bc_value{std::monostate{}}; }

// The constraint a row would break against the others (ignoring `self`),
// as bc_error_detail reports it, or 0.
auto violation(const std::map<std::int64_t, Row>& rows, std::int64_t id, const Row& r, std::optional<std::int64_t> self)
    -> std::uint32_t {
  if (id != self && rows.contains(id)) return unique_on(kW);
  for (const auto& [oid, o] : rows) {
    if (oid == self) continue;
    if (r.b && o.b == r.b) return unique_on(kWB);
  }
  for (const auto& [oid, o] : rows) {
    if (oid == self) continue;
    if (r.a && o.a == r.a && o.c == r.c) return unique_on(kWCA);
  }
  return 0;
}

}  // namespace

TEST_CASE("plan writes: insert, update and delete keep every index exact, unique, DESC and nullable included",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  std::map<std::int64_t, Row> model;
  std::mt19937_64 rng{20261019};
  auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<std::uint64_t>(n)); };
  auto random_row = [&] {
    Row r;
    if (pick(4) != 0) r.a = pick(6);
    if (pick(3) != 0) r.b = std::string(1, static_cast<char>('a' + pick(12)));
    r.c = pick(3);
    return r;
  };
  auto refused = 0;
  for (int step = 0; step < 600; ++step) {
    auto id = std::int64_t{pick(20)};
    auto r = random_row();
    INFO("step " << step << " id " << id);
    switch (pick(4)) {
      case 0:
      case 1: {  // insert
        auto v = violation(model, id, r, std::nullopt);
        auto got = run(f, insert_w, {id, opt_i(r.a), opt_b(r.b), r.c});
        if (v == 0) {
          REQUIRE(got == BC_COMMITTED);
          model[id] = r;
        } else {
          REQUIRE(got == BC_FAILED);
          REQUIRE(bc_error(f.cx) == BC_E_CONSTRAINT);
          CHECK(bc_error_detail(f.cx) == v);
          ++refused;
        }
        break;
      }
      case 2: {  // update, the primary key moved one time in four
        auto to = pick(4) == 0 ? std::int64_t{pick(20)} : id;
        // Half the updates keep some of the row's indexed columns, so an
        // index whose columns are all kept is skipped, not rewritten.
        if (auto it = model.find(id); it != model.end() && pick(2) == 0) {
          if (pick(2) == 0) r.a = it->second.a;
          if (pick(2) == 0) r.b = it->second.b;
          if (pick(2) == 0) r.c = it->second.c;
        }
        auto got = run(f, update_w, {id, to, opt_i(r.a), opt_b(r.b), r.c});
        if (!model.contains(id)) {
          REQUIRE(got == BC_COMMITTED);
          CHECK(bc_ctx_affected(f.cx) == 0);
          break;
        }
        auto v = violation(model, to, r, id);
        if (v == 0) {
          REQUIRE(got == BC_COMMITTED);
          model.erase(id);
          model[to] = r;
        } else {
          REQUIRE(got == BC_FAILED);
          CHECK(bc_error_detail(f.cx) == v);
          ++refused;
        }
        break;
      }
      default: {  // delete
        REQUIRE(run(f, delete_w, {id}) == BC_COMMITTED);
        CHECK(bc_ctx_affected(f.cx) == (model.erase(id) == 1 ? 1 : 0));
        break;
      }
    }
    if (step % 50 == 0) check_indexes_exact(f);
  }
  check_indexes_exact(f);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == static_cast<int>(model.size()));
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, kWA) == static_cast<int>(model.size()));
  CHECK(refused > 20);  // the workload reached every constraint more than once
  CHECK(static_cast<int>(model.size()) > 5);
}

TEST_CASE("plan writes: a duplicate is BC_E_CONSTRAINT and never retried", "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  const std::vector<std::pair<std::vector<bc_value>, std::uint32_t>> dups{
      {{std::int64_t{1}, std::int64_t{2}, bytes("y"), std::int64_t{0}}, unique_on(kW)},    // the primary key
      {{std::int64_t{2}, std::int64_t{2}, bytes("x"), std::int64_t{0}}, unique_on(kWB)},   // b, a DESC part
      {{std::int64_t{3}, std::int64_t{1}, bytes("z"), std::int64_t{0}}, unique_on(kWCA)},  // (c, a)
  };
  for (const auto& [p, detail] : dups) {
    g_runs = 0;
    CHECK(run(f, insert_w, p, {}, 3) == BC_FAILED);
    CHECK(g_runs == 1);
    CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
    CHECK(bc_error_detail(f.cx) == detail);
  }
  // Nulls are distinct: two rows with a null in a unique part both insert.
  CHECK(run(f, insert_w, {std::int64_t{4}, bc_value{}, bc_value{}, std::int64_t{0}}) == BC_COMMITTED);
  CHECK(run(f, insert_w, {std::int64_t{5}, bc_value{}, bc_value{}, std::int64_t{0}}) == BC_COMMITTED);
  // An update into another row's unique value is refused; one that keeps its
  // own is not a collision with itself.
  g_runs = 0;
  CHECK(run(f, update_w, {std::int64_t{4}, std::int64_t{4}, std::int64_t{1}, bc_value{}, std::int64_t{0}}, {}, 3) ==
        BC_FAILED);
  CHECK(g_runs == 1);
  CHECK(bc_error_detail(f.cx) == unique_on(kWCA));
  CHECK(run(f, update_w, {std::int64_t{1}, std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) ==
        BC_COMMITTED);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: a NOT NULL column null at bc_row_end is BC_C_NOT_NULL, never retried; one left out takes its default",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  auto refused = [&](bc_plan_fn plan, std::vector<bc_value> p, std::uint32_t detail, const char* column) {
    g_runs = 0;
    CHECK(run(f, plan, std::move(p), {}, 3) == BC_FAILED);
    CHECK(g_runs == 1);
    CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
    CHECK(bc_error_detail(f.cx) == detail);
    CHECK(std::string{bc_error_message(f.cx)}.find(column) != std::string::npos);
  };
  // INSERT with a NULL primary key, by parameter.
  refused(insert_w, {bc_value{}, std::int64_t{2}, bytes("y"), std::int64_t{0}}, not_null_on(kW), "\"id\"");
  // UPDATE SET c = NULL.
  refused(update_w, {std::int64_t{1}, std::int64_t{1}, std::int64_t{1}, bytes("x"), bc_value{}}, not_null_on(kW),
          "\"c\"");
  // bc_row_set_null, and a NOT NULL column with no default left unset.
  refused(insert_null_c, {std::int64_t{3}}, not_null_on(kW), "\"c\"");
  refused(insert_without_c, {std::int64_t{3}}, not_null_on(kW), "\"c\"");
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  // NOT NULL is the row's at bc_row_end: a NULL set and then replaced is not refused.
  REQUIRE(run(f, insert_null_then_c, {std::int64_t{7}, std::int64_t{70}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);

  // NOT NULL DEFAULT 7: a row whose d is NULL at bc_row_end is refused, so
  // nothing is written; a plan that does not name the column writes the
  // default.
  f.ddl(bytecask::sql::AddColumnDdl{{kPublicSchema, "w"}, {"d", {bytecask::sql::SqlKind::BigInt}, false, std::int64_t{7}}});
  g_col_d = f.cat().table({kPublicSchema, "w"})->column("d")->id;
  refused(insert_with_d, {std::int64_t{4}, std::int64_t{0}, bc_value{}}, not_null_on(kW), "\"d\"");
  REQUIRE(run(f, insert_w, {std::int64_t{5}, std::int64_t{5}, bytes("z"), std::int64_t{0}}) == BC_COMMITTED);
  Bytes key, row;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kW);
  bytecask::sql::key_put_i64(key, 5, {PhysType::I64});
  REQUIRE(f.db->get({}, key, row));
  const auto& w = *f.cat().table({kPublicSchema, "w"});
  CHECK(bytecask::sql::row_column(row, *w.layout.find(g_col_d)).i64() == 7);
  CHECK(run(f, insert_with_d, {std::int64_t{6}, std::int64_t{0}, std::int64_t{8}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 4);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: a concurrent insert of the same key conflicts with no absent guard",
          "[sql][algebra][writes]") {
  // bc_insert writes no ensure_absent on the primary key: the engine's check
  // of the plan's own write set already sees a key absent in the snapshot
  // and present at commit. A runs on a snapshot without key 1; B inserts key
  // 1 and commits first; A's commit is a conflict, and its retry raises.
  Fixture f;
  create_w(f);
  auto pa = params({std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{0}});
  auto pb = params({std::int64_t{1}, std::int64_t{2}, bytes("b"), std::int64_t{1}});
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  auto* other = bc_ctx_new(&f.bdb, &f.bcat);
  REQUIRE(other != nullptr);
  bc_ctx_begin(f.cx, &pa, {});
  bc_ctx_run(f.cx, insert_w, &ref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  CHECK(bc_execute(other, insert_w, &ref, &pb, {}, false, 0) == BC_COMMITTED);
  CHECK(bc_ctx_commit(f.cx, false) == BC_CONFLICT);
  bc_ctx_reset(f.cx);
  CHECK(bc_execute(f.cx, insert_w, &ref, &pa, {}, false, 3) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(kW));
  bc_ctx_free(other);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: an index created after the plan was compiled is maintained by it", "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  // The reference is built before the index exists, and names no index.
  SchemaRef sr{{}, {kW}, table_cols(f.cat(), kW), {}, f.cat().version()};
  auto ref = sr.get();
  auto exec = [&](bc_plan_fn plan, std::vector<bc_value> p) {
    auto ps = params(std::move(p));
    return bc_execute(f.cx, plan, &ref, &ps, {}, false, 3);
  };
  REQUIRE(exec(insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{7}}) == BC_COMMITTED);
  f.ddl(bytecask::sql::CreateIndexDdl{"w_c", {kPublicSchema, "w"}, {{"c", true}}});
  f.ddl(bytecask::sql::CreateIndexDdl{"w_bu", {kPublicSchema, "w"}, {{"b"}, {"c"}}, true});
  const auto w_c = f.cat().index({kPublicSchema, "w_c"}).second->id;
  const auto w_bu = f.cat().index({kPublicSchema, "w_bu"}).second->id;
  CHECK(exec(insert_w, {std::int64_t{2}, std::int64_t{2}, bytes("b"), std::int64_t{7}}) == BC_COMMITTED);
  CHECK(exec(update_w, {std::int64_t{1}, std::int64_t{3}, std::int64_t{1}, bytes("c"), std::int64_t{8}}) ==
        BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, w_c) == 2);
  check_indexes_exact(f);
  // Its unique check too: the new unique index refuses what the old plan
  // writes.
  CHECK(exec(insert_w, {std::int64_t{9}, std::int64_t{9}, bytes("b"), std::int64_t{9}}) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(kWB));
  f.ddl(bytecask::sql::DropIndexDdl{{kPublicSchema, "w_b"}});
  CHECK(exec(insert_w, {std::int64_t{9}, std::int64_t{9}, bytes("b"), std::int64_t{7}}) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(w_bu));
  CHECK(exec(delete_w, {std::int64_t{2}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, w_c) == 1);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, w_bu) == 1);
  check_indexes_exact(f);
}

namespace {

// INSERT INTO w VALUES ($1, $2, $3, $4), its partial index mask $5.
void insert_w_in(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_param(cx, r, kA, 1);
  bc_row_set_param(cx, r, kB, 2);
  bc_row_set_param(cx, r, kC, 3);
  bc_insert(cx, kW, bc_row_end(cx, r), static_cast<std::uint64_t>(bc_param_i64(cx, 4)));
  bc_emit_count(cx, 1);
}

// UPDATE w SET c = $2 WHERE id = $1, the masks of the row as read ($3)
// and as written ($4).
void update_w_in(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_row r = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r, kC, 1);
  bc_update(cx, kW, old, bc_row_end(cx, r), static_cast<std::uint64_t>(bc_param_i64(cx, 2)),
            static_cast<std::uint64_t>(bc_param_i64(cx, 3)));
  bc_emit_count(cx, 1);
}

}  // namespace

// docs/plan_api_design.md, *Partial indexes*: the plan evaluates the
// predicate; the runtime writes an entry only where the mask says, checks
// uniqueness among those rows alone, and refuses a plan that does not name
// the index.
TEST_CASE("plan writes: a partial index holds the rows its mask says and checks uniqueness among them alone",
          "[sql][algebra][writes][partial]") {
  Fixture f;
  create_w(f);
  f.ddl(bytecask::sql::CreateIndexDdl{"w_live", {kPublicSchema, "w"}, {{"a"}}, true, "c = 0"});
  const auto live = f.cat().index({kPublicSchema, "w_live"}).second->id;
  // Every row has a = 5, and distinct b and c, so only w_live's key collides.
  auto row = [](std::int64_t id, std::int64_t in) -> std::vector<bc_value> {
    return {id, std::int64_t{5}, bytes(std::to_string(id)), id, in};
  };
  auto update = [](std::int64_t id, std::int64_t c, std::int64_t old_in, std::int64_t new_in) -> std::vector<bc_value> {
    return {id, c, old_in, new_in};
  };
  CHECK(run(f, insert_w_in, row(1, 1)) == BC_COMMITTED);
  CHECK(run(f, insert_w_in, row(2, 0)) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, live) == 1);
  CHECK(run(f, insert_w_in, row(3, 1)) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(live));
  // Entering the index checks the key; leaving it frees the key.
  CHECK(run(f, update_w_in, update(2, 20, 0, 1)) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(live));
  CHECK(run(f, update_w_in, update(1, 10, 1, 0)) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, live) == 0);
  CHECK(run(f, update_w_in, update(2, 20, 0, 1)) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, live) == 1);
  CHECK(run(f, delete_w, {std::int64_t{2}}) == BC_COMMITTED);
  CHECK(run(f, delete_w, {std::int64_t{1}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, live) == 0);
  // A bit past the table's partial indexes is a malformed plan.
  CHECK(run(f, insert_w_in, row(4, 2)) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // A write plan whose reference does not name the partial index was
  // compiled before it: incompatible, never a write that skips it.
  SchemaRef sr{{kW}, {kW}, table_cols(f.cat(), kW), {}, f.cat().version()};
  auto ref = sr.get();
  auto ps = params(row(4, 1));
  CHECK(bc_execute(f.cx, insert_w_in, &ref, &ps, {}, false, 0) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_INCOMPATIBLE);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 0);
}

namespace {

// e (a BIGINT PRIMARY KEY, g BIGINT GENERATED ALWAYS AS (a + 1) STORED, n BIGINT NOT NULL DEFAULT 7).
constexpr std::uint32_t kE = 4;
// What insert_e does with the view it computes g from.
enum class Peeked : std::uint8_t { Read, Written, WrittenOver, Kept };
Peeked g_peeked = Peeked::Read;

// INSERT INTO e VALUES ($1, a + 1, $2); a NULL $2 leaves n its default.
void insert_e(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, kE);
  bc_view before = bc_row_peek(cx, r);
  CHECK(bc_col_null(cx, before, 0));
  CHECK(bc_col_null(cx, before, 1));
  CHECK(bc_col_i64(cx, before, 2) == 7);
  bc_row_set_param(cx, r, 0, 0);
  if (!bc_param_null(cx, 1)) bc_row_set_param(cx, r, 2, 1);
  bc_view v = bc_row_peek(cx, r);
  const auto a = bc_col_i64(cx, v, 0);
  bc_row_set_i64(cx, r, 1, bc_add(cx, a, 1));
  if (g_peeked == Peeked::Kept) {
    // The copy does not see the set, nor the first one either set.
    CHECK(bc_col_null(cx, v, 1));
    CHECK(bc_col_null(cx, before, 0));
    CHECK(bc_col_i64(cx, bc_row_peek(cx, r), 1) == a + 1);
  }
  if (g_peeked == Peeked::Written) bc_insert(cx, kE, v, 0);
  bc_view row = bc_row_end(cx, r);
  if (g_peeked == Peeked::WrittenOver) bc_update(cx, kE, v, row, 0, 0);
  bc_insert(cx, kE, row, 0);
  bc_emit_count(cx, bc_col_i64(cx, row, 1));
}

}  // namespace

// docs/plan_api_design.md, *Writes*: a plan computes a table's generated
// columns, so one that names none of them was compiled before they were
// there; what it computes them from is a copy no write takes.
TEST_CASE("plan writes: a table's generated columns are named by the plan that writes it, and computed from a copy of the row",
          "[sql][algebra][writes][generated]") {
  Fixture f;
  auto g = Fixture::col("g", PhysType::I64, true);
  g.generated = "a + 1";
  auto n = Fixture::col("n", PhysType::I64, false);
  n.default_value = std::int64_t{7};
  f.ddl(bytecask::sql::CreateTableDdl{{kPublicSchema, "e"}, {Fixture::col("a", PhysType::I64, false), g, n}, {"a"}});
  REQUIRE(f.cat().table({kPublicSchema, "e"})->id == kE);
  const std::vector<bc_value> first{std::int64_t{1}, std::monostate{}};
  auto exec = [&](std::vector<bc_col_ref> cols, std::vector<std::uint32_t> read, std::vector<std::uint32_t> written) {
    SchemaRef sr{std::move(read), std::move(written), std::move(cols), {}, f.cat().version()};
    auto ref = sr.get();
    auto ps = params(first);
    return bc_execute(f.cx, insert_e, &ref, &ps, {}, false, 0);
  };
  const auto cols = table_cols(f.cat(), kE);
  auto without = cols;
  std::erase_if(without, [](const bc_col_ref& c) { return c.col == 1; });
  REQUIRE(without.size() == cols.size() - 1);
  CHECK(exec(without, {}, {kE}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_INCOMPATIBLE);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kE) == 0);

  g_peeked = Peeked::Kept;
  CHECK(exec(cols, {}, {kE}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 2);
  for (auto as : {Peeked::Written, Peeked::WrittenOver}) {
    g_peeked = as;
    CHECK(run(f, insert_e, {std::int64_t{2}, std::int64_t{3}}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
  }
  g_peeked = Peeked::Read;
  CHECK(run(f, insert_e, {std::int64_t{2}, std::int64_t{3}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 3);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kE) == 2);
}

namespace {
// SELECT id FROM t ORDER BY name: covering, from the index key alone.
void covering(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, 3, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  int64_t n = 0;
  while (bc_scan_next(cx, c)) n = bc_add(cx, n, bc_key_part_i64(cx, 3, bc_scan_key(cx, c), 1));
  bc_emit_count(cx, n);
}
// SELECT qty FROM t ORDER BY name: each entry's row fetched.
void fetching(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, 3, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  int64_t n = 0;
  while (bc_scan_next(cx, c)) n = bc_add(cx, n, bc_col_i64(cx, bc_scan_row(cx, c), 2));
  bc_emit_count(cx, n);
}
void insert_t(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, 1);
  bc_row_set_param(cx, r, 0, 0);
  bc_row_set_param(cx, r, 1, 1);
  bc_row_set_param(cx, r, 2, 2);
  bc_insert(cx, 1, bc_row_end(cx, r), 0);
}
void del_all_t(bc_ctx* cx) { bc_del_range(cx, 1, bc_empty(cx), bc_empty(cx)); }
std::uint32_t g_plain = 0;  // a table with no secondary index
void insert_plain(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, g_plain);
  bc_row_set_param(cx, r, 0, 0);
  bc_insert(cx, g_plain, bc_row_end(cx, r), 0);
}
void del_all_plain(bc_ctx* cx) { bc_del_range(cx, g_plain, bc_empty(cx), bc_empty(cx)); }
// Rewrites row $1 of t with the same name: no index entry moves.
void touch_qty(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, 1, 0, 1), &found);
  bc_row r = bc_row_from(cx, 1, old);
  bc_row_set_param(cx, r, 2, 1);
  bc_update(cx, 1, old, bc_row_end(cx, r), 0, 0);
}
}  // namespace

TEST_CASE("plan writes: the reads each read and write is charged", "[sql][algebra][writes]") {
  Fixture f;
  constexpr std::int64_t kN = 6;
  for (std::int64_t i = 1; i <= kN; ++i) {
    REQUIRE(run(f, insert_t, {i, bytes(std::string(1, static_cast<char>('a' + i))), i}) == BC_COMMITTED);
  }
  // A covering read is one unit per entry: it reads no row.
  CHECK(run(f, covering, {}, {.max_reads = kN, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == kN * (kN + 1) / 2);
  CHECK(run(f, covering, {}, {.max_reads = kN - 1, .max_bytes = 0, .deadline_ns = 0}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_BUDGET);
  // A fetch is one more per entry.
  CHECK(run(f, fetching, {}, {.max_reads = 2 * kN - 1, .max_bytes = 0, .deadline_ns = 0}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_BUDGET);
  CHECK(run(f, fetching, {}, {.max_reads = 2 * kN, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  // An update that moves no entry of a unique index checks nothing: the
  // bc_get is its only read.
  CHECK(run(f, touch_qty, {std::int64_t{1}, std::int64_t{99}}, {.max_reads = 1, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  // An insert checks its primary key; one per unique index on top (w has two).
  create_w(f);
  CHECK(run(f, insert_t, {std::int64_t{50}, bytes("zz"), std::int64_t{1}}, {.max_reads = 1, .max_bytes = 0, .deadline_ns = 0}) ==
        BC_COMMITTED);
  CHECK(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}},
            {.max_reads = 2, .max_bytes = 0, .deadline_ns = 0}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_BUDGET);
  CHECK(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}},
            {.max_reads = 3, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  // A range delete of a table with indexes reads each row (t holds kN + 1)
  // and the record past the range, w's first row: each charged before it is
  // read. Of one without, nothing.
  CHECK(run(f, del_all_t, {}, {.max_reads = kN + 1, .max_bytes = 0, .deadline_ns = 0}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_BUDGET);
  CHECK(run(f, del_all_t, {}, {.max_reads = kN + 2, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, 1) == 0);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, 3) == 0);
  f.ddl(bytecask::sql::CreateTableDdl{{kPublicSchema, "plain"}, {Fixture::col("k", PhysType::I64, false)}, {"k"}});
  g_plain = f.cat().table({kPublicSchema, "plain"})->id;
  for (std::int64_t i = 1; i <= kN; ++i) REQUIRE(run(f, insert_plain, {i}) == BC_COMMITTED);
  CHECK(run(f, del_all_plain, {}, {.max_reads = 1, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);  // 0 reads; 0 means no budget
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, g_plain) == 0);
  check_indexes_exact(f);
}

namespace {
void scan_rows_t(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, 3, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  int64_t n = 0;
  while (bc_scan_next(cx, c)) n = bc_add(cx, n, bc_col_i64(cx, bc_scan_row(cx, c), 0));
  bc_emit_count(cx, n);
}
// bc_update and bc_delete with a row the plan built, not one it read.
void update_with_built_old(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, 1);
  bc_row_set_param(cx, r, 0, 0);
  bc_view row = bc_row_end(cx, r);
  bc_update(cx, 1, row, row, 0, 0);
}
void delete_built(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, 1);
  bc_row_set_param(cx, r, 0, 0);
  bc_delete(cx, 1, bc_row_end(cx, r));
}
// A row of t inserted into w.
void insert_into_other(bc_ctx* cx) {
  bc_row r = bc_row_begin(cx, 1);
  bc_row_set_param(cx, r, 0, 0);
  bc_insert(cx, kW, bc_row_end(cx, r), 0);
}
// A parameter is not a row.
void insert_param(bc_ctx* cx) { bc_insert(cx, 1, bc_param_bytes(cx, 0), 0); }
// Reads row $1 of t through bc_get and decodes its id.
void read_id(bc_ctx* cx) {
  bool found = false;
  bc_emit_count(cx, bc_col_i64(cx, bc_get(cx, bc_key_params(cx, 1, 0, 1), &found), 0));
}
}  // namespace

namespace {
// Two writes of row $1 of w in one plan.
void update_twice(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  bc_row r1 = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r1, kA, 1);
  bc_update(cx, kW, old, bc_row_end(cx, r1), 0, 0);
  bc_row r2 = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r2, kA, 2);
  bc_update(cx, kW, old, bc_row_end(cx, r2), 0, 0);
}
void update_then_delete(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  bc_row r = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r, kA, 1);
  bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
  bc_delete(cx, kW, old);
}
void insert_twice(bc_ctx* cx) {
  insert_w(cx);
  insert_w(cx);
}
// INSERT INTO w VALUES ($1, NULL, $2, $3), ($4, NULL, $2, $5): two rows,
// one unique b.
void insert_two_sharing_b(bc_ctx* cx) {
  for (std::uint32_t id : {0u, 3u}) {
    bc_row r = bc_row_begin(cx, kW);
    bc_row_set_param(cx, r, kId, id);
    bc_row_set_param(cx, r, kB, 1);
    bc_row_set_param(cx, r, kC, id == 0 ? 2 : 4);
    bc_insert(cx, kW, bc_row_end(cx, r), 0);
  }
}
// UPDATE w SET b = $3 WHERE id = $1 or id = $2: two rows given one unique b.
void update_two_to_one_b(bc_ctx* cx) {
  for (std::uint32_t id : {0u, 1u}) {
    bool found = false;
    bc_view old = bc_get(cx, bc_key_params(cx, kW, id, 1), &found);
    bc_row r = bc_row_from(cx, kW, old);
    bc_row_set_param(cx, r, kB, 2);
    bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
  }
}
// The row at key $1 moved to $2, then the row at $3 to $4: as the snapshot
// holds them, as an UPDATE's scan reads them.
void move_two(bc_ctx* cx) {
  for (std::uint32_t at : {0U, 2U}) {
    bool found = false;
    bc_view old = bc_get(cx, bc_key_params(cx, kW, at, 1), &found);
    if (!found) {
      bc_raise(cx, BC_C_CHECK, kW);  // a test plan's missing row: not a duplicate
      return;
    }
    bc_row r = bc_row_from(cx, kW, old);
    bc_row_set_param(cx, r, kId, at + 1);
    bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
  }
}
// A row's key moved away, then inserted again in the same plan.
void move_then_insert(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  bc_row r = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r, kId, 1);
  bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
  bc_row n = bc_row_begin(cx, kW);
  bc_row_set_param(cx, n, kId, 0);
  bc_row_set_param(cx, n, kC, 2);
  bc_insert(cx, kW, bc_row_end(cx, n), 0);
}
// A range delete mixed with row writes on one table, in both orders.
void insert_then_del_range(bc_ctx* cx) {
  insert_w(cx);
  bc_del_range(cx, kW, bc_empty(cx), bc_empty(cx));
}
void del_range_then_update(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  bc_del_range(cx, kW, bc_empty(cx), bc_empty(cx));
  bc_row r = bc_row_from(cx, kW, old);
  bc_row_set_param(cx, r, kA, 1);
  bc_update(cx, kW, old, bc_row_end(cx, r), 0, 0);
}
// Two range deletes that overlap, and two that do not.
void del_ranges_overlapping(bc_ctx* cx) {
  bc_del_range(cx, kW, bc_empty(cx), bc_key_params(cx, kW, 0, 1));
  bc_del_range(cx, kW, bc_key_params(cx, kW, 1, 1), bc_empty(cx));
}
// A range delete, then an insert outside its range: allowed.
void del_range_then_insert_outside(bc_ctx* cx) {
  bc_del_range(cx, kW, bc_empty(cx), bc_key_params(cx, kW, 4, 1));
  insert_w(cx);
}
// Reads each t_by_name entry's row twice.
void fetch_twice(bc_ctx* cx) {
  bc_cursor c = bc_scan_open(cx, 3, bc_empty(cx), bc_empty(cx), BC_SCAN_FORWARD);
  int64_t n = 0;
  while (bc_scan_next(cx, c)) {
    n = bc_add(cx, n, bc_col_i64(cx, bc_scan_row(cx, c), 0));
    n = bc_add(cx, n, bc_col_i64(cx, bc_scan_row(cx, c), 0));
  }
  bc_emit_count(cx, n);
}
}  // namespace

TEST_CASE("plan writes: a second write of one row in one plan is refused", "[sql][algebra][writes]") {
  // Each write derives the index entries it removes from the snapshot's row,
  // so a second write of that row would remove them again and leave the
  // first write's entries without a row.
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  for (auto* plan : {update_twice, update_then_delete}) {
    CHECK(run(f, plan, {std::int64_t{1}, std::int64_t{2}, std::int64_t{3}}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_HANDLE);
    CHECK(std::string{bc_error_message(f.cx)}.find("written twice") != std::string::npos);
  }
  // Inserting one key twice is INSERT … VALUES (2, …), (2, …): a duplicate
  // key, raised as one and never retried.
  g_runs = 0;
  CHECK(run(f, insert_twice, {std::int64_t{2}, std::int64_t{2}, bytes("y"), std::int64_t{0}}, {}, 3) == BC_FAILED);
  CHECK(g_runs == 2);  // insert_w twice, in the one run
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == unique_on(kW));

  // A range delete is a write of every row in its range.
  CHECK(run(f, insert_then_del_range, {std::int64_t{2}, std::int64_t{2}, bytes("y"), std::int64_t{0}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, del_range_then_update, {std::int64_t{1}, std::int64_t{7}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // Two overlapping range deletes would delete the overlap's entries twice.
  CHECK(run(f, del_ranges_overlapping, {std::int64_t{5}, std::int64_t{3}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // Nothing of any of them committed.
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  // Disjoint range deletes mix: [start, 1) and [1, end) together delete row 1.
  CHECK(run(f, del_ranges_overlapping, {std::int64_t{1}, std::int64_t{1}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 0);
  check_indexes_exact(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  check_indexes_exact(f);
  // Outside the range, the two mix: row 1 goes, row 9 comes, every index exact.
  CHECK(run(f, del_range_then_insert_outside,
            {std::int64_t{9}, std::int64_t{9}, bytes("z"), std::int64_t{0}, std::int64_t{5}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: a key one plan vacated takes a new row, and one it filled is a duplicate", "[sql][algebra][writes]") {
  // UPDATE … SET id = id - 1 as PostgreSQL's row-by-row unique check runs it:
  // a row moves into the key an earlier row of the statement moved out of.
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(run(f, move_then_insert, {std::int64_t{1}, std::int64_t{5}, std::int64_t{0}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  check_indexes_exact(f);
  // Back: the row at 5 moves to 7, and the one at 1 into the 5 it left.
  CHECK(run(f, move_two, {std::int64_t{5}, std::int64_t{7}, std::int64_t{1}, std::int64_t{5}}) == BC_COMMITTED);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  check_indexes_exact(f);
  // A key the plan moved a row into is a duplicate for the next, never retried.
  g_runs = 0;
  CHECK(run(f, move_two, {std::int64_t{5}, std::int64_t{9}, std::int64_t{7}, std::int64_t{9}}, {}, 3) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == unique_on(kW));
  // A key a row not yet moved still holds is a duplicate too.
  CHECK(run(f, move_two, {std::int64_t{5}, std::int64_t{7}, std::int64_t{7}, std::int64_t{9}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  // A row moved twice is a second write of it.
  CHECK(run(f, move_two, {std::int64_t{5}, std::int64_t{9}, std::int64_t{5}, std::int64_t{11}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: two rows one plan gives one unique value are a duplicate", "[sql][algebra][writes]") {
  // The snapshot holds neither row's new entry: the execution's own earlier
  // write is what the second collides with (#507).
  Fixture f;
  create_w(f);
  g_runs = 0;
  CHECK(run(f, insert_two_sharing_b, {std::int64_t{1}, bytes("x"), std::int64_t{1}, std::int64_t{2}, std::int64_t{2}},
            {}, 3) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == unique_on(kWB));
  REQUIRE(run(f, insert_w, {std::int64_t{1}, bc_value{}, bytes("x"), std::int64_t{1}}) == BC_COMMITTED);
  REQUIRE(run(f, insert_w, {std::int64_t{2}, bc_value{}, bytes("y"), std::int64_t{2}}) == BC_COMMITTED);
  CHECK(run(f, update_two_to_one_b, {std::int64_t{1}, std::int64_t{2}, bytes("z")}, {}, 3) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == unique_on(kWB));
  // Nothing of either committed, and each execution starts with none
  // written: a retry or the next execution is not refused by the last one's.
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  CHECK(run(f, update_w, {std::int64_t{1}, std::int64_t{1}, bc_value{}, bytes("z"), std::int64_t{1}}) == BC_COMMITTED);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: bc_scan_row reads an entry's row once per step", "[sql][algebra][writes]") {
  Fixture f;
  constexpr std::int64_t kN = 4;
  for (std::int64_t i = 1; i <= kN; ++i) {
    REQUIRE(run(f, insert_t, {i, bytes(std::string(1, static_cast<char>('a' + i))), i}) == BC_COMMITTED);
  }
  CHECK(run(f, fetch_twice, {}, {.max_reads = 2 * kN, .max_bytes = 0, .deadline_ns = 0}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 2 * kN * (kN + 1) / 2);
}

TEST_CASE("plan writes: a missing row and a wrong row are errors, never skipped", "[sql][algebra][writes]") {
  Fixture f;
  for (std::int64_t i = 1; i <= 3; ++i) REQUIRE(run(f, insert_t, {i, bytes("n"), i}) == BC_COMMITTED);
  CHECK(run(f, scan_rows_t, {}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 6);
  // An index entry whose row is gone is damage: the runtime keeps them paired.
  Bytes key;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, 1);
  bytecask::sql::key_put_i64(key, 2, {PhysType::I64});
  Bytes row2;
  REQUIRE(f.db->get({}, key, row2));
  REQUIRE(f.db->del({}, key));
  CHECK(run(f, scan_rows_t, {}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CORRUPT);
  CHECK(std::string{bc_error_message(f.cx)}.find("row is missing") != std::string::npos);
  f.db->put({}, key, row2);

  CHECK(run(f, update_with_built_old, {std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(run(f, delete_built, {std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  create_w(f);
  CHECK(run(f, insert_into_other, {std::int64_t{1}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_LAYOUT);
  CHECK(bc_error_detail(f.cx) == BC_L_ROW);
  CHECK(run(f, insert_param, {row2}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);

  // A stored row of a layout generation its table never had is damage.
  auto bad = row2;
  bad[0] = std::byte{7};
  f.db->put({}, key, bad);
  CHECK(run(f, read_id, {std::int64_t{2}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_CORRUPT);
  CHECK(run(f, read_id, {std::int64_t{1}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
}

namespace {
std::atomic<int> g_concurrent_runs{0};
// UPDATE t SET qty = qty - 1 WHERE id = $1: reads row K, writes row K.
void decrement_qty(bc_ctx* cx) {
  g_concurrent_runs.fetch_add(1, std::memory_order_relaxed);
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, 1, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_row r = bc_row_from(cx, 1, old);
  bc_row_set_i64(cx, r, 2, bc_sub(cx, bc_col_i64(cx, old, 2), 1));
  bc_update(cx, 1, old, bc_row_end(cx, r), 0, 0);
  bc_emit_count(cx, 1);
}
// DELETE FROM t WHERE id = $1
void delete_t(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, 1, 0, 1), &found);
  if (!found) {
    bc_emit_count(cx, 0);
    return;
  }
  bc_delete(cx, 1, old);
  bc_emit_count(cx, 1);
}
}  // namespace

// A plan that reads a row and writes it needs no guard: the row's key is in
// its write set, and the engine refuses a write set any key of which changed
// since the snapshot, so read-then-write is first-committer-wins and the
// loser is retried on a fresh snapshot.
TEST_CASE("plan writes: concurrent read-then-write of one row loses no update", "[sql][algebra][writes]") {
  Fixture f;
  constexpr int kThreads = 16;
  constexpr int kEach = 40;
  constexpr std::int64_t kInitial = 100000;
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  {
    auto ps = params({std::int64_t{1}, bytes("one"), kInitial});
    REQUIRE(bc_execute(f.cx, insert_t, &ref, &ps, {}, false, 0) == BC_COMMITTED);
  }
  g_concurrent_runs = 0;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      auto* cx = bc_ctx_new(&f.bdb, &f.bcat);
      auto ps = params({std::int64_t{1}});
      for (int i = 0; i < kEach; ++i) {
        if (bc_execute(cx, decrement_qty, &ref, &ps, {}, false, 100000) != BC_COMMITTED) ++failures;
      }
      bc_ctx_free(cx);
    });
  }
  for (auto& th : threads) th.join();
  CHECK(failures == 0);
  Bytes key, row;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, 1);
  bytecask::sql::key_put_i64(key, 1, {PhysType::I64});
  REQUIRE(f.db->get({}, key, row));
  const auto& t = *f.cat().table({kPublicSchema, "t"});
  CHECK(bytecask::sql::row_column(row, *t.layout.find(2)).i64() == kInitial - kThreads * kEach);  // no lost update
  CHECK(g_concurrent_runs > kThreads * kEach);  // some executions conflicted and were retried
}

TEST_CASE("plan writes: a delete racing updates of one row has one outcome", "[sql][algebra][writes]") {
  Fixture f;
  constexpr int kUpdaters = 8;
  constexpr int kRounds = 30;
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  std::vector<bc_ctx*> cxs;
  for (int t = 0; t < kUpdaters + 1; ++t) cxs.push_back(bc_ctx_new(&f.bdb, &f.bcat));
  auto one = params({std::int64_t{1}});
  for (int round = 0; round < kRounds; ++round) {
    INFO("round " << round);
    auto ins = params({std::int64_t{1}, bytes("one"), std::int64_t{1000}});
    REQUIRE(bc_execute(f.cx, insert_t, &ref, &ins, {}, false, 0) == BC_COMMITTED);
    std::atomic<int> failures{0};
    std::atomic<int> deleted{0};
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
      if (bc_execute(cxs[0], delete_t, &ref, &one, {}, false, 100000) != BC_COMMITTED) ++failures;
      deleted += static_cast<int>(bc_ctx_affected(cxs[0]));
    });
    for (int t = 1; t <= kUpdaters; ++t) {
      threads.emplace_back([&, t] {
        for (int i = 0; i < 5; ++i) {
          if (bc_execute(cxs[static_cast<std::size_t>(t)], decrement_qty, &ref, &one, {}, false, 100000) !=
              BC_COMMITTED) {
            ++failures;
          }
        }
      });
    }
    for (auto& th : threads) th.join();
    CHECK(failures == 0);
    CHECK(deleted == 1);
    // The delete won once and for all: no update re-created the row after
    // it, and no index entry outlives it.
    CHECK(count_entries(*f.db, bytecask::sql::kNsRow, 1) == 0);
    CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, 3) == 0);
  }
  for (auto* cx : cxs) bc_ctx_free(cx);
}

TEST_CASE("plan writes: a row written by one run is refused to a later run of the same execution",
          "[sql][algebra][writes]") {
  // Runs between one bc_ctx_begin and its commit share the snapshot and the
  // write plan. A second run would derive the index entries it removes from
  // the snapshot's row, not from the first run's write, and the index would
  // keep both: until #491's own-writes overlay, the second write is refused.
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  auto a2 = params({std::int64_t{1}, std::int64_t{1}, std::int64_t{2}, bytes("x"), std::int64_t{0}});
  bc_ctx_begin(f.cx, &a2, {});
  bc_ctx_run(f.cx, update_w, &ref);  // a = 2, moving its w_a entry
  REQUIRE(bc_error(f.cx) == BC_OK);
  CHECK(bc_ctx_affected(f.cx) == 1);
  bc_ctx_run(f.cx, update_w, &ref);  // the same row again
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  CHECK(bc_ctx_affected(f.cx) == -1);  // the failed run's count, not the first run's
  CHECK(bc_ctx_commit(f.cx, false) == BC_FAILED);
  bc_ctx_reset(f.cx);
  // Nothing reached the engine: the row and every index as before.
  check_indexes_exact(f);
  Bytes key, row;
  bytecask::sql::key_put_prefix(key, bytecask::sql::kNsRow, kW);
  bytecask::sql::key_put_i64(key, 1, {PhysType::I64});
  REQUIRE(f.db->get({}, key, row));
  const auto& w = *f.cat().table({kPublicSchema, "w"});
  CHECK(bytecask::sql::row_column(row, *w.layout.find(kA)).i64() == 1);
  CHECK(count_entries(*f.db, bytecask::sql::kNsIndex, kWA) == 1);
  // A duplicate key across two runs is still a duplicate.
  auto dup = params({std::int64_t{2}, std::int64_t{2}, bytes("y"), std::int64_t{0}});
  bc_ctx_begin(f.cx, &dup, {});
  bc_ctx_run(f.cx, insert_w, &ref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  bc_ctx_run(f.cx, insert_w, &ref);
  CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
  CHECK(bc_error_detail(f.cx) == unique_on(kW));
  bc_ctx_reset(f.cx);
}

namespace {

std::uint32_t g_arbiter = 0;

// INSERT INTO w VALUES ($1, $2, $3, $4) ON CONFLICT (g_arbiter's) DO NOTHING
void insert_w_on_conflict(bc_ctx* cx) {
  ++g_runs;
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_param(cx, r, kA, 1);
  bc_row_set_param(cx, r, kB, 2);
  bc_row_set_param(cx, r, kC, 3);
  bc_emit_count(cx, bc_insert_on_conflict(cx, kW, bc_row_end(cx, r), g_arbiter, 0) ? 1 : 0);
}

// INSERT INTO w (id, b, c) VALUES ($1, $2, 0), ($3, $4, 0) ON CONFLICT … DO NOTHING
void insert_two_on_conflict(bc_ctx* cx) {
  int64_t n = 0;
  for (uint32_t p = 0; p < 4; p += 2) {
    bc_row r = bc_row_begin(cx, kW);
    bc_row_set_param(cx, r, kId, p);
    bc_row_set_param(cx, r, kB, p + 1);
    bc_row_set_i64(cx, r, kC, 0);
    if (bc_insert_on_conflict(cx, kW, bc_row_end(cx, r), g_arbiter, 0)) ++n;
  }
  bc_emit_count(cx, n);
}

// DELETE FROM w WHERE id = $1, then INSERT INTO w (id, c) VALUES ($1, 0) ON
// CONFLICT (id) DO NOTHING: the key it vacated takes the row.
void delete_then_insert_on_conflict(bc_ctx* cx) {
  bool found = false;
  bc_view old = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  if (found) bc_delete(cx, kW, old);
  bc_row r = bc_row_begin(cx, kW);
  bc_row_set_param(cx, r, kId, 0);
  bc_row_set_i64(cx, r, kC, 0);
  bc_emit_count(cx, bc_insert_on_conflict(cx, kW, bc_row_end(cx, r), kW, 0) ? 1 : 0);
}

}  // namespace

TEST_CASE("plan writes: bc_insert_on_conflict skips a row whose arbiter key is taken and checks the other keys",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  auto skipped = [&](std::uint32_t arbiter, std::vector<bc_value> p) {
    g_arbiter = arbiter;
    g_runs = 0;
    REQUIRE(run(f, insert_w_on_conflict, std::move(p), {}, 3) == BC_COMMITTED);
    CHECK(g_runs == 1);
    CHECK(bc_ctx_affected(f.cx) == 0);
  };
  auto refused = [&](std::uint32_t arbiter, std::vector<bc_value> p, std::uint32_t detail) {
    g_arbiter = arbiter;
    g_runs = 0;
    CHECK(run(f, insert_w_on_conflict, std::move(p), {}, 3) == BC_FAILED);
    CHECK(g_runs == 1);
    CHECK(bc_error(f.cx) == BC_E_CONSTRAINT);
    CHECK(bc_error_detail(f.cx) == detail);
  };
  // The primary key as the arbiter: its duplicate is skipped, another unique
  // index's is still 23505.
  skipped(kW, {std::int64_t{1}, std::int64_t{2}, bytes("y"), std::int64_t{0}});
  refused(kW, {std::int64_t{2}, std::int64_t{2}, bytes("x"), std::int64_t{0}}, unique_on(kWB));
  // A unique index as the arbiter, a DESC part and a two-part one; then the primary key is the other.
  skipped(kWB, {std::int64_t{2}, std::int64_t{2}, bytes("x"), std::int64_t{0}});
  skipped(kWCA, {std::int64_t{2}, std::int64_t{1}, bytes("z"), std::int64_t{0}});
  refused(kWB, {std::int64_t{1}, std::int64_t{2}, bytes("y"), std::int64_t{0}}, unique_on(kW));
  // Any unique key.
  skipped(BC_ARBITER_ANY, {std::int64_t{1}, std::int64_t{2}, bytes("y"), std::int64_t{0}});
  skipped(BC_ARBITER_ANY, {std::int64_t{2}, std::int64_t{2}, bytes("x"), std::int64_t{0}});
  skipped(BC_ARBITER_ANY, {std::int64_t{2}, std::int64_t{1}, bytes("z"), std::int64_t{0}});
  // Nulls are distinct: an arbiter entry with a null part takes the row.
  g_arbiter = kWB;
  REQUIRE(run(f, insert_w_on_conflict, {std::int64_t{2}, std::int64_t{2}, bc_value{}, std::int64_t{0}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  g_arbiter = BC_ARBITER_ANY;
  REQUIRE(run(f, insert_w_on_conflict, {std::int64_t{3}, std::int64_t{3}, bytes("z"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  // An arbiter that is no unique key of the table is a plan bug.
  g_arbiter = kWA;
  CHECK(run(f, insert_w_on_conflict, {std::int64_t{4}, std::int64_t{4}, bytes("w"), std::int64_t{0}}) == BC_FAILED);
  CHECK(bc_error(f.cx) == BC_E_HANDLE);
  // NOT NULL is checked first: its error is sticky, and nothing is skipped or written.
  g_arbiter = kW;
  CHECK(run(f, insert_w_on_conflict, {std::int64_t{1}, std::int64_t{1}, bytes("x"), bc_value{}}) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == not_null_on(kW));
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 3);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: bc_insert_on_conflict skips a key the execution wrote and takes one it vacated",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  g_arbiter = kW;
  REQUIRE(run(f, insert_two_on_conflict, {std::int64_t{1}, bytes("x"), std::int64_t{1}, bytes("y")}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  g_arbiter = kWB;
  REQUIRE(run(f, insert_two_on_conflict, {std::int64_t{2}, bytes("z"), std::int64_t{3}, bytes("z")}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  // The second row's primary key, not its arbiter, is the first row's: 23505.
  CHECK(run(f, insert_two_on_conflict, {std::int64_t{4}, bytes("p"), std::int64_t{4}, bytes("q")}) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(kW));
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  REQUIRE(run(f, delete_then_insert_on_conflict, {std::int64_t{1}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: an arbiter key a concurrent commit took is a conflict, and the retry skips the row",
          "[sql][algebra][writes]") {
  // The arbiter key pushes no insert claim: the commit is BC_CONFLICT, never
  // BC_C_UNIQUE, and an autocommit retry reads the row and skips it.
  Fixture f;
  create_w(f);
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  auto* other = bc_ctx_new(&f.bdb, &f.bcat);
  REQUIRE(other != nullptr);
  auto race = [&](std::uint32_t arbiter, std::vector<bc_value> mine, std::vector<bc_value> theirs) {
    g_arbiter = arbiter;
    auto pa = params(std::move(mine));
    auto pb = params(std::move(theirs));
    bc_ctx_begin(f.cx, &pa, {});
    bc_ctx_run(f.cx, insert_w_on_conflict, &ref);
    REQUIRE(bc_error(f.cx) == BC_OK);
    CHECK(bc_ctx_affected(f.cx) == 1);
    CHECK(bc_execute(other, insert_w, &ref, &pb, {}, false, 0) == BC_COMMITTED);
    CHECK(bc_ctx_commit(f.cx, false) == BC_CONFLICT);
    bc_ctx_reset(f.cx);
    g_runs = 0;
    CHECK(bc_execute(f.cx, insert_w_on_conflict, &ref, &pa, {}, false, 3) == BC_COMMITTED);
    CHECK(g_runs == 1);
    CHECK(bc_ctx_affected(f.cx) == 0);
  };
  SECTION("the primary key") {
    race(kW, {std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{0}},
         {std::int64_t{1}, std::int64_t{2}, bytes("b"), std::int64_t{1}});
  }
  SECTION("a unique index, under another primary key") {
    race(kWB, {std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{0}},
         {std::int64_t{2}, std::int64_t{2}, bytes("a"), std::int64_t{1}});
  }
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  bc_ctx_free(other);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: every unique key over the arbiter's columns is an arbiter, and its race a conflict",
          "[sql][algebra][writes]") {
  // A key a commit took after the transaction's snapshot, before its
  // statement ran: a unique key over the arbiter's columns takes no insert
  // claim either, so the commit is BC_CONFLICT, never BC_C_UNIQUE on it.
  Fixture f;
  create_w(f);
  auto race = [&](std::uint32_t arbiter, std::vector<bc_value> mine, std::vector<bc_value> theirs) {
    SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
    auto ref = sr.get();
    auto* other = bc_ctx_new(&f.bdb, &f.bcat);
    REQUIRE(other != nullptr);
    g_arbiter = arbiter;
    auto pa = params(std::move(mine));
    auto pb = params(std::move(theirs));
    // A transaction's commit tells a duplicate (BC_FAILED, BC_C_UNIQUE)
    // from a conflict.
    auto* txn = bc_txn_new(&f.bdb, &f.bcat, 64u << 20, BC_ISOLATION_SNAPSHOT, false);
    REQUIRE(txn != nullptr);
    bc_ctx_begin_txn(f.cx, txn, &pa, {});
    CHECK(bc_execute(other, insert_w, &ref, &pb, {}, false, 0) == BC_COMMITTED);
    bc_ctx_run(f.cx, insert_w_on_conflict, &ref);
    REQUIRE(bc_error(f.cx) == BC_OK);
    CHECK(bc_ctx_affected(f.cx) == 1);
    REQUIRE(bc_txn_add(f.cx));
    bc_ctx_reset(f.cx);
    CHECK(bc_txn_commit(txn, false) == BC_CONFLICT);
    CHECK(bc_txn_error(txn) == BC_OK);
    bc_txn_free(txn);
    g_runs = 0;
    CHECK(bc_execute(f.cx, insert_w_on_conflict, &ref, &pa, {}, false, 3) == BC_COMMITTED);
    CHECK(g_runs == 1);
    CHECK(bc_ctx_affected(f.cx) == 0);
    bc_ctx_free(other);
  };
  SECTION("a unique index beside another over the same columns") {
    // w_ac (a, c) beside w_ca (c, a DESC): naming w_ca arbitrates both.
    f.ddl(bytecask::sql::CreateIndexDdl{"w_ac", {kPublicSchema, "w"}, {{"a"}, {"c"}}, true});
    race(kWCA, {std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{0}},
         {std::int64_t{2}, std::int64_t{1}, bytes("b"), std::int64_t{0}});
  }
  SECTION("the primary key beside a unique index over its column") {
    f.ddl(bytecask::sql::CreateIndexDdl{"w_id", {kPublicSchema, "w"}, {{"id"}}, true});
    race(kW, {std::int64_t{1}, std::int64_t{1}, bytes("a"), std::int64_t{0}},
         {std::int64_t{1}, std::int64_t{2}, bytes("b"), std::int64_t{1}});
  }
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  check_indexes_exact(f);
}

namespace {

// INSERT INTO w VALUES ($1, $2, $3, $4) ON CONFLICT (g_arbiter's) DO UPDATE
// SET c = w.c + 1, as codegen writes it; `times` proposes the row that often.
void upsert_w_n(bc_ctx* cx, int times) {
  ++g_runs;
  int64_t n = 0;
  for (int i = 0; i < times; ++i) {
    bc_row r = bc_row_begin(cx, kW);
    bc_row_set_param(cx, r, kId, 0);
    bc_row_set_param(cx, r, kA, 1);
    bc_row_set_param(cx, r, kB, 2);
    bc_row_set_param(cx, r, kC, 3);
    bc_view old = bc_empty(cx);
    if (!bc_insert_or_existing(cx, kW, bc_row_end(cx, r), g_arbiter, 0, &old)) {
      bc_row u = bc_row_from(cx, kW, old);
      bc_row_set_i64(cx, u, kC, bc_add(cx, bc_col_i64(cx, old, kC), 1));
      bc_update(cx, kW, old, bc_row_end(cx, u), 0, 0);
    }
    ++n;
  }
  bc_emit_count(cx, n);
}
void upsert_w(bc_ctx* cx) { upsert_w_n(cx, 1); }
void upsert_w_twice(bc_ctx* cx) { upsert_w_n(cx, 2); }

// The c of row $1 of w, as the count.
void c_of_w(bc_ctx* cx) {
  bool found = false;
  bc_view row = bc_get(cx, bc_key_params(cx, kW, 0, 1), &found);
  bc_emit_count(cx, found ? bc_col_i64(cx, row, kC) : -1);
}

auto c_of(Fixture& f, std::int64_t id) -> std::int64_t {
  REQUIRE(run(f, c_of_w, {id}) == BC_COMMITTED);
  return bc_ctx_affected(f.cx);
}

}  // namespace

TEST_CASE("plan writes: bc_insert_or_existing inserts a free row and gives the row that holds a taken key",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  g_arbiter = kW;
  REQUIRE(run(f, upsert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(c_of(f, 1) == 0);
  // The primary key taken: the row there is updated.
  REQUIRE(run(f, upsert_w, {std::int64_t{1}, std::int64_t{5}, bytes("q"), std::int64_t{7}}) == BC_COMMITTED);
  CHECK(bc_ctx_affected(f.cx) == 1);
  CHECK(c_of(f, 1) == 1);
  // A unique index's key taken under another primary key: its holder, row 1, is updated.
  g_arbiter = kWB;
  REQUIRE(run(f, upsert_w, {std::int64_t{9}, std::int64_t{9}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(c_of(f, 1) == 2);
  CHECK(c_of(f, 9) == -1);
  g_arbiter = BC_ARBITER_ANY;
  REQUIRE(run(f, upsert_w, {std::int64_t{9}, std::int64_t{9}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(c_of(f, 1) == 3);
  // A free key under every arbiter is inserted; another unique key's duplicate is still 23505.
  REQUIRE(run(f, upsert_w, {std::int64_t{2}, std::int64_t{2}, bytes("y"), std::int64_t{0}}) == BC_COMMITTED);
  CHECK(c_of(f, 2) == 0);
  g_arbiter = kW;
  CHECK(run(f, upsert_w, {std::int64_t{3}, std::int64_t{3}, bytes("y"), std::int64_t{0}}) == BC_FAILED);
  CHECK(bc_error_detail(f.cx) == unique_on(kWB));
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 2);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: bc_insert_or_existing refuses a row the execution wrote with BC_E_CARDINALITY",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  for (auto arbiter : {kW, kWB, BC_ARBITER_ANY}) {
    g_arbiter = arbiter;
    // Inserted, then hit: 21000, and nothing is written.
    CHECK(run(f, upsert_w_twice, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_CARDINALITY);
    CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 0);
  }
  // Updated, then hit.
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  for (auto arbiter : {kW, kWB}) {
    g_arbiter = arbiter;
    CHECK(run(f, upsert_w_twice, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_FAILED);
    CHECK(bc_error(f.cx) == BC_E_CARDINALITY);
  }
  CHECK(c_of(f, 1) == 0);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: a holder a concurrent commit changes is a conflict, and the retry updates the row as committed",
          "[sql][algebra][writes]") {
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  auto* other = bc_ctx_new(&f.bdb, &f.bcat);
  REQUIRE(other != nullptr);
  g_arbiter = kWB;
  auto pa = params({std::int64_t{5}, std::int64_t{5}, bytes("x"), std::int64_t{0}});
  bc_ctx_begin(f.cx, &pa, {});
  bc_ctx_run(f.cx, upsert_w, &ref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  // Their UPDATE of the holder commits first: c = 10.
  auto pb = params({std::int64_t{1}, std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{10}});
  CHECK(bc_execute(other, update_w, &ref, &pb, {}, false, 0) == BC_COMMITTED);
  CHECK(bc_ctx_commit(f.cx, false) == BC_CONFLICT);
  bc_ctx_reset(f.cx);
  g_runs = 0;
  CHECK(bc_execute(f.cx, upsert_w, &ref, &pa, {}, false, 3) == BC_COMMITTED);
  CHECK(g_runs == 1);
  CHECK(c_of(f, 1) == 11);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 1);
  bc_ctx_free(other);
  check_indexes_exact(f);
}

TEST_CASE("plan writes: a conflicting row a concurrent commit deletes is still skipped (a known difference)",
          "[sql][algebra][writes]") {
  // The owner's decision: the check reads the snapshot and guards nothing,
  // so the skip stands; PostgreSQL (READ COMMITTED and REPEATABLE READ)
  // would insert the row.
  Fixture f;
  create_w(f);
  REQUIRE(run(f, insert_w, {std::int64_t{1}, std::int64_t{1}, bytes("x"), std::int64_t{0}}) == BC_COMMITTED);
  SchemaRef sr{all_objects(f.cat()), all_tables(f.cat()), all_cols(f.cat()), {}, f.cat().version()};
  auto ref = sr.get();
  auto* other = bc_ctx_new(&f.bdb, &f.bcat);
  REQUIRE(other != nullptr);
  g_arbiter = kW;
  auto pa = params({std::int64_t{1}, std::int64_t{2}, bytes("y"), std::int64_t{0}});
  auto pb = params({std::int64_t{1}});
  bc_ctx_begin(f.cx, &pa, {});
  bc_ctx_run(f.cx, insert_w_on_conflict, &ref);
  REQUIRE(bc_error(f.cx) == BC_OK);
  CHECK(bc_ctx_affected(f.cx) == 0);
  CHECK(bc_execute(other, delete_w, &ref, &pb, {}, false, 0) == BC_COMMITTED);
  CHECK(bc_ctx_commit(f.cx, false) == BC_COMMITTED);
  bc_ctx_reset(f.cx);
  CHECK(count_entries(*f.db, bytecask::sql::kNsRow, kW) == 0);
  bc_ctx_free(other);
}
