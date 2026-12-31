// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Change markers (#397). A promotion appends a ChangeMarker entry that names
// the history from there on; changes_since hands out whole-unit slices under a
// header naming the source's marker; ingest refuses a slice that starts past
// the follower (a gap) or whose history diverged at a promotion (a fork). The
// Python reference (bytecaskdb-python/reference/bytecask_ref.py) and its tests
// are the model these follow.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "fault_injector.h"

import bytecask;
import bytecask.data_entry;
import bytecask.hint_entry;

#include "proof/invariants.h"

namespace {

using bytecask::ChangeMarker;
using bytecask::EntryType;
using bytecask::Mode;
using bytecask::kOriginMarker;
using bytecask::testing::collect_changes;
using bytecask::testing::OwnedEntries;
using bytecask::testing::to_bytes;
using bytecask::testing::to_string;

constexpr auto kMarkerBytes =
    bytecask::change_marker_size(EntryType::ChangeMarker);

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    auto tpl = (std::filesystem::temp_directory_path() / "bcdb_marker_XXXXXX")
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

auto follower_opts(std::uint64_t max_file_bytes = 64ULL * 1024 * 1024)
    -> bytecask::Options {
  return {.max_file_bytes = max_file_bytes, .initial_mode = Mode::Follower};
}

// One changes_since slice of src, owned.
auto slice(bytecask::DB &src, std::uint64_t from,
           std::size_t max_bytes = bytecask::kUnlimitedBytes) -> OwnedEntries {
  auto snap = src.snapshot();
  return collect_changes(src.changes_since(snap, from, max_bytes));
}

// One changes_since -> ingest, from dst's position unless given.
auto replicate(bytecask::DB &src, bytecask::DB &dst,
               std::optional<std::uint64_t> from = std::nullopt,
               std::size_t max_bytes = bytecask::kUnlimitedBytes)
    -> OwnedEntries {
  auto s = slice(src, from.value_or(dst.durable_sequence()), max_bytes);
  dst.ingest(s.header, s.views());
  return s;
}

void catch_up(bytecask::DB &src, bytecask::DB &dst) {
  while (dst.durable_sequence() < src.durable_sequence())
    (void)replicate(src, dst);
}

// A new follower from src's manifest: the sealed files copied into dir.
auto bootstrap(bytecask::DB &src, const std::filesystem::path &dir)
    -> bytecask::DB {
  const auto m = src.create_manifest();
  std::filesystem::create_directories(dir);
  for (const auto &fi : m.files) {
    std::filesystem::copy_file(fi.data_path, dir / fi.data_path.filename());
    if (std::filesystem::exists(fi.hint_path))
      std::filesystem::copy_file(fi.hint_path, dir / fi.hint_path.filename());
  }
  return bytecask::DB::open(dir, follower_opts());
}

auto history(bytecask::DB &db) -> OwnedEntries { return slice(db, 0); }

auto same_history(const OwnedEntries &a, const OwnedEntries &b) -> bool {
  if (a.entries.size() != b.entries.size()) return false;
  for (std::size_t i = 0; i < a.entries.size(); ++i) {
    const auto &x = a.entries[i];
    const auto &y = b.entries[i];
    if (std::tie(x.sequence, x.entry_type, x.key, x.value) !=
        std::tie(y.sequence, y.entry_type, y.key, y.value))
      return false;
  }
  return true;
}

auto markers(bytecask::DB &db) -> std::vector<ChangeMarker> {
  std::vector<ChangeMarker> out;
  for (const auto &e : history(db).entries)
    if (e.entry_type == EntryType::ChangeMarker)
      out.push_back({e.sequence, bytecask::decode_marker_id(e.value)});
  return out;
}

auto marker_at(bytecask::DB &db, std::uint64_t sequence) -> ChangeMarker {
  auto snap = db.snapshot();
  return db.changes_since(snap, sequence).header.marker;
}

auto sequences(const OwnedEntries &s) -> std::vector<std::uint64_t> {
  std::vector<std::uint64_t> out;
  for (const auto &e : s.entries) out.push_back(e.sequence);
  return out;
}

auto kv(bytecask::DB &db) -> std::map<std::string, std::string> {
  std::map<std::string, std::string> out;
  for (auto &[key, value] : db.iter_from({}))
    out[to_string(key)] = to_string(value);
  return out;
}

auto data_file_bytes(const std::filesystem::path &dir) -> std::uintmax_t {
  std::uintmax_t total = 0;
  for (const auto &e : std::filesystem::directory_iterator{dir})
    if (e.path().extension() == ".data") total += e.file_size();
  return total;
}

auto change_marker_bytes(bytecask::DB &db) -> std::uint64_t {
  std::uint64_t total = 0;
  for (const auto &[fid, fs] : db.file_stats()) total += fs.change_marker_bytes;
  return total;
}

}  // namespace

TEST_CASE("a promotion and a leader's first write write a change marker, and "
          "nothing else does",
          "[replication][change_marker]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  CHECK(markers(leader).empty());  // the open writes nothing
  // The first write is preceded by a marker, at the first sequence.
  CHECK(leader.put({}, to_bytes("a"), to_bytes("1")).sequence == 2);
  const auto opened = markers(leader);
  REQUIRE(opened.size() == 1);
  CHECK(opened[0].since_sequence == 1);
  CHECK(opened[0].id != 0);
  leader.set_mode(Mode::Leader);  // leader to leader: nothing written
  CHECK(leader.durable_sequence() == 2);
  CHECK(markers(leader) == opened);
  CHECK(marker_at(leader, 0) == kOriginMarker);
  CHECK(marker_at(leader, 2) == opened[0]);

  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  (void)replicate(leader, follower);
  CHECK(markers(follower) == opened);  // received, none of its own
  leader.set_mode(Mode::Follower);
  follower.set_mode(Mode::Leader);
  CHECK(follower.mode() == Mode::Leader);

  const auto ms = markers(follower);
  REQUIRE(ms.size() == 2);
  CHECK(ms[0] == opened[0]);  // received from the leader
  CHECK(ms[1].since_sequence == 3);
  CHECK(ms[1].id != 0);
  CHECK(follower.durable_sequence() == 3);  // synced before the mode changed
  // The first write takes the sequence after the marker's.
  CHECK(follower.put({}, to_bytes("b"), to_bytes("2")).sequence == 4);
  // The marker names the history from its sequence on; before it, the
  // previous one.
  CHECK(marker_at(follower, 0) == kOriginMarker);
  CHECK(marker_at(follower, 2) == ms[0]);
  CHECK(marker_at(follower, 3) == ms[1]);
  CHECK(marker_at(follower, 99) == ms[1]);
  // On disk: an entry of its own, keyless, with the id as its value.
  const auto h = history(follower);
  REQUIRE(h.entries.size() == 4);
  CHECK(h.entries[2].entry_type == EntryType::ChangeMarker);
  CHECK(h.entries[2].key.empty());
  CHECK(h.entries[2].value.size() == bytecask::kChangeMarkerIdBytes);
  CHECK(change_marker_bytes(follower) == 2 * kMarkerBytes);

  // The old leader follows the new one and receives the marker as an entry.
  catch_up(follower, leader);
  CHECK(markers(leader) == ms);
  CHECK(marker_at(leader, 99) == ms[1]);
  CHECK(kv(leader) == kv(follower));
  CHECK(change_marker_bytes(leader) == 2 * kMarkerBytes);

  // Reopened in Leader mode, its first write starts a history of its own.
  follower.close();
  auto reopened = bytecask::DB::open(td.path / "follower");
  CHECK(markers(reopened) == ms);
  CHECK(reopened.durable_sequence() == 4);
  CHECK(reopened.put({}, to_bytes("c"), to_bytes("3")).sequence == 6);
  const auto again = markers(reopened);
  REQUIRE(again.size() == 3);
  CHECK(std::vector<ChangeMarker>(again.begin(), again.begin() + 2) == ms);
  CHECK(again[2].since_sequence == 5);
  CHECK(change_marker_bytes(reopened) == 3 * kMarkerBytes);
}

// CONTRACT.md, "A leader's first write starts a new history": a node opened
// as a leader that wrote has a history of its own from there, so it cannot
// follow another leader. One that wrote nothing still can.
TEST_CASE("a node opened as a leader can follow another leader only until it "
          "writes",
          "[replication][change_marker]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  leader.put({}, to_bytes("k"), to_bytes("v"));
  const auto s = slice(leader, 0);

  auto wrote = bytecask::DB::open(td.path / "wrote");
  // Nothing to delete, but still a leader's first call to a write method.
  CHECK_FALSE(wrote.del({}, to_bytes("nothing")));
  wrote.set_mode(Mode::Follower);
  CHECK_THROWS_AS(wrote.ingest(s.header, s.views()),
                  bytecask::DbChangeMarkerMismatch);
  CHECK_FALSE(wrote.contains_key({}, to_bytes("k")));

  auto follower = bytecask::DB::open(td.path / "stepped_down");
  follower.set_mode(Mode::Follower);
  follower.ingest(s.header, s.views());
  CHECK(follower.contains_key({}, to_bytes("k")));
  CHECK(follower.durable_sequence() == leader.durable_sequence());
}

