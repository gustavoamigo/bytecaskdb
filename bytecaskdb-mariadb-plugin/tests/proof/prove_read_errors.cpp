// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 Gustavo Amigo
//
// prove_read_errors.cpp — a read that fails is an engine error, never
// "absent" or "not found" (#524). A duplicate check that took it as absent
// lets the INSERT, UPDATE or ALTER bulk copy write over the row it could not
// read; a row fetch that took it as not found lets an UPDATE or DELETE skip
// the row.
//
// Each test damages one committed record on disk, so a checksum-verified
// read of it fails, then runs the statement and checks that it fails with
// HA_ERR_GENERIC and that the commit after it writes nothing.

#include "harness.h"
#include "bytecask_view.h"
#include "key_encoding.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iterator>

namespace bytecaskdb {
extern std::atomic<bool> g_verify_checksums;
bool catalog_init(bytecask::DB *db);
}

using namespace bytecaskdb;
using namespace bytecaskdb::testing;

namespace {

TableSpec plain_spec() { return TableSpec{}; }  // two columns, PK on the first

// Three columns, PK on the first, an index on the second.
TableSpec indexed_spec(bool unique) {
  TableSpec spec;
  spec.num_int_columns = 3;
  spec.secondary_indexes.push_back(IndexSpec{
      /*index_id=*/1, /*key_parts=*/1, /*is_unique=*/unique,
      /*column_indexes=*/{1}});
  return spec;
}

// Flips the byte `at` bytes into the first occurrence of record (a record's
// key followed by its value) in the data files.
void flip(const std::filesystem::path &dir, const std::vector<char> &record,
          std::ptrdiff_t at) {
  for (const auto &e : std::filesystem::directory_iterator(dir)) {
    if (e.path().extension() != ".data") continue;
    std::vector<char> bytes;
    {
      std::ifstream in(e.path(), std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    auto it = std::search(bytes.begin(), bytes.end(), record.begin(), record.end());
    if (it == bytes.end()) continue;
    const auto pos = (it - bytes.begin()) + at;
    std::fstream f(e.path(), std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(pos);
    f.put(static_cast<char>(bytes[static_cast<std::size_t>(pos)] ^ 0xFF));
    return;
  }
  FAIL("record not found in any data file");
}

std::vector<char> record_bytes(const std::vector<uint8_t> &key,
                               const bytecask::Bytes &value) {
  std::vector<char> out(key.begin(), key.end());
  for (auto b : value) out.push_back(static_cast<char>(b));
  return out;
}

// The active file is zero-filled ahead of its cursor, so its size does not
// show an append; the engine's counter does.
std::int64_t bytes_written(bytecask::DB &db) {
  return db.stats().at("bytecask.bytes_written");
}

// Commits rows, then damages one record. Its value is kept to show, read
// without the check, that the record on disk is still the one committed.
struct Damaged {
  PluginTestHarness h;
  std::vector<uint8_t> key;
  bytecask::Bytes value;

  Damaged(TableSpec spec, const std::vector<std::vector<int32_t>> &rows)
      : h{std::move(spec)} {
    for (const auto &r : rows) REQUIRE(h.insert_row(r) == 0);
    REQUIRE(h.commit() == 0);
  }

  void damage_row(const std::vector<int32_t> &row) {
    auto k = h.pk_key(row);
    key.assign(k.begin(), k.end());
    damage_crc();
  }

  // The table's n-th entry in secondary index 1.
  void damage_index_entry(int n = 0) {
    auto lo = index_id_prefix(h.table_id(), 1);
    auto it = h.db().keys_from({}, as_view(lo)).begin();
    for (int i = 0; i < n; ++i) ++it;
    key.assign(u8_data(*it), u8_data(*it) + (*it).size());
    damage_crc();
  }

  // Flips the first byte of the record's trailing CRC: every verified read
  // of it fails.
  void damage_crc() {
    REQUIRE(h.db().get({}, as_view(key), value));
    flip(h.path(), record_bytes(key, value),
         std::ssize(key) + std::ssize(value));
    bytecask::Bytes out;
    REQUIRE_THROWS(h.db().get({}, as_view(key), out));
  }

  void check_unchanged() {
    bytecask::Bytes out;
    REQUIRE(h.db().get({.verify_checksums = false}, as_view(key), out));
    CHECK(out == value);
  }
};

// Runs a failing statement, then commits what the transaction holds: had the
// failed read been taken as absent, the commit is where the overwrite lands.
void check_refused_and_nothing_written(Damaged &d, const std::function<int()> &stmt) {
  const auto before = bytes_written(d.h.db());
  CHECK(stmt() == HA_ERR_GENERIC);
  CHECK(d.h.commit() == 0);
  CHECK(bytes_written(d.h.db()) == before);
}

}  // namespace

TEST_CASE("P-READ-1: INSERT whose duplicate check fails to read is refused",
          "[proof][read_errors]") {
  Damaged d(plain_spec(), {{7, 70}});
  d.damage_row({7, 70});
  check_refused_and_nothing_written(d, [&] { return d.h.insert_row({7, 99}); });
  d.check_unchanged();
}

TEST_CASE("P-READ-2: bulk copy whose duplicate check fails to read is refused",
          "[proof][read_errors][bulk]") {
  Damaged d(plain_spec(), {{7, 70}});
  d.damage_row({7, 70});
  d.h.txn().begin_bulk_copy(1 << 20);
  check_refused_and_nothing_written(d, [&] {
    const int rc = d.h.insert_row({7, 99});
    CHECK(d.h.handler().end_bulk_insert() == 0);
    return rc;
  });
  d.check_unchanged();
}

TEST_CASE("P-READ-3: UPDATE onto a key whose duplicate check fails to read is refused",
          "[proof][read_errors][update]") {
  Damaged d(plain_spec(), {{7, 70}, {8, 80}});
  d.damage_row({7, 70});
  check_refused_and_nothing_written(d, [&] { return d.h.update_row({8, 80}, {7, 80}); });
  d.check_unchanged();
}

TEST_CASE("P-READ-4: INSERT whose unique index check fails to read is refused",
          "[proof][read_errors][unique]") {
  Damaged d(indexed_spec(/*unique=*/true), {{7, 70, 0}});
  d.damage_index_entry();
  check_refused_and_nothing_written(d, [&] { return d.h.insert_row({8, 70, 0}); });
  d.check_unchanged();
}

TEST_CASE("P-READ-5: UPDATE whose unique index check fails to read is refused",
          "[proof][read_errors][unique][update]") {
  Damaged d(indexed_spec(/*unique=*/true), {{7, 70, 0}, {8, 80, 0}});
  d.damage_index_entry();
  check_refused_and_nothing_written(d, [&] {
    return d.h.update_row({8, 80, 0}, {8, 70, 0});
  });
  d.check_unchanged();
}

TEST_CASE("P-READ-6: bulk copy whose unique index check fails to read is refused",
          "[proof][read_errors][unique][bulk]") {
  Damaged d(indexed_spec(/*unique=*/true), {{7, 70, 0}});
  d.damage_index_entry();
  d.h.txn().begin_bulk_copy(1 << 20);
  check_refused_and_nothing_written(d, [&] {
    const int rc = d.h.insert_row({8, 70, 0});
    CHECK(d.h.handler().end_bulk_insert() == 0);
    return rc;
  });
  d.check_unchanged();
}

TEST_CASE("P-READ-7: a row an index names but that cannot be read is an error",
          "[proof][read_errors][index]") {
  Damaged d(indexed_spec(/*unique=*/false), {{7, 70, 0}});
  d.damage_row({7, 70, 0});
  std::vector<uchar> buf(64, 0);
  REQUIRE(d.h.handler().index_init(1, true) == 0);
  g_stub_error_log.clear();
  // Not HA_ERR_KEY_NOT_FOUND: an UPDATE or DELETE would skip the row.
  CHECK(d.h.handler().index_first(buf.data()) == HA_ERR_GENERIC);
  // The client sees a generic error, so the log has to name the cause.
  CHECK(logged({"row read failed", "CRC"}));
  (void)d.h.handler().index_end();
}

TEST_CASE("P-READ-8: a duplicate check verifies checksums whatever the setting says",
          "[proof][read_errors][verify]") {
  struct VerifyOff {
    VerifyOff() { g_verify_checksums.store(false); }
    ~VerifyOff() { g_verify_checksums.store(true); }
  } off;
  Damaged d(plain_spec(), {{7, 70}});
  d.key = d.h.pk_key({7, 70});
  REQUIRE(d.h.db().get({}, as_view(d.key), d.value));
  // Damage the key's last byte: read without the check, the record holds
  // another key, so the probe would find 7 absent and write over it.
  flip(d.h.path(), record_bytes(d.key, d.value), std::ssize(d.key) - 1);
  CHECK_FALSE(d.h.db().contains_key({.verify_checksums = false}, as_view(d.key)));
  check_refused_and_nothing_written(d, [&] { return d.h.insert_row({7, 99}); });
}

TEST_CASE("P-READ-9: CHECK TABLE reports an index entry it cannot read as corrupt",
          "[proof][read_errors][check]") {
  // The second entry: a table scan reads one key past the rows, which is the
  // first, and would report the damage before the index is looked at.
  Damaged d(indexed_spec(/*unique=*/false), {{7, 70, 0}, {8, 80, 0}});
  d.damage_index_entry(1);
  CHECK(d.h.handler().check(nullptr, nullptr) == HA_ADMIN_CORRUPT);
}

TEST_CASE("P-READ-10: a row count that startup cannot finish is logged",
          "[proof][read_errors][catalog]") {
  Damaged d(plain_spec(), {{7, 70}, {8, 80}, {9, 90}});
  d.damage_row({8, 80});
  g_stub_error_log.clear();
  // The count only feeds the optimizer: startup goes on without it.
  CHECK(catalog_init(&d.h.db()));
  CHECK(logged({"counting the rows of table test/proof_t", "CRC"}));
  CHECK(d.h.row_counter() < 3);
}

TEST_CASE("P-READ-11: startup refuses a catalog entry it cannot decode",
          "[proof][read_errors][catalog]") {
  PluginTestHarness h{plain_spec()};
  std::vector<std::vector<uint8_t>> keys;
  for (auto name : {"test/newer", "test/cut", "test/keys"}) {
    TableMeta meta{};
    meta.table_id = 900 + static_cast<uint32_t>(keys.size());
    meta.schema_version = 2;
    meta.full_name = normalize_table_name(name);
    REQUIRE(catalog_put_table_meta(&h.db(), meta, name));
    keys.push_back(table_meta_key(name));
  }
  REQUIRE(catalog_init(&h.db()));

  bytecask::Bytes value;
  REQUIRE(h.db().get({}, as_view(keys[0]), value));
  value[4] = std::byte{99};  // schema_version, as a newer plugin would write it
  h.db().put({}, as_view(keys[0]), value);
  REQUIRE(h.db().get({}, as_view(keys[1]), value));
  value.resize(value.size() / 2);
  h.db().put({}, as_view(keys[1]), value);
  REQUIRE(h.db().get({}, as_view(keys[2]), value));
  value.back() = std::byte{99};  // key_format
  h.db().put({}, as_view(keys[2]), value);

  g_stub_error_log.clear();
  CHECK_FALSE(catalog_init(&h.db()));
  CHECK(logged({"catalog entry of table test/newer cannot be decoded"}));
  CHECK(logged({"catalog entry of table test/cut cannot be decoded"}));
  CHECK(logged({"catalog entry of table test/keys cannot be decoded"}));
}

TEST_CASE("P-READ-12: metadata startup could not decode is not stored",
          "[proof][read_errors][catalog]") {
  PluginTestHarness h{plain_spec()};
  TableMeta meta{};
  meta.table_id = 900;
  meta.schema_version = 99;
  meta.full_name = normalize_table_name("test/bad");
  g_stub_error_log.clear();
  CHECK_FALSE(catalog_put_table_meta(&h.db(), meta, "test/bad"));
  CHECK(logged({"metadata of table test/bad cannot be encoded"}));
  CHECK_FALSE(h.db().contains_key({}, as_view(table_meta_key("test/bad"))));
}

TEST_CASE("P-READ-13: a scan that meets an unreadable row is an error",
          "[proof][read_errors][scan]") {
  Damaged d(plain_spec(), {{7, 70}, {8, 80}, {9, 90}});
  d.damage_row({8, 80});
  std::vector<uchar> buf(64, 0);
  g_stub_error_log.clear();
  int rc = d.h.handler().rnd_init(true);
  while (rc == 0) rc = d.h.handler().rnd_next(buf.data());
  (void)d.h.handler().rnd_end();
  // Not HA_ERR_END_OF_FILE, and not an exception, which would end the server.
  CHECK(rc == HA_ERR_GENERIC);
  CHECK(logged({"table scan failed", "CRC"}));
}

TEST_CASE("P-READ-14: a stored row shorter than its table's is an error",
          "[proof][read_errors][scan]") {
  PluginTestHarness h{plain_spec()};
  REQUIRE(h.insert_row({7, 70}) == 0);
  REQUIRE(h.commit() == 0);
  const auto key = h.pk_key({7, 70});
  bytecask::Bytes value;
  REQUIRE(h.db().get({}, as_view(key), value));
  value.resize(value.size() - 1);
  h.db().put({}, as_view(key), value);
  REQUIRE(h.commit() == 0);  // the next statement reads what was just written

  std::vector<uchar> buf(64, 0);
  g_stub_error_log.clear();
  int rc = h.handler().rnd_init(true);
  if (rc == 0) rc = h.handler().rnd_next(buf.data());
  (void)h.handler().rnd_end();
  CHECK(rc == HA_ERR_GENERIC);
  CHECK(logged({"shorter than the table's definition"}));
  CHECK(h.handler().check(nullptr, nullptr) == HA_ADMIN_CORRUPT);
}

TEST_CASE("P-READ-15: an index entry whose row is gone is an error, not the end",
          "[proof][read_errors][index][check]") {
  PluginTestHarness h{indexed_spec(/*unique=*/false)};
  REQUIRE(h.insert_row({7, 70, 0}) == 0);
  REQUIRE(h.insert_row({8, 80, 0}) == 0);
  REQUIRE(h.commit() == 0);
  REQUIRE(h.handler().check(nullptr, nullptr) == HA_ADMIN_OK);
  (void)h.db().del({}, as_view(h.pk_key({7, 70, 0})));
  REQUIRE(h.commit() == 0);  // the next statement reads what was just deleted

  std::vector<uchar> buf(64, 0);
  REQUIRE(h.handler().index_init(1, true) == 0);
  g_stub_error_log.clear();
  // HA_ERR_KEY_NOT_FOUND would end the scan with row 8 unread.
  CHECK(h.handler().index_first(buf.data()) == HA_ERR_GENERIC);
  CHECK(logged({"names a row that does not exist"}));
  (void)h.handler().index_end();
  CHECK(h.handler().check(nullptr, nullptr) == HA_ADMIN_CORRUPT);
}

TEST_CASE("P-READ-16: a table opened by another definition is refused",
          "[proof][read_errors][catalog]") {
  // As after an ALTER that changed the definition and left the rows.
  PluginTestHarness h{indexed_spec(/*unique=*/false)};
  TableMeta meta;
  REQUIRE(catalog_copy_meta(h.table_id(), meta));
  SECTION("a column") { meta.columns[1].field_length = 8; }
  SECTION("an index") { meta.indexes.clear(); }
  SECTION("the row length") { ++meta.reclength; }
  REQUIRE(catalog_put_table_meta(&h.db(), meta, "./test/proof_t"));
  g_stub_error_log.clear();
  CHECK(h.handler().open("./test/proof_t", 0, 0) ==
        HA_ERR_INCOMPATIBLE_DEFINITION);
  CHECK(logged({"./test/proof_t is refused"}));
}

TEST_CASE("P-READ-17: CHECK TABLE finds a row stored under another key",
          "[proof][read_errors][check]") {
  PluginTestHarness h{plain_spec()};
  REQUIRE(h.insert_row({7, 70}) == 0);
  REQUIRE(h.commit() == 0);
  bytecask::Bytes value;
  REQUIRE(h.db().get({}, as_view(h.pk_key({7, 70})), value));
  h.db().put({}, as_view(h.pk_key({8, 70})), value);
  REQUIRE(h.commit() == 0);
  g_stub_error_log.clear();
  CHECK(h.handler().check(nullptr, nullptr) == HA_ADMIN_CORRUPT);
  CHECK(logged({"stored under another primary key"}));
}
