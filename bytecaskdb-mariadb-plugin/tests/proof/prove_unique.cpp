// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 Gustavo Amigo
//
// prove_unique.cpp — a unique index holds one row per value, whatever
// commits at the same time, and a row refused as a duplicate leaves nothing
// in the transaction (INSERT IGNORE and UPDATE IGNORE commit what is there).

#include "harness.h"
#include "bytecask_view.h"
#include "key_encoding.h"

#include <catch2/catch_test_macros.hpp>

using namespace bytecaskdb;
using namespace bytecaskdb::testing;

namespace {

// Three columns, PK on the first, a unique index on each of the others.
TableSpec two_unique() {
  TableSpec spec;
  spec.num_int_columns = 3;
  spec.secondary_indexes.push_back(IndexSpec{1, 1, true, {1}});
  spec.secondary_indexes.push_back(IndexSpec{2, 1, true, {2}});
  return spec;
}

// Commits the entry another transaction would write to index 1 for a row
// with this primary key and unique value, outside the harness's transaction.
void commit_other_entry(PluginTestHarness &h, int32_t pk, int32_t value) {
  auto key = index_id_prefix(h.table_id(), 1);
  const auto encoded = h.pk_key({value});
  const auto suffix = h.pk_key({pk});
  key.insert(key.end(), encoded.begin() + 5, encoded.end());
  key.insert(key.end(), suffix.begin() + 5, suffix.end());
  h.db().put({}, as_view(key), {});
}

}  // namespace

TEST_CASE("P-UNIQUE-1: a unique value committed since the snapshot is a conflict",
          "[proof][unique]") {
  PluginTestHarness h{two_unique()};
  REQUIRE(h.insert_row({9, 90, 900}) == 0);
  REQUIRE(h.commit() == 0);
  int want = 0;
  SECTION("INSERT of the same value") {
    REQUIRE(h.insert_row({1, 5, 1}) == 0);
    commit_other_entry(h, 2, 5);
    want = HA_ERR_LOCK_DEADLOCK;
  }
  SECTION("UPDATE to the same value") {
    REQUIRE(h.update_row({9, 90, 900}, {9, 5, 900}) == 0);
    commit_other_entry(h, 2, 5);
    want = HA_ERR_LOCK_DEADLOCK;
  }
  SECTION("INSERT of another value") {
    REQUIRE(h.insert_row({1, 5, 1}) == 0);
    commit_other_entry(h, 2, 6);
  }
  CHECK(h.commit() == want);
}

TEST_CASE("P-UNIQUE-2: a row refused as a duplicate leaves nothing buffered",
          "[proof][unique]") {
  PluginTestHarness h{two_unique()};
  REQUIRE(h.insert_row({1, 10, 100}) == 0);
  REQUIRE(h.insert_row({2, 20, 200}) == 0);
  REQUIRE(h.commit() == 0);
  SECTION("UPDATE of the primary key") {
    CHECK(h.update_row({1, 10, 100}, {2, 11, 101}) == HA_ERR_FOUND_DUPP_KEY);
  }
  SECTION("UPDATE refused by the last index") {
    CHECK(h.update_row({1, 10, 100}, {1, 11, 200}) == HA_ERR_FOUND_DUPP_KEY);
  }
  SECTION("INSERT refused by the last index") {
    CHECK(h.insert_row({3, 30, 200}) == HA_ERR_FOUND_DUPP_KEY);
  }
  CHECK_FALSE(h.txn().has_buffered_writes());
}

TEST_CASE("P-UNIQUE-3: a row a bulk copy refuses does not hold its values",
          "[proof][unique][bulk]") {
  PluginTestHarness h{two_unique()};
  h.txn().begin_bulk_copy(1 << 20);
  CHECK(h.insert_row({1, 1, 1}) == 0);
  CHECK(h.insert_row({2, 2, 1}) == HA_ERR_FOUND_DUPP_KEY);
  CHECK(h.insert_row({3, 2, 3}) == 0);
  CHECK(h.handler().end_bulk_insert() == 0);
}
