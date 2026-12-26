// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// information_schema.cppm — the rows of the system relations
// (docs/catalog_design.md, *System relations*): information_schema.tables
// and information_schema.columns, built from one catalog when a statement
// scans them, encoded as a table's rows under its key. Nothing is stored.

module;
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.sql.information_schema;

export import bytecask.sql.catalog;
import bytecask.sql.text;
import bytecask.sql.jsonb;

export namespace bytecask::sql {

// The rows of system relation `id` over `cat`, as (key, row), in key order.
// `database` is table_catalog's value: the session's database. Empty for an
// id that is no system relation.
[[nodiscard]] auto system_rows(const Catalog& cat, std::uint32_t id, std::string_view database)
    -> std::vector<std::pair<Bytes, Bytes>>;

// The rows of `t`, an unnest_tables() relation, over an array's elements, as
// (key, row), in key order: one per element, in the array's order.
[[nodiscard]] auto unnest_rows(const Table& t, std::span<const std::optional<std::string>> elements)
    -> std::vector<std::pair<Bytes, Bytes>>;

}  // namespace bytecask::sql

namespace bytecask::sql {
namespace {

auto bytes_of(std::string_view s) -> Bytes {
  auto b = std::as_bytes(std::span{s.data(), s.size()});
  return {b.begin(), b.end()};
}

// The relation's schema as PostgreSQL names it.
auto schema_of(const Catalog& cat, std::uint32_t schema) -> std::string {
  return schema == kInformationSchema ? std::string{"information_schema"} : cat.schema_name(schema);
}

// A type as information_schema.columns' data_type writes it
// (format_type's name without its modifiers).
auto data_type(SqlType t) -> std::string_view {
  switch (t.kind) {
    case SqlKind::SmallInt: return "smallint";
    case SqlKind::Integer: return "integer";
    case SqlKind::BigInt: return "bigint";
    case SqlKind::Real: return "real";
    case SqlKind::Double: return "double precision";
    case SqlKind::Decimal:
    case SqlKind::Numeric: return "numeric";
    case SqlKind::Boolean: return "boolean";
    case SqlKind::Text: return "text";
    case SqlKind::Varchar: return "character varying";
    case SqlKind::Char: return "character";
    case SqlKind::Name: return "name";
    case SqlKind::Bytea: return "bytea";
    case SqlKind::Jsonb: return "jsonb";
    case SqlKind::Date: return "date";
    case SqlKind::Time: return "time without time zone";
    case SqlKind::TimeTz: return "time with time zone";
    case SqlKind::Timestamp: return "timestamp without time zone";
    case SqlKind::TimestampTz: return "timestamp with time zone";
    case SqlKind::Enum: return "USER-DEFINED";
    case SqlKind::TextArray: return "ARRAY";
    case SqlKind::TsVector: return "tsvector";
    case SqlKind::TsQuery: return "tsquery";
  }
  return "";
}

// A literal's type label as PostgreSQL's deparser writes it after '…':::
// an enum's name, qualified by its schema when that is not public.
auto type_label(const Catalog& cat, SqlType t) -> std::string {
  switch (t.kind) {
    case SqlKind::Char: return "bpchar";
    case SqlKind::Varchar: return "character varying";
    case SqlKind::Enum: {
      const auto& e = cat.types().at(t.length);
      return (e.schema == kPublicSchema ? "" : cat.schema_name(e.schema) + ".") + e.name;
    }
    case SqlKind::TextArray: return t.length == 0 ? "text[]" : "character varying[]";
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Decimal:
    case SqlKind::Numeric:
    case SqlKind::Boolean:
    case SqlKind::Text:
    case SqlKind::Name:
    case SqlKind::Bytea:
    case SqlKind::Jsonb:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: break;
  }
  return std::string{data_type(t)};
}

auto clock_text(const ClockDefault& c) -> std::string {
  using F = ClockDefault::Fn;
  auto timed = [&](std::string name) { return c.precision < 6 ? name + "(" + std::to_string(c.precision) + ")" : name; };
  switch (c.fn) {
    case F::CurrentDate: return "CURRENT_DATE";
    case F::CurrentTimestamp: return timed("CURRENT_TIMESTAMP");
    case F::LocalTime: return timed("LOCALTIME");
    case F::LocalTimestamp: return timed("LOCALTIMESTAMP");
    case F::CurrentTime: return timed("CURRENT_TIME");
    case F::CurrentUser: return "CURRENT_USER";
    case F::SessionUser: return "SESSION_USER";
    case F::CurrentCatalog: return "CURRENT_CATALOG";
    case F::CurrentSchema: return "CURRENT_SCHEMA";
  }
  return "";
}

// A column's default as PostgreSQL deparses the constant written plainly:
// a number bare (quoted and labelled when negative), a boolean bare, any
// other value quoted and labelled with its type ('x'::character varying).
// nullopt for no default.
auto default_text(const Catalog& cat, const Column& c) -> std::optional<std::string> {
  if (c.clock_default) return clock_text(*c.clock_default);
  if (std::holds_alternative<std::monostate>(c.default_value)) return std::nullopt;
  std::string text;
  if (const auto* d = std::get_if<double>(&c.default_value)) {
    char buf[64];
    auto r = c.sql.kind == SqlKind::Real ? std::to_chars(buf, buf + sizeof buf, static_cast<float>(*d))
                                         : std::to_chars(buf, buf + sizeof buf, *d);
    text.assign(buf, r.ptr);
  } else if (c.sql.kind == SqlKind::Jsonb) {
    const auto& b = std::get<Bytes>(c.default_value);
    if (!jsonb::value_text(jsonb::ByteView{b.data(), b.size()}, text).ok()) return std::nullopt;
  } else {
    text = cast_to_text(c.default_value, c.sql, SqlType{SqlKind::Text});
  }
  auto quoted = [&] {
    std::string q = "'";
    for (auto ch : text) {
      if (ch == '\'') q += '\'';
      q += ch;
    }
    return q + "'::" + type_label(cat, c.sql);
  };
  switch (c.sql.kind) {
    case SqlKind::Boolean: return text;
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Decimal:
    case SqlKind::Numeric: return text.starts_with('-') ? quoted() : text;
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Bytea:
    case SqlKind::Jsonb:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Enum:
    case SqlKind::TextArray:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: break;
  }
  return quoted();
}

auto character_maximum_length(SqlType t) -> std::optional<std::int64_t> {
  if (t.kind == SqlKind::Varchar || t.kind == SqlKind::Char) return t.length;
  return std::nullopt;
}

auto numeric_precision(SqlType t) -> std::optional<std::int64_t> {
  switch (t.kind) {
    case SqlKind::SmallInt: return 16;
    case SqlKind::Integer: return 32;
    case SqlKind::BigInt: return 64;
    case SqlKind::Real: return 24;
    case SqlKind::Double: return 53;
    case SqlKind::Decimal: return t.precision;
    case SqlKind::Numeric:
    case SqlKind::Boolean:
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Bytea:
    case SqlKind::Jsonb:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Enum:
    case SqlKind::TextArray:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: break;
  }
  return std::nullopt;
}

auto numeric_scale(SqlType t) -> std::optional<std::int64_t> {
  switch (t.kind) {
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt: return 0;
    case SqlKind::Decimal: return t.scale;
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Numeric:
    case SqlKind::Boolean:
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Bytea:
    case SqlKind::Jsonb:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Enum:
    case SqlKind::TextArray:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: break;
  }
  return std::nullopt;
}

using Cell = std::variant<std::monostate, std::int64_t, std::string>;

// Encodes rows of system relation `t`, each under the next row id.
class Rows {
public:
  explicit Rows(const Table& t) : t_{&t} {}

