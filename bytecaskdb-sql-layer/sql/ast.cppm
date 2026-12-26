// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ast.cppm — the small AST the parser hands the binder: the prototype's DML
// forms and the stage-1 DDL of docs/catalog_design.md. Names are as
// written; positions are byte offsets into the statement text, -1 where
// libpg_query gives none.
//
// prototype: replaced by the designed front end (#492).

module;
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

export module bytecask.sql.ast;

export import bytecask.sql.sqlstate;
export import bytecask.sql.names;
import bytecask.sql.stack;

export namespace bytecask::sql::ast {

// The functions over arrays, each a Func of its name.
inline constexpr std::array<std::string_view, 10> kArrayFunctions{
    "array_append", "array_prepend", "array_cat",   "array_position",  "array_remove",
    "array_replace", "array_length", "cardinality", "array_to_string", "string_to_array"};

// A relation's, procedure's or type's name as written: its schema, "" when
// unqualified, and its name, each folded as PostgreSQL folds them. The
// binder resolves it against its catalog to a QualifiedName
// (docs/catalog_design.md, *Name resolution with schemas*): the parser
// never knows a schema's id, which a later statement may change.
struct ObjectName {
  std::string schema;
  std::string name;
  // An unqualified name a schema element reads, found by the element's path
  // (the schema being created, then public) in the schema it names: the
  // binder looks it up there rather than in public. Set by the binder
  // (bind_schema_element), never by the parser; nullopt for every other name.
  std::optional<std::uint32_t> path_schema;

  // As PostgreSQL writes a name in the messages that qualify it: "s.t", or "t".
  [[nodiscard]] auto written() const -> std::string { return schema.empty() ? name : schema + "." + name; }
  friend auto operator==(const ObjectName&, const ObjectName&) -> bool = default;
};

// A failure to parse, or a form outside the prototype's scope. Carries the
// SQLSTATE PostgreSQL reports for the same fault; 42601 (syntax_error) is the
// default, for a syntax error and for a form the layer does not support yet.
class SqlError : public std::runtime_error {
public:
  SqlError(const std::string& what, std::int32_t pos, SqlState sqlstate = kSyntaxError)
      : std::runtime_error{what}, pos_{pos}, sqlstate_{sqlstate} {}
  SqlError(const SqlError&) = default;
  SqlError& operator=(const SqlError&) = default;
  ~SqlError() override;  // out of line: anchors the vtable (-Wweak-vtables)
  [[nodiscard]] auto pos() const noexcept -> std::int32_t { return pos_; }
  [[nodiscard]] auto sqlstate() const noexcept -> std::string_view { return sqlstate_.view(); }
  // Whether PostgreSQL raises it as it analyses the statement, before it
  // looks for a table the statement creates or plans the statement: an
  // unknown literal's input function rejecting the text ('abc'::int, DATE
  // '2020-13-01'). A data exception that is not raises as the constant is
  // folded, when the statement is planned (1/0).
  [[nodiscard]] auto at_analysis() const noexcept -> bool { return at_analysis_; }
  void mark_at_analysis() noexcept { at_analysis_ = true; }
  // PostgreSQL's DETAIL, HINT and CONTEXT for the error, empty where it has
  // none. Shared, so copying the error cannot throw.
  [[nodiscard]] auto detail() const noexcept -> std::string_view { return notes_ ? std::string_view{notes_->detail} : ""; }
  [[nodiscard]] auto hint() const noexcept -> std::string_view { return notes_ ? std::string_view{notes_->hint} : ""; }
  [[nodiscard]] auto context() const noexcept -> std::string_view { return notes_ ? std::string_view{notes_->context} : ""; }
  [[nodiscard]] auto with_notes(std::string detail, std::string hint, std::string context = {}) && -> SqlError&& {
    notes_ = std::make_shared<const Notes>(Notes{std::move(detail), std::move(hint), std::move(context)});
    return std::move(*this);
  }

private:
  struct Notes {
    std::string detail;
    std::string hint;
    std::string context;
  };
  std::int32_t pos_;
  SqlState sqlstate_;
  bool at_analysis_{false};
  std::shared_ptr<const Notes> notes_;
};

// PostgreSQL's 54001, for a statement nested too deeply for the stack of the
// thread it is given on, or too long for it.
[[nodiscard]] auto too_complex() -> SqlError;

// Throws too_complex when the thread's stack is all but used. Each function
// that recurses once per level of a statement or its plan calls it first,
// however small its frame: a walk called at each level of another one starts
// where that one has used the stack.
void check_stack();

// A statement the layer does not support where it was given, the API's
// FeatureNotSupported (api/database.cppm): SQLSTATE 0A000. Here, below the
// planner, so the planner can refuse with it.
class FeatureNotSupported : public std::logic_error {
public:
  using std::logic_error::logic_error;
  FeatureNotSupported(const FeatureNotSupported&) = default;
  FeatureNotSupported& operator=(const FeatureNotSupported&) = default;
  ~FeatureNotSupported() override;  // out of line: anchors the vtable (-Wweak-vtables)
};

// A constant, as written: a literal, or DEFAULT's operand. Numbers keep
// their text, so the binder folds them exactly to the type they meet.
struct Literal {
  enum class Kind { Null, Integer, Number, String, Bool };
  Kind kind{Kind::Null};
  std::string text;  // Integer and Number: the digits as written; String: the bytes
  bool b{false};     // Bool
  std::int32_t pos{-1};
};

struct Select;

// A comparison as a value (SELECT 3 < 5): its operator, <> among them. A
// WHERE's comparisons are Compare's, below.
enum class ValueCompare { Eq, Ne, Lt, Le, Gt, Ge };

// A select-list, SET or comparison operand: a column, a parameter, a
// literal (an integer within BIGINT after + or - is a Const), a sum,
// difference, product or quotient of two, unary + or - of one, a comparison of two, IS [NOT]
// NULL of one, AND, OR or NOT of boolean expressions, a cast of
// one (DATE '…' and '…'::date alike), an aggregate: COUNT(*), or
// COUNT, SUM, MIN, MAX, AVG or array_agg of an expression, [DISTINCT],
// array_agg's with an ORDER BY; or a scalar
// subquery, (SELECT …), the value of its one row; CASE (searched, or simple
// on `lhs`), COALESCE and NULLIF; a string function or ||; or, in a select list only,
// * or `table`.*, which the binder expands to columns.
struct Expr {
  enum class Kind { Column, Param, Const, Literal, Add, Sub, Mul, Div, Star, Plus, Neg, Compare, IsNull, Not, And, Or, Cast, Aggregate, Subquery, Case, Coalesce, NullIf, Func, Clock, Default };
  enum class Fn { Count, Sum, Min, Max, Avg, ArrayAgg };
  // A key of an aggregate's own ORDER BY.
  struct KeyOrder {
    bool desc{false};
    bool nulls_first{false};

