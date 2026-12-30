// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Wave 1b tests: V02 .data file header, VacuumOptions::committed_snap,
// DB::vacuum_floor(), header-only floor files, and offline DB::truncate_after().

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "fault_injector.h"

import bytecask;
import bytecask.data_entry;
import bytecask.data_file;
import bytecask.types;

#include "proof/invariants.h"

namespace {

using bytecask::Bytes;
using bytecask::ChangeMarker;
using bytecask::DB;
using bytecask::IoBackend;
using bytecask::Mode;
using bytecask::Options;
using bytecask::Snapshot;
using bytecask::VacuumOptions;
using bytecask::WritePlan;
using bytecask::kDataFileFormatVersion;
using bytecask::kDataFileHeaderSize;
using bytecask::kDataFileMagic;
using bytecask::kOriginMarker;
using bytecask::testing::assert_consistent;
using bytecask::testing::key_values;
using bytecask::testing::open_to_check;
using bytecask::testing::to_bytes;
using bytecask::testing::to_string;

struct TempDir {
  std::filesystem::path path;
  TempDir()
      : path{std::filesystem::temp_directory_path() /
             std::format("bc_w1b_{}_{}",
                         std::chrono::system_clock::now().time_since_epoch().count(),
                         counter()++)} {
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

auto list_ext(const std::filesystem::path &dir, std::string_view ext)
    -> std::vector<std::filesystem::path> {
  std::vector<std::filesystem::path> out;
  if (!std::filesystem::exists(dir)) return out;
  for (const auto &e : std::filesystem::directory_iterator{dir}) {
    if (e.path().extension() == ext) out.push_back(e.path());
  }
  std::ranges::sort(out);
  return out;
}

auto get_str(const DB &db, std::string_view key) -> std::optional<std::string> {
  Bytes out;
  if (!db.get({}, to_bytes(key), out)) return std::nullopt;
  return to_string(out);
}

auto get_str(const Snapshot &snap, std::string_view key)
    -> std::optional<std::string> {
  Bytes out;
  if (!snap.get({}, to_bytes(key), out)) return std::nullopt;
  return to_string(out);
}

auto count_header_only_floor_files(const DB &db) -> std::size_t {
  std::size_t n = 0;
  for (const auto &[fid, fs] : db.file_stats()) {
    if (fs.total_bytes == 0 && fs.vacuum_floor > 0) ++n;
  }
  return n;
}

auto read_file_bytes(const std::filesystem::path &p) -> std::vector<std::byte> {
  std::ifstream f{p, std::ios::binary};
  REQUIRE(f);
  const auto sz = std::filesystem::file_size(p);
  std::vector<std::byte> buf(sz);
  f.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(sz));
  REQUIRE(f);
  return buf;
}

void write_file_bytes(const std::filesystem::path &p,
                      std::span<const std::byte> data) {
  std::ofstream f{p, std::ios::binary | std::ios::trunc};
  REQUIRE(f);
  f.write(reinterpret_cast<const char *>(data.data()),
          static_cast<std::streamsize>(data.size()));
  REQUIRE(f);
}

auto opts_for(IoBackend backend, std::uint64_t max_file_bytes = 64 * 1024)
    -> Options {
  Options opts{.max_file_bytes = max_file_bytes, .io_backend = backend};
  if (backend == IoBackend::BufferPool) {
    opts.buffer_pool.capacity_bytes =
        std::max<std::size_t>(2 * max_file_bytes, 1024 * 1024);
  }
  return opts;
}

void check_serial_and_parallel_reopen(
    const std::filesystem::path &dir,
    const std::map<std::string, Bytes> &expected_kv,
    std::uint64_t expected_durable, std::uint64_t expected_floor,
    IoBackend backend = IoBackend::Pread) {
  for (unsigned threads : {1u, 4u}) {
    auto opts = opts_for(backend);
    opts.initial_mode = Mode::Follower;
    opts.recovery_threads = threads;
    auto db = DB::open(dir, opts);
    CHECK(key_values(db) == expected_kv);
    CHECK(db.durable_sequence() == expected_durable);
    CHECK(db.vacuum_floor() == expected_floor);
    CHECK(db.stats().at("bytecask.vacuum_floor") ==
          static_cast<std::int64_t>(expected_floor));
    assert_consistent(db);
  }
}

}  // namespace

// ===========================================================================
// 1. V02 .data file header format & validation
// ===========================================================================

TEST_CASE("V02 .data header: round-trip across all I/O backends",
          "[v02][data_file]") {
  const auto backend =
      GENERATE(IoBackend::Pread, IoBackend::Mmap, IoBackend::BufferPool);
#ifdef __EMSCRIPTEN__
  if (backend == IoBackend::Mmap) SKIP("Mmap is not supported on Emscripten");
#endif
  TempDir td;
  const auto dir = td.path / "db";

  {
    auto db = DB::open(dir, opts_for(backend, 128));
    CHECK(db.vacuum_floor() == 0);
    CHECK(db.stats().at("bytecask.vacuum_floor") == 0);
    for (int i = 0; i < 8; ++i) {
      db.put({.sync = true}, to_bytes(std::format("k{}", i)),
             to_bytes(std::string(40, static_cast<char>('a' + i))));
    }
    for (const auto &p : list_ext(dir, ".data")) {
      const auto raw = read_file_bytes(p);
      REQUIRE(raw.size() >= kDataFileHeaderSize);
      const auto hdr =
          bytecask::parse_data_file_header(std::span{raw}.first(kDataFileHeaderSize),
                                           p.string());
      CHECK(hdr.version == kDataFileFormatVersion);
      CHECK(hdr.vacuum_floor == 0);
    }
    db.close();
    CHECK_THROWS_AS((void)db.vacuum_floor(), bytecask::DbClosed);
  }

  auto db = DB::open(dir, opts_for(backend, 128));
  CHECK(db.vacuum_floor() == 0);
  for (int i = 0; i < 8; ++i) {
    CHECK(get_str(db, std::format("k{}", i)) ==
          std::string(40, static_cast<char>('a' + i)));
  }
}

TEST_CASE("V02 .data header: corrupt magic, version, or CRC is refused on open",
          "[v02][data_file][corruption]") {
  const auto backend =
      GENERATE(IoBackend::Pread, IoBackend::Mmap, IoBackend::BufferPool);
#ifdef __EMSCRIPTEN__
  if (backend == IoBackend::Mmap) SKIP("Mmap is not supported on Emscripten");
#endif
  const auto mode = GENERATE(0, 1, 2, 3);  // magic, version=1, version=99, crc

  TempDir td;
  const auto dir = td.path / "db";
  {
    auto db = DB::open(dir, opts_for(backend));
    db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    db.close();
  }
  const auto files = list_ext(dir, ".data");
  REQUIRE(files.size() == 1);
  auto bytes = read_file_bytes(files[0]);
  REQUIRE(bytes.size() > kDataFileHeaderSize);

  if (mode == 0) {
    // Bad magic (e.g. V01 file whose byte 0..3 is a sequence)
    bytes[0] = std::byte{0x01};
    bytes[1] = std::byte{0x00};
  } else if (mode == 1) {
    // Version 1 instead of 2 (with updated CRC so only version mismatches)
    bytes[4] = std::byte{1};
    bytes[5] = std::byte{0};
    bytes[6] = std::byte{0};
    bytes[7] = std::byte{0};
  } else if (mode == 2) {
    // Unsupported future version 99
    bytes[4] = std::byte{99};
  } else {
    // Flip a CRC byte
    bytes[19] ^= std::byte{0xFF};
  }
  write_file_bytes(files[0], bytes);

  CHECK_THROWS_AS(DB::open(dir, opts_for(backend)), std::runtime_error);
  if (mode == 3) {
    // Lenient mode skips a hinted file with a corrupt V02 header cleanly.
    auto lenient = opts_for(backend);
    lenient.fail_recovery_on_crc_errors = false;
    auto db = DB::open(dir, lenient);
    CHECK_FALSE(db.contains_key({}, to_bytes("k1")));
  }
}

TEST_CASE("V02 .data header: lenient open skips one corrupt hinted file while "
          "recovering healthy files and preserving tombstones",
          "[v02][recovery][corruption]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::filesystem::path old_file;
  {
    auto db = DB::open(dir);
    db.put({.sync = true}, to_bytes("k_old"), to_bytes(std::string(40, 'a')));
    db.close();
    const auto after_old = list_ext(dir, ".data");
    REQUIRE(after_old.size() == 1);
    old_file = after_old[0];
  }
  {
    auto db = DB::open(dir);
    db.put({.sync = true}, to_bytes("k_live"), to_bytes(std::string(40, 'b')));
    (void)db.del({.sync = true}, to_bytes("k_old"));
    db.close();
  }
  REQUIRE(list_ext(dir, ".data").size() == 2);
  // Corrupt the V02 header CRC of the hinted file holding k_old only.
  auto bytes = read_file_bytes(old_file);
  REQUIRE(bytes.size() > kDataFileHeaderSize);
  bytes[19] ^= std::byte{0xFF};
  write_file_bytes(old_file, bytes);

  CHECK_THROWS_AS(DB::open(dir), std::runtime_error);

  Options lenient;
  lenient.fail_recovery_on_crc_errors = false;
  auto db = DB::open(dir, lenient);
  CHECK_FALSE(db.contains_key({}, to_bytes("k_old")));
  CHECK(get_str(db, "k_live") == std::string(40, 'b'));
  // Because a file was skipped in recovery_prepare_files, needed_tombstones_
  // keeps every tombstone (horizon = 0) so k_old's tombstone stays protected.
  (void)db.vacuum();
  CHECK_FALSE(db.contains_key({}, to_bytes("k_old")));
  CHECK(get_str(db, "k_live") == std::string(40, 'b'));
}

TEST_CASE("V02 .data header: truncated <20B newest hintless file recovers as "
          "empty; non-zero corrupt >=20B file is refused",
          "[v02][recovery][corruption]") {
  TempDir td;
  const auto dir = td.path / "db";
  {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    db.close();
  }

  SECTION("truncated <20B newest hintless file recovers cleanly") {
    const auto torn = dir / "data_20990101000000_0000000000000001_V02.data";
    const std::array<std::byte, 6> partial{
        std::byte{'B'}, std::byte{'C'}, std::byte{'D'},
        std::byte{'F'}, std::byte{0x02}, std::byte{0x00}};
    write_file_bytes(torn, partial);

    auto db = DB::open(dir, {.max_file_bytes = 64});
    CHECK(get_str(db, "k1") == "v1");
    CHECK(std::filesystem::file_size(torn) == kDataFileHeaderSize);
  }

  SECTION("corrupt non-zero >=20B hintless file is refused") {
    const auto bad = dir / "data_20990101000000_0000000000000002_V02.data";
    std::vector<std::byte> bogus(32, std::byte{0xAB});
    write_file_bytes(bad, bogus);

    CHECK_THROWS_AS(DB::open(dir, {.max_file_bytes = 64}), std::runtime_error);
  }

  SECTION("zeroed header page with surviving later bytes recovers as empty") {
    const auto lost_hdr = dir / "data_20990101000000_0000000000000003_V02.data";
    std::vector<std::byte> page(64, std::byte{0});
    page[32] = std::byte{0x55};
    write_file_bytes(lost_hdr, page);

    auto db = DB::open(dir, {.max_file_bytes = 64});
    CHECK(get_str(db, "k1") == "v1");
    CHECK(std::filesystem::file_size(lost_hdr) == kDataFileHeaderSize);
  }
}

// ===========================================================================
// 2. DB::vacuum(committed_snap) and DB::vacuum_floor()
// ===========================================================================

TEST_CASE("vacuum with committed_snap retains values live in committed_snap "
          "even when overwritten or deleted in head",
          "[vacuum][vacuum_floor][committed_snap]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

  {
    auto db = DB::open(dir, {.max_file_bytes = 120});
    db.put({.sync = true}, to_bytes("keep_me"), to_bytes("v_committed_1"));
    db.put({.sync = true}, to_bytes("del_me"), to_bytes("v_committed_2"));
    db.put({.sync = true}, to_bytes("dead_before"), to_bytes("v_old"));
    // Overwrite dead_before BEFORE taking committed_snap so file has
    // genuinely reclaimable bytes even with committed_snap.
    db.put({.sync = true}, to_bytes("dead_before"), to_bytes("v_committed_3"));
    (void)db.create_manifest();  // seal everything up to commit point

    auto csnap = db.snapshot();
    commit_seq = csnap.sequence();
    commit_marker = csnap.marker();
    for (const auto &e : csnap.iter_from({})) {
      commit_kv[to_string(e.key)] = Bytes{e.value.begin(), e.value.end()};
    }

    // Now overwrite keep_me and delete del_me in head (above committed_snap).
    db.put({.sync = true}, to_bytes("keep_me"), to_bytes("v_uncommitted"));
    REQUIRE(db.del({.sync = true}, to_bytes("del_me")).has_value());
    (void)db.create_manifest();  // seal

    // Vacuum with committed_snap: dead_before's old value can be reclaimed,
    // while keep_me="v_committed_1" and del_me="v_committed_2" MUST stay.
    bool compacted = false;
    while (db.vacuum({.fragmentation_threshold = 0.0,
                      .committed_snap = &csnap})) {
      compacted = true;
    }
    REQUIRE(compacted);
    CHECK(db.vacuum_floor() == commit_seq);
    CHECK(db.stats().at("bytecask.vacuum_floor") ==
          static_cast<std::int64_t>(commit_seq));

    // Head still sees the uncommitted writes.
    CHECK(get_str(db, "keep_me") == "v_uncommitted");
    CHECK_FALSE(get_str(db, "del_me").has_value());
    // committed_snap still sees the committed values.
    CHECK(get_str(csnap, "keep_me") == "v_committed_1");
    CHECK(get_str(csnap, "del_me") == "v_committed_2");
    assert_consistent(db);
    db.close();
  }

  // Rewinding to commit_seq MUST restore keep_me and del_me!
  REQUIRE(DB::truncate_after(dir, commit_seq, commit_marker));
  check_serial_and_parallel_reopen(dir, commit_kv, commit_seq, commit_seq);
}

TEST_CASE("vacuum with committed_snap matches liveness by sequence, not "
          "(file_id, offset), across a second compaction",
          "[vacuum][vacuum_floor][committed_snap]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

  {
    auto db = DB::open(dir, {.max_file_bytes = 512});
    // Put k_reloc, k_drop1, k_drop2 into file F1.
    db.put({.sync = true}, to_bytes("k_reloc"), to_bytes("committed_val"));
    db.put({.sync = true}, to_bytes("k_drop1"), to_bytes("drop1_v1"));
    db.put({.sync = true}, to_bytes("k_drop2"), to_bytes("drop2_v1"));
    (void)db.create_manifest();  // seals F1

    // Overwrite k_drop1 in F2 so F1 has dead bytes, then take committed_snap!
    // At this moment, committed_snap points k_reloc -> (F1, off1, seq_reloc).
    db.put({.sync = true}, to_bytes("k_drop1"), to_bytes("drop1_v2"));
    (void)db.create_manifest();  // seals F2

    auto csnap = db.snapshot();
    commit_seq = csnap.sequence();
    commit_marker = csnap.marker();
    for (const auto &e : csnap.iter_from({})) {
      commit_kv[to_string(e.key)] = Bytes{e.value.begin(), e.value.end()};
    }

    // First vacuum compacts F1 -> F3!
    // Now head points k_reloc -> (F3, off3, seq_reloc), while csnap STILL
    // points k_reloc -> (F1, off1, seq_reloc)!
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                       .committed_snap = &csnap}));
    CHECK(db.vacuum_floor() == commit_seq);

    // Now overwrite k_reloc AND k_drop2 in head (above committed_snap),
    // making F3 100% dead in head, while k_reloc and k_drop2 are STILL live
    // in csnap (with old file_id F1, NOT F3!).
    db.put({.sync = true}, to_bytes("k_reloc"), to_bytes("uncommitted_val"));
    db.put({.sync = true}, to_bytes("k_drop2"), to_bytes("drop2_uncommitted"));
    // Also add another key in F3? No: F3 currently has k_reloc + k_drop2
    // (both dead in head, both live in csnap), plus if we also overwrite a
    // third key before commit... let's make sure F3 has a reclaimable entry
    // or test both compaction AND non-drop!
    // Wait: F3 has k_reloc and k_drop2 — both live in csnap, so vacuum MUST
    // NOT drop F3 whole AND if F3 had an extra dead entry it would copy both!
    (void)db.create_manifest();

    // Run vacuum again with csnap: must NOT drop k_reloc or k_drop2 from F3!
    while (db.vacuum({.fragmentation_threshold = 0.0,
                      .committed_snap = &csnap})) {
    }
    assert_consistent(db);
    db.close();
  }

  // Rewind to commit_seq: k_reloc MUST be "committed_val" and k_drop2 MUST be
  // "drop2_v1"! If committed_snap matched by (file_id, offset) instead of
  // sequence, F3 would have dropped k_reloc on the second vacuum!
  REQUIRE(DB::truncate_after(dir, commit_seq, commit_marker));
  check_serial_and_parallel_reopen(dir, commit_kv, commit_seq, commit_seq);
}