TEST_CASE("ingest refuses a slice that starts past the follower, before "
          "anything is written",
          "[replication][change_marker]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  for (char c = 'a'; c <= 'f'; ++c)
    leader.put({}, to_bytes(std::string(1, c)), to_bytes("v"));
  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  (void)replicate(leader, follower, std::nullopt, 1);  // one unit per slice
  (void)replicate(leader, follower, std::nullopt, 1);
  REQUIRE(follower.durable_sequence() == 2);

  auto s = slice(leader, 3);  // 3 is missing in between
  REQUIRE(s.entries.front().sequence == 4);
  const auto before = data_file_bytes(td.path / "follower");
  CHECK_THROWS_WITH(follower.ingest(s.header, s.views()),
                    Catch::Matchers::ContainsSubstring("gap"));
  CHECK(data_file_bytes(td.path / "follower") == before);
  CHECK(follower.durable_sequence() == 2);
  CHECK_FALSE(follower.is_degraded());

  (void)replicate(leader, follower);  // from 2: accepted
  CHECK(same_history(history(follower), history(leader)));
}

TEST_CASE("promoting the less advanced follower forks the one ahead",
          "[replication][change_marker]") {
  // The design's unplanned failover: L dies at 21; N is at 11, F at 21
  // (L's open marker is sequence 1, then twenty writes).
  TempDir td;
  auto L = bytecask::DB::open(td.path / "L");
  for (int i = 0; i < 10; ++i)
    L.put({}, to_bytes(std::format("k{:02}", i)), to_bytes("L"));
  const auto opened = markers(L);
  REQUIRE(opened.size() == 1);
  auto N = bootstrap(L, td.path / "N");
  auto G = bootstrap(L, td.path / "G");
  for (int i = 10; i < 20; ++i)
    L.put({}, to_bytes(std::format("k{:02}", i)), to_bytes("L"));
  auto F = bootstrap(L, td.path / "F");
  REQUIRE(N.durable_sequence() == 11);
  REQUIRE(G.durable_sequence() == 11);
  REQUIRE(F.durable_sequence() == 21);
  L.close();  // L dies

  N.set_mode(Mode::Leader);  // the wrong choice: F is ahead of N
  N.put({}, to_bytes("n"), to_bytes("1"));
  const auto ms = markers(N);
  REQUIRE(ms.size() == 2);
  CHECK(ms[0] == opened[0]);
  CHECK(ms[1].since_sequence == 12);
  CHECK(marker_at(N, 21) == ms[1]);
  CHECK(marker_at(F, 21) == opened[0]);

  // F holds L's 12..21, which N never had: refused, nothing written.
  const auto before = history(F);
  const auto bytes_before = data_file_bytes(td.path / "F");
  CHECK_THROWS_AS((void)replicate(N, F), bytecask::DbChangeMarkerMismatch);
  // Re-delivered from an earlier point, the marker is in the slice: refused.
  CHECK_THROWS_AS((void)replicate(N, F, 5), bytecask::DbChangeMarkerMismatch);
  CHECK(same_history(history(F), before));
  CHECK(data_file_bytes(td.path / "F") == bytes_before);
  CHECK(F.durable_sequence() == 21);
  CHECK_FALSE(F.is_degraded());

  // G, at N's position, catches up and receives the marker.
  catch_up(N, G);
  CHECK(markers(G) == ms);
  CHECK(same_history(history(G), history(N)));

  // L comes back with writes nobody replicated: refused the same way.
  auto L2 = bytecask::DB::open(td.path / "L", follower_opts());
  REQUIRE(L2.durable_sequence() == 21);
  CHECK_THROWS_AS((void)replicate(N, L2), bytecask::DbChangeMarkerMismatch);

  // Re-bootstrapped from N, everything converges.
  F.close();
  L2.close();
  auto F2 = bootstrap(N, td.path / "F2");
  auto L3 = bootstrap(N, td.path / "L3");
  N.put({}, to_bytes("n"), to_bytes("2"));
  for (auto *f : {&F2, &L3, &G}) {
    catch_up(N, *f);
    CHECK(same_history(history(*f), history(N)));
    CHECK(kv(*f) == kv(N));
  }
}

TEST_CASE("re-delivery of the same history is accepted, with a promotion in "
          "the range",
          "[replication][change_marker]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  for (char c = 'a'; c <= 'f'; ++c)
    leader.put({}, to_bytes(std::string(1, c)), to_bytes("1"));
  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  // The leader's open marker is 1, a..f are 2..7.
  catch_up(leader, follower);
  CHECK_FALSE(replicate(leader, follower, 3).entries.empty());  // all duplicates
  CHECK(follower.durable_sequence() == 7);
  CHECK(history(follower).entries.size() == 7);
  leader.put({}, to_bytes("g"), to_bytes("1"));
  leader.put({}, to_bytes("h"), to_bytes("1"));
  (void)replicate(leader, follower, 3);  // 4..9: duplicates skipped, 8, 9 applied
  CHECK(same_history(history(follower), history(leader)));

  leader.set_mode(Mode::Follower);
  follower.set_mode(Mode::Leader);  // marker at 10
  follower.put({}, to_bytes("i"), to_bytes("1"));  // 11
  catch_up(follower, leader);
  CHECK(markers(leader) == markers(follower));
  (void)replicate(follower, leader, 4);  // 5..11 again, marker included
  (void)replicate(follower, leader, 10);  // from the marker itself
  CHECK(same_history(history(leader), history(follower)));
}

TEST_CASE("a slice cut before the follower's marker is accepted; a forked "
          "source is refused once the comparison reaches the divergence",
          "[replication][change_marker]") {
  TempDir td;
  auto A = bytecask::DB::open(td.path / "A");  // A's open marker is 1
  for (char c = 'a'; c <= 'e'; ++c)
    A.put({}, to_bytes(std::string(1, c)), to_bytes("1"));  // 2..6
  const auto opened = markers(A);
  REQUIRE(opened.size() == 1);
  auto G = bootstrap(A, td.path / "G");
  auto B = bootstrap(A, td.path / "B");
  A.set_mode(Mode::Follower);
  G.set_mode(Mode::Leader);  // marker at 7
  G.put({}, to_bytes("g"), to_bytes("1"));  // 8
  G.put({}, to_bytes("h"), to_bytes("1"));  // 9
  while (B.durable_sequence() < G.durable_sequence())
    (void)replicate(G, B, std::nullopt, 1);  // unit by unit: the marker alone
  const auto ms = markers(B);
  REQUIRE(ms.size() == 2);
  CHECK(ms[0] == opened[0]);
  CHECK(ms[1].since_sequence == 7);
  REQUIRE(B.durable_sequence() == 9);

  // The comparison point stops at the slice's last entry: a re-delivered
  // slice from 2 cut at 3 says nothing about 7, and passes.
  auto s = slice(G, 2, 1);
  CHECK(sequences(s) == std::vector<std::uint64_t>{3});
  CHECK(s.header.marker == opened[0]);
  CHECK(s.header.from_sequence == 2);
  B.ingest(s.header, s.views());
  s = slice(G, 2);  // uncut: the marker is in the slice and matches
  CHECK(std::ranges::any_of(s.entries, [](const auto &e) {
    return e.entry_type == EntryType::ChangeMarker;
  }));
  B.ingest(s.header, s.views());
  CHECK(B.durable_sequence() == 9);
  CHECK(same_history(history(B), history(G)));

  // A at 6 is promoted too (split brain): its own marker at 7. Cut before
  // the divergence a slice passes; at or past it, refused.
  A.set_mode(Mode::Leader);
  A.put({}, to_bytes("split"), to_bytes("1"));  // 8
  s = slice(A, 2, 1);
  CHECK(sequences(s) == std::vector<std::uint64_t>{3});
  B.ingest(s.header, s.views());
  CHECK_THROWS_AS((void)replicate(A, B, 2), bytecask::DbChangeMarkerMismatch);
  CHECK_THROWS_AS((void)replicate(A, B), bytecask::DbChangeMarkerMismatch);
  CHECK(B.durable_sequence() == 9);
  CHECK(same_history(history(B), history(G)));
}

TEST_CASE("an empty slice compares the histories at from_sequence",
          "[replication][change_marker]") {
  TempDir td;
  auto A = bytecask::DB::open(td.path / "A");
  for (char c = 'a'; c <= 'e'; ++c)
    A.put({}, to_bytes(std::string(1, c)), to_bytes("1"));
  auto B = bootstrap(A, td.path / "B");
  auto Z = bootstrap(A, td.path / "Z");
  A.set_mode(Mode::Follower);
  B.set_mode(Mode::Leader);  // marker {7, b}; A's open marker is 1
  B.put({}, to_bytes("b"), to_bytes("2"));  // 8
  Z.set_mode(Mode::Leader);  // split brain: marker {7, z}
  Z.put({}, to_bytes("z"), to_bytes("2"));  // 8
  Z.set_mode(Mode::Follower);
  REQUIRE(Z.durable_sequence() == B.durable_sequence());

  // Z is not behind B, so the slice is empty, and it is still refused.
  auto s = slice(B, Z.durable_sequence());
  CHECK(s.entries.empty());
  CHECK(s.header.marker == markers(B).back());
  CHECK_THROWS_AS(Z.ingest(s.header, s.views()),
                  bytecask::DbChangeMarkerMismatch);

  // Not behind on the same history: an empty slice is accepted.
  auto C = bootstrap(B, td.path / "C");
  REQUIRE(C.durable_sequence() == B.durable_sequence());
  (void)replicate(B, C);
  CHECK(C.durable_sequence() == B.durable_sequence());
  CHECK(markers(C) == markers(B));
}

