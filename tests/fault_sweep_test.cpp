// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Counted fault sweep (#317): for each operation, fail its 1st, 2nd, …, n-th
// I/O call in turn, until a run completes without reaching the fault. The
// calls are counted below the engine (syscall_faults.h), so no checkpoint has
// to name them. After each failure only generic invariants are checked: the
// state is the baseline or the baseline plus the whole transition, a degraded
// engine resumes, a reopen recovers the same state serial and parallel, and
// what a power cut leaves obeys the watermark rule. Each operation is swept
// once per I/O back-end.
// See docs/correctness_validation.md, "Counted fault sweep".

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "fault_injector.h"
#include "syscall_faults.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

import bytecask;

#include "proof/invariants.h"
#include "sweep_operations.h"

namespace {

using bytecask::Bytes;
using bytecask::DB;
using bytecask::Options;
using bytecask::WritePlan;
using bytecask::testing::assert_consistent;
using bytecask::testing::assert_data_files_match;
using bytecask::testing::assert_hints_durable;
using bytecask::testing::assert_power_loss_outcome;
using bytecask::testing::assert_resumable;
using bytecask::testing::check_key_values;
using bytecask::testing::durable_watermark;
using bytecask::testing::EngineFingerprint;
using bytecask::testing::fingerprint;
using bytecask::testing::key_values;
using bytecask::testing::ScopedSyscallFaults;
using bytecask::testing::sorted_paths;
using bytecask::testing::SyscallFault;
using bytecask::testing::SyscallFaultReport;
using bytecask::testing::to_bytes;

using namespace bytecask::testing::sweep_ops;  // NOLINT(google-build-using-namespace)

// The I/O back-ends make different calls on the same operation: the buffer
// pool opens a sealed file O_DIRECT, falls back, and fills frames with its
// own pread; the mmap back-end maps the active file and each sealed one.
struct Backend {
  const char *name;
  bytecask::IoBackend io;
};

constexpr Backend kBackends[] = {
    {"pread", bytecask::IoBackend::Pread},
    {"buffer pool", bytecask::IoBackend::BufferPool},
    {"mmap", bytecask::IoBackend::Mmap},
};

// The pool must hold 2 x max_file_bytes. An operation on the default file
// size gets a small one, so the pool, and each run, stays cheap; none of
// them comes near it.
constexpr std::uint64_t kPoolFileBytes = 64 * 1024;
constexpr std::size_t kPoolBytes = 1024 * 1024;

auto on_backend(Options opts, const Backend &backend) -> Options {
  opts.io_backend = backend.io;
  if (backend.io == bytecask::IoBackend::BufferPool) {
    opts.max_file_bytes = std::min(opts.max_file_bytes, kPoolFileBytes);
    opts.buffer_pool.capacity_bytes = kPoolBytes;
  }
  return opts;
}

auto with_backend(std::string_view name, const Backend &backend)
    -> std::string {
  return std::format("{} ({})", name, backend.name);
}

// The pass a sweep makes over an operation's calls.
struct Pass {
  const char *name;
  SyscallFault mode;
  bool cascade;
};

constexpr Pass kPasses[] = {
    {"before", SyscallFault::before, false},
    {"after", SyscallFault::after, false},
    {"short", SyscallFault::short_io, false},
    {"before, and every call after it", SyscallFault::before, true},
};

// No operation here makes more calls than this; a sweep that gets there is
// not converging.
constexpr int kMaxCalls = 2000;

// BYTECASK_SWEEP_TRACE=1 prints each failed call: what the sweep covered.
void trace(std::string_view op, const Pass &pass, int n,
           const SyscallFaultReport &rep, bool threw) {
  static const bool on = std::getenv("BYTECASK_SWEEP_TRACE") != nullptr;
  if (!on) return;
  std::fprintf(stderr, "sweep %.*s [%s] N=%d %s%s\n",
               static_cast<int>(op.size()), op.data(), pass.name, n,
               rep.fired ? rep.what.c_str() : "(not reached)",
               threw ? " -> threw" : "");
}

auto same_stats(const bytecask::FileStats &a, const bytecask::FileStats &b)
    -> bool {
  return a.live_bytes == b.live_bytes && a.total_bytes == b.total_bytes &&
         a.min_sequence == b.min_sequence && a.max_sequence == b.max_sequence &&
         a.tombstone_bytes == b.tombstone_bytes &&
         a.marker_bytes == b.marker_bytes &&
         a.vacuum_floor == b.vacuum_floor;
}

// Opens two copies of what a clean close left in `dir`, one with serial
// recovery and one with parallel, and holds both to `expected` and to each
// other, file stats included. Each open adds an active file of its own, so
// only the files both saw are compared. Both open as followers, which recover
// the same state as a leader's open but append no ChangeMarker of their own.
void assert_reopens(const std::filesystem::path &dir, const KeyValues &expected,
                    std::uint64_t expected_next_seq, Options opts) {
  const auto twin = dir.parent_path() / (dir.filename().string() + "_parallel");
  std::filesystem::remove_all(twin);
  std::filesystem::copy(dir, twin);

  opts.initial_mode = bytecask::Mode::Follower;
  auto recover = [&](const std::filesystem::path &d, unsigned threads) {
    opts.recovery_threads = threads;
    auto db = DB::open(d, opts);
    assert_consistent(db);
    return fingerprint(db);
  };
  const auto serial = recover(dir, 1);
  const auto parallel = recover(twin, 4);

  check_key_values(serial.key_values, expected, "serial recovery");
  check_key_values(parallel.key_values, expected, "parallel recovery");
  if (expected_next_seq != 0) {
    INFO("next_seq must survive recovery");
    CHECK(serial.next_seq == expected_next_seq);
  }
  CHECK(parallel.next_seq == serial.next_seq);
  for (const auto &[stem, fs] : serial.file_stats) {
    const auto it = parallel.file_stats.find(stem);
    if (it == parallel.file_stats.end()) continue;
    INFO("file_stats for " << stem << " must match, serial and parallel");
    CHECK(same_stats(fs, it->second));
  }
}

auto one_of(const KeyValues &got, const std::vector<KeyValues> &states)
    -> bool {
  return std::ranges::find(states, got) != states.end();
}

auto on_disk_data_files(const std::filesystem::path &dir)
    -> std::vector<std::filesystem::path> {
  return sorted_paths(dir, ".data");
}

struct SweepReach {
  int post_rotation_failures{0};
  int post_rotation_sync_failures{0};
  int diverged_runs{0};
};

// General Rule 2: after a follower op degrades, resume() must leave the
// directory clean enough to diverge onto another history (promotion + write)
// instead of re-delivering the same slice, and reopen cleanly (serial,
// parallel, and after a power cut).
void sweep_step_diverge(const Operation &op, const Pass &pass, int n,
                        SweepReach *reach) {
  TempDir td;
  const auto dir = td.path / "db";
  const auto cut_resumed = td.path / "cut_resumed";
  bytecask::testing::ScopedPageCacheModel cache;

  SyscallFaultReport rep;
  KeyValues div_state;
  std::uint64_t div_next_seq = 0;
  bool did_diverge = false;
  {
    auto db = open_db(dir, op.opts);
    op.setup(*db);
    wait_hints_idle(*db);
    const auto baseline = key_values(*db);
    const auto after = op.transition(baseline);
    const auto partial_states =
        op.partial ? op.partial(baseline) : std::vector<KeyValues>{};

    {
      ScopedSyscallFaults faults{dir, pass.mode, n, pass.cascade};
      try {
        (void)op.run(*db);
      } catch (const std::exception &) {
      }
      wait_hints_idle(*db);
      rep = faults.report();
    }
    if (!db->is_degraded()) return;

    INFO(op.name << " (divergent history), fault " << pass.name << ", N = "
                 << n << ": " << (rep.fired ? rep.what : "not reached"));
    assert_resumable(*db);
    assert_data_files_match(dir, *db);
    const auto resumed = key_values(*db);
    if (resumed != baseline && !one_of(resumed, partial_states)) {
      check_key_values(resumed, after,
                       "resume() keeps or completes the transition");
    }

    db->set_mode(bytecask::Mode::Leader);
    const auto r =
        db->put({.sync = true}, to_bytes("~diverged"), to_bytes("d"));
    CHECK(r.durable);
    assert_consistent(*db);
    assert_data_files_match(dir, *db);
    div_state = key_values(*db);
    div_next_seq = db->engine_state()->next_seq;
    cache.model.copy_device(dir, cut_resumed);
    did_diverge = true;
    if (reach != nullptr) ++reach->diverged_runs;
  }
  if (!did_diverge) return;
  INFO(op.name << " (divergent history), fault " << pass.name << ", N = " << n
               << ": " << (rep.fired ? rep.what : "not reached"));
  assert_hints_durable(cache.model);
  assert_reopens(dir, div_state, div_next_seq, op.opts);
  {
    INFO("the cut taken after diverging");
    auto recovered = bytecask::testing::open_to_check(cut_resumed, op.opts);
    check_key_values(key_values(recovered), div_state,
                     "the device after diverging");
    assert_consistent(recovered);
  }
}

// One run of `op` with its n-th call failing. Returns false once the
// operation completes without reaching the fault.
auto sweep_step(const Operation &op, const Pass &pass, int n,
                SweepReach *reach = nullptr) -> bool {
  TempDir td;
  const auto dir = td.path / "db";
  const auto cut = td.path / "cut";
  const auto cut_resumed = td.path / "cut_resumed";
  bytecask::testing::ScopedPageCacheModel cache;

  SyscallFaultReport rep;
  KeyValues baseline;
  KeyValues after;
  KeyValues final_state;
  std::vector<KeyValues> partial_states;
  std::uint64_t final_next_seq = 0;
  bytecask::testing::PowerLossExpectation at_cut;
  bool was_degraded = false;
  {
    auto db = open_db(dir, op.opts);
    op.setup(*db);
    wait_hints_idle(*db);
    baseline = key_values(*db);
    after = op.transition(baseline);
    if (op.partial) partial_states = op.partial(baseline);
    const auto files_before = on_disk_data_files(dir).size();

    bool threw = false;
    bool did_work = false;
    {
      ScopedSyscallFaults faults{dir, pass.mode, n, pass.cascade};
      try {
        did_work = op.run(*db);
      } catch (const std::exception &) {
        threw = true;
      }
      wait_hints_idle(*db);
      rep = faults.report();
    }
    if (reach != nullptr && threw &&
        on_disk_data_files(dir).size() > files_before) {
      ++reach->post_rotation_failures;
      if (rep.what.starts_with("fdatasync(")) {
        ++reach->post_rotation_sync_failures;
      }
    }
    trace(op.name, pass, n, rep, threw);
    INFO(op.name << ", fault " << pass.name << ", N = " << n << ": "
                 << (rep.fired ? rep.what : "not reached"));
    if (!threw && op.returned) op.returned(after);
    if (!rep.fired) {
      REQUIRE_FALSE(threw);
      REQUIRE(did_work);
      REQUIRE_FALSE(db->is_degraded());
    }

    // The baseline or the whole transition, and the transition if the
    // operation returned.
    const auto live = key_values(*db);
    if (threw && live == baseline) {
      // Nothing published.
    } else {
      check_key_values(live, after, "the operation's whole transition");
    }
    assert_consistent(*db);

    const bool changed = !threw && after != baseline;
    at_cut = {.baseline = baseline,
              .after = after,
              .transition_last_seq =
                  changed ? db->engine_state()->next_seq - 1 : 0,
              .watermark = durable_watermark(*db)};
    if (changed) {
      INFO("a sync operation that returned must be durable");
      CHECK(at_cut.watermark >= at_cut.transition_last_seq);
    }
    cache.model.copy_device(dir, cut);  // power cut

    was_degraded = db->is_degraded();
    if (was_degraded) {
      assert_resumable(*db);
      assert_data_files_match(dir, *db);
      const auto resumed = key_values(*db);
      if (live == baseline &&
          (resumed == baseline || one_of(resumed, partial_states))) {
        // The transition never reached the file whole.
      } else {
        check_key_values(resumed, after, "resume() keeps or completes the transition");
      }
    } else if (!op.is_vacuum) {
      assert_data_files_match(dir, *db);
    }

    if (op.retry) {
      op.retry(*db);
      check_key_values(key_values(*db), after, "the operation, run again");
      assert_consistent(*db);
    }

    // The engine goes on: a write after the fault lands and recovers.
    if (op.takes_writes) {
      const auto r = db->put({.sync = true}, to_bytes("~probe"), to_bytes("p"));
      CHECK(r.durable);
    }
    final_state = key_values(*db);
    final_next_seq = db->engine_state()->next_seq;
    cache.model.copy_device(dir, cut_resumed);  // power cut
  }
  INFO(op.name << ", fault " << pass.name << ", N = " << n << ": "
               << (rep.fired ? rep.what : "not reached"));
  assert_hints_durable(cache.model);
  assert_reopens(dir, final_state, final_next_seq, op.opts);
  {
    INFO("the cut taken after the fault, before resume()");
    const auto durable =
        at_cut.transition_last_seq > 0 &&
        at_cut.watermark >= at_cut.transition_last_seq;
    if (!durable && !partial_states.empty() &&
        one_of(key_values(DB::open(cut, op.opts)), partial_states)) {
      // The device holds the transition's first units, whole.
    } else {
      assert_power_loss_outcome(cut, at_cut, op.opts);
    }
  }
  {
    // Everything published by then was synced, or resume() made it durable.
    INFO("the cut taken at the end");
    auto recovered = DB::open(cut_resumed, op.opts);
    check_key_values(key_values(recovered), final_state, "the device at the end");
    assert_consistent(recovered);
  }
  if (!op.takes_writes && was_degraded) {
    sweep_step_diverge(op, pass, n, reach);
  }
  return rep.fired;
}

auto sweep_with_reach(Operation op) -> std::map<std::string, SweepReach> {
  const auto backend = GENERATE(from_range(kBackends));
  op.name = with_backend(op.name, backend);
  op.opts = on_backend(op.opts, backend);
  std::map<std::string, SweepReach> reaches;
  for (const auto &pass : kPasses) {
    auto &reach = reaches[pass.name];
    int n = 1;
    while (sweep_step(op, pass, n, &reach)) {
      ++n;
      REQUIRE(n <= kMaxCalls);
    }
  }
  return reaches;
}

void sweep(Operation op) { (void)sweep_with_reach(std::move(op)); }

}  // namespace