    friend auto operator==(const KeyOrder&, const KeyOrder&) -> bool = default;
  };
  Kind kind;
  // Column: its name; "", which no statement can write, for the first column
  // of the primary key of `table`, a hidden row id included.
  std::string column;
  std::uint32_t param{0};   // Param: zero-based ($1 is 0)
  std::unique_ptr<Expr> lhs, rhs;  // Add, Sub, Mul, Div, Compare; Plus, Neg, IsNull and Cast: rhs
  std::int32_t pos{-1};
  std::string table;          // Column, Star: the table it is qualified by, "" for none
  // Column, Star: the schema `table` is qualified by (s.t.c), "" for none.
  // The parser resolves it against the FROM items and clears it, which
  // schema_written then tells: the name is a table's column, never a
  // procedure's variable.
  std::string schema;
  bool schema_written{false};
  std::int64_t constant{0};   // Const: an integer literal (Add and Sub's right operand only)
  Fn fn{Fn::Count};           // Aggregate
  bool distinct{false};       // Aggregate: of DISTINCT values
  std::vector<KeyOrder> order;  // Aggregate, ArrayAgg: its ORDER BY keys, whose expressions follow its value in `args`
  bool star{false};           // Aggregate: COUNT(*), no argument; any other has its one in `args`
  bool negated{false};        // IsNull: IS NOT NULL
  Literal literal{};          // Literal
  ValueCompare cmp{ValueCompare::Eq};  // Compare
  std::string cast_type;               // Cast: libpg_query's last type name, as a column's
  std::string cast_schema;             // Cast: a user schema qualifying it (ColumnDefAst::type_schema)
  std::vector<std::int32_t> cast_typmods;
  std::shared_ptr<const Select> subquery;  // Subquery
  bool exists{false};  // Subquery: EXISTS (…), a BOOLEAN, not the subquery's value
  // Case: WHEN a row of the THEN's table is there, written by the binder
  // around a view's item where an outer join may have none: the item, of its
  // type, or NULL.
  bool null_extended{false};
  std::string alias;  // a select-list item's AS name, "" for none
  // And, Or: two or more operands; Not: one. Case: WHEN, THEN, WHEN, THEN … in order, `lhs` the simple form's operand
  // and `rhs` its ELSE, each none where absent. Coalesce: its arguments.
  // NullIf: `lhs` and `rhs`. Aggregate: its argument, none for COUNT(*).
  std::vector<Expr> args;
  // Func: a string function, abs, % or ||, `func` its name as PostgreSQL resolves it
  // (btrim for TRIM(BOTH …), position(string, substring) for POSITION(sub IN
  // string)), its operands in `args`.
  std::string func;
  // Clock: `func` is the SQL name (current_date, localtime, …) and `constant`
  // the precision written after it, -1 for none; `column` is the call's name
  // for now(), current_database() and current_schema(), the name of its
  // output column, "" for the others, named by `func`. A
  // session function (current_user, current_role, user, session_user,
  // current_catalog, current_schema) is a Clock too, of no precision: a
  // value read when the statement runs. So is pg_current_snapshot()::text,
  // `func` and `column` "pg_current_snapshot".
};

// One conjunct of a WHERE clause: two expressions compared; or, as a
// predicate, AND, OR or NOT of conjuncts (`args`), `lhs` IS NULL, `lhs`
// LIKE the pattern `rhs`, with its ESCAPE as written, EXISTS (`subquery`),
// or `lhs` compared by `quantified` with ANY or ALL (`all`) of the
// subquery's rows: IN is = ANY, NOT IN its NOT. The
// parser writes <>, BETWEEN and IN with them: NOT (a = b); a >= lo AND a <=
// hi; a = x OR a = y. Value: any other expression, `lhs`, standing alone
// (WHERE flag, WHERE CASE … END), which must be a BOOLEAN.
struct Compare {
  enum class Op { Eq, Lt, Le, Gt, Ge };
  enum class Kind { Compare, And, Or, Not, IsNull, Like, Exists, Quantified, Const, Value };
  Op op;
  Expr lhs, rhs;
  std::int32_t pos{-1};
  std::uint32_t on{0};  // 0: the WHERE's; k: the ON conjunct of Select::from[k]
  // An ON's first FROM item: it sees from[on_from] to from[on], the items of
  // its own join. 0 but for a join in parentheses or after a comma.
  std::uint32_t on_from{0};
  Kind kind{Kind::Compare};
  std::vector<Compare> args;  // And, Or: two or more; Not: one
  std::optional<std::string> escape;  // Like: ESCAPE's string; none for the default, a backslash
  std::optional<std::uint32_t> escape_param;  // Like: ESCAPE $n, zero-based, in place of `escape`
  bool fold{false};  // Like: ILIKE, ASCII letters matched in either case
  std::shared_ptr<const Select> subquery;  // Exists, Quantified
  ValueCompare quantified{ValueCompare::Eq};
  bool all{false};
  bool ne{false};  // Compare, Eq: written <> (or !=), under its NOT; an error names <>
  std::optional<bool> truth;  // Const: TRUE or FALSE; none for NULL
  // Value: what PostgreSQL's 42804 for a non-BOOLEAN names it an argument
  // of: WHERE, JOIN/ON, HAVING, or the AND, OR or NOT around it.
  std::string arg_of;
};

// A copy of e, which owns its operands.
[[nodiscard]] auto clone(const Expr& e) -> Expr {
  check_stack();
  Expr out{e.kind, e.column, e.param, nullptr, nullptr, e.pos};
  if (e.lhs) out.lhs = std::make_unique<Expr>(clone(*e.lhs));
  if (e.rhs) out.rhs = std::make_unique<Expr>(clone(*e.rhs));
  out.table = e.table;
  out.schema = e.schema;
  out.schema_written = e.schema_written;
  out.constant = e.constant;
  out.fn = e.fn;
  out.distinct = e.distinct;
  out.order = e.order;
  out.star = e.star;
  out.negated = e.negated;
  out.literal = e.literal;
  out.cmp = e.cmp;
  out.cast_type = e.cast_type;
  out.cast_typmods = e.cast_typmods;
  out.cast_schema = e.cast_schema;
  out.subquery = e.subquery;  // never changed once parsed: shared
  out.exists = e.exists;
  out.null_extended = e.null_extended;
  for (const auto& a : e.args) out.args.push_back(clone(a));
  out.func = e.func;
  return out;
}

// The expressions a statement repeats: the parser an IN's left side for each
// value, the binder a view's item for each reference to it. A short text can
// ask for any number of them, k + k + … IN (1, 2, …) or a few views each
// naming an item of the one below it twice, and all of them exist before the
// plan's text is there to be measured (Writer::kMostText). So a parse and a
// bind each have a Repeats on their stack, which counts them for its thread
// from there on.
class Repeats {
public:
  // Each about a gigabyte in all. What a parse repeats is bound and planned
  // too, up to a text that is too long; much of what a bind does is an item
  // of a view the statement does not name, an expression and no more.
  static constexpr std::size_t kMostParsed = std::size_t{1} << 19;
  static constexpr std::size_t kMostBound = std::size_t{1} << 21;

