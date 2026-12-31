// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Wave 1b tests: V02 .data file header, VacuumOptions::committed_snap,
// DB::vacuum_floor(), header-only floor files, and offline DB::truncate_after().

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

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
import bytecask.batch_iterator;
import bytecask.data_entry;
import bytecask.data_file;
import bytecask.hint_file;
import bytecask.serialization;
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

  auto recompute_header_crc = [](std::vector<std::byte> &buf) {
    bytecask::Crc32 crc{};
    crc.update(std::span{buf}.first(kDataFileHeaderSize - bytecask::kCrcSize));
    bytecask::ByteWriter w{
        std::span{buf}.subspan(kDataFileHeaderSize - bytecask::kCrcSize,
                               bytecask::kCrcSize)};
    w.put(crc.finalize());
  };

  if (mode == 0) {
    // Bad magic (e.g. V01 file whose byte 0..3 is a sequence)
    bytes[0] = std::byte{0x01};
    bytes[1] = std::byte{0x00};
  } else if (mode == 1) {
    // Version 1 instead of 2 (with valid CRC so only version mismatches)
    bytes[4] = std::byte{1};
    bytes[5] = std::byte{0};
    bytes[6] = std::byte{0};
    bytes[7] = std::byte{0};
    recompute_header_crc(bytes);
  } else if (mode == 2) {
    // Unsupported future version 99 (with valid CRC so only version mismatches)
    bytes[4] = std::byte{99};
    bytes[5] = std::byte{0};
    bytes[6] = std::byte{0};
    bytes[7] = std::byte{0};
    recompute_header_crc(bytes);
  } else {
    // Flip a CRC byte
    bytes[19] ^= std::byte{0xFF};
  }
  write_file_bytes(files[0], bytes);

  if (mode == 1 || mode == 2) {
    CHECK_THROWS_WITH(
        DB::open(dir, opts_for(backend)),
        Catch::Matchers::ContainsSubstring("unsupported data file version"));
    // Unsupported format version MUST still be refused in lenient mode.
    auto lenient = opts_for(backend);
    lenient.fail_recovery_on_crc_errors = false;
    CHECK_THROWS_WITH(
        DB::open(dir, lenient),
        Catch::Matchers::ContainsSubstring("unsupported data file version"));
  } else {
    CHECK_THROWS_AS(DB::open(dir, opts_for(backend)), std::runtime_error);
  }
  if (mode == 3) {
    // Lenient mode skips a hinted file with a corrupt V02 header cleanly.
    auto lenient = opts_for(backend);
    lenient.fail_recovery_on_crc_errors = false;
    auto db = DB::open(dir, lenient);
    CHECK_FALSE(db.contains_key({}, to_bytes("k1")));
  }
}