// The interposers must see the calls the engine makes: if a toolchain spells
// one differently (pread64, a fortified variant), nothing is counted and the
// sweep proves nothing.
TEST_CASE("fault sweep: the interposers count the engine's calls",
          "[fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";

  ScopedSyscallFaults count_open{dir, SyscallFault::none, 0};
  auto db = open_db(dir, {});
  CHECK(count_open.report().calls > 0);

  {
    ScopedSyscallFaults count_put{dir, SyscallFault::after, 0};
    db->put({.sync = true}, to_bytes("k"), to_bytes("v"));
    // At least the append and its fdatasync.
    CHECK(count_put.report().calls >= 2);
  }
  {
    ScopedSyscallFaults fail_sync{dir, SyscallFault::before, 1, true};
    CHECK_THROWS_AS(db->put({.sync = true}, to_bytes("k"), to_bytes("w")),
                    std::system_error);
    const auto rep = fail_sync.report();
    CHECK(rep.fired);
    INFO(rep.what);
    CHECK(rep.what.find(dir.string()) != std::string::npos);
  }
  // Calls outside the directory are not the sweep's.
  {
    ScopedSyscallFaults elsewhere{td.path / "other", SyscallFault::before, 1,
                                  true};
    CHECK_NOTHROW(db->resume());
    CHECK(elsewhere.report().calls == 0);
  }
}

