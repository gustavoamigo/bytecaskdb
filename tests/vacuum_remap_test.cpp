// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Vacuum moves a compacted file's keys to the copy in steps, with writes,
// reads, barriers and failures between them. The contract rows are in
// CONTRACT.md, `vacuum`; the steps are in docs/bytecask_design.md, *Moving
// the keys in steps*.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include "fault_injector.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

import bytecask;
import bytecask.data_entry;
import bytecask.types;

#include "proof/invariants.h"
#include "sweep_operations.h"

namespace {

using namespace bytecask;
using bytecask::testing::assert_consistent;
using bytecask::testing::key_values;
using bytecask::testing::ScopedFaultInjector;
using bytecask::testing::ScopedPageCacheModel;
using bytecask::testing::to_bytes;
using bytecask::testing::to_string;
using bytecask::testing::sweep_ops::bytes;
using bytecask::testing::sweep_ops::KeyValues;
using bytecask::testing::sweep_ops::seal_open_marker;
using bytecask::testing::sweep_ops::TempDir;

struct StepStopped : std::runtime_error {
  StepStopped() : std::runtime_error{"stopped between two steps"} {}
};

constexpr int kKeys = 12;
auto key_at(int i) -> std::string { return std::format("k{:02d}", i); }

// One sealed file: kKeys live keys and a dead value of each, a batch among
// them. The open's change marker is sealed in a file of its own.
void seed_file(DB &db) {
  seal_open_marker(db);
  for (const auto *v : {"old", "new"}) {
    for (int i = 0; i < kKeys - 2; ++i) {
      db.put({.sync = false}, to_bytes(key_at(i)), to_bytes(v));
    }
    WritePlan plan;
    for (int i = kKeys - 2; i < kKeys; ++i) {
      plan.put(to_bytes(key_at(i)), to_bytes(v));
    }
    REQUIRE(db.apply_batch({.sync = false}, std::move(plan)));
  }
  (void)db.create_manifest();
}

auto vacuum(DB &db) -> bool {
  return db.vacuum({.fragmentation_threshold = 0.0});
}

auto keys_moved(const DB &db) -> std::optional<std::uint64_t> {
  const auto s = db.engine_state();
  if (!s->vacuum_copy) return std::nullopt;
  return s->vacuum_copy->keys_moved;
}

auto data_files(const std::filesystem::path &dir)
    -> std::set<std::filesystem::path> {
  std::set<std::filesystem::path> out;
  for (const auto &e : std::filesystem::directory_iterator{dir}) {
    if (e.path().extension() == ".data") out.insert(e.path().filename());
  }
  return out;
}

using Stats = std::vector<std::tuple<std::uint64_t, std::uint64_t,
                                     std::uint64_t, std::uint64_t>>;
auto sorted_stats(const DB &db) -> Stats {
  Stats out;
  for (const auto &[fid, fs] : db.file_stats()) {
    if (fs.total_bytes == 0) continue;  // an active file nothing is in yet
    out.emplace_back(fs.live_bytes, fs.total_bytes, fs.min_sequence,
                     fs.max_sequence);
  }
  std::ranges::sort(out);
  return out;
}

auto stream(const DB &db, const Snapshot &snap, std::uint64_t from = 0)
    -> std::vector<DataEntry> {
  std::vector<DataEntry> out;
  for (const auto &e : db.changes_since(snap, from).entries) {
    out.push_back({e.sequence, e.entry_type, {e.key.begin(), e.key.end()},
                   {e.value.begin(), e.value.end()}});
  }
  return out;
}

void check_ascending(const std::vector<DataEntry> &entries) {
  CHECK(std::ranges::adjacent_find(entries, [](const auto &a, const auto &b) {
          return a.sequence >= b.sequence;
        }) == entries.end());
}

// Reopens copies of dir, or of what is in it now, under serial and parallel
// recovery, as a follower so that the open writes nothing.
void check_reopens(const std::filesystem::path &dir, const KeyValues &expected) {
  static int copies = 0;
  for (const unsigned threads : {1U, 3U}) {
    const auto copy =
        dir.parent_path() / std::format("reopened_{}", copies++);
    std::filesystem::copy(dir, copy,
                          std::filesystem::copy_options::recursive);
    INFO("reopened with " << threads << " recovery threads");
    auto db = bytecask::testing::open_to_check(copy,
                                               {.recovery_threads = threads});
    CHECK(key_values(db) == expected);
    assert_consistent(db);
    check_ascending(stream(db, db.snapshot()));
  }
}

// Fails the next fdatasync of a write, which degrades the engine and drops
// every version since the last publication, vacuum's steps among them.
void fail_a_flush(DB &db) {
  const ScopedFaultInjector fault{"io_data_file_sync"};
  CHECK_THROWS_AS(db.put({.sync = true}, to_bytes("lost"), to_bytes("x")),
                  std::system_error);
  CHECK(db.is_degraded());
}

} // namespace

TEST_CASE("vacuum moves keys in steps, and every state between them reads the "
          "same",
          "[vacuum][remap]") {
  const auto step = GENERATE(std::size_t{1}, std::size_t{5}, std::size_t{100});
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  const auto expected = key_values(db);
  const auto files = db.file_stats().size();
  db.test_set_vacuum_step_keys(step);

  std::size_t steps = 0;
  db.test_after_vacuum_step_ = [&] {
    ++steps;
    db.set_mode(Mode::Leader);  // a barrier: publishes the step
    CHECK(keys_moved(db) ==
          std::min<std::uint64_t>(steps * step, std::uint64_t{kKeys}));
    CHECK(db.file_stats().size() == files + 1);
    CHECK(key_values(db) == expected);
    assert_consistent(db);
  };
  REQUIRE(vacuum(db));
  db.test_after_vacuum_step_ = nullptr;

  CHECK(steps == (kKeys + step - 1) / step);
  CHECK_FALSE(keys_moved(db));
  CHECK(db.file_stats().size() == files);
  CHECK(key_values(db) == expected);
  CHECK(db.stats().at("bytecask.vacuum_longest_hold_us") > 0);
  assert_consistent(db);
  const auto stats = sorted_stats(db);
  db.close();
  auto reopened = bytecask::testing::open_to_check(dir);
  CHECK(key_values(reopened) == expected);
  CHECK(sorted_stats(reopened) == stats);
}