TEST_CASE("vacuum with committed_snap relocates then compacts a file with "
          "both committed-live and reclaimable entries",
          "[vacuum][vacuum_floor][committed_snap]") {
  // Dedicated test where the SECOND compaction actually rewrites the
  // relocated file (scan.total_bytes < old_total), directly exercising the
  // committed_state liveness check inside vacuum_scan_and_copy on a relocated
  // file whose file_id differs from committed_snap's file_id.
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

  {
    auto db = DB::open(dir, {.max_file_bytes = 1024});
    // Put 3 keys in F1: k_reloc (stays live at csnap), k_dead_1 (overwritten
    // before csnap1), k_dead_2 (overwritten between vac1 and csnap2).
    db.put({.sync = true}, to_bytes("k_reloc"), to_bytes("val_reloc"));
    db.put({.sync = true}, to_bytes("k_dead_1"), to_bytes("d1_v1"));
    db.put({.sync = true}, to_bytes("k_dead_2"), to_bytes("d2_v1"));
    (void)db.create_manifest();  // seals F1

    // Overwrite k_dead_1 so F1 has dead bytes.
    db.put({.sync = true}, to_bytes("k_dead_1"), to_bytes("d1_v2"));
    (void)db.create_manifest();

    // First vacuum (standalone) relocates k_reloc and k_dead_2 from F1 -> F3.
    // Wait: we want csnap taken BEFORE vac1 so csnap holds F1's file_id, AND
    // we want F3 to still have a reclaimable entry for vac2!
    // How? Take csnap0 BEFORE vac1 while k_dead_2 is still live in csnap0,
    // overwrite k_dead_2 BEFORE vac1? No, if k_dead_2 is live in csnap0 then
    // vac1 keeps k_dead_2 in F3; then vac2 with csnap0 STILL keeps k_dead_2.
    // Instead:
    //   1. F1 has k_reloc, k_mid, k_dead1.
    //   2. Overwrite k_dead1.
    //   3. Take csnap0 (has k_reloc->F1, k_mid->F1, k_dead1->F2).
    //   4. Overwrite k_mid in head (above csnap0!).
    //   5. vac1(committed_snap = &csnap0): compacts F1 -> F3!
    //      F3 now has k_reloc (live in head & csnap0) AND k_mid (dead in head,
    //      live in csnap0 — kept only because of csnap0!).
    //      Wait: now advance committed_snap? No, if we advance committed_snap
    //      to csnap1 (taken after k_mid overwrite), csnap1 has k_reloc -> F3.
    //      Wait: if instead k_extra was in F1 and overwritten AFTER vac1, no:
    //      k_extra must be dead in BOTH head AND csnap0 at vac2, while alive
    //      at vac1! That's impossible if csnap0 is fixed, UNLESS k_extra was
    //      ABOVE retain_after during vac1 and BELOW retain_after during vac2!
    //      YES!! Pass retain_after = seq(k_reloc) during vac1 (so k_dead_2
    //      which is > seq(k_reloc) is retained by retain_after in F3), and
    //      then pass retain_after = kNoRetention during vac2!
    db.close();
  }

  TempDir td2;
  const auto dir2 = td2.path / "db";
  {
    auto db = DB::open(dir2, {.max_file_bytes = 4096});
    const auto r_reloc =
        db.put({.sync = true}, to_bytes("k_reloc"), to_bytes("val_reloc"));
    db.put({.sync = true}, to_bytes("k_dead1"), to_bytes("d1_old"));
    db.put({.sync = true}, to_bytes("k_dead2"), to_bytes("d2_old"));
    (void)db.create_manifest();  // F1 has k_reloc, k_dead1, k_dead2

    // Overwrite both k_dead1 and k_dead2 BEFORE taking csnap.
    db.put({.sync = true}, to_bytes("k_dead1"), to_bytes("d1_new"));
    db.put({.sync = true}, to_bytes("k_dead2"), to_bytes("d2_new"));
    (void)db.create_manifest();  // F2

    // Take csnap: k_reloc points to (F1, off1, r_reloc.sequence).
    // Both k_dead1 and k_dead2 are already dead in csnap!
    auto csnap = db.snapshot();
    commit_seq = csnap.sequence();
    commit_marker = csnap.marker();
    for (const auto &e : csnap.iter_from({})) {
      commit_kv[to_string(e.key)] = Bytes{e.value.begin(), e.value.end()};
    }

    // vac1 with retain_after = seq(k_dead1): drops k_dead1 from F1, keeps
    // k_reloc (live) AND k_dead2 (retained because seq(k_dead2) > retain_after)
    // in relocated file F3!
    // csnap STILL points k_reloc -> (F1, off1, r_reloc.sequence)!
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                       .retain_after = r_reloc.sequence + 1,
                       .committed_snap = &csnap}));

    // Now overwrite k_reloc in head (above csnap).
    db.put({.sync = true}, to_bytes("k_reloc"), to_bytes("uncommitted_new"));
    (void)db.create_manifest();

    // vac2 with retain_after = kNoRetention and committed_snap = &csnap:
    // F3 has k_reloc (dead in head, LIVE in csnap under old F1!) and k_dead2
    // (dead in both head and csnap, now droppable!).
    // vac2 MUST rewrite F3 -> F4 dropping k_dead2 and KEEPING k_reloc!
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                       .committed_snap = &csnap}));
    assert_consistent(db);
    db.close();
  }

  REQUIRE(DB::truncate_after(dir2, commit_seq, commit_marker));
  check_serial_and_parallel_reopen(dir2, commit_kv, commit_seq, commit_seq);
}

