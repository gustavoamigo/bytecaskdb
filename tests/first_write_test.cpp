// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The active data file is created by the first write, not by the open (#748;
// docs/bytecask_design.md, "The active file is created by the first write").
// CONTRACT.md: an open that writes nothing adds no data file, a leader's
// first write starts a new history, and a first write that cannot create its
// file degrades the engine. The sweeps run the same first writes with every
// call and allocation failed in turn ("first write", "first ingest" and
// "first promotion" in tests/sweep_operations.h).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "fault_injector.h"

import bytecask;

#include "proof/invariants.h"

namespace {

using bytecask::ChangeMarker;
using bytecask::DB;
using bytecask::EntryType;
using bytecask::kOriginMarker;
using bytecask::Mode;
using bytecask::PlanRefusal;
using bytecask::WritePlan;
using bytecask::testing::collect_changes;
using bytecask::testing::ScopedFaultInjector;
using bytecask::testing::ScopedPageCacheModel;
using bytecask::testing::to_bytes;
using bytecask::testing::to_string;

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    auto tpl = (std::filesystem::temp_directory_path() / "bcdb_first_XXXXXX")
                   .string();
    REQUIRE(::mkdtemp(tpl.data()) != nullptr);
    path = tpl;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  TempDir(const TempDir &) = delete;
  auto operator=(const TempDir &) -> TempDir & = delete;
};

// Every data file in dir, by name and size.
auto data_files(const std::filesystem::path &dir)
    -> std::set<std::pair<std::string, std::uintmax_t>> {
  std::set<std::pair<std::string, std::uintmax_t>> out;
  for (const auto &e : std::filesystem::directory_iterator{dir})
    if (e.path().extension() == ".data")
      out.emplace(e.path().filename().string(), e.file_size());
  return out;
}

auto opts(Mode mode) -> bytecask::Options { return {.initial_mode = mode}; }

auto value_of(DB &db, std::string_view key) -> std::string {
  bytecask::Bytes out;
  return db.get({}, to_bytes(key), out) ? to_string(out) : "(absent)";
}

// k -> v0 in one sealed file, below a marker at 1.
void seed(const std::filesystem::path &dir) {
  auto db = DB::open(dir);
  REQUIRE(db.put({}, to_bytes("k"), to_bytes("v0")).sequence == 2);
}

auto one_put() -> std::array<bytecask::DataEntryView, 1> {
  return {{{1, EntryType::Put, to_bytes("i"), to_bytes("ingested")}}};
}

}  // namespace

TEST_CASE("an open that writes nothing adds no data file", "[first_write]") {
  TempDir td;
  const auto dir = td.path / "db";
  const bool existing = GENERATE(false, true);
  const auto mode = GENERATE(Mode::Leader, Mode::Follower);
  INFO("existing " << existing << ", leader " << (mode == Mode::Leader));
  std::uint64_t last = 0;
  if (existing) {
    seed(dir);
    last = 2;
  }
  const auto before =
      existing ? data_files(dir)
               : std::set<std::pair<std::string, std::uintmax_t>>{};
  REQUIRE(before.size() == (existing ? 1 : 0));
  {
    // Everything but a write works without an active file, and none of it
    // makes one.
    auto db = DB::open(dir, opts(mode));
    CHECK(db.stats().at("bytecask.bytes_written") == 0);
    CHECK(db.durable_sequence() == last);
    CHECK(db.snapshot().sequence() == last);
    CHECK(value_of(db, "k") == (existing ? "v0" : "(absent)"));
    {
      const auto snap = db.snapshot();
      CHECK(collect_changes(db.changes_since(snap, 0)).entries.size() == last);
    }
    const auto manifest = db.create_manifest();
    CHECK(manifest.through_sequence == last);
    CHECK(manifest.files.size() == before.size());
    CHECK_FALSE(db.vacuum());
    db.resume();  // healthy: no effect
    // An empty plan is no write, synced or not: what a host's timer sends.
    if (mode == Mode::Leader) {
      CHECK(db.apply_batch({.sync = false}, WritePlan{}));
      CHECK(db.apply_batch({.sync = true}, WritePlan{})->durable);
      CHECK(db.stats().at("bytecask.fsyncs") == 0);
    }
    db.set_mode(Mode::Follower);
    CHECK(db.mode() == Mode::Follower);
    CHECK_FALSE(db.is_degraded());
    CHECK(data_files(dir) == before);
    db.close();
  }
  CHECK(data_files(dir) == before);
  auto db = DB::open(dir);  // destroyed without close()
  CHECK(db.durable_sequence() == last);
}