// Writers between steps, on keys moved and not yet moved, against a model:
// no write is undone by a later step, and none is lost.
TEST_CASE("Vacuum model-based: writes between the steps that move keys",
          "[vacuum][remap][model]") {
  std::mt19937 gen(33716);
  const auto pick = [&](int lo, int hi) {
    return std::uniform_int_distribution<int>(lo, hi)(gen);
  };
  constexpr int kModelKeys = 60;
  const auto rand_key = [&] { return key_at(pick(0, kModelKeys - 1)); };
  const auto rand_value = [&] {
    return std::string(static_cast<std::size_t>(pick(1, 120)), 'v') +
           std::to_string(pick(0, 999));
  };
  TempDir td;
  const auto dir = td.path / "db";
  KeyValues oracle;
  std::size_t steps_written_at = 0;

  for (int session = 0; session < 20; ++session) {
    INFO("session " << session);
    auto db = DB::open(dir, {.max_file_bytes = 2048,
                             .recovery_threads =
                                 static_cast<unsigned>(1 + session % 4)});
    CHECK(key_values(db) == oracle);
    db.test_set_vacuum_step_keys(static_cast<std::size_t>(pick(1, 4)));

    const auto write = [&](Snapshot *base) {
      const WriteOptions opts{.sync = pick(0, 3) == 0};
      const auto r = pick(0, 99);
      if (r < 45) {
        const auto k = rand_key();
        const auto v = rand_value();
        db.put(opts, to_bytes(k), to_bytes(v));
        oracle[k] = bytes(v);
      } else if (r < 65) {
        const auto k = rand_key();
        CHECK(db.del(opts, to_bytes(k)).has_value() == (oracle.erase(k) == 1));
      } else if (r < 70) {
        const auto lo = pick(0, kModelKeys - 4);
        const auto from = key_at(lo);
        const auto to = key_at(lo + 3);
        db.del_range(opts, to_bytes(from), to_bytes(to));
        oracle.erase(oracle.lower_bound(from), oracle.lower_bound(to));
      } else if (!base) {
        WritePlan plan;
        for (int n = pick(2, 5); n > 0; --n) {
          const auto k = rand_key();
          const auto v = rand_value();
          plan.put(to_bytes(k), to_bytes(v));
          oracle[k] = bytes(v);
        }
        REQUIRE(db.apply_batch(opts, std::move(plan)));
      } else {
        // Read before the step, written after it: a key vacuum moved in
        // between is unchanged, a key another plan wrote is a conflict.
        const auto k = rand_key();
        const auto guarded = rand_key();
        Bytes then;
        const auto had = base->get({}, to_bytes(k), then);
        Bytes guard_then;
        const auto guard_had = base->get({}, to_bytes(guarded), guard_then);
        const auto it = oracle.find(k);
        const auto g = oracle.find(guarded);
        const auto same = [&](bool was, const Bytes &v, auto found) {
          return was ? found != oracle.end() && found->second == v
                     : found == oracle.end();
        };
        const auto v = rand_value();
        WritePlan plan{base->clone()};
        plan.ensure_unchanged(to_bytes(guarded));
        if (had && pick(0, 1) == 0) {
          plan.del(to_bytes(k));
          const auto ok = db.apply_batch(opts, std::move(plan)).has_value();
          if (same(had, then, it) && same(guard_had, guard_then, g)) CHECK(ok);
          if (ok) oracle.erase(k);
        } else {
          plan.put(to_bytes(k), to_bytes(v));
          const auto ok = db.apply_batch(opts, std::move(plan)).has_value();
          // rand_value rarely repeats, so equal values are the same write
          // and the plan must hold.
          if (same(had, then, it) && same(guard_had, guard_then, g)) CHECK(ok);
          if (ok) oracle[k] = bytes(v);
        }
      }
    };

    std::optional<Snapshot> before_step;
    db.test_after_vacuum_step_ = [&] {
      if (pick(0, 2) == 0) return;
      ++steps_written_at;
      for (int n = pick(1, 3); n > 0; --n) {
        write(before_step ? &*before_step : nullptr);
      }
      if (pick(0, 3) == 0) (void)db.create_manifest();
      CHECK(key_values(db) == oracle);
      assert_consistent(db);
      before_step.emplace(db.snapshot());
    };
    for (int op = 0; op < 60; ++op) {
      write(nullptr);
      if (op % 6 == 5) {
        before_step.reset();
        (void)db.vacuum({.fragmentation_threshold = 0.2});
        CHECK_FALSE(keys_moved(db));
        CHECK(key_values(db) == oracle);
        assert_consistent(db);
      }
    }
    db.test_after_vacuum_step_ = nullptr;
    before_step.reset();
    const auto stats = sorted_stats(db);
    db.close();
    auto reopened = bytecask::testing::open_to_check(dir);
    CHECK(key_values(reopened) == oracle);
    CHECK(sorted_stats(reopened) == stats);
  }
  // The test proves nothing unless writes landed between steps.
  CHECK(steps_written_at > 100);
}