TEST_CASE("ingest refuses a malformed slice with nothing written",
          "[replication][change_marker]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  const bytecask::ChangeHeader header{};
  const auto a = to_bytes("a");
  const auto v = to_bytes("1");
  const auto id = bytecask::encode_marker_id(1);
  const auto short_id = to_bytes("short");
  using V = bytecask::DataEntryView;
  const std::vector<std::pair<std::string, std::vector<V>>> cases{
      {"not increasing", {{2, EntryType::Put, a, v}, {1, EntryType::Put, a, v}}},
      {"repeated", {{1, EntryType::Put, a, v}, {1, EntryType::Put, a, v}}},
      {"at from", {{0, EntryType::Put, a, v}}},
      {"ends inside a batch", {{1, EntryType::BulkBegin, {}, {}}, {2, EntryType::Put, a, v}}},
      {"a batch's tail without its head", {{1, EntryType::Put, a, v}, {2, EntryType::BulkEnd, {}, {}}}},
      {"end out of place", {{1, EntryType::BulkEnd, {}, {}}}},
      {"begin inside a batch",
       {{1, EntryType::BulkBegin, {}, {}}, {2, EntryType::BulkBegin, {}, {}}, {3, EntryType::BulkEnd, {}, {}}}},
      {"marker inside a batch",
       {{1, EntryType::BulkBegin, {}, {}}, {2, EntryType::ChangeMarker, {}, id},
        {3, EntryType::BulkEnd, {}, {}}}},
      {"marker with a key", {{1, EntryType::ChangeMarker, a, id}}},
      {"marker with a short id", {{1, EntryType::ChangeMarker, {}, short_id}}},
      {"unknown entry type", {{1, static_cast<EntryType>(9), a, v}}},
  };
  const auto before = data_file_bytes(td.path / "follower");
  for (const auto &[name, entries] : cases) {
    INFO(name);
    CHECK_THROWS_AS(follower.ingest(header, entries), std::invalid_argument);
    CHECK(follower.durable_sequence() == 0);
  }
  CHECK(data_file_bytes(td.path / "follower") == before);
  CHECK_THROWS_AS(leader.ingest(header, {}), std::logic_error);

  // A well-formed slice with a standalone marker goes in.
  const std::vector<V> good{{1, EntryType::BulkBegin, {}, {}},
                            {2, EntryType::Put, a, v},
                            {3, EntryType::BulkEnd, {}, {}},
                            {4, EntryType::ChangeMarker, {}, id}};
  follower.ingest(header, good);
  CHECK(follower.durable_sequence() == 4);
  CHECK(markers(follower) == std::vector<ChangeMarker>{{4, 1}});
  CHECK(marker_at(follower, 3) == kOriginMarker);
  CHECK(marker_at(follower, 4) == ChangeMarker{4, 1});
  CHECK(change_marker_bytes(follower) == kMarkerBytes);
}

TEST_CASE("changes_since hands out whole units and cuts at unit boundaries",
          "[replication][change_marker]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db");  // the marker: 1
  db.put({}, to_bytes("a"), to_bytes("1"));  // 2
  bytecask::WritePlan plan;
  plan.put(to_bytes("b"), to_bytes("1"));
  plan.put(to_bytes("c"), to_bytes("1"));
  REQUIRE(db.apply_batch({}, std::move(plan)));  // 3 BulkBegin, 4, 5, 6 BulkEnd
  db.put({}, to_bytes("d"), to_bytes("1"));  // 7
  db.put({}, to_bytes("e"), to_bytes("1"));  // 8
  using S = std::vector<std::uint64_t>;
  CHECK(sequences(slice(db, 0)) == S{1, 2, 3, 4, 5, 6, 7, 8});
  CHECK(sequences(slice(db, 1)) == S{2, 3, 4, 5, 6, 7, 8});
  // A batch straddling from is left out whole.
  CHECK(sequences(slice(db, 4)) == S{7, 8});
  CHECK(sequences(slice(db, 5)) == S{7, 8});
  // max_bytes cuts after the unit that passes it, never inside a batch.
  CHECK(sequences(slice(db, 2, 1)) == S{3, 4, 5, 6});
  CHECK(sequences(slice(db, 0, 1)) == S{1});  // the marker is a unit
  CHECK(sequences(slice(db, 1, 1)) == S{2});
  CHECK(sequences(slice(db, 6, 1)) == S{7});
  CHECK(sequences(slice(db, 0, 1000)) == S{1, 2, 3, 4, 5, 6, 7, 8});
  CHECK(sequences(slice(db, 8)).empty());
  // Nothing a sync=false write left unsynced.
  (void)db.put({.sync = false}, to_bytes("f"), to_bytes("1"));  // 9
  CHECK(sequences(slice(db, 7)) == S{8});

  // A follower fed unit by unit holds the same history.
  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  while (follower.durable_sequence() < db.durable_sequence())
    (void)replicate(db, follower, std::nullopt, 1);
  CHECK(same_history(history(follower), history(db)));
}

TEST_CASE("a follower whose writes stopped cannot be promoted",
          "[replication][change_marker][degraded]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  leader.put({}, to_bytes("a"), to_bytes("1"));
  auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
  {
    bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
    CHECK_THROWS_AS((void)replicate(leader, follower), std::system_error);
  }
  REQUIRE(follower.is_degraded());
  CHECK_THROWS_AS(follower.set_mode(Mode::Leader), bytecask::DbDegraded);
  CHECK(follower.mode() == Mode::Follower);
  CHECK(markers(follower).empty());
  REQUIRE_NOTHROW(follower.resume());
  // resume() replays what the failed ingest appended, the leader's open
  // marker among it; the promotion adds one of its own.
  const auto held = markers(follower).size();
  follower.set_mode(Mode::Leader);
  CHECK(follower.mode() == Mode::Leader);
  CHECK(markers(follower).size() == held + 1);
}

TEST_CASE("a promotion whose fdatasync fails degrades and keeps the mode; "
          "resume finds its marker once",
          "[replication][change_marker][degraded][resume]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db", follower_opts());
  {
    bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
    CHECK_THROWS_AS(db.set_mode(Mode::Leader), std::system_error);
  }
  CHECK(db.is_degraded());
  CHECK(db.mode() == Mode::Follower);
  REQUIRE_NOTHROW(db.resume());
  // The marker reached the file; resume() replays it, once.
  const auto found = markers(db);
  REQUIRE(found.size() == 1);
  CHECK(found[0].since_sequence == 1);
  CHECK(change_marker_bytes(db) == kMarkerBytes);
  db.set_mode(Mode::Leader);  // a promotion of its own: a second marker
  CHECK(markers(db).size() == 2);
  CHECK(markers(db)[0] == found[0]);
  CHECK(db.put({}, to_bytes("a"), to_bytes("1")).sequence == 3);
  db.close();
  // Reopened as a follower, which writes no marker of its own.
  auto reopened = bytecask::DB::open(td.path / "db", follower_opts());
  CHECK(markers(reopened).size() == 2);
  CHECK(markers(reopened)[0] == found[0]);
  CHECK(change_marker_bytes(reopened) == 2 * kMarkerBytes);
}

TEST_CASE("a promotion whose append fails degrades and keeps the mode",
          "[replication][change_marker][degraded][resume]") {
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db", follower_opts());
  {
    bytecask::testing::ScopedFaultInjector fi{"io_data_file_append"};
    CHECK_THROWS_AS(db.set_mode(Mode::Leader), std::system_error);
  }
  CHECK(db.is_degraded());
  CHECK(db.mode() == Mode::Follower);
  REQUIRE_NOTHROW(db.resume());
  CHECK(markers(db).empty());
  db.set_mode(Mode::Leader);
  CHECK(markers(db).size() == 1);
  CHECK(db.put({}, to_bytes("a"), to_bytes("1")).sequence ==
        markers(db)[0].since_sequence + 1);
}

TEST_CASE("vacuum keeps a change marker: compaction leaves it in a file of "
          "its own, and never removes that file",
          "[replication][change_marker][vacuum]") {
  TempDir td;
  // A marker is 27 bytes, k=v 21: the put tips the first file past 40 and
  // rotates it, so file 1 holds the marker and a put. Opened as a follower
  // and promoted, so the promotion's marker is the only one.
  auto db = bytecask::DB::open(td.path / "db", follower_opts(40));
  db.set_mode(Mode::Leader);  // 1: the marker
  db.put({}, to_bytes("k"), to_bytes("v"));  // 2, and a rotation
  REQUIRE(db.file_stats().size() == 2);
  db.put({}, to_bytes("k"), to_bytes("w"));  // 3: k=v is dead
  const auto ms = markers(db);
  REQUIRE(ms.size() == 1);

  REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
  // The dead put went; the marker stayed, in a file of its own.
  bool marker_only_file = false;
  for (const auto &[fid, fs] : db.file_stats()) {
    if (fs.change_marker_bytes == kMarkerBytes) {
      marker_only_file = true;
      CHECK(fs.total_bytes == kMarkerBytes);
      CHECK(fs.live_bytes == 0);
      CHECK(fs.reclaimable_bytes() == 0);
    }
  }
  CHECK(marker_only_file);
  CHECK(markers(db) == ms);
  CHECK(marker_at(db, 3) == ms[0]);
  // Nothing left to reclaim in it: a second vacuum declines.
  CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0}));
  CHECK(change_marker_bytes(db) == kMarkerBytes);
  db.close();
  // Reopened as a follower, which writes no marker of its own.
  auto reopened = bytecask::DB::open(td.path / "db", follower_opts(40));
  CHECK(markers(reopened) == ms);
  CHECK(change_marker_bytes(reopened) == kMarkerBytes);
  bytecask::Bytes out;
  REQUIRE(reopened.get({}, to_bytes("k"), out));
  CHECK(to_string(out) == "w");
}