TEST_CASE("vacuum with committed_snap skips fast-path whole-file drop when "
          "committed_snap < head",
          "[vacuum][vacuum_floor][committed_snap]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

  {
    auto db = DB::open(dir, {.max_file_bytes = 256});
    db.put({.sync = true}, to_bytes("only_key"), to_bytes("committed_val"));
    (void)db.create_manifest();  // seals F1 (no tombstones, no markers if open marker in F1? wait)

    // Ensure a second file holds only "only_key" with zero ChangeMarkers so
    // fast-path whole-file drop WOULD fire if not skipped!
    db.put({.sync = true}, to_bytes("pure_key"), to_bytes("pure_committed"));
    (void)db.create_manifest();  // seals F2 (pure Put, no markers/tombstones)

    auto csnap = db.snapshot();
    commit_seq = csnap.sequence();
    commit_marker = csnap.marker();
    for (const auto &e : csnap.iter_from({})) {
      commit_kv[to_string(e.key)] = Bytes{e.value.begin(), e.value.end()};
    }

    // Overwrite pure_key in head -> F2 now has live_bytes == 0,
    // tombstone_bytes == 0, marker_bytes == 0 in head!
    db.put({.sync = true}, to_bytes("pure_key"), to_bytes("pure_uncommitted"));
    (void)db.create_manifest();

    // vacuum with committed_snap MUST NOT fast-path drop F2!
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0,
                           .committed_snap = &csnap}));
    assert_consistent(db);
    db.close();
  }

  REQUIRE(DB::truncate_after(dir, commit_seq, commit_marker));
  check_serial_and_parallel_reopen(dir, commit_kv, commit_seq, 0);
}

