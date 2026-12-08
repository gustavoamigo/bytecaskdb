// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_text.cppm — each SQL type as PostgreSQL's wire protocol names it (its
// OID, length and modifier), and its text and binary formats: a value
// written as PostgreSQL's output and send functions write it, and a
// parameter read as its input and receive functions read it, for the forms
// docs/server_design.md (*Types and text*, *Binary format*) lists. The text format itself is the layer's (sql/text.cppm),
// which string literals share. Pure functions: no I/O, no state.

module;
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <string_view>
#include <variant>

export module bytecask.sql.pg_text;

import bytecask.sql.api;
export import bytecask.sql.text;

export namespace bytecask::sql::pg {

// A type as RowDescription and ParameterDescription carry it.
struct TypeInfo {
  std::int32_t oid;
  std::int16_t length;  // -1: variable
  std::int32_t modifier;
};

[[nodiscard]] auto type_info(SqlType t) -> TypeInfo;

// A value's text is sql::to_text's; TextError is sql::TextError.
using bytecask::sql::TextError;

// A parameter's text as its type's value (sql::from_text): a DECIMAL finer
// than its scale is rounded only for a parameter every use assigns.
[[nodiscard]] inline auto from_text(std::string_view text, const ParamInfo& p) -> Value {
  return sql::from_text(text, p.type, p.assigned_only);
}

// json's type OID: a client naming it sends jsonb's text without the
// version byte.
inline constexpr std::int32_t kJsonOid = 114;

// Binary format (docs/server_design.md, *Binary format*): a parameter's
// bytes and a result's, as PostgreSQL 17's *recv and *send functions read and
// write them.
//
// A parameter is read by its client's OID when that names a type of fixed
// layout (the integers, floats, boolean, numeric and the datetimes), and
// otherwise as the type the layer inferred: the bytes' meaning depends on
// the type they were written as. The value then goes through the type's
// text input, so a binary parameter is checked, rounded and range-checked
// exactly as the same value in text. json's OID 114 picks json's form of a
// jsonb parameter. Throws TextError.
[[nodiscard]] auto from_binary(std::string_view bytes, const ParamInfo& p, std::int32_t client_oid) -> Value;

// A result value, not NULL, as type t's send function writes it.
[[nodiscard]] auto to_binary(const Value& v, SqlType t) -> std::string;

}  // namespace bytecask::sql::pg