TEST_CASE("a leader's first call to a write method creates the data file, "
          "its marker ahead of the write",
          "[first_write]") {
  struct Call {
    const char *name;
    std::uint64_t entries;  // the write's own
    std::function<void(DB &)> run;
  };
  const std::vector<Call> calls{
      {"put", 1,
       [](DB &db) { db.put({}, to_bytes("n"), to_bytes("v")); }},
      {"del", 1, [](DB &db) { CHECK(db.del({}, to_bytes("k"))); }},
      {"del_range", 1,
       [](DB &db) { db.del_range({}, to_bytes("a"), to_bytes("b")); }},
      {"apply_batch", 4,
       [](DB &db) {
         WritePlan plan;
         plan.put(to_bytes("n"), to_bytes("v"));
         plan.del(to_bytes("k"));
         CHECK(db.apply_batch({}, std::move(plan)));
       }},
      // The calls that write nothing of their own are no exception.
      {"del of an absent key", 0,
       [](DB &db) { CHECK_FALSE(db.del({}, to_bytes("none"))); }},
      {"plan of guards alone", 0,
       [](DB &db) {
         WritePlan plan;
         plan.ensure_present(to_bytes("k"));
         CHECK(db.apply_batch({}, std::move(plan)));
       }},
      {"refused plan", 0,
       [](DB &db) {
         WritePlan plan;
         plan.ensure_absent(to_bytes("k"));
         plan.put(to_bytes("k"), to_bytes("v"));
         CHECK_FALSE(db.apply_batch({}, std::move(plan)));
       }},
  };
  for (const auto &call : calls) {
    INFO(call.name);
    TempDir td;
    const auto dir = td.path / "db";
    seed(dir);
    const auto sealed = data_files(dir);
    auto db = DB::open(dir);
    call.run(db);
    CHECK(data_files(dir).size() == sealed.size() + 1);
    CHECK(db.snapshot().sequence() == 3 + call.entries);
    CHECK(db.snapshot().marker().since_sequence == 3);
    // Durable together: one fdatasync covers the marker and the write.
    if (call.entries != 0) CHECK(db.stats().at("bytecask.fsyncs") == 1);
  }
}

TEST_CASE("a follower's first ingest creates the data file and no marker",
          "[first_write][replication]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, opts(Mode::Follower));
  db.ingest({}, one_put());
  CHECK(data_files(dir).size() == 1);
  CHECK(db.durable_sequence() == 1);
  CHECK(db.snapshot().marker() == kOriginMarker);
}

TEST_CASE("a first promotion creates the data file and writes one marker",
          "[first_write][replication]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, opts(Mode::Follower));
  db.set_mode(Mode::Leader);
  CHECK(data_files(dir).size() == 1);
  CHECK(db.durable_sequence() == 1);  // the marker, and nothing else
  CHECK(db.snapshot().marker().since_sequence == 1);
  CHECK(db.put({}, to_bytes("k"), to_bytes("v")).sequence == 2);
}

TEST_CASE("concurrent first writers create one file and one marker",
          "[first_write][concurrency]") {
  for (int round = 0; round < 20; ++round) {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir);
    std::vector<std::thread> writers;
    for (int i = 0; i < 8; ++i)
      writers.emplace_back([&db, i] {
        const auto k = std::format("k{}", i);
        db.put({.sync = i % 2 == 0}, to_bytes(k), to_bytes(k));
      });
    for (auto &w : writers) w.join();
    CHECK(data_files(dir).size() == 1);
    CHECK(db.snapshot().sequence() == 9);
    CHECK(db.snapshot().marker().since_sequence == 1);
    for (int i = 0; i < 8; ++i)
      CHECK(value_of(db, std::format("k{}", i)) == std::format("k{}", i));
  }
}

// CONTRACT.md, "A leader's first write starts a new history". What a power
// cut takes from an unsynced run, the next run's writes reuse the sequences
// of: a plan read on the lost run must not be taken for one read on the
// recovered one. A synced first write carries its marker with it.
TEST_CASE("a power cut around the first write keeps its marker with it",
          "[first_write][fsyncgate][read_sequence]") {
  TempDir td;
  const auto dir = td.path / "db";
  const auto cut = td.path / "cut";
  seed(dir);
  const bool sync = GENERATE(true, false);
  INFO("sync " << sync);
  std::uint64_t read_seq = 0;
  ChangeMarker read_marker;
  {
    ScopedPageCacheModel cache;
    auto db = DB::open(dir);
    db.put({.sync = sync}, to_bytes("k"), to_bytes("v1"));
    const auto snap = db.snapshot();
    read_seq = snap.sequence();
    read_marker = snap.marker();
    cache.model.copy_device(dir, cut);
  }
  REQUIRE(read_seq == 4);
  auto db = DB::open(cut);
  CHECK(value_of(db, "k") == (sync ? "v1" : "v0"));
  CHECK(db.durable_sequence() == (sync ? 4 : 2));
  CHECK((db.snapshot().marker() == read_marker) == sync);
  // The write that reuses the lost run's sequences, or follows the kept ones.
  const auto next = db.put({}, to_bytes("other"), to_bytes("x")).sequence;
  CHECK(next == (sync ? 6 : 4));
  CHECK(db.snapshot().marker() != read_marker);
  WritePlan plan{read_seq, read_marker};
  plan.put(to_bytes("k"), to_bytes("v2"));
  const auto r = db.apply_batch({}, std::move(plan));
  CHECK(r.has_value() == sync);
  if (!sync) {
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error() == PlanRefusal::TooOld);
  }
}

