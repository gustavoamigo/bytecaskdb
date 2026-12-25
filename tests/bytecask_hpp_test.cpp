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
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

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
}