TEST_CASE("V02 .data header: V01 database files (*_V01.data + .hint) are "
          "refused even in lenient mode",
          "[v02][recovery][corruption]") {
  const auto suffix = GENERATE(std::string_view{"V01"}, std::string_view{"V03"});
  TempDir td;
  const auto dir = td.path / "db";
  std::filesystem::create_directories(dir);

  const auto stem =
      std::format("data_20260407123456_a7f2b31e6c04d915_{}", suffix);
  const auto data_path = dir / (stem + ".data");
  const auto hint_path = dir / (stem + ".hint");

  // Write raw V01-style entry bytes (no V02 header) and a valid companion hint
  // (mimicking a cleanly closed V01 database).
  const auto rec = bytecask::serialize_entry(1, bytecask::EntryType::Put,
                                             to_bytes("k1"), to_bytes("v1"));
  write_file_bytes(data_path, rec);
  {
    auto hf = bytecask::HintFile::OpenForWrite(hint_path);
    hf.append(1, bytecask::EntryType::Put, 0, to_bytes("k1"), 2);
    hf.close();
  }

  // Strict open, lenient open, offline markers(), and truncate_after() MUST
  // all refuse the unsupported format rather than skipping it as empty.
  CHECK_THROWS_WITH(
      DB::open(dir),
      Catch::Matchers::ContainsSubstring("unsupported data file format"));
  Options lenient;
  lenient.fail_recovery_on_crc_errors = false;
  CHECK_THROWS_WITH(
      DB::open(dir, lenient),
      Catch::Matchers::ContainsSubstring("unsupported data file format"));
  CHECK_THROWS_WITH(
      (void)DB::markers(dir),
      Catch::Matchers::ContainsSubstring("unsupported data file format"));
  CHECK_THROWS_WITH(
      (void)DB::truncate_after(dir, 0, kOriginMarker),
      Catch::Matchers::ContainsSubstring("unsupported data file format"));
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

TEST_CASE("V02 .data header: reset_empty_data_file_durably syncs header "
          "before open writes hint",
          "[v02][recovery][corruption]") {
  TempDir td;
  const auto dir = td.path / "db";
  {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    db.close();
  }
  const auto torn = dir / "data_20990101000000_0000000000000004_V02.data";
  const auto torn_hint = dir / "data_20990101000000_0000000000000004_V02.hint";
  const std::array<std::byte, 6> partial{
      std::byte{'B'}, std::byte{'C'}, std::byte{'D'},
      std::byte{'F'}, std::byte{0x02}, std::byte{0x00}};
  write_file_bytes(torn, partial);

  SECTION("sync failure in reset_empty_data_file_durably throws before hint") {
    // 1st io_rewrite_sync is rewrite_durably; 2nd is reset_empty_data_file_durably.
    bytecask::testing::ScopedFaultInjector fi{"io_rewrite_sync"};
    fi.inj.fail_on_nth_match = 2;
    CHECK_THROWS_AS(DB::open(dir, {.max_file_bytes = 64}), std::system_error);
    CHECK_FALSE(std::filesystem::exists(torn_hint));
  }

  SECTION("power cut after open preserves synced V02 header alongside hint") {
    const auto cut = td.path / "cut";
    {
      bytecask::testing::ScopedPageCacheModel cache;
      auto db = DB::open(dir, {.max_file_bytes = 64});
      CHECK(get_str(db, "k1") == "v1");
      REQUIRE(std::filesystem::exists(torn_hint));
      db.close();
      cache.model.copy_device(dir, cut);
    }
    auto reopened = DB::open(cut, {.max_file_bytes = 64});
    CHECK(get_str(reopened, "k1") == "v1");
    CHECK(std::filesystem::file_size(
              cut / "data_20990101000000_0000000000000004_V02.data") ==
          kDataFileHeaderSize);
  }
}

TEST_CASE("V02 .data header: incomplete BulkBegin at offset 20 truncates back "
          "to kDataFileHeaderSize and is detected as a torn tail",
          "[v02][recovery][corruption]") {
  const auto trailing_zeros = GENERATE(false, true);
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t next_seq = 0;
  {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    next_seq = db.durable_sequence() + 1;
    db.close();
  }

  // Create a newest hintless V02 file whose very first entry at offset 20 is
  // an incomplete BulkBegin (with no matching BulkEnd).
  const std::string stem = "data_20990101000000_0000000000000009_V02";
  const auto torn_path = dir / (stem + ".data");
  {
    auto wf = bytecask::createUnregisteredDataFileForWrite(
        dir, stem, ".data", 0, IoBackend::Pread, 0);
    (void)wf->append_entry(next_seq, bytecask::EntryType::BulkBegin, {}, {});
    wf->sync();
  }
  if (trailing_zeros) {
    auto raw = read_file_bytes(torn_path);
    raw.resize(raw.size() + 64, std::byte{0});
    write_file_bytes(torn_path, raw);
  }

  // Directly check CommittedEntryIterator::committed_offset() == 20.
  {
    auto ro = bytecask::openUnregisteredDataFileForRead(torn_path);
    auto range = bytecask::scan_committed(*ro, kDataFileHeaderSize,
                                          bytecask::OnDamage::Stop);
    auto it = range.begin();
    CHECK(it == range.end());
    CHECK(it.committed_offset() == kDataFileHeaderSize);
  }

  // DB::open must truncate the orphaned BulkBegin back to kDataFileHeaderSize
  // (total_bytes == 0), never sealing the orphaned BulkBegin into the hint.
  {
    auto db = DB::open(dir, {.max_file_bytes = 64});
    CHECK(get_str(db, "k1") == "v1");
    CHECK(std::filesystem::file_size(torn_path) == kDataFileHeaderSize);
    assert_consistent(db);
    bool found_empty = false;
    for (const auto [fid, fs] : db.engine_state()->file_stats.all()) {
      const auto &df = **db.engine_state()->files.get(fid);
      if (df.path() == torn_path) {
        found_empty = true;
        CHECK(fs.total_bytes == 0);
      }
    }
    CHECK(found_empty);
    db.close();
  }

  // When TWO hintless files both begin with an incomplete BulkBegin at offset
  // 20, inspect_other_file_tail must see committed_offset == 20 < file_size
  // on both and refuse to truncate either.
  if (!trailing_zeros) {
    TempDir td2;
    const auto dir2 = td2.path / "db";
    std::filesystem::create_directories(dir2);
    for (const std::string &s :
         std::array<std::string, 2>{"data_20990101000000_000000000000000a_V02",
                                    "data_20990101000000_000000000000000b_V02"}) {
      auto wf = bytecask::createUnregisteredDataFileForWrite(
          dir2, s, ".data", 0, IoBackend::Pread, 0);
      (void)wf->append_entry(1, bytecask::EntryType::BulkBegin, {}, {});
      wf->sync();
    }
    CHECK_THROWS_AS(DB::open(dir2, {.max_file_bytes = 64}), std::runtime_error);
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
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;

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
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    auto empty_snap = db.snapshot();
    REQUIRE(empty_snap.sequence() == 0);
    db.put({.sync = true}, to_bytes("k_keep"), to_bytes("v_keep"));
    db.put({.sync = true}, to_bytes("k_dead"), to_bytes("v_dead_1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k_dead"), to_bytes("v_dead_2"));
    (void)db.create_manifest();

    // Even with no pending remap, commit_seq == 0 returns false immediately.
    const auto files_before = list_ext(dir, ".data");
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0,
                           .committed_snap = &empty_snap}));
    CHECK(db.vacuum_floor() == 0);
    CHECK(list_ext(dir, ".data") == files_before);

    // Leave a pending vacuum_remap_ on the DB and verify commit_seq == 0
    // STILL returns false without finishing the remap or changing files.
    struct RemapStop {};
    db.test_after_vacuum_step_ = [][[noreturn]] { throw RemapStop{}; };
    CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                    RemapStop);
    db.test_after_vacuum_step_ = nullptr;
    const auto files_mid_remap = list_ext(dir, ".data");
    CHECK_FALSE(db.vacuum({.fragmentation_threshold = 0.0,
                           .committed_snap = &empty_snap}));
    CHECK(list_ext(dir, ".data") == files_mid_remap);

    // A normal vacuum() then finishes the pending remap cleanly.
    CHECK(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK(list_ext(dir, ".data").size() < files_mid_remap.size());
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

TEST_CASE("truncate_after: sequence gaps refused, vacuum_floor gap accepted "
          "idempotently, and compacted file above cut preserves vacuum_floor",
          "[truncate_after][vacuum_floor]") {
  // 1a. Gap inside a spanning file (vacuum_floor == 0): entries at seq 2 and
  // seq 5. Truncating at seq 3 MUST return false with zero files mutated so
  // idempotency holds unconditionally; exact commit-unit seq 2 succeeds.
  TempDir td3;
  const auto dir3 = td3.path / "db";
  std::map<std::string, Bytes> kv_before_gap;
  std::map<std::string, Bytes> kv_full_gap;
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
    kv_full_gap = key_values(db);
    db.close();
  }

  CHECK_FALSE(DB::truncate_after(dir3, 3, kOriginMarker));
  check_serial_and_parallel_reopen(dir3, kv_full_gap, 5, 0);
  REQUIRE(DB::truncate_after(dir3, 2, kOriginMarker));
  REQUIRE(DB::truncate_after(dir3, 2, kOriginMarker));  // idempotent
  check_serial_and_parallel_reopen(dir3, kv_before_gap, 2, 0);

  // 1b. Gap between two files (vacuum_floor == 0): F1 has seq 2, F2 has seq 5.
  // Truncating at seq 3 MUST return false with zero files mutated.
  TempDir td3b;
  const auto dir3b = td3b.path / "db";
  {
    auto db = DB::open(dir3b, {.max_file_bytes = 4096,
                               .initial_mode = Mode::Follower});
    const std::array<bytecask::DataEntryView, 1> e1{{
        {.sequence = 2,
         .entry_type = bytecask::EntryType::Put,
         .key = to_bytes("k1"),
         .value = to_bytes("v1")},
    }};
    const std::array<bytecask::DataEntryView, 1> e2{{
        {.sequence = 5,
         .entry_type = bytecask::EntryType::Put,
         .key = to_bytes("k2"),
         .value = to_bytes("v2")},
    }};
    db.ingest({.marker = kOriginMarker, .from_sequence = 0}, e1);
    (void)db.create_manifest();
    db.ingest({.marker = kOriginMarker, .from_sequence = 2}, e2);
    db.close();
  }
  const auto files_before_gap_refusal = list_ext(dir3b, ".data");
  CHECK_FALSE(DB::truncate_after(dir3b, 3, kOriginMarker));
  CHECK(list_ext(dir3b, ".data") == files_before_gap_refusal);
  check_serial_and_parallel_reopen(dir3b, kv_full_gap, 5, 0);

  // 1c. Vacuumed-tombstone gap at seq == max_vacuum_floor: entries at seq 1
  // and seq 4 with vacuum_floor == 3. truncate_after(dir, 3, kOriginMarker)
  // MUST succeed, be idempotent, and reopen with durable_sequence() == 3 so
  // new writes never reuse seq 2 or 3.
  TempDir td3c;
  const auto dir3c = td3c.path / "db";
  std::filesystem::create_directories(dir3c);
  std::map<std::string, Bytes> kv_seq1;
  {
    const auto v1 = to_bytes("v1");
    kv_seq1["k1"] = Bytes{v1.begin(), v1.end()};
    auto wf = bytecask::createUnregisteredDataFileForWrite(
        dir3c, "data_20990101000000_00000000000000e1_V02", ".data", 0,
        IoBackend::Pread, /*vacuum_floor=*/3);
    (void)wf->append_entry(1, bytecask::EntryType::Put, to_bytes("k1"),
                           to_bytes("v1"));
    (void)wf->append_entry(4, bytecask::EntryType::Put, to_bytes("k2"),
                           to_bytes("v2"));
    wf->sync();
  }
  REQUIRE(DB::truncate_after(dir3c, 3, kOriginMarker));
  REQUIRE(DB::truncate_after(dir3c, 3, kOriginMarker));  // idempotent!
  check_serial_and_parallel_reopen(dir3c, kv_seq1, 3, 3);
  {
    auto db = DB::open(dir3c, {.max_file_bytes = 4096});
    CHECK(db.durable_sequence() == 3);
    CHECK(db.vacuum_floor() == 3);
    const auto next_put =
        db.put({.sync = true}, to_bytes("k_new"), to_bytes("v_new"));
    // Open marker is seq 4, next_put is seq 5 (neither reuses 2 or 3).
    CHECK(next_put.sequence > 3);
    db.close();
  }

  // 2. Spanning compacted file with vacuum_floor == commit_seq preserves its
  // 20-byte header vacuum_floor when truncated at commit_seq.
  TempDir td4;
  const auto dir4 = td4.path / "db";
  std::uint64_t commit_seq = 0;
  ChangeMarker commit_marker{};
  std::map<std::string, Bytes> commit_kv;
  {
    auto db = DB::open(dir4, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("keep"), to_bytes("v1"));
    (void)db.create_manifest();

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
  CHECK_FALSE(DB::truncate_after(dir4, commit_seq - 1, commit_marker));

  // 3. A file strictly above the cut (min_sequence > sequence) that carries
  // vacuum_floor > 0 enters above_cut and MUST be truncated to its 20-byte V02
  // header rather than unlinked so max_vacuum_floor stays monotonic.
  TempDir td5;
  const auto dir5 = td5.path / "db";
  std::uint64_t floor_seq = 0;
  ChangeMarker floor_marker{};
  std::map<std::string, Bytes> floor_kv;
  {
    auto db = DB::open(dir5, {.max_file_bytes = 4096});
    const auto r = db.put({.sync = true}, to_bytes("k_base"), to_bytes("v_base"));
    floor_seq = r.sequence;
    floor_marker = db.snapshot().marker();
    floor_kv = key_values(db);
    db.close();
  }
  const std::string above_stem = "data_20990101000000_00000000000000f0_V02";
  const auto above_path = dir5 / (above_stem + ".data");
  {
    auto wf = bytecask::createUnregisteredDataFileForWrite(
        dir5, above_stem, ".data", 0, IoBackend::Pread, floor_seq);
    (void)wf->append_entry(floor_seq + 1, bytecask::EntryType::Put,
                           to_bytes("k_above"), to_bytes("v_above"));
    wf->sync();
  }
  // Open and close once so above_path is sealed with a .hint and confirmed valid.
  {
    auto db = DB::open(dir5, {.max_file_bytes = 4096});
    REQUIRE(db.vacuum_floor() == floor_seq);
    REQUIRE(get_str(db, "k_above") == "v_above");
    db.close();
  }

  REQUIRE(DB::truncate_after(dir5, floor_seq, floor_marker));
  // above_path MUST still exist at exactly kDataFileHeaderSize (20 bytes) with
  // its vacuum_floor intact — NOT unlinked.
  REQUIRE(std::filesystem::exists(above_path));
  CHECK(std::filesystem::file_size(above_path) == kDataFileHeaderSize);
  {
    auto ro = bytecask::openUnregisteredDataFileForRead(above_path);
    CHECK(ro->vacuum_floor() == floor_seq);
  }
  check_serial_and_parallel_reopen(dir5, floor_kv, floor_seq, floor_seq);
  // Truncating below floor_seq MUST still be refused.
  CHECK_FALSE(DB::truncate_after(dir5, floor_seq - 1, floor_marker));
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

TEST_CASE("DB::markers(dir) works read-only on V02 compacted files, 20-byte "
          "floor files, torn <20B headers, and after DB::truncate_after()",
          "[v02][vacuum_floor][truncate_after][change_marker]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t seq_before_m2 = 0;
  ChangeMarker m1{};
  std::vector<ChangeMarker> two_markers;

  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("k_anchor"), to_bytes("anchor"));
    (void)db.create_manifest();  // F1: m1 + k_anchor
    db.put({.sync = true}, to_bytes("k_drop"), to_bytes("old_payload"));
    (void)db.create_manifest();  // F2: k_drop only (will drop whole -> floor file)
    const auto r_keep =
        db.put({.sync = true}, to_bytes("k_drop"), to_bytes("new_payload"));
    (void)db.create_manifest();  // F3: replacement k_drop

    // Drop F2 whole -> creates a 20-byte header-only floor file.
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
    REQUIRE(db.vacuum_floor() >= r_keep.sequence);
    REQUIRE(count_header_only_floor_files(db) == 1);

    seq_before_m2 = db.durable_sequence();
    m1 = db.snapshot().marker();

    // Promote once to append m2 above seq_before_m2.
    db.set_mode(Mode::Follower);
    db.set_mode(Mode::Leader);
    db.put({.sync = true}, to_bytes("k_after"), to_bytes("v_after"));
    two_markers = db.markers();
    REQUIRE(two_markers.size() == 2);
    REQUIRE(two_markers[0] == m1);
    db.close();
  }

  // Offline DB::markers(dir) handles V02 compacted + 20-byte floor files.
  CHECK(DB::markers(dir) == two_markers);

  // Add a newest hint-less file with a torn <20B header: DB::markers(dir) must
  // accept it read-only without modifying or deleting the file.
  const auto torn = dir / "data_20990101000000_0000000000000099_V02.data";
  const std::array<std::byte, 8> partial{
      std::byte{'B'}, std::byte{'C'}, std::byte{'D'}, std::byte{'F'},
      std::byte{0x02}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
  write_file_bytes(torn, partial);
  CHECK(DB::markers(dir) == two_markers);
  REQUIRE(std::filesystem::exists(torn));
  CHECK(std::filesystem::file_size(torn) == partial.size());

  // Two hint-less torn <20B files -> refused read-only.
  const auto torn2 = dir / "data_20990101000000_000000000000009a_V02.data";
  write_file_bytes(torn2, partial);
  CHECK_THROWS_AS((void)DB::markers(dir), std::runtime_error);
  CHECK(std::filesystem::exists(torn));
  CHECK(std::filesystem::exists(torn2));
  std::filesystem::remove(torn2);

  // Torn <20B file beside a valid-header hint-less file with a torn tail -> refused.
  const std::string tail_stem = "data_20990101000000_000000000000009b_V02";
  const auto tail_file = dir / (tail_stem + ".data");
  {
    auto wf = bytecask::createUnregisteredDataFileForWrite(
        dir, tail_stem, ".data", 0, IoBackend::Pread, 0);
    wf->sync();
  }
  {
    auto raw = read_file_bytes(tail_file);
    raw.insert(raw.end(), {std::byte{1}, std::byte{2}, std::byte{3},
                           std::byte{4}, std::byte{5}, std::byte{6},
                           std::byte{7}, std::byte{8}, std::byte{9}});
    write_file_bytes(tail_file, raw);
  }
  CHECK_THROWS_AS((void)DB::markers(dir), std::runtime_error);
  CHECK(std::filesystem::exists(torn));
  CHECK(std::filesystem::exists(tail_file));
  std::filesystem::remove(tail_file);
  std::filesystem::remove(torn);

  // Hint-less file with a corrupt non-zero >=20B header -> refused read-only.
  const auto corrupt_hdr = dir / "data_20990101000000_000000000000009c_V02.data";
  write_file_bytes(corrupt_hdr, std::vector<std::byte>(32, std::byte{0xCD}));
  CHECK_THROWS_AS((void)DB::markers(dir), std::runtime_error);
  CHECK(std::filesystem::exists(corrupt_hdr));
  CHECK(std::filesystem::file_size(corrupt_hdr) == 32);
  std::filesystem::remove(corrupt_hdr);

  // Truncate to seq_before_m2 to drop m2.
  REQUIRE(DB::truncate_after(dir, seq_before_m2, m1));
  const auto after_trunc = DB::markers(dir);
  REQUIRE(after_trunc.size() == 1);
  CHECK(after_trunc[0] == m1);
}

TEST_CASE("whole-file drop floor file durability: syncs unsynced writes "
          "before creating floor file, syncs floor file, and syncs dir before "
          "dropping source",
          "[vacuum][vacuum_floor][durability]") {
  SECTION("vacuum_make_durable syncs unsynced active write BEFORE creating "
          "floor file") {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();  // F1: open marker + anchor
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    (void)db.create_manifest();  // F2: k=v1 only (eligible for whole-file drop)

    // Unsynced overwrite in active file: durable_sequence() < r_v2.sequence.
    const auto r_v2 = db.put({.sync = false}, to_bytes("k"), to_bytes("v2"));
    REQUIRE(db.durable_sequence() < r_v2.sequence);

    // Fail right when creating the floor .data.tmp: vacuum_make_durable MUST
    // already have made r_v2 durable before any floor file is created/renamed.
    {
      bytecask::testing::ScopedFaultInjector fi{"io_vacuum_compact_tmp_create"};
      CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    }
    CHECK(db.durable_sequence() == r_v2.sequence);
    CHECK(db.vacuum_floor() == 0);
  }

  SECTION("failed vacuum_make_durable degrades engine and creates no floor file") {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    (void)db.create_manifest();
    const auto r_v2 = db.put({.sync = false}, to_bytes("k"), to_bytes("v2"));
    REQUIRE(db.durable_sequence() < r_v2.sequence);

    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    }
    CHECK(db.is_degraded());
    CHECK(db.vacuum_floor() == 0);
    CHECK(count_header_only_floor_files(db) == 0);
  }

  SECTION("tmp_file->sync() syncs staged floor file before rename") {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
    (void)db.create_manifest();  // durable_seq == head_seq (make_durable no-op)
    const auto files_before = list_ext(dir, ".data");

    {
      bytecask::testing::ScopedFaultInjector fi{"io_data_file_sync"};
      CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    }
    CHECK_FALSE(db.is_degraded());
    CHECK(db.vacuum_floor() == 0);
    CHECK(list_ext(dir, ".data") == files_before);
  }

  SECTION("sync_directory syncs renamed floor file before dropping source") {
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
    (void)db.create_manifest();
    const auto files_before = list_ext(dir, ".data");

    {
      bytecask::testing::ScopedFaultInjector fi{"io_dir_sync_vacuum"};
      CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    }
    CHECK_FALSE(db.is_degraded());
    CHECK(db.vacuum_floor() == 0);
    CHECK(list_ext(dir, ".data") == files_before);
  }

  SECTION("whole-file drop that needs a floor file refuses when file IDs are "
          "exhausted") {
    using E = bytecask::KeyDirEntry;
    TempDir td;
    const auto dir = td.path / "db";
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    db.put({.sync = true}, to_bytes("anchor"), to_bytes("a"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v1"));
    (void)db.create_manifest();
    db.put({.sync = true}, to_bytes("k"), to_bytes("v2"));
    db.test_set_next_file_id(E::kMaxFileId);
    (void)db.create_manifest();  // seals F3 and allocates the last file id
    const auto files_before = list_ext(dir, ".data");

    CHECK_THROWS_WITH(
        (void)db.vacuum({.fragmentation_threshold = 0.0}),
        Catch::Matchers::ContainsSubstring("exhausted"));
    CHECK_FALSE(db.is_degraded());
    CHECK(db.vacuum_floor() == 0);
    CHECK(list_ext(dir, ".data") == files_before);
  }
}

TEST_CASE("whole-file drop covered by compacted copy syncs directory before "
          "unlinking source",
          "[vacuum][vacuum_floor][durability]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t expected_floor = 0;
  ChangeMarker marker{};
  std::filesystem::path f2_path;
  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    // F1: small live key + large dead value (high fragmentation ~ 0.9).
    db.put({.sync = true}, to_bytes("a_live"), to_bytes("x"));
    db.put({.sync = true}, to_bytes("a_dead"), to_bytes(std::string(500, 'a')));
    (void)db.create_manifest();

    // F2: small Put + large-key Delete of that same key (low fragmentation
    // because tombstones do not count as reclaimable bytes, so F1 sorts first;
    // once reopened, the Delete is droppable so compacting F2 yields
    // scan.total_bytes == 0 -> vacuum_remove_file with covered_by_other == true!).
    const std::string big_key(300, 'k');
    const auto r_f2 = db.put({.sync = true}, to_bytes(big_key), to_bytes("v"));
    (void)db.del({.sync = true}, to_bytes(big_key));
    (void)db.create_manifest();

    // F3: overwrite a_dead so F1 is ~90% fragmented.
    db.put({.sync = true}, to_bytes("a_dead"), to_bytes("a2"));
    (void)db.create_manifest();
    expected_floor = db.durable_sequence();
    marker = db.snapshot().marker();
    db.close();

    for (const auto &p : list_ext(dir, ".data")) {
      auto ro = bytecask::openUnregisteredDataFileForRead(p);
      for (const auto &[e, off] : bytecask::scan_committed(*ro)) {
        if (e.sequence == r_f2.sequence) f2_path = p;
      }
    }
    REQUIRE_FALSE(f2_path.empty());
  }

  // Reopen so F2's Delete is below needed_tombstones_.horizon and droppable.
  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    // 1st vacuum compacts F1 -> A' with vacuum_floor == expected_floor.
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
    REQUIRE(db.vacuum_floor() == expected_floor);
    REQUIRE(count_header_only_floor_files(db) == 0);
    REQUIRE(std::filesystem::exists(f2_path));

    // 2nd vacuum scans F2 -> scan.total_bytes == 0 -> vacuum_remove_file with
    // covered_by_other == true (covered by A') -> MUST call
    // sync_directory(dir_, "io_dir_sync_vacuum_covered_drop") BEFORE unlinking F2!
    {
      bytecask::testing::ScopedFaultInjector fi{
          "io_dir_sync_vacuum_covered_drop"};
      CHECK_THROWS_AS((void)db.vacuum({.fragmentation_threshold = 0.0}),
                      std::system_error);
    }
    CHECK_FALSE(db.is_degraded());
    CHECK(std::filesystem::exists(f2_path));

    // Retry without fault: F2 is unlinked directly, no header-only floor file
    // is created, and vacuum_floor stays expected_floor.
    REQUIRE(db.vacuum({.fragmentation_threshold = 0.0}));
    CHECK_FALSE(std::filesystem::exists(f2_path));
    CHECK(db.vacuum_floor() == expected_floor);
    CHECK(count_header_only_floor_files(db) == 0);
    db.close();
  }

  // Reopen preserves vacuum_floor and truncate_after below expected_floor fails.
  {
    auto db = open_to_check(dir, {.max_file_bytes = 4096});
    CHECK(db.vacuum_floor() == expected_floor);
    db.close();
  }
  CHECK_FALSE(DB::truncate_after(dir, expected_floor - 1, marker));
}

