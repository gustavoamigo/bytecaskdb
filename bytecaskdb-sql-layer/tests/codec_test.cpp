// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Property tests for the key codec and the row format
// (docs/types_design.md): encode then decode gives the value back,
// memcmp order on encoded keys is the typed order, for every part type and
// integer width, ASC and DESC, with nulls first; every column type takes its
// declared width in a row and round-trips at its range's edges; and a row
// shorter than its layout reads the columns it predates as null, in both
// directions.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

import bytecask.sql.row_codec;

using namespace bytecask::sql;

namespace {

using OptI64 = std::optional<std::int64_t>;
using OptF64 = std::optional<double>;
using OptBool = std::optional<bool>;
using OptBytes = std::optional<Bytes>;
using Elements = std::vector<std::optional<std::string>>;  // an array's

constexpr auto kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr auto kInf = std::numeric_limits<double>::infinity();

auto random_i64(std::mt19937_64& rng) -> std::int64_t {
  // Mix the edges in: they are where a sign flip goes wrong.
  switch (rng() % 8) {
    case 0: return std::numeric_limits<std::int64_t>::min();
    case 1: return std::numeric_limits<std::int64_t>::max();
    case 2: return 0;
    case 3: return -1;
    case 4: return static_cast<std::int64_t>(rng() % 200) - 100;
    default: return static_cast<std::int64_t>(rng());
  }
}

auto random_f64(std::mt19937_64& rng) -> double {
  switch (rng() % 12) {
    case 0: return 0.0;
    case 1: return -0.0;
    case 2: return kInf;
    case 3: return -kInf;
    case 4: return kNaN;
    case 5: return -kNaN;  // the sign bit set: must encode as the one NaN
    case 6: return std::numeric_limits<double>::denorm_min();
    case 7: return -std::numeric_limits<double>::max();
    case 8: return static_cast<double>(static_cast<std::int64_t>(rng() % 2000) - 1000) / 8;
    default: {
      auto d = std::bit_cast<double>(rng());
      return d != d ? 1.5 : d;  // a random bit pattern that is NaN was case 4
    }
  }
}

auto random_bytes(std::mt19937_64& rng) -> Bytes {
  Bytes b(rng() % 6);
  // A small alphabet with 0x00 and 0xFF makes prefixes, escapes and ties common.
  constexpr std::array<std::uint8_t, 4> kAlphabet{0x00, 0x01, 0xFE, 0xFF};
  for (auto& x : b) x = std::byte{kAlphabet[rng() % kAlphabet.size()]};
  return b;
}

// SQL's order on doubles: NaN equals NaN and is above everything; -0.0 is 0.0.
auto f64_order(double a, double b) -> std::strong_ordering {
  auto a_nan = a != a;
  auto b_nan = b != b;
  if (a_nan || b_nan) return a_nan <=> b_nan;
  if (a < b) return std::strong_ordering::less;
  if (a > b) return std::strong_ordering::greater;
  return std::strong_ordering::equal;
}

auto bytes_order(const Bytes& a, const Bytes& b) -> std::strong_ordering {
  return std::lexicographical_compare_three_way(
      a.begin(), a.end(), b.begin(), b.end(),
      [](std::byte x, std::byte y) { return std::to_integer<int>(x) <=> std::to_integer<int>(y); });
}

// PostgreSQL's array order: element by element, a NULL one last, a prefix first.
auto array_order(const Elements& a, const Elements& b) -> std::strong_ordering {
  for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    if (!a[i] || !b[i]) {
      if (a[i].has_value() != b[i].has_value()) return b[i].has_value() <=> a[i].has_value();
      continue;
    }
    const auto o = a[i]->compare(*b[i]) <=> 0;  // by char_traits<char>, bytes unsigned
    if (std::is_neq(o)) return o;
  }
  return a.size() <=> b.size();
}

// An array as array_out text with every element quoted.
auto quoted_array(const Elements& elements) -> std::string {
  std::string out = "{";
  for (const auto& e : elements) {
    if (out.size() > 1) out += ',';
    if (!e) {
      out += "NULL";
      continue;
    }
    out += '"';
    for (auto c : *e) out += (c == '"' || c == '\\' ? "\\" : "") + std::string{c};
    out += '"';
  }
  return out + "}";
}

// Nulls first, then by value: the order an ASC part must reproduce.
template <typename T>
auto typed_order(const std::optional<T>& a, const std::optional<T>& b) -> std::strong_ordering {
  if (!a || !b) return a.has_value() <=> b.has_value();
  if constexpr (std::is_same_v<T, Bytes>) {
    return bytes_order(*a, *b);
  } else if constexpr (std::is_same_v<T, double>) {
    return f64_order(*a, *b);
  } else if constexpr (std::is_same_v<T, Elements>) {
    return array_order(*a, *b);
  } else {
    return *a <=> *b;
  }
}

auto reversed(std::strong_ordering o) -> std::strong_ordering {
  return o == std::strong_ordering::less ? std::strong_ordering::greater
                                         : o == std::strong_ordering::greater ? std::strong_ordering::less
                                                                              : o;
}

auto memcmp_order(const Bytes& a, const Bytes& b) -> std::strong_ordering {
  auto n = std::min(a.size(), b.size());
  auto r = n == 0 ? 0 : std::memcmp(a.data(), b.data(), n);
  if (r != 0) return r <=> 0;
  return a.size() <=> b.size();
}

template <typename T>
void put(Bytes& out, const std::optional<T>& v, KeyPart part) {
  if (!v) {
    key_put_null(out, part);
  } else if constexpr (std::is_same_v<T, std::int64_t>) {
    CHECK(key_put_i64(out, *v, part));
  } else if constexpr (std::is_same_v<T, double>) {
    key_put_f64(out, *v, part);
  } else if constexpr (std::is_same_v<T, bool>) {
    key_put_bool(out, *v, part);
  } else if constexpr (std::is_same_v<T, Elements>) {
    CHECK(key_put_text_array(out, quoted_array(*v), part));
  } else {
    key_put_bytes(out, *v, part);
  }
}

template <typename T>
auto read(KeyReader& r, KeyPart part) -> std::optional<T> {
  if constexpr (std::is_same_v<T, std::int64_t>) {
    return r.read_i64(part);
  } else if constexpr (std::is_same_v<T, double>) {
    return r.read_f64(part);
  } else if constexpr (std::is_same_v<T, bool>) {
    return r.read_bool(part);
  } else if constexpr (std::is_same_v<T, Elements>) {
    return r.read_text_array(part);
  } else {
    return r.read_bytes(part);
  }
}