TEST_CASE("an unknown entry type on disk is damage: cut from the newest "
          "file's tail, refused anywhere else",
          "[replication][change_marker][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::filesystem::path sealed;
  {
    auto db = bytecask::DB::open(dir);
    db.put({}, to_bytes("a"), to_bytes("1"));
    const auto m = db.create_manifest();  // seals the first file
    REQUIRE(m.files.size() == 1);
    sealed = m.files[0].data_path;
    db.put({}, to_bytes("b"), to_bytes("2"));
  }
  std::filesystem::path newest;
  for (const auto &e : std::filesystem::directory_iterator{dir}) {
    if (e.path().extension() == ".hint") std::filesystem::remove(e.path());
    else if (e.path().extension() == ".data" && e.path() != sealed)
      newest = e.path();
  }
  REQUIRE_FALSE(newest.empty());
  const auto bad = bytecask::serialize_entry(
      99, static_cast<EntryType>(9), to_bytes("x"), to_bytes("y"));
  auto append = [&](const std::filesystem::path &p) {
    std::ofstream f{p, std::ios::binary | std::ios::app};
    f.write(reinterpret_cast<const char *>(bad.data()),
            static_cast<std::streamsize>(bad.size()));
  };

  const auto newest_size = std::filesystem::file_size(newest);
  append(newest);
  {
    auto db = bytecask::DB::open(dir);  // the tail is cut
    CHECK(kv(db) == std::map<std::string, std::string>{{"a", "1"}, {"b", "2"}});
  }
  CHECK(std::filesystem::file_size(newest) == newest_size);

  for (const auto &e : std::filesystem::directory_iterator{dir})
    if (e.path().extension() == ".hint") std::filesystem::remove(e.path());
  append(sealed);
  CHECK_THROWS_AS(bytecask::DB::open(dir), std::runtime_error);
}

TEST_CASE("Recovery model-based: change markers survive serial and parallel "
          "recovery, resume and vacuum",
          "[model][change_marker]") {
  TempDir td;
  const auto db_path = td.path / "db";
  std::mt19937_64 rng{397};
  auto pick = [&](int lo, int hi) {
    return std::uniform_int_distribution<int>{lo, hi}(rng);
  };
  std::map<std::string, std::string> oracle;
  std::size_t promotions = 0;
  {
    auto db = bytecask::DB::open(db_path, {.max_file_bytes = 2048});
    for (int step = 0; step < 1500; ++step) {
      const bytecask::WriteOptions wo{.sync = pick(0, 9) == 0};
      const auto op = pick(0, 99);
      const auto key = std::format("k{:03}", pick(0, 199));
      if (op < 68) {
        const auto val = std::format("v{}", step);
        db.put(wo, to_bytes(key), to_bytes(val));
        oracle[key] = val;
      } else if (op < 85) {
        (void)db.del(wo, to_bytes(key));
        oracle.erase(key);
      } else if (op < 93) {
        bytecask::WritePlan plan;
        for (int b = pick(2, 5); b > 0; --b) {
          const auto k = std::format("k{:03}", pick(0, 199));
          const auto val = std::format("b{}", step);
          plan.put(to_bytes(k), to_bytes(val));
          oracle[k] = val;
        }
        (void)db.apply_batch(wo, std::move(plan));
      } else if (op < 96) {
        const auto a = pick(0, 180);
        const auto from = std::format("k{:03}", a);
        const auto to = std::format("k{:03}", a + pick(1, 10));
        db.del_range(wo, to_bytes(from), to_bytes(to));
        for (auto it = oracle.lower_bound(from); it != oracle.end();)
          it = it->first < to ? oracle.erase(it) : oracle.end();
      } else {
        // A promotion: step down, step up. The marker lands wherever the
        // writes have taken the active file.
        db.set_mode(Mode::Follower);
        db.set_mode(Mode::Leader);
        ++promotions;
      }
    }
    REQUIRE(promotions >= 20);
    CHECK(markers(db).size() == promotions + 1);  // and the first write's
  }
  // Every marker the writer made: its first write's and one per promotion. The
  // copies below open as followers, which recover the same state and write
  // no marker of their own.
  const auto made = promotions + 1;

  using Stats = std::vector<std::tuple<std::uint64_t, std::uint64_t,
                                       std::uint64_t, std::uint64_t,
                                       std::uint64_t, std::uint64_t,
                                       std::uint64_t>>;
  // Files with bytes in them: an empty active file says nothing about
  // recovery.
  auto collect_stats = [](bytecask::DB &db) {
    Stats vals;
    for (const auto &[fid, fs] : db.file_stats())
      if (fs.total_bytes > 0)
        vals.emplace_back(fs.live_bytes, fs.total_bytes, fs.min_sequence,
                        fs.max_sequence, fs.tombstone_bytes, fs.marker_bytes,
                        fs.change_marker_bytes);
    std::ranges::sort(vals);
    return vals;
  };
  auto copy_to = [&](const std::filesystem::path &p) {
    std::filesystem::copy(db_path, p, std::filesystem::copy_options::recursive);
  };

  std::vector<ChangeMarker> serial_markers;
  Stats serial_stats;
  {
    const auto p = td.path / "serial";
    copy_to(p);
    auto db = bytecask::DB::open(
        p, {.recovery_threads = 1, .initial_mode = Mode::Follower});
    REQUIRE(kv(db) == oracle);
    serial_markers = markers(db);
    REQUIRE(serial_markers.size() == made);
    serial_stats = collect_stats(db);
    CHECK(change_marker_bytes(db) == made * kMarkerBytes);
    CHECK(marker_at(db, db.durable_sequence()) == serial_markers.back());
  }

  for (const unsigned threads : {2U, 5U, 8U}) {
    DYNAMIC_SECTION("recovery_threads = " << threads) {
      const auto p = td.path / std::format("t{}", threads);
      copy_to(p);
      auto db = bytecask::DB::open(
          p, {.recovery_threads = threads, .initial_mode = Mode::Follower});
      CHECK(kv(db) == oracle);
      CHECK(markers(db) == serial_markers);
      CHECK(collect_stats(db) == serial_stats);
    }
  }

  SECTION("vacuum to convergence keeps every marker") {
    const auto p = td.path / "vacuum";
    copy_to(p);
    auto db = bytecask::DB::open(
        p, {.max_file_bytes = 2048, .initial_mode = Mode::Follower});
    while (db.vacuum({.fragmentation_threshold = 0.0})) {
    }
    CHECK(kv(db) == oracle);
    CHECK(markers(db) == serial_markers);
    CHECK(change_marker_bytes(db) == made * kMarkerBytes);
    const auto vacuumed = collect_stats(db);
    db.close();
    auto reopened = bytecask::DB::open(
        p, {.max_file_bytes = 2048, .initial_mode = Mode::Follower});
    CHECK(kv(reopened) == oracle);
    CHECK(markers(reopened) == serial_markers);
    CHECK(collect_stats(reopened) == vacuumed);
  }

  SECTION("resume replays the active file's markers, without duplicates") {
    const auto p = td.path / "resume";
    copy_to(p);
    auto db = bytecask::DB::open(
        p, {.max_file_bytes = 1 << 20, .initial_mode = Mode::Follower});
    db.set_mode(Mode::Leader);  // a published marker in the active file
    auto expected = serial_markers;
    expected.push_back(markers(db).back());
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS(db.put({}, to_bytes("k000"), to_bytes("x")),
                      std::system_error);
    }
    REQUIRE(db.is_degraded());
    REQUIRE_NOTHROW(db.resume());
    CHECK(markers(db) == expected);
    CHECK(change_marker_bytes(db) == expected.size() * kMarkerBytes);
    db.close();
    auto reopened = bytecask::DB::open(p, follower_opts());
    CHECK(markers(reopened) == expected);
  }
}