// CONTRACT.md, "A failed write is never acknowledged": the steps that create
// the file and write its marker are the write's own. A failure in one
// degrades the engine, publishes nothing, and resume() then the same call
// complete it.
TEST_CASE("a first write that cannot create its file or write its marker "
          "degrades until resume()",
          "[first_write][degraded][resume]") {
  struct Case {
    const char *name;
    Mode mode;
    std::uint64_t entries;  // through the last, marker included
    std::function<void(DB &)> run;
  };
  const std::vector<Case> cases{
      {"put", Mode::Leader, 2,
       [](DB &db) { db.put({}, to_bytes("n"), to_bytes("v")); }},
      {"ingest", Mode::Follower, 1,
       [](DB &db) { db.ingest({}, one_put()); }},
      {"set_mode(Leader)", Mode::Follower, 1,
       [](DB &db) { db.set_mode(Mode::Leader); }},
  };
  for (const auto &c : cases) {
    for (const auto *step : {"io_dir_sync_open", "io_data_file_append"}) {
      INFO(c.name << " at " << step);
      TempDir td;
      const auto dir = td.path / "db";
      {
        auto db = DB::open(dir, opts(c.mode));
        {
          ScopedFaultInjector fi{step};
          CHECK_THROWS_AS(c.run(db), std::system_error);
        }
        CHECK(db.is_degraded());
        CHECK(db.mode() == c.mode);
        CHECK(db.snapshot().sequence() == 0);
        CHECK(db.stats().at("bytecask.io_errors") == 1);
        CHECK_THROWS_AS(c.run(db), bytecask::DbDegraded);
        REQUIRE_NOTHROW(db.resume());
        CHECK_FALSE(db.is_degraded());
        REQUIRE_NOTHROW(c.run(db));
        CHECK(db.durable_sequence() == c.entries);
      }
      auto db = DB::open(dir, opts(Mode::Follower));
      CHECK(db.durable_sequence() == c.entries);
    }
  }
}

// CONTRACT.md, *`close`* and *`resume()`*: both answer for the writes that
// were acknowledged. The history marker a first write or a promotion puts in
// the file is not one, so a call that fails with its marker unsynced leaves
// nothing for close() to report lost, nor for resume() to insist on when the
// kernel has dropped the pages the failed fdatasync marked clean.
TEST_CASE("a first write or promotion that fails leaves its marker "
          "unacknowledged",
          "[first_write][degraded][resume][fsyncgate]") {
  struct Case {
    const char *name;
    Mode mode;
    std::function<void(DB &)> run;
  };
  const std::vector<Case> cases{
      {"put", Mode::Leader,
       [](DB &db) { db.put({}, to_bytes("n"), to_bytes("v")); }},
      {"del of an absent key", Mode::Leader,
       [](DB &db) { (void)db.del({}, to_bytes("none")); }},
      {"unsynced refused plan", Mode::Leader,
       [](DB &db) {
         WritePlan plan;
         plan.ensure_absent(to_bytes("k"));
         plan.put(to_bytes("k"), to_bytes("v"));
         (void)db.apply_batch({.sync = false}, std::move(plan));
       }},
      {"set_mode(Leader)", Mode::Follower,
       [](DB &db) { db.set_mode(Mode::Leader); }},
  };
  for (const auto &c : cases) {
    for (const auto *step : {"io_data_file_append", "io_data_file_sync"}) {
      INFO(c.name << " at " << step);
      TempDir td;
      const auto dir = td.path / "db";
      seed(dir);
      const auto sealed = data_files(dir);
      const auto fail = [&](DB &db) {
        ScopedFaultInjector fi{step};
        REQUIRE_THROWS_AS(c.run(db), std::system_error);
        REQUIRE(db.is_degraded());
        CHECK(db.snapshot().sequence() == 2);
        CHECK(db.snapshot().marker().since_sequence == 1);
      };
      {
        auto db = DB::open(dir, opts(c.mode));
        fail(db);
        CHECK_NOTHROW(db.close());
      }
      auto db = DB::open(dir, opts(c.mode));
      const auto before = data_files(dir);
      {
        ScopedFaultInjector fi{step};
        REQUIRE_THROWS_AS(c.run(db), std::system_error);
      }
      for (const auto &[name, size] : data_files(dir)) {
        if (std::ranges::any_of(before, [&](const auto &f) {
              return f.first == name;
            }))
          continue;
        // What a read finds once the pages are gone: the device's zeros.
        std::fstream file{dir / name,
                          std::ios::in | std::ios::out | std::ios::binary};
        const std::string zeros(std::min<std::uintmax_t>(size, 4096), '\0');
        file.write(zeros.data(), std::ssize(zeros));
        REQUIRE(file.good());
      }
      REQUIRE_NOTHROW(db.resume());
      CHECK(value_of(db, "k") == "v0");
      REQUIRE_NOTHROW(c.run(db));
      CHECK_NOTHROW(db.close());
      CHECK(data_files(dir).size() > sealed.size());
    }
  }
}