// The C++ standard library is linked statically so that std::filesystem's
// calls reach the interposers too (xmake.lua). Linked against the shared
// libstdc++, none of these would be counted.
TEST_CASE("fault sweep: the interposers count std::filesystem's calls",
          "[fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::filesystem::create_directories(dir);
  const auto from = dir / "a.tmp";
  const auto to = dir / "a";
  { std::ofstream{from} << "x"; }

  // names: the calls the standard library may make for it, any of which the
  // interposers must fail.
  auto fails = [&](SyscallFault mode, auto &&call,
                   std::initializer_list<std::string_view> names) {
    ScopedSyscallFaults faults{dir, mode, 1};
    CHECK_THROWS_AS(call(), std::filesystem::filesystem_error);
    const auto rep = faults.report();
    INFO(rep.what);
    CHECK(std::ranges::any_of(names, [&](std::string_view name) {
      return rep.what.starts_with(name);
    }));
  };
  // Before glibc 2.33, stat is an inline wrapper around __xstat, which
  // --wrap=stat does not see (xmake.lua, fault_sweep_link_guard): there the
  // call goes uncounted and nothing fails.
  auto stat_fails = [&](auto &&call) {
    {
      ScopedSyscallFaults probe{dir, SyscallFault::none, 0};
      (void)call();
      if (probe.report().calls == 0) {
        WARN("stat is not interposed on this libc");
        return;
      }
    }
    fails(SyscallFault::before, call, {"stat("});
  };
  stat_fails([&] { return std::filesystem::file_size(from); });
  stat_fails([&] { return std::filesystem::exists(from); });
  // libstdc++ opens the directory with openat, libc++ (the MemorySanitizer
  // build) with opendir.
  fails(SyscallFault::before,
        [&] { (void)std::filesystem::directory_iterator{dir}; },
        {"openat(", "opendir("});
  fails(SyscallFault::before,
        [&] { (void)std::filesystem::create_directory(dir / "sub"); },
        {"mkdir("});
  // Made, then reported failed: the rename landed.
  fails(SyscallFault::after, [&] { std::filesystem::rename(from, to); },
        {"rename("});
  CHECK(std::filesystem::exists(to));
  fails(SyscallFault::before, [&] { (void)std::filesystem::remove(to); },
        {"remove("});
  CHECK(std::filesystem::exists(to));
}

TEST_CASE("fault sweep: put", "[fault_sweep]") {
  sweep(put_operation());
}

TEST_CASE("fault sweep: del", "[fault_sweep]") {
  sweep(del_operation());
}

TEST_CASE("fault sweep: del_range", "[fault_sweep]") {
  sweep(del_range_operation());
}

TEST_CASE("fault sweep: apply_batch", "[fault_sweep]") {
  sweep(apply_batch_operation());
}

TEST_CASE("fault sweep: apply_batch on a snapshot", "[fault_sweep]") {
  sweep(based_batch_operation(true));
}

TEST_CASE("fault sweep: apply_batch on a read sequence", "[fault_sweep]") {
  sweep(based_batch_operation(false));
}

TEST_CASE("fault sweep: write across a rotation", "[fault_sweep]") {
  sweep(rotation_operation());
}

TEST_CASE("fault sweep: vacuum", "[fault_sweep]") {
  sweep(vacuum_operation());
}

TEST_CASE("fault sweep: vacuum with committed_snap", "[fault_sweep]") {
  sweep(vacuum_committed_snap_operation());
}

TEST_CASE("fault sweep: vacuum whole-file drop and floor sweep",
          "[fault_sweep]") {
  sweep(vacuum_floor_drop_and_sweep_operation());
}

TEST_CASE("fault sweep: create_manifest", "[fault_sweep]") {
  sweep(manifest_operation());
}

TEST_CASE("fault sweep: ingest", "[fault_sweep]") {
  sweep(ingest_operation());
}

TEST_CASE("fault sweep: ingest across a rotation", "[fault_sweep]") {
  const auto reaches = sweep_with_reach(ingest_rotation_operation());
  for (const auto &pass : kPasses) {
    const auto &r = reaches.at(pass.name);
    INFO("pass " << pass.name);
    CHECK(r.post_rotation_failures > 0);
    if (pass.mode != SyscallFault::short_io) {
      CHECK(r.post_rotation_sync_failures > 0);
    }
    CHECK(r.diverged_runs > 0);
  }
}

TEST_CASE("fault sweep: first write", "[fault_sweep]") {
  sweep(first_write_operation());
}

TEST_CASE("fault sweep: first ingest", "[fault_sweep]") {
  sweep(first_ingest_operation());
}

TEST_CASE("fault sweep: first promotion", "[fault_sweep]") {
  sweep(first_promotion_operation());
}

TEST_CASE("fault sweep: resume after a failed sync", "[fault_sweep]") {
  sweep(resume_unsynced_operation());
}

TEST_CASE("fault sweep: resume after a torn append", "[fault_sweep]") {
  sweep(resume_torn_operation());
}

// close() with an unsynced batch behind it. It returns only if every
// acknowledged write is durable; it is closed either way; and a reopen in the
// same process, where the page cache still holds the batch, recovers it.
TEST_CASE("fault sweep: close", "[fault_sweep]") {
  const auto backend = GENERATE(from_range(kBackends));
  const auto name = with_backend("close", backend);
  const auto opts = on_backend({.max_file_bytes = 512}, backend);
  for (const auto &pass : kPasses) {
    for (int n = 1;; ++n) {
      REQUIRE(n <= kMaxCalls);
      TempDir td;
      const auto dir = td.path / "db";
      const auto cut = td.path / "cut";
      bytecask::testing::ScopedPageCacheModel cache;

      SyscallFaultReport rep;
      KeyValues baseline;
      KeyValues full;
      bool threw = false;
      {
        auto db = open_db(dir, opts);
        seed(*db);
        baseline = key_values(*db);
        REQUIRE(db->apply_batch({.sync = false}, mixed_plan()));
        wait_hints_idle(*db);
        full = key_values(*db);
        {
          ScopedSyscallFaults faults{dir, pass.mode, n, pass.cascade};
          try {
            db->close();
          } catch (const std::exception &) {
            threw = true;
          }
          rep = faults.report();
        }
        trace(name, pass, n, rep, threw);
        INFO(name << ", fault " << pass.name << ", N = " << n << ": "
                             << (rep.fired ? rep.what : "not reached"));
        if (!rep.fired) REQUIRE_FALSE(threw);
        CHECK_THROWS_AS(db->put({}, to_bytes("late"), to_bytes("x")),
                        bytecask::DbClosed);
        cache.model.copy_device(dir, cut);  // power cut
      }
      INFO(name << ", fault " << pass.name << ", N = " << n << ": "
                           << (rep.fired ? rep.what : "not reached"));
      assert_hints_durable(cache.model);
      {
        auto recovered = DB::open(cut, opts);
        const auto got = key_values(recovered);
        if (threw && got == baseline) {
          // close() reported that the batch may not be durable.
        } else {
          check_key_values(got, full, "a close that returned made it durable");
        }
        assert_consistent(recovered);
      }
      assert_reopens(dir, full, 0, opts);
      if (!rep.fired) break;
    }
  }
}

namespace {

// DB::open under fault, on copies of one directory. A failed open must lose
// nothing: the open that follows it, and what a power cut leaves of it,
// recover every key.
void sweep_open(const std::filesystem::path &shape, const KeyValues &expected,
                const Options &opts, std::string_view name) {
  for (const auto &pass : kPasses) {
    for (int n = 1;; ++n) {
      REQUIRE(n <= kMaxCalls);
      TempDir td;
      const auto dir = td.path / "db";
      const auto cut = td.path / "cut";
      std::filesystem::copy(shape, dir);
      bytecask::testing::ScopedPageCacheModel cache;

      SyscallFaultReport rep;
      bool threw = false;
      {
        std::unique_ptr<DB> db;
        {
          ScopedSyscallFaults faults{dir, pass.mode, n, pass.cascade};
          try {
            db = open_db(dir, opts);
          } catch (const std::exception &) {
            threw = true;
          }
          rep = faults.report();
        }
        trace(name, pass, n, rep, threw);
        INFO(name << ", fault " << pass.name << ", N = " << n << ": "
                  << (rep.fired ? rep.what : "not reached"));
        if (!rep.fired) REQUIRE_FALSE(threw);
        if (db) {
          check_key_values(key_values(*db), expected, "an open that returned");
          assert_consistent(*db);
          CHECK_FALSE(db->is_degraded());
        }
        cache.model.copy_device(dir, cut);  // power cut
      }
      INFO(name << ", fault " << pass.name << ", N = " << n << ": "
                << (rep.fired ? rep.what : "not reached"));
      assert_hints_durable(cache.model);
      {
        auto recovered = DB::open(cut, opts);
        check_key_values(key_values(recovered), expected, "the device after the open");
        assert_consistent(recovered);
      }
      assert_reopens(dir, expected, 0, opts);
      if (!rep.fired) break;
    }
  }
}

}  // namespace

TEST_CASE("fault sweep: open after a clean close", "[fault_sweep]") {
  const auto backend = GENERATE(from_range(kBackends));
  const Options opts{.max_file_bytes = 512};
  TempDir td;
  const auto shape = td.path / "shape";
  KeyValues expected;
  {
    auto db = DB::open(shape, opts);
    expected = fill_files(db);
  }
  auto parallel = on_backend(opts, backend);
  auto serial = parallel;
  serial.recovery_threads = 1;
  sweep_open(shape, expected, serial,
             with_backend("open (clean, serial)", backend));
  sweep_open(shape, expected, parallel,
             with_backend("open (clean, parallel)", backend));
}