// A batch sets a pair of keys to one value. Whatever vacuum has moved, no
// reader sees one key of a batch without the other.
TEST_CASE("no reader sees half a batch while vacuum moves its keys",
          "[vacuum][remap][concurrency]") {
  TempDir td;
  auto db = DB::open(td.path / "db", {.max_file_bytes = 8192});
  db.test_set_vacuum_step_keys(1);
  constexpr int kPairs = 40;
  const auto left = [](int i) { return std::format("a{:02d}", i); };
  const auto right = [](int i) { return std::format("z{:02d}", i); };
  const auto write_pair = [&](int i, int value) {
    const auto v = std::format("{:08d}", value);
    WritePlan plan;
    plan.put(to_bytes(left(i)), to_bytes(v));
    plan.put(to_bytes(right(i)), to_bytes(v));
    REQUIRE(db.apply_batch({.sync = false}, std::move(plan)));
  };
  for (int i = 0; i < kPairs; ++i) write_pair(i, 0);

  std::atomic<bool> stop{false};
  std::atomic<int> torn{0};
  std::atomic<int> read{0};
  // std::thread, not std::jthread: libc++ 21's jthread leaves
  // __atomic_unique_lock::__set_locked_bit undefined and the MSan build fails
  // to link (llvm/llvm-project#172241).
  std::vector<std::thread> threads;
  // Stops and joins on every exit, an exception from vacuum() included:
  // destroying a joinable std::thread is std::terminate.
  struct StopAndJoin {
    std::atomic<bool> &stop;
    std::vector<std::thread> &threads;
    void operator()() {
      stop.store(true);
      for (auto &t : threads) {
        if (t.joinable()) t.join();
      }
    }
    ~StopAndJoin() { (*this)(); }
  } stop_and_join{stop, threads};
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937 gen(static_cast<unsigned>(t));
      Bytes a;
      Bytes z;
      while (!stop.load()) {
        const auto i = std::uniform_int_distribution<int>(0, kPairs - 1)(gen);
        const auto snap = db.snapshot();
        if (!snap.get({}, to_bytes(left(i)), a) ||
            !snap.get({}, to_bytes(right(i)), z) || a != z)
          torn.fetch_add(1);
        read.fetch_add(1);
      }
    });
  }
  threads.emplace_back([&] {
    std::mt19937 gen(7);
    for (int value = 1; !stop.load(); ++value) {
      const auto i = std::uniform_int_distribution<int>(0, kPairs - 1)(gen);
      const auto v = std::format("{:08d}", value);
      WritePlan plan;
      plan.put(to_bytes(left(i)), to_bytes(v));
      plan.put(to_bytes(right(i)), to_bytes(v));
      if (!db.apply_batch({.sync = false}, std::move(plan))) torn.fetch_add(1);
      std::this_thread::sleep_for(std::chrono::microseconds{100});
    }
  });
  int vacuums = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (std::chrono::steady_clock::now() < until) {
    if (db.vacuum({.fragmentation_threshold = 0.1})) ++vacuums;
  }
  stop_and_join();
  CHECK(torn.load() == 0);
  CHECK(read.load() > 0);
  CHECK(vacuums > 0);
  assert_consistent(db);
}

// The source and the copy hold the same entries. Read as the log, they must
// give each once, and a node bootstrapped from the manifest must be sent one
// of the two.
TEST_CASE("changes_since and create_manifest between the steps of a vacuum see "
          "each entry once",
          "[vacuum][remap][replication][manifest]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  db.test_set_vacuum_step_keys(3);
  const auto expected = key_values(db);
  const auto entries_before = stream(db, db.snapshot());
  const auto files_before = data_files(dir);

  std::optional<Snapshot> snap;
  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    ++steps;
    const auto manifest = db.create_manifest();
    REQUIRE(keys_moved(db));
    // With nothing written since, the manifest adds no file with entries:
    // the copy, which is on disk by now, is not in it.
    std::set<std::filesystem::path> listed;
    const auto dest = td.path / std::format("replica_{}", steps);
    std::filesystem::create_directories(dest);
    for (const auto &f : manifest.files) {
      if (std::filesystem::file_size(f.data_path) <=
          bytecask::kDataFileHeaderSize)
        continue;
      listed.insert(f.data_path.filename());
      std::filesystem::copy(f.data_path, dest / f.data_path.filename());
      std::filesystem::copy(f.hint_path, dest / f.hint_path.filename());
    }
    CHECK(std::ranges::includes(files_before, listed));
    auto replica = DB::open(dest, {.initial_mode = Mode::Follower});
    CHECK(key_values(replica) == expected);
    CHECK(data_files(dest).size() >= listed.size());

    snap.emplace(db.snapshot());
    const auto entries = stream(db, *snap);
    check_ascending(entries);
    CHECK(entries.size() == entries_before.size());
  };
  REQUIRE(vacuum(db));
  db.test_after_vacuum_step_ = nullptr;
  REQUIRE(steps == 4);
  // A snapshot from between the steps streams the same after the vacuum.
  CHECK(stream(db, *snap).size() == entries_before.size());
  check_ascending(stream(db, db.snapshot()));
}

TEST_CASE("a barrier between the steps of a vacuum loses none of them",
          "[vacuum][remap]") {
  const std::string barrier = GENERATE("set_mode", "manifest", "ingest");
  INFO(barrier);
  TempDir td;
  auto db = DB::open(td.path / "db");
  seed_file(db);
  if (barrier == "ingest") db.set_mode(Mode::Follower);
  db.test_set_vacuum_step_keys(2);
  std::uint64_t steps = 0;
  db.test_after_vacuum_step_ = [&] {
    // Steps that are lost are made again, for as long as they are lost.
    if (++steps > kKeys) throw std::runtime_error{"the steps do not add up"};
    if (barrier == "set_mode") {
      db.set_mode(Mode::Leader);
    } else if (barrier == "manifest") {
      (void)db.create_manifest();
    } else {
      const auto snap = db.snapshot();
      const auto at = snap.sequence();
      const auto key = bytes("ingested");
      const auto value = bytes(std::format("{}", steps));
      const std::vector<DataEntryView> slice{
          {at + 1, EntryType::Put, key, value}};
      db.ingest(ChangeHeader{snap.marker(), at}, slice);
    }
    CHECK(keys_moved(db) == steps * 2);
  };
  REQUIRE(vacuum(db));
  CHECK(steps == kKeys / 2);  // one pass was enough
  assert_consistent(db);
}

// CONTRACT.md, `vacuum`: a failure while keys move leaves the source and the
// copy, every key reads the same, and the next vacuum or open settles it.
TEST_CASE("a vacuum that fails while its keys move is finished by the next one, "
          "or undone by an open",
          "[vacuum][remap][recovery]") {
  const auto fail_after = GENERATE(1, 3, 6);
  INFO("stopped after step " << fail_after);
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  db.test_set_vacuum_step_keys(2);
  auto expected = key_values(db);
  const auto before = data_files(dir);
  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    if (++steps == fail_after) throw StepStopped{};
  };
  REQUIRE_THROWS_AS(vacuum(db), StepStopped);
  CHECK_FALSE(db.is_degraded());
  CHECK(key_values(db) == expected);
  CHECK(data_files(dir).size() == before.size() + 1);
  CHECK(std::ranges::includes(data_files(dir), before));

  // The engine stays usable: keys on both sides of the move are written.
  for (const int i : {0, kKeys - 1}) {
    db.put({}, to_bytes(key_at(i)), to_bytes("after"));
    expected[key_at(i)] = bytes("after");
  }
  REQUIRE(db.del({}, to_bytes(key_at(1))));
  expected.erase(key_at(1));
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  check_ascending(stream(db, db.snapshot()));

  SECTION("the next vacuum finishes it") {
    db.test_after_vacuum_step_ = nullptr;
    // A cancelled call leaves it as it is.
    const std::atomic<bool> cancel{true};
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0, .cancel = &cancel}));
    CHECK(keys_moved(db));
    // Whatever the threshold: the file was picked by the call that failed.
    CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
    CHECK_FALSE(keys_moved(db));
    CHECK_FALSE(std::ranges::includes(data_files(dir), before));
    CHECK(key_values(db) == expected);
    assert_consistent(db);
    db.close();
    check_reopens(dir, expected);
  }
  SECTION("it fails again, then finishes") {
    db.test_after_vacuum_step_ = [] { throw StepStopped{}; };
    CHECK_THROWS_AS(vacuum(db), StepStopped);
    db.test_after_vacuum_step_ = nullptr;
    CHECK(vacuum(db));
    CHECK(key_values(db) == expected);
    assert_consistent(db);
  }
  SECTION("close, then an open undoes it") {
    db.close();
    check_reopens(dir, expected);
    auto reopened = DB::open(dir);
    CHECK(std::ranges::includes(data_files(dir), before));
    CHECK(vacuum(reopened));
    CHECK(key_values(reopened) == expected);
  }
}