// What decoding gives back: the canonical value of equal values.
auto canonical(double v) -> double { return v != v ? kNaN : v == 0.0 ? 0.0 : v; }

constexpr std::array<KeyPart, 4> kI64Parts{{{PhysType::I64, false, false},
                                            {PhysType::I64, true, false},
                                            {PhysType::I64, false, true},
                                            {PhysType::I64, true, true}}};

auto with_type(KeyPart p, PhysType t) -> KeyPart { return {t, p.nullable, p.desc}; }

// Encodes one part after a prefix, checks the typed order of two values
// against memcmp order on their keys, and the round trip of each.
template <typename T, typename Gen>
void check_single_part(PhysType type, Gen gen, std::uint64_t seed) {
  std::mt19937_64 rng{seed};
  for (int i = 0; i < 3000; ++i) {
    auto part = with_type(kI64Parts[rng() % 4], type);
    auto maybe = [&]() -> std::optional<T> {
      if (part.nullable && rng() % 4 == 0) return std::nullopt;
      return gen(rng);
    };
    auto a = maybe();
    auto b = maybe();
    Bytes ka, kb;
    key_put_prefix(ka, kNsIndex, 9);
    key_put_prefix(kb, kNsIndex, 9);
    put(ka, a, part);
    put(kb, b, part);
    auto want = typed_order(a, b);
    if (part.desc) want = reversed(want);
    CHECK(memcmp_order(ka, kb) == want);

    KeyReader r{ka, kKeyPrefixBytes};
    auto got = read<T>(r, part);
    CHECK(r.ok());
    CHECK(r.at_end());
    CHECK(r.last_was_null() == !a);
    if constexpr (std::is_same_v<T, double>) {
      if (a) {
        REQUIRE(got);
        CHECK(std::bit_cast<std::uint64_t>(*got) == std::bit_cast<std::uint64_t>(canonical(*a)));
      } else {
        CHECK_FALSE(got);
      }
    } else {
      CHECK(got == a);
    }
  }
}

struct Composite {
  OptBytes name;  // nullable bytes, DESC
  std::int64_t id;  // non-nullable i64
  OptF64 score;  // nullable f64
  OptBool flag;  // nullable bool
};

constexpr KeyPart kNamePart{PhysType::Bytes, true, true};
constexpr KeyPart kIdPart{PhysType::I64, false, false};
constexpr KeyPart kScorePart{PhysType::F64, true, false};
constexpr KeyPart kFlagPart{PhysType::Bool, true, false};

auto encode(const Composite& c) -> Bytes {
  Bytes k;
  key_put_prefix(k, kNsIndex, 7);
  put(k, c.name, kNamePart);
  CHECK(key_put_i64(k, c.id, kIdPart));
  put(k, c.score, kScorePart);
  put(k, c.flag, kFlagPart);
  return k;
}

auto composite_order(const Composite& a, const Composite& b) -> std::strong_ordering {
  auto o = reversed(typed_order(a.name, b.name));
  if (std::is_neq(o)) return o;
  o = a.id <=> b.id;
  if (std::is_neq(o)) return o;
  o = typed_order(a.score, b.score);
  if (std::is_neq(o)) return o;
  return typed_order(a.flag, b.flag);
}

auto random_composite(std::mt19937_64& rng) -> Composite {
  return {rng() % 4 == 0 ? std::nullopt : OptBytes{random_bytes(rng)}, random_i64(rng) % 4,
          rng() % 4 == 0 ? std::nullopt : OptF64{random_f64(rng)},
          rng() % 4 == 0 ? std::nullopt : OptBool{rng() % 2 == 0}};
}

}  // namespace

TEST_CASE("key codec: i64 parts order and round-trip, ASC and DESC, with and without a marker", "[sql][codec]") {
  check_single_part<std::int64_t>(PhysType::I64, random_i64, 42);
}

TEST_CASE("key codec: f64 parts order as SQL does, -0.0 and NaN canonical", "[sql][codec]") {
  check_single_part<double>(PhysType::F64, random_f64, 43);
  // NaN above +inf, whatever its sign bit; -0.0 equal to 0.0.
  Bytes nan, neg_nan, inf, zero, neg_zero;
  key_put_f64(nan, kNaN, {PhysType::F64});
  key_put_f64(neg_nan, -kNaN, {PhysType::F64});
  key_put_f64(inf, kInf, {PhysType::F64});
  key_put_f64(zero, 0.0, {PhysType::F64});
  key_put_f64(neg_zero, -0.0, {PhysType::F64});
  CHECK(nan == neg_nan);
  CHECK(memcmp_order(inf, nan) == std::strong_ordering::less);
  CHECK(zero == neg_zero);
}

TEST_CASE("key codec: bool parts order false before true", "[sql][codec]") {
  check_single_part<bool>(PhysType::Bool, [](std::mt19937_64& rng) { return rng() % 2 == 0; }, 44);
}

TEST_CASE("key codec: bytes parts order by value, a prefix first", "[sql][codec]") {
  check_single_part<Bytes>(PhysType::Bytes, random_bytes, 45);
  // The terminator sorts below an escape whatever follows the part: "a" then
  // an i64 of all 0xFF bytes still sorts before "a\0" then anything.
  Bytes a, a0;
  key_put_bytes(a, Bytes{std::byte{'a'}}, {PhysType::Bytes});
  CHECK(key_put_i64(a, -1, {PhysType::I64}));  // 0x7F 0xFF… after the sign flip
  key_put_bytes(a0, Bytes{std::byte{'a'}, std::byte{0}}, {PhysType::Bytes});
  CHECK(key_put_i64(a0, std::numeric_limits<std::int64_t>::min(), {PhysType::I64}));
  CHECK(memcmp_order(a, a0) == std::strong_ordering::less);
}