  void add(const std::vector<Cell>& cells) {
    RowWriter w{t_->layout};
    for (std::size_t i = 0; i < cells.size(); ++i) {
      const auto& col = t_->columns[i];
      auto ok = std::visit(
          [&](const auto& v) {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, std::monostate>) return w.set_null(col.id);
            if constexpr (std::is_same_v<V, std::int64_t>) return w.set_i64(col.id, v);
            if constexpr (std::is_same_v<V, std::string>) {
              auto b = bytes_of(col.sql.kind == SqlKind::Name ? std::string_view{v}.substr(0, 63) : std::string_view{v});
              return w.set_bytes(col.id, b);
            }
          },
          cells[i]);
      if (!ok) throw std::logic_error("a system relation's value of the wrong type");
    }
    if (!w.set_i64(t_->row_id()->id, ++next_)) throw std::logic_error("a system relation's row id");
    Bytes row;
    if (!w.finish(row)) throw std::length_error("a row of " + t_->name + " is over the value limit");
    Bytes key;
    if (!encode_pk_from_row(*t_, row, key)) throw std::logic_error("a system relation's row key");
    out_.emplace_back(std::move(key), std::move(row));
  }

  auto take() -> std::vector<std::pair<Bytes, Bytes>> { return std::move(out_); }

private:
  const Table* t_;
  std::int64_t next_{0};
  std::vector<std::pair<Bytes, Bytes>> out_;
};

// Every relation information_schema.tables lists, ordered by schema and
// name: (schema, name, table type, the table if it has columns to list).
struct Relation {
  std::string schema;
  std::string name;
  std::string_view type;
  const Table* table;
};

auto relations(const Catalog& cat) -> std::vector<Relation> {
  std::vector<Relation> out;
  for (const auto& [id, t] : cat.tables()) out.push_back({schema_of(cat, t.schema), t.name, "BASE TABLE", &t});
  for (const auto& [id, v] : cat.views()) out.push_back({schema_of(cat, v.schema), v.name, "VIEW", nullptr});
  for (const auto& [id, t] : system_tables()) out.push_back({schema_of(cat, t.schema), t.name, "VIEW", &t});
  std::ranges::sort(out, {}, [](const Relation& r) { return std::tie(r.schema, r.name); });
  return out;
}

}  // namespace