  explicit Repeats(std::size_t most) noexcept;
  ~Repeats();
  Repeats(const Repeats&) = delete;
  Repeats& operator=(const Repeats&) = delete;
  Repeats(Repeats&&) = delete;
  Repeats& operator=(Repeats&&) = delete;

private:
  friend void count_repeated(std::size_t nodes, std::int32_t pos);
  Repeats* outer_;
  std::size_t most_;
  std::size_t nodes_{0};
};

// Counts `nodes` expressions as repeated, and throws SqlError 54001 past what
// the Repeats counting them allows.
void count_repeated(std::size_t nodes, std::int32_t pos);

// Counts e as repeated once more. A column or a constant alone counts
// nothing: it is no more than what the text has beside it.
void count_repeated(const Expr& e);

// A copy of e where the statement repeats it.
[[nodiscard]] auto repeated(const Expr& e) -> Expr {
  count_repeated(e);
  return clone(e);
}

// An ORDER BY key: an expression of the FROM columns, a column reference
// the most common one. An output name or a position of a plain SELECT's
// select item is that item's expression, as the parser resolves it.
struct OrderItem {
  Expr expr;
  // ORDER BY 2: the select-list position, 1-based, and no expression. The
  // parser resolves it in a plain SELECT; a set operation's the binder does.
  std::int64_t position{0};
  bool desc{false};
  std::int32_t pos{-1};
  // NULLS FIRST (true) or NULLS LAST (false); nullopt for PostgreSQL's
  // default, last under ASC and first under DESC.
  std::optional<bool> nulls_first;
  // `expr` is an unqualified name a plain SELECT's ORDER BY reads: a select
  // item's output name, else an input column's, as the catalog tells (the
  // binder's place_order_names).
  bool unplaced{false};
};

[[nodiscard]] auto clone(const OrderItem& o) -> OrderItem {
  return {clone(o.expr), o.position, o.desc, o.pos, o.nulls_first, o.unplaced};
}

[[nodiscard]] auto clone(const std::vector<OrderItem>& order_by) -> std::vector<OrderItem> {
  std::vector<OrderItem> out;
  for (const auto& o : order_by) out.push_back(clone(o));
  return out;
}

// Whether two expressions are written alike, as PostgreSQL's equal() finds
// two select items or an ORDER BY key and a select item one: their kinds,
// names, constants and operands, a subquery's too (same_select); never their
// positions or AS names. Two column references
// are alike where `same_column` says: by default as written; the binder's
// GROUP BY matching passes one that compares the columns they resolve to,
// so `lower(t.b)` is `lower(b)`. A literal is alike only one of its class
// and text: `1` and `1.0`, `1.0` and `1.00`, `'1'` and `1` differ, and an
// integer's text is its value's (the parser prints it), so `01` is `1`.
[[nodiscard]] auto same_select(const Select& a, const Select& b) -> bool;

template <typename SameColumn>
[[nodiscard]] auto same_expr(const Expr& a, const Expr& b, const SameColumn& same_column) -> bool {
  check_stack();
  if (a.kind == Expr::Kind::Column && b.kind == Expr::Kind::Column) return same_column(a, b);
  auto alike = [&](const Expr& x, const Expr& y) { return same_expr(x, y, same_column); };
  auto both = [&](const std::unique_ptr<Expr>& x, const std::unique_ptr<Expr>& y) {
    return x == nullptr ? y == nullptr : y != nullptr && alike(*x, *y);
  };
  return a.kind == b.kind && a.column == b.column && a.param == b.param && a.table == b.table && a.schema == b.schema &&
         a.constant == b.constant && a.fn == b.fn && a.distinct == b.distinct && a.order == b.order && a.star == b.star && a.negated == b.negated &&
         a.literal.kind == b.literal.kind && a.literal.text == b.literal.text && a.literal.b == b.literal.b &&
         a.cmp == b.cmp && a.cast_type == b.cast_type && a.cast_schema == b.cast_schema && a.cast_typmods == b.cast_typmods && a.exists == b.exists &&
         (a.subquery == b.subquery || (a.subquery && b.subquery && same_select(*a.subquery, *b.subquery))) &&
         a.func == b.func && both(a.lhs, b.lhs) && both(a.rhs, b.rhs) &&
         std::ranges::equal(a.args, b.args, alike);
}

[[nodiscard]] auto same_expr(const Expr& a, const Expr& b) -> bool {
  return same_expr(a, b, [](const Expr& x, const Expr& y) {
    return x.column == y.column && x.table == y.table && x.schema == y.schema;
  });
}

// A FOREIGN KEY constraint of CREATE TABLE, on a column (REFERENCES) or
// on the table: its name, "" for none, its columns, and the table and
// columns it references, none for that table's primary key, and its ON
// DELETE and ON UPDATE actions as the catalog's FkAction numbers them:
// 0 NO ACTION, 1 RESTRICT, 2 CASCADE (ON DELETE only).
struct ForeignKeyAst {
  std::string name;
  std::vector<std::string> columns;
  ObjectName table;
  std::vector<std::string> ref_columns;
  std::int32_t pos{-1};
  std::uint8_t on_delete{0};
  std::uint8_t on_update{0};
};

// A CHECK constraint of CREATE TABLE, on a column or on the table: its name,
// "" for none, and the text of its expression, as written between the
// parentheses. `column` is the column a column CHECK is written on, "" for
// a table's.
struct CheckAst {
  std::string name;
  std::string text;
  std::int32_t pos{-1};
  std::string column;
};

struct ColumnDefAst {
  std::string name;
  std::string type;                    // libpg_query's last type name: int8, varchar, numeric, …
  std::vector<std::int32_t> typmods;   // VARCHAR(n): {n}; NUMERIC(p, s): {p, s} or {p}
  bool not_null{false};
  bool primary_key{false};
  std::optional<Literal> default_value;
  std::int32_t pos{-1};
  // Each UNIQUE constraint on the column: its name, "" for none.
  std::vector<std::string> unique;
  std::vector<ForeignKeyAst> references;  // each REFERENCES on the column
  std::vector<CheckAst> checks;    // each CHECK on the column
  // DEFAULT of the clock: current_date, current_timestamp (now() too),
  // localtime or localtimestamp, and its precision, -1 for none written.
  std::string default_clock;
  std::int64_t default_clock_precision{-1};
  // The user schema `type` is qualified by (s.d), "" for none or
  // pg_catalog: the parser cannot tell a missing schema (3F000) from a
  // missing type (42704), so the binder raises QualifiedTypeName for it.
  std::string type_schema;
  // A DEFAULT written as a constant cast to a type (''::character varying,
  // '0'::bigint, '{}'::jsonb): the type, as `type`, `typmods` and
  // `type_schema` name a column's; "" for a plain constant.
  std::string default_cast;
  std::vector<std::int32_t> default_cast_typmods;
  std::string default_cast_schema;
  std::string pk_name{};  // its PRIMARY KEY's, "" if unnamed
};

// A type qualified by a user schema, raised where the type is read and
// resolved against the catalog by the binder's entry points into 3F000 or
// 42704 (docs/catalog_design.md, *Name resolution with schemas*): no domain
// or shell type is a usable type yet, so a qualified one is always refused.
class QualifiedTypeName : public SqlError {
public:
  QualifiedTypeName(std::string schema, std::string name, std::int32_t pos)
      : SqlError{"schema \"" + schema + "\" does not exist", pos, kInvalidSchemaName},
        schema_{std::move(schema)},
        name_{std::move(name)} {}
  QualifiedTypeName(const QualifiedTypeName&) = default;
  QualifiedTypeName& operator=(const QualifiedTypeName&) = default;
  ~QualifiedTypeName() override;  // out of line: anchors the vtable (-Wweak-vtables)
  [[nodiscard]] auto schema() const -> const std::string& { return schema_; }
  [[nodiscard]] auto name() const -> const std::string& { return name_; }

private:
  std::string schema_;
  std::string name_;
};

// A UNIQUE constraint of CREATE TABLE, on a column or on the table, in the
// order written: its name ("" for one the catalog chooses) and columns.
struct UniqueAst {
  std::string name;
  std::vector<std::string> columns;
  std::int32_t pos{-1};
};

struct CreateTable {
  ObjectName table;
  std::vector<ColumnDefAst> columns;
  std::vector<std::string> pk;  // a table-level PRIMARY KEY (…)
  std::int32_t pos{-1};
  std::vector<UniqueAst> unique;  // every UNIQUE constraint, columns' and the table's, in order
  std::vector<ForeignKeyAst> foreign_keys;  // every FOREIGN KEY, columns' and the table's, in order
  std::vector<CheckAst> checks;  // every CHECK, columns' and the table's, in order
  bool if_not_exists{false};     // IF NOT EXISTS: a relation of the name skips the statement
  // IF NOT EXISTS only: why the definition is refused, raised when no
  // relation has the name (the definition is then not read).
  std::optional<SqlError> refusal;
  std::string pk_name{};  // a table-level PRIMARY KEY's, "" if unnamed
};

struct IndexColumnAst {
  std::string name;
  bool desc{false};
  bool lower{false};  // lower(name)
};

struct CreateIndex {
  std::string index;
  ObjectName table;  // the index's own name is in its table's schema
  std::vector<IndexColumnAst> columns;
  bool unique{false};
  std::int32_t pos{-1};
  std::string predicate;  // a partial index's WHERE, as written; empty for none
};

struct DropTable {
  ObjectName table;
  bool if_exists{false};
  std::int32_t pos{-1};
};

struct DropIndex {
  ObjectName index;
  bool if_exists{false};
  std::int32_t pos{-1};
};

// ALTER TABLE … ADD COLUMN, the one ALTER TABLE form in scope.
struct AddColumn {
  ObjectName table;
  ColumnDefAst column;
  std::int32_t pos{-1};
};

struct Assignment {
  std::string column;
  Expr value;
  std::int32_t pos{-1};
};

struct Insert {
  ObjectName table;
  std::vector<std::string> columns;  // empty: every column, in order
  std::vector<std::vector<Expr>> rows;  // VALUES' rows, each of one length; none with a query
  std::int32_t pos{-1};
  std::vector<Expr> returning;  // RETURNING's list, empty for none
  // INSERT … SELECT: the query whose rows are written, in place of VALUES.
  std::shared_ptr<const Select> query;
  // ON CONFLICT: the columns its target names, empty for a conflict on any
  // unique constraint; DO UPDATE's SET list, none for DO NOTHING.
  struct OnConflict {
    std::vector<std::string> columns;
    std::int32_t pos{-1};
    std::shared_ptr<const std::vector<Assignment>> update;
    std::shared_ptr<const std::vector<Compare>> where;  // the target's WHERE, its conjuncts; null for none
  };
  std::optional<OnConflict> on_conflict;
  // Written through a view WITH CHECK OPTION: each WHERE conjunct a view of
  // the chain checks, over the base table's columns, innermost view first
  // (the binder's ViewExpander sets it; docs/catalog_design.md, *WITH CHECK
  // OPTION*).
  struct ViewCheck {
    std::uint32_t view{0};
    Expr where;
  };
  std::vector<ViewCheck> view_checks;
};


struct SetOperation;
struct Select;

// How a FROM item joins the ones before it: LEFT keeps every row of the
// items before it, RIGHT every row of the item, FULL both, each joined to
// NULLs where no row of the other matches. FULL is only the whole FROM of
// two tables (the parser).
enum class JoinKind { Inner, Left, Right, Full };

// A FROM item: a table or view, and how it joins the items before it. A
// comma is an inner join with no ON. USING (…) or NATURAL compare the
// columns the two sides share by =, each named alone as one column;
// `using_alias` names them too: USING (…) AS alias.
struct FromItem {
  ObjectName table;
  // The name the query gives the item. The parser has rewritten every
  // qualifier that names an alias to its table, so the alias stays only for a
  // query that names one table twice, where it tells the two apart.
  std::string alias;
  // The name the statement gives the item, its alias else its table, kept
  // where `alias` is dropped: what an error about the item names.
  std::string written;
  // t AS x (a, b): the names of the table's first columns in this query.
  std::vector<std::string> column_aliases;
  std::int32_t pos{-1};
  JoinKind kind{JoinKind::Inner};
  // The first FROM item of the join's left side: 0, or the first item after
  // a comma. A RIGHT JOIN keeps its item's rows against from[join_from] to
  // the item before it, never against the items before join_from.
  std::uint32_t join_from{0};
  std::vector<std::string> using_columns;
  bool natural{false};
  std::string using_alias;
  // A grouped view read as a relation of its own (docs/frontend_design.md,
  // *Views*): its query, expanded to base tables and without its ORDER BY,
  // whose rows the item's are; `table` is the view's name and
  // `column_aliases` its column names. Null for a table or a view merged into
  // the query.
  std::shared_ptr<const Select> derived;
  // Of a view's body, merged into the query that reads the view: a relation
  // the view reads, not the query. The binder does not record it as one the
  // query resolved (a view's dependencies, docs/catalog_design.md, *Views
  // resolve against what they were created against*).
  bool of_view{false};
  // unnest(array): the array, whose elements the item's rows are, and
  // whether WITH ORDINALITY numbers them. `table` is then the item's name,
  // of no relation, and `alias` empty. Null for any other item.
  std::shared_ptr<const Expr> unnest;
  bool ordinality{false};

