// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The C++20 header API (include/bytecask.hpp), which out-of-tree callers
// such as the MariaDB plugin use. Its Snapshot and WritePlan wrap the
// engine's behind a pointer, so a moved-from one holds none: every use of it
// must throw rather than dereference it, except WritePlan::read_sequence(),
// which returns nullopt.

#include "../include/bytecask.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

auto bytes(std::string_view s) -> bytecask::BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}

struct TempDir {
  std::filesystem::path path;
  TempDir()
      : path{std::filesystem::temp_directory_path() /
             ("bytecask_hpp_test_" + std::to_string(::getpid()) + "_" +
              std::to_string(counter()++))} {
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  TempDir(const TempDir &) = delete;
  auto operator=(const TempDir &) -> TempDir & = delete;

private:
  static auto counter() -> int & {
    static int n = 0;
    return n;
  }
};

} // namespace

TEST_CASE("header API: a moved-from WritePlan throws instead of reading a "
          "plan it no longer holds",
          "[hpp]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  bytecask::WritePlan plan;
  plan.put(bytes("k"), bytes("v"));
  REQUIRE(db.apply_batch({}, std::move(plan)).has_value());

  // The plan apply_batch took is moved from.
  CHECK_FALSE(plan.read_sequence().has_value());  // NOLINT(bugprone-use-after-move)
  CHECK_FALSE(plan.read_marker().has_value());
  CHECK_THROWS_AS((void)plan.empty(), std::logic_error);
  CHECK_THROWS_AS((void)plan.writes(), std::logic_error);
  CHECK_THROWS_AS((void)plan.guards(), std::logic_error);
  CHECK_THROWS_AS((void)plan.range_guards(), std::logic_error);
  CHECK_THROWS_AS(plan.put(bytes("k"), bytes("v")), std::logic_error);
  CHECK_THROWS_AS(plan.del(bytes("k")), std::logic_error);
  CHECK_THROWS_AS(plan.del_range(bytes("a"), bytes("b")), std::logic_error);
  CHECK_THROWS_AS(plan.ensure_present(bytes("k")), std::logic_error);
  CHECK_THROWS_AS(plan.ensure_absent(bytes("k")), std::logic_error);
  CHECK_THROWS_AS(plan.ensure_unchanged(bytes("k")), std::logic_error);
  CHECK_THROWS_AS(plan.ensure_range_unchanged(bytes("a"), bytes("b")),
                  std::logic_error);
  const auto last = db.snapshot().sequence();
  CHECK_THROWS_AS((void)db.apply_batch({}, std::move(plan)), std::logic_error);
  CHECK(db.snapshot().sequence() == last);

  // Moved-from SequenceBase plan also reports nullopt for read_sequence/read_marker.
  auto snap = db.snapshot();
  bytecask::WritePlan seq_plan{snap.sequence(), snap.marker()};
  auto moved_seq_plan = std::move(seq_plan);
  CHECK_FALSE(seq_plan.read_sequence().has_value());  // NOLINT(bugprone-use-after-move)
  CHECK_FALSE(seq_plan.read_marker().has_value());
  CHECK_THROWS_AS((void)seq_plan.empty(), std::logic_error);
  CHECK_THROWS_AS((void)seq_plan.writes(), std::logic_error);
  CHECK_THROWS_AS((void)seq_plan.guards(), std::logic_error);
  CHECK_THROWS_AS((void)seq_plan.range_guards(), std::logic_error);
  CHECK(moved_seq_plan.read_sequence() == snap.sequence());
  CHECK(moved_seq_plan.read_marker() == snap.marker());
}

TEST_CASE("header API: a moved-from Snapshot throws instead of reading a "
          "state it no longer holds",
          "[hpp]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, bytes("k"), bytes("v"));
  auto snap = db.snapshot();
  auto kept = std::move(snap);

  bytecask::Bytes out;
  CHECK_THROWS_AS((void)snap.sequence(), std::logic_error);  // NOLINT(bugprone-use-after-move)
  CHECK_THROWS_AS((void)snap.marker(), std::logic_error);
  CHECK_THROWS_AS((void)snap.clone(), std::logic_error);
  CHECK_THROWS_AS((void)snap.get({}, bytes("k"), out), std::logic_error);
  CHECK_THROWS_AS((void)snap.contains_key({}, bytes("k")), std::logic_error);
  CHECK_THROWS_AS((void)snap.count_keys(bytes("a"), bytes("z"), 10),
                  std::logic_error);
  CHECK_THROWS_AS((void)snap.iter_from({}, bytes("")), std::logic_error);
  CHECK_THROWS_AS((void)snap.keys_from({}, bytes("")), std::logic_error);
  CHECK_THROWS_AS((void)snap.riter_from({}, bytes("")), std::logic_error);
  CHECK_THROWS_AS((void)snap.rkeys_from({}, bytes("")), std::logic_error);
  CHECK_THROWS_AS((void)db.changes_since(snap, 0), std::logic_error);
  CHECK_THROWS_AS(bytecask::WritePlan{std::move(snap)}, std::invalid_argument);

  // The snapshot it moved into still reads.
  CHECK(kept.get({}, bytes("k"), out));
  CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0,
                                   .committed_snap = &snap}),
                  std::logic_error);
}