// A failed flush drops the versions it did not publish, and with them steps
// the vacuum has made. The source's live bytes tell the vacuum so.
TEST_CASE("a vacuum makes again the steps a failed flush dropped",
          "[vacuum][remap][degraded][resume]") {
  const auto fail_at = GENERATE(1, 4, 6);
  const auto resumed_at_once = GENERATE(true, false);
  INFO("flush fails after step " << fail_at);
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  db.test_set_vacuum_step_keys(2);
  auto expected = key_values(db);
  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    if (++steps != fail_at) return;
    fail_a_flush(db);
    if (resumed_at_once) db.resume();
  };
  if (resumed_at_once) {
    REQUIRE(vacuum(db));
    // Nothing published any step before the flush failed.
    CHECK(steps == 2 * (kKeys / 2));
  } else {
    REQUIRE_THROWS_AS(vacuum(db), DbDegraded);
    CHECK_THROWS_AS(vacuum(db), DbDegraded);
    db.resume();
    assert_consistent(db);
    REQUIRE(vacuum(db));
  }
  db.test_after_vacuum_step_ = nullptr;
  // resume() found the entry whose sync failed in the file.
  expected["lost"] = bytes("x");
  CHECK_FALSE(keys_moved(db));
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

// The steps of the call that stopped are still unpublished when the next one
// passes over the keys and finds nothing to move.
TEST_CASE("a vacuum makes again the steps of an earlier call that a failed "
          "flush dropped",
          "[vacuum][remap][degraded][resume]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  db.test_set_vacuum_step_keys(2);
  auto expected = key_values(db);
  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    if (++steps == kKeys / 2) throw StepStopped{};
  };
  REQUIRE_THROWS_AS(vacuum(db), StepStopped);
  REQUIRE_FALSE(keys_moved(db));  // none published

  steps = 0;
  db.test_after_vacuum_step_ = [&] {
    if (++steps != kKeys / 2) return;
    fail_a_flush(db);
    db.resume();
  };
  CHECK(vacuum(db));
  CHECK(steps == 2 * (kKeys / 2));
  db.test_after_vacuum_step_ = nullptr;
  expected["lost"] = bytes("x");
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

// The count goes wrong once vacuum has checked it against its scan. Vacuum
// can't tell a wrong count from a key it doesn't know of, so it gives up on
// the source and drops nothing.
TEST_CASE("a vacuum keeps its source when live bytes no key accounts for appear "
          "between its steps",
          "[vacuum][remap]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  db.test_set_vacuum_step_keys(2);
  const auto before = data_files(dir);
  std::optional<std::uint32_t> source;
  for (const auto &[fid, fs] : db.file_stats()) {
    if (fs.live_bytes == 0) continue;
    REQUIRE_FALSE(source);
    source = fid;
  }
  REQUIRE(source);

  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    if (++steps != kKeys / 2) return;
    // Publishes the steps, so the count is changed on top of them.
    db.put({.sync = true}, to_bytes("during"), to_bytes("x"));
    auto s = std::make_shared<EngineState>(*db.engine_state());
    auto stats = s->file_stats.transient();
    stats.patch(*source, {.live_added = 1});
    s->file_stats = std::move(stats).persistent();
    db.test_publish(std::move(s));
  };
  const auto expected = [&] {
    auto kv = key_values(db);
    kv["during"] = bytes("x");
    return kv;
  }();
  for (int attempt = 0; attempt < 2; ++attempt) {
    CHECK_THROWS_AS(vacuum(db), std::logic_error);
    CHECK(steps == (attempt + 1) * 2 * (kKeys / 2));  // two passes each
    CHECK(std::ranges::includes(data_files(dir), before));
    CHECK(key_values(db) == expected);
    CHECK_FALSE(db.is_degraded());
  }
  db.test_after_vacuum_step_ = nullptr;
  db.close();
  check_reopens(dir, expected);
}