// The directory a killed process leaves: the file that was active has no
// hint and a preallocated tail, so open rewrites it, syncs it, cuts the tail
// and generates the hint.
TEST_CASE("fault sweep: open after a crash", "[fault_sweep]") {
  const auto backend = GENERATE(from_range(kBackends));
  const Options opts{.max_file_bytes = 512};
  TempDir td;
  const auto shape = td.path / "shape";
  KeyValues expected;
  {
    auto db = DB::open(td.path / "live", opts);
    expected = fill_files(db);
    std::filesystem::copy(td.path / "live", shape);
  }
  auto parallel = on_backend(opts, backend);
  auto serial = parallel;
  serial.recovery_threads = 1;
  sweep_open(shape, expected, serial,
             with_backend("open (crashed, serial)", backend));
  sweep_open(shape, expected, parallel,
             with_backend("open (crashed, parallel)", backend));
}

// Offline DB::truncate_after under fault, deleting newer files in descending
// sequence order and truncating a spanning file. Whatever call fails, a power
// cut always leaves a valid prefix >= target_seq with no holes, and retrying
// truncate_after converges to the exact state at target_seq.
TEST_CASE("fault sweep: truncate_after", "[fault_sweep][truncate_after]") {
  const Options opts{.max_file_bytes = 120};
  TempDir td_shape;
  const auto shape = td_shape.path / "shape";
  std::uint64_t expected_floor = 0;
  std::uint64_t target_seq = 0;
  bytecask::ChangeMarker target_marker{};
  KeyValues expected;
  {
    auto db = DB::open(shape, opts);
    // Seal the opening ChangeMarker into F1, then drop F2 whole so shape
    // carries a 20-byte header-only floor file with vacuum_floor > 0 below
    // target_seq.
    db.put({.sync = true}, to_bytes("k_anchor"), to_bytes("anchor_payload"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k_drop"),
           to_bytes("drop_payload_for_floor_file"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k_drop"),
           to_bytes("drop_replacement_payload"));
    (void)db.create_manifest();
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
    expected_floor = db.vacuum_floor();
    REQUIRE(expected_floor > 0);

    for (int i = 0; i < 10; ++i) {
      const auto r =
          db.put({.sync = true}, to_bytes(std::format("k{:02d}", i)),
                 to_bytes(std::format("val_{:02d}_payload", i)));
      if (i == 3) {
        target_seq = r.sequence;
        target_marker = db.snapshot().marker();
        expected = key_values(db);
      }
    }
    REQUIRE(target_seq > expected_floor);
    db.close();
  }

  for (const auto &pass : kPasses) {
    for (int n = 1;; ++n) {
      REQUIRE(n <= kMaxCalls);
      TempDir td;
      const auto dir = td.path / "db";
      const auto cut = td.path / "cut";
      std::filesystem::copy(shape, dir);
      bytecask::testing::ScopedPageCacheModel cache;

      SyscallFaultReport rep;
      bool threw = false;
      bool ok = false;
      {
        ScopedSyscallFaults faults{dir, pass.mode, n, pass.cascade};
        try {
          ok = DB::truncate_after(dir, target_seq, target_marker);
        } catch (const std::exception &) {
          threw = true;
        }
        rep = faults.report();
      }
      trace("truncate_after", pass, n, rep, threw);
      INFO("truncate_after, fault " << pass.name << ", N = " << n << ": "
                                    << (rep.fired ? rep.what : "not reached"));
      if (!rep.fired) {
        REQUIRE_FALSE(threw);
        REQUIRE(ok);
      }
      cache.model.copy_device(dir, cut);  // power cut

      // Whatever the power cut left must open cleanly with durable_sequence >=
      // target_seq and vacuum_floor preserved, and if truncate_after returned
      // true it must ALREADY equal expected; otherwise retrying truncate_after
      // on the cut must converge.
      {
        auto recovered = bytecask::testing::open_to_check(cut, opts);
        CHECK(recovered.durable_sequence() >= target_seq);
        CHECK(recovered.vacuum_floor() == expected_floor);
        assert_consistent(recovered);
        if (!threw && ok) {
          check_key_values(key_values(recovered), expected,
                           "power cut after successful truncate_after");
          CHECK(recovered.durable_sequence() == target_seq);
        }
      }
      REQUIRE(DB::truncate_after(cut, target_seq, target_marker));
      assert_reopens(cut, expected, target_seq + 1, opts);
      CHECK(bytecask::testing::open_to_check(cut, opts).vacuum_floor() ==
            expected_floor);

      // Retrying on dir itself always converges, serial and parallel.
      REQUIRE(DB::truncate_after(dir, target_seq, target_marker));
      assert_reopens(dir, expected, target_seq + 1, opts);
      CHECK(bytecask::testing::open_to_check(dir, opts).vacuum_floor() ==
            expected_floor);

      if (!rep.fired) break;
    }
  }
}

// ---- Chained counted faults (#355) ---------------------------------------
//
// The sweep above starts every step from a fresh database: one fault, one
// resume, done. This keeps one database and applies a seeded sequence of
// faults to it, so the state a fault meets is the state earlier faults left:
// files sealed by resume(), sequences advanced through failures, file_stats
// built across truncations, hints of cut files, and a fault landing inside
// resume() itself.
//
// A cycle arms one fault (a mode and a gap of counted calls) and runs
// operations from the sweep's table until it fires. A cycle that leaves the
// engine degraded is not resumed until the next cycle, whose armed fault is
// therefore counted through resume(); a resume the fault interrupted is
// retried with the fault lifted, bounded. After each fault the live state
// must be the baseline or the whole transition, and every kChainReopenEvery-th
// a cut is checked against the watermark rule and its settled state reopened
// serial and parallel, file_stats included.
//
// The gap is log-uniform over 1..kMaxGap so a run reaches both faults inside
// one operation and faults several operations apart. The seed and fault
// count come from BYTECASK_SWEEP_CHAIN_SEED and
// BYTECASK_SWEEP_CHAIN_FAULTS; BYTECASK_SWEEP_CHAIN_TRACE=1 prints each
// fault. The (call, mode) histogram at the end shows what the run reached.

namespace {

constexpr int kDefaultChainFaults = 60;
constexpr int kChainReopenEvery = 20;
constexpr int kMaxGap = 1000;
// The most operations one fault window runs before its gap is recorded as not
// reached, or the gap itself when that is larger.
constexpr int kMaxOpsPerFault = 256;
// A resume() a fault interrupted is retried with the fault lifted; this many
// failures in a row is a bug, not a retry.
constexpr int kMaxResumeRetries = 5;

// Unset is the default; a set value that is not an integer is a typo in a
// test knob, not a reason to run something else silently.
auto env_int(const char *name) -> std::optional<int> {
  const char *v = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  if (v == nullptr || *v == '\0') return std::nullopt;
  std::size_t used = 0;
  int value = 0;
  try {
    value = std::stoi(v, &used);
  } catch (const std::exception &) {
    used = 0;
  }
  if (used == 0 || v[used] != '\0')
    throw std::invalid_argument{
        std::format("{} must be an integer, got '{}'", name, v)};
  return value;
}

// The call a report names: "fdatasync" from "fdatasync(/db/x.data)".
auto call_of(std::string_view what) -> std::string {
  return std::string{what.substr(0, what.find('('))};
}

auto mode_name(SyscallFault mode) -> const char * {
  switch (mode) {
    case SyscallFault::none:
      return "none";
    case SyscallFault::before:
      return "before";
    case SyscallFault::after:
      return "after";
    case SyscallFault::short_io:
      return "short";
  }
  return "none";
}

struct FaultPlan {
  SyscallFault mode;
  int gap;
};

// Log-uniform over 1..kMaxGap: every order of magnitude is equally likely, so
// a run reaches a fault on the next call and one a thousand calls away.
auto draw_fault(std::mt19937_64 &rng) -> FaultPlan {
  constexpr std::array<SyscallFault, 3> kModes = {
      SyscallFault::before, SyscallFault::after, SyscallFault::short_io};
  const auto mode = kModes[std::uniform_int_distribution<std::size_t>{
      0, kModes.size() - 1}(rng)];
  const auto exponent =
      std::uniform_real_distribution<double>{0.0, std::log2(kMaxGap)}(rng);
  const auto gap = static_cast<int>(std::llround(std::pow(2.0, exponent)));
  return {.mode = mode, .gap = std::clamp(gap, 1, kMaxGap)};
}

// The state is read through the engine, so its calls must not count against
// the armed fault: a check would otherwise consume the gap it measures.
auto suspended_key_values(const DB &db) -> KeyValues {
  const bytecask::testing::SuspendSyscallFaults uncounted;
  return key_values(db);
}

// One operation under the armed fault: what it started from, the whole
// transition it owes, and the last sequence it assigned.
struct Step {
  KeyValues before;
  KeyValues after;
  std::uint64_t last_seq{0};
  bool threw{false};
  const Operation *op{nullptr};
};

auto run_step(DB &db, const Operation &op, const KeyValues &model) -> Step {
  Step s{.before = model, .after = op.transition(model), .op = &op};
  const auto seq_before = db.engine_state()->next_seq;
  try {
    (void)op.run(db);
  } catch (const std::exception &) {
    s.threw = true;
  }
  const auto seq_after = db.engine_state()->next_seq;
  s.last_seq = seq_after > seq_before ? seq_after - 1 : 0;
  return s;
}

// What the engine may hold between cycles: the visible state, and the pair a
// degraded resume() may still settle it between.
struct ChainState {
  KeyValues model;
  bool pending{false};
  KeyValues pending_after;
  std::uint64_t pending_last_seq{0};
};

// Checks what a step left and narrows `state` to it. A degraded engine that
// still shows the pre-step state may complete the transition in resume(), so
// the pair stays allowed until then; a published transition stays required.
void settle(DB &db, const Step &s, ChainState &state) {
  const auto live = suspended_key_values(db);
  if (s.threw) {
    INFO("a faulted step leaves the baseline or the whole transition");
    REQUIRE((live == s.before || live == s.after));
  } else {
    check_key_values(live, s.after, "the operation's whole transition");
    REQUIRE(live == s.after);
  }
  state.model = live;
  state.pending = db.is_degraded() && live == s.before;
  if (state.pending) {
    state.pending_after = s.after;
    state.pending_last_seq = s.last_seq;
  }
}

// One armed fault window: the step it left, whether it interrupted resume(),
// and its report.
struct Window {
  Step step;
  bool fault_in_resume{false};
  SyscallFaultReport report;
};

// Arms one fault and runs operations until it fires. A degraded engine's
// resume() is the first operation, so the gap counts through it; a fault that
// interrupts it is retried by the caller with the fault lifted.
auto run_window(DB &db, const std::filesystem::path &dir,
                const std::vector<Operation> &ops, const FaultPlan &plan,
                bool degraded, ChainState &state, std::mt19937_64 &rng)
    -> Window {
  Window w;
  w.step = {.before = state.model,
            .after = state.pending ? state.pending_after : state.model,
            .last_seq = state.pending ? state.pending_last_seq : 0};
  ScopedSyscallFaults faults{dir, plan.mode, plan.gap};
  if (degraded) {
    try {
      db.resume();
    } catch (const std::exception &) {
      w.step.threw = true;
    }
    w.fault_in_resume = w.step.threw;
    if (w.step.threw && !faults.fired())
      FAIL("resume() threw without the armed fault firing");
    if (!w.step.threw) {
      const auto live = suspended_key_values(db);
      INFO("resume() keeps or completes the transition");
      REQUIRE((live == w.step.before || live == w.step.after));
      state.model = live;
      state.pending = false;
      w.step = {.before = state.model, .after = state.model, .last_seq = 0};
    }
  }
  if (!w.step.threw) {
    const auto max_ops = std::max(kMaxOpsPerFault, plan.gap);
    for (int i = 0; i < max_ops && !faults.fired(); ++i) {
      if (db.is_degraded()) break;
      const auto &op = ops[std::uniform_int_distribution<std::size_t>{
          0, ops.size() - 1}(rng)];
      w.step = run_step(db, op, state.model);
      if (faults.fired()) break;
      if (w.step.threw)
        FAIL("an operation threw without the armed fault firing");
      settle(db, w.step, state);
    }
  }
  wait_hints_idle(db);
  w.report = faults.report();
  return w;
}

// A write after the fault lands, and the sequence a dropped transition
// advanced is represented on disk: recovery reconstructs next_seq from the
// highest sequence it finds, so a probe at the current next_seq keeps the
// settled cut's next_seq equal to the live one. The hint worker must finish
// before the probe syncs the file a resume() sealed, or the probe's sync hides
// a hint written over pages the device did not hold.
void probe_after_fault(DB &db, ChainState &state,
                       bytecask::testing::PageCacheModel &cache) {
  wait_hints_idle(db);
  assert_hints_durable(cache);
  const auto r = db.put({.sync = true}, to_bytes("~probe"), to_bytes("p"));
  REQUIRE(r.durable);
  state.model["~probe"] = bytes("p");
  wait_hints_idle(db);
}

// A resume() the fault interrupted is retried with the fault lifted; one that
// still fails is a bug, not a retry.
void retry_resume(DB &db) {
  for (int attempt = 0; attempt < kMaxResumeRetries; ++attempt) {
    try {
      db.resume();
      return;
    } catch (const std::exception &) {
    }
  }
  FAIL("resume() did not recover with the fault lifted");
}

void run_chain(const Backend &backend, std::uint64_t seed, int faults) {
  TempDir td;
  const auto dir = td.path / "db";
  bytecask::testing::ScopedPageCacheModel cache;
  auto opts = on_backend(Options{.max_file_bytes = 512}, backend);
  std::mt19937_64 rng{seed};

  const std::vector<Operation> ops = {
      put_operation(),     del_operation(),     del_range_operation(),
      apply_batch_operation(), rotation_operation(), vacuum_operation(),
      manifest_operation()};

  std::map<std::string, int> histogram;
  int reached = 0;
  int missed = 0;
  int resume_faults = 0;
  ChainState state;
  KeyValues &model = state.model;
  std::uint64_t next_seq = 0;

  {
    auto db = open_db(dir, opts);
    bytecask::testing::sweep_ops::seed(*db);
    wait_hints_idle(*db);
    model = suspended_key_values(*db);
    next_seq = db->engine_state()->next_seq;

    for (int cycle = 0; reached < faults && cycle < faults * 8; ++cycle) {
      // A faulted write leaves the engine degraded for the next cycle, whose
      // resume is then the first operation the armed fault counts through.
      const bool degraded = db->is_degraded();

      const auto plan = draw_fault(rng);
      const auto window =
          run_window(*db, dir, ops, plan, degraded, state, rng);
      const Step &step = window.step;
      const bool fault_in_resume = window.fault_in_resume;
      const auto &rep = window.report;

      if (!rep.fired) {
        ++missed;
        INFO("fault [" << mode_name(plan.mode) << "] gap " << plan.gap
                       << " was not reached");
        CHECK_FALSE(db->is_degraded());
        continue;
      }

      ++reached;
      if (fault_in_resume) ++resume_faults;
      histogram[std::format("{} [{}]", call_of(rep.what),
                            mode_name(plan.mode))]++;
      if (std::getenv("BYTECASK_SWEEP_CHAIN_TRACE") != nullptr) {  // NOLINT
        std::fprintf(stderr, "chain %s fault %d [%s] gap=%d %s%s\n",
                     backend.name, reached, mode_name(plan.mode), plan.gap,
                     rep.what.c_str(), fault_in_resume ? " (resume)" : "");
      }

      // Every kChainReopenEvery-th fault, a cut taken before resume(): the
      // baseline or the whole transition, under the watermark rule.
      const bool sampled = reached % kChainReopenEvery == 0;
      if (sampled) {
        const auto cut = td.path / std::format("cut_{}", reached);
        cache.model.copy_device(dir, cut);
        INFO("fault " << reached << " [" << mode_name(plan.mode) << "] "
                      << rep.what);
        assert_power_loss_outcome(
            cut,
            {.baseline = step.before,
             .after = step.after,
             .transition_last_seq = step.last_seq,
             .watermark = durable_watermark(*db)},
            opts);
      }

      // What a returned operation produced, once its calls no longer count.
      if (step.op != nullptr && !step.threw && step.op->returned)
        step.op->returned(step.after);

      assert_consistent(*db);
      settle(*db, step, state);

      // A fault that interrupted resume() is retried with the fault lifted.
      // One that interrupted a write is not: the next cycle's resume runs
      // under a fresh fault, so a fault can land inside it from the state the
      // earlier faults built.
      if (fault_in_resume && db->is_degraded()) {
        retry_resume(*db);
        const auto live = suspended_key_values(*db);
        REQUIRE((live == model ||
                 (state.pending && live == state.pending_after)));
        model = live;
        state.pending = false;
      }

      // A write after the fault lands, and the sequence a dropped transition
      // advanced is represented on disk.
      if (!db->is_degraded()) {
        if (fault_in_resume || (step.op != nullptr && !step.op->is_vacuum)) {
          assert_data_files_match(dir, *db);
        }
        probe_after_fault(*db, state, cache.model);
      }
      next_seq = db->engine_state()->next_seq;

      if (sampled && !db->is_degraded()) {
        const auto settled = td.path / std::format("settled_{}", reached);
        cache.model.copy_device(dir, settled);
        INFO("the settled state after " << reached << " faults");
        assert_reopens(settled, model, next_seq, opts);
      }
    }

    if (db->is_degraded()) {
      INFO("the chain ends degraded; resume() must recover it");
      assert_resumable(*db);
      assert_data_files_match(dir, *db);
      const auto live = suspended_key_values(*db);
      REQUIRE((live == model ||
               (state.pending && live == state.pending_after)));
      model = live;
      const auto r =
          db->put({.sync = true}, to_bytes("~probe"), to_bytes("p"));
      REQUIRE(r.durable);
      model["~probe"] = bytes("p");
    }
    wait_hints_idle(*db);
    next_seq = db->engine_state()->next_seq;

    // A power cut at the end, through the page-cache model, then the settled
    // state reopened serial and parallel.
    {
      const auto cut = td.path / "cut_end";
      cache.model.copy_device(dir, cut);
      assert_power_loss_outcome(cut, {.baseline = model, .after = model},
                                opts);
    }
    {
      const auto settled = td.path / "settled_end";
      cache.model.copy_device(dir, settled);
      assert_reopens(settled, model, next_seq, opts);
    }
  }

  assert_hints_durable(cache.model);
  assert_reopens(dir, model, next_seq, opts);
  CHECK(reached == faults);

  std::fprintf(stderr,
               "chained sweep (%s): seed=%llu faults=%d reached=%d missed=%d "
               "resume=%d\n",
               backend.name, static_cast<unsigned long long>(seed), faults,
               reached, missed, resume_faults);
  for (const auto &[what, n] : histogram)
    std::fprintf(stderr, "  %-24s %d\n", what.c_str(), n);
}

}  // namespace

TEST_CASE("fault sweep: a chained run of faults",
          "[fault_sweep][fault_sweep_chain]") {
  const auto seed = static_cast<std::uint64_t>(
      env_int("BYTECASK_SWEEP_CHAIN_SEED").value_or(355));
  const auto faults =
      env_int("BYTECASK_SWEEP_CHAIN_FAULTS").value_or(kDefaultChainFaults);
  REQUIRE(faults > 0);
  for (const auto &backend : kBackends) {
    INFO("backend " << backend.name);
    run_chain(backend, seed, faults);
  }
}

TEST_CASE("directory sync: resume() still syncs directory on retry after "
          "remove() fails post-unlink",
          "[dir_sync][degraded][resume][fault_sweep]") {
  TempDir td;
  const auto leader_dir = td.path / "leader";
  auto leader = DB::open(leader_dir);
  leader.put({.sync = true}, to_bytes("base"), to_bytes("b0"));
  const auto base_seq = leader.durable_sequence();
  struct Owned {
    std::uint64_t seq;
    bytecask::EntryType type;
    Bytes key;
    Bytes value;
  };
  auto export_slice = [](const DB &src, std::uint64_t from) {
    const auto snap = src.snapshot();
    auto batch = src.changes_since(snap, from);
    std::vector<Owned> owned;
    for (const auto &e : batch.entries) {
      owned.push_back({e.sequence, e.entry_type,
                       Bytes{e.key.begin(), e.key.end()},
                       Bytes{e.value.begin(), e.value.end()}});
    }
    return std::pair{batch.header, std::move(owned)};
  };
  const auto [hdr1, slice1] = export_slice(leader, 0);
  // Two 80-byte entries force exactly one rotation past the published active
  // file (max_file_bytes = 200), so failing the 2nd fdatasync leaves exactly
  // one uncommitted .data file on disk.
  for (int i = 0; i < 2; ++i) {
    leader.put({.sync = true}, to_bytes(std::format("r{:02d}", i)),
               to_bytes(std::string(80, static_cast<char>('a' + i))));
  }
  const auto [hdr2, slice2] = export_slice(leader, base_seq);
  auto make_views =
      [](const std::vector<Owned> &owned) -> std::vector<bytecask::DataEntryView> {
    std::vector<bytecask::DataEntryView> views;
    views.reserve(owned.size());
    for (const auto &o : owned) {
      views.push_back({o.seq, o.type, o.key, o.value});
    }
    return views;
  };

  const auto dir = td.path / "follower";
  const Options opts{.max_file_bytes = 200,
                     .initial_mode = bytecask::Mode::Follower};
  auto db = DB::open(dir, opts);
  db.ingest(hdr1, make_views(slice1));
  {
    bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
    fi.inj.fail_on_nth_match = 2;
    REQUIRE_THROWS_AS(db.ingest(hdr2, make_views(slice2)), std::system_error);
    REQUIRE(fi.inj.fired);
  }
  REQUIRE(db.is_degraded());
  REQUIRE(on_disk_data_files(dir).size() == db.file_stats().size() + 1);

  // cleanup_uncommitted_files calls remove(.hint.tmp), remove(.hint), then
  // remove(.data). Failing the 3rd unlink with SyscallFault::after removes the
  // uncommitted .data file on disk and then throws EIO before sync_directory
  // runs, leaving the engine degraded.
  {
    ScopedSyscallFaults faults{
        dir,
        {{.call = "unlink", .mode = SyscallFault::after, .nth = 3},
         {.call = "unlinkat", .mode = SyscallFault::after, .nth = 3},
         {.call = "remove", .mode = SyscallFault::after, .nth = 3}}};
    REQUIRE_THROWS_AS(db.resume(), std::system_error);
    const auto rep = faults.report();
    REQUIRE(rep.fired);
    REQUIRE(rep.what.find(".data") != std::string::npos);
  }
  CHECK(db.is_degraded());
  // Confirm the uncommitted file is already gone on disk so retry's remove()
  // calls all return false.
  REQUIRE(on_disk_data_files(dir).size() == db.file_stats().size());

  // Retrying resume() must STILL sync the directory before popping and
  // clearing degraded.
  {
    bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_resume_cleanup"};
    REQUIRE_THROWS_AS(db.resume(), std::system_error);
    REQUIRE(fi.inj.fired);
  }
  CHECK(db.is_degraded());

  // Once the directory sync succeeds, resume() clears degraded cleanly.
  REQUIRE_NOTHROW(db.resume());
  CHECK_FALSE(db.is_degraded());
  assert_data_files_match(dir, db);
  db.set_mode(bytecask::Mode::Leader);
  REQUIRE(db.put({.sync = true}, to_bytes("div"), to_bytes("ok")).durable);
  const auto expected = key_values(db);
  db.close();
  auto reopened = DB::open(dir, opts);
  CHECK(key_values(reopened) == expected);
}

TEST_CASE("vacuum rename_vacuum_copy cleans up placed copy when renameat2 "
          "fails after landing and retries failed removal on next vacuum",
          "[vacuum][fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  const Options opts{.max_file_bytes = 256};
  auto db = DB::open(dir, opts);
  db.put({.sync = true}, to_bytes("seed"), to_bytes(std::string(60, 's')));
  (void)db.create_manifest();
  // Sealed file with 1 live key + 1 overwritten key -> compaction candidate.
  db.put({.sync = true}, to_bytes("keep"), to_bytes(std::string(40, 'k')));
  db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(80, 'd')));
  (void)db.create_manifest();
  db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(80, 'e')));
  (void)db.create_manifest();
  const auto before = on_disk_data_files(dir);
  const auto expected = key_values(db);

  SECTION("renameat2 fails after placing copy: immediate cleanup removes it") {
    {
      ScopedSyscallFaults faults{
          dir, {{.call = "renameat2", .mode = SyscallFault::after, .nth = 1}}};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      const auto rep = faults.report();
      REQUIRE(rep.fired);
      CHECK(rep.what.starts_with("renameat2("));
    }
    CHECK_FALSE(db.is_degraded());
    CHECK(on_disk_data_files(dir) == before);
    assert_data_files_match(dir, db);
    CHECK(db.vacuum({.fragmentation_threshold = 0.0}));
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
  }

  SECTION("renameat2 fails after placing copy and immediate unlink also fails: "
          "next vacuum removes it") {
    {
      ScopedSyscallFaults faults{
          dir,
          {{.call = "renameat2", .mode = SyscallFault::after, .nth = 1},
           {.call = "unlink", .mode = SyscallFault::before, .nth = 1,
            .cascade = true},
           {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
            .cascade = true},
           {.call = "remove", .mode = SyscallFault::before, .nth = 1,
            .cascade = true}}};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      const auto rep = faults.report();
      REQUIRE(rep.fired);
    }
    CHECK_FALSE(db.is_degraded());
    // Placed copy is still on disk and tracked in vacuum_pending_unlinks_.
    REQUIRE(on_disk_data_files(dir).size() == before.size() + 1);
    assert_data_files_match(dir, db);

    // Next healthy vacuum cleans up the orphaned copy even at threshold 1.0.
    CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
    CHECK(on_disk_data_files(dir) == before);
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
  }

  SECTION("link fallback leaves both staged and final names: cleanup removes "
          "both") {
    {
      ScopedSyscallFaults faults{
          dir,
          {{.call = "renameat2",
            .mode = SyscallFault::before,
            .nth = 1,
            .cascade = true,
            .err = EINVAL},
           {.call = "unlink", .mode = SyscallFault::before, .nth = 1},
           {.call = "unlink", .mode = SyscallFault::before, .nth = 2}}};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      const auto rep = faults.report();
      REQUIRE(rep.failed.size() >= 3);
    }
    CHECK_FALSE(db.is_degraded());
    CHECK(on_disk_data_files(dir) == before);
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
  }

  db.close();
  auto reopened = DB::open(dir, opts);
  CHECK(key_values(reopened) == expected);
}