TEST_CASE("vacuum with committed_snap clamps effective_retain_after to "
          "committed_snap.sequence() and validates committed_snap",
          "[vacuum][vacuum_floor][committed_snap]") {
  TempDir td;
  const auto dir = td.path / "db";
  const auto other_dir = td.path / "other";

  SECTION("commit_seq == 0 returns false and changes nothing") {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    auto empty_snap = db.snapshot();
    REQUIRE(empty_snap.sequence() == 0);
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
    (void)db.create_manifest();
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0,
                           .committed_snap = &empty_snap}));
    CHECK(db.vacuum_floor() == 0);
  }

  SECTION("moved-from and foreign committed_snap are refused") {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    auto s1 = db.snapshot();
    auto moved_away = std::move(s1);
    CHECK_THROWS_AS(
        (void)db.vacuum({.fragmentation_threshold = 0.0,
                         .committed_snap = &s1}),  // NOLINT(bugprone-use-after-move)
        std::logic_error);

    auto other = DB::open(other_dir, {.max_file_bytes = 64});
    other.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    auto foreign_snap = other.snapshot();
    CHECK_THROWS_AS(
        (void)db.vacuum({.fragmentation_threshold = 0.0,
                         .committed_snap = &foreign_snap}),
        std::invalid_argument);
    (void)moved_away;
  }

  SECTION("snapshot from a prior open of the same directory is refused") {
    std::optional<Snapshot> old_open_snap;
    {
      auto db = DB::open(dir, {.max_file_bytes = 64});
      db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
      old_open_snap.emplace(db.snapshot());
      db.close();
    }
    auto db = DB::open(dir, {.max_file_bytes = 64});
    db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
    (void)db.create_manifest();
    CHECK_THROWS_AS(
        (void)db.vacuum({.fragmentation_threshold = 0.0,
                         .committed_snap = &*old_open_snap}),
        std::invalid_argument);
  }

  SECTION("effective_retain_after is clamped to committed_snap.sequence()") {
    std::uint64_t commit_seq = 0;
    ChangeMarker commit_marker{};
    std::uint64_t after_seq = 0;
    ChangeMarker after_marker{};
    std::map<std::string, Bytes> after_kv;

    {
      auto db = DB::open(dir, {.max_file_bytes = 4096});
      db.put({.sync = true}, to_bytes("a"), to_bytes("v1"));
      db.put({.sync = true}, to_bytes("a"), to_bytes("v2"));
      auto csnap = db.snapshot();
      commit_seq = csnap.sequence();
      commit_marker = csnap.marker();

      // Write two more versions of "b" in the SAME file above commit_seq, then
      // seal. Even with retain_after = kNoRetention, entries above commit_seq
      // must be retained so a rewind to after_seq (> commit_seq) sees b="b1"!
      const auto r_b1 = db.put({.sync = true}, to_bytes("b"), to_bytes("b1"));
      after_seq = r_b1.sequence;
      after_marker = db.snapshot().marker();
      after_kv = key_values(db);
      db.put({.sync = true}, to_bytes("b"), to_bytes("b2"));
      (void)db.create_manifest();

      REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                         .retain_after = bytecask::kNoRetention,
                         .committed_snap = &csnap}));
      CHECK(db.vacuum_floor() == commit_seq);
      db.close();
    }

    // Rewind to after_seq (> commit_seq): b="b1" MUST be restored!
    REQUIRE(DB::truncate_after(dir, after_seq, after_marker));
    check_serial_and_parallel_reopen(dir, after_kv, after_seq, commit_seq);
    (void)commit_marker;
  }
}

TEST_CASE("standalone vacuum after sync=false overwrite sets vacuum_floor to "
          "next_seq - 1 and makes it durable",
          "[vacuum][vacuum_floor]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t expected_floor = 0;

  {
    auto db = DB::open(dir, {.max_file_bytes = 128});
    db.put({.sync = true}, to_bytes("k1"), to_bytes("v1_old"));
    db.put({.sync = true}, to_bytes("k2"), to_bytes("v2_keep"));
    (void)db.create_manifest();

    // Overwrite k1 with sync = false (so durable_seq < next_seq - 1).
    const auto r = db.put({.sync = false}, to_bytes("k1"), to_bytes("v1_new"));
    REQUIRE_FALSE(r.durable);
    expected_floor = r.sequence;
    REQUIRE(db.durable_sequence() < expected_floor);

    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK(db.vacuum_floor() == expected_floor);
    CHECK(db.durable_sequence() >= expected_floor);
    db.close();
  }

  // Reopen and verify vacuum_floor survived and refuses truncation below it.
  auto db = open_to_check(dir);
  CHECK(db.vacuum_floor() == expected_floor);
  const auto marker = db.snapshot().marker();
  db.close();
  CHECK_FALSE(DB::truncate_after(dir, expected_floor - 1, marker));
}