  // An unnest's column names, as its alias gives them: the elements' its
  // alias's own where it lists none.
  [[nodiscard]] auto unnest_columns() const -> std::vector<std::string>;
  // What a column of the item is qualified by.
  [[nodiscard]] auto name() const -> const std::string&;
};

auto FromItem::name() const -> const std::string& { return alias.empty() ? table.name : alias; }

auto FromItem::unnest_columns() const -> std::vector<std::string> {
  std::vector<std::string> out{table.name};
  if (ordinality) out.emplace_back("ordinality");
  std::copy_n(column_aliases.begin(), std::min(column_aliases.size(), out.size()), out.begin());
  return out;
}

struct Select {
  std::vector<Expr> targets;
  std::vector<FromItem> from;  // empty: a SELECT without FROM
  std::vector<Compare> where;
  std::vector<OrderItem> order_by;
  std::optional<std::int64_t> limit;  // nullopt: none, LIMIT ALL or LIMIT NULL
  std::int64_t offset{0};             // OFFSET n: the rows skipped before LIMIT counts
  // LIMIT, FETCH or OFFSET was written, even one that limits nothing (LIMIT
  // ALL, LIMIT NULL, OFFSET 0): PostgreSQL will not write through such a view.
  bool limit_written{false};
  std::int32_t pos{-1};
  bool for_update{false};  // FOR UPDATE: a guard on each row returned, never a lock
  std::vector<Expr> group_by;  // GROUP BY's columns, as written
  std::vector<Compare> having;  // HAVING's conjuncts
  bool distinct{false};         // SELECT DISTINCT, not DISTINCT ON
  // A cursor's query (docs/cursor_design.md, *WHERE CURRENT OF*): the binder
  // appends the table's primary key to the result as hidden trailing columns
  // when the query is a simple scan of one table, and adds nothing otherwise.
  bool row_key{false};
  // The binder has given each output name its ORDER BY and GROUP BY read its
  // item (names_resolved): a name still there is a column's, and is not
  // looked up again.
  bool names_placed{false};
  // A set operation: this query is `set->left` combined with `set->right`,
  // and has no select list or FROM of its own; its order_by and limit apply
  // to the combined rows. A parenthesised arm keeps its own.
  std::shared_ptr<const SetOperation> set;
};

// UNION, INTERSECT or EXCEPT of two queries, each of them a set operation
// too. `all` keeps duplicates (UNION ALL), as PostgreSQL's ALL does.
struct SetOperation {
  enum class Kind { Union, Intersect, Except };
  Kind kind{Kind::Union};
  bool all{false};
  Select left, right;
};

// A copy of c and of s, which own their operands. A subquery is shared:
// it is never changed once parsed.
[[nodiscard]] auto clone(const Compare& c) -> Compare {
  check_stack();
  Compare out{c.op, clone(c.lhs), clone(c.rhs), c.pos};
  out.on = c.on;
  out.on_from = c.on_from;
  out.kind = c.kind;
  for (const auto& a : c.args) out.args.push_back(clone(a));
  out.escape = c.escape;
  out.escape_param = c.escape_param;
  out.fold = c.fold;
  out.subquery = c.subquery;
  out.quantified = c.quantified;
  out.all = c.all;
  out.ne = c.ne;
  out.truth = c.truth;
  out.arg_of = c.arg_of;
  return out;
}

[[nodiscard]] auto clone(const Select& s) -> Select {
  Select out{};
  for (const auto& e : s.targets) {
    out.targets.push_back(clone(e));
    out.targets.back().alias = e.alias;
  }
  out.from = s.from;
  for (const auto& c : s.where) out.where.push_back(clone(c));
  out.order_by = clone(s.order_by);
  out.limit = s.limit;
  out.offset = s.offset;
  out.limit_written = s.limit_written;
  out.pos = s.pos;
  out.for_update = s.for_update;
  for (const auto& e : s.group_by) out.group_by.push_back(clone(e));
  for (const auto& c : s.having) out.having.push_back(clone(c));
  out.distinct = s.distinct;
  out.row_key = s.row_key;
  out.names_placed = s.names_placed;
  out.set = s.set;  // never changed once parsed: shared
  return out;
}

// Whether two queries are written alike, as same_expr compares expressions:
// `t.k` is not `k` here. For subqueries, so what only a statement has
// (LIMIT's spelling, a cursor's row key) is not compared.
[[nodiscard]] auto same_compare(const Compare& a, const Compare& b) -> bool {
  check_stack();
  return a.kind == b.kind && a.op == b.op && a.on == b.on && a.on_from == b.on_from && a.escape == b.escape &&
         a.escape_param == b.escape_param && a.fold == b.fold && a.quantified == b.quantified && a.all == b.all && a.ne == b.ne &&
         a.truth == b.truth && same_expr(a.lhs, b.lhs) && same_expr(a.rhs, b.rhs) && std::ranges::equal(a.args, b.args, same_compare) &&
         (a.subquery == b.subquery || (a.subquery && b.subquery && same_select(*a.subquery, *b.subquery)));
}

auto same_select(const Select& a, const Select& b) -> bool {
  check_stack();
  auto exprs = [](const Expr& x, const Expr& y) { return x.alias == y.alias && same_expr(x, y); };
  auto items = [](const FromItem& x, const FromItem& y) {
    return x.table == y.table && x.alias == y.alias && x.column_aliases == y.column_aliases && x.kind == y.kind && x.join_from == y.join_from &&
           x.using_columns == y.using_columns && x.natural == y.natural && x.using_alias == y.using_alias && x.derived == y.derived &&
           x.ordinality == y.ordinality && (x.unnest == y.unnest || (x.unnest && y.unnest && same_expr(*x.unnest, *y.unnest)));
  };
  auto keys = [](const OrderItem& x, const OrderItem& y) {
    return x.position == y.position && x.desc == y.desc && x.nulls_first == y.nulls_first && x.unplaced == y.unplaced && same_expr(x.expr, y.expr);
  };
  if ((a.set == nullptr) != (b.set == nullptr)) return false;
  if (a.set && !(a.set->kind == b.set->kind && a.set->all == b.set->all && same_select(a.set->left, b.set->left) &&
                 same_select(a.set->right, b.set->right))) {
    return false;
  }
  return a.distinct == b.distinct && a.limit == b.limit && a.offset == b.offset && a.for_update == b.for_update &&
         std::ranges::equal(a.targets, b.targets, exprs) && std::ranges::equal(a.from, b.from, items) &&
         std::ranges::equal(a.where, b.where, same_compare) && std::ranges::equal(a.group_by, b.group_by, exprs) &&
         std::ranges::equal(a.having, b.having, same_compare) && std::ranges::equal(a.order_by, b.order_by, keys);
}

// The name of PostgreSQL's function `fn`, as a message and a result column
// have it.
[[nodiscard]] constexpr auto function_name(Expr::Fn fn) -> std::string_view {
  switch (fn) {
    case Expr::Fn::Count: return "count";
    case Expr::Fn::Sum: return "sum";
    case Expr::Fn::Min: return "min";
    case Expr::Fn::Max: return "max";
    case Expr::Fn::Avg: return "avg";
    case Expr::Fn::ArrayAgg: return "array_agg";
  }
  std::unreachable();
}

// The output name PostgreSQL 17 gives an expression (its FigureColname) and
// how strongly: 2 for a column, a function, COALESCE, NULLIF, a clock or a
// scalar subquery, named by its own column; 1 for the type of a cast and
// "case"; 0 for ?column?, an operator's, a constant's or a parameter's. A
// cast takes its operand's name, and a CASE its ELSE's, when that is a 2.
// The name is "" where only the catalog has it: (SELECT * …)'s. Without
// `subqueries` a scalar subquery gives none (View::earlier_items).
[[nodiscard]] auto figure_colname(const Expr& e, bool subqueries = true) -> std::pair<std::string, int>;

// A select item's output name: its AS name, else figure_colname's.
[[nodiscard]] auto output_name(const Expr& e) -> std::string {
  return e.alias.empty() ? figure_colname(e).first : e.alias;
}

auto figure_colname(const Expr& e, bool subqueries) -> std::pair<std::string, int> {
  check_stack();
  using K = Expr::Kind;
  switch (e.kind) {
    case K::Column: return {e.column, 2};
    case K::Func:
      if (e.func == "subscript") return figure_colname(e.args[0], subqueries);
      // An operator's name is of symbols; x op ANY (array) is one too.
      if (e.func == "any" || e.func == "all" || e.func.find_first_of("abcdefghijklmnopqrstuvwxyz") != 0) break;
      return {e.func, 2};
    case K::Coalesce: return {"coalesce", 2};
    case K::NullIf: return {"nullif", 2};
    case K::Clock: return {e.column.empty() ? e.func : e.column, 2};
    case K::Aggregate: return {std::string{function_name(e.fn)}, 2};
    case K::Case:
      if (e.rhs) {
        if (auto r = figure_colname(*e.rhs, subqueries); r.second > 1) return r;
      }
      return {"case", 1};
    case K::Cast: {
      if (auto r = figure_colname(*e.rhs, subqueries); r.second > 1) return r;
      auto type = std::string_view{e.cast_type};
      if (type.ends_with("[]")) type.remove_suffix(2);  // an array's is its element's
      return {std::string{type}, 1};
    }
    case K::Subquery: {
      if (!subqueries) break;
      if (e.exists) return {"exists", 2};
      const auto* q = e.subquery.get();
      while (q->set) q = &q->set->left;
      return {q->targets.empty() || q->targets[0].kind == K::Star ? "" : output_name(q->targets[0]), 2};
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
    case K::Default: break;
  }
  return {"?column?", 0};
}

// Calls `f` with each Expr and Compare `s` itself is written with, for a
// walk that must miss no clause: its select list, GROUP BY, WHERE (every ON
// in it), HAVING and ORDER BY. What FROM holds (a derived relation, the
// array of an unnest), a set operation's arms and the subqueries are the
// caller's to enter.
template <typename S, typename F>
void each_operand(S& s, F&& f) {
  for (auto& e : s.targets) f(e);
  for (auto& e : s.group_by) f(e);
  for (auto& c : s.where) f(c);
  for (auto& c : s.having) f(c);
  for (auto& o : s.order_by) f(o.expr);
}

struct Update {
  ObjectName table;
  std::vector<Assignment> set;
  std::vector<Compare> where;
  std::int32_t pos{-1};
  std::string current_of;  // WHERE CURRENT OF name: the cursor, and `where` is empty
  std::vector<Expr> returning;  // RETURNING's list, empty for none
};

struct Delete {
  ObjectName table;
  std::vector<Compare> where;
  std::int32_t pos{-1};
  std::string current_of;  // WHERE CURRENT OF name: the cursor, and `where` is empty
  std::vector<Expr> returning;  // RETURNING's list, empty for none
};

// CREATE VIEW name [(columns)] AS query. `query` is the SELECT as written;
// the catalog stores the statement's text and parses it again at each use.
// WITH [LOCAL | CASCADED] CHECK OPTION; WITH CHECK OPTION alone is CASCADED.
enum class CheckOption : std::uint8_t { None, Local, Cascaded };

struct CreateView {
  ObjectName view;
  std::vector<std::string> columns;  // the view's column names, empty: the query's own
  Select query;
  std::int32_t pos{-1};
  std::string definition;  // the statement's text, set by parse()
  CheckOption check_option{CheckOption::None};
};

// CREATE TABLE name [(columns)] AS query [WITH [NO] DATA], or SELECT … INTO
// name: a table of the query's columns, holding its rows (none for WITH NO
// DATA), created as one DDL. `form` is what was written, which names the
// statement in its errors and tag. `query` is the SELECT without its INTO.
struct CreateTableAs {
  enum class Form { CreateTableAs, SelectInto };
  Form form{Form::CreateTableAs};
  ObjectName table;
  std::vector<std::string> columns;  // the table's column names, empty: the query's own
  Select query;
  bool with_data{true};
  bool if_not_exists{false};  // IF NOT EXISTS: a relation of the name skips the statement
  std::int32_t pos{-1};
};

struct DropView {
  ObjectName view;
  bool if_exists{false};
  std::int32_t pos{-1};
};

// CREATE [OR REPLACE] PROCEDURE name (args) LANGUAGE plpgsql AS $$ body $$
// (docs/procedures_design.md). Each argument's type is read as a column's
// is; the body's PL/pgSQL syntax was checked by parse(). The catalog stores
// the statement's text.
struct ProcedureArgAst {
  enum class Mode { In, InOut, Out };
  Mode mode{Mode::In};
  ColumnDefAst def;  // name, type and modifiers; no constraint
};

struct CreateProcedure {
  ObjectName procedure;
  bool replace{false};
  std::vector<ProcedureArgAst> args;
  std::int32_t pos{-1};
  std::string definition;  // the statement's text, set by parse()
};

// DROP PROCEDURE [IF EXISTS] name [(argtype, …)]. `arg_types` is nullopt
// when no list was written, and holds each type's name and modifiers
// otherwise (a ColumnDefAst with no name).
struct DropProcedure {
  ObjectName procedure;
  std::optional<std::vector<ColumnDefAst>> arg_types;
  bool if_exists{false};
  std::int32_t pos{-1};
};

// CREATE ROLE name, with no option: the layer has no logins (#653).
struct CreateRole {
  std::string role;
  std::int32_t pos{-1};
};

// DROP ROLE [IF EXISTS] name [, …].
struct DropRole {
  std::vector<std::string> roles;
  bool if_exists{false};
  std::int32_t pos{-1};
};

// One privilege of a GRANT or REVOKE, as written: PostgreSQL's lower-case
// name ("select", …, or "all"), and the columns of a column privilege.
struct PrivilegeAst {
  std::string name;
  std::vector<std::string> columns;
};

// GRANT or REVOKE of privileges on tables and views (docs/frontend_design.md,
// *Roles and privileges*). Names are checked when the catalog applies it, in
// PostgreSQL's order.
// CREATE DOMAIN name [AS] type, with no constraint, DEFAULT or COLLATE yet.
// Stored, and granted on; not yet a column's type.
struct CreateDomain {
  ObjectName domain;
  ColumnDefAst base;  // its type, as a column's
  std::int32_t pos{-1};
};

// CREATE TYPE name: a shell type, which nothing can use, as in PostgreSQL;
// or CREATE TYPE name AS ENUM (labels), an enum.
struct CreateType {
  ObjectName type;
  std::optional<std::vector<std::string>> labels;  // an enum's, in declared order
  std::int32_t pos{-1};
};

// CREATE SEQUENCE [IF NOT EXISTS] name, with no option yet. Stored, and
// granted on; nextval and the rest are not built.
struct CreateSequence {
  ObjectName sequence;
  bool if_not_exists{false};
  std::int32_t pos{-1};
};

// DROP DOMAIN, DROP TYPE (a domain or a shell type) or DROP SEQUENCE
// [IF EXISTS] name.
struct DropTypeOrSequence {
  enum class Kind { Domain, Type, Sequence };
  Kind kind{Kind::Domain};
  ObjectName name;
  bool if_exists{false};
  std::int32_t pos{-1};
};

struct Grant {
  enum class Target { Table, Sequence, Domain, Type };
  Target target{Target::Table};          // what ON names
  bool grant{true};                      // false: REVOKE
  bool grant_option{false};              // GRANT … WITH GRANT OPTION, REVOKE GRANT OPTION FOR …
  std::vector<PrivilegeAst> privileges;  // empty: ALL PRIVILEGES
  std::vector<ObjectName> objects;
  std::vector<std::string> grantees;     // "" is PUBLIC
  std::optional<std::string> grantor;    // GRANTED BY a role named; nullopt for none or the current user
  std::int32_t pos{-1};
};

// One element of CREATE SCHEMA (docs/catalog_design.md, *Schema
// semantics*). A name it creates is qualified by the new schema, as the
// parser writes it; an index's table too. A view's `definition` is the
// element's own text, cut from the statement.
struct SchemaElement {
  std::variant<CreateSequence, CreateTable, CreateView, CreateIndex, Grant> statement;
  // 42P15: a name qualified by another schema. Raised, in written order,
  // once the schema is created and before any element runs.
  std::optional<SqlError> misplaced;
  // Raised when the element runs, in its turn: a temporary relation (42P16).
  std::optional<SqlError> refusal;
};

// CREATE SCHEMA [IF NOT EXISTS] name [AUTHORIZATION role] [element …], or
// CREATE SCHEMA AUTHORIZATION role [element …], which names the schema after
// the role (docs/catalog_design.md, *Schema semantics*).
struct CreateSchema {
  std::string name;
  // AUTHORIZATION's role: nullopt for none, "" for CURRENT_USER, CURRENT_ROLE
  // or SESSION_USER, the bootstrap role every session is.
  std::optional<std::string> authorization;
  bool if_not_exists{false};
  std::int32_t pos{-1};
  std::vector<SchemaElement> elements;  // in written order; none with IF NOT EXISTS
};

// The order CREATE SCHEMA runs its elements in, PostgreSQL 17's
// (transformCreateSchemaStmtElements): sequences, tables, views, indexes,
// then grants, each kind in written order.
[[nodiscard]] inline auto run_order(const CreateSchema& s) -> std::vector<const SchemaElement*> {
  std::vector<const SchemaElement*> out;
  for (std::size_t kind = 0; kind < std::variant_size_v<decltype(SchemaElement::statement)>; ++kind) {
    for (const auto& e : s.elements) {
      if (e.statement.index() == kind) out.push_back(&e);
    }
  }
  return out;
}

// DROP SCHEMA [IF EXISTS] name [, …] [RESTRICT | CASCADE].
struct DropSchema {
  std::vector<std::string> names;
  bool if_exists{false};
  bool cascade{false};
  std::int32_t pos{-1};
};

using Statement = std::variant<CreateTable, CreateIndex, DropTable, DropIndex, AddColumn, CreateView, DropView,
                               CreateProcedure, DropProcedure, CreateRole, DropRole, Grant, CreateDomain, CreateType,
                               CreateSequence, DropTypeOrSequence, CreateTableAs, CreateSchema, DropSchema, Insert,
                               Select, Update, Delete>;

// Cursor statements (docs/cursor_design.md). They are not a Statement: they
// name a session's cursor and carry no plan, so the session runs them, as it
// does BEGIN. A DECLARE's query is parsed again as the SELECT it is.
struct DeclareCursor {
  enum class Scroll { Default, Scroll, NoScroll };
  std::string name;
  Scroll scroll{Scroll::Default};
  bool binary{false};
  bool hold{false};
  bool for_update{false};  // the query has a FOR UPDATE
  // The query's text: the DECLARE's own with everything before the query
  // blanked, so an error position into it is a position into the statement.
  std::string query;
};

// FETCH and MOVE. `count` is PostgreSQL's howMany: kAll for ALL, negative for
// "FETCH -2", the target row for Absolute and the offset for Relative.
struct FetchCursor {
  enum class Direction { Forward, Backward, Absolute, Relative };
  static constexpr std::int64_t kAll = std::numeric_limits<std::int64_t>::max();
  std::string name;
  Direction direction{Direction::Forward};
  std::int64_t count{1};
  bool move{false};
};

// CLOSE name, or CLOSE ALL when `all`.
struct CloseCursor {
  std::string name;
  bool all{false};
};

using CursorStatement = std::variant<DeclareCursor, FetchCursor, CloseCursor>;

// SAVEPOINT name, ROLLBACK [WORK | TRANSACTION] TO [SAVEPOINT] name or
// RELEASE [SAVEPOINT] name (docs/transaction_design.md, *Savepoints*). Not a
// Statement: the session runs it on the block's transaction, as it runs
// BEGIN. The name as PostgreSQL reads it: folded to lower case unless quoted.
struct SavepointStatement {
  enum class Kind : std::uint8_t { Savepoint, RollbackTo, Release } kind{Kind::Savepoint};
  std::string name;
};

// SET, RESET or SHOW of a run-time parameter (docs/server_design.md,
// *Run-time parameters*). Not a Statement: the session keeps its parameters.
// Set: SET [SESSION | LOCAL] name {TO | =} values; Default: SET name TO
// DEFAULT; Reset: RESET name; ResetAll: RESET ALL; Show: SHOW name, "all"
// for SHOW ALL; Other: a form of SET the session does not read (SET name
// FROM CURRENT, SET TIME ZONE INTERVAL …, SET TRANSACTION).
struct VariableStatement {
  enum class Kind : std::uint8_t { Set, Default, Reset, ResetAll, Show, Other } kind{Kind::Other};
  bool local{false};
  std::string name;                 // as PostgreSQL reads it: folded unless quoted
  std::vector<std::string> values;  // Set: each value as text, an identifier folded
};

// CALL name(arg, …) (docs/procedures_design.md, *Wire protocol for CALL*).
// Not a Statement: the session runs it through the embedded API's call, as
// it runs BEGIN. Each argument is an expression of constants, bound against
// the procedure's argument types when it runs.
struct Call {
  ObjectName procedure;
  std::vector<Expr> args;
  std::int32_t pos{-1};
};

}  // namespace bytecask::sql::ast

namespace bytecask::sql::ast {

SqlError::~SqlError() = default;

auto too_complex() -> SqlError {
  return SqlError{"stack depth limit exceeded", -1, kStatementTooComplex}.with_notes(
      "", "Simplify or split the statement: it is nested too deeply, or is too long, for the thread's stack.");
}

void check_stack() {
  if (stack_left() == 0) throw too_complex();
}

namespace {

// TLS: scratch — the count of the parse or the bind running on this thread,
// which takes it back when it ends.
thread_local Repeats* repeats = nullptr;

auto nodes_in(const Expr& e) -> std::size_t {
  check_stack();
  std::size_t nodes = 1;
  if (e.lhs) nodes += nodes_in(*e.lhs);
  if (e.rhs) nodes += nodes_in(*e.rhs);
  for (const auto& a : e.args) nodes += nodes_in(a);
  return nodes;
}

}  // namespace

Repeats::Repeats(std::size_t most) noexcept : outer_{std::exchange(repeats, this)}, most_{most} {}

Repeats::~Repeats() { repeats = outer_; }

void count_repeated(std::size_t nodes, std::int32_t pos) {
  if (repeats == nullptr) return;
  repeats->nodes_ += nodes;
  if (repeats->nodes_ <= repeats->most_) return;
  throw SqlError{"the statement repeats more than " + std::to_string(repeats->most_) + " expressions", pos, kStatementTooComplex}
      .with_notes("", "Simplify or split the statement: IN repeats its left side for each value, and a view its expression for "
                      "each reference to the column.");
}

void count_repeated(const Expr& e) { count_repeated(nodes_in(e) - 1, e.pos); }

FeatureNotSupported::~FeatureNotSupported() = default;
QualifiedTypeName::~QualifiedTypeName() = default;

}  // namespace bytecask::sql::ast