TEST_CASE("resume replays a marker an ingest appended but never published",
          "[replication][change_marker][resume]") {
  // Two rounds: into a node holding no marker, then into one holding some.
  // The first slice carries the leader's open marker too.
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  leader.put({}, to_bytes("first"), to_bytes("v"));
  auto follower =
      bytecask::DB::open(td.path / "follower", follower_opts(256));
  const std::string big(300, 'x');
  auto expected = markers(leader);
  REQUIRE(expected.size() == 1);
  for (int round = 0; round < 2; ++round) {
    leader.set_mode(Mode::Follower);
    leader.set_mode(Mode::Leader);  // a marker, then writes that rotate
    expected.push_back(markers(leader).back());
    for (int i = 0; i < 3; ++i)
      leader.put({}, to_bytes(std::format("r{}k{}", round, i)), to_bytes(big));
    // The first chunk, marker included, is appended; the rotation after it
    // fails in memory, so nothing is published and writes are refused.
    const auto held = markers(follower);
    CHECK(held.size() == (round == 0 ? 0 : expected.size() - 1));
    follower.test_in_finish_rotation_ = [] { throw std::bad_alloc{}; };
    CHECK_THROWS_AS((void)replicate(leader, follower), std::bad_alloc);
    follower.test_in_finish_rotation_ = {};
    CHECK(markers(follower) == held);  // nothing published
    REQUIRE_NOTHROW(follower.resume());
    CHECK(markers(follower) == expected);
    catch_up(leader, follower);
    CHECK(markers(follower) == expected);
    CHECK(same_history(history(follower), history(leader)));
  }
}

TEST_CASE("a promotion that fills the active file rotates it, unless no file "
          "id is left",
          "[replication][change_marker][limits]") {
  // A 75-byte put leaves the 100-byte file 25 short; the 27-byte marker
  // takes it past the threshold.
  TempDir td;
  const std::string value(55, 'v');
  const std::vector<bytecask::DataEntryView> slice{
      {1, EntryType::Put, to_bytes("k"), to_bytes(value)}};
  SECTION("with an id, the file is rotated") {
    auto db = bytecask::DB::open(td.path / "db", follower_opts(100));
    db.ingest({}, slice);
    REQUIRE(db.file_stats().size() == 1);
    db.set_mode(Mode::Leader);
    CHECK(db.mode() == Mode::Leader);
    CHECK(db.file_stats().size() == 2);
    CHECK(markers(db).size() == 1);
    CHECK(db.put({}, to_bytes("k2"), to_bytes("v")).sequence == 3);
  }
  SECTION("without one, the promotion still goes through and the file "
          "stays active") {
    auto db = bytecask::DB::open(td.path / "db", follower_opts(100));
    db.ingest({}, slice);
    db.test_set_next_file_id(bytecask::KeyDirEntry::kMaxFileId + 1);
    db.set_mode(Mode::Leader);
    CHECK(db.mode() == Mode::Leader);
    CHECK(db.file_stats().size() == 1);
    CHECK(markers(db).size() == 1);
    CHECK(db.durable_sequence() == 2);
    CHECK_FALSE(db.is_degraded());
  }
}

TEST_CASE("a promotion that fails after its append refuses writes until "
          "resume(), which finds the marker once",
          "[replication][change_marker][degraded][resume]") {
  // The 75-byte put leaves the 100-byte file 25 short, so the marker's
  // append is followed by a rotation, whose in-memory step is made to throw.
  TempDir td;
  auto db = bytecask::DB::open(td.path / "db", follower_opts(100));
  const std::string value(55, 'v');
  const std::vector<bytecask::DataEntryView> slice{
      {1, EntryType::Put, to_bytes("k"), to_bytes(value)}};
  db.ingest({}, slice);
  db.test_in_finish_rotation_ = [] { throw std::bad_alloc{}; };
  CHECK_THROWS_AS(db.set_mode(Mode::Leader), std::bad_alloc);
  db.test_in_finish_rotation_ = {};
  // The marker reached the file but nothing was published: a healthy
  // follower here would append a second marker under the same sequence.
  CHECK(db.mode() == Mode::Follower);
  CHECK(db.is_degraded());
  CHECK_THROWS_AS(db.set_mode(Mode::Leader), bytecask::DbDegraded);
  CHECK_THROWS_AS(db.ingest({}, {}), bytecask::DbDegraded);
  REQUIRE_NOTHROW(db.resume());
  const auto found = markers(db);
  REQUIRE(found.size() == 1);
  CHECK(found[0].since_sequence == 2);
  db.set_mode(Mode::Leader);
  CHECK(db.mode() == Mode::Leader);
  REQUIRE(markers(db).size() == 2);
  CHECK(markers(db)[1].since_sequence > found[0].since_sequence);
  db.close();
  // Reopened as a follower, which writes no marker of its own.
  auto reopened = bytecask::DB::open(td.path / "db", follower_opts());
  CHECK(markers(reopened).size() == 2);
}

TEST_CASE("a change marker inside a batch, with a key or with a short id on "
          "disk is damage: cut from the newest file's tail, refused anywhere "
          "else",
          "[replication][change_marker][recovery]") {
  const auto id = bytecask::encode_marker_id(7);
  auto rec = [](std::uint64_t seq, EntryType type, bytecask::BytesView key,
                bytecask::BytesView value) {
    return bytecask::serialize_entry(seq, type, key, value);
  };
  std::vector<std::byte> in_batch;
  for (const auto &r : {rec(10, EntryType::BulkBegin, {}, {}),
                        rec(11, EntryType::Put, to_bytes("c"), to_bytes("3")),
                        rec(12, EntryType::ChangeMarker, {}, id),
                        rec(13, EntryType::BulkEnd, {}, {})})
    in_batch.insert(in_batch.end(), r.begin(), r.end());
  const std::vector<std::pair<std::string, std::vector<std::byte>>> cases{
      {"inside a batch", in_batch},
      {"with a key", rec(10, EntryType::ChangeMarker, to_bytes("k"), id)},
      {"with a short id", rec(10, EntryType::ChangeMarker, {}, to_bytes("1234"))},
  };
  for (const auto &[name, bad] : cases) {
    INFO(name);
    TempDir td;
    const auto dir = td.path / "db";
    std::filesystem::path sealed;
    std::vector<ChangeMarker> opened;  // the marker
    {
      auto db = bytecask::DB::open(dir);
      db.put({}, to_bytes("a"), to_bytes("1"));
      opened = markers(db);
      REQUIRE(opened.size() == 1);
      sealed = db.create_manifest().files.at(0).data_path;
      db.put({}, to_bytes("b"), to_bytes("2"));
    }
    auto remove_hints = [&] {
      for (const auto &e : std::filesystem::directory_iterator{dir})
        if (e.path().extension() == ".hint") std::filesystem::remove(e.path());
    };
    std::filesystem::path newest;
    for (const auto &e : std::filesystem::directory_iterator{dir})
      if (e.path().extension() == ".data" && e.path() != sealed) newest = e.path();
    REQUIRE_FALSE(newest.empty());
    auto append = [&](const std::filesystem::path &p) {
      std::ofstream f{p, std::ios::binary | std::ios::app};
      f.write(reinterpret_cast<const char *>(bad.data()),
              static_cast<std::streamsize>(bad.size()));
    };

    remove_hints();
    const auto newest_size = std::filesystem::file_size(newest);
    append(newest);
    {
      // The tail is cut, the marker with it. Opened as a follower, which
      // writes no marker of its own.
      auto db = bytecask::DB::open(dir, follower_opts());
      CHECK(kv(db) == std::map<std::string, std::string>{{"a", "1"}, {"b", "2"}});
      CHECK(markers(db) == opened);
    }
    CHECK(std::filesystem::file_size(newest) == newest_size);

    remove_hints();
    append(sealed);
    CHECK_THROWS_AS(bytecask::DB::open(dir), std::runtime_error);
  }
}

TEST_CASE("a hint entry for a change marker is refused unless it is keyless "
          "with an 8-byte id",
          "[replication][change_marker][recovery]") {
  // The data file module has a deserialize_entry of its own over the same
  // span type; the hint one is named by its signature.
  constexpr auto parse = static_cast<std::pair<bytecask::HintEntry, std::size_t> (*)(
      std::span<const std::byte>)>(&bytecask::deserialize_entry);
  const auto good = bytecask::serialize_change_marker_entry(5, 40, 0x1234);
  const auto [entry, consumed] = parse(good);
  CHECK(consumed == good.size());
  CHECK(entry.entry_type == EntryType::ChangeMarker);
  CHECK(entry.sequence == 5);
  CHECK(entry.file_offset == 40);
  CHECK(entry.marker_id == 0x1234);
  CHECK(entry.key.empty());

  // A key where there must be none would shift the id to the wrong bytes.
  const auto keyed = bytecask::serialize_entry(
      5, EntryType::ChangeMarker, 40, bytecask::kChangeMarkerIdBytes,
      to_bytes("k"));
  CHECK_THROWS_AS(parse(keyed), std::runtime_error);
  // A value size other than the id's.
  const auto short_id =
      bytecask::serialize_entry(5, EntryType::ChangeMarker, 40, 4, {});
  CHECK_THROWS_AS(parse(short_id), std::runtime_error);
  // A well-formed header whose id was cut off.
  const std::vector<std::byte> cut(good.begin(), good.end() - 3);
  CHECK_THROWS_AS(parse(cut), std::runtime_error);
}