TEST_CASE("resume() creates no data file, and the write after it starts a new "
          "history",
          "[first_write][resume]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  db.put({}, to_bytes("k"), to_bytes("v0"));  // 2, the marker 1
  {
    ScopedFaultInjector fi{"io_data_file_sync"};
    REQUIRE_THROWS_AS(db.put({}, to_bytes("k"), to_bytes("v1")),
                      std::system_error);
  }
  const auto files = data_files(dir).size();
  db.resume();
  CHECK(data_files(dir).size() == files);
  const auto resumed = db.snapshot().marker();
  CHECK(resumed.since_sequence == 1);
  // Degraded and resumed again with no file between: still none.
  {
    ScopedFaultInjector fi{"io_dir_sync_open"};
    REQUIRE_THROWS_AS(db.put({}, to_bytes("k"), to_bytes("v2")),
                      std::system_error);
  }
  db.resume();
  CHECK(db.snapshot().marker() == resumed);
  const auto last = db.snapshot().sequence();
  CHECK(db.put({}, to_bytes("k"), to_bytes("v3")).sequence == last + 2);
  CHECK(db.snapshot().marker().since_sequence == last + 1);
  db.close();
  auto reopened = DB::open(dir);
  CHECK(value_of(reopened, "k") == "v3");
}

// CONTRACT.md, Limits, "File ids": without an id for its first file a
// database still opens and reads; writes are refused and nothing degrades.
TEST_CASE("without a file id for the first write the database still reads",
          "[first_write][limits]") {
  TempDir td;
  const auto dir = td.path / "db";
  const auto mode = GENERATE(Mode::Leader, Mode::Follower);
  seed(dir);
  const auto before = data_files(dir);
  auto db = DB::open(dir, opts(mode));
  db.test_set_next_file_id(bytecask::KeyDirEntry::kMaxFileId + 1);
  const auto exhausted = Catch::Matchers::ContainsSubstring("exhausted");
  if (mode == Mode::Leader) {
    CHECK_THROWS_WITH(db.put({}, to_bytes("k"), to_bytes("v")), exhausted);
  } else {
    CHECK_THROWS_WITH(db.set_mode(Mode::Leader), exhausted);
    const std::vector<bytecask::DataEntryView> slice{
        {3, EntryType::Put, to_bytes("k"), to_bytes("v")}};
    const auto marker = db.snapshot().marker();
    CHECK_THROWS_WITH(db.ingest({.marker = marker, .from_sequence = 2}, slice),
                      exhausted);
  }
  CHECK_FALSE(db.is_degraded());
  CHECK(value_of(db, "k") == "v0");
  CHECK(data_files(dir) == before);
}

// docs/bytecask_design.md, "Checking a plan by its read sequence": the marker
// a first write adds removes no key, so a read at the last sequence before
// the open is checked like any other, an absent key included. One made below
// a write from before the open is not: the delete log starts at the open.
TEST_CASE("a plan read at the last sequence before a reopen can be checked",
          "[first_write][read_sequence]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::array<std::pair<std::uint64_t, ChangeMarker>, 2> reads;
  {
    auto db = DB::open(dir);
    for (auto &read : reads) {
      db.put({}, to_bytes("k"), to_bytes("v"));
      const auto snap = db.snapshot();
      read = {snap.sequence(), snap.marker()};
    }
  }
  auto db = DB::open(dir);
  auto put_absent = [&db](const auto &read) {
    WritePlan plan{read.first, read.second};
    plan.put(to_bytes("absent"), to_bytes("v"));
    return db.apply_batch({}, std::move(plan));
  };
  const auto older = put_absent(reads[0]);
  REQUIRE_FALSE(older.has_value());
  CHECK(older.error() == PlanRefusal::TooOld);
  CHECK(put_absent(reads[1]).has_value());
}