// An open has no active file until something is written, so the steps are on a
// head no file stands behind when the first write comes.
TEST_CASE("the first write after an open lands between the steps of a vacuum",
          "[vacuum][remap]") {
  TempDir td;
  const auto dir = td.path / "db";
  {
    auto db = DB::open(dir);
    seed_file(db);
    db.close();
  }
  auto db = DB::open(dir);
  REQUIRE_FALSE(db.engine_state()->active_file_id);
  db.test_set_vacuum_step_keys(2);
  auto expected = key_values(db);
  const auto before = data_files(dir);
  const auto between = [&](const auto &op) {
    db.test_after_vacuum_step_ = [&, steps = 0]() mutable {
      if (++steps == 3) op();
    };
    CHECK(vacuum(db));
    db.test_after_vacuum_step_ = nullptr;
  };

  SECTION("no write at all") {
    between([] {});
    CHECK_FALSE(db.engine_state()->active_file_id);
  }
  SECTION("a write") {
    const bool sync = GENERATE(false, true);
    CAPTURE(sync);
    between([&] {
      db.put({.sync = sync}, to_bytes(key_at(0)), to_bytes("first"));
    });
    expected[key_at(0)] = bytes("first");
    CHECK(db.engine_state()->active_file_id);
  }
  SECTION("a batch over a key that moved and one that did not") {
    between([&] {
      WritePlan plan;
      plan.del(to_bytes(key_at(0)));
      plan.put(to_bytes(key_at(kKeys - 1)), to_bytes("first"));
      REQUIRE(db.apply_batch({.sync = false}, std::move(plan)));
    });
    expected.erase(key_at(0));
    expected[key_at(kKeys - 1)] = bytes("first");
  }
  SECTION("a manifest, which has nothing to seal") {
    between([&] { (void)db.create_manifest(); });
    CHECK_FALSE(db.engine_state()->active_file_id);
  }
  SECTION("a promotion") {
    between([&] {
      db.set_mode(Mode::Follower);
      db.set_mode(Mode::Leader);
    });
    CHECK(db.engine_state()->active_file_id);
  }
  SECTION("a write whose file cannot be created, and a resume") {
    between([&] {
      {
        const ScopedFaultInjector fault{"io_dir_sync_open"};
        REQUIRE_THROWS(
            db.put({.sync = false}, to_bytes(key_at(0)), to_bytes("lost")));
      }
      REQUIRE(db.is_degraded());
      db.resume();
    });
    CHECK_FALSE(db.engine_state()->active_file_id);
  }

  CHECK_FALSE(db.is_degraded());
  CHECK_FALSE(keys_moved(db));
  CHECK_FALSE(std::ranges::includes(data_files(dir), before));
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

// CONTRACT.md, `vacuum`: the unlink is the last thing that can fail.
TEST_CASE("a vacuum that fails to unlink its source is finished by the next one, "
          "or undone by an open",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  const auto expected = key_values(db);
  const auto before = data_files(dir);
  {
    const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK_FALSE(keys_moved(db));
  CHECK(std::ranges::includes(data_files(dir), before));
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  const auto stats = sorted_stats(db);

  SECTION("the next vacuum unlinks it") {
    CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
    CHECK_FALSE(std::ranges::includes(data_files(dir), before));
    CHECK(sorted_stats(db) == stats);
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 1.0}));
  }
  SECTION("an open undoes it") {}
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