TEST_CASE("resume() succeeds when an unremoved vacuum copy cannot be deleted",
          "[degraded][resume][vacuum][fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  const Options opts{.max_file_bytes = 256};
  auto db = DB::open(dir, opts);
  db.put({.sync = true}, to_bytes("seed"), to_bytes(std::string(60, 's')));
  (void)db.create_manifest();
  // Sealed compaction candidate: one live key + one dead key.
  db.put({.sync = true}, to_bytes("keep"), to_bytes(std::string(40, 'k')));
  db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(100, 'd')));
  (void)db.create_manifest();
  // Unsynced overwrite in the active file so vacuum_make_durable() calls
  // fdatasync on the active file AFTER rename_vacuum_copy places the copy.
  db.put({.sync = false}, to_bytes("dead"), to_bytes(std::string(100, 'e')));
  const auto files_before = on_disk_data_files(dir);

  // Fail vacuum_make_durable's active-file sync (degrading the engine) AFTER
  // rename_vacuum_copy places the copy, AND fail every unlink so
  // ~VacuumCopyCleanup records the placed copy in both vacuum_pending_unlinks_
  // and uncommitted_files_ (without a serial).
  {
    bytecask::testing::ScopedFaultInjector sync_fault{""};
    db.test_before_vacuum_commit_ = [&] {
      sync_fault.inj.fail_at_name = "io_data_file_sync";
    };
    ScopedSyscallFaults unlink_faults{
        dir,
        {{.call = "unlink", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "remove", .mode = SyscallFault::before, .nth = 1,
          .cascade = true}}};
    REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    db.test_before_vacuum_commit_ = nullptr;
    REQUIRE(sync_fault.inj.fired);
    REQUIRE(unlink_faults.report().fired);
  }
  REQUIRE(db.is_degraded());
  REQUIRE(on_disk_data_files(dir).size() == files_before.size() + 1);

  // Even while unlinking the leftover vacuum copy keeps failing persistently,
  // resume() must succeed and bring the engine back to healthy.
  {
    ScopedSyscallFaults persistent_unlink{
        dir,
        {{.call = "unlink", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "remove", .mode = SyscallFault::before, .nth = 1,
          .cascade = true}}};
    REQUIRE_NOTHROW(db.resume());
    REQUIRE(persistent_unlink.report().fired);
  }
  CHECK_FALSE(db.is_degraded());
  assert_data_files_match(dir, db);
  REQUIRE(db.put({.sync = true}, to_bytes("after"), to_bytes("ok")).durable);
  const auto expected = key_values(db);

  // Once the unlink fault lifts, vacuum cleans up the leftover copy.
  CHECK(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK(on_disk_data_files(dir).size() == db.file_stats().size());
  assert_data_files_match(dir, db);
  db.close();
  auto reopened = DB::open(dir, opts);
  CHECK(key_values(reopened) == expected);
}

