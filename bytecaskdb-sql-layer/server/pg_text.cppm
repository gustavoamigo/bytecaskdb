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
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <string_view>
#include <variant>

export module bytecask.sql.pg_text;

import bytecask.sql.api;
import bytecask.sql.tsearch;
export import bytecask.sql.text;

export namespace bytecask::sql::pg {

// The type a parameter is described as, by its OID.
auto inferred_oid(const ParamInfo& p) -> std::int32_t;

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
// than its scale is rounded only for a parameter every use assigns. The type
// `client_oid` names does not change what the statement reads, so a tsvector
// or a tsquery it reads as another type is 0A000: beside a tsquery, @@ makes
// a document of a text, and finds other words in it.
[[nodiscard]] auto from_text(std::string_view text, const ParamInfo& p, std::int32_t client_oid = 0) -> Value;

// json's type OID: a client naming it sends jsonb's text without the
// version byte.
inline constexpr std::int32_t kJsonOid = 114;

// Binary format (docs/server_design.md, *Binary format*): a parameter's
// bytes and a result's, as PostgreSQL 17's *recv and *send functions read and
// write them.
//
// A parameter is read as the type its client's OID names (the inferred
// type when the OID is 0 or unknown), then converted to the inferred type
// as PostgreSQL casts it: between the numbers (a float rounded to even into
// an integer, to 15 or 6 digits into a numeric; a numeric rounded half away
// into an integer), and from a date into a timestamp. A type of another
// family is refused: a string into anything else with 42804, as PostgreSQL
// refuses it, and anything into a string with 0A000. The value then goes
// through the inferred type's text input, so it is checked, rounded and
// range-checked as the same value in text. json's OID 114 picks json's
// form of a jsonb parameter. Throws TextError.
[[nodiscard]] auto from_binary(std::string_view bytes, const ParamInfo& p, std::int32_t client_oid) -> Value;

// A result value, not NULL, as type t's send function writes it.
[[nodiscard]] auto to_binary(const Value& v, SqlType t) -> std::string;

}  // namespace bytecask::sql::pg