// A whole-file drop (vacuum_remove_file) whose unlink fails tracks the dropped
// file in vacuum_pending_unlinks_ so the next vacuum() finishes unlinking it
// instead of leaving an orphan .data file on disk until reopen.
TEST_CASE("a whole-file drop that fails to unlink is finished by the next "
          "vacuum",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, {.max_file_bytes = 128});
  seal_open_marker(db);
  db.put({.sync = true}, to_bytes("k"), to_bytes(std::string(80, 'a')));
  (void)db.create_manifest();
  const auto before_drop = data_files(dir);
  db.put({.sync = true}, to_bytes("k"), to_bytes(std::string(80, 'b')));
  (void)db.create_manifest();
  const auto expected = key_values(db);
  {
    const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(std::ranges::includes(data_files(dir), before_drop));
  bytecask::testing::assert_data_files_match(dir, db);

  // Respects cancel while pending unlinks exist.
  std::atomic<bool> cancelled{true};
  CHECK_FALSE(
      db.vacuum({.fragmentation_threshold = 1.0, .cancel = &cancelled}));
  CHECK(std::ranges::includes(data_files(dir), before_drop));

  // The next vacuum finishes unlinking the dropped file even at threshold 1.0.
  CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK_FALSE(std::ranges::includes(data_files(dir), before_drop));
  CHECK(data_files(dir).size() == db.file_stats().size());
  bytecask::testing::assert_data_files_match(dir, db);
  CHECK_FALSE(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

TEST_CASE("a persistent unlink failure on one dropped file does not starve "
          "compacting another file",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, {.max_file_bytes = 512});
  auto find_new_file = [&](const std::set<std::filesystem::path> &before) {
    const auto after = data_files(dir);
    std::vector<std::filesystem::path> diff;
    for (const auto &p : after) {
      if (!before.contains(p)) diff.push_back(p);
    }
    REQUIRE(diff.size() == 1);
    return dir / diff.front();
  };

  // File 0: live anchor holding the open ChangeMarker (0% fragmentation).
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
  const auto with_f0 = data_files(dir);
  // create_manifest() seals File 0 and opens File 1 (f_drop).
  (void)db.create_manifest();
  const auto f_drop = find_new_file(with_f0);

  // File 1 (f_drop): 100% dead after overwrite -> fast-path whole-file drop.
  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'a')));
  const auto with_f1 = data_files(dir);
  // create_manifest() seals File 1 and opens File 2 (f_frag).
  (void)db.create_manifest();
  const auto f_frag = find_new_file(with_f1);

  // File 2 (f_frag): one live key + one dead key -> needs compaction.
  db.put({.sync = true}, to_bytes("live_k"), to_bytes(std::string(40, 'l')));
  db.put({.sync = true}, to_bytes("dead_k"), to_bytes(std::string(120, 'd')));
  (void)db.create_manifest();

  // Supersede drop_k and dead_k in a newer sealed file so f_drop is 100% dead
  // and f_frag is partially fragmented.
  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'b')));
  db.put({.sync = true}, to_bytes("dead_k"), to_bytes(std::string(120, 'e')));
  (void)db.create_manifest();
  const auto expected = key_values(db);

  // Fail unlinking f_drop so it stays in vacuum_pending_unlinks_.
  {
    const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(std::filesystem::exists(f_drop));
  CHECK(std::filesystem::exists(f_frag));
  bytecask::testing::assert_data_files_match(dir, db);
  const auto reclaimed_after_drop =
      db.stats().at("bytecask.vacuum_bytes_reclaimed");

  // Retry vacuum with f_drop still failing to unlink (match 1) while f_frag's
  // compaction unlink (match 2) is allowed to succeed: f_frag must still be
  // compacted rather than starved by f_drop's persistent unlink error.
  {
    ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    fault.inj.fail_on_nth_match = 1;
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
    REQUIRE(fault.inj.fired);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(db.stats().at("bytecask.vacuum_bytes_reclaimed") >
        reclaimed_after_drop);
  // f_frag was compacted away, while f_drop is still tracked as pending_unlink.
  CHECK_FALSE(std::filesystem::exists(f_frag));
  CHECK(std::filesystem::exists(f_drop));
  bytecask::testing::assert_data_files_match(dir, db);

  // Once the unlink fault clears, vacuum finishes unlinking f_drop.
  CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK_FALSE(std::filesystem::exists(f_drop));
  CHECK(data_files(dir).size() == db.file_stats().size());
  bytecask::testing::assert_data_files_match(dir, db);
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

TEST_CASE("a persistent unlink failure on a compaction source does not starve "
          "compacting another file",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, {.max_file_bytes = 512});
  auto find_new_file = [&](const std::set<std::filesystem::path> &before) {
    const auto after = data_files(dir);
    std::vector<std::filesystem::path> diff;
    for (const auto &p : after) {
      if (!before.contains(p)) diff.push_back(p);
    }
    REQUIRE(diff.size() == 1);
    return dir / diff.front();
  };

  // File 0: live anchor holding the open ChangeMarker (0% fragmentation).
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
  const auto with_f0 = data_files(dir);
  (void)db.create_manifest();
  const auto f1 = find_new_file(with_f0);

  // File 1 (f1): higher fragmentation compaction candidate (1 live + 1 big dead).
  db.put({.sync = true}, to_bytes("live1"), to_bytes("a"));
  db.put({.sync = true}, to_bytes("dead1"), to_bytes(std::string(200, 'x')));
  const auto with_f1 = data_files(dir);
  (void)db.create_manifest();
  const auto f2 = find_new_file(with_f1);

  // File 2 (f2): second compaction candidate (1 live + 1 dead).
  db.put({.sync = true}, to_bytes("live2"), to_bytes("b"));
  db.put({.sync = true}, to_bytes("dead2"), to_bytes(std::string(100, 'y')));
  (void)db.create_manifest();

  // Overwrite dead1 and dead2 in a newer sealed file so both f1 and f2 need
  // compaction (not whole-file drop).
  db.put({.sync = true}, to_bytes("dead1"), to_bytes("n1"));
  db.put({.sync = true}, to_bytes("dead2"), to_bytes("n2"));
  (void)db.create_manifest();
  const auto expected = key_values(db);

  // First vacuum compacts f1 and publishes its drop, then fails to unlink f1.
  {
    const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(std::filesystem::exists(f1));
  CHECK(std::filesystem::exists(f2));
  bytecask::testing::assert_data_files_match(dir, db);
  const auto reclaimed_after_f1 =
      db.stats().at("bytecask.vacuum_bytes_reclaimed");

  // Retry vacuum while f1 still fails to unlink (match 1), letting f2's
  // compaction unlink (match 2) succeed: f2 must still be compacted.
  {
    ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    fault.inj.fail_on_nth_match = 1;
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
    REQUIRE(fault.inj.fired);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(db.stats().at("bytecask.vacuum_bytes_reclaimed") > reclaimed_after_f1);
  CHECK_FALSE(std::filesystem::exists(f2));
  CHECK(std::filesystem::exists(f1));
  bytecask::testing::assert_data_files_match(dir, db);

  // Once the unlink fault clears, vacuum finishes unlinking f1.
  CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK_FALSE(std::filesystem::exists(f1));
  CHECK(data_files(dir).size() == db.file_stats().size());
  bytecask::testing::assert_data_files_match(dir, db);
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

TEST_CASE("cancelled vacuum() returns false even with a persistent pending "
          "unlink error",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, {.max_file_bytes = 512});
  auto find_new_file = [&](const std::set<std::filesystem::path> &before) {
    const auto after = data_files(dir);
    std::vector<std::filesystem::path> diff;
    for (const auto &p : after) {
      if (!before.contains(p)) diff.push_back(p);
    }
    REQUIRE(diff.size() == 1);
    return dir / diff.front();
  };

  db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
  const auto with_f0 = data_files(dir);
  (void)db.create_manifest();
  const auto f_drop = find_new_file(with_f0);

  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'a')));
  const auto with_f1 = data_files(dir);
  (void)db.create_manifest();
  const auto f_frag = find_new_file(with_f1);

  db.put({.sync = true}, to_bytes("live_k"), to_bytes(std::string(40, 'l')));
  db.put({.sync = true}, to_bytes("dead_k"), to_bytes(std::string(120, 'd')));
  (void)db.create_manifest();

  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'b')));
  db.put({.sync = true}, to_bytes("dead_k"), to_bytes(std::string(120, 'e')));
  (void)db.create_manifest();
  const auto expected = key_values(db);

  // Put f_drop into vacuum_pending_unlinks_.
  {
    const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
    REQUIRE_THROWS_AS(vacuum(db), std::system_error);
  }
  REQUIRE(std::filesystem::exists(f_drop));

  SECTION("cancelled while scanning a candidate") {
    std::atomic<bool> cancel{false};
    db.test_vacuum_scan_entry_ = [&] {
      cancel.store(true, std::memory_order_relaxed);
    };
    {
      ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
      fault.inj.fail_on_nth_match = 1;
      bool res = true;
      REQUIRE_NOTHROW(
          res = db.vacuum({.fragmentation_threshold = 0.0, .cancel = &cancel}));
      CHECK_FALSE(res);
      REQUIRE(fault.inj.fired);
    }
    db.test_vacuum_scan_entry_ = nullptr;
    CHECK(std::filesystem::exists(f_drop));
    CHECK(std::filesystem::exists(f_frag));
    bytecask::testing::assert_data_files_match(dir, db);
  }

  SECTION("cancelled right after pending unlink fails, before candidate loop") {
    std::atomic<bool> cancel{false};
    {
      ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
      fault.inj.fail_on_nth_match = 1;
      fault.inj.on_fire = [&] {
        cancel.store(true, std::memory_order_relaxed);
      };
      bool res = true;
      REQUIRE_NOTHROW(
          res = db.vacuum({.fragmentation_threshold = 0.0, .cancel = &cancel}));
      CHECK_FALSE(res);
      REQUIRE(fault.inj.fired);
    }
    CHECK(std::filesystem::exists(f_drop));
    CHECK(std::filesystem::exists(f_frag));
  }

  SECTION("cancelled right after pending unlink fails, with no candidates") {
    std::atomic<bool> cancel{false};
    {
      ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
      fault.inj.fail_on_nth_match = 1;
      fault.inj.on_fire = [&] {
        cancel.store(true, std::memory_order_relaxed);
      };
      bool res = true;
      REQUIRE_NOTHROW(
          res = db.vacuum({.fragmentation_threshold = 1.0, .cancel = &cancel}));
      CHECK_FALSE(res);
      REQUIRE(fault.inj.fired);
    }
    CHECK(std::filesystem::exists(f_drop));
  }

  // Clearing fault finishes unlinking f_drop cleanly.
  CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK_FALSE(std::filesystem::exists(f_drop));
  bytecask::testing::assert_data_files_match(dir, db);
  CHECK(key_values(db) == expected);
  assert_consistent(db);
  db.close();
  check_reopens(dir, expected);
}