auto unnest_rows(const Table& t, std::span<const std::optional<std::string>> elements)
    -> std::vector<std::pair<Bytes, Bytes>> {
  Rows rows{t};
  const auto ordinality = t.column("ordinality") != nullptr;
  std::int64_t position = 0;
  for (const auto& e : elements) {
    std::vector<Cell> cells{e ? Cell{*e} : Cell{}};
    if (ordinality) cells.emplace_back(++position);
    rows.add(cells);
  }
  return rows.take();
}

auto system_rows(const Catalog& cat, std::uint32_t id, std::string_view database)
    -> std::vector<std::pair<Bytes, Bytes>> {
  const auto* t = cat.table(id);
  if (t == nullptr || !Table::system(id)) return {};
  Rows rows{*t};
  std::string db{database};
  for (const auto& r : relations(cat)) {
    if (id == kInformationSchemaTables) {
      rows.add({db, r.schema, r.name, std::string{r.type}});
      continue;
    }
    if (r.table == nullptr) continue;
    std::int64_t position = 0;
    for (const auto& c : r.table->columns) {
      if (c.hidden) continue;
      auto opt = [](std::optional<std::int64_t> v) -> Cell { return v ? Cell{*v} : Cell{}; };
      auto dflt = default_text(cat, c);
      auto not_null = !c.nullable;
      rows.add({db, r.schema, r.name, c.name, ++position, dflt ? Cell{*dflt} : Cell{}, std::string{not_null ? "NO" : "YES"},
                std::string{data_type(c.sql)}, opt(character_maximum_length(c.sql)), opt(numeric_precision(c.sql)),
                opt(numeric_scale(c.sql))});
    }
  }
  return rows.take();
}

}  // namespace bytecask::sql