TEST_CASE("vacuum skips a source while its earlier unremoved copy is still on "
          "disk so open() stays clean",
          "[vacuum][recovery][fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  const Options opts{.max_file_bytes = 512};
  auto db = DB::open(dir, opts);
  // File 0: live anchor with ChangeMarker (0% frag).
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
  (void)db.create_manifest();

  // Source file S: holds x at seq N, a live key, and a dead key.
  db.put({.sync = true}, to_bytes("x"), to_bytes(std::string(40, 'x')));
  const auto seq_n = db.durable_sequence();
  db.put({.sync = true}, to_bytes("live"), to_bytes(std::string(40, 'l')));
  db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(120, 'd')));
  (void)db.create_manifest();

  // Overwrite dead in a newer sealed file so S is compactable.
  db.put({.sync = true}, to_bytes("dead"), to_bytes("d2"));
  (void)db.create_manifest();
  const auto before_c1 = on_disk_data_files(dir);

  // Step 2: vacuum places copy C1 of S, renameat2 fails post-placement, and
  // immediate removal also fails, leaving C1 on disk tracked with S's file_id.
  {
    ScopedSyscallFaults faults{
        dir,
        {{.call = "renameat2", .mode = SyscallFault::after, .nth = 1},
         {.call = "unlink", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "remove", .mode = SyscallFault::before, .nth = 1,
          .cascade = true}}};
    REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    REQUIRE(faults.report().fired);
  }
  CHECK_FALSE(db.is_degraded());
  REQUIRE(on_disk_data_files(dir).size() == before_c1.size() + 1);
  assert_data_files_match(dir, db);

  // Step 3: overwrite x so S has a newly dead entry at seq N.
  db.put({.sync = true}, to_bytes("x"), to_bytes("x2"));
  (void)db.create_manifest();
  const auto files_with_c1 = on_disk_data_files(dir);
  const auto expected = key_values(db);

  // Step 4: retry vacuum({retain_after = N}) while C1 still cannot be deleted.
  // S MUST be skipped so no second copy C2 is created beside C1.
  {
    ScopedSyscallFaults unlink_blocked{
        dir,
        {{.call = "unlink", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
          .cascade = true},
         {.call = "remove", .mode = SyscallFault::before, .nth = 1,
          .cascade = true}}};
    REQUIRE_THROWS_AS(
        db.vacuum({.fragmentation_threshold = 0.0, .retain_after = seq_n}),
        std::system_error);
    REQUIRE(unlink_blocked.report().fired);
  }
  CHECK(on_disk_data_files(dir) == files_with_c1);
  assert_data_files_match(dir, db);

  // Step 5: close and reopen (serial and parallel) must succeed cleanly —
  // never rejecting the directory as corrupt — and preserve all keys.
  db.close();
  for (const unsigned threads : {1U, 4U}) {
    const auto copy = td.path / std::format("reopen_{}", threads);
    std::filesystem::remove_all(copy);
    std::filesystem::copy(dir, copy);
    auto ro = opts;
    ro.recovery_threads = threads;
    auto reopened = DB::open(copy, ro);
    CHECK(key_values(reopened) == expected);
    CHECK(on_disk_data_files(copy).size() == reopened.file_stats().size());
  }
}