TEST_CASE("header API: vacuum(committed_snap), vacuum_floor(), and "
          "truncate_after() round-trip",
          "[hpp][vacuum_floor][truncate_after]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  bytecask::ChangeMarker commit_marker{};

  {
    auto db = bytecask::DB::open(dir, {.max_file_bytes = 128});
    CHECK(db.vacuum_floor() == 0);
    db.put({.sync = true}, bytes("k1"), bytes("v1_old"));
    db.put({.sync = true}, bytes("k1"), bytes("v1_committed"));
    db.put({.sync = true}, bytes("k2"), bytes("v2_committed"));
    (void)db.create_manifest();

    auto csnap = db.snapshot();
    commit_seq = csnap.sequence();
    commit_marker = csnap.marker();

    db.put({.sync = true}, bytes("k2"), bytes("v2_uncommitted"));
    (void)db.create_manifest();

    bool compacted = false;
    while (db.vacuum({.fragmentation_threshold = 0.0,
                      .committed_snap = &csnap})) {
      compacted = true;
    }
    REQUIRE(compacted);
    CHECK(db.vacuum_floor() == commit_seq);
    db.close();
    CHECK_THROWS_AS((void)db.vacuum_floor(), bytecask::DbClosed);
  }

  CHECK_FALSE(bytecask::DB::truncate_after(dir, commit_seq - 1, commit_marker));
  REQUIRE(bytecask::DB::truncate_after(dir, commit_seq, commit_marker));

  auto db = bytecask::DB::open(dir);
  bytecask::Bytes out;
  REQUIRE(db.get({}, bytes("k1"), out));
  CHECK(std::string(reinterpret_cast<const char *>(out.data()), out.size()) ==
        "v1_committed");
  REQUIRE(db.get({}, bytes("k2"), out));
  CHECK(std::string(reinterpret_cast<const char *>(out.data()), out.size()) ==
        "v2_committed");
  CHECK(db.vacuum_floor() == commit_seq);
}

TEST_CASE("header API: WritePlan const accessors borrow without copying",
          "[hpp]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");
  db.put({}, bytes("k1"), bytes("v1"));
  auto snap = db.snapshot();
  const auto expected_seq = snap.sequence();
  const auto expected_marker = snap.marker();

  bytecask::WritePlan empty_plan;
  CHECK(empty_plan.empty());
  CHECK_FALSE(empty_plan.read_sequence().has_value());
  CHECK_FALSE(empty_plan.read_marker().has_value());
  CHECK(empty_plan.writes().empty());
  CHECK(empty_plan.guards().empty());
  CHECK(empty_plan.range_guards().empty());

  bytecask::WritePlan plan{std::move(snap)};
  CHECK(plan.empty());
  CHECK(plan.read_sequence() == expected_seq);
  CHECK(plan.read_marker() == expected_marker);

  plan.put(bytes("k2"), bytes("v2"));
  plan.del(bytes("k1"));
  plan.del_range(bytes("m"), bytes("z"));
  plan.ensure_absent(bytes("g_z"));
  plan.ensure_present(bytes("g_a"));
  plan.ensure_unchanged(bytes("g_m"));
  plan.ensure_range_unchanged(bytes("r2"), bytes("r3"));
  plan.ensure_range_unchanged(bytes("r0"), bytes("r1"));
  CHECK_FALSE(plan.empty());

  const auto as_str = [](bytecask::BytesView v) {
    return std::string{reinterpret_cast<const char *>(v.data()), v.size()};
  };

  const auto w1 = plan.writes();
  const auto w2 = plan.writes();
  REQUIRE(w1.size() == 3);
  REQUIRE(w2.size() == 3);
  CHECK(w1[0].kind == bytecask::WriteOpKind::Put);
  CHECK(as_str(w1[0].key) == "k2");
  CHECK(as_str(w1[0].value) == "v2");
  CHECK(w1[0].key.data() == w2[0].key.data());
  CHECK(w1[0].value.data() == w2[0].value.data());
  CHECK(w1[1].kind == bytecask::WriteOpKind::Del);
  CHECK(as_str(w1[1].key) == "k1");
  CHECK(w1[1].key.data() == w2[1].key.data());
  CHECK(w1[1].value.empty());
  CHECK(w1[2].kind == bytecask::WriteOpKind::RangeDel);
  CHECK(as_str(w1[2].key) == "m");
  CHECK(as_str(w1[2].value) == "z");
  CHECK(w1[2].key.data() == w2[2].key.data());
  CHECK(w1[2].value.data() == w2[2].value.data());

  const auto g1 = plan.guards();
  const auto g2 = plan.guards();
  REQUIRE(g1.size() == 3);
  CHECK(g1[0].kind == bytecask::GuardKind::Present);
  CHECK(as_str(g1[0].key) == "g_a");
  CHECK(g1[1].kind == bytecask::GuardKind::Unchanged);
  CHECK(as_str(g1[1].key) == "g_m");
  CHECK(g1[2].kind == bytecask::GuardKind::Absent);
  CHECK(as_str(g1[2].key) == "g_z");
  for (std::size_t i = 0; i < g1.size(); ++i) {
    CHECK(g1[i].key.data() == g2[i].key.data());
  }

  const auto rg1 = plan.range_guards();
  const auto rg2 = plan.range_guards();
  REQUIRE(rg1.size() == 2);
  CHECK(as_str(rg1[0].from) == "r2");
  CHECK(as_str(rg1[0].to) == "r3");
  CHECK(as_str(rg1[1].from) == "r0");
  CHECK(as_str(rg1[1].to) == "r1");
  CHECK(rg1[0].from.data() == rg2[0].from.data());
  CHECK(rg1[0].to.data() == rg2[0].to.data());
  CHECK(rg1[1].from.data() == rg2[1].from.data());
  CHECK(rg1[1].to.data() == rg2[1].to.data());
}