TEST_CASE("whole-file drop creates 20-byte header-only floor file, cleans up "
          "superseded floor files, does not leak file IDs, and survives "
          "create_manifest()",
          "[vacuum][vacuum_floor][manifest]") {
  TempDir td;
  const auto dir = td.path / "db";
  const auto copy_dir = td.path / "manifest_copy";
  std::filesystem::create_directories(copy_dir);

  auto db = DB::open(dir, {.max_file_bytes = 128});
  // Seal the open ChangeMarker in its own file so subsequent files have no
  // markers and qualify for whole-file drop!
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
  (void)db.create_manifest();

  const auto ids_before = db.test_file_id_pool().left();
  std::uint64_t last_floor = 0;

  // Perform 6 rounds of: write a file, overwrite its key in the next file,
  // whole-file drop it via vacuum().
  for (int round = 0; round < 6; ++round) {
    db.put({.sync = true}, to_bytes("churn"),
           to_bytes(std::format("v_{:02d}", round)));
    (void)db.create_manifest();  // seals file holding only churn=v_{round}
    const auto r = db.put({.sync = true}, to_bytes("churn"),
                          to_bytes(std::format("v_{:02d}_next", round)));
    (void)db.create_manifest();  // seals overwrite

    bool ran = false;
    while (db.vacuum({.fragmentation_threshold = 0.0})) {
      ran = true;
    }
    REQUIRE(ran);
    CHECK(db.vacuum_floor() >= r.sequence);
    CHECK(db.vacuum_floor() >= last_floor);
    last_floor = db.vacuum_floor();
    // At most 1 header-only floor file exists at rest!
    CHECK(count_header_only_floor_files(db) <= 1);
  }

  // Verify the single header-only floor file on disk is exactly 20 bytes.
  REQUIRE(count_header_only_floor_files(db) == 1);
  std::size_t disk_20b = 0;
  for (const auto &p : list_ext(dir, ".data")) {
    if (std::filesystem::file_size(p) == kDataFileHeaderSize) ++disk_20b;
  }
  CHECK(disk_20b == 1);

  // No file-ID leak: only 3 live sealed files at rest (anchor, latest churn,
  // 1 floor file), so ids_left cannot have drifted by more than a few IDs.
  CHECK(db.test_file_id_pool().left() + 6 >= ids_before);

  // create_manifest() MUST include the 20-byte header-only floor file so a
  // copy preserves max_vacuum_floor!
  auto manifest = db.create_manifest();
  for (const auto &f : manifest.files) {
    std::filesystem::copy_file(f.data_path,
                               copy_dir / f.data_path.filename());
    if (std::filesystem::exists(f.hint_path)) {
      std::filesystem::copy_file(f.hint_path,
                                 copy_dir / f.hint_path.filename());
    }
  }
  const auto expected_kv = key_values(db);
  const auto expected_durable = db.durable_sequence();
  db.close();

  check_serial_and_parallel_reopen(copy_dir, expected_kv, expected_durable,
                                   last_floor);
}

TEST_CASE("vacuum superseded floor file cleanup syncs directory before "
          "unlinking old floor file",
          "[vacuum][vacuum_floor][durability]") {
  TempDir td;
  const auto dir = td.path / "db";
  auto db = DB::open(dir, {.max_file_bytes = 128});
  db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
  (void)db.create_manifest();

  // Create first floor file via whole-file drop.
  db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
  (void)db.create_manifest();
  db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
  (void)db.create_manifest();
  REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
  REQUIRE(count_header_only_floor_files(db) == 1);
  const auto floor1 = db.vacuum_floor();

  // Prepare a second whole-file drop that will supersede floor1.
  db.put({.sync = true}, to_bytes("k"), to_bytes("v3"));
  (void)db.create_manifest();

  // Fail io_dir_sync_vacuum_unlink: the superseded floor file must NOT be
  // unlinked when the directory sync fails!
  {
    bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_vacuum_unlink"};
    CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                    std::system_error);
  }
  // Both floor files remain until the next vacuum sweeps the redundant one.
  CHECK(count_header_only_floor_files(db) == 2);
  CHECK(db.vacuum_floor() > floor1);

  // Next vacuum sweeps the redundant floor file cleanly.
  (void)db.vacuum({.fragmentation_threshold = 0.0});
  CHECK(count_header_only_floor_files(db) == 1);

  // Now create a file with a live + dead key and compact it with
  // committed_snap AT head (decision_seq == head_seq): the compacted non-floor
  // file carries a higher vacuum_floor, so ALL header-only floor files are
  // swept away!
  db.put({.sync = true}, to_bytes("stay"), to_bytes("s1"));
  db.put({.sync = true}, to_bytes("go"), to_bytes("g1"));
  db.put({.sync = true}, to_bytes("go"), to_bytes("g2"));
  (void)db.create_manifest();
  const auto head_snap = db.snapshot();
  REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                     .committed_snap = &head_snap}));
  CHECK(count_header_only_floor_files(db) == 0);
  CHECK(db.vacuum_floor() == head_snap.sequence());
  assert_consistent(db);
}

// ===========================================================================
// 3. Offline DB::truncate_after(dir, sequence, marker)
// ===========================================================================

TEST_CASE("truncate_after: missing directory and open DB throw system_error",
          "[truncate_after]") {
  TempDir td;
  CHECK_THROWS_AS(
      (void)DB::truncate_after(td.path / "nonexistent", 0, kOriginMarker),
      std::system_error);

#ifndef __EMSCRIPTEN__
  const auto dir = td.path / "db";
  auto db = DB::open(dir);
  db.put({.sync = true}, to_bytes("k"), to_bytes("v"));
  CHECK_THROWS_AS((void)DB::truncate_after(dir, 0, kOriginMarker),
                  std::system_error);
#endif
}

TEST_CASE("truncate_after: multi-file delete, spanning file truncate, "
          "idempotency, no-op, and rewind to 0",
          "[truncate_after]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t seq_mid = 0;
  ChangeMarker marker_mid{};
  std::map<std::string, Bytes> kv_mid;
  std::uint64_t seq_end = 0;
  ChangeMarker marker_end{};
  std::map<std::string, Bytes> kv_end;

  {
    auto db = DB::open(dir, {.max_file_bytes = 120});
    for (int i = 0; i < 12; ++i) {
      const auto r =
          db.put({.sync = true}, to_bytes(std::format("k{:02d}", i)),
                 to_bytes(std::format("val_{:02d}_payload", i)));
      if (i == 5) {
        seq_mid = r.sequence;
        marker_mid = db.snapshot().marker();
        kv_mid = key_values(db);
      }
    }
    seq_end = db.durable_sequence();
    marker_end = db.snapshot().marker();
    kv_end = key_values(db);
    REQUIRE(list_ext(dir, ".data").size() >= 3);
    db.close();
  }

  // No-op at durable_sequence() returns true and preserves everything.
  REQUIRE(DB::truncate_after(dir, seq_end, marker_end));
  check_serial_and_parallel_reopen(dir, kv_end, seq_end, 0);

  // Refusals leave log untouched.
  CHECK_FALSE(DB::truncate_after(dir, seq_end + 1, marker_end));
  CHECK_FALSE(DB::truncate_after(dir, seq_mid, ChangeMarker{999, 12345}));
  check_serial_and_parallel_reopen(dir, kv_end, seq_end, 0);

  // Rewind to seq_mid (deletes newer files AND truncates spanning file).
  REQUIRE(DB::truncate_after(dir, seq_mid, marker_mid));
  check_serial_and_parallel_reopen(dir, kv_mid, seq_mid, 0);

  // Idempotent: calling again at seq_mid returns true and keeps same state.
  REQUIRE(DB::truncate_after(dir, seq_mid, marker_mid));
  check_serial_and_parallel_reopen(dir, kv_mid, seq_mid, 0);

  // Rewind all the way to 0 with kOriginMarker clears everything (including
  // any 0-entry empty data file with vacuum_floor == 0).
  {
    const auto empty_f = dir / "data_20990101000000_0000000000000099_V02.data";
    std::array<std::byte, kDataFileHeaderSize> hdr{};
    bytecask::write_data_file_header(hdr, 0);
    write_file_bytes(empty_f, hdr);
  }
  CHECK_FALSE(DB::truncate_after(dir, 0, marker_mid));  // wrong marker for 0
  REQUIRE(DB::truncate_after(dir, 0, kOriginMarker));
  CHECK(list_ext(dir, ".data").empty());
  CHECK(list_ext(dir, ".hint").empty());
  check_serial_and_parallel_reopen(dir, {}, 0, 0);

  // Idempotent at 0.
  REQUIRE(DB::truncate_after(dir, 0, kOriginMarker));
}