TEST_CASE("vacuum() returns false when retrying an unlink that already took "
          "effect on disk",
          "[vacuum][fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  const Options opts{.max_file_bytes = 256};
  auto db = DB::open(dir, opts);
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
  const auto with_f0 = on_disk_data_files(dir);
  (void)db.create_manifest();
  std::filesystem::path f_drop;
  for (const auto &p : on_disk_data_files(dir)) {
    if (!std::ranges::binary_search(with_f0, p)) f_drop = p;
  }
  REQUIRE_FALSE(f_drop.empty());

  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'a')));
  (void)db.create_manifest();
  db.put({.sync = true}, to_bytes("drop_k"), to_bytes(std::string(80, 'b')));
  (void)db.create_manifest();
  const auto expected = key_values(db);

  // Fail unlink(f_drop.data) with SyscallFault::after: f_drop.data is removed
  // on disk, yet vacuum_unlink_old_file throws and queues f_drop for retry.
  // vacuum_unlink_old_file calls remove(.hint) (unlink #1) then remove(.data)
  // (unlink #2).
  {
    ScopedSyscallFaults faults{
        dir,
        {{.call = "unlink", .mode = SyscallFault::after, .nth = 2},
         {.call = "unlinkat", .mode = SyscallFault::after, .nth = 2},
         {.call = "remove", .mode = SyscallFault::after, .nth = 2}}};
    REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    const auto rep = faults.report();
    REQUIRE(rep.fired);
    REQUIRE(rep.what.find(".data") != std::string::npos);
  }
  CHECK_FALSE(db.is_degraded());
  REQUIRE_FALSE(std::filesystem::exists(f_drop));

  // Retrying vacuum at threshold 1.0 drains the already-gone entry and must
  // return false because no .data file was actually freed on this call.
  CHECK_FALSE(db.vacuum({.fragmentation_threshold = 1.0}));
  CHECK(on_disk_data_files(dir).size() == db.file_stats().size());
  assert_data_files_match(dir, db);
  CHECK(key_values(db) == expected);
  db.close();
  auto reopened = DB::open(dir, opts);
  CHECK(key_values(reopened) == expected);
}