TEST_CASE("vacuum_floor does not regress on reopen when a compaction source "
          "unlink fails",
          "[vacuum][remap][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  const bytecask::Options opts{.max_file_bytes = 512};

  SECTION("vacuum_sweep_redundant_floor_files keeps floor file F while "
          "compaction source S is pending unlink") {
    std::uint64_t floor1 = 0;
    std::uint64_t target_seq = 0;
    bytecask::ChangeMarker target_marker{};
    std::map<std::string, Bytes> expected;
    {
      auto db = DB::open(dir, opts);
      // File 0: live anchor holding the open ChangeMarker (0% frag).
      db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
      (void)db.create_manifest();

      // File 1 (F_drop) and File 2 (F_drop2): keys that will all be overwritten
      // -> F_drop creates a 20-byte header-only floor file F, and F_drop2's
      // later covered drop can fail unlink and then succeed to trigger
      // vacuum_sweep_redundant_floor_files() while S is still pending unlink.
      for (int i = 0; i < 5; ++i) {
        db.put({.sync = true}, to_bytes(std::format("d{}", i)),
               to_bytes(std::format("old_{}", i)));
      }
      {
        const auto snap = db.snapshot();
        target_seq = snap.sequence();
        target_marker = snap.marker();
      }
      (void)db.create_manifest();

      for (int i = 0; i < 5; ++i) {
        db.put({.sync = true}, to_bytes(std::format("e{}", i)),
               to_bytes(std::format("old_{}", i)));
      }
      (void)db.create_manifest();

      // File 3 (S): compaction candidate (live key + dead key).
      db.put({.sync = true}, to_bytes("live"), to_bytes(std::string(40, 'l')));
      db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(120, 'x')));
      (void)db.create_manifest();

      // Overwrite d0..d4, e0..e4, and dead in newer sealed file.
      for (int i = 0; i < 5; ++i) {
        db.put({.sync = true}, to_bytes(std::format("d{}", i)),
               to_bytes(std::format("new_{}", i)));
        db.put({.sync = true}, to_bytes(std::format("e{}", i)),
               to_bytes(std::format("new_{}", i)));
      }
      db.put({.sync = true}, to_bytes("dead"), to_bytes("y"));
      (void)db.create_manifest();
      expected = key_values(db);

      // Vacuum 1: whole-file drop of F_drop (or F_drop2) creates header-only
      // floor file F with floor1 > target_seq.
      REQUIRE(vacuum(db));
      floor1 = db.vacuum_floor();
      REQUIRE(floor1 > target_seq);

      // Vacuum 2: whole-file drop of the other 100%-dead file (covered by F)
      // fails to unlink -> queued in vacuum_pending_unlinks_.
      {
        const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
      }

      // Write one more key so C's floor > F's floor.
      db.put({.sync = true}, to_bytes("extra"), to_bytes("v"));
      (void)db.create_manifest();
      expected = key_values(db);

      // Vacuum 3: pending drop still fails, then S compacts into C (carrying
      // newer floor > floor1) and fails to unlink S -> S moves to
      // vacuum_pending_unlinks_ with copy_file_id == C.
      {
        const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
      }
      CHECK_FALSE(db.is_degraded());
      CHECK(db.vacuum_floor() >= floor1);

      // Vacuum 4: the first pending drop unlinks (setting any_unlinked = true
      // and running vacuum_sweep_redundant_floor_files()), while S's unlink
      // fails (2nd match). The sweep must NOT treat C as covering F while S is
      // still pending unlink.
      {
        ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        fault.inj.fail_on_nth_match = 2;
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
      }
      bytecask::testing::assert_data_files_match(dir, db);
      db.close();
    }

    // Reopen undoes C because S is still on disk; F must still be present so
    // vacuum_floor() does not regress to 0 and truncate_after(target_seq) is
    // refused.
    CHECK_FALSE(DB::truncate_after(dir, target_seq, target_marker));
    for (const unsigned threads : {1U, 4U}) {
      const auto copy = td.path / std::format("reopen_sweep_{}", threads);
      std::filesystem::remove_all(copy);
      std::filesystem::copy(dir, copy);
      auto ro = opts;
      ro.recovery_threads = threads;
      auto reopened = DB::open(copy, ro);
      CHECK(reopened.vacuum_floor() >= floor1);
      CHECK(key_values(reopened) == expected);
    }
  }

  SECTION("vacuum_remove_file does not treat copy C as covering a whole-file "
          "drop while compaction source S is pending unlink") {
    std::uint64_t expected_floor = 0;
    std::map<std::string, Bytes> expected;
    {
      auto db = DB::open(dir, opts);
      db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
      (void)db.create_manifest();

      // File 1 (S): compaction candidate (live + dead), all seqs <= seq_s.
      db.put({.sync = true}, to_bytes("live"), to_bytes(std::string(40, 'l')));
      db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(120, 'x')));
      const auto seq_s = db.durable_sequence();
      (void)db.create_manifest();

      // File 2 (F_drop2): 100% dead file whose sequences are > seq_s so it is
      // skipped when retain_after == seq_s.
      db.put({.sync = true}, to_bytes("drop2"), to_bytes(std::string(80, 'a')));
      (void)db.create_manifest();

      // Overwrite both dead and drop2 in a newer sealed file.
      db.put({.sync = true}, to_bytes("dead"), to_bytes("y"));
      db.put({.sync = true}, to_bytes("drop2"), to_bytes(std::string(80, 'b')));
      (void)db.create_manifest();
      expected = key_values(db);
      expected_floor = db.durable_sequence();

      // Vacuum 1 (retain_after = seq_s): compacts S into C (with C.vacuum_floor
      // == expected_floor) and fails to unlink S. C is now the ONLY file with
      // vacuum_floor >= expected_floor, while S is still on disk.
      {
        const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        REQUIRE_THROWS_AS(
            db.vacuum({.fragmentation_threshold = 0.0, .retain_after = seq_s}),
            std::system_error);
      }

      // Vacuum 2 (retain_after = kNoRetention): S fails unlink (match 1), then
      // F_drop2 is dropped whole (match 2 succeeds). vacuum_remove_file must
      // NOT treat C as covering F_drop2's floor; it must install a durable
      // header-only floor file first.
      {
        ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        fault.inj.fail_on_nth_match = 1;
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
        REQUIRE(fault.inj.fired);
      }
      bytecask::testing::assert_data_files_match(dir, db);
      db.close();
    }

    // Reopen undoes C because S is still on disk; the header-only floor file
    // installed for F_drop2 must keep vacuum_floor() >= expected_floor.
    for (const unsigned threads : {1U, 4U}) {
      const auto copy = td.path / std::format("reopen_cover_{}", threads);
      std::filesystem::remove_all(copy);
      std::filesystem::copy(dir, copy);
      auto ro = opts;
      ro.recovery_threads = threads;
      auto reopened = DB::open(copy, ro);
      CHECK(reopened.vacuum_floor() >= expected_floor);
      CHECK(key_values(reopened) == expected);
    }
  }

  SECTION("vacuum skips compacting copy C into C2 while compaction source S "
          "is still pending unlink") {
    std::uint64_t target_seq = 0;
    bytecask::ChangeMarker target_marker{};
    std::uint64_t floor1 = 0;
    std::map<std::string, Bytes> expected;
    {
      auto db = DB::open(dir, opts);
      db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
      (void)db.create_manifest();

      // File 1 (F_drop): 5 keys that will all be overwritten -> whole-file
      // drop creates a 20-byte header-only floor file F.
      for (int i = 0; i < 5; ++i) {
        db.put({.sync = true}, to_bytes(std::format("d{}", i)),
               to_bytes(std::format("old_{}", i)));
      }
      {
        const auto snap = db.snapshot();
        target_seq = snap.sequence();
        target_marker = snap.marker();
      }
      (void)db.create_manifest();

      // File 2 (S): two live keys + one dead key, so copy C still holds both
      // live keys and can itself become fragmented once live2 is overwritten.
      db.put({.sync = true}, to_bytes("live1"), to_bytes(std::string(40, 'a')));
      db.put({.sync = true}, to_bytes("live2"), to_bytes(std::string(120, 'b')));
      db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(120, 'x')));
      (void)db.create_manifest();

      // Overwrite d0..d4 and dead in newer sealed file.
      for (int i = 0; i < 5; ++i) {
        db.put({.sync = true}, to_bytes(std::format("d{}", i)),
               to_bytes(std::format("new_{}", i)));
      }
      db.put({.sync = true}, to_bytes("dead"), to_bytes("y"));
      (void)db.create_manifest();

      // Vacuum 1: whole-file drop of F_drop creates floor file F (floor1).
      REQUIRE(vacuum(db));
      floor1 = db.vacuum_floor();
      REQUIRE(floor1 > target_seq);

      // Write extra so C carries a newer vacuum_floor > floor1.
      db.put({.sync = true}, to_bytes("extra"), to_bytes("v"));
      (void)db.create_manifest();

      // Vacuum 2: compacts S into C and fails to unlink S -> S stays in
      // vacuum_pending_unlinks_ with copy_file_id == C.
      {
        const ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
      }
      CHECK_FALSE(db.is_degraded());

      // Now overwrite live2 so C is >60% fragmented (a tempting candidate).
      db.put({.sync = true}, to_bytes("live2"), to_bytes("new_live2"));
      (void)db.create_manifest();
      expected = key_values(db);

      // Vacuum 3: S fails unlink (match 1). Candidate selection MUST skip C
      // while S is pending; otherwise C would compact into C2, C would unlink
      // (match 2), floor sweep would delete F, and reopen would undo C2
      // against S leaving vacuum_floor() == 0!
      {
        ScopedFaultInjector fault{"io_vacuum_compact_unlink"};
        fault.inj.fail_on_nth_match = 1;
        REQUIRE_THROWS_AS(vacuum(db), std::system_error);
        REQUIRE(fault.inj.fired);
      }
      bytecask::testing::assert_data_files_match(dir, db);
      db.close();
    }

    CHECK_FALSE(DB::truncate_after(dir, target_seq, target_marker));
    for (const unsigned threads : {1U, 4U}) {
      const auto copy = td.path / std::format("reopen_chain_{}", threads);
      std::filesystem::remove_all(copy);
      std::filesystem::copy(dir, copy);
      auto ro = opts;
      ro.recovery_threads = threads;
      auto reopened = DB::open(copy, ro);
      CHECK(reopened.vacuum_floor() >= floor1);
      CHECK(key_values(reopened) == expected);
    }
  }
}