TEST_CASE("header API: DB::markers and ingest boundary_snaps round-trip",
          "[hpp]") {
  TempDir td;
  const auto leader_dir = td.path / "leader";
  const auto follower_dir = td.path / "follower";

  auto leader = bytecask::DB::open(leader_dir);
  CHECK(leader.markers().empty());
  const auto r1 = leader.put({}, bytes("a"), bytes("1"));
  const auto r2 = leader.put({}, bytes("b"), bytes("2"));
  const auto leader_markers = leader.markers();
  REQUIRE(leader_markers.size() == 1);
  CHECK(leader_markers[0].since_sequence == 1);

#ifndef __EMSCRIPTEN__  // Emscripten does not enforce flock()
  // Offline markers fails with EWOULDBLOCK while DB is open.
  try {
    (void)bytecask::DB::markers(leader_dir);
    FAIL("expected std::system_error while DB is open");
  } catch (const std::system_error &e) {
    CHECK(e.code() == std::errc::resource_unavailable_try_again);
  }
#endif  // __EMSCRIPTEN__

  // Collect changes from leader and ingest into follower with boundary_snaps.
  auto lsnap = leader.snapshot();
  auto batch = leader.changes_since(lsnap, 0);
  struct Owned {
    std::uint64_t seq;
    bytecask::EntryType type;
    bytecask::Bytes key;
    bytecask::Bytes value;
  };
  std::vector<Owned> owned;
  for (const auto &e : batch.entries) {
    owned.push_back({e.sequence, e.entry_type,
                     bytecask::Bytes{e.key.begin(), e.key.end()},
                     bytecask::Bytes{e.value.begin(), e.value.end()}});
  }
  std::vector<bytecask::DataEntryView> views;
  views.reserve(owned.size());
  for (const auto &o : owned) views.push_back({o.seq, o.type, o.key, o.value});

  auto follower = bytecask::DB::open(
      follower_dir, {.initial_mode = bytecask::Mode::Follower});
  std::vector<bytecask::Snapshot> snaps;
  follower.ingest(batch.header, views, r1.sequence, &snaps);
  REQUIRE(snaps.size() == 2);
  CHECK(snaps[0].sequence() == r1.sequence);
  CHECK(snaps[1].sequence() == r2.sequence);
  bytecask::Bytes val;
  CHECK(snaps[0].get({}, bytes("a"), val));
  CHECK_FALSE(snaps[0].get({}, bytes("b"), val));
  CHECK(snaps[1].get({}, bytes("b"), val));
  CHECK(follower.markers() == leader_markers);

  // Re-delivery (all duplicates) clears boundary_snaps.
  follower.ingest(batch.header, views, 0, &snaps);
  CHECK(snaps.empty());

  // Failed ingest (gap) leaves boundary_snaps untouched.
  snaps.push_back(follower.snapshot());
  bytecask::ChangeHeader gap_header{leader_markers[0], r2.sequence + 10};
  CHECK_THROWS_AS(follower.ingest(gap_header, {}, 0, &snaps),
                  std::invalid_argument);
  CHECK(snaps.size() == 1);

  leader.close();
  CHECK_THROWS_AS((void)leader.markers(), bytecask::DbClosed);
  CHECK(bytecask::DB::markers(leader_dir) == leader_markers);
}