TEST_CASE("set_mode(Leader) writes promotion marker at durable_sequence() + 1 "
          "across all follower entry states",
          "[replication][change_marker]") {
  const auto check_promote = [](bytecask::DB &db) {
    REQUIRE(db.mode() == Mode::Follower);
    REQUIRE_FALSE(db.is_degraded());
    const auto durable_before = db.durable_sequence();
    db.set_mode(Mode::Leader);
    REQUIRE(db.mode() == Mode::Leader);
    const auto ms = db.markers();
    REQUIRE_FALSE(ms.empty());
    CHECK(ms.back().since_sequence == durable_before + 1);
    CHECK(db.durable_sequence() == durable_before + 1);
  };

  SECTION("1. fresh follower open") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db", follower_opts());
    REQUIRE(db.durable_sequence() == 0);
    check_promote(db);
  }

  SECTION("2. reopened follower with existing data") {
    TempDir td;
    const auto dir = td.path / "db";
    {
      auto db = bytecask::DB::open(dir);
      db.put({}, to_bytes("a"), to_bytes("1"));
      db.put({}, to_bytes("b"), to_bytes("2"));
    }
    auto db = bytecask::DB::open(dir, follower_opts());
    REQUIRE(db.durable_sequence() == 3);
    check_promote(db);
  }

  SECTION("3. fresh leader with no writes -> step down -> promote") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db");
    db.set_mode(Mode::Follower);
    REQUIRE(db.durable_sequence() == 0);
    check_promote(db);
  }

  SECTION("4. leader with sync=true writes -> step down -> promote") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db");
    db.put({.sync = true}, to_bytes("a"), to_bytes("1"));
    db.set_mode(Mode::Follower);
    REQUIRE(db.durable_sequence() == 2);
    check_promote(db);
  }

  SECTION("5. leader with sync=false writes -> step down -> promote") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db");
    db.put({.sync = false}, to_bytes("a"), to_bytes("1"));
    db.put({.sync = false}, to_bytes("b"), to_bytes("2"));
    db.set_mode(Mode::Follower);
    REQUIRE(db.durable_sequence() == 3);
    check_promote(db);
  }

  SECTION("6. degraded leader with sync=false writes -> step down -> resume -> "
          "promote") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db");
    db.put({.sync = true}, to_bytes("a"), to_bytes("1"));
    db.put({.sync = false}, to_bytes("b"), to_bytes("2"));
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS(db.put({.sync = true}, to_bytes("c"), to_bytes("3")),
                      std::system_error);
    }
    REQUIRE(db.is_degraded());
    db.set_mode(Mode::Follower);
    REQUIRE(db.mode() == Mode::Follower);
    REQUIRE(db.is_degraded());
    CHECK_THROWS_AS(db.set_mode(Mode::Leader), bytecask::DbDegraded);
    REQUIRE_NOTHROW(db.resume());
    check_promote(db);
  }

  SECTION("7. follower after ingest across rotation -> promote") {
    TempDir td;
    auto leader = bytecask::DB::open(td.path / "leader");
    for (int i = 0; i < 6; ++i) {
      leader.put({}, to_bytes(std::format("k{}", i)),
                 to_bytes(std::string(40, 'v')));
    }
    auto follower =
        bytecask::DB::open(td.path / "follower", follower_opts(128));
    catch_up(leader, follower);
    REQUIRE(follower.durable_sequence() == leader.durable_sequence());
    check_promote(follower);
  }

  SECTION("8. follower after failed ingest -> resume -> promote") {
    TempDir td;
    auto leader = bytecask::DB::open(td.path / "leader");
    leader.put({}, to_bytes("a"), to_bytes("1"));
    leader.put({}, to_bytes("b"), to_bytes("2"));
    auto follower = bytecask::DB::open(td.path / "follower", follower_opts());
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS((void)replicate(leader, follower), std::system_error);
    }
    REQUIRE(follower.is_degraded());
    REQUIRE_NOTHROW(follower.resume());
    check_promote(follower);
  }

  SECTION("validate_state_consistency rejects healthy follower with "
          "next_seq != durable_seq + 1 and allows leader or degraded follower") {
    TempDir td;
    auto db = bytecask::DB::open(td.path / "db", follower_opts());
    const auto base = *db.engine_state();
    // Healthy follower with next_seq == durable_seq + 1: valid.
    CHECK_NOTHROW(db.test_validate_state_consistency(base));

    // Healthy follower with next_seq != durable_seq + 1: refused.
    auto bad = base;
    bad.next_seq = bad.durable_seq + 2;
    CHECK_THROWS_AS(db.test_validate_state_consistency(bad),
                    std::runtime_error);

    // Degraded follower may hold unsynced entries.
    auto degraded_follower = bad;
    degraded_follower.degraded = true;
    CHECK_NOTHROW(db.test_validate_state_consistency(degraded_follower));

    // Healthy leader may hold unsynced (sync=false) entries.
    auto leader_unsynced = bad;
    leader_unsynced.mode = Mode::Leader;
    CHECK_NOTHROW(db.test_validate_state_consistency(leader_unsynced));
  }
}