namespace bytecask::sql::pg {

namespace {

// Days and microseconds between 1970-01-01, the layer's epoch, and
// 2000-01-01, PostgreSQL's.
constexpr std::int64_t kPgEpochDays = 10'957;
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

// A parameter type's family: a binary value of one family is read only as
// a type of the same family, or as PostgreSQL converts it (check_readable).
enum class Family { String, Bytea, Json, Bool, Integer, Float, Numeric, Date, Time, TimeTz, Timestamp, TextArray, RealArray, TsVector, TsQuery, Config, Other };

auto family_of_oid(std::int32_t oid) -> Family {
  switch (oid) {
    case 25:     // text
    case 1043:   // varchar
    case 1042:   // bpchar
    case 19:     // name
    case 18:     // "char", setweight's weight
      return Family::String;
    case 17: return Family::Bytea;
    case 114:    // json
    case 3802:   // jsonb
      return Family::Json;
    case 16: return Family::Bool;
    case 21:
    case 23:
    case 20: return Family::Integer;
    case 700:
    case 701: return Family::Float;
    case 1700: return Family::Numeric;
    case 1082: return Family::Date;
    case 1083: return Family::Time;
    case 1266: return Family::TimeTz;
    case 1114:
    case 1184: return Family::Timestamp;
    case 1009:   // text[]
    case 1015:   // varchar[]
      return Family::TextArray;
    case 1021: return Family::RealArray;  // ts_rank's weights
    case 3614: return Family::TsVector;
    case 3615: return Family::TsQuery;
    case 3734: return Family::Config;  // regconfig
    default: return Family::Other;
  }
}

auto oid_name(std::int32_t oid) -> std::string {
  switch (oid) {
    case 25: return "text";
    case 1043: return "character varying";
    case 1042: return "character";
    case 19: return "name";
    case 18: return "\"char\"";
    case 17: return "bytea";
    case 114: return "json";
    case 3802: return "jsonb";
    case 1009: return "text[]";
    case 1015: return "character varying[]";
    case 1021: return "real[]";
    case 3614: return "tsvector";
    case 3615: return "tsquery";
    case 3734: return "regconfig";
    case 16: return "boolean";
    case 21: return "smallint";
    case 23: return "integer";
    case 20: return "bigint";
    case 700: return "real";
    case 701: return "double precision";
    case 1700: return "numeric";
    case 1082: return "date";
    case 1083: return "time without time zone";
    case 1266: return "time with time zone";
    case 1114: return "timestamp without time zone";
    case 1184: return "timestamp with time zone";
    default: return "OID " + std::to_string(oid);
  }
}


// Throws unless a binary value of the client's type may be read as the
// inferred one: the same family, between the numbers, or a date as a
// timestamp, as PostgreSQL converts them, or a string's text cast to a type
// text search reads. A string read as anything else is PostgreSQL's 42804.
// Anything read as a string, and the datetime casts this layer leaves out,
// are 0A000: PostgreSQL assigns those (into a string by its output text, in
// an INSERT or UPDATE only).
// `format` begins the message: "binary ", or nothing.
void check_readable(std::int32_t client, std::int32_t inferred, std::string_view format = "binary ") {
  const auto c = family_of_oid(client);
  const auto k = family_of_oid(inferred);
  if (c == Family::Other) {
    throw TextError("binary format is not supported for a parameter of type " + oid_name(client), "0A000");
  }
  const auto searched = k == Family::TsVector || k == Family::TsQuery || k == Family::Config || k == Family::RealArray;
  if (c == k || (c == Family::String && searched)) return;
  auto number = [](Family f) { return f == Family::Integer || f == Family::Float || f == Family::Numeric; };
  auto datetime = [](Family f) {
    return f == Family::Date || f == Family::Time || f == Family::TimeTz || f == Family::Timestamp;
  };
  if (number(c) && number(k)) return;
  if (c == Family::Date && k == Family::Timestamp) return;
  const auto cast = c != Family::String && (k == Family::String || (datetime(c) && datetime(k)));
  throw TextError(std::string{format} + "parameter of type " + oid_name(client) + " cannot be read as " + oid_name(inferred),
                  cast ? "0A000" : "42804");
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

// array_send of a TextArray's stored array_out text: dimensions (none for
// an empty array, else one with lower bound 1), a has-NULL flag, the
// element OID (text or varchar), then each element's length and bytes,
// -1 for a NULL.
auto text_array_send(std::string_view text, SqlType t) -> std::string {
  const auto elements = sql::text_array_elements(text);
  const auto has_null = std::ranges::any_of(elements, [](const auto& e) { return !e.has_value(); });
  std::string out;
  put(out, elements.empty() ? 0 : 1, 4);
  put(out, has_null ? 1 : 0, 4);
  put(out, t.length == 0 ? 25 : 1043, 4);
  if (!elements.empty()) {
    put(out, elements.size(), 4);
    put(out, 1, 4);
  }
  for (const auto& e : elements) {
    put(out, e ? e->size() : 0xFFFF'FFFFu, 4);
    if (e) out += *e;
  }
  return out;
}

// array_recv of an array, as its array_out text: at most one dimension of
// lower bound 1, the arrays the layer has (text_array_in). `element` is the
// OID its elements must name, and `text_of_element` reads one's bytes.
template <typename Read>
auto array_recv(std::string_view bytes, std::int32_t element, const Read& text_of_element) -> std::string {
  Reader r{bytes};
  const auto dimensions = r.i32();
  if (dimensions < 0) throw TextError("invalid number of dimensions: " + std::to_string(dimensions), "22P03");
  if (dimensions > 6) {
    throw TextError("number of array dimensions (" + std::to_string(dimensions) + ") exceeds the maximum allowed (6)", "54000");
  }
  const auto flags = r.i32();
  if (flags != 0 && flags != 1) throw TextError("invalid array flags", "22P03");
  const auto named = [](std::int32_t oid) { return std::to_string(oid) + " (" + oid_name(oid) + ")"; };
  if (const auto given = r.i32(); given != element) {
    throw TextError("binary data has array element type " + named(given) + " instead of expected " + named(element),
                    "42804");
  }
  if (dimensions > 1) throw TextError("a multidimensional array is not supported yet", "0A000");
  std::vector<std::optional<std::string>> elements;
  if (dimensions == 1) {
    const auto count = r.i32();
    if (r.i32() != 1 && count != 0) throw TextError("an array of a lower bound other than 1 is not supported yet", "0A000");
    constexpr std::int32_t kMaxElements = 134'217'727;  // MaxArraySize
    if (count < 0 || count > kMaxElements) {
      throw TextError("array size exceeds the maximum allowed (" + std::to_string(kMaxElements) + ")", "54000");
    }
    for (std::int32_t i = 0; i < count; ++i) {
      const auto size = r.i32();
      if (size == -1) {
        elements.emplace_back(std::nullopt);
        continue;
      }
      if (size < 0 || static_cast<std::size_t>(size) > r.s.size()) throw TextError("insufficient data left in message", "22P03");
      elements.emplace_back(text_of_element(r.s.substr(0, static_cast<std::size_t>(size))));
      r.s.remove_prefix(static_cast<std::size_t>(size));
    }
  }
  if (!r.s.empty()) throw TextError("incorrect binary data format", "22P03");
  return text_array_out(elements);
}

auto text_array_recv(std::string_view bytes, std::int32_t element) -> std::string {
  return array_recv(bytes, element, [](std::string_view text) {
    if (auto why = out_of_range(SqlType{SqlKind::Text}, std::as_bytes(std::span{text.data(), text.size()}))) {
      throw TextError(*why, "22021");
    }
    return std::string{text};
  });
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

// A float as the text target's input reads into what PostgreSQL's cast
// from the float makes: rounded to even into an integer (dtoi4), to 15
// significant digits from a float8 and 6 from a float4 into a numeric
// (float8_numeric, float4_numeric), exactly from a float4 into a float8.
auto float_text(double d, bool float4, SqlType target) -> std::string {
  const auto oid = type_info(target).oid;
  switch (family_of_oid(oid)) {
    case Family::Integer: {
      const auto r = std::nearbyint(d);
      if (!(r >= -0x1p63 && r < 0x1p63)) throw TextError(oid_name(oid) + " out of range", "22003");
      return std::to_string(static_cast<std::int64_t>(r));
    }
    case Family::Numeric:
      if (std::isnan(d)) return "NaN";
      if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
      return std::format("{:.{}g}", d, float4 ? 6 : 15);
    case Family::String:
    case Family::Bytea:
    case Family::Json:
    case Family::Bool:
    case Family::Date:
    case Family::Time:
    case Family::TimeTz:
    case Family::Timestamp:
    case Family::TextArray:
    case Family::TsVector:
    case Family::TsQuery:
    case Family::RealArray:
    case Family::Config:
    case Family::Other: break;
    case Family::Float: {
      if (target.kind == SqlKind::Double) break;
      // As PostgreSQL's cast of a float8 to a real checks it.
      const auto f = static_cast<float>(d);
      if (std::isinf(f) && !std::isinf(d)) throw TextError("value out of range: overflow", "22003");
      if (f == 0 && d != 0) throw TextError("value out of range: underflow", "22003");
      break;
    }
  }
  return text_of(d, target.kind == SqlKind::Double ? SqlKind::Double : SqlKind::Real);
}

// A numeric's text as target reads it: rounded half away from zero into an
// integer, as numeric_int4 rounds.
auto numeric_text_as(std::string text, SqlType target) -> std::string {
  const auto oid = type_info(target).oid;
  if (family_of_oid(oid) != Family::Integer) return text;
  if (text == "NaN") throw TextError("cannot convert NaN to " + oid_name(oid), "0A000");
  if (text.ends_with("Infinity")) throw TextError("cannot convert infinity to " + oid_name(oid), "0A000");
  const auto negative = text.starts_with('-');
  if (negative) text.erase(0, 1);
  const auto dot = text.find('.');
  auto whole = text.substr(0, dot);
  if (dot != std::string::npos && dot + 1 < text.size() && text[dot + 1] >= '5') {
    auto i = whole.size();
    while (i > 0 && whole[i - 1] == '9') whole[--i] = '0';
    if (i == 0) {
      whole.insert(whole.begin(), '1');
    } else {
      ++whole[i - 1];
    }
  }
  return (negative && whole != "0" ? "-" : "") + whole;
}

// A fixed-layout value as the text its type's output writes, the form the
// layer's input for target then reads (the floats and numeric as their
// casts to target convert them).
auto wire_text(Wire w, Reader& r, SqlType target) -> std::string {
  switch (w) {
    case Wire::Int2: return std::to_string(r.i16());
    case Wire::Int4: return std::to_string(r.i32());
    case Wire::Int8: return std::to_string(r.i64());
    case Wire::Float4: {
      const auto bits = static_cast<std::uint32_t>(r.take(4));
      return float_text(static_cast<double>(std::bit_cast<float>(bits)), true, target);
    }
    case Wire::Float8: return float_text(std::bit_cast<double>(static_cast<std::uint64_t>(r.take(8))), false, target);
    case Wire::Bool: return r.take(1) != 0 ? "t" : "f";  // boolrecv: any byte but 0 is true
    case Wire::Numeric: return numeric_text_as(numeric_text_from(r), target);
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

auto real_array_recv(std::string_view bytes) -> std::string {
  return array_recv(bytes, 700, [](std::string_view element) {
    Reader r{element};
    auto text = wire_text(Wire::Float4, r, SqlType{SqlKind::Real});
    if (!r.s.empty()) throw TextError("incorrect binary data format", "22P03");
    return text;
  });
}

}  // namespace

auto inferred_oid(const ParamInfo& p) -> std::int32_t {
  using Role = ParamInfo::Role;
  switch (p.role) {
    case Role::Path: return 1009;     // text[]
    case Role::Config: return 3734;   // regconfig
    case Role::Weight: return 18;     // "char"
    case Role::Weights: return 1021;  // real[]
    case Role::Searched:
    case Role::Value: break;
  }
  return type_info(p.type).oid;
}

auto from_text(std::string_view text, const ParamInfo& p, std::int32_t client_oid) -> Value {
  const auto family = family_of_oid(client_oid);
  if (family == Family::TsVector || family == Family::TsQuery) check_readable(client_oid, inferred_oid(p), "");
  if (family == Family::Json && p.role == ParamInfo::Role::Searched) {
    throw TextError("text search in a parameter of type " + oid_name(client_oid) + " is not supported", "0A000");
  }
  // A configuration and ts_rank's weights are read here for their errors
  // only: the plan reads the text. A cast of a string's text is read as the
  // statement runs.
  if (family != Family::String && p.role == ParamInfo::Role::Config) {
    (void)search_value(tsearch::config_of(text).transform([](tsearch::Config) { return std::string{}; }));
  }
  if (family != Family::String && p.role == ParamInfo::Role::Weights) (void)weights_in(text);
  auto value = sql::from_text(text, p.type, p.assigned_only);
  // As the client wrote it, checked: the NOTICE of an empty query quotes it.
  if (p.type.kind == SqlKind::TsQuery) return search_value(std::string{text});
  return value;
}

auto from_binary(std::string_view bytes, const ParamInfo& p, std::int32_t client_oid) -> Value {
  const auto inferred = inferred_oid(p);
  // Unspecified and unknown: the bytes are the inferred type's.
  const auto client = client_oid == 0 || client_oid == 705 ? inferred : client_oid;
  if (p.type.kind == SqlKind::Enum && client == inferred) return from_text(bytes, p);  // enum_recv: the label's text
  check_readable(client, inferred);
  if (family_of_oid(client) == Family::TextArray) return from_text(text_array_recv(bytes, client == 1009 ? 25 : 1043), p);
  if (family_of_oid(client) == Family::RealArray) return from_text(real_array_recv(bytes), p);
  if (family_of_oid(client) == Family::Config) {
    throw TextError("a text search configuration given by its OID, as binary format gives one, is not supported yet", "0A000");
  }
  if (auto wire = wire_of_oid(client)) {
    Reader r{bytes};
    auto text = wire_text(*wire, r, p.type);
    if (!r.s.empty()) throw TextError("incorrect binary data format", "22P03");
    return from_text(text, p);
  }
  switch (family_of_oid(client)) {
    case Family::Bytea: {
      Bytes out;
      out.reserve(bytes.size());
      for (auto c : bytes) out.push_back(static_cast<std::byte>(c));
      return out;
    }
    case Family::Json: {
      if (client == kJsonOid) return from_text(bytes, p);
      if (bytes.empty()) throw TextError("insufficient data left in message", "08P01");
      if (bytes.front() != 1) {
        throw TextError("unsupported jsonb version number " + std::to_string(static_cast<unsigned char>(bytes.front())),
                        "XX000");
      }
      return from_text(bytes.substr(1), p);
    }
    case Family::String:
      // namerecv refuses what namein would truncate.
      if (client == 19 && bytes.size() >= 64) throw TextError("identifier too long", "42622");
      if (client == 18) {  // charrecv: one byte
        if (bytes.empty()) throw TextError("insufficient data left in message", "08P01");
        if (bytes.size() > 1) throw TextError("incorrect binary data format", "22P03");
      }
      return from_text(bytes, p);  // textrecv's bytes
    // tsvectorrecv and tsqueryrecv; their configuration reads documents only.
    case Family::TsVector:
      return search_value(tsearch::vector(tsearch::VectorFrom::Binary, tsearch::Config::Simple, bytes, tsearch::Form::Exact));
    case Family::TsQuery:
      return search_value(tsearch::query(tsearch::QueryFrom::Binary, tsearch::Config::Simple, bytes, tsearch::Form::Exact));
    case Family::Bool:
    case Family::Integer:
    case Family::Float:
    case Family::Numeric:
    case Family::Date:
    case Family::Time:
    case Family::TimeTz:
    case Family::Timestamp:
    case Family::TextArray:
    case Family::RealArray:
    case Family::Config:
    case Family::Other: break;  // read by wire above, or refused by check_readable
  }
  throw TextError("binary format is not supported for a parameter of type " + oid_name(client), "0A000");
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
    case SqlKind::Name:
    case SqlKind::Enum: return sql::to_text(v, t);  // textsend, bpcharsend, namesend, enum_send: the text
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
    case SqlKind::TextArray: return text_array_send(sql::to_text(v, t), t);
    case SqlKind::TsVector:
    case SqlKind::TsQuery: return sql::to_text(v, t);  // tsvectorsend, tsquerysend: made as the statement ran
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
    case SqlKind::TsVector: return {3614, -1, -1};
    case SqlKind::TsQuery: return {3615, -1, -1};
    case SqlKind::Enum: return {enum_oid(t), 4, -1};
    // _text and _varchar, the typmod its elements'.
    case SqlKind::TextArray:
      if (t.length == 0) return {1009, -1, -1};
      return {1015, -1, t.length == kVarcharElements ? -1 : static_cast<std::int32_t>(t.length) + 4};
  }
  return {25, -1, -1};
}

}  // namespace bytecask::sql::pg