TEST_CASE("truncate_after: syncs directory after undoing interrupted vacuum "
          "before unlinking files above cut",
          "[truncate_after][recovery][durability]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t target_seq = 0;
  ChangeMarker target_marker{};
  std::map<std::string, Bytes> target_kv;
  std::filesystem::path source_above;
  std::filesystem::path copy_above;

  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    const auto r1 = db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    target_seq = r1.sequence;
    target_marker = db.snapshot().marker();
    target_kv = key_values(db);
    (void)db.create_manifest();  // F1: <= target_seq

    const auto r2 = db.put({.sync = true}, to_bytes("k2"), to_bytes("v2"));
    const auto r3 = db.put({.sync = true}, to_bytes("k3"), to_bytes("v3"));
    (void)db.create_manifest();  // F2: min > target_seq, vacuum_floor == 0
    db.close();

    // Find F2 (the non-empty file holding k2/k3) and stage a compacted copy
    // holding a subset of F2 (r2 only) with vacuum_floor = r3.sequence > target_seq.
    for (const auto &p : list_ext(dir, ".data")) {
      auto ro = bytecask::openUnregisteredDataFileForRead(p);
      for (const auto &[e, off] : bytecask::scan_committed(*ro)) {
        if (e.sequence == r2.sequence) source_above = p;
      }
    }
    REQUIRE_FALSE(source_above.empty());
    const std::string copy_stem = "data_20990101000000_00000000000000c1_V02";
    copy_above = dir / (copy_stem + ".data");
    {
      auto wf = bytecask::createUnregisteredDataFileForWrite(
          dir, copy_stem, ".data", 0, IoBackend::Pread, r3.sequence);
      (void)wf->append_entry(r2.sequence, bytecask::EntryType::Put,
                             to_bytes("k2"), to_bytes("v2"));
      wf->sync();
    }
    REQUIRE(std::filesystem::file_size(copy_above) <
            std::filesystem::file_size(source_above));
  }

  // Inject failure on io_dir_sync_truncate_undo_vacuum: copy_above is unlinked,
  // but source_above MUST still exist on disk (not unlinked before dir sync!).
  {
    bytecask::testing::ScopedFaultInjector fi{
        "io_dir_sync_truncate_undo_vacuum"};
    CHECK_THROWS_AS((void)DB::truncate_after(dir, target_seq, target_marker),
                    std::system_error);
  }
  CHECK_FALSE(std::filesystem::exists(copy_above));
  CHECK(std::filesystem::exists(source_above));

  // Retry succeeds cleanly and restores target_kv with vacuum_floor == 0.
  REQUIRE(DB::truncate_after(dir, target_seq, target_marker));
  check_serial_and_parallel_reopen(dir, target_kv, target_seq, 0);
}

TEST_CASE("truncate_after: rejects hint containing ChangeMarker with "
          "sequence 0",
          "[truncate_after][corruption]") {
  TempDir td;
  const auto dir = td.path / "db";
  std::uint64_t seq = 0;
  ChangeMarker marker{};
  {
    auto db = DB::open(dir, {.max_file_bytes = 4096});
    const auto r = db.put({.sync = true}, to_bytes("k1"), to_bytes("v1"));
    seq = r.sequence;
    marker = db.snapshot().marker();
    db.close();
  }
  const auto files = list_ext(dir, ".data");
  REQUIRE(files.size() == 1);
  auto hint_path = files[0];
  hint_path.replace_extension(".hint");
  {
    auto hf = bytecask::HintFile::OpenForWrite(hint_path);
    hf.append_change_marker(0, kDataFileHeaderSize, 0x1234ULL);
    hf.close();
  }

  CHECK_THROWS_WITH(
      (void)DB::truncate_after(dir, seq, marker),
      Catch::Matchers::ContainsSubstring("sequence 0"));
}