TEST_CASE("DB::markers() online and offline inspect markers without mutating "
          "the directory",
          "[replication][change_marker]") {
  struct FileSnap {
    std::uintmax_t size;
    std::filesystem::file_time_type mtime;
    auto operator==(const FileSnap &) const -> bool = default;
  };
  const auto snapshot_dir = [](const std::filesystem::path &dir) {
    std::map<std::string, FileSnap> out;
    for (const auto &e : std::filesystem::directory_iterator{dir}) {
      out.emplace(e.path().filename().string(),
                  FileSnap{e.file_size(), e.last_write_time()});
    }
    return out;
  };

  SECTION("empty directory without .lock returns empty and creates nothing") {
    TempDir td;
    const auto dir = td.path / "empty";
    std::filesystem::create_directories(dir);
    CHECK(bytecask::DB::markers(dir).empty());
    CHECK(snapshot_dir(dir).empty());
  }

  SECTION("non-existent directory or regular file throws std::system_error") {
    TempDir td;
    CHECK_THROWS_AS((void)bytecask::DB::markers(td.path / "missing"),
                    std::system_error);
    const auto reg = td.path / "regular_file";
    { std::ofstream{reg} << "not a dir"; }
    try {
      (void)bytecask::DB::markers(reg);
      FAIL("expected std::system_error for regular file");
    } catch (const std::system_error &e) {
      CHECK(e.code() == std::errc::not_a_directory);
    }
  }

  SECTION("online markers work across modes/degraded, throw after close; "
          "offline rejects live DB with EWOULDBLOCK and matches after close") {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = bytecask::DB::open(dir, {.max_file_bytes = 128});
    CHECK(db.markers().empty());
    db.put({}, to_bytes("a"), to_bytes(std::string(80, 'a')));
    db.set_mode(Mode::Follower);
    const auto m1 = db.markers();
    REQUIRE(m1.size() == 1);
    db.set_mode(Mode::Leader);
    db.put({}, to_bytes("b"), to_bytes(std::string(80, 'b')));
    const auto m2 = db.markers();
    REQUIRE(m2.size() == 2);
    CHECK(m2 == markers(db));
    CHECK(m2[0].since_sequence < m2[1].since_sequence);

#ifndef __EMSCRIPTEN__  // Emscripten does not enforce flock()
    // Offline call fails with EWOULDBLOCK while DB holds LOCK_EX.
    try {
      (void)bytecask::DB::markers(dir);
      FAIL("expected std::system_error while DB is open");
    } catch (const std::system_error &e) {
      CHECK(e.code() == std::errc::resource_unavailable_try_again);
    }
#endif  // __EMSCRIPTEN__

    // Online markers still works when degraded.
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS(db.put({}, to_bytes("c"), to_bytes("3")),
                      std::system_error);
    }
    REQUIRE(db.is_degraded());
    CHECK(db.markers() == m2);

    db.close();
    CHECK_THROWS_AS((void)db.markers(), bytecask::DbClosed);

    // Offline markers matches online markers and does not touch any file.
    const auto before = snapshot_dir(dir);
    CHECK(bytecask::DB::markers(dir) == m2);
    CHECK(snapshot_dir(dir) == before);

#ifndef __EMSCRIPTEN__  // Emscripten does not enforce flock()
    // Concurrent LOCK_SH holders do not block offline DB::markers(dir).
    const int sh_fd =
        ::open((dir / ".lock").c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    REQUIRE(sh_fd != -1);
    REQUIRE(::flock(sh_fd, LOCK_SH | LOCK_NB) == 0);
    CHECK(bytecask::DB::markers(dir) == m2);
    ::close(sh_fd);
#endif  // __EMSCRIPTEN__
  }

  SECTION("offline ignores .tmp files, falls back on corrupt hint, tolerates "
          "missing hint and newest torn tail, and refuses older-file damage") {
    TempDir td;
    const auto dir = td.path / "db";
    std::vector<ChangeMarker> expected;
    std::filesystem::path oldest_data;
    std::filesystem::path newest_data;
    {
      auto db = bytecask::DB::open(dir, {.max_file_bytes = 128});
      db.put({}, to_bytes("a"), to_bytes(std::string(100, 'a')));
      db.set_mode(Mode::Follower);
      db.set_mode(Mode::Leader);
      db.put({}, to_bytes("b"), to_bytes(std::string(100, 'b')));
      const auto manifest = db.create_manifest();
      std::vector<std::filesystem::path> non_empty;
      for (const auto &fi : manifest.files) {
        if (std::filesystem::file_size(fi.data_path) >
            bytecask::kDataFileHeaderSize) {
          non_empty.push_back(fi.data_path);
        }
      }
      REQUIRE(non_empty.size() >= 2);
      oldest_data = non_empty.front();
      newest_data = non_empty.back();
      expected = db.markers();
      db.close();
    }
    REQUIRE(expected.size() == 2);

    // Add stale .data.tmp and .hint.tmp — offline must ignore and keep them.
    {
      std::ofstream{dir / "stale.data.tmp", std::ios::binary} << "garbage";
      std::ofstream{dir / "stale.hint.tmp", std::ios::binary} << "garbage";
    }

    // Corrupt oldest hint file -> fallback to scanning its data file.
    {
      auto hint0 = oldest_data;
      hint0.replace_extension(".hint");
      REQUIRE(std::filesystem::exists(hint0));
      std::ofstream f{hint0, std::ios::binary | std::ios::trunc};
      f << "not a valid hint";
    }
    // Remove newest hint file and append torn tail to newest data file.
    {
      auto hint_last = newest_data;
      hint_last.replace_extension(".hint");
      std::filesystem::remove(hint_last);
      std::ofstream f{newest_data, std::ios::binary | std::ios::app};
      const std::array<char, 9> torn{1, 2, 3, 4, 5, 6, 7, 8, 9};
      f.write(torn.data(), static_cast<std::streamsize>(torn.size()));
    }

    const auto before = snapshot_dir(dir);
    CHECK(bytecask::DB::markers(dir) == expected);
    CHECK(snapshot_dir(dir) == before);
    CHECK(std::filesystem::exists(dir / "stale.data.tmp"));
    CHECK(std::filesystem::exists(dir / "stale.hint.tmp"));

    // Two hint-less files: older clean + newer torn tail succeeds read-only.
    {
      auto hint0 = oldest_data;
      hint0.replace_extension(".hint");
      std::filesystem::remove(hint0);
    }
    const auto before_two_hintless = snapshot_dir(dir);
    CHECK(bytecask::DB::markers(dir) == expected);
    CHECK(snapshot_dir(dir) == before_two_hintless);

    // Append torn tail to older hint-less file -> refused!
    {
      std::ofstream f{oldest_data, std::ios::binary | std::ios::app};
      const std::array<char, 9> torn{9, 8, 7, 6, 5, 4, 3, 2, 1};
      f.write(torn.data(), static_cast<std::streamsize>(torn.size()));
    }
    const auto before_err = snapshot_dir(dir);
    CHECK_THROWS_AS((void)bytecask::DB::markers(dir), std::runtime_error);
    CHECK(snapshot_dir(dir) == before_err);

    // Corrupt hint + corrupt data file -> fallback scan throws runtime_error.
    {
      auto hint0 = oldest_data;
      hint0.replace_extension(".hint");
      std::ofstream{hint0, std::ios::binary | std::ios::trunc} << "bad hint";
      // Flip a byte inside a committed record of oldest_data so CRC fails.
      std::fstream f{oldest_data,
                     std::ios::binary | std::ios::in | std::ios::out};
      char b = 0;
      f.seekg(static_cast<std::streamoff>(bytecask::kDataFileHeaderSize));
      f.read(&b, 1);
      b ^= 0x5A;
      f.seekp(static_cast<std::streamoff>(bytecask::kDataFileHeaderSize));
      f.write(&b, 1);
    }
    CHECK_THROWS_AS((void)bytecask::DB::markers(dir), std::runtime_error);
  }

  SECTION("offline deduplicates interrupted vacuum copy and rejects "
          "conflicting or non-compaction duplicate markers") {
    TempDir td;
    const auto dir = td.path / "db";
    std::vector<ChangeMarker> expected;
    {
      auto db = bytecask::DB::open(dir);
      db.put({}, to_bytes("a"), to_bytes("1"));
      expected = db.markers();
      db.close();
    }
    REQUIRE(expected.size() == 1);

    std::filesystem::path orig_data;
    for (const auto &e : std::filesystem::directory_iterator{dir}) {
      if (e.path().extension() == ".data") orig_data = e.path();
    }
    REQUIRE_FALSE(orig_data.empty());

    // Duplicate the data file (simulating interrupted vacuum copy with same marker).
    const auto dup_data = dir / "data_99999999999999_0000000000000001_V02.data";
    std::filesystem::copy_file(orig_data, dup_data);
    const auto before = snapshot_dir(dir);
    CHECK(bytecask::DB::markers(dir) == expected);
    CHECK(snapshot_dir(dir) == before);

    std::array<std::byte, bytecask::kDataFileHeaderSize> v02_hdr{};
    bytecask::write_data_file_header(v02_hdr, 0);

    // Two unrelated non-compaction files sharing identical (since_sequence, id) -> refused!
    {
      const auto m_rec = bytecask::serialize_entry(
          expected[0].since_sequence, EntryType::ChangeMarker, {},
          bytecask::encode_marker_id(expected[0].id));
      const auto other_put = bytecask::serialize_entry(
          expected[0].since_sequence + 1, EntryType::Put, to_bytes("other_key"),
          to_bytes("different_val"));
      std::ofstream f{dup_data, std::ios::binary | std::ios::trunc};
      f.write(reinterpret_cast<const char *>(v02_hdr.data()),
              static_cast<std::streamsize>(v02_hdr.size()));
      f.write(reinterpret_cast<const char *>(m_rec.data()),
              static_cast<std::streamsize>(m_rec.size()));
      f.write(reinterpret_cast<const char *>(other_put.data()),
              static_cast<std::streamsize>(other_put.size()));
    }
    CHECK_THROWS_AS((void)bytecask::DB::markers(dir), std::runtime_error);

    // Replace dup_data with a conflicting ChangeMarker at the same sequence -> refused!
    const auto conflict_rec = bytecask::serialize_entry(
        expected[0].since_sequence, EntryType::ChangeMarker, {},
        bytecask::encode_marker_id(expected[0].id ^ 0x12345678ULL));
    {
      std::ofstream f{dup_data, std::ios::binary | std::ios::trunc};
      f.write(reinterpret_cast<const char *>(v02_hdr.data()),
              static_cast<std::streamsize>(v02_hdr.size()));
      f.write(reinterpret_cast<const char *>(conflict_rec.data()),
              static_cast<std::streamsize>(conflict_rec.size()));
    }
    CHECK_THROWS_AS((void)bytecask::DB::markers(dir), std::runtime_error);

    // Duplicate identical (since_sequence, id) within the same file -> refused!
    std::filesystem::remove(dup_data);
    auto orig_hint = orig_data;
    orig_hint.replace_extension(".hint");
    std::filesystem::remove(orig_hint);
    {
      const auto m_rec = bytecask::serialize_entry(
          expected[0].since_sequence, EntryType::ChangeMarker, {},
          bytecask::encode_marker_id(expected[0].id));
      std::ofstream f{orig_data, std::ios::binary | std::ios::app};
      f.write(reinterpret_cast<const char *>(m_rec.data()),
              static_cast<std::streamsize>(m_rec.size()));
    }
    CHECK_THROWS_AS((void)bytecask::DB::markers(dir), std::runtime_error);
  }
}