TEST_CASE("key codec: array parts order by element, a NULL last, and round-trip", "[sql][codec][array]") {
  check_single_part<Elements>(PhysType::TextArray, [](std::mt19937_64& rng) {
    static constexpr std::array<std::string_view, 9> kElements{"", "a", "ab", "b", "\x01", "\x10", "0", "\xff", "q\"\\,"};
    Elements out(rng() % 4);
    for (auto& e : out) {
      if (rng() % 4 != 0) e = kElements[rng() % kElements.size()];
    }
    return out;
  }, 46);
  // The end sorts below an element's tag whatever part follows it.
  Bytes a, ab;
  CHECK(key_put_text_array(a, "{a}", {PhysType::TextArray}));
  CHECK(key_put_i64(a, -1, {PhysType::I64}));
  CHECK(key_put_text_array(ab, "{a,\"\"}", {PhysType::TextArray}));
  CHECK(key_put_i64(ab, std::numeric_limits<std::int64_t>::min(), {PhysType::I64}));
  CHECK(memcmp_order(a, ab) == std::strong_ordering::less);
  // Elements are counted by their tags, not by bytes of theirs that are alike.
  for (const KeyPart part : {KeyPart{PhysType::TextArray}, KeyPart{PhysType::TextArray, true, true}}) {
    for (const auto& [text, n] : {std::pair{"{}", 0u}, {"{0000}", 1u}, {"{\" 0\",NULL,\"\",\x10}", 4u}}) {
      INFO(text);
      Bytes key;
      CHECK(key_put_text_array(key, text, part));
      CHECK(KeyReader{key}.count_text_array(part) == n);
    }
  }
  // Text that is no array's writes nothing.
  Bytes none{std::byte{7}};
  CHECK_FALSE(key_put_text_array(none, "{a", {PhysType::TextArray, true, true}));
  CHECK(none == Bytes{std::byte{7}});
}

TEST_CASE("key codec: composite keys order part by part, nulls first (last under DESC)", "[sql][codec]") {
  std::mt19937_64 rng{7};
  for (int i = 0; i < 5000; ++i) {
    auto a = random_composite(rng);
    auto b = random_composite(rng);
    if (rng() % 2 == 0) b.name = a.name;  // ties on the leading parts
    if (rng() % 2 == 0) b.id = a.id;
    if (rng() % 2 == 0) b.score = a.score;
    CHECK(memcmp_order(encode(a), encode(b)) == composite_order(a, b));

    // Every part reads back, and skip() steps over each type.
    auto k = encode(a);
    KeyReader r{k, kKeyPrefixBytes};
    CHECK(r.read_bytes(kNamePart) == a.name);
    CHECK(r.read_i64(kIdPart) == a.id);
    auto score = r.read_f64(kScorePart);
    CHECK(score.has_value() == a.score.has_value());
    if (score) CHECK(std::bit_cast<std::uint64_t>(*score) == std::bit_cast<std::uint64_t>(canonical(*a.score)));
    CHECK(r.read_bool(kFlagPart) == a.flag);
    CHECK(r.ok());
    CHECK(r.at_end());

    KeyReader s{k, kKeyPrefixBytes};
    CHECK(s.skip(kNamePart));
    CHECK(s.skip(kIdPart));
    auto after_id = s.pos();
    CHECK(s.skip(kScorePart));
    CHECK(s.skip(kFlagPart));
    CHECK(s.at_end());
    KeyReader t{k, after_id};
    CHECK(t.read_f64(kScorePart).has_value() == a.score.has_value());
  }
}

TEST_CASE("key codec: a prefix's successor bounds every key under it", "[sql][codec]") {
  std::mt19937_64 rng{3};
  for (int i = 0; i < 1000; ++i) {
    auto a = random_composite(rng);
    Bytes prefix;
    key_put_prefix(prefix, kNsIndex, 7);
    put(prefix, a.name, kNamePart);
    CHECK(key_put_i64(prefix, a.id, kIdPart));
    auto full = encode(a);
    auto succ = key_successor(prefix);
    CHECK(memcmp_order(prefix, full) != std::strong_ordering::greater);
    CHECK(memcmp_order(full, succ) == std::strong_ordering::less);
  }
  CHECK(key_successor(Bytes{std::byte{0x01}, std::byte{0xFF}}) == Bytes{std::byte{0x02}});
  CHECK(key_successor(Bytes{std::byte{0xFF}}).empty());
}