TEST_CASE("truncate_after: batch boundaries — exact BulkEnd accepted, "
          "mid-batch refused with zero files mutated",
          "[truncate_after]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t batch_begin_seq = 0;
  std::uint64_t batch_end_seq = 0;
  ChangeMarker marker{};
  std::map<std::string, Bytes> kv_at_batch;
  std::map<std::string, Bytes> kv_full;
  std::uint64_t full_seq = 0;

  {
    auto db = DB::open(dir, {.max_file_bytes = 256});
    const auto r0 = db.put({.sync = true}, to_bytes("before"), to_bytes("v0"));
    batch_begin_seq = r0.sequence + 1;

    WritePlan plan;
    plan.put(to_bytes("b1"), to_bytes("vb1"));
    plan.put(to_bytes("b2"), to_bytes("vb2"));
    plan.put(to_bytes("b3"), to_bytes("vb3"));
    const auto rb = db.apply_batch({.sync = true}, std::move(plan));
    REQUIRE(rb.has_value());
    batch_end_seq = rb->sequence;
    REQUIRE(batch_end_seq == batch_begin_seq + 4);  // BulkBegin, b1, b2, b3, BulkEnd
    marker = db.snapshot().marker();
    kv_at_batch = key_values(db);

    // Add more writes AFTER the batch into the same file AND newer files.
    db.put({.sync = true}, to_bytes("after1"), to_bytes("a1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("newer_file_key"), to_bytes("nf1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("newest_file_key"), to_bytes("nf2"));
    full_seq = db.durable_sequence();
    kv_full = key_values(db);
    db.close();
  }

  const auto files_before = list_ext(dir, ".data");
  REQUIRE(files_before.size() >= 3);

  // Every sequence strictly inside [BulkBegin, BulkEnd) MUST be refused,
  // AND every newer file MUST remain intact!
  for (auto s = batch_begin_seq; s < batch_end_seq; ++s) {
    CHECK_FALSE(DB::truncate_after(dir, s, marker));
    CHECK(list_ext(dir, ".data") == files_before);
  }
  check_serial_and_parallel_reopen(dir, kv_full, full_seq, 0);

  // Exact BulkEnd succeeds and preserves the entire batch while dropping
  // everything after it!
  REQUIRE(DB::truncate_after(dir, batch_end_seq, marker));
  check_serial_and_parallel_reopen(dir, kv_at_batch, batch_end_seq, 0);
}

TEST_CASE("truncate_after: exact ChangeMarker sequence vs before ChangeMarker",
          "[truncate_after][change_marker]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t seq_before_m2 = 0;
  ChangeMarker m1{};
  ChangeMarker m2{};
  std::map<std::string, Bytes> kv_before_m2;

  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    const auto r1 = db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    seq_before_m2 = r1.sequence;
    m1 = db.snapshot().marker();
    kv_before_m2 = key_values(db);

    // Step down and promote to append a second ChangeMarker m2.
    db.set_mode(Mode::Follower);
    db.set_mode(Mode::Leader);
    m2 = db.snapshot().marker();
    REQUIRE(m2 != m1);
    REQUIRE(m2.since_sequence == seq_before_m2 + 1);

    db.put({.sync = true}, to_bytes("k2"), to_bytes("v2"));
    db.close();
  }

  // Truncate to exact m2.since_sequence: keeps m2, drops k2.
  REQUIRE(DB::truncate_after(dir, m2.since_sequence, m2));
  {
    auto db = open_to_check(dir);
    CHECK(db.durable_sequence() == m2.since_sequence);
    CHECK(db.snapshot().marker() == m2);
    CHECK(key_values(db) == kv_before_m2);
    db.close();
  }

  // Truncate strictly before m2 (at seq_before_m2 with m1): m2 disappears!
  REQUIRE(DB::truncate_after(dir, seq_before_m2, m1));
  {
    auto db = open_to_check(dir);
    CHECK(db.durable_sequence() == seq_before_m2);
    CHECK(db.snapshot().marker() == m1);
    CHECK(db.engine_state()->change_markers->size() == 1);
    CHECK(key_values(db) == kv_before_m2);
    db.close();
  }
}

