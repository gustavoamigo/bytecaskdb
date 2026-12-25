// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Model-based test of range conflict detection (#287): ensure_range_unchanged
// and the implicit W-W check of a planned del_range, against a std::map.
//
// Each round takes a snapshot, makes random intervening writes, then applies a
// plan that guards or range-deletes a random [from, to). The plan is built
// from the snapshot, or from the snapshot's sequence alone, and each base has
// its own oracle (CONTRACT.md, "Isolation is what the plan guards"):
//   snapshot  the plan conflicts exactly when the model, restricted to
//             [from, to), differs between the snapshot and the head: a key
//             changed, inserted or deleted.
//   sequence  the same, or when an intervening delete named a key in
//             [from, to): a del of a present key (or any planned del, which
//             writes a tombstone either way), or a del_range overlapping
//             it, whatever keys it found.
// Both missed conflicts and false ones fail. The key alphabet puts keys on
// range bounds and between prefix neighbours ("b" < "b\0" < "b0" < "bb").
//
// The intervening writes land four ways:
//   published   plain writes, published before the plan is validated
//   same group  one batch in the same group commit as the plan, applied to
//               the pipeline head but not yet published
//   vacuum      published, then vacuum relocates keys: no change by itself
//   resume      the last write's fdatasync fails, resume() replays it. Its
//               group was appended, so the delete log holds it: both bases
//               answer as for a published write

#include <algorithm>
#include <expected>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "fault_injector.h"

import bytecask;

namespace {

struct TempDir {
  std::filesystem::path path;