TEST_CASE("key codec: malformed keys are reported, not over-read", "[sql][codec]") {
  // Every part type, cut at every byte.
  for (auto part : {KeyPart{PhysType::I64, true, false}, KeyPart{PhysType::I64, true, true, 2},
                    KeyPart{PhysType::I64, false, false, 4}, KeyPart{PhysType::F64, true, true},
                    KeyPart{PhysType::F64, true, false, 4},
                    KeyPart{PhysType::Bool, true, false}, KeyPart{PhysType::Bytes, true, true},
                    KeyPart{PhysType::Bytes, false, false}, KeyPart{PhysType::TextArray, true, true},
                    KeyPart{PhysType::TextArray, false, false}}) {
    Bytes k;
    switch (part.type) {
      case PhysType::I64: CHECK(key_put_i64(k, -5, part)); break;
      case PhysType::F64: key_put_f64(k, -2.5, part); break;
      case PhysType::Bool: key_put_bool(k, true, part); break;
      case PhysType::Bytes: key_put_bytes(k, Bytes{std::byte{1}, std::byte{0}, std::byte{2}}, part); break;
      case PhysType::Num: FAIL("no key part is a NUMERIC"); break;
      case PhysType::Jsonb: FAIL("no key part is a jsonb"); break;
      case PhysType::TextArray: CHECK(key_put_text_array(k, "{a,NULL,\"\"}", part)); break;
      case PhysType::TsVector:
      case PhysType::TsQuery: FAIL("no key part is a search value"); break;
    }
    for (std::size_t n = 0; n < k.size(); ++n) {
      KeyReader r{BytesView{k}.first(n)};
      CHECK_FALSE(r.skip(part));
      CHECK_FALSE(r.ok());
    }
    KeyReader whole{k};
    CHECK(whole.skip(part));
    CHECK(whole.at_end());
  }
  Bytes bad_marker{std::byte{0x07}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
                   std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
  KeyReader r{bad_marker};
  CHECK_FALSE(r.read_i64({PhysType::I64, true}).has_value());
  CHECK_FALSE(r.ok());
  CHECK_FALSE(r.read_i64({PhysType::I64, false}).has_value());  // sticky

  Bytes bad_escape{std::byte{'a'}, std::byte{0}, std::byte{7}, std::byte{0}, std::byte{0}};
  KeyReader e{bad_escape};
  CHECK_FALSE(e.read_bytes({PhysType::Bytes}).has_value());
  CHECK_FALSE(e.ok());

  Bytes bad_bool{std::byte{2}};
  KeyReader b{bad_bool};
  CHECK_FALSE(b.read_bool({PhysType::Bool}).has_value());
  CHECK_FALSE(b.ok());

  // A part of a width no layout has reads nothing, whatever the key holds.
  Bytes eight(8, std::byte{0x80});
  KeyReader w3{eight};
  CHECK_FALSE(w3.read_i64({PhysType::I64, false, false, 3}).has_value());
  CHECK_FALSE(w3.ok());
  KeyReader f2{eight};
  CHECK_FALSE(f2.read_f64({PhysType::F64, false, false, 2}).has_value());
  CHECK_FALSE(f2.ok());
  // Nor is one written: an F64 part of such a width is a bug in its builder.
  Bytes none;
  CHECK_THROWS_AS(key_put_f64(none, 1.0, {PhysType::F64, false, false, 2}), std::invalid_argument);
}

TEST_CASE("row format: every physical type round-trips, null or not", "[sql][codec]") {
  const std::array<ColumnDef, 6> defs{{
      {0, plain_sql_type(PhysType::I64), false},
      {1, plain_sql_type(PhysType::Bytes), true},
      {2, plain_sql_type(PhysType::I64), true},
      {3, plain_sql_type(PhysType::F64), true},
      {4, plain_sql_type(PhysType::Bool), true},
      {5, plain_sql_type(PhysType::Bytes), true},
  }};
  auto layout = make_layout(defs);
  CHECK(layout.bitmap_bytes == 3);  // 6 ids and 16 to spare
  CHECK(layout.fixed_start == kRowHeaderBytes + 3);
  CHECK(layout.fixed_end == layout.fixed_start + 8 + 8 + 8 + 1);  // two BIGINTs, a DOUBLE, a BOOLEAN
  CHECK(layout.nvar == 2);
  CHECK(layout.find(1)->pos == 0);
  CHECK(layout.find(5)->pos == 1);

  std::mt19937_64 rng{11};
  for (int i = 0; i < 2000; ++i) {
    RowWriter w{layout};
    CHECK(w.missing_required() == std::optional<std::uint32_t>{0});
    auto id = random_i64(rng);
    auto name = rng() % 3 == 0 ? std::nullopt : OptBytes{random_bytes(rng)};
    auto qty = rng() % 3 == 0 ? std::nullopt : OptI64{random_i64(rng)};
    auto score = rng() % 3 == 0 ? std::nullopt : OptF64{random_f64(rng)};
    auto flag = rng() % 3 == 0 ? std::nullopt : OptBool{rng() % 2 == 0};
    auto blob = rng() % 3 == 0 ? std::nullopt : OptBytes{random_bytes(rng)};
    REQUIRE(w.set_i64(0, id));
    if (name) REQUIRE(w.set_bytes(1, *name));
    if (qty) REQUIRE(w.set_i64(2, *qty));
    if (score) REQUIRE(w.set_f64(3, *score));
    if (flag) REQUIRE(w.set_bool(4, *flag));
    if (blob) REQUIRE(w.set_bytes(5, *blob));
    CHECK_FALSE(w.missing_required().has_value());
    Bytes row;
    REQUIRE(w.finish(row));
    REQUIRE(row_valid(row));
    CHECK(row_generation(row) == 1);

    CHECK_FALSE((row_column(row, *layout.find(0)).state == ColumnState::Absent));
    CHECK(row_column(row, *layout.find(0)).i64() == id);
    CHECK((row_column(row, *layout.find(1)).state == ColumnState::Absent) == !name);
    if (name) {
      auto v = row_column(row, *layout.find(1));
      REQUIRE(v.state == ColumnState::Value);
      CHECK(Bytes(v.bytes.begin(), v.bytes.end()) == *name);
    }
    CHECK((row_column(row, *layout.find(2)).state == ColumnState::Absent) == !qty);
    CHECK(row_column(row, *layout.find(2)).i64() == qty.value_or(0));  // an absent fixed column reads as zero
    CHECK((row_column(row, *layout.find(3)).state == ColumnState::Absent) == !score);
    auto got_score = row_column(row, *layout.find(3));
    REQUIRE(got_score.state != ColumnState::Malformed);
    CHECK(std::bit_cast<std::uint64_t>(got_score.f64()) == std::bit_cast<std::uint64_t>(score.value_or(0.0)));
    CHECK((row_column(row, *layout.find(4)).state == ColumnState::Absent) == !flag);
    CHECK(row_column(row, *layout.find(4)).boolean() == flag.value_or(false));
    CHECK((row_column(row, *layout.find(5)).state == ColumnState::Absent) == !blob);
    if (blob) {
      auto v = row_column(row, *layout.find(5));
      REQUIRE(v.state == ColumnState::Value);
      CHECK(Bytes(v.bytes.begin(), v.bytes.end()) == *blob);
    }

    RowWriter copy{layout};
    REQUIRE(copy.copy_from(row));
    Bytes again;
    REQUIRE(copy.finish(again));
    CHECK(again == row);
  }
  // The type is checked on set.
  RowWriter w{layout};
  CHECK_FALSE(w.set_f64(0, 1.0));
  CHECK_FALSE(w.set_bytes(2, Bytes{}));
  CHECK_FALSE(w.set_i64(1, 1));
  CHECK_FALSE(w.set_bool(3, true));
  CHECK_FALSE(w.set_i64(9, 1));
  CHECK_FALSE(w.set_null(9));
}

TEST_CASE("row format: a row shorter than the layout reads as null, in both directions", "[sql][codec]") {
  const std::array<ColumnDef, 2> old_defs{{{0, plain_sql_type(PhysType::I64), false}, {1, plain_sql_type(PhysType::Bytes), true}}};
  auto old_layout = make_layout(old_defs);
  RowWriter w{old_layout};
  REQUIRE(w.set_i64(0, 5));
  REQUIRE(w.set_bytes(1, Bytes{std::byte{'a'}}));
  Bytes old_row;
  REQUIRE(w.finish(old_row));

  // ADD COLUMN, three times: a fixed column, a variable one, a fixed one,
  // after the row was written. Existing positions do not move.
  auto new_layout = old_layout;
  const std::array<ColumnDef, 3> added{
      {{2, plain_sql_type(PhysType::I64), true}, {3, plain_sql_type(PhysType::Bytes), true}, {4, plain_sql_type(PhysType::Bool), true}}};
  REQUIRE(append_columns(new_layout, added));
  CHECK(new_layout.find(0)->pos == old_layout.find(0)->pos);
  CHECK(new_layout.find(1)->pos == old_layout.find(1)->pos);
  CHECK(new_layout.find(2)->pos == old_layout.fixed_end);
  CHECK(new_layout.find(3)->pos == 1);
  CHECK(new_layout.find(4)->pos == old_layout.fixed_end + 8);  // after the BIGINT

  // The newer layout reads the old row: the known columns, null for the rest.
  CHECK(row_column(old_row, *new_layout.find(0)).i64() == 5);
  CHECK_FALSE((row_column(old_row, *new_layout.find(1)).state == ColumnState::Absent));
  CHECK((row_column(old_row, *new_layout.find(2)).state == ColumnState::Absent));
  CHECK(row_column(old_row, *new_layout.find(2)).i64() == 0);
  CHECK((row_column(old_row, *new_layout.find(3)).state == ColumnState::Absent));
  CHECK(row_column(old_row, *new_layout.find(3)).bytes.empty());
  CHECK((row_column(old_row, *new_layout.find(4)).state == ColumnState::Absent));
  CHECK(row_column(old_row, *new_layout.find(4)).boolean() == false);

  // The old row with a present bit for a column it predates is damaged: the
  // column lies outside the row, so it is Malformed, never 0 or empty, and
  // a copy of the row is refused.
  for (std::uint32_t id : {2u, 3u}) {
    auto damaged = old_row;
    damaged[kRowHeaderBytes + id / 8] |= std::byte{1} << (id % 8);
    CHECK(row_column(damaged, *new_layout.find(id)).state == ColumnState::Malformed);
    CHECK(row_column(damaged, *new_layout.find(0)).i64() == 5);  // the others still read
    RowWriter cw{new_layout};
    CHECK_FALSE(cw.copy_from(damaged));
  }

  // And the reverse: an old reader ignores what a new row added, and finds
  // its variable column though the fixed region grew.
  RowWriter nw{new_layout};
  REQUIRE(nw.set_i64(0, 9));
  REQUIRE(nw.set_bytes(1, Bytes{std::byte{'b'}}));
  REQUIRE(nw.set_i64(2, 10));
  REQUIRE(nw.set_bytes(3, Bytes{std::byte{'z'}}));
  REQUIRE(nw.set_bool(4, true));
  Bytes new_row;
  REQUIRE(nw.finish(new_row));
  CHECK(row_column(new_row, *old_layout.find(0)).i64() == 9);
  CHECK_FALSE((row_column(new_row, *old_layout.find(1)).state == ColumnState::Absent));
  auto v = row_column(new_row, *old_layout.find(1));
  REQUIRE(v.state == ColumnState::Value);
  CHECK(Bytes(v.bytes.begin(), v.bytes.end()) == Bytes{std::byte{'b'}});

  // A new-layout copy of the old row carries the old values and nulls.
  RowWriter copy{new_layout};
  REQUIRE(copy.copy_from(old_row));
  Bytes copied;
  REQUIRE(copy.finish(copied));
  CHECK(row_column(copied, *new_layout.find(0)).i64() == 5);
  CHECK((row_column(copied, *new_layout.find(2)).state == ColumnState::Absent));
  CHECK((row_column(copied, *new_layout.find(4)).state == ColumnState::Absent));

  // A writer that already holds values, as bc_row_begin's defaults, keeps
  // none of them for a column the copied row lacks: the row it finishes is
  // the same, byte for byte, with no default's bytes under a clear bit.
  RowWriter prefilled{new_layout};
  REQUIRE(prefilled.set_i64(2, 77));
  REQUIRE(prefilled.set_bytes(3, Bytes(1000, std::byte{'d'})));
  REQUIRE(prefilled.set_bool(4, true));
  REQUIRE(prefilled.copy_from(old_row));
  Bytes from_prefilled;
  REQUIRE(prefilled.finish(from_prefilled));
  CHECK(from_prefilled == copied);
  CHECK(from_prefilled.size() < 1000);

  // A value set and then set null, as bc_row_begin's DEFAULT then
  // bc_row_set_null: the row carries neither its bytes nor its word.
  RowWriter nulled{new_layout};
  REQUIRE(nulled.set_i64(0, 5));
  REQUIRE(nulled.set_bytes(3, Bytes(1000, std::byte{'d'})));
  REQUIRE(nulled.set_i64(2, 77));
  REQUIRE(nulled.set_null(3));
  REQUIRE(nulled.set_null(2));
  Bytes nulled_row;
  REQUIRE(nulled.finish(nulled_row));
  // The same bytes as a row that never set them.
  RowWriter reference{new_layout};
  REQUIRE(reference.set_i64(0, 5));
  Bytes reference_row;
  REQUIRE(reference.finish(reference_row));
  CHECK(nulled_row == reference_row);

  // One writer, two rows: the second lacks a column the first had, and
  // carries none of it.
  RowWriter reused{new_layout};
  RowWriter full{new_layout};
  REQUIRE(full.set_i64(0, 1));
  REQUIRE(full.set_bytes(1, Bytes{std::byte{'a'}}));
  REQUIRE(full.set_i64(2, 2));
  REQUIRE(full.set_bytes(3, Bytes(1000, std::byte{'z'})));
  Bytes full_row;
  REQUIRE(full.finish(full_row));
  REQUIRE(reused.copy_from(full_row));
  Bytes first;
  REQUIRE(reused.finish(first));
  CHECK(first == full_row);
  REQUIRE(reused.copy_from(old_row));
  Bytes second;
  REQUIRE(reused.finish(second));
  CHECK(second == copied);
}

TEST_CASE("row format: the bitmap is sized at create and has a ceiling", "[sql][codec]") {
  std::vector<ColumnDef> defs;
  for (std::uint32_t i = 0; i < 48; ++i) defs.emplace_back(i, plain_sql_type(PhysType::I64), true);
  auto layout = make_layout(defs);
  CHECK(layout.bitmap_bytes == 8);  // 48 ids and 16 to spare: 64 bits
  CHECK(layout.id_ceiling() == 64);
  REQUIRE(append_columns(layout, std::array{ColumnDef{63, plain_sql_type(PhysType::Bool), true}}));
  // Past the ceiling: refused, and nothing appended.
  auto before = layout.columns.size();
  CHECK_FALSE(append_columns(layout, std::array{ColumnDef{64, plain_sql_type(PhysType::I64), true}}));
  CHECK_FALSE(append_columns(layout, std::array{ColumnDef{50, plain_sql_type(PhysType::I64), true}, ColumnDef{64, plain_sql_type(PhysType::I64), true}}));
  CHECK(layout.columns.size() == before);
  CHECK(layout.find(50) == nullptr);

  defs.emplace_back(48, plain_sql_type(PhysType::I64), true);
  CHECK(make_layout(defs).bitmap_bytes == 9);  // byte by byte, not a word at a time
  CHECK(make_layout(std::span<const ColumnDef>{}).bitmap_bytes == 2);

  // The fixed region ends where the header's 16-bit var_table does.
  std::vector<ColumnDef> many;
  for (std::uint32_t i = 0; i < 9000; ++i) many.emplace_back(i, plain_sql_type(PhysType::I64), true);
  auto wide = make_layout(std::span<const ColumnDef>{many}.first(8000));
  CHECK(wide.fixed_end <= 0xFFFF);
  CHECK(wide.columns.size() == 8000);
  CHECK_FALSE(append_columns(wide, std::span<const ColumnDef>{many}.subspan(8000, 1000)));
  CHECK(wide.columns.size() == 8000);
  CHECK_THROWS_AS(make_layout(many), std::length_error);
  // The bitmap's size is the low 15 bits of its header field: ids up to
  // about 262,000. One past, with only variable columns, is refused at create.
  CHECK(make_layout(std::array{ColumnDef{262'000, plain_sql_type(PhysType::Bytes), true}}).bitmap_bytes <= 0x7FFF);
  CHECK_THROWS_AS(make_layout(std::array{ColumnDef{262'200, plain_sql_type(PhysType::Bytes), true}}), std::length_error);
  CHECK(narrow<std::uint16_t>(0xFFFFu) == 0xFFFF);
  CHECK_THROWS_AS(narrow<std::uint16_t>(0x10000u), std::overflow_error);
  RowWriter ww{wide};
  for (std::uint32_t i = 0; i < 8000; ++i) REQUIRE(ww.set_i64(i, i));
  Bytes wide_row;
  REQUIRE(ww.finish(wide_row));
  CHECK(row_valid(wide_row));
  CHECK(row_column(wide_row, *wide.find(7999)).i64() == 7999);
  // A row whose bitmap passes 255 bytes reads its columns, past it too.
  auto big = make_layout(std::array{ColumnDef{0, plain_sql_type(PhysType::I64), false},
                                    ColumnDef{5000, plain_sql_type(PhysType::Bytes), true}});
  RowWriter bw{big};
  REQUIRE(bw.set_i64(0, 42));
  REQUIRE(bw.set_bytes(5000, Bytes{std::byte{'z'}}));
  Bytes big_row;
  REQUIRE(bw.finish(big_row));
  CHECK(big.bitmap_bytes > 255);
  CHECK(row_column(big_row, *big.find(0)).i64() == 42);
  CHECK(row_column(big_row, *big.find(5000)).bytes.size() == 1);

  // The row carries the size, and a bit past the bitmap is clear.
  RowWriter w{layout};
  for (std::uint32_t i = 0; i < 48; ++i) REQUIRE(w.set_i64(i, i));
  REQUIRE(w.set_bool(63, true));
  Bytes row;
  REQUIRE(w.finish(row));
  auto bit = [&](std::uint32_t id) { return row_column(row, id, PhysType::Bool, layout.fixed_start, 1).state; };
  CHECK(bit(63) != ColumnState::Absent);
  CHECK(bit(64) == ColumnState::Absent);
  CHECK(bit(1000) == ColumnState::Absent);
}

TEST_CASE("row format: layout_valid holds the format's invariants, and finish refuses a broken layout", "[sql][codec]") {
  const std::array<ColumnDef, 2> defs{{{0, plain_sql_type(PhysType::I64), false}, {1, plain_sql_type(PhysType::Bytes), true}}};
  auto good = make_layout(defs);
  CHECK(layout_valid(good));
  auto past_ceiling = good;
  past_ceiling.columns[1].col_id = good.id_ceiling();
  CHECK_FALSE(layout_valid(past_ceiling));
  for (std::uint32_t bytes : {0u, 256u}) {
    auto bad_bitmap = good;
    bad_bitmap.bitmap_bytes = bytes;
    bad_bitmap.fixed_start = static_cast<std::uint32_t>(kRowHeaderBytes) + bytes;
    CHECK_FALSE(layout_valid(bad_bitmap));
  }
  auto moved_fixed = good;
  moved_fixed.fixed_start += 1;
  CHECK_FALSE(layout_valid(moved_fixed));
  auto bad_type = good;
  bad_type.columns[0].type = static_cast<PhysType>(9);
  CHECK_FALSE(layout_valid(bad_type));
  auto past_region = good;
  past_region.columns[0].pos += 1;  // its 8 bytes run past the fixed region
  CHECK_FALSE(layout_valid(past_region));
  auto bad_width = good;
  bad_width.columns[0].width = 3;
  CHECK_FALSE(layout_valid(bad_width));
  // Two fixed columns sharing a byte.
  const std::array<ColumnDef, 2> two{{{0, {SqlKind::Integer}, false}, {1, {SqlKind::SmallInt}, false}}};
  auto overlap = make_layout(two);
  CHECK(layout_valid(overlap));
  overlap.columns[1].pos -= 1;
  CHECK_FALSE(layout_valid(overlap));
  // finish refuses it too, rather than write one column over the other.
  RowWriter ow{overlap};
  REQUIRE(ow.set_i64(0, -1));
  REQUIRE(ow.set_i64(1, 7));
  Bytes overlapped;
  CHECK_FALSE(ow.finish(overlapped));
  CHECK(overlapped.empty());
  auto shared_slot = make_layout(std::array{ColumnDef{0, {SqlKind::Text}, true}, ColumnDef{1, {SqlKind::Text}, true}});
  shared_slot.columns[1].pos = 0;
  CHECK_FALSE(layout_valid(shared_slot));
  auto bad_slot = good;
  bad_slot.columns[1].pos = 5;
  CHECK_FALSE(layout_valid(bad_slot));
  // A writer over a broken layout appends nothing rather than writing past the bitmap.
  RowWriter w{past_ceiling};
  REQUIRE(w.set_i64(0, 1));
  REQUIRE(w.set_bytes(good.id_ceiling(), Bytes{std::byte{1}}));
  Bytes out;
  CHECK_FALSE(w.finish(out));
  CHECK(out.empty());
}

TEST_CASE("row format: result layouts come from the plan's types", "[sql][codec]") {
  const std::array<PhysType, 3> types{PhysType::I64, PhysType::Bytes, PhysType::F64};
  auto layout = make_result_layout(types);
  REQUIRE(layout.columns.size() == 3);
  CHECK(layout.find(0)->type == PhysType::I64);
  CHECK(layout.find(1)->type == PhysType::Bytes);
  CHECK(layout.find(2)->type == PhysType::F64);
  CHECK(layout.find(2)->nullable);
  CHECK(layout.nvar == 1);
}

TEST_CASE("row format: malformed rows are rejected, not over-read, and the limit holds", "[sql][codec]") {
  const std::array<ColumnDef, 2> defs{{{0, plain_sql_type(PhysType::I64), false}, {1, plain_sql_type(PhysType::Bytes), true}}};
  auto layout = make_layout(defs);
  RowWriter w{layout};
  REQUIRE(w.set_i64(0, 1));
  REQUIRE(w.set_bytes(1, Bytes(10, std::byte{'x'})));
  Bytes row;
  REQUIRE(w.finish(row));
  for (std::size_t n = 0; n < row.size(); ++n) {
    auto cut = BytesView{row}.first(n);
    CHECK_FALSE(row_valid(cut));
    // A truncated row is malformed, never NULL: no column of it reads.
    CHECK(row_column(cut, *layout.find(0)).state == ColumnState::Malformed);
    CHECK(row_column(cut, *layout.find(1)).state == ColumnState::Malformed);
  }
  // An offset inside the header, a column past the fixed region or a width
  // its type is never stored in is not a column.
  CHECK(row_column(row, 0, PhysType::I64, 0, 8).state == ColumnState::Malformed);
  CHECK(row_column(row, 0, PhysType::I64, layout.fixed_start + 1, 8).state == ColumnState::Malformed);
  CHECK(row_column(row, 0, PhysType::I64, layout.fixed_start, 3).state == ColumnState::Malformed);
  // A byte past the variable data is a malformed row.
  auto longer = row;
  longer.push_back(std::byte{0});
  CHECK_FALSE(row_valid(longer));
  CHECK(row_column(longer, *layout.find(0)).state == ColumnState::Malformed);
  // A var_end that runs past the row is a malformed row.
  auto bad = row;
  bad[layout.fixed_end] = std::byte{0xFF};
  CHECK_FALSE(row_valid(bad));
  CHECK(row_column(bad, *layout.find(1)).state == ColumnState::Malformed);

  // The limit is checked before anything is appended.
  Bytes out;
  CHECK_FALSE(w.finish(out, row.size() - 1));
  CHECK(out.empty());
  CHECK(w.finish(out, row.size()));
  CHECK(out == row);
}

TEST_CASE("key codec: SMALLINT, INTEGER and DATE parts take 2 and 4 bytes, order, round-trip, and refuse a value past their width", "[sql][codec]") {
  std::mt19937_64 rng{46};
  for (std::uint8_t width : {std::uint8_t{2}, std::uint8_t{4}}) {
    auto lo = width == 2 ? std::int64_t{std::numeric_limits<std::int16_t>::min()} : std::int64_t{std::numeric_limits<std::int32_t>::min()};
    auto hi = width == 2 ? std::int64_t{std::numeric_limits<std::int16_t>::max()} : std::int64_t{std::numeric_limits<std::int32_t>::max()};
    auto gen = [&] {
      switch (rng() % 6) {
        case 0: return lo;
        case 1: return hi;
        case 2: return std::int64_t{0};
        case 3: return std::int64_t{-1};
        default: return lo + static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(hi - lo + 1));
      }
    };
    for (int i = 0; i < 3000; ++i) {
      auto part = kI64Parts[rng() % 4];
      part.width = width;
      auto a = part.nullable && rng() % 4 == 0 ? OptI64{} : OptI64{gen()};
      auto b = part.nullable && rng() % 4 == 0 ? OptI64{} : OptI64{gen()};
      Bytes ka, kb;
      put(ka, a, part);
      put(kb, b, part);
      auto want = typed_order(a, b);
      if (part.desc) want = reversed(want);
      CHECK(memcmp_order(ka, kb) == want);
      CHECK(ka.size() == (part.nullable ? 1u : 0u) + (a ? width : 0u));
      KeyReader r{ka};
      CHECK(r.read_i64(part) == a);
      CHECK(r.ok());
      CHECK(r.at_end());
    }
    // One past either end is no key of the part: nothing is written.
    for (auto past : {lo - 1, hi + 1, std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max()}) {
      Bytes k{std::byte{9}};
      CHECK_FALSE(key_put_i64(k, past, {PhysType::I64, true, false, width}));
      CHECK(k == Bytes{std::byte{9}});
    }
  }
}

TEST_CASE("key codec: a REAL part is its float rounding in 4 bytes, ordered as SQL does", "[sql][codec]") {
  std::mt19937_64 rng{47};
  for (int i = 0; i < 3000; ++i) {
    auto part = with_type(kI64Parts[rng() % 4], PhysType::F64);
    part.width = 4;
    auto a = random_f64(rng);
    auto b = random_f64(rng);
    Bytes ka, kb;
    key_put_f64(ka, a, part);
    key_put_f64(kb, b, part);
    // The order of the values the column holds: their float roundings.
    auto want = f64_order(float_rounding(a), float_rounding(b));
    if (part.desc) want = reversed(want);
    CHECK(memcmp_order(ka, kb) == want);
    CHECK(ka.size() == (part.nullable ? 5u : 4u));
    KeyReader r{ka};
    auto got = r.read_f64(part);
    REQUIRE(got);
    CHECK(std::bit_cast<std::uint64_t>(*got) == std::bit_cast<std::uint64_t>(canonical(float_rounding(a))));
    CHECK(r.at_end());
  }
}

TEST_CASE("key codec: a column's key part is its declared width for SMALLINT, INTEGER, DATE and REAL, 8 bytes otherwise", "[sql][codec]") {
  CHECK(key_part_of({SqlKind::SmallInt}, false, false).width == 2);
  CHECK(key_part_of({SqlKind::Integer}, false, false).width == 4);
  CHECK(key_part_of({SqlKind::Date}, true, true).width == 4);
  CHECK(key_part_of({SqlKind::Real}, false, false).width == 4);
  CHECK(key_part_of({SqlKind::Double}, false, false).width == 8);
  // A DECIMAL is compared with a parameter of no precision: its key holds any i64.
  CHECK(key_part_of({SqlKind::Decimal, 0, 4, 2}, false, false).width == 8);
  for (auto kind : {SqlKind::BigInt, SqlKind::Timestamp, SqlKind::TimestampTz, SqlKind::Time}) {
    CHECK(key_part_of({kind}, false, false).width == 8);
  }
  auto p = key_part_of({SqlKind::Integer}, true, true);
  CHECK(p.nullable);
  CHECK(p.desc);
}

TEST_CASE("row format: fixed columns take their declared widths and hold their type's whole range", "[sql][codec]") {
  struct Case {
    SqlType type;
    std::uint32_t width;
    std::vector<std::int64_t> edges;  // I64 columns only
  };
  constexpr auto i16 = [](auto v) { return static_cast<std::int64_t>(v); };
  const std::vector<Case> cases{
      {{SqlKind::SmallInt}, 2, {i16(INT16_MIN), i16(INT16_MAX), -1, 0}},
      {{SqlKind::Integer}, 4, {INT32_MIN, INT32_MAX, -1, 0}},
      {{SqlKind::Date}, 4, {-2440588, 2147483494, -1}},  // 4714-11-24 BC, 5874897-12-31
      {{SqlKind::Decimal, 0, 4, 4}, 2, {-9999, 9999}},
      {{SqlKind::Decimal, 0, 9, 2}, 4, {-999999999, 999999999}},
      {{SqlKind::Decimal, 0, 18, 0}, 8, {-999999999999999999, 999999999999999999}},
      {{SqlKind::BigInt}, 8, {INT64_MIN, INT64_MAX}},
      {{SqlKind::Timestamp}, 8, {INT64_MIN, INT64_MAX}},
      {{SqlKind::Time}, 8, {0, 86'400'000'000}},
      {{SqlKind::Real}, 4, {}},
      {{SqlKind::Double}, 8, {}},
      {{SqlKind::Boolean}, 1, {}},
  };
  std::vector<ColumnDef> defs;
  auto widths = std::uint32_t{0};
  for (std::uint32_t i = 0; i < cases.size(); ++i) {
    defs.emplace_back(i, cases[i].type, true);
    CHECK(fixed_width(cases[i].type) == cases[i].width);
    widths += cases[i].width;
  }
  defs.emplace_back(static_cast<std::uint32_t>(cases.size()), SqlType{SqlKind::Text}, true);
  CHECK(fixed_width({SqlKind::Text}) == 0);
  auto layout = make_layout(defs);
  CHECK(layout.fixed_end - layout.fixed_start == widths);  // packed, no padding
  CHECK(layout_valid(layout));

  std::mt19937_64 rng{48};
  for (int round = 0; round < 500; ++round) {
    RowWriter w{layout};
    std::vector<std::optional<std::uint64_t>> want(cases.size());
    for (std::uint32_t i = 0; i < cases.size(); ++i) {
      if (rng() % 5 == 0) continue;  // null
      const auto& c = cases[i];
      switch (phys_type(c.type)) {
        case PhysType::I64: {
          auto v = c.edges[rng() % c.edges.size()];
          REQUIRE(w.set_i64(i, v));
          want[i] = std::bit_cast<std::uint64_t>(v);
          break;
        }
        case PhysType::F64: {
          auto v = random_f64(rng);
          REQUIRE(w.set_f64(i, v));
          want[i] = std::bit_cast<std::uint64_t>(c.type.kind == SqlKind::Real ? float_rounding(v) : v);
          break;
        }
        case PhysType::Bool: {
          auto v = rng() % 2 == 0;
          REQUIRE(w.set_bool(i, v));
          want[i] = v ? 1 : 0;
          break;
        }
        case PhysType::Bytes:
        case PhysType::Num:
        case PhysType::Jsonb:
        case PhysType::TextArray:
        case PhysType::TsVector:
        case PhysType::TsQuery: break;
      }
    }
    Bytes row;
    REQUIRE(w.finish(row));
    REQUIRE(row_valid(row));
    for (std::uint32_t i = 0; i < cases.size(); ++i) {
      auto v = row_column(row, *layout.find(i));
      if (!want[i]) {
        CHECK(v.state == ColumnState::Absent);
        continue;
      }
      REQUIRE(v.state == ColumnState::Value);
      if (phys_type(cases[i].type) == PhysType::F64 && std::bit_cast<double>(*want[i]) != std::bit_cast<double>(*want[i])) {
        CHECK(v.f64() != v.f64());  // a NaN stays a NaN
      } else {
        CHECK(v.word == *want[i]);
      }
    }
  }

  // A value past the column's width is refused, never truncated.
  RowWriter w{layout};
  CHECK_FALSE(w.set_i64(0, INT16_MAX + 1));
  CHECK_FALSE(w.set_i64(1, std::int64_t{INT32_MIN} - 1));
  CHECK_FALSE(w.set_i64(4, std::int64_t{1} << 40));
  CHECK(w.set_i64(5, std::int64_t{1} << 40));
}

TEST_CASE("row format: var_end entries are 2 bytes up to 64 KiB of variable data, 4 past it", "[sql][codec]") {
  const std::array<ColumnDef, 3> defs{{{0, {SqlKind::Integer}, false}, {1, {SqlKind::Text}, true}, {2, {SqlKind::Text}, true}}};
  auto layout = make_layout(defs);
  for (std::size_t len : {std::size_t{0}, std::size_t{10}, std::size_t{0xFFFF - 1}, std::size_t{0xFFFF},
                          std::size_t{0x10000}, std::size_t{300'000}}) {
    RowWriter w{layout};
    REQUIRE(w.set_i64(0, 7));
    auto a = Bytes(len, std::byte{'a'});
    REQUIRE(w.set_bytes(1, a));
    REQUIRE(w.set_bytes(2, Bytes{std::byte{'b'}}));
    Bytes row;
    REQUIRE(w.finish(row));
    auto end_bytes = len + 1 <= 0xFFFF ? 2u : 4u;
    CHECK((std::to_integer<unsigned>(row[3]) & 0x80u) == (end_bytes == 4 ? 0x80u : 0u));  // bit 15 of the bitmap field
    CHECK(row.size() == layout.fixed_end + 2 * end_bytes + len + 1);
    CHECK(row_valid(row));
    CHECK(std::ranges::equal(row_column(row, *layout.find(1)).bytes, a));
    CHECK(row_column(row, *layout.find(2)).bytes.size() == 1);
    CHECK(row_column(row, *layout.find(0)).i64() == 7);
  }
}

TEST_CASE("row codec: a NAME is cut to 63 bytes at a character boundary, as it is stored", "[sql][codec][name]") {
  auto b = [](std::string_view s) { return std::as_bytes(std::span{s.data(), s.size()}); };
  CHECK(name_prefix(b("abc")).size() == 3);
  CHECK(name_prefix(b(std::string(63, 'x'))).size() == 63);
  CHECK(name_prefix(b(std::string(64, 'x'))).size() == 63);
  std::string e;
  for (int k = 0; k < 40; ++k) e += "\xC3\xA9";
  CHECK(name_prefix(b(e)).size() == 62);  // the 32nd é would be cut in two
  std::string f = std::string(61, 'x') + "\xE2\x82\xAC";  // € at bytes 61..63
  CHECK(name_prefix(b(f)).size() == 61);
  auto layout = make_layout(std::vector<ColumnDef>{ColumnDef{0, SqlType{SqlKind::Name}, true}});
  RowWriter w{layout};
  CHECK(w.set_bytes(0, b(std::string(70, 'n'))));
  Bytes row;
  REQUIRE(w.finish(row));
  auto got = row_column(row, layout.columns.at(0));
  REQUIRE(got.state == ColumnState::Value);
  CHECK(got.bytes.size() == 63);
}