// CONTRACT.md: a kill between the rename and the unlink is undone. Here at
// every step, as the device holds the files after a power cut.
TEST_CASE("a power cut between any two steps of a vacuum loses nothing",
          "[vacuum][remap][recovery]") {
  ScopedPageCacheModel cache;
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  seed_file(db);
  const auto before = data_files(dir);
  auto expected = key_values(db);
  db.test_set_vacuum_step_keys(2);
  int steps = 0;
  db.test_after_vacuum_step_ = [&] {
    ++steps;
    db.put({.sync = true}, to_bytes(key_at(steps)), to_bytes("synced"));
    expected[key_at(steps)] = bytes("synced");
    const auto cut = td.path / std::format("cut_{}", steps);
    cache.model.copy_device(dir, cut);
    INFO("power cut after step " << steps);
    check_reopens(cut, expected);
  };
  REQUIRE(vacuum(db));
  db.test_after_vacuum_step_ = nullptr;
  CHECK(steps == kKeys / 2);
  const auto cut = td.path / "cut_after";
  cache.model.copy_device(dir, cut);
  check_reopens(cut, expected);
}

// CONTRACT.md, `vacuum`: readers keep the old file.
TEST_CASE("a snapshot taken between the steps of a vacuum outlives the source",
          "[vacuum][remap]") {
  TempDir td;
  auto db = DB::open(td.path / "db");
  seed_file(db);
  db.test_set_vacuum_step_keys(3);
  const auto expected = key_values(db);
  std::vector<Snapshot> snaps;
  db.test_after_vacuum_step_ = [&] {
    db.set_mode(Mode::Leader);
    snaps.push_back(db.snapshot());
  };
  REQUIRE(vacuum(db));
  db.test_after_vacuum_step_ = nullptr;
  REQUIRE(snaps.size() == 4);
  db.close();
  for (const auto &snap : snaps) {
    KeyValues kv;
    for (const auto &e : snap.iter_from({})) {
      kv[to_string(e.key)] = Bytes{e.value.begin(), e.value.end()};
    }
    CHECK(kv == expected);
  }
}