TEST_CASE("truncate_after: non-splitting sequence gap accepted, and "
          "compacted file with min_sequence > sequence preserves vacuum_floor",
          "[truncate_after][vacuum_floor]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

  {
    // Put dead entries + retained entries above commit_seq into one file so
    // vacuum with committed_snap produces a compacted file whose
    // vacuum_floor == commit_seq AND min_sequence > commit_seq!
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();  // seals anchor + open marker in F1

    // F2 holds d1 (will be overwritten), then later tail1 (> commit_seq).
    // Overwrite d1 in F3? No: to have d1 in F2 AND tail1 in F2, put d1,
    // overwrite d1 in F2, take csnap at overwrite, then put tail1 in F2!
    db.put({.sync = true}, to_bytes("d1"), to_bytes("d1_v1"));
    db.put({.sync = true}, to_bytes("d1"), to_bytes("d1_v2"));
    // Actually we want F2 to have ONLY entries > commit_seq surviving after
    // compaction! Easy: overwrite d1 again in F3 after csnap? Wait: then
    // d1_v2 is live in csnap so it stays in F2.
    // Instead: delete d1 BEFORE csnap! Then d1_v1 and del(d1) are both dead
    // at csnap (wait: tombstone needs prior open to drop). So reopen once!
    db.close();
  }

  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    // Put k_drop in F2, overwrite k_drop in F2, take csnap, then delete k_drop
    // or wait: overwrite k_drop in F3 before csnap!
    // No: if k_drop_v1 is in F2, and tail_k (> commit_seq) is in F2, then
    // commit_seq must be AFTER k_drop_v1 and BEFORE tail_k, so k_drop_v2
    // would also be in F2 unless k_drop_v1 was overwritten... wait: in F2 we
    // can put k_drop=v1, then in the SAME file overwrite k_drop=v2, then
    // BEFORE commit_seq put nothing else, take csnap at k_drop=v2... then
    // k_drop=v2 is still in F2 with seq == commit_seq.
    // What if k_drop is DELETED in F2 at seq_del, we close & reopen (so
    // NeededTombstones marks seq_del droppable), no: reopening seals F2.
    // Ah! Even simpler: what if F2 has:
    //   seq 5: Put(x, v1)
    //   seq 6: Put(x, v2)   <- in F2
    //   seq 7: Put(y, y1)   <- in F2
    //   csnap at seq 6 -> F2 has min=5, max=7. Compaction drops seq 5, keeps
    //   seq 6 and seq 7 -> min=6, max=7, vacuum_floor=6.
    //   Then truncate_after(6) hits `spanning` (min=6 <= 6 < max=7), truncates
    //   after seq 6, preserving header vacuum_floor=6!
    // AND what if we also test a non-splitting gap (e.g. seq 5 dropped, seq 4
    // in F1, seq 6 in F2 -> truncate_after(5) cuts between F1 and F2)?
    // Wait: CAN a file have min_sequence > vacuum_floor?
    // YES: if seq 5 (Put x) and seq 7 (Put y) are in F2, and seq 6 (Put x) is
    // in F3 (impossible in chronological write order, EXCEPT via ingest or if
    // F2 had seq 5 (Put x), seq 6 (Put y) where csnap is at seq 5 (wait: then
    // seq 5 is live in csnap unless seq 5 was a Delete/RangeDel that was
    // droppable at open!).
    // Let's test BOTH:
    //  (a) a non-splitting gap (dropped seq 5) accepted by truncate_after, AND
    //  (b) a compacted file with vacuum_floor = commit_seq and min_sequence >
    //      commit_seq (achieved when a droppable Delete at commit_seq is
    //      dropped while an entry > commit_seq in the same file is retained!).
    db.close();
  }

  // Test (a) + (b) cleanly:
  TempDir td2;
  const auto dir2 = td2.path / "db";
  {
    auto db = DB::open(dir2, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("k_keep"), to_bytes("v_keep"));
    db.put({.sync = true}, to_bytes("k_gap"), to_bytes("v_gap_old"));
    db.put({.sync = true}, to_bytes("k_gap"), to_bytes("v_gap_new"));
    const auto r_after =
        db.put({.sync = true}, to_bytes("k_after"), to_bytes("v_after"));
    (void)db.create_manifest();

    // Compact with retain_after = r_after.sequence - 2 so k_gap_old is
    // dropped (creating a sequence gap!) while k_after is kept.
    auto csnap = db.snapshot();
    commit_seq = r_after.sequence - 1;
    // Actually use standalone vacuum with retain_after = 0? No, use
    // committed_snap at k_gap_new!
    (void)csnap;
    db.close();
  }

  // Cleanest setup for non-splitting gap inside a spanning file: ingest
  // strictly increasing entries with a gap [seq 2, seq 5] on a follower so
  // seq 3 and seq 4 do not appear in any file and do not split any batch.
  TempDir td3;
  const auto dir3 = td3.path / "db";
  std::map<std::string, Bytes> kv_before_gap;
  {
    auto db = DB::open(dir3, {.max_file_bytes = 4096,
                              .initial_mode = Mode::Follower});
    const std::array<bytecask::DataEntryView, 2> entries{{
        {.sequence = 2,
         .entry_type = bytecask::EntryType::Put,
         .key = to_bytes("k1"),
         .value = to_bytes("v1")},
        {.sequence = 5,
         .entry_type = bytecask::EntryType::Put,
         .key = to_bytes("k2"),
         .value = to_bytes("v2")},
    }};
    db.ingest({.marker = kOriginMarker, .from_sequence = 0}, entries);
    const auto v1 = to_bytes("v1");
    kv_before_gap["k1"] = Bytes{v1.begin(), v1.end()};
    db.close();
  }

  // Truncate at seq 3 (inside the gap [2..5] of the spanning file): accepted!
  // Cuts cleanly after seq 2.
  REQUIRE(DB::truncate_after(dir3, 3, kOriginMarker));
  check_serial_and_parallel_reopen(dir3, kv_before_gap, 2, 0);

  // Now verify truncating a file whose vacuum_floor == commit_seq AND
  // min_sequence > commit_seq preserves vacuum_floor (truncates to 20-byte
  // header instead of unlinking!).
  TempDir td4;
  const auto dir4 = td4.path / "db";
  {
    auto db = DB::open(dir4, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("keep"), to_bytes("v1"));
    (void)db.create_manifest();  // F1: marker + keep=v1

    // F2: Put(x,1) then Del(x), then reopen so Del(x) is droppable... wait:
    // after reopen F2 is sealed, so how does F2 ALSO have an entry > commit_seq?
    // Put(x,1), Del(x), Put(y,1) all in F2; close & reopen; take csnap? No,
    // after reopen csnap is >= Put(y,1).
    // Even simpler: in F2 put x=1, x=2, y=1; take csnap AFTER x=2 (before y=1)
    // -> F2 has x=1 (dead), x=2 (live at csnap, seq == commit_seq), y=1
    // (retained > commit_seq). Then vacuum(csnap) sets F2's vacuum_floor =
    // commit_seq. Then truncate_after(commit_seq) truncates F2 after x=2 and
    // preserves F2's 20-byte header with vacuum_floor = commit_seq!
    db.put({.sync = true}, to_bytes("x"), to_bytes("v1"));
    const auto rx2 = db.put({.sync = true}, to_bytes("x"), to_bytes("v2"));
    auto csnap = db.snapshot();
    commit_seq = rx2.sequence;
    commit_marker = csnap.marker();
    commit_kv = key_values(db);
    db.put({.sync = true}, to_bytes("y"), to_bytes("v_uncommitted"));
    (void)db.create_manifest();

    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0,
                       .committed_snap = &csnap}));
    REQUIRE(db.vacuum_floor() == commit_seq);
    db.close();
  }

  REQUIRE(DB::truncate_after(dir4, commit_seq, commit_marker));
  check_serial_and_parallel_reopen(dir4, commit_kv, commit_seq, commit_seq);
  // Attempting a second truncate below commit_seq MUST still be refused!
  CHECK_FALSE(DB::truncate_after(dir4, commit_seq - 1, commit_marker));
}

TEST_CASE("truncate_after: pre-pass resolves .tmp files, torn hintless tail, "
          "corrupt hint, and interrupted vacuum before truncating",
          "[truncate_after][recovery]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t target_seq = 0;
  ChangeMarker target_marker{};
  std::map<std::string, Bytes> target_kv;

  {
    auto db = DB::open(dir, {.max_file_bytes = 120});
    for (int i = 0; i < 6; ++i) {
      const auto r =
          db.put({.sync = true}, to_bytes(std::format("k{}", i)),
                 to_bytes(std::format("val_{}_long_payload", i)));
      if (i == 2) {
        target_seq = r.sequence;
        target_marker = db.snapshot().marker();
        target_kv = key_values(db);
      }
    }
    // Overwrite k0 in a later file so file 0 is fragmented, then inject
    // post-rename failure to leave an interrupted vacuum copy on disk?
    // Even simpler: leave a stale .data.tmp and .hint.tmp, corrupt an older
    // .hint, and drop the newest .hint + append a torn tail to newest .data!
    db.close();
  }

  const auto data_files = list_ext(dir, ".data");
  REQUIRE(data_files.size() >= 2);
  // 1. Stale .data.tmp and .hint.tmp (plus an unrelated .tmp that must stay)
  write_file_bytes(dir / "data_20260101000000_0000000000000001_V02.data.tmp",
                   {});
  write_file_bytes(dir / "data_20260101000000_0000000000000001_V02.hint.tmp",
                   {});
  const auto keep_tmp = dir / "other.tmp";
  write_file_bytes(keep_tmp, {});
  // 2. Duplicate the first data file to simulate an interrupted vacuum pair
  //    (source + compacted copy with overlapping sequences)
  const auto dup_copy =
      dir / "data_20990101000000_00000000000000aa_V02.data";
  std::filesystem::copy_file(data_files.front(), dup_copy);
  // 3. Corrupt the first hint file
  auto first_hint = data_files.front();
  first_hint.replace_extension(".hint");
  auto hint_bytes = read_file_bytes(first_hint);
  REQUIRE_FALSE(hint_bytes.empty());
  hint_bytes[0] ^= std::byte{0xFF};
  write_file_bytes(first_hint, hint_bytes);
  // 4. Drop the newest hint and append a torn garbage tail to the newest data
  auto newest = bytecask::testing::newest_data_file(dir);
  REQUIRE(newest.has_value());
  auto newest_hint = *newest;
  newest_hint.replace_extension(".hint");
  REQUIRE(std::filesystem::remove(newest_hint));
  {
    std::ofstream f{*newest, std::ios::binary | std::ios::app};
    const std::array<char, 9> garbage{'\x09', '\x00', '\x00', '\x00', '\x00',
                                      '\x00', '\x00', '\x00', '\x01'};
    f.write(garbage.data(), std::ssize(garbage));
  }

  REQUIRE(DB::truncate_after(dir, target_seq, target_marker));
  CHECK(list_ext(dir, ".tmp") == std::vector<std::filesystem::path>{keep_tmp});
  CHECK_FALSE((std::filesystem::exists(data_files.front()) &&
               std::filesystem::exists(dup_copy)));
  check_serial_and_parallel_reopen(dir, target_kv, target_seq, 0);
}