TEST_CASE("ingest boundary_snaps captures durable commit-unit snapshots across "
          "batches, overwrites, rotations and backends",
          "[replication][change_marker][ingest]") {
  const auto snap_kv = [](const bytecask::Snapshot &snap) {
    std::map<std::string, std::string> out;
    for (auto &[k, v] : snap.iter_from({})) {
      out[to_string(k)] = to_string(v);
    }
    return out;
  };

  const std::vector<bytecask::IoBackend> backends{
      bytecask::IoBackend::Pread,
#ifndef __EMSCRIPTEN__  // no mmap-backed data file in the WASM build
      bytecask::IoBackend::Mmap,
#endif  // __EMSCRIPTEN__
      bytecask::IoBackend::BufferPool,
  };
  for (const auto backend : backends) {
    TempDir td;
    auto leader = bytecask::DB::open(td.path / "leader");
    // Unit 1: leader open marker (seq 1); Unit 2: standalone put (seq 2).
    const auto s1 = leader.put({}, to_bytes("k1"), to_bytes("v1")).sequence;
    const auto kv_after_1 = kv(leader);
    // Unit 3: overwrite k1 in same chunk (exercises PendingRecords).
    const auto s2 = leader.put({}, to_bytes("k1"), to_bytes("v2_over")).sequence;
    const auto kv_after_2 = kv(leader);
    // Unit 4: mid-slice promotion marker (proves boundary_snaps marker() transitions).
    leader.set_mode(Mode::Follower);
    leader.set_mode(Mode::Leader);
    const auto promo_seq = leader.durable_sequence();
    const auto kv_after_promo = kv(leader);
    // Unit 5: put r1, r2 and del k1 in a multi-op batch.
    bytecask::WritePlan batch_plan;
    batch_plan.put(to_bytes("r1"), to_bytes(std::string(60, 'a')));
    batch_plan.put(to_bytes("r2"), to_bytes(std::string(60, 'b')));
    batch_plan.del(to_bytes("k1"));
    const auto batch_res = leader.apply_batch({}, std::move(batch_plan));
    REQUIRE(batch_res.has_value());
    const auto s3 = batch_res->sequence;
    const auto kv_after_3 = kv(leader);
    // Unit 6: range delete covering r1..r2 (exercises PendingRecords range scan).
    const auto s4 =
        leader.del_range({}, to_bytes("r0"), to_bytes("r9")).sequence;
    const auto kv_after_4 = kv(leader);
    // Unit 7: standalone put after range delete.
    const auto s5 =
        leader.put({}, to_bytes("final"), to_bytes(std::string(60, 'z')))
            .sequence;
    const auto kv_after_5 = kv(leader);

    const auto full_slice = slice(leader, 0);
    const auto leader_markers = leader.markers();
    REQUIRE(leader_markers.size() == 2);
    const auto m_seq = leader_markers[0].since_sequence;
    CHECK(leader_markers[1].since_sequence == promo_seq);

    bytecask::Options fopts = follower_opts(160);
    fopts.io_backend = backend;
    if (backend == bytecask::IoBackend::BufferPool) {
      fopts.buffer_pool = {.capacity_bytes = 64 * 1024, .direct_io = false};
    }

    // 1. Capture all units (min_snapshot_seq = 0) across rotations.
    {
      auto follower = bytecask::DB::open(td.path / "f_all", fopts);
      std::vector<bytecask::Snapshot> snaps;
      follower.ingest(full_slice.header, full_slice.views(), 0, &snaps);

      // Units: OpenMarker, Put, Put, PromoMarker, Batch(BulkEnd), RangeDel, Put.
      REQUIRE(snaps.size() == 7);
      CHECK(snaps[0].sequence() == m_seq);
      CHECK(snaps[0].marker() == leader_markers[0]);
      CHECK(snap_kv(snaps[0]).empty());

      CHECK(snaps[1].sequence() == s1);
      CHECK(snaps[1].marker() == leader_markers[0]);
      CHECK(snap_kv(snaps[1]) == kv_after_1);

      CHECK(snaps[2].sequence() == s2);
      CHECK(snaps[2].marker() == leader_markers[0]);
      CHECK(snap_kv(snaps[2]) == kv_after_2);

      CHECK(snaps[3].sequence() == promo_seq);
      CHECK(snaps[3].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[3]) == kv_after_promo);

      CHECK(snaps[4].sequence() == s3);
      CHECK(snaps[4].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[4]) == kv_after_3);

      CHECK(snaps[5].sequence() == s4);
      CHECK(snaps[5].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[5]) == kv_after_4);

      CHECK(snaps[6].sequence() == s5);
      CHECK(snaps[6].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[6]) == kv_after_5);

      // changes_since(boundary_snap, 0) yields the exact durable prefix of
      // full_slice up to each boundary snapshot's sequence and matching header.
      for (const auto &bs : snaps) {
        const auto ch = collect_changes(follower.changes_since(bs, 0));
        CHECK(ch.header.from_sequence == 0);
        CHECK(ch.header.marker == kOriginMarker);
        OwnedEntries expected_prefix;
        expected_prefix.header = ch.header;
        for (const auto &e : full_slice.entries) {
          if (e.sequence > bs.sequence()) break;
          expected_prefix.entries.push_back(e);
        }
        CHECK(same_history(ch, expected_prefix));
        if (bs.sequence() >= promo_seq) {
          const auto post = follower.changes_since(bs, promo_seq);
          CHECK(post.header.marker == leader_markers[1]);
        }
      }

      // Snapshots survive subsequent vacuum and DB close/destruction.
      while (follower.vacuum({.fragmentation_threshold = 0.0})) {
      }
      follower.close();
      CHECK(snap_kv(snaps[1]) == kv_after_1);
      CHECK(snap_kv(snaps[2]) == kv_after_2);
      CHECK(snap_kv(snaps[3]) == kv_after_promo);
      CHECK(snap_kv(snaps[4]) == kv_after_3);
      CHECK(snap_kv(snaps[5]) == kv_after_4);
      CHECK(snap_kv(snaps[6]) == kv_after_5);
    }

    // 2. min_snapshot_seq pointing inside the batch captures BulkEnd onward.
    {
      auto follower = bytecask::DB::open(td.path / "f_mid", fopts);
      std::vector<bytecask::Snapshot> snaps;
      follower.ingest(full_slice.header, full_slice.views(), promo_seq + 1,
                      &snaps);
      REQUIRE(snaps.size() == 3);
      CHECK(snaps[0].sequence() == s3);
      CHECK(snaps[0].marker() == leader_markers[1]);
      CHECK(snaps[1].sequence() == s4);
      CHECK(snaps[1].marker() == leader_markers[1]);
      CHECK(snaps[2].sequence() == s5);
      CHECK(snaps[2].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[0]) == kv_after_3);
      CHECK(snap_kv(snaps[1]) == kv_after_4);
      CHECK(snap_kv(snaps[2]) == kv_after_5);
    }

    // 3. min_snapshot_seq == slice_last_seq and > slice_last_seq: single snap
    // at slice_last_seq (no duplicate, zero intermediate freezes).
    for (const auto min_seq : {s5, s5 + 100}) {
      auto follower = bytecask::DB::open(
          td.path / std::format("f_high_{}", min_seq), fopts);
      std::vector<bytecask::Snapshot> snaps;
      follower.ingest(full_slice.header, full_slice.views(), min_seq, &snaps);
      REQUIRE(snaps.size() == 1);
      CHECK(snaps[0].sequence() == s5);
      CHECK(snaps[0].marker() == leader_markers[1]);
      CHECK(snap_kv(snaps[0]) == kv_after_5);

      // All-duplicate re-delivery clears boundary_snaps.
      follower.ingest(full_slice.header, full_slice.views(), 0, &snaps);
      CHECK(snaps.empty());

      // Empty slice clears boundary_snaps.
      snaps.push_back(follower.snapshot());
      const bytecask::ChangeHeader empty_hdr{leader_markers[1], s5};
      follower.ingest(empty_hdr, {}, 0, &snaps);
      CHECK(snaps.empty());
    }
  }
}

TEST_CASE("ingest boundary_snaps is untouched on every failure path and "
          "VersionChain retracts cleanly",
          "[replication][change_marker][ingest][degraded][resume]") {
  TempDir td;
  auto leader = bytecask::DB::open(td.path / "leader");
  leader.put({}, to_bytes("a"), to_bytes(std::string(60, '1')));
  leader.put({}, to_bytes("a"), to_bytes(std::string(60, '2')));
  leader.put({}, to_bytes("b"), to_bytes(std::string(60, '3')));
  const auto full = slice(leader, 0);

  SECTION("append failure leaves boundary_snaps untouched and resumes cleanly") {
    auto follower = bytecask::DB::open(td.path / "f1", follower_opts(128));
    std::vector<bytecask::Snapshot> snaps;
    snaps.push_back(follower.snapshot());
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_append"};
      CHECK_THROWS_AS(follower.ingest(full.header, full.views(), 0, &snaps),
                      std::system_error);
    }
    REQUIRE(snaps.size() == 1);
    CHECK(snaps[0].sequence() == 0);
    REQUIRE(follower.is_degraded());
    REQUIRE_NOTHROW(follower.resume());
    follower.ingest(full.header, full.views(), 0, &snaps);
    CHECK(snaps.back().sequence() == full.entries.back().sequence);
  }

  SECTION("final sync failure leaves boundary_snaps untouched and resumes cleanly") {
    auto follower = bytecask::DB::open(td.path / "f2", follower_opts());
    std::vector<bytecask::Snapshot> snaps;
    snaps.push_back(follower.snapshot());
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS(follower.ingest(full.header, full.views(), 0, &snaps),
                      std::system_error);
    }
    REQUIRE(snaps.size() == 1);
    CHECK(snaps[0].sequence() == 0);
    REQUIRE(follower.is_degraded());
    REQUIRE_NOTHROW(follower.resume());
    CHECK(follower.durable_sequence() == full.entries.back().sequence);
  }

  SECTION("mid-slice rotation fdatasync failure leaves boundary_snaps untouched "
          "and resumes cleanly") {
    auto follower = bytecask::DB::open(td.path / "f_rot_sync", follower_opts(128));
    std::vector<bytecask::Snapshot> snaps;
    snaps.push_back(follower.snapshot());
    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS(follower.ingest(full.header, full.views(), 0, &snaps),
                      std::system_error);
    }
    REQUIRE(snaps.size() == 1);
    CHECK(snaps[0].sequence() == 0);
    REQUIRE(follower.is_degraded());
    REQUIRE_NOTHROW(follower.resume());
    follower.ingest(full.header, full.views(), 0, &snaps);
    CHECK(follower.durable_sequence() == full.entries.back().sequence);
    CHECK(kv(follower) == kv(leader));
  }

  SECTION("in-memory rotation failure leaves boundary_snaps untouched and "
          "retracts VersionChain") {
    auto follower = bytecask::DB::open(td.path / "f3", follower_opts(128));
    std::vector<bytecask::Snapshot> snaps;
    snaps.push_back(follower.snapshot());
    follower.test_in_finish_rotation_ = [] [[noreturn]] {
      throw std::bad_alloc{};
    };
    CHECK_THROWS_AS(follower.ingest(full.header, full.views(), 0, &snaps),
                    std::bad_alloc);
    follower.test_in_finish_rotation_ = {};
    REQUIRE(snaps.size() == 1);
    CHECK(snaps[0].sequence() == 0);
    REQUIRE(follower.is_degraded());
    REQUIRE_NOTHROW(follower.resume());
    follower.ingest(full.header, full.views(), 0, &snaps);
    CHECK(follower.durable_sequence() == full.entries.back().sequence);
    CHECK(kv(follower) == kv(leader));
  }
}