namespace bytecask::sql::pg {

namespace {

// Days and microseconds between 1970-01-01, the layer's epoch, and
// 2000-01-01, PostgreSQL's.
constexpr std::int64_t kPgEpochDays = 10'957;
constexpr std::int64_t kMicrosPerDay = 86'400'000'000;
constexpr std::int64_t kPgEpochMicros = kPgEpochDays * kMicrosPerDay;

// The OIDs whose binary form is a fixed layout rather than text or bytes.
enum class Wire { Int2, Int4, Int8, Float4, Float8, Bool, Numeric, Date, Time, TimeTz, Timestamp, TimestampTz };

auto wire_of_oid(std::int32_t oid) -> std::optional<Wire> {
  switch (oid) {
    case 21: return Wire::Int2;
    case 23: return Wire::Int4;
    case 20: return Wire::Int8;
    case 700: return Wire::Float4;
    case 701: return Wire::Float8;
    case 16: return Wire::Bool;
    case 1700: return Wire::Numeric;
    case 1082: return Wire::Date;
    case 1083: return Wire::Time;
    case 1266: return Wire::TimeTz;
    case 1114: return Wire::Timestamp;
    case 1184: return Wire::TimestampTz;
    default: return std::nullopt;
  }
}

// The OIDs a client may name for a parameter read as its inferred type:
// none, the string types and bytea, and json.
auto as_inferred_oid(std::int32_t oid) -> bool {
  switch (oid) {
    case 0:      // unspecified
    case 25:     // text
    case 1043:   // varchar
    case 1042:   // bpchar
    case 19:     // name
    case 705:    // unknown
    case 17:     // bytea
    case 114:    // json
    case 3802:   // jsonb
      return true;
    default: return false;
  }
}

auto wire_of_kind(SqlType t) -> std::optional<Wire> {
  switch (t.kind) {
    case SqlKind::SmallInt: return Wire::Int2;
    case SqlKind::Integer: return Wire::Int4;
    case SqlKind::BigInt: return Wire::Int8;
    case SqlKind::Real: return Wire::Float4;
    case SqlKind::Double: return Wire::Float8;
    case SqlKind::Boolean: return Wire::Bool;
    case SqlKind::Decimal:
    case SqlKind::Numeric: return Wire::Numeric;
    case SqlKind::Date: return Wire::Date;
    case SqlKind::Time: return Wire::Time;
    case SqlKind::TimeTz: return Wire::TimeTz;
    case SqlKind::Timestamp: return Wire::Timestamp;
    case SqlKind::TimestampTz: return Wire::TimestampTz;
    case SqlKind::Bytea:
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Jsonb: return std::nullopt;
  }
  return std::nullopt;
}

// PostgreSQL's StringInfo reads: past the end is 08P01; bytes left over
// after the value are the caller's 22P03.
struct Reader {
  std::string_view s;
  auto take(std::size_t n) -> std::uint64_t {
    if (s.size() < n) throw TextError("insufficient data left in message", "08P01");
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; ++i) v = (v << 8) | static_cast<unsigned char>(s[i]);
    s.remove_prefix(n);
    return v;
  }
  auto i16() -> std::int16_t { return static_cast<std::int16_t>(static_cast<std::uint16_t>(take(2))); }
  auto u16() -> std::uint16_t { return static_cast<std::uint16_t>(take(2)); }
  auto i32() -> std::int32_t { return static_cast<std::int32_t>(static_cast<std::uint32_t>(take(4))); }
  auto i64() -> std::int64_t { return static_cast<std::int64_t>(take(8)); }
};

void put(std::string& out, std::uint64_t v, std::size_t n) {
  for (std::size_t i = n; i-- > 0;) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

// The low n bytes of v, most significant first: the wire's integers.
auto big_endian(std::uint64_t v, std::size_t n) -> std::string {
  std::string out;
  put(out, v, n);
  return out;
}

auto text_of(const Datum& v, SqlKind k) -> std::string { return sql::to_text(v, SqlType{k}); }

// v + by, or 22008 where it leaves 64 bits.
auto shifted(std::int64_t v, std::int64_t by, std::string_view range) -> std::int64_t {
  std::int64_t out = 0;
  if (__builtin_add_overflow(v, by, &out)) throw TextError(std::string{range} + " out of range", "22008");
  return out;
}

// numeric_recv: base-10000 digits as numeric's text, cut to dscale digits
// after the point (trunc_var), as PostgreSQL 17 reads them.
auto numeric_text_from(Reader& r) -> std::string {
  constexpr std::uint16_t kPos = 0x0000, kNeg = 0x4000, kNaN = 0xC000, kPInf = 0xD000, kNInf = 0xF000;
  constexpr int kMaxDigits = 1000 + 2000;  // NUMERIC_MAX_PRECISION + NUMERIC_MAX_RESULT_SCALE
  const auto n = static_cast<int>(r.u16());
  if (n > kMaxDigits) throw TextError("invalid length in external \"numeric\" value", "22P03");
  const auto weight = r.i16();
  const auto sign = r.u16();
  if (sign != kPos && sign != kNeg && sign != kNaN && sign != kPInf && sign != kNInf) {
    throw TextError("invalid sign in external \"numeric\" value", "22P03");
  }
  const auto dscale = r.u16();
  if ((dscale & 0x3FFF) != dscale) throw TextError("invalid scale in external \"numeric\" value", "22P03");
  std::vector<int> digits;
  digits.reserve(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    const auto d = r.i16();
    if (d < 0 || d >= 10'000) throw TextError("invalid digit in external \"numeric\" value", "22P03");
    digits.push_back(d);
  }
  if (sign == kNaN) return "NaN";
  if (sign == kPInf) return "Infinity";
  if (sign == kNInf) return "-Infinity";
  // The base-10000 digit at exponent e: digits[weight - e].
  auto at = [&](int e) {
    const auto i = static_cast<int>(weight) - e;
    return i >= 0 && i < n ? digits[static_cast<std::size_t>(i)] : 0;
  };
  auto four = [](int d) {
    std::string s = std::to_string(d);
    return std::string(4 - s.size(), '0') + s;
  };
  std::string whole;
  for (int e = weight; e >= 0; --e) whole += four(at(e));
  const auto first = whole.find_first_not_of('0');
  whole = first == std::string::npos ? "0" : whole.substr(first);
  std::string frac;
  for (int e = -1; std::ssize(frac) < dscale; --e) frac += four(at(e));
  frac.resize(dscale);
  const auto zero = whole == "0" && frac.find_first_not_of('0') == std::string::npos;
  return (sign == kNeg && !zero ? "-" : "") + whole + (dscale > 0 ? "." + frac : "");
}

// numeric_send of numeric's text: base-10000 digits around the point,
// leading and trailing zero digits stripped, dscale the text's fraction
// digits.
auto numeric_send(std::string_view text) -> std::string {
  std::string out;
  auto header = [&](std::size_t ndigits, int weight, std::uint16_t sign, std::size_t dscale) {
    put(out, ndigits, 2);
    put(out, static_cast<std::uint16_t>(static_cast<std::int16_t>(weight)), 2);
    put(out, sign, 2);
    put(out, dscale, 2);
  };
  const auto special = text == "NaN" ? 0xC000 : text == "Infinity" ? 0xD000 : text == "-Infinity" ? 0xF000 : 0;
  if (special != 0) {
    header(0, 0, static_cast<std::uint16_t>(special), 0);
    return out;
  }
  const auto negative = !text.empty() && text.front() == '-';
  if (negative) text.remove_prefix(1);
  const auto point = text.find('.');
  auto whole = std::string{text.substr(0, point)};
  auto frac = point == std::string_view::npos ? std::string{} : std::string{text.substr(point + 1)};
  const auto dscale = frac.size();
  whole.insert(0, (4 - whole.size() % 4) % 4, '0');
  frac.append((4 - frac.size() % 4) % 4, '0');
  std::vector<int> digits;
  for (std::size_t i = 0; i < whole.size(); i += 4) digits.push_back(std::stoi(whole.substr(i, 4)));
  for (std::size_t i = 0; i < frac.size(); i += 4) digits.push_back(std::stoi(frac.substr(i, 4)));
  auto weight = static_cast<int>(whole.size() / 4) - 1;
  std::size_t lead = 0;
  while (lead < digits.size() && digits[lead] == 0) ++lead;
  std::size_t end = digits.size();
  while (end > lead && digits[end - 1] == 0) --end;
  if (lead == end) {
    header(0, 0, 0x0000, dscale);  // zero: no digits, as make_result keeps it
    return out;
  }
  weight -= static_cast<int>(lead);
  header(end - lead, weight, negative ? 0x4000 : 0x0000, dscale);
  for (auto i = lead; i < end; ++i) put(out, static_cast<std::uint64_t>(digits[i]), 2);
  return out;
}

// A fixed-layout value as the text its type's output writes, the form the
// layer's input then reads.
auto wire_text(Wire w, Reader& r) -> std::string {
  switch (w) {
    case Wire::Int2: return std::to_string(r.i16());
    case Wire::Int4: return std::to_string(r.i32());
    case Wire::Int8: return std::to_string(r.i64());
    case Wire::Float4: {
      const auto bits = static_cast<std::uint32_t>(r.take(4));
      return text_of(static_cast<double>(std::bit_cast<float>(bits)), SqlKind::Real);
    }
    case Wire::Float8: return text_of(std::bit_cast<double>(static_cast<std::uint64_t>(r.take(8))), SqlKind::Double);
    case Wire::Bool: return r.take(1) != 0 ? "t" : "f";  // boolrecv: any byte but 0 is true
    case Wire::Numeric: return numeric_text_from(r);
    case Wire::Date: {
      const auto d = r.i32();
      if (d == std::numeric_limits<std::int32_t>::min()) return "-infinity";
      if (d == std::numeric_limits<std::int32_t>::max()) return "infinity";
      return text_of(std::int64_t{d} + kPgEpochDays, SqlKind::Date);
    }
    case Wire::Time: {
      const auto t = r.i64();
      if (t < 0 || t > kMicrosPerDay) throw TextError("time out of range", "22008");
      return text_of(t, SqlKind::Time);
    }
    case Wire::TimeTz: {
      const auto t = r.i64();
      if (t < 0 || t > kMicrosPerDay) throw TextError("time out of range", "22008");
      const auto zone = r.i32();  // seconds west of UTC
      if (zone < -kMaxTimeTzOffset || zone > kMaxTimeTzOffset) {
        throw TextError("time zone displacement out of range", "22009");
      }
      return text_of(timetz_pack({t, -std::int64_t{zone}}), SqlKind::TimeTz);
    }
    case Wire::Timestamp:
    case Wire::TimestampTz: {
      const auto v = r.i64();
      if (v == std::numeric_limits<std::int64_t>::min()) return "-infinity";
      if (v == std::numeric_limits<std::int64_t>::max()) return "infinity";
      // Without an offset either way: a timestamptz is UTC, the session's
      // only TimeZone, so it reads as the same instant into a timestamptz
      // and as its UTC wall clock into a timestamp, as PostgreSQL casts it.
      return text_of(shifted(v, kPgEpochMicros, "timestamp"), SqlKind::Timestamp);
    }
  }
  return {};
}

auto hex_text(std::string_view bytes) -> std::string {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string text = "\\x";
  text.reserve(2 + 2 * bytes.size());
  for (auto c : bytes) {
    const auto b = static_cast<unsigned char>(c);
    text.push_back(kHex[b >> 4]);
    text.push_back(kHex[b & 0xF]);
  }
  return text;
}

}  // namespace

auto from_binary(std::string_view bytes, const ParamInfo& p, std::int32_t client_oid) -> Value {
  if (p.path) throw TextError("binary format is not supported for a parameter of type text[]", "0A000");
  auto wire = wire_of_oid(client_oid);
  if (!wire && !as_inferred_oid(client_oid)) {
    throw TextError("binary format is not supported for a parameter of type OID " + std::to_string(client_oid), "0A000");
  }
  if (!wire) wire = wire_of_kind(p.type);
  if (wire) {
    Reader r{bytes};
    auto text = wire_text(*wire, r);
    if (!r.s.empty()) throw TextError("incorrect binary data format", "22P03");
    return from_text(text, p);
  }
  switch (p.type.kind) {
    case SqlKind::Bytea: return from_text(hex_text(bytes), p);
    case SqlKind::Jsonb: {
      if (client_oid == kJsonOid) return from_text(bytes, p);
      if (bytes.empty()) throw TextError("insufficient data left in message", "08P01");
      if (bytes.front() != 1) {
        throw TextError("unsupported jsonb version number " + std::to_string(static_cast<unsigned char>(bytes.front())),
                        "XX000");
      }
      return from_text(bytes.substr(1), p);
    }
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Boolean:
    case SqlKind::Decimal:
    case SqlKind::Numeric:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz: break;
  }
  return from_text(bytes, p);  // the string types: textrecv's bytes
}

auto to_binary(const Value& v, SqlType t) -> std::string {
  auto integer = [&] { return static_cast<std::uint64_t>(std::get<std::int64_t>(v)); };
  switch (t.kind) {
    case SqlKind::SmallInt: return big_endian(integer(), 2);
    case SqlKind::Integer: return big_endian(integer(), 4);
    case SqlKind::BigInt: return big_endian(integer(), 8);
    case SqlKind::Real: return big_endian(std::bit_cast<std::uint32_t>(static_cast<float>(std::get<double>(v))), 4);
    case SqlKind::Double: return big_endian(std::bit_cast<std::uint64_t>(std::get<double>(v)), 8);
    case SqlKind::Boolean: return std::string(1, std::get<bool>(v) ? '\x01' : '\x00');
    case SqlKind::Bytea: {
      std::string out;
      for (auto b : std::get<Bytes>(v)) out.push_back(static_cast<char>(b));
      return out;
    }
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name: return sql::to_text(v, t);  // textsend, bpcharsend, namesend: the text
    case SqlKind::Jsonb: return '\x01' + sql::to_text(v, t);  // jsonb_send: version 1, then the text
    case SqlKind::Decimal:
    case SqlKind::Numeric: return numeric_send(sql::to_text(v, t));
    case SqlKind::Date: return big_endian(integer() - static_cast<std::uint64_t>(kPgEpochDays), 4);
    case SqlKind::Time: return big_endian(integer(), 8);
    case SqlKind::TimeTz: {
      const auto tz = timetz_unpack(std::get<std::int64_t>(v));
      // The zone in seconds west, as PostgreSQL keeps it.
      return big_endian(static_cast<std::uint64_t>(tz.time), 8) + big_endian(static_cast<std::uint64_t>(-tz.offset), 4);
    }
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz: return big_endian(integer() - static_cast<std::uint64_t>(kPgEpochMicros), 8);
  }
  return {};
}

}  // namespace bytecask::sql::pg

namespace bytecask::sql::pg {

auto type_info(SqlType t) -> TypeInfo {
  switch (t.kind) {
    case SqlKind::SmallInt: return {21, 2, -1};
    case SqlKind::Integer: return {23, 4, -1};
    case SqlKind::BigInt: return {20, 8, -1};
    case SqlKind::Real: return {700, 4, -1};
    case SqlKind::Double: return {701, 8, -1};
    case SqlKind::Boolean: return {16, 1, -1};
    case SqlKind::Bytea: return {17, -1, -1};
    case SqlKind::Text: return {25, -1, -1};
    case SqlKind::Varchar: return {1043, -1, static_cast<std::int32_t>(t.length) + 4};
    // Of no length: MIN or MAX of a CHAR(n), PostgreSQL's bpchar.
    case SqlKind::Char: return {1042, -1, t.length == 0 ? -1 : static_cast<std::int32_t>(t.length) + 4};
    case SqlKind::Name: return {19, 64, -1};
    case SqlKind::Decimal:
      // Precision 0 is unconstrained numeric: a SUM's type.
      if (t.precision == 0) return {1700, -1, -1};
      return {1700, -1, ((static_cast<std::int32_t>(t.precision) << 16) | t.scale) + 4};
    case SqlKind::Timestamp: return {1114, 8, -1};
    case SqlKind::TimestampTz: return {1184, 8, -1};
    case SqlKind::Date: return {1082, 4, -1};
    case SqlKind::Time: return {1083, 8, -1};
    case SqlKind::TimeTz: return {1266, 12, -1};
    case SqlKind::Numeric: return {1700, -1, -1};
    case SqlKind::Jsonb: return {3802, -1, -1};
  }
  return {25, -1, -1};
}

}  // namespace bytecask::sql::pg