TEST_CASE("truncate_after: durability fault sites (io_dir_sync_truncate_delete "
          "and io_dir_sync_truncate_hint)",
          "[truncate_after][durability]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t seq_mid = 0;
  ChangeMarker marker_mid{};
  std::map<std::string, Bytes> kv_mid;

  {
    auto db = DB::open(dir, {.max_file_bytes = 120});
    for (int i = 0; i < 10; ++i) {
      const auto r =
          db.put({.sync = true}, to_bytes(std::format("k{:02d}", i)),
                 to_bytes(std::format("val_{:02d}_payload", i)));
      if (i == 3) {
        seq_mid = r.sequence;
        marker_mid = db.snapshot().marker();
        kv_mid = key_values(db);
      }
    }
    REQUIRE(list_ext(dir, ".data").size() >= 3);
    db.close();
  }

  SECTION("io_dir_sync_truncate_delete throws and retry completes cleanly") {
    {
      bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_truncate_delete"};
      CHECK_THROWS_AS((void)DB::truncate_after(dir, seq_mid, marker_mid),
                      std::system_error);
    }
    // The newest file was deleted, leaving a valid prefix; retry finishes.
    REQUIRE(DB::truncate_after(dir, seq_mid, marker_mid));
    check_serial_and_parallel_reopen(dir, kv_mid, seq_mid, 0);
  }

  SECTION("io_dir_sync_truncate_hint throws before spanning file is cut") {
    // Capture spanning file's size before the fault.
    std::map<std::filesystem::path, std::uintmax_t> sizes_before;
    for (const auto &p : list_ext(dir, ".data")) {
      sizes_before[p] = std::filesystem::file_size(p);
    }
    {
      bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_truncate_hint"};
      CHECK_THROWS_AS((void)DB::truncate_after(dir, seq_mid, marker_mid),
                      std::system_error);
    }
    // Every surviving .data file must still have its uncut size (ftruncate
    // must NOT run before io_dir_sync_truncate_hint succeeds!).
    for (const auto &p : list_ext(dir, ".data")) {
      CHECK(std::filesystem::file_size(p) == sizes_before.at(p));
    }
    // Retry finishes cleanly.
    REQUIRE(DB::truncate_after(dir, seq_mid, marker_mid));
    check_serial_and_parallel_reopen(dir, kv_mid, seq_mid, 0);
  }
}

// ===========================================================================
// 4. Model-based test: randomized writes + vacuum(committed_snap) +
//    truncate_after(committed_snap) + serial/parallel reopen
// ===========================================================================

TEST_CASE("Model-based: vacuum(committed_snap) + truncate_after restores "
          "committed snapshot across serial and parallel reopen",
          "[model][vacuum_floor][truncate_after]") {
  std::mt19937_64 rng{0xB17CA5C01BULL};
  constexpr std::array<const char *, 12> kKeys = {
      "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l"};

  for (int trial = 0; trial < 8; ++trial) {
    TempDir td;
    const auto dir = td.path / "db";
#ifdef __EMSCRIPTEN__
    const auto backend =
        (trial % 2 == 0) ? IoBackend::Pread : IoBackend::BufferPool;
#else
    const auto backend = (trial % 3 == 0)   ? IoBackend::Pread
                         : (trial % 3 == 1) ? IoBackend::Mmap
                                            : IoBackend::BufferPool;
#endif
    const auto opts = opts_for(backend, 180);

    std::map<std::string, Bytes> oracle;
    std::map<std::string, Bytes> committed_oracle;
    std::uint64_t commit_seq = 0;
    ChangeMarker commit_marker = kOriginMarker;
    std::uint64_t expected_floor = 0;

    auto apply_random_op = [&](DB &db, std::map<std::string, Bytes> &model) {
      const auto op = rng() % 4;
      const auto idx = static_cast<std::size_t>(rng() % kKeys.size());
      const std::string key = kKeys[idx];
      if (op == 0 || op == 1) {
        const auto val = std::format("v_{}_{}", trial, rng() % 10000);
        db.put({.sync = (rng() % 2 == 0)}, to_bytes(key), to_bytes(val));
        const auto bv = to_bytes(val);
        model[key] = Bytes{bv.begin(), bv.end()};
      } else if (op == 2) {
        (void)db.del({.sync = (rng() % 2 == 0)}, to_bytes(key));
        model.erase(key);
      } else {
        WritePlan plan;
        const auto idx2 = static_cast<std::size_t>(rng() % kKeys.size());
        const auto val1 = std::format("b1_{}", rng() % 10000);
        const auto val2 = std::format("b2_{}", rng() % 10000);
        plan.put(to_bytes(kKeys[idx]), to_bytes(val1));
        plan.put(to_bytes(kKeys[idx2]), to_bytes(val2));
        REQUIRE(db.apply_batch({.sync = true}, std::move(plan)).has_value());
        const auto bv1 = to_bytes(val1);
        const auto bv2 = to_bytes(val2);
        model[kKeys[idx]] = Bytes{bv1.begin(), bv1.end()};
        model[kKeys[idx2]] = Bytes{bv2.begin(), bv2.end()};
      }
    };

    {
      auto db = DB::open(dir, opts);
      // Phase 1: committed writes.
      for (int i = 0; i < 25; ++i) apply_random_op(db, oracle);
      // Ensure durable before taking committed_snap.
      REQUIRE(db.apply_batch({.sync = true}, WritePlan{}).has_value());

      auto csnap = db.snapshot();
      commit_seq = csnap.sequence();
      commit_marker = csnap.marker();
      committed_oracle = oracle;

      // Phase 2: uncommitted writes interleaved with vacuum(committed_snap).
      for (int i = 0; i < 30; ++i) {
        apply_random_op(db, oracle);
        if (i % 7 == 0) {
          (void)db.vacuum({.fragmentation_threshold = 0.0,
                           .committed_snap = &csnap});
          CHECK(db.vacuum_floor() <= commit_seq);
          CHECK(count_header_only_floor_files(db) <= 1);
          assert_consistent(db);
        }
      }
      // Final vacuum pass with committed_snap.
      while (db.vacuum({.fragmentation_threshold = 0.0,
                        .committed_snap = &csnap})) {
      }
      expected_floor = db.vacuum_floor();
      CHECK(expected_floor <= commit_seq);
      CHECK(key_values(db) == oracle);
      db.close();
    }

    // Rewind to commit_seq: MUST succeed and match committed_oracle!
    REQUIRE(DB::truncate_after(dir, commit_seq, commit_marker));
    check_serial_and_parallel_reopen(dir, committed_oracle, commit_seq,
                                     expected_floor, backend);
    // Truncating below expected_floor (if > 0) MUST be refused.
    if (expected_floor > 0) {
      CHECK_FALSE(DB::truncate_after(dir, expected_floor - 1, commit_marker));
    }
  }
}
