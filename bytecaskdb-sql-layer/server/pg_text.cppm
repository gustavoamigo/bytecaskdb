// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// pg_text.cppm — each SQL type as PostgreSQL's wire protocol names it (its
// OID, length and modifier), and its text format: a value written as
// PostgreSQL's output function writes it, and a parameter's text read as
// its input function reads it, for the forms docs/server_design.md (*Types
// and text*) lists. The text format itself is the layer's (sql/text.cppm),
// which string literals share. Pure functions: no I/O, no state.

module;
#include <cstdint>
#include <string>
#include <string_view>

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

// A parameter in binary format (docs/jsonb_design.md, *Wire format*, stage
// 1b): a text or varchar is its bytes, as textrecv reads them; a bytea its
// bytes; a jsonb the version byte 1 and its text, or the text alone when the
// client typed the parameter json (OID 114), as PostgreSQL 17's jsonb_recv
// and json_recv read them. Any other type is 0A000.
[[nodiscard]] inline auto from_binary(std::string_view bytes, const ParamInfo& p, std::int32_t client_oid) -> Value {
  if (p.path) throw TextError("binary format is not supported for a parameter of type text[]", "0A000");
  switch (p.type.kind) {
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Enum: return from_text(bytes, p);  // enum_recv reads the label's text
    case SqlKind::Bytea: {
      constexpr std::string_view kHex = "0123456789abcdef";
      std::string text = "\\x";
      text.reserve(2 + 2 * bytes.size());
      for (auto c : bytes) {
        const auto b = static_cast<unsigned char>(c);
        text.push_back(kHex[b >> 4]);
        text.push_back(kHex[b & 0xF]);
      }
      return from_text(text, p);
    }
    case SqlKind::Jsonb: {
      if (client_oid == kJsonOid) return from_text(bytes, p);
      if (bytes.empty()) throw TextError("insufficient data left in message", "08P01");
      if (bytes.front() != 1) {
        throw TextError("unsupported jsonb version number " + std::to_string(static_cast<unsigned char>(bytes.front())),
                        "XX000");
      }
      return from_text(bytes.substr(1), p);
    }
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Boolean:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Decimal:
    case SqlKind::Numeric:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::TextArray: break;
  }
  throw TextError("binary format is not supported for a parameter of this type: only text, varchar, bytea and jsonb",
                  "0A000");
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
    case SqlKind::Enum: return {enum_oid(t), 4, -1};
    // _text and _varchar, the typmod its elements'.
    case SqlKind::TextArray: return t.length == 0 ? TypeInfo{1009, -1, -1} : TypeInfo{1015, -1, static_cast<std::int32_t>(t.length) + 4};
  }
  return {25, -1, -1};
}

}  // namespace bytecask::sql::pg
