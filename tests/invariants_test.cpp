// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Tests for the invariant-checking helpers (Phase 2 of correctness validation).

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <system_error>

#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif
#include <catch2/catch_test_macros.hpp>

import bytecask;

#include "proof/invariants.h"

namespace {

using bytecask::testing::assert_consistent;
using bytecask::testing::assert_delta;
using bytecask::testing::assert_recoverable;
using bytecask::testing::assert_resumable;
using bytecask::testing::capture_baseline;
using bytecask::testing::ExpectedDelta;
using bytecask::testing::to_bytes;
using bytecask::testing::write_open_marker;

// Temporary directory RAII helper (same pattern as bytecask_test.cpp).
struct TempDir {
  std::filesystem::path path;

  TempDir()
      : path{std::filesystem::temp_directory_path() /
             std::format(
                 "inv_test_{}_{}",
                 std::chrono::system_clock::now().time_since_epoch().count(),
                 next_id())} {
    std::filesystem::create_directories(path);
  }

  ~TempDir() { std::filesystem::remove_all(path); }

 private:
  static auto next_id() -> unsigned {
    static unsigned counter = 0;
    return counter++;
  }
};

} // namespace

// ---------------------------------------------------------------------------
// assert_consistent tests
// ---------------------------------------------------------------------------

TEST_CASE("assert_consistent on empty DB", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  assert_consistent(db);
}

TEST_CASE("assert_consistent on populated DB", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  db.put({}, to_bytes("b"), to_bytes("2"));
  db.put({}, to_bytes("c"), to_bytes("3"));
  db.put({}, to_bytes("d"), to_bytes("4"));
  db.put({}, to_bytes("e"), to_bytes("5"));
  assert_consistent(db);
}

TEST_CASE("assert_consistent after deletes", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  db.put({}, to_bytes("b"), to_bytes("2"));
  db.put({}, to_bytes("c"), to_bytes("3"));
  (void)db.del({}, to_bytes("b"));
  assert_consistent(db);
}

TEST_CASE("assert_consistent after overwrites", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("k"), to_bytes("v1"));
  db.put({}, to_bytes("k"), to_bytes("v2_longer"));
  assert_consistent(db);
}

TEST_CASE("assert_consistent after batch", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  bytecask::WritePlan plan;
  plan.put(to_bytes("x"), to_bytes("10"));
  plan.put(to_bytes("y"), to_bytes("20"));
  plan.put(to_bytes("z"), to_bytes("30"));
  (void)db.apply_batch({}, std::move(plan));
  assert_consistent(db);
}

// ---------------------------------------------------------------------------
// assert_delta tests
// ---------------------------------------------------------------------------

TEST_CASE("assert_delta on successful single put", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("pre"), to_bytes("existing"));

  auto before = capture_baseline(db);
  db.put({}, to_bytes("new_key"), to_bytes("value"));

  assert_delta(before, db, ExpectedDelta{
      .keys_added = {"new_key"},
      .keys_removed = {},
      .expected_values = {{"new_key", "value"}},
      .seq_advance = 1,
      .degraded = false,
  });
}

TEST_CASE("assert_delta on successful single delete", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("k"), to_bytes("val"));

  auto before = capture_baseline(db);
  (void)db.del({}, to_bytes("k"));

  assert_delta(before, db, ExpectedDelta{
      .keys_added = {},
      .keys_removed = {"k"},
      .expected_values = {},
      .seq_advance = 1,
      .degraded = false,
  });
}

TEST_CASE("assert_delta on successful batch", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  write_open_marker(db);

  auto before = capture_baseline(db);
  bytecask::WritePlan plan;
  plan.put(to_bytes("a"), to_bytes("1"));
  plan.put(to_bytes("b"), to_bytes("2"));
  (void)db.apply_batch({}, std::move(plan));

  // 2 puts + BulkBegin + BulkEnd = 4 sequence slots
  assert_delta(before, db, ExpectedDelta{
      .keys_added = {"a", "b"},
      .keys_removed = {},
      .expected_values = {{"a", "1"}, {"b", "2"}},
      .seq_advance = 4,
      .degraded = false,
  });
}

