// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Text arrays apart from any plan (docs/arrays_design.md): the array sort
// key against a comparison of the elements, and a varchar(n)[]'s cut and
// check.

#include <catch2/catch_test_macros.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

import bytecask.sql.text;

using bytecask::sql::text_array_cut;
using bytecask::sql::text_array_elements;
using bytecask::sql::text_array_in;
using bytecask::sql::text_array_out;
using bytecask::sql::text_array_sort_key;
using bytecask::sql::text_array_sort_key_bound;
using bytecask::sql::text_array_too_long;

namespace {

using Elements = std::vector<std::optional<std::string>>;

auto key_of(std::string_view text) -> std::vector<std::byte> {
  std::vector<std::byte> out(text_array_sort_key_bound(text.size()));
  auto n = text_array_sort_key(text, out);
  REQUIRE(n.has_value());
  REQUIRE(*n <= out.size());
  out.resize(*n);
  return out;
}

// array_cmp of text under COLLATE "C": by element, a NULL above every other
// value and equal to a NULL, a prefix first.
auto compared(const Elements& a, const Elements& b) -> std::strong_ordering {
  for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
    if (!a[i] || !b[i]) {
      if (a[i].has_value() == b[i].has_value()) continue;
      return a[i] ? std::strong_ordering::less : std::strong_ordering::greater;
    }
    if (auto c = a[i]->compare(*b[i]); c != 0) return c <=> 0;
  }
  return a.size() <=> b.size();
}

}  // namespace

TEST_CASE("text array sort key: its bytes, and NULL apart from the string NULL", "[sql][array]") {
  auto bytes = [](std::initializer_list<int> v) {
    std::vector<std::byte> out;
    for (auto b : v) out.push_back(static_cast<std::byte>(b));
    return out;
  };
  CHECK(key_of("{}") == bytes({0x10}));
  CHECK(key_of("{a}") == bytes({0x20, 'a', 0, 0x10}));
  CHECK(key_of("{NULL}") == bytes({0x30, 0x10}));
  CHECK(key_of("{\"NULL\"}") == bytes({0x20, 'N', 'U', 'L', 'L', 0, 0x10}));
  CHECK(key_of("{\"\",NULL,\"a,\\\"\\\\b\"}") == bytes({0x20, 0, 0x30, 0x20, 'a', ',', '"', '\\', 'b', 0, 0x10}));
}

TEST_CASE("text array sort key: text that is no array_out text has none", "[sql][array]") {
  std::vector<std::byte> out(64);
  for (const auto* text : {"", "{", "a}", "{a", "{\"a}", "{\"a\\", "{\"a\\\"}", "{\"a\"b}", "{a}x"}) {
    INFO(text);
    CHECK_FALSE(text_array_sort_key(text, out).has_value());
  }
}

TEST_CASE("text array sort key: memcmp of two is the order of their elements", "[sql][array]") {
  std::mt19937 rng{20261225};
  // Few characters, so that arrays share prefixes: the ones array_out quotes
  // or escapes, the smallest and the largest bytes text holds.
  const std::vector<std::string> pieces{"a", "b", ",", "\"", "\\", "{", "}", " ", "NULL", "\x01", "\x10", "0", "\xc3\xa9", "\xf4\x8f\xbf\xbf"};
  auto pick = [&](std::size_t n) { return std::uniform_int_distribution<std::size_t>{0, n - 1}(rng); };
  auto random = [&] {
    Elements out(pick(4));
    for (auto& e : out) {
      if (pick(4) == 0) continue;
      e.emplace();
      for (auto n = pick(3); n > 0; --n) *e += pieces[pick(pieces.size())];
    }
    return out;
  };
  for (int round = 0; round < 20'000; ++round) {
    auto a = random();
    auto b = random();
    auto ta = text_array_out(a);
    auto tb = text_array_out(b);
    INFO(ta << " " << tb);
    REQUIRE(text_array_elements(ta) == a);
    REQUIRE((key_of(ta) <=> key_of(tb)) == compared(a, b));
  }
}

TEST_CASE("text array of varchar(n): a cast cuts each element, an assignment refuses a longer one", "[sql][array]") {
  CHECK(text_array_cut("{abc, \"\xc3\xa9xy\", NULL, z}", 2) == "{ab,\xc3\xa9x,NULL,z}");
  CHECK(text_array_cut("{abc}", 0) == "{abc}");
  CHECK(text_array_too_long("{ab,\xc3\xa9x,NULL}", 2) == std::nullopt);
  CHECK(text_array_too_long("{abc}", 2) == "value too long for type character varying(2)");
  CHECK(text_array_too_long("{abc}", 0) == std::nullopt);
  CHECK(text_array_in(" { a , \"b\" } ", 1) == "{a,b}");
}