TEST_CASE("directory sync: vacuum syncs directory after removing leftover "
          "compaction copy before recompacting its source",
          "[dir_sync][vacuum][fault_sweep]") {
  TempDir td;
  const auto dir = td.path / "db";
  const Options opts{.max_file_bytes = 512};
  std::filesystem::path s_path;
  std::map<std::string, Bytes> expected;
  {
    auto db = DB::open(dir, opts);
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("keep"));
    const auto with_f0 = on_disk_data_files(dir);
    (void)db.create_manifest();
    for (const auto &p : on_disk_data_files(dir)) {
      if (!std::ranges::binary_search(with_f0, p)) s_path = p;
    }
    REQUIRE_FALSE(s_path.empty());

    // Source S: one live key + one dead key.
    db.put({.sync = true}, to_bytes("live"), to_bytes(std::string(40, 'l')));
    db.put({.sync = true}, to_bytes("dead"), to_bytes(std::string(120, 'd')));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("dead"), to_bytes("d2"));
    (void)db.create_manifest();
    expected = key_values(db);
    db.close();
  }
  // Reopen so every sealed file already has its .hint on disk and no
  // background hint write can race with fault injection below.
  auto db = DB::open(dir, opts);
  const auto before_c1 = on_disk_data_files(dir);

  SECTION("deferred cleanup in vacuum_drain_pending_unlinks") {
    // Place copy C1 of S and fail its immediate unlink so C1 sits in
    // vacuum_pending_unlinks_ guarding S.
    {
      ScopedSyscallFaults faults{
          dir,
          {{.call = "renameat2", .mode = SyscallFault::after, .nth = 1},
           {.call = "unlink", .mode = SyscallFault::before, .nth = 1,
            .cascade = true},
           {.call = "unlinkat", .mode = SyscallFault::before, .nth = 1,
            .cascade = true},
           {.call = "remove", .mode = SyscallFault::before, .nth = 1,
            .cascade = true}}};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      REQUIRE(faults.report().fired);
    }
    REQUIRE(on_disk_data_files(dir).size() == before_c1.size() + 1);
    assert_data_files_match(dir, db);

    // Fail io_dir_sync_vacuum_copy_cleanup: C1 is unlinked on disk, but the
    // entry must stay in vacuum_pending_unlinks_ so S is NOT re-compacted yet.
    {
      bytecask::testing::ScopedFaultInjector fi{
          "io_dir_sync_vacuum_copy_cleanup"};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      REQUIRE(fi.inj.fired);
    }
    CHECK(on_disk_data_files(dir) == before_c1);
    CHECK(std::filesystem::exists(s_path));
    assert_data_files_match(dir, db);

    // Even though C1 is already gone on disk, retrying vacuum() must STILL run
    // io_dir_sync_vacuum_copy_cleanup before unlocking S for compaction.
    {
      bytecask::testing::ScopedFaultInjector fi{
          "io_dir_sync_vacuum_copy_cleanup"};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      REQUIRE(fi.inj.fired);
    }
    CHECK(on_disk_data_files(dir) == before_c1);
    CHECK(std::filesystem::exists(s_path));

    // Once the directory sync succeeds, the guard clears and S is compacted.
    CHECK(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK_FALSE(std::filesystem::exists(s_path));
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
    db.close();
    auto reopened = DB::open(dir, opts);
    CHECK(key_values(reopened) == expected);
  }

  SECTION("immediate cleanup in ~VacuumCopyCleanup guards source on sync failure") {
    // Abort vacuum after C1 is placed so ~VacuumCopyCleanup removes C1
    // immediately, while failing io_dir_sync_vacuum_copy_cleanup: S must stay
    // guarded until a subsequent vacuum() succeeds in syncing the directory.
    {
      bytecask::testing::ScopedFaultInjector fi{
          "io_dir_sync_vacuum_copy_cleanup"};
      db.test_before_vacuum_commit_ = [] [[noreturn]] {
        throw std::runtime_error("abort before vacuum commit");
      };
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::runtime_error);
      db.test_before_vacuum_commit_ = nullptr;
      REQUIRE(fi.inj.fired);
    }
    CHECK(on_disk_data_files(dir) == before_c1);
    CHECK(std::filesystem::exists(s_path));
    assert_data_files_match(dir, db);

    // Next vacuum() must still run io_dir_sync_vacuum_copy_cleanup before
    // allowing S to be compacted.
    {
      bytecask::testing::ScopedFaultInjector fi{
          "io_dir_sync_vacuum_copy_cleanup"};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      REQUIRE(fi.inj.fired);
    }
    CHECK(std::filesystem::exists(s_path));

    CHECK(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK_FALSE(std::filesystem::exists(s_path));
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
    db.close();
    auto reopened = DB::open(dir, opts);
    CHECK(key_values(reopened) == expected);
  }

  SECTION("failed .hint removal in ~VacuumCopyCleanup keeps .data queued with no orphan .hint") {
    const auto list_hints = [&] {
      std::vector<std::filesystem::path> out;
      for (const auto &e : std::filesystem::directory_iterator{dir}) {
        if (e.path().extension() == ".hint") out.push_back(e.path());
      }
      std::ranges::sort(out);
      return out;
    };
    const auto hints_before = list_hints();

    // Fail io_dir_sync_hint (after C1.hint is renamed into place) and fail the
    // 2nd unlink in ~VacuumCopyCleanup (1st is .hint.tmp, 2nd is .hint): C1.data
    // must stay on disk alongside C1.hint and be queued in vacuum_pending_unlinks_.
    {
      bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_hint"};
      ScopedSyscallFaults faults{
          dir,
          {{.call = "unlink", .mode = SyscallFault::before, .nth = 2},
           {.call = "unlinkat", .mode = SyscallFault::before, .nth = 2},
           {.call = "remove", .mode = SyscallFault::before, .nth = 2}}};
      REQUIRE_THROWS_AS(db.vacuum({.fragmentation_threshold = 0.0}),
                        std::system_error);
      REQUIRE(fi.inj.fired);
      REQUIRE(faults.report().fired);
    }
    // Both C1.data and C1.hint stay paired on disk (no orphaned .hint without .data).
    CHECK(on_disk_data_files(dir).size() == before_c1.size() + 1);
    CHECK(list_hints().size() == hints_before.size() + 1);
    assert_data_files_match(dir, db);

    // Next vacuum() cleans both C1.hint and C1.data cleanly and returns true.
    CHECK(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK(on_disk_data_files(dir) == before_c1);
    CHECK(list_hints() == hints_before);
    assert_data_files_match(dir, db);
    CHECK(key_values(db) == expected);
    db.close();
    auto reopened = DB::open(dir, opts);
    CHECK(key_values(reopened) == expected);
  }
}