TEST_CASE("assert_delta detects degraded", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({.sync = false}, to_bytes("pre"), to_bytes("existing"));

  auto before = capture_baseline(db);

  // Mid-batch append failure: fi{2} fires on the 3rd checkpoint (op2 in the
  // 2-op batch), after BulkBegin and op1 have already reached disk. The engine
  // degrades; next_seq stays at the pre-failure value (resume() re-derives it).
  {
    bytecask::testing::ScopedFaultInjector fi{2};
    bytecask::WritePlan plan;
    plan.put(to_bytes("a"), to_bytes("v1"));
    plan.put(to_bytes("b"), to_bytes("v2"));
    REQUIRE_THROWS_AS(db.apply_batch({.sync = false}, std::move(plan)),
                      std::system_error);
  }

  assert_delta(before, db, ExpectedDelta{
      .keys_added = {},
      .keys_removed = {},
      .expected_values = {},
      .seq_advance = 0,
      .degraded = true,
  });
  assert_resumable(db);
}

// ---------------------------------------------------------------------------
// assert_recoverable tests
// ---------------------------------------------------------------------------

TEST_CASE("assert_recoverable after successful write", "[invariants]") {
  TempDir td;
  auto dir = td.path / "db";

  bytecask::testing::Baseline before;
  {
    auto db = bytecask::DB::open(dir);
    db.put({.sync = true}, to_bytes("pre"), to_bytes("existing"));
    before = capture_baseline(db);
    db.put({.sync = true}, to_bytes("new_key"), to_bytes("value"));
  } // DB closes, hints flushed

  assert_recoverable(dir, before, ExpectedDelta{
      .keys_added = {"new_key"},
      .keys_removed = {},
      .expected_values = {{"new_key", "value"}},
      .seq_advance = 1,
      .degraded = false,
  });
}

TEST_CASE("assert_recoverable when transition not persisted",
          "[invariants]") {
  TempDir td;
  auto dir = td.path / "db";

  bytecask::testing::Baseline before;
  {
    auto db = bytecask::DB::open(dir);
    db.put({.sync = true}, to_bytes("pre"), to_bytes("existing"));
    before = capture_baseline(db);

    // Class B1: append fails before any bytes are written.
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_append"};
      REQUIRE_THROWS_AS(
          db.put({.sync = false}, to_bytes("new"), to_bytes("val")),
          std::system_error);
    }
  } // DB closes

  assert_recoverable(dir, before, ExpectedDelta{
      .keys_added = {},
      .keys_removed = {},
      .expected_values = {},
      .seq_advance = 0,
      .degraded = false,
  });
}

// ---------------------------------------------------------------------------
// capture_baseline test
// ---------------------------------------------------------------------------

TEST_CASE("capture_baseline captures correct state", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  db.put({}, to_bytes("b"), to_bytes("2"));

  auto bl = capture_baseline(db);
  CHECK(bl.key_values.size() == 2);
  CHECK(bl.key_values.contains("a"));
  CHECK(bl.key_values.contains("b"));
  CHECK(bytecask::testing::to_string(bl.key_values.at("a")) == "1");
  CHECK(bytecask::testing::to_string(bl.key_values.at("b")) == "2");
  CHECK(bl.next_seq == db.engine_state()->next_seq);
}

// ---------------------------------------------------------------------------
// validate_state_consistency tests
// ---------------------------------------------------------------------------

TEST_CASE("validate_state_consistency passes on valid state", "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  db.put({}, to_bytes("b"), to_bytes("2"));
  auto state = db.engine_state();
  REQUIRE_NOTHROW(db.test_validate_state_consistency(*state));
}

TEST_CASE("validate_state_consistency throws on regressed next_seq",
          "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  auto state = db.engine_state();

  // next_seq moved back onto the last key's sequence. It stays above the
  // change marker, so the key directory check is the one that fires.
  auto bad = *state;
  bad.next_seq = state->next_seq - 1;
  try {
    db.test_validate_state_consistency(bad);
    FAIL("a next_seq at the last key's sequence passed");
  } catch (const std::runtime_error &e) {
    CHECK(std::string_view{e.what()}.find("max key_dir sequence") !=
          std::string_view::npos);
  }
}

TEST_CASE("validate_state_consistency throws on dangling file ref",
          "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  auto state = db.engine_state();

  // Construct a bad state: remove the active file from the registry
  // but keep key_dir pointing to it. We clear the active_file_id to
  // a non-existent file to trigger the "active file missing" check.
  auto bad = *state;
  bad.active_file_id = 999;
  REQUIRE_THROWS_AS(db.test_validate_state_consistency(bad),
                    std::runtime_error);
}

TEST_CASE("validate_state_consistency throws on live_bytes mismatch",
          "[invariants]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, to_bytes("a"), to_bytes("1"));
  auto state = db.engine_state();

  // Corrupt live_bytes in file_stats.
  auto bad = *state;
  auto fstats_t = bad.file_stats.transient();
  auto fs = *fstats_t.get(*bad.active_file_id);
  fs.live_bytes = 999999;
  fstats_t.set(*bad.active_file_id, fs);
  bad.file_stats = std::move(fstats_t).persistent();
  REQUIRE_THROWS_AS(db.test_validate_state_consistency(bad),
                    std::runtime_error);
}