  TempDir()
      : path{std::filesystem::temp_directory_path() /
             std::format(
                 "bc_range_test_{}_{}",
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

auto to_bytes(std::string_view sv) -> bytecask::BytesView {
  return std::as_bytes(std::span{sv.data(), sv.size()});
}

// Sorted bytewise. Range bounds are drawn from the same set plus "" and "f",
// so a bound often equals a key.
constexpr std::array<std::string_view, 8> kKeys{
    "a", "b", std::string_view{"b\0", 2}, "b0", "bb", "c", "d", "e"};

// key -> version. Every write gets a fresh version, so equal versions mean
// the same record, as equal sequences do in the engine.
using Model = std::map<std::string, std::uint64_t>;

auto slice(const Model &m, const std::string &from, const std::string &to)
    -> Model {
  return {m.lower_bound(from), m.lower_bound(to)};
}

enum class OpKind : std::uint8_t { Put, Del, DelRange };

struct Op {
  OpKind kind;
  std::string a; // key, or range from
  std::string b; // range to
};

void apply(Model &m, const Op &op, std::uint64_t &version) {
  switch (op.kind) {
  case OpKind::Put:
    m[op.a] = ++version;
    break;
  case OpKind::Del:
    m.erase(op.a);
    break;
  case OpKind::DelRange:
    m.erase(m.lower_bound(op.a), m.lower_bound(op.b));
    break;
  }
}

// Whether op is a delete that names a key in [from, to). DB::del of an
// absent key writes nothing; a planned del writes a tombstone either way.
auto names_in(const Model &m, const Op &op, bool planned,
              const std::string &from, const std::string &to) -> bool {
  switch (op.kind) {
  case OpKind::Put:
    return false;
  case OpKind::Del:
    return (planned || m.contains(op.a)) && op.a >= from && op.a < to;
  case OpKind::DelRange:
    return op.a < to && from < op.b;
  }
  return false;
}

// The keys a run writes and draws its bounds from: kKeys, or with `many` a
// few hundred more between "b" and "b0", so that a range spans tree nodes the
// snapshot and the head share, and a write lands in one of them.
auto key_set(bool many) -> std::vector<std::string> {
  std::vector<std::string> keys;
  for (const auto k : kKeys) keys.emplace_back(k);
  if (many) {
    for (int i = 0; i < 600; ++i) keys.push_back(std::format("b\x01{:03}", i));
  }
  std::ranges::sort(keys);
  return keys;
}

auto random_range(std::mt19937_64 &rng, const std::vector<std::string> &keys)
    -> std::pair<std::string, std::string> {
  std::vector<std::string> bounds{""};
  bounds.insert(bounds.end(), keys.begin(), keys.end());
  bounds.emplace_back("f");
  std::uniform_int_distribution<std::size_t> pick{0, bounds.size() - 1};
  for (;;) {
    auto from = pick(rng);
    auto to = pick(rng);
    if (from < to) return {bounds[from], bounds[to]};
  }
}

// The range a random del_range names. Among many keys it is short: one over
// half of them would leave few for the rounds after it.
auto random_delete(std::mt19937_64 &rng, const std::vector<std::string> &keys)
    -> std::pair<std::string, std::string> {
  if (keys.size() <= kKeys.size()) return random_range(rng, keys);
  const auto at = std::uniform_int_distribution<std::size_t>{
      0, keys.size() - 9}(rng);
  const auto n = std::uniform_int_distribution<std::size_t>{1, 8}(rng);
  return {keys[at], keys[at + n]};
}

auto random_op(std::mt19937_64 &rng, const std::vector<std::string> &keys) -> Op {
  std::uniform_int_distribution<int> kind{0, 9};
  std::uniform_int_distribution<std::size_t> key{0, keys.size() - 1};
  const auto k = kind(rng);
  if (k < 6) return {OpKind::Put, keys[key(rng)], {}};
  if (k < 8) return {OpKind::Del, keys[key(rng)], {}};
  auto [from, to] = random_delete(rng, keys);
  return {OpKind::DelRange, from, to};
}

// One write per op; the value names the version so a mismatch is readable.
void write(bytecask::DB &db, const Op &op, std::uint64_t version, bool sync) {
  const auto v = std::format("v{}", version);
  switch (op.kind) {
  case OpKind::Put:
    db.put({.sync = sync}, to_bytes(op.a), to_bytes(v));
    break;
  case OpKind::Del:
    (void)db.del({.sync = sync}, to_bytes(op.a));
    break;
  case OpKind::DelRange:
    db.del_range({.sync = sync}, to_bytes(op.a), to_bytes(op.b));
    break;
  }
}

void add_to_plan(bytecask::WritePlan &plan, const Op &op, std::uint64_t version) {
  const auto v = std::format("v{}", version);
  switch (op.kind) {
  case OpKind::Put:
    plan.put(to_bytes(op.a), to_bytes(v));
    break;
  case OpKind::Del:
    plan.del(to_bytes(op.a));
    break;
  case OpKind::DelRange:
    plan.del_range(to_bytes(op.a), to_bytes(op.b));
    break;
  }
}

auto to_string(std::span<const std::byte> span) -> std::string {
  std::string s(span.size(), '\0');
  std::ranges::transform(span, s.begin(),
                         [](std::byte b) { return static_cast<char>(b); });
  return s;
}

auto db_contents(const bytecask::DB &db) -> std::map<std::string, std::string> {
  std::map<std::string, std::string> out;
  for (auto &[k, v] : db.iter_from({})) out.emplace(to_string(k), to_string(v));
  return out;
}

auto model_contents(const Model &m) -> std::map<std::string, std::string> {
  std::map<std::string, std::string> out;
  for (const auto &[k, ver] : m) out.emplace(k, std::format("v{}", ver));
  return out;
}

enum class Placement : std::uint8_t { Published, SameGroup, Vacuum, Resume };

auto placement_name(Placement p) -> std::string_view {
  switch (p) {
  case Placement::Published:
    return "published";
  case Placement::SameGroup:
    return "same group";
  case Placement::Vacuum:
    return "vacuum";
  case Placement::Resume:
    return "resume";
  }
  return "?";
}

// What a plan is built from.
enum class PlanBase : std::uint8_t { Snapshot, Sequence };

auto base_name(PlanBase b) -> std::string_view {
  return b == PlanBase::Snapshot ? "snapshot" : "sequence";
}

// Plan shapes: a guard alone, a del_range alone, or both over the same range.
enum class PlanShape : std::uint8_t { Guard, DelRange, Both };

// Submits `first` and then `second` into one group commit: the batch that
// starts with `first` waits in the batch hook until the second slot is
// queued, so `second` is validated against a head holding `first`'s writes
// before either is published.
auto same_group(bytecask::DB &db, bytecask::WritePlan first,
                bytecask::WritePlan second)
    -> std::pair<std::expected<bytecask::CommitResult, bytecask::PlanRefusal>,
                 std::expected<bytecask::CommitResult, bytecask::PlanRefusal>> {
  std::mutex mu;
  std::condition_variable cv;
  bool leader_ready = false;
  db.test_write_group().on_batch_start_ = [&] {
    {
      std::unique_lock<std::mutex> lk{mu};
      leader_ready = true;
      cv.notify_all();
    }
    db.test_write_group().wait_for_queue_size(2);
  };
  std::expected<bytecask::CommitResult, bytecask::PlanRefusal> ra;
  std::expected<bytecask::CommitResult, bytecask::PlanRefusal> rb;
  std::thread ta{[&] { ra = db.apply_batch({.sync = false}, std::move(first)); }};
  std::thread tb{[&] {
    {
      std::unique_lock<std::mutex> lk{mu};
      cv.wait(lk, [&] { return leader_ready; });
    }
    rb = db.apply_batch({.sync = false}, std::move(second));
  }};
  ta.join();
  tb.join();
  db.test_write_group().on_batch_start_ = nullptr;
  return {ra, rb};
}

struct Counts {
  int conflicts{0};
  int commits{0};
  int vacuumed{0};
  // Rounds where only a removal tells the bases apart: the states agree on
  // [from, to), but an intervening write removed a key in it.
  int removal_only{0};
};

void run_rounds(Placement placement, PlanBase base, std::uint64_t seed,
                int rounds, Counts &counts, bool many = false) {
  TempDir td;
  const auto keys = key_set(many);
  // Small files so vacuum has sealed files to relocate keys out of.
  auto db = bytecask::DB::open(td.path / "db", {.max_file_bytes = many ? 16384u : 512u});
  std::mt19937_64 rng{seed};
  Model model;
  std::uint64_t version = 0;
  if (many) {
    bytecask::WritePlan fill;
    for (const auto &k : keys) {
      const Op op{OpKind::Put, k, {}};
      apply(model, op, version);
      add_to_plan(fill, op, version);
    }
    REQUIRE(db.apply_batch({.sync = false}, std::move(fill)).has_value());
  }

  for (int round = 0; round < rounds; ++round) {
    INFO(std::format("placement {} base {} seed {} round {}",
                     placement_name(placement), base_name(base), seed, round));

    // Background history the snapshot sees.
    for (int i = std::uniform_int_distribution<int>{0, 3}(rng); i > 0; --i) {
      const auto op = random_op(rng, keys);
      apply(model, op, version);
      write(db, op, version, false);
    }

    auto snap = db.snapshot();
    const auto snap_model = model;

    const auto [from, to] = random_range(rng, keys);
    // A planned del_range over many keys would empty the tree.
    const auto shape =
        many ? PlanShape::Guard
             : static_cast<PlanShape>(
                   std::uniform_int_distribution<int>{0, 2}(rng));
    auto plan = base == PlanBase::Snapshot
                    ? bytecask::WritePlan{std::move(snap)}
                    : bytecask::WritePlan{snap.sequence(), snap.marker()};
    if (shape != PlanShape::DelRange)
      plan.ensure_range_unchanged(to_bytes(from), to_bytes(to));
    if (shape != PlanShape::Guard)
      plan.del_range(to_bytes(from), to_bytes(to));

    // Intervening writes. The same-group placement needs at least one, or
    // its batch writes nothing and never reaches the leader hook.
    const int min_ops = placement == Placement::Published ? 0 : 1;
    const auto n = std::uniform_int_distribution<int>{min_ops, 3}(rng);
    std::vector<std::pair<Op, std::uint64_t>> ops;
    bool removed_in_range = false;
    for (int i = 0; i < n; ++i) {
      auto op = random_op(rng, keys);
      // A del of an absent key writes nothing, so there is no fdatasync to
      // fail: the resume placement's last write is never a del.
      if (placement == Placement::Resume && i == n - 1 && op.kind == OpKind::Del)
        op.kind = OpKind::Put;
      removed_in_range |= names_in(model, op, placement == Placement::SameGroup,
                                   from, to);
      apply(model, op, version);
      ops.emplace_back(op, version);
    }

    std::expected<bytecask::CommitResult, bytecask::PlanRefusal> result;
    switch (placement) {
    case Placement::Published:
      for (const auto &[op, ver] : ops) write(db, op, ver, false);
      result = db.apply_batch({.sync = false}, std::move(plan));
      break;
    case Placement::SameGroup: {
      bytecask::WritePlan batch;
      for (const auto &[op, ver] : ops) add_to_plan(batch, op, ver);
      auto [ra, rb] = same_group(db, std::move(batch), std::move(plan));
      REQUIRE(ra.has_value());
      result = rb;
      break;
    }
    case Placement::Vacuum:
      for (const auto &[op, ver] : ops) write(db, op, ver, false);
      for (int i = 0; i < 4 && db.vacuum({.fragmentation_threshold = 0.0}); ++i)
        ++counts.vacuumed;
      result = db.apply_batch({.sync = false}, std::move(plan));
      break;
    case Placement::Resume: {
      for (std::size_t i = 0; i + 1 < ops.size(); ++i)
        write(db, ops[i].first, ops[i].second, false);
      {
        // The last write is appended in full; only its fdatasync fails.
        // resume() rewrites and syncs the file and replays it.
        bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
        REQUIRE_THROWS_AS(write(db, ops.back().first, ops.back().second, true),
                          std::system_error);
      }
      REQUIRE(db.is_degraded());
      db.resume();
      REQUIRE_FALSE(db.is_degraded());
      result = db.apply_batch({.sync = false}, std::move(plan));
      break;
    }
    }

    INFO(std::format("plan shape {} over [{}, {}), {} intervening writes",
                     static_cast<int>(shape), from, to, n));
    // Resume: the last write was appended, so its group was logged before
    // its fdatasync failed, and resume() replays exactly what the log holds.
    // No sequence escaped the log: the plan gets the same answer as on a
    // published write.
    const bool states_differ = slice(snap_model, from, to) != slice(model, from, to);
    if (removed_in_range && !states_differ) ++counts.removal_only;
    const bool expect_conflict =
        states_differ || (base == PlanBase::Sequence && removed_in_range);
    REQUIRE(result.has_value() == !expect_conflict);
    if (!result) REQUIRE(result.error() == bytecask::PlanRefusal::Conflict);

    if (result) {
      ++counts.commits;
      if (shape != PlanShape::Guard)
        apply(model, {OpKind::DelRange, from, to}, version);
    } else {
      ++counts.conflicts;
    }
    REQUIRE(db_contents(db) == model_contents(model));
  }
  db.close();
}

} // namespace

TEST_CASE("range conflicts match a model of the key range",
          "[model][range_conflict][del_range][guards]") {
#ifdef __EMSCRIPTEN__
  // Same-group placement submits from a second thread, which WASM lacks.
  const auto placement =
      GENERATE(Placement::Published, Placement::Vacuum, Placement::Resume);
#else
  const auto placement = GENERATE(Placement::Published, Placement::SameGroup,
                                  Placement::Vacuum, Placement::Resume);
#endif
  const auto base = GENERATE(PlanBase::Snapshot, PlanBase::Sequence);
  Counts counts;
  const int rounds = placement == Placement::Published ? 400 : 150;
  for (std::uint64_t seed = 1; seed <= 4; ++seed)
    run_rounds(placement, base, seed, rounds, counts);

  // A run where the oracle never said "conflict", or never said "commit",
  // proved nothing in that direction.
  INFO(std::format("{} {}: {} conflicts, {} commits, {} vacuums",
                   placement_name(placement), base_name(base), counts.conflicts,
                   counts.commits, counts.vacuumed));
  CHECK(counts.conflicts > 0);
  CHECK(counts.commits > 0);
  // The rule the bases differ on was reached.
  CHECK(counts.removal_only > 0);
  if (placement == Placement::Vacuum) CHECK(counts.vacuumed > 0);
}

TEST_CASE("range conflicts match a model of a range that spans many tree nodes",
          "[model][range_conflict][guards]") {
#ifdef __EMSCRIPTEN__
  const auto placement =
      GENERATE(Placement::Published, Placement::Vacuum, Placement::Resume);
#else
  const auto placement = GENERATE(Placement::Published, Placement::SameGroup,
                                  Placement::Vacuum, Placement::Resume);
#endif
  const auto base = GENERATE(PlanBase::Snapshot, PlanBase::Sequence);
  Counts counts;
  for (std::uint64_t seed = 1; seed <= 2; ++seed)
    run_rounds(placement, base, seed, 100, counts, true);
  INFO(std::format("{} {}: {} conflicts, {} commits, {} vacuums",
                   placement_name(placement), base_name(base), counts.conflicts,
                   counts.commits, counts.vacuumed));
  CHECK(counts.conflicts > 0);
  CHECK(counts.commits > 0);
  if (placement == Placement::Vacuum) CHECK(counts.vacuumed > 0);
}

// A guard over a large range costs the nodes written since the snapshot, not
// the keys in the range: no writer waits on the write lock while a plan reads
// them all.
TEST_CASE("a range guard over many keys reads a few of them",
          "[range_conflict][guards]") {
  TempDir td;
  auto db = bytecask::DB::open(
      td.path / "db", {.io_backend = bytecask::IoBackend::BufferPool,
                       .buffer_pool = {.capacity_bytes = 256 * 1024 * 1024}});
  bytecask::WritePlan fill;
  for (int i = 0; i < 20'000; ++i)
    fill.put(to_bytes(std::format("c{:05}", i)), to_bytes("v"));
  REQUIRE(db.apply_batch({.sync = false}, std::move(fill)).has_value());
  // Buffer-pool hits count the key directory's record reads.
  const auto hits = [&] { return db.stats().at("bytecask.pool_hits"); };

  const auto guard_all = [&](std::string_view written) {
    bytecask::WritePlan plan{db.snapshot()};
    plan.ensure_range_unchanged(to_bytes("c"), to_bytes("d"));
    plan.put(to_bytes("a"), to_bytes("v"));
    if (!written.empty()) db.put({.sync = false}, to_bytes(written), to_bytes("w"));
    const auto before = hits();
    const auto result = db.apply_batch({.sync = false}, std::move(plan));
    return std::pair{result.has_value(), hits() - before};
  };
  // Nothing written; a neighbour of the range; and its last key, which a walk
  // from the front reaches last.
  const auto [quiet, quiet_reads] = guard_all("");
  CHECK(quiet);
  CHECK(quiet_reads < 200);
  const auto [near, near_reads] = guard_all("b");
  CHECK(near);
  CHECK(near_reads < 200);
  const auto [last, last_reads] = guard_all("c19999");
  CHECK_FALSE(last);
  CHECK(last_reads < 200);
}

// CONTRACT.md, "A clone is the same view": a snapshot survives a close and a
// reopen, and a plan built from it is checked as before. open() gives out file
// ids afresh, so the location a key had in the snapshot can name a later
// record of it: a check by location alone takes the change for none.
TEST_CASE("a plan on a snapshot from before a reopen sees what changed since",
          "[range_conflict][guards][snapshot][close]") {
  const auto location = [](const auto &state, std::string_view key) {
    const auto e = bytecask::kd_get(state->key_dir, to_bytes(key), state->kd_ctx());
    REQUIRE(e);
    return std::pair{e->file_id(), e->file_offset()};
  };
  const std::string value(44, 'x');  // each record fills a file: k is at offset 0
  const bytecask::Options opts{.max_file_bytes = 60};
  // Ids follow the files' names, whose order within a millisecond is not the
  // order they were written in, so set it up until the two locations meet.
  std::optional<TempDir> td;
  std::optional<bytecask::Snapshot> snap;
  std::unique_ptr<bytecask::DB> db;
  for (int attempt = 0;; ++attempt) {
    REQUIRE(attempt < 200);
    db.reset();
    snap.reset();
    td.emplace();
    const auto dir = td->path / "db";
    std::pair<std::uint32_t, std::uint64_t> before;
    {
      auto first = bytecask::DB::open(dir, opts);
      (void)first.put({.sync = false}, to_bytes("a"), to_bytes(value));
      (void)first.put({.sync = false}, to_bytes("k"), to_bytes("1" + value));
      before = location(first.engine_state(), "k");
      snap.emplace(first.snapshot());
      (void)first.put({.sync = false}, to_bytes("k"), to_bytes("2" + value));
      while (first.vacuum({.fragmentation_threshold = 0.0})) {}
      first.close();
    }
    // DB does not move, so make_unique cannot take what open returns.
    db.reset(new bytecask::DB(bytecask::DB::open(dir, opts)));
    if (location(db->engine_state(), "k") == before) break;
  }

  bytecask::WritePlan plan{std::move(*snap)};
  bool changed = true;
  SECTION("a range guard") {
    plan.ensure_range_unchanged(to_bytes("k"), to_bytes("l"));
    plan.put(to_bytes("z"), to_bytes("v"));
  }
  SECTION("a range delete") { plan.del_range(to_bytes("k"), to_bytes("l")); }
  SECTION("a point guard") {
    plan.ensure_unchanged(to_bytes("k"));
    plan.put(to_bytes("z"), to_bytes("v"));
  }
  SECTION("a put") { plan.put(to_bytes("k"), to_bytes("mine")); }
  SECTION("a delete") { plan.del(to_bytes("k")); }
  SECTION("a key nobody wrote is still unchanged") {
    changed = false;
    plan.ensure_range_unchanged(to_bytes("a"), to_bytes("b"));
    plan.put(to_bytes("a"), to_bytes("mine"));
  }
  const auto result = db->apply_batch({.sync = false}, std::move(plan));
  CHECK(result.has_value() == !changed);
  CHECK(db_contents(*db).at("k") == "2" + value);
}
