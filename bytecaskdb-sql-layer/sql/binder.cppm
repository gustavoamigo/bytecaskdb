// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// binder.cppm — resolves an AST against the catalog: table and column names to
// ids, each parameter's type from where it is used, column types and DEFAULT
// constants folded to the catalog's. A DML statement binds to its logical
// plan (logical.cppm), built directly: Get, Filter, Join, Project,
// Aggregate, Sort, Limit and the writes, over typed expressions.
//
// prototype: the seven forms only; replaced by the designed binder (#492).

module;
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.sql.binder;

export import bytecask.sql.logical;
import bytecask.sql.parser;
import bytecask.sql.text;
import bytecask.sql.jsonb;
import bytecask.sql.tsearch;

export namespace bytecask::sql::bound {

// A parameter as a client sees it: the declared type of the column of its
// first use, and whether every use assigns it (INSERT's VALUES, UPDATE's SET
// col = $n), so a value finer than a DECIMAL's scale may be rounded as
// PostgreSQL rounds on assignment. A compared or added parameter is not.
struct ParamInfo {
  SqlType type;
  bool assigned_only{true};
  // What it is to a client where `type` does not say: TEXT to the layer.
  enum class Role : std::uint8_t {
    Value,
    Path,      // a jsonb path's text[] (docs/jsonb_design.md, *Path arguments*): an array's text
    Searched,  // an argument of a text search function or @@, uncast. A client's json is no text there:
               // PostgreSQL has other functions for one (to_tsvector(json))
    Config,    // a text search configuration, a regconfig: its name
    Weight,    // setweight's weight, a "char"
    Weights    // ts_rank's weights, a real[]: an array's text
  };
  Role role{Role::Value};
};

// A constant of the statement that is the time, not a literal: its slot among
// `Bound::fixed` is filled with the statement's time each time it runs, not
// when it was compiled (docs/frontend_design.md, *The time*).
// The session functions are such constants too: their slots are filled with
// the session's user, the database's name or the schema (Kind::User,
// Catalog, Schema), so a cached plan serves every session. So is
// default_text_search_config (SearchConfig), a tsearch::Config's number. A Snapshot slot,
// pg_current_snapshot()::text, is filled by the runtime instead, from the
// snapshot each run reads (bc_params::snapshot_slots).
struct ClockSlot {
  enum class Kind { Date, Time, Timestamp, TimestampTz, User, Catalog, Schema, TimeTz, Snapshot, SearchConfig };
  std::uint32_t slot;  // index into Bound::fixed
  Kind kind;
  std::uint8_t precision;  // fractional digits of a time or timestamp, 0 to 6
};

// A bound statement: DDL as the catalog's statement values, names checked,
// types and defaults folded; anything else as its logical plan.
struct Bound {
  std::variant<Ddl, logical::NodePtr> stmt;
  std::vector<PhysType> param_types;  // $1 is [0]
  // For each parameter compared with a column (WHERE) or added to one (SET
  // col = col ± $n), its SQL type without the modifier (compared_type's
  // range; a DECIMAL operand's, 18 digits at its scale): what its value is
  // checked against before the plan runs, so a key, bound or operand
  // outside it is refused whatever the plan would read. One an UPDATE
  // assigns (SET col = $n) is checked against the column's whole type.
  // nullopt for one only an INSERT assigns, which the row builder checks in
  // column order, as PostgreSQL's assignment does.
  std::vector<std::optional<SqlType>> param_sql;
  // For each parameter param_sql checks, the table of the column it is
  // checked as: the object a BC_C_RANGE refusal names.
  std::vector<std::uint32_t> param_table;
  std::vector<ParamInfo> params;  // $1 is [0]
  // The values of the statement's constants, folded (docs/frontend_design.md,
  // *Literals*): the parameters after its own, in order. param_types holds
  // their types after the statement's own parameters'; param_sql,
  // param_table and params hold the statement's own only.
  std::vector<Datum> fixed;
  // The entries of `fixed` that are the time (CURRENT_DATE, LOCALTIME,
  // LOCALTIMESTAMP, CURRENT_TIMESTAMP): their values here are placeholders,
  // 0, which nothing may fold or check as the statement's value: a WHERE
  // compares a column with the reading the API puts there on each run.
  std::vector<ClockSlot> clocks;
  // Each uncorrelated subquery, run before the plan: it sets its hidden
  // parameters, among `fixed`'s, whose values there are NULL.
  std::vector<logical::Subquery> subqueries;
  // The views the statement was expanded through, each once, nested ones
  // included. A cached plan is good only while each still exists: ids are
  // never reused, so a dropped and recreated view is another id.
  std::vector<std::uint32_t> views;
  // The instances of tables the plan reads (Table::source): the logical plan
  // names them, so they live as long as it does.
  std::vector<std::unique_ptr<Table>> instances;
  // A cursor's query (ast::Select::row_key): how many trailing result columns
  // are the scanned table's primary key, hidden from the client, and that
  // table's storage id. 0 and 0 for a query that is no simple scan of one
  // table.
  std::uint32_t key_columns{0};
  std::uint32_t key_table{0};
  // An UPDATE or DELETE ... WHERE CURRENT OF: the primary key of its table
  // as that many parameters after the statement's own, bound by the
  // cursor's current row; key_table is the table.
  std::uint32_t key_params{0};
  // What binding it reported: folding a constant's text search
  // (docs/text_search_design.md). Each run of the plan reports it again.
  std::vector<tsearch::Notice> notices;
};

// The schema a name's qualifier names (docs/catalog_design.md, *Name
// resolution with schemas*): public for none, a session's one-schema path;
// a system schema's id (names.cppm); a user schema's; nullopt for a schema
// that does not exist.
[[nodiscard]] auto schema_id(std::string_view written, const Catalog& cat) -> std::optional<std::uint32_t>;
// Where a name as written is looked up: in its schema, or in
// kMissingSchema, where nothing is, when that schema does not exist.
[[nodiscard]] auto lookup_name(const ast::ObjectName& name, const Catalog& cat) -> QualifiedName;
// The name a CREATE of a relation (`relation`) or of a type or procedure
// writes: in its schema, which must exist (3F000) and be one the layer
// writes in (42501 in pg_catalog for a relation, else 0A000 for a system
// schema). docs/catalog_design.md, *System schema names*.
[[nodiscard]] auto creation_name(const ast::ObjectName& name, bool relation, const Catalog& cat, std::int32_t pos)
    -> QualifiedName;

// Throws ast::SqlError with a message and the position of the offending node.
// A CREATE SCHEMA binds to its own DDL, without its elements, which
// bind_schema_element binds one at a time.
[[nodiscard]] auto bind(const ast::Statement& stmt, const Catalog& cat) -> Bound;
// An element of CREATE SCHEMA, bound against `cat`, the catalog the schema
// (id `schema`) and the elements run before it made (docs/catalog_design.md,
// *Schema semantics*). Each unqualified name it reads resolves with the
// path (the new schema, then public): the first holding a relation of the
// name, of any kind, or, for GRANT ON DOMAIN or TYPE, a type. Throws the
// element's deferred refusal (42P16) first.
[[nodiscard]] auto bind_schema_element(const ast::SchemaElement& element, std::uint32_t schema, const Catalog& cat)
    -> Bound;
// The same with $1 .. $n of the types `fixed_params` gives, as PostgreSQL
// binds a statement with declared parameter types: a prepared statement's,
// bound again after a DDL (docs/transaction_design.md, *A transaction binds
// only against its own catalog*). A parameter so typed compared with an
// integer column of another width is taken, as PostgreSQL's cross-type
// operators take it, and range-checked as its own type; any other use the
// type does not fit is the binder's error, 42883 across type classes.
[[nodiscard]] auto bind(const ast::Statement& stmt, const Catalog& cat, std::span<const SqlType> fixed_params) -> Bound;

// The UPDATE that computes generated column `column` of `table` for each of
// its rows, setting nothing else: what follows the ADD COLUMN of one, in its
// transaction. `cat` is the catalog with the column.
[[nodiscard]] auto bind_generated_column(const Table& table, const Column& column, const Catalog& cat) -> Bound;

// CREATE TABLE AS's query, its parameters wanted although folding one of its
// constants raised a data exception at `pos` (docs/frontend_design.md, *The
// dialect*): that constant expression, a select-list item or a GROUP BY,
// WHERE, ON, HAVING or ORDER BY operand of `s` itself, replaced by NULL.
// Whether one was; a constant in a set operation's arm or a subquery is not
// looked for.
[[nodiscard]] auto null_failing_constant(ast::Select& s, std::int32_t pos) -> bool;

// A procedure's body (docs/procedures_design.md, *Compilation pipeline*).
// `frame` is a table that is no catalog's: its columns are the procedure's
// variables, each column's id its slot.
//
// An expression over the variables, as PL/pgSQL evaluates `x := expr`, a
// condition or a FOR bound: each variable becomes parameter $slot, and each
// constant parameter $n from `first_constant` on, its value and type
// appended to `constants`. With `target`, the variable it is assigned to, a
// constant is coerced to its type as an INSERT's is.
struct ProcedureConstants {
  std::vector<Datum> values;
  std::vector<SqlType> types;
  std::vector<tsearch::Notice> notices;  // of folding them
  std::vector<std::uint32_t> search_configs;  // the values that are default_text_search_config, each CALL's
};
[[nodiscard]] auto bind_procedure_expr(const std::string& text, const Table& frame, const Catalog& cat,
                                       std::uint32_t first_constant, ProcedureConstants& constants,
                                       const Column* target = nullptr) -> logical::Expr;

// An embedded statement: each variable it names becomes a parameter, $1
// onwards in the order first named; `param_vars` gives each one's slot. A
// name that is both a variable and a column of a table the statement reads
// or writes is 42702, as under plpgsql.variable_conflict = error. A
// variable used where its type is not the parameter's is refused (0A000).
struct ProcedureStatement {
  Bound bound;
  std::vector<std::uint32_t> param_vars;
};
[[nodiscard]] auto bind_procedure_statement(const std::string& sql, const Table& frame, const Catalog& cat)
    -> ProcedureStatement;

// Whether a value of type `from` may be stored as one of `to` without a
// conversion: the same physical type and decimal scale, and both integers,
// both text, or of one kind. A narrower `to` is checked when the value is
// stored (22003, 22001), as PostgreSQL's assignment cast checks it.
[[nodiscard]] auto assignable(SqlType from, SqlType to) -> bool;

// CALL's arguments as the values of `proc`'s arguments, one per argument:
// each a constant expression (a literal, a cast, TO_TIMESTAMP), read as its
// argument's type as an INSERT reads a constant for a column; an OUT
// argument's is NULL, as PostgreSQL ignores it. Throws ast::SqlError: 42883
// for the wrong number of arguments, 42601 for one that is not constant, and
// a value outside its type as an INSERT's would.
[[nodiscard]] auto call_arguments(const ast::Call& call, const Procedure& proc) -> std::vector<Datum>;

// A declared variable's type as PL/pgSQL gives its text (int, numeric(12,2)),
// read as a cast's type is: a qualifier other than pg_catalog, or
// pg_catalog with a grammar spelling (pg_catalog.integer), is refused.
// A type qualified by a user schema is resolved against `cat` as bind's is.
[[nodiscard]] auto declared_type(const std::string& text, const Catalog& cat) -> SqlType;

}  // namespace bytecask::sql::bound

namespace bytecask::sql::bound {

auto schema_id(std::string_view written, const Catalog& cat) -> std::optional<std::uint32_t> {
  if (written.empty() || written == "public") return kPublicSchema;
  if (auto id = system_schema(written); id != 0) return id;
  if (const auto* sc = cat.schema(written)) return sc->id;
  return std::nullopt;
}

auto lookup_name(const ast::ObjectName& name, const Catalog& cat) -> QualifiedName {
  if (name.schema.empty() && name.path_schema) return QualifiedName{*name.path_schema, name.name};
  return QualifiedName{schema_id(name.schema, cat).value_or(kMissingSchema), name.name};
}

namespace {

using ast::SqlError;

auto type_name(PhysType t) -> std::string {
  switch (t) {
    case PhysType::I64: return "bigint";
    case PhysType::Bytes: return "bytea";
    case PhysType::F64: return "double precision";
    case PhysType::Bool: return "boolean";
    case PhysType::Num: return "numeric";
    case PhysType::Jsonb: return "jsonb";
    case PhysType::TextArray: return "text[]";
    case PhysType::TsVector: return "tsvector";
    case PhysType::TsQuery: return "tsquery";
  }
  return "?";
}

// The catalog of the bind in progress, which a type name that is no
// built-in type's is looked up in (an enum's). Set by TypeScope for the
// span of one bind entry point, on its stack, and restored when it returns:
// a constant folded anywhere in the statement resolves its cast's type
// without the catalog passed down to every folding function.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
// TLS: scratch — a pointer to the catalog of the bind running on this
// thread, never read once that bind returns (TypeScope restores it).
thread_local const Catalog* bind_types = nullptr;
#pragma clang diagnostic pop

class TypeScope {
public:
  explicit TypeScope(const Catalog& cat) noexcept : prev_{bind_types} { bind_types = &cat; }
  TypeScope(const TypeScope&) = delete;
  TypeScope& operator=(const TypeScope&) = delete;
  ~TypeScope() { bind_types = prev_; }

private:
  const Catalog* prev_;
};

// Whether a constant folded since the scope was made called a function
// PostgreSQL 17 has as STABLE, which PostgreSQL does not fold: the fold
// leaves its value alone, and an expression stored with a table may not hold
// one (Binder::calls_mutable).
class MutableScope;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
// TLS: scratch — the innermost MutableScope on this thread's stack, null
// outside one (its destructor restores it).
thread_local MutableScope* mutable_scope = nullptr;
#pragma clang diagnostic pop

class MutableScope {
public:
  // `stored`: of an expression to be stored with a table that one such call
  // refuses (refuses()), as every scope inside it is. What it met, the scope
  // around it met.
  explicit MutableScope(bool stored = false) noexcept
      : prev_{mutable_scope}, stored_{stored || (prev_ != nullptr && prev_->stored_)}, passes_on_{stored} {
    mutable_scope = this;
  }
  MutableScope(const MutableScope&) = delete;
  MutableScope& operator=(const MutableScope&) = delete;
  ~MutableScope() {
    mutable_scope = prev_;
    note(passes_on_ && met_);
  }
  static void note(bool is_mutable = true) {
    if (is_mutable && mutable_scope != nullptr) mutable_scope->met_ = true;
  }
  // note(), and whether the call is not to be made, a NULL standing for its
  // value: PostgreSQL does not run it to refuse the expression, so what it
  // would raise is no error of the statement.
  [[nodiscard]] static auto refuses(bool is_mutable) -> bool {
    note(is_mutable);
    return is_mutable && mutable_scope != nullptr && mutable_scope->stored_;
  }
  [[nodiscard]] auto met() const -> bool { return met_; }

private:
  bool met_{false};
  MutableScope* prev_;
  bool stored_;
  bool passes_on_;
};

// An enum named `c` in the catalog of the bind in progress, unqualified in
// public: its type, its labels with it. A modifier is PostgreSQL's 42601.
auto enum_type_of(const ast::ColumnDefAst& c) -> std::optional<SqlType> {
  if (bind_types == nullptr) return std::nullopt;
  auto schema = schema_id(c.type_schema, *bind_types);
  if (!schema) return std::nullopt;
  const auto* t = bind_types->type(QualifiedName{*schema, c.type});
  if (t == nullptr || t->kind != TypeObject::Kind::Enum) return std::nullopt;
  if (!c.typmods.empty()) throw SqlError{"type modifier is not allowed for type \"" + c.type + "\"", c.pos};
  return t->as_column_type();
}

// tsvector and tsquery (docs/text_search_design.md).
constexpr auto is_search(SqlKind k) -> bool { return k == SqlKind::TsVector || k == SqlKind::TsQuery; }

// SQL type names as libpg_query canonicalises them, onto the stage-1 types of
// docs/types_design.md, and the enums of the catalog being bound against.
auto sql_type(const ast::ColumnDefAst& c) -> SqlType {
  // A user schema's type: an enum, or none usable, when only whether the
  // schema exists is left to tell, which bind's caller does
  // (ast::QualifiedTypeName).
  if (!c.type_schema.empty()) {
    if (auto e = enum_type_of(c)) return *e;
    throw ast::QualifiedTypeName{c.type_schema, c.type, c.pos};
  }
  auto no_mods = [&](SqlKind k) {
    if (!c.typmods.empty()) throw SqlError{"type " + c.type + " takes no modifier", c.pos};
    return SqlType{k};
  };
  if (c.type == "int2") return no_mods(SqlKind::SmallInt);
  if (c.type == "int4") return no_mods(SqlKind::Integer);
  if (c.type == "int8") return no_mods(SqlKind::BigInt);
  if (c.type == "float4") return no_mods(SqlKind::Real);
  if (c.type == "float8") return no_mods(SqlKind::Double);
  if (c.type == "bool") return no_mods(SqlKind::Boolean);
  if (c.type == "bytea") return no_mods(SqlKind::Bytea);
  if (c.type == "text") return no_mods(SqlKind::Text);
  if (c.type == "name") return no_mods(SqlKind::Name);
  if (c.type == "jsonb") return no_mods(SqlKind::Jsonb);
  if (c.type == "tsvector") return no_mods(SqlKind::TsVector);
  if (c.type == "tsquery") return no_mods(SqlKind::TsQuery);
  // Only a search function's argument is cast to one (config_argument).
  if (c.type == "regconfig") throw SqlError{"type regconfig is not supported yet", c.pos, kFeatureNotSupported};
  // json is stage 1c of docs/jsonb_design.md.
  if (c.type == "json") throw SqlError{"type json is not supported yet", c.pos, kFeatureNotSupported};
  if (c.type == "timestamp") return no_mods(SqlKind::Timestamp);
  if (c.type == "timestamptz") {
    // Precision 6 is the microseconds the type holds; a smaller one rounds
    // what is stored, which is not built yet.
    if (c.typmods.size() > 1 || (c.typmods.size() == 1 && c.typmods[0] != 6)) {
      throw SqlError{"a precision other than 6 on TIMESTAMP WITH TIME ZONE is not supported yet", c.pos};
    }
    return SqlType{SqlKind::TimestampTz};
  }
  if (c.type == "date") return no_mods(SqlKind::Date);
  if (c.type == "time") return no_mods(SqlKind::Time);
  if (c.type == "timetz") {
    // As TIMESTAMP WITH TIME ZONE: past 6 is 6, as PostgreSQL takes it.
    if (c.typmods.size() > 1 || (c.typmods.size() == 1 && c.typmods[0] < 6)) {
      throw SqlError{"a precision under 6 on TIME WITH TIME ZONE is not supported yet", c.pos, kFeatureNotSupported};
    }
    return SqlType{SqlKind::TimeTz};
  }
  // The bounds are the catalog's (sql_type_valid); a modifier out of a
  // field's range becomes an invalid field value for it to refuse.
  auto field = [](std::int32_t v) -> std::uint8_t { return std::in_range<std::uint8_t>(v) ? static_cast<std::uint8_t>(v) : 0; };
  if (c.type == "varchar") {
    if (c.typmods.empty()) return SqlType{SqlKind::Text};  // VARCHAR without a length is TEXT
    SqlType t{SqlKind::Varchar, std::in_range<std::uint32_t>(c.typmods[0]) ? static_cast<std::uint32_t>(c.typmods[0]) : 0};
    if (c.typmods.size() != 1 || !sql_type_valid(t)) throw SqlError{"VARCHAR takes one positive length", c.pos};
    return t;
  }
  if (c.type == "numeric") {
    auto limits = "precision 1 to " + std::to_string(kMaxDecimalPrecision) + " (it is stored in 64 bits), scale 0 to precision";
    // Without one it is a column's type alone (column_type) yet.
    if (c.typmods.empty()) {
      throw SqlError{"NUMERIC without a precision other than as a column's type is not supported yet", c.pos, kFeatureNotSupported};
    }
    if (c.typmods.size() > 2) throw SqlError{"NUMERIC takes a precision and a scale: " + limits, c.pos};
    auto p = c.typmods[0];
    auto sc = c.typmods.size() == 2 ? c.typmods[1] : 0;
    SqlType t{SqlKind::Decimal, 0, field(p), field(sc)};
    if (sc < 0 || !sql_type_valid(t)) {
      throw SqlError{"NUMERIC(" + std::to_string(p) + ", " + std::to_string(sc) + ") is not supported: " + limits, c.pos};
    }
    return t;
  }
  if (c.type == "bpchar") {
    // CHAR and CHARACTER arrive with the length 1; a bare bpchar, which
    // PostgreSQL leaves unbounded, has none.
    if (c.typmods.size() != 1) throw SqlError{"CHAR takes one positive length", c.pos};
    SqlType t{SqlKind::Char, std::in_range<std::uint32_t>(c.typmods[0]) ? static_cast<std::uint32_t>(c.typmods[0]) : 0};
    if (!sql_type_valid(t)) throw SqlError{"length for type char must be at least 1", c.pos};
    return t;
  }
  if (auto e = enum_type_of(c)) return *e;
  throw SqlError{"type " + c.type + " is not supported", c.pos};
}

// An array of TEXT or VARCHAR(n), one dimension (docs/types_design.md, *Arrays*).
auto array_type(const ast::ColumnDefAst& c) -> SqlType {
  auto element = std::string_view{c.type}.substr(0, c.type.size() - 2);
  if (element == "text" && c.typmods.empty()) return SqlType{SqlKind::TextArray};
  if (element == "varchar" && c.typmods.empty()) return SqlType{SqlKind::TextArray, kVarcharElements};
  if (element == "varchar" && c.typmods.size() == 1 && c.typmods[0] > 0) {
    return SqlType{SqlKind::TextArray, static_cast<std::uint32_t>(c.typmods[0])};
  }
  throw SqlError{"an array of other than text or varchar(n) is not supported yet", c.pos, kFeatureNotSupported};
}

// A cast's type, as a column definition names one.
auto cast_def(const ast::Expr& e) -> ast::ColumnDefAst {
  ast::ColumnDefAst c{"", e.cast_type, e.cast_typmods, false, false, std::nullopt, e.pos, {}};
  c.type_schema = e.cast_schema;
  return c;
}

// A cast's type: sql_type's, or an array of text or varchar(n).
auto cast_sql_type(const ast::Expr& e) -> SqlType {
  if (!e.cast_type.ends_with("[]")) return sql_type(cast_def(e));
  return array_type(cast_def(e));
}

// A number's text as a NUMERIC stores it (numeric_in): its error, at pos,
// the statement's.
auto numeric_bytes(std::string_view text, std::int32_t pos) -> Bytes {
  try {
    auto out = numeric_in(text);
    auto b = std::as_bytes(std::span{out.data(), out.size()});
    return {b.begin(), b.end()};
  } catch (const TextError& e) {
    throw SqlError{e.what(), pos, known_sqlstate(e.sqlstate()).value_or(kInvalidTextRepresentation)};
  }
}

// A column definition's type: sql_type's, and NUMERIC (DEC, DECIMAL)
// without a precision, which only a column is declared as: a value of any
// digits, stored as its text (docs/types_design.md). A cast to it, a
// domain or a procedure argument of it still needs a precision.
auto column_type(const ast::ColumnDefAst& c) -> SqlType {
  if (c.type == "numeric" && c.typmods.empty()) return SqlType{SqlKind::Numeric};
  if (c.type.ends_with("[]")) return array_type(c);
  return sql_type(c);
}

// Why a literal is not a DECIMAL value: not of the form [-]digits[.digits],
// or more digits than any DECIMAL holds, so it cannot be scaled in an i64.
enum class DecimalRefusal { NotDecimal, TooWide };

// The literal [-]digits[.digits] scaled by 10^scale, rounded half away from
// zero. The column's precision is checked by out_of_range, not here.
auto scaled_decimal(std::string_view text, std::uint8_t scale) -> std::expected<std::int64_t, DecimalRefusal> {
  auto neg = !text.empty() && text[0] == '-';
  if (neg) text.remove_prefix(1);
  auto dot = text.find('.');
  auto whole = text.substr(0, dot);
  auto frac = dot == std::string_view::npos ? std::string_view{} : text.substr(dot + 1);
  auto digits = [](std::string_view d) { return std::ranges::all_of(d, [](char ch) { return ch >= '0' && ch <= '9'; }); };
  if ((whole.empty() && frac.empty()) || !digits(whole) || !digits(frac)) {
    return std::unexpected(DecimalRefusal::NotDecimal);
  }
  // Leading zeros are no digits: "0.5" has none before the point, so it fits
  // NUMERIC(4, 4).
  while (!whole.empty() && whole[0] == '0') whole.remove_prefix(1);
  if (whole.size() + scale > kMaxDecimalPrecision) return std::unexpected(DecimalRefusal::TooWide);
  std::int64_t v = 0;
  for (auto ch : whole) v = v * 10 + (ch - '0');
  for (std::uint8_t i = 0; i < scale; ++i) v = v * 10 + (i < frac.size() ? frac[i] - '0' : 0);
  if (frac.size() > scale && frac[scale] >= '5') ++v;
  return neg ? -v : v;
}

// A REAL or DOUBLE PRECISION DEFAULT parsed as its own type, so it is
// rounded once, as PostgreSQL's float4in and float8in round: a REAL parsed
// through a double would round twice near a float midpoint. So the catalog
// holds what a row stores. A literal that overflows, or underflows to zero,
// is out of range, as there; one that rounds to a denormal is kept.
template <typename T>
auto parse_number(const ast::Literal& l, SqlType t) -> double {
  using K = ast::Literal::Kind;
  if (l.kind != K::Integer && l.kind != K::Number) {
    throw SqlError{"DEFAULT is not a constant of type " + sql_type_name(t), l.pos};
  }
  T v = 0;
  auto [end, ec] = std::from_chars(l.text.data(), l.text.data() + l.text.size(), v);
  if (end != l.text.data() + l.text.size() || (ec != std::errc{} && ec != std::errc::result_out_of_range)) {
    throw SqlError{"DEFAULT is not a constant of type " + sql_type_name(t), l.pos};
  }
  if (ec == std::errc::result_out_of_range) throw SqlError{"DEFAULT out of range for type " + sql_type_name(t), l.pos};
  return static_cast<double>(v);
}

auto input_error(const TextError& e, std::int32_t pos) -> SqlError;

// A DEFAULT constant folded to the column's stored value.
auto fold_default(const ast::Literal& l, SqlType t, std::string_view column) -> Datum {
  using K = ast::Literal::Kind;
  auto bad = [&] [[noreturn]] { throw SqlError{"DEFAULT is not a constant of type " + sql_type_name(t), l.pos}; };
  if (l.kind == K::Null) return std::monostate{};
  switch (t.kind) {
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt: {
      std::int64_t v = 0;
      if (l.kind != K::Integer) bad();
      auto [end, ec] = std::from_chars(l.text.data(), l.text.data() + l.text.size(), v);
      if (ec != std::errc{} || end != l.text.data() + l.text.size()) bad();
      if (out_of_range(t, v)) throw SqlError{"DEFAULT out of range for type " + sql_type_name(t), l.pos};
      return v;
    }
    case SqlKind::Decimal: {
      if (l.kind != K::Integer && l.kind != K::Number) bad();
      auto v = scaled_decimal(l.text, t.scale);
      if (!v && v.error() == DecimalRefusal::NotDecimal) bad();
      if (!v || out_of_range(t, *v)) throw SqlError{"DEFAULT out of range for type " + sql_type_name(t), l.pos};
      return *v;
    }
    case SqlKind::Real: return parse_number<float>(l, t);
    case SqlKind::Double: return parse_number<double>(l, t);
    case SqlKind::Boolean:
      if (l.kind != K::Bool) bad();
      return l.b;
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Text: {
      if (l.kind != K::String) bad();
      auto b = std::as_bytes(std::span{l.text.data(), l.text.size()});
      if (auto why = out_of_range(t, b)) {
        throw SqlError{"DEFAULT is not a " + sql_type_name(t) + ": " + *why, l.pos};
      }
      if (t.kind == SqlKind::Name) b = name_prefix(b);
      return Bytes(b.begin(), b.end());
    }
    case SqlKind::Numeric: {
      // Its numeric_out text, as an INSERT stores it.
      if (l.kind == K::Bool) {
        throw SqlError{"column \"" + std::string{column} +
                           "\" is of type numeric but default expression is of type boolean",
                       l.pos, kDatatypeMismatch};
      }
      if (l.kind != K::Integer && l.kind != K::Number && l.kind != K::String) bad();
      return numeric_bytes(l.text, l.pos);
    }
    case SqlKind::Jsonb:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: {
      // Its text read as the type's input function reads it, stored as the
      // rows store it; a number or a boolean is PostgreSQL's 42804, as an
      // INSERT of one is.
      if (l.kind == K::Integer || l.kind == K::Number || l.kind == K::Bool) {
        throw SqlError{"column \"" + std::string{column} + "\" is of type " + sql_type_name(t) + " but default expression is of type " +
                           (l.kind == K::Bool ? "boolean" : l.kind == K::Integer ? "integer" : "numeric"),
                       l.pos, kDatatypeMismatch}
            .with_notes("", "You will need to rewrite or cast the expression.");
      }
      if (l.kind != K::String) bad();
      if (is_search(t.kind)) {
        try {
          return default_of_text(t, from_text(l.text, t, true)).value();
        } catch (const TextError& e) {
          throw input_error(e, l.pos);
        }
      }
      Bytes value;
      auto r = jsonb::parse_value(l.text, value);
      if (!r.ok()) {
        if (r.status != jsonb::Status::Data) throw std::logic_error{"a jsonb DEFAULT that does not encode"};
        const auto& err = *r.error;
        throw SqlError{err.message, l.pos, err.state}.with_notes(err.detail, err.hint, err.context);
      }
      return value;
    }
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
      throw SqlError{"a DEFAULT for type " + sql_type_name(t) + " is not supported yet", l.pos};
    case SqlKind::Bytea:
    case SqlKind::TextArray:
    case SqlKind::Enum: {
      // Its bytes, as byteain reads them; a label, as enum_in reads it (22P02
      // for one the type lacks); an array's text, as array_in reads it.
      if (l.kind != K::String) bad();
      try {
        return from_text(l.text, t, true);
      } catch (const TextError& e) {
        throw SqlError{e.what(), l.pos, known_sqlstate(e.sqlstate()).value_or(kInvalidTextRepresentation)};
      }
    }
  }
  bad();
}

// The groups PostgreSQL's casts and operators sort the types into. Numbers
// compare with and assign to each other; a string takes a value of any type
// on assignment; no other pair meets.
// jsonb is a class of its own: PostgreSQL puts it in category U, and it
// meets no other type but text in a cast and a string column on assignment.
// An enum is a class of its own too: it meets only its own type, and a
// string in a cast or on assignment to a string column.
// tsvector and tsquery meet only their own type, and a string the same way.
enum class TypeClass { Number, Temporal, Boolean, String, Bytea, Jsonb, Enum, Array, TsVector, TsQuery };

constexpr auto type_class(SqlKind k) -> TypeClass {
  switch (k) {
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Decimal:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Numeric: return TypeClass::Number;
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz: return TypeClass::Temporal;
    case SqlKind::Boolean: return TypeClass::Boolean;
    case SqlKind::Text:
    case SqlKind::Varchar:
    case SqlKind::Char:
    case SqlKind::Name: return TypeClass::String;
    case SqlKind::Bytea: return TypeClass::Bytea;
    case SqlKind::Jsonb: return TypeClass::Jsonb;
    case SqlKind::Enum: return TypeClass::Enum;
    case SqlKind::TextArray: return TypeClass::Array;
    case SqlKind::TsVector: return TypeClass::TsVector;
    case SqlKind::TsQuery: return TypeClass::TsQuery;
  }
  std::unreachable();
}

// Whether PostgreSQL compares two date or time types by a STABLE function: a
// cast of one, or a comparison of the two, which is as mutable.
auto compare_mutable(SqlKind a, SqlKind b) -> bool {
  return type_class(a) == TypeClass::Temporal && type_class(b) == TypeClass::Temporal && (cast_mutable(a, b) || cast_mutable(b, a));
}

// The SQLSTATE PostgreSQL refuses a value of type `from` meeting a column of
// type `to` with: 42804 for an assignment, 42883 for a comparison (no such
// operator). None where PostgreSQL casts, and the layer, which holds the two
// as different physical types, does not yet: that stays 42601.
auto type_refusal(SqlKind from, SqlKind to, bool assignment) -> std::optional<SqlState> {
  auto a = type_class(from);
  auto b = type_class(to);
  if (a == b || (assignment && b == TypeClass::String)) return std::nullopt;
  return assignment ? kDatatypeMismatch : kUndefinedFunction;
}

// type_refusal of two types, which two enums of different types are too, and
// text[] compared with varchar[], which only assign to each other.
auto type_refusal(const SqlType& from, const SqlType& to, bool assignment) -> std::optional<SqlState> {
  if (from.kind == SqlKind::Enum && to.kind == SqlKind::Enum && from.length != to.length) {
    return assignment ? kDatatypeMismatch : kUndefinedFunction;
  }
  auto arrays = from.kind == SqlKind::TextArray && to.kind == SqlKind::TextArray;
  if (arrays && !assignment && unmodified_array(from) != unmodified_array(to)) return kUndefinedFunction;
  return type_refusal(from.kind, to.kind, assignment);
}

// PostgreSQL's 42804 for a value of type `from` assigned to a column of
// type `to`, with its HINT.
auto assignment_mismatch(const std::string& column, const std::string& to, const std::string& from, std::int32_t pos) -> SqlError {
  return SqlError{"column \"" + column + "\" is of type " + to + " but expression is of type " + from, pos, kDatatypeMismatch}
      .with_notes("", "You will need to rewrite or cast the expression.");
}

// ------------------------------------------------------------- constants

// A constant expression, folded when the statement is bound
// (docs/frontend_design.md, *Literals*): a literal, or unary + or -, + or -
// of constants. Its value is in its type's representation, a numeric's
// scaled by 10^scale, and its type PostgreSQL's: an integer literal is an
// INTEGER, or a BIGINT past it; a number with a point or an exponent a
// numeric of no declared precision at the scale it is written with
// (SqlType{Decimal, 0, 0, scale}), within 18 digits; TRUE and FALSE
// BOOLEAN. A string literal and NULL are of no type yet (`unknown`):
// PostgreSQL types one by its use and reads a string with that type's input
// function, and alone in a select list it is TEXT.
struct Constant {
  Datum value;
  SqlType type;
  bool unknown{false};
  std::string text;  // an unknown string's bytes
  std::int32_t pos{-1};
};

constexpr std::int64_t kDecimalLimit = kPowersOfTen[kMaxDecimalPrecision];  // 10^18: past every DECIMAL

auto numeric_type(std::uint8_t scale) -> SqlType { return SqlType{SqlKind::Decimal, 0, 0, scale}; }

auto is_integer(SqlType t) -> bool {
  return t.kind == SqlKind::SmallInt || t.kind == SqlKind::Integer || t.kind == SqlKind::BigInt;
}

// A type as PostgreSQL's messages name it.
auto pg_type_name(SqlType t) -> std::string {
  switch (t.kind) {
    case SqlKind::Varchar: return "character varying";
    case SqlKind::Char: return "character";
    case SqlKind::Decimal:
    case SqlKind::Numeric: return "numeric";
    case SqlKind::Timestamp: return "timestamp without time zone";
    case SqlKind::TimestampTz: return "timestamp with time zone";
    case SqlKind::Time: return "time without time zone";
    case SqlKind::TimeTz: return "time with time zone";
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt:
    case SqlKind::Real:
    case SqlKind::Double:
    case SqlKind::Boolean:
    case SqlKind::Text:
    case SqlKind::Name:
    case SqlKind::Bytea:
    case SqlKind::Jsonb:
    case SqlKind::Date:
    case SqlKind::TsVector:
    case SqlKind::TsQuery:
    case SqlKind::Enum: return sql_type_name(t);
    case SqlKind::TextArray: return t.length == 0 ? "text[]" : "character varying[]";
  }
  return sql_type_name(t);
}

// A Clock expression as a refusal names it: the clock's family, or the
// session function as written.
auto is_session_name(std::string_view f) -> bool {
  return f == "current_user" || f == "current_role" || f == "user" || f == "session_user" || f == "current_catalog" ||
         f == "current_schema";
}
auto clock_words(const ast::Expr& e) -> std::string {
  if (!is_session_name(e.func)) return "CURRENT_DATE, LOCALTIME and LOCALTIMESTAMP";
  std::string out;
  for (auto ch : e.func) out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
  return out;
}

// A form the layer does not take yet: 42601, where PostgreSQL runs it.
[[noreturn]] void not_yet(const std::string& what, std::int32_t pos) {
  SqlError refused{what + " is not supported yet", pos};
  refused.mark_unsupported();
  throw refused;
}
// A gap PostgreSQL's dialect has and the layer refuses as PostgreSQL refuses
// a feature it lacks (0A000).
[[noreturn]] void not_supported(const std::string& what, std::int32_t pos) {
  SqlError refused{what + " is not supported yet", pos, kFeatureNotSupported};
  refused.mark_unsupported();
  throw refused;
}

// A type qualified by a user schema, as PostgreSQL 17 refuses it: 3F000
// when the schema does not exist, else 42704, no domain or shell type
// being a usable type yet (docs/catalog_design.md, *A type name is resolved
// whole*).
auto qualified_type_error(const ast::QualifiedTypeName& e, const Catalog& cat) -> SqlError {
  auto schema = schema_id(e.schema(), cat);
  if (!schema) return e;
  const auto* t = cat.type(QualifiedName{*schema, e.name()});
  if (t != nullptr) return SqlError{"type " + e.schema() + "." + e.name() + " is not supported", e.pos(), kFeatureNotSupported};
  return SqlError{"type \"" + e.schema() + "." + e.name() + "\" does not exist", e.pos(), kUndefinedObject};
}

// 3F000 for a schema that does not exist, as PostgreSQL 17 words it.
auto missing_schema(const std::string& schema, std::int32_t pos) -> SqlError {
  return SqlError{"schema \"" + schema + "\" does not exist", pos, kInvalidSchemaName};
}

// A name a CREATE writes (docs/catalog_design.md, *System schema names*):
// in its schema, which must exist (3F000) and be one the layer writes in.
// A relation in pg_catalog is PostgreSQL's 42501; a domain, type or
// procedure there, anything in information_schema and a temporary object,
// which PostgreSQL creates, are 0A000.
auto created_name(const ast::ObjectName& n, bool relation, const Catalog& cat, std::int32_t pos) -> QualifiedName {
  if (n.schema == "pg_catalog" || n.schema == "pg_toast") {
    if (relation) {
      throw SqlError{"permission denied to create \"" + n.written() + "\"", pos, kInsufficientPrivilege}.with_notes(
          "System catalog modifications are currently disallowed.", "");
    }
    not_supported("creating a domain, type or procedure in " + n.schema, pos);
  }
  if (n.schema == "information_schema") not_supported("creating an object in information_schema", pos);
  if (n.schema == "pg_temp") not_supported("creating a temporary object", pos);
  auto id = schema_id(n.schema, cat);
  if (!id) throw missing_schema(n.schema, pos);
  return QualifiedName{*id, n.name};
}

// A name a DROP names, in its schema; nullopt for a schema that does not
// exist under IF EXISTS (skipped_schema), 3F000 without it. A name of a
// system schema is looked for there, where nothing is.
auto dropped_name(const ast::ObjectName& n, bool if_exists, const Catalog& cat, std::int32_t pos)
    -> std::optional<QualifiedName> {
  if (auto id = schema_id(n.schema, cat)) return QualifiedName{*id, n.name};
  if (!if_exists) throw missing_schema(n.schema, pos);
  return std::nullopt;
}

auto skipped_schema(const ast::ObjectName& n) -> Ddl {
  return Ddl{SkippedDdl{"schema \"" + n.schema + "\" does not exist, skipping"}};
}


// A Clock expression where the layer does not take it: a session function
// is a gap of PostgreSQL's dialect (0A000), the clock keeps its 42601.
[[noreturn]] void refuse_clock(const ast::Expr& e, const std::string& where) {
  if (is_session_name(e.func)) not_supported(clock_words(e) + " " + where, e.pos);
  not_yet(clock_words(e) + " " + where, e.pos);
}

// A NAME met with another string type where PostgreSQL resolves a union
// (CASE, COALESCE, a set operation): it keeps the first's type, a VARCHAR
// giving way to a NAME. A TEXT first is TEXT, which every string is. A
// NAME made of another string's value would be cut to 63 bytes, which the
// layer does not do in an expression yet: refused (0A000).
void name_union(SqlType first, SqlType next, const std::string& what, std::int32_t pos) {
  if (first.kind == next.kind || (first.kind != SqlKind::Name && next.kind != SqlKind::Name)) return;
  if (first.kind == SqlKind::Text) return;
  not_supported(what + " of " + pg_type_name(first) + " and " + pg_type_name(next) + ", a name made of another string type", pos);
}

// What a NUMERIC of no precision does not do yet: compare, order, group,
// compute, aggregate or cast (0A000). It is stored as its text, and
// byte equality is not numeric equality (1.5 = 1.50).
[[noreturn]] void refuse_numeric(const std::string& what, std::int32_t pos) {
  throw SqlError{what + " (NUMERIC without a precision) is not supported yet", pos, kFeatureNotSupported};
}

// The types the layer carries but does not compare, order, group, compute
// or aggregate but by COUNT yet (0A000): a NUMERIC of no precision. jsonb
// and arrays compare by their sort keys (docs/jsonb_design.md, stage 2;
// docs/arrays_design.md), a tsvector and a tsquery by their bytes.
constexpr auto uncompared(SqlKind k) -> bool { return k == SqlKind::Numeric; }

// The types it does not order (0A000): two text search values are equal or
// not, and the order of their bytes is not PostgreSQL's.
constexpr auto unordered(SqlKind k) -> bool { return uncompared(k) || is_search(k); }

// 0A000 for `what` ("ORDER BY") a value of an uncompared or unordered type,
// `noun` a column or a value.
[[noreturn]] void refuse_uncompared(SqlType t, const std::string& what, const std::string& noun, std::int32_t pos) {
  if (t.kind == SqlKind::Numeric) refuse_numeric(what + " a NUMERIC " + noun, pos);
  not_supported(what + " a " + pg_type_name(t) + " " + noun, pos);
}

auto integer_constant(std::int64_t v, std::int32_t pos) -> Constant {
  return {v, SqlType{std::in_range<std::int32_t>(v) ? SqlKind::Integer : SqlKind::BigInt}, false, {}, pos};
}

// A number as PostgreSQL's numeric input reads it, [digits][.digits][e[+-]n],
// at the scale it is written with: the digits after the point, less the
// exponent, and none below 0 (".2E+2" is 20, "2.2E-2" 0.022 at scale 3).
auto numeric_constant(std::string_view written, std::int32_t pos) -> Constant {
  auto text = written;
  auto negative = !text.empty() && text.front() == '-';  // PostgreSQL's grammar folds a minus into the literal
  if (negative) text.remove_prefix(1);
  auto e_at = text.find_first_of("eE");
  auto mantissa = text.substr(0, e_at);
  std::int64_t exp = 0;
  if (e_at != std::string_view::npos) {
    auto x = text.substr(e_at + 1);
    if (!x.empty() && x.front() == '+') x.remove_prefix(1);
    auto [end, ec] = std::from_chars(x.data(), x.data() + x.size(), exp);
    if (x.empty() || ec != std::errc{} || end != x.data() + x.size()) not_yet("the numeric literal " + std::string{written}, pos);
  }
  auto dot = mantissa.find('.');
  auto frac = dot == std::string_view::npos ? std::int64_t{0} : std::ssize(mantissa) - std::ssize(mantissa.substr(0, dot)) - 1;
  std::string digits;
  for (auto ch : mantissa) {
    if (ch != '.') digits.push_back(ch);
  }
  // Too far from 0 either way to be 18 digits at its scale.
  if (exp > 18 || exp < -18) not_yet("a numeric literal of more than 18 digits", pos);
  auto scale = std::max<std::int64_t>(0, frac - exp);
  auto shift = exp - frac + scale;  // the zeros after the digits: >= 0
  auto first = digits.find_first_not_of('0');
  auto significant = first == std::string::npos ? 0 : std::ssize(digits) - static_cast<std::ptrdiff_t>(first);
  if (significant + shift > kMaxDecimalPrecision || scale > kMaxDecimalPrecision) {
    not_yet("a numeric literal of more than 18 digits", pos);
  }
  std::int64_t v = 0;
  for (auto ch : digits) v = v * 10 + (ch - '0');
  v *= kPowersOfTen[static_cast<std::size_t>(shift)];
  return {negative ? -v : v, numeric_type(static_cast<std::uint8_t>(scale)), false, {}, pos};
}

auto literal_constant(const ast::Literal& l) -> Constant {
  using K = ast::Literal::Kind;
  switch (l.kind) {
    case K::Null: return {std::monostate{}, SqlType{SqlKind::Text}, true, {}, l.pos};
    case K::Bool: return {l.b, SqlType{SqlKind::Boolean}, false, {}, l.pos};
    case K::String: {
      auto b = std::as_bytes(std::span{l.text.data(), l.text.size()});
      return {Bytes(b.begin(), b.end()), SqlType{SqlKind::Text}, true, l.text, l.pos};
    }
    case K::Integer: {
      std::int64_t v = 0;
      auto [end, ec] = std::from_chars(l.text.data(), l.text.data() + l.text.size(), v);
      if (ec == std::errc{} && end == l.text.data() + l.text.size()) return integer_constant(v, l.pos);
      return numeric_constant(l.text, l.pos);  // PostgreSQL types an integer past BIGINT as numeric
    }
    case K::Number: return numeric_constant(l.text, l.pos);
  }
  std::unreachable();
}

// Where e starts: the leftmost position among it and its operands, as
// PostgreSQL's exprLocation reports an expression (`a + 1` at `a`, not
// `+`).
auto leftmost(const ast::Expr& e) -> std::int32_t {
  auto out = e.pos;
  auto take = [&](std::int32_t p) {
    if (p >= 0 && (out < 0 || p < out)) out = p;
  };
  if (e.lhs) take(leftmost(*e.lhs));
  if (e.rhs) take(leftmost(*e.rhs));
  for (const auto& a : e.args) take(leftmost(a));
  return out;
}

// x op ANY (array) or x op ALL (array), as the parser writes them.
// The end of PostgreSQL's HINT for an operator or function it does not find.
constexpr auto kCasts = "You might need to add explicit type casts.";

auto is_array_any(const ast::Expr& e) -> bool {
  return e.kind == ast::Expr::Kind::Func && (e.func == "any" || e.func == "all");
}

auto is_constant(const ast::Expr& e) -> bool;
auto fold(const ast::Expr& e) -> Constant;
auto is_search_name(std::string_view name) -> bool;
auto search_type_of(std::string_view name) -> std::optional<SqlKind>;

// What an expression is as it is written. It is found in one walk from the
// operands out: what an operator is depends on what its operands are, and to
// ask them again at each operator would walk a chain of them once for each.
struct Shape {
  bool constant{false};             // folded before the statement runs
  bool array{false};
  std::optional<SqlKind> search{};  // a tsvector or a tsquery
};

// Whether a text search call reads default_text_search_config, where that is
// told by its arguments: @@ of a text, ts_headline's three, and the functions
// that may name a configuration.
auto reads_default_config(const ast::Expr& e, const std::vector<Shape>& args) -> bool;

// The shape of x || y or x && y, of theirs. A tsvector or a tsquery beside
// a string literal or a $n is joined to it as another; beside a text it is
// its text that is joined.
auto shape_of_pair(const ast::Expr& e, const Shape& x, const Shape& y) -> Shape {
  auto untyped = [](const ast::Expr& a) { return a.kind == ast::Expr::Kind::Literal || a.kind == ast::Expr::Kind::Param; };
  Shape out{.array = e.func == "||" && (x.array || y.array)};
  if (x.search && y.search) {
    if (x.search == y.search) out.search = x.search;
  } else if (x.search && untyped(e.args[1])) {
    out.search = x.search;
  } else if (y.search && untyped(e.args[0])) {
    out.search = y.search;
  }
  // An array operator is bound over its constants, as of any values.
  const auto of_arrays = !x.search && !y.search && (e.func == "&&" || out.array);
  out.constant = !of_arrays && x.constant && y.constant;
  return out;
}

// `leaf` gives the shape of a column, a $n or a scalar subquery; it is asked
// only where the shape depends on it.
template <typename Leaf>
auto shape_of(const ast::Expr& e, const Leaf& leaf) -> Shape {
  using K = ast::Expr::Kind;
  auto of = [&](const ast::Expr& x) { return shape_of(x, leaf); };
  // Of the branches of a conditional: an array where one is, a tsvector or a
  // tsquery where the first that is one or the other is.
  auto one_of = [](Shape a, const Shape& b) -> Shape {
    return {.constant = a.constant && b.constant, .array = a.array || b.array, .search = a.search ? a.search : b.search};
  };
  switch (e.kind) {
    case K::Column:
    case K::Param:
    case K::Subquery: return leaf(e);
    case K::Cast: {
      Shape out{.constant = is_constant(*e.rhs), .array = e.cast_type.ends_with("[]")};
      if (e.cast_schema.empty() && e.cast_type == "tsvector") out.search = SqlKind::TsVector;
      if (e.cast_schema.empty() && e.cast_type == "tsquery") out.search = SqlKind::TsQuery;
      return out;
    }
    case K::Coalesce: {
      Shape out{.constant = true};
      for (const auto& a : e.args) out = one_of(out, of(a));
      return out;
    }
    case K::NullIf: {
      const auto a = of(*e.lhs);
      const auto b = of(*e.rhs);
      return {.constant = a.constant && b.constant, .array = a.array || (b.array && a.constant && fold(*e.lhs).unknown), .search = a.search};
    }
    case K::Case: {
      Shape out{.constant = !e.lhs || is_constant(*e.lhs)};
      for (std::size_t i = 0; i < e.args.size(); ++i) {
        if (i % 2 == 0) {
          out.constant = is_constant(e.args[i]) && out.constant;
        } else {
          out = one_of(out, of(e.args[i]));
        }
      }
      return e.rhs ? one_of(out, of(*e.rhs)) : out;
    }
    case K::Func: break;
    case K::Const:
    case K::Literal:
    case K::Plus:
    case K::Neg:
    case K::Add:
    case K::Sub:
    case K::Mul:
    case K::Div:
    case K::Compare:
    case K::IsNull:
    case K::Not:
    case K::And:
    case K::Or:
    case K::Aggregate:
    case K::Star:
    case K::Clock:
    case K::Default: return {.constant = is_constant(e)};
  }
  if (e.func == "||" || e.func == "&&") return shape_of_pair(e, of(e.args[0]), of(e.args[1]));
  if (e.func == "@@" || is_search_name(e.func)) {
    std::vector<Shape> args;
    for (const auto& a : e.args) args.push_back(of(a));
    const auto settled = tsearch::Scope::config().has_value() || !reads_default_config(e, args);
    return {.constant = settled && std::ranges::all_of(args, &Shape::constant), .search = search_type_of(e.func)};
  }
  // An array call is bound over its constants, as of any values, and x op ANY
  // (array) too; random(lo, hi) draws anew at each evaluation; unnest gives
  // rows, not a value.
  if (std::ranges::contains(ast::kArrayFunctions, e.func)) {
    static constexpr std::array<std::string_view, 6> kMakeArrays{"string_to_array", "array_append", "array_prepend",
                                                                 "array_cat",       "array_remove", "array_replace"};
    return {.array = std::ranges::contains(kMakeArrays, e.func)};
  }
  if (e.func == "subscript" || e.func == "random" || e.func == "unnest" || is_array_any(e)) return {};
  if (e.func == "@>" || e.func == "<@") {
    const auto a = of(e.args[0]);
    const auto b = of(e.args[1]);
    return {.constant = !a.array && !b.array && a.constant && b.constant};
  }
  return {.constant = std::ranges::all_of(e.args, is_constant), .array = e.func == "array"};
}

// With the columns, the parameters and the subqueries unknown.
auto shape_of(const ast::Expr& e) -> Shape {
  return shape_of(e, [](const ast::Expr&) { return Shape{}; });
}

// Whether e is folded before the statement runs: a value of no column, $n,
// subquery, clock or random number, nor of the session's text search
// configuration, unless that is known (tsearch::Scope).
auto is_constant(const ast::Expr& e) -> bool {
  using K = ast::Expr::Kind;
  switch (e.kind) {
    case K::Const:
    case K::Literal: return true;
    case K::Plus:
    case K::Neg:
    case K::Cast:
    case K::IsNull: return is_constant(*e.rhs);
    case K::Add:
    case K::Sub:
    case K::Mul:
    case K::Div:
    case K::Compare:
    case K::NullIf: return is_constant(*e.lhs) && is_constant(*e.rhs);
    case K::Coalesce:
    case K::Not:
    case K::And:
    case K::Or: return std::ranges::all_of(e.args, is_constant);
    case K::Case:
      return (!e.lhs || is_constant(*e.lhs)) && (!e.rhs || is_constant(*e.rhs)) && std::ranges::all_of(e.args, is_constant);
    case K::Func: return shape_of(e).constant;
    case K::Column:
    case K::Param:
    case K::Aggregate:
    case K::Star:
    case K::Clock:
    case K::Default:
    case K::Subquery: return false;
  }
  return false;
}

// Whether e has one value for the whole statement: it is a constant, or is
// computed from constants as the statement runs, as a search in the session's
// configuration is.
auto is_settled(const ast::Expr& e) -> bool {
  using K = ast::Expr::Kind;
  switch (e.kind) {
    case K::Column:
    case K::Param:
    case K::Aggregate:
    case K::Star:
    case K::Clock:
    case K::Default:
    case K::Subquery: return false;
    case K::Const:
    case K::Literal:
    case K::Plus:
    case K::Neg:
    case K::Add:
    case K::Sub:
    case K::Mul:
    case K::Div:
    case K::Compare:
    case K::Cast:
    case K::IsNull:
    case K::Not:
    case K::And:
    case K::Or:
    case K::Case:
    case K::Coalesce:
    case K::NullIf: break;
    case K::Func:
      if (e.func == "random" || e.func == "unnest") return false;
      break;
  }
  return (!e.lhs || is_settled(*e.lhs)) && (!e.rhs || is_settled(*e.rhs)) && std::ranges::all_of(e.args, is_settled);
}

// An integer or numeric constant as a numeric: its scaled value and scale.
struct Scaled {
  std::int64_t v;
  std::uint8_t scale;
};

auto scaled(const Constant& c) -> Scaled { return {std::get<std::int64_t>(c.value), decimal_scale(c.type)}; }

// v at a scale `up` places finer, or nullopt past 18 digits.
auto rescale(std::int64_t v, std::uint8_t up) -> std::optional<std::int64_t> {
  std::int64_t out = 0;
  if (__builtin_mul_overflow(v, kPowersOfTen[up], &out) || out >= kDecimalLimit || out <= -kDecimalLimit) return std::nullopt;
  return out;
}

enum class Arith { Add, Sub, Mul, Div };

constexpr auto arith_text(Arith op) -> std::string_view {
  switch (op) {
    case Arith::Add: return "+";
    case Arith::Sub: return "-";
    case Arith::Mul: return "*";
    case Arith::Div: return "/";
  }
  return "+";
}

// The integer type PostgreSQL's operators give two integers: the wider of
// the two (int2 + int2 is int2, int2 + int4 int4).
auto wider_integer(SqlType x, SqlType y) -> SqlType {
  auto rank = [](SqlKind k) { return k == SqlKind::SmallInt ? 0 : k == SqlKind::Integer ? 1 : 2; };
  return SqlType{rank(x.kind) >= rank(y.kind) ? x.kind : y.kind};
}

// The type of x op y for integers, DECIMALs and DATE - DATE as PostgreSQL's
// operators type it, the one place the layer resolves it, for a constant and
// for columns alike: the wider integer of two integers; DATE - DATE an
// INTEGER count of days; with a numeric, + and - at the finer scale and * at
// the sum of the scales. A numeric quotient's scale depends on the operands'
// values (select_div_scale), so it has no type here: nullopt.
auto arith_type(Arith op, SqlType x, SqlType y) -> std::optional<SqlType> {
  if (is_integer(x) && is_integer(y)) return wider_integer(x, y);
  if (op == Arith::Sub && x.kind == SqlKind::Date && y.kind == SqlKind::Date) return SqlType{SqlKind::Integer};
  switch (op) {
    case Arith::Add:
    case Arith::Sub: return numeric_type(std::max(decimal_scale(x), decimal_scale(y)));
    case Arith::Mul: return numeric_type(static_cast<std::uint8_t>(decimal_scale(x) + decimal_scale(y)));
    case Arith::Div: return std::nullopt;
  }
  return std::nullopt;
}

auto is_temporal(SqlType t) -> bool { return type_class(t.kind) == TypeClass::Temporal; }

// x op y where either is a date or time type, as PostgreSQL 17 has the
// operators over the layer's types, its implicit casts (date to timestamp,
// time to interval) included. Returns for DATE - DATE, the one the layer
// takes; another PostgreSQL has (date +/- integer, a timestamp's or a time's
// difference, time scaled by a number, date + time with time zone, time with
// time zone +/- time, ...) is not supported yet (42601);
// time + time is ambiguous there (42725); any other pair has none (42883).
void temporal_operator(Arith op, SqlType x, SqlType y, std::int32_t pos) {
  auto text = pg_type_name(x) + " " + std::string{arith_text(op)} + " " + pg_type_name(y);
  auto date = [](SqlType t) { return t.kind == SqlKind::Date; };
  auto time = [](SqlType t) { return t.kind == SqlKind::Time; };
  auto timetz = [](SqlType t) { return t.kind == SqlKind::TimeTz; };
  auto stamp = [](SqlType t) { return t.kind == SqlKind::Timestamp || t.kind == SqlKind::TimestampTz; };
  auto int4 = [](SqlType t) { return t.kind == SqlKind::SmallInt || t.kind == SqlKind::Integer; };  // a bigint does not narrow
  auto number = [](SqlType t) { return type_class(t.kind) == TypeClass::Number; };
  auto exists = false;
  switch (op) {
    case Arith::Add:
      if (time(x) && time(y)) throw SqlError{"operator is not unique: " + text, pos, kAmbiguousFunction};
      exists = (date(x) && (int4(y) || time(y) || timetz(y))) || (date(y) && (int4(x) || time(x) || timetz(x))) ||
               (stamp(x) && time(y)) || (time(x) && stamp(y)) || (timetz(x) && time(y)) || (time(x) && timetz(y));
      break;
    case Arith::Sub:
      if (date(x) && date(y)) return;
      exists = (stamp(x) && (stamp(y) || date(y) || time(y))) || (date(x) && (int4(y) || stamp(y) || time(y))) ||
               (time(x) && time(y)) || (timetz(x) && time(y));
      break;
    case Arith::Mul: exists = (time(x) && number(y)) || (number(x) && time(y)); break;
    case Arith::Div: exists = time(x) && number(y); break;
  }
  if (exists) not_yet(text, pos);
  throw SqlError{"operator does not exist: " + text, pos, kUndefinedFunction};
}

// t op unknown (or unknown op t when untyped_left), where t is a date or time
// type and the other operand a $n, an unknown literal or NULL, as PostgreSQL
// 17 resolves it. Returns for -, where every such type has T - T and the
// unknown is read as t, but for a time with time zone, which has no T - T:
// its - reads the unknown as an interval. Otherwise the operator PostgreSQL picks is not supported yet
// (42601: time + interval, time scaled by a number, timestamp + interval,
// time with time zone - interval), or it has none it can pick: date or time
// with time zone + unknown is ambiguous (42725), and date, timestamp or time
// with time zone * or /, and unknown / time, have none (42883).
void temporal_untyped_operator(Arith op, SqlType t, bool untyped_left, std::int32_t pos) {
  auto text = untyped_left ? "unknown " + std::string{arith_text(op)} + " " + pg_type_name(t)
                           : pg_type_name(t) + " " + std::string{arith_text(op)} + " unknown";
  auto date = t.kind == SqlKind::Date;
  auto time = t.kind == SqlKind::Time;
  auto timetz = t.kind == SqlKind::TimeTz;
  auto exists = false;
  switch (op) {
    case Arith::Sub:
      if (!timetz) return;
      exists = !untyped_left;  // time with time zone - interval; unknown - time with time zone has none
      break;
    case Arith::Add:
      if (date || timetz) throw SqlError{"operator is not unique: " + text, pos, kAmbiguousFunction};
      exists = true;
      break;
    case Arith::Mul: exists = time; break;
    case Arith::Div: exists = time && !untyped_left; break;
  }
  if (exists) not_yet(text, pos);
  throw SqlError{"operator does not exist: " + text, pos, kUndefinedFunction};
}

// PostgreSQL's select_div_scale: the scale of the quotient of two numerics,
// from each operand's leading base-10000 digit (its value there and its
// weight, in groups of four digits from the point) and their scales. At
// least 16 significant digits, and at least the finer operand's scale.
auto div_scale(Scaled x, Scaled y) -> int {
  struct Leading {
    int weight;
    int first;
  };
  auto leading = [](Scaled v) -> Leading {
    if (v.v == 0) return {0, 0};
    auto magnitude = v.v < 0 ? -v.v : v.v;
    auto digits = 0;
    for (auto m = magnitude; m > 0; m /= 10) ++digits;
    auto top = digits - 1 - static_cast<int>(v.scale);  // the power of ten of its first digit
    auto weight = top >= 0 ? top / 4 : -((-top + 3) / 4);
    auto shift = static_cast<int>(v.scale) + 4 * weight;  // in [-3, 17]
    auto first = shift >= 0 ? magnitude / kPowersOfTen[static_cast<std::size_t>(shift)]
                            : magnitude * kPowersOfTen[static_cast<std::size_t>(-shift)];
    return {weight, static_cast<int>(first)};
  };
  auto a = leading(x);
  auto b = leading(y);
  auto qweight = a.weight - b.weight;
  if (a.first <= b.first) --qweight;
  constexpr auto kMinSignificantDigits = 16;
  constexpr auto kMaxDisplayScale = 1000;
  auto scale = kMinSignificantDigits - qweight * 4;
  scale = std::max({scale, static_cast<int>(x.scale), static_cast<int>(y.scale), 0});
  return std::min(scale, kMaxDisplayScale);
}

// x / y at scale `scale`, rounded half away from zero as PostgreSQL's
// division rounds; nullopt past 18 digits.
auto numeric_quotient(Scaled x, Scaled y, int scale) -> std::optional<std::int64_t> {
  if (x.v == 0) return 0;
  auto digits = [](std::int64_t v) {
    auto n = 0;
    for (auto m = v < 0 ? -v : v; m > 0; m /= 10) ++n;
    return n;
  };
  auto up = scale + static_cast<int>(y.scale) - static_cast<int>(x.scale);  // x.v * 10^up / y.v
  if (digits(x.v) + up - digits(y.v) >= static_cast<int>(kMaxDecimalPrecision) + 1) return std::nullopt;
  __int128 num = x.v < 0 ? -static_cast<__int128>(x.v) : x.v;
  for (auto i = 0; i < up; ++i) num *= 10;
  __int128 den = y.v < 0 ? -static_cast<__int128>(y.v) : y.v;
  auto q = (2 * num + den) / (2 * den);
  if (q >= kDecimalLimit) return std::nullopt;
  auto negative = (x.v < 0) != (y.v < 0);
  return static_cast<std::int64_t>(negative ? -q : q);
}

auto resolved(const Constant& k, SqlType t) -> Constant;
auto null_of_search(const ast::Expr& e) -> std::optional<Constant>;
auto cast_jsonb_out(const Constant& arg, SqlType t, std::int32_t pos) -> std::optional<Constant>;

// A typed jsonb constant (an unknown literal is not one until resolved).
auto is_jsonb(const Constant& c) -> bool { return !c.unknown && c.type.kind == SqlKind::Jsonb; }

// A constant's type as PostgreSQL names it in an operator error: an
// untyped literal or NULL is unknown.
auto operand_type_name(const Constant& c) -> std::string { return c.unknown ? "unknown" : pg_type_name(c.type); }

// PostgreSQL's 42883 for x op y of constants, with its HINT.
[[noreturn]] void no_operator(const Constant& x, std::string_view op, const Constant& y, std::int32_t pos) {
  throw SqlError{"operator does not exist: " + operand_type_name(x) + " " + std::string{op} + " " + operand_type_name(y), pos,
                 kUndefinedFunction}
      .with_notes("", "No operator matches the given name and argument types. You might need to add explicit type casts.");
}

// x op y, of integer or numeric constants, as PostgreSQL's operators type
// it (arith_type); the range checked as there (22003). Integer / truncates
// toward zero; a numeric quotient has PostgreSQL's own scale (div_scale),
// within 18 digits. A zero divisor is 22012, a NULL operand NULL (a divisor
// of NULL first: strict operators do not run). NULL beside a number is NULL
// of the number's type. Of a date or time type only DATE - DATE is taken
// (temporal_operator), an unknown literal or NULL beside the DATE read as one,
// as PostgreSQL resolves it.
auto arithmetic(const Constant& x, const Constant& y, Arith op, std::int32_t pos) -> Constant {
  auto text = std::string{arith_text(op)};
  // PostgreSQL's one arithmetic operator of jsonb is jsonb - text, integer
  // or text[], which fold() takes before this. Every other pair has no
  // operator (42883).
  if (is_jsonb(x) || is_jsonb(y)) no_operator(x, text, y, pos);
  auto null_untyped = [](const Constant& c) { return c.unknown && std::holds_alternative<std::monostate>(c.value); };
  if (null_untyped(x) && null_untyped(y)) not_yet("NULL " + text + " NULL", pos);
  // Two string literals: every operator of the name takes them (j -> 'a' -
  // 'b' parses as j -> ('a' - 'b')).
  if (x.unknown && y.unknown && !null_untyped(x) && !null_untyped(y)) {
    throw SqlError{"operator is not unique: unknown " + text + " unknown", pos, kAmbiguousFunction}.with_notes(
        "", "Could not choose a best candidate operator. You might need to add explicit type casts.");
  }
  if ((!x.unknown && is_temporal(x.type)) || (!y.unknown && is_temporal(y.type))) {
    if (x.unknown || y.unknown) {
      temporal_untyped_operator(op, x.unknown ? y.type : x.type, x.unknown, pos);  // returns for - only
      return arithmetic(x.unknown ? resolved(x, y.type) : x, y.unknown ? resolved(y, x.type) : y, op, pos);
    }
    temporal_operator(op, x.type, y.type, pos);  // returns for DATE - DATE only
  }
  for (const auto* c : {&x, &y}) {
    if (c->unknown && !null_untyped(*c)) not_yet("a string literal in arithmetic", c->pos);
    if (!c->unknown && !is_integer(c->type) && c->type.kind != SqlKind::Decimal && !is_temporal(c->type)) {
      throw SqlError{"operator does not exist: " + pg_type_name(x.type) + " " + text + " " + pg_type_name(y.type), pos,
                     kUndefinedFunction};
    }
  }
  auto both_integer = !null_untyped(x) && !null_untyped(y) && is_integer(x.type) && is_integer(y.type);
  auto is_null = [](const Constant& c) { return std::holds_alternative<std::monostate>(c.value); };
  auto is_zero = [&](const Constant& c) { return !is_null(c) && std::get<std::int64_t>(c.value) == 0; };
  if (op == Arith::Div && !is_null(x) && is_zero(y)) throw SqlError{"division by zero", pos, kDivisionByZero};
  auto numeric_quotient_of = op == Arith::Div && !null_untyped(x) && !null_untyped(y) && !both_integer;
  auto too_wide = [&] { not_yet("a numeric of more than 18 digits", pos); };
  // The quotient of two numerics is typed by the values it divides, so a
  // NULL operand leaves it a numeric of no scale.
  auto type = [&] {
    if (null_untyped(x)) return y.type;
    if (null_untyped(y)) return x.type;
    if (numeric_quotient_of) {
      if (is_null(x) || is_null(y)) return numeric_type(0);
      auto scale = div_scale(scaled(x), scaled(y));
      if (scale > static_cast<int>(kMaxDecimalPrecision)) too_wide();
      return numeric_type(static_cast<std::uint8_t>(scale));
    }
    return *arith_type(op, x.type, y.type);
  }();
  if (is_null(x) || is_null(y)) return {std::monostate{}, type, false, {}, pos};
  auto overflow_error = [&] {
    return SqlError{pg_type_name(type) + " out of range", pos, kNumericValueOutOfRange};
  };
  std::int64_t out = 0;
  if (is_integer(type)) {
    auto a = std::get<std::int64_t>(x.value);
    auto b = std::get<std::int64_t>(y.value);
    auto overflow = false;
    switch (op) {
      case Arith::Add: overflow = __builtin_add_overflow(a, b, &out); break;
      case Arith::Sub: overflow = __builtin_sub_overflow(a, b, &out); break;
      case Arith::Mul: overflow = __builtin_mul_overflow(a, b, &out); break;
      case Arith::Div:
        overflow = a == std::numeric_limits<std::int64_t>::min() && b == -1;
        if (!overflow) out = a / b;
        break;
    }
    if (overflow || out_of_range(type, out)) throw overflow_error();
    return {out, type, false, {}, pos};
  }
  if (op == Arith::Div) {
    auto q = numeric_quotient(scaled(x), scaled(y), type.scale);
    if (!q) too_wide();
    return {*q, type, false, {}, pos};
  }
  if (op == Arith::Mul) {
    // The product's scale is the sum of the scales: no rescaling, only the 18 digits.
    if (type.scale > kMaxDecimalPrecision || __builtin_mul_overflow(scaled(x).v, scaled(y).v, &out) || out >= kDecimalLimit ||
        out <= -kDecimalLimit) {
      too_wide();
    }
    return {out, type, false, {}, pos};
  }
  auto a = rescale(scaled(x).v, static_cast<std::uint8_t>(type.scale - scaled(x).scale));
  auto b = rescale(scaled(y).v, static_cast<std::uint8_t>(type.scale - scaled(y).scale));
  if (!a || !b) too_wide();
  out = op == Arith::Sub ? *a - *b : *a + *b;  // each below 10^18: no overflow
  if (out >= kDecimalLimit || out <= -kDecimalLimit) too_wide();
  return {out, type, false, {}, pos};
}

// A range check's SQLSTATE.
auto range_state(const std::string& why) -> SqlState {
  return known_sqlstate(range_sqlstate(why)).value_or(kNumericValueOutOfRange);
}

// A range check's message as a SqlError, with its SQLSTATE.
[[noreturn]] void out_of_type(const std::string& why, std::int32_t pos) { throw SqlError{why, pos, range_state(why)}; }

// A value's range check against its column's type `t`: a DECIMAL(p, s)'s
// with numeric's DETAIL, as PostgreSQL's assignment gives it.
[[noreturn]] void out_of_type(const std::string& why, std::int32_t pos, SqlType t) {
  if (t.kind != SqlKind::Decimal) out_of_type(why, pos);
  throw SqlError{why, pos, range_state(why)}.with_notes(decimal_overflow_detail(t), "");
}

auto is_number(SqlType t) -> bool { return is_integer(t) || t.kind == SqlKind::Decimal; }
auto is_float(SqlType t) -> bool { return t.kind == SqlKind::Real || t.kind == SqlKind::Double; }
// A NAME is one too: PostgreSQL's operators and functions take it as text.
auto is_string(SqlType t) -> bool { return t.kind == SqlKind::Text || t.kind == SqlKind::Varchar || t.kind == SqlKind::Name; }
// A string a column of this type takes: CHAR(n) is not is_string, whose LIKE,
// UNION and parameter rules are TEXT's and VARCHAR's.
auto holds_string(SqlType t) -> bool { return is_string(t) || t.kind == SqlKind::Char; }

auto bytes_of(std::string_view t) -> Bytes {
  auto b = std::as_bytes(std::span{t.data(), t.size()});
  return {b.begin(), b.end()};
}

// An input function's error reading unknown literal k: raised as
// PostgreSQL analyses the statement (SqlError::at_analysis), before it
// plans it.
[[noreturn]] void literal_input_error(const Constant& k, const std::string& why, SqlState state) {
  SqlError err{why, k.pos, state};
  err.mark_at_analysis();
  throw err;
}

// An input function's error as the statement's, its DETAIL and CONTEXT
// kept (jsonb_in has both).
auto input_error(const TextError& e, std::int32_t pos) -> SqlError {
  SqlError err{e.what(), pos, known_sqlstate(e.sqlstate()).value_or(kInvalidTextRepresentation)};
  if (e.detail().empty() && e.context().empty()) return err;
  return std::move(err).with_notes(std::string{e.detail()}, "", std::string{e.context()});
}

[[noreturn]] void literal_input_error(const Constant& k, const TextError& e) {
  auto err = input_error(e, k.pos);
  err.mark_at_analysis();
  throw err;
}

// Text read as a value of type t, as t's input function reads it, the
// range checked: what an unknown literal is where it meets t. `assigned`
// rounds a DECIMAL finer than its scale, as a cast or an assignment does.
// Of an unknown literal, an error is the analysis's; of a typed string
// (k.unknown false), the cast's, raised as the constant is folded.
auto read_as(const Constant& k, SqlType t, bool assigned) -> Datum {
  Datum d;
  try {
    d = from_text(k.text, t, assigned);
  } catch (const TextError& e) {
    if (k.unknown) literal_input_error(k, e);
    throw input_error(e, k.pos);
  }
  if (auto why = out_of_range(t, d)) {
    if (k.unknown) literal_input_error(k, *why, range_state(*why));
    out_of_type(*why, k.pos);
  }
  return d;
}

// An unknown literal beside a constant of type t, as PostgreSQL resolves
// it: of t's type; a numeric at the scale its text is written with.
auto resolved(const Constant& k, SqlType t) -> Constant {
  if (std::holds_alternative<std::monostate>(k.value)) return {std::monostate{}, t, false, {}, k.pos};
  if (t.kind == SqlKind::Decimal) {
    auto text = std::string_view{k.text};
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    auto body = text.substr(!text.empty() && text.front() == '-' ? 1 : 0);
    auto e_at = body.find_first_of("eE");
    auto mantissa = body.substr(0, e_at);
    auto digit = [](char ch) { return ch >= '0' && ch <= '9'; };
    auto points = std::ranges::count(mantissa, '.');
    auto exponent_ok = e_at == std::string_view::npos ||
                       (e_at + 1 < body.size() && std::ranges::all_of(body.substr(e_at + 1 + (body[e_at + 1] == '+' || body[e_at + 1] == '-')), digit) &&
                        e_at + 1 + (body[e_at + 1] == '+' || body[e_at + 1] == '-') < body.size());
    if (points > 1 || mantissa == "." || mantissa.empty() || !exponent_ok ||
        !std::ranges::all_of(mantissa, [&](char ch) { return digit(ch) || ch == '.'; })) {
      literal_input_error(k, "invalid input syntax for type numeric: \"" + k.text + "\"", kInvalidTextRepresentation);
    }
    auto c = numeric_constant(text, k.pos);
    return c;
  }
  return {read_as(k, t, false), t, false, {}, k.pos};
}

constexpr auto value_op_text(ast::ValueCompare op) -> std::string_view {
  switch (op) {
    case ast::ValueCompare::Eq: return "=";
    case ast::ValueCompare::Ne: return "<>";
    case ast::ValueCompare::Lt: return "<";
    case ast::ValueCompare::Le: return "<=";
    case ast::ValueCompare::Gt: return ">";
    case ast::ValueCompare::Ge: return ">=";
  }
  return "=";
}

constexpr std::int64_t kMicrosPerDay = 86'400'000'000;

// A temporal constant as a value of `to`, where the conversion loses
// nothing (the session time zone is UTC, so a timestamp and a timestamptz
// hold the same microseconds): the same kind; a date to a timestamp or a
// timestamptz; a timestamp to a timestamptz and back; a time to a time with
// time zone, at offset 0. nullopt otherwise.
auto exact_temporal(const Constant& k, SqlKind to) -> std::optional<Datum> {
  using K = SqlKind;
  if (std::holds_alternative<std::monostate>(k.value)) return std::nullopt;
  auto from = k.type.kind;
  if (from == to) return k.value;
  auto instant = [](K x) { return x == K::Timestamp || x == K::TimestampTz; };
  if (instant(from) && instant(to)) return k.value;
  if (from == K::Time && to == K::TimeTz) return timetz_pack({std::get<std::int64_t>(k.value), 0});
  if (from == K::Date && instant(to)) {
    auto days = std::get<std::int64_t>(k.value);
    constexpr auto kLimit = std::numeric_limits<std::int64_t>::max() / kMicrosPerDay;
    if (days > kLimit || days < -kLimit) return std::nullopt;
    return days * kMicrosPerDay;
  }
  return std::nullopt;
}

// The order of two values: below 0, 0 or above 0, as PostgreSQL's operator
// of their types orders them: numbers exactly, a float as a double with
// NaN above every value and equal to itself, strings and bytes bytewise
// (the layer's one collation, COLLATE "C"), FALSE before TRUE, a date or
// time by its value.
auto order(const Constant& x, const Constant& y, ast::ValueCompare op, std::int32_t pos) -> int {
  auto refuse = [&] [[noreturn]] {
    throw SqlError{"operator does not exist: " + pg_type_name(x.type) + " " + std::string{value_op_text(op)} + " " +
                       pg_type_name(y.type),
                   pos, kUndefinedFunction};
  };
  auto sign = [](auto a, auto b) { return a < b ? -1 : a > b ? 1 : 0; };
  if (is_number(x.type) && is_number(y.type)) {
    auto [a, sa] = scaled(x);
    auto [b, sb] = scaled(y);
    auto wa = static_cast<__int128>(a);
    auto wb = static_cast<__int128>(b);
    // Each below 10^19 at a scale of at most 18: aligned, within 10^37.
    for (auto i = sa; i < sb; ++i) wa *= 10;
    for (auto i = sb; i < sa; ++i) wb *= 10;
    return sign(wa, wb);
  }
  if ((is_float(x.type) || is_number(x.type)) && (is_float(y.type) || is_number(y.type))) {
    auto as_double = [](const Constant& c) {
      if (is_float(c.type)) return std::get<double>(c.value);
      auto text = to_text(c.value, c.type);
      double d = 0;
      (void)std::from_chars(text.data(), text.data() + text.size(), d);
      return d;
    };
    auto a = as_double(x);
    auto b = as_double(y);
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b) ? 0 : std::isnan(a) ? 1 : -1;
    return sign(a, b);
  }
  auto both = [&](SqlKind k) { return x.type.kind == k && y.type.kind == k; };
  if ((is_string(x.type) && is_string(y.type)) || both(SqlKind::Bytea) || both(SqlKind::TsVector) || both(SqlKind::TsQuery)) {
    const auto& a = std::get<Bytes>(x.value);
    const auto& b = std::get<Bytes>(y.value);
    auto c = std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end());
    return std::is_lt(c) ? -1 : std::is_gt(c) ? 1 : 0;
  }
  if (x.type.kind == SqlKind::Boolean && y.type.kind == SqlKind::Boolean) {
    return sign(std::get<bool>(x.value) ? 1 : 0, std::get<bool>(y.value) ? 1 : 0);
  }
  // Two of one enum: by position, the declared order.
  if (x.type.kind == SqlKind::Enum && x.type == y.type) {
    return sign(std::get<std::int64_t>(x.value), std::get<std::int64_t>(y.value));
  }
  if (type_class(x.type.kind) == TypeClass::Temporal && type_class(y.type.kind) == TypeClass::Temporal) {
    // PostgreSQL compares a date or a timestamp with a timestamptz as
    // timestamptz, and a time with a time with time zone as the latter; a
    // time with time zone meets no other type.
    auto tz = [](SqlType t) { return t.kind == SqlKind::TimeTz; };
    auto time = [](SqlType t) { return t.kind == SqlKind::Time || t.kind == SqlKind::TimeTz; };
    if ((tz(x.type) || tz(y.type)) && !(time(x.type) && time(y.type))) refuse();
    auto kind = x.type.kind == SqlKind::TimestampTz || y.type.kind == SqlKind::TimestampTz ? SqlKind::TimestampTz
                : tz(x.type) || tz(y.type)                                                 ? SqlKind::TimeTz
                                                                                           : x.type.kind;
    auto a = exact_temporal(x, kind);
    auto b = exact_temporal(y, kind);
    if (!a || !b) not_yet("comparing a " + pg_type_name(x.type) + " with a " + pg_type_name(y.type), pos);
    return sign(std::get<std::int64_t>(*a), std::get<std::int64_t>(*b));
  }
  refuse();
}

auto jsonb_value_of(const Constant& c, std::vector<std::byte>& value) -> jsonb::ByteView;

// The order of two jsonb constants: memcmp of their sort keys, the plan's
// own order (bc_jsonb_cmp), so a folded comparison agrees with a run one.
auto jsonb_order(const Constant& x, const Constant& y) -> int {
  std::vector<std::byte> xv;
  std::vector<std::byte> yv;
  std::vector<std::byte> xk;
  std::vector<std::byte> yk;
  if (!jsonb::sort_key_value(jsonb_value_of(x, xv), xk).ok() || !jsonb::sort_key_value(jsonb_value_of(y, yv), yk).ok()) {
    throw std::logic_error{"a jsonb constant with no sort key"};
  }
  auto o = std::lexicographical_compare_three_way(xk.begin(), xk.end(), yk.begin(), yk.end());
  return std::is_lt(o) ? -1 : std::is_gt(o) ? 1 : 0;
}

// The order of two array constants: memcmp of their sort keys, the plan's
// own order (bc_tarr_cmp).
auto array_order(const Constant& x, const Constant& y) -> int {
  auto key = [](const Constant& c) {
    const auto& b = std::get<Bytes>(c.value);
    Bytes out(text_array_sort_key_bound(b.size()));
    auto n = text_array_sort_key(std::string_view{reinterpret_cast<const char*>(b.data()), b.size()}, out);
    if (!n) throw std::logic_error{"an array constant with no sort key"};
    out.resize(*n);
    return out;
  };
  auto o = key(x) <=> key(y);
  return std::is_lt(o) ? -1 : std::is_gt(o) ? 1 : 0;
}

// x op y, of constants: a BOOLEAN, NULL if either is. An unknown literal
// takes the other side's type; two compare as text; two jsonb, or two
// arrays, by their sort keys; two text search values, whose exact texts are
// equal where they are, by those.
auto compare_constants(Constant x, Constant y, ast::ValueCompare op, std::int32_t pos) -> Constant {
  if (!x.unknown && !y.unknown && type_refusal(x.type, y.type, false)) {
    throw SqlError{"operator does not exist: " + pg_type_name(x.type) + " " + std::string{value_op_text(op)} + " " +
                       pg_type_name(y.type),
                   pos, kUndefinedFunction};
  }
  if (x.unknown && y.unknown) {
    x.unknown = y.unknown = false;  // text: their bytes, or NULL
  } else if (x.unknown) {
    x = resolved(x, y.type);
  } else if (y.unknown) {
    y = resolved(y, x.type);
  }
  if (op != ast::ValueCompare::Eq && op != ast::ValueCompare::Ne && unordered(x.type.kind)) {
    refuse_uncompared(x.type, "an ordered comparison of", "value", pos);
  }
  if (std::holds_alternative<std::monostate>(x.value) || std::holds_alternative<std::monostate>(y.value)) {
    return {std::monostate{}, SqlType{SqlKind::Boolean}, false, {}, pos};
  }
  MutableScope::note(compare_mutable(x.type.kind, y.type.kind));
  // jsonb with jsonb (an unknown literal beside it read by jsonb_in above).
  auto arrays = x.type.kind == SqlKind::TextArray && y.type.kind == SqlKind::TextArray;
  auto o = is_jsonb(x) && is_jsonb(y) ? jsonb_order(x, y) : arrays ? array_order(x, y) : order(x, y, op, pos);
  auto truth = [&] {
    switch (op) {
      case ast::ValueCompare::Eq: return o == 0;
      case ast::ValueCompare::Ne: return o != 0;
      case ast::ValueCompare::Lt: return o < 0;
      case ast::ValueCompare::Le: return o <= 0;
      case ast::ValueCompare::Gt: return o > 0;
      case ast::ValueCompare::Ge: return o >= 0;
    }
    return false;
  }();
  return {truth, SqlType{SqlKind::Boolean}, false, {}, pos};
}

auto text_of(const Constant& c) -> std::string;

// A cast PostgreSQL has that the layer does not take yet (cast_refusal), as
// the constant fold and a cast computed per row refuse it alike.
void refuse_cast(SqlType from, SqlType to, std::int32_t pos) {
  switch (cast_refusal(from, to)) {
    case CastRefusal::None: return;
    case CastRefusal::Length: not_yet(to.kind == SqlKind::Varchar ? "a cast to VARCHAR(n)" : "a cast to CHAR(n)", pos);
    case CastRefusal::Numeric:
      refuse_numeric(from.kind == SqlKind::Numeric ? "a cast of a NUMERIC to " + pg_type_name(to) : "a cast to NUMERIC", pos);
    case CastRefusal::FloatText: not_yet("a cast of a floating-point value to text", pos);
    case CastRefusal::CharInput: not_supported("a cast of a CHAR(n) value to " + pg_type_name(to), pos);
    case CastRefusal::JsonbDecimal:
      not_supported("a cast of jsonb to numeric(" + std::to_string(to.precision) + "," + std::to_string(to.scale) + ")", pos);
  }
}

// PostgreSQL's 42846 for a pair cast_kind has no cast for.
[[noreturn]] void no_cast(SqlType from, SqlType to, std::int32_t pos) {
  throw SqlError{"cannot cast type " + pg_type_name(from) + " to " + pg_type_name(to), pos, kCannotCoerce};
}

// A typed constant cast to t, by the one cast table (cast_kind) and the
// cast functions of sql/text.cppm, the ones a value cast per row is cast by
// (docs/frontend_design.md, *Casts of an expression*): a relabel keeps the
// value; jsonb to a boolean or a number is stage 3's (cast_jsonb_out); a
// pair with no cast is 42846 and one the layer does not take yet is
// refused (refuse_cast), a NULL of it included. An error is the cast
// function's, at the cast.
auto fold_cast(const Constant& arg, SqlType t, std::int32_t pos) -> Constant {
  using K = SqlKind;
  auto kind = cast_kind(arg.type, t);
  if (kind == CastKind::None) no_cast(arg.type, t, pos);
  refuse_cast(arg.type, t, pos);
  if (arg.type.kind == K::Jsonb && kind == CastKind::Function) return *cast_jsonb_out(arg, t, pos);
  auto result = [&](Datum v) -> Constant { return {std::move(v), t, false, {}, pos}; };
  if (std::holds_alternative<std::monostate>(arg.value)) return result(std::monostate{});
  if (kind == CastKind::Relabel) return result(arg.value);
  if (MutableScope::refuses(cast_mutable(arg.type.kind, t.kind))) return result(std::monostate{});
  try {
    const auto& v = arg.value;
    if (is_string(t)) return result(bytes_of(cast_to_text(v, arg.type, t)));
    if (holds_string(arg.type) || arg.type.kind == K::TextArray) {
      const auto& b = std::get<Bytes>(v);
      return result(cast_from_text(std::string_view{reinterpret_cast<const char*>(b.data()), b.size()}, t));
    }
    if (type_class(arg.type.kind) == TypeClass::Temporal) {
      return result(convert_temporal(std::get<std::int64_t>(v), arg.type.kind, t.kind));
    }
    if (arg.type.kind == K::Boolean) return result(std::int64_t{std::get<bool>(v) ? 1 : 0});
    if (t.kind == K::Boolean) return result(std::get<std::int64_t>(v) != 0);
    if (is_float(arg.type)) {
      auto d = std::get<double>(v);
      if (is_integer(t)) return result(float_to_integer(d, t));
      if (t.kind == K::Decimal) return result(float_to_decimal(d, arg.type.kind == K::Real, t));
      return result(t.kind == K::Real ? double_to_real(d) : d);
    }
    // An integer or a DECIMAL.
    auto n = std::get<std::int64_t>(v);
    if (is_float(t)) {
      if (arg.type.kind == K::Decimal) return result(decimal_to_float(n, arg.type.scale, t.kind == K::Real));
      return result(t.kind == K::Real ? integer_to_real(n) : static_cast<double>(n));
    }
    return result(rescale_decimal(n, decimal_scale(arg.type), t));
  } catch (const TextError& e) {
    if (!is_search(t.kind)) throw input_error(e, pos);
    // PostgreSQL's syntax error in a tsquery is no data exception, but raised as one is.
    auto err = input_error(e, -1);
    if (err.sqlstate() != kQueryCanceled.view()) err.mark_at_folding(pos);
    throw err;
  }
}

// type 'text', '…'::type and CAST(… AS type): a string literal read as the
// type, as its input function reads it (cast_from_text), a DECIMAL rounded
// to its scale; NULL of the type; a typed constant cast by fold_cast. A cast
// to VARCHAR(n) or CHAR(n), which PostgreSQL's cast truncates or pads, is
// not taken yet.
auto cast_constant(const ast::Expr& e, const Constant& arg) -> Constant {
  // jsonb_numeric: a NUMERIC of no precision, which no other cast gives yet.
  if (is_jsonb(arg) && e.cast_type == "numeric" && e.cast_typmods.empty() && e.cast_schema.empty()) {
    return *cast_jsonb_out(arg, SqlType{SqlKind::Numeric}, e.pos);
  }
  auto t = cast_sql_type(e);
  if (t.kind == SqlKind::Varchar) not_yet("a cast to VARCHAR(n)", e.pos);
  if (t.kind == SqlKind::Char) not_yet("a cast to CHAR(n)", e.pos);
  if (!arg.unknown) return fold_cast(arg, t, e.pos);
  if (std::holds_alternative<std::monostate>(arg.value)) return {std::monostate{}, t, false, {}, e.pos};
  try {
    return {cast_from_text(arg.text, t), t, false, {}, e.pos};
  } catch (const TextError& err) {
    literal_input_error(arg, err);
  }
}

// A conditional's branch, folded. A runtime error (SQLSTATE class 22, or a
// text search function's) is kept, not thrown, and so are the notices:
// PostgreSQL raises them only if the branch is evaluated, and a branch the
// conditional does not reach is not. A literal its own type refuses is no
// such error: PostgreSQL reads it before it evaluates anything.
struct Branch {
  std::optional<Constant> value;  // beside a text search function's error, a NULL of the type it gives
  std::optional<SqlError> error;
  std::vector<tsearch::Notice> notices;
  bool calls_mutable{false};  // MutableScope's
};

auto fold_branch(const ast::Expr& e) -> Branch {
  tsearch::Scope own{tsearch::Scope::limits(), tsearch::Scope::config()};
  const MutableScope calls;
  try {
    auto value = fold(e);
    return {std::move(value), std::nullopt, own.take_notices(), calls.met()};
  } catch (const SqlError& err) {
    if (err.at_analysis() || (!err.sqlstate().starts_with("22") && !err.at_folding())) throw;
    return {null_of_search(e), err, {}, calls.met()};
  }
}

// The branch is evaluated: its notices and the functions it calls are the
// statement's.
void reached(const Branch& b) {
  for (const auto& n : b.notices) tsearch::Scope::add(n);
  MutableScope::note(b.calls_mutable);
}

// NOT, AND or OR of constants, in SQL's three-valued logic: AND is false
// where an operand is, else NULL where one is, else true; OR the mirror. An
// operand must be a BOOLEAN or an unknown literal (42804). A runtime error
// of an operand is raised only if the result depends on it, as for a
// conditional.
auto fold_boolean(const ast::Expr& e) -> Constant {
  using K = ast::Expr::Kind;
  auto word = e.kind == K::Not ? "NOT" : e.kind == K::And ? "AND" : "OR";
  const auto decisive = e.kind == K::Or;  // the value that settles the result
  std::vector<std::optional<bool>> values;  // nullopt: NULL
  std::optional<SqlError> failed;
  for (const auto& a : e.args) {
    auto b = fold_branch(a);
    if (e.kind == K::Not || !std::ranges::contains(values, std::optional{decisive})) reached(b);
    if (b.error) {
      failed = b.error;
      continue;
    }
    auto c = *b.value;
    if (c.unknown) c = resolved(c, SqlType{SqlKind::Boolean});
    if (c.type.kind != SqlKind::Boolean) {
      throw SqlError{std::string{"argument of "} + word + " must be type boolean, not type " + pg_type_name(c.type), a.pos,
                     kDatatypeMismatch};
    }
    values.push_back(std::holds_alternative<std::monostate>(c.value) ? std::nullopt : std::optional{std::get<bool>(c.value)});
  }
  auto boolean = [&](std::optional<bool> v) -> Constant {
    return {v ? Datum{*v} : Datum{std::monostate{}}, SqlType{SqlKind::Boolean}, false, {}, e.pos};
  };
  if (e.kind == K::Not) {
    if (failed) throw *failed;
    return boolean(values[0] ? std::optional{!*values[0]} : std::nullopt);
  }
  if (std::ranges::contains(values, std::optional{decisive})) return boolean(decisive);
  if (failed) throw *failed;
  if (std::ranges::any_of(values, [](const auto& v) { return !v; })) return boolean(std::nullopt);
  return boolean(!decisive);
}

// The type of CASE, COALESCE or the branches of one, as PostgreSQL's union
// rules resolve it: the unknown literals give way to the others, which
// must be of one class (42804); integers widen to the widest, a numeric
// to a numeric; all unknown is TEXT. `what` names the construct.
auto common_type(const std::vector<const Constant*>& parts, const std::string& what, std::int32_t pos) -> SqlType {
  const Constant* first = nullptr;
  auto type = SqlType{SqlKind::Text};
  for (const auto* c : parts) {
    if (c->unknown) continue;
    if (first == nullptr) {
      first = c;
      type = c->type;
      if (type.kind == SqlKind::Varchar) type = SqlType{SqlKind::Text};
      continue;
    }
    if (type_class(type.kind) != type_class(c->type.kind)) {
      throw SqlError{what + " types " + pg_type_name(type) + " and " + pg_type_name(c->type) + " cannot be matched", c->pos,
                     kDatatypeMismatch};
    }
    if (is_float(type) || is_float(c->type)) not_yet(what + " of floating-point values", pos);
    if (is_number(type)) {
      if (type.kind == SqlKind::Decimal || c->type.kind == SqlKind::Decimal) {
        type = numeric_type(0);  // NUMERIC of no scale: each value keeps its own, as PostgreSQL's
      } else {
        auto rank = [](SqlType t) { return t.kind == SqlKind::SmallInt ? 0 : t.kind == SqlKind::Integer ? 1 : 2; };
        if (rank(c->type) > rank(type)) type = c->type;
      }
    } else if (type.kind != c->type.kind && is_string(type) && is_string(c->type)) {
      name_union(first->type, c->type, what, pos);
      type = SqlType{SqlKind::Text};
    } else if (type.kind == SqlKind::TextArray && c->type.kind == SqlKind::TextArray) {
      if (type != c->type) type = unmodified_array(type);
    } else if (type.kind != c->type.kind) {
      not_yet(what + " of " + pg_type_name(type) + " and " + pg_type_name(c->type), pos);
    }
  }
  return type;
}

// c as a value of the common type t: an unknown literal read as t, an
// integer widened to a numeric, which keeps its value and so its scale.
auto as_common(const Constant& c, SqlType t) -> Constant {
  auto out = c.unknown ? resolved(c, t) : c;
  out.unknown = false;
  out.pos = c.pos;
  if (std::holds_alternative<std::monostate>(out.value)) {
    out.type = t;
    return out;
  }
  out.type = t.kind == SqlKind::Decimal ? numeric_type(scaled(out).scale) : t;
  return out;
}

// The result of a conditional: the selected branch (nullptr for NULL),
// typed with the common type of `parts`, every branch counted. A branch
// that raises and is not selected leaves the type unknown to us, but for a
// text search function's: refused.
auto conditional_result(const std::vector<Branch>& parts, const Branch* selected, const std::string& what, std::int32_t pos)
    -> Constant {
  std::vector<const Constant*> known;
  for (const auto& b : parts) {
    if (b.error && !b.value && &b != selected) not_yet("a branch of " + what + " that raises an error and is not taken", pos);
    if (b.value) known.push_back(&*b.value);
  }
  if (selected != nullptr && selected->error) throw *selected->error;
  if (selected != nullptr) reached(*selected);
  auto type = common_type(known, what, pos);
  for (const auto* c : known) (void)as_common(*c, type);  // an unknown literal that is not a value of the type: 22P02
  if (selected == nullptr) return {std::monostate{}, type, false, {}, pos};
  return as_common(*selected->value, type);
}

auto is_null(const Constant& c) -> bool { return std::holds_alternative<std::monostate>(c.value); }

// CASE WHEN c THEN r … [ELSE r] END, or CASE x WHEN v THEN r … END, which
// tests x = v. Only the branch taken is evaluated; a NULL condition is not
// true.
auto fold_case(const ast::Expr& e) -> Constant {
  std::optional<Constant> operand;
  if (e.lhs) operand = fold(*e.lhs);
  std::vector<Branch> conds;
  std::vector<Branch> parts;  // each THEN, then the ELSE
  for (std::size_t i = 0; i + 1 < e.args.size(); i += 2) {
    conds.push_back(fold_branch(e.args[i]));
    parts.push_back(fold_branch(e.args[i + 1]));
  }
  if (e.rhs) parts.push_back(fold_branch(*e.rhs));
  const Branch* selected = e.rhs ? &parts.back() : nullptr;
  for (std::size_t i = 0; i < conds.size(); ++i) {
    if (conds[i].error) throw *conds[i].error;
    reached(conds[i]);
    auto truth = operand ? compare_constants(*operand, *conds[i].value, ast::ValueCompare::Eq, e.args[2 * i].pos) : *conds[i].value;
    if (!operand) {
      if (truth.unknown && !is_null(truth)) not_yet("a string literal as a CASE condition", truth.pos);
      if (!truth.unknown && truth.type.kind != SqlKind::Boolean) {
        throw SqlError{"argument of CASE/WHEN must be type boolean, not type " + pg_type_name(truth.type), truth.pos,
                       kDatatypeMismatch};
      }
    }
    if (!is_null(truth) && std::get<bool>(truth.value)) {
      selected = &parts[i];
      break;
    }
  }
  return conditional_result(parts, selected, "CASE", e.pos);
}

// COALESCE(a, b, …): the first argument that is not NULL, each evaluated
// only if the ones before it are NULL.
auto fold_coalesce(const ast::Expr& e) -> Constant {
  std::vector<Branch> parts;
  for (const auto& a : e.args) parts.push_back(fold_branch(a));
  const Branch* selected = nullptr;
  for (const auto& b : parts) {
    if (b.error) throw *b.error;
    reached(b);
    if (!is_null(*b.value)) {
      selected = &b;
      break;
    }
  }
  return conditional_result(parts, selected, "COALESCE", e.pos);
}

// NULLIF(a, b): NULL if a = b, else a, of a's type (an unknown literal
// takes b's).
auto fold_nullif(const ast::Expr& e) -> Constant {
  auto a = fold(*e.lhs);
  auto b = fold(*e.rhs);
  auto equal = compare_constants(a, b, ast::ValueCompare::Eq, e.pos);
  if (a.unknown) a = resolved(a, b.unknown ? SqlType{SqlKind::Text} : b.type);
  a.unknown = false;
  a.pos = e.pos;
  if (!is_null(equal) && std::get<bool>(equal.value)) return {std::monostate{}, a.type, false, {}, e.pos};
  return a;
}

// String functions and ||, over the text module's character helpers.

[[noreturn]] void substring_error(std::int32_t pos) {
  throw SqlError{"negative substring length not allowed", pos, kSubstringError};
}

// PostgreSQL's text_substring: `count` characters from the 1-based `start`
// (a start before the first character takes from it, the characters before
// it counting toward `count`), to the end where no count is given.
auto substring_of(std::string_view s, std::int32_t start, std::optional<std::int32_t> count, std::int32_t pos) -> std::string {
  auto first = std::max<std::int64_t>(start, 1);
  std::optional<std::int64_t> chars;
  if (count) {
    if (*count < 0) substring_error(pos);
    auto end = static_cast<std::int64_t>(start) + *count;
    if (end <= std::numeric_limits<std::int32_t>::max()) {  // past that, to the end
      if (end < 1) return {};
      chars = end - first;
    }
  }
  auto from = char_offset(s, first - 1);
  auto to = chars ? from + char_offset(s.substr(from), *chars) : s.size();
  return std::string{s.substr(from, to - from)};
}

auto overlay_of(std::string_view s, std::string_view replacement, std::int32_t start, std::optional<std::int32_t> count,
                std::int32_t pos) -> std::string {
  auto replaced = static_cast<std::int64_t>(count ? *count : static_cast<std::int32_t>(char_count(replacement)));
  if (start <= 0) substring_error(pos);
  auto resume = start + replaced;
  if (!std::in_range<std::int32_t>(resume)) throw SqlError{"integer out of range", pos, kNumericValueOutOfRange};
  return substring_of(s, 1, start - 1, pos) + std::string{replacement} +
         substring_of(s, static_cast<std::int32_t>(resume), std::nullopt, pos);
}

[[noreturn]] void no_function(const std::string& name, const std::vector<Constant>& args, std::int32_t pos) {
  std::string list;
  for (const auto& a : args) list += (list.empty() ? "" : ", ") + (a.unknown ? std::string{"unknown"} : pg_type_name(a.type));
  throw SqlError{"function " + name + "(" + list + ") does not exist", pos, kUndefinedFunction};
}

enum class Slot { Text, Int4 };

// The arguments as the function's parameters, as PostgreSQL's resolution
// reads them: an unknown literal is of the parameter's type, a string or
// smallint/integer is taken as it is, anything else matches no function
// (42883). `bytea_overload`: the function also takes bytea, not taken yet.
auto bind_args(const std::string& name, std::vector<Constant> args, const std::vector<Slot>& slots, bool bytea_overload,
               std::int32_t pos) -> std::vector<Constant> {
  const auto original = args;
  auto slot = slots.begin();
  for (const auto& a : original) {
    auto fits = a.unknown || (*slot == Slot::Text ? is_string(a.type) : a.type.kind == SqlKind::SmallInt || a.type.kind == SqlKind::Integer);
    if (!fits && *slot == Slot::Text && a.type.kind == SqlKind::Bytea && bytea_overload) not_yet(name + " of bytea", pos);
    if (!fits) no_function(name, original, pos);
    ++slot;
  }
  slot = slots.begin();
  for (auto& a : args) {
    if (a.unknown) {
      auto t = SqlType{*slot == Slot::Text ? SqlKind::Text : SqlKind::Integer};
      if (!is_null(a) && *slot == Slot::Int4) a.value = read_as(a, t, false);
      a.type = t;
      a.unknown = false;
    }
    ++slot;
  }
  return args;
}

// A value as the text PostgreSQL's cast to text makes of it.
auto text_of(const Constant& c) -> std::string {
  if (c.unknown) return c.text;
  if (c.type.kind == SqlKind::Boolean) return std::get<bool>(c.value) ? "true" : "false";
  if (c.type.kind == SqlKind::TsQuery) return cast_to_text(c.value, c.type, SqlType{SqlKind::Text});
  return to_text(c.value, c.type);
}

auto text_constant(std::string s, std::int32_t pos) -> Constant {
  return {bytes_of(s), SqlType{SqlKind::Text}, false, {}, pos};
}

auto null_constant(SqlKind kind, std::int32_t pos) -> Constant { return {std::monostate{}, SqlType{kind}, false, {}, pos}; }

auto int_of(const Constant& c) -> std::int32_t { return static_cast<std::int32_t>(std::get<std::int64_t>(c.value)); }

// a || b: text with text, or with any other type through its text (so 'a' ||
// 1 is 'a1'); bytea with bytea. Two values neither of which is a string
// match no operator.
auto fold_jsonb_concat(const Constant& a, const Constant& b, std::int32_t pos) -> Constant;

auto fold_concat(const Constant& a, const Constant& b, std::int32_t pos) -> Constant {
  // jsonb || jsonb, an unknown literal beside a jsonb read as one (its 22P02
  // first, as PostgreSQL): jsonb's concatenation (stage 4). A jsonb with a
  // typed string is text concatenation, below; with anything else, 42883.
  if (is_jsonb(a) || is_jsonb(b)) {
    const auto& other = is_jsonb(a) ? b : a;
    if (other.unknown || is_jsonb(other)) {
      return fold_jsonb_concat(a, b, pos);
    }
    if (!is_string(other.type)) no_operator(a, "||", b, pos);
  }
  auto is_bytea = [](const Constant& c) { return !c.unknown && c.type.kind == SqlKind::Bytea; };
  if (is_bytea(a) && is_bytea(b)) {
    if (is_null(a) || is_null(b)) return null_constant(SqlKind::Bytea, pos);
    auto out = std::get<Bytes>(a.value);
    const auto& tail = std::get<Bytes>(b.value);
    out.insert(out.end(), tail.begin(), tail.end());
    return {std::move(out), SqlType{SqlKind::Bytea}, false, {}, pos};
  }
  auto stringish = [](const Constant& c) { return c.unknown || is_string(c.type); };
  if (!stringish(a) && !stringish(b)) {
    throw SqlError{"operator does not exist: " + pg_type_name(a.type) + " || " + pg_type_name(b.type), pos, kUndefinedFunction};
  }
  for (const auto* c : {&a, &b}) {
    if (is_bytea(*c)) not_yet("|| of bytea and a string", pos);
    if (!c->unknown && is_float(c->type)) not_yet("|| of a floating-point value", pos);
  }
  if (is_null(a) || is_null(b)) return null_constant(SqlKind::Text, pos);
  for (const auto* c : {&a, &b}) MutableScope::note(!c->unknown && cast_mutable(c->type.kind, SqlKind::Text));
  return text_constant(text_of(a) + text_of(b), pos);
}

// A call of one of the string functions on constants. All arguments are
// evaluated and typed first; a NULL argument then gives NULL (the functions
// are strict).
// x % y of constants, as PostgreSQL's int and numeric mod: the remainder of
// the quotient truncated toward zero, of x's sign; integers of the wider
// type, numerics at the finer scale. A zero divisor is 22012; a float has no
// % (42883). An unknown literal takes the other side's type.
auto fold_mod(Constant x, Constant y, std::int32_t pos) -> Constant {
  if (is_jsonb(x) || is_jsonb(y)) no_operator(x, "%", y, pos);
  if (x.unknown && !y.unknown) x = resolved(x, y.type);
  if (y.unknown && !x.unknown) y = resolved(y, x.type);
  if (x.unknown && y.unknown) not_yet("% of two string literals or NULLs", pos);
  if (!is_number(x.type) || !is_number(y.type)) {
    throw SqlError{"operator does not exist: " + pg_type_name(x.type) + " % " + pg_type_name(y.type), pos, kUndefinedFunction};
  }
  auto type = is_integer(x.type) && is_integer(y.type) ? wider_integer(x.type, y.type)
                                                        : numeric_type(std::max(decimal_scale(x.type), decimal_scale(y.type)));
  if (is_null(x) || is_null(y)) return {std::monostate{}, type, false, {}, pos};
  auto a = rescale(scaled(x).v, static_cast<std::uint8_t>(decimal_scale(type) - scaled(x).scale));
  auto b = rescale(scaled(y).v, static_cast<std::uint8_t>(decimal_scale(type) - scaled(y).scale));
  if (!a || !b) not_yet("a numeric of more than 18 digits", pos);
  if (*b == 0) throw SqlError{"division by zero", pos, kDivisionByZero};
  return {*b == -1 ? std::int64_t{0} : *a % *b, type, false, {}, pos};
}

// abs(x) of a constant, as PostgreSQL's: of x's type, an integer's range
// checked ("smallint out of range" for -32768); an unknown literal read as a
// double precision, the type PostgreSQL resolves it to.
auto fold_abs(Constant x, std::int32_t pos) -> Constant {
  if (x.unknown) x = resolved(x, SqlType{SqlKind::Double});
  if (!is_number(x.type) && !is_float(x.type)) {
    throw SqlError{"function abs(" + pg_type_name(x.type) + ") does not exist", pos, kUndefinedFunction};
  }
  x.pos = pos;
  if (is_null(x)) return x;
  if (is_float(x.type)) {
    auto d = std::get<double>(x.value);
    x.value = d <= 0 ? 0.0 - d : d;  // -0.0 is 0, as fabs gives it
    return x;
  }
  auto v = std::get<std::int64_t>(x.value);
  if (v < 0 && (v == std::numeric_limits<std::int64_t>::min() || (is_integer(x.type) && out_of_range(x.type, -v)))) {
    throw SqlError{pg_type_name(x.type) + " out of range", pos, kNumericValueOutOfRange};
  }
  x.value = v < 0 ? -v : v;
  return x;
}

// EXTRACT(unit FROM x), which PostgreSQL's grammar spells
// pg_catalog.extract('unit', x). Resolved as PostgreSQL resolves the call:
// x of no type (an unknown literal, NULL, a bare $n) fits several of its
// forms (42725), and a type other than a date or time none (42883). The
// unit is a string constant.
auto extract_unit_text(const Constant& unit, std::int32_t pos) -> std::string {
  if (is_null(unit) || !(unit.unknown || is_string(unit.type))) not_yet("EXTRACT of a unit other than a name or a string", pos);
  return ascii_case(text_of(unit), false);
}

void extract_source(const Constant& unit, std::optional<SqlType> source, std::int32_t pos) {
  auto first = unit.unknown ? std::string{"unknown"} : pg_type_name(unit.type);
  if (!source) {
    throw SqlError{"function pg_catalog.extract(" + first + ", unknown) is not unique", pos, kAmbiguousFunction};
  }
  auto k = source->kind;
  if (k == SqlKind::TimeTz) not_supported("EXTRACT of a time with time zone", pos);
  if (k != SqlKind::Date && k != SqlKind::Time && k != SqlKind::Timestamp && k != SqlKind::TimestampTz) {
    throw SqlError{"function pg_catalog.extract(" + first + ", " + pg_type_name(*source) + ") does not exist", pos, kUndefinedFunction};
  }
}

// The field a unit names for a value of `source`, and EXTRACT's numeric of
// it: a unit no type has is 22023, one `source` lacks 0A000, as
// PostgreSQL's date_part reports them. EPOCH and JULIAN of a timestamp,
// whose values pass the 18 digits of the layer's numeric or are fractions
// of a day, are not built.
auto extract_field_type(const std::string& unit, SqlType source, std::int32_t pos) -> std::pair<DateField, SqlType> {
  auto u = date_unit(unit);
  if (u.kind == DateUnit::Kind::Unknown) {
    throw SqlError{"unit \"" + unit + "\" not recognized for type " + pg_type_name(source), pos, kInvalidParameterValue};
  }
  if (u.kind == DateUnit::Kind::Reserved || !date_field_of(u.field, source.kind)) {
    throw SqlError{"unit \"" + unit + "\" not supported for type " + pg_type_name(source), pos, kFeatureNotSupported};
  }
  if (!date_field_built(u.field, source.kind)) {
    not_yet(u.field == DateField::Epoch ? "EXTRACT(EPOCH FROM a timestamp)" : "EXTRACT(JULIAN FROM a timestamp)", pos);
  }
  return {u.field, numeric_type(date_field_scale(u.field, source.kind))};
}

auto fold_extract(const Constant& unit, const Constant& x, std::int32_t pos) -> Constant {
  auto name = extract_unit_text(unit, pos);
  extract_source(unit, x.unknown ? std::nullopt : std::optional{x.type}, pos);
  if (is_null(x)) return {std::monostate{}, numeric_type(0), false, {}, pos};  // strict: the unit is not read
  MutableScope::note(x.type.kind == SqlKind::TimestampTz);
  auto [field, type] = extract_field_type(name, x.type, pos);
  return {extract_field(field, x.type.kind, std::get<std::int64_t>(x.value)), type, false, {}, pos};
}

// ------------------------------------------------ jsonb accessors (stage 3)
//
// docs/jsonb_design.md, *Operator resolution for jsonb, with unknown
// literals and parameters* and *Path arguments*. A constant is folded here,
// through sql/jsonb.cppm's own lookups; a value only run time gives is
// bound by the Binder's jsonb_accessor.

auto is_jsonb_accessor(std::string_view op) -> bool { return op == "->" || op == "->>" || op == "#>" || op == "#>>"; }
auto is_jsonb_path_op(std::string_view op) -> bool { return op == "#>" || op == "#>>"; }

// What -> and ->> take on their right: a text key, or an integer index.
enum class JsonbKey : std::uint8_t { Key, Index };

// PostgreSQL's 42725 for an unknown left operand, which json's operator and
// jsonb's both take.
[[noreturn]] void ambiguous_operator(std::string_view lhs, std::string_view op, std::string_view rhs, std::int32_t pos) {
  throw SqlError{"operator is not unique: " + std::string{lhs} + " " + std::string{op} + " " + std::string{rhs}, pos, kAmbiguousFunction}
      .with_notes("", "Could not choose a best candidate operator. You might need to add explicit type casts.");
}

// tsquery's @> and <@, which PostgreSQL has and the layer not yet
// (docs/text_search_design.md): named by their operands' types.
void refuse_query_operator(std::string_view lhs, std::string_view op, std::string_view rhs, std::int32_t pos) {
  const auto absent = op == "@>" || op == "<@";
  if (absent && (lhs == "tsquery" || rhs == "tsquery")) not_supported(std::string{op} + " of a tsquery value", pos);
}

[[noreturn]] void missing_operator(std::string_view lhs, std::string_view op, std::string_view rhs, std::int32_t pos) {
  refuse_query_operator(lhs, op, rhs, pos);
  throw SqlError{"operator does not exist: " + std::string{lhs} + " " + std::string{op} + " " + std::string{rhs}, pos, kUndefinedFunction}
      .with_notes("", "No operator matches the given name and argument types. You might need to add explicit type casts.");
}

// The right operand of -> or ->> as its type resolves it: an unknown or a
// string is a key, a smallint or integer an index; any other type has no
// operator. `lhs` and `rhs` are the operands' type names, "unknown" for a
// literal or a $n; `lhs_jsonb` whether the left is a jsonb.
auto jsonb_key_kind(std::string_view op, bool lhs_jsonb, const std::string& lhs, bool rhs_unknown, SqlType rhs,
                    const std::string& rhs_name, std::int32_t pos) -> JsonbKey {
  std::optional<JsonbKey> kind;
  if (is_jsonb_path_op(op)) {
    if (rhs_unknown) kind = JsonbKey::Key;
  } else if (rhs_unknown || holds_string(rhs)) {
    kind = JsonbKey::Key;
  } else if (rhs.kind == SqlKind::SmallInt || rhs.kind == SqlKind::Integer) {
    kind = JsonbKey::Index;
  }
  if (lhs == "unknown" && kind) ambiguous_operator(lhs, op, rhs_name, pos);
  if (!lhs_jsonb || !kind) missing_operator(lhs, op, rhs_name, pos);
  return *kind;
}

// A jsonb call's user error as the statement's, with its DETAIL.
auto jsonb_error(const jsonb::Outcome& r, std::int32_t pos) -> SqlError {
  if (r.status != jsonb::Status::Data) throw std::logic_error{std::string{"a folded jsonb constant that does not decode: "} + r.corrupt};
  const auto& e = *r.error;
  return SqlError{e.message, pos, e.state}.with_notes(e.detail, e.hint, e.context);
}

// A jsonb constant's stored value, its node after the format byte.
auto jsonb_value_of(const Constant& c, std::vector<std::byte>& value) -> jsonb::ByteView {
  const auto& text = std::get<Bytes>(c.value);
  auto r = jsonb::parse_value({reinterpret_cast<const char*>(text.data()), text.size()}, value);
  if (!r.ok()) throw std::logic_error{"a jsonb constant whose text does not parse"};
  return *jsonb::node_of(value);
}

// A node found by a folded accessor, as its result: a jsonb's canonical
// text, or ->>'s text (NULL for a JSON null).
auto jsonb_found(const std::optional<jsonb::ByteView>& found, bool as_text, std::int32_t pos) -> Constant {
  if (!found) return null_constant(as_text ? SqlKind::Text : SqlKind::Jsonb, pos);
  std::string text;
  if (as_text) {
    jsonb::TextForm form{};
    jsonb::ByteView bytes;
    if (auto r = jsonb::text_form(*found, form, bytes); !r.ok()) throw jsonb_error(r, pos);
    switch (form) {
      case jsonb::TextForm::Null: return null_constant(SqlKind::Text, pos);
      case jsonb::TextForm::Bytes: return {Bytes(bytes.begin(), bytes.end()), SqlType{SqlKind::Text}, false, {}, pos};
      case jsonb::TextForm::Text: break;
    }
  }
  if (auto r = jsonb::node_text(*found, text); !r.ok()) throw jsonb_error(r, pos);
  return {bytes_of(text), SqlType{as_text ? SqlKind::Text : SqlKind::Jsonb}, false, {}, pos};
}

// Appends one element to a path's bytes, in place (NULL for nullopt).
void path_append(Bytes& path, const std::optional<std::string>& element) {
  auto count = jsonb::path_size(path);
  if (!count) throw std::logic_error("a folded path that is no path");
  if (element) (void)bytecask::sql::narrow<std::uint32_t>(element->size());
  auto e = element ? std::optional<jsonb::ByteView>{std::as_bytes(std::span{element->data(), element->size()})} : std::nullopt;
  auto old = path.size();
  path.resize(jsonb::path_append_size(path, e));
  jsonb::path_append(jsonb::ByteView{path.data(), old}, *count, e, path);
}

// An unknown literal read as a text[] path, as array_in reads it: its
// error is the analysis's, as an input function's.
auto path_literal(const Constant& k) -> Bytes {
  std::vector<std::byte> path;
  std::span<std::byte> out;
  auto r = jsonb::parse_path(k.text, jsonb::vector_out(path), out);
  if (!r.ok()) {
    auto err = jsonb_error(r, k.pos);
    err.mark_at_analysis();
    throw err;
  }
  return {out.begin(), out.end()};
}

// An element of ARRAY[…] as a path takes it: a string, or an unknown
// literal or NULL read as text. The type of any other is the array's.
auto path_element_kind(bool unknown, SqlType t) -> bool { return unknown || holds_string(t); }

[[noreturn]] void empty_array(std::int32_t pos) {
  throw SqlError{"cannot determine type of empty array", pos, kIndeterminateDatatype}
      .with_notes("", "Explicitly cast to the desired type, for example ARRAY[]::integer[].");
}

// ARRAY[ARRAY[…]] (and ARRAY[[…]]) as a path: PostgreSQL 17 reads it flat,
// the layer refuses it (docs/frontend_design.md, *ARRAY[ARRAY[…]] and casts
// to text[]*).
void refuse_nested_array(const ast::Expr& a) {
  for (const auto& x : a.args) {
    if (x.kind == ast::Expr::Kind::Func && x.func == "array") not_yet("a multidimensional ARRAY", x.pos);
  }
}

// ARRAY[…] of constants as a path; nullopt when an element is no text (its
// type named in `bad`).
auto path_of_array(const ast::Expr& a, std::string& bad) -> std::optional<Bytes> {
  if (a.args.empty()) empty_array(a.pos);
  refuse_nested_array(a);
  Bytes path;
  for (const auto& x : a.args) {
    auto c = fold(x);
    if (!path_element_kind(c.unknown, c.type)) {
      bad = pg_type_name(c.type) + "[]";
      return std::nullopt;
    }
    if (is_null(c)) {
      path_append(path, std::nullopt);
    } else {
      path_append(path, c.unknown ? c.text : text_of(c));
    }
  }
  return path;
}

// x -> k, x ->> k, x #> p and x #>> p of constants.
auto fold_jsonb_accessor(const ast::Expr& e) -> Constant {
  const auto& op = e.func;
  auto as_text = op == "->>" || op == "#>>";
  auto x = fold(e.args[0]);
  auto lhs = operand_type_name(x);
  if (is_jsonb_path_op(op) && e.args[1].kind == ast::Expr::Kind::Func && e.args[1].func == "array") {
    std::string bad;
    if (x.unknown) {
      if (e.args[1].args.empty()) empty_array(e.args[1].pos);
      std::string ignored;
      auto p = path_of_array(e.args[1], ignored);
      ambiguous_operator(lhs, op, p ? "text[]" : ignored, e.pos);
    }
    auto p = path_of_array(e.args[1], bad);
    if (!is_jsonb(x) || !p) missing_operator(lhs, op, p ? "text[]" : bad, e.pos);
    if (is_null(x)) return null_constant(as_text ? SqlKind::Text : SqlKind::Jsonb, e.pos);
    std::vector<std::byte> value;
    auto node = jsonb_value_of(x, value);
    std::optional<jsonb::ByteView> found;
    if (auto r = jsonb::at_path(node, *p, found); !r.ok()) throw jsonb_error(r, e.pos);
    return jsonb_found(found, as_text, e.pos);
  }
  auto k = fold(e.args[1]);
  auto kind = jsonb_key_kind(op, is_jsonb(x), lhs, k.unknown, k.type, operand_type_name(k), e.pos);
  if (is_jsonb_path_op(op)) {
    if (is_null(k) || is_null(x)) return null_constant(as_text ? SqlKind::Text : SqlKind::Jsonb, e.pos);
    auto path = path_literal(k);
    std::vector<std::byte> value;
    auto node = jsonb_value_of(x, value);
    std::optional<jsonb::ByteView> found;
    if (auto r = jsonb::at_path(node, path, found); !r.ok()) throw jsonb_error(r, e.pos);
    return jsonb_found(found, as_text, e.pos);
  }
  if (is_null(k) || is_null(x)) return null_constant(as_text ? SqlKind::Text : SqlKind::Jsonb, e.pos);
  std::vector<std::byte> value;
  auto node = jsonb_value_of(x, value);
  std::optional<jsonb::ByteView> found;
  jsonb::Outcome r;
  if (kind == JsonbKey::Index) {
    r = jsonb::element(node, std::get<std::int64_t>(k.value), found);
  } else {
    r = jsonb::field(node, k.unknown ? k.text : text_of(k), found);
  }
  if (!r.ok()) throw jsonb_error(r, e.pos);
  return jsonb_found(found, as_text, e.pos);
}

[[noreturn]] void no_jsonb_function(const std::string& name, const std::vector<Constant>& args, std::int32_t pos) {
  try {
    no_function(name, args, pos);
  } catch (SqlError& err) {
    throw std::move(err).with_notes("", "No function matches the given name and argument types. You might need to add explicit type casts.");
  }
}

// jsonb_typeof(x) and jsonb_array_length(x) of a constant: an unknown
// literal read as jsonb.
auto fold_jsonb_function(const ast::Expr& e) -> Constant {
  std::vector<Constant> given;
  for (const auto& a : e.args) given.push_back(fold(a));
  if (given.size() != 1 || (!given[0].unknown && given[0].type.kind != SqlKind::Jsonb)) no_jsonb_function(e.func, given, e.pos);
  auto x = given[0].unknown ? resolved(given[0], SqlType{SqlKind::Jsonb}) : given[0];
  auto type_fn = e.func == "jsonb_typeof";
  if (is_null(x)) return null_constant(type_fn ? SqlKind::Text : SqlKind::Integer, e.pos);
  std::vector<std::byte> value;
  auto node = jsonb_value_of(x, value);
  if (type_fn) {
    jsonb::Type t{};
    if (auto r = jsonb::type_of(node, t); !r.ok()) throw jsonb_error(r, e.pos);
    return text_constant(std::string{jsonb::typeof_name(t)}, e.pos);
  }
  std::int64_t n = 0;
  if (auto r = jsonb::array_length(node, n); !r.ok()) throw jsonb_error(r, e.pos);
  return {n, SqlType{SqlKind::Integer}, false, {}, e.pos};
}

// A jsonb constant cast to a boolean or a number (jsonb_bool, jsonb_int4
// and the rest): 22023 for a value of another type, the target's range
// error past it. nullopt for a target that is no such type.
auto cast_jsonb_out(const Constant& arg, SqlType t, std::int32_t pos) -> std::optional<Constant> {
  auto result = [&](Datum v) -> Constant { return {std::move(v), t, false, {}, pos}; };
  auto takes = t.kind == SqlKind::Boolean || is_integer(t) || is_float(t) || t.kind == SqlKind::Numeric;
  if (!takes) return std::nullopt;
  if (is_null(arg)) return result(std::monostate{});
  std::vector<std::byte> value;
  auto node = jsonb_value_of(arg, value);
  if (t.kind == SqlKind::Boolean) {
    auto v = false;
    if (auto r = jsonb::to_bool(node, v); !r.ok()) throw jsonb_error(r, pos);
    return result(v);
  }
  if (is_integer(t)) {
    std::optional<std::int64_t> v;
    if (auto r = jsonb::to_integer(node, pg_type_name(t), v); !r.ok()) throw jsonb_error(r, pos);
    if (!v || out_of_range(t, *v)) throw SqlError{pg_type_name(t) + " out of range", pos, kNumericValueOutOfRange};
    return result(*v);
  }
  std::vector<std::byte> text;
  if (is_float(t)) {
    double d = 0;
    if (auto r = jsonb::to_float(node, t.kind == SqlKind::Real, {}, jsonb::vector_out(text), d); !r.ok()) throw jsonb_error(r, pos);
    return result(d);
  }
  std::span<char> out;
  if (auto r = jsonb::to_numeric(node, "numeric", {}, jsonb::vector_out(text), out); !r.ok()) throw jsonb_error(r, pos);
  return result(Bytes(text.begin(), text.end()));
}

// ------------------------- jsonb operators and functions of stage 4
//
// docs/jsonb_design.md, stage 4. One resolution, jsonb_signature, reads the
// operands as PostgreSQL's operator and function resolution does and names
// what each is read as; constants fold here through sql/jsonb.cppm, and a
// value only run time gives is bound by the Binder's jsonb_call.

auto is_jsonb_operator4(std::string_view op) -> bool {
  return op == "@>" || op == "<@" || op == "?" || op == "?|" || op == "?&" || op == "#-";
}

auto is_jsonb_function4(std::string_view name) -> bool {
  return name == "jsonb_set" || name == "jsonb_set_lax" || name == "jsonb_insert" || name == "jsonb_strip_nulls" ||
         name == "jsonb_pretty" || name == "to_jsonb" || name == "jsonb_build_array" || name == "jsonb_build_object" ||
         name == "jsonb_extract_path" || name == "jsonb_extract_path_text";
}

// An operator's name in an expression: its column is ?column?.
auto is_operator_name(std::string_view f) -> bool {
  return f == "||" || f == "%" || f == "&&" || f == "@@" || f == "!!" || f == "<->" || f == "any" || f == "all" || is_jsonb_accessor(f) ||
         is_jsonb_operator4(f);
}

// PostgreSQL's 42883 for a call no function takes, with its HINT.
[[noreturn]] void missing_function(const std::string& name, const std::vector<std::string>& types, std::int32_t pos) {
  std::string list;
  for (const auto& t : types) list += (list.empty() ? "" : ", ") + t;
  throw SqlError{"function " + name + "(" + list + ") does not exist", pos, kUndefinedFunction}.with_notes(
      "", "No function matches the given name and argument types. You might need to add explicit type casts.");
}

// What an argument is read as: a jsonb, a text, a path (text[]), a
// BOOLEAN, an integer, or any type to_jsonb converts.
enum class JKind : std::uint8_t { Jsonb, Text, Path, Bool, Int, Any };

// An argument as resolution sees it: a $n or an unknown literal is
// untyped; ARRAY[…] a text[] when its elements are text.
struct JArg {
  bool untyped{false};
  bool param{false};
  bool array{false};
  bool array_text{false};
  SqlType type{};
  std::string name;  // its type's name in a message: "unknown" untyped, "text[]" for ARRAY of text
  std::uint32_t number{0};  // a $n's number
};

struct JSig {
  std::vector<JKind> kinds;
  logical::Expr::Jsonb fn{logical::Expr::Jsonb::Contains};
  SqlType result{};
  bool swap{false};  // <@: @> of the operands swapped
};

auto jarg_of(const Constant& c) -> JArg {
  JArg a;
  a.untyped = c.unknown;
  a.type = c.type;
  a.name = operand_type_name(c);
  return a;
}

// The resolution of a stage-4 operator (`op`) or function over its
// arguments, as PostgreSQL 17 resolves it: 42725 for two untyped operands
// of an operator with other candidates, 42883 for types it has no operator
// or function for, 42804 for to_jsonb of an unknown, 42P18 for a $n of a
// build function, 54023 past 100 arguments.
auto jsonb_signature(const std::string& name, bool op, const std::vector<JArg>& a, std::int32_t pos) -> JSig {
  using J = logical::Expr::Jsonb;
  auto n = a.size();
  auto typed = [&](std::size_t i, SqlKind k) { return !a[i].untyped && !a[i].array && a[i].type.kind == k; };
  auto jsonb_ok = [&](std::size_t i) { return a[i].untyped || typed(i, SqlKind::Jsonb); };
  auto text_ok = [&](std::size_t i) { return a[i].untyped || (!a[i].array && holds_string(a[i].type)); };
  auto path_ok = [&](std::size_t i) { return a[i].untyped || (a[i].array && a[i].array_text); };
  auto bool_ok = [&](std::size_t i) { return a[i].untyped || typed(i, SqlKind::Boolean); };
  auto boolean = SqlType{SqlKind::Boolean};
  auto jsonb = SqlType{SqlKind::Jsonb};
  if (op) {
    auto missing = [&] [[noreturn]] { missing_operator(a[0].name, name, a[1].name, pos); };
    auto both_untyped = a[0].untyped && a[1].untyped;
    if (name == "@>" || name == "<@") {
      if (both_untyped) ambiguous_operator(a[0].name, name, a[1].name, pos);
      if (!jsonb_ok(0) || !jsonb_ok(1)) missing();
      return {{JKind::Jsonb, JKind::Jsonb}, J::Contains, boolean, name == "<@"};
    }
    if (name == "?") {
      if (!jsonb_ok(0) || !text_ok(1)) missing();
      return {{JKind::Jsonb, JKind::Text}, J::Exists, boolean, false};
    }
    if (name == "?|" || name == "?&") {
      if (name == "?|" && both_untyped) ambiguous_operator(a[0].name, name, a[1].name, pos);
      if (!jsonb_ok(0) || !path_ok(1)) missing();
      return {{JKind::Jsonb, JKind::Path}, name == "?|" ? J::ExistsAny : J::ExistsAll, boolean, false};
    }
    if (name == "#-") {
      if (!jsonb_ok(0) || !path_ok(1)) missing();
      return {{JKind::Jsonb, JKind::Path}, J::DeletePath, jsonb, false};
    }
    if (name == "-") {
      if (!typed(0, SqlKind::Jsonb)) missing();
      if (a[1].array) {
        if (!a[1].array_text) missing();
        return {{JKind::Jsonb, JKind::Path}, J::DeleteKeys, jsonb, false};
      }
      if (text_ok(1)) return {{JKind::Jsonb, JKind::Text}, J::DeleteKey, jsonb, false};
      if (typed(1, SqlKind::SmallInt) || typed(1, SqlKind::Integer)) return {{JKind::Jsonb, JKind::Int}, J::DeleteIndex, jsonb, false};
      missing();
    }
    // ||: jsonb's when neither side is typed other than jsonb.
    if (!jsonb_ok(0) || !jsonb_ok(1)) missing();
    return {{JKind::Jsonb, JKind::Jsonb}, J::Concat, jsonb, false};
  }
  auto missing = [&] [[noreturn]] {
    std::vector<std::string> types;
    for (const auto& x : a) types.push_back(x.name);
    missing_function(name, types, pos);
  };
  if (n > 100) throw SqlError{"cannot pass more than 100 arguments to a function", pos, kTooManyArguments};
  if (name == "jsonb_set" || name == "jsonb_insert" || name == "jsonb_set_lax") {
    auto most = name == "jsonb_set_lax" ? std::size_t{5} : std::size_t{4};
    if (n < 3 || n > most || !jsonb_ok(0) || !path_ok(1) || !jsonb_ok(2) || (n > 3 && !bool_ok(3)) || (n > 4 && !text_ok(4))) missing();
    std::vector<JKind> kinds{JKind::Jsonb, JKind::Path, JKind::Jsonb, JKind::Bool, JKind::Text};
    kinds.resize(n);
    return {kinds, name == "jsonb_set" ? J::Set : name == "jsonb_insert" ? J::Insert : J::SetLax, jsonb, false};
  }
  if (name == "jsonb_strip_nulls" || name == "jsonb_pretty") {
    if (n != 1 || !jsonb_ok(0)) missing();
    if (name == "jsonb_pretty") return {{JKind::Jsonb}, J::Pretty, SqlType{SqlKind::Text}, false};
    return {{JKind::Jsonb}, J::StripNulls, jsonb, false};
  }
  if (name == "jsonb_extract_path" || name == "jsonb_extract_path_text") {
    if (n < 2 || !jsonb_ok(0)) missing();
    std::vector<JKind> kinds{JKind::Jsonb};
    for (std::size_t i = 1; i < n; ++i) {
      if (!text_ok(i)) missing();
      kinds.push_back(JKind::Text);
    }
    auto as_text = name == "jsonb_extract_path_text";
    return {kinds, as_text ? J::PathText : J::Path, SqlType{as_text ? SqlKind::Text : SqlKind::Jsonb}, false};
  }
  // to_jsonb and the build functions: any type to_jsonb converts.
  std::vector<JKind> kinds;
  for (const auto& x : a) {
    if (x.array) not_yet("an ARRAY other than as a jsonb path", pos);
    if (name == "to_jsonb" && x.untyped) {
      throw SqlError{"could not determine polymorphic type because input has type unknown", pos, kDatatypeMismatch};
    }
    if (x.param) throw SqlError{"could not determine data type of parameter $" + std::to_string(x.number + 1), pos, kIndeterminateDatatype};
    if (!x.untyped && x.type.kind == SqlKind::Char) not_supported(name + " of a character(n) value", pos);
    if (!x.untyped && is_search(x.type.kind)) not_supported(name + " of a " + x.name + " value", pos);
    kinds.push_back(x.untyped ? JKind::Text : JKind::Any);
  }
  if (name == "to_jsonb") {
    if (n != 1) missing();
    return {kinds, J::ToJsonb, jsonb, false};
  }
  return {kinds, name == "jsonb_build_array" ? J::BuildArray : J::BuildObject, jsonb, false};
}

// One argument of a folded call: its constant, or ARRAY[…]'s path.
struct FoldArg {
  JArg desc;
  Constant c;
  std::optional<Bytes> path;
};

// x::text[], whose operand's type is not looked at.
auto is_text_array_cast(const ast::Expr& a) -> bool { return a.kind == ast::Expr::Kind::Cast && a.cast_type == "text[]"; }

// x::numeric of a number or a string literal, as an argument of a jsonb
// function: a NUMERIC of no precision, which no other place casts to yet
// (to_jsonb(1.50::numeric) is 1.50, to_jsonb('NaN'::numeric) "NaN").
auto numeric_cast_constant(const ast::Expr& a) -> std::optional<Constant> {
  if (a.kind != ast::Expr::Kind::Cast || a.cast_type != "numeric" || !a.cast_typmods.empty() || !a.cast_schema.empty() ||
      !is_constant(*a.rhs)) {
    return std::nullopt;
  }
  auto c = fold(*a.rhs);
  if (is_null(c)) return null_constant(SqlKind::Numeric, a.pos);
  if (!c.unknown && !is_number(c.type)) return std::nullopt;
  return Constant{numeric_bytes(c.unknown ? c.text : text_of(c), a.pos), SqlType{SqlKind::Numeric}, false, {}, a.pos};
}

// An array constant as a jsonb path reads it, its text by path_literal.
auto array_literal(const Constant& c) -> Constant {
  if (is_null(c)) return c;
  auto text = text_of(c);
  return {bytes_of(text), SqlType{SqlKind::Text}, true, text, c.pos};
}

auto fold_arg(const ast::Expr& a) -> FoldArg {
  if (a.kind == ast::Expr::Kind::Func && a.func == "array") {
    if (a.args.empty()) empty_array(a.pos);
    std::string bad;
    FoldArg f;
    f.path = path_of_array(a, bad);
    f.desc.array = true;
    f.desc.array_text = f.path.has_value();
    f.desc.name = f.path ? "text[]" : bad;
    f.c = null_constant(SqlKind::Text, a.pos);
    return f;
  }
  auto numeric = numeric_cast_constant(a);
  auto c = numeric ? *numeric : fold(a);
  FoldArg f{jarg_of(c), c, std::nullopt};
  if (c.type.kind != SqlKind::TextArray) return f;
  f.desc.array = f.desc.array_text = true;
  if (!is_null(c)) f.path = path_literal(array_literal(c));
  return f;
}

// A built or modified node as its constant: its canonical text.
auto jsonb_result(jsonb::ByteView node, std::int32_t pos) -> Constant {
  std::string text;
  if (auto r = jsonb::node_text(node, text); !r.ok()) throw jsonb_error(r, pos);
  return {bytes_of(text), SqlType{SqlKind::Jsonb}, false, {}, pos};
}

// to_jsonb's node of a constant, not NULL, into `store`; `key`: an object's.
auto jsonb_node_of(const Constant& c, bool key, std::vector<std::byte>& store) -> jsonb::ByteView {
  if (c.type.kind == SqlKind::Jsonb) return jsonb_value_of(c, store);
  jsonb::ByteView node;
  jsonb::Outcome r;
  if (holds_string(c.type)) {
    r = jsonb::scalar(jsonb::Scalar::String, text_of(c), {}, jsonb::vector_out(store), node);
  } else {
    auto s = jsonb_scalar_text(c.value, c.type, key);
    r = jsonb::scalar(s.kind, s.text, {}, jsonb::vector_out(store), node);
  }
  if (!r.ok()) throw jsonb_error(r, c.pos);
  return node;
}

// A stage-4 call of constants, folded at prepare as PostgreSQL's planner
// folds it: its errors are the statement's.
auto fold_jsonb_call(const std::string& name, bool op, std::vector<FoldArg> args, std::int32_t pos) -> Constant {
  using J = logical::Expr::Jsonb;
  std::vector<JArg> descs;
  for (const auto& a : args) descs.push_back(a.desc);
  auto sig = jsonb_signature(name, op, descs, pos);
  if (sig.swap) std::swap(args[0], args[1]);
  auto n = args.size();
  // Each argument read as its kind; a path as its bytes.
  std::vector<std::optional<Bytes>> paths(n);
  for (std::size_t i = 0; i < n; ++i) {
    auto& c = args[i].c;
    auto null = is_null(c);
    switch (sig.kinds[i]) {
      case JKind::Jsonb:
        if (c.unknown) c = resolved(c, SqlType{SqlKind::Jsonb});
        break;
      case JKind::Text:
        if (c.unknown) c = null ? null_constant(SqlKind::Text, c.pos) : resolved(c, SqlType{SqlKind::Text});
        break;
      case JKind::Bool:
        if (c.unknown) c = resolved(c, SqlType{SqlKind::Boolean});
        break;
      case JKind::Path:
        if (args[i].path) {
          paths[i] = args[i].path;
          c = {Datum{*args[i].path}, SqlType{SqlKind::Text}, false, {}, c.pos};
        } else if (!null) {
          paths[i] = path_literal(c);
          c = {Datum{*paths[i]}, SqlType{SqlKind::Text}, false, {}, c.pos};
        }
        break;
      case JKind::Int:
      case JKind::Any: break;
    }
  }
  auto result_null = [&] { return null_constant(sig.result.kind, pos); };
  std::vector<std::vector<std::byte>> store(n);
  auto node = [&](std::size_t i) { return jsonb_value_of(args[i].c, store[i]); };
  auto path = [&](std::size_t i) { return jsonb::ByteView{*paths[i]}; };
  auto text = [&](std::size_t i) { return text_of(args[i].c); };
  std::vector<std::byte> out;
  jsonb::ByteView result;
  auto check = [&](const jsonb::Outcome& r) {
    if (!r.ok()) throw jsonb_error(r, pos);
  };
  auto boolean = [&](bool v) -> Constant { return {v, SqlType{SqlKind::Boolean}, false, {}, pos}; };
  auto strict = sig.fn != J::SetLax && sig.fn != J::BuildArray && sig.fn != J::BuildObject;
  if (strict && std::ranges::any_of(args, [](const FoldArg& a) { return is_null(a.c); })) return result_null();
  if (MutableScope::refuses(logical::is_stable(sig.fn))) return result_null();
  switch (sig.fn) {
    case J::Contains: {
      auto v = false;
      check(jsonb::contains(node(0), node(1), {}, v));
      return boolean(v);
    }
    case J::Exists: {
      auto v = false;
      check(jsonb::exists(node(0), text(1), v));
      return boolean(v);
    }
    case J::ExistsAny:
    case J::ExistsAll: {
      auto v = false;
      check(jsonb::exists_some(node(0), path(1), sig.fn == J::ExistsAll, v));
      return boolean(v);
    }
    case J::Concat: check(jsonb::concat(node(0), node(1), {}, jsonb::vector_out(out), result)); break;
    case J::DeleteKey: check(jsonb::delete_key(node(0), text(1), {}, jsonb::vector_out(out), result)); break;
    case J::DeleteIndex:
      check(jsonb::delete_index(node(0), std::get<std::int64_t>(args[1].c.value), {}, jsonb::vector_out(out), result));
      break;
    case J::DeleteKeys: check(jsonb::delete_keys(node(0), path(1), {}, jsonb::vector_out(out), result)); break;
    case J::DeletePath: check(jsonb::delete_path(node(0), path(1), {}, jsonb::vector_out(out), result)); break;
    case J::Set:
    case J::Insert: {
      auto flag = n > 3 ? std::get<bool>(args[3].c.value) : sig.fn == J::Set;
      if (sig.fn == J::Set) {
        check(jsonb::set(node(0), path(1), node(2), flag, {}, jsonb::vector_out(out), result));
      } else {
        check(jsonb::insert(node(0), path(1), node(2), flag, {}, jsonb::vector_out(out), result));
      }
      break;
    }
    case J::SetLax: {
      auto create = n > 3 ? args[3].c : Constant{true, SqlType{SqlKind::Boolean}, false, {}, pos};
      if (is_null(args[0].c) || is_null(args[1].c) || is_null(create)) return result_null();
      std::optional<std::string> how = n > 4 ? (is_null(args[4].c) ? std::nullopt : std::optional{text(4)}) : std::optional{std::string{"use_json_null"}};
      jsonb::NullTreatment mode{};
      if (!how) check(jsonb::null_treatment(std::nullopt, mode));
      if (!is_null(args[2].c)) {
        check(jsonb::set(node(0), path(1), node(2), std::get<bool>(create.value), {}, jsonb::vector_out(out), result));
        break;
      }
      check(jsonb::null_treatment(*how, mode));
      switch (mode) {
        case jsonb::NullTreatment::RaiseException: {
          auto e = jsonb::null_value_error();
          throw SqlError{e.message, pos, e.state}.with_notes(e.detail, e.hint);
        }
        case jsonb::NullTreatment::UseJsonNull: {
          static constexpr std::array<std::byte, 1> kNull{std::byte{0x01}};
          check(jsonb::set(node(0), path(1), kNull, std::get<bool>(create.value), {}, jsonb::vector_out(out), result));
          break;
        }
        case jsonb::NullTreatment::DeleteKey: check(jsonb::delete_path(node(0), path(1), {}, jsonb::vector_out(out), result)); break;
        case jsonb::NullTreatment::ReturnTarget: return args[0].c;
      }
      break;
    }
    case J::StripNulls: check(jsonb::strip_nulls(node(0), {}, jsonb::vector_out(out), result)); break;
    case J::Pretty: {
      std::span<char> t;
      check(jsonb::pretty(node(0), {}, jsonb::vector_out(out), t));
      return text_constant(std::string{t.data(), t.size()}, pos);
    }
    case J::Path:
    case J::PathText: {
      Bytes p;
      for (std::size_t i = 1; i < n; ++i) path_append(p, is_null(args[i].c) ? std::nullopt : std::optional{text(i)});
      std::optional<jsonb::ByteView> found;
      check(jsonb::at_path(node(0), p, found));
      return jsonb_found(found, sig.fn == J::PathText, pos);
    }
    case J::ToJsonb: return jsonb_result(jsonb_node_of(args[0].c, false, store[0]), pos);
    case J::BuildArray:
    case J::BuildObject: {
      std::vector<jsonb::BuildArg> built(n);
      for (std::size_t i = 0; i < n; ++i) {
        built[i].null = is_null(args[i].c);
        auto key = sig.fn == J::BuildObject && i % 2 == 0;
        built[i].composite = key && args[i].c.type.kind == SqlKind::Jsonb;
        if (!built[i].null && !built[i].composite) built[i].node = jsonb_node_of(args[i].c, key, store[i]);
      }
      if (sig.fn == J::BuildArray) {
        check(jsonb::build_array(built, {}, jsonb::vector_out(out), result));
      } else {
        check(jsonb::build_object(built, {}, jsonb::vector_out(out), result));
      }
      break;
    }
    case J::Field:
    case J::FieldText:
    case J::Element:
    case J::ElementText:
    case J::Typeof:
    case J::ArrayLength:
    case J::PathIn:
    case J::PathArray: throw std::logic_error{"a stage-4 jsonb call of an accessor's kind"};
  }
  return jsonb_result(result, pos);
}

// a || b of jsonb constants (or an unknown literal beside one).
auto fold_jsonb_concat(const Constant& a, const Constant& b, std::int32_t pos) -> Constant {
  std::vector<FoldArg> args;
  args.push_back({jarg_of(a), a, std::nullopt});
  args.push_back({jarg_of(b), b, std::nullopt});
  return fold_jsonb_call("||", true, std::move(args), pos);
}

// Whether ARRAY[…] takes an element of type t: text and varchar(n), the
// element types an array has.
auto array_element(SqlType t) -> bool { return t.kind == SqlKind::Text || t.kind == SqlKind::Varchar; }

// Another element's refusal: PostgreSQL has the array, the layer not yet.
[[noreturn]] void refuse_element(SqlType t, std::int32_t pos) {
  not_supported("an ARRAY of " + pg_type_name(t) + " values", pos);
}

// The type of ARRAY[…]: PostgreSQL's array of its first typed element's
// type, varchar[] or text[], and of the elements' length where all have one
// VARCHAR(n). A cast to varchar of no length, which is a TEXT otherwise, is
// a varchar here, since text[] and varchar[] do not compare.
class ArrayTyping {
 public:
  void add(const ast::Expr& e, SqlType type, bool untyped) {
    if (untyped) {
      one_length_ = false;
      return;
    }
    const auto varchar = type.kind == SqlKind::Varchar || (e.kind == ast::Expr::Kind::Cast && e.cast_type == "varchar");
    const auto length = !varchar ? 0 : type.kind == SqlKind::Varchar && type.length > 0 ? type.length : kVarcharElements;
    if (!first_) first_ = length;
    one_length_ = one_length_ && *first_ == length;
  }
  [[nodiscard]] auto type() const -> SqlType {
    const SqlType t{SqlKind::TextArray, first_.value_or(0)};
    return one_length_ ? t : unmodified_array(t);
  }

 private:
  std::optional<std::uint32_t> first_;  // a TextArray's length for the first typed element
  bool one_length_{true};
};

// ARRAY[…] of constants: a string literal or NULL an element as it is
// written.
auto fold_array(const ast::Expr& e) -> Constant {
  if (e.args.empty()) empty_array(e.pos);
  refuse_nested_array(e);
  std::vector<std::optional<std::string>> elements;
  ArrayTyping typing;
  for (const auto& a : e.args) {
    auto c = fold(a);
    if (!c.unknown && !array_element(c.type)) refuse_element(c.type, a.pos);
    typing.add(a, c.type, c.unknown);
    elements.push_back(is_null(c) ? std::nullopt : std::optional{c.unknown ? c.text : text_of(c)});
  }
  return {bytes_of(text_array_out(elements)), typing.type(), false, {}, e.pos};
}

// ARRAY[…]::text[], as PostgreSQL reads it: each element cast to text, so
// ARRAY[1, 2] is taken and ARRAY[] is the empty array; to varchar(n)[] that
// text[] then cast. Null for any other cast.
auto cast_array(const ast::Expr& e) -> std::optional<ast::Expr> {
  if (e.kind != ast::Expr::Kind::Cast || !e.cast_type.ends_with("[]") || e.rhs->kind != ast::Expr::Kind::Func ||
      e.rhs->func != "array") {
    return std::nullopt;
  }
  refuse_nested_array(*e.rhs);
  auto out = ast::clone(*e.rhs);
  for (auto& a : out.args) {
    ast::Expr c{ast::Expr::Kind::Cast, {}, 0, nullptr, nullptr, a.pos};
    c.cast_type = "text";
    c.rhs = std::make_unique<ast::Expr>(std::move(a));
    a = std::move(c);
  }
  return out;
}

// cast_array of constants, folded; ARRAY[] the empty array.
auto fold_cast_array(const ast::Expr& array) -> Constant {
  if (!array.args.empty()) return fold_array(array);
  return {bytes_of("{}"), SqlType{SqlKind::TextArray}, false, {}, array.pos};
}

// ------------------------------------------------------------- text search
//
// docs/text_search_design.md, *Types, functions and operators*. A call is
// resolved here as PostgreSQL 17 resolves it. A constant is folded through
// sql/tsearch.cppm; a value only run time gives is bound by the Binder's
// search_call. A call that reads default_text_search_config is no constant.

using SearchFn = logical::Expr::Search;

// What a text search function reads an argument as.
enum class SearchSlot : std::uint8_t { None, Config, Text, Jsonb, Vector, Query, Integer, Weights, Weight, Lexemes };

// A function's name, or an operator's, and its arguments' types, None past
// the last one.
struct SearchSignature {
  std::string_view name;
  SearchFn fn{};
  std::array<SearchSlot, 4> slots{};

  [[nodiscard]] constexpr auto arity() const -> std::size_t {
    return static_cast<std::size_t>(std::ranges::find(slots, SearchSlot::None) - slots.begin());
  }
  [[nodiscard]] constexpr auto names_config() const -> bool { return slots[0] == SearchSlot::Config; }
};

constexpr auto kSearchSignatures = [] {
  using enum SearchSlot;
  using F = SearchFn;
  return std::to_array<SearchSignature>({
      {"to_tsvector", F::ToTsvector, {Text}},
      {"to_tsvector", F::ToTsvector, {Config, Text}},
      {"to_tsvector", F::JsonbToTsvector, {Jsonb}},
      {"to_tsvector", F::JsonbToTsvector, {Config, Jsonb}},
      {"to_tsquery", F::ToTsquery, {Text}},
      {"to_tsquery", F::ToTsquery, {Config, Text}},
      {"plainto_tsquery", F::PlaintoTsquery, {Text}},
      {"plainto_tsquery", F::PlaintoTsquery, {Config, Text}},
      {"phraseto_tsquery", F::PhrasetoTsquery, {Text}},
      {"phraseto_tsquery", F::PhrasetoTsquery, {Config, Text}},
      {"websearch_to_tsquery", F::WebsearchToTsquery, {Text}},
      {"websearch_to_tsquery", F::WebsearchToTsquery, {Config, Text}},
      {"ts_headline", F::Headline, {Text, Query}},
      {"ts_headline", F::Headline, {Text, Query, Text}},
      {"ts_headline", F::Headline, {Config, Text, Query}},
      {"ts_headline", F::Headline, {Config, Text, Query, Text}},
      {"ts_rank", F::Rank, {Vector, Query}},
      {"ts_rank", F::Rank, {Vector, Query, Integer}},
      {"ts_rank", F::Rank, {Weights, Vector, Query}},
      {"ts_rank", F::Rank, {Weights, Vector, Query, Integer}},
      {"ts_rank_cd", F::RankCd, {Vector, Query}},
      {"ts_rank_cd", F::RankCd, {Vector, Query, Integer}},
      {"ts_rank_cd", F::RankCd, {Weights, Vector, Query}},
      {"ts_rank_cd", F::RankCd, {Weights, Vector, Query, Integer}},
      {"setweight", F::SetWeight, {Vector, Weight}},
      {"setweight", F::SetWeightOf, {Vector, Weight, Lexemes}},
      {"strip", F::Strip, {Vector}},
      {"length", F::Length, {Vector}},
      {"||", F::Concat, {Vector, Vector}},
      {"numnode", F::NumNode, {Query}},
      {"querytree", F::QueryTree, {Query}},
      {"tsquery_phrase", F::Phrase, {Query, Query}},
      {"tsquery_phrase", F::Phrase, {Query, Query, Integer}},
      {"<->", F::Phrase, {Query, Query}},
      {"&&", F::And, {Query, Query}},
      {"tsquery_and", F::And, {Query, Query}},
      {"||", F::Or, {Query, Query}},
      {"tsquery_or", F::Or, {Query, Query}},
      {"!!", F::Not, {Query}},
      {"tsquery_not", F::Not, {Query}},
  });
}();

auto search_type(SearchFn fn) -> SqlType {
  switch (fn) {
    case SearchFn::ToTsvector:
    case SearchFn::JsonbToTsvector:
    case SearchFn::Strip:
    case SearchFn::SetWeight:
    case SearchFn::SetWeightOf:
    case SearchFn::Concat: return SqlType{SqlKind::TsVector};
    case SearchFn::ToTsquery:
    case SearchFn::PlaintoTsquery:
    case SearchFn::PhrasetoTsquery:
    case SearchFn::WebsearchToTsquery:
    case SearchFn::And:
    case SearchFn::Or:
    case SearchFn::Not:
    case SearchFn::Phrase: return SqlType{SqlKind::TsQuery};
    case SearchFn::Length:
    case SearchFn::NumNode: return SqlType{SqlKind::Integer};
    case SearchFn::Rank:
    case SearchFn::RankCd: return SqlType{SqlKind::Real};
    case SearchFn::QueryTree:
    case SearchFn::Headline: return SqlType{SqlKind::Text};
    case SearchFn::Config: return SqlType{SqlKind::BigInt};
    case SearchFn::Match: break;
  }
  return SqlType{SqlKind::Boolean};
}

// The analyzer's name for a function that makes a tsquery of a text.
auto query_from(SearchFn fn) -> std::optional<tsearch::QueryFrom> {
  if (fn == SearchFn::ToTsquery) return tsearch::QueryFrom::To;
  if (fn == SearchFn::PlaintoTsquery) return tsearch::QueryFrom::Plain;
  if (fn == SearchFn::PhrasetoTsquery) return tsearch::QueryFrom::Phrase;
  if (fn == SearchFn::WebsearchToTsquery) return tsearch::QueryFrom::Web;
  return std::nullopt;
}

// Whether every call of this name is text search's: its functions, but for
// length, which strings have too, and the operators no other type here has.
auto is_search_name(std::string_view name) -> bool {
  return name != "length" && name != "||" && name != "&&" && std::ranges::contains(kSearchSignatures, name, &SearchSignature::name);
}

// The tsvector or the tsquery that every call of this name gives.
auto search_type_of(std::string_view name) -> std::optional<SqlKind> {
  if (!is_search_name(name)) return std::nullopt;
  auto type = search_type(std::ranges::find(kSearchSignatures, name, &SearchSignature::name)->fn).kind;
  return is_search(type) ? std::optional{type} : std::nullopt;
}

auto is_regconfig_cast(const ast::Expr& e) -> bool {
  return e.kind == ast::Expr::Kind::Cast && e.cast_type == "regconfig" && e.cast_schema.empty();
}

auto reads_default_config(const ast::Expr& e, const std::vector<Shape>& args) -> bool {
  if (e.func == "@@") return !args[0].search && args[1].search != SqlKind::TsVector;
  if (e.func == "ts_headline") return args.size() < 3 || (args.size() == 3 && !is_regconfig_cast(e.args[0]) && args[2].search != SqlKind::TsQuery);
  return args.size() == 1 && (e.func == "to_tsvector" || e.func == "to_tsquery" || e.func == "plainto_tsquery" ||
                              e.func == "phraseto_tsquery" || e.func == "websearch_to_tsquery");
}

// Whether e, a call of arguments of these shapes, is text search's: ||, &&
// and length are where an argument is a tsvector or a tsquery.
auto is_search_call(const ast::Expr& e, const std::vector<Shape>& args) -> bool {
  if (e.func == "@@" || is_search_name(e.func)) return true;
  return (e.func == "||" || e.func == "&&" || e.func == "length") &&
         std::ranges::any_of(args, [](const Shape& a) { return a.search.has_value(); });
}

// Whether it is an array's: && and the array functions are, the others where
// an argument is one.
auto is_array_call(const ast::Expr& e, const std::vector<Shape>& args) -> bool {
  if (e.func == "&&" || e.func == "subscript" || std::ranges::contains(ast::kArrayFunctions, e.func)) return true;
  return (e.func == "||" || e.func == "@>" || e.func == "<@") && std::ranges::any_of(args, &Shape::array);
}

// The value of a search call on constants, at `pos`. PostgreSQL's error is
// raised as they are folded (SqlError::at_folding), at no position; a cancel
// or the memory bound ends the statement wherever the call stands.
template <typename T>
auto searched(std::expected<T, tsearch::Failure> r, std::int32_t pos) -> T {
  if (r) return std::move(*r);
  const auto& f = r.error();
  auto err = SqlError{f.message, -1, f.state}.with_notes(f.detail, f.hint);
  if (f.why == tsearch::Failure::Why::Error) err.mark_at_folding(pos);
  throw err;
}

// The NULL of the type a search call, or a cast to a search type, gives.
auto null_of_search(const ast::Expr& e) -> std::optional<Constant> {
  auto type = shape_of(e).search;
  if (!type && e.kind == ast::Expr::Kind::Func) {
    if (e.func == "@@") type = SqlKind::Boolean;
    if (is_search_name(e.func)) type = search_type(std::ranges::find(kSearchSignatures, std::string_view{e.func}, &SearchSignature::name)->fn).kind;
  }
  return type ? std::optional{null_constant(*type, e.pos)} : std::nullopt;
}

// An argument of a text search call, bound once: a constant, a value, or a
// $n that waits for what the call reads it as.
struct SearchArg {
  const ast::Expr* ast{nullptr};   // the argument, or what is cast to a type only `slot` reads
  std::string type{"unknown"};     // its type's name in a message
  bool untyped{true};
  std::optional<SearchSlot> slot{};  // regconfig, "char" and real[], which the layer has only here; None: another array
  SqlType sql{};
  std::optional<Constant> c{};
  std::optional<logical::Expr> v{};

  [[nodiscard]] auto is_param() const -> bool { return !c && !v && ast->kind == ast::Expr::Kind::Param; }
  void typed(SqlType t) {
    untyped = false;
    sql = t;
    type = pg_type_name(t);
  }
};

auto search_arg_of(const ast::Expr& a, Constant c) -> SearchArg {
  SearchArg out{.ast = &a};
  if (!c.unknown) out.typed(c.type);
  out.c = std::move(c);
  return out;
}

// ARRAY[…] of constants as the array of numbers ts_rank reads its weights
// from: under a cast to real[], of whatever each element's text gives, else of
// the numbers' common type, which a quoted element beside them is read as.
// nullopt for another array.
auto number_array(const ast::Expr& a, bool cast) -> std::optional<SearchArg> {
  if (a.kind != ast::Expr::Kind::Func || a.func != "array" || !std::ranges::all_of(a.args, is_constant)) return std::nullopt;
  std::vector<Constant> given;
  std::optional<SqlType> type;
  for (const auto& x : a.args) {
    const auto& c = given.emplace_back(fold(x));
    if (c.unknown || (cast && is_string(c.type))) continue;
    if (!is_number(c.type) && !is_float(c.type)) return std::nullopt;
    auto wider = !type || is_float(c.type) || (is_integer(*type) && is_integer(c.type) ? wider_integer(*type, c.type) == c.type : !is_float(*type) && !is_integer(c.type));
    if (wider && !(type && type->kind == SqlKind::Double)) type = c.type;
  }
  if (!type && !cast) return std::nullopt;
  std::vector<std::optional<std::string>> elements;
  for (const auto& c : given) {
    elements.push_back(is_null(c) ? std::nullopt : std::optional{text_of(c.unknown && !cast ? resolved(c, *type) : c)});
  }
  SearchArg out{.ast = &a, .untyped = false};
  if (type) out.type = (type->kind == SqlKind::Decimal ? "numeric" : pg_type_name(*type)) + "[]";
  out.slot = type && type->kind == SqlKind::Double ? SearchSlot::None : SearchSlot::Weights;  // no implicit cast to real[]
  out.c = Constant{bytes_of(text_array_out(elements)), SqlType{SqlKind::Text}, false, {}, a.pos};
  return out;
}

// An argument whose value or type the statement writes: a constant, or a cast
// to a type only `slot` reads, of anything. nullopt for another, which the
// Binder binds.
auto written_search_arg(const ast::Expr& a) -> std::optional<SearchArg> {
  if (auto numbers = number_array(a, false)) return numbers;
  if (a.kind == ast::Expr::Kind::Cast && a.cast_schema.empty()) {
    auto slot = is_regconfig_cast(a)           ? std::optional{SearchSlot::Config}
                : a.cast_type == "char"        ? std::optional{SearchSlot::Weight}
                : a.cast_type == "float4[]"    ? std::optional{SearchSlot::Weights}
                                               : std::nullopt;
    if (slot) {
      SearchArg out{.ast = a.rhs.get(), .type = slot == SearchSlot::Config ? "regconfig" : slot == SearchSlot::Weight ? "\"char\"" : "real[]",
                    .untyped = false, .slot = slot};
      if (auto numbers = slot == SearchSlot::Weights ? number_array(*a.rhs, true) : std::nullopt) {
        out.c = std::move(numbers->c);
      } else if (is_constant(*a.rhs)) {
        out.c = fold(*a.rhs);
        // A typed text read as a configuration or as weights: regconfigin and
        // array_in are STABLE, "char"'s input is not.
        const auto t = out.c->type;
        if (MutableScope::refuses(slot != SearchSlot::Weight && !out.c->unknown && is_string(t) && !is_null(*out.c))) {
          out.c = null_constant(SqlKind::Text, a.pos);
        }
        if (!out.c->unknown && !is_string(t) && !(slot == SearchSlot::Config && is_integer(t))) {
          throw SqlError{"cannot cast type " + pg_type_name(t) + " to " + out.type, a.pos, kCannotCoerce};
        }
      }
      return out;
    }
  }
  if (!is_constant(a)) return std::nullopt;
  return search_arg_of(a, fold(a));
}

auto search_fits(const SearchArg& a, SearchSlot slot) -> bool {
  if (a.slot) return *a.slot == slot;
  if (a.untyped) return true;
  switch (slot) {
    case SearchSlot::Text: return holds_string(a.sql);
    case SearchSlot::Jsonb: return a.sql.kind == SqlKind::Jsonb;
    case SearchSlot::Vector: return a.sql.kind == SqlKind::TsVector;
    case SearchSlot::Query: return a.sql.kind == SqlKind::TsQuery;
    case SearchSlot::Integer: return a.sql.kind == SqlKind::SmallInt || a.sql.kind == SqlKind::Integer;
    case SearchSlot::Lexemes: return a.sql.kind == SqlKind::TextArray;
    case SearchSlot::None:
    case SearchSlot::Config:
    case SearchSlot::Weights:
    case SearchSlot::Weight: break;
  }
  return false;
}

auto search_type_names(const std::vector<SearchArg>& args) -> std::vector<std::string> {
  std::vector<std::string> out;
  for (const auto& a : args) out.push_back(a.type);
  return out;
}

// 42883: no function, or no operator, takes arguments of these types.
[[noreturn]] void missing_search(const std::string& name, const std::vector<SearchArg>& args, std::int32_t pos) {
  auto types = search_type_names(args);
  if (!is_operator_name(name)) missing_function(name, types, pos);
  if (types.size() == 2) missing_operator(types[0], name, types[1], pos);
  throw SqlError{"operator does not exist: " + name + " " + types[0], pos, kUndefinedFunction}.with_notes(
      "", "No operator matches the given name and argument type. You might need to add an explicit type cast.");
}

// The function a call resolves to. Of several that take its typed arguments,
// the ones that read a string where an untyped one stands; still several is
// 42725.
auto search_signature(const std::string& name, const std::vector<SearchArg>& args, std::int32_t pos) -> const SearchSignature& {
  std::vector<const SearchSignature*> fits;
  for (const auto& s : kSearchSignatures) {
    if (s.name != name || s.arity() != args.size()) continue;
    if (std::ranges::equal(args, s.slots | std::views::take(args.size()), search_fits)) fits.push_back(&s);
    if (s.names_config() && !args[0].untyped && !args[0].slot && is_integer(args[0].sql)) {
      not_supported("a text search configuration given by its OID", args[0].ast->pos);
    }
  }
  auto text_at = [](std::size_t i) { return [i](const SearchSignature* s) { return s->slots[i] == SearchSlot::Text; }; };
  auto strings = fits;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i].untyped && std::ranges::any_of(fits, text_at(i))) std::erase_if(strings, std::not_fn(text_at(i)));
  }
  if (!strings.empty()) fits = std::move(strings);
  // PostgreSQL's geometric types have a <-> too.
  const auto open = name == "<->" && std::ranges::all_of(args, &SearchArg::untyped);
  if (fits.size() == 1 && !open) return *fits[0];
  if (fits.empty()) {
    auto jsonb = [](const SearchArg& a) { return !a.untyped && !a.slot && a.sql.kind == SqlKind::Jsonb; };
    if (name == "ts_headline" && std::ranges::any_of(args, jsonb)) not_supported("ts_headline of a jsonb value", pos);
    missing_search(name, args, pos);
  }
  const auto types = search_type_names(args);
  if (is_operator_name(name)) ambiguous_operator(types[0], name, types[1], pos);
  std::string list;
  for (const auto& t : types) list += (list.empty() ? "" : ", ") + t;
  throw SqlError{"function " + name + "(" + list + ") is not unique", pos, kAmbiguousFunction}.with_notes(
      "", "Could not choose a best candidate function. You might need to add explicit type casts.");
}

// The configuration a constant names, nullopt for NULL.
auto named_config(const Constant& c) -> std::optional<tsearch::Config> {
  if (is_null(c)) return std::nullopt;
  if (!c.unknown && is_integer(c.type)) not_supported("a text search configuration given by its OID", c.pos);
  auto config = tsearch::config_of(text_of(c));
  if (config) return *config;
  SqlError err{config.error().message, c.pos, config.error().state};
  err.mark_at_analysis();
  throw err;
}

// The SQL type a slot's constant or $n is of.
auto search_slot_type(SearchSlot slot) -> SqlType {
  switch (slot) {
    case SearchSlot::Jsonb: return SqlType{SqlKind::Jsonb};
    case SearchSlot::Vector: return SqlType{SqlKind::TsVector};
    case SearchSlot::Query: return SqlType{SqlKind::TsQuery};
    case SearchSlot::Integer: return SqlType{SqlKind::Integer};
    case SearchSlot::Lexemes: return SqlType{SqlKind::TextArray};
    case SearchSlot::None:
    case SearchSlot::Text:
    case SearchSlot::Config:
    case SearchSlot::Weights:
    case SearchSlot::Weight: break;
  }
  return SqlType{SqlKind::Text};
}

// A constant argument as its slot reads it: an unknown literal through its
// type's input function, the weights checked as an array of real.
auto search_constant(const Constant& c, SearchSlot slot) -> Constant {
  const auto type = search_slot_type(slot);
  if (is_null(c)) return null_constant(type.kind, c.pos);
  if (slot == SearchSlot::Weights) {
    try {
      (void)weights_in(text_of(c));
    } catch (const TextError& e) {
      literal_input_error(c, e.what(), known_sqlstate(e.sqlstate()).value_or(kInvalidTextRepresentation));
    }
  }
  if (c.unknown) return resolved(c, type);
  if (!is_string(c.type) && c.type.kind != SqlKind::Char) return c;
  auto text = text_of(c);
  if (c.type.kind == SqlKind::Char) text.resize(text.find_last_not_of(' ') + 1);
  return text_constant(std::move(text), c.pos);
}

// A tsvector's or a tsquery's value, of its text.
auto search_value_of(const Constant& c, std::int32_t pos) -> std::string {
  constexpr auto simple = tsearch::Config::Simple;
  const tsearch::Scope quiet{tsearch::Scope::limits(), tsearch::Scope::config()};  // the text's notices were given as it was folded
  const auto text = to_text(c.value, c.type);
  return c.type.kind == SqlKind::TsVector ? searched(tsearch::vector(tsearch::VectorFrom::Text, simple, text, tsearch::Form::Value), pos)
                                          : searched(tsearch::query(tsearch::QueryFrom::Text, simple, text, tsearch::Form::Value), pos);
}

// The function of sql/tsearch.cppm that `fn` is; nullopt for @@, and for the
// ones that read a text or a configuration's name, which have calls of their own.
auto search_library_function(SearchFn fn) -> std::optional<tsearch::Function> {
  using F = tsearch::Function;
  switch (fn) {
    case SearchFn::JsonbToTsvector: return F::OfStrings;
    case SearchFn::Strip: return F::Strip;
    case SearchFn::Length: return F::Length;
    case SearchFn::SetWeight: return F::SetWeight;
    case SearchFn::SetWeightOf: return F::SetWeightOf;
    case SearchFn::Concat: return F::Concat;
    case SearchFn::NumNode: return F::NumNode;
    case SearchFn::QueryTree: return F::QueryTree;
    case SearchFn::And: return F::And;
    case SearchFn::Or: return F::Or;
    case SearchFn::Not: return F::Not;
    case SearchFn::Phrase: return F::Phrase;
    case SearchFn::Rank: return F::Rank;
    case SearchFn::RankCd: return F::RankCd;
    case SearchFn::Headline: return F::Headline;
    case SearchFn::ToTsvector:
    case SearchFn::ToTsquery:
    case SearchFn::PlaintoTsquery:
    case SearchFn::PhrasetoTsquery:
    case SearchFn::WebsearchToTsquery:
    case SearchFn::Match:
    case SearchFn::Config: break;
  }
  return std::nullopt;
}

// The strings a jsonb constant holds, views of `value`, which they fill.
auto jsonb_strings(const Constant& c, std::vector<std::byte>& value) -> std::vector<std::string_view> {
  std::vector<std::string_view> out;
  std::size_t count = 0;
  if (!jsonb::parse_value(text_of(c), value).ok()) throw std::logic_error{"a jsonb constant that is none"};
  if (!jsonb::string_values(jsonb::node_of(value).value(), {}, count, &out).ok()) throw std::logic_error{"a jsonb constant that is none"};
  return out;
}

// A call of constants alone: of the configuration it names, else the scope's.
auto fold_search_call(const SearchSignature& s, const std::vector<SearchArg>& args, std::int32_t pos) -> Constant {
  const auto type = search_type(s.fn);
  std::vector<Constant> values;
  auto config = tsearch::Scope::config().value_or(tsearch::Config::Simple);
  auto null = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (s.slots[i] == SearchSlot::Config) {
      auto named = named_config(args[i].c.value());
      null = null || !named;
      config = named.value_or(config);
      continue;
    }
    values.push_back(search_constant(args[i].c.value(), s.slots[i]));
    null = null || is_null(values.back());
  }
  if (null) return null_constant(type.kind, pos);
  if (s.fn == SearchFn::ToTsvector) {
    return {bytes_of(searched(tsearch::vector(tsearch::VectorFrom::Document, config, text_of(values[0]), tsearch::Form::Exact), pos)), type, false,
            {}, pos};
  }
  if (auto from = query_from(s.fn)) {
    return {bytes_of(searched(tsearch::query(*from, config, text_of(values[0]), tsearch::Form::Exact), pos)), type, false, {}, pos};
  }

  tsearch::Arguments in{.config = config, .number = s.fn == SearchFn::Phrase ? 1 : 0};
  std::deque<std::string> held;  // what `in` views
  std::vector<std::byte> jsonb;
  std::vector<std::optional<std::string>> lexemes;
  std::vector<std::string_view> strings;
  auto text = [&](const Constant& c) -> std::string_view { return held.emplace_back(text_of(c)); };
  auto value = values.cbegin();
  for (auto slot : s.slots | std::views::take(args.size())) {
    if (slot == SearchSlot::Config) continue;
    const auto& c = *value++;
    switch (slot) {
      case SearchSlot::Vector:
      case SearchSlot::Query: (in.first.data() == nullptr ? in.first : in.second) = held.emplace_back(search_value_of(c, pos)); break;
      case SearchSlot::Text:
        if (in.text.data() == nullptr) {
          in.text = text(c);
        } else {
          in.options = text(c);
        }
        break;
      case SearchSlot::Integer: in.number = static_cast<std::int32_t>(std::get<std::int64_t>(c.value)); break;
      case SearchSlot::Weights: in.weights = weights_in(text_of(c)); break;
      case SearchSlot::Weight: in.weight = tsearch::weight_of(text(c)); break;
      case SearchSlot::Lexemes:
        lexemes = text_array_elements(text_of(c));
        for (const auto& e : lexemes) {
          if (e) strings.emplace_back(*e);
        }
        break;
      case SearchSlot::Jsonb: strings = jsonb_strings(c, jsonb); break;
      case SearchSlot::None:
      case SearchSlot::Config: break;
    }
  }
  in.strings = strings;
  auto made = searched(tsearch::call(search_library_function(s.fn).value(), in), pos);
  switch (type.kind) {
    case SqlKind::Integer: return {std::int64_t{made.number}, type, false, {}, pos};
    case SqlKind::Real: return {static_cast<double>(made.rank), type, false, {}, pos};
    case SqlKind::TsVector:
      return {bytes_of(searched(tsearch::vector(tsearch::VectorFrom::Value, config, made.data, tsearch::Form::Exact), pos)), type, false, {}, pos};
    case SqlKind::TsQuery:
      return {bytes_of(searched(tsearch::query(tsearch::QueryFrom::Value, config, made.data, tsearch::Form::Exact), pos)), type, false, {}, pos};
    default: return {bytes_of(made.data), type, false, {}, pos};
  }
}

// What @@ reads each operand as: a tsvector and a tsquery, in either order,
// a TEXT as a document (to_tsvector) on the left and, beside another, as a
// plain search (plainto_tsquery) on the right.
struct MatchOperands {
  SearchSlot left;
  SearchSlot right;
};

auto match_operands(const SearchArg& a, const SearchArg& b, std::int32_t pos) -> MatchOperands {
  auto is = [](const SearchArg& x, SqlKind k) { return !x.untyped && !x.slot && x.sql.kind == k; };
  auto text = [](const SearchArg& x) { return x.untyped || (!x.slot && holds_string(x.sql)); };
  using K = SqlKind;
  using S = SearchSlot;
  if (text(a) && text(b)) return {S::Text, S::Text};
  if (text(a) && is(b, K::TsQuery)) return {S::Text, S::Query};
  if (is(a, K::TsVector) && (b.untyped || is(b, K::TsQuery))) return {S::Vector, S::Query};
  if (is(a, K::TsQuery) && (b.untyped || is(b, K::TsVector))) return {S::Query, S::Vector};
  if (a.untyped && is(b, K::TsVector)) return {S::Query, S::Vector};
  if (is(a, K::Jsonb) && b.untyped) not_supported("operator @@ of a jsonb value", pos);
  missing_operator(a.type, "@@", b.type, pos);
}

// Whether || or && of these is text search's: of a tsvector or a tsquery
// beside another or an untyped operand, but for || with a string, which
// joins the texts, and @@'s kin of other types.
auto is_search_operator(std::string_view name, const std::vector<SearchArg>& args) -> bool {
  auto search = [](const SearchArg& a) { return !a.untyped && !a.slot && is_search(a.sql.kind); };
  if (!search(args[0]) && !search(args[1])) return false;
  auto string = [](const SearchArg& a) { return !a.untyped && !a.slot && holds_string(a.sql); };
  return name != "||" || (!string(args[0]) && !string(args[1]));
}

auto fold_search_args(const ast::Expr& e) -> std::vector<SearchArg> {
  std::vector<SearchArg> out;
  for (const auto& a : e.args) out.push_back(written_search_arg(a).value());
  return out;
}

// @@ of constants. One that reads a text is one only where the scope has the
// configuration it reads it in.
auto fold_match(const ast::Expr& e) -> Constant {
  auto args = fold_search_args(e);
  auto as = match_operands(args[0], args[1], e.pos);
  auto left = search_constant(args[0].c.value(), as.left);
  auto right = search_constant(args[1].c.value(), as.right);
  if (as.left == SearchSlot::Query) std::swap(left, right);
  if (is_null(left) || is_null(right)) return null_constant(SqlKind::Boolean, e.pos);
  const auto config = tsearch::Scope::config().value_or(tsearch::Config::Simple);
  auto vector = as.left == SearchSlot::Text
                    ? searched(tsearch::vector(tsearch::VectorFrom::Document, config, text_of(left), tsearch::Form::Value), e.pos)
                    : search_value_of(left, e.pos);
  auto query = as.right == SearchSlot::Text
                   ? searched(tsearch::query(tsearch::QueryFrom::Plain, config, text_of(right), tsearch::Form::Value), e.pos)
                   : search_value_of(right, e.pos);
  return {searched(tsearch::matches(vector, query), e.pos), SqlType{SqlKind::Boolean}, false, {}, e.pos};
}

auto fold_search(const ast::Expr& e) -> Constant {
  auto args = fold_search_args(e);
  return fold_search_call(search_signature(e.func, args, e.pos), args, e.pos);
}

auto fold_function(const ast::Expr& e) -> Constant {
  if (is_jsonb_accessor(e.func)) return fold_jsonb_accessor(e);
  if (e.func == "jsonb_typeof" || e.func == "jsonb_array_length") return fold_jsonb_function(e);
  if (is_jsonb_operator4(e.func) || is_jsonb_function4(e.func)) {
    std::vector<FoldArg> args;
    for (const auto& a : e.args) args.push_back(fold_arg(a));
    return fold_jsonb_call(e.func, is_jsonb_operator4(e.func), std::move(args), e.pos);
  }
  if (e.func == "array") return fold_array(e);
  if (e.func == "@@") return fold_match(e);
  if (is_search_name(e.func)) return fold_search(e);
  std::vector<Constant> given;
  for (const auto& a : e.args) given.push_back(fold(a));
  // substr is substring's function-call form, its arguments in the same order.
  const std::string name = e.func == "substr" ? "substring" : e.func;
  if (name == "||" || name == "&&") {
    std::vector<SearchArg> args{search_arg_of(e.args[0], given[0]), search_arg_of(e.args[1], given[1])};
    if (is_search_operator(name, args)) return fold_search_call(search_signature(name, args, e.pos), args, e.pos);
    if (name == "||") return fold_concat(given[0], given[1], e.pos);
  }
  if (name == "%") return fold_mod(given[0], given[1], e.pos);
  if (name == "extract") {
    if (given.size() != 2) no_function("pg_catalog.extract", given, e.pos);
    return fold_extract(given[0], given[1], e.pos);
  }
  if (name == "abs") {
    if (given.size() != 1) no_function(name, given, e.pos);
    return fold_abs(given[0], e.pos);
  }
  auto arity = [&](std::size_t lo, std::size_t hi) {
    if (given.size() < lo || given.size() > hi) no_function(name, given, e.pos);
  };
  auto strict = [&](const std::vector<Constant>& args, SqlKind result) -> std::optional<Constant> {
    if (std::ranges::any_of(args, is_null)) return null_constant(result, e.pos);
    return std::nullopt;
  };
  if (name == "upper" || name == "lower") {
    arity(1, 1);
    auto args = bind_args(name, given, std::vector{Slot::Text}, false, e.pos);
    if (auto n = strict(args, SqlKind::Text)) return *n;
    return text_constant(ascii_case(text_of(args[0]), name == "upper"), e.pos);
  }
  if (name == "length") {
    arity(1, 1);
    if (!given[0].unknown && is_search(given[0].type.kind)) return fold_search(e);
    if (!given[0].unknown && given[0].type.kind == SqlKind::Bytea) {
      if (is_null(given[0])) return null_constant(SqlKind::Integer, e.pos);
      return {std::ssize(std::get<Bytes>(given[0].value)), SqlType{SqlKind::Integer}, false, {}, e.pos};
    }
  }
  if (name == "length" || name == "char_length" || name == "character_length" || name == "octet_length") {
    arity(1, 1);
    auto args = bind_args(name, given, std::vector{Slot::Text}, name == "octet_length", e.pos);
    if (auto n = strict(args, SqlKind::Integer)) return *n;
    auto s = text_of(args[0]);
    return {name == "octet_length" ? static_cast<std::int64_t>(s.size()) : char_count(s), SqlType{SqlKind::Integer}, false, {}, e.pos};
  }
  if (name == "substring") {
    arity(2, 3);
    // SUBSTRING(s FROM 'x' [FOR '#']) is PostgreSQL's regular-expression
    // substring: the only function that takes the operands where they are
    // all strings or unknown literals.
    auto rest = std::span{given}.subspan(1);
    if (std::ranges::all_of(rest, [](const Constant& c) { return c.unknown || is_string(c.type); })) {
      not_yet("SUBSTRING with a pattern (a regular expression)", e.pos);
    }
    auto args = bind_args(name, given, given.size() == 2 ? std::vector{Slot::Text, Slot::Int4} : std::vector{Slot::Text, Slot::Int4, Slot::Int4},
                          true, e.pos);
    if (auto n = strict(args, SqlKind::Text)) return *n;
    return text_constant(substring_of(text_of(args[0]), int_of(args[1]),
                                      args.size() == 3 ? std::optional{int_of(args[2])} : std::nullopt, e.pos),
                         e.pos);
  }
  if (name == "btrim" || name == "ltrim" || name == "rtrim") {
    arity(1, 2);
    auto args = bind_args(name, given, given.size() == 1 ? std::vector{Slot::Text} : std::vector{Slot::Text, Slot::Text},
                          true, e.pos);
    if (auto n = strict(args, SqlKind::Text)) return *n;
    auto set = args.size() == 2 ? text_of(args[1]) : std::string{" "};
    return text_constant(trimmed(text_of(args[0]), set, name != "rtrim", name != "ltrim"), e.pos);
  }
  if (name == "position") {
    arity(2, 2);
    auto args = bind_args(name, given, std::vector{Slot::Text, Slot::Text}, true, e.pos);
    if (auto n = strict(args, SqlKind::Integer)) return *n;
    return {position_of(text_of(args[1]), text_of(args[0])), SqlType{SqlKind::Integer}, false, {}, e.pos};
  }
  if (name == "translate") {
    arity(3, 3);
    auto args = bind_args(name, given, std::vector{Slot::Text, Slot::Text, Slot::Text}, false, e.pos);
    if (auto n = strict(args, SqlKind::Text)) return *n;
    return text_constant(translated(text_of(args[0]), text_of(args[1]), text_of(args[2])), e.pos);
  }
  if (name == "overlay") {
    arity(3, 4);
    auto args = bind_args(name, given,
                          given.size() == 3 ? std::vector{Slot::Text, Slot::Text, Slot::Int4}
                                            : std::vector{Slot::Text, Slot::Text, Slot::Int4, Slot::Int4},
                          true, e.pos);
    if (auto n = strict(args, SqlKind::Text)) return *n;
    return text_constant(overlay_of(text_of(args[0]), text_of(args[1]), int_of(args[2]),
                                    args.size() == 4 ? std::optional{int_of(args[3])} : std::nullopt, e.pos),
                         e.pos);
  }
  if (name == "to_timestamp") {
    // The form HammerDB's driver sends, TO_TIMESTAMP(text, 'YYYYMMDDHH24MISS'),
    // in UTC, the layer's one time zone (docs/types_design.md).
    arity(2, 2);
    auto args = bind_args(name, given, std::vector{Slot::Text, Slot::Text}, false, e.pos);
    if (auto n = strict(args, SqlKind::TimestampTz)) return *n;
    if (MutableScope::refuses(true)) return null_constant(SqlKind::TimestampTz, e.pos);
    if (text_of(args[1]) != "YYYYMMDDHH24MISS") not_yet("TO_TIMESTAMP of another format than 'YYYYMMDDHH24MISS'", e.pos);
    auto t = text_of(args[0]);
    if (t.size() != 14 || !std::ranges::all_of(t, [](char ch) { return ch >= '0' && ch <= '9'; })) {
      throw SqlError{"invalid value \"" + t + "\" for \"YYYYMMDDHH24MISS\"", e.pos, kInvalidDatetimeFormat};
    }
    auto iso = t.substr(0, 4) + "-" + t.substr(4, 2) + "-" + t.substr(6, 2) + " " + t.substr(8, 2) + ":" + t.substr(10, 2) +
               ":" + t.substr(12, 2);
    auto type = SqlType{SqlKind::TimestampTz};
    try {
      return {from_text(iso, type, false), type, false, {}, e.pos};
    } catch (const TextError& x) {
      throw SqlError{x.what(), e.pos, known_sqlstate(x.sqlstate()).value_or(kDatetimeFieldOverflow)};
    }
  }
  no_function(name, given, e.pos);
}

// The constant expression e, folded.
auto fold(const ast::Expr& e) -> Constant {
  using K = ast::Expr::Kind;
  switch (e.kind) {
    case K::Const: return integer_constant(e.constant, e.pos);
    case K::Literal: return literal_constant(e.literal);
    case K::Plus:
    case K::Neg: {
      auto c = fold(*e.rhs);
      if (c.unknown) not_yet(std::string{"unary "} + (e.kind == K::Plus ? "+" : "-") + " of a string literal or NULL", e.pos);
      if (!is_integer(c.type) && c.type.kind != SqlKind::Decimal && !is_float(c.type)) {
        throw SqlError{std::string{"operator does not exist: "} + (e.kind == K::Plus ? "+ " : "- ") + pg_type_name(c.type), e.pos,
                       kUndefinedFunction};
      }
      if (e.kind == K::Plus || std::holds_alternative<std::monostate>(c.value)) return c;
      if (auto* d = std::get_if<double>(&c.value)) {
        *d = -*d;
        c.pos = e.pos;
        return c;
      }
      auto v = std::get<std::int64_t>(c.value);
      if (v == std::numeric_limits<std::int64_t>::min() || (is_integer(c.type) && out_of_range(c.type, -v))) {
        throw SqlError{pg_type_name(c.type) + " out of range", e.pos, kNumericValueOutOfRange};
      }
      c.value = -v;
      c.pos = e.pos;
      return c;
    }
    case K::Add: return arithmetic(fold(*e.lhs), fold(*e.rhs), Arith::Add, e.pos);
    case K::Sub: {
      // jsonb - text, integer or text[] (docs/jsonb_design.md, stage 4).
      auto x = fold(*e.lhs);
      if (is_jsonb(x)) {
        std::vector<FoldArg> args;
        args.push_back({jarg_of(x), x, std::nullopt});
        args.push_back(fold_arg(*e.rhs));
        return fold_jsonb_call("-", true, std::move(args), e.pos);
      }
      return arithmetic(x, fold(*e.rhs), Arith::Sub, e.pos);
    }
    case K::Mul: return arithmetic(fold(*e.lhs), fold(*e.rhs), Arith::Mul, e.pos);
    case K::Div: return arithmetic(fold(*e.lhs), fold(*e.rhs), Arith::Div, e.pos);
    case K::Compare: return compare_constants(fold(*e.lhs), fold(*e.rhs), e.cmp, e.pos);
    case K::IsNull: {
      auto null = std::holds_alternative<std::monostate>(fold(*e.rhs).value);
      return {null != e.negated, SqlType{SqlKind::Boolean}, false, {}, e.pos};
    }
    case K::Not:
    case K::And:
    case K::Or: return fold_boolean(e);
    case K::Cast: {
      auto array = cast_array(e);
      return cast_constant(e, array ? fold_cast_array(*array) : fold(*e.rhs));
    }
    case K::Case: return fold_case(e);
    case K::Coalesce: return fold_coalesce(e);
    case K::NullIf: return fold_nullif(e);
    case K::Func: return fold_function(e);
    case K::Clock: refuse_clock(e, "other than as a select-list value");
    case K::Column:
    case K::Param:
    case K::Aggregate:
    case K::Star:
    case K::Subquery: break;
  }
  throw SqlError{"expression not supported", e.pos};
}

auto temporal_cast(SqlKind from, SqlKind to) -> bool;

// The constant as a value of column c's type: assigned to it (INSERT's
// VALUES, SET), with PostgreSQL's assignment casts, which round a numeric
// half away from zero and write a number or a boolean as its text; or
// compared with it by `op`. A compared constant is taken only where c's
// type holds it exactly, and refused otherwise (42601): PostgreSQL then
// compares in a wider type, which the layer's keys don't
// (docs/frontend_design.md, *Known differences*). A string literal or NULL
// is read as c's type, as PostgreSQL reads an unknown literal. The range of
// an assigned value is its caller's to check.
auto coerce_value(const Constant& k, const Column& c, bool assigned, std::string_view op) -> Datum {
  auto inexact = [&] [[noreturn]] {
    not_yet("comparing " + c.name + " (" + sql_type_name(c.sql) + ") with a constant its type does not hold exactly", k.pos);
  };
  // A NUMERIC is its text: 1.5 = 1.50 is not a byte equality, so it is not
  // compared with a number yet. A string literal is read first, so text that
  // is no number is 22P02 as in PostgreSQL; a boolean, temporal or string
  // constant falls through to PostgreSQL's 42883 (no such operator).
  if (uncompared(c.sql.kind) && !assigned) {
    if (k.unknown && !std::holds_alternative<std::monostate>(k.value)) {
      try {
        (void)from_text(k.text, c.sql, true);
      } catch (const TextError& e) {
        literal_input_error(k, e);
      }
    }
    if (k.unknown || type_class(k.type.kind) == type_class(c.sql.kind)) {
      refuse_numeric("a NUMERIC column compared or computed with a constant", k.pos);
    }
  }
  if (k.unknown) {
    if (std::holds_alternative<std::monostate>(k.value)) return std::monostate{};
    Datum d;
    try {
      d = from_text(k.text, c.sql, assigned);
    } catch (const TextError& e) {
      // A number finer than a DECIMAL's scale reads only as assigned: in a
      // comparison it is a constant the type does not hold exactly.
      if (!assigned && c.sql.kind == SqlKind::Decimal) {
        try {
          (void)from_text(k.text, c.sql, true);
        } catch (const TextError&) {
          literal_input_error(k, e);
        }
        inexact();
      }
      literal_input_error(k, e);
    }
    if (!assigned) {
      if (auto why = out_of_range(compared_type(c.sql).range, d)) literal_input_error(k, *why, range_state(*why));
    }
    return d;
  }
  if (auto refusal = type_refusal(k.type, c.sql, assigned)) {
    if (assigned) throw assignment_mismatch(c.name, pg_type_name(c.sql), pg_type_name(k.type), k.pos);
    throw SqlError{"operator does not exist: " + pg_type_name(c.sql) + " " + std::string{op} + " " + pg_type_name(k.type),
                   k.pos, *refusal};
  }
  if (std::holds_alternative<std::monostate>(k.value)) return std::monostate{};
  if (c.sql.kind == SqlKind::Numeric) {
    // An integer or numeric constant: its text, the scale it is written
    // with kept, as numeric_out writes it. A float's is a cast, later.
    if (!is_number(k.type)) refuse_numeric("a " + pg_type_name(k.type) + " constant assigned to a NUMERIC column", k.pos);
    auto [v, scale] = scaled(k);
    return bytes_of(to_text(Datum{v}, numeric_type(scale)));
  }
  if (k.type.kind == SqlKind::Boolean) {
    auto b = std::get<bool>(k.value);
    if (c.sql.kind == SqlKind::Boolean) return b;
    // Assigned to a string: its text, boolout's into a NAME (which has no
    // cast from boolean, so is assigned through its output), as PostgreSQL.
    if (c.sql.kind == SqlKind::Name) return bytes_of(b ? "t" : "f");
    return bytes_of(b ? "true" : "false");
  }
  // A cast's: a string, bytes, a date or time, or a float.
  if (!is_number(k.type)) {
    if (is_string(k.type) && holds_string(c.sql)) return k.value;
    if (k.type.kind == c.sql.kind && k.type.kind != SqlKind::Real) return k.value;
    if (type_class(k.type.kind) == TypeClass::Temporal && type_class(c.sql.kind) == TypeClass::Temporal) {
      MutableScope::note(!assigned && compare_mutable(k.type.kind, c.sql.kind));
      if (auto v = exact_temporal(k, c.sql.kind)) return *v;
      // A time with time zone assigned to a time drops its offset; a
      // timestamptz assigned to one is its UTC time at offset 0.
      if (assigned && k.type.kind == SqlKind::TimeTz && c.sql.kind == SqlKind::Time) {
        return timetz_unpack(std::get<std::int64_t>(k.value)).time;
      }
      if (assigned && k.type.kind == SqlKind::TimestampTz && c.sql.kind == SqlKind::TimeTz) {
        return convert_temporal(std::get<std::int64_t>(k.value), k.type.kind, c.sql.kind);
      }
      // A pair PostgreSQL has no cast for: a date and a time, a time to a
      // date or a timestamp, a timestamp to a time with time zone.
      if (assigned && !temporal_cast(k.type.kind, c.sql.kind)) {
        throw SqlError{"column \"" + c.name + "\" is of type " + pg_type_name(c.sql) + " but expression is of type " +
                           pg_type_name(k.type),
                       k.pos, kDatatypeMismatch}
            .with_notes("", "You will need to rewrite or cast the expression.");
      }
    }
    if (assigned && holds_string(c.sql) && !is_float(k.type)) return bytes_of(cast_to_text(k.value, k.type, SqlType{SqlKind::Text}));
    // Any other assignment PostgreSQL has (a float into an integer, a
    // DECIMAL or a REAL, a timestamp into a date): the cast folded, as
    // PostgreSQL's planner folds it, by the cast a value computed per row
    // takes (fold_cast), so a constant and a column's value agree.
    if (assigned && !holds_string(c.sql) && cast_kind(k.type, c.sql) != CastKind::None) return fold_cast(k, c.sql, k.pos).value;
    const auto column = pg_type_name(c.sql);
    not_yet("a " + pg_type_name(k.type) + " constant " + (assigned ? "assigned to " : "compared with ") +
                (column.find_first_of("aeiou") == 0 ? "an " : "a ") + column + " column",
            k.pos);
  }
  auto [v, scale] = scaled(k);
  auto unit = kPowersOfTen[scale];
  switch (c.sql.kind) {
    case SqlKind::SmallInt:
    case SqlKind::Integer:
    case SqlKind::BigInt: {
      auto n = v / unit;
      if (auto r = v % unit; r != 0) {
        if (!assigned) inexact();
        if (2 * (r < 0 ? -r : r) >= unit) n += v < 0 ? -1 : 1;
      }
      if (!assigned && out_of_range(compared_type(c.sql).range, n)) inexact();
      return n;
    }
    case SqlKind::Decimal: {
      if (scale <= c.sql.scale) {
        auto n = rescale(v, static_cast<std::uint8_t>(c.sql.scale - scale));
        if (!n && assigned) throw SqlError{"numeric field overflow", k.pos, kNumericValueOutOfRange};
        if (!n) inexact();
        return *n;
      }
      auto d = kPowersOfTen[scale - c.sql.scale];
      auto n = v / d;
      if (auto r = v % d; r != 0) {
        if (!assigned) inexact();
        if (2 * (r < 0 ? -r : r) >= d) n += v < 0 ? -1 : 1;
      }
      return n;
    }
    case SqlKind::Real:
    case SqlKind::Double: {
      // As the type's input reads the number's text: once rounded, a REAL
      // to a float.
      auto text = to_text(Datum{v}, numeric_type(scale));
      if (c.sql.kind == SqlKind::Double) {
        double d = 0;
        (void)std::from_chars(text.data(), text.data() + text.size(), d);
        return d;
      }
      float f = 0;
      (void)std::from_chars(text.data(), text.data() + text.size(), f);
      // PostgreSQL compares a REAL with a number as a double: only one the
      // float holds exactly compares the same.
      if (!assigned && (v % unit != 0 || v / unit > (1 << 24) || v / unit < -(1 << 24))) inexact();
      return static_cast<double>(f);
    }
    case SqlKind::Text:
    case SqlKind::Char:
    case SqlKind::Name:
    case SqlKind::Varchar: {
      auto t = to_text(Datum{v}, numeric_type(scale));
      auto bytes = std::as_bytes(std::span{t.data(), t.size()});
      return Bytes(bytes.begin(), bytes.end());
    }
    case SqlKind::Boolean:
    case SqlKind::Bytea:
    case SqlKind::Timestamp:
    case SqlKind::TimestampTz:
    case SqlKind::Date:
    case SqlKind::Time:
    case SqlKind::TimeTz:
    case SqlKind::Numeric:
    case SqlKind::Jsonb:
    case SqlKind::Enum:
    case SqlKind::TextArray:
    case SqlKind::TsVector:
    case SqlKind::TsQuery: break;  // refused by type_refusal
  }
  throw SqlError{"expression not supported", k.pos};
}

// coerce_value, then a CHAR(n)'s value without its trailing spaces, which are
// insignificant: the form the column stores, so a compared constant matches it.
auto coerce(const Constant& k, const Column& c, bool assigned, std::string_view op) -> Datum {
  auto d = coerce_value(k, c, assigned, op);
  if (auto* b = std::get_if<Bytes>(&d); b != nullptr && c.sql.kind == SqlKind::Char) {
    while (!b->empty() && b->back() == std::byte{' '}) b->pop_back();
  }
  return d;
}

auto select_param_count(const ast::Select& s) -> std::uint32_t;

// The largest $n the statement names, its subqueries' included: its own
// parameters, which come before the constants' (Binder::fixed).
void params_in(const ast::Expr& e, std::uint32_t& n) {
  if (e.kind == ast::Expr::Kind::Param) n = std::max(n, e.param + 1);
  if (e.subquery) n = std::max(n, select_param_count(*e.subquery));
  if (e.lhs) params_in(*e.lhs, n);
  if (e.rhs) params_in(*e.rhs, n);
  for (const auto& a : e.args) params_in(a, n);  // a function's, CASE's, COALESCE's
}

void params_in(const ast::Compare& c, std::uint32_t& n) {
  if (c.kind == ast::Compare::Kind::Compare || c.kind == ast::Compare::Kind::IsNull || c.kind == ast::Compare::Kind::Value) {
    params_in(c.lhs, n);
    if (c.kind == ast::Compare::Kind::Compare) params_in(c.rhs, n);
  }
  if (c.kind == ast::Compare::Kind::Quantified || c.kind == ast::Compare::Kind::Like) {
    params_in(c.lhs, n);
    params_in(c.rhs, n);
  }
  if (c.subquery) n = std::max(n, select_param_count(*c.subquery));
  if (c.escape_param) n = std::max(n, *c.escape_param + 1);
  for (const auto& a : c.args) params_in(a, n);
}

// The parameters e names, zero-based, and every one below the largest a
// subquery in it names (params_in).
void params_used(const ast::Expr& e, std::set<std::uint32_t>& out) {
  if (e.kind == ast::Expr::Kind::Param) out.insert(e.param);
  if (e.subquery) {
    for (std::uint32_t i = 0; i < select_param_count(*e.subquery); ++i) out.insert(i);
  }
  if (e.lhs) params_used(*e.lhs, out);
  if (e.rhs) params_used(*e.rhs, out);
  for (const auto& a : e.args) params_used(a, out);
}

void params_used(const ast::Compare& c, std::set<std::uint32_t>& out) {
  std::uint32_t n = 0;
  params_in(c, n);
  // A conjunct's operands as params_in walks them; a subquery's, ESCAPE's
  // or a nested conjunct's every one up to its largest.
  if (c.kind == ast::Compare::Kind::Compare || c.kind == ast::Compare::Kind::IsNull || c.kind == ast::Compare::Kind::Value ||
      c.kind == ast::Compare::Kind::Quantified || c.kind == ast::Compare::Kind::Like) {
    params_used(c.lhs, out);
    if (c.kind != ast::Compare::Kind::IsNull && c.kind != ast::Compare::Kind::Value) params_used(c.rhs, out);
  }
  if (c.subquery || c.escape_param || !c.args.empty()) {
    for (std::uint32_t i = 0; i < n; ++i) out.insert(i);
  }
}

// s with its GROUP BY output names resolved (ast::group_output_names);
// nullopt where it has none. Defined after Binder, whose figure_colname
// names an unaliased item.
auto group_names_resolved(const ast::Select& s, const Catalog& cat) -> std::optional<ast::Select>;

auto select_param_count(const ast::Select& s) -> std::uint32_t {
  std::uint32_t n = 0;
  ast::each_operand(s, [&](const auto& x) { params_in(x, n); });
  for (const auto& item : s.from) {
    if (item.unnest) params_in(*item.unnest, n);
    if (item.call) params_in(*item.call, n);
  }
  if (s.set) n = std::max({n, select_param_count(s.set->left), select_param_count(s.set->right)});
  return n;
}

auto param_count(const ast::Statement& stmt) -> std::uint32_t {
  std::uint32_t n = 0;
  auto conjuncts = [&](const std::vector<ast::Compare>& cs) {
    for (const auto& c : cs) params_in(c, n);
  };
  std::visit(
      [&](const auto& s) {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<T, ast::Insert>) {
          for (const auto& row : s.rows) {
            for (const auto& e : row) params_in(e, n);
          }
          if (s.query) n = std::max(n, select_param_count(*s.query));
          if (s.on_conflict && s.on_conflict->update) {
            for (const auto& a : *s.on_conflict->update) params_in(a.value, n);
          }
          for (const auto& e : s.returning) params_in(e, n);
        } else if constexpr (std::is_same_v<T, ast::Select>) {
          n = select_param_count(s);
        } else if constexpr (std::is_same_v<T, ast::Update>) {
          for (const auto& a : s.set) params_in(a.value, n);
          conjuncts(s.where);
          for (const auto& e : s.returning) params_in(e, n);
        } else if constexpr (std::is_same_v<T, ast::Delete>) {
          conjuncts(s.where);
          for (const auto& e : s.returning) params_in(e, n);
        }
      },
      stmt);
  return n;
}

// A clock or session function by its SQL name, and the type it gives.
// CURRENT_ROLE and USER are CURRENT_USER, as in PostgreSQL.
auto clock_fn(const std::string& name, std::int32_t pos) -> ClockDefault::Fn {
  using F = ClockDefault::Fn;
  if (name == "current_user" || name == "current_role" || name == "user") return F::CurrentUser;
  if (name == "session_user") return F::SessionUser;
  if (name == "current_catalog") return F::CurrentCatalog;
  if (name == "current_schema") return F::CurrentSchema;
  if (name == "current_date") return F::CurrentDate;
  if (name == "current_timestamp") return F::CurrentTimestamp;
  if (name == "localtime") return F::LocalTime;
  if (name == "localtimestamp") return F::LocalTimestamp;
  if (name == "current_time") return F::CurrentTime;
  not_yet(name, pos);
}

auto clock_type(ClockDefault::Fn fn) -> SqlType {
  using F = ClockDefault::Fn;
  switch (fn) {
    case F::CurrentDate: return SqlType{SqlKind::Date};
    case F::CurrentTimestamp: return SqlType{SqlKind::TimestampTz};
    case F::LocalTime: return SqlType{SqlKind::Time};
    case F::LocalTimestamp: return SqlType{SqlKind::Timestamp};
    case F::CurrentTime: return SqlType{SqlKind::TimeTz};
    case F::CurrentUser:
    case F::SessionUser:
    case F::CurrentCatalog:
    case F::CurrentSchema: return SqlType{SqlKind::Name};
  }
  return SqlType{SqlKind::Timestamp};
}



// The slot a function's reading fills: a session function's by what it
// reads, the clock's by the type it is read as.
auto clock_slot_kind(ClockDefault::Fn fn, SqlKind as) -> ClockSlot::Kind {
  using Kind = ClockSlot::Kind;
  using F = ClockDefault::Fn;
  switch (fn) {
    case F::CurrentUser:
    case F::SessionUser: return Kind::User;
    case F::CurrentCatalog: return Kind::Catalog;
    case F::CurrentSchema: return Kind::Schema;
    case F::CurrentDate:
    case F::CurrentTimestamp:
    case F::LocalTime:
    case F::LocalTimestamp:
    case F::CurrentTime: break;
  }
  return as == SqlKind::Date          ? Kind::Date
         : as == SqlKind::Time        ? Kind::Time
         : as == SqlKind::TimeTz      ? Kind::TimeTz
         : as == SqlKind::TimestampTz ? Kind::TimestampTz
                                      : Kind::Timestamp;
}

// Whether PostgreSQL 17 has a cast from one date or time type to another:
// between a date and a timestamp, between the two timestamps, between the
// two times; a timestamp to a time, a timestamptz to a time with time zone.
// None between a date and a time, from a time to a date or a timestamp, or
// from a timestamp to a time with time zone.
auto temporal_cast(SqlKind from, SqlKind to) -> bool {
  return cast_kind(SqlType{from}, SqlType{to}) != CastKind::None;
}

// A placeholder for a reading's slot, of its physical type: never the
// statement's value (ClockSlot).
auto clock_placeholder(SqlType t) -> Datum {
  if (phys_type(t) == PhysType::Bytes) return Bytes{};
  return std::int64_t{0};
}

// The clock's reading assigned to a column of `t`, as PostgreSQL's
// assignment cast gives it (clock_assignable): 42804 for a type with no such
// cast, refused for one it has that the layer does not compute (a date to a
// timestamp, which is midnight). A precision past 6 is 6, as PostgreSQL
// takes it, with a warning. `assigned` is a value in INSERT or UPDATE, not
// a column's DEFAULT, which PostgreSQL's 42804 message names.
auto clock_default(const std::string& name, std::int64_t precision, SqlType t, const std::string& column,
                   std::int32_t pos, bool assigned) -> ClockDefault {
  auto fn = clock_fn(name, pos);
  if (!clock_assignable(fn, t.kind)) {
    auto temporal = !is_session_fn(fn) && ((type_class(t.kind) == TypeClass::Temporal && temporal_cast(clock_type(fn).kind, t.kind)) ||
                                           t.kind == SqlKind::Text || t.kind == SqlKind::Varchar || t.kind == SqlKind::Name);
    if (temporal) not_yet("the clock's " + pg_type_name(clock_type(fn)) + " assigned to a " + pg_type_name(t) + " column", pos);
    throw SqlError{"column \"" + column + "\" is of type " + pg_type_name(t) + (assigned ? " but expression" : " but default expression") +
                       " is of type " + pg_type_name(clock_type(fn)),
                   pos, kDatatypeMismatch}
        .with_notes("", "You will need to rewrite or cast the expression.");
  }
  return {fn, static_cast<std::uint8_t>(precision < 0 || precision > 6 ? 6 : precision)};
}

// A DEFAULT of a constant cast to a type (pg_dump writes every string
// default so: ''::character varying, '0'::bigint, '{}'::text[]): the constant read as
// the cast's type, as its input function reads it, then assigned to the
// column. Taken where that assignment keeps the value's type class: string
// to string, integer to integer, array to array, or the column's own type; jsonb, tsvector
// and tsquery only to themselves. A string to another type is PG 17's 42804; any other pair
// PostgreSQL assigns is refused, as not built yet.
auto cast_default(const ast::ColumnDefAst& c, SqlType t) -> Datum {
  using K = ast::Literal::Kind;
  ast::ColumnDefAst ct{"", c.default_cast, c.default_cast_typmods, false, false, std::nullopt, c.pos, {}};
  ct.type_schema = c.default_cast_schema;
  auto cast_t = ct.type.ends_with("[]") ? array_type(ct) : sql_type(ct);
  const auto& l = *c.default_value;
  // A string has no assignment cast to a type outside the strings, and a text
  // search value none but to a string: PG 17's 42804, as for an INSERT of
  // such a value.
  const auto none = is_search(t.kind) || (is_search(cast_t.kind) && !is_string(t));
  if (none ? cast_t.kind != t.kind : is_string(cast_t) && !is_string(t) && t.kind != SqlKind::Char) {
    throw SqlError{"column \"" + c.name + "\" is of type " + pg_type_name(t) + " but default expression is of type " + pg_type_name(cast_t),
                   c.pos, kDatatypeMismatch}
        .with_notes("", "You will need to rewrite or cast the expression.");
  }
  auto apart = [](SqlKind k) { return k == SqlKind::Jsonb || is_search(k); };
  if (apart(cast_t.kind) || apart(t.kind)) {
    if (cast_t.kind != t.kind || l.kind != K::String) {
      not_supported("a DEFAULT cast to " + pg_type_name(cast_t) + " for a column of type " + pg_type_name(t), c.pos);
    }
    return fold_default(l, t, c.name);
  }
  auto strings = (is_string(cast_t) && is_string(t)) || (cast_t.kind == SqlKind::TextArray && t.kind == SqlKind::TextArray);
  if (!strings && !(is_integer(cast_t) && is_integer(t)) && cast_t != t) {
    not_supported("a DEFAULT cast to " + pg_type_name(cast_t) + " for a column of type " + pg_type_name(t), c.pos);
  }
  if (l.kind == K::Null) return std::monostate{};
  auto text = l.kind == K::Bool ? std::string{l.b ? "true" : "false"} : l.text;
  Datum v;
  try {
    v = cast_from_text(text, cast_t);
  } catch (const TextError& e) {
    throw input_error(e, l.pos);
  }
  if (strings) {
    const auto& b = std::get<Bytes>(v);
    std::string read(b.size(), '\0');
    std::ranges::transform(b, read.begin(), [](std::byte x) { return static_cast<char>(x); });
    return fold_default(ast::Literal{K::String, std::move(read), false, l.pos}, t, c.name);
  }
  if (is_integer(t) && out_of_range(t, std::get<std::int64_t>(v))) {
    throw SqlError{"DEFAULT out of range for type " + sql_type_name(t), l.pos};
  }
  return v;
}

auto column_spec(const ast::ColumnDefAst& c) -> ColumnSpec {
  auto t = column_type(c);
  auto value = !c.default_value ? Datum{} : !c.default_cast.empty() ? cast_default(c, t) : fold_default(*c.default_value, t, c.name);
  ColumnSpec out{c.name, t, !c.not_null && !c.primary_key, std::move(value), {}};
  if (!c.default_clock.empty()) out.clock_default = clock_default(c.default_clock, c.default_clock_precision, t, c.name, c.pos, false);
  if (c.generated) out.generated = c.generated->text;
  return out;
}

// The keys a FOREIGN KEY may reference: a table's columns, its primary
// key, and the column sets of its unique indexes.
struct ReferencedKeys {
  std::vector<std::pair<std::string, SqlType>> columns;
  std::vector<std::string> pk;  // empty: no primary key
  std::vector<std::vector<std::string>> unique;
};

auto referenced_keys(const Table& t) -> ReferencedKeys {
  ReferencedKeys k;
  for (const auto& c : t.columns) {
    if (!c.hidden) k.columns.emplace_back(c.name, c.sql);
  }
  if (t.row_id() == nullptr) {
    for (auto id : t.pk_col_ids) k.pk.push_back(t.column(id)->name);
  }
  for (const auto& ix : t.indexes) {
    // A partial or expression index is no key a FOREIGN KEY may reference.
    if (!ix.unique || ix.partial() || std::ranges::any_of(ix.parts, &IndexPart::lower)) continue;
    auto& cols = k.unique.emplace_back();
    for (const auto& p : ix.parts) cols.push_back(t.column(p.col_id)->name);
  }
  return k;
}

// The keys of the table CREATE TABLE makes, for a FOREIGN KEY on itself.
auto referenced_keys(const CreateTableDdl& t) -> ReferencedKeys {
  ReferencedKeys k;
  for (const auto& c : t.columns) k.columns.emplace_back(c.name, c.sql);
  k.pk = t.pk;
  for (const auto& u : t.unique) k.unique.push_back(u.columns);
  return k;
}

// Whether a column of type `fk` may reference one of type `key`, as
// PostgreSQL decides it: by an equality of the key's type, the column cast
// to it implicitly where they differ. So it goes one way: an INTEGER
// references a DECIMAL or a REAL key, not the reverse.
auto references_type(SqlType fk, SqlType key) -> bool {
  auto is_date = [](SqlType t) { return t.kind == SqlKind::Date || t.kind == SqlKind::Timestamp || t.kind == SqlKind::TimestampTz; };
  if (is_integer(key)) return is_integer(fk);
  if (key.kind == SqlKind::Decimal) return is_integer(fk) || fk.kind == SqlKind::Decimal;
  if (is_float(key)) return is_integer(fk) || fk.kind == SqlKind::Decimal || is_float(fk);
  if (is_string(key)) return is_string(fk);
  if (is_date(key)) return is_date(fk);
  // text[] and varchar[] have no equality of the two; varchar(n)[] of any
  // lengths do.
  if (fk.kind == SqlKind::TextArray && key.kind == SqlKind::TextArray) return (fk.length == 0) == (key.length == 0);
  return fk.kind == key.kind;
}

// PostgreSQL's checks of a FOREIGN KEY when it is created: its columns,
// those it references, and a primary key or unique index of exactly those
// columns, in any order, of types an equality compares; then the layer's
// own, types whose values it compares (fk_encodings_compare).
void check_foreign_key(const CreateTableDdl& t, const ast::ForeignKeyAst& f, const ReferencedKeys& ref) {
  auto type_of = [&](const auto& cols, const std::string& name) -> std::optional<SqlType> {
    for (const auto& [n, ty] : cols) {
      if (n == name) return ty;
    }
    return std::nullopt;
  };
  std::vector<std::pair<std::string, SqlType>> own;
  for (const auto& c : t.columns) own.emplace_back(c.name, c.sql);
  auto missing = [&](const std::string& c) {
    throw SqlError{"column \"" + c + "\" referenced in foreign key constraint does not exist", f.pos, kUndefinedColumn};
  };
  for (const auto& c : f.columns) {
    if (!type_of(own, c)) missing(c);  // one named twice is taken, as PostgreSQL takes it
  }
  auto refs = f.ref_columns;
  if (refs.empty()) {
    if (ref.pk.empty()) throw SqlError{"there is no primary key for referenced table \"" + f.table.name + "\"", f.pos, kUndefinedObject};
    refs = ref.pk;
  } else {
    for (const auto& c : refs) {
      if (!type_of(ref.columns, c)) missing(c);
      if (std::ranges::count(refs, c) > 1) {
        throw SqlError{"foreign key referenced-columns list must not contain duplicates", f.pos, kInvalidForeignKey};
      }
    }
  }
  if (refs.size() != f.columns.size()) {
    throw SqlError{"number of referencing and referenced columns for foreign key disagree", f.pos, kInvalidForeignKey};
  }
  auto same_set = [&](const std::vector<std::string>& key) {
    return key.size() == refs.size() && std::ranges::all_of(refs, [&](const auto& c) { return std::ranges::contains(key, c); });
  };
  if (!same_set(ref.pk) && std::ranges::none_of(ref.unique, same_set)) {
    throw SqlError{"there is no unique constraint matching given keys for referenced table \"" + f.table.name + "\"", f.pos,
                   kInvalidForeignKey};
  }
  for (std::size_t i = 0; i < refs.size(); ++i) {
    if (type_of(own, f.columns[i])->kind == SqlKind::Numeric) {
      throw SqlError{"NUMERIC column \"" + f.columns[i] + "\" without a precision in a foreign key is not supported yet", f.pos,
                     kFeatureNotSupported};
    }
    if (type_of(own, f.columns[i])->kind == SqlKind::Jsonb) {
      throw SqlError{"jsonb column \"" + f.columns[i] + "\" in a foreign key is not supported yet", f.pos, kFeatureNotSupported};
    }
    if (!references_type(*type_of(own, f.columns[i]), *type_of(ref.columns, refs[i]))) {
      auto name = f.name;
      if (name.empty()) {
        name = t.name.name;
        for (const auto& c : f.columns) name += "_" + c;
        name += "_fkey";
      }
      throw SqlError{"foreign key constraint \"" + name + "\" cannot be implemented", f.pos, kDatatypeMismatch};
    }
  }
  for (std::size_t i = 0; i < refs.size(); ++i) {
    auto fk = *type_of(own, f.columns[i]);
    auto key = *type_of(ref.columns, refs[i]);
    if (!fk_encodings_compare(fk, key)) {
      throw SqlError{"a foreign key from type " + sql_type_name(fk) + " to type " + sql_type_name(key) + " is not supported yet",
                     f.pos, kFeatureNotSupported};
    }
  }
}

// A call of random(), refused as it is written: the binder takes it in a few
// places and forms alone.
auto is_random(const ast::Expr& e) -> bool { return e.kind == ast::Expr::Kind::Func && e.func == "random"; }

// Calls `visit` with `e` and every expression in it, but a subquery's.
template <typename Visit>
void each_expression(const ast::Expr& e, const Visit& visit) {
  visit(e);
  if (e.lhs) each_expression(*e.lhs, visit);
  if (e.rhs) each_expression(*e.rhs, visit);
  for (const auto& a : e.args) each_expression(a, visit);
}
template <typename Visit>
void each_expression(const ast::Compare& w, const Visit& visit) {
  each_expression(w.lhs, visit);
  each_expression(w.rhs, visit);
  for (const auto& a : w.args) each_expression(a, visit);
}

class Binder {
public:
  // `own_params`: how many parameters the statement's text names, $1 to
  // its largest $n, each of which must get a type.
  Binder(const Catalog& cat, std::uint32_t own_params) : cat_{cat}, own_params_{own_params} { params_.resize(own_params); }

  // Each table this binder resolved by name in a FROM, in any position of
  // the query (a subquery's in a select list, WHERE, GROUP BY, HAVING or
  // ORDER BY, an arm of a set operation), in order and repeated as met; a
  // table a view's body brought in (ast::FromItem::of_view) is the view's,
  // not recorded. CREATE VIEW's dependencies come from it.
  [[nodiscard]] auto resolved_relations() const -> const std::vector<std::uint32_t>& { return resolved_; }
  // Each unqualified table name it resolved so, and the schema it found the
  // table in: a view's stored names (docs/catalog_design.md, rule 2).
  [[nodiscard]] auto resolved_names() const -> const std::vector<ViewName>& { return resolved_names_; }

  // $1 .. $n start typed (bind's fixed_params): each as a column of its type,
  // which its first use is then checked against.
  void fix_params(std::span<const SqlType> types) {
    if (params_.size() < types.size()) params_.resize(types.size());
    for (std::size_t i = 0; i < types.size(); ++i) {
      const auto& col = typed_params_.emplace_back(
          Column{0, "$" + std::to_string(i + 1), types[i], phys_type(types[i]), true, std::monostate{}});
      params_[i].first = ParamUse::FirstUse{phys_type(types[i]), &col, Use::Compared, false, -1};
    }
    fixed_params_ = types.size();
  }

  // What INSERT … SELECT's query fills (assign): `listed`, the statement
  // names its columns; else they are the table's, the leading ones filled.
  struct AssignTo {
    const Table* table;
    std::vector<const Column*> columns;
    bool listed;
  };

  // A constant's value as a parameter the API binds after the statement's
  // own. Its value is checked here or where it is written, so it has no
  // range check before the plan runs.
  // A REAL constant is the float its text rounds to, as PostgreSQL reads a
  // float4: a filter compares that, as the column holds it.
  auto fixed(Datum v, SqlType t) -> logical::Expr {
    if (auto* d = std::get_if<double>(&v); d != nullptr && t.kind == SqlKind::Real) *d = float_rounding(*d);
    auto n = own_params_ + bytecask::sql::narrow<std::uint32_t>(fixed_.size());
    fixed_.push_back(std::move(v));
    fixed_types_.push_back(phys_type(t));
    fixed_sql_.push_back(t);
    return logical::param(n, t);
  }
  // CURRENT_DATE, LOCALTIME or LOCALTIMESTAMP, or a session function
  // (CURRENT_USER, …): a constant slot the runtime fills with the
  // statement's time, or the session's name, on every run.
  auto clock(const ast::Expr& e) -> logical::Output {
    if (e.func == "pg_current_snapshot") {
      auto type = SqlType{SqlKind::Text};
      auto expr = fixed(clock_placeholder(type), type);
      clocks_.push_back({expr.param - own_params_, ClockSlot::Kind::Snapshot, 0});
      return {std::move(expr), e.column};
    }
    auto fn = clock_fn(e.func, e.pos);
    // PostgreSQL warns and uses 6 for a larger precision.
    auto precision = static_cast<std::uint8_t>(e.constant < 0 || e.constant > 6 ? 6 : e.constant);
    auto type = clock_type(fn);
    // A placeholder, never the statement's value: no rewrite may fold or
    // range-check it, as the API replaces it on every run (ClockSlot).
    auto expr = fixed(clock_placeholder(type), type);
    clocks_.push_back({expr.param - own_params_, clock_slot_kind(fn, type.kind), precision});
    return {std::move(expr), e.column.empty() ? e.func : e.column};
  }
  // The statement's reading of the clock as a column of `target`'s type
  // takes it (clock_assignable): a parameter the API fills on each run, as
  // it fills a clock in a select list.
  auto clock_reading(ClockDefault d, const Column& target) -> logical::Expr {
    // A placeholder, never the statement's value: no rewrite may fold or
    // range-check it, as the API replaces it on every run (ClockSlot). A
    // session function's NAME is checked as it is written into the column
    // (a VARCHAR(n) too short is 22001), as PostgreSQL's assignment cast.
    auto expr = fixed(clock_placeholder(target.sql), target.sql);
    clocks_.push_back({expr.param - own_params_, clock_slot_kind(d.fn, target.sql.kind), d.precision});
    return expr;
  }
  // A clock reading of a TIME (LOCALTIME) compared with a TIME WITH TIME
  // ZONE, `peer`: its slot read as a time with time zone instead, the same
  // reading at offset 0, as PostgreSQL casts a time to one. False for any
  // other pair.
  auto clock_as_timetz(logical::Expr& x, const logical::Expr& peer) -> bool {
    if (x.type.kind != SqlKind::Time || peer.type.kind != SqlKind::TimeTz) return false;
    if (x.kind != logical::Expr::Kind::Param || !is_fixed(x.param)) return false;
    auto slot = x.param - own_params_;
    auto k = std::ranges::find_if(clocks_, [&](const ClockSlot& c) { return c.slot == slot; });
    if (k == clocks_.end() || k->kind != ClockSlot::Kind::Time) return false;
    k->kind = ClockSlot::Kind::TimeTz;
    x.type = SqlType{SqlKind::TimeTz};
    fixed_sql_.at(slot) = x.type;
    return true;
  }
  [[nodiscard]] auto take_clocks() -> std::vector<ClockSlot> { return std::move(clocks_); }
  [[nodiscard]] auto is_fixed(std::uint32_t n) const -> bool { return n >= own_params_; }
  [[nodiscard]] auto is_clock(std::uint32_t n) const -> bool {
    return is_fixed(n) && std::ranges::contains(clocks_, n - own_params_, &ClockSlot::slot);
  }
  // Whether `e`, bound, calls a function PostgreSQL 17 has as STABLE or
  // VOLATILE. What binding it folded away is MutableScope's to say.
  [[nodiscard]] auto calls_mutable(const logical::Expr& e) const -> bool {
    using E = logical::Expr;
    using K = E::Kind;
    auto of = [&](std::size_t i) { return e.args[i].type.kind; };
    auto calls = [&] {
      switch (e.kind) {
        case K::Random: return true;
        case K::Param: return is_clock(e.param);  // default_text_search_config's too
        case K::Cast: return cast_mutable(of(0), e.type.kind);
        case K::Concat: return std::ranges::any_of(e.args, [](const E& a) { return cast_mutable(a.type.kind, SqlKind::Text); });
        case K::Extract: return of(0) == SqlKind::TimestampTz;
        case K::Compare: return compare_mutable(of(0), of(1));
        case K::ArrayFn: return logical::is_stable(e.array);
        case K::Search: return logical::is_stable(e.search);
        case K::Jsonb: return logical::is_stable(e.jsonb);
        case K::Column:
        case K::Const:
        case K::Add:
        case K::Sub:
        case K::Mul:
        case K::Div:
        case K::Mod:
        case K::Neg:
        case K::Abs:
        case K::Aggregate:
        case K::And:
        case K::Or:
        case K::Not:
        case K::IsNull:
        case K::Like:
        case K::Truth:
        case K::InSet:
        case K::Case:
        case K::Coalesce:
        case K::Substr:
        case K::TextFn:
        case K::Array:
        case K::ArrayAny:
        case K::GroupKey: return false;
      }
      return false;
    }();
    if (calls) return true;
    // An array read as a path goes through its text in the layer alone (path_in).
    const auto path = e.kind == K::Jsonb && e.jsonb == E::Jsonb::PathIn && e.args[0].kind == K::Cast &&
                      e.args[0].args[0].type.kind == SqlKind::TextArray;
    return std::ranges::any_of(path ? e.args[0].args : e.args, [&](const E& a) { return calls_mutable(a); });
  }
  [[nodiscard]] auto fixed_value(std::uint32_t n) const -> const Datum& { return fixed_.at(n - own_params_); }
  [[nodiscard]] auto fixed_values() const -> const std::vector<Datum>& { return fixed_; }
  [[nodiscard]] auto fixed_types() const -> const std::vector<PhysType>& { return fixed_types_; }
  [[nodiscard]] auto fixed_sql() const -> const std::vector<SqlType>& { return fixed_sql_; }
  [[nodiscard]] auto take_subqueries() -> std::vector<logical::Subquery> { return std::move(subqueries_); }
  // The tables the plan names that the catalog does not hold: the instances
  // and the derived relations.
  [[nodiscard]] auto take_instances() -> std::vector<std::unique_ptr<Table>> {
    auto out = std::move(instances_);
    for (auto& d : derived_) out.push_back(std::move(d.table));
    derived_.clear();
    return out;
  }
  void set_scope(std::vector<const Table*> tables) { scope_ = std::move(tables); }

  // The items of one list of assigned values, an UPDATE's or ON CONFLICT's
  // SET or a row of VALUES, are bound between begin_list and end_list:
  // the scope of PostgreSQL's 42P08 (inconsistent_param). `typed_before`:
  // the parameters PostgreSQL types before it analyses the list.
  // `value` gives an item's expression.
  template <typename Items, typename Value>
  void begin_list(const Items& items, Value value, std::set<std::uint32_t> typed_before) {
    list_ = ++lists_;
    list_deducing_.clear();
    for (const auto& item : items) {
      const ast::Expr& e = value(item);
      if (e.kind != ast::Expr::Kind::Param) params_used(e, list_deducing_);
    }
    typed_before_ = std::move(typed_before);
  }
  void end_list() {
    list_ = 0;
    list_deducing_.clear();
    typed_before_.clear();
  }

  // A subquery's SELECT, bound as any is, then listed to run before the
  // statement's plan (logical::Subquery), its values in hidden parameters
  // after the constants': its index and first parameter. One level deep,
  // not FOR UPDATE; of one column, but for EXISTS, whose rows are counted
  // and taken one at most. `elements`: of text[]s, whose elements are the
  // rows (logical::Subquery). A correlated one (correlation, below) takes
  // each outer column it reads as a hidden parameter of its own, an
  // argument set from the outer row before each run.
  struct BoundSubquery {
    std::uint32_t index;
    std::uint32_t param;
    SqlType type;
    std::string name;
  };
  auto subquery(const ast::Select& written, logical::Subquery::Kind kind, std::int32_t pos, bool elements = false) -> BoundSubquery {
    if (!stored_in_.empty()) throw SqlError{"cannot use subquery in " + stored_in_, pos, kFeatureNotSupported};
    if (depth_ > 0) not_yet("a subquery inside a subquery", pos);
    if (written.for_update) not_yet("FOR UPDATE in a subquery", pos);
    // A GROUP BY output name is the subquery's item, never a column of the
    // query around it (PostgreSQL reads only the subquery's own FROM for
    // its input columns): resolved before correlation is looked for.
    auto resolved = group_names_resolved(written, cat_);
    const auto& q = resolved ? *resolved : written;
    if (correlated(q)) correlation(q, kind, pos);
    auto joins = std::move(joins_);
    auto scope = std::move(scope_);
    ++depth_;
    auto root = select(q);
    --depth_;
    std::vector<logical::Subquery::Arg> args;
    if (correlating_) args = std::move(correlating_->args);
    correlating_.reset();
    joins_ = std::move(joins);
    scope_ = std::move(scope);
    using K = logical::Subquery::Kind;
    SqlType type{SqlKind::Boolean};
    std::string name = "?column?";
    if (kind == K::Exists) {
      // EXISTS needs one row: past the OFFSET, if there is one.
      auto* l = std::get_if<logical::Limit>(&root->op);
      if (l == nullptr) {
        root = logical::node(logical::Limit{std::move(root), 1});
      } else if (l->n - l->offset > 1) {
        l->n = l->offset + 1;
      }
    } else {
      const auto& outs = outputs_of(*root);
      if (outs.size() != 1) throw SqlError{"subquery must return only one column", pos};
      type = elements ? SqlType{SqlKind::Text} : outs[0].expr.type;
      // AVG's or a NUMERIC column's: compared or matched where a subquery
      // stands, which a NUMERIC is not yet.
      if (uncompared(type.kind)) refuse_uncompared(type, "a subquery of", "value", pos);
      name = outs[0].name;
    }
    // Its parameters, NULL until it runs: its value or values, then its flags.
    auto value = [&] { return fixed(Datum{}, type).param; };
    auto flag = [&] { return fixed(Datum{}, SqlType{SqlKind::Boolean}).param; };
    std::uint32_t first = 0;
    switch (kind) {
      case K::Value: first = value(); break;
      case K::Exists: first = flag(); break;
      case K::Bounds:
        first = value();
        (void)value();
        (void)flag();
        (void)flag();
        break;
      case K::Set:
        first = flag();
        (void)flag();
        break;
    }
    auto index = bytecask::sql::narrow<std::uint32_t>(subqueries_.size());
    subqueries_.push_back({std::move(root), kind, type, first, std::move(args), elements});
    return {index, first, type, name};
  }

  // A correlated subquery, as far as the layer runs one (docs/frontend_design.md,
  // *Subqueries*): IN, NOT IN, EXISTS, ANY or ALL, a conjunct of the WHERE
  // of a query of one table, itself of one table, each outer column it reads
  // compared with a column of its own in its WHERE. Anything else is refused
  // here, before it is bound (#836). Sets correlating_, which compare()
  // reads.
  void correlation(const ast::Select& q, logical::Subquery::Kind kind, std::int32_t pos) {
    if (kind == logical::Subquery::Kind::Value) not_yet("a correlated scalar subquery", pos);
    if (scope_.size() != 1) not_yet("a correlated subquery in a query of a join", pos);
    if (!in_where_) not_yet("a correlated subquery outside a WHERE", pos);
    // An arm's plan is printed apart from the statement's subqueries.
    if (in_set_arm_) not_yet("a correlated subquery in an arm of a set operation (UNION, INTERSECT, EXCEPT)", pos);
    if (Table::derived(scope_[0]->id)) not_yet("a correlated subquery in a query of a grouped view", pos);
    if (q.set) not_yet("a correlated subquery of a set operation (UNION, INTERSECT, EXCEPT)", pos);
    if (q.from.size() != 1) not_yet(q.from.empty() ? "a correlated subquery without FROM" : "a correlated subquery of a join", pos);
    if (q.from[0].derived) not_yet("a correlated subquery of a grouped view", pos);
    auto outer = [&](const ast::Expr& e) { return outer_ref(q, scope_, e); };
    std::function<void(const ast::Expr&, const char*)> none = [&](const ast::Expr& e, const char* where) {
      if (e.kind == ast::Expr::Kind::Column && outer(e)) {
        not_yet(std::string{"a column of the query around a subquery "} + where, e.pos);
      }
      if (e.lhs) none(*e.lhs, where);
      if (e.rhs) none(*e.rhs, where);
      for (const auto& a : e.args) none(a, where);
    };
    constexpr auto kElsewhere = "other than compared with a column of the subquery";
    std::function<void(const ast::Compare&)> conjunct = [&](const ast::Compare& c) {
      using K = ast::Compare::Kind;
      switch (c.kind) {
        case K::And:
        case K::Or:
        case K::Not:
          for (const auto& a : c.args) conjunct(a);
          return;
        case K::Compare: {
          auto column = [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Column; };
          auto lo = column(c.lhs) && outer(c.lhs);
          auto ro = column(c.rhs) && outer(c.rhs);
          if ((lo && column(c.rhs) && !ro) || (ro && column(c.lhs) && !lo)) return;
          none(c.lhs, kElsewhere);
          none(c.rhs, kElsewhere);
          return;
        }
        case K::IsNull:
        case K::Like:
        case K::Exists:
        case K::Quantified:
        case K::Const:
        case K::Value:
          none(c.lhs, kElsewhere);
          none(c.rhs, kElsewhere);
          return;
      }
    };
    for (const auto& c : q.where) conjunct(c);
    for (const auto& e : q.targets) none(e, "in its select list");
    for (const auto& e : q.group_by) none(e, "in its GROUP BY");
    for (const auto& o : q.order_by) none(o.expr, "in its ORDER BY");
    std::function<void(const ast::Compare&)> having = [&](const ast::Compare& c) {
      none(c.lhs, "in its HAVING");
      none(c.rhs, "in its HAVING");
      for (const auto& a : c.args) having(a);
    };
    for (const auto& c : q.having) having(c);
    correlating_ = Correlation{&q, scope_, {}};
  }

  // A column of the outer query the correlated subquery being bound
  // compares with its column c, as a hidden parameter: one per column and
  // type, NULL until an outer row sets it. Of a type a comparison of the
  // two takes (comparable), as a subquery's value compared with a column
  // is: an integer wider than c's key part is a filter, never a key bound.
  auto outer_param(const ast::Expr& ref, const Column& c, std::int32_t pos) -> logical::Expr {
    const auto* t = correlating_->outer[0];
    const auto* oc = column(*t, ref);
    if (oc->sql.kind == SqlKind::Char || c.sql.kind == SqlKind::Char) {
      not_yet("a correlated subquery comparing a CHAR(n) column", pos);
    }
    numeric_compared(oc->sql, c.sql, pos);
    if (!compares(oc->sql, c)) {
      not_yet("comparing " + c.name + " (" + sql_type_name(c.sql) + ") with the outer column " + oc->name + " (" +
                  sql_type_name(oc->sql) + ") in a correlated subquery",
              pos);
    }
    auto as = subquery_param_type(oc->sql, c);
    auto col = logical::column_of(t->id, *oc).col;
    auto& args = correlating_->args;
    auto it = std::ranges::find_if(args, [&](const logical::Subquery::Arg& a) {
      return a.col == col && fixed_sql_.at(a.param - own_params_) == as;
    });
    if (it != args.end()) return logical::param(it->param, as);
    auto p = fixed(Datum{}, as).param;
    args.push_back({col, p});
    return logical::param(p, as);
  }

  // The select list of a bound SELECT: its Project's or its Aggregate's,
  // under any Sort, Limit or HAVING Filter.
  static auto outputs_of(const logical::Node& n) -> const std::vector<logical::Output>& {
    if (const auto* p = std::get_if<logical::Project>(&n.op)) return p->exprs;
    if (const auto* a = std::get_if<logical::Aggregate>(&n.op)) return a->aggs;
    if (const auto* o = std::get_if<logical::SetOp>(&n.op)) return o->outputs;
    const auto* in = logical::input_of(n);
    if (in == nullptr || !*in) throw std::logic_error{"a bound SELECT with no select list"};
    return outputs_of(**in);
  }

  // Whether column reference e of subquery q names a column of the query
  // around it, whose relations are `outer`: qualified by one of their names
  // and none of q's, or unqualified, of none of q's own relations but of
  // one of `outer`'s.
  auto outer_ref(const ast::Select& q, std::span<const Table* const> outer, const ast::Expr& e) const -> bool {
    if (!e.table.empty()) {
      if (std::ranges::any_of(q.from, [&](const ast::FromItem& item) { return e.table == item.name(); })) return false;
      return std::ranges::any_of(outer, [&](const Table* t) { return t->name == e.table; });
    }
    for (const auto& item : q.from) {
      if (item.derived) {  // its columns are its aliases
        if (std::ranges::contains(item.column_aliases, e.column)) return false;
      } else if (item.unnest) {
        if (std::ranges::contains(item.unnest_columns(), e.column)) return false;
      } else if (const auto* t = cat_.table(lookup_name(item.table, cat_)); t != nullptr && t->column(e.column) != nullptr) {
        return false;
      }
    }
    return std::ranges::any_of(outer, [&](const Table* t) { return t->column(e.column) != nullptr; });
  }

  // Whether the subquery names a column of the query around it.
  auto correlated(const ast::Select& q) const -> bool {
    if (q.set) return correlated(q.set->left) || correlated(q.set->right);
    std::function<bool(const ast::Expr&)> in_expr = [&](const ast::Expr& e) {
      if (e.kind == ast::Expr::Kind::Column && outer_ref(q, scope_, e)) return true;
      return (e.lhs && in_expr(*e.lhs)) || (e.rhs && in_expr(*e.rhs)) || std::ranges::any_of(e.args, in_expr);
    };
    std::function<bool(const ast::Compare&)> in_compare = [&](const ast::Compare& c) {
      return in_expr(c.lhs) || in_expr(c.rhs) || std::ranges::any_of(c.args, in_compare);
    };
    return std::ranges::any_of(q.targets, in_expr) || std::ranges::any_of(q.where, in_compare) ||
           std::ranges::any_of(q.having, in_compare) || std::ranges::any_of(q.group_by, in_expr) ||
           std::ranges::any_of(q.order_by, [&](const ast::OrderItem& o) { return in_expr(o.expr); });
  }

  // Whether a column of type `col` is compared with a subquery's value of
  // type `sub` as it holds it: integers with integers, compared as 64 bits
  // whatever their declared widths, so one past the column's type matches
  // nothing and bounds a range where it falls; a DECIMAL of its
  // scale; strings with strings; any other type its own.
  // The type of a parameter holding a subquery's value compared with c: c's
  // type, unless the value is a wider integer than c's key part holds; then
  // its own, which the search compares as a filter on the row, never through
  // the key (types_design.md, *Key encoding*).
  static auto subquery_param_type(SqlType sub, const Column& c) -> SqlType {
    auto wider = is_integer(c.sql) && key_part_of(sub, false, false).width > key_part_of(c.sql, false, false).width;
    return wider ? sub : c.sql;
  }

  [[nodiscard]] static auto compares(SqlType sub, const Column& c) -> bool {
    return (is_integer(sub) && is_integer(c.sql)) ||
           (sub.kind == SqlKind::Decimal && c.sql.kind == SqlKind::Decimal && sub.scale == c.sql.scale) ||
           (is_string(sub) && is_string(c.sql)) || (!is_integer(sub) && sub.kind != SqlKind::Decimal && sub.kind == c.sql.kind);
  }

  // l <op> r, of operands a comparison takes: an order of a type that has
  // none yet is refused.
  static auto comparison(ast::Compare::Op op, logical::Expr l, logical::Expr r, std::int32_t pos) -> logical::Expr {
    if (op != ast::Compare::Op::Eq && unordered(l.type.kind)) refuse_uncompared(l.type, "an ordered comparison of", "value", pos);
    return logical::compare(op, std::move(l), std::move(r));
  }

  static void comparable(SqlType sub, const Column& c, std::string_view op, std::int32_t pos) {
    if (sub.kind == SqlKind::TextArray && c.sql.kind == SqlKind::TextArray) no_operator(c.sql, op, sub, pos);
    if (type_class(sub.kind) == type_class(c.sql.kind)) numeric_compared(sub, c.sql, pos);
    if (!compares(sub, c)) {
      not_yet("comparing " + c.name + " (" + sql_type_name(c.sql) + ") with a subquery of " + sql_type_name(sub), pos);
    }
  }

  // x op ANY (subquery), x a column, three-valued as PostgreSQL's: true
  // where a row's value makes x op it true; else NULL where a row is NULL,
  // or x is and a row exists; else false, over no rows too. = ANY tests the
  // subquery's set; every other operator its bounds. `elements`: of the
  // elements of the subquery's array.
  auto any_of(const logical::Expr& x, const Column& c, ast::ValueCompare op, const ast::Select& q, std::int32_t pos, bool elements = false)
      -> logical::Expr {
    using K = logical::Expr::Kind;
    auto truth = [](std::uint32_t p) {
      auto e = logical::expr(K::Truth, SqlType{SqlKind::Boolean});
      e.args.push_back(logical::param(p, SqlType{SqlKind::Boolean}));
      return e;
    };
    logical::Expr core;
    std::uint32_t flags = 0;
    if (op == ast::ValueCompare::Eq) {
      auto s = subquery(q, logical::Subquery::Kind::Set, pos, elements);
      comparable(s.type, c, value_op_text(op), pos);
      core = logical::expr(K::InSet, SqlType{SqlKind::Boolean});
      core.args.push_back(x);
      core.constant = s.index;
      flags = s.param;
    } else {
      auto s = subquery(q, logical::Subquery::Kind::Bounds, pos, elements);
      comparable(s.type, c, value_op_text(op), pos);
      auto hi = logical::param(s.param, subquery_param_type(s.type, c));
      auto lo = logical::param(s.param + 1, subquery_param_type(s.type, c));
      flags = s.param + 2;
      switch (op) {
        case ast::ValueCompare::Lt: core = comparison(ast::Compare::Op::Lt, x, std::move(hi), pos); break;
        case ast::ValueCompare::Le: core = comparison(ast::Compare::Op::Le, x, std::move(hi), pos); break;
        case ast::ValueCompare::Gt: core = comparison(ast::Compare::Op::Gt, x, std::move(lo), pos); break;
        case ast::ValueCompare::Ge: core = comparison(ast::Compare::Op::Ge, x, std::move(lo), pos); break;
        case ast::ValueCompare::Ne: {  // a value other than x: one above it or one below, in any order the plan has
          std::vector<logical::Expr> either;
          either.push_back(logical::compare(ast::Compare::Op::Lt, x, std::move(hi)));
          either.push_back(logical::compare(ast::Compare::Op::Gt, x, std::move(lo)));
          core = logical::predicate_of(K::Or, std::move(either));
          break;
        }
        case ast::ValueCompare::Eq: break;
      }
    }
    std::vector<logical::Expr> or_null;
    or_null.push_back(std::move(core));
    or_null.push_back(truth(flags));
    std::vector<logical::Expr> both;
    both.push_back(logical::predicate_of(K::Or, std::move(or_null)));
    both.push_back(truth(flags + 1));
    return logical::predicate_of(K::And, std::move(both));
  }

  // x op ALL (subquery) is NOT (x op' ANY), op' its negation: true over no
  // rows, false where a row makes x op it false.
  static auto negation(ast::ValueCompare op) -> ast::ValueCompare {
    switch (op) {
      case ast::ValueCompare::Eq: return ast::ValueCompare::Ne;
      case ast::ValueCompare::Ne: return ast::ValueCompare::Eq;
      case ast::ValueCompare::Lt: return ast::ValueCompare::Ge;
      case ast::ValueCompare::Le: return ast::ValueCompare::Gt;
      case ast::ValueCompare::Gt: return ast::ValueCompare::Le;
      case ast::ValueCompare::Ge: return ast::ValueCompare::Lt;
    }
    return op;
  }

  // A constant in a select list, of its own type: an unknown one is TEXT,
  // as PostgreSQL resolves it there. Named as PostgreSQL names it: a cast
  // by its type's name (int4, date), anything else ?column?.
  auto constant_output(const ast::Expr& e) -> logical::Output {
    auto c = fold(e);
    auto name = expression_name(e);
    return {fixed(std::move(c.value), c.type), name};
  }

  // A scalar subquery in a select list: its value, named as PostgreSQL
  // names it, by its own column's name.
  auto subquery_output(const ast::Expr& e) -> logical::Output {
    if (e.exists) {
      auto s = subquery(*e.subquery, logical::Subquery::Kind::Exists, e.pos);
      return {logical::param(s.param, SqlType{SqlKind::Boolean}), "exists"};
    }
    auto s = subquery(*e.subquery, logical::Subquery::Kind::Value, e.pos);
    // MIN or MAX of a CHAR(n): PostgreSQL's value is padded to n, which the
    // parameter does not carry. Compared with a column it is not needed.
    if (unsized_char(s.type)) not_supported("a scalar subquery of MIN or MAX of a CHAR(n) column other than compared with a column", e.pos);
    return {logical::param(s.param, s.type), s.name};
  }

  // How a statement uses a parameter: compared with a column (WHERE or a
  // select list), assigned to one (INSERT, SET), or an operand of another
  // operator (a select list, a SET value).
  enum class Use { Compared, Assigned, Operand };

  // ------------------------------------------------------ expressions over columns

  // A select-list expression over columns (docs/frontend_design.md,
  // *Expressions over columns*): a tree of columns, constants (each a hidden
  // parameter, folded first), scalar subqueries (the parameters they set),
  // $n, + - * /, comparisons, IS [NOT] NULL, and AND, OR and NOT. The
  // search plans it as a result column and codegen evaluates it per row.
  using Resolve = std::function<std::pair<const Table*, const Column*>(const ast::Expr&)>;

  // What a $n or an unknown literal takes its type from: the other operand
  // of its operator. A $n needs a plain column there, as in a WHERE.
  struct Peer {
    SqlType type;
    const Table* table{nullptr};
    const Column* column{nullptr};
    Use use{Use::Compared};
  };

  auto value(const ast::Expr& e, const Resolve& resolve, const std::optional<Peer>& peer = std::nullopt) -> logical::Expr {
    if (left_type(e)) return std::move(std::exchange(left_, std::nullopt)->value);
    return strict_null(bound_value(e, resolve, peer));
  }

  // The left operand of an operator of a chain, a || b || c, which is bound
  // before the operator is looked at (chain_value).
  struct Left {
    const ast::Expr* at;
    logical::Expr value;
  };

  // The type of e where it is that operand.
  [[nodiscard]] auto left_type(const ast::Expr& e) const -> std::optional<SqlType> {
    return left_ && left_->at == &e ? std::optional{left_->value.type} : std::nullopt;
  }

  // A chain of || and && from its innermost operator out. What each operator
  // is depends on its left operand's type, which its text would tell only by
  // walking the whole chain below it again. The constants the chain begins
  // with are folded as one.
  auto chain_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    std::vector<const ast::Expr*> outward;
    for (const auto* x = &e; x->kind == ast::Expr::Kind::Func && (x->func == "||" || x->func == "&&"); x = &x->args[0]) outward.push_back(x);
    std::ranges::reverse(outward);
    std::size_t first = 0;
    for (auto shape = shape_of(*outward[0]); shape.constant && first + 1 < outward.size();) {
      const auto& next = *outward[++first];
      shape = shape_of_pair(next, shape, shape_of(next.args[1]));
    }
    auto out = call_value(*outward[first], resolve);
    // What it was before, whatever ends the binding of this one.
    struct Restored {
      std::optional<Left>& left;
      std::optional<Left> was;
      ~Restored() { left = std::move(was); }
    } restored{left_, std::exchange(left_, std::nullopt)};
    for (const auto* x : std::span{outward}.subspan(first + 1)) {
      left_ = Left{&x->args[0], strict_null(std::move(out))};
      out = call_value(*x, resolve);
    }
    return out;
  }

  // A NULL constant's slot (null_consts_), never a subquery's, which is
  // NULL until it runs.
  [[nodiscard]] auto null_const(const logical::Expr& x) const -> bool {
    return x.kind == logical::Expr::Kind::Param && std::ranges::contains(null_consts_, x.param);
  }

  // A strict operator or function with a NULL constant operand is a NULL
  // of its type, its other operands never evaluated, as PostgreSQL 17's
  // eval_const_expressions folds it: `10/a > NULL` divides nothing. Its
  // operands are bound first, so their types are checked. A NULL
  // parameter is not folded (frontend_design.md, *Differences from PG
  // 17*).
  auto strict_null(logical::Expr x) -> logical::Expr {
    using K = logical::Expr::Kind;
    auto strict = [&] {
      switch (x.kind) {
        case K::Add:
        case K::Sub:
        case K::Mul:
        case K::Div:
        case K::Mod:
        case K::Neg:
        case K::Abs:
        case K::Compare:
        case K::Not:
        case K::Like:
        case K::Concat:
        case K::Substr:
        case K::TextFn:
        case K::Extract:
        case K::Search:
        case K::Cast: return true;
        // A NULL element is the path's; jsonb_set_lax and the build
        // functions read their NULL arguments.
        case K::Array:
        // False of an empty array, whatever its other operand.
        case K::ArrayAny: return false;
        case K::ArrayFn: return strict_array_function(x.array);
        case K::Jsonb:
          return x.jsonb != logical::Expr::Jsonb::PathArray && x.jsonb != logical::Expr::Jsonb::SetLax &&
                 x.jsonb != logical::Expr::Jsonb::BuildArray && x.jsonb != logical::Expr::Jsonb::BuildObject;
        case K::Column:
        case K::Param:
        case K::Const:
        case K::Aggregate:
        case K::And:
        case K::Or:
        case K::IsNull:
        case K::Truth:
        case K::InSet:
        case K::Case:
        case K::Coalesce:
        case K::GroupKey:
        case K::Random: return false;
      }
      return false;
    }();
    if (!strict || std::ranges::none_of(x.args, [&](const logical::Expr& a) { return null_const(a); })) return x;
    auto out = fixed(std::monostate{}, x.type);
    null_consts_.push_back(out.param);
    return out;
  }

  auto bound_value(const ast::Expr& e, const Resolve& resolve, const std::optional<Peer>& peer) -> logical::Expr {
    using K = ast::Expr::Kind;
    if (is_constant(e)) {
      auto c = fold(e);
      if (c.unknown && peer) c = resolved(c, peer->type);
      auto null = std::holds_alternative<std::monostate>(c.value);
      auto out = fixed(std::move(c.value), c.type);
      if (null) null_consts_.push_back(out.param);
      return out;
    }
    switch (e.kind) {
      case K::Column: {
        auto [t, c] = resolve(e);
        return logical::column_of(t->id, *c);
      }
      case K::Param:
        if (!peer) not_yet("a parameter beside other than a column", e.pos);
        // Typed by an expression beside it, as PostgreSQL types an unknown.
        if (peer->column == nullptr) return typed_param(e, peer->type, peer->use);
        use_param(e.param, phys_type(peer->column->sql), e.pos, *peer->column, peer->table->id, peer->use);
        return logical::param(e.param, peer->column->sql);
      case K::Subquery: return subquery_output(e).expr;
      case K::Clock: return clock(e).expr;
      case K::Add:
      case K::Sub:
      case K::Mul:
      case K::Div: return arithmetic_value(e, resolve);
      case K::Compare: return comparison_value(e, resolve);
      case K::IsNull: {
        auto is_null = logical::expr(logical::Expr::Kind::IsNull, SqlType{SqlKind::Boolean});
        is_null.args.push_back(value(*e.rhs, resolve));
        return e.negated ? logical::predicate_of(logical::Expr::Kind::Not, {std::move(is_null)}) : is_null;
      }
      case K::Not:
      case K::And:
      case K::Or: return boolean_value(e, resolve);
      case K::Aggregate:
        if (stored_in_.empty()) not_yet("an aggregate inside an expression", e.pos);
        for (const auto& a : e.args) (void)value(a, resolve);  // an error in one is raised first
        throw SqlError{"aggregate functions are not allowed in " + stored_in_ + "s", e.pos, kGroupingError};
      case K::Star: throw SqlError{"syntax error at or near \"*\"", e.pos};
      case K::Plus:
      case K::Neg: return sign_value(e, resolve);
      case K::Cast: {
        // $n::T types $n as T, as PostgreSQL types an untyped $n by its
        // cast; a cast of anything else is computed per row (cast_value).
        if (!param_cast(e)) return cast_value(e, resolve);
        if (e.cast_type == "numeric" && e.cast_typmods.empty()) refuse_numeric("a cast of a parameter to NUMERIC", e.pos);
        const auto type = cast_type(e);
        // A parameter that is of the type already has nothing rounded or cut.
        const auto fixed = e.rhs->param < fixed_params_ && params_[e.rhs->param].first->col->sql == type;
        if (modified_cast(e) && !fixed) not_yet("a cast of a parameter to DECIMAL, VARCHAR(n), CHAR(n) or VARCHAR(n)[]", e.pos);
        return typed_param(*e.rhs, type, Use::Operand);
      }
      case K::Case:
      case K::Coalesce:
      case K::NullIf: return conditional_value(e, resolve);
      case K::Func: return e.func == "||" || e.func == "&&" ? chain_value(e, resolve) : call_value(e, resolve);
      case K::Const:
      case K::Literal: break;  // constants, above
    }
    throw SqlError{"expression not supported", e.pos};
  }

  // $n of type `as`, the type its place gives it (a cast, a function's
  // argument, the operand beside it).
  auto typed_param(const ast::Expr& p, SqlType as, Use use) -> logical::Expr {
    const auto& col = typed_params_.emplace_back(Column{0, "$" + std::to_string(p.param + 1), as, phys_type(as), true, std::monostate{}});
    use_param(p.param, phys_type(as), p.pos, col, 0, use);
    return logical::param(p.param, as);
  }

  // The type CASE, COALESCE or NULLIF gives branches of these types, as
  // PostgreSQL's union rules resolve it (the constants' fold is common_type):
  // one class (42804), integers widen, a numeric is at the finest scale of
  // its branches (one scale for every row, where PostgreSQL's keeps each
  // value's own), a float the wider float. Floats mixed with other numbers
  // and different date and time types are refused.
  static auto union_type(const std::vector<SqlType>& known, const std::string& what, std::int32_t pos) -> SqlType {
    if (known.empty()) return SqlType{SqlKind::Text};
    auto type = known.front();
    if (type.kind == SqlKind::Varchar) type = SqlType{SqlKind::Text};
    if (type.kind == SqlKind::TextArray) type = unmodified_array(type);
    for (const auto& t : std::span{known}.subspan(1)) {
      if (type_class(type.kind) != type_class(t.kind)) {
        throw SqlError{what + " types " + pg_type_name(type) + " and " + pg_type_name(t) + " cannot be matched", pos, kDatatypeMismatch};
      }
      if (type_class(type.kind) == TypeClass::String) {
        name_union(known.front(), t, what, pos);
        // NAMEs alone stay a NAME, as PostgreSQL resolves them.
        if (type.kind != SqlKind::Name || t.kind != SqlKind::Name) type = SqlType{SqlKind::Text};
      } else if (type_class(type.kind) == TypeClass::Number) {
        // NUMERICs alone are carried as their text; with another number the
        // result is computed, a cast, which is not built yet.
        if (type.kind == SqlKind::Numeric && t.kind == SqlKind::Numeric) continue;
        if (type.kind == SqlKind::Numeric || t.kind == SqlKind::Numeric) refuse_numeric(what + " of a NUMERIC and another number", pos);
        if (!(is_number(type) || is_float(type)) || !(is_number(t) || is_float(t))) not_yet(what + " of a numeric of no scale", pos);
        if (is_float(type) != is_float(t)) not_yet(what + " of a floating-point value and another number", pos);
        if (is_float(t)) {
          if (t.kind == SqlKind::Double) type = t;
        } else if (type.kind == SqlKind::Decimal || t.kind == SqlKind::Decimal) {
          type = numeric_type(std::max(decimal_scale(type), decimal_scale(t)));
        } else {
          type = wider_integer(type, t);
        }
      } else if (type.kind != t.kind) {
        not_yet(what + " of " + pg_type_name(type) + " and " + pg_type_name(t), pos);
      }
    }
    return type;
  }

  // CASE, COALESCE and NULLIF over columns, parameters and subqueries
  // (docs/frontend_design.md, *Expressions over columns*). A simple CASE is a
  // searched one over `x = v`, NULLIF(a, b) is CASE WHEN a = b THEN NULL ELSE
  // a END. The branches are typed together (union_type) and then each is
  // bound to that type, an unknown literal read as it (22P02); a branch
  // is evaluated, in the plan, only when it is taken. A `$n` takes its type
  // from a column among the branches.
  // || and SUBSTRING (substr) of a column, a parameter-bound value or a
  // procedure's variable: text built at run time (bc_concat, bc_substr).
  // `||` takes text with text, or with an integer or DECIMAL through its
  // text, as PostgreSQL's anynonarray || text does; the other string
  // functions of non-constants are not built yet (#671).
  // +x and -x of a number other than a constant: + is x; - of x's type, an
  // integer's range checked when the plan runs. Of a parameter it is
  // ambiguous in PostgreSQL, and not taken.
  auto sign_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    auto plus = e.kind == ast::Expr::Kind::Plus;
    if (e.rhs->kind == ast::Expr::Kind::Param) not_yet(std::string{"unary "} + (plus ? "+" : "-") + " of a parameter", e.pos);
    auto v = value(*e.rhs, resolve);
    if (v.type.kind == SqlKind::Numeric) refuse_numeric(std::string{"unary "} + (plus ? "+" : "-") + " of a NUMERIC", e.pos);
    if (!is_number(v.type) && !is_float(v.type)) {
      throw SqlError{std::string{"operator does not exist: "} + (plus ? "+ " : "- ") + pg_type_name(v.type), e.pos,
                     kUndefinedFunction};
    }
    if (plus) return v;
    auto out = logical::expr(logical::Expr::Kind::Neg, v.type);
    out.args.push_back(std::move(v));
    return out;
  }

  // ARRAY[…] of values only run time gives: a text[], or a varchar[] where
  // every element with a type of its own is a VARCHAR(n); a $n or an unknown
  // literal is of the others' type.
  auto array_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    if (e.args.empty()) empty_array(e.pos);
    refuse_nested_array(e);
    auto out = logical::expr(logical::Expr::Kind::Array, SqlType{SqlKind::TextArray});
    ArrayTyping typing;
    for (const auto& a : e.args) {
      auto v = value(a, resolve, Peer{SqlType{SqlKind::Text}, nullptr, nullptr, Use::Operand});
      if (!array_element(v.type)) refuse_element(v.type, a.pos);
      typing.add(a, v.type, a.kind == ast::Expr::Kind::Param || (is_constant(a) && fold(a).unknown));
      out.args.push_back(std::move(v));
    }
    out.type = typing.type();
    return out;
  }

  // Whether PostgreSQL's function is strict; the others read a NULL.
  static auto strict_array_function(logical::Expr::Array f) -> bool {
    using A = logical::Expr::Array;
    switch (f) {
      case A::Contains:
      case A::Overlaps:
      case A::Element:
      case A::Length:
      case A::Cardinality: return true;
      case A::Concat:
      case A::Position:
      case A::Remove:
      case A::Replace:
      case A::Join:
      case A::Split: return false;
    }
    return false;
  }

  // What an array call's argument is read as. Array and Element are
  // PostgreSQL's anycompatiblearray and anycompatible, one element type for
  // the call; AnyArray its anyarray, whose type an untyped argument leaves open.
  enum class ArraySlot : std::uint8_t { Array, Element, AnyArray, Text, Integer };

  // An argument bound, but for an untyped one, which waits for the others.
  struct ArrayArg {
    const ast::Expr* ast{nullptr};
    std::optional<logical::Expr> v;
    [[nodiscard]] auto type_name() const -> std::string { return v ? pg_type_name(v->type) : "unknown"; }
  };

  auto array_args(const ast::Expr& e, const Resolve& resolve) -> std::vector<ArrayArg> {
    std::vector<ArrayArg> args;
    for (const auto& a : e.args) args.push_back({&a, !left_type(a) && untyped(a) ? std::nullopt : std::optional{value(a, resolve)}});
    return args;
  }

  static auto fits(SqlType t, ArraySlot slot) -> bool {
    switch (slot) {
      case ArraySlot::Array:
      case ArraySlot::AnyArray: return t.kind == SqlKind::TextArray;
      case ArraySlot::Element:
      case ArraySlot::Text: return holds_string(t) && t.kind != SqlKind::Jsonb;
      case ArraySlot::Integer: return t.kind == SqlKind::SmallInt || t.kind == SqlKind::Integer;
    }
    return false;
  }

  [[noreturn]] static void no_array_operator(const std::string& a, const std::string& op, const std::string& b, std::int32_t pos) {
    refuse_query_operator(a, op, b, pos);
    throw SqlError{"operator does not exist: " + a + " " + op + " " + b, pos, kUndefinedFunction}.with_notes(
        "", std::string{"No operator matches the given name and argument types. "} + kCasts);
  }

  // The arguments as their slots read them, each fitting its own, and the
  // array type the call gives: of the first typed one's elements, text where
  // none is. Beside a varchar PostgreSQL reads a CHAR(n) or a NAME as one,
  // which is not built.
  auto array_slots(std::vector<ArrayArg>& args, std::span<const ArraySlot> slots, const Resolve& resolve)
      -> std::pair<std::vector<logical::Expr>, SqlType> {
    std::optional<SqlType> element;
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (!args[i].v || (slots[i] != ArraySlot::Array && slots[i] != ArraySlot::Element)) continue;
      const auto t = args[i].v->type;
      const auto of = t.kind == SqlKind::TextArray ? SqlType{t.length == 0 ? SqlKind::Text : SqlKind::Varchar} : t;
      if (!element) element = of;
      if (!array_element(of) && element->kind != SqlKind::Text) {
        not_supported("an array of varchar with a " + pg_type_name(of) + " value, or of " + pg_type_name(of) + " values,", args[i].ast->pos);
      }
    }
    const SqlType array{SqlKind::TextArray, element && element->kind == SqlKind::Varchar ? kVarcharElements : 0};
    std::vector<logical::Expr> out;
    for (std::size_t i = 0; i < args.size(); ++i) {
      auto& a = args[i];
      if (!a.v) {
        auto as = slots[i] == ArraySlot::Array ? array : SqlType{slots[i] == ArraySlot::Integer ? SqlKind::Integer : SqlKind::Text};
        if (slots[i] == ArraySlot::AnyArray) {
          throw SqlError{"could not determine polymorphic type because input has type unknown", a.ast->pos, kDatatypeMismatch};
        }
        a.v = value(*a.ast, resolve, Peer{as, nullptr, nullptr, Use::Operand});
      } else if (a.v->type.kind == SqlKind::Name && a.v->kind != logical::Expr::Kind::Cast) {
        a.v->type = SqlType{SqlKind::Text};  // a relabel, as cast_of's
      } else if (a.v->type.kind == SqlKind::Char || a.v->type.kind == SqlKind::Name) {
        a.v = cast_node(std::move(*a.v), SqlType{SqlKind::Text});  // a CHAR(n) without its trailing spaces
      }
      out.push_back(std::move(*a.v));
    }
    return {std::move(out), array};
  }

  // The array of one element beside an array, `type` the result's.
  static auto array_side(logical::Expr x, SqlType type) -> logical::Expr {
    if (x.type.kind == SqlKind::TextArray) return x;
    auto out = logical::expr(logical::Expr::Kind::Array, type);
    out.args.push_back(std::move(x));
    return out;
  }

  static auto array_node(logical::Expr::Array f, SqlType type, std::vector<logical::Expr> args) -> logical::Expr {
    auto out = logical::expr(logical::Expr::Kind::ArrayFn, type);
    out.array = f;
    out.args = std::move(args);
    return out;
  }

  static auto array_concat(std::vector<logical::Expr> sides, SqlType type) -> logical::Expr {
    for (auto& s : sides) s = array_side(std::move(s), type);
    return array_node(logical::Expr::Array::Concat, type, std::move(sides));
  }

  // @>, <@ and && of two arrays, and || of an array with another or with an
  // element. An untyped operand is an array, as PostgreSQL resolves it.
  auto array_operator(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using A = logical::Expr::Array;
    auto args = array_args(e, resolve);
    auto none = [&] [[noreturn]] { no_array_operator(args[0].type_name(), e.func, args[1].type_name(), e.pos); };
    if (e.func == "||") {
      std::vector<ArraySlot> slots;
      for (const auto& a : args) {
        slots.push_back(!a.v || a.v->type.kind == SqlKind::TextArray ? ArraySlot::Array : ArraySlot::Element);
        if (a.v && !fits(a.v->type, slots.back())) none();
      }
      auto [sides, type] = array_slots(args, slots, resolve);
      return array_concat(std::move(sides), type);
    }
    if (!args[0].v && !args[1].v) {
      throw SqlError{"operator is not unique: unknown " + e.func + " unknown", e.pos, kAmbiguousFunction}.with_notes(
          "", std::string{"Could not choose a best candidate operator. "} + kCasts);
    }
    const auto type = unmodified_array((args[0].v ? args[0] : args[1]).v->type);
    for (auto& a : args) {
      if (a.v && (a.v->type.kind != SqlKind::TextArray || unmodified_array(a.v->type) != type)) none();
    }
    std::vector<logical::Expr> sides;
    for (auto& a : args) sides.push_back(a.v ? std::move(*a.v) : value(*a.ast, resolve, Peer{type, nullptr, nullptr, Use::Operand}));
    if (e.func == "<@") std::swap(sides[0], sides[1]);
    return array_node(e.func == "&&" ? A::Overlaps : A::Contains, SqlType{SqlKind::Boolean}, std::move(sides));
  }

  // a[i]: an element of a varchar(n)[] is a varchar(n). The subscript is
  // assigned to an integer, so a number of another type is cast to one.
  auto array_subscript(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    auto args = array_args(e, resolve);
    auto& a = args[0];
    if (a.v && a.v->type.kind == SqlKind::Jsonb) not_supported("a subscript of a jsonb", e.pos);
    if (!a.v || a.v->type.kind != SqlKind::TextArray) {
      throw SqlError{"cannot subscript type " + a.type_name() + " because it does not support subscripting", e.pos, kDatatypeMismatch};
    }
    auto& i = args[1];
    if (!i.v) {
      i.v = value(*i.ast, resolve, Peer{SqlType{SqlKind::Integer}, nullptr, nullptr, Use::Operand});
    } else if (type_class(i.v->type.kind) != TypeClass::Number) {
      throw SqlError{"array subscript must have type integer", i.ast->pos, kDatatypeMismatch};
    } else if (!fits(i.v->type, ArraySlot::Integer)) {
      ast::Expr cast{ast::Expr::Kind::Cast, {}, 0, nullptr, nullptr, i.ast->pos};
      cast.cast_type = "int4";
      cast.rhs = std::make_unique<ast::Expr>(ast::clone(*i.ast));
      i.v = value(cast, resolve);
    }
    const auto n = a.v->type.length;
    const auto type = n == 0 || n == kVarcharElements ? SqlType{SqlKind::Text} : SqlType{SqlKind::Varchar, n};
    std::vector<logical::Expr> bound;
    bound.push_back(std::move(*a.v));
    bound.push_back(std::move(*i.v));
    return array_node(logical::Expr::Array::Element, type, std::move(bound));
  }

  // The array functions, their arguments resolved as PostgreSQL 17 does.
  auto array_function(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using A = logical::Expr::Array;
    using S = ArraySlot;
    struct Signature {
      std::string_view name;
      A fn;
      std::vector<S> slots;
      std::size_t required;
    };
    static const std::array<Signature, 10> kSignatures{{{"array_append", A::Concat, {S::Array, S::Element}, 2},
                                                        {"array_prepend", A::Concat, {S::Element, S::Array}, 2},
                                                        {"array_cat", A::Concat, {S::Array, S::Array}, 2},
                                                        {"array_position", A::Position, {S::Array, S::Element}, 2},
                                                        {"array_remove", A::Remove, {S::Array, S::Element}, 2},
                                                        {"array_replace", A::Replace, {S::Array, S::Element, S::Element}, 3},
                                                        {"array_length", A::Length, {S::AnyArray, S::Integer}, 2},
                                                        {"cardinality", A::Cardinality, {S::AnyArray}, 1},
                                                        {"array_to_string", A::Join, {S::AnyArray, S::Text, S::Text}, 2},
                                                        {"string_to_array", A::Split, {S::Text, S::Text, S::Text}, 2}}};
    const auto& sig = *std::ranges::find(kSignatures, e.func, &Signature::name);
    if (sig.fn == A::Position && e.args.size() == 3) not_supported("array_position with a start", e.pos);
    auto args = array_args(e, resolve);
    auto matches = args.size() >= sig.required && args.size() <= sig.slots.size();
    for (std::size_t i = 0; matches && i < args.size(); ++i) matches = !args[i].v || fits(args[i].v->type, sig.slots[i]);
    if (!matches) {
      std::string types;
      for (const auto& a : args) types += (types.empty() ? "" : ", ") + a.type_name();
      throw SqlError{"function " + e.func + "(" + types + ") does not exist", e.pos, kUndefinedFunction}.with_notes(
          "", std::string{"No function matches the given name and argument types. "} + kCasts);
    }
    auto [bound, array] = array_slots(args, sig.slots, resolve);
    switch (sig.fn) {
      case A::Concat: return array_concat(std::move(bound), array);
      case A::Join:
      case A::Split:
        if (bound.size() == 2) bound.push_back(fixed(std::monostate{}, SqlType{SqlKind::Text}));
        return array_node(sig.fn, SqlType{sig.fn == A::Join ? SqlKind::Text : SqlKind::TextArray}, std::move(bound));
      case A::Remove:
      case A::Replace: return array_node(sig.fn, array, std::move(bound));
      case A::Position:
      case A::Length:
      case A::Cardinality: return array_node(sig.fn, SqlType{SqlKind::Integer}, std::move(bound));
      case A::Contains:
      case A::Overlaps:
      case A::Element: break;  // operators, no function's
    }
    throw std::logic_error{"an array function of no signature"};
  }

  // The shape of a value of this type, which only running gives.
  static auto shape_of_type(SqlKind k) -> Shape {
    return {.array = k == SqlKind::TextArray, .search = is_search(k) ? std::optional{k} : std::nullopt};
  }

  // The shape of a scalar subquery's one item as it is written, its columns
  // those of the tables it reads.
  auto subquery_shape(const ast::Select& q) const -> Shape {
    if (q.targets.size() != 1) return {};
    auto out = shape_of(q.targets[0], [&](const ast::Expr& x) -> Shape {
      if (x.kind == ast::Expr::Kind::Subquery) return subquery_shape(*x.subquery);
      if (x.kind != ast::Expr::Kind::Column) return {};
      for (const auto& item : q.from) {
        if (item.unnest || item.call || (!x.table.empty() && x.table != item.name())) continue;
        const auto* t = cat_.table(lookup_name(item.table, cat_));
        if (t == nullptr) continue;
        const auto c = std::ranges::find_if(t->columns, [&](const Column& column) { return !column.hidden && column.name == x.column; });
        if (c != t->columns.end()) return shape_of_type(c->sql.kind);
      }
      return {};
    });
    out.constant = false;
    return out;
  }

  // The shapes of a call's arguments, where they tell whose call it is.
  auto argument_shapes(const ast::Expr& e, const Resolve& resolve) const -> std::vector<Shape> {
    static constexpr std::array<std::string_view, 5> kShared{"||", "&&", "length", "@>", "<@"};
    std::vector<Shape> out;
    if (!std::ranges::contains(kShared, e.func)) return out;
    for (const auto& a : e.args) {
      const auto left = left_type(a);
      out.push_back(left ? shape_of_type(left->kind) : shape_of(a, [&](const ast::Expr& x) -> Shape {
        if (x.kind == ast::Expr::Kind::Subquery) return subquery_shape(*x.subquery);
        if (x.kind == ast::Expr::Kind::Column) return shape_of_type(resolve(x).second->sql.kind);
        const auto typed = x.param < params_.size() && params_[x.param].first;
        return typed ? shape_of_type(params_[x.param].first->col->sql.kind) : Shape{};
      }));
    }
    return out;
  }

  // An array call, where e is one; an operator beside a jsonb is jsonb's.
  auto array_call(const ast::Expr& e, const std::vector<Shape>& shapes, const Resolve& resolve) -> std::optional<logical::Expr> {
    if (!is_array_call(e, shapes)) return std::nullopt;
    if (e.func == "subscript") return array_subscript(e, resolve);
    if (std::ranges::contains(ast::kArrayFunctions, e.func)) return array_function(e, resolve);
    // && is no jsonb operator: beside one it is array_operator's 42883.
    if (e.func != "&&" && std::ranges::any_of(e.args, [&](const ast::Expr& a) { return jsonb_operand(a, resolve); })) return std::nullopt;
    return array_operator(e, resolve);
  }

  // x op ANY (array), and x op ALL (array) as NOT (x op' ANY), op' its
  // negation, evaluated on each row by reading the array's elements
  // (docs/arrays_design.md, *How each form is planned*). An untyped array is
  // of x's type, an untyped x of the elements'.
  auto array_any(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    auto all = e.func == "all";
    auto untyped_x = untyped(e.args[0]);
    auto x = value(e.args[0], resolve, Peer{SqlType{SqlKind::Text}, nullptr, nullptr, Use::Operand});
    if (untyped(e.args[1]) && !array_element(x.type)) refuse_element(x.type, e.args[1].pos);
    auto a = value(e.args[1], resolve, Peer{SqlType{SqlKind::TextArray}, nullptr, nullptr, Use::Operand});
    if (a.type.kind != SqlKind::TextArray) {
      throw SqlError{"op ANY/ALL (array) requires array on right side", e.pos, kWrongObjectType};
    }
    auto varchar = a.type.length != 0;
    if (!untyped_x && (!holds_string(x.type) || x.type.kind == SqlKind::Jsonb)) {
      no_array_operator(pg_type_name(x.type), std::string{value_op_text(e.cmp)},
                        pg_type_name(SqlType{varchar ? SqlKind::Varchar : SqlKind::Text}), e.pos);
    }
    // Beside a varchar, PostgreSQL compares a CHAR(n) as bpchar, ignoring
    // the elements' trailing spaces.
    if (x.type.kind == SqlKind::Char && varchar) not_supported("CHAR(n) compared with the elements of a varchar[]", e.pos);
    if (null_const(a)) return null_boolean();
    auto out = logical::expr(logical::Expr::Kind::ArrayAny, SqlType{SqlKind::Boolean});
    out.constant = static_cast<std::int64_t>(all ? negation(e.cmp) : e.cmp);
    out.args.push_back(std::move(x));
    out.args.push_back(std::move(a));
    return all ? logical::predicate_of(logical::Expr::Kind::Not, {std::move(out)}) : out;
  }

  static auto untyped(const ast::Expr& x) -> bool {
    return x.kind == ast::Expr::Kind::Param || (is_constant(x) && fold(x).unknown);
  }

  auto null_boolean() -> logical::Expr {
    auto out = fixed(std::monostate{}, SqlType{SqlKind::Boolean});
    null_consts_.push_back(out.param);
    return out;
  }

  // Whether e, x op ANY (array) or ALL, is a predicate a subquery's set or
  // bounds answer: x a text column, and the array a $n, a string literal or
  // an array written of them or made of them by a function, the same for
  // every row, so its elements are read once, before the plan's rows, and
  // each row costs one lookup. Not in an index's predicate, which is
  // evaluated for a row, with no plan's start.
  auto array_as_rows(const ast::Expr& e, const Resolve& resolve) const -> bool {
    if (!arrays_as_rows_ || depth_ > 0 || e.args[0].kind != ast::Expr::Kind::Column || !array_element(resolve(e.args[0]).second->sql)) return false;
    std::function<bool(const ast::Expr&)> fixed_value = [&](const ast::Expr& a) {
      if (a.kind == ast::Expr::Kind::Param || is_constant(a)) return true;
      if (a.kind == ast::Expr::Kind::Cast) return fixed_value(*a.rhs);
      return a.kind == ast::Expr::Kind::Func &&
             (a.func == "array" || a.func == "||" || std::ranges::contains(ast::kArrayFunctions, a.func)) &&
             std::ranges::all_of(a.args, fixed_value);
    };
    const auto& a = e.args[1];
    if (!fixed_value(a)) return false;
    if (untyped(a)) return !is_constant(a) || !std::holds_alternative<std::monostate>(fold(a).value);
    return shape_of(a).array;
  }

  // The array of array_as_rows as the rows of a subquery, SELECT array.
  static auto array_rows(const ast::Expr& array) -> ast::Select {
    ast::Select q;
    auto written = ast::clone(array);
    if (untyped(array)) {
      ast::Expr cast{ast::Expr::Kind::Cast, {}, 0, nullptr, nullptr, array.pos};
      cast.cast_type = "text[]";
      cast.rhs = std::make_unique<ast::Expr>(std::move(written));
      written = std::move(cast);
    }
    q.targets.push_back(std::move(written));
    return q;
  }

  auto call_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    const auto shapes = argument_shapes(e, resolve);
    if (auto search = search_call(e, shapes, resolve)) return std::move(*search);
    if (auto array = array_call(e, shapes, resolve)) return std::move(*array);
    if (is_jsonb_accessor(e.func)) return jsonb_accessor(e, resolve);
    if (e.func == "jsonb_typeof" || e.func == "jsonb_array_length") return jsonb_function(e, resolve);
    if (is_jsonb_operator4(e.func) || is_jsonb_function4(e.func)) {
      std::vector<JsonbArg> args;
      for (const auto& a : e.args) args.push_back(jsonb_arg(a, resolve));
      return jsonb_call(e.func, is_jsonb_operator4(e.func), std::move(args), e.pos);
    }
    if (e.func == "array") return array_value(e, resolve);
    if (is_array_any(e)) return array_any(e, resolve);
    if (e.func == "unnest") not_supported("unnest other than in FROM, or as an item of a SELECT without FROM,", e.pos);
    auto texty = [](SqlType t) { return holds_string(t); };
    auto exact = [](SqlType t) {
      return t.kind == SqlKind::SmallInt || t.kind == SqlKind::Integer || t.kind == SqlKind::BigInt || t.kind == SqlKind::Decimal;
    };
    // A $n is of the type its place takes, as PostgreSQL infers it there:
    // text beside ||, integer for SUBSTRING's start and count.
    auto arg = [&](const ast::Expr& a, SqlType as) {
      if (a.kind != ast::Expr::Kind::Param) return value(a, resolve);
      return typed_param(a, as, Use::Operand);
    };
    if (e.func == "%") {
      auto [a, b] = operands(e.args[0], e.args[1], resolve, Use::Operand);
      numeric_computed(a.type, b.type, e.pos);
      if (!is_number(a.type) || !is_number(b.type)) {
        throw SqlError{"operator does not exist: " + pg_type_name(a.type) + " % " + pg_type_name(b.type), e.pos, kUndefinedFunction};
      }
      auto type = is_integer(a.type) && is_integer(b.type) ? wider_integer(a.type, b.type)
                                                            : numeric_type(std::max(decimal_scale(a.type), decimal_scale(b.type)));
      rescalable(a, b, decimal_scale(type), e.pos);
      return logical::binary(logical::Expr::Kind::Mod, std::move(a), std::move(b), type);
    }
    if (e.func == "abs") {
      if (e.args.size() != 1) throw SqlError{"function abs takes one argument", e.pos, kUndefinedFunction};
      if (e.args[0].kind == ast::Expr::Kind::Param) not_yet("abs of a parameter", e.pos);
      auto v = value(e.args[0], resolve);
      if (v.type.kind == SqlKind::Numeric) refuse_numeric("abs of a NUMERIC", e.pos);
      if (!is_number(v.type) && !is_float(v.type)) {
        throw SqlError{"function abs(" + pg_type_name(v.type) + ") does not exist", e.pos, kUndefinedFunction};
      }
      auto out = logical::expr(logical::Expr::Kind::Abs, v.type);
      out.args.push_back(std::move(v));
      return out;
    }
    if (e.func == "extract") {
      if (e.args.size() != 2) not_yet("pg_catalog.extract of other than two arguments", e.pos);
      if (!is_constant(e.args[0])) not_yet("EXTRACT of a unit other than a name or a string", e.pos);
      auto unit = fold(e.args[0]);
      auto name = extract_unit_text(unit, e.pos);
      if (e.args[1].kind == ast::Expr::Kind::Param) extract_source(unit, std::nullopt, e.pos);
      auto x = value(e.args[1], resolve);
      extract_source(unit, x.type, e.pos);
      auto [field, type] = extract_field_type(name, x.type, e.pos);
      auto out = logical::expr(logical::Expr::Kind::Extract, type);
      out.constant = static_cast<std::int64_t>(field);
      out.args.push_back(std::move(x));
      return out;
    }
    if (e.func == "||") {
      if (jsonb_operand(e.args[0], resolve) || jsonb_operand(e.args[1], resolve)) return jsonb_concat_value(e, resolve);
      auto a = arg(e.args[0], SqlType{SqlKind::Text});
      auto b = arg(e.args[1], SqlType{SqlKind::Text});
      for (const auto* x : {&a, &b}) {
        if (x->type.kind == SqlKind::Numeric) refuse_numeric("|| of a NUMERIC", e.pos);
        if (x->type.kind == SqlKind::TextArray) not_supported("|| of an array", e.pos);
        if (!texty(x->type) && !exact(x->type)) not_yet("|| of a " + pg_type_name(x->type) + " value", e.pos);
      }
      if (!texty(a.type) && !texty(b.type)) {
        throw SqlError{"operator does not exist: " + pg_type_name(a.type) + " || " + pg_type_name(b.type), e.pos,
                       kUndefinedFunction};
      }
      return logical::binary(logical::Expr::Kind::Concat, std::move(a), std::move(b), SqlType{SqlKind::Text});
    }
    if (e.func == "substring" || e.func == "substr") {
      if (e.args.size() < 2 || e.args.size() > 3) throw SqlError{"function " + e.func + " takes 2 or 3 arguments", e.pos, kUndefinedFunction};
      auto out = logical::expr(logical::Expr::Kind::Substr, SqlType{SqlKind::Text});
      out.args.push_back(arg(e.args[0], SqlType{SqlKind::Text}));
      if (!texty(out.args[0].type)) not_yet(e.func + " of a " + pg_type_name(out.args[0].type) + " value", e.pos);
      for (std::size_t i = 1; i < e.args.size(); ++i) {
        auto n = arg(e.args[i], SqlType{SqlKind::Integer});
        if (n.type.kind != SqlKind::SmallInt && n.type.kind != SqlKind::Integer) {
          if (texty(n.type)) not_yet("SUBSTRING(s FROM 'pattern'), the regular-expression form", e.pos);
          throw SqlError{"function " + e.func + "(text, " + pg_type_name(n.type) + ") does not exist", e.pos, kUndefinedFunction};
        }
        out.args.push_back(std::move(n));
      }
      return out;
    }
    // The string functions of a value only run time gives: each argument
    // text, as a $n is taken to be.
    using Text = logical::Expr::Text;
    static const std::array<std::pair<std::string_view, Text>, 11> kTextFunctions{{{"upper", Text::Upper},
                                                                                 {"lower", Text::Lower},
                                                                                 {"char_length", Text::CharLength},
                                                                                 {"character_length", Text::CharLength},
                                                                                 {"length", Text::CharLength},
                                                                                 {"octet_length", Text::OctetLength},
                                                                                 {"btrim", Text::Btrim},
                                                                                 {"ltrim", Text::Ltrim},
                                                                                 {"rtrim", Text::Rtrim},
                                                                                 {"position", Text::Position},
                                                                                 {"translate", Text::Translate}}};
    if (auto f = std::ranges::find(kTextFunctions, e.func, &std::pair<std::string_view, Text>::first); f != kTextFunctions.end()) {
      auto two = f->second == Text::Position;
      auto three = f->second == Text::Translate;
      auto trim = f->second == Text::Btrim || f->second == Text::Ltrim || f->second == Text::Rtrim;
      auto lo = three ? 3U : two ? 2U : 1U;
      auto hi = three ? 3U : two || trim ? 2U : 1U;
      std::vector<logical::Expr> args;
      for (const auto& a : e.args) args.push_back(arg(a, SqlType{SqlKind::Text}));
      auto bytes = (e.func == "length" || f->second == Text::OctetLength) && args.size() == 1 && args[0].type.kind == SqlKind::Bytea;
      if (args.size() < lo || args.size() > hi || (!bytes && !std::ranges::all_of(args, [&](const logical::Expr& a) { return texty(a.type); }))) {
        std::string types;
        for (const auto& a : args) types += (types.empty() ? "" : ", ") + pg_type_name(a.type);
        // POSITION is grammar for pg_catalog.position, which PostgreSQL names so.
        throw SqlError{"function " + std::string{two ? "pg_catalog." : ""} + e.func + "(" + types + ") does not exist", e.pos,
                       kUndefinedFunction};
      }
      if (f->second == Text::OctetLength && args[0].type.kind == SqlKind::Char) return padded_octets(std::move(args[0]), e.pos);
      auto counts = f->second == Text::CharLength || f->second == Text::OctetLength || two;
      auto out = logical::expr(logical::Expr::Kind::TextFn, SqlType{counts ? SqlKind::Integer : SqlKind::Text});
      out.text = bytes ? Text::OctetLength : f->second;
      out.args = std::move(args);
      return out;
    }
    if (e.func == "random") {
      std::vector<logical::Expr> args;
      std::string types;
      for (const auto& a : e.args) {
        args.push_back(arg(a, SqlType{SqlKind::Integer}));
        types += (types.empty() ? "" : ", ") + pg_type_name(args.back().type);
      }
      // PostgreSQL 17's random(min, max) of integers, both bounds included.
      if (args.size() == 2 && std::ranges::all_of(args, [](const logical::Expr& a) { return is_integer(a.type); })) {
        auto big = std::ranges::any_of(args, [](const logical::Expr& a) { return a.type.kind == SqlKind::BigInt; });
        return logical::binary(logical::Expr::Kind::Random, std::move(args[0]), std::move(args[1]),
                               SqlType{big ? SqlKind::BigInt : SqlKind::Integer});
      }
      if (!args.empty() && (args.size() != 2 || !std::ranges::all_of(args, [](const logical::Expr& a) { return is_number(a.type); }))) {
        throw SqlError{"function random(" + types + ") does not exist", e.pos, kUndefinedFunction};
      }
      if (stored_in_.empty()) not_yet("random() other than random(min, max) of integers", e.pos);
      // Refused once the expression is bound (calls_mutable).
      auto out = logical::expr(logical::Expr::Kind::Random, SqlType{args.empty() ? SqlKind::Double : SqlKind::Numeric});
      out.args = std::move(args);
      return out;
    }
    not_yet(e.func + " of other than constants", e.pos);
  }

  // octet_length of a CHAR(n), which PostgreSQL measures with its padding, a
  // byte for each character the value lacks: a column's, whose values have n.
  // What else is of the type may hold fewer (COALESCE(c, 'x')).
  static auto padded_octets(logical::Expr v, std::int32_t pos) -> logical::Expr {
    using K = logical::Expr::Kind;
    if (v.kind != K::Column) not_supported("octet_length of a CHAR(n) value that is no column's", pos);
    const auto integer = SqlType{SqlKind::Integer};
    const auto n = std::int64_t{v.type.length};
    auto measured = [&](logical::Expr::Text fn) {
      auto out = logical::expr(K::TextFn, integer);
      out.text = fn;
      out.args.push_back(v);
      return out;
    };
    auto lacking = logical::binary(K::Sub, logical::constant(n, integer), measured(logical::Expr::Text::CharLength), integer);
    return logical::binary(K::Add, measured(logical::Expr::Text::OctetLength), std::move(lacking), integer);
  }

  auto conditional_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using K = ast::Expr::Kind;
    auto what = std::string{e.kind == K::Case ? "CASE" : e.kind == K::Coalesce ? "COALESCE" : "NULLIF"};
    auto equals = [](const ast::Expr& a, const ast::Expr& b, std::int32_t pos) {
      ast::Expr c{K::Compare, {}, 0, nullptr, nullptr, pos};
      c.cmp = ast::ValueCompare::Eq;
      c.lhs = std::make_unique<ast::Expr>(ast::clone(a));
      c.rhs = std::make_unique<ast::Expr>(ast::clone(b));
      return c;
    };
    std::deque<ast::Expr> made;  // the conditions and the NULL this builds: stable addresses
    std::vector<const ast::Expr*> conds, results;
    if (e.kind == K::Case) {
      for (std::size_t i = 0; i + 1 < e.args.size(); i += 2) {
        conds.push_back(e.lhs ? &made.emplace_back(equals(*e.lhs, e.args[i], e.args[i].pos)) : &e.args[i]);
        results.push_back(&e.args[i + 1]);
      }
      if (e.rhs) results.push_back(e.rhs.get());
    } else if (e.kind == K::Coalesce) {
      for (const auto& a : e.args) results.push_back(&a);
    } else {
      conds.push_back(&made.emplace_back(equals(*e.lhs, *e.rhs, e.pos)));
      auto& null = made.emplace_back(K::Literal, std::string{}, 0, nullptr, nullptr, e.pos);
      results = {&null, e.lhs.get()};
    }

    std::vector<logical::Expr> args;
    // Each condition is a BOOLEAN (42804); NULL is not true.
    std::vector<logical::Expr> bound_conds;
    for (const auto* c : conds) {
      auto v = value(*c, resolve, Peer{SqlType{SqlKind::Boolean}, nullptr, nullptr, Use::Compared});
      if (v.type.kind != SqlKind::Boolean) {
        throw SqlError{"argument of CASE/WHEN must be type boolean, not type " + pg_type_name(v.type), c->pos, kDatatypeMismatch};
      }
      bound_conds.push_back(std::move(v));
    }

    // The results: constants folded (an error they raise is PostgreSQL's too,
    // which folds them as it plans), parameters waiting for a type, the rest bound.
    struct Part {
      std::optional<Constant> constant;
      std::optional<logical::Expr> bound;
    };
    std::vector<Part> parts(results.size());
    std::optional<Peer> peer;
    std::vector<SqlType> known;
    for (std::size_t i = 0; i < results.size(); ++i) {
      const auto& r = *results[i];
      if (is_constant(r)) {
        parts[i].constant = fold(r);
        if (!parts[i].constant->unknown) known.push_back(parts[i].constant->type);
      } else if (r.kind != K::Param) {
        parts[i].bound = value(r, resolve);
        known.push_back(parts[i].bound->type);
        if (r.kind == K::Column && !peer) {
          auto [t, c] = resolve(r);
          peer = Peer{c->sql, t, c, Use::Operand};
        }
      }
    }
    // PostgreSQL types a CASE by its ELSE first.
    if (e.kind == K::Case && e.rhs && (parts.back().bound || (parts.back().constant && !parts.back().constant->unknown))) {
      std::ranges::rotate(known, known.end() - 1);
    }
    if (std::ranges::any_of(results, [](const ast::Expr* r) { return r->kind == K::Param; })) {
      if (!peer) not_yet("a parameter in " + what + " with no column among its results to give it a type", e.pos);
      known.push_back(peer->type);
    }
    // NULLIF's unknown literal beside a value whose text is not the literal's
    // own (an array, a jsonb, a text search value) is of its type, as the
    // comparison read it.
    if (e.kind == K::NullIf && parts.back().constant && parts.back().constant->unknown) {
      const auto& compared = bound_conds.front().args;
      auto read = [](const logical::Expr& a) {
        return a.type.kind == SqlKind::TextArray || a.type.kind == SqlKind::Jsonb || is_search(a.type.kind);
      };
      if (const auto of = std::ranges::find_if(compared, read); of != compared.end()) {
        known.push_back(of->type.kind == SqlKind::TextArray ? unmodified_array(of->type) : of->type);
      }
    }
    auto type = union_type(known, what, e.pos);
    // A NULLIF is its first argument, whose length an array keeps.
    if (e.kind == K::NullIf && type.kind == SqlKind::TextArray) type = known.front();
    // A VARCHAR(n) or CHAR(n) of every branch of a CASE or COALESCE keeps
    // its length, as PostgreSQL's exprTypmod does, when none is a literal or
    // a $n and a CASE has an ELSE (its default NULL has no length).
    // (union_type keeps a lone CHAR(n), NULLIF's first argument's included.)
    auto lengthed = [](SqlType t) { return t.kind == SqlKind::Varchar || t.kind == SqlKind::Char || t.kind == SqlKind::TextArray; };
    if (e.kind != K::NullIf && (e.kind != K::Case || e.rhs) && !known.empty() && lengthed(known.front()) &&
        std::ranges::none_of(results, [](const ast::Expr* r) { return r->kind == K::Param; }) &&
        std::ranges::none_of(parts, [](const Part& p) { return p.constant && p.constant->unknown; }) &&
        std::ranges::all_of(known, [&](SqlType t) { return t == known.front(); })) {
      type = known.front();
    }
    if (type.kind == SqlKind::Decimal) {  // an unknown literal may be written at a finer scale
      auto scale = decimal_scale(type);
      for (const auto& p : parts) {
        if (p.constant && p.constant->unknown) scale = std::max(scale, decimal_scale(resolved(*p.constant, type).type));
      }
      if (scale > kMaxDecimalPrecision) not_yet("a numeric of more than 18 digits", e.pos);
      type = numeric_type(scale);
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
      auto& p = parts[i];
      if (!p.bound && !p.constant) {
        p.bound = value(*results[i], resolve, peer);
      } else if (p.constant) {
        auto c = p.constant->unknown ? resolved(*p.constant, type) : *p.constant;
        p.bound = fixed(std::move(c.value), c.type);
      }
      if (type.kind == SqlKind::Decimal) rescalable(*p.bound, *p.bound, decimal_scale(type), results[i]->pos);
    }

    if (e.kind == K::Coalesce) {
      if (parts.size() == 1) return std::move(*parts[0].bound);
      for (auto& p : parts) args.push_back(std::move(*p.bound));
      auto out = logical::expr(logical::Expr::Kind::Coalesce, type);
      out.args = std::move(args);
      return out;
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
      if (i < bound_conds.size()) args.push_back(std::move(bound_conds[i]));
      args.push_back(std::move(*parts[i].bound));
    }
    auto out = logical::expr(logical::Expr::Kind::Case, type);
    out.args = std::move(args);
    return out;
  }

  // The two operands of an operator. One a $n or an unknown literal takes
  // its type from the other, which is bound first; `settled_type`, when
  // given, sees that type (and whether the untyped operand is the left one)
  // before the untyped operand is read as it, to refuse an operator the
  // reading would be wrong for.
  auto operands(const ast::Expr& lhs, const ast::Expr& rhs, const Resolve& resolve, Use use,
                const std::function<void(SqlType, bool)>& settled_type = {}) -> std::pair<logical::Expr, logical::Expr> {
    auto untyped = [&](const ast::Expr& x) { return x.kind == ast::Expr::Kind::Param || (is_constant(x) && fold(x).unknown); };
    // A typed constant beside a $n or an unknown literal gives it its type.
    auto settled = [&](const ast::Expr& x, const ast::Expr& other) {
      return x.kind != ast::Expr::Kind::Param && (!is_constant(x) || (!untyped(x) && untyped(other)));
    };
    auto peer_of = [&](const logical::Expr& bound, const ast::Expr& written) {
      Peer p{bound.type, nullptr, nullptr, use};
      if (written.kind == ast::Expr::Kind::Column) std::tie(p.table, p.column) = resolve(written);
      return p;
    };
    // Two untyped operands of a comparison are text, as PostgreSQL resolves
    // unknown = unknown.
    if (use == Use::Compared && untyped(lhs) && untyped(rhs)) {
      Peer text{SqlType{SqlKind::Text}, nullptr, nullptr, use};
      auto l = value(lhs, resolve, text);
      return {std::move(l), value(rhs, resolve, text)};
    }
    if (!settled(lhs, rhs) && !settled(rhs, lhs)) not_yet("a parameter or a constant with no column beside it to give it a type", lhs.pos);
    if (settled(lhs, rhs) && settled(rhs, lhs)) {
      auto l = value(lhs, resolve);
      return {std::move(l), value(rhs, resolve)};
    }
    if (settled(lhs, rhs)) {
      auto l = value(lhs, resolve);
      if (settled_type) settled_type(l.type, false);
      auto r = value(rhs, resolve, peer_of(l, lhs));
      return {std::move(l), std::move(r)};
    }
    auto r = value(rhs, resolve);
    if (settled_type) settled_type(r.type, true);
    auto l = value(lhs, resolve, peer_of(r, rhs));
    return {std::move(l), std::move(r)};
  }

  // The digits an operand can hold, for the rescaling an operator does to
  // meet the finer scale of its other operand: it must stay within the 18
  // digits a DECIMAL holds. A constant's are those of its value.
  auto digits_of(const logical::Expr& x) const -> int {
    if (x.kind == logical::Expr::Kind::Param && is_fixed(x.param)) {
      const auto* v = std::get_if<std::int64_t>(&fixed_value(x.param));
      auto digits = 0;
      for (auto m = v == nullptr ? std::int64_t{0} : *v; m != 0; m /= 10) ++digits;
      return digits;
    }
    switch (x.type.kind) {
      case SqlKind::SmallInt: return 5;
      case SqlKind::Integer: return 10;
      case SqlKind::BigInt: return 19;
      case SqlKind::Decimal: return x.type.precision == 0 ? int{kMaxDecimalPrecision} : static_cast<int>(x.type.precision);
      case SqlKind::Real:
      case SqlKind::Double:
      case SqlKind::Boolean:
      case SqlKind::Text:
      case SqlKind::Varchar:
      case SqlKind::Char:
      case SqlKind::Name:
      case SqlKind::Bytea:
      case SqlKind::Timestamp:
      case SqlKind::TimestampTz:
      case SqlKind::Date:
      case SqlKind::Time:
      case SqlKind::TimeTz:
      case SqlKind::Numeric:
      case SqlKind::Jsonb:
      case SqlKind::Enum:
      case SqlKind::TextArray:
      case SqlKind::TsVector:
      case SqlKind::TsQuery: break;
    }
    return 0;
  }

  // Both operands brought to scale `scale` by multiplying by a power of
  // ten, which must not leave the 18 digits.
  void rescalable(const logical::Expr& x, const logical::Expr& y, std::uint8_t scale, std::int32_t pos) const {
    for (const auto* t : {&x, &y}) {
      auto up = scale - decimal_scale(t->type);
      if (up <= 0 || digits_of(*t) + up <= static_cast<int>(kMaxDecimalPrecision)) continue;
      // In SET, a constant past DECIMAL's 18 digits at the sum's scale
      // overflows whatever the column holds (CONTRACT.md's exclusion).
      if (in_set_ && t->kind == logical::Expr::Kind::Param && is_fixed(t->param)) {
        throw SqlError{"numeric field overflow", pos, kNumericValueOutOfRange};
      }
      not_yet("a numeric of more than 18 digits", pos);
    }
  }

  // Whether x is a jsonb value: a column of jsonb, a cast to jsonb, -> or #>
  // (whose own binding refuses a left operand that is no jsonb), or a
  // conditional with such a branch.
  auto jsonb_operand(const ast::Expr& x, const Resolve& resolve) -> bool {
    using K = ast::Expr::Kind;
    if (const auto left = left_type(x)) return left->kind == SqlKind::Jsonb;
    switch (x.kind) {
      case K::Column:
        try {
          return resolve(x).second->sql.kind == SqlKind::Jsonb;
        } catch (const SqlError&) {
          return false;  // raised as the operand is bound, after the errors of what is left of it
        }
      case K::Cast: return x.cast_type == "jsonb" && x.cast_schema.empty();
      case K::Sub:
      case K::NullIf: return jsonb_operand(*x.lhs, resolve);
      case K::Coalesce: return std::ranges::any_of(x.args, [&](const ast::Expr& a) { return jsonb_operand(a, resolve); });
      case K::Case:
        for (std::size_t i = 1; i < x.args.size(); i += 2) {
          if (jsonb_operand(x.args[i], resolve)) return true;
        }
        return x.rhs != nullptr && jsonb_operand(*x.rhs, resolve);
      case K::Func:
        if (x.func == "||") return std::ranges::any_of(x.args, [&](const ast::Expr& a) { return jsonb_operand(a, resolve); });
        return x.func == "->" || x.func == "#>" || x.func == "#-" ||
               (is_jsonb_function4(x.func) && x.func != "jsonb_pretty" && x.func != "jsonb_extract_path_text");
      case K::Const:
      case K::Literal:
      case K::Plus:
      case K::Neg:
      case K::Add:
      case K::Mul:
      case K::Div:
      case K::Compare:
      case K::IsNull:
      case K::Not:
      case K::And:
      case K::Or:
      case K::Param:
      case K::Aggregate:
      case K::Star:
      case K::Clock:
      case K::Subquery:
      case K::Default: return false;
    }
    return false;
  }

  // An argument of a stage-4 jsonb call, bound once: a $n (typed by what
  // the call reads it as), a constant, ARRAY[…] as a path, or a value.
  struct JsonbArg {
    JArg desc;
    const ast::Expr* ast{nullptr};
    std::optional<Constant> c;
    std::optional<logical::Expr> v;  // a value, or ARRAY[…]'s path
  };

  // An array's value as a jsonb path: its text read as one per row.
  auto path_in(logical::Expr array) -> logical::Expr {
    auto in = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
    in.jsonb = logical::Expr::Jsonb::PathIn;
    in.args.push_back(array.type.kind == SqlKind::TextArray ? cast_node(std::move(array), SqlType{SqlKind::Text}) : std::move(array));
    return in;
  }

  // An array constant as one.
  auto path_constant(const Constant& c) -> logical::Expr {
    if (is_null(c)) return constant_value(bound::null_constant(SqlKind::Text, c.pos));
    return fixed(path_literal(array_literal(c)), SqlType{SqlKind::Text});
  }

  auto jsonb_arg(const ast::Expr& a, const Resolve& resolve) -> JsonbArg {
    JsonbArg r;
    r.ast = &a;
    if (is_text_array_cast(a)) {
      r.desc.array = true;
      r.desc.array_text = true;
      r.desc.name = "text[]";
      if (a.rhs->kind == ast::Expr::Kind::Param) {
        roles_.try_emplace(a.rhs->param, ParamInfo::Role::Path);
        auto in = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
        in.jsonb = logical::Expr::Jsonb::PathIn;
        in.args.push_back(typed_param(*a.rhs, SqlType{SqlKind::Text}, Use::Operand));
        r.v = std::move(in);
        return r;
      }
      auto v = is_constant(a) ? std::nullopt : std::optional{value(a, resolve)};
      r.v = v ? path_in(std::move(*v)) : path_constant(fold(a));
      return r;
    }
    if (a.kind == ast::Expr::Kind::Func && a.func == "array") {
      if (a.args.empty()) empty_array(a.pos);
      r.desc.array = true;
      std::string bad;
      if (is_constant(a)) {
        auto p = path_of_array(a, bad);
        r.desc.array_text = p.has_value();
        r.desc.name = p ? "text[]" : bad;
        if (p) r.v = fixed(std::move(*p), SqlType{SqlKind::Text});
        return r;
      }
      auto arr = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
      arr.jsonb = logical::Expr::Jsonb::PathArray;
      for (const auto& x : a.args) {
        auto v = path_element(x, resolve, bad);
        if (!v) {
          r.desc.name = bad;
          return r;
        }
        arr.args.push_back(std::move(*v));
      }
      r.desc.array_text = true;
      r.desc.name = "text[]";
      r.v = std::move(arr);
      return r;
    }
    if (a.kind == ast::Expr::Kind::Param) {
      // A $n an earlier use typed is of that type, as PostgreSQL's.
      if (a.param < params_.size() && params_[a.param].first) {
        auto t = params_[a.param].first->col->sql;
        if (role_of(a.param) == ParamInfo::Role::Path) {
          r.desc.array = true;
          r.desc.array_text = true;
          r.desc.name = "text[]";
          auto in = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
          in.jsonb = logical::Expr::Jsonb::PathIn;
          in.args.push_back(typed_param(a, t, Use::Operand));
          r.v = std::move(in);
          return r;
        }
        r.desc.type = t;
        r.desc.name = pg_type_name(t);
        r.v = typed_param(a, t, Use::Operand);
        array_as_path(r);
        return r;
      }
      r.desc.untyped = true;
      r.desc.param = true;
      r.desc.number = a.param;
      r.desc.name = "unknown";
      return r;
    }
    if (!left_type(a) && is_constant(a)) {
      r.c = numeric_cast_constant(a);
      if (!r.c) r.c = fold(a);
      r.desc = jarg_of(*r.c);
      if (r.c->type.kind == SqlKind::TextArray) {
        r.desc.array = r.desc.array_text = true;
        r.v = path_constant(*r.c);
      }
      return r;
    }
    r.v = value(a, resolve);
    r.desc.type = r.v->type;
    r.desc.name = pg_type_name(r.v->type);
    array_as_path(r);
    return r;
  }

  // An argument that is an array, as the calls take one: a path.
  void array_as_path(JsonbArg& r) {
    if (r.v->type.kind != SqlKind::TextArray) return;
    r.desc.array = r.desc.array_text = true;
    r.v = path_in(std::move(*r.v));
  }

  // An argument as a value of `k` where nothing else gives it a type: a $n
  // of that type, an unknown literal read as it.
  auto arg_as(JsonbArg& a, SqlKind k) -> logical::Expr {
    if (a.desc.param) return typed_param(*a.ast, SqlType{k}, Use::Operand);
    if (a.c) {
      if (!a.c->unknown) return constant_value(std::move(*a.c));
      if (is_null(*a.c)) return constant_value(bound::null_constant(k, a.c->pos));
      return constant_value(resolved(*a.c, SqlType{k}));
    }
    return std::move(*a.v);
  }

  // An argument of a text search call. A $n an earlier use typed is of that
  // type, as PostgreSQL's.
  auto search_arg(const ast::Expr& a, const Resolve& resolve) -> SearchArg {
    using Role = ParamInfo::Role;
    if (a.kind == ast::Expr::Kind::Param) {
      SearchArg out{.ast = &a};
      if (a.param >= params_.size() || !params_[a.param].first) return out;
      const auto type = params_[a.param].first->col->sql;
      out.typed(type);
      const auto role = role_of(a.param);
      if (role == Role::Config || role == Role::Weight || role == Role::Weights) {
        out.slot = role == Role::Config ? SearchSlot::Config : role == Role::Weight ? SearchSlot::Weight : SearchSlot::Weights;
        out.type = role == Role::Config ? "regconfig" : role == Role::Weight ? "\"char\"" : "real[]";
      }
      out.v = typed_param(a, type, Use::Operand);
      return out;
    }
    auto out = left_type(a) ? std::nullopt : written_search_arg(a);
    if (!out) {
      out = SearchArg{.ast = &a};
      out->v = value(a, resolve);
      out->typed(out->v->type);
      return std::move(*out);
    }
    if (out->c || out->is_param()) return std::move(*out);
    if (out->slot == SearchSlot::Weights) not_supported("ts_rank's weights other than a constant or a parameter", a.pos);
    out->v = value(*out->ast, resolve);
    const auto t = out->v->type;
    if (out->slot == SearchSlot::Config && is_integer(t)) not_supported("a text search configuration given by its OID", a.pos);
    if (!is_string(t) && t.kind != SqlKind::Char) throw SqlError{"cannot cast type " + pg_type_name(t) + " to " + out->type, a.pos, kCannotCoerce};
    return std::move(*out);
  }

  // It as the value its slot reads: a $n of the slot's type.
  auto search_operand(SearchArg& a, SearchSlot slot) -> logical::Expr {
    using Role = ParamInfo::Role;
    if (a.is_param()) {
      auto role = slot == SearchSlot::Text      ? Role::Searched
                  : slot == SearchSlot::Config  ? Role::Config
                  : slot == SearchSlot::Weight  ? Role::Weight
                  : slot == SearchSlot::Weights ? Role::Weights
                                                : Role::Value;
      if (role != Role::Value) roles_.try_emplace(a.ast->param, role);
      return typed_param(*a.ast, search_slot_type(slot), Use::Operand);
    }
    if (a.c) return constant_value(search_constant(*a.c, slot));
    return a.v->type.kind == SqlKind::Char ? cast_node(std::move(*a.v), SqlType{SqlKind::Text}) : std::move(*a.v);
  }

  // default_text_search_config: one slot for the statement, which the API
  // fills on each run (ClockSlot).
  auto default_config() -> logical::Expr {
    if (!default_config_) {
      default_config_ = fixed(std::int64_t{0}, SqlType{SqlKind::BigInt});
      clocks_.push_back({default_config_->param - own_params_, ClockSlot::Kind::SearchConfig, 0});
    }
    return *default_config_;
  }

  // `fn` of `operands`, in the configuration `config` gives where it reads one.
  auto search_node(SearchFn fn, std::vector<logical::Expr> operands, std::variant<tsearch::Config, logical::Expr> config) -> logical::Expr {
    auto out = logical::expr(logical::Expr::Kind::Search, search_type(fn));
    out.search = fn;
    out.args = std::move(operands);
    if (logical::reads_config(fn)) {
      if (auto* at_run = std::get_if<logical::Expr>(&config)) {
        out.args.push_back(std::move(*at_run));
      } else {
        out.constant = static_cast<std::int64_t>(std::get<tsearch::Config>(config));
      }
    }
    return strict_null(std::move(out));
  }

  // A call of a text search function or operator but @@. One of constants
  // alone is folded, so its error and NOTICEs are the statement's and it is
  // computed once.
  auto search_value(const std::string& name, std::vector<SearchArg> args, std::int32_t pos) -> logical::Expr {
    const auto& s = search_signature(name, args, pos);
    std::variant<tsearch::Config, logical::Expr> config{tsearch::Config::Simple};
    if (s.names_config()) {
      if (args[0].c) {
        auto named = named_config(*args[0].c);
        if (!named) {
          for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i].is_param()) (void)search_operand(args[i], s.slots[i]);  // typed, though NULL whatever it is
          }
          return constant_value(bound::null_constant(search_type(s.fn).kind, pos));
        }
        config = *named;
      } else {
        config = search_node(SearchFn::Config, one(search_operand(args[0], SearchSlot::Config)), tsearch::Config::Simple);
      }
    } else if (logical::reads_config(s.fn)) {
      config = default_config();
    }
    if (std::holds_alternative<tsearch::Config>(config) && std::ranges::all_of(args, [](const SearchArg& a) { return a.c.has_value(); })) {
      return constant_value(fold_search_call(s, args, pos));
    }
    std::vector<logical::Expr> operands;
    std::optional<logical::Expr> weights;
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (s.slots[i] == SearchSlot::Config) continue;
      auto v = search_operand(args[i], s.slots[i]);
      if (s.slots[i] == SearchSlot::Weights) {
        weights = std::move(v);
      } else {
        operands.push_back(std::move(v));
      }
    }
    // A distance of 1, and no normalization, by default.
    const auto ranks = s.fn == SearchFn::Rank || s.fn == SearchFn::RankCd;
    if ((ranks || s.fn == SearchFn::Phrase) && !std::ranges::contains(s.slots, SearchSlot::Integer)) {
      operands.push_back(fixed(std::int64_t{ranks ? 0 : 1}, SqlType{SqlKind::Integer}));
    }
    if (weights) operands.push_back(std::move(*weights));
    return search_node(s.fn, std::move(operands), std::move(config));
  }

  auto match_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    auto a = search_arg(e.args[0], resolve);
    auto b = search_arg(e.args[1], resolve);
    auto as = match_operands(a, b, e.pos);
    std::vector<logical::Expr> operands;
    operands.push_back(search_operand(a, as.left));
    operands.push_back(search_operand(b, as.right));
    if (as.left == SearchSlot::Query) std::swap(operands[0], operands[1]);
    // A text is left for the operator to analyze, which does not beside a
    // NULL: a to_tsvector of it here would be an operand, computed whatever
    // the other is.
    if (as.left == SearchSlot::Text || as.right == SearchSlot::Text) operands.push_back(default_config());
    return search_node(SearchFn::Match, std::move(operands), tsearch::Config::Simple);
  }

  static auto one(logical::Expr e) -> std::vector<logical::Expr> {
    std::vector<logical::Expr> out;
    out.push_back(std::move(e));
    return out;
  }

  // A tsvector or a tsquery beside || and a string: its text joined to it.
  auto search_text_concat(std::vector<SearchArg> args) -> logical::Expr {
    std::vector<logical::Expr> sides;
    for (auto& a : args) {
      auto v = a.c ? constant_value(std::move(*a.c)) : std::move(*a.v);
      sides.push_back(is_search(v.type.kind) ? cast_node(std::move(v), SqlType{SqlKind::Text}) : std::move(v));
    }
    return strict_null(logical::binary(logical::Expr::Kind::Concat, std::move(sides[0]), std::move(sides[1]), SqlType{SqlKind::Text}));
  }

  // A text search call, where e is one.
  auto search_call(const ast::Expr& e, const std::vector<Shape>& shapes, const Resolve& resolve) -> std::optional<logical::Expr> {
    if (!is_search_call(e, shapes)) return std::nullopt;
    if (e.func == "@@") return match_value(e, resolve);
    std::vector<SearchArg> args;
    for (const auto& a : e.args) args.push_back(search_arg(a, resolve));
    if (e.func == "||" && !is_search_operator(e.func, args)) return search_text_concat(std::move(args));
    return search_value(e.func, std::move(args), e.pos);
  }

  // An argument as its kind reads it: a $n of that type (a path's text,
  // described as text[]), an unknown literal read as it, a constant's slot.
  auto jsonb_arg_value(JsonbArg& a, JKind kind) -> logical::Expr {
    auto as = [&](SqlKind k) { return arg_as(a, k); };
    switch (kind) {
      case JKind::Jsonb: return as(SqlKind::Jsonb);
      case JKind::Text:
      case JKind::Any: return as(SqlKind::Text);
      case JKind::Bool: return as(SqlKind::Boolean);
      case JKind::Int: return as(SqlKind::Integer);
      case JKind::Path: {
        if (a.desc.array) return std::move(*a.v);
        if (a.desc.param) {
          roles_.try_emplace(a.ast->param, ParamInfo::Role::Path);
          auto in = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
          in.jsonb = logical::Expr::Jsonb::PathIn;
          in.args.push_back(typed_param(*a.ast, SqlType{SqlKind::Text}, Use::Operand));
          return in;
        }
        if (is_null(*a.c)) return constant_value(bound::null_constant(SqlKind::Text, a.c->pos));
        return fixed(path_literal(*a.c), SqlType{SqlKind::Text});
      }
    }
    throw std::logic_error{"a jsonb argument of no kind"};
  }

  // A stage-4 operator or function of values only run time gives
  // (docs/jsonb_design.md, stage 4), resolved by jsonb_signature.
  auto jsonb_call(const std::string& name, bool op, std::vector<JsonbArg> args, std::int32_t pos) -> logical::Expr {
    using J = logical::Expr::Jsonb;
    std::vector<JArg> descs;
    for (const auto& a : args) descs.push_back(a.desc);
    auto sig = jsonb_signature(name, op, descs, pos);
    if (sig.swap) std::swap(args[0], args[1]);
    auto out = logical::expr(logical::Expr::Kind::Jsonb, sig.result);
    out.jsonb = sig.fn;
    if (sig.fn == J::Path || sig.fn == J::PathText) {
      // jsonb_extract_path: #> of its text arguments' path.
      out.args.push_back(jsonb_arg_value(args[0], JKind::Jsonb));
      auto arr = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
      arr.jsonb = J::PathArray;
      for (std::size_t i = 1; i < args.size(); ++i) {
        auto& a = args[i];
        if (a.c && !a.c->unknown) {
          arr.args.push_back(fixed(std::move(a.c->value), a.c->type));  // a NULL element is the path's
        } else if (a.c) {
          auto c = is_null(*a.c) ? bound::null_constant(SqlKind::Text, a.c->pos) : resolved(*a.c, SqlType{SqlKind::Text});
          arr.args.push_back(fixed(std::move(c.value), SqlType{SqlKind::Text}));
        } else {
          arr.args.push_back(jsonb_arg_value(a, JKind::Text));
        }
      }
      out.args.push_back(std::move(arr));
      return strict_null(std::move(out));
    }
    for (std::size_t i = 0; i < args.size(); ++i) out.args.push_back(jsonb_arg_value(args[i], sig.kinds[i]));
    if (sig.fn == J::SetLax) {
      // create_if_missing true and null_value_treatment 'use_json_null' by default.
      if (out.args.size() < 4) out.args.push_back(fixed(true, SqlType{SqlKind::Boolean}));
      if (out.args.size() < 5) out.args.push_back(fixed(bytes_of("use_json_null"), SqlType{SqlKind::Text}));
    }
    return strict_null(std::move(out));
  }

  // a || b with a jsonb operand: jsonb's concatenation, or with a typed
  // string text concatenation of the jsonb's text.
  auto jsonb_concat_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    std::vector<JsonbArg> args;
    args.push_back(jsonb_arg(e.args[0], resolve));
    args.push_back(jsonb_arg(e.args[1], resolve));
    auto typed = [](const JsonbArg& a, auto pred) { return !a.desc.untyped && !a.desc.array && pred(a.desc.type); };
    auto is_jsonb_type = [](SqlType t) { return t.kind == SqlKind::Jsonb; };
    auto stringish = [](SqlType t) { return is_string(t); };
    auto text_concat = (typed(args[0], is_jsonb_type) && typed(args[1], stringish)) ||
                       (typed(args[1], is_jsonb_type) && typed(args[0], stringish));
    if (!text_concat) return jsonb_call("||", true, std::move(args), e.pos);
    std::vector<logical::Expr> sides;
    for (auto& a : args) {
      auto v = a.c ? constant_value(std::move(*a.c)) : std::move(*a.v);
      if (v.type.kind == SqlKind::Jsonb) {
        auto t = logical::expr(logical::Expr::Kind::Cast, SqlType{SqlKind::Text});
        t.args.push_back(std::move(v));
        v = strict_null(std::move(t));
      }
      sides.push_back(std::move(v));
    }
    return strict_null(logical::binary(logical::Expr::Kind::Concat, std::move(sides[0]), std::move(sides[1]), SqlType{SqlKind::Text}));
  }

  // A constant operand as a value: its slot, NULL marked so a strict
  // operator over it folds to NULL.
  auto constant_value(Constant c) -> logical::Expr {
    auto null = is_null(c);
    auto out = fixed(std::move(c.value), c.type);
    if (null) null_consts_.push_back(out.param);
    return out;
  }

  // A path's element of ARRAY[…] at run time: a $n is text, a constant an
  // unknown or a string, an expression a string.
  auto path_element(const ast::Expr& a, const Resolve& resolve, std::string& bad) -> std::optional<logical::Expr> {
    if (a.kind == ast::Expr::Kind::Param) return typed_param(a, SqlType{SqlKind::Text}, Use::Operand);
    if (is_constant(a)) {
      auto c = fold(a);
      if (!path_element_kind(c.unknown, c.type)) {
        bad = pg_type_name(c.type) + "[]";
        return std::nullopt;
      }
      if (c.unknown) c = is_null(c) ? bound::null_constant(SqlKind::Text, c.pos) : resolved(c, SqlType{SqlKind::Text});
      // A NULL element is a value of the path, not a NULL of it: no strict fold.
      return fixed(std::move(c.value), SqlType{SqlKind::Text});
    }
    auto v = value(a, resolve);
    if (!holds_string(v.type)) {
      bad = pg_type_name(v.type) + "[]";
      return std::nullopt;
    }
    return v;
  }

  // ->, ->>, #> and #>> of a value only run time gives (docs/jsonb_design.md,
  // *Operator resolution for jsonb, with unknown literals and parameters*):
  // the left a jsonb, a $n or an unknown literal there 42725; the right a
  // text key or an integer index, or for #> a path: a text[] literal read
  // by array_in here, ARRAY[…] of text, or a $n typed text[].
  auto jsonb_accessor(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using K = ast::Expr::Kind;
    using J = logical::Expr::Jsonb;
    const auto& op = e.func;
    auto as_text = op == "->>" || op == "#>>";
    auto path = is_jsonb_path_op(op);
    const auto& l = e.args[0];
    const auto& r = e.args[1];
    auto lhs_unknown = l.kind == K::Param || (is_constant(l) && fold(l).unknown);
    std::optional<logical::Expr> x;
    if (!lhs_unknown) x = value(l, resolve);
    auto lhs = lhs_unknown ? std::string{"unknown"} : pg_type_name(x->type);
    auto lhs_jsonb = x && x->type.kind == SqlKind::Jsonb;
    auto out = logical::expr(logical::Expr::Kind::Jsonb, SqlType{as_text ? SqlKind::Text : SqlKind::Jsonb});
    auto finish = [&](logical::Expr y) {
      out.args.push_back(std::move(*x));
      out.args.push_back(std::move(y));
      return strict_null(std::move(out));
    };
    if (path && r.kind == K::Func && r.func == "array") {
      if (r.args.empty()) empty_array(r.pos);
      refuse_nested_array(r);
      std::string bad;
      if (is_constant(r)) {
        auto p = path_of_array(r, bad);
        if (lhs_unknown && p) ambiguous_operator(lhs, op, "text[]", e.pos);
        if (!lhs_jsonb || !p) missing_operator(lhs, op, p ? "text[]" : bad, e.pos);
        out.jsonb = as_text ? J::PathText : J::Path;
        return finish(fixed(std::move(*p), SqlType{SqlKind::Text}));
      }
      auto arr = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
      arr.jsonb = J::PathArray;
      for (const auto& a : r.args) {
        auto v = path_element(a, resolve, bad);
        if (!v) missing_operator(lhs, op, bad, e.pos);
        arr.args.push_back(std::move(*v));
      }
      if (lhs_unknown) ambiguous_operator(lhs, op, "text[]", e.pos);
      if (!lhs_jsonb) missing_operator(lhs, op, "text[]", e.pos);
      out.jsonb = as_text ? J::PathText : J::Path;
      return finish(std::move(arr));
    }
    // The right operand: a $n is text (a key) or, for #>, text[].
    if (r.kind == K::Param) {
      (void)jsonb_key_kind(op, lhs_jsonb, lhs, true, SqlType{SqlKind::Text}, "unknown", e.pos);
      auto p = typed_param(r, SqlType{SqlKind::Text}, Use::Operand);
      if (!path) {
        out.jsonb = as_text ? J::FieldText : J::Field;
        return finish(std::move(p));
      }
      roles_.try_emplace(r.param, ParamInfo::Role::Path);
      auto in = logical::expr(logical::Expr::Kind::Jsonb, SqlType{SqlKind::Text});
      in.jsonb = J::PathIn;
      in.args.push_back(std::move(p));
      out.jsonb = as_text ? J::PathText : J::Path;
      return finish(std::move(in));
    }
    if (path && r.kind != K::Func && array_typed(r, resolve)) {
      auto y = jsonb_arg(r, resolve);
      if (lhs_unknown) ambiguous_operator(lhs, op, y.desc.name, e.pos);
      if (!lhs_jsonb) missing_operator(lhs, op, y.desc.name, e.pos);
      out.jsonb = as_text ? J::PathText : J::Path;
      return finish(std::move(*y.v));
    }
    if (is_constant(r)) {
      auto k = fold(r);
      auto kind = jsonb_key_kind(op, lhs_jsonb, lhs, k.unknown, k.type, operand_type_name(k), e.pos);
      if (path) {
        out.jsonb = as_text ? J::PathText : J::Path;
        if (is_null(k)) return finish(constant_value(bound::null_constant(SqlKind::Text, k.pos)));
        return finish(fixed(path_literal(k), SqlType{SqlKind::Text}));
      }
      if (kind == JsonbKey::Index) {
        out.jsonb = as_text ? J::ElementText : J::Element;
        return finish(constant_value(std::move(k)));
      }
      out.jsonb = as_text ? J::FieldText : J::Field;
      if (k.unknown) k = is_null(k) ? bound::null_constant(SqlKind::Text, k.pos) : resolved(k, SqlType{SqlKind::Text});
      return finish(constant_value(std::move(k)));
    }
    auto y = value(r, resolve);
    if (path && y.type.kind == SqlKind::TextArray) {
      if (lhs_unknown) ambiguous_operator(lhs, op, pg_type_name(y.type), e.pos);
      if (!lhs_jsonb) missing_operator(lhs, op, pg_type_name(y.type), e.pos);
      out.jsonb = as_text ? J::PathText : J::Path;
      return finish(path_in(std::move(y)));
    }
    auto kind = jsonb_key_kind(op, lhs_jsonb, lhs, false, y.type, pg_type_name(y.type), e.pos);
    if (kind == JsonbKey::Index) {
      out.jsonb = as_text ? J::ElementText : J::Element;
    } else {
      out.jsonb = as_text ? J::FieldText : J::Field;
    }
    return finish(std::move(y));
  }

  // Whether x is a column of an array type, or a cast to one.
  static auto array_typed(const ast::Expr& x, const Resolve& resolve) -> bool {
    if (x.kind == ast::Expr::Kind::Column) return resolve(x).second->sql.kind == SqlKind::TextArray;
    return x.kind == ast::Expr::Kind::Cast && x.cast_type.ends_with("[]");
  }

  // jsonb_typeof(x) and jsonb_array_length(x) of a value only run time
  // gives: a $n is jsonb.
  auto jsonb_function(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using J = logical::Expr::Jsonb;
    auto type_fn = e.func == "jsonb_typeof";
    if (e.args.size() != 1) {
      std::vector<Constant> named;
      for (const auto& a : e.args) {
        auto t = a.kind == ast::Expr::Kind::Param ? Constant{std::monostate{}, SqlType{SqlKind::Text}, true, {}, a.pos}
                                                  : Constant{std::monostate{}, value(a, resolve).type, false, {}, a.pos};
        named.push_back(t);
      }
      no_jsonb_function(e.func, named, e.pos);
    }
    auto x = e.args[0].kind == ast::Expr::Kind::Param ? typed_param(e.args[0], SqlType{SqlKind::Jsonb}, Use::Operand)
                                                       : value(e.args[0], resolve);
    if (x.type.kind != SqlKind::Jsonb) no_jsonb_function(e.func, {Constant{std::monostate{}, x.type, false, {}, e.pos}}, e.pos);
    auto out = logical::expr(logical::Expr::Kind::Jsonb, SqlType{type_fn ? SqlKind::Text : SqlKind::Integer});
    out.jsonb = type_fn ? J::Typeof : J::ArrayLength;
    out.args.push_back(std::move(x));
    return strict_null(std::move(out));
  }

  // x::T of a value that is not a constant (folded) or a parameter (typed by
  // its cast): computed for each row by the cast cast_kind gives the pair
  // (docs/frontend_design.md, *Casts of an expression*). A relabel is the
  // operand retyped; a pair with no cast is 42846 at the cast, and one the
  // layer does not take yet refused (refuse_cast); jsonb to NUMERIC of no
  // precision is jsonb_numeric (docs/jsonb_design.md, stage 3). Strict: a
  // NULL constant operand is a NULL of T.
  auto cast_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    auto array = cast_array(e);
    return cast_of(e, value(array ? *array : *e.rhs, resolve));
  }

  // Cast e of the operand v, bound.
  auto cast_of(const ast::Expr& e, logical::Expr v) -> logical::Expr {
    auto to = e.cast_type == "numeric" && e.cast_typmods.empty() && e.cast_schema.empty() ? SqlType{SqlKind::Numeric}
                                                                                          : cast_type(e);
    if (to.kind == SqlKind::Varchar) not_yet("a cast to VARCHAR(n)", e.pos);
    if (to.kind == SqlKind::Char) not_yet("a cast to CHAR(n)", e.pos);
    auto kind = cast_kind(v.type, to);
    if (kind == CastKind::None) no_cast(v.type, to, e.pos);
    refuse_cast(v.type, to, e.pos);
    // A relabel retypes its operand, but a cast's type is what it computes
    // (bo::name is boolout's text): over a cast it is a node of its own.
    if (kind == CastKind::Relabel && v.kind != logical::Expr::Kind::Cast) {
      v.type = to;
      return v;
    }
    if (kind == CastKind::Relabel && v.type == to) return v;
    // An enum's label is a CASE over it once bound (enum_label_value).
    MutableScope::note(v.type.kind == SqlKind::Enum && is_string(to));
    return cast_node(std::move(v), to);
  }

  auto arithmetic_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using K = ast::Expr::Kind;
    auto op = e.kind == K::Add ? Arith::Add : e.kind == K::Sub ? Arith::Sub : e.kind == K::Mul ? Arith::Mul : Arith::Div;
    auto untyped = [&](const ast::Expr& x) { return x.kind == K::Param || (is_constant(x) && fold(x).unknown); };
    // Decided before a $n or an unknown literal is read as the date or time
    // type beside it, which PostgreSQL does only for -: a literal that does
    // not parse as that type must not answer 22007 for an operator refused.
    auto untyped_beside_temporal = [&](SqlType t, bool untyped_left) {
      if (is_temporal(t) && untyped(untyped_left ? *e.lhs : *e.rhs)) temporal_untyped_operator(op, t, untyped_left, e.pos);
    };
    // jsonb has - (of a key, an index or a path: stage 4) and no other
    // arithmetic operator; decided before an unknown literal beside it is
    // read as jsonb, which PostgreSQL reads as text for -.
    if (jsonb_operand(*e.lhs, resolve) || jsonb_operand(*e.rhs, resolve)) {
      if (op == Arith::Sub && jsonb_operand(*e.lhs, resolve)) {
        std::vector<JsonbArg> args;
        args.push_back(jsonb_arg(*e.lhs, resolve));
        args.push_back(jsonb_arg(*e.rhs, resolve));
        return jsonb_call("-", true, std::move(args), e.pos);
      }
      auto side = [&](const ast::Expr& x) { return untyped(x) ? std::string{"unknown"} : pg_type_name(value(x, resolve).type); };
      throw SqlError{"operator does not exist: " + side(*e.lhs) + " " + std::string{arith_text(op)} + " " + side(*e.rhs), e.pos,
                     kUndefinedFunction}
          .with_notes("", "No operator matches the given name and argument types. You might need to add explicit type casts.");
    }
    if (untyped(*e.lhs) && untyped(*e.rhs)) {
      throw SqlError{"operator is not unique: unknown " + std::string{arith_text(op)} + " unknown", e.pos, kAmbiguousFunction}.with_notes(
          "", "Could not choose a best candidate operator. You might need to add explicit type casts.");
    }
    auto [l, r] = operands(*e.lhs, *e.rhs, resolve, Use::Operand, untyped_beside_temporal);
    if (is_temporal(l.type) || is_temporal(r.type)) {
      temporal_operator(op, l.type, r.type, e.pos);  // returns for DATE - DATE only
      auto days = *arith_type(op, l.type, r.type);
      return logical::binary(logical::Expr::Kind::Sub, std::move(l), std::move(r), days);
    }
    numeric_computed(l.type, r.type, e.pos);
    for (const auto* x : {&l, &r}) {
      if (is_float(x->type)) not_yet("arithmetic of REAL and DOUBLE PRECISION", e.pos);
      if (!is_number(x->type)) {
        // An untyped operand ($n, an unknown literal) is PostgreSQL's unknown.
        auto side = [&](const ast::Expr& a, const logical::Expr& v) { return untyped(a) ? std::string{"unknown"} : pg_type_name(v.type); };
        throw SqlError{"operator does not exist: " + side(*e.lhs, l) + " " + std::string{arith_text(op)} + " " + side(*e.rhs, r),
                       e.pos, kUndefinedFunction}
            .with_notes("", "No operator matches the given name and argument types. You might need to add explicit type casts.");
      }
    }
    auto type = arith_type(op, l.type, r.type);
    if (!type) {
      not_yet("the quotient of a numeric other than constants: its scale depends on the values (PostgreSQL's select_div_scale)",
              e.pos);
    }
    if (type->kind == SqlKind::Decimal && type->scale > kMaxDecimalPrecision) not_yet("a numeric of more than 18 digits", e.pos);
    if (op == Arith::Add || op == Arith::Sub) rescalable(l, r, decimal_scale(*type), e.pos);
    auto kind = op == Arith::Add   ? logical::Expr::Kind::Add
                : op == Arith::Sub ? logical::Expr::Kind::Sub
                : op == Arith::Mul ? logical::Expr::Kind::Mul
                                   : logical::Expr::Kind::Div;
    return logical::binary(kind, std::move(l), std::move(r), *type);
  }

  // A comparison as a value: of operands of one class (42883 otherwise), as
  // a WHERE's, with <> as NOT of =. Numbers meet at the finer scale.
  auto comparison_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using Op = ast::Compare::Op;
    auto op = [&] {
      switch (e.cmp) {
        case ast::ValueCompare::Eq:
        case ast::ValueCompare::Ne: return Op::Eq;
        case ast::ValueCompare::Lt: return Op::Lt;
        case ast::ValueCompare::Le: return Op::Le;
        case ast::ValueCompare::Gt: return Op::Gt;
        case ast::ValueCompare::Ge: return Op::Ge;
      }
      return Op::Eq;
    }();
    auto compared = compare_values(*e.lhs, *e.rhs, op, value_op_text(e.cmp), e.pos, resolve);
    if (e.cmp != ast::ValueCompare::Ne) return compared;
    return logical::predicate_of(logical::Expr::Kind::Not, {std::move(compared)});
  }

  // lhs <op> rhs over any operands, `written` the operator as an error
  // names it: of one class (42883 otherwise), numbers met at the finer scale.
  auto compare_values(const ast::Expr& lhs, const ast::Expr& rhs, ast::Compare::Op op, std::string_view written, std::int32_t pos,
                      const Resolve& resolve) -> logical::Expr {
    auto [l, r] = operands(lhs, rhs, resolve, Use::Compared);
    if (type_refusal(l.type, r.type, false)) {
      throw SqlError{"operator does not exist: " + pg_type_name(l.type) + " " + std::string{written} + " " + pg_type_name(r.type), pos,
                     kUndefinedFunction};
    }
    numeric_compared(l.type, r.type, pos);
    if (is_float(l.type) || is_float(r.type)) not_yet("a comparison of REAL and DOUBLE PRECISION as a value", pos);
    if (type_class(l.type.kind) == TypeClass::Temporal && l.type.kind != r.type.kind) {
      // LOCALTIME beside a time with time zone is read as one, as PostgreSQL
      // casts it: the same reading at the session's zone.
      if (!(clock_as_timetz(l, r) || clock_as_timetz(r, l))) {
        not_yet("a comparison of different date and time types as a value", pos);
      }
    }
    if (is_number(l.type)) rescalable(l, r, std::max(decimal_scale(l.type), decimal_scale(r.type)), pos);
    if (l.type.kind == SqlKind::Char && bpchar_operand(rhs, r)) r = trailing_spaces_cut(std::move(r));
    if (r.type.kind == SqlKind::Char && bpchar_operand(lhs, l)) l = trailing_spaces_cut(std::move(l));
    return strict_null(comparison(op, std::move(l), std::move(r), pos));
  }

  // An operand PostgreSQL compares with a CHAR(n) as bpchar, ignoring the
  // trailing spaces of both: a VARCHAR(n) value, a ::varchar cast (which
  // the layer types as text), or an untyped literal. A TEXT operand
  // compares as text, its spaces counting. A VARCHAR column of no length is
  // stored as TEXT and compares as one (docs/types_design.md, *CHAR(n)*).
  static auto bpchar_operand(const ast::Expr& written, const logical::Expr& bound) -> bool {
    return bound.type.kind == SqlKind::Varchar || (written.kind == ast::Expr::Kind::Cast && written.cast_type == "varchar") ||
           (is_constant(written) && fold(written).unknown);
  }

  // v without its trailing spaces, as bpchar compares it: a CHAR(n)'s value
  // is stored without them, so the two then compare as bytes. Strict: of a
  // NULL constant it is the NULL constant, so the comparison still folds.
  auto trailing_spaces_cut(logical::Expr v) -> logical::Expr {
    auto out = logical::expr(logical::Expr::Kind::TextFn, SqlType{SqlKind::Text});
    out.text = logical::Expr::Text::Rtrim;
    out.args.push_back(std::move(v));
    return strict_null(std::move(out));
  }

  // AND, OR and NOT of BOOLEAN operands (42804 otherwise).
  auto boolean_value(const ast::Expr& e, const Resolve& resolve) -> logical::Expr {
    using K = ast::Expr::Kind;
    auto word = e.kind == K::Not ? "NOT" : e.kind == K::And ? "AND" : "OR";
    std::vector<logical::Expr> args;
    for (const auto& a : e.args) {
      auto v = value(a, resolve, Peer{SqlType{SqlKind::Boolean}, nullptr, nullptr, Use::Compared});
      if (v.type.kind != SqlKind::Boolean) {
        throw SqlError{std::string{"argument of "} + word + " must be type boolean, not type " + pg_type_name(v.type), leftmost(a),
                       kDatatypeMismatch};
      }
      args.push_back(std::move(v));
    }
    auto kind = e.kind == K::Not ? logical::Expr::Kind::Not : e.kind == K::And ? logical::Expr::Kind::And : logical::Expr::Kind::Or;
    return logical::predicate_of(kind, std::move(args));
  }

  // The FROM of `t` alone, for an expression over its columns the catalog
  // keeps as text, which may qualify one by the table's name and schema.
  static auto from_own(const Table& t, const Catalog& cat) -> std::string {
    auto quoted = [](const std::string& name) {
      std::string out{"\""};
      for (auto c : name) out.append(c == '"' ? 2 : 1, c);
      return out + "\"";
    };
    return " FROM " + quoted(cat.schema_name(t.schema)) + "." + quoted(t.name) + " ";
  }

  // What is parsed before the text of a CHECK's or a generated column's
  // expression, whose positions, and an error's, are past it.
  static constexpr std::string_view kBeforeExpression = "SELECT (";

  // A CHECK's condition, parsed from its text.
  static auto check_expression(const Table& t, const std::string& text, const Catalog& cat) -> ast::Expr {
    auto stmt = ast::parse(std::string{kBeforeExpression} + text + "\n)" + from_own(t, cat));
    auto* q = std::get_if<ast::Select>(&stmt);
    if (q == nullptr || q->targets.size() != 1 || q->from.size() != 1 || !q->where.empty() || q->set) {
      throw SqlError{"syntax error in the CHECK constraint", -1};
    }
    return std::move(q->targets[0]);
  }

  // `bind`, of an expression stored with a table, a `what` (`check
  // constraint`): what no row gives it a value for is refused where it is
  // met, in PostgreSQL's words.
  template <typename Bind>
  auto stored(std::string what, const Bind& bind) {
    auto was = std::exchange(stored_in_, std::move(what));
    auto out = bind();
    stored_in_ = std::move(was);
    return out;
  }
  // The same of one that calls nothing but what is immutable, which was
  // checked as it was stored: a branch no row reaches may still.
  template <typename Bind>
  auto stored_immutable(std::string what, const Bind& bind) {
    const MutableScope scope{true};
    return stored(std::move(what), bind);
  }

  // The condition of a CHECK constraint, from its text, over the columns of
  // `t`: a BOOLEAN value of columns and constants, as a select list gives
  // one. What a write cannot evaluate over the row it has built (a
  // parameter, a subquery, the clock, an aggregate) is refused.
  auto check(const Table& t, const std::string& text) -> logical::Expr {
    const auto written = check_expression(t, text, cat_);
    refuse_in_check(written);
    const Table* rels[] = {&t};
    auto e = stored("check constraint", [&] {
      return value(written, [&](const ast::Expr& c) { return std::pair{&t, column(rels, c).second}; });
    });
    if (e.type.kind != SqlKind::Boolean) {
      throw SqlError{"argument of CHECK must be type boolean, not type " + pg_type_name(e.type), written.pos, kDatatypeMismatch};
    }
    return e;
  }

  // An expression of a procedure's body over `frame`, the variables
  // (bind_procedure_expr): a value, or, with `target`, one assigned to it.
  auto frame_value(const Table& frame, const std::string& text, const Column* target) -> logical::Expr {
    auto stmt = ast::parse("SELECT (" + text + "\n)");
    const auto* q = std::get_if<ast::Select>(&stmt);
    if (q == nullptr || q->targets.size() != 1 || !q->from.empty() || !q->where.empty() || q->set) {
      throw SqlError{"syntax error in the expression " + text, -1};
    }
    refuse_in_procedure(q->targets[0]);
    const Table* rels[] = {&frame};
    if (target != nullptr && is_constant(q->targets[0])) return value(frame, q->targets[0], *target, Assigned::Values);
    return value(q->targets[0], [&](const ast::Expr& c) { return std::pair{&frame, column(rels, c).second}; });
  }

  static void refuse_in_procedure(const ast::Expr& e) {
    using K = ast::Expr::Kind;
    switch (e.kind) {
      case K::Param: throw SqlError{"there is no parameter $" + std::to_string(e.param + 1), e.pos, kUndefinedParameter};
      case K::Subquery: not_yet("a subquery in a procedure's expression", e.pos);
      case K::Clock: refuse_clock(e, "in a procedure's expression");
      case K::Aggregate: throw SqlError{"aggregate functions are not allowed here", e.pos, kGroupingError};
      case K::Star: throw SqlError{"syntax error at or near \"*\"", e.pos};
      case K::Column:
      case K::Const:
      case K::Literal:
      case K::Add:
      case K::Sub:
      case K::Mul:
      case K::Div:
      case K::Plus:
      case K::Neg:
      case K::Compare:
      case K::IsNull:
      case K::Not:
      case K::And:
      case K::Or:
      case K::Cast:
      case K::Case:
      case K::Coalesce:
      case K::NullIf:
      case K::Func: break;
      case K::Default: throw SqlError{"DEFAULT is not allowed in this context", e.pos};
    }
    if (e.lhs) refuse_in_procedure(*e.lhs);
    if (e.rhs) refuse_in_procedure(*e.rhs);
    for (const auto& a : e.args) refuse_in_procedure(a);
  }

  static void refuse_in_check(const ast::Expr& e) {
    using K = ast::Expr::Kind;
    switch (e.kind) {
      case K::Param: throw SqlError{"there is no parameter $" + std::to_string(e.param + 1), e.pos, kUndefinedParameter};
      case K::Clock: refuse_clock(e, "in a CHECK constraint");
      case K::Star: throw SqlError{"syntax error at or near \"*\"", e.pos};
      case K::Subquery:   // refused as it is bound (stored)
      case K::Aggregate:
      case K::Column:
      case K::Const:
      case K::Literal:
      case K::Add:
      case K::Sub:
      case K::Mul:
      case K::Div:
      case K::Plus:
      case K::Neg:
      case K::Compare:
      case K::IsNull:
      case K::Not:
      case K::And:
      case K::Or:
      case K::Cast:
      case K::Case:
      case K::Coalesce:
      case K::NullIf:
      case K::Func: break;
    }
    if (e.lhs) refuse_in_check(*e.lhs);
    if (e.rhs) refuse_in_check(*e.rhs);
    for (const auto& a : e.args) refuse_in_check(a);
  }

  // The expression of a generated column, parsed from its text.
  static auto generation_expression(const Table& t, const std::string& text, const Catalog& cat) -> ast::Expr {
    auto stmt = ast::parse(std::string{kBeforeExpression} + text + "\n)" + from_own(t, cat));
    auto* q = std::get_if<ast::Select>(&stmt);
    // unnest(…) is a select list's alone, which the parser makes a FROM item.
    if (q != nullptr && q->from.size() > 1) {
      throw SqlError{"set-returning functions are not allowed in column generation expressions", -1, kFeatureNotSupported};
    }
    if (q == nullptr || q->targets.size() != 1 || !q->where.empty() || q->set) {
      throw SqlError{"syntax error in the generation expression " + text, -1};
    }
    auto e = std::move(q->targets[0]);
    each_expression(e, [](const ast::Expr& x) {
      using K = ast::Expr::Kind;
      if (x.kind == K::Param) throw SqlError{"there is no parameter $" + std::to_string(x.param + 1), x.pos, kUndefinedParameter};
      if (x.kind == K::Star) throw SqlError{"syntax error at or near \"*\"", x.pos};
      if (x.kind == K::Default) throw SqlError{"DEFAULT is not allowed in this context", x.pos};
    });
    return e;
  }

  // A column of `t` a generation expression reads: any but a generated one.
  static auto generation_input(const Table& t, const ast::Expr& e) -> const Column* {
    const auto* c = column(t, e);
    if (!c->generated.empty()) {
      throw SqlError{"cannot use generated column \"" + c->name + "\" in column generation expression", e.pos, kInvalidObjectDefinition}
          .with_notes("A generated column cannot reference another generated column.", "");
    }
    return c;
  }

  // `t` as the row being built has it: any column may be NULL, as NOT NULL
  // is checked once the generated columns are computed.
  static auto row_being_built(const Table& t) -> Table {
    auto out = t;
    for (auto& c : out.columns) c.nullable = true;
    return out;
  }

  // Expression `e` of a generated column over `row` (row_being_built).
  auto generation_value(const Table& row, const ast::Expr& e) -> logical::Expr {
    const auto rows = std::exchange(arrays_as_rows_, false);
    auto v = stored_immutable("column generation expression", [&] {
      return value(e, [&](const ast::Expr& x) -> std::pair<const Table*, const Column*> { return {&row, generation_input(row, x)}; });
    });
    arrays_as_rows_ = rows;
    return v;
  }

  // It assigned to the column, as SET assigns a value.
  auto generation_assigned(const Table& row, const ast::Expr& e, const Column& c) -> logical::Expr {
    // A literal is read as the column's type, a number of any digits as a
    // NUMERIC; another constant is assigned by a cast that may be stable.
    if (e.kind == ast::Expr::Kind::Literal) return value(row, e, c, Assigned::Values);
    if (is_constant(e)) {
      return assigned_constant(stored_immutable("column generation expression", [&] { return fold(e); }), c);
    }
    return assignment(generation_value(row, e), c, e.pos, "a generated value");
  }

  // The generated columns a write of `t` computes, in column order: those
  // `computed` says, given the column and its expression.
  template <typename Computed>
  auto generated(const Table& t, const Computed& computed) -> logical::Generated {
    logical::Generated out;
    if (!t.has_generated()) return out;
    const auto row = row_being_built(t);
    for (const auto& c : row.columns) {
      if (c.generated.empty()) continue;
      const auto e = generation_expression(t, c.generated, cat_);
      if (computed(c, e)) out.emplace_back(logical::column_of(t.id, *t.column(c.id)).col, generation_assigned(row, e, c));
    }
    return out;
  }

  // An INSERT's: every one.
  auto generated(const Table& t) -> logical::Generated {
    return generated(t, [](const Column&, const ast::Expr&) { return true; });
  }

  // Those of an UPDATE of the columns `set`: whose expression names one of
  // them, as PostgreSQL decides it, before any constant is folded.
  auto regenerated(const Table& t, const std::vector<std::pair<logical::ColumnRef, logical::Expr>>& set) -> logical::Generated {
    return generated(t, [&](const Column&, const ast::Expr& e) {
      auto reads = false;
      each_expression(e, [&](const ast::Expr& x) {
        if (x.kind != ast::Expr::Kind::Column) return;
        const auto id = column(t, x)->id;
        reads = reads || std::ranges::any_of(set, [&](const auto& s) { return s.first.col == id; });
      });
      return reads;
    });
  }

  // A WHERE conjunct a view's check option checks, over the table's
  // columns (ast::Insert::view_checks), as a BOOLEAN of the row written. A
  // NULL conjunct is a BOOLEAN NULL, as a WHERE reads it.
  auto view_check(const Table& t, const ast::Expr& e) -> logical::Expr {
    const Table* rels[] = {&t};
    auto out = value(e, [&](const ast::Expr& c) { return std::pair{&t, column(rels, c).second}; },
                     Peer{SqlType{SqlKind::Boolean}, nullptr, nullptr, Use::Compared});
    if (out.type.kind != SqlKind::Boolean) {
      throw SqlError{"argument of WHERE must be type boolean, not type " + pg_type_name(out.type), e.pos, kDatatypeMismatch};
    }
    return out;
  }

  auto view_checks(const Table& t, const std::vector<ast::Insert::ViewCheck>& in) -> std::vector<logical::ViewCheck> {
    std::vector<logical::ViewCheck> out;
    for (const auto& c : in) out.push_back({c.view, view_check(t, c.where)});
    return out;
  }

  // The table's CHECK constraints, bound for a write to it.
  auto checks(const Table& t) -> std::vector<logical::Expr> {
    std::vector<logical::Expr> out;
    for (const auto& c : t.checks) out.push_back(check(t, c.expr));
    return out;
  }

  // What parsed_predicate parses before an index predicate's text.
  static auto before_predicate(const Table& t, const Catalog& cat) -> std::string { return "SELECT 1" + from_own(t, cat) + "WHERE "; }

  static auto parsed_predicate(const Table& t, const std::string& text, const Catalog& cat) -> ast::Select {
    auto stmt = ast::parse(before_predicate(t, cat) + text);
    auto* q = std::get_if<ast::Select>(&stmt);
    if (q == nullptr || q->from.size() != 1 || q->set || q->where.empty()) {
      throw SqlError{"syntax error in the index predicate " + text, -1};
    }
    return std::move(*q);
  }

  // Whether a partial index's predicate searches a text, a constant's
  // included, which binding it folds away.
  static auto searches_text(const ast::Select& predicate) -> bool {
    auto found = false;
    for (const auto& w : predicate.where) {
      each_expression(w, [&](const ast::Expr& e) {
        if (e.kind != ast::Expr::Kind::Func) return;
        std::vector<Shape> args;
        for (const auto& a : e.args) args.push_back(shape_of(a));
        found = found || is_search_call(e, args);
      });
    }
    return found;
  }

  // A partial index's predicate over `t`, its text bound as a WHERE of `t`
  // alone is: its conjuncts (docs/catalog_design.md, *Partial indexes*).
  auto index_predicate(const Table& t, const std::string& text) -> std::vector<logical::Expr> {
    const auto q = parsed_predicate(t, text, cat_);
    if (select_param_count(q) != 0) throw SqlError{"there is no parameter $1", -1, kUndefinedParameter};
    arrays_as_rows_ = false;
    auto out = stored_immutable("index predicate", [&] { return where(t, q.where); });
    arrays_as_rows_ = true;
    return out;
  }

  // Each partial index of `t`, in its index order, with its predicate as
  // one BOOLEAN, which a write evaluates over the row as written for the
  // runtime's membership mask (bc_insert's `partial_in`).
  auto partial_predicates(const Table& t) -> std::vector<logical::PartialIndex> {
    std::vector<logical::PartialIndex> out;
    for (const auto& ix : t.indexes) {
      if (!ix.partial()) continue;
      auto conjuncts = index_predicate(t, ix.predicate);
      out.push_back({ix.id, conjuncts.size() == 1 ? std::move(conjuncts[0])
                                                  : logical::predicate_of(logical::Expr::Kind::And, std::move(conjuncts))});
    }
    return out;
  }

  // Whether `pred`, a conjunct `scratch` bound, is `mine`, one this binder
  // bound: the same tree, its constants of equal values. A parameter of the
  // statement's own, or a clock reading, equals nothing.
  auto same_conjunct(const logical::Expr& mine, const logical::Expr& pred, const Binder& scratch) const -> bool {
    using K = logical::Expr::Kind;
    if (mine.kind == K::Param || pred.kind == K::Param) {
      if (mine.kind != pred.kind || !(mine.type == pred.type)) return false;
      if (!is_fixed(mine.param) || is_clock(mine.param) || !scratch.is_fixed(pred.param) || scratch.is_clock(pred.param)) {
        return false;
      }
      return fixed_value(mine.param) == scratch.fixed_value(pred.param);
    }
    if (mine.args.size() != pred.args.size()) return false;
    auto shallow = [](const logical::Expr& e) {
      auto out = e;
      out.args.clear();
      return out;
    };
    if (!(shallow(mine) == shallow(pred))) return false;
    for (std::size_t i = 0; i < mine.args.size(); ++i) {
      if (!same_conjunct(mine.args[i], pred.args[i], scratch)) return false;
    }
    return true;
  }

  // The partial indexes of `t` a read of it may scan: each whose
  // predicate's every conjunct is among `conjuncts`, those of the
  // statement's that filter t's rows (docs/planner_design.md, *Partial
  // indexes*). A row such an index lacks fails one of them.
  auto usable_partial(const Table& t, const std::vector<logical::Expr>& conjuncts) -> std::vector<std::uint32_t> {
    std::vector<std::uint32_t> out;
    for (const auto& ix : t.indexes) {
      if (!ix.partial()) continue;
      Binder scratch{cat_, 0};
      auto pred = scratch.index_predicate(t, ix.predicate);
      auto among = [&](const logical::Expr& p) {
        return std::ranges::any_of(conjuncts, [&](const logical::Expr& c) { return same_conjunct(c, p, scratch); });
      };
      if (std::ranges::all_of(pred, among)) out.push_back(ix.id);
    }
    return out;
  }

  // The rows an UPDATE or DELETE writes: its table's, by its WHERE.
  auto rows(const Table& t, std::vector<logical::Expr> conjuncts) -> logical::NodePtr {
    auto get = logical::node(logical::Get{&t, false, usable_partial(t, conjuncts)});
    if (conjuncts.empty()) return get;
    return logical::node(logical::Filter{std::move(get), std::move(conjuncts)});
  }

  // ON CONFLICT's arbiter: with no target any unique constraint, else one
  // whose columns are the target's, as a set, as PostgreSQL infers it: the
  // primary key (the table's id) or a unique index of every row; with the
  // target's WHERE, a partial unique index whose predicate's conjuncts are
  // all among the WHERE's, or one of every row. The runtime makes every
  // unique key of every row over those columns an arbiter. A column the
  // table lacks is 42703; none where no constraint is such, whose 42P10
  // (no_arbiter) PostgreSQL's planner raises, after every other error of the
  // statement.
  auto arbiter(const Table& t, const ast::Insert::OnConflict& oc) -> std::optional<std::uint32_t> {
    if (oc.columns.empty()) return logical::kAnyArbiter;
    std::set<std::uint32_t> target;
    for (const auto& name : oc.columns) target.insert(Binder::column(t, name, oc.pos)->id);
    auto same = [&](const auto& ids) { return std::set<std::uint32_t>(ids.begin(), ids.end()) == target; };
    if (t.row_id() == nullptr && same(t.pk_col_ids)) return t.id;
    std::vector<std::uint32_t> usable;
    if (oc.where) {
      std::uint32_t own = 0;
      for (const auto& c : *oc.where) params_in(c, own);
      Binder scratch{cat_, own};
      usable = scratch.usable_partial(t, scratch.where(t, *oc.where));
    }
    for (const auto& ix : t.indexes) {
      if (!ix.unique || (ix.partial() && !std::ranges::contains(usable, ix.id))) continue;
      if (std::ranges::any_of(ix.parts, &IndexPart::lower)) continue;  // an expression index: no column target infers it
      std::vector<std::uint32_t> cols;
      for (const auto& p : ix.parts) cols.push_back(p.col_id);
      if (same(cols)) return ix.id;
    }
    return std::nullopt;
  }
  static auto no_arbiter(const ast::Insert::OnConflict& oc) -> SqlError {
    return {"there is no unique or exclusion constraint matching the ON CONFLICT specification", oc.pos, kInvalidColumnReference};
  }

  // The table an UPDATE or DELETE writes; a view is refused (#678).
  auto updated_table(const ast::ObjectName& name, std::int32_t pos, std::string_view verb) const -> const Table* {
    auto at = lookup_name(name, cat_);
    if (cat_.table(at) == nullptr && cat_.view(at) != nullptr) {
      throw SqlError{"\"" + name.name + "\" is a view: UPDATE and DELETE through a view are not supported yet (#678)", pos,
                     kFeatureNotSupported};
    }
    return written_table(name, pos, verb);
  }

  // The table a write names: a system relation is one of information_schema's
  // views, which no statement writes, as PostgreSQL 17's 55000 says
  // (`verb`: "insert into", "update", "delete from").
  auto written_table(const ast::ObjectName& name, std::int32_t pos, std::string_view verb) const -> const Table* {
    const auto* t = table(name, pos);
    if (Table::system(t->id)) {
      throw SqlError{"cannot " + std::string{verb} + " view \"" + t->name + "\"", pos, kObjectNotInPrerequisiteState}.with_notes(
          "Views that do not select from a single table or view are not automatically updatable.", "");
    }
    return t;
  }

  // A table by name as written: a missing schema is a missing relation
  // (42P01), named as written, as PostgreSQL 17 names it.
  auto table(const ast::ObjectName& name, std::int32_t pos) const -> const Table* {
    auto at = lookup_name(name, cat_);
    const auto* t = cat_.table(at);
    if (t == nullptr && cat_.view(at) != nullptr) {
      throw SqlError{"\"" + name.name + "\" is a view, not a table", pos, kFeatureNotSupported};
    }
    if (t == nullptr) throw SqlError{"relation \"" + name.written() + "\" does not exist", pos, kUndefinedTable};
    return t;
  }

  static auto column(const Table& t, const std::string& name, std::int32_t pos) -> const Column* {
    const auto* c = t.column(name);
    if (c == nullptr) throw SqlError{"column \"" + name + "\" does not exist", pos, kUndefinedColumn};
    return c;
  }

  // A column reference of a one-table statement: qualified by that table's
  // name, or not at all.
  static auto column(const Table& t, const ast::Expr& e) -> const Column* {
    if (!e.table.empty() && e.table != t.name) {
      throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
    }
    return column(t, e.column, e.pos);
  }

  // The FROM items before the part of a FROM an ON reads, and the names
  // the statement gives them: what PostgreSQL names where the ON reads a
  // column only they have (column).
  struct Hidden {
    std::span<const Table* const> rels;
    std::span<const std::string> names;
  };

  // A column reference of a join: the relation whose name it carries, or,
  // unqualified, the column of that name among the join's columns
  // (JoinScope) of the relations in scope, a USING or NATURAL column one
  // column; a name more than one has is ambiguous (42702). A USING's alias
  // names that join's USING columns alone.
  //
  // `rels` is a prefix of the FROM items, or, for an ON in parentheses or
  // after a comma, the items of its own join, the FROM items before them
  // `hidden`: a name only those have is PostgreSQL's 42703 with its DETAIL.
  // Such a join has no USING (the parser refuses it), so its columns are
  // its relations'.
  auto column(std::span<const Table* const> rels, const ast::Expr& e, const Hidden& hidden = {}) const
      -> std::pair<std::uint32_t, const Column*> {
    const auto* level = hidden.rels.empty() ? joins_.level(rels.size()) : nullptr;
    if (level != nullptr) {
      auto at = [&](const JoinColumn& j) -> std::pair<std::uint32_t, const Column*> {
        auto side = std::ranges::find(rels, j.table);
        if (side == rels.end()) throw std::logic_error{"a join column of a relation out of scope"};
        return {static_cast<std::uint32_t>(side - rels.begin()), j.col};
      };
      for (const auto& alias : joins_.aliases) {
        if (alias.join >= rels.size() || e.table != alias.name) continue;
        auto it = std::ranges::find(alias.columns, e.column, &JoinColumn::name);
        if (it == alias.columns.end()) {
          throw SqlError{"column " + e.table + "." + e.column + " does not exist", e.pos, kUndefinedColumn};
        }
        return at(*it);
      }
      if (e.table.empty()) {
        auto named = [&](const JoinColumn& j) { return j.name == e.column; };
        auto n = std::ranges::count_if(*level, named);
        if (n > 1) throw SqlError{"column reference \"" + e.column + "\" is ambiguous", e.pos, kAmbiguousColumn};
        if (n == 1) return at(*std::ranges::find_if(*level, named));
      }
    }
    std::optional<std::pair<std::uint32_t, const Column*>> found;
    for (std::uint32_t side = 0; side < rels.size(); ++side) {
      if (!e.table.empty() && e.table != rels[side]->name) continue;
      const auto* c = rels[side]->column(e.column);
      if (c == nullptr) continue;
      if (found) throw SqlError{"column reference \"" + e.column + "\" is ambiguous", e.pos, kAmbiguousColumn};
      found = {side, c};
    }
    if (found) return *found;
    if (!e.table.empty() && std::ranges::none_of(rels, [&](const Table* t) { return t->name == e.table; })) {
      throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
    }
    SqlError missing{"column \"" + e.column + "\" does not exist", e.pos, kUndefinedColumn};
    std::vector<std::size_t> out_of_reach;
    for (std::size_t i = 0; e.table.empty() && i < hidden.rels.size(); ++i) {
      if (hidden.rels[i]->column(e.column) != nullptr) out_of_reach.push_back(i);
    }
    if (out_of_reach.size() == 1) {
      throw std::move(missing).with_notes("There is a column named \"" + e.column + "\" in table \"" +
                                              hidden.names[out_of_reach[0]] +
                                              "\", but it cannot be referenced from this part of the query.",
                                          "");
    }
    if (out_of_reach.size() > 1) {
      throw std::move(missing).with_notes("There are columns named \"" + e.column +
                                              "\", but they are in tables that cannot be referenced from this part of the query.",
                                          "Try using a table-qualified name.");
    }
    throw missing;
  }

  // Gives parameter $n+1 a type from one use with `col`, which sets its
  // physical type and its SQL type. Every use must agree on both, whatever
  // their order: a $n used with two SQL types that share a physical type
  // (DOUBLE PRECISION and REAL, INTEGER and BIGINT, DECIMALs of two scales)
  // would be read as two values. Refused, where PostgreSQL infers one type
  // from its first use (docs/frontend_design.md, *Known differences*). A
  // DECIMAL of scale 0 is a BIGINT here (compared_type): its integer is the
  // number itself. A compared or operand $n is range-checked before the plan
  // runs (param_sql): against its column's type without the modifier, and a
  // DECIMAL operand against 18 digits at its scale, so a sum stays inside
  // int64; one only assigned is checked by the row builder. `bare`: the $n
  // is a whole item of an assignment list (AssignmentList), not inside an
  // expression or a cast.
  void use_param(std::uint32_t n, PhysType t, std::int32_t pos, const Column& col, std::uint32_t table, Use use,
                 bool bare = false) {
    // A CHAR(n) compares without its trailing spaces: a parameter would need
    // them cut at run time, as a constant is cut here.
    if (col.sql.kind == SqlKind::Char && use != Use::Assigned) not_yet("a parameter compared with a CHAR(n) column", pos);
    if (col.sql.kind == SqlKind::Numeric && use != Use::Assigned) {
      refuse_numeric("a parameter compared or computed with a NUMERIC", pos);
    }
    // Past the count the constants' slots start from: the $n would read the
    // first constant's (param_count missed where the statement names it).
    if (params_.size() <= n) {
      throw std::logic_error{"binder: $" + std::to_string(n + 1) + " is not among the statement's parameters"};
    }
    auto& p = params_[n];
    if (n < fixed_params_ && p.first) {
      const auto& fixed = p.first->col->sql;
      // A fixed integer type used with an integer column of another width:
      // PostgreSQL's cross-type operator or assignment cast. Its value is
      // checked as its own type before the plan runs, as PostgreSQL's Bind
      // reads it as that type, however it is used.
      auto integral = [](SqlKind k) { return k == SqlKind::SmallInt || k == SqlKind::Integer || k == SqlKind::BigInt; };
      if (p.first->phys == t && integral(fixed.kind) && integral(col.sql.kind) && fixed.kind != col.sql.kind) {
        if (use != Use::Assigned) p.assigned_only = false;
        narrow(p, compared_type(fixed).range, table);
        return;
      }
      if (p.first->phys != t || compared_type(fixed).identity != compared_type(col.sql).identity) {
        fixed_misfit(n, fixed, col, use, pos);
      }
    }
    // PostgreSQL's code only for two comparisons. It types a $n by its first
    // use, which for UPDATE is a WHERE before the SET the layer binds first:
    // any other pair is its answer to a different statement, so 42601.
    auto clash = [&] {
      if (!p.first || p.first->use != Use::Compared || use != Use::Compared) return kSyntaxError;
      return type_refusal(p.first->col->sql, col.sql, false).value_or(kSyntaxError);
    };
    if (p.first && (p.first->phys != t || compared_type(p.first->col->sql).identity != compared_type(col.sql).identity)) {
      if (auto e = inconsistent_param(n, p, pos, col, bare)) throw std::move(*e);
    }
    if (p.first && p.first->phys != t) {
      throw SqlError{"parameter $" + std::to_string(n + 1) + " used as both " + type_name(p.first->phys) + " and " +
                         type_name(t),
                     pos, clash()};
    }
    if (p.first && compared_type(p.first->col->sql).identity != compared_type(col.sql).identity) {
      auto verb = [](Use u) {
        switch (u) {
          case Use::Compared: return "compared with ";
          case Use::Assigned: return "assigned to ";
          case Use::Operand: return "combined with ";
        }
        return "";
      };
      auto named = [](const Column& c) { return c.name + " (" + sql_type_name(c.sql) + ")"; };
      auto second = use == p.first->use ? named(col) : verb(use) + named(col);
      throw SqlError{"parameter $" + std::to_string(n + 1) + " is " + verb(p.first->use) + named(*p.first->col) + " and " +
                         second,
                     pos, clash()};
    }
    if (!p.first) {
      p.first = ParamUse::FirstUse{t, &col, use, bare, pos};
      p.list = list_;
    }
    if (!bare && list_ != 0 && p.list == list_) p.deduced = true;
    if (use == Use::Assigned) return;
    p.assigned_only = false;
    if (use != Use::Compared && col.sql.kind == SqlKind::Decimal) {
      narrow(p, SqlType{SqlKind::Decimal, 0, static_cast<std::uint8_t>(kMaxDecimalPrecision), col.sql.scale}, table);
    } else {
      narrow(p, compared_type(col.sql).range, table);
    }
  }

  // A $n whose fixed type (fix_params) does not fit its use with `col`. Where
  // PostgreSQL has no operator or assignment cast either, its SQLSTATE:
  // 42883, or 42804 for an assignment, in its words. Where it converts the
  // value (an integer compared with a DOUBLE PRECISION, any value assigned to
  // a string), the layer, which would have to convert it before the plan
  // runs, does not yet: 42601 (docs/frontend_design.md, *Fixed parameter
  // types*).
  // PostgreSQL's 42P08 for $n+1, used now with `col` and first by p.first,
  // or nullopt where PostgreSQL's outcome is not that. Within one list of
  // assigned values (an UPDATE's SET, a row of VALUES), PostgreSQL deduces
  // a $n's type from each use inside an expression as it analyses the
  // items, and only then coerces each bare $n item to its column, in
  // written order: a bare $n untyped when analysed whose column's type is
  // not the one deduced is 42P08 at that $n. Taken only where that is
  // certain: the first use a bare item of this list, the $n typed nowhere
  // PostgreSQL analyses first (an UPDATE's WHERE and RETURNING) nor
  // deduced earlier in the list, its base types differing (a modifier is
  // a later coercion); a second bare item with a deducing use still to
  // come stays the layer's 42601.
  [[nodiscard]] auto inconsistent_param(std::uint32_t n, const auto& p, std::int32_t pos, const Column& col, bool bare) const
      -> std::optional<SqlError> {
    if (list_ == 0 || p.list != list_ || !p.first || !p.first->bare || p.deduced || typed_before_.contains(n)) return std::nullopt;
    const auto was = pg_type_name(p.first->col->sql);
    const auto now = pg_type_name(col.sql);
    if (was == now) return std::nullopt;
    if (!bare) return param_mismatch(n, p.first->pos, now + " versus " + was);
    if (list_deducing_.contains(n)) return std::nullopt;
    return param_mismatch(n, pos, was + " versus " + now);
  }
  static auto param_mismatch(std::uint32_t n, std::int32_t pos, std::string detail) -> SqlError {
    return SqlError{"inconsistent types deduced for parameter $" + std::to_string(n + 1), pos, kAmbiguousParameter}.with_notes(
        std::move(detail), "");
  }

  [[noreturn]] static void fixed_misfit(std::uint32_t n, SqlType fixed, const Column& col, Use use, std::int32_t pos) {
    auto param = "parameter $" + std::to_string(n + 1) + " of type " + sql_type_name(fixed);
    auto assigned = use == Use::Assigned;
    auto refusal = type_refusal(fixed, col.sql, assigned);
    if (refusal && assigned) throw assignment_mismatch(col.name, sql_type_name(col.sql), sql_type_name(fixed), pos);
    auto with = (assigned ? " assigned to " : " used with ") + col.name + " (" + sql_type_name(col.sql) + ")";
    if (refusal) throw SqlError{param + " cannot be" + with, pos, *refusal};
    throw SqlError{param + with + " is not supported yet", pos};
  }

  // UPDATE's SET col = $n: $n is also checked before the plan runs, against
  // col's whole type, as PostgreSQL coerces it at bind and so refuses one
  // outside the type even when no row matches. An INSERT writes its row
  // whatever its parameters, and the row builder checks them in column
  // order, as PostgreSQL does.
  void check_assigned(std::uint32_t n, const Column& col, std::uint32_t table) { narrow(params_[n], col.sql, table); }

  // Whether the layer takes `fn` of a value of type `t`, and if not the SQLSTATE of the
  // refusal: 42883 where PostgreSQL has no such aggregate either, 42601 where
  // it has and the layer does not yet (SUM, AVG, MIN or MAX of a REAL, SUM or
  // AVG of a TIME column, which PostgreSQL takes as an interval).
  struct AggregateSupport {
    bool supported;
    SqlState sqlstate;
  };
  static auto aggregate_support(ast::Expr::Fn fn, SqlType t) -> AggregateSupport {
    using Fn = ast::Expr::Fn;
    if (fn == Fn::Count) return {true, kSyntaxError};
    // Its result is an array of the value's type: text[] or varchar[] alone.
    if (fn == Fn::ArrayAgg) return {t.kind == SqlKind::Text || t.kind == SqlKind::Varchar, kFeatureNotSupported};
    auto sum = fn == Fn::Sum || fn == Fn::Avg;
    switch (t.kind) {
      case SqlKind::SmallInt:
      case SqlKind::Integer:
      case SqlKind::BigInt:
      case SqlKind::Decimal: return {true, kSyntaxError};
      case SqlKind::Double: return {true, kSyntaxError};
      case SqlKind::Real: return {false, kSyntaxError};
      case SqlKind::Text:
      case SqlKind::Varchar:
      case SqlKind::Char:
      case SqlKind::Name: return {!sum, kUndefinedFunction};  // MIN and MAX bytewise (#904)
      case SqlKind::Boolean:
      case SqlKind::Bytea: return {false, kUndefinedFunction};
      case SqlKind::Timestamp:
      case SqlKind::TimestampTz:
      case SqlKind::Date:
      case SqlKind::TimeTz:
      case SqlKind::Enum: return {!sum, kUndefinedFunction};  // an enum's MIN and MAX by position
      case SqlKind::Time: return {!sum, kSyntaxError};
      case SqlKind::Numeric: return {false, kFeatureNotSupported};  // a column's text: refuse_numeric
      case SqlKind::Jsonb: return {false, kUndefinedFunction};       // PostgreSQL has no SUM, AVG, MIN or MAX of jsonb
      case SqlKind::TextArray: return {!sum, kUndefinedFunction};
      case SqlKind::TsVector:
      case SqlKind::TsQuery: return {false, kUndefinedFunction};
    }
    std::unreachable();
  }

  static constexpr auto aggregate_name(ast::Expr::Fn fn) -> std::string_view {
    switch (fn) {
      case ast::Expr::Fn::Count: return "COUNT";
      case ast::Expr::Fn::Sum: return "SUM";
      case ast::Expr::Fn::Min: return "MIN";
      case ast::Expr::Fn::Max: return "MAX";
      case ast::Expr::Fn::Avg: return "AVG";
      case ast::Expr::Fn::ArrayAgg: return "ARRAY_AGG";
    }
    std::unreachable();
  }

  // Its name as PostgreSQL's functions and their result columns have it.
  static auto aggregate_function(ast::Expr::Fn fn) -> std::string {
    std::string name{aggregate_name(fn)};
    std::ranges::transform(name, name.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    return name;
  }

  // An aggregate call's argument, bound as a select item's expression is
  // (plain_output): a column, or an expression of the FROM columns evaluated
  // per row. none for COUNT(*). An aggregate inside it is 42803, as
  // PostgreSQL refuses it. Of DISTINCT values any expression is taken, but
  // COUNT of one of CHAR type other than a column (0A000, as GROUP BY's):
  // CHAR's equality ignores trailing spaces, which an evaluated value's key
  // does not. An array_agg's is followed by its ORDER BY keys (array_agg_args).
  auto aggregate_args(const ast::Expr& e, const Resolve& resolve) -> std::vector<logical::Expr> {
    if (e.star) return {};
    const auto& a = e.args.at(0);
    std::function<const ast::Expr*(const ast::Expr&)> inner = [&](const ast::Expr& x) -> const ast::Expr* {
      if (x.kind == ast::Expr::Kind::Aggregate) return &x;
      for (const auto* side : {x.lhs.get(), x.rhs.get()}) {
        if (side == nullptr) continue;
        if (const auto* found = inner(*side)) return found;
      }
      for (const auto& arg : x.args) {
        if (const auto* found = inner(arg)) return found;
      }
      return nullptr;
    };
    for (const auto& x : e.args) {
      if (const auto* nested = inner(x)) throw SqlError{"aggregate function calls cannot be nested", nested->pos, kGroupingError};
    }
    // A $n nothing typed, or a NULL or quoted literal not under a cast, is of
    // unknown type: PostgreSQL finds no one SUM or AVG of unknown, and no type
    // for COUNT's $n (COUNT of such a literal counts it as text does).
    const auto untyped_param = a.kind == ast::Expr::Kind::Param && (params_.size() <= a.param || !params_[a.param].first);
    const auto untyped_literal =
        a.kind == ast::Expr::Kind::Literal && (a.literal.kind == ast::Literal::Kind::Null || a.literal.kind == ast::Literal::Kind::String);
    if (untyped_param || untyped_literal) {
      if (untyped_param && e.fn == ast::Expr::Fn::Count) {
        throw SqlError{"could not determine data type of parameter $" + std::to_string(a.param + 1), a.pos, kIndeterminateDatatype};
      }
      if (e.fn == ast::Expr::Fn::Sum || e.fn == ast::Expr::Fn::Avg || e.fn == ast::Expr::Fn::ArrayAgg) {
        throw SqlError{"function " + aggregate_function(e.fn) + "(unknown) is not unique", e.pos, kAmbiguousFunction};
      }
    }
    if (e.fn == ast::Expr::Fn::ArrayAgg) return array_agg_args(e, resolve);
    auto arg = plain_output(a, resolve).expr;
    if (!e.distinct || e.fn == ast::Expr::Fn::Min || e.fn == ast::Expr::Fn::Max || arg.kind == logical::Expr::Kind::Column) {
      return {std::move(arg)};
    }
    // SUM and AVG of one are PostgreSQL's 42883, raised by aggregate().
    if (arg.type.kind == SqlKind::Char && e.fn == ast::Expr::Fn::Count) {
      not_supported("COUNT of DISTINCT values of a CHAR expression other than a column", e.pos);
    }
    // Arguments written alike in one query are one bound copy, whose values
    // the plan then keys once for all the calls over it (a literal binds to
    // a parameter of its own each time it is written, so two bindings of
    // `a + 1` differ). One that draws random() is never shared: each call
    // draws its own values, as PostgreSQL shares no volatile aggregate.
    std::function<bool(const logical::Expr&)> draws = [&](const logical::Expr& x) {
      return x.kind == logical::Expr::Kind::Random || std::ranges::any_of(x.args, draws);
    };
    if (distinct_args_ != nullptr && !draws(arg)) {
      auto same_ref = [&](const ast::Expr& x, const ast::Expr& y) { return resolve(x) == resolve(y); };
      for (const auto& [written, bound] : *distinct_args_) {
        if (ast::same_expr(written, a, same_ref)) return {bound};
      }
      distinct_args_->emplace_back(ast::clone(a), arg);
    }
    return {std::move(arg)};
  }

  // array_agg's value and its ORDER BY keys, one per order written. The
  // elements of DISTINCT come sorted, as PostgreSQL gives them, so with no
  // ORDER BY the value is the key; one of other than the value is 42P10.
  auto array_agg_args(const ast::Expr& e, const Resolve& resolve) -> std::vector<logical::Expr> {
    auto same_ref = [&](const ast::Expr& x, const ast::Expr& y) { return resolve(x) == resolve(y); };
    std::vector<logical::Expr> out{plain_output(e.args[0], resolve).expr};
    for (const auto& key : std::span{e.args}.subspan(1)) {
      if (ast::same_expr(key, e.args[0], same_ref)) {
        out.push_back(out[0]);
        continue;
      }
      if (e.distinct) {
        throw SqlError{"in an aggregate with DISTINCT, ORDER BY expressions must appear in argument list", key.pos,
                       kInvalidColumnReference};
      }
      auto k = plain_output(key, resolve).expr;
      if (unordered(k.type.kind)) refuse_uncompared(k.type, "ARRAY_AGG ordered by", "value", key.pos);
      if (k.type.kind == SqlKind::Char && k.kind != logical::Expr::Kind::Column) {
        not_supported("ARRAY_AGG ordered by a CHAR expression other than a column", key.pos);
      }
      out.push_back(std::move(k));
    }
    if (e.distinct && out.size() == 1) out.push_back(out[0]);
    return out;
  }

  // MIN's or MAX's type of a CHAR(n) argument: PostgreSQL's bpchar of no
  // length, whose value is padded to the argument's n. Only a result column
  // pads it (physical::result_column); anywhere else that n is lost, so a
  // use that would print or measure it is refused.
  static auto unsized_char(SqlType t) -> bool { return t.kind == SqlKind::Char && t.length == 0; }

  // MIN's and MAX's result type: the argument's, but text for VARCHAR and
  // NAME (PostgreSQL has max(text), and none of those), and CHAR of no
  // length for a CHAR(n), as PostgreSQL's max(bpchar), and varchar[] for a
  // varchar(n)[].
  static auto min_max_type(SqlType t) -> SqlType {
    switch (t.kind) {
      case SqlKind::Varchar:
      case SqlKind::Name: return SqlType{SqlKind::Text};
      case SqlKind::Char: return SqlType{SqlKind::Char};
      case SqlKind::SmallInt:
      case SqlKind::Integer:
      case SqlKind::BigInt:
      case SqlKind::Real:
      case SqlKind::Double:
      case SqlKind::Decimal:
      case SqlKind::Boolean:
      case SqlKind::Text:
      case SqlKind::Bytea:
      case SqlKind::Timestamp:
      case SqlKind::TimestampTz:
      case SqlKind::Date:
      case SqlKind::Time:
      case SqlKind::TimeTz:
      case SqlKind::Numeric:
      case SqlKind::Jsonb:
      case SqlKind::Enum:
      case SqlKind::TsVector:
      case SqlKind::TsQuery: return t;
      case SqlKind::TextArray: return unmodified_array(t);
    }
    std::unreachable();
  }

  // An aggregate call of `arg`, or COUNT(*) with none: a column, or an
  // expression of columns, whose type decides the call's. SUM and AVG take
  // an integer, DECIMAL or DOUBLE PRECISION value, as PostgreSQL sums them
  // exactly; MIN and MAX those, the date and time types and the string
  // types (text, VARCHAR, NAME, CHAR(n)), compared bytewise. Of a REAL they
  // are later (docs/frontend_design.md, *Aggregates*).
  //
  // Its result as PostgreSQL names and types it: COUNT a bigint; SUM of a
  // SMALLINT or INTEGER a bigint, of a BIGINT or DECIMAL a numeric of no
  // declared precision (the total may take 19 digits), held at the
  // argument's scale; MIN and MAX of the argument's type except as
  // min_max_type gives; AVG a numeric of no declared precision, its scale
  // PostgreSQL's division's (the API computes it from the plan's sum and
  // count, docs/planner_design.md, *Aggregates*).
  static auto aggregate(std::vector<logical::Expr> args, const ast::Expr& e) -> logical::Output {
    using Fn = ast::Expr::Fn;
    auto agg = logical::expr(logical::Expr::Kind::Aggregate, SqlType{SqlKind::BigInt});
    // MIN and MAX of the distinct values are those of all of them.
    agg.distinct = e.distinct && e.fn != Fn::Min && e.fn != Fn::Max;
    switch (e.fn) {
      case Fn::Count: agg.fn = logical::Expr::Fn::Count; break;
      case Fn::Sum: agg.fn = logical::Expr::Fn::Sum; break;
      case Fn::Min: agg.fn = logical::Expr::Fn::Min; break;
      case Fn::Max: agg.fn = logical::Expr::Fn::Max; break;
      case Fn::Avg: agg.fn = logical::Expr::Fn::Avg; break;
      case Fn::ArrayAgg: agg.fn = logical::Expr::Fn::ArrayAgg; break;
    }
    if (args.empty()) return {std::move(agg), "count"};
    const auto t = args[0].type;
    const auto column = args[0].kind == logical::Expr::Kind::Column;
    if (t.kind == SqlKind::Numeric && (e.fn != Fn::Count || agg.distinct)) {
      refuse_numeric(std::string{aggregate_name(e.fn)} + (agg.distinct ? " of DISTINCT values" : "") + " of a NUMERIC", e.pos);
    }
    if (auto s = aggregate_support(e.fn, t); !s.supported) {
      if (s.sqlstate.view() == kUndefinedFunction.view()) {
        // PostgreSQL's own refusal: it has no such aggregate.
        throw SqlError{"function " + aggregate_function(e.fn) + "(" + pg_type_name(t) + ") does not exist", e.pos, kUndefinedFunction}.with_notes(
            "", "No function matches the given name and argument types. You might need to add explicit type casts.");
      }
      auto of = column ? " column" : " value";
      throw SqlError{std::string{aggregate_name(e.fn)} + " of a " + sql_type_name(t) + of + " is not supported", e.pos,
                     s.sqlstate};
    }
    // MIN or MAX of a CHAR(n) is PostgreSQL's bpchar of no length, its value
    // the stored one padded to n: a column's, whose n the result pads to
    // (logical::display_width). A CHAR-typed expression is not taken: that
    // its value never keeps trailing spaces is not checked (#904, open
    // question 9).
    if (t.kind == SqlKind::Char && !column) {
      not_supported(std::string{aggregate_name(e.fn)} + " of a CHAR expression other than a column", e.pos);
    }
    agg.args = std::move(args);
    switch (e.fn) {
      case Fn::Count: return {std::move(agg), "count"};
      case Fn::Sum:
        if (t.kind == SqlKind::Double) {
          agg.type = t;
        } else if (t.kind != SqlKind::SmallInt && t.kind != SqlKind::Integer) {
          agg.type = SqlType{SqlKind::Decimal, 0, 0, t.scale};
        }
        return {std::move(agg), "sum"};
      case Fn::Min: agg.type = min_max_type(t); return {std::move(agg), "min"};
      case Fn::Max: agg.type = min_max_type(t); return {std::move(agg), "max"};
      case Fn::Avg:
        agg.type = t.kind == SqlKind::Double ? t : SqlType{SqlKind::Numeric, 0, 0, t.scale};
        return {std::move(agg), "avg"};
      case Fn::ArrayAgg:
        agg.type = SqlType{SqlKind::TextArray, t.kind == SqlKind::Varchar ? kVarcharElements : 0};
        for (const auto& o : e.order) agg.order.push_back({o.desc, o.nulls_first});
        // DISTINCT's own order: ascending, NULLs last.
        if (agg.order.size() + 1 < agg.args.size()) agg.order.push_back({});
        return {std::move(agg), "array_agg"};
    }
    return {std::move(agg), ""};
  }

  // Where a value assigned to a column of a table stands.
  enum class Assigned : std::uint8_t {
    Values,  // an INSERT's VALUES, or an INSERT … SELECT's deferred item: any value expression of no column
    Set,     // UPDATE's or ON CONFLICT DO UPDATE's SET: any over the row as read
  };

  // A constant assigned to column `target`: out of the column's type, it is
  // refused here, before anything runs, as PostgreSQL's planner folds its
  // assignment cast.
  auto assigned_constant(const Constant& k, const Column& target) -> logical::Expr {
    auto v = coerce(k, target, true, "=");
    if (auto why = out_of_range(target.sql, v)) out_of_type(*why, k.pos, target.sql);
    return fixed(std::move(v), target.sql);
  }

  // A value assigned to column `target` of `t`, an expression's by
  // PostgreSQL 17's assignment cast (assignment).
  auto value(const Table& t, const ast::Expr& e, const Column& target, Assigned as) -> logical::Expr {
    auto want = target.type;
    // A number literal assigned to a NUMERIC: read as written, of any digits.
    if (target.sql.kind == SqlKind::Numeric && e.kind == ast::Expr::Kind::Literal &&
        (e.literal.kind == ast::Literal::Kind::Integer || e.literal.kind == ast::Literal::Kind::Number)) {
      return fixed(numeric_bytes(e.literal.text, e.pos), target.sql);
    }
    if (is_constant(e)) return assigned_constant(fold(e), target);
    // $n::T assigned to a column of type T binds as $n, as in a WHERE; to
    // one of another type, $n is T and its value is assigned.
    if (param_cast(e)) {
      if (const auto* uncast = uncast_param(&e, target)) {
        use_param(uncast->param, want, uncast->pos, target, t.id, Use::Assigned);
        return logical::param(uncast->param, target.sql);
      }
    }
    switch (e.kind) {
      case ast::Expr::Kind::Param:
        use_param(e.param, want, e.pos, target, t.id, Use::Assigned, true);
        return logical::param(e.param, target.sql);
      case ast::Expr::Kind::Clock: {
        auto d = clock_default(e.func, e.constant, target.sql, target.name, e.pos, true);
        return clock_reading(d, target);
      }
      case ast::Expr::Kind::Default:
        if (target.clock_default) return clock_reading(*target.clock_default, target);
        return fixed(default_as_text(target.sql, target.default_value), target.sql);
      case ast::Expr::Kind::Star: throw SqlError{"syntax error at or near \"*\"", e.pos};
      case ast::Expr::Kind::Aggregate:
      case ast::Expr::Kind::Column:
      case ast::Expr::Kind::Add:
      case ast::Expr::Kind::Sub:
      case ast::Expr::Kind::Mul:
      case ast::Expr::Kind::Div:
      case ast::Expr::Kind::Plus:
      case ast::Expr::Kind::Neg:
      case ast::Expr::Kind::Compare:
      case ast::Expr::Kind::IsNull:
      case ast::Expr::Kind::Not:
      case ast::Expr::Kind::And:
      case ast::Expr::Kind::Or:
      case ast::Expr::Kind::Cast:
      case ast::Expr::Kind::Subquery:
      case ast::Expr::Kind::Case:
      case ast::Expr::Kind::Coalesce:
      case ast::Expr::Kind::NullIf:
      case ast::Expr::Kind::Func:
      case ast::Expr::Kind::Const:
      case ast::Expr::Kind::Literal: break;
    }
    set_refusals(e, as);
    Resolve resolve = [&](const ast::Expr& x) -> std::pair<const Table*, const Column*> {
      if (as == Assigned::Values) throw no_column(t, x);
      return {&t, column(t, x)};
    };
    // Restored however the value's binding ends: a folding error it throws
    // is recorded and the statement's binding goes on (FoldedErrors).
    struct InSet {
      bool& flag;
      bool was;
      ~InSet() { flag = was; }
    } in_set{in_set_, std::exchange(in_set_, true)};
    return assignment(value(e, resolve), target, e.pos, as == Assigned::Set ? "SET" : "INSERT");
  }

  // What an assigned value may not hold, wherever in it: an aggregate (42803,
  // as PostgreSQL), a subquery (not wired to writes yet).
  static void set_refusals(const ast::Expr& e, Assigned as) {
    each_expression(e, [&](const ast::Expr& x) {
      if (x.kind == ast::Expr::Kind::Aggregate) {
        throw SqlError{std::string{"aggregate functions are not allowed in "} + (as == Assigned::Values ? "VALUES" : "UPDATE"), x.pos,
                       kGroupingError};
      }
      if (x.kind == ast::Expr::Kind::Subquery) not_yet("a subquery assigned to a column", x.pos);
    });
  }

  // A column named in VALUES, where there is no row: of the table written,
  // `t`, or of none, as PostgreSQL tells them apart.
  static auto no_column(const Table& t, const ast::Expr& e) -> SqlError {
    if (!e.table.empty()) {
      if (e.table != t.name) return {"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
      return SqlError{"invalid reference to FROM-clause entry for table \"" + t.name + "\"", e.pos, kUndefinedTable}.with_notes(
          "There is an entry for table \"" + t.name + "\", but it cannot be referenced from this part of the query.", "");
    }
    auto out = SqlError{"column \"" + e.column + "\" does not exist", e.pos, kUndefinedColumn};
    const auto* c = t.column(e.column);
    if (c == nullptr || c->hidden) return out;
    return std::move(out).with_notes(
        "There is a column named \"" + e.column + "\" in table \"" + t.name + "\", but it cannot be referenced from this part of the query.", "");
  }

  // A value v assigned to column c by PostgreSQL 17's assignment cast
  // (coerce_to_target_type, assignment context), as SET and INSERT … SELECT
  // assign it (docs/frontend_design.md, *Expressions in UPDATE … SET*):
  // v itself where the row builder stores it as it is (its own type; an
  // integer into another integer, a string into another string type, both
  // range- or length-checked as the row is built: 22003, 22001); a cast
  // (C1's) where the value changes (into or out of a float or a DECIMAL,
  // between date and time types, any type's text into a string column);
  // 42804 where PostgreSQL has no assignment cast. NUMERIC of no precision
  // other than into itself, and a float into a string, are not taken yet
  // (0A000), `statement` naming the assignment.
  auto assignment(logical::Expr v, const Column& c, std::int32_t pos, std::string_view statement) -> logical::Expr {
    const auto from = v.type;
    const auto to = c.sql;
    if (from == to) return v;
    auto value_into = [&] {
      const auto from_name = pg_type_name(from);
      const std::string article = from_name.find_first_of("aeiou") == 0 ? "an " : "a ";
      return std::string{statement} + " of " + article + from_name + " value into column \"" + c.name + "\" of type " +
             pg_type_name(to);
    };
    // Its elements checked against a varchar(n)[] by the row builder.
    if (from.kind == SqlKind::TextArray && to.kind == SqlKind::TextArray) return v;
    auto apart = [](SqlKind k) { return k == SqlKind::Numeric || k == SqlKind::Jsonb || is_search(k); };
    if (apart(from.kind) || apart(to.kind)) {
      if (from.kind == to.kind) return v;  // its text or its value, as it is stored
      if ((from.kind == SqlKind::Jsonb || is_search(from.kind)) && type_class(to.kind) == TypeClass::String) {
        return cast_node(std::move(v), text_for(to));
      }
      if (type_refusal(from, to, true)) throw assignment_mismatch(c.name, pg_type_name(to), pg_type_name(from), pos);
      refuse_numeric(value_into(), pos);
    }
    if (is_integer(from) && is_integer(to)) return v;
    if (type_class(to.kind) == TypeClass::String) {
      // A CHAR(n)'s value into another string type loses its trailing
      // spaces (C1's cast); every other string is stored as it is, a
      // CHAR(n) or VARCHAR(n) checked and cut by the row builder, a NAME
      // cut to 63 bytes.
      if (type_class(from.kind) == TypeClass::String) {
        if (from.kind == SqlKind::Char && to.kind != SqlKind::Char) return cast_node(std::move(v), text_for(to));
        return v;
      }
      if (is_float(from)) not_supported(value_into(), pos);  // its text is not float8out's yet
      return cast_node(std::move(v), text_for(to));
    }
    if (type_refusal(from, to, true) || cast_kind(from, to) == CastKind::None) {
      throw assignment_mismatch(c.name, pg_type_name(to), pg_type_name(from), pos);
    }
    return cast_node(std::move(v), to);
  }

  // An enum's label per row, as a value of string type `to`: one WHEN per
  // label, so a NULL is no label's and the CASE's NULL.
  auto enum_label_value(const logical::Expr& v, SqlType to) -> logical::Expr {
    auto out = logical::expr(logical::Expr::Kind::Case, to);
    const auto& labels = v.type.enum_type->labels;
    for (std::size_t i = 0; i < labels.size(); ++i) {
      out.args.push_back(logical::compare(logical::Op::Eq, v, logical::constant(static_cast<std::int64_t>(i), v.type)));
      out.args.push_back(fixed(bytes_of(labels[i]), to));
    }
    if (labels.empty()) return fixed(std::monostate{}, to);
    return out;
  }

  // The type a value's text is assigned to string column `to` through: a
  // NAME's own (a BOOLEAN's text is then boolout's, `t`), else TEXT, which
  // the row builder checks against a VARCHAR(n) or CHAR(n).
  static auto text_for(SqlType to) -> SqlType {
    return to.kind == SqlKind::Name ? SqlType{SqlKind::Name} : SqlType{SqlKind::Text};
  }

  // v cast to `to` by C1's cast, a node of its own. An enum's text is its
  // label, which only the binder knows: CASE v WHEN 0 THEN 'first' … END.
  // A string computed per row read as an enum is not built (0A000).
  auto cast_node(logical::Expr v, SqlType to) -> logical::Expr {
    if (v.type.kind == SqlKind::Enum && is_string(to)) return enum_label_value(std::move(v), to);
    if (to.kind == SqlKind::Enum) not_supported("a cast to " + pg_type_name(to) + " of a value computed per row", -1);
    auto out = logical::expr(logical::Expr::Kind::Cast, to);
    out.args.push_back(std::move(v));
    return strict_null(std::move(out));
  }

  auto where(const Table& t, const std::vector<ast::Compare>& in) -> std::vector<logical::Expr> {
    std::vector<logical::Expr> out;
    auto was = std::exchange(in_where_, true);
    Resolve resolve = [&](const ast::Expr& e) -> std::pair<const Table*, const Column*> { return {&t, column(t, e)}; };
    for (const auto* w : top_level(in)) out.push_back(predicate(*w, resolve));
    in_where_ = was;
    return out;
  }

  // WHERE CURRENT OF: `pk = $n` for each primary key column of `t`, the
  // parameters from `first` (zero-based) on. The hidden row id of a table
  // without a primary key has no name a statement can write, so the column
  // is resolved by the lambda, not by its name.
  auto current_of(const Table& t, std::uint32_t first, std::int32_t pos) -> std::vector<logical::Expr> {
    std::vector<logical::Expr> out;
    for (auto id : t.pk_col_ids) {
      const auto* col = t.column(id);
      ast::Compare w{ast::Compare::Op::Eq, ast::Expr{ast::Expr::Kind::Column, col->name, 0, nullptr, nullptr, pos},
                     ast::Expr{ast::Expr::Kind::Param, {}, first + bytecask::sql::narrow<std::uint32_t>(out.size()), nullptr, nullptr, pos},
                     pos};
      Resolve resolve = [&](const ast::Expr&) -> std::pair<const Table*, const Column*> { return {&t, col}; };
      out.push_back(predicate(w, resolve));
    }
    return out;
  }

  // The conjuncts, each AND among them (a BETWEEN's) taken apart, so a key
  // may take each comparison.
  static auto top_level(const std::vector<ast::Compare>& in) -> std::vector<const ast::Compare*> {
    std::vector<const ast::Compare*> out;
    std::function<void(const ast::Compare&)> add = [&](const ast::Compare& c) {
      if (c.kind != ast::Compare::Kind::And) {
        out.push_back(&c);
        return;
      }
      for (const auto& a : c.args) add(a);
    };
    for (const auto& c : in) add(c);
    return out;
  }

  // x LIKE pattern: x a TEXT, VARCHAR or NAME column or text expression, as
  // PostgreSQL's ~~ takes them, and a pattern of TEXT: a parameter or a
  // constant, as PostgreSQL types it, or a text expression; the escape a
  // backslash, ESCAPE's one character, or none for ESCAPE ''. A column
  // against a parameter or a constant is a predicate's leaf; anything else
  // is evaluated (docs/frontend_design.md, *Expressions in WHERE, ON and
  // HAVING*).
  auto like(const ast::Compare& w, const Resolve& resolve) -> logical::Expr {
    const auto* op = w.fold ? "~~*" : "~~";
    auto untyped = [&](const ast::Expr& x) { return x.kind == ast::Expr::Kind::Param || (is_constant(x) && fold(x).unknown); };
    // PostgreSQL's 42883 names an untyped operand unknown.
    auto no_like = [&] [[noreturn]] (SqlType text, const std::string& pattern) {
      if (text.kind == SqlKind::Bytea) not_yet(w.lhs.kind == ast::Expr::Kind::Column ? "LIKE of a BYTEA column" : "LIKE of a BYTEA value", w.pos);
      throw SqlError{"operator does not exist: " + (untyped(w.lhs) ? std::string{"unknown"} : pg_type_name(text)) + " " + op + " " + pattern,
                     w.pos, kUndefinedFunction};
    };
    logical::Expr text_value;
    std::uint32_t table = 0;
    std::string name = "?column?";
    if (w.lhs.kind == ast::Expr::Kind::Column) {
      auto [t, c] = resolve(w.lhs);
      table = t->id;
      name = c->name;
      text_value = logical::column_of(t->id, *c);
    } else {
      text_value = value(w.lhs, resolve, Peer{SqlType{SqlKind::Text}, nullptr, nullptr, Use::Compared});
    }
    if (!is_string(text_value.type)) {
      no_like(text_value.type, untyped(w.rhs) ? std::string{"unknown"} : pg_type_name(value(w.rhs, resolve).type));
    }
    synthetic_.push_back(Column{0, name, SqlType{SqlKind::Text}, PhysType::Bytes, true, {}});
    const auto& text = synthetic_.back();
    logical::Expr pattern;
    if (w.rhs.kind == ast::Expr::Kind::Param) {
      use_param(w.rhs.param, PhysType::Bytes, w.rhs.pos, text, table, Use::Compared);
      pattern = logical::param(w.rhs.param, text.sql);
    } else if (is_constant(w.rhs)) {
      pattern = fixed(coerce(fold(w.rhs), text, false, op), text.sql);
    } else {
      pattern = value(w.rhs, resolve);
      if (!is_string(pattern.type)) {
        throw SqlError{"operator does not exist: " + pg_type_name(text_value.type) + " " + op + " " + pg_type_name(pattern.type), w.pos,
                       kUndefinedFunction};
      }
    }
    std::int64_t escape = '\\';
    if (w.escape) {
      auto b = std::as_bytes(std::span{w.escape->data(), w.escape->size()});
      auto n = utf8_code_points(b);
      if (!n || *n > 1) throw SqlError{"invalid escape string", w.pos, kInvalidEscapeSequence};
      escape = -1;
      if (*n == 1) {
        auto lead = static_cast<unsigned char>((*w.escape)[0]);
        std::int64_t cp = w.escape->size() == 1 ? lead : lead & (0x7F >> w.escape->size());
        for (std::size_t k = 1; k < w.escape->size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>((*w.escape)[k]) & 0x3F);
        escape = cp;
      }
    }
    auto e = logical::expr(logical::Expr::Kind::Like, SqlType{SqlKind::Boolean});
    e.args.push_back(std::move(text_value));
    e.args.push_back(std::move(pattern));
    e.constant = escape;
    e.fold = w.fold;
    // ESCAPE $n: text, checked as an escape when the plan runs.
    if (w.escape_param) {
      use_param(*w.escape_param, PhysType::Bytes, w.pos, text, table, Use::Compared);
      e.args.push_back(logical::param(*w.escape_param, text.sql));
    }
    return e;
  }

  // What no WHERE or ON holds (docs/frontend_design.md, *Expressions in
  // WHERE, ON and HAVING*): an aggregate, PostgreSQL's 42803 naming the
  // clause, and random(), whose rows a replay cursor could not read again.
  // A subquery is a query of its own, checked when it is bound.
  static void filter_refusals(const ast::Compare& w) {
    each_expression(w, [&](const ast::Expr& e) {
      if (e.kind == ast::Expr::Kind::Aggregate) {
        throw SqlError{std::string{"aggregate functions are not allowed in "} + (w.on != 0 ? "JOIN conditions" : "WHERE"), e.pos,
                       kGroupingError};
      }
      if (is_random(e)) not_yet("random() in a WHERE, ON or HAVING", e.pos);
    });
  }

  // A conjunct: a comparison, or a predicate's tree, each comparison in it
  // bound as a WHERE's is, IS NULL and LIKE, or a BOOLEAN expression
  // standing alone (docs/frontend_design.md, *WHERE*). `top`: a conjunct of
  // the clause, not inside AND, OR or NOT, the only place a key's $n ± k
  // shape is made.
  auto predicate(const ast::Compare& w, const Resolve& resolve, bool top = true) -> logical::Expr {
    using K = ast::Compare::Kind;
    if (top && stored_in_.empty()) filter_refusals(w);
    auto tree = [&](logical::Expr::Kind kind) {
      auto e = logical::expr(kind, SqlType{SqlKind::Boolean});
      for (const auto& a : w.args) e.args.push_back(predicate(a, resolve, false));
      return e;
    };
    switch (w.kind) {
      case K::Compare: return compare(w, resolve, top);
      case K::IsNull: {
        auto e = logical::expr(logical::Expr::Kind::IsNull, SqlType{SqlKind::Boolean});
        if (w.lhs.kind == ast::Expr::Kind::Column) {
          auto [t, c] = resolve(w.lhs);
          e.args.push_back(logical::column_of(t->id, *c));
        } else if (w.lhs.kind == ast::Expr::Kind::Param) {
          // PostgreSQL's: IS NULL gives an untyped $n no type.
          throw SqlError{"could not determine data type of parameter $" + std::to_string(w.lhs.param + 1), w.lhs.pos,
                         kIndeterminateDatatype};
        } else {
          e.args.push_back(value(w.lhs, resolve));
        }
        return e;
      }
      case K::Like: return like(w, resolve);
      case K::Exists: {
        auto s = subquery(*w.subquery, logical::Subquery::Kind::Exists, w.pos);
        auto e = logical::expr(logical::Expr::Kind::Truth, SqlType{SqlKind::Boolean});
        e.args.push_back(logical::param(s.param, SqlType{SqlKind::Boolean}));
        return e;
      }
      case K::Quantified:
        if (w.lhs.kind != ast::Expr::Kind::Column) not_yet("IN, ANY or ALL of a subquery of other than a column", w.pos);
        return quantified(w.lhs, w.quantified, w.all, *w.subquery, w.pos, false, resolve);
      case K::And: return tree(logical::Expr::Kind::And);
      case K::Or: return tree(logical::Expr::Kind::Or);
      case K::Not:
        if (null_constant(w.args[0])) not_yet("NULL under NOT in a predicate", w.pos);
        return tree(logical::Expr::Kind::Not);
      // TRUE or FALSE. A NULL is never true, so as a filter it is FALSE
      // wherever no NOT is above it.
      case K::Const: return logical::constant(w.truth.value_or(false) ? 1 : 0, SqlType{SqlKind::Boolean});
      // A BOOLEAN standing alone; a $n is one, as PostgreSQL types it.
      case K::Value: {
        if (is_array_any(w.lhs) && array_as_rows(w.lhs, resolve)) {
          return quantified(w.lhs.args[0], w.lhs.cmp, w.lhs.func == "all", array_rows(w.lhs.args[1]), w.lhs.pos, true, resolve);
        }
        auto v = value(w.lhs, resolve, Peer{SqlType{SqlKind::Boolean}, nullptr, nullptr, Use::Compared});
        if (v.type.kind != SqlKind::Boolean) {
          throw SqlError{"argument of " + w.arg_of + " must be type boolean, not type " + pg_type_name(v.type), leftmost(w.lhs),
                         kDatatypeMismatch};
        }
        return v;
      }
    }
    std::unreachable();
  }

  // Column `col` op ANY or ALL of q's rows, or of their elements (any_of).
  auto quantified(const ast::Expr& col, ast::ValueCompare op, bool all, const ast::Select& q, std::int32_t pos, bool elements,
                  const Resolve& resolve) -> logical::Expr {
    auto [t, c] = resolve(col);
    auto x = logical::column_of(t->id, *c);
    if (!all) return any_of(x, *c, op, q, pos, elements);
    std::vector<logical::Expr> one;
    one.push_back(any_of(x, *c, negation(op), q, pos, elements));
    return logical::predicate_of(logical::Expr::Kind::Not, std::move(one));
  }

  // Whether predicate c holds a NULL constant.
  static auto null_constant(const ast::Compare& c) -> bool {
    if (c.kind == ast::Compare::Kind::Const) return !c.truth.has_value();
    return std::ranges::any_of(c.args, [](const ast::Compare& a) { return null_constant(a); });
  }

  // A comparison's operand other than a column: a parameter, or $n ± an
  // integer literal.
  static auto operand(const ast::Expr& e) -> bool {
    using K = ast::Expr::Kind;
    if (e.kind == K::Param) return true;
    return (e.kind == K::Add || e.kind == K::Sub) && e.lhs->kind == K::Param && e.rhs->kind == K::Const;
  }

  static auto param_cast(const ast::Expr& e) -> bool {
    return e.kind == ast::Expr::Kind::Cast && e.rhs->kind == ast::Expr::Kind::Param;
  }

  // CAST($n AS T) beside a column of type T is $n: PostgreSQL types an
  // untyped $n by its cast, and a cast of a value to its own type changes
  // nothing. Null for a cast to another type, or to DECIMAL, VARCHAR(n) or
  // CHAR(n), whose casts round, cut or pad to the modifier: the comparison
  // is the select list's (compared_values).
  static auto uncast_param(const ast::Expr* e, const Column& c) -> const ast::Expr* {
    if (!param_cast(*e)) return e;
    if (c.sql.kind == SqlKind::Numeric && e->cast_type == "numeric" && e->cast_typmods.empty()) return e->rhs.get();
    if (modified_cast(*e)) return nullptr;
    const auto type = cast_type(*e);
    if (type.kind != c.sql.kind) return nullptr;
    // text[] and varchar[] are two types of one kind.
    if (type.kind == SqlKind::TextArray && unmodified_array(type) != unmodified_array(c.sql)) return nullptr;
    return e->rhs.get();
  }

  // A cast to DECIMAL, VARCHAR(n), CHAR(n) or VARCHAR(n)[], which rounds,
  // cuts or pads to the modifier: a parameter cast to one is not taken yet.
  static auto modified_cast(const ast::Expr& e) -> bool {
    return e.cast_type == "numeric" || e.cast_type == "bpchar" ||
           (e.cast_type.starts_with("varchar") && !e.cast_typmods.empty());
  }

  static auto cast_type(const ast::Expr& e) -> SqlType {
    return cast_sql_type(e);
  }

  // A WHERE or ON comparison of any operands, as the select list binds one
  // (comparison_value): a filter evaluated on each row, never a key bound
  // (docs/frontend_design.md, *Expressions in WHERE, ON and HAVING*). Of
  // constants only, folded.
  auto compared_values(const ast::Compare& w, const Resolve& resolve) -> logical::Expr {
    if (is_constant(w.lhs) && is_constant(w.rhs)) {
      ast::Expr e{ast::Expr::Kind::Compare, {}, 0, nullptr, nullptr, w.pos};
      e.cmp = value_compare_of(w.op);
      e.lhs = std::make_unique<ast::Expr>(ast::clone(w.lhs));
      e.rhs = std::make_unique<ast::Expr>(ast::clone(w.rhs));
      return value(e, resolve);
    }
    return compare_values(w.lhs, w.rhs, w.op, written_op(w, w.op), w.pos, resolve);
  }

  static auto value_compare_of(ast::Compare::Op op) -> ast::ValueCompare {
    switch (op) {
      case ast::Compare::Op::Eq: return ast::ValueCompare::Eq;
      case ast::Compare::Op::Lt: return ast::ValueCompare::Lt;
      case ast::Compare::Op::Le: return ast::ValueCompare::Le;
      case ast::Compare::Op::Gt: return ast::ValueCompare::Gt;
      case ast::Compare::Op::Ge: return ast::ValueCompare::Ge;
    }
    return ast::ValueCompare::Eq;
  }

  // One WHERE conjunct as column <op> operand, the column resolved by
  // `resolve`. In $n ± k, $n and the sum are INTEGERs, as PostgreSQL types
  // an unknown $n beside an integer literal; the column compared with them
  // is an INTEGER, so the sum is compared as one, and k must fit one; a
  // conjunct of the clause only (`top`). Every other comparison, a shape
  // below refusing it, is the select list's (compared_values).
  auto compare(const ast::Compare& w, const Resolve& resolve, bool top) -> logical::Expr {
    const auto* col = &w.lhs;
    const auto* rhs = &w.rhs;
    auto op = w.op;
    if ((operand(*col) || param_cast(*col) || is_constant(*col) || col->kind == ast::Expr::Kind::Subquery ||
         col->kind == ast::Expr::Kind::Clock) &&
        rhs->kind == ast::Expr::Kind::Column) {
      std::swap(col, rhs);
      op = mirrored(op);
    }
    // In a correlated subquery, its column against a column of the query
    // around it: the outer one is a parameter the outer row sets
    // (correlation). Checked as two columns are, in the order written.
    if (correlating_ && col->kind == ast::Expr::Kind::Column && rhs->kind == ast::Expr::Kind::Column) {
      const auto& q = *correlating_->query;
      auto lo = outer_ref(q, correlating_->outer, *col);
      if (lo || outer_ref(q, correlating_->outer, *rhs)) {
        const auto* outer_table = correlating_->outer[0];
        auto type_of = [&](const ast::Expr& e, bool is_outer) {
          return is_outer ? column(*outer_table, e)->sql : resolve(e).second->sql;
        };
        no_operator(type_of(*col, lo), written_op(w, op), type_of(*rhs, !lo), w.pos);
        if (lo) {
          std::swap(col, rhs);
          op = mirrored(op);
        }
        auto [t, c] = resolve(*col);
        return comparison(op, logical::column_of(t->id, *c), outer_param(*rhs, *c, w.pos), w.pos);
      }
    }
    if (col->kind == ast::Expr::Kind::Column && param_cast(*rhs)) {
      rhs = uncast_param(rhs, *resolve(*col).second);
      if (rhs == nullptr) return compared_values(w, resolve);
    }
    // A column of one relation against a column of another, inside AND, OR or
    // NOT: <> is NOT =. Two columns of one relation: a filter of its rows.
    if (col->kind == ast::Expr::Kind::Column && rhs->kind == ast::Expr::Kind::Column) {
      auto [lt, lc] = resolve(*col);
      auto [rt, rc] = resolve(*rhs);
      // A CHAR(n) with a VARCHAR compares as bpchar, a filter of values.
      if (bpchar_pair(lc->sql, rc->sql)) return compared_values(w, resolve);
      if (lt->id != rt->id) return joined_compare(op, written_op(w, op), lt->id, *lc, rt->id, *rc, w.pos);
      return columns_compare(w, op, lt->id, *lc, *rc);
    }
    // A scalar subquery: its value, a parameter it sets before the plan runs.
    if (col->kind == ast::Expr::Kind::Column && rhs->kind == ast::Expr::Kind::Subquery && !rhs->exists) {
      auto [t, c] = resolve(*col);
      auto s = subquery(*rhs->subquery, logical::Subquery::Kind::Value, rhs->pos);
      comparable(s.type, *c, written_op(w, op), rhs->pos);
      return comparison(op, logical::column_of(t->id, *c), logical::param(s.param, subquery_param_type(s.type, *c)), w.pos);
    }
    // The clock: the statement's reading, filled in on each run.
    if (col->kind == ast::Expr::Kind::Column && rhs->kind == ast::Expr::Kind::Clock) {
      auto [t, c] = resolve(*col);
      return comparison(op, logical::column_of(t->id, *c), compared_clock(*rhs, *c, w.lhs.kind == ast::Expr::Kind::Clock, w), w.pos);
    }
    // A constant: folded to the column's type, where it holds it exactly.
    // A TEXT constant (of ||, lower(), a cast) beside a CHAR(n) column is
    // not: PostgreSQL casts the column to text, so trailing spaces count
    // (`ch = 'ab ' || ''` is false of 'ab'), as the select list compares.
    // A VARCHAR one (the layer folds it as TEXT) is cast to the column's
    // type, as here.
    if (col->kind == ast::Expr::Kind::Column && is_constant(*rhs)) {
      auto [t, c] = resolve(*col);
      auto k = fold(*rhs);
      auto varchar = rhs->kind == ast::Expr::Kind::Cast && rhs->cast_type == "varchar";
      if (c->sql.kind == SqlKind::Char && !k.unknown && k.type.kind == SqlKind::Text && !varchar) return compared_values(w, resolve);
      auto v = coerce(k, *c, false, written_op(w, op));
      return comparison(op, logical::column_of(t->id, *c), fixed(std::move(v), c->sql), w.pos);
    }
    // CURRENT_DATE compared with other than a column is not taken yet; the
    // rest of the clock is a value as in a select list.
    if ((col->kind == ast::Expr::Kind::Clock && col->func == "current_date") ||
        (rhs->kind == ast::Expr::Kind::Clock && rhs->func == "current_date")) {
      not_yet("comparing the time with a constant, a parameter or the time", w.pos);
    }
    if (col->kind != ast::Expr::Kind::Column || !operand(*rhs)) return compared_values(w, resolve);
    auto [t, c] = resolve(*col);
    auto table = t->id;
    if (rhs->kind == ast::Expr::Kind::Param) {
      use_param(rhs->param, c->type, rhs->pos, *c, table, Use::Compared);
      return comparison(op, logical::column_of(table, *c), logical::param(rhs->param, c->sql), w.pos);
    }
    // $n ± k as the key takes it: beside an INTEGER column, k an INTEGER.
    auto k = rhs->rhs->constant;
    if (!top || c->sql.kind != SqlKind::Integer || !std::in_range<std::int32_t>(k)) return compared_values(w, resolve);
    use_param(rhs->lhs->param, c->type, rhs->lhs->pos, *c, table, Use::Compared);
    auto kind = rhs->kind == ast::Expr::Kind::Add ? logical::Expr::Kind::Add : logical::Expr::Kind::Sub;
    auto operand = logical::binary(kind, logical::param(rhs->lhs->param, c->sql), logical::constant(k, c->sql), c->sql);
    return comparison(op, logical::column_of(table, *c), std::move(operand), w.pos);
  }

  // The clock compared with column `c`: its reading as a parameter of the
  // column's type, which the API fills on each run, as a select list's. A
  // date with a date, a time with a time, either timestamp with either, a
  // time with time zone with CURRENT_TIME or LOCALTIME: the session's time
  // zone is UTC, so the instant is the local time. A date with a timestamp
  // compares the date's midnight, and a time with CURRENT_TIME the time as
  // a time with time zone, which the layer does not compute yet; any other
  // pair has no operator in PostgreSQL (42883), named in the order written.
  auto compared_clock(const ast::Expr& clock, const Column& c, bool clock_first, const ast::Compare& w) -> logical::Expr {
    using F = ClockDefault::Fn;
    auto fn = clock_fn(clock.func, clock.pos);
    // A session function's NAME with a string column: compared as text.
    if (is_session_fn(fn) && holds_string(c.sql)) return clock_reading(ClockDefault{fn, 0}, c);
    auto stamp = [](SqlKind k) { return k == SqlKind::Timestamp || k == SqlKind::TimestampTz; };
    auto clock_stamp = fn == F::CurrentTimestamp || fn == F::LocalTimestamp;
    auto same = (c.sql.kind == SqlKind::Date && fn == F::CurrentDate) || (c.sql.kind == SqlKind::Time && fn == F::LocalTime) ||
                (stamp(c.sql.kind) && clock_stamp) ||
                (c.sql.kind == SqlKind::TimeTz && (fn == F::CurrentTime || fn == F::LocalTime));
    if (same) {
      auto precision = static_cast<std::uint8_t>(clock.constant < 0 || clock.constant > 6 ? 6 : clock.constant);
      return clock_reading(ClockDefault{fn, precision}, c);
    }
    auto ct = clock_type(fn);
    if ((c.sql.kind == SqlKind::Date && clock_stamp) || (stamp(c.sql.kind) && fn == F::CurrentDate) ||
        (c.sql.kind == SqlKind::Time && fn == F::CurrentTime)) {
      not_yet("comparing " + c.name + " (" + sql_type_name(c.sql) + ") with the clock's " + pg_type_name(ct), w.pos);
    }
    auto l = clock_first ? pg_type_name(ct) : pg_type_name(c.sql);
    auto r = clock_first ? pg_type_name(c.sql) : pg_type_name(ct);
    throw SqlError{"operator does not exist: " + l + " " + std::string{written_op(w, w.op)} + " " + r, w.pos, kUndefinedFunction};
  }

  // `op` as the statement wrote it, for an error: the parser writes <> as
  // NOT (=), and PostgreSQL names <>.
  static auto written_op(const ast::Compare& w, ast::Compare::Op op) -> std::string_view {
    return w.ne && op == ast::Compare::Op::Eq ? "<>" : op_text(op);
  }

  static constexpr auto op_text(ast::Compare::Op op) -> std::string_view {
    switch (op) {
      case ast::Compare::Op::Eq: return "=";
      case ast::Compare::Op::Lt: return "<";
      case ast::Compare::Op::Le: return "<=";
      case ast::Compare::Op::Gt: return ">";
      case ast::Compare::Op::Ge: return ">=";
    }
    return "=";
  }

  // $1 < x is x > $1.
  static auto mirrored(ast::Compare::Op op) -> ast::Compare::Op {
    switch (op) {
      case ast::Compare::Op::Lt: return ast::Compare::Op::Gt;
      case ast::Compare::Op::Le: return ast::Compare::Op::Ge;
      case ast::Compare::Op::Gt: return ast::Compare::Op::Lt;
      case ast::Compare::Op::Ge: return ast::Compare::Op::Le;
      case ast::Compare::Op::Eq: return op;
    }
    return op;
  }

  // The conjuncts of one clause of a join: the WHERE's (`join` 0) or the ON
  // of from[join], each a comparison of a column of one relation with a
  // parameter, or of columns of two relations, in the order written. An ON
  // sees the relations of its own join, up to from[join] and from
  // from[on_from] (ast::Compare::on_from); one it names later is 42P01, a
  // name of one before it 42P01 (the parser's) or 42703. `written` names
  // each relation as the statement does.
  auto conjuncts(std::span<const Table* const> rels, std::span<const std::string> written,
                 const std::vector<ast::Compare>& in, std::uint32_t join) -> std::vector<logical::Expr> {
    std::vector<logical::Expr> out;
    for (const auto* c : top_level(in)) {
      const auto& w = *c;
      if (w.on != join) continue;
      auto end = join == 0 ? rels.size() : std::min<std::size_t>(join + 1, rels.size());
      auto first = std::min<std::size_t>(w.on_from, end);
      auto visible = rels.subspan(first, end - first);
      Hidden hidden{rels.first(first), written.first(first)};
      Resolve resolve = [&](const ast::Expr& e) -> std::pair<const Table*, const Column*> {
        auto [side, col] = column(visible, e, hidden);
        return {visible[side], col};
      };
      // A CHAR(n) with a VARCHAR compares as bpchar, a filter of values
      // (compare), never a key.
      if (w.kind == ast::Compare::Kind::Compare && w.lhs.kind == ast::Expr::Kind::Column &&
          w.rhs.kind == ast::Expr::Kind::Column && !bpchar_pair(resolve(w.lhs).second->sql, resolve(w.rhs).second->sql)) {
        out.push_back(join_on(visible, w, hidden));
        continue;
      }
      out.push_back(predicate(w, resolve));
    }
    return out;
  }

  // A column of one relation compared with a column of another, of one SQL
  // type, by any of the operators; two columns of one relation, a filter of
  // its rows (columns_compare).
  auto join_on(std::span<const Table* const> rels, const ast::Compare& w, const Hidden& hidden = {}) const -> logical::Expr {
    auto [ls, lc] = column(rels, w.lhs, hidden);
    auto [rs, rc] = column(rels, w.rhs, hidden);
    if (ls == rs) return columns_compare(w, w.op, rels[ls]->id, *lc, *rc);
    return joined_compare(w.op, written_op(w, w.op), rels[ls]->id, *lc, rels[rs]->id, *rc, w.pos);
  }

  // t.lc <op> t.rc, two columns of one table: a filter of its rows, never a
  // key bound. Of one compared type (compared_type: VARCHAR or CHAR(n) with
  // TEXT, a DECIMAL of scale 0 with a BIGINT), two integers, two floats, or an
  // integer with a float, which compares as float8, as PostgreSQL casts the
  // integer. Two DECIMALs of different scales, or a DECIMAL with another
  // number, are not supported yet: the comparison does not rescale. Nor is
  // a date with a timestamp. A CHAR(n) with a VARCHAR never comes here: it
  // compares as bpchar, a filter of values (compared_values). A
  // pair PostgreSQL has no operator for is 42883, named in the order written.
  static auto columns_compare(const ast::Compare& w, ast::Compare::Op op, std::uint32_t table, const Column& lc,
                              const Column& rc) -> logical::Expr {
    auto integral = [](SqlType t) { return is_integer(compared_type(t).identity); };
    auto floating = [](SqlType t) { return t.kind == SqlKind::Real || t.kind == SqlKind::Double; };
    auto number = [&](SqlType t) { return integral(t) || floating(t); };
    auto a = lc.sql;
    auto b = rc.sql;
    if (uncompared(a.kind) || uncompared(b.kind)) {
      no_operator(a, written_op(w, op), b, w.pos);
      numeric_compared(a, b, w.pos);
    }
    if ((compared_type(a).identity == compared_type(b).identity && !bpchar_pair(a, b)) || (number(a) && number(b))) {
      return comparison(op, logical::column_of(table, lc), logical::column_of(table, rc), w.pos);
    }
    no_operator(a, written_op(w, op), b, w.pos);
    numeric_compared(a, b, w.pos);
    not_yet("comparing " + lc.name + " (" + sql_type_name(a) + ") with " + rc.name + " (" + sql_type_name(b) + ")", w.pos);
  }

  // Throws PostgreSQL's 42883 when it has no operator comparing a with b:
  // types of two classes, or a TIME or TIME WITH TIME ZONE with a date or a
  // timestamp. Columns of one class that the layer does not compare yet are
  // the caller's to refuse.
  static void no_operator(SqlType a, std::string_view written, SqlType b, std::int32_t pos) {
    auto time = [](SqlType t) { return t.kind == SqlKind::Time || t.kind == SqlKind::TimeTz; };
    if (!type_refusal(a, b, false) && time(a) == time(b)) return;
    throw SqlError{"operator does not exist: " + pg_type_name(a) + " " + std::string{written} + " " + pg_type_name(b), pos,
                   kUndefinedFunction};
  }

  // Arithmetic of a NUMERIC with a number: not yet (refuse_numeric). With
  // another class PostgreSQL has no operator, 42883, the caller's.
  static void numeric_computed(SqlType a, SqlType b, std::int32_t pos) {
    if ((a.kind == SqlKind::Numeric || b.kind == SqlKind::Numeric) && type_class(a.kind) == type_class(b.kind)) {
      refuse_numeric("arithmetic of a NUMERIC", pos);
    }
  }

  // A NUMERIC compared: not yet (refuse_numeric), once PostgreSQL has the
  // operator (no_operator before it).
  static void numeric_compared(SqlType a, SqlType b, std::int32_t pos) {
    for (auto t : {a, b}) {
      if (uncompared(t.kind)) refuse_uncompared(t, "a comparison of", "column", pos);
    }
  }

  // A CHAR(n) with a VARCHAR: PostgreSQL compares the two as bpchar, the
  // trailing spaces of both ignored, where the layer would compare the
  // VARCHAR's bytes with the spaces kept.
  static auto bpchar_pair(SqlType a, SqlType b) -> bool {
    return (a.kind == SqlKind::Char && b.kind == SqlKind::Varchar) || (a.kind == SqlKind::Varchar && b.kind == SqlKind::Char);
  }

  // l.lc <op> r.rc, columns of one SQL type: a pair PostgreSQL has no
  // operator for is its 42883 (no_operator, the operator as written); two
  // of different types it does compare are refused (docs/frontend_design.md,
  // *Known differences*, #823), and a CHAR(n) with a VARCHAR (bpchar_pair),
  // which only USING and NATURAL bring here, is not supported yet.
  static auto joined_compare(ast::Compare::Op op, std::string_view written, std::uint32_t l, const Column& lc,
                             std::uint32_t r, const Column& rc, std::int32_t pos) -> logical::Expr {
    no_operator(lc.sql, written, rc.sql, pos);
    numeric_compared(lc.sql, rc.sql, pos);
    if (bpchar_pair(lc.sql, rc.sql)) {
      not_yet("comparing " + lc.name + " (" + sql_type_name(lc.sql) + ") with " + rc.name + " (" + sql_type_name(rc.sql) + ")", pos);
    }
    if (compared_type(lc.sql).identity != compared_type(rc.sql).identity) {
      throw SqlError{"comparing " + lc.name + " (" + sql_type_name(lc.sql) + ") with " + rc.name + " (" +
                         sql_type_name(rc.sql) + ") is not supported: a join compares columns of one type",
                     pos};
    }
    return comparison(op, logical::column_of(l, lc), logical::column_of(r, rc), pos);
  }

  // The join of a query's FROM items, left-deep: the columns of each
  // prefix of two or more of them, in PostgreSQL's order. A join's USING or
  // NATURAL columns come first, each once and named alone, then its left
  // side's other columns, then its right table's. A USING column is its
  // left side's, equal to the right's in every pair or the right's NULL
  // where a LEFT JOIN extends; the right's for a RIGHT JOIN, whose right
  // table is the one it keeps. Each USING ... AS alias, with the
  // FROM item it is on, names that join's USING columns.
  struct JoinColumn {
    std::string name;
    const Table* table;
    const Column* col;
  };
  struct JoinScope {
    std::vector<std::vector<JoinColumn>> levels;  // [k]: the join of the first k + 2 relations
    struct Alias {
      std::string name;
      std::size_t join;
      std::vector<JoinColumn> columns;
    };
    std::vector<Alias> aliases;

    // The columns of the join of the first `n` relations, or null for one relation.
    [[nodiscard]] auto level(std::size_t n) const -> const std::vector<JoinColumn>* {
      return n >= 2 && n - 2 < levels.size() ? &levels[n - 2] : nullptr;
    }
  };

  // Binds the join of `rels`, the FROM items of `s` in their order, into
  // joins_, and returns, for each join k, the equality of each of its USING
  // or NATURAL columns, in order: the left side's column = the right
  // table's. NATURAL's are every name of the left side's columns the right
  // table has, in the left side's order. A USING name must be named once
  // (42701) and be one column of the left side (42702, 42703) and one of
  // the right table (42703), as in PostgreSQL.
  auto join_scope(std::span<const Table* const> rels, const ast::Select& s) -> std::vector<std::vector<logical::Expr>> {
    joins_ = {};
    std::vector<std::vector<logical::Expr>> equal(rels.size());
    std::vector<JoinColumn> left;
    auto columns_of = [](const Table& t, std::vector<JoinColumn>& into, const std::vector<std::string>& except) {
      for (const auto& c : t.columns) {
        if (!c.hidden && !std::ranges::contains(except, c.name)) into.push_back({c.name, &t, &c});
      }
    };
    columns_of(*rels[0], left, {});
    for (std::size_t k = 1; k < rels.size(); ++k) {
      const auto& item = s.from[k];
      const auto& right = *rels[k];
      auto names = item.using_columns;
      if (item.natural) {
        for (const auto& c : left) {
          if (right.column(c.name) != nullptr) names.push_back(c.name);
        }
      }
      std::vector<JoinColumn> next;
      for (auto i = names.begin(); i != names.end(); ++i) {
        const auto& name = *i;
        if (std::find(names.begin(), i, name) != i) {
          throw SqlError{"column name \"" + name + "\" appears more than once in USING clause", item.pos, kDuplicateColumn};
        }
        auto n = std::ranges::count(left, name, &JoinColumn::name);
        if (n > 1) {
          throw SqlError{"common column name \"" + name + "\" appears more than once in left table", item.pos, kAmbiguousColumn};
        }
        if (n == 0) {
          throw SqlError{"column \"" + name + "\" specified in USING clause does not exist in left table", item.pos,
                         kUndefinedColumn};
        }
        const auto* rc = right.column(name);
        if (rc == nullptr) {
          throw SqlError{"column \"" + name + "\" specified in USING clause does not exist in right table", item.pos,
                         kUndefinedColumn};
        }
        const auto& lc = *std::ranges::find(left, name, &JoinColumn::name);
        equal[k].push_back(joined_compare(ast::Compare::Op::Eq, "=", lc.table->id, *lc.col, right.id, *rc, item.pos));
        next.push_back(item.kind == ast::JoinKind::Right ? JoinColumn{name, &right, rc} : lc);
      }
      if (!item.using_alias.empty()) joins_.aliases.push_back({item.using_alias, k, next});
      for (const auto& c : left) {
        if (!std::ranges::contains(names, c.name)) next.push_back(c);
      }
      columns_of(right, next, names);
      joins_.levels.push_back(next);
      left = std::move(next);
    }
    return equal;
  }

  // The tables the FROM items name, each read by an instance of its own
  // (instance). A derived relation's query reads its tables by their own
  // ids, in the loops the query around it runs inside: a table it reads is
  // read already, so the query's own use of it is an instance.
  auto relations(const ast::Select& s) -> std::vector<const Table*> {
    std::vector<const Table*> rels;
    std::vector<const Table*> read;
    for (const auto& item : s.from) {
      if (!item.derived) continue;
      for (const auto& inner : item.derived->from) {
        if (const auto* t = cat_.table(lookup_name(inner.table, cat_))) read.push_back(t);
      }
    }
    for (const auto& item : s.from) {
      const auto pos = s.from.size() == 1 ? s.pos : item.pos;
      if (item.derived) {
        rels.push_back(derived_relation(item, pos));
        continue;
      }
      if (item.unnest) {
        rels.push_back(unnest_relation(item, pos));
        continue;
      }
      if (item.call) not_supported("a function in FROM here", item.pos);  // where a query is never expanded
      auto seen = read;
      seen.insert(seen.end(), rels.begin(), rels.end());
      const auto* t = table(item.table, pos);
      if (!item.of_view) {
        resolved_.push_back(t->id);
        if (item.table.schema.empty()) resolved_names_.push_back(ViewName{ViewName::Kind::Relation, item.table.name, t->schema});
      }
      rels.push_back(instance(*t, item.name(), seen));
      if (!item.column_aliases.empty()) rename_columns(*rels.back(), item, pos);
      // Two views of one table are merged into the query under one name.
      if (std::ranges::count_if(rels, [&](const Table* r) { return r->name == rels.back()->name; }) > 1) {
        not_yet("a table joined with itself through views", pos);
      }
    }
    return rels;
  }

  // unnest(array) read as a relation (docs/arrays_design.md, *How each form
  // is planned*): an instance of an unnest relation of its own, its columns
  // named by the item, whose rows a subquery of the array gives before the
  // plan reads any. So the array reads no column of the query.
  auto unnest_relation(const ast::FromItem& item, std::int32_t pos) -> const Table* {
    const auto& array = *item.unnest;
    std::function<bool(const ast::Expr&)> reads_column = [&](const ast::Expr& e) {
      return e.kind == ast::Expr::Kind::Column || (e.lhs && reads_column(*e.lhs)) || (e.rhs && reads_column(*e.rhs)) ||
             std::ranges::any_of(e.args, reads_column);
    };
    if (reads_column(array)) not_supported("unnest of an array read from a column", item.pos);
    if (untyped(array)) {
      throw SqlError{"function unnest(unknown) is not unique", item.pos, kAmbiguousFunction}.with_notes(
          "", std::string{"Could not choose a best candidate function. "} + kCasts);
    }
    if (item.column_aliases.size() > item.unnest_columns().size()) {
      too_many_columns(item, item.unnest_columns().size(), pos);
    }
    auto joins = std::move(joins_);
    auto scope = std::move(scope_);
    ++depth_;
    auto root = select(array_rows(array));
    --depth_;
    joins_ = std::move(joins);
    scope_ = std::move(scope);
    auto type = outputs_of(*root).at(0).expr.type;
    if (type.kind == SqlKind::TsVector) not_supported("unnest of a tsvector value", item.pos);
    if (type.kind != SqlKind::TextArray) {
      throw SqlError{"function unnest(" + pg_type_name(type) + ") does not exist", item.pos, kUndefinedFunction}.with_notes(
          "", std::string{"No function matches the given name and argument types. "} + kCasts);
    }
    if (unnests_ == Table::kMaxUnnests) not_supported("a statement of more than " + std::to_string(unnests_) + " unnests", pos);
    auto id = Table::unnest_id(unnests_++, item.ordinality);
    subqueries_.push_back({std::move(root), logical::Subquery::Kind::Unnest, type, id, {}, false});
    resolved_.push_back(id);
    auto copy = std::make_unique<Table>(*cat_.table(id));
    copy->id = Table::kInstanceBase + bytecask::sql::narrow<std::uint32_t>(instances_.size());
    copy->source = id;
    copy->name = item.table.name;
    const auto names = item.unnest_columns();
    for (std::size_t i = 0; i < names.size(); ++i) copy->columns[i].name = names[i];
    refuse_repeated_names(*copy, item, pos);
    instances_.push_back(std::move(copy));
    return instances_.back().get();
  }

  [[noreturn]] static void too_many_columns(const ast::FromItem& item, std::size_t available, std::int32_t pos) {
    throw SqlError{"table \"" + item.name() + "\" has " + std::to_string(available) + " columns available but " +
                       std::to_string(item.column_aliases.size()) + " columns specified",
                   pos, kInvalidColumnReference};
  }

  // A grouped view read as a relation (ast::FromItem::derived): its query
  // bound as a SELECT of its own, the query around it out of its scope, as
  // a subquery's is, and a table of the binder's made of its outputs, named
  // as the view names its columns (docs/frontend_design.md, *Views*). A
  // column's NULLs are its output's: a grouped column's as its table
  // declares, COUNT never, any other aggregate's where its group has no
  // value. The table has no primary key, so no column of it is dependent on
  // a GROUP BY. An AVG of an integer or DECIMAL, PostgreSQL's numeric, is
  // two plan columns and none a relation's: refused.
  auto derived_relation(const ast::FromItem& item, std::int32_t pos) -> const Table* {
    auto joins = std::move(joins_);
    auto scope = std::move(scope_);
    auto root = select(*item.derived);
    joins_ = std::move(joins);
    scope_ = std::move(scope);
    const auto& outs = outputs_of(*root);
    if (outs.size() != item.column_aliases.size()) throw std::logic_error{"a derived relation's columns are not its query's"};
    auto t = std::make_unique<Table>();
    t->id = Table::kDerivedBase + bytecask::sql::narrow<std::uint32_t>(derived_.size());
    if (!Table::derived(t->id)) not_yet("a statement of so many derived relations", pos);
    t->name = item.table.name;
    for (std::size_t i = 0; i < outs.size(); ++i) {
      const auto& e = outs[i].expr;
      if (e.type.kind == SqlKind::Numeric) {
        not_yet("aggregating over a grouped view's AVG of an integer or numeric (PostgreSQL's numeric)", pos);
      }
      // Its column would not carry the n PostgreSQL pads the value to.
      if (unsized_char(e.type)) not_supported("a derived relation's MIN or MAX of a CHAR(n) column", pos);
      auto nullable = e.kind == logical::Expr::Kind::Column ? e.col.nullable
                                                             : !(e.kind == logical::Expr::Kind::Aggregate && e.fn == logical::Expr::Fn::Count);
      t->columns.push_back(Column{bytecask::sql::narrow<std::uint32_t>(i), item.column_aliases[i], e.type, e.phys(), nullable, std::monostate{}});
    }
    t->next_col_id = bytecask::sql::narrow<std::uint32_t>(t->columns.size());
    const auto* first = cat_.table(lookup_name(item.derived->from.at(0).table, cat_));
    auto source = first != nullptr ? first->id : 0;
    derived_.push_back({std::move(t), std::move(root), source});
    return derived_.back().table.get();
  }

  // t AS x (a, b): the instance's first columns carry the names the alias
  // gives; the rest keep theirs. More names than columns is 42P10. The
  // instance is the alias's own (FromItem::name differs from the table's).
  void rename_columns(const Table& read, const ast::FromItem& item, std::int32_t pos) {
    auto visible = static_cast<std::size_t>(std::ranges::count_if(read.columns, [](const Column& c) { return !c.hidden; }));
    if (item.column_aliases.size() > visible) too_many_columns(item, visible, pos);
    auto owned = std::ranges::find_if(instances_, [&](const auto& i) { return i.get() == &read; });
    if (owned == instances_.end()) not_yet("renaming the columns of a table under its own name", pos);
    auto& copy = **owned;
    auto next = item.column_aliases.begin();
    for (auto& c : copy.columns) {
      if (c.hidden || next == item.column_aliases.end()) continue;
      c.name = *next++;
    }
    refuse_repeated_names(copy, item, pos);
  }

  // Two columns of a FROM item under one name, which PostgreSQL takes as
  // long as nothing names them: a column is found here by its name.
  static void refuse_repeated_names(const Table& t, const ast::FromItem& item, std::int32_t pos) {
    if (std::ranges::any_of(t.columns, [&](const Column& c) {
          return !c.hidden && std::ranges::count_if(t.columns, [&](const Column& d) { return !d.hidden && d.name == c.name; }) > 1;
        })) {
      throw SqlError{"column name specified more than once in the alias of \"" + item.name() + "\"", pos, kDuplicateColumn};
    }
  }

  // The table to read for a use of `t` named `name`: the table itself, or,
  // where the query reads it already or names it otherwise, an instance of
  // it with an id of its own, which the plan reads the table's rows through
  // (Table::source). The instance outlives the plan: the bound statement
  // owns it.
  auto instance(const Table& t, const std::string& name, const std::vector<const Table*>& read) -> const Table* {
    auto again = std::ranges::any_of(read, [&](const Table* r) { return r->storage_id() == t.id; });
    if (!again && name == t.name) return &t;
    auto copy = std::make_unique<Table>(t);
    copy->id = Table::kInstanceBase + bytecask::sql::narrow<std::uint32_t>(instances_.size());
    copy->source = t.id;
    copy->name = name;
    instances_.push_back(std::move(copy));
    return instances_.back().get();
  }

  // A SELECT of tables: Limit? -> Project -> Sort? -> Filter? -> a tree of
  // Joins over Gets, left-deep, each Join's right side the next FROM item,
  // or a RIGHT JOIN's group (join_steps);
  // aggregated, Limit? -> Sort? -> Filter? -> Aggregate -> Filter? -> the
  // tables, the Filter above the Aggregate its HAVING. The WHERE's conjuncts,
  // an inner join's ON among them, sit in one Filter above the tables;
  // predicate pushdown moves each down. An outer join's ON stays its Join's.
  // No FOR UPDATE on a join yet.
  //
  // A query is aggregated by a GROUP BY, a HAVING or an aggregate call. Then
  // a column it selects, orders by or compares in HAVING must be grouped,
  // or of a table whose primary key is (42803): PostgreSQL's functional
  // dependency, so it is the same in every row of a group, read from any
  // one (Aggregate::dependent), and the GROUP BY stays as written.
  // LIMIT and OFFSET over a query's rows: a Limit passing its first n rows
  // and dropping the first `offset` of them, n the two counts' sum, or every
  // row without a LIMIT (logical::kAllRows).
  static auto limited(logical::NodePtr rows, const ast::Select& s) -> logical::NodePtr {
    if (!s.limit && s.offset == 0) return rows;
    auto n = logical::kAllRows;
    if (s.limit && __builtin_add_overflow(*s.limit, s.offset, &n)) n = logical::kAllRows;
    return logical::node(logical::Limit{std::move(rows), n, s.offset});
  }

  // A step of a join's plan: the relations it reads, by FROM position, and
  // how it joins the rows before it. An inner step reads one relation; an
  // outer one the NULL-extended side of a left outer join, a LEFT JOIN's
  // table or a group: the items a RIGHT JOIN's own table keeps its rows
  // against, from[join_from] to the item before it, inner joins of each
  // other under their ONs (`group_on`), all NULL-extended alike. `on` is the
  // step's join's ON, or an inner step's, which joins the WHERE's.
  struct JoinStep {
    std::vector<std::size_t> rels;
    bool outer{false};
    std::size_t join{0};  // the FROM position whose ON `on` is; 0 for none
    std::vector<logical::Expr> on;
    std::vector<std::size_t> group_joins;  // a group's own joins, whose ONs are group_on
    std::vector<logical::Expr> group_on;
  };

  // The order a join's relations are read in: FROM order, but for a RIGHT
  // JOIN, whose table comes before its group, the LEFT JOIN of the two
  // swapped. Its group's rows are the same in any order its items are joined
  // in when they are inner joins of tables; a group that holds an outer join
  // is not supported yet.
  static auto join_steps(const ast::Select& s) -> std::vector<JoinStep> {
    std::vector<JoinStep> steps;
    steps.push_back({{0}, false, 0, {}, {}, {}});
    for (std::size_t k = 1; k < s.from.size(); ++k) {
      const auto& item = s.from[k];
      if (item.kind != ast::JoinKind::Right) {
        steps.push_back({{k}, item.kind == ast::JoinKind::Left, k, {}, {}, {}});
        continue;
      }
      // The steps from[join_from] on, the tail: a comma's items before them
      // are joined to the RIGHT JOIN's rows, its ON reading none of them.
      auto first = std::ranges::find_if(steps, [&](const JoinStep& st) { return st.rels[0] >= item.join_from; });
      JoinStep group{{}, true, k, {}, {}, {}};
      for (auto st = first; st != steps.end(); ++st) {
        if (st->outer || st->rels.size() != 1) {
          not_yet("a RIGHT JOIN of a join that has an outer join", item.pos);
        }
        group.rels.push_back(st->rels[0]);
        if (st->join != 0) group.group_joins.push_back(st->join);
      }
      steps.erase(first, steps.end());
      // Its table, joined to the comma's items before the group by no ON.
      steps.push_back({{k}, false, 0, {}, {}, {}});
      steps.push_back(std::move(group));
    }
    return steps;
  }

  // Where join k's ON goes: its step's, or its group's.
  static auto step_on(std::vector<JoinStep>& steps, std::size_t k) -> std::vector<logical::Expr>& {
    for (auto& st : steps) {
      if (st.join == k) return st.on;
      if (std::ranges::contains(st.group_joins, k)) return st.group_on;
    }
    throw std::logic_error{"binder: a join with no step"};
  }

  auto select(const ast::Select& s) -> logical::NodePtr {
    // Only this query's select list is assigned, not a subquery's.
    auto assign = std::exchange(assign_, std::nullopt);
    // This query's arguments of DISTINCT values (aggregate_arg), not a
    // subquery's, whose columns resolve in another scope.
    struct DistinctArgs {
      DistinctArgsSeen*& at;
      DistinctArgsSeen* was;
      DistinctArgsSeen mine{};
      ~DistinctArgs() { at = was; }
    } distinct_args{distinct_args_, distinct_args_};
    distinct_args_ = &distinct_args.mine;
    if (s.set) {
      if (assign) not_supported("INSERT … SELECT of a set operation (UNION, INTERSECT, EXCEPT)", s.pos);
      return set_operation(s);
    }
    // GROUP BY k naming no input column: the item named k (PostgreSQL's rule).
    if (auto resolved = group_names_resolved(s, cat_)) {
      assign_ = std::move(assign);
      return select(*resolved);
    }
    if (s.from.empty()) return select_without_from(s, assign);
    if (std::ranges::any_of(s.from, [](const ast::FromItem& f) { return f.kind == ast::JoinKind::Full; })) {
      return full_join(s, assign.has_value());
    }
    auto rels = relations(s);
    joins_ = {};
    // Join k's USING or NATURAL equalities.
    std::vector<std::vector<logical::Expr>> using_equal;
    if (rels.size() > 1) using_equal = join_scope(rels, s);
    auto starred = std::ranges::any_of(s.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Star; });
    std::vector<ast::Expr> expanded;
    if (starred) expanded = expand_stars(s, rels);
    const auto& list = starred ? expanded : s.targets;
    const auto n = rels.size();
    auto joined = n > 1;
    std::vector<logical::Expr> where_conjuncts;
    // The plan's joins, left-deep, in the order they run (join_steps): each
    // step's relations by FROM position, joined to the rows before it.
    std::vector<JoinStep> steps;
    // The relations a join NULL-extends: none for an inner join.
    std::vector<std::uint32_t> nulled;
    std::vector<std::string> written;
    for (const auto& item : s.from) written.push_back(item.written.empty() ? item.name() : item.written);
    set_scope(rels);
    if (joined) {
      if (s.for_update) throw SqlError{"FOR UPDATE on a join is not supported yet", s.pos};
      steps = join_steps(s);
      // A derived relation's rows are read only as the plan's outermost
      // loop, never as an outer join's NULL-extended side.
      for (const auto& step : steps) {
        if (!step.outer) continue;
        for (auto r : step.rels) {
          if (Table::derived(rels[r]->id)) not_yet("a grouped view on the NULL-extended side of an outer join", s.from[r].pos);
        }
      }
      // An outer join's ON decides its pairs and its WHERE filters them, so
      // the two stay apart; an inner join's ON is the WHERE's, but inside an
      // outer join's group, where it decides which rows the group has.
      for (std::size_t k = 1; k < n; ++k) {
        auto here = conjuncts(rels, written, s.where, static_cast<std::uint32_t>(k));
        here.insert(here.begin(), std::make_move_iterator(using_equal[k].begin()), std::make_move_iterator(using_equal[k].end()));
        // A column of a NULL-extended relation is NULL-able in the ON of every later join.
        for (auto& e : here) {
          for (auto t : nulled) mark_nullable(e, t);
        }
        if (s.from[k].kind == ast::JoinKind::Left) nulled.push_back(rels[k]->id);
        if (s.from[k].kind == ast::JoinKind::Right) {
          for (auto r = std::size_t{s.from[k].join_from}; r < k; ++r) nulled.push_back(rels[r]->id);
        }
        auto& into = step_on(steps, k);
        into.insert(into.end(), std::make_move_iterator(here.begin()), std::make_move_iterator(here.end()));
      }
      // An inner step's ON joins the WHERE's.
      for (auto& step : steps) {
        if (step.outer) continue;
        where_conjuncts.insert(where_conjuncts.end(), std::make_move_iterator(step.on.begin()),
                               std::make_move_iterator(step.on.end()));
        step.on.clear();
      }
      auto rest = conjuncts(rels, written, s.where, 0);
      where_conjuncts.insert(where_conjuncts.end(), std::make_move_iterator(rest.begin()), std::make_move_iterator(rest.end()));
    } else {
      where_conjuncts = where(*rels[0], s.where);
    }
    auto from = std::span<const Table* const>{rels};
    // A column reference: of the one table, or of the relation that has it.
    auto resolve = [&](const ast::Expr& e) -> std::pair<const Table*, const Column*> {
      if (!joined) return {from[0], column(*from[0], e)};
      auto [side, c] = column(from, e);
      return {from[side], c};
    };
    auto aggregated = !s.group_by.empty() || !s.having.empty() ||
                      std::ranges::any_of(list, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Aggregate; });
    // DISTINCT is a GROUP BY of the selected columns. Over a query already
    // aggregated it is nothing more where every grouped column is
    // selected, each group then one row; else not yet. Checked in
    // PostgreSQL's order.
    auto distinct_groups = s.distinct && !aggregated;
    // Two expressions alike as group keys: written alike, each column
    // reference resolving to the same column (#904, open question 7).
    auto same_ref = [&](const ast::Expr& x, const ast::Expr& y) { return resolve(x) == resolve(y); };
    auto alike = [&](const ast::Expr& x, const ast::Expr& y) { return ast::same_expr(x, y, same_ref); };
    if (s.distinct) {
      if (s.for_update) throw SqlError{"FOR UPDATE is not allowed with DISTINCT clause", s.pos, kFeatureNotSupported};
      // A key is selected where an item is written alike.
      auto selected = [&](const ast::Expr& e) {
        return std::ranges::any_of(list, [&](const ast::Expr& t) { return alike(t, e); });
      };
      for (const auto& o : s.order_by) {
        if (!selected(o.expr)) {
          throw SqlError{"for SELECT DISTINCT, ORDER BY expressions must appear in select list", o.pos,
                         kInvalidColumnReference};
        }
      }
      if (aggregated && !std::ranges::all_of(s.group_by, selected)) {
        not_yet("SELECT DISTINCT of groups it does not select every GROUP BY column of", s.pos);
      }
    }
    aggregated = aggregated || distinct_groups;
    if (aggregated && joined && std::ranges::any_of(rels, [](const Table* t) { return Table::derived(t->id); })) {
      not_yet("grouping, aggregating or DISTINCT over a join of a grouped view", s.pos);
    }
    auto grouping = !s.group_by.empty() || distinct_groups;
    std::vector<logical::Expr> group_by;
    // Each expression key as written, and its index in group_by: a select
    // item, HAVING operand or ORDER BY key written alike is that key.
    std::vector<std::pair<const ast::Expr*, std::size_t>> expr_keys;
    // The grouped columns: a key written as a column, or as a cast of one to
    // its own type (bare_column), which PostgreSQL binds to the column
    // itself. Only these make a column grouped, or its table's primary key
    // grouped; any other key that binds to a column (+a, s::varchar of a
    // text s) is an expression PostgreSQL does not equate with the column.
    std::vector<logical::Expr> column_keys;
    for (const auto& e : distinct_groups ? list : s.group_by) {
      if (e.kind != ast::Expr::Kind::Column) {
        if (std::ranges::any_of(expr_keys, [&](const auto& k) { return alike(e, *k.first); })) continue;
        auto g = group_expression(e, resolve, distinct_groups);
        if (bare_column(e, resolve) != nullptr && std::ranges::find(column_keys, g) == column_keys.end()) column_keys.push_back(g);
        auto at = std::ranges::find(group_by, g);
        expr_keys.emplace_back(&e, static_cast<std::size_t>(at - group_by.begin()));
        if (at == group_by.end()) group_by.push_back(std::move(g));
        continue;
      }
      auto [t, c] = resolve(e);
      if (uncompared(c->sql.kind)) refuse_uncompared(c->sql, std::string{distinct_groups ? "DISTINCT" : "GROUP BY"} + " of", "column", e.pos);
      // A derived relation's groups are keyed by values the plan holds in
      // locals: integers and booleans (#833).
      if (Table::derived(t->id) && c->type != PhysType::I64 && c->type != PhysType::Bool) {
        not_yet("grouping a grouped view's rows by a " + pg_type_name(c->sql) + " column", e.pos);
      }
      auto g = logical::column_of(t->id, *c);
      if (std::ranges::find(column_keys, g) == column_keys.end()) column_keys.push_back(g);
      if (std::ranges::find(group_by, g) == group_by.end()) group_by.push_back(std::move(g));
    }
    // A column of an aggregated query: grouped, or dependent, as its
    // table's grouped primary key determines it; else 42803.
    std::vector<logical::Expr> dependent;
    auto grouped = [&](const Table& t, const Column& c, std::int32_t pos) -> logical::Expr {
      auto g = logical::column_of(t.id, c);
      if (std::ranges::find(column_keys, g) != column_keys.end()) return g;
      // A table with no primary key, a derived relation, determines nothing.
      auto by_key = grouping && !t.pk_col_ids.empty() && std::ranges::all_of(t.pk_col_ids, [&](std::uint32_t id) {
        return std::ranges::find(column_keys, logical::column_of(t.id, *t.column(id))) != column_keys.end();
      });
      if (!by_key) ungrouped(t, c.name, pos);
      if (std::ranges::find(dependent, g) == dependent.end()) dependent.push_back(g);
      return g;
    };
    // The value of the expression key written as e, or nullopt: a key that
    // binds to a column (a relabel of one) is that column; any other the
    // Aggregate's GroupKey. A cast of a column to its own type is that
    // column, grouped or 42803 at it, as PostgreSQL binds it.
    auto key_of = [&](const ast::Expr& e) -> std::optional<logical::Expr> {
      for (const auto& [written, i] : expr_keys) {
        if (!alike(e, *written)) continue;
        const auto& g = group_by[i];
        if (g.kind == logical::Expr::Kind::Column) return g;
        return logical::group_key(i, g.type);
      }
      if (const auto* col = bare_column(e, resolve)) {
        auto [t, c] = resolve(*col);
        return grouped(*t, *c, col->pos);
      }
      return std::nullopt;
    };
    // PostgreSQL's check of an expression over the groups, top down: a
    // subtree alike a key is grouped, an aggregate is folded, and any other
    // column must be grouped or dependent (42803 at it).
    std::function<void(const ast::Expr&)> check_grouped = [&](const ast::Expr& x) {
      if (x.kind == ast::Expr::Kind::Aggregate || x.kind == ast::Expr::Kind::Subquery || key_of(x)) return;
      if (x.kind == ast::Expr::Kind::Column) {
        auto [t, c] = resolve(x);
        (void)grouped(*t, *c, x.pos);
        return;
      }
      for (const auto* side : {x.lhs.get(), x.rhs.get()}) {
        if (side != nullptr) check_grouped(*side);
      }
      for (const auto& a : x.args) check_grouped(a);
    };
    std::vector<logical::Output> targets;
    std::vector<bool> deferred(list.size(), false);
    for (std::size_t i = 0; i < list.size(); ++i) {
      const auto& e = list[i];
      if (e.kind == ast::Expr::Kind::Aggregate) {
        targets.push_back(aggregate(aggregate_args(e, resolve), e));
        continue;
      }
      if (!aggregated) {
        if (assign && assigned_later(e)) {
          deferred[i] = true;
          targets.push_back({logical::Expr{}, {}});
          continue;
        }
        targets.push_back(plain_output(e, resolve));
        continue;
      }
      if (e.kind != ast::Expr::Kind::Column) {
        if (auto k = key_of(e)) {
          targets.push_back({std::move(*k), expression_name(e)});
          continue;
        }
      }
      if (e.kind == ast::Expr::Kind::Clock) {
        if (clock_words(e).starts_with("CURRENT_DATE")) not_yet("the time in the select list of an aggregated query", e.pos);
        refuse_clock(e, "in the select list of an aggregated query");
      }
      if (is_constant(e) || e.kind == ast::Expr::Kind::Subquery) {
        not_yet(std::string{e.kind == ast::Expr::Kind::Subquery ? "a subquery" : "a constant"} +
                    " in the select list of an aggregated query",
                e.pos);
      }
      if (e.kind != ast::Expr::Kind::Column) {
        // An expression over keys and aggregates is stage P3's; an ungrouped
        // column in it is PostgreSQL's 42803 first.
        check_grouped(e);
        not_yet("an expression in the select list of an aggregated query", e.pos);
      }
      auto [t, c] = resolve(e);
      targets.push_back({grouped(*t, *c, e.pos), c->name});
    }
    named(list, targets);
    if (assign) assign_outputs(*assign, list, deferred, targets, s.pos);
    if (s.row_key && row_key_allowed_ && !joined && !aggregated) {
      const auto& t = *rels[0];
      for (auto id : t.pk_col_ids) targets.push_back({logical::column_of(t.id, *t.column(id)), "?key?"});
      key_columns_ = bytecask::sql::narrow<std::uint32_t>(t.pk_col_ids.size());
      key_table_ = t.storage_id();
    }
    std::vector<logical::Expr> having;
    for (const auto& h : s.having) having.push_back(having_conjunct(h, resolve, grouped, key_of, check_grouped));
    // 0A000, as PostgreSQL refuses it, and in its order of checks.
    if (aggregated && s.for_update) {
      auto what = !s.group_by.empty() ? "GROUP BY clause" : !s.having.empty() ? "HAVING clause" : "aggregate functions";
      throw SqlError{std::string{"FOR UPDATE is not allowed with "} + what, s.pos, kFeatureNotSupported};
    }
    std::vector<logical::SortKey> keys;
    for (const auto& o : s.order_by) {
      if (o.expr.kind == ast::Expr::Kind::Column) {
        auto [t, c] = resolve(o.expr);
        if (unordered(c->sql.kind)) refuse_uncompared(c->sql, "ORDER BY", "column", o.pos);
        auto key = aggregated ? grouped(*t, *c, o.pos) : logical::column_of(t->id, *c);
        keys.push_back({std::move(key), o.desc, o.nulls_first.value_or(o.desc)});
        continue;
      }
      if (aggregated) {
        keys.push_back({grouped_order_key(o, key_of, check_grouped, resolve), o.desc, o.nulls_first.value_or(o.desc)});
        continue;
      }
      if (auto key = order_key(o.expr, resolve)) keys.push_back({std::move(*key), o.desc, o.nulls_first.value_or(o.desc)});
    }

    // Each relation's rows: a table's, or a derived relation's query.
    auto leaf = [&](const Table* t) {
      if (Table::derived(t->id)) return logical::node(logical::Derived{std::move(derived_.at(t->id - Table::kDerivedBase).plan), t});
      if (s.for_update && Table::unnest(t->storage_id())) not_supported("FOR UPDATE of a query of unnest", s.pos);
      if (s.for_update && Table::system(t->id)) not_supported("FOR UPDATE of a view of information_schema", s.pos);
      // A relation an outer join NULL-extends reads no partial index: a row
      // the index lacks could still pair as NULL-extended.
      auto partial = std::ranges::contains(nulled, t->id) ? std::vector<std::uint32_t>{} : usable_partial(*t, where_conjuncts);
      return logical::node(logical::Get{t, !joined && s.for_update, std::move(partial)});
    };
    auto rows = leaf(rels[joined ? steps[0].rels[0] : 0]);
    for (std::size_t i = 1; i < steps.size(); ++i) {
      auto& step = steps[i];
      // A group: its relations' inner joins, under the ON of each.
      auto right = leaf(rels[step.rels[0]]);
      for (std::size_t r = 1; r < step.rels.size(); ++r) {
        right = logical::node(logical::Join{std::move(right), leaf(rels[step.rels[r]]), {}, false});
      }
      if (!step.group_on.empty()) right = logical::node(logical::Filter{std::move(right), std::move(step.group_on)});
      rows = logical::node(logical::Join{std::move(rows), std::move(right), std::move(step.on), step.outer});
    }
    if (!where_conjuncts.empty()) rows = logical::node(logical::Filter{std::move(rows), std::move(where_conjuncts)});
    if (aggregated) {
      // One group of every row is one row: its ORDER BY, bound above for
      // its errors, orders nothing.
      if (!grouping) keys.clear();
      rows = logical::node(logical::Aggregate{std::move(rows), std::move(targets), std::move(group_by), grouping,
                                              std::move(dependent)});
      if (!having.empty()) rows = logical::node(logical::Filter{std::move(rows), std::move(having)});
      if (!keys.empty()) rows = logical::node(logical::Sort{std::move(rows), std::move(keys)});
    } else {
      if (!keys.empty()) rows = logical::node(logical::Sort{std::move(rows), std::move(keys)});
      rows = logical::node(logical::Project{std::move(rows), std::move(targets)});
    }
    rows = limited(std::move(rows), s);
    for (auto t : nulled) nullable_above_join(*rows, t);
    return rows;
  }

  // FROM a FULL JOIN b ON …, the whole FROM (docs/planner_design.md, *FULL
  // JOIN*): UNION ALL of two plans, each a SELECT of the statement's list
  // and WHERE. The left arm is a LEFT JOIN b, every row of a. The right arm,
  // an anti-join, is a RIGHT JOIN b under a's primary key IS NULL: the rows
  // of b the ON pairs with no row of a, NULL-extended. A table's primary key,
  // its hidden row id for one declared without, is never NULL in a row, so
  // that conjunct holds exactly of the NULL-extended rows. The WHERE is
  // above each arm's join, after the NULL-extension. An ORDER BY key the
  // select list has is its column; any other is a trailing column of both
  // arms the statement does not return (logical::SetOp::hidden).
  auto full_join(const ast::Select& s, bool assigned) -> logical::NodePtr {
    // The parser takes a FULL JOIN only as the whole FROM, of two tables (#712).
    if (s.from.size() != 2) throw std::logic_error{"binder: a FULL JOIN of other than two tables"};
    for (const auto& f : s.from) {
      if (f.derived) not_yet("a grouped view in a FULL JOIN", f.pos);
    }
    auto aggregate = [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Aggregate; };
    if (!s.group_by.empty() || !s.having.empty() || s.distinct || std::ranges::any_of(s.targets, aggregate) ||
        std::ranges::any_of(s.order_by, [&](const ast::OrderItem& o) { return aggregate(o.expr); })) {
      not_yet("an aggregate, GROUP BY or DISTINCT over a FULL JOIN", s.pos);
    }
    if (s.for_update) {
      throw SqlError{"FOR UPDATE cannot be applied to the nullable side of an outer join", s.pos, kFeatureNotSupported};
    }
    if (assigned) not_yet("INSERT … SELECT of a FULL JOIN", s.pos);
    if (in_set_arm_) not_yet("a FULL JOIN in an arm of a set operation (UNION, INTERSECT, EXCEPT)", s.pos);
    if (s.offset != 0) not_yet("OFFSET over a FULL JOIN", s.pos);
    auto arm = ast::clone(s);
    arm.order_by.clear();
    arm.limit.reset();
    arm.limit_written = false;
    arm.row_key = false;
    // Each ORDER BY key: a select-list item written alike, or a hidden
    // column appended to both arms. A constant orders nothing; a bare $n
    // stays an ORDER BY item of the arms, which sorts on nothing but binds
    // the parameter as a plain query's ORDER BY does (order_key).
    struct Key {
      bool hidden;
      std::size_t at;
      const ast::OrderItem* item;
    };
    std::vector<Key> keys;
    auto stars = std::ranges::any_of(s.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Star; });
    std::size_t hidden = 0;
    for (const auto& o : s.order_by) {
      if (o.expr.kind == ast::Expr::Kind::Param) arm.order_by.push_back(ast::clone(o));
      if (is_constant(o.expr) || o.expr.kind == ast::Expr::Kind::Param) continue;
      auto same = stars ? s.targets.end()
                        : std::ranges::find_if(s.targets, [&](const ast::Expr& t) { return ast::same_expr(t, o.expr); });
      if (same != s.targets.end()) {
        keys.push_back({false, static_cast<std::size_t>(same - s.targets.begin()), &o});
        continue;
      }
      auto key = ast::clone(o.expr);
      key.alias = "?order?";
      arm.targets.push_back(std::move(key));
      keys.push_back({true, hidden++, &o});
    }
    auto left_arm = ast::clone(arm);
    left_arm.from[1].kind = ast::JoinKind::Left;
    auto right_arm = std::move(arm);
    right_arm.from[1].kind = ast::JoinKind::Right;
    // The arms are a set operation's in the plan: what they cannot hold is
    // refused as there.
    auto was = std::exchange(in_set_arm_, true);
    auto left = select(left_arm);
    auto right = select(right_arm);
    in_set_arm_ = was;
    full_join_on(*left, s.from[1].pos);
    anti_join(*right);
    const auto& lo = outputs_of(*left);
    const auto& ro = outputs_of(*right);
    if (lo.size() != ro.size() || lo.size() < hidden) throw std::logic_error{"binder: FULL JOIN arms of other columns"};
    const auto visible = lo.size() - hidden;
    logical::SetOp out;
    out.kind = ast::SetOperation::Kind::Union;
    out.all = true;
    for (std::size_t i = 0; i < lo.size(); ++i) {
      auto type = set_type(lo[i].expr.type, ro[i].expr.type, false, false, "FULL JOIN", s.pos);
      (i < visible ? out.outputs : out.hidden).push_back({logical::param(0, type), lo[i].name});
    }
    for (const auto& k : keys) {
      const auto& o = *k.item;
      out.order.push_back({k.hidden ? visible + k.at : k.at, o.desc, o.nulls_first.value_or(o.desc)});
    }
    out.left = std::move(left);
    out.right = std::move(right);
    auto rows = logical::node(std::move(out));
    if (s.limit) rows = logical::node(logical::Limit{std::move(rows), *s.limit});
    return rows;
  }

  // The Join of a FULL JOIN's arm, under its Project and WHERE.
  static auto arm_join(logical::Node& n) -> logical::Join& {
    auto* at = &n;
    while (!std::holds_alternative<logical::Join>(at->op)) {
      auto* in = logical::input_of(*at);
      if (in == nullptr || !*in) throw std::logic_error{"binder: a FULL JOIN arm with no join"};
      at = in->get();
    }
    return std::get<logical::Join>(at->op);
  }

  // A FULL JOIN's ON, as PostgreSQL plans one: by a merge or hash join,
  // so a conjunct that reads columns is an equality of an expression of
  // each side, or one such equality is among them; else 0A000.
  static void full_join_on(logical::Node& left_arm, std::int32_t pos) {
    const auto& j = arm_join(left_arm);
    auto tables = [](const logical::Expr& e) {
      std::vector<logical::ColumnRef> cols;
      logical::columns_of(e, cols);
      std::vector<std::uint32_t> out;
      for (const auto& c : cols) {
        if (!std::ranges::contains(out, c.table)) out.push_back(c.table);
      }
      return out;
    };
    // An equality of the two sides, as PostgreSQL finds one after pushing
    // each NOT down (negate_clause): NOT (a <> b), the parser's NOT (NOT
    // (a = b)), is a = b, and NOT (x OR y) is NOT x AND NOT y.
    std::function<bool(const logical::Expr&, bool)> joins = [&](const logical::Expr& c, bool negated) {
      using K = logical::Expr::Kind;
      if (c.kind == K::Not && c.args.size() == 1) return joins(c.args[0], !negated);
      if ((c.kind == K::And && !negated) || (c.kind == K::Or && negated)) {
        return std::ranges::any_of(c.args, [&](const logical::Expr& a) { return joins(a, negated); });
      }
      if (negated || c.kind != K::Compare || c.op != logical::Op::Eq || c.args.size() != 2) return false;
      auto l = tables(c.args[0]);
      auto r = tables(c.args[1]);
      return l.size() == 1 && r.size() == 1 && l[0] != r[0];
    };
    auto reads = [&](const logical::Expr& c) { return !tables(c).empty(); };
    if (std::ranges::any_of(j.predicate, [&](const logical::Expr& c) { return joins(c, false); }) || std::ranges::none_of(j.predicate, reads)) return;
    throw SqlError{"FULL JOIN is only supported with merge-joinable or hash-joinable join conditions", pos,
                   kFeatureNotSupported};
  }

  // The right arm's anti-join: its rows whose left table, NULL-extended,
  // has a NULL primary key, a conjunct above the join with the WHERE's.
  static void anti_join(logical::Node& right_arm) {
    auto& j = arm_join(right_arm);
    const auto* get = std::get_if<logical::Get>(&j.right->op);
    if (get == nullptr || get->table->pk_col_ids.empty()) throw std::logic_error{"binder: a FULL JOIN of no table"};
    const auto& t = *get->table;
    auto key = logical::column_of(t.id, *t.column(t.pk_col_ids[0]));
    key.col.nullable = true;
    auto unmatched = logical::predicate_of(logical::Expr::Kind::IsNull, {std::move(key)});
    auto* p = std::get_if<logical::Project>(&right_arm.op);
    if (p == nullptr) throw std::logic_error{"binder: a FULL JOIN arm that is not a Project"};
    if (auto* f = std::get_if<logical::Filter>(&p->input->op)) {
      f->conjuncts.push_back(std::move(unmatched));
      return;
    }
    p->input = logical::node(logical::Filter{std::move(p->input), {std::move(unmatched)}});
  }

  // A bare $n nothing typed before is typed as text, as PostgreSQL types an
  // unknown in ORDER BY, GROUP BY and DISTINCT.
  void text_if_untyped(const ast::Expr& e) {
    if (params_.size() > e.param && params_[e.param].first) return;
    const auto text = SqlType{SqlKind::Text};
    const auto& col =
        typed_params_.emplace_back(Column{0, "$" + std::to_string(e.param + 1), text, phys_type(text), true, std::monostate{}});
    use_param(e.param, phys_type(text), e.pos, col, 0, Use::Operand);
  }

  // An ORDER BY key of a query that is not aggregated, an expression of its
  // FROM columns bound as a select item is (plain_output), and evaluated per
  // row by the sort. A constant orders nothing and is no key (nullopt): a bare
  // $n is typed as text where nothing before typed it, as PostgreSQL types
  // it there. random() and an aggregate are refused.
  auto order_key(const ast::Expr& e, const Resolve& resolve) -> std::optional<logical::Expr> {
    std::function<bool(const ast::Expr&, ast::Expr::Kind, const char*)> holds = [&](const ast::Expr& x, ast::Expr::Kind k,
                                                                                    const char* func) {
      if (x.kind == k && (func == nullptr || x.func == func)) return true;
      return (x.lhs && holds(*x.lhs, k, func)) || (x.rhs && holds(*x.rhs, k, func)) ||
             std::ranges::any_of(x.args, [&](const ast::Expr& a) { return holds(a, k, func); });
    };
    if (holds(e, ast::Expr::Kind::Func, "random")) not_yet("ORDER BY random()", e.pos);
    if (holds(e, ast::Expr::Kind::Aggregate, nullptr)) not_yet("an aggregate in ORDER BY", e.pos);
    if (e.kind == ast::Expr::Kind::Param) {
      text_if_untyped(e);
      return std::nullopt;
    }
    auto key = plain_output(e, resolve).expr;
    if (key.kind == logical::Expr::Kind::Param || key.kind == logical::Expr::Kind::Const) return std::nullopt;
    if (unordered(key.type.kind)) refuse_uncompared(key.type, "ORDER BY", "value", e.pos);
    return key;
  }

  // An arm of a set operation: its rows, and for each column whether it is
  // an untyped literal, which PostgreSQL types by the other arm.
  struct Arm {
    logical::NodePtr node;
    std::vector<bool> untyped;
  };

  // UNION, INTERSECT or EXCEPT. Each arm is bound as a SELECT of its own
  // and must be a plain one: a Project, not an Aggregate (GROUP BY, an
  // aggregate call or DISTINCT), because the plan streams an arm's rows into
  // the operation and has no group to stream. The columns' types resolve
  // pair by pair, as PostgreSQL resolves UNION's (set_type); the names are
  // the left arm's. An ORDER BY of the combined rows names output columns.
  auto set_operation(const ast::Select& s) -> logical::NodePtr {
    auto arm = set_arm(s, true);
    return std::move(arm.node);
  }

  // An ORDER BY item of a set operation's rows: an output column by name
  // (the left arm's) or by position, as PostgreSQL takes them, and nothing
  // else: an expression is 0A000, as there.
  static auto set_order(const ast::OrderItem& o, const std::vector<logical::Output>& outputs) -> logical::SetOp::Order {
    auto nulls_first = o.nulls_first.value_or(o.desc);
    if (o.position != 0) {
      if (std::cmp_greater(o.position, outputs.size())) {
        throw SqlError{"ORDER BY position " + std::to_string(o.position) + " is not in select list", o.pos,
                       kInvalidColumnReference};
      }
      return {static_cast<std::size_t>(o.position - 1), o.desc, nulls_first};
    }
    if (o.expr.kind != ast::Expr::Kind::Column) {
      throw SqlError{"invalid UNION/INTERSECT/EXCEPT ORDER BY clause", o.pos, kFeatureNotSupported};
    }
    const auto& name = o.expr.column;
    if (!o.expr.table.empty()) {
      throw SqlError{"missing FROM-clause entry for table \"" + o.expr.table + "\"", o.pos, kUndefinedTable};
    }
    std::optional<std::size_t> hit;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      if (outputs[i].name != name) continue;
      if (hit) throw SqlError{"ORDER BY \"" + name + "\" is ambiguous", o.pos, kAmbiguousColumn};
      hit = i;
    }
    if (!hit) throw SqlError{"column \"" + name + "\" does not exist", o.pos, kUndefinedColumn};
    return {*hit, o.desc, nulls_first};
  }

  static auto set_name(ast::SetOperation::Kind k) -> std::string {
    switch (k) {
      case ast::SetOperation::Kind::Union: return "UNION";
      case ast::SetOperation::Kind::Intersect: return "INTERSECT";
      case ast::SetOperation::Kind::Except: return "EXCEPT";
    }
    return "UNION";
  }

  auto set_arm(const ast::Select& q, bool root) -> Arm {
    if (q.set) {
      if (!root && !q.order_by.empty()) not_yet("ORDER BY on a parenthesised set operation inside another", q.pos);
      if (!root && q.limit) not_yet("LIMIT on a parenthesised set operation inside another", q.pos);
      const auto& op = *q.set;
      auto l = set_arm(op.left, false);
      auto r = set_arm(op.right, false);
      const auto& lo = outputs_of(*l.node);
      const auto& ro = outputs_of(*r.node);
      auto what = set_name(op.kind);
      if (lo.size() != ro.size()) throw SqlError{"each " + what + " query must have the same number of columns", q.pos};
      logical::SetOp out;
      out.kind = op.kind;
      out.all = op.all;
      Arm arm;
      for (std::size_t i = 0; i < lo.size(); ++i) {
        auto type = set_type(lo[i].expr.type, ro[i].expr.type, l.untyped[i], r.untyped[i], what, q.pos);
        // UNION ALL only carries a NUMERIC; the others compare its rows.
        if (uncompared(type.kind) && (op.kind != ast::SetOperation::Kind::Union || !op.all)) {
          refuse_uncompared(type, what + " of", "column", q.pos);
        }
        out.outputs.push_back({logical::param(0, type), lo[i].name});
        arm.untyped.push_back(l.untyped[i] && r.untyped[i]);
      }
      for (const auto& o : q.order_by) {
        out.order.push_back(set_order(o, out.outputs));
        const auto& key = out.outputs[out.order.back().column].expr.type;
        if (unordered(key.kind)) refuse_uncompared(key, "ORDER BY", "column", o.pos);
      }
      out.left = std::move(l.node);
      out.right = std::move(r.node);
      arm.node = logical::node(std::move(out));
      if (q.limit) arm.node = logical::node(logical::Limit{std::move(arm.node), *q.limit});
      return arm;
    }
    if (q.for_update) throw SqlError{"FOR UPDATE is not allowed with UNION/INTERSECT/EXCEPT", q.pos, kFeatureNotSupported};
    if (q.offset != 0) not_yet("OFFSET in an arm of a set operation", q.pos);
    Arm arm;
    auto was = std::exchange(in_set_arm_, true);
    arm.node = select(q);
    in_set_arm_ = was;
    const logical::Node* n = arm.node.get();
    while (!std::holds_alternative<logical::Project>(n->op)) {
      const auto* in = logical::input_of(*n);
      if (in == nullptr || !std::holds_alternative<logical::Limit>(n->op)) {
        not_yet("a set operation over an aggregated, grouped or DISTINCT query", q.pos);
      }
      n = in->get();
    }
    const auto& outs = outputs_of(*arm.node);
    auto stars = std::ranges::any_of(q.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Star; });
    for (std::size_t i = 0; i < outs.size(); ++i) {
      const auto* e = stars || i >= q.targets.size() ? nullptr : &q.targets[i];
      arm.untyped.push_back(e != nullptr && e->kind == ast::Expr::Kind::Literal &&
                            (e->literal.kind == ast::Literal::Kind::Null || e->literal.kind == ast::Literal::Kind::String));
    }
    return arm;
  }

  // The type of a column both arms give, as PostgreSQL's UNION resolves it:
  // the same type; integers widen to the wider; an integer or REAL meeting
  // DOUBLE PRECISION is that; DECIMALs of one scale a DECIMAL; TEXT meeting
  // VARCHAR is TEXT, and VARCHARs of two lengths VARCHAR; types of one class
  // that are not these, or a literal of no type of its own, are refused; else
  // 42804.
  static auto set_type(SqlType a, SqlType b, bool a_untyped, bool b_untyped, const std::string& what, std::int32_t pos)
      -> SqlType {
    if (a == b) return a;
    auto refuse = [&] [[noreturn]] (const std::string& why) { not_yet(what + " of " + why, pos); };
    if ((a.kind == SqlKind::Numeric || b.kind == SqlKind::Numeric) && type_class(a.kind) == type_class(b.kind)) {
      refuse_numeric(what + " of " + pg_type_name(a) + " and " + pg_type_name(b), pos);
    }
    if (a_untyped || b_untyped) refuse("a literal of no type and a column of another type");
    if (type_class(a.kind) != type_class(b.kind)) {
      throw SqlError{what + " types " + pg_type_name(a) + " and " + pg_type_name(b) + " cannot be matched", pos,
                     kDatatypeMismatch};
    }
    auto approximate = [](SqlType t) { return t.kind == SqlKind::Real || t.kind == SqlKind::Double; };
    if (is_integer(a) && is_integer(b)) {
      auto rank = [](SqlType t) { return t.kind == SqlKind::SmallInt ? 0 : t.kind == SqlKind::Integer ? 1 : 2; };
      return rank(a) >= rank(b) ? a : b;
    }
    if ((is_integer(a) || approximate(a)) && (is_integer(b) || approximate(b))) {
      // An integer is read as a double exactly as far as a double holds it, as PostgreSQL's cast
      // does; a REAL would round it to a float, which the layer does not.
      if ((is_integer(a) && b.kind == SqlKind::Real) || (a.kind == SqlKind::Real && is_integer(b))) {
        refuse("an integer and REAL");
      }
      return SqlType{SqlKind::Double};
    }
    if (a.kind == SqlKind::Decimal && b.kind == SqlKind::Decimal && a.scale == b.scale) return numeric_type(a.scale);
    if (is_string(a) && is_string(b)) {
      name_union(a, b, what, pos);
      if (a.kind == SqlKind::Varchar && b.kind == SqlKind::Varchar) return SqlType{SqlKind::Varchar};
      if (a.kind == SqlKind::Name && b.kind == SqlKind::Name) return SqlType{SqlKind::Name};
      return SqlType{SqlKind::Text};
    }
    if (a.kind == SqlKind::TextArray && b.kind == SqlKind::TextArray) return unmodified_array(a);
    refuse(pg_type_name(a) + " and " + pg_type_name(b));
  }

  // Above a left outer join every column of its right table may be NULL, in
  // the rows it NULL-extends, whatever the column's declaration: so marked,
  // the plan tests it. The join's own predicate and inputs read real rows;
  // a later join's ON is marked where it is bound.
  static void mark_nullable(logical::Expr& e, std::uint32_t table) {
    if (e.kind == logical::Expr::Kind::Column && e.col.table == table) e.col.nullable = true;
    for (auto& a : e.args) mark_nullable(a, table);
  }
  static void nullable_above_join(logical::Node& n, std::uint32_t table) {
    std::visit(
        [&](auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, logical::Join>) {
            return;
          } else {
            if constexpr (std::is_same_v<T, logical::Filter>) {
              for (auto& c : op.conjuncts) mark_nullable(c, table);
            } else if constexpr (std::is_same_v<T, logical::Project>) {
              for (auto& o : op.exprs) mark_nullable(o.expr, table);
            } else if constexpr (std::is_same_v<T, logical::Aggregate>) {
              for (auto& o : op.aggs) mark_nullable(o.expr, table);
              for (auto& g : op.group_by) mark_nullable(g, table);
              for (auto& g : op.dependent) mark_nullable(g, table);
            } else if constexpr (std::is_same_v<T, logical::Sort>) {
              for (auto& k : op.keys) mark_nullable(k.expr, table);
            }
            if constexpr (requires { op.input; }) nullable_above_join(*op.input, table);
          }
        },
        n.op);
  }

  // A select-list item an INSERT … SELECT binds against the column it
  // fills, as a VALUES item is (value): a constant, whose unknown literal
  // or NULL takes the column's type, and a $n, typed by the column.
  static auto assigned_later(const ast::Expr& e) -> bool { return is_constant(e) || e.kind == ast::Expr::Kind::Param; }

  // An INSERT … SELECT's select list as the values of the columns it fills,
  // checked as PostgreSQL checks them: their number (42601), then each in
  // order, a deferred item bound against its column, any other assigned to
  // it as SET assigns a value (assignment). Sets assigned_.
  void assign_outputs(const AssignTo& to, const std::vector<ast::Expr>& list, const std::vector<bool>& deferred,
                      std::vector<logical::Output>& targets, std::int32_t pos) {
    auto columns = to.columns;
    if (targets.size() > columns.size()) {
      throw SqlError{"INSERT has more expressions than target columns", list[columns.size()].pos};
    }
    if (to.listed && targets.size() < columns.size()) throw SqlError{"INSERT has more target columns than expressions", pos};
    columns.resize(targets.size());
    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (deferred[i]) {
        auto name = std::move(targets[i].name);
        targets[i] = {value(*to.table, list[i], *columns[i], Assigned::Values), std::move(name)};
      } else {
        targets[i].expr = assignment(std::move(targets[i].expr), *columns[i], list[i].pos, "INSERT … SELECT");
      }
    }
    assigned_ = std::move(columns);
  }

  // A select-list item of no aggregated query, named as PostgreSQL names
  // it: a column by its name, a CASE, COALESCE or NULLIF by the word, a
  // function by its own, $n::T by its type, any other expression ?column?.
  // PostgreSQL 17's FigureColname: an expression's output name and how
  // strongly it holds it (2: a column, a function, COALESCE, NULLIF, a
  // clock; 1: the type of a cast or "case"; 0: none, an operator, a
  // constant or a parameter). A cast whose operand's name is weaker than
  // 2 takes its type's name; CASE its ELSE's when that is strong. A
  // scalar subquery's is its column's, which plain_output binds.
  static auto figure_colname(const ast::Expr& e) -> std::pair<std::string, int> {
    using K = ast::Expr::Kind;
    switch (e.kind) {
      case K::Column: return {e.column, 2};
      case K::Func:
        if (is_operator_name(e.func)) return {"?column?", 0};
        if (e.func == "subscript") return figure_colname(e.args[0]);
        return {e.func, 2};
      case K::Coalesce: return {"coalesce", 2};
      case K::NullIf: return {"nullif", 2};
      case K::Clock: return {e.column.empty() ? e.func : e.column, 2};
      case K::Aggregate: return {aggregate_function(e.fn), 2};
      case K::Case:
        if (e.rhs) {
          if (auto r = figure_colname(*e.rhs); r.second > 1) return r;
        }
        return {"case", 1};
      case K::Cast: {
        auto r = figure_colname(*e.rhs);
        if (r.second <= 1) return {cast_name(e), 1};
        return r;
      }
      case K::Param:
      case K::Const:
      case K::Literal:
      case K::Add:
      case K::Sub:
      case K::Mul:
      case K::Div:
      case K::Star:
      case K::Plus:
      case K::Neg:
      case K::Compare:
      case K::IsNull:
      case K::Not:
      case K::And:
      case K::Or:
      case K::Subquery:
      case K::Default: break;
    }
    return {"?column?", 0};
  }

  // A cast's type as PostgreSQL names its column: an array's, its element's.
  static auto cast_name(const ast::Expr& e) -> std::string {
    return e.cast_type.ends_with("[]") ? e.cast_type.substr(0, e.cast_type.size() - 2) : e.cast_type;
  }

  auto plain_output(const ast::Expr& e, const Resolve& resolve) -> logical::Output {
    if (e.kind == ast::Expr::Kind::Clock) return clock(e);
    if (e.kind == ast::Expr::Kind::Subquery) return subquery_output(e);
    if (is_constant(e)) return constant_output(e);
    // A cast is named by PostgreSQL's FigureColname (figure_colname); of a
    // scalar subquery, by the subquery's column, bound once here.
    if (e.kind == ast::Expr::Kind::Cast && !param_cast(e)) {
      std::vector<const ast::Expr*> casts;
      const auto* inner = &e;
      while (inner->kind == ast::Expr::Kind::Cast) {
        casts.push_back(inner);
        inner = inner->rhs.get();
      }
      if (inner->kind == ast::Expr::Kind::Subquery) {
        auto out = subquery_output(*inner);
        for (auto it = casts.rbegin(); it != casts.rend(); ++it) out.expr = cast_of(**it, std::move(out.expr));
        return out;
      }
      return {value(e, resolve), figure_colname(e).first};
    }
    if (e.kind != ast::Expr::Kind::Column) {
      auto name = e.kind == ast::Expr::Kind::Case                       ? std::string{"case"}
                  : e.kind == ast::Expr::Kind::Coalesce                 ? std::string{"coalesce"}
                  : e.kind == ast::Expr::Kind::NullIf                   ? std::string{"nullif"}
                  : e.kind == ast::Expr::Kind::Func                     ? figure_colname(e).first
                  : param_cast(e)                                       ? cast_name(e)
                                                                        : std::string{"?column?"};
      return {value(e, resolve), name};
    }
    auto [t, c] = resolve(e);
    return {logical::column_of(t->id, *c), c->name};
  }

  // RETURNING's list over the row `t` wrote: a column of the row as
  // inserted or updated, or as it was before a DELETE (the plan binds the
  // one row it has in hand); * is every column. No aggregate (42803).
  auto returning(const Table& t, const std::vector<ast::Expr>& list) -> std::vector<logical::Output> {
    if (list.empty()) return {};
    ast::Select s;
    for (const auto& e : list) {
      if (e.kind == ast::Expr::Kind::Aggregate) {
        throw SqlError{"aggregate functions are not allowed in RETURNING", e.pos, kGroupingError};
      }
      s.targets.push_back(ast::clone(e));
      s.targets.back().alias = e.alias;
    }
    auto expanded = expand_stars(s, {&t});
    Resolve resolve = [&](const ast::Expr& e) -> std::pair<const Table*, const Column*> { return {&t, column(t, e)}; };
    std::vector<logical::Output> out;
    for (const auto& e : expanded) out.push_back(plain_output(e, resolve));
    named(expanded, out);
    return out;
  }

  // A select-list item's AS name is its output column's.
  static void named(const std::vector<ast::Expr>& list, std::vector<logical::Output>& targets) {
    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (!list[i].alias.empty()) targets[i].name = list[i].alias;
    }
  }

  // The select list with each * and `table`.* replaced by the columns it
  // stands for, in table order, hidden ones left out; a * over a join, the
  // join's columns (JoinScope), each USING or NATURAL column once.
  auto expand_stars(const ast::Select& s, const std::vector<const Table*>& from) -> std::vector<ast::Expr> {
    std::vector<ast::Expr> out;
    auto column_expr = [](const Table& t, const Column& c, std::int32_t pos) {
      ast::Expr e{ast::Expr::Kind::Column, c.name, 0, nullptr, nullptr, pos};
      e.table = t.name;
      return e;
    };
    for (const auto& e : s.targets) {
      if (e.kind != ast::Expr::Kind::Star) {
        out.push_back(ast::clone(e));
        out.back().alias = e.alias;
        continue;
      }
      if (!e.alias.empty()) throw SqlError{"syntax error at or near \"AS\"", e.pos};
      // Each column named by its relation: another may have a column of the name too.
      if (const auto* joined = joins_.level(from.size()); e.table.empty() && joined != nullptr) {
        for (const auto& c : *joined) out.push_back(column_expr(*c.table, *c.col, e.pos));
        continue;
      }
      auto any = false;
      for (const auto* t : from) {
        if (!e.table.empty() && e.table != t->name) continue;
        any = true;
        for (const auto& c : t->columns) {
          if (!c.hidden) out.push_back(column_expr(*t, c, e.pos));
        }
      }
      if (!any) throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
    }
    return out;
  }

  // A SELECT without FROM: one row of its items, under its LIMIT. An item
  // is any select-list expression with no column in it: a column is a
  // column of no table (42703), as in PostgreSQL.
  auto select_without_from(const ast::Select& s, const std::optional<AssignTo>& assign) -> logical::NodePtr {
    for (const auto& e : s.targets) {
      if (e.kind == ast::Expr::Kind::Star) throw SqlError{"SELECT * with no tables specified is not valid", e.pos};
    }
    if (!s.where.empty() || !s.group_by.empty() || !s.having.empty() || !s.order_by.empty() || s.for_update) {
      not_yet("a SELECT without FROM with WHERE, GROUP BY, HAVING, ORDER BY or FOR UPDATE", s.pos);
    }
    Resolve no_table = [](const ast::Expr& e) -> std::pair<const Table*, const Column*> {
      if (!e.table.empty()) throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
      throw SqlError{"column \"" + e.column + "\" does not exist", e.pos, kUndefinedColumn};
    };
    std::vector<logical::Output> targets;
    std::vector<bool> deferred(s.targets.size(), false);
    for (std::size_t i = 0; i < s.targets.size(); ++i) {
      const auto& e = s.targets[i];
      deferred[i] = assign && assigned_later(e);
      targets.push_back(deferred[i] ? logical::Output{logical::Expr{}, {}} : plain_output(e, no_table));
    }
    named(s.targets, targets);
    if (assign) assign_outputs(*assign, s.targets, deferred, targets, s.pos);
    auto rows = logical::node(logical::Project{logical::node(logical::OneRow{}), std::move(targets)});
    rows = limited(std::move(rows), s);
    return rows;
  }

  // An item's output name where it is no column, aggregate, clock or
  // subquery: PostgreSQL 17's FigureColname of a cast, else the function's
  // name, or ?column? for an operator, a constant or a parameter.
  static auto expression_name(const ast::Expr& e) -> std::string {
    switch (e.kind) {
      case ast::Expr::Kind::Cast: return figure_colname(e).first;
      case ast::Expr::Kind::Case: return "case";
      case ast::Expr::Kind::Coalesce: return "coalesce";
      case ast::Expr::Kind::NullIf: return "nullif";
      case ast::Expr::Kind::Func: return figure_colname(e).first;
      case ast::Expr::Kind::Column:
      case ast::Expr::Kind::Param:
      case ast::Expr::Kind::Const:
      case ast::Expr::Kind::Literal:
      case ast::Expr::Kind::Add:
      case ast::Expr::Kind::Sub:
      case ast::Expr::Kind::Mul:
      case ast::Expr::Kind::Div:
      case ast::Expr::Kind::Star:
      case ast::Expr::Kind::Plus:
      case ast::Expr::Kind::Neg:
      case ast::Expr::Kind::Compare:
      case ast::Expr::Kind::IsNull:
      case ast::Expr::Kind::Not:
      case ast::Expr::Kind::And:
      case ast::Expr::Kind::Or:
      case ast::Expr::Kind::Aggregate:
      case ast::Expr::Kind::Clock:
      case ast::Expr::Kind::Default:
      case ast::Expr::Kind::Subquery: break;
    }
    return "?column?";
  }

  // A GROUP BY key or SELECT DISTINCT item that is an expression of the
  // FROM's columns (docs/frontend_design.md, *GROUP BY of an expression*),
  // bound as a select item is and computed for each row; a constant or a
  // parameter is a key the same for every row, never dropped. Refused: a
  // type no sort key holds (jsonb, NUMERIC of no precision, 0A000), a CHAR
  // expression (#904, open question 9), random(), the time and a subquery
  // (42601), and an expression of a grouped view's columns, which live in
  // the plan's locals.
  auto group_expression(const ast::Expr& e, const Resolve& resolve, bool distinct) -> logical::Expr {
    const std::string what = distinct ? "SELECT DISTINCT" : "GROUP BY";
    std::function<const ast::Expr*(const ast::Expr&, const std::function<bool(const ast::Expr&)>&)> find =
        [&](const ast::Expr& x, const std::function<bool(const ast::Expr&)>& is) -> const ast::Expr* {
      if (is(x)) return &x;
      for (const auto* side : {x.lhs.get(), x.rhs.get()}) {
        if (side == nullptr) continue;
        if (const auto* found = find(*side, is)) return found;
      }
      for (const auto& a : x.args) {
        if (const auto* found = find(a, is)) return found;
      }
      return nullptr;
    };
    using K = ast::Expr::Kind;
    if (find(e, [](const ast::Expr& x) { return x.kind == K::Func && x.func == "random"; })) not_yet(what + " random()", e.pos);
    if (const auto* q = find(e, [](const ast::Expr& x) { return x.kind == K::Subquery; })) not_yet("a subquery in " + what, q->pos);
    if (const auto* c = find(e, [](const ast::Expr& x) { return x.kind == K::Clock; })) not_yet("the time in " + what, c->pos);
    auto derived = [&](const ast::Expr& x) { return x.kind == K::Column && Table::derived(resolve(x).first->id); };
    if (const auto* c = find(e, derived)) not_yet(what + " of an expression of a grouped view's columns", c->pos);
    // A bare $n is of the type its first use gave it, else text.
    if (e.kind == K::Param) text_if_untyped(e);
    auto g = e.kind == K::Param ? logical::param(e.param, params_[e.param].first->col->sql) : plain_output(e, resolve).expr;
    const auto* of = distinct ? "DISTINCT" : "GROUP BY";
    if (uncompared(g.type.kind)) refuse_uncompared(g.type, std::string{of} + " of", "value", e.pos);
    if (g.type.kind == SqlKind::Char && g.kind != logical::Expr::Kind::Column) {
      not_supported(std::string{of} + " of a CHAR expression other than a column", e.pos);
    }
    return g;
  }

  // The column e is a cast of, to that column's own type and modifier
  // (a::int4 of an INTEGER a, n::numeric(10,2) of a NUMERIC(10,2) n), cast
  // over cast: what PostgreSQL binds it to, the column itself; else null.
  // A relabel (s::varchar of a TEXT s) or any other operator is no column.
  auto bare_column(const ast::Expr& e, const Resolve& resolve) -> const ast::Expr* {
    using K = ast::Expr::Kind;
    if (e.kind != K::Cast) return nullptr;
    const auto* x = &e;
    while (x->kind == K::Cast) x = x->rhs.get();
    if (x->kind != K::Column) return nullptr;
    const auto& want = resolve(*x).second->sql;
    // A modifier on a type that keeps none (timestamptz(6)) is a coercion
    // PostgreSQL applies; NUMERIC of no precision is a NUMERIC column's own.
    auto modified = want.kind == SqlKind::Varchar || want.kind == SqlKind::Char || want.kind == SqlKind::Decimal ||
                    (want.kind == SqlKind::TextArray && want != unmodified_array(want));
    for (const auto* k = &e; k->kind == K::Cast; k = k->rhs.get()) {
      if (!k->cast_schema.empty()) return nullptr;
      if (k->cast_type == "numeric" && k->cast_typmods.empty()) {
        if (want.kind != SqlKind::Numeric) return nullptr;
        continue;
      }
      if (k->cast_typmods.empty() == modified) return nullptr;
      if (k->cast_type == "varchar" && want.kind != SqlKind::Varchar) return nullptr;
      if (cast_type(*k) != want) return nullptr;
    }
    return x;
  }

  // An ORDER BY key of an aggregated query that is no column: an expression
  // key written alike, or an aggregate call, which sorts the groups by its
  // value (AVG not yet: its quotient is numeric text no sort key holds).
  // Any other expression is 42803 at an ungrouped column, else 42601.
  auto grouped_order_key(const ast::OrderItem& o, const auto& key_of, const auto& check_grouped, const Resolve& resolve)
      -> logical::Expr {
    if (auto k = key_of(o.expr)) {
      if (unordered(k->type.kind)) refuse_uncompared(k->type, "ORDER BY", "value", o.pos);
      return std::move(*k);
    }
    if (o.expr.kind == ast::Expr::Kind::Aggregate) {
      auto agg = aggregate(aggregate_args(o.expr, resolve), o.expr).expr;
      if (agg.fn == logical::Expr::Fn::Avg) not_yet("ORDER BY AVG in a grouped or aggregated query", o.pos);
      return agg;
    }
    check_grouped(o.expr);
    not_yet("ORDER BY an expression in a grouped or aggregated query", o.pos);
  }

  // One HAVING conjunct: a grouped column, an expression key written alike
  // (key_of) or an aggregate call compared with a parameter, in either
  // order; an operand with an ungrouped column is 42803 (check_grouped). The parameter takes the column's type, or
  // the aggregate's: COUNT's and SUM's of a SMALLINT or INTEGER a BIGINT,
  // SUM's of a BIGINT or DECIMAL the numeric at its scale, checked as a
  // BIGINT is (compared_type), MIN's and MAX's their column's (of text,
  // text); SUM's, MIN's and MAX's of a DOUBLE PRECISION a double precision, compared in
  // PostgreSQL's float8 order. HAVING on AVG is not supported: its quotient
  // is numeric text (PhysType::Num), which a plan does not compare. An
  // operand computed from constants as the statement runs is a scalar
  // subquery of it, run once before the groups are read.
  auto having_conjunct(const ast::Compare& w, const auto& resolve, const auto& grouped, const auto& key_of,
                       const auto& check_grouped) -> logical::Expr {
    if (w.kind != ast::Compare::Kind::Compare) not_yet("HAVING with AND, OR, NOT, IS NULL, <>, BETWEEN, IN or a constant", w.pos);
    const auto* lhs = &w.lhs;
    const auto* rhs = &w.rhs;
    auto op = w.op;
    if (lhs->kind == ast::Expr::Kind::Param || is_constant(*lhs) ||
        (is_settled(*lhs) && !is_settled(*rhs) && rhs->kind != ast::Expr::Kind::Param)) {
      std::swap(lhs, rhs);
      op = mirrored(op);
    }
    auto constant = is_constant(*rhs);
    const auto settled = constant || is_settled(*rhs);
    // A text constant (a ::text cast, ||, lower()) beside a CHAR value:
    // PostgreSQL casts the CHAR to text, so the constant's trailing spaces
    // count. The CHAR's value is stored without its own, so it is compared
    // as bytes with the constant kept whole, as a TEXT. An untyped or
    // VARCHAR constant (folded as text) is compared as the CHAR, cut as a
    // literal is, as PostgreSQL's bpchar = bpchar is.
    auto compared_as = [&](const Column& c) -> const Column& {
      if (!constant || c.sql.kind != SqlKind::Char) return c;
      auto k = fold(*rhs);
      auto varchar = rhs->kind == ast::Expr::Kind::Cast && rhs->cast_type == "varchar";
      if (k.unknown || k.type.kind != SqlKind::Text || varchar) return c;
      synthetic_.push_back(Column{0, c.name, SqlType{SqlKind::Text}, PhysType::Bytes, true, {}});
      return synthetic_.back();
    };
    // The settled operand, compared with a value of type c.
    auto operand = [&](const Column& c) -> logical::Expr {
      if (constant) {
        const auto& as = compared_as(c);
        return fixed(coerce(fold(*rhs), as, false, op_text(op)), as.sql);
      }
      if (depth_ > 0) not_supported("an operand the HAVING of a subquery computes as the statement runs", rhs->pos);
      ast::Select once;
      once.targets.push_back(ast::clone(*rhs));
      const auto s = subquery(once, logical::Subquery::Kind::Value, rhs->pos);
      comparable(s.type, c, op_text(op), rhs->pos);
      return logical::param(s.param, subquery_param_type(s.type, c));
    };
    // An expression key written alike: the group's value of it, compared as
    // a value of the key's type.
    std::optional<logical::Expr> key;
    if (lhs->kind != ast::Expr::Kind::Column && lhs->kind != ast::Expr::Kind::Aggregate) {
      key = key_of(*lhs);
      if (!key) check_grouped(*lhs);
    }
    if ((lhs->kind != ast::Expr::Kind::Column && lhs->kind != ast::Expr::Kind::Aggregate && !key) ||
        (rhs->kind != ast::Expr::Kind::Param && !settled)) {
      throw SqlError{"HAVING must compare a grouped column or an aggregate with a parameter or a constant", w.pos};
    }
    if (key) {
      synthetic_.push_back(Column{0, "?column?", key->type, key->phys(), true, {}});
      const auto& as = synthetic_.back();
      if (settled) return comparison(op, std::move(*key), operand(as), w.pos);
      auto sql = having_param(rhs->param, as.type, rhs->pos, as, 0);
      return comparison(op, std::move(*key), logical::param(rhs->param, sql), w.pos);
    }
    if (lhs->kind == ast::Expr::Kind::Column) {
      auto [t, c] = resolve(*lhs);
      auto g = grouped(*t, *c, lhs->pos);
      if (settled) return comparison(op, std::move(g), operand(*c), w.pos);
      auto sql = having_param(rhs->param, c->type, rhs->pos, *c, t->id);
      return comparison(op, std::move(g), logical::param(rhs->param, sql), w.pos);
    }
    // The call is the plan's aggregate of the groups that the select list's
    // alike call is (the planner finds it by its bound expression), or one of
    // its own.
    const Column* arg = nullptr;
    std::uint32_t table_id = 0;
    if (!lhs->star && lhs->args.at(0).kind == ast::Expr::Kind::Column) {
      auto [t, c] = resolve(lhs->args[0]);
      arg = c;
      table_id = t->id;
    }
    auto agg = aggregate(aggregate_args(*lhs, resolve), *lhs);
    if (agg.expr.fn == logical::Expr::Fn::Avg) throw SqlError{"HAVING on AVG is not supported yet", lhs->pos};
    // MIN or MAX of text is compared as text whatever its argument (a
    // VARCHAR's, a NAME's: PostgreSQL's max(text)); of a CHAR(n) column as
    // the column is, so a parameter is refused as one compared with it.
    const auto text = agg.expr.fn != logical::Expr::Fn::Count && agg.expr.type.kind == SqlKind::Text;
    const auto phys = agg.expr.phys();
    const Column* as = arg;
    if (agg.expr.fn == logical::Expr::Fn::Count || agg.expr.fn == logical::Expr::Fn::Sum ||
        agg.expr.fn == logical::Expr::Fn::ArrayAgg || arg == nullptr || text) {
      synthetic_.push_back(Column{0, agg.name, agg.expr.type, phys, true, {}});
      as = &synthetic_.back();
    }
    if (settled) return comparison(op, std::move(agg.expr), operand(*as), w.pos);
    auto sql = having_param(rhs->param, phys, rhs->pos, *as, table_id);
    return comparison(op, std::move(agg.expr), logical::param(rhs->param, sql), w.pos);
  }

  // A HAVING parameter is typed by its first use, as PostgreSQL types it:
  // the WHERE is bound first, so a $n it compares already has its type, and
  // the HAVING compares its key or aggregate with that. Where both are
  // integers of scale 0 (SMALLINT, INTEGER, BIGINT, a DECIMAL of scale 0) the
  // comparison is exact whatever the value, so it takes the first use's type
  // and range check; any other pair is refused, as two uses of one $n are
  // (use_param). Its SQL type.
  auto having_param(std::uint32_t n, PhysType t, std::int32_t pos, const Column& as, std::uint32_t table) -> SqlType {
    auto integral = [](SqlType s) {
      return s.kind == SqlKind::SmallInt || s.kind == SqlKind::Integer || s.kind == SqlKind::BigInt ||
             (s.kind == SqlKind::Decimal && s.scale == 0);
    };
    if (n < params_.size() && params_[n].first && params_[n].first->phys == PhysType::I64 && t == PhysType::I64 &&
        integral(params_[n].first->col->sql) && integral(as.sql)) {
      return params_[n].first->col->sql;
    }
    use_param(n, t, pos, as, table, Use::Compared);
    return as.sql;
  }


  // 42803, in PostgreSQL's words.
  [[noreturn]] static void ungrouped(const Table& t, const std::string& col, std::int32_t pos) {
    throw SqlError{"column \"" + t.name + "." + col + "\" must appear in the GROUP BY clause or be used in an aggregate function",
                   pos, kGroupingError};
  }

  // Every parameter from $1 to the highest used must have a type.
  auto param_types(std::int32_t pos) const -> std::vector<PhysType> {
    std::vector<PhysType> out;
    for (std::size_t i = 0; i < params_.size(); ++i) {
      if (!params_[i].first) throw SqlError{"could not determine data type of parameter $" + std::to_string(i + 1), pos, kIndeterminateDatatype};
      out.push_back(params_[i].first->phys);
    }
    return out;
  }

  // For each parameter compared with or added to a column, what the
  // pre-plan range check checks it against (use_param).
  auto param_sql() const -> std::vector<std::optional<SqlType>> {
    std::vector<std::optional<SqlType>> out;
    for (const auto& p : params_) {
      out.push_back(p.range);
    }
    return out;
  }

  auto role_of(std::uint32_t n) const -> ParamInfo::Role {
    auto r = roles_.find(n);
    return r == roles_.end() ? ParamInfo::Role::Value : r->second;
  }

  // Every parameter has a first use once param_types() has passed.
  auto param_info() const -> std::vector<ParamInfo> {
    std::vector<ParamInfo> out;
    for (std::uint32_t i = 0; i < params_.size(); ++i) {
      out.push_back({params_[i].first->col->sql, params_[i].assigned_only, role_of(i)});
    }
    return out;
  }

  auto param_table() const -> std::vector<std::uint32_t> {
    std::vector<std::uint32_t> out;
    for (const auto& p : params_) {
      // A refusal names the table the rows are in, not an instance of it.
      // A derived relation's, the table its query reads first.
      if (Table::derived(p.table)) {
        out.push_back(derived_.at(p.table - Table::kDerivedBase).source);
        continue;
      }
      out.push_back(p.table >= Table::kInstanceBase ? instances_.at(p.table - Table::kInstanceBase)->source : p.table);
    }
    return out;
  }

  // A cursor's query is a simple scan of one table (ast::Select::row_key):
  // select() appended the table's primary key to the result, key_columns()
  // of it, as hidden trailing columns.
  [[nodiscard]] auto key_columns() const -> std::uint32_t { return key_columns_; }
  [[nodiscard]] auto key_table() const -> std::uint32_t { return key_table_; }
  // The query reads a view, whose rows are no table's: no key is added.
  void forbid_row_key() { row_key_allowed_ = false; }

  // INSERT … SELECT: the next select() binds its rows as the values of
  // `table`'s `columns`, in order (assign_outputs).
  void assign(AssignTo to) { assign_ = std::move(to); }
  // The columns the select()'s outputs fill, one per output.
  [[nodiscard]] auto take_assigned() -> std::vector<const Column*> { return std::move(assigned_); }

private:
  // A parameter's type from its uses, which all agree.
  struct ParamUse {
    // Its first use, which gives it its physical type and its SQL type. The
    // three are set together, so a typed parameter always has a column.
    struct FirstUse {
      PhysType phys;
      const Column* col;
      Use use;
      bool bare;          // a bare item of an assignment list (use_param)
      std::int32_t pos;
    };
    std::optional<FirstUse> first;
    std::uint32_t list{0};  // the assignment list of its first use, 0 for none
    bool deduced{false};    // used inside an expression in that list (inconsistent_param)
    std::optional<SqlType> range;  // what the pre-plan range check checks: none if only an INSERT assigns it
    std::uint32_t table{0};        // the table of the column `range` comes from
    bool assigned_only{true};      // every use an assignment
  };

  // Whether every value inside range a is inside range b, two ranges of one
  // parameter: of one SQL type, so they differ only by a modifier, or one is
  // a DECIMAL's and the other the BIGINT range its comparison takes.
  static auto within(SqlType a, SqlType b) -> bool {
    if (a.kind == SqlKind::Decimal) return b.kind != SqlKind::Decimal || a.precision <= b.precision;
    if (a.kind == SqlKind::Varchar) return b.kind != SqlKind::Varchar || a.length <= b.length;
    return b.kind != SqlKind::Decimal && b.kind != SqlKind::Varchar;
  }

  // The parameter's range becomes `r` where r is narrower: it is checked
  // against the narrowest of its uses, in whatever order they come, and a
  // refusal names that use's table.
  static void narrow(ParamUse& p, SqlType r, std::uint32_t table) {
    if (p.range && (!within(r, *p.range) || within(*p.range, r))) return;
    p.range = r;
    p.table = table;
  }

  const Catalog& cat_;
  std::uint32_t own_params_;
  std::optional<AssignTo> assign_;          // see assign()
  std::vector<const Column*> assigned_;     // see take_assigned()
  bool row_key_allowed_{true};
  std::uint32_t key_columns_{0};
  std::uint32_t key_table_{0};
  JoinScope joins_;  // the join being bound: its columns, as unqualified names see them (join_scope)
  std::vector<std::unique_ptr<Table>> instances_;  // see instance()
  // The derived relations bound (derived_relation): each table, the plan
  // of its query until select() takes it, and the table its first FROM item
  // reads, which a refusal of a parameter compared with its column names.
  struct DerivedRelation {
    std::unique_ptr<Table> table;
    logical::NodePtr plan;
    std::uint32_t source{0};
  };
  std::vector<DerivedRelation> derived_;
  std::uint32_t unnests_{0};  // the unnest relations taken, one per FROM item
  std::vector<std::uint32_t> resolved_;
  std::vector<ViewName> resolved_names_;
  std::vector<ParamUse> params_;
  std::size_t fixed_params_{0};      // $1 .. $fixed_params_ were typed by fix_params
  std::deque<Column> typed_params_;  // what a $n typed by its place (call_value) is used as; never moves
  std::vector<Datum> fixed_;  // the constants' values, $own_params_ + 1 onwards
  std::vector<std::uint32_t> null_consts_;  // the slots of NULL constants among them (strict_null)
  std::map<std::uint32_t, ParamInfo::Role> roles_;  // ParamInfo::role of the $n that have one: its first use's
  std::optional<logical::Expr> default_config_;     // default_config's
  std::optional<Left> left_;  // the operand value() is about to read, already bound (left_type)
  std::vector<PhysType> fixed_types_;
  std::vector<SqlType> fixed_sql_;
  std::vector<ClockSlot> clocks_;
  std::vector<logical::Subquery> subqueries_;  // in the order bound; InSet names one by its index
  std::string stored_in_;  // what the expression bound is, one stored with a table (stored); else empty
  bool arrays_as_rows_{true};                  // whether ANY of an array may be a subquery (array_as_rows)
  int depth_{0};                               // inside a subquery: one more is refused
  std::vector<const Table*> scope_;            // the tables of the query being bound
  // The correlated subquery being bound (correlation): its query, the outer
  // query's tables, and the arguments it has taken so far.
  struct Correlation {
    const ast::Select* query;
    std::vector<const Table*> outer;
    std::vector<logical::Subquery::Arg> args;
  };
  std::optional<Correlation> correlating_;
  bool in_where_{false};  // binding a one-table query's WHERE (where)
  bool in_set_{false};    // binding an UPDATE's SET value (value)
  // The arguments of DISTINCT values bound in the query in hand, as written
  // and as bound (aggregate_arg); null outside a SELECT.
  using DistinctArgsSeen = std::vector<std::pair<ast::Expr, logical::Expr>>;
  DistinctArgsSeen* distinct_args_{nullptr};
  // The assignment list being bound (AssignmentList), 0 for none; its
  // parameters used inside an expression; those PostgreSQL types before it.
  std::uint32_t list_{0};
  std::uint32_t lists_{0};
  std::set<std::uint32_t> list_deducing_;
  std::set<std::uint32_t> typed_before_;
  bool in_set_arm_{false};  // binding an arm of a set operation (set_arm)
  // What a HAVING parameter compared with COUNT or SUM is typed by: no
  // column of a table, kept where a parameter's first use points.
  std::deque<Column> synthetic_;
};

// ------------------------------------------------------------------- views

// Each subquery slot of an expression or a WHERE conjunct, `f` called with
// the shared_ptr (const or not as `e` is).
template <typename E, typename F>
void subqueries_in(E& e, F& f) {
  if (e.subquery) f(e.subquery);
  if (e.lhs) subqueries_in(*e.lhs, f);
  if (e.rhs) subqueries_in(*e.rhs, f);
  for (auto& a : e.args) subqueries_in(a, f);
}

template <typename C, typename F>
void subqueries_in_compare(C& c, F& f) {
  subqueries_in(c.lhs, f);
  subqueries_in(c.rhs, f);
  if (c.subquery) f(c.subquery);
  for (auto& a : c.args) subqueries_in_compare(a, f);
}

template <typename S, typename F>
void each_subquery(S& s, F&& f) {
  for (auto& e : s.targets) subqueries_in(e, f);
  for (auto& e : s.group_by) subqueries_in(e, f);
  for (auto& c : s.where) subqueries_in_compare(c, f);
  for (auto& c : s.having) subqueries_in_compare(c, f);
  for (auto& o : s.order_by) subqueries_in(o.expr, f);
}

// A view's column in a reference: the select-list item it names, to take its
// place. nullopt: the reference is left as written.
using ColumnSwap = std::function<std::optional<ast::Expr>(ast::Expr&)>;

void qualify(ast::Expr& e, const std::string& table) {
  if (e.kind == ast::Expr::Kind::Column && e.table.empty()) {
    e.table = table;
  }
  if (e.lhs) qualify(*e.lhs, table);
  if (e.rhs) qualify(*e.rhs, table);
  for (auto& a : e.args) qualify(a, table);
}

void qualify(ast::Compare& c, const std::string& table) {
  using K = ast::Compare::Kind;
  switch (c.kind) {
    case K::Compare:
    case K::Like:
      qualify(c.lhs, table);
      qualify(c.rhs, table);
      break;
    case K::IsNull:
    case K::Quantified:
    case K::Value: qualify(c.lhs, table); break;
    case K::And:
    case K::Or:
    case K::Not:
      for (auto& a : c.args) qualify(a, table);
      break;
    case K::Exists:
    case K::Const: break;
  }
}

// Replaces each column of `e` that `swap` answers for, an aggregate's
// argument's among them. A subquery is left: it reads no column of the
// query around it.
void swap_columns(ast::Expr& e, const ColumnSwap& swap) {
  if (e.kind == ast::Expr::Kind::Column) {
    if (auto repl = swap(e)) {
      repl->pos = e.pos;
      e = std::move(*repl);
    }
    return;
  }
  if (e.lhs) swap_columns(*e.lhs, swap);
  if (e.rhs) swap_columns(*e.rhs, swap);
  for (auto& a : e.args) swap_columns(a, swap);
}

void swap_columns(ast::Compare& c, const ColumnSwap& swap) {
  using K = ast::Compare::Kind;
  switch (c.kind) {
    case K::Compare:
    case K::Like:
      swap_columns(c.lhs, swap);
      swap_columns(c.rhs, swap);
      break;
    case K::IsNull:
    case K::Quantified:
    case K::Value: swap_columns(c.lhs, swap); break;
    case K::And:
    case K::Or:
    case K::Not:
      for (auto& a : c.args) swap_columns(a, swap);
      break;
    case K::Exists:
    case K::Const: break;
  }
}

// The same column, one reference perhaps qualified and the other not.
auto same_column(const ast::Expr& a, const ast::Expr& b) -> bool {
  return a.column == b.column && (a.table == b.table || a.table.empty() || b.table.empty());
}

auto is_group_column(const ast::Expr& e, const std::vector<ast::Expr>& group) -> bool {
  return e.kind == ast::Expr::Kind::Column &&
         std::ranges::any_of(group, [&](const ast::Expr& g) { return same_column(e, g); });
}

// Whether `e` reads only columns of `group` and calls no aggregate.
auto over_group(const ast::Expr& e, const std::vector<ast::Expr>& group) -> bool {
  if (e.kind == ast::Expr::Kind::Column) return is_group_column(e, group);
  if (e.kind == ast::Expr::Kind::Aggregate) return false;
  return (!e.lhs || over_group(*e.lhs, group)) && (!e.rhs || over_group(*e.rhs, group)) &&
         std::ranges::all_of(e.args, [&](const ast::Expr& a) { return over_group(a, group); });
}

auto over_group(const ast::Compare& c, const std::vector<ast::Expr>& group) -> bool {
  using K = ast::Compare::Kind;
  switch (c.kind) {
    case K::Compare:
    case K::Like: return over_group(c.lhs, group) && over_group(c.rhs, group);
    case K::IsNull:
    case K::Quantified:
    case K::Value: return over_group(c.lhs, group);
    case K::And:
    case K::Or:
    case K::Not: return std::ranges::all_of(c.args, [&](const ast::Compare& a) { return over_group(a, group); });
    case K::Exists:
    case K::Const: return true;
  }
  return false;
}

// A view, expanded to base tables: its SELECT, and its column names, the
// select list's items in order (docs/frontend_design.md, *Views*).
struct ViewBody {
  ast::Select select;
  std::vector<std::string> names;
  // What the view's query reads itself, not what the views it reads read:
  // the tables the binder resolved and, for the view being created (depth
  // 0), the views the expander expanded. CREATE VIEW's dependencies.
  std::vector<std::uint32_t> reads;
  // Of those, each read by an unqualified name, and the schema the name
  // resolved to, once each: CREATE VIEW's stored names.
  std::vector<ViewName> resolved;
};

// A view's definition, as it is read at each use: its CREATE VIEW parsed,
// each unqualified relation name of its query, in every position, given
// the schema the view stores for it (docs/catalog_design.md, *Views resolve
// against what they were created against*, rule 3). Never a search: a name
// the view stores no schema for is an internal error. A view written before
// schemas stores none, and its names are public's, the only schema there was.
void stored_names(ast::Select& s, const View& v, const Catalog& cat) {
  if (s.set) {
    ast::SetOperation set{s.set->kind, s.set->all, ast::clone(s.set->left), ast::clone(s.set->right)};
    stored_names(set.left, v, cat);
    stored_names(set.right, v, cat);
    s.set = std::make_shared<const ast::SetOperation>(std::move(set));
    return;
  }
  for (auto& item : s.from) {
    if (!item.table.schema.empty() || !item.names_relation()) continue;
    auto it = std::ranges::find(v.names, item.table.name, &ViewName::name);
    if (it == v.names.end()) {
      throw SqlError{"view " + v.name + " has no stored resolution for " + item.table.name, -1, kInternalError};
    }
    item.table.schema = cat.schema_name(it->schema);
  }
  each_subquery(s, [&](std::shared_ptr<const ast::Select>& q) {
    auto copy = ast::clone(*q);
    stored_names(copy, v, cat);
    q = std::make_shared<const ast::Select>(std::move(copy));
  });
}

// Each unqualified relation name of a schema element's query, in every
// position, given the schema the path finds it in when that is the new one:
// the binder records the name with that schema, as a view's stored names.
void path_names(ast::Select& s, const std::function<void(ast::ObjectName&)>& on_path) {
  if (s.set) {
    ast::SetOperation set{s.set->kind, s.set->all, ast::clone(s.set->left), ast::clone(s.set->right)};
    path_names(set.left, on_path);
    path_names(set.right, on_path);
    s.set = std::make_shared<const ast::SetOperation>(std::move(set));
    return;
  }
  for (auto& item : s.from) {
    if (item.names_relation()) on_path(item.table);
  }
  each_subquery(s, [&](std::shared_ptr<const ast::Select>& q) {
    auto copy = ast::clone(*q);
    path_names(copy, on_path);
    q = std::make_shared<const ast::Select>(std::move(copy));
  });
}

auto view_definition(const View& v, const Catalog& cat) -> ast::CreateView {
  auto parsed = ast::parse(v.definition);
  auto* def = std::get_if<ast::CreateView>(&parsed);
  if (def == nullptr) throw SqlError{"the definition of view \"" + v.name + "\" is not a CREATE VIEW", -1};
  if (!v.public_names) stored_names(def->query, v, cat);
  return std::move(*def);
}

// A view's body, expanded, marked as the view's own: each FROM item of it,
// its subqueries' and a derived relation's among them, is of_view. A
// subquery shared by two places (an ORDER BY key written as a select item)
// stays one, so the binder still finds them alike.
// Whether FROM item `item` gives a column `name`: a table's visible column
// or a view's, under the names the item's alias gives the first of them, a
// derived relation's or a function's. An item that names no relation counts
// as having it: binding the query reports that.
auto item_column(const ast::FromItem& item, const std::string& name, const Catalog& cat) -> bool {
  if (std::ranges::contains(item.column_aliases, name)) return true;
  if (item.derived) return false;
  if (item.unnest) return std::ranges::contains(item.unnest_columns(), name);
  if (item.call) return item.call_column == name;
  auto past_aliases = [&](const std::vector<std::string>& columns) {
    for (std::size_t i = item.column_aliases.size(); i < columns.size(); ++i) {
      if (columns[i] == name) return true;
    }
    return false;
  };
  auto relation = lookup_name(item.table, cat);
  if (const auto* t = cat.table(relation)) {
    std::vector<std::string> columns;
    for (const auto& c : t->columns) {
      if (!c.hidden) columns.push_back(c.name);
    }
    return past_aliases(columns);
  }
  if (const auto* v = cat.view(relation)) return past_aliases(v->columns);
  return true;
}

// Whether `name` is a column of one of s's FROM items (item_column), as
// PostgreSQL 17 finds a GROUP BY name an input column before it looks at the
// select list; of a table, also PostgreSQL's system columns, which the layer
// has none of, so binding refuses the name (42703), never takes it for an
// output name.
constexpr std::array<std::string_view, 6> kSystemColumns{"ctid", "xmin", "xmax", "cmin", "cmax", "tableoid"};

auto input_column(const ast::Select& s, const std::string& name, const Catalog& cat) -> bool {
  return std::ranges::any_of(s.from, [&](const ast::FromItem& item) {
    if (item_column(item, name, cat)) return true;
    return !item.derived && item.names_relation() && cat.table(lookup_name(item.table, cat)) != nullptr &&
           std::ranges::contains(kSystemColumns, name);
  });
}

// An unaliased select item's output name, PostgreSQL 17's FigureColname: a
// scalar subquery's is its column's.
auto implicit_name(const ast::Expr& e) -> std::string {
  if (e.kind == ast::Expr::Kind::Subquery) {
    if (e.exists) return "exists";
    const auto& q = *e.subquery;
    if (q.set || q.targets.size() != 1 || q.targets[0].kind == ast::Expr::Kind::Star) return "?column?";
    return q.targets[0].alias.empty() ? implicit_name(q.targets[0]) : q.targets[0].alias;
  }
  return Binder::figure_colname(e).first;
}

auto group_names_resolved(const ast::Select& s, const Catalog& cat) -> std::optional<ast::Select> {
  if (s.set) return std::nullopt;
  auto keys = ast::group_output_names(s, [&](const std::string& name) { return input_column(s, name, cat); }, implicit_name);
  if (!keys) return std::nullopt;
  auto out = ast::clone(s);
  out.group_by = std::move(*keys);
  return out;
}

// The functions a SELECT's FROM calls for one value (ast::FromItem::call),
// taken out of it: a relation of one row, one column, adds nothing to a join
// but the value beside each row, so each reference to its column is the call
// itself (docs/frontend_design.md, *A function in FROM*). As a view's, it is
// a rewrite of the statement: nothing after it sees such an item.
class CalledItems {
public:
  using Froms = std::vector<const std::vector<ast::FromItem>*>;

  // `around` are the FROMs of the queries around s, whose columns s may read.
  static void merge(ast::Select& s, const Catalog& cat, const Froms& around) {
    if (std::ranges::any_of(s.from, [](const ast::FromItem& item) { return item.call != nullptr; })) CalledItems{s, cat, around}.merged();
  }

private:
  static constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

  struct Call {
    std::size_t at;  // the item's, in FROM
    ast::Expr value;
    std::size_t reads_from{kNone};  // the first item whose columns the value reads
    bool read{false};
  };

  // The items a reference may name, first to last: an ON sees those of its own
  // join, a function's arguments those before it, all else each of them.
  struct Scope {
    std::size_t first{0}, end;
  };

  CalledItems(ast::Select& s, const Catalog& cat, const Froms& around) : s_{s}, from_{s.from}, cat_{cat}, around_{around} {}

  void merged() {
    for (const auto& item : from_) {
      if (item.derived || !item.names_relation()) continue;
      const auto relation = lookup_name(item.table, cat_);
      if (cat_.table(relation) != nullptr || cat_.view(relation) != nullptr) continue;
      throw SqlError{"relation \"" + item.table.written() + "\" does not exist", item.pos, kUndefinedTable};
    }
    for (std::size_t i = 0; i < from_.size(); ++i) {
      if (from_[i].call) add(i);
    }
    const Scope all{0, from_.size()};
    const ColumnSwap swap = [&](ast::Expr& ref) { return value_of(ref, {}, all); };
    stars();
    std::vector<std::string> output_names;
    for (auto& e : s_.targets) {
      const auto alias = e.alias;
      output_names.push_back(alias.empty() ? implicit_name(e) : alias);
      swap_columns(e, swap);
      e.alias = alias;
    }
    for (auto& c : s_.where) {
      const auto scope = c.on == 0 ? all : Scope{c.on_from, c.on + std::size_t{1}};
      const auto reaches_out = reads_before(c, scope);
      if (reaches_out && from_[c.on].kind != ast::JoinKind::Inner) {
        not_supported("the ON of an outer join that reads a function in FROM of an item before the join", c.pos);
      }
      const auto moved = c.on != 0 && (reaches_out || from_[c.on].call || std::ranges::all_of(from_ | std::views::take(c.on), is_call));
      swap_columns(c, [&](ast::Expr& ref) {
        if (moved) hold(ref, scope);
        return value_of(ref, {}, scope);
      });
      auto in_scope = [&](std::shared_ptr<const ast::Select>& q) { q = inside(*q, {}, scope); };
      subqueries_in_compare(c, in_scope);
      if (reaches_out) to_where(c);
    }
    for (auto& c : s_.having) swap_columns(c, swap);
    for (auto& g : s_.group_by) swap_columns(g, swap);
    for (auto& o : s_.order_by) swap_columns(o.expr, swap);
    auto in_all = [&](std::shared_ptr<const ast::Select>& q) { q = inside(*q, {}, all); };
    for (auto& e : s_.targets) subqueries_in(e, in_all);
    for (auto& c : s_.having) subqueries_in_compare(c, in_all);
    for (auto& g : s_.group_by) subqueries_in(g, in_all);
    for (auto& o : s_.order_by) subqueries_in(o.expr, in_all);
    for (std::size_t i = 0; i < output_names.size(); ++i) {
      auto& e = s_.targets[i];
      if (e.alias.empty() && implicit_name(e) != output_names[i]) e.alias = std::move(output_names[i]);
    }
    for (const auto& c : calls_) {
      if (!c.read) not_supported("a function in FROM whose value the query does not read", from_[c.at].pos);
    }
    take_out();
  }

  static auto is_call(const ast::FromItem& item) -> bool { return item.call != nullptr; }

  // Whether an ON of `scope` reads a function whose value reads an item
  // before its join. Of an inner join it is the WHERE's as well, where every
  // item is read.
  auto reads_before(const ast::Compare& c, Scope scope) -> bool {
    auto out = false;
    each_expression(c, [&](const ast::Expr& e) {
      if (e.kind != ast::Expr::Kind::Column) return;
      const auto* call = call_named(e, scope);
      out = out || (call != nullptr && call->reads_from < scope.first);
    });
    return out;
  }
  static void to_where(ast::Compare& c) {
    c.on = 0;
    c.on_from = 0;
    for (auto& a : c.args) to_where(a);
  }

  // The call of item i, its arguments' columns named by the items before it,
  // which they may read as a LATERAL item's.
  void add(std::size_t i) {
    const auto& item = from_[i];
    refuse_outer_join(i);
    refuse_joined_column(i);
    Call out{i, ast::clone(*item.call)};
    const Scope before{0, i};
    swap_columns(out.value, [&](ast::Expr& ref) -> std::optional<ast::Expr> {
      // A name of a later item is no name here, though the query around the
      // item sees it.
      if (named(ref, before).empty() && !named(ref, {i, from_.size()}).empty()) {
        if (std::ranges::any_of(around_, [&](const auto* from) {
              return std::ranges::any_of(*from, [&](const ast::FromItem& x) { return names(ref, x); });
            })) {
          not_supported("a function in FROM that reads a column of the query around it, whose name a later item of its FROM has,", ref.pos);
        }
        throw ref.table.empty() ? SqlError{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn}
                                : SqlError{"missing FROM-clause entry for table \"" + ref.table + "\"", ref.pos, kUndefinedTable};
      }
      hold(ref, before);
      if (const auto* call = call_named(ref, before)) {
        out.reads_from = std::min(out.reads_from, call->reads_from);
      } else if (const auto read = named(ref, before); !read.empty()) {
        out.reads_from = std::min(out.reads_from, read[0]);
      }
      return value_of(ref, {}, before);
    });
    calls_.push_back(std::move(out));
  }

  // The items of `scope` with the relation or the column `ref` names.
  auto named(const ast::Expr& ref, Scope scope) const -> std::vector<std::size_t> {
    std::vector<std::size_t> out;
    for (auto i = scope.first; i < scope.end; ++i) {
      if (names(ref, from_[i])) out.push_back(i);
    }
    return out;
  }
  auto names(const ast::Expr& ref, const ast::FromItem& item) const -> bool {
    return ref.table.empty() ? item_column(item, ref.column, cat_) : item.name() == ref.table;
  }
  auto call_named(const ast::Expr& ref, Scope scope) -> Call* {
    for (auto i : named(ref, scope)) {
      if (auto* c = call_at(i)) return c;
    }
    return nullptr;
  }

  // Names the relation of a column of `scope` whose place the rewrite
  // changes to one that sees every item.
  void hold(ast::Expr& ref, Scope scope) const {
    const auto found = named(ref, scope);
    if (found.empty() && !named(ref, {0, from_.size()}).empty()) throw out_of_reach(ref, scope);
    if (const auto owner = owner_of(ref, found); owner && !from_[*owner].call) ref.table = from_[*owner].name();
  }

  // The item, of those `found`, whose column `ref` is: the one, or the side
  // of a USING or NATURAL join that gives the joined column. nullopt where it
  // is ambiguous, or neither side's (FULL JOIN).
  auto owner_of(const ast::Expr& ref, const std::vector<std::size_t>& found) const -> std::optional<std::size_t> {
    std::optional<std::size_t> owner;
    for (const auto i : found) {
      if (!owner) {
        owner = i;
        continue;
      }
      const auto& x = from_[i];
      const auto joined = ref.table.empty() && x.join_from <= *owner && (x.natural || std::ranges::contains(x.using_columns, ref.column));
      if (!joined || x.kind == ast::JoinKind::Full) return std::nullopt;
      if (x.kind == ast::JoinKind::Right) owner = i;
    }
    return owner;
  }

  // A reference in an ON to an item of another join, as PostgreSQL has it:
  // the items before the join it knows of, those after it not.
  auto out_of_reach(const ast::Expr& ref, Scope scope) const -> SqlError {
    const auto before = named(ref, {0, scope.first});
    if (ref.table.empty()) {
      SqlError missing{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn};
      if (before.empty()) return missing;
      return std::move(missing).with_notes("There is a column named \"" + ref.column + "\" in table \"" + from_[before[0]].written +
                                               "\", but it cannot be referenced from this part of the query.",
                                           "");
    }
    if (before.empty()) return {"missing FROM-clause entry for table \"" + ref.table + "\"", ref.pos, kUndefinedTable};
    return SqlError{"invalid reference to FROM-clause entry for table \"" + ref.table + "\"", ref.pos, kUndefinedTable}.with_notes(
        "There is an entry for table \"" + ref.table + "\", but it cannot be referenced from this part of the query.", "");
  }

  auto call_at(std::size_t i) -> Call* {
    auto it = std::ranges::find(calls_, i, &Call::at);
    return it == calls_.end() ? nullptr : &*it;
  }

  // Whether the item is on a side of an outer join that gives NULLs, or is
  // all of the side that keeps its rows: without it the join is another.
  void refuse_outer_join(std::size_t i) const {
    const auto& item = from_[i];
    auto refused = item.kind != ast::JoinKind::Inner;
    for (auto j = i + 1; j < from_.size(); ++j) {
      const auto& after = from_[j];
      if (after.kind == ast::JoinKind::Inner || after.join_from > i) continue;
      const auto left = std::span{from_}.subspan(after.join_from, j - after.join_from);
      refused = refused || after.kind != ast::JoinKind::Left ||
                std::ranges::all_of(left, is_call);
    }
    if (refused) not_supported("an outer join of a function in FROM", item.pos);
  }

  // Whether the item's column is one a USING or NATURAL join joins by, its own
  // or a later one, or it is all of the side such a join looks for them in.
  void refuse_joined_column(std::size_t i) const {
    const auto& item = from_[i];
    auto merges = [](const ast::FromItem& x) { return x.natural || !x.using_columns.empty(); };
    auto refused = merges(item);
    for (auto j = i + 1; j < from_.size(); ++j) {
      const auto& after = from_[j];
      if (!merges(after) || after.join_from > i) continue;
      const auto joined = after.natural ? item_column(after, item.call_column, cat_)
                                        : std::ranges::contains(after.using_columns, item.call_column);
      refused = refused || joined || std::ranges::all_of(std::span{from_}.subspan(after.join_from, j - after.join_from), is_call);
    }
    if (refused) not_supported("USING or NATURAL join of a function in FROM", item.pos);
  }

  // What replaces `ref`: a call's value, where it is a call's column. `inner`
  // are the subqueries' FROMs around the reference, whose names come first.
  auto value_of(const ast::Expr& ref, const Froms& inner, Scope scope) -> std::optional<ast::Expr> {
    if (std::ranges::any_of(inner, [&](const auto* from) {
          return std::ranges::any_of(*from, [&](const ast::FromItem& x) { return names(ref, x); });
        })) {
      return std::nullopt;
    }
    const auto found = named(ref, scope);
    if (found.empty()) {
      if (call_named(ref, {0, from_.size()}) != nullptr) throw out_of_reach(ref, scope);
      if (ref.table.empty() && std::ranges::any_of(calls_, [&](const Call& c) { return from_[c.at].name() == ref.column; })) {
        not_supported("the name of a function in FROM as its row, for the name of its column", ref.pos);
      }
      return std::nullopt;
    }
    auto* c = call_named(ref, scope);
    if (c == nullptr) return std::nullopt;
    if (ref.column != from_[c->at].call_column) {
      throw SqlError{"column " + ref.table + "." + ref.column + " does not exist", ref.pos, kUndefinedColumn};
    }
    if (found.size() > 1) throw SqlError{"column reference \"" + ref.column + "\" is ambiguous", ref.pos, kAmbiguousColumn};
    if (!inner.empty() && c->reads_from != kNone) not_supported("a subquery that reads a function in FROM of a row's columns", ref.pos);
    c->read = true;
    return ast::repeated(c->value);
  }

  // A subquery of the query, or of one of its subqueries.
  auto inside(const ast::Select& in, Froms inner, Scope scope) -> std::shared_ptr<const ast::Select> {
    // A GROUP BY name its own FROM does not have is its select item's, before
    // it is a column of the query around it.
    auto grouped = group_names_resolved(in, cat_);
    auto q = grouped ? std::move(*grouped) : ast::clone(in);
    if (q.set) {
      const auto& set = *in.set;
      q.set = std::make_shared<const ast::SetOperation>(
          ast::SetOperation{set.kind, set.all, ast::clone(*inside(set.left, inner, scope)), ast::clone(*inside(set.right, inner, scope))});
    }
    inner.push_back(&in.from);
    const ColumnSwap swap = [&](ast::Expr& ref) { return value_of(ref, inner, scope); };
    for (auto& e : q.targets) {
      const auto alias = e.alias;
      swap_columns(e, swap);
      e.alias = alias;
    }
    for (auto& c : q.where) swap_columns(c, swap);
    for (auto& c : q.having) swap_columns(c, swap);
    for (auto& g : q.group_by) swap_columns(g, swap);
    for (auto& o : q.order_by) swap_columns(o.expr, swap);
    for (auto& item : q.from) {
      for (auto* held : {&item.call, &item.unnest}) {
        if (!*held) continue;
        auto e = ast::clone(**held);
        swap_columns(e, swap);
        *held = std::make_shared<const ast::Expr>(std::move(e));
      }
    }
    each_subquery(q, [&](std::shared_ptr<const ast::Select>& nested) { nested = inside(*nested, inner, scope); });
    return std::make_shared<const ast::Select>(std::move(q));
  }

  // The items' columns where a star stands for them, in FROM's order.
  void stars() {
    const auto merges = std::ranges::any_of(from_, [](const ast::FromItem& x) { return x.natural || !x.using_columns.empty(); });
    const auto last_table = std::ranges::find_last_if(from_, [](const ast::FromItem& x) { return x.call == nullptr; }).begin();
    const auto tables_first = std::none_of(from_.begin(), last_table, [](const ast::FromItem& x) { return x.call != nullptr; });
    std::vector<ast::Expr> out;
    for (auto& e : s_.targets) {
      const auto star = e.kind == ast::Expr::Kind::Star;
      const auto whole = star && e.table.empty();
      const auto named = [&](const ast::FromItem& x) { return whole || x.name() == e.table; };
      if (!star || std::ranges::none_of(from_, [&](const ast::FromItem& x) { return x.call && named(x); })) {
        out.push_back(std::move(e));
        continue;
      }
      if (merges && !tables_first) not_supported("a * over USING or NATURAL and a function before it in FROM", e.pos);
      if (whole && tables_first && last_table != from_.end()) out.push_back(ast::clone(e));
      for (const auto& x : from_) {
        if (!named(x) || (x.call == nullptr && tables_first)) continue;
        auto column = ast::clone(e);
        column.table = x.name();
        if (x.call) {
          column.kind = ast::Expr::Kind::Column;
          column.column = x.call_column;
        }
        out.push_back(std::move(column));
      }
    }
    s_.targets = std::move(out);
  }

  // FROM without the items, and the joins' places in it. An ON of an item is
  // the WHERE's: its join is inner.
  void take_out() {
    std::vector<std::uint32_t> places;  // of each item, or of the first kept one after it
    std::vector<ast::FromItem> kept;
    for (const auto& item : from_) {
      places.push_back(static_cast<std::uint32_t>(kept.size()));
      if (!item.call) kept.push_back(item);
    }
    for (auto& item : kept) item.join_from = places[item.join_from];
    std::function<void(ast::Compare&)> place = [&](ast::Compare& c) {
      const auto called = from_[c.on].call != nullptr;
      c.on_from = called ? 0 : places[c.on_from];
      c.on = called ? 0 : places[c.on];
      for (auto& a : c.args) place(a);
    };
    for (auto& c : s_.where) place(c);
    s_.from = std::move(kept);
  }

  ast::Select& s_;
  const std::vector<ast::FromItem> from_;  // as written
  const Catalog& cat_;
  const Froms& around_;
  std::vector<Call> calls_;
};

class ViewMarker {
public:
  void select(ast::Select& s) {
    if (s.set) {
      ast::SetOperation set{s.set->kind, s.set->all, ast::clone(s.set->left), ast::clone(s.set->right)};
      select(set.left);
      select(set.right);
      s.set = std::make_shared<const ast::SetOperation>(std::move(set));
      return;
    }
    for (auto& item : s.from) {
      item.of_view = true;
      if (item.derived) item.derived = marked(item.derived);
    }
    each_subquery(s, [&](std::shared_ptr<const ast::Select>& q) { q = marked(q); });
  }

private:
  auto marked(const std::shared_ptr<const ast::Select>& q) -> std::shared_ptr<const ast::Select> {
    if (auto it = done_.find(q.get()); it != done_.end()) return it->second;
    auto copy = ast::clone(*q);
    select(copy);
    auto out = std::make_shared<const ast::Select>(std::move(copy));
    done_.emplace(q.get(), out);
    return out;
  }

  std::map<const ast::Select*, std::shared_ptr<const ast::Select>> done_;
};

// Expands the views a statement reads before it is bound, so the binder,
// planner and plans see base tables alone: a FROM that names a view takes the
// view's FROM and WHERE, and each reference to one of its columns the
// select-list item the column is. The view's text is parsed and bound at each
// use, so it is checked against the tables as they are then.
class ViewExpander {
public:
  explicit ViewExpander(const Catalog& cat) : cat_{cat} {}

  [[nodiscard]] auto used() const -> const std::vector<std::uint32_t>& { return used_; }

  // A list of expressions copied, each with its AS name.
  static auto cloned(const std::vector<ast::Expr>& list) -> std::vector<ast::Expr> {
    std::vector<ast::Expr> out;
    for (const auto& e : list) {
      out.push_back(ast::clone(e));
      out.back().alias = e.alias;
    }
    return out;
  }

  // The statement with its views expanded; nullopt where it reads none.
  [[nodiscard]] auto statement(const ast::Statement& stmt) -> std::optional<ast::Statement> {
    if (const auto* s = std::get_if<ast::Select>(&stmt)) {
      if (!mentions(*s)) return std::nullopt;
      return std::optional<ast::Statement>{std::in_place, std::in_place_type<ast::Select>, expand(*s)};
    }
    if (const auto* i = std::get_if<ast::Insert>(&stmt)) {
      const auto* view = cat_.view(lookup_name(i->table, cat_));
      auto found = view != nullptr;
      ast::Insert out{i->table, i->columns, {}, i->pos, cloned(i->returning), i->query, i->on_conflict, {}};
      if (i->query && mentions(*i->query)) {
        out.query = std::make_shared<const ast::Select>(expand(*i->query));
        found = true;
      }
      auto expand_slot = [&](std::shared_ptr<const ast::Select>& q) {
        if (!mentions(*q)) return;
        q = std::make_shared<const ast::Select>(expand(*q));
        found = true;
      };
      for (const auto& row : i->rows) {
        out.rows.push_back(cloned(row));
        for (auto& e : out.rows.back()) subqueries_in(e, expand_slot);
      }
      if (view != nullptr) into_base_table(out, *view);
      for (auto& e : out.returning) subqueries_in(e, expand_slot);
      if (!found) return std::nullopt;
      return std::optional<ast::Statement>{std::in_place, std::in_place_type<ast::Insert>, std::move(out)};
    }
    if (const auto* u = std::get_if<ast::Update>(&stmt)) {
      ast::Update out{u->table, {}, {}, u->pos, u->current_of};
      for (const auto& a : u->set) out.set.push_back({a.column, ast::clone(a.value), a.pos});
      for (const auto& c : u->where) out.where.push_back(ast::clone(c));
      out.returning = cloned(u->returning);
      if (!rewrite(out.table, out.set, out.where, out.returning)) return std::nullopt;
      return std::optional<ast::Statement>{std::in_place, std::in_place_type<ast::Update>, std::move(out)};
    }
    if (const auto* d = std::get_if<ast::Delete>(&stmt)) {
      ast::Delete out{d->table, {}, d->pos, d->current_of};
      for (const auto& c : d->where) out.where.push_back(ast::clone(c));
      out.returning = cloned(d->returning);
      std::vector<ast::Assignment> none;
      if (!rewrite(out.table, none, out.where, out.returning)) return std::nullopt;
      return std::optional<ast::Statement>{std::in_place, std::in_place_type<ast::Delete>, std::move(out)};
    }
    return std::nullopt;
  }

  // A view's body from its defining SELECT and column list: expanded, its
  // stars written out, its columns named and checked.
  auto describe(const ast::Select& query, const std::vector<std::string>& columns) -> ViewBody {
    auto top = depth_ == 0;
    if (top) {
      views_read_.clear();
      view_names_read_.clear();
    }
    ViewBody b{expand(query), {}, {}, {}};
    Binder scratch{cat_, 0};
    if (!b.select.set &&
        std::ranges::any_of(b.select.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Star; })) {
      b.select.targets = scratch.expand_stars(b.select, scratch.relations(b.select));
    }
    auto root = scratch.select(b.select);
    for (const auto& out : Binder::outputs_of(*root)) b.names.push_back(out.name);
    if (!b.select.set && b.names.size() != b.select.targets.size()) {
      throw std::logic_error{"a view's columns are not its select list"};
    }
    if (columns.size() > b.names.size()) {
      throw SqlError{"CREATE VIEW specifies more column names than columns", b.select.pos};
    }
    std::ranges::copy(columns, b.names.begin());
    b.reads = scratch.resolved_relations();
    if (top) {
      b.reads.insert(b.reads.end(), views_read_.begin(), views_read_.end());
      auto all = scratch.resolved_names();
      all.insert(all.end(), view_names_read_.begin(), view_names_read_.end());
      for (auto& n : all) {
        auto same = std::ranges::find(b.resolved, n.name, &ViewName::name);
        if (same == b.resolved.end()) {
          b.resolved.push_back(std::move(n));
        } else if (same->schema != n.schema) {
          throw std::logic_error{"one unqualified name of a view resolved to two schemas"};
        }
      }
    }
    for (std::size_t i = 0; i < b.names.size(); ++i) {
      if (std::ranges::find(b.names, b.names[i]) != b.names.begin() + static_cast<std::ptrdiff_t>(i)) {
        throw SqlError{"column \"" + b.names[i] + "\" specified more than once", b.select.pos, kDuplicateColumn};
      }
    }
    return b;
  }

  // CREATE VIEW … WITH CHECK OPTION: refused (0A000, PostgreSQL's message,
  // the reason as its HINT) unless INSERT could write through the view
  // and each view below it, and the view has a column of its relation's;
  // then the WHERE conjuncts a write through it would check, over the
  // table, which the caller binds to refuse one the plan could not
  // evaluate.
  auto creation_checks(const ast::Select& query, std::uint8_t option, std::int32_t pos)
      -> std::pair<const Table*, std::vector<ast::Insert::ViewCheck>> {
    refuse_not_updatable(query, pos);
    auto plain = [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Column || e.kind == ast::Expr::Kind::Star; };
    if (std::ranges::none_of(query.targets, plain)) {
      throw SqlError{"WITH CHECK OPTION is supported only on automatically updatable views", pos, kFeatureNotSupported}.with_notes(
          "", "Views that have no updatable columns are not automatically updatable.");
    }
    std::vector<Level> chain;
    chain.push_back(level_of(nullptr, ast::clone(query)));
    for (auto& l : levels_below(query.from[0].table, pos)) chain.push_back(std::move(l));
    const auto* table = cat_.table(lookup_name(chain.back().query.from[0].table, cat_));
    if (table == nullptr) throw std::logic_error{"an updatable view's chain ends at no table"};
    return {table, checked_wheres(chain, option)};
  }

private:
  static constexpr int kMaxDepth = 16;

  // INSERT INTO view: written to the view's one base table, as PostgreSQL's
  // automatically updatable views are (docs/frontend_design.md, *Views*).
  // The view's columns the statement fills become the base columns they
  // are, its RETURNING the view's columns over the row written. The WHERE
  // of each view of the chain its check options check is mapped to the
  // table's columns, into `view_checks` (docs/catalog_design.md, *WITH CHECK
  // OPTION*); no other view's WHERE applies. Errors come in
  // PostgreSQL's order: the column list, the row's width, the view's shape
  // (55000), each column filled (0A000), two filling one base column (42601).
  void into_base_table(ast::Insert& s, const View& v) {
    if (s.on_conflict) not_supported("INSERT … ON CONFLICT into a view", s.on_conflict->pos);
    const auto& b = body(v);
    std::vector<std::string> filled;
    if (s.columns.empty()) {
      auto width = s.query ? query_width(*s.query) : s.rows.front().size();
      if (width > v.columns.size()) throw SqlError{"INSERT has more expressions than target columns", s.pos};
      filled.assign(v.columns.begin(), v.columns.begin() + static_cast<std::ptrdiff_t>(width));
    } else {
      for (const auto& name : s.columns) {
        if (std::ranges::find(v.columns, name) == v.columns.end()) {
          throw SqlError{"column \"" + name + "\" of relation \"" + v.name + "\" does not exist", s.pos, kUndefinedColumn};
        }
        if (std::ranges::contains(filled, name)) {
          throw SqlError{"column \"" + name + "\" specified more than once", s.pos, kDuplicateColumn};
        }
        filled.push_back(name);
      }
    }
    // Each view of the chain down to the table, its own definition as
    // written, as PostgreSQL rewrites them one at a time: its shape, then the
    // columns filled, each mapped to its relation's, which must differ.
    ast::ObjectName table{};
    std::vector<Level> chain;
    for (const auto* at = &v; at != nullptr;) {
      auto def = view_definition(*at, cat_);
      if (auto why = not_updatable(def.query); !why.empty()) {
        throw SqlError{"cannot insert into view \"" + at->name + "\"", s.pos, kObjectNotInPrerequisiteState}.with_notes(
            why, "To enable inserting into the view, provide an INSTEAD OF INSERT trigger or an unconditional ON INSERT DO INSTEAD rule.");
      }
      const auto& level = chain.emplace_back(level_of(at, std::move(def.query)));
      std::vector<std::string> next;
      for (const auto& name : filled) {
        const auto& e = level.items.at(static_cast<std::size_t>(std::ranges::find(at->columns, name) - at->columns.begin()));
        if (e.kind != ast::Expr::Kind::Column) {
          throw SqlError{"cannot insert into column \"" + name + "\" of view \"" + at->name + "\"", s.pos, kFeatureNotSupported}
              .with_notes("View columns that are not columns of their base relation are not updatable.", "");
        }
        auto k = std::ranges::find(level.named, e.column);
        if (k == level.named.end()) not_yet("inserting into a view column that is no column of its relation", s.pos);
        const auto& column = level.inner[static_cast<std::size_t>(k - level.named.begin())];
        if (std::ranges::contains(next, column)) throw SqlError{"multiple assignments to same column \"" + column + "\"", -1};
        next.push_back(column);
      }
      filled = std::move(next);
      table = level.query.from[0].table;
      at = cat_.view(lookup_name(table, cat_));
    }
    s.view_checks = checked_wheres(chain);
    // RETURNING reads the view's body, merged down to the table.
    const auto& item = b.select.from.at(0);
    const auto* base = cat_.table(lookup_name(item.table, cat_));
    if (base == nullptr || base != cat_.table(lookup_name(table, cat_))) throw std::logic_error{"an updatable view's body reads another table"};
    auto visible = relation_columns(table);
    auto base_name = [&](const std::string& column) {
      auto at = std::ranges::find(item.column_aliases, column);
      if (at == item.column_aliases.end()) return column;
      return visible.at(static_cast<std::size_t>(at - item.column_aliases.begin()));
    };
    auto item_of = [&](const std::string& name) -> const ast::Expr& {
      return b.select.targets.at(static_cast<std::size_t>(std::ranges::find(v.columns, name) - v.columns.begin()));
    };
    s.table = table;
    s.columns = std::move(filled);
    // RETURNING: * is the view's columns; each the item it is, over the base row.
    std::vector<ast::Expr> returning;
    for (auto& e : s.returning) {
      if (e.kind != ast::Expr::Kind::Star) {
        returning.push_back(std::move(e));
        continue;
      }
      if (!e.table.empty() && e.table != v.name) {
        throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
      }
      for (const auto& name : v.columns) returning.push_back(column_named(e, "", name));
    }
    auto to_base = [&](ast::Expr& ref) -> std::optional<ast::Expr> { return column_named(ref, "", base_name(ref.column)); };
    auto swap = [&](ast::Expr& ref) -> std::optional<ast::Expr> {
      if (!ref.table.empty() && ref.table != v.name) {
        throw SqlError{"missing FROM-clause entry for table \"" + ref.table + "\"", ref.pos, kUndefinedTable};
      }
      if (std::ranges::find(v.columns, ref.column) == v.columns.end()) {
        throw SqlError{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn};
      }
      auto out = ast::repeated(item_of(ref.column));
      swap_columns(out, to_base);
      return out;
    };
    for (auto& e : returning) {
      auto name = kept_name(e);
      swap_columns(e, swap);
      e.alias = std::move(name);
    }
    s.returning = std::move(returning);
  }

  // One view of the chain an INSERT writes through, from the view written
  // down to the table: its query, whose one FROM item is the relation
  // below; that relation's columns as it names them (`inner`) and as the
  // query does, through the item's column aliases (`named`); and the
  // query's select list, its stars written out, one item per view column.
  struct Level {
    const View* view{nullptr};  // null: a view being created
    ast::Select query;
    std::vector<std::string> inner, named;
    std::vector<ast::Expr> items;
  };

  auto level_of(const View* view, ast::Select query) const -> Level {
    Level l{view, std::move(query), {}, {}, {}};
    const auto& item = l.query.from[0];
    l.inner = relation_columns(item.table);
    l.named = l.inner;
    for (std::size_t k = 0; k < item.column_aliases.size() && k < l.named.size(); ++k) l.named[k] = item.column_aliases[k];
    for (const auto& e : l.query.targets) {
      if (e.kind != ast::Expr::Kind::Star) {
        l.items.push_back(ast::clone(e));
        continue;
      }
      for (const auto& name : l.named) l.items.push_back(column_named(e, "", name));
    }
    return l;
  }

  // The chain below a view's query, each view's own definition as written,
  // to the table; refused (0A000) where a view of it is one INSERT could
  // not write through, the check a check option makes at CREATE VIEW.
  auto levels_below(const ast::ObjectName& relation, std::int32_t pos) -> std::vector<Level> {
    std::vector<Level> out;
    for (const auto* at = cat_.view(lookup_name(relation, cat_)); at != nullptr;) {
      if (out.size() >= kMaxDepth) throw SqlError{"views are nested too deeply", -1, kFeatureNotSupported};
      auto def = view_definition(*at, cat_);
      refuse_not_updatable(def.query, pos);
      const auto& level = out.emplace_back(level_of(at, std::move(def.query)));
      at = cat_.view(lookup_name(level.query.from[0].table, cat_));
    }
    return out;
  }

  static void refuse_not_updatable(const ast::Select& q, std::int32_t pos) {
    if (auto why = not_updatable(q); !why.empty()) {
      throw SqlError{"WITH CHECK OPTION is supported only on automatically updatable views", pos, kFeatureNotSupported}.with_notes(
          "", why);
    }
  }

  // The WHERE conjuncts a write through `chain` checks, each over the
  // table's columns, innermost view first. Walking down from the view
  // written, a view's WHERE is checked if it has a check option or a view
  // above it is CASCADED. A view being created (no View) has its option in
  // `top`. A WHERE that reads a subquery or holds what the checked form
  // cannot write is refused (0A000).
  auto checked_wheres(const std::vector<Level>& chain, std::uint8_t top = kNoCheckOption) const
      -> std::vector<ast::Insert::ViewCheck> {
    // A column reference of level k's query, as an expression over the table.
    std::function<ast::Expr(std::size_t, const ast::Expr&)> down = [&](std::size_t k, const ast::Expr& ref) -> ast::Expr {
      const auto& l = chain[k];
      auto at = std::ranges::find(l.named, ref.column);
      if (at == l.named.end()) throw SqlError{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn};
      const auto& column = l.inner[static_cast<std::size_t>(at - l.named.begin())];
      if (k + 1 == chain.size()) return column_named(ref, "", column);
      const auto& below = chain[k + 1];
      auto i = static_cast<std::size_t>(std::ranges::find(below.view->columns, column) - below.view->columns.begin());
      auto e = ast::repeated(below.items.at(i));
      swap_columns(e, [&](ast::Expr& r) -> std::optional<ast::Expr> { return down(k + 1, r); });
      return e;
    };
    std::vector<ast::Insert::ViewCheck> out;
    auto cascaded = false;
    for (std::size_t k = 0; k < chain.size(); ++k) {
      const auto& l = chain[k];
      auto option = l.view != nullptr ? l.view->check_option : top;
      auto checked = cascaded || option != kNoCheckOption;
      if (option == kCascadedCheckOption) cascaded = true;
      if (!checked) continue;
      std::vector<ast::Insert::ViewCheck> own;
      for (const auto& w : l.query.where) {
        auto e = checked_expr(w);
        swap_columns(e, [&](ast::Expr& r) -> std::optional<ast::Expr> { return down(k, r); });
        own.push_back({l.view != nullptr ? l.view->id : 0, std::move(e)});
      }
      out.insert(out.begin(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
    }
    return out;
  }

  // A WHERE conjunct as a value, the form a CHECK constraint takes, which
  // the plan evaluates over the row written. A subquery, LIKE, EXISTS or
  // IN of a subquery is refused (0A000).
  static auto checked_expr(const ast::Compare& w) -> ast::Expr {
    using K = ast::Compare::Kind;
    auto node = [&](ast::Expr::Kind kind) { return ast::Expr{kind, {}, 0, nullptr, nullptr, w.pos}; };
    switch (w.kind) {
      case K::Compare: {
        auto e = node(ast::Expr::Kind::Compare);
        e.lhs = std::make_unique<ast::Expr>(ast::clone(w.lhs));
        e.rhs = std::make_unique<ast::Expr>(ast::clone(w.rhs));
        e.cmp = w.op == ast::Compare::Op::Eq ? ast::ValueCompare::Eq
                : w.op == ast::Compare::Op::Lt ? ast::ValueCompare::Lt
                : w.op == ast::Compare::Op::Le ? ast::ValueCompare::Le
                : w.op == ast::Compare::Op::Gt ? ast::ValueCompare::Gt
                                               : ast::ValueCompare::Ge;
        if (has_subquery(*e.lhs) || has_subquery(*e.rhs)) refuse_checked_subquery();
        return e;
      }
      case K::IsNull: {
        auto e = node(ast::Expr::Kind::IsNull);
        e.rhs = std::make_unique<ast::Expr>(ast::clone(w.lhs));
        if (has_subquery(*e.rhs)) refuse_checked_subquery();
        return e;
      }
      case K::Not: {
        auto e = node(ast::Expr::Kind::Not);
        e.args.push_back(checked_expr(w.args.at(0)));
        return e;
      }
      case K::And:
      case K::Or: {
        auto e = node(w.kind == K::And ? ast::Expr::Kind::And : ast::Expr::Kind::Or);
        for (const auto& a : w.args) e.args.push_back(checked_expr(a));
        return e;
      }
      case K::Value: {
        auto e = ast::clone(w.lhs);
        if (has_subquery(e)) refuse_checked_subquery();
        return e;
      }
      case K::Const: {
        auto e = node(ast::Expr::Kind::Literal);
        e.literal = w.truth ? ast::Literal{ast::Literal::Kind::Bool, {}, *w.truth, w.pos} : ast::Literal{ast::Literal::Kind::Null, {}, false, w.pos};
        return e;
      }
      case K::Exists:
      case K::Quantified: refuse_checked_subquery();
      case K::Like: not_supported("LIKE in a WHERE that WITH CHECK OPTION checks", -1);
    }
    std::unreachable();
  }

  // As a CHECK constraint's (docs/catalog_design.md, *WITH CHECK OPTION*).
  [[noreturn]] static void refuse_checked_subquery() {
    not_supported("a subquery in a WHERE that WITH CHECK OPTION checks", -1);
  }

  static auto has_subquery(const ast::Expr& e) -> bool {
    if (e.kind == ast::Expr::Kind::Subquery) return true;
    return (e.lhs && has_subquery(*e.lhs)) || (e.rhs && has_subquery(*e.rhs)) ||
           std::ranges::any_of(e.args, [](const ast::Expr& a) { return has_subquery(a); });
  }

  // A table's or view's columns, in order; a table's hidden row id is none.
  auto relation_columns(const ast::ObjectName& name) const -> std::vector<std::string> {
    auto at = lookup_name(name, cat_);
    if (const auto* w = cat_.view(at)) return w->columns;
    std::vector<std::string> out;
    for (const auto& c : cat_.table(at)->columns) {
      if (!c.hidden) out.push_back(c.name);
    }
    return out;
  }

  // Why PostgreSQL would not write through a view of this definition, its
  // DETAIL; empty where it would.
  static auto not_updatable(const ast::Select& q) -> std::string {
    auto aggregates = [](const ast::Expr& e) { return has_aggregate(e); };
    if (q.distinct) return "Views containing DISTINCT are not automatically updatable.";
    if (!q.group_by.empty()) return "Views containing GROUP BY are not automatically updatable.";
    if (!q.having.empty()) return "Views containing HAVING are not automatically updatable.";
    if (q.set) return "Views containing UNION, INTERSECT, or EXCEPT are not automatically updatable.";
    if (q.limit_written) return "Views containing LIMIT or OFFSET are not automatically updatable.";
    if (std::ranges::any_of(q.targets, aggregates) ||
        std::ranges::any_of(q.order_by, [&](const ast::OrderItem& o) { return aggregates(o.expr); })) {
      return "Views that return aggregate functions are not automatically updatable.";
    }
    if (q.from.size() != 1) return "Views that do not select from a single table or view are not automatically updatable.";
    return {};
  }

  static auto has_aggregate(const ast::Expr& e) -> bool {
    if (e.kind == ast::Expr::Kind::Aggregate) return true;
    return (e.lhs && has_aggregate(*e.lhs)) || (e.rhs && has_aggregate(*e.rhs)) ||
           std::ranges::any_of(e.args, [](const ast::Expr& a) { return has_aggregate(a); });
  }

  // The number of columns a query gives, its stars written out.
  auto query_width(const ast::Select& q) -> std::size_t {
    if (q.set) return query_width(q.set->left);
    if (std::ranges::none_of(q.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Star; })) {
      return q.targets.size();
    }
    Binder scratch{cat_, 0};
    return scratch.expand_stars(q, scratch.relations(q)).size();
  }

  // A correlated subquery where a view is read, around it or in it: the
  // view's merge does not rewrite the references that cross the subquery's
  // edge (#836). Correlated: it names a column of a relation of `outer`,
  // the FROM around it, qualified by its name and none of the subquery's,
  // or unqualified, of none of the subquery's relations.
  void refuse_correlated(const std::vector<ast::FromItem>& outer, const ast::Select& q) const {
    if (q.set) {
      refuse_correlated(outer, q.set->left);
      refuse_correlated(outer, q.set->right);
      return;
    }
    auto columns_of = [&](const ast::FromItem& item) -> std::vector<std::string> {
      if (item.derived) return item.column_aliases;
      if (item.unnest) return item.unnest_columns();
      if (item.call) return {item.call_column};
      if (cat_.table(lookup_name(item.table, cat_)) == nullptr && cat_.view(lookup_name(item.table, cat_)) == nullptr) return {};
      return relation_columns(item.table);
    };
    auto has = [&](const std::vector<ast::FromItem>& from, const std::string& column) {
      return std::ranges::any_of(from, [&](const ast::FromItem& item) { return std::ranges::contains(columns_of(item), column); });
    };
    auto named = [](const std::vector<ast::FromItem>& from, const std::string& name) {
      return std::ranges::any_of(from, [&](const ast::FromItem& item) { return item.name() == name; });
    };
    auto outer_ref = [&](const ast::Expr& e) {
      if (!e.table.empty()) return !named(q.from, e.table) && named(outer, e.table);
      return !has(q.from, e.column) && has(outer, e.column);
    };
    std::function<void(const ast::Expr&)> expr = [&](const ast::Expr& e) {
      if (e.kind == ast::Expr::Kind::Column && outer_ref(e)) not_yet("a correlated subquery where a view is read", e.pos);
      if (e.lhs) expr(*e.lhs);
      if (e.rhs) expr(*e.rhs);
      for (const auto& a : e.args) expr(a);
    };
    std::function<void(const ast::Compare&)> compare = [&](const ast::Compare& c) {
      expr(c.lhs);
      expr(c.rhs);
      for (const auto& a : c.args) compare(a);
    };
    for (const auto& e : q.targets) expr(e);
    // A GROUP BY output name is q's item, read above, not an outer column.
    auto resolved = group_names_resolved(q, cat_);
    for (const auto& e : resolved ? resolved->group_by : q.group_by) expr(e);
    for (const auto& o : q.order_by) expr(o.expr);
    for (const auto& c : q.where) compare(c);
    for (const auto& c : q.having) compare(c);
    for (const auto& item : q.from) {
      for (const auto* held : {item.call.get(), item.unnest.get()}) {
        if (held != nullptr) expr(*held);
      }
    }
  }

  // A FROM item that names a view still to expand: not one already read
  // as a derived relation.
  [[nodiscard]] auto names_view(const ast::FromItem& item) const -> bool {
    return item.derived == nullptr && item.names_relation() && cat_.view(lookup_name(item.table, cat_)) != nullptr;
  }

  // Whether the query reads a view, or calls a function in FROM, which its
  // expansion takes out (CalledItems).
  [[nodiscard]] auto mentions(const ast::Select& s, bool views_alone = false) const -> bool {
    if (s.set) return mentions(s.set->left, views_alone) || mentions(s.set->right, views_alone);
    auto found = std::ranges::any_of(s.from, [&](const ast::FromItem& item) { return names_view(item) || (item.call && !views_alone); });
    each_subquery(s, [&](const std::shared_ptr<const ast::Select>& q) { found = found || mentions(*q, views_alone); });
    return found;
  }
  [[nodiscard]] auto reads_view(const ast::Select& s) const -> bool { return mentions(s, true); }

  // Whether a subquery of the SET values, the WHERE or the RETURNING list
  // reads a view or calls a function in FROM; if so they are rewritten in
  // place.
  auto rewrite(const ast::ObjectName& table, std::vector<ast::Assignment>& set, std::vector<ast::Compare>& where,
               std::vector<ast::Expr>& returning) -> bool {
    auto found = false;
    ast::FromItem written;
    written.table = table;
    const std::vector<ast::FromItem> outer{written};
    auto expand_slot = [&](std::shared_ptr<const ast::Select>& q) {
      if (!mentions(*q)) return;
      if (reads_view(*q)) refuse_correlated(outer, *q);
      q = std::make_shared<const ast::Select>(expand_in(outer, *q));
      found = true;
    };
    for (auto& a : set) subqueries_in(a.value, expand_slot);
    for (auto& c : where) subqueries_in_compare(c, expand_slot);
    for (auto& e : returning) subqueries_in(e, expand_slot);
    return found;
  }

  auto body(const View& v) -> const ViewBody& {
    if (auto it = bodies_.find(v.id); it != bodies_.end()) return it->second;
    if (depth_ >= kMaxDepth) throw SqlError{"views are nested too deeply", -1, kFeatureNotSupported};
    ++depth_;
    auto def = view_definition(v, cat_);
    auto described = describe(def.query, def.columns);
    --depth_;
    if (described.names != v.columns) {
      throw SqlError{"view \"" + v.name + "\" no longer has the columns it was created with: the tables it reads changed; drop it and create it again",
                     -1, kFeatureNotSupported};
    }
    if (std::ranges::find(used_, v.id) == used_.end()) used_.push_back(v.id);
    ViewMarker{}.select(described.select);
    return bodies_.emplace(v.id, std::move(described)).first->second;
  }

  static auto aggregated(const ast::Select& s) -> bool {
    return !s.group_by.empty() || !s.having.empty() ||
           std::ranges::any_of(s.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Aggregate; });
  }

  static auto column_named(const ast::Expr& star, const std::string& table, const std::string& name) -> ast::Expr {
    ast::Expr c{ast::Expr::Kind::Column, name, 0, nullptr, nullptr, star.pos};
    c.table = table;
    return c;
  }

  // `q`, a subquery of a query over `from`, expanded.
  auto expand_in(const std::vector<ast::FromItem>& from, const ast::Select& q) -> ast::Select {
    around_.push_back(&from);
    auto out = expand(q);
    around_.pop_back();
    return out;
  }

  auto expand(const ast::Select& in) -> ast::Select {
    auto s = ast::clone(in);
    if (s.set) {
      if (mentions(in)) {
        s.set = std::make_shared<const ast::SetOperation>(
            ast::SetOperation{s.set->kind, s.set->all, expand(s.set->left), expand(s.set->right)});
      }
      return s;
    }
    CalledItems::merge(s, cat_, around_);
    auto views = std::ranges::count_if(s.from, [&](const ast::FromItem& item) { return names_view(item); });
    if (depth_ == 0) {
      for (const auto& item : s.from) {
        if (names_view(item) && !item.of_view) {
          const auto* read = cat_.view(lookup_name(item.table, cat_));
          views_read_.push_back(read->id);
          if (item.table.schema.empty()) view_names_read_.push_back(ViewName{ViewName::Kind::Relation, item.table.name, read->schema});
        }
      }
    }
    auto expand_slot = [&](std::shared_ptr<const ast::Select>& q) {
      if (views > 0 || reads_view(*q)) refuse_correlated(s.from, *q);
      if (mentions(*q)) q = std::make_shared<const ast::Select>(expand_in(s.from, *q));
    };
    each_subquery(s, expand_slot);
    // Resolved against the views' columns, before they are merged away.
    if (auto resolved = group_names_resolved(s, cat_)) s.group_by = std::move(resolved->group_by);
    if (views == 0) return s;
    if (std::ranges::any_of(s.from, [](const ast::FromItem& item) { return item.unnest != nullptr; })) {
      not_supported("a view joined with unnest", s.from[0].pos);
    }
    if (std::ranges::any_of(s.from, [](const ast::FromItem& item) { return !item.alias.empty(); })) {
      not_yet("a view in a query that names a table twice", s.from[0].pos);
    }
    if (s.from.size() == 1) {
      merge_one(s, body(*cat_.view(lookup_name(s.from[0].table, cat_))));
    } else if (s.from.size() == 2) {
      merge_two(s, cat_.view(lookup_name(s.from[0].table, cat_)), cat_.view(lookup_name(s.from[1].table, cat_)));
    } else {
      not_yet("a view in a join of three or more tables", s.from[0].pos);
    }
    return s;
  }

  // FROM view [WHERE …]: the view's FROM, and its WHERE and the query's
  // together; over a grouped view the query's WHERE is a HAVING, the groups
  // it keeps. Where the query groups or aggregates again, it is merged only
  // where a group is a row of the view (regroup, below) or its aggregates
  // cannot tell a row from its base rows (rows_of_base); else it reads the
  // view as a derived relation (derive). It may not read through a view that
  // cuts rows (DISTINCT, LIMIT).
  void merge_one(ast::Select& s, const ViewBody& v) {
    const auto& view = v.select;
    const auto& name = s.from[0].table.name;  // unaliased: what a column is qualified by
    if (view.set) not_yet("reading a view defined with a set operation", s.from[0].pos);
    auto grouped = aggregated(view);
    if (view.distinct || view.limit || view.offset != 0) not_yet("a view defined with DISTINCT, LIMIT or OFFSET", s.from[0].pos);
    if (view.for_update) not_yet("a view defined FOR UPDATE", s.from[0].pos);
    auto again = aggregated(s) || s.distinct;
    // Decided on a copy, before the query is changed: a merge that cannot
    // say it (a GROUP BY of a view column that is an expression, an
    // aggregate of an aggregate) is a derived relation instead.
    auto merged = ast::clone(s);
    std::vector<ast::Expr> targets;
    for (auto& e : merged.targets) {
      if (e.kind != ast::Expr::Kind::Star) {
        targets.push_back(std::move(e));
        continue;
      }
      if (!e.table.empty() && e.table != name) {
        throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
      }
      if (!e.alias.empty()) throw SqlError{"syntax error at or near \"AS\"", e.pos};
      for (const auto& column : v.names) targets.push_back(column_named(e, "", column));
    }
    merged.targets = std::move(targets);
    auto swap = [&](ast::Expr& ref) -> std::optional<ast::Expr> {
      if (!ref.table.empty() && ref.table != name) {
        throw SqlError{"missing FROM-clause entry for table \"" + ref.table + "\"", ref.pos, kUndefinedTable};
      }
      auto at = std::ranges::find(v.names, ref.column);
      if (at == v.names.end()) throw SqlError{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn};
      return ast::repeated(view.targets[static_cast<std::size_t>(at - v.names.begin())]);
    };
    if (grouped && again && groups_by_expression(merged, v)) {
      derive(s, v);
      return;
    }
    apply(merged, swap);
    if (grouped && again && rows_of_base(view) && duplicate_blind(merged)) {
      // The view's rows are base-row values: the query reads the base rows,
      // those its HAVING (over group columns, so a WHERE) keeps.
      for (const auto& c : view.having) merged.where.push_back(ast::clone(c));
    } else if (grouped && again) {
      if (!regroup(merged, view)) {
        derive(s, v);
        return;
      }
    }
    s = std::move(merged);
    if (grouped && !again) {
      s.having.clear();
      for (const auto& c : view.having) s.having.push_back(ast::clone(c));
      for (auto& c : s.where) s.having.push_back(std::move(c));
      s.where.clear();
      s.group_by.clear();
      for (const auto& g : view.group_by) s.group_by.push_back(ast::clone(g));
    }
    // The query takes the view's FROM, and its WHERE joins the query's.
    s.from = view.from;
    std::vector<ast::Compare> where;
    for (const auto& c : view.where) where.push_back(ast::clone(c));
    for (auto& c : s.where) where.push_back(std::move(c));
    s.where = std::move(where);
    if (s.order_by.empty() && !s.distinct) s.order_by = ast::clone(view.order_by);
  }

  // Whether the query groups by a column of the view that is an expression
  // of its rows, an aggregate among them: no column of the base rows.
  static auto groups_by_expression(const ast::Select& s, const ViewBody& v) -> bool {
    return std::ranges::any_of(s.group_by, [&](const ast::Expr& g) {
      if (g.kind != ast::Expr::Kind::Column) return false;
      auto at = std::ranges::find(v.names, g.column);
      return at != v.names.end() && v.select.targets[static_cast<std::size_t>(at - v.names.begin())].kind != ast::Expr::Kind::Column;
    });
  }

  // The query reads the grouped view as a relation of its own, a derived
  // table the binder makes from the view's query (Binder::derived_relation):
  // its rows are the view's groups, which the query groups, filters and
  // aggregates as a table's rows. The view's ORDER BY orders nothing the
  // query sees. One level: a view that already reads one is refused.
  void derive(ast::Select& s, const ViewBody& v) {
    if (std::ranges::any_of(v.select.from, [](const ast::FromItem& item) { return item.derived != nullptr; })) {
      not_yet("aggregating over a view that aggregates over a grouped view", s.pos);
    }
    ast::FromItem item;
    item.table = s.from[0].table;
    item.pos = s.from[0].pos;
    derived_item(item, v);
    s.from = {std::move(item)};
  }

  // A grouped view without aggregates, whose HAVING tests group columns alone,
  // selects columns of base rows, one row per distinct group: the same values
  // as the base rows it keeps, fewer times.
  static auto rows_of_base(const ast::Select& view) -> bool {
    return !view.group_by.empty() &&
           std::ranges::all_of(view.having, [&](const ast::Compare& c) { return over_group(c, view.group_by); }) &&
           std::ranges::all_of(view.targets, [](const ast::Expr& e) { return e.kind == ast::Expr::Kind::Column; });
  }

  // A query, already substituted, whose aggregates cannot tell a value once
  // from a value many times (MIN, MAX, COUNT(DISTINCT)), and has at least one.
  static auto duplicate_blind(const ast::Select& s) -> bool {
    using Fn = ast::Expr::Fn;
    auto blind = [](const ast::Expr& e) {
      return e.fn == Fn::Min || e.fn == Fn::Max || (e.fn == Fn::Count && e.distinct);
    };
    auto aggregates = 0;
    for (const auto& e : s.targets) {
      if (e.kind != ast::Expr::Kind::Aggregate) continue;
      if (!blind(e)) return false;
      ++aggregates;
    }
    return !s.distinct && s.having.empty() && aggregates > 0;
  }

  // A query that groups again over a grouped view, already substituted, is
  // answered from the view's own query where that is the same answer: GROUP BY
  // the view's group columns, no aggregate, only those columns read. A view
  // row is a group, so grouping the rows by what groups them again is the
  // view; the query's WHERE and HAVING are the view's HAVING. Any other
  // reads the view as a derived relation (derive).
  static auto regroup(ast::Select& s, const ast::Select& view) -> bool {
    const auto& group = view.group_by;
    auto in_group = [&](const ast::Expr& e) { return is_group_column(e, group); };
    auto ordered_by_group = [&](const ast::OrderItem& o) { return is_group_column(o.expr, group); };
    auto groups_alike = std::ranges::all_of(s.group_by, in_group) &&
                        std::ranges::all_of(group, [&](const ast::Expr& g) {
                          return std::ranges::any_of(s.group_by, [&](const ast::Expr& e) { return same_column(e, g); });
                        });
    if (s.distinct || s.group_by.empty() || !groups_alike || !std::ranges::all_of(s.targets, in_group) ||
        !std::ranges::all_of(s.order_by, ordered_by_group) ||
        !std::ranges::all_of(s.having, [&](const ast::Compare& c) { return over_group(c, group); })) {
      return false;
    }
    std::vector<ast::Compare> having;
    for (const auto& c : view.having) having.push_back(ast::clone(c));
    for (auto& c : s.where) having.push_back(std::move(c));
    for (auto& c : s.having) having.push_back(std::move(c));
    s.having = std::move(having);
    s.where.clear();
    s.group_by.clear();
    for (const auto& g : group) s.group_by.push_back(ast::clone(g));
    return true;
  }

  // The alias that keeps e's output name once its view's columns are
  // replaced: of a column, or a subscript or a cast of one, the column's.
  static auto kept_name(const ast::Expr& e) -> std::string {
    if (!e.alias.empty()) return e.alias;
    const auto* x = &e;
    while (true) {
      if (x->kind == ast::Expr::Kind::Cast) {
        x = x->rhs.get();
      } else if (x->kind == ast::Expr::Kind::Func && x->func == "subscript") {
        x = &x->args[0];
      } else {
        return x->kind == ast::Expr::Kind::Column ? x->column : std::string{};
      }
    }
  }

  // The query's clauses, each view column replaced by its item. A select-list
  // column keeps its view name; a grouping column may become an expression,
  // a key like any other (#904 stage G1).
  void apply(ast::Select& s, const ColumnSwap& swap) {
    for (auto& e : s.targets) {
      auto name = kept_name(e);
      swap_columns(e, swap);
      e.alias = std::move(name);
    }
    for (auto& c : s.where) swap_columns(c, swap);
    for (auto& c : s.having) swap_columns(c, swap);
    for (auto& g : s.group_by) swap_columns(g, swap);
    for (auto& o : s.order_by) swap_columns(o.expr, swap);
  }

  // FROM view JOIN table, a table JOIN view, or two views, inner or outer:
  // each view a single table's plain SELECT, replaced by its table, its
  // columns by its items qualified with it, its WHERE added to the query's.
  // A grouped view joined with a table is kept as a derived relation
  // (ast::FromItem::derived), its query whole, its columns named by it: the
  // binder reads its groups as a table's rows, USING and NATURAL included.
  struct Side {
    std::string name;
    const ViewBody* view{nullptr};
    const Table* table{nullptr};
    bool derived{false};
  };
  void merge_two(ast::Select& s, const View* left, const View* right) {
    const auto& join = s.from[1];
    Side sides[2]{{s.from[0].table.name, left != nullptr ? &body(*left) : nullptr, cat_.table(lookup_name(s.from[0].table, cat_))},
                  {join.table.name, right != nullptr ? &body(*right) : nullptr, cat_.table(lookup_name(join.table, cat_))}};
    for (auto i = 0; i < 2; ++i) {
      if (sides[i].view == nullptr && sides[i].table == nullptr) {
        throw SqlError{"relation \"" + sides[i].name + "\" does not exist", s.from[static_cast<std::size_t>(i)].pos, kUndefinedTable};
      }
    }
    auto outer = join.kind != ast::JoinKind::Inner;
    for (auto& side : sides) {
      if (side.view == nullptr) continue;
      const auto& v = side.view->select;
      side.derived = !v.set && aggregated(v) && !v.distinct && !v.limit && v.offset == 0 && !v.for_update;
      if (side.derived && std::ranges::any_of(v.from, [](const ast::FromItem& item) { return item.derived != nullptr; })) {
        not_yet("a join of a view that aggregates over a grouped view", join.pos);
      }
    }
    auto merged_view = [](const Side& side) { return side.view != nullptr && !side.derived; };
    if ((sides[0].derived || sides[1].derived) && (sides[0].view != nullptr && sides[1].view != nullptr)) {
      not_yet("a join of a grouped view with another view", join.pos);
    }
    if ((!join.using_columns.empty() || join.natural) && (merged_view(sides[0]) || merged_view(sides[1]))) {
      not_yet("USING or NATURAL join of a view", join.pos);
    }
    for (const auto& side : sides) {
      if (!merged_view(side)) continue;
      const auto& v = side.view->select;
      if (v.from.size() != 1 || aggregated(v) || v.distinct || v.limit || v.offset != 0 || v.for_update) {
        not_yet("a join of view \"" + side.name + "\", which is not a plain SELECT of one table", join.pos);
      }
      if (outer && !v.where.empty()) not_yet("an outer join of view \"" + side.name + "\", which has a WHERE", join.pos);
    }
    // A grouped view and a table: the binder reads both as relations, its
    // stars, USING and NATURAL as any join's.
    if (!merged_view(sides[0]) && !merged_view(sides[1])) {
      for (std::size_t i = 0; i < 2; ++i) {
        if (sides[i].derived) derived_item(s.from[i], *sides[i].view);
      }
      return;
    }
    // The side a column reference names or, unqualified, the only one that has it.
    auto side_of = [&](const ast::Expr& ref) -> int {
      if (!ref.table.empty()) return ref.table == sides[0].name ? 0 : ref.table == sides[1].name ? 1 : -1;
      auto hit = -1;
      for (auto i = 0; i < 2; ++i) {
        if (!has_column(sides[i], ref.column)) continue;
        if (hit >= 0) throw SqlError{"column reference \"" + ref.column + "\" is ambiguous", ref.pos, kAmbiguousColumn};
        hit = i;
      }
      return hit;
    };
    auto swap = [&](ast::Expr& ref) -> std::optional<ast::Expr> {
      auto i = side_of(ref);
      if (i < 0) return std::nullopt;
      const auto& side = sides[i];
      if (side.view == nullptr) {
        ref.table = side.name;
        return std::nullopt;
      }
      auto at = std::ranges::find(side.view->names, ref.column);
      if (at == side.view->names.end()) {
        throw SqlError{"column \"" + ref.column + "\" does not exist", ref.pos, kUndefinedColumn};
      }
      auto item = ast::repeated(side.view->select.targets[static_cast<std::size_t>(at - side.view->names.begin())]);
      qualify(item, side.view->select.from[0].table.name);
      return item;
    };
    std::vector<ast::Expr> targets;
    for (auto& e : s.targets) {
      if (e.kind != ast::Expr::Kind::Star) {
        targets.push_back(std::move(e));
        continue;
      }
      if (!e.alias.empty()) throw SqlError{"syntax error at or near \"AS\"", e.pos};
      if (!e.table.empty() && e.table != sides[0].name && e.table != sides[1].name) {
        throw SqlError{"missing FROM-clause entry for table \"" + e.table + "\"", e.pos, kUndefinedTable};
      }
      for (const auto& side : sides) {
        if (!e.table.empty() && e.table != side.name) continue;
        if (side.view != nullptr) {
          for (const auto& name : side.view->names) targets.push_back(column_named(e, side.name, name));
        } else {
          for (const auto& c : side.table->columns) {
            if (!c.hidden) targets.push_back(column_named(e, side.name, c.name));
          }
        }
      }
    }
    s.targets = std::move(targets);
    apply(s, swap);
    for (const auto& side : sides) {
      if (!merged_view(side)) continue;
      for (const auto& c : side.view->select.where) {
        s.where.push_back(ast::clone(c));
        qualify(s.where.back(), side.view->select.from[0].table.name);
      }
    }
    for (std::size_t i = 0; i < 2; ++i) {
      if (sides[i].view == nullptr) continue;
      s.from[i].table = sides[i].view->select.from[0].table;
      s.from[i].of_view = true;
    }
  }

  // A FROM item that names a grouped view, read as a derived relation of
  // its query, without its ORDER BY, which orders nothing the query sees.
  static void derived_item(ast::FromItem& item, const ViewBody& v) {
    auto inner = ast::clone(v.select);
    inner.order_by.clear();
    item.column_aliases = v.names;
    item.derived = std::make_shared<const ast::Select>(std::move(inner));
  }

  static auto has_column(const Side& side, const std::string& column) -> bool {
    if (side.view != nullptr) return std::ranges::find(side.view->names, column) != side.view->names.end();
    return side.table->column(column) != nullptr;
  }

  const Catalog& cat_;
  std::map<std::uint32_t, ViewBody> bodies_;
  std::vector<std::uint32_t> used_;
  // The views the query being described reads itself (depth 0), as expand
  // resolves them: ViewBody::reads.
  std::vector<std::uint32_t> views_read_;
  std::vector<ViewName> view_names_read_;  // of views_read_, each read by an unqualified name
  int depth_{0};
  std::vector<const std::vector<ast::FromItem>*> around_;  // the FROMs of the queries around the one being expanded
};

// CREATE VIEW: the body is bound as a use would, so its errors are the
// statement's; its definition is the statement's text.
auto bind_create_view(const ast::CreateView& cv, const Catalog& cat) -> Bound {
  if (select_param_count(cv.query) != 0) throw SqlError{"there is no parameter $1", cv.pos, kUndefinedParameter};
  ViewExpander views{cat};
  auto body = views.describe(cv.query, cv.columns);
  auto option = cv.check_option == ast::CheckOption::Local      ? kLocalCheckOption
                : cv.check_option == ast::CheckOption::Cascaded ? kCascadedCheckOption
                                                                : kNoCheckOption;
  if (option != kNoCheckOption) {
    // Bound as an INSERT through the view will bind them, and dropped.
    auto [table, checks] = views.creation_checks(cv.query, option, cv.pos);
    Binder scratch{cat, 0};
    for (const auto& c : checks) (void)scratch.view_check(*table, c.where);
  }
  auto name = created_name(cv.view, true, cat, cv.pos);
  CreateViewDdl ddl{std::move(name), cv.definition, std::move(body.reads), std::move(body.names), std::move(body.resolved), option};
  return Bound{Ddl{std::move(ddl)}, {}, {}, {}, {}, {}, {}, {}, {}};
}

}  // namespace

namespace {

// Each variable of a procedure's statement as a parameter
// (bind_procedure_statement): an unqualified column reference that names a
// variable becomes $k. `scope` is every table or view the statement names
// but an INSERT's target, whose columns a VALUES list cannot name.
class VariableRewriter {
public:
  VariableRewriter(const Table& frame, const Catalog& cat) : frame_{frame}, cat_{cat} {}

  void statement(ast::Statement& stmt) {
    std::visit(
        [&](auto& st) {
          using T = std::decay_t<decltype(st)>;
          if constexpr (std::is_same_v<T, ast::Select>) {
            names(st);
            select(st);
          } else if constexpr (std::is_same_v<T, ast::Insert>) {
            if (!st.returning.empty()) not_yet("RETURNING in a procedure", st.pos);
            if (st.query) not_supported("INSERT … SELECT in a procedure", st.pos);
            if (st.on_conflict) not_supported("INSERT … ON CONFLICT in a procedure", st.on_conflict->pos);
            for (auto& row : st.rows) {
              for (auto& v : row) names(v);
              for (auto& v : row) item(v);
            }
          } else if constexpr (std::is_same_v<T, ast::Update>) {
            if (!st.returning.empty()) not_yet("RETURNING in a procedure", st.pos);
            scope_.insert(lookup_name(st.table, cat_));
            for (auto& a : st.set) names(a.value);
            for (auto& c : st.where) names(c);
            for (auto& a : st.set) item(a.value);
            for (auto& c : st.where) expr(c);
            if (!st.current_of.empty()) not_yet("WHERE CURRENT OF in a procedure", st.pos);
          } else if constexpr (std::is_same_v<T, ast::Delete>) {
            if (!st.returning.empty()) not_yet("RETURNING in a procedure", st.pos);
            scope_.insert(lookup_name(st.table, cat_));
            for (auto& c : st.where) names(c);
            for (auto& c : st.where) expr(c);
            if (!st.current_of.empty()) not_yet("WHERE CURRENT OF in a procedure", st.pos);
          } else {
            not_yet("this statement in a procedure: only SELECT, INSERT, UPDATE and DELETE run in one", -1);
          }
        },
        stmt);
  }

  [[nodiscard]] auto params() const -> const std::vector<std::uint32_t>& { return vars_; }

private:
  // An item of VALUES or SET. A variable that is the whole of it is assigned
  // as it is; one inside an expression is a value of its declared type there,
  // as in PL/pgSQL, where a parameter would take one from what is beside it.
  void item(ast::Expr& e) {
    typed_ = e.kind != ast::Expr::Kind::Column;
    expr(e);
    typed_ = false;
  }

  // $n as a value of the declared type `t`, by a cast to it: to text of a
  // VARCHAR(n), whose operators and functions are text's. A CHAR(n), which
  // an expression reads without its spaces, stays a parameter.
  static void as_declared(ast::Expr& param, SqlType t) {
    auto cast = [&](std::string type, std::vector<std::int32_t> typmods = {}) {
      const auto pos = param.pos;
      auto operand = std::make_unique<ast::Expr>(std::move(param));
      param = ast::Expr{ast::Expr::Kind::Cast, {}, 0, nullptr, std::move(operand), pos};
      param.cast_type = std::move(type);
      param.cast_typmods = std::move(typmods);
    };
    switch (t.kind) {
      case SqlKind::SmallInt: return cast("int2");
      case SqlKind::Integer: return cast("int4");
      case SqlKind::BigInt: return cast("int8");
      case SqlKind::Real: return cast("float4");
      case SqlKind::Double: return cast("float8");
      case SqlKind::Decimal: return cast("numeric", {t.precision, t.scale});
      case SqlKind::Boolean: return cast("bool");
      case SqlKind::Bytea: return cast("bytea");
      case SqlKind::Text:
      case SqlKind::Varchar: return cast("text");
      case SqlKind::Date: return cast("date");
      case SqlKind::Time: return cast("time");
      case SqlKind::TimeTz: return cast("timetz");
      case SqlKind::Timestamp: return cast("timestamp");
      case SqlKind::TimestampTz: return cast("timestamptz");
      case SqlKind::Char:
      case SqlKind::Numeric:
      case SqlKind::Name:
      // Of which no variable is.
      case SqlKind::Jsonb:
      case SqlKind::TextArray:
      case SqlKind::TsVector:
      case SqlKind::TsQuery:
      case SqlKind::Enum: return;
    }
  }

  // The tables and views a statement names, in every FROM, subqueries' included.
  void names(const ast::Select& q) {
    for (const auto& f : q.from) {
      if (f.unnest) not_supported("unnest in a procedure", f.pos);
      if (f.call) not_supported("a function in FROM in a procedure", f.pos);
      scope_.insert(lookup_name(f.table, cat_));
    }
    ast::each_operand(q, [&](const auto& x) { names(x); });
    if (q.set) {
      names(q.set->left);
      names(q.set->right);
    }
  }
  void names(const ast::Expr& e) {
    if (e.subquery) names(*e.subquery);
    if (e.lhs) names(*e.lhs);
    if (e.rhs) names(*e.rhs);
    for (const auto& a : e.args) names(a);
  }
  void names(const ast::Compare& c) {
    names(c.lhs);
    names(c.rhs);
    for (const auto& a : c.args) names(a);
    if (c.subquery) names(*c.subquery);
  }

  auto has_column(const QualifiedName& relation, const std::string& name) const -> bool {
    if (const auto* t = cat_.table(relation)) return t->column(name) != nullptr;
    if (const auto* v = cat_.view(relation)) return std::ranges::find(v->columns, name) != v->columns.end();
    return false;
  }

  void expr(ast::Expr& e) {
    if (e.kind == ast::Expr::Kind::Column && e.table.empty()) {
      if (const auto* var = frame_.column(e.column)) {
        for (const auto& t : scope_) {
          if (has_column(t, e.column)) {
            throw SqlError{"column reference \"" + e.column + "\" is ambiguous: it could refer to either a PL/pgSQL "
                               "variable or a table column",
                           e.pos, kAmbiguousColumn};
          }
        }
        auto it = std::ranges::find(vars_, var->id);
        auto k = static_cast<std::uint32_t>(it - vars_.begin());
        if (it == vars_.end()) vars_.push_back(var->id);
        auto pos = e.pos;
        auto name = e.alias.empty() ? e.column : e.alias;  // a select item keeps its output name
        e = ast::Expr{ast::Expr::Kind::Param, {}, k, nullptr, nullptr, pos};
        if (typed_) as_declared(e, var->sql);
        e.alias = std::move(name);
        return;
      }
    }
    if (e.kind == ast::Expr::Kind::Param) {
      throw SqlError{"there is no parameter $" + std::to_string(e.param + 1), e.pos, kUndefinedParameter};
    }
    if (e.subquery) e.subquery = rewritten(*e.subquery);
    if (e.lhs) expr(*e.lhs);
    if (e.rhs) expr(*e.rhs);
    for (auto& a : e.args) expr(a);
  }
  void expr(ast::Compare& c) {
    expr(c.lhs);
    expr(c.rhs);
    for (auto& a : c.args) expr(a);
    if (c.subquery) c.subquery = rewritten(*c.subquery);
  }
  // Whether q returns a column `name`, one of a star's or, unless
  // `stars_only`, any item's; a set operation returns its left arm's.
  auto returns(const ast::Select& q, const std::string& name, bool stars_only) const -> bool {
    if (q.set) return returns(q.set->left, name, stars_only);
    return std::ranges::any_of(q.targets, [&](const ast::Expr& e) {
      if (e.kind != ast::Expr::Kind::Star) return !stars_only && (e.alias.empty() ? implicit_name(e) : e.alias) == name;
      return std::ranges::any_of(q.from, [&](const ast::FromItem& item) {
        return (e.table.empty() || item.name() == e.table) && item_column(item, name, cat_);
      });
    });
  }
  // Whether key `e` of q's ORDER BY or GROUP BY is a name PostgreSQL finds
  // among the columns q returns, so no variable's: an ORDER BY name first, a
  // GROUP BY name where no input column has it. The parser has put the items
  // a plain query's ORDER BY names in their place, all but a star's columns.
  auto names_output(const ast::Select& q, const ast::Expr& e, bool group) const -> bool {
    if (e.kind != ast::Expr::Kind::Column || !e.table.empty()) return false;
    if (group) return !input_column(q, e.column, cat_) && returns(q, e.column, false);
    return returns(q, e.column, !q.set);
  }
  void select(ast::Select& q) {
    std::set<const void*> outputs;
    for (const auto& e : q.group_by) {
      if (names_output(q, e, true)) outputs.insert(&e);
    }
    for (const auto& o : q.order_by) {
      if (names_output(q, o.expr, false)) outputs.insert(&o.expr);
    }
    ast::each_operand(q, [&](auto& x) {
      if (!outputs.contains(&x)) expr(x);
    });
    if (q.set) {
      auto set = std::make_shared<ast::SetOperation>();
      set->kind = q.set->kind;
      set->all = q.set->all;
      set->left = ast::clone(q.set->left);
      set->right = ast::clone(q.set->right);
      select(set->left);
      select(set->right);
      q.set = std::move(set);
    }
  }
  // A subquery is shared once parsed: rewritten as a copy.
  auto rewritten(const ast::Select& q) -> std::shared_ptr<const ast::Select> {
    auto copy = std::make_shared<ast::Select>(ast::clone(q));
    select(*copy);
    return copy;
  }

  const Table& frame_;
  const Catalog& cat_;
  std::set<QualifiedName> scope_;  // the relations a statement names
  std::vector<std::uint32_t> vars_;  // $k+1's variable
  bool typed_{false};  // inside an expression of VALUES or SET
};

// Each constant of `e` from `first` on, and each variable its slot.
void to_frame(logical::Expr& e, const Table& frame, std::uint32_t first) {
  if (e.kind == logical::Expr::Kind::Column && e.col.table == frame.id) {
    e = logical::param(e.col.col, e.type);
    return;
  }
  if (e.kind == logical::Expr::Kind::Param) e.param += first;
  for (auto& a : e.args) to_frame(a, frame, first);
}

}  // namespace

auto bind_procedure_expr(const std::string& text, const Table& frame, const Catalog& cat, std::uint32_t first_constant,
                         ProcedureConstants& constants, const Column* target) -> logical::Expr {
  TypeScope types{cat};
  tsearch::Scope search{tsearch::Scope::limits()};
  Binder b{cat, 0};
  auto e = b.frame_value(frame, text, target);
  const auto clocks = b.take_clocks();
  auto timed = [](const ClockSlot& c) { return c.kind != ClockSlot::Kind::SearchConfig; };
  if (std::ranges::any_of(clocks, timed) || !b.take_subqueries().empty()) not_yet("this expression in a procedure", -1);
  for (const auto& c : clocks) constants.search_configs.push_back(bytecask::sql::narrow<std::uint32_t>(constants.values.size()) + c.slot);
  auto first = first_constant + bytecask::sql::narrow<std::uint32_t>(constants.values.size());
  to_frame(e, frame, first);
  for (std::size_t i = 0; i < b.fixed_values().size(); ++i) {
    constants.values.push_back(b.fixed_values()[i]);
    constants.types.push_back(b.fixed_sql().at(i));
  }
  std::ranges::move(search.take_notices(), std::back_inserter(constants.notices));
  return e;
}

auto assignable(SqlType from, SqlType to) -> bool {
  if (phys_type(from) != phys_type(to) || decimal_scale(from) != decimal_scale(to)) return false;
  auto family = [](SqlKind k) {
    if (k == SqlKind::SmallInt || k == SqlKind::Integer || k == SqlKind::BigInt) return 1;
    if (k == SqlKind::Text || k == SqlKind::Varchar || k == SqlKind::Name) return 2;
    return 0;
  };
  return from.kind == to.kind || (family(from.kind) != 0 && family(from.kind) == family(to.kind));
}

auto call_arguments(const ast::Call& call, const Procedure& proc) -> std::vector<Datum> {
  if (call.args.size() != proc.args.size()) {
    throw SqlError{"procedure " + call.procedure.name + " takes " + std::to_string(proc.args.size()) + " arguments, not " +
                       std::to_string(call.args.size()),
                   call.pos, kUndefinedFunction};
  }
  std::vector<Datum> out;
  for (std::size_t i = 0; i < call.args.size(); ++i) {
    const auto& a = proc.args[i];
    const auto& e = call.args[i];
    if (!is_constant(e)) not_yet("an argument of CALL that is not a constant", e.pos);
    auto k = fold(e);
    if (a.mode == ProcedureArg::Mode::Out) {
      out.emplace_back(std::monostate{});
      continue;
    }
    Column target{static_cast<std::uint32_t>(i), a.name, a.type, phys_type(a.type), true, std::monostate{}};
    auto v = coerce_value(k, target, true, "=");
    if (auto why = out_of_range(a.type, v)) out_of_type(*why, k.pos);
    out.push_back(std::move(v));
  }
  return out;
}

auto declared_type(const std::string& text, const Catalog& cat) -> SqlType {
  auto stmt = ast::parse("SELECT CAST(NULL AS " + text + ")");
  const auto* q = std::get_if<ast::Select>(&stmt);
  if (q == nullptr || q->targets.size() != 1 || q->targets[0].kind != ast::Expr::Kind::Cast) {
    throw SqlError{"type " + text + " is not supported", -1};
  }
  ast::ColumnDefAst c;
  c.type = q->targets[0].cast_type;
  c.typmods = q->targets[0].cast_typmods;
  c.type_schema = q->targets[0].cast_schema;
  TypeScope types{cat};
  try {
    auto t = sql_type(c);
    if (t.kind == SqlKind::Enum) not_supported("a PL/pgSQL variable of an enum type", -1);
    if (t.kind == SqlKind::Jsonb || is_search(t.kind)) not_supported("a PL/pgSQL variable of type " + sql_type_name(t), -1);
    return t;
  } catch (const ast::QualifiedTypeName& e) {
    throw qualified_type_error(e, cat);
  }
}

auto bind_procedure_statement(const std::string& sql, const Table& frame, const Catalog& cat) -> ProcedureStatement {
  auto stmt = ast::parse(sql);
  VariableRewriter vars{frame, cat};
  vars.statement(stmt);
  // Each variable is of its declared type wherever it stands, as in PL/pgSQL.
  std::vector<SqlType> types;
  for (auto slot : vars.params()) types.push_back(frame.column(slot)->sql);
  ProcedureStatement out{bound::bind(stmt, cat, types), vars.params()};
  if (std::ranges::any_of(out.bound.subqueries, [](const logical::Subquery& s) { return s.correlated(); })) {
    not_yet("a correlated subquery in a procedure's statement", -1);
  }
  // A variable is its parameter's value as it is: of the type the statement
  // takes it as, or refused (no conversion is built).
  for (std::size_t k = 0; k < out.param_vars.size(); ++k) {
    const auto* var = frame.column(out.param_vars[k]);
    const auto& as = out.bound.params.at(k).type;
    if (!assignable(var->sql, as)) {
      not_yet("variable " + var->name + " (" + sql_type_name(var->sql) + ") used as " + sql_type_name(as), -1);
    }
  }
  return out;
}

namespace {

// An INSERT's column list: each a column of t, named once (42701).
auto listed_columns(const Table& t, const ast::Insert& s) -> std::vector<const Column*> {
  std::vector<const Column*> out;
  for (const auto& name : s.columns) {
    const auto* c = t.column(name);
    if (c == nullptr || c->hidden) {
      throw SqlError{"column \"" + name + "\" of relation \"" + t.name + "\" does not exist", s.pos, kUndefinedColumn};
    }
    if (std::ranges::contains(out, c)) throw SqlError{"column \"" + name + "\" specified more than once", s.pos, kDuplicateColumn};
    out.push_back(c);
  }
  return out;
}


// SET col = e of an UPDATE or of ON CONFLICT DO UPDATE, e bound over the
// row as read. A constant is checked against the column's type now, as
// PostgreSQL folds its cast when it plans the statement; a parameter
// before the plan runs (Binder::check_assigned).
auto assigned_value(Binder& b, const Table& t, const ast::Expr& e, const Column& c, Binder::Assigned as) -> logical::Expr {
  auto v = b.value(t, e, c, as);
  if (v.kind == logical::Expr::Kind::Param && b.is_fixed(v.param)) {
    if (auto why = out_of_range(c.sql, b.fixed_value(v.param))) out_of_type(*why, e.pos, c.sql);
  } else if (v.kind == logical::Expr::Kind::Param) {
    b.check_assigned(v.param, c, t.id);
  }
  return v;
}

// PostgreSQL's 428C9 for a value given to generated column `c`, at no position.
auto generated_given(const std::string& what, const Column& c) -> SqlError {
  return SqlError{what, -1, kGeneratedAlways}.with_notes("Column \"" + c.name + "\" is a generated column.", "");
}

// An INSERT's: raised once the statement is analysed, for `c`, the
// lowest-numbered generated column it gives a value, if there is one.
void refuse_generated_given(const Column* c) {
  if (c != nullptr) throw generated_given("cannot insert a non-DEFAULT value into column \"" + c->name + "\"", *c);
}

// The data exceptions of folding the constants of SET and of VALUES (1/0, a
// constant out of its column's type), which PostgreSQL's planner raises,
// after the statement is analysed and in the order it folds them in, which
// for SET is the column order its rewriter sorts SET into: each is recorded
// under its item's place in that order as the items are bound in written
// order, and the first raised, with no position, once the statement is bound
// (raise). An error of analysis, a literal's input
// function's among them, is thrown as it is met.
class FoldedErrors {
public:
  // v bound by `bind`, or nullopt with its folding error recorded at `at`,
  // its place in the order PostgreSQL folds them in.
  template <typename F>
  auto bind(std::size_t at, F&& bind) -> std::optional<logical::Expr> {
    try {
      return std::forward<F>(bind)();
    } catch (const SqlError& e) {
      if (!e.at_folding()) throw;
      if (!first_ || at < first_->first) {
        auto state = known_sqlstate(e.sqlstate()).value_or(kNumericValueOutOfRange);
        first_.emplace(at, SqlError{e.what(), -1, state}.with_notes(std::string{e.detail()}, std::string{e.hint()},
                                                                   std::string{e.context()}));
      }
      return std::nullopt;
    }
  }
  // Column c assigned by a SET item; a second item for it is PostgreSQL's
  // 42601, which its rewriter raises after the statement is analysed and
  // before the planner folds a constant, with no position.
  void assign(const Column& c) {
    if (!assigned_.insert(c.id).second && !repeated_) repeated_ = c.name;
  }
  // Generated column c assigned a value other than DEFAULT, refused after a
  // column assigned twice, for the lowest-numbered such column.
  void generated(const Column& c) {
    if (!generated_ || c.id < generated_->id) generated_ = &c;
  }
  void raise() const {
    if (repeated_) throw SqlError{"multiple assignments to same column \"" + *repeated_ + "\"", -1};
    if (generated_) throw generated_given("column \"" + generated_->name + "\" can only be updated to DEFAULT", *generated_);
    if (first_) throw first_->second;
  }

private:
  std::optional<std::pair<std::size_t, SqlError>> first_;
  std::set<std::uint32_t> assigned_;
  std::optional<std::string> repeated_;
  const Column* generated_{nullptr};
};

// A SET item's value, a list begin_list scopes.
auto set_value(const ast::Assignment& a) -> const ast::Expr& { return a.value; }
// A VALUES row's item.
auto row_value(const ast::Expr& e) -> const ast::Expr& { return e; }

// Ends the Binder's assignment list however its binding ends.
struct ListScope {
  Binder& b;
  template <typename Items, typename Value>
  ListScope(Binder& binder, const Items& items, Value value, std::set<std::uint32_t> typed_before) : b{binder} {
    b.begin_list(items, value, std::move(typed_before));
  }
  ListScope(const ListScope&) = delete;
  ListScope& operator=(const ListScope&) = delete;
  ~ListScope() { b.end_list(); }
};

// UPDATE's SET: each column from any value expression over the row as
// read, but a generated column's DEFAULT, which is left out, in the table's
// column order, so the plan computes and stores them in it and a row's error
// is the lowest-numbered column's, as PostgreSQL's. A column assigned twice is
// raised with the folding errors (FoldedErrors::assign). PostgreSQL types
// the parameters of the WHERE and RETURNING before the SET.
auto update_set(Binder& b, const Table& t, const ast::Update& u, FoldedErrors& folded)
    -> std::vector<std::pair<logical::ColumnRef, logical::Expr>> {
  const auto& set = u.set;
  std::set<std::uint32_t> typed_before;
  for (const auto& w : u.where) params_used(w, typed_before);
  for (const auto& r : u.returning) params_used(r, typed_before);
  ListScope list{b, set, set_value, std::move(typed_before)};
  std::vector<std::tuple<std::size_t, logical::ColumnRef, logical::Expr>> items;
  for (const auto& a : set) {
    // A primary key column too: the row moves to its new key, each row's
    // checked in turn, as PostgreSQL's unique check does.
    const auto* c = t.column(a.column);
    if (c == nullptr || c->hidden) {
      throw SqlError{"column \"" + a.column + "\" of relation \"" + t.name + "\" does not exist", a.pos, kUndefinedColumn};
    }
    folded.assign(*c);
    // A generated column is computed as any write computes it.
    if (!c->generated.empty() && a.value.kind == ast::Expr::Kind::Default) continue;
    auto at = static_cast<std::size_t>(c - t.columns.data());
    auto v = folded.bind(at, [&] { return assigned_value(b, t, a.value, *c, Binder::Assigned::Set); });
    if (!c->generated.empty()) folded.generated(*c);
    if (v) items.emplace_back(at, logical::column_of(t.id, *c).col, std::move(*v));
  }
  std::ranges::stable_sort(items, {}, [](const auto& i) { return std::get<0>(i); });
  std::vector<std::pair<logical::ColumnRef, logical::Expr>> out;
  for (auto& [at, col, v] : items) out.emplace_back(col, std::move(v));
  return out;
}

// An expression the catalog keeps as text (a CHECK's, a generated column's, an
// index's predicate) names an enum by its name, and every write binds it
// again. So the enum must be the type of a column of the table, which DROP
// TYPE then refuses to drop: another of the name, its labels in another order,
// would change what the text means (0A000; PostgreSQL records the dependency).
void refuse_other_enum(const Table& t, const ast::Expr& e, const std::string& where, std::int32_t pos) {
  if (e.kind != ast::Expr::Kind::Cast || e.cast_type.ends_with("[]")) return;
  const auto type = enum_type_of(cast_def(e));
  if (!type || std::ranges::contains(t.columns, *type, &Column::sql)) return;
  not_supported(where + " naming an enum type no column of the table has", pos);
}

// `error`, met in a text parsed `before` bytes into a statement of its own,
// at its place in the text that starts at `at` in the client's: at none for
// an error at none or before the text, or `at` -1.
auto at_stored_text(const SqlError& error, std::size_t before, std::int32_t at) -> SqlError {
  const auto from = bytecask::sql::narrow<std::int32_t>(before);
  return error.at(error.pos() < from || at < 0 ? -1 : at + error.pos() - from);
}

// CREATE TABLE's check of a CHECK constraint's expression, `at` as
// check_index_predicate's.
void check_constraint(const Table& t, const std::string& text, const Catalog& cat, std::int32_t at) {
  try {
    (void)Binder{cat, 0}.check(t, text);
    each_expression(Binder::check_expression(t, text, cat), [&](const ast::Expr& e) { refuse_other_enum(t, e, "a CHECK constraint", e.pos); });
  } catch (const SqlError& error) {
    throw at_stored_text(error, Binder::kBeforeExpression.size(), at);
  }
}

// random() or a reading of the clock or of the session, whatever is made of it.
void note_mutable(const ast::Expr& e) { MutableScope::note(is_random(e) || e.kind == ast::Expr::Kind::Clock); }

// The check of an expression only what is immutable may be called in, its
// text placed as at_stored_text says. `binds` gives whether what it bound
// calls something else, which is `refused`; so is what a constant's fold met,
// and a form the layer lacks beside one, which PostgreSQL does not.
template <typename Binds>
void check_immutable(const SqlError& refused, std::size_t before, std::int32_t at, const Binds& binds) {
  const MutableScope folded{true};
  try {
    if (binds(folded) || folded.met()) throw refused;
  } catch (const SqlError& error) {
    if (error.unsupported() && folded.met()) throw refused;
    throw at_stored_text(error, before, at);
  }
}

// A partial index's predicate binds as a WHERE of its table and, as
// PostgreSQL requires, reads only the row: no subquery (0A000), and no
// function that is not IMMUTABLE (42P17; the clock, random(), the text of a
// date), whose value could differ between the write
// that adds an entry and the one that removes it. Nor does it analyse a text
// for a search yet: a later analyzer may find other words in it, and the
// index records no version of one (docs/text_search_design.md, *The
// analyzer version*).
// `at` is where the text starts in the statement.
void check_index_predicate(const Table& t, const std::string& text, const Catalog& cat, std::int32_t at) {
  Binder b{cat, 0};
  const auto parsed = Binder::parsed_predicate(t, text, cat);
  if (Binder::searches_text(parsed)) not_supported("a text search in an index predicate", at);
  const auto refused = SqlError{"functions in index predicate must be marked IMMUTABLE", -1, kInvalidObjectDefinition};
  check_immutable(refused, Binder::before_predicate(t, cat).size(), at, [&](const MutableScope&) {
    for (const auto& w : parsed.where) {
      each_expression(w, [&](const ast::Expr& e) {
        note_mutable(e);
        refuse_other_enum(t, e, "an index predicate", e.pos);
      });
    }
    return std::ranges::any_of(b.index_predicate(t, text), [&](const logical::Expr& e) { return b.calls_mutable(e); });
  });
}

// CREATE TABLE's and ADD COLUMN's check of the expression of `c`, a column to
// be of `t`: that a write of `t` can compute it (Binder::generated), and that
// it gives a row one value for good. PostgreSQL looks at the expression before
// its cast to the column's type, so timestamptz may be assigned to a date but
// not cast to one. Errors are at the text's place in the statement, `at`, or
// at none where PostgreSQL has none, `at` -1 among them.
void check_generated(const Table& t, const Column& c, std::int32_t at, const Catalog& cat) {
  Binder b{cat, 0};
  const auto row = Binder::row_being_built(t);
  const auto refused = SqlError{"generation expression is not immutable", -1, kInvalidObjectDefinition};
  check_immutable(refused, Binder::kBeforeExpression.size(), at, [&](const MutableScope& folded) {
    const auto e = Binder::generation_expression(t, c.generated, cat);
    each_expression(e, [&](const ast::Expr& x) {
      note_mutable(x);
      refuse_other_enum(t, x, "a generation expression", x.pos);
    });
    // A bare literal calls nothing, and is read as the column's type.
    if (e.kind != ast::Expr::Kind::Literal && e.kind != ast::Expr::Kind::Const) {
      const tsearch::Scope quiet{tsearch::Scope::limits()};  // its NOTICEs are those of the binding below
      if (b.calls_mutable(b.generation_value(row, e)) || folded.met()) return true;
    }
    const MutableScope assigned;  // its cast to the column's type may be stable
    try {
      (void)b.generation_assigned(row, e, c);
    } catch (const SqlError& error) {
      if (error.sqlstate() != kDatatypeMismatch.view()) throw;
      throw SqlError{"column \"" + c.name + "\" is of type " + pg_type_name(c.sql) + " but default expression is of type " +
                         pg_type_name(b.generation_value(row, e).type),
                     -1, kDatatypeMismatch}
          .with_notes("", "You will need to rewrite or cast the expression.");
    }
    return false;
  });
}

// ON CONFLICT DO UPDATE's SET, one list per row of VALUES (`rows`, the
// values bound for each column): each column from an expression over the
// row that holds the key, its columns qualified by the table's name, or
// from EXCLUDED.col, the value the row proposed for col: its parameter, or
// col's default, where every row's is one of those and the row builder takes
// it for the column as it is; else (`excluded`) read from the row proposed,
// so what computed it is not run again, and assigned as SET assigns a value
// of its type. An unqualified column is
// ambiguous (42702), as both relations have it. EXCLUDED inside an
// expression is not supported yet (#908). The items are stored in column
// order; what the caller raises once the statement is bound is recorded in
// `folded`, a folding error after the `before` first places.
struct ConflictUpdate {
  std::vector<std::vector<std::pair<logical::ColumnRef, logical::Expr>>> rows;
  std::vector<std::pair<logical::ColumnRef, logical::Expr>> excluded;
};
auto conflict_update(Binder& b, const Table& t, const std::vector<ast::Assignment>& set,
                     const std::vector<std::vector<std::optional<logical::Expr>>>& rows, FoldedErrors& folded, std::size_t before)
    -> ConflictUpdate {
  constexpr std::string_view kExcluded = "excluded";
  auto excluded_column = [&](const ast::Expr& e) {
    const auto* c = t.column(e.column);
    if (c == nullptr || c->hidden) throw SqlError{"column excluded." + e.column + " does not exist", e.pos, kUndefinedColumn};
    return c;
  };
  // The references inside a value: none unqualified, no EXCLUDED.
  auto qualified = [&](this const auto& self, const ast::Expr& e) -> void {
    if (e.kind == ast::Expr::Kind::Column && e.table == kExcluded) {
      (void)excluded_column(e);
      not_yet("EXCLUDED in an expression", e.pos);
    }
    if (e.kind == ast::Expr::Kind::Column && e.table.empty()) {
      (void)Binder::column(t, e.column, e.pos);
      throw SqlError{"column reference \"" + e.column + "\" is ambiguous", e.pos, kAmbiguousColumn};
    }
    if (e.lhs) self(*e.lhs);
    if (e.rhs) self(*e.rhs);
    for (const auto& a : e.args) self(a);
  };
  // Whether each row gives EXCLUDED.x as a parameter or its default, which
  // `c` holds as it is.
  auto given = [&](const Column& x, const Column& c) {
    if (!x.generated.empty() || (x.sql != c.sql && !(is_integer(x.sql) && is_integer(c.sql)))) return false;
    const auto at = static_cast<std::size_t>(&x - t.columns.data());
    return std::ranges::all_of(rows, [&](const auto& row) { return !row[at] || row[at]->kind == logical::Expr::Kind::Param; });
  };
  // Each assignment: its column and its value, or the column EXCLUDED gives.
  struct Item {
    std::size_t at;  // the column's number: items are stored in their order
    logical::ColumnRef target;
    std::optional<logical::Expr> value;
    const Column* excluded{nullptr};
  };
  std::vector<Item> items;
  ConflictUpdate out;
  ListScope list{b, set, set_value, {}};
  for (const auto& a : set) {
    const auto* c = t.column(a.column);
    if (c == nullptr || c->hidden) {
      throw SqlError{"column \"" + a.column + "\" of relation \"" + t.name + "\" does not exist", a.pos, kUndefinedColumn};
    }
    folded.assign(*c);
    const auto& e = a.value;
    auto target = logical::column_of(t.id, *c).col;
    auto at = static_cast<std::size_t>(c - t.columns.data());
    if (e.kind == ast::Expr::Kind::Column && e.table == kExcluded) {
      const auto* x = excluded_column(e);
      if (given(*x, *c)) {
        items.push_back({at, target, std::nullopt, x});
      } else {
        out.excluded.emplace_back(target, b.assignment(logical::column_of(t.id, *x), *c, e.pos, "SET"));
      }
      if (!c->generated.empty()) folded.generated(*c);
      continue;
    }
    if (!c->generated.empty() && e.kind == ast::Expr::Kind::Default) continue;  // as update_set
    qualified(e);
    if (auto v = folded.bind(before + at, [&] { return assigned_value(b, t, e, *c, Binder::Assigned::Set); })) {
      items.push_back({at, target, std::move(v), nullptr});
    }
    if (!c->generated.empty()) folded.generated(*c);
  }
  std::ranges::stable_sort(items, {}, &Item::at);
  std::ranges::stable_sort(out.excluded, {}, [](const auto& s) { return s.first.col; });
  // A column the rows leave out proposes its default, bound once.
  std::map<std::size_t, logical::Expr> defaults;
  for (const auto& row : rows) {
    auto& list = out.rows.emplace_back();
    for (const auto& it : items) {
      if (it.value) {
        list.emplace_back(it.target, *it.value);
        continue;
      }
      auto at = static_cast<std::size_t>(it.excluded - t.columns.data());
      if (row[at]) {
        list.emplace_back(it.target, *row[at]);
        continue;
      }
      auto d = defaults.find(at);
      if (d == defaults.end()) d = defaults.emplace(at, b.fixed(default_as_text(it.excluded->sql, it.excluded->default_value), it.excluded->sql)).first;
      list.emplace_back(it.target, d->second);
    }
  }
  return out;
}

// INSERT … SELECT: the query bound with its select list as the values of
// the columns written (Binder::assign), a SELECT of rows: refused (0A000)
// where it groups, aggregates, is DISTINCT, or is a set operation, whose
// rows the plan gives through no Emit (#682). A column left out takes its
// default, a DEFAULT of the clock the statement's reading; a generated one
// must be left out, as PostgreSQL has no DEFAULT in a query's list.
auto insert_query(Binder& b, const Table& t, const ast::Insert& s) -> logical::NodePtr {
  std::vector<const Column*> columns;
  if (s.columns.empty()) {
    // The hidden row id is no column a statement fills.
    for (const auto& c : t.columns) {
      if (!c.hidden) columns.push_back(&c);
    }
  } else {
    columns = listed_columns(t, s);
  }
  b.assign({&t, std::move(columns), !s.columns.empty()});
  auto rows = b.select(*s.query);
  const auto* n = rows.get();
  while (std::holds_alternative<logical::Limit>(n->op) || std::holds_alternative<logical::Sort>(n->op)) {
    n = logical::input_of(*n)->get();
  }
  if (!std::holds_alternative<logical::Project>(n->op)) {
    not_supported("INSERT … SELECT of an aggregated, grouped or DISTINCT query", s.query->pos);
  }
  if (s.on_conflict && s.on_conflict->update) not_yet("INSERT … SELECT … ON CONFLICT DO UPDATE", s.on_conflict->pos);
  logical::InsertFrom out{std::move(rows), &t, {}, {}, b.checks(t), b.returning(t, s.returning), {}, b.view_checks(t, s.view_checks),
                          b.partial_predicates(t)};
  if (s.on_conflict) out.arbiter = b.arbiter(t, *s.on_conflict);
  const auto found = out.arbiter || !s.on_conflict;
  const auto filled = b.take_assigned();
  // Columns of `t`, so the first by address is the lowest-numbered.
  const Column* given = nullptr;
  for (const auto* c : filled) {
    out.columns.push_back(logical::column_of(t.id, *c).col);
    if (!c->generated.empty() && (given == nullptr || c < given)) given = c;
  }
  refuse_generated_given(given);
  if (!found) throw Binder::no_arbiter(*s.on_conflict);
  out.generated = b.generated(t);
  for (const auto& c : t.columns) {
    if (c.clock_default && !std::ranges::contains(filled, &c)) {
      out.fixed.emplace_back(logical::column_of(t.id, c).col, b.clock_reading(*c.clock_default, c));
    }
  }
  return logical::node(std::move(out));
}

}  // namespace

auto bind(const ast::Statement& stmt, const Catalog& cat) -> Bound { return bind(stmt, cat, {}); }

auto creation_name(const ast::ObjectName& name, bool relation, const Catalog& cat, std::int32_t pos) -> QualifiedName {
  return created_name(name, relation, cat, pos);
}

namespace {

auto bind_statement(const ast::Statement& stmt, const Catalog& cat, std::span<const SqlType> fixed_params) -> Bound;

}  // namespace

auto bind(const ast::Statement& stmt, const Catalog& cat, std::span<const SqlType> fixed_params) -> Bound {
  const ast::Repeats counted;
  TypeScope types{cat};
  tsearch::Scope search{tsearch::Scope::limits()};
  try {
    auto out = bind_statement(stmt, cat, fixed_params);
    out.notices = search.take_notices();
    return out;
  } catch (const ast::QualifiedTypeName& e) {
    throw qualified_type_error(e, cat);
  }
}

namespace {

// `stmt`, bound by `b`, with what the binder holds of it: its parameters and
// constants, its subqueries, the tables it made.
auto bound_by(Binder& b, std::variant<Ddl, logical::NodePtr> stmt, std::int32_t pos) -> Bound {
  auto types = b.param_types(pos);
  types.insert(types.end(), b.fixed_types().begin(), b.fixed_types().end());
  return {std::move(stmt), std::move(types), b.param_sql(), b.param_table(), b.param_info(),
          b.fixed_values(), b.take_clocks(), b.take_subqueries(), {}, b.take_instances()};
}

auto bind_statement(const ast::Statement& stmt, const Catalog& cat, std::span<const SqlType> fixed_params) -> Bound {
  if (const auto* cv = std::get_if<ast::CreateView>(&stmt)) return bind_create_view(*cv, cat);
  ViewExpander views{cat};
  auto expanded = views.statement(stmt);
  const auto& target = expanded ? *expanded : stmt;
  // WHERE CURRENT OF takes the table's key as parameters after the statement's own.
  auto own = param_count(target);
  std::uint32_t key_params = 0;
  std::uint32_t positioned_table = 0;
  auto positioned = [&](const ast::ObjectName& table, const std::string& cursor, std::int32_t pos) {
    if (cursor.empty()) return;
    const auto* t = cat.table(lookup_name(table, cat));
    if (t == nullptr) {
      if (cat.view(lookup_name(table, cat)) != nullptr) {
        throw SqlError{"\"" + table.name + "\" is a view: UPDATE and DELETE through a view are not supported yet (#678)", pos, kFeatureNotSupported};
      }
      throw SqlError{"relation \"" + table.written() + "\" does not exist", pos, kUndefinedTable};
    }
    key_params = bytecask::sql::narrow<std::uint32_t>(t->pk_col_ids.size());
    positioned_table = t->storage_id();
  };
  if (const auto* u = std::get_if<ast::Update>(&target)) positioned(u->table, u->current_of, u->pos);
  if (const auto* d = std::get_if<ast::Delete>(&target)) positioned(d->table, d->current_of, d->pos);
  Binder b{cat, own + key_params};
  b.fix_params(fixed_params);
  if (!views.used().empty()) b.forbid_row_key();
  auto bound_stmt = std::visit(
      [&](const auto& s) -> std::pair<std::variant<Ddl, logical::NodePtr>, std::int32_t> {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<T, ast::CreateTable>) {
          // Its schema first, then, IF NOT EXISTS and the name taken:
          // PostgreSQL skips the statement before it reads the definition,
          // so a wrong one is skipped too.
          auto name = created_name(s.table, true, cat, s.pos);
          if (s.if_not_exists && cat.relation_taken(name)) {
            return {Ddl{CreateTableDdl{name, {}, {}, {}, {}, true}}, s.pos};
          }
          if (s.refusal) throw *s.refusal;
          CreateTableDdl out{name, {}, s.pk, {}, {}, s.if_not_exists};
          out.pk_name = s.pk_name;
          for (const auto& c : s.columns) {
            out.columns.push_back(column_spec(c));
            if (c.primary_key) out.pk.push_back(c.name);
            if (!c.pk_name.empty()) out.pk_name = c.pk_name;
          }
          for (const auto& u : s.unique) out.unique.push_back({u.name, u.columns});
          const auto generated = std::ranges::any_of(s.columns, [](const ast::ColumnDefAst& c) { return c.generated.has_value(); });
          if (generated || !s.checks.empty()) {
            // Bound over the table as it will be, to refuse what a write could not
            // evaluate; the text is what the catalog keeps.
            // A name taken is PostgreSQL's error before either.
            if (cat.relation_taken(name)) throw SqlError{"relation \"" + name.name + "\" already exists", -1, kDuplicateTable};
            Table scratch;
            scratch.schema = name.schema;
            scratch.name = name.name;
            for (const auto& c : out.columns) {
              if (scratch.column(c.name) != nullptr) {
                throw SqlError{"column \"" + c.name + "\" specified more than once", -1, kDuplicateColumn};
              }
              scratch.columns.push_back({scratch.next_col_id++, c.name, c.sql, phys_type(c.sql), c.nullable, c.default_value});
              scratch.columns.back().generated = c.generated;
            }
            for (std::size_t i = 0; i < s.columns.size(); ++i) {
              if (s.columns[i].generated) check_generated(scratch, scratch.columns[i], s.columns[i].generated->pos, cat);
            }
            for (const auto& c : s.checks) {
              check_constraint(scratch, c.text, cat, c.pos);
              out.checks.push_back({c.name, c.text, c.column});
            }
          }
          for (const auto& f : s.foreign_keys) {
            // A table may reference itself, by the keys it is created with:
            // the same (schema, name), never the name alone.
            auto parent = lookup_name(f.table, cat);
            check_foreign_key(out, f, parent == name ? referenced_keys(out) : referenced_keys(*b.table(f.table, f.pos)));
            out.foreign_keys.push_back({f.name, f.columns, parent, f.ref_columns, static_cast<FkAction>(f.on_delete),
                                        static_cast<FkAction>(f.on_update)});
          }
          return {Ddl{std::move(out)}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateIndex>) {
          if (!schema_id(s.table.schema, cat)) throw missing_schema(s.table.schema, s.pos);
          const auto* t = b.table(s.table, s.pos);
          CreateIndexDdl out{s.index, lookup_name(s.table, cat), {}, s.unique, s.predicate};
          for (const auto& c : s.columns) {
            (void)Binder::column(*t, c.name, s.pos);
            out.columns.push_back({c.name, c.desc, c.lower});
          }
          if (!s.predicate.empty()) check_index_predicate(*t, s.predicate, cat, s.predicate_pos);
          return {Ddl{std::move(out)}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropTable>) {
          auto name = dropped_name(s.table, s.if_exists, cat, s.pos);
          if (!name) return {skipped_schema(s.table), s.pos};
          return {Ddl{DropTableDdl{*name, s.if_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropIndex>) {
          auto name = dropped_name(s.index, s.if_exists, cat, s.pos);
          if (!name) return {skipped_schema(s.index), s.pos};
          return {Ddl{DropIndexDdl{*name, s.if_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropView>) {
          auto name = dropped_name(s.view, s.if_exists, cat, s.pos);
          if (!name) return {skipped_schema(s.view), s.pos};
          return {Ddl{DropViewDdl{*name, s.if_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateView>) {
          throw std::logic_error("CREATE VIEW is bound by bind_create_view");
        } else if constexpr (std::is_same_v<T, ast::CreateProcedure>) {
          CreateProcedureDdl out{created_name(s.procedure, false, cat, s.pos), s.definition, s.replace, {}};
          for (const auto& a : s.args) {
            auto mode = a.mode == ast::ProcedureArgAst::Mode::In      ? ProcedureArg::Mode::In
                        : a.mode == ast::ProcedureArgAst::Mode::InOut ? ProcedureArg::Mode::InOut
                                                                      : ProcedureArg::Mode::Out;
            auto t = [&] {
              try {
                return sql_type(a.def);
              } catch (const ast::QualifiedTypeName& e) {
                // PostgreSQL 17 names a missing argument type without quotes.
                auto error = qualified_type_error(e, cat);
                if (error.sqlstate() != kUndefinedObject.view()) throw error;
                throw SqlError{"type " + e.schema() + "." + e.name() + " does not exist", e.pos(), kUndefinedObject};
              }
            }();
            // Only table records hold a jsonb (docs/jsonb_design.md, *Type names, columns and the type classes*).
            if (t.kind == SqlKind::Jsonb || is_search(t.kind)) {
              not_supported("a procedure argument of type " + sql_type_name(t), a.def.pos);
            }
            out.args.push_back({mode, a.def.name, t});
          }
          return {Ddl{std::move(out)}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateRole>) {
          return {Ddl{CreateRoleDdl{s.role}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropRole>) {
          return {Ddl{DropRoleDdl{s.roles, s.if_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::Grant>) {
          std::vector<QualifiedName> objects;
          for (const auto& o : s.objects) {
            if (!schema_id(o.schema, cat)) throw missing_schema(o.schema, s.pos);
            objects.push_back(lookup_name(o, cat));
          }
          GrantDdl out{s.grant, s.grant_option, {}, std::move(objects), s.grantees, s.grantor, GrantDdl::Target::Table};
          switch (s.target) {
            case ast::Grant::Target::Table: out.target = GrantDdl::Target::Table; break;
            case ast::Grant::Target::Sequence: out.target = GrantDdl::Target::Sequence; break;
            case ast::Grant::Target::Domain: out.target = GrantDdl::Target::Domain; break;
            case ast::Grant::Target::Type: out.target = GrantDdl::Target::Type; break;
          }
          for (const auto& p : s.privileges) out.privileges.push_back({p.name, p.columns});
          return {Ddl{std::move(out)}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateDomain>) {
          auto name = created_name(s.domain, false, cat, s.pos);
          auto base = sql_type(s.base);
          if (base.kind == SqlKind::Jsonb || is_search(base.kind)) not_supported("a domain over " + sql_type_name(base), s.base.pos);
          return {Ddl{CreateDomainDdl{std::move(name), base}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateType>) {
          return {Ddl{CreateTypeDdl{created_name(s.type, false, cat, s.pos), s.labels}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateSequence>) {
          return {Ddl{CreateSequenceDdl{created_name(s.sequence, true, cat, s.pos), s.if_not_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropTypeOrSequence>) {
          using K = ast::DropTypeOrSequence::Kind;
          auto name = dropped_name(s.name, s.if_exists, cat, s.pos);
          if (!name) return {skipped_schema(s.name), s.pos};
          if (s.kind == K::Sequence) return {Ddl{DropSequenceDdl{*name, s.if_exists}}, s.pos};
          return {Ddl{DropTypeDdl{*name, s.kind == K::Domain, s.if_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateSchema>) {
          auto owner = s.authorization && !s.authorization->empty() ? s.authorization : std::nullopt;
          return {Ddl{CreateSchemaDdl{s.name, std::move(owner), s.if_not_exists}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropSchema>) {
          return {Ddl{DropSchemaDdl{s.names, s.if_exists, s.cascade}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::DropProcedure>) {
          auto name = dropped_name(s.procedure, s.if_exists, cat, s.pos);
          if (!name) return {skipped_schema(s.procedure), s.pos};
          DropProcedureDdl out{*name, std::nullopt, s.if_exists};
          if (s.arg_types) {
            out.arg_types.emplace();
            // Only the kind is compared, so a NUMERIC needs no precision here.
            for (const auto& t : *s.arg_types) {
              out.arg_types->push_back(t.type == "numeric" && t.typmods.empty() ? SqlType{SqlKind::Decimal} : sql_type(t));
            }
          }
          return {Ddl{std::move(out)}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::AddColumn>) {
          if (!schema_id(s.table.schema, cat)) throw missing_schema(s.table.schema, s.pos);
          (void)b.table(s.table, s.pos);
          if (s.column.primary_key) throw SqlError{"ADD COLUMN cannot add a primary key column", s.column.pos};
          if (!s.column.unique.empty()) not_yet("ADD COLUMN … UNIQUE", s.column.pos);
          if (!s.column.references.empty()) not_yet("ADD COLUMN … REFERENCES", s.column.pos);
          if (!s.column.checks.empty()) not_yet("ADD COLUMN … CHECK", s.column.pos);
          // Plans compiled before it fill a new column with its stored default.
          if (is_session_name(s.column.default_clock)) not_supported("ADD COLUMN … DEFAULT of a session function", s.column.pos);
          if (!s.column.default_clock.empty()) not_yet("ADD COLUMN … DEFAULT of the clock", s.column.pos);
          auto spec = column_spec(s.column);
          if (!spec.generated.empty()) {
            // Over the columns the table has and itself, which it may not read.
            auto with = *b.table(s.table, s.pos);
            Column c{with.next_col_id, spec.name, spec.sql, phys_type(spec.sql), spec.nullable, {}};
            c.generated = spec.generated;
            if (with.column(spec.name) == nullptr) {
              with.columns.push_back(c);
              check_generated(with, with.columns.back(), -1, cat);
            }
          } else if (!spec.nullable && std::holds_alternative<std::monostate>(spec.default_value)) {
            throw SqlError{"column \"" + s.column.name + "\" is NOT NULL and needs a DEFAULT for the existing rows",
                           s.column.pos};
          }
          return {Ddl{AddColumnDdl{lookup_name(s.table, cat), std::move(spec)}}, s.pos};
        } else if constexpr (std::is_same_v<T, ast::CreateTableAs>) {
          // The API binds the query alone and creates the table from its rows.
          throw std::logic_error("CREATE TABLE AS is bound through its query");
        } else if constexpr (std::is_same_v<T, ast::Insert>) {
          const auto* t = b.written_table(s.table, s.pos, "insert into");
          if (s.query) return {insert_query(b, *t, s), s.pos};
          logical::Insert out{t, {}, {}};
          const auto width = s.rows.front().size();  // every row's: the parser checked
          std::vector<const Column*> targets;
          if (s.columns.empty()) {
            // As PostgreSQL: the values fill the leading columns and the rest
            // take their defaults, so a column added later changes nothing.
            // The hidden row id is no column a statement fills.
            for (const auto& c : t->columns) {
              if (targets.size() == width) break;
              if (!c.hidden) targets.push_back(&c);
            }
            if (width > targets.size()) {
              throw SqlError{"INSERT has more expressions than target columns", s.pos};
            }
          } else {
            targets = listed_columns(*t, s);
          }
          if (targets.size() != width) {
            throw SqlError{"INSERT has " + std::to_string(width) + " values for " + std::to_string(targets.size()) + " columns",
                           s.pos};
          }
          // Each row is written as one INSERT of it would be, in order. A
          // column left out with a clock default takes the statement's reading.
          const Column* given = nullptr;  // the lowest-numbered generated column given a value
          // PostgreSQL's planner folds one row's values first, in column
          // order; more rows' last, as they are written.
          FoldedErrors folded;
          const auto width_of_table = t->columns.size();
          const auto one = s.rows.size() == 1;
          for (const auto& values : s.rows) {
            ListScope list{b, values, row_value, {}};
            auto& row = out.rows.emplace_back(t->columns.size());
            for (std::size_t i = 0; i < targets.size(); ++i) {
              if (!targets[i]->generated.empty()) {
                if (values[i].kind == ast::Expr::Kind::Default) continue;
                if (given == nullptr || targets[i] < given) given = targets[i];
              }
              auto at = static_cast<std::size_t>(targets[i] - t->columns.data());
              const auto place = one ? at : width_of_table + (out.rows.size() - 1) * width + i;
              row[at] = folded.bind(place, [&] { return b.value(*t, values[i], *targets[i], Binder::Assigned::Values); });
              if (!row[at]) row[at] = b.fixed(Datum{}, targets[i]->sql);  // until the error is raised
            }
            for (std::size_t at = 0; at < t->columns.size(); ++at) {
              const auto& c = t->columns[at];
              if (!row[at] && c.clock_default) row[at] = b.clock_reading(*c.clock_default, c);
            }
          }
          // A column left out takes its default. One that is NOT NULL with no
          // default, a primary key column among them, is refused when the
          // row is built (BC_C_NOT_NULL), as a NULL given for it is.
          out.checks = b.checks(*t);
          out.partial = b.partial_predicates(*t);
          out.view_checks = b.view_checks(*t, s.view_checks);
          out.returning = b.returning(*t, s.returning);
          if (s.on_conflict) out.arbiter = b.arbiter(*t, *s.on_conflict);
          const auto found = out.arbiter || !s.on_conflict;
          std::optional<ConflictUpdate> updated;
          if (s.on_conflict && s.on_conflict->update) {
            updated = conflict_update(b, *t, *s.on_conflict->update, out.rows, folded, one ? width_of_table : 0);
          }
          refuse_generated_given(given);
          folded.raise();
          if (!found) throw Binder::no_arbiter(*s.on_conflict);
          out.generated = b.generated(*t);
          if (updated) {
            auto& update = *updated;
            auto set = update.excluded;
            std::ranges::copy(update.rows.front(), std::back_inserter(set));
            out.update_generated = b.regenerated(*t, set);
            out.update = std::move(update.rows);
            out.excluded = std::move(update.excluded);
          }
          return {logical::node(std::move(out)), s.pos};
        } else if constexpr (std::is_same_v<T, ast::Select>) {
          return {b.select(s), s.pos};
        } else if constexpr (std::is_same_v<T, ast::Update>) {
          const auto* t = b.updated_table(s.table, s.pos, "update");
          FoldedErrors folded;
          auto set = update_set(b, *t, s, folded);
          b.set_scope({t});
          auto rows = b.rows(*t, s.current_of.empty() ? b.where(*t, s.where) : b.current_of(*t, own, s.pos));
          auto checks = b.checks(*t);
          auto returning = b.returning(*t, s.returning);
          folded.raise();
          auto generated = b.regenerated(*t, set);
          return {logical::node(logical::Update{std::move(rows), t, std::move(set), std::move(checks), std::move(returning),
                                                b.partial_predicates(*t), std::move(generated)}),
                  s.pos};
        } else {
          const auto* t = b.updated_table(s.table, s.pos, "delete from");
          b.set_scope({t});
          auto rows = b.rows(*t, s.current_of.empty() ? b.where(*t, s.where) : b.current_of(*t, own, s.pos));
          return {logical::node(logical::Delete{std::move(rows), t, b.returning(*t, s.returning)}), s.pos};
        }
      },
      target);
  auto out = bound_by(b, std::move(bound_stmt.first), bound_stmt.second);
  out.views = views.used();
  out.key_columns = b.key_columns();
  out.key_table = key_params != 0 ? positioned_table : b.key_table();
  out.key_params = key_params;
  return out;
}

}  // namespace

namespace {

auto has_pos(const ast::Expr& e, std::int32_t pos) -> bool {
  return e.pos == pos || (e.lhs && has_pos(*e.lhs, pos)) || (e.rhs && has_pos(*e.rhs, pos)) ||
         std::ranges::any_of(e.args, [&](const ast::Expr& a) { return has_pos(a, pos); });
}

// The largest constant expression in e holding the node at `pos`, made NULL.
auto null_constant_at(ast::Expr& e, std::int32_t pos) -> bool {
  if (is_constant(e)) {
    if (!has_pos(e, pos)) return false;
    ast::Expr null{ast::Expr::Kind::Literal, {}, 0, nullptr, nullptr, e.pos};
    null.alias = std::move(e.alias);
    e = std::move(null);
    return true;
  }
  return (e.lhs && null_constant_at(*e.lhs, pos)) || (e.rhs && null_constant_at(*e.rhs, pos)) ||
         std::ranges::any_of(e.args, [&](ast::Expr& a) { return null_constant_at(a, pos); });
}

auto null_constant_at(ast::Compare& c, std::int32_t pos) -> bool {
  return null_constant_at(c.lhs, pos) || null_constant_at(c.rhs, pos) ||
         std::ranges::any_of(c.args, [&](ast::Compare& a) { return null_constant_at(a, pos); });
}

}  // namespace

auto bind_generated_column(const Table& table, const Column& column, const Catalog& cat) -> Bound {
  const TypeScope types{cat};
  const tsearch::Scope search{tsearch::Scope::limits()};  // its NOTICEs were the DDL's
  Binder b{cat, 0};
  b.set_scope({&table});
  logical::Update fill{.input = b.rows(table, {}), .table = &table, .set = {}, .checks = {}, .returning = {}, .partial = {}, .generated = {}};
  fill.partial = b.partial_predicates(table);
  fill.generated = b.generated(table, [&](const Column& c, const ast::Expr&) { return c.id == column.id; });
  return bound_by(b, logical::node(std::move(fill)), -1);
}

auto bind_schema_element(const ast::SchemaElement& element, std::uint32_t schema, const Catalog& cat) -> Bound {
  if (element.refusal) throw *element.refusal;
  auto relation_in = [&](std::uint32_t at, const std::string& name) { return cat.relation_taken({at, name}); };
  // Public's is the default: only a name the new schema holds is marked.
  auto relation_on_path = [&](ast::ObjectName& n) {
    if (n.schema.empty() && relation_in(schema, n.name)) n.path_schema = schema;
  };
  auto statement = std::visit(
      [&](const auto& e) -> ast::Statement {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, ast::CreateView>) {
          ast::CreateView out{e.view, e.columns, ast::clone(e.query), e.pos, e.definition};
          path_names(out.query, relation_on_path);
          return out;
        } else if constexpr (std::is_same_v<T, ast::CreateTable>) {
          auto out = e;
          // A table referencing itself finds itself in the new schema, where
          // the path finds it once it exists, as PostgreSQL adds the key.
          for (auto& f : out.foreign_keys) {
            if (f.table.schema.empty() && f.table.name == e.table.name) {
              f.table.path_schema = schema;
            } else {
              relation_on_path(f.table);
            }
          }
          return out;
        } else if constexpr (std::is_same_v<T, ast::Grant>) {
          auto out = e;
          const auto types = e.target == ast::Grant::Target::Domain || e.target == ast::Grant::Target::Type;
          for (auto& o : out.objects) {
            if (!o.schema.empty()) continue;
            if (types ? cat.type(QualifiedName{schema, o.name}) != nullptr : relation_in(schema, o.name)) o.path_schema = schema;
          }
          return out;
        } else {
          return e;  // its names are the new schema's, as the parser wrote them
        }
      },
      element.statement);
  return bound::bind(statement, cat);
}

auto null_failing_constant(ast::Select& s, std::int32_t pos) -> bool {
  if (pos < 0 || s.set) return false;
  auto found = false;
  ast::each_operand(s, [&](auto& x) { found = found || null_constant_at(x, pos); });
  return found;
}

}  // namespace bytecask::sql::bound