// Sets DB::test_before_validate_ for one scope.
struct BreakRecoveredState {
  explicit BreakRecoveredState(void (*fn)(bytecask::EngineState &)) {
    bytecask::DB::test_before_validate_ = fn;
  }
  BreakRecoveredState(const BreakRecoveredState &) = delete;
  auto operator=(const BreakRecoveredState &) -> BreakRecoveredState & = delete;
  ~BreakRecoveredState() { bytecask::DB::test_before_validate_ = nullptr; }
};

// A file of a recovered state, which has no active one.
auto recovered_file(const bytecask::EngineState &s) -> std::uint32_t {
  return (*s.files.begin()).first;
}

// Rewrites a recovered file's sequence bounds.
void set_file_bounds(bytecask::EngineState &s, std::uint64_t min_seq,
                       std::uint64_t max_seq) {
  auto stats = s.file_stats.transient();
  auto fs = *stats.get(recovered_file(s));
  fs.min_sequence = min_seq;
  fs.max_sequence = max_seq;
  stats.set(recovered_file(s), fs);
  s.file_stats = std::move(stats).persistent();
}

TEST_CASE("open and resume() refuse a recovered state that fails the "
          "consistency checks",
          "[invariants][recovery][resume]") {
  // No damaged directory or I/O fault produces these states: open and
  // resume() build them from what they read. The hook breaks the state
  // between that and the check, so the check is reached through its real
  // callers.
  void (*breaker)(bytecask::EngineState &) = nullptr;
  std::string reason;
  SECTION("active file not registered") {
    breaker = [](bytecask::EngineState &s) { s.active_file_id = 999; };
    reason = "not in files registry";
  }
  SECTION("owes an fdatasync") {
    breaker = [](bytecask::EngineState &s) {
      s.sync_requested_seq = s.durable_seq + 1;
    };
    reason = "sync_requested_seq";
  }
  SECTION("a file without stats") {
    breaker = [](bytecask::EngineState &s) {
      auto stats = s.file_stats.transient();
      stats.erase(recovered_file(s));
      s.file_stats = std::move(stats).persistent();
    };
    reason = "missing from file_stats";
  }
  SECTION("sequence bounds with one of them zero") {
    breaker = [](bytecask::EngineState &s) { set_file_bounds(s, 0, 5); };
    reason = "one is zero";
  }
  SECTION("min_sequence above max_sequence") {
    breaker = [](bytecask::EngineState &s) { set_file_bounds(s, 7, 5); };
    reason = "min_sequence 7 > max_sequence 5";
  }

  TempDir td;
  const auto dir = td.path / "db";
  {
    auto db = bytecask::DB::open(dir);
    db.put({}, to_bytes("k"), to_bytes("v"));
    db.close();
  }

  // open throws, hands out no DB, and releases the directory.
  {
    BreakRecoveredState broken{breaker};
    try {
      auto db = bytecask::DB::open(dir);
      FAIL("open accepted a state that fails the consistency checks");
    } catch (const std::runtime_error &e) {
      CHECK(std::string{e.what()}.find(reason) != std::string::npos);
    }
  }
  auto db = bytecask::DB::open(dir);
  REQUIRE(db.contains_key({}, to_bytes("k")));

  // resume() throws and the engine stays degraded. A published state that
  // owes an fdatasync is refused, which degrades the engine.
  auto owes = std::make_shared<bytecask::EngineState>(*db.engine_state());
  owes->sync_requested_seq = owes->durable_seq + 1;
  db.test_publish(owes);
  REQUIRE(db.is_degraded());
  {
    BreakRecoveredState broken{breaker};
    try {
      db.resume();
      FAIL("resume() accepted a state that fails the consistency checks");
    } catch (const std::runtime_error &e) {
      CHECK(std::string{e.what()}.find(reason) != std::string::npos);
    }
    CHECK(db.is_degraded());
    CHECK_THROWS_AS(db.put({}, to_bytes("k2"), to_bytes("v")),
                    bytecask::DbDegraded);
  }
  REQUIRE_NOTHROW(db.resume());
  CHECK_FALSE(db.is_degraded());
  db.put({.sync = true}, to_bytes("k2"), to_bytes("v"));
  CHECK(db.contains_key({}, to_bytes("k")));
}
