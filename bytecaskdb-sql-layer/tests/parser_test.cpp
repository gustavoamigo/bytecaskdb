// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <optional>
#include <utility>
#include <vector>

import bytecask.sql.parser;

using bytecask::sql::kPublicSchema;
using bytecask::sql::QualifiedName;

using namespace bytecask::sql::ast;

namespace {
auto rejected_at(std::string_view sql) -> std::int32_t {
  try {
    (void)parse(sql);
  } catch (const SqlError& e) {
    return e.pos();
  }
  FAIL("accepted: " << sql);
  return -2;
}
}  // namespace

TEST_CASE("parser: the seven statements of the prototype", "[sql][parser]") {
  {
    auto s = std::get<CreateTable>(parse("CREATE TABLE t (id BIGINT PRIMARY KEY, name BYTEA, qty BIGINT)"));
    CHECK(s.table == ObjectName{"", "t"});
    REQUIRE(s.columns.size() == 3);
    CHECK(s.columns[0].name == "id");
    CHECK(s.columns[0].type == "int8");  // libpg_query canonicalises BIGINT
    CHECK(s.columns[0].primary_key);
    CHECK(s.columns[1].type == "bytea");
    CHECK_FALSE(s.columns[1].not_null);
  }
  {
    auto s = std::get<CreateIndex>(parse("CREATE INDEX t_by_name ON t (name)"));
    CHECK(s.index == "t_by_name");
    CHECK(s.table == ObjectName{"", "t"});
    REQUIRE(s.columns.size() == 1);
    CHECK(s.columns[0].name == "name");
  }
  {
    auto s = std::get<CreateIndex>(
        parse("CREATE INDEX t_lower ON t (lower(name) text_pattern_ops DESC, pg_catalog.lower(v), w varchar_pattern_ops)"));
    REQUIRE(s.columns.size() == 3);
    CHECK((s.columns[0].name == "name" && s.columns[0].lower && s.columns[0].desc));
    CHECK((s.columns[1].name == "v" && s.columns[1].lower));
    CHECK((s.columns[2].name == "w" && !s.columns[2].lower));
    CHECK_THROWS_AS(parse("CREATE INDEX u ON t (upper(name))"), SqlError);
    CHECK_THROWS_AS(parse("CREATE INDEX u ON t (lower(t.name))"), SqlError);
    CHECK_THROWS_AS(parse("CREATE INDEX u ON t (name int4_ops)"), SqlError);
    CHECK_THROWS_AS(parse("CREATE INDEX u ON t (name COLLATE \"C\")"), SqlError);
  }
  {
    auto s = std::get<Insert>(parse("INSERT INTO t VALUES ($1, $2, $3)"));
    CHECK(s.table == ObjectName{"", "t"});
    CHECK(s.columns.empty());
    REQUIRE(s.rows.size() == 1);
    REQUIRE(s.rows[0].size() == 3);
    CHECK(s.rows[0][2].kind == Expr::Kind::Param);
    CHECK(s.rows[0][2].param == 2);
  }
  {
    // Several VALUES rows, each of one length (42601 otherwise, as PostgreSQL).
    auto s = std::get<Insert>(parse("INSERT INTO t VALUES ($1, $2), ($3, $4), ($5, $6)"));
    REQUIRE(s.rows.size() == 3);
    CHECK(s.rows[2][1].param == 5);
    CHECK(rejected_at("INSERT INTO t VALUES ($1, $2), ($3)") == 32);
  }
  {
    auto s = std::get<Select>(parse("SELECT id, qty FROM t WHERE id = $1"));
    REQUIRE(s.targets.size() == 2);
    CHECK(s.targets[1].column == "qty");
    REQUIRE(s.where.size() == 1);
    CHECK(s.where[0].op == Compare::Op::Eq);
    CHECK(s.where[0].lhs.column == "id");
    CHECK(s.where[0].rhs.param == 0);
  }
  {
    auto s = std::get<Select>(parse("SELECT id FROM t WHERE name >= $1 AND name < $2"));
    REQUIRE(s.where.size() == 2);
    CHECK(s.where[0].op == Compare::Op::Ge);
    CHECK(s.where[1].op == Compare::Op::Lt);
    CHECK(s.where[1].rhs.param == 1);
  }
  {
    auto s = std::get<Update>(parse("UPDATE t SET qty = qty - $2 WHERE id = $1"));
    REQUIRE(s.set.size() == 1);
    CHECK(s.set[0].column == "qty");
    CHECK(s.set[0].value.kind == Expr::Kind::Sub);
    CHECK(s.set[0].value.lhs->column == "qty");
    CHECK(s.set[0].value.rhs->param == 1);
    CHECK(s.where[0].rhs.param == 0);
  }
  {
    auto s = std::get<Delete>(parse("DELETE FROM t WHERE id = $1"));
    CHECK(s.table == ObjectName{"", "t"});
    REQUIRE(s.where.size() == 1);
  }
}

TEST_CASE("parser: REFERENCES and FOREIGN KEY, ON DELETE CASCADE, NO ACTION or RESTRICT, in the order written", "[sql][parser]") {
  auto t = std::get<CreateTable>(parse("CREATE TABLE c (a INT REFERENCES p (x), b INT CONSTRAINT bp REFERENCES p, "
                                       "CONSTRAINT ab FOREIGN KEY (a, b) REFERENCES q (y, x) ON DELETE NO ACTION "
                                       "ON UPDATE RESTRICT)"));
  REQUIRE(t.foreign_keys.size() == 3);
  const auto& f = t.foreign_keys;
  CHECK((f[0].name.empty() && f[0].columns == std::vector<std::string>{"a"} && f[0].table == ObjectName{"", "p"} &&
         f[0].ref_columns == std::vector<std::string>{"x"}));
  CHECK((f[1].name == "bp" && f[1].columns == std::vector<std::string>{"b"} && f[1].ref_columns.empty()));
  CHECK((f[2].name == "ab" && f[2].columns == std::vector<std::string>{"a", "b"} && f[2].table == ObjectName{"", "q"} &&
         f[2].ref_columns == std::vector<std::string>{"y", "x"}));
  CHECK(t.columns[0].references.empty());  // moved to the table's list
  CHECK((f[2].on_delete == 0 && f[2].on_update == 1));
  auto c = std::get<CreateTable>(parse("CREATE TABLE c (a INT REFERENCES p ON DELETE CASCADE ON UPDATE NO ACTION)"));
  CHECK((c.foreign_keys.at(0).on_delete == 2 && c.foreign_keys[0].on_update == 0));
  for (auto sql : {"CREATE TABLE c (a INT REFERENCES p ON UPDATE CASCADE)", "CREATE TABLE c (a INT REFERENCES p ON UPDATE SET NULL)",
                   "CREATE TABLE c (a INT REFERENCES p ON DELETE SET DEFAULT)", "CREATE TABLE c (a INT REFERENCES p MATCH FULL)",
                   "CREATE TABLE c (a INT REFERENCES p DEFERRABLE)",
                   "CREATE TABLE c (a INT, FOREIGN KEY (a) REFERENCES p INITIALLY DEFERRED)"}) {
    INFO(sql);
    CHECK_THROWS_AS(parse(sql), SqlError);
  }
}

TEST_CASE("parser: subqueries as values, EXISTS, IN and ANY, SOME or ALL", "[sql][parser]") {
  auto sel = std::get<Select>(parse("SELECT (SELECT a FROM u) FROM t WHERE id = (SELECT MAX(b) FROM u) AND "
                                    "EXISTS (SELECT 1 FROM u) AND id IN (SELECT a FROM u) AND id NOT IN (SELECT a FROM u) "
                                    "AND id < ALL (SELECT a FROM u) AND id <> SOME (SELECT a FROM u)"));
  REQUIRE(sel.targets[0].kind == Expr::Kind::Subquery);
  CHECK(sel.targets[0].subquery->from[0].table == ObjectName{"", "u"});
  REQUIRE(sel.where.size() == 6);
  CHECK(sel.where[0].rhs.kind == Expr::Kind::Subquery);
  CHECK(sel.where[1].kind == Compare::Kind::Exists);
  const auto& in = sel.where[2];
  CHECK((in.kind == Compare::Kind::Quantified && in.quantified == ValueCompare::Eq && !in.all));
  CHECK((sel.where[3].kind == Compare::Kind::Not && sel.where[3].args[0].kind == Compare::Kind::Quantified));
  CHECK((sel.where[4].quantified == ValueCompare::Lt && sel.where[4].all));
  CHECK((sel.where[5].quantified == ValueCompare::Ne && !sel.where[5].all));
  // A scalar subquery standing alone is a value (Value), the binder's to type.
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE (SELECT 1)")).where[0].kind == Compare::Kind::Value);
  for (auto sql : {"SELECT id FROM t WHERE (id, qty) IN (SELECT a, b FROM u)",
                   "SELECT id FROM t WHERE id = ARRAY(SELECT a FROM u)", "SELECT id FROM t WHERE id IN (VALUES (1))"}) {
    INFO(sql);
    CHECK_THROWS_AS(parse(sql), SqlError);
  }
}

TEST_CASE("parser: UNIQUE on a column or the table, in the order written", "[sql][parser]") {
  auto t = std::get<CreateTable>(parse("CREATE TABLE u (a INT UNIQUE, b INT CONSTRAINT bu UNIQUE, "
                                       "CONSTRAINT ab UNIQUE (a, b), UNIQUE (b))"));
  REQUIRE(t.unique.size() == 4);
  CHECK((t.unique[0].name.empty() && t.unique[0].columns == std::vector<std::string>{"a"}));
  CHECK((t.unique[1].name == "bu" && t.unique[1].columns == std::vector<std::string>{"b"}));
  CHECK((t.unique[2].name == "ab" && t.unique[2].columns == std::vector<std::string>{"a", "b"}));
  CHECK((t.unique[3].name.empty() && t.unique[3].columns == std::vector<std::string>{"b"}));
  CHECK(t.columns[0].unique == std::vector<std::string>{""});
  for (auto sql : {"CREATE TABLE u (a INT UNIQUE NULLS NOT DISTINCT)", "CREATE TABLE u (a INT, b INT, UNIQUE (a) INCLUDE (b))",
                   "CREATE TABLE u (a INT UNIQUE DEFERRABLE)"}) {
    INFO(sql);
    CHECK_THROWS_AS(parse(sql), SqlError);
  }
}

TEST_CASE("parser: CHECK on a column or the table keeps the text between its parentheses", "[sql][parser]") {
  auto t = std::get<CreateTable>(parse("CREATE TABLE \"c(\" (a INT CHECK (a > 0), b INT CONSTRAINT bc CHECK ((b <> 'x)(') AND b < 9), "
                                       "CONSTRAINT ab CHECK (a < b), CHECK (a IS NOT NULL))"));
  REQUIRE(t.checks.size() == 4);
  CHECK((t.checks[0].name.empty() && t.checks[0].column == "a" && t.checks[0].text == "a > 0"));
  CHECK((t.checks[1].name == "bc" && t.checks[1].column == "b" && t.checks[1].text == "(b <> 'x)(') AND b < 9"));
  CHECK((t.checks[2].name == "ab" && t.checks[2].column.empty() && t.checks[2].text == "a < b"));
  CHECK((t.checks[3].name.empty() && t.checks[3].column.empty() && t.checks[3].text == "a IS NOT NULL"));
  for (auto sql : {"CREATE TABLE u (a INT CHECK (a > 0) NO INHERIT)", "CREATE TABLE u (a INT, CHECK (a > 0) NOT VALID)"}) {
    INFO(sql);
    CHECK_THROWS_AS(parse(sql), SqlError);
  }
}

TEST_CASE("parser: forms outside the scope are rejected with a position", "[sql][parser]") {
  //                    0         1         2         3
  //                    0123456789012345678901234567890123456789
  CHECK(rejected_at("SELECT id FROM t FULL JOIN u ON t.id = u.id JOIN v ON v.id = u.id") == 27);
  CHECK(rejected_at("SELECT id FROM a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, "
                    "c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, d0, d1, d2 WHERE id = $1") == 143);  // the 33rd table
  CHECK(rejected_at("SELECT id FROM t WHERE id = B'1'") == 28);  // a bit-string literal
  CHECK(rejected_at("VALUES (1)") == 0);
  CHECK(rejected_at("SELECT id FROM t WHERE id SIMILAR TO $1") >= 0);
  CHECK(rejected_at("SELEC id FROM t") == 0);                   // PostgreSQL's own syntax error
  CHECK(rejected_at("SELECT id FROM t; SELECT id FROM t") == -1);
  CHECK(rejected_at("DROP SEQUENCE s CASCADE") == 0);
  CHECK(std::get<DropTypeOrSequence>(parse("DROP SEQUENCE IF EXISTS s")).if_exists);
  CHECK(rejected_at("DROP TABLE t CASCADE") == 0);
  CHECK(rejected_at("ALTER TABLE t DROP COLUMN x") == 0);
  CHECK_THROWS_AS(parse("CREATE INDEX u ON t (name NULLS LAST)"), SqlError);
  CHECK_THROWS_AS(parse("CREATE INDEX CONCURRENTLY u ON t (name)"), SqlError);
  CHECK_THROWS_AS(parse("CREATE UNIQUE INDEX u ON t (name) NULLS NOT DISTINCT"), SqlError);
  CHECK_THROWS_AS(parse("CREATE TABLE u (k BIGINT DEFAULT length('x'))"), SqlError);
  CHECK(std::get<CreateTable>(parse("CREATE TABLE u (k TIMESTAMP DEFAULT now())")).columns[0].default_clock == "current_timestamp");
  //                    0         1         2         3         4
  //                    01234567890123456789012345678901234567890123456789
  CHECK(rejected_at("SELECT id FROM t WHERE id = $1 LIMIT -1") == 37);
  CHECK(rejected_at("SELECT id FROM t WHERE id = $1 LIMIT 1.5") == 37);
  CHECK(rejected_at("SELECT stddev(qty) FROM t WHERE id = $1") == 7);
  CHECK(rejected_at("SELECT sum(*) FROM t WHERE id = $1") == 7);
  CHECK(rejected_at("SELECT sum(qty, id) FROM t WHERE id = $1") == 7);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 LIMIT $2"), SqlError);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 OFFSET $2"), SqlError);
  CHECK(rejected_at("SELECT id FROM t WHERE id = $1 OFFSET -1") == 38);
  CHECK_THROWS_AS(parse("SELECT id FROM t UNION SELECT id FROM t OFFSET 1"), SqlError);
  // ORDER BY an expression is parsed whole; the binder binds it.
  auto key = std::get<Select>(parse("SELECT id FROM t WHERE id = $1 ORDER BY qty + $2"));
  REQUIRE(key.order_by.size() == 1);
  CHECK(key.order_by[0].expr.kind == Expr::Kind::Add);
  CHECK(key.order_by[0].expr.rhs->kind == Expr::Kind::Param);
  CHECK(rejected_at("SELECT id FROM t ORDER BY t.*") == 26);  // a whole row: not yet
}

TEST_CASE("parser: ORDER BY takes NULLS FIRST and NULLS LAST; an index does not", "[sql][parser]") {
  auto s = std::get<Select>(parse("SELECT id FROM t WHERE id = $1 ORDER BY id NULLS FIRST, qty DESC NULLS LAST, name"));
  REQUIRE(s.order_by.size() == 3);
  CHECK(s.order_by[0].nulls_first == std::optional<bool>{true});
  CHECK(s.order_by[1].desc);
  CHECK(s.order_by[1].nulls_first == std::optional<bool>{false});
  CHECK_FALSE(s.order_by[2].nulls_first.has_value());
  CHECK_THROWS_AS(parse("CREATE INDEX u ON t (name NULLS FIRST)"), SqlError);
}

TEST_CASE("parser: ORDER BY a position names the select-list item; a set operation's stays a position", "[sql][parser]") {
  auto s = std::get<Select>(parse("SELECT qty, id AS k FROM t ORDER BY 2 DESC, 1"));
  REQUIRE(s.order_by.size() == 2);
  CHECK(s.order_by[0].expr.column == "id");
  CHECK(s.order_by[0].position == 0);
  CHECK(s.order_by[0].desc);
  CHECK(s.order_by[1].expr.column == "qty");
  auto u = std::get<Select>(parse("SELECT a FROM t UNION SELECT b FROM u ORDER BY 1 DESC"));
  REQUIRE(u.order_by.size() == 1);
  CHECK(u.order_by[0].position == 1);
  CHECK(u.order_by[0].expr.column.empty());
  auto sqlstate_of = [](const char* sql) {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()};
    }
    return std::string{"parsed"};
  };
  CHECK(sqlstate_of("SELECT qty FROM t ORDER BY 2") == "42P10");
  CHECK(sqlstate_of("SELECT qty FROM t ORDER BY 0") == "42P10");
  CHECK(sqlstate_of("SELECT qty FROM t ORDER BY -1") == "42P10");
  CHECK(sqlstate_of("SELECT qty FROM t ORDER BY 'a'") == "42601");
  CHECK(sqlstate_of("SELECT qty FROM t ORDER BY 1.5") == "42601");
  // An expression's position orders by the expression.
  auto e = std::get<Select>(parse("SELECT qty + 1 FROM t ORDER BY 1"));
  CHECK(e.order_by[0].expr.kind == Expr::Kind::Add);
  CHECK(e.order_by[0].position == 0);
  CHECK(sqlstate_of("SELECT * FROM t ORDER BY 1") == "42601");        // a position after *: not yet
}

TEST_CASE("parser: ORDER BY an output name orders by its item, never the input column it hides", "[sql][parser]") {
  // The output name qty is the input column id, as PostgreSQL resolves it.
  auto s = std::get<Select>(parse("SELECT qty + 1 AS id, id AS qty FROM t ORDER BY qty DESC"));
  REQUIRE(s.order_by.size() == 1);
  CHECK(s.order_by[0].expr.column == "id");
  // An output name of an expression orders by the expression, never the input column of its name.
  for (const auto* sql : {"SELECT qty + 1 AS qty FROM t ORDER BY qty", "SELECT -qty AS qty FROM t ORDER BY qty DESC",
                          "SELECT count(*) AS id FROM t ORDER BY id"}) {
    auto x = std::get<Select>(parse(sql));
    CHECK(x.order_by[0].expr.kind != Expr::Kind::Column);
  }
  // A qualified name is the input column, as in PostgreSQL.
  auto q = std::get<Select>(parse("SELECT qty + 1 AS qty FROM t ORDER BY t.qty"));
  CHECK(q.order_by[0].expr.kind == Expr::Kind::Column);
  CHECK(q.order_by[0].expr.column == "qty");
  // A position names its item, whatever another item's output name is.
  for (const auto* sql : {"SELECT qty, -id AS qty FROM t ORDER BY 1", "SELECT qty AS id, id AS qty FROM t ORDER BY 1"}) {
    auto p = std::get<Select>(parse(sql));
    CHECK(p.order_by[0].expr.column == "qty");
  }
  CHECK(std::get<Select>(parse("SELECT qty AS id, id AS qty FROM t ORDER BY 2")).order_by[0].expr.column == "id");
  // Where two items have the name, or a * or a (SELECT * …) may, only the
  // catalog tells whose it is: left to the binder. No other name is.
  auto left = [](const char* sql) {
    auto o = std::move(std::get<Select>(parse(sql)).order_by.at(0));
    CHECK((!o.unplaced || o.expr.kind == Expr::Kind::Column));
    return o.unplaced;
  };
  CHECK(left("SELECT id AS qty, qty FROM t ORDER BY qty"));
  CHECK(left("SELECT -qty AS x, -qty AS x FROM t ORDER BY x"));
  CHECK(left("SELECT *, -qty AS x FROM t ORDER BY x"));
  CHECK(left("SELECT * FROM t ORDER BY qty"));
  CHECK(left("SELECT id, (SELECT * FROM u) FROM t ORDER BY qty"));
  CHECK(!left("SELECT id, (SELECT * FROM u) AS u FROM t ORDER BY qty"));
  CHECK(!left("SELECT id, qty FROM t ORDER BY qty"));
  CHECK(!left("SELECT id FROM t ORDER BY qty"));
  CHECK(!left("SELECT *, -qty AS x FROM t ORDER BY t.qty"));
  CHECK(!left("SELECT id AS qty, qty FROM t ORDER BY 1"));
  CHECK(!left("SELECT *, qty AS x FROM t ORDER BY x + 1"));
}

TEST_CASE("parser: GROUP BY positions name select items, with PostgreSQL 17's errors (#904 G0)", "[sql][parser][group]") {
  // A position is its item's column, (1) included; the item keeps its own.
  auto s = std::get<Select>(parse("SELECT qty, count(*) FROM t GROUP BY 1, (1), name"));
  REQUIRE(s.group_by.size() == 3);
  CHECK(s.group_by[0].kind == Expr::Kind::Column);
  CHECK(s.group_by[0].column == "qty");
  CHECK(s.group_by[0].alias.empty());
  CHECK(s.group_by[1].column == "qty");
  CHECK(s.group_by[2].column == "name");
  CHECK(std::get<Select>(parse("SELECT name AS qty, qty AS name FROM t GROUP BY 2")).group_by[0].column == "qty");
  auto qualified = std::get<Select>(parse("SELECT x.qty FROM t AS x GROUP BY 1"));
  CHECK(qualified.group_by[0].table == qualified.targets[0].table);
  // A bare name stays as written: only the binder knows the input columns.
  CHECK(std::get<Select>(parse("SELECT qty AS k FROM t GROUP BY k")).group_by[0].column == "k");
  auto error_of = [](const char* sql) {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()} + " " + e.what() + " @" + std::to_string(e.pos());
    }
    return std::string{"parsed"};
  };
  // PostgreSQL 17, each run.
  CHECK(error_of("SELECT qty, count(*) FROM t GROUP BY 3") == "42P10 GROUP BY position 3 is not in select list @37");
  CHECK(error_of("SELECT qty, count(*) FROM t GROUP BY 0") == "42P10 GROUP BY position 0 is not in select list @37");
  CHECK(error_of("SELECT qty, count(*) FROM t GROUP BY -1") == "42P10 GROUP BY position -1 is not in select list @37");
  for (const auto* sql : {"SELECT qty FROM t GROUP BY 'x'", "SELECT qty FROM t GROUP BY 1.5", "SELECT qty FROM t GROUP BY NULL",
                          "SELECT qty FROM t GROUP BY true", "SELECT qty FROM t GROUP BY 9999999999"}) {
    CHECK(error_of(sql) == "42601 non-integer constant in GROUP BY @27");
  }
  // An item holding an aggregate: 42803 at the aggregate.
  CHECK(error_of("SELECT qty, count(*) FROM t GROUP BY 2") == "42803 aggregate functions are not allowed in GROUP BY @12");
  CHECK(error_of("SELECT qty, count(*) + 1 FROM t GROUP BY 2") == "42803 aggregate functions are not allowed in GROUP BY @12");
  // An expression item is a key (G1), a constant one too; * has no
  // positions yet.
  CHECK(std::get<Select>(parse("SELECT qty + 1 FROM t GROUP BY 1")).group_by[0].kind == Expr::Kind::Add);
  CHECK(std::get<Select>(parse("SELECT 1, count(*) FROM t GROUP BY 1")).group_by[0].kind == Expr::Kind::Literal);
  CHECK(error_of("SELECT * FROM t GROUP BY 1") ==
        "42601 GROUP BY position with * in the select list is not supported yet @25");
}

TEST_CASE("parser: GROUP BY takes any value expression (#904 G1)", "[sql][parser][group]") {
  auto s = std::get<Select>(parse("SELECT lower(name), count(*) FROM t GROUP BY lower(name), qty + 1, (qty::text), 1::int"));
  REQUIRE(s.group_by.size() == 4);
  CHECK(s.group_by[0].kind == Expr::Kind::Func);
  CHECK(s.group_by[0].func == "lower");
  CHECK(s.group_by[1].kind == Expr::Kind::Add);
  CHECK(s.group_by[2].kind == Expr::Kind::Cast);
  // 1::int is a constant expression, never a position (PostgreSQL 17).
  CHECK(s.group_by[3].kind == Expr::Kind::Cast);
  // A key written alike a select item, an integer's text its value: a + 01 is a + 1.
  auto alike = std::get<Select>(parse("SELECT qty + 01 FROM t GROUP BY qty + 1"));
  CHECK(same_expr(alike.targets[0], alike.group_by[0]));
  auto scaled = std::get<Select>(parse("SELECT qty + 1.0 FROM t GROUP BY qty + 1.00"));
  CHECK_FALSE(same_expr(scaled.targets[0], scaled.group_by[0]));
  auto error_of = [](const char* sql) {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()} + " " + e.what() + " @" + std::to_string(e.pos());
    }
    return std::string{"parsed"};
  };
  // PostgreSQL 17: an aggregate in a key is 42803 at the aggregate.
  CHECK(error_of("SELECT qty FROM t GROUP BY qty + count(*)") == "42803 aggregate functions are not allowed in GROUP BY @33");
  // Not yet: grouping sets, ROLLUP, CUBE, () and a subquery.
  CHECK(error_of("SELECT qty FROM t GROUP BY ROLLUP (qty)") == "42601 GROUP BY takes columns @0");
  CHECK(error_of("SELECT qty FROM t GROUP BY GROUPING SETS ((qty))") == "42601 GROUP BY takes columns @0");
  CHECK(error_of("SELECT qty FROM t GROUP BY ()") == "42601 GROUP BY takes columns @0");
  CHECK(error_of("SELECT count(*) FROM t GROUP BY (SELECT 1)") == "42601 a subquery in GROUP BY is not supported yet @32");
}

TEST_CASE("parser: COUNT, ORDER BY, LIMIT and column + parameter", "[sql][parser]") {
  auto s = std::get<Select>(parse("SELECT count(*), count(qty) FROM t WHERE name = $1 ORDER BY name DESC, id LIMIT 3"));
  REQUIRE(s.targets.size() == 2);
  CHECK(s.targets[0].kind == Expr::Kind::Aggregate);
  CHECK(s.targets[0].fn == Expr::Fn::Count);
  CHECK(s.targets[0].star);
  CHECK(s.targets[0].args.empty());
  CHECK_FALSE(s.targets[1].star);
  REQUIRE(s.targets[1].args.size() == 1);
  CHECK(s.targets[1].args[0].column == "qty");
  auto sum_min = std::get<Select>(parse("SELECT sum(qty), pg_catalog.min(t.qty) FROM t WHERE name = $1"));
  REQUIRE(sum_min.targets.size() == 2);
  CHECK(sum_min.targets[0].fn == Expr::Fn::Sum);
  CHECK(sum_min.targets[0].args.at(0).column == "qty");
  CHECK(sum_min.targets[1].fn == Expr::Fn::Min);
  CHECK(sum_min.targets[1].args.at(0).table == "t");
  // The argument is any expression, kept whole for the binder.
  auto expr_arg = std::get<Select>(parse("SELECT sum(qty * 2), count(1), max(sum(qty)) FROM t"));
  REQUIRE(expr_arg.targets.size() == 3);
  CHECK(expr_arg.targets[0].args.at(0).kind == Expr::Kind::Mul);
  CHECK(expr_arg.targets[1].args.at(0).kind == Expr::Kind::Const);
  CHECK(expr_arg.targets[2].args.at(0).kind == Expr::Kind::Aggregate);
  auto distinct = std::get<Select>(parse("SELECT count(DISTINCT qty) FROM t WHERE name = $1"));
  CHECK(distinct.targets[0].fn == Expr::Fn::Count);
  CHECK(distinct.targets[0].distinct);
  CHECK_FALSE(sum_min.targets[0].distinct);
  REQUIRE(s.order_by.size() == 2);
  CHECK(s.order_by[0].expr.column == "name");
  CHECK(s.order_by[0].desc);
  CHECK_FALSE(s.order_by[1].desc);
  CHECK(s.limit == 3);
  CHECK_FALSE(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 LIMIT ALL")).limit);
  CHECK_FALSE(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 LIMIT NULL")).limit);
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 LIMIT 10000000000")).limit == 10000000000);
  // OFFSET: a count of rows skipped, 0 for none or NULL.
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 LIMIT 2 OFFSET 5")).offset == 5);
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 OFFSET NULL")).offset == 0);
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE id = $1")).offset == 0);
  auto u = std::get<Update>(parse("UPDATE t SET qty = qty + $2 WHERE id = $1"));
  CHECK(u.set[0].value.kind == Expr::Kind::Add);
}

TEST_CASE("parser: the stage-1 DDL forms", "[sql][parser][catalog]") {
  {
    auto s = std::get<CreateTable>(parse("CREATE TABLE u (k INTEGER NOT NULL DEFAULT -7, v VARCHAR(16) DEFAULT 'x', "
                                         "d NUMERIC(12, 2) DEFAULT 1.25, b BOOLEAN DEFAULT false, n TEXT DEFAULT NULL, "
                                         "PRIMARY KEY (k))"));
    REQUIRE(s.columns.size() == 5);
    CHECK(s.columns[0].type == "int4");
    CHECK(s.columns[0].default_value->kind == Literal::Kind::Integer);
    CHECK(s.columns[0].default_value->text == "-7");
    CHECK(s.columns[1].typmods == std::vector<std::int32_t>{16});
    CHECK(s.columns[1].default_value->text == "x");
    CHECK(s.columns[2].typmods == std::vector<std::int32_t>{12, 2});
    CHECK(s.columns[2].default_value->kind == Literal::Kind::Number);
    CHECK(s.columns[3].default_value->kind == Literal::Kind::Bool);
    CHECK_FALSE(s.columns[3].default_value->b);
    CHECK(s.columns[4].default_value->kind == Literal::Kind::Null);
  }
  {
    auto s = std::get<CreateIndex>(parse("CREATE UNIQUE INDEX u ON t (a DESC, b ASC, c)"));
    CHECK(s.unique);
    REQUIRE(s.columns.size() == 3);
    CHECK(s.columns[0].desc);
    CHECK_FALSE(s.columns[1].desc);
    CHECK_FALSE(s.columns[2].desc);
  }
  CHECK(std::get<DropTable>(parse("DROP TABLE t")).table == ObjectName{"", "t"});
  CHECK(std::get<DropTable>(parse("DROP TABLE IF EXISTS t")).if_exists);
  CHECK(std::get<DropIndex>(parse("DROP INDEX IF EXISTS i")).index == ObjectName{"", "i"});
  auto a = std::get<AddColumn>(parse("ALTER TABLE t ADD COLUMN c BIGINT DEFAULT 10000000000"));
  CHECK(a.table == ObjectName{"", "t"});
  CHECK(a.column.name == "c");
  CHECK(a.column.default_value->kind == Literal::Kind::Integer);  // past 32 bits: PostgreSQL's Float node
  CHECK(a.column.default_value->text == "10000000000");
}

TEST_CASE("parser: CREATE VIEW and DROP VIEW", "[sql][parser][view]") {
  const std::string text = "CREATE VIEW v (x, y) AS SELECT a, b FROM t WHERE a > 1";
  auto v = std::get<CreateView>(parse(text));
  CHECK(v.view == ObjectName{"", "v"});
  CHECK(v.columns == std::vector<std::string>{"x", "y"});
  CHECK(v.query.from[0].table == ObjectName{"", "t"});
  CHECK(v.query.targets.size() == 2);
  CHECK(v.definition == text);  // what the catalog stores and parses again
  CHECK(std::get<CreateView>(parse("CREATE VIEW v AS SELECT 1")).columns.empty());
  CHECK(std::get<DropView>(parse("DROP VIEW v")).view == ObjectName{"", "v"});
  CHECK(std::get<DropView>(parse("DROP VIEW IF EXISTS v")).if_exists);
  // WITH CHECK OPTION alone is CASCADED, as in PostgreSQL.
  CHECK(v.check_option == CheckOption::None);
  CHECK(std::get<CreateView>(parse("CREATE VIEW v AS SELECT a FROM t WITH CHECK OPTION")).check_option == CheckOption::Cascaded);
  CHECK(std::get<CreateView>(parse("CREATE VIEW v AS SELECT a FROM t WITH LOCAL CHECK OPTION")).check_option == CheckOption::Local);
  CHECK(std::get<CreateView>(parse("CREATE VIEW v AS SELECT a FROM t WITH CASCADED CHECK OPTION")).check_option ==
        CheckOption::Cascaded);
  // What only a stored definition could change, and the option as a view option, are not supported.
  CHECK_THROWS_AS(parse("CREATE VIEW v WITH (check_option = local) AS SELECT a FROM t"), SqlError);
  CHECK_THROWS_AS(parse("CREATE OR REPLACE VIEW v AS SELECT a FROM t"), SqlError);
  CHECK_THROWS_AS(parse("CREATE TEMPORARY VIEW v AS SELECT a FROM t"), SqlError);
  CHECK_THROWS_AS(parse("CREATE VIEW v WITH (security_barrier) AS SELECT a FROM t"), SqlError);
  CHECK(std::get<CreateView>(parse("CREATE VIEW s.v AS SELECT a FROM s.t")).view == ObjectName{"s", "v"});
  CHECK(std::get<CreateView>(parse("CREATE VIEW s.v AS SELECT a FROM s.t")).query.from[0].table == ObjectName{"s", "t"});
  CHECK(std::get<CreateView>(parse("CREATE VIEW v AS SELECT a FROM t UNION SELECT a FROM u")).query.set != nullptr);
  CHECK_THROWS_AS(parse("DROP VIEW a, b"), SqlError);
  CHECK_THROWS_AS(parse("DROP VIEW v CASCADE"), SqlError);
}

TEST_CASE("parser: a stored view's items keep the names of its columns", "[sql][parser][view]") {
  auto aliases = [](std::string_view sql, std::vector<std::string> columns) {
    std::vector<std::string> out;
    const auto v = std::get<CreateView>(parse(sql, columns));
    const auto* q = &v.query;
    while (q->set) q = &q->set->left;
    for (const auto& e : q->targets) out.push_back(e.alias);
    return out;
  };
  using V = std::vector<std::string>;
  CHECK(aliases("CREATE VIEW v AS SELECT a, lower(b), c + 1 AS d FROM t", {"a", "x", "d"}) == V{"", "x", "d"});
  CHECK(aliases("CREATE VIEW v (p) AS SELECT lower(a), lower(b) FROM t", {"p", "x"}) == V{"", "x"});
  CHECK(aliases("CREATE VIEW v AS SELECT lower(a), *, lower(b) FROM t", {"x", "a", "b", "y"}) == V{"x", "", "y"});
  CHECK(aliases("CREATE VIEW v AS SELECT t.*, lower(a), u.*, lower(b) FROM t, u", {"a", "x", "b", "y"}) == V{"", "", "", "y"});
  CHECK(aliases("CREATE VIEW v AS SELECT lower(a) FROM t UNION SELECT b FROM t", {"x"}) == V{"x"});
  // Not the columns of this query: left as written.
  CHECK(aliases("CREATE VIEW v AS SELECT lower(a), lower(b) FROM t", {"x"}) == V{"", ""});
  CHECK(aliases("CREATE VIEW v AS SELECT lower(a), *, lower(b) FROM t", {"x"}) == V{"", "", ""});
}

TEST_CASE("parser: DROP SCHEMA takes a list, IF EXISTS, and RESTRICT or CASCADE", "[sql][parser][schemas]") {
  const auto plain = std::get<DropSchema>(parse("DROP SCHEMA a, \"B c\""));
  CHECK(plain.names == std::vector<std::string>{"a", "B c"});
  CHECK_FALSE(plain.if_exists);
  CHECK_FALSE(plain.cascade);
  CHECK_FALSE(std::get<DropSchema>(parse("DROP SCHEMA a RESTRICT")).cascade);
  const auto cascade = std::get<DropSchema>(parse("DROP SCHEMA IF EXISTS a CASCADE"));
  CHECK(cascade.if_exists);
  CHECK(cascade.cascade);
}

TEST_CASE("parser: UNION, INTERSECT and EXCEPT, their ALL and precedence", "[sql][parser][setop]") {
  using Kind = SetOperation::Kind;
  auto top = [](std::string_view sql) { return std::get<Select>(parse(sql)); };
  auto s = top("SELECT a FROM t UNION SELECT b FROM u");
  REQUIRE(s.set != nullptr);
  CHECK(s.set->kind == Kind::Union);
  CHECK_FALSE(s.set->all);
  CHECK(s.set->left.from[0].table == ObjectName{"", "t"});
  CHECK(s.set->right.from[0].table == ObjectName{"", "u"});
  CHECK(s.targets.empty());
  CHECK(top("SELECT a FROM t UNION ALL SELECT b FROM u").set->all);
  CHECK_FALSE(top("SELECT a FROM t UNION DISTINCT SELECT b FROM u").set->all);
  CHECK(top("SELECT a FROM t EXCEPT ALL SELECT b FROM u").set->kind == Kind::Except);
  CHECK(top("SELECT a FROM t INTERSECT SELECT b FROM u").set->kind == Kind::Intersect);

  // INTERSECT binds tighter; UNION and EXCEPT group to the left; parentheses group.
  auto p = top("SELECT 1 UNION SELECT 2 INTERSECT SELECT 3");
  CHECK(p.set->kind == Kind::Union);
  CHECK(p.set->left.set == nullptr);
  REQUIRE(p.set->right.set != nullptr);
  CHECK(p.set->right.set->kind == Kind::Intersect);
  auto l = top("SELECT 1 EXCEPT SELECT 2 UNION SELECT 3");
  CHECK(l.set->kind == Kind::Union);
  REQUIRE(l.set->left.set != nullptr);
  CHECK(l.set->left.set->kind == Kind::Except);
  auto g = top("SELECT 1 UNION (SELECT 2 UNION SELECT 3)");
  CHECK(g.set->left.set == nullptr);
  CHECK(g.set->right.set != nullptr);

  // ORDER BY and LIMIT after the last arm are the combined rows'; a parenthesised arm keeps its own.
  auto o = top("SELECT a FROM t UNION SELECT b FROM u ORDER BY a LIMIT 3");
  CHECK(o.limit == 3);
  CHECK(o.order_by.size() == 1);
  CHECK_FALSE(o.set->right.limit.has_value());
  auto a = top("(SELECT a FROM t ORDER BY a LIMIT 1) UNION (SELECT b FROM u LIMIT 2)");
  CHECK_FALSE(a.limit.has_value());
  CHECK(a.set->left.limit == 1);
  CHECK(a.set->left.order_by.size() == 1);
  CHECK(a.set->right.limit == 2);

  // As a subquery.
  auto q = top("SELECT id FROM t WHERE EXISTS (SELECT a FROM t UNION ALL SELECT b FROM u)");
  REQUIRE(q.where.size() == 1);
  CHECK(q.where[0].subquery->set != nullptr);

  CHECK_THROWS_AS(parse("SELECT a FROM t UNION CORRESPONDING SELECT b FROM u"), SqlError);
  CHECK_THROWS_AS(parse("SELECT a FROM t UNION SELECT b FROM u FOR UPDATE"), SqlError);
  CHECK_THROWS_AS(parse("SELECT a FROM t UNION SELECT b FROM u OFFSET 1"), SqlError);
  CHECK_THROWS_AS(parse("WITH c AS (SELECT 1) SELECT a FROM t UNION SELECT b FROM u"), SqlError);
}

TEST_CASE("parser: SELECT … FOR UPDATE, and no other locking clause", "[sql][parser][txn]") {
  auto sel = std::get<Select>(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE"));
  CHECK(sel.for_update);
  CHECK_FALSE(std::get<Select>(parse("SELECT id FROM t WHERE id = $1")).for_update);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR SHARE"), SqlError);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR NO KEY UPDATE"), SqlError);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE NOWAIT"), SqlError);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE SKIP LOCKED"), SqlError);
  CHECK(std::get<Select>(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE OF t")).for_update);
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE OF u"), SqlError);  // not a FROM item
  CHECK_THROWS_AS(parse("SELECT id FROM t WHERE id = $1 FOR UPDATE FOR UPDATE"), SqlError);
}

TEST_CASE("parser: two tables, qualified columns and integer literals", "[sql][parser]") {
  auto j = std::get<Select>(parse("SELECT t.id, qty FROM t, u WHERE t.id = $1 AND k = $2"));
  REQUIRE(j.from.size() == 2);
  CHECK(j.from[0].table == ObjectName{"", "t"});
  CHECK(j.from[1].table == ObjectName{"", "u"});
  CHECK(j.targets[0].table == "t");
  CHECK(j.targets[1].table.empty());
  REQUIRE(j.where.size() == 2);
  CHECK(j.where[0].lhs.table == "t");
  // JOIN … ON: the ON conjuncts come first, then the WHERE's.
  auto on = std::get<Select>(parse("SELECT id FROM t JOIN u ON k = $1 WHERE id = $2"));
  CHECK(on.from[1].table == ObjectName{"", "u"});
  REQUIRE(on.where.size() == 2);
  CHECK(on.where[0].lhs.column == "k");
  CHECK(on.where[0].on == 1);
  CHECK(on.where[1].on == 0);
  auto u = std::get<Update>(parse("UPDATE t SET qty = qty + 1 WHERE id = $1"));
  CHECK(u.set[0].value.rhs->kind == Expr::Kind::Const);
  CHECK(u.set[0].value.rhs->constant == 1);
  CHECK(std::get<Update>(parse("UPDATE t SET qty = qty - 10000000000 WHERE id = $1")).set[0].value.rhs->constant ==
        10000000000);
  // Any other literal is a Literal, as written, for the binder to fold or
  // refuse.
  auto literal_of = [](const Expr& e) {
    REQUIRE(e.kind == Expr::Kind::Literal);
    return e.literal;
  };
  auto number = literal_of(*std::get<Update>(parse("UPDATE t SET qty = qty + 1.5 WHERE id = $1")).set[0].value.rhs);
  CHECK((number.kind == Literal::Kind::Number && number.text == "1.5"));
  auto wide = literal_of(*std::get<Update>(parse("UPDATE t SET qty = qty + 99999999999999999999 WHERE id = $1")).set[0].value.rhs);
  CHECK((wide.kind == Literal::Kind::Integer && wide.text == "99999999999999999999"));
  CHECK(literal_of(std::get<Select>(parse("SELECT id FROM t WHERE id = 1")).where[0].rhs).text == "1");
  auto string = literal_of(std::get<Insert>(parse("INSERT INTO t VALUES ('it''s', NULL, TRUE)")).rows[0][0]);
  CHECK((string.kind == Literal::Kind::String && string.text == "it's"));
  // A SELECT without FROM; PostgreSQL's grammar folds - of a number into the
  // literal, and leaves unary + an operator.
  auto bare = std::get<Select>(parse("SELECT -5, +7.8, -(1 + 2)"));
  CHECK(bare.from.empty());
  REQUIRE(bare.targets.size() == 3);
  CHECK(literal_of(bare.targets[0]).text == "-5");
  CHECK(bare.targets[1].kind == Expr::Kind::Plus);
  CHECK(bare.targets[2].kind == Expr::Kind::Neg);
  // OR, in ON as in WHERE, is a predicate conjunct; ON's are marked so.
  auto ors = std::get<Select>(parse("SELECT id FROM t JOIN u ON id = $1 OR k = $2"));
  REQUIRE(ors.where.size() == 1);
  CHECK(ors.where[0].kind == Compare::Kind::Or);
  CHECK(ors.where[0].on == 1);
  CHECK(ors.where[0].args.size() == 2);
}

TEST_CASE("parser: a chain of joins, each with its own ON, kind and USING", "[sql][parser][join]") {
  auto q = std::get<Select>(
      parse("SELECT t.id FROM t JOIN u ON t.k = u.k LEFT JOIN v ON u.k < v.k AND v.k <> $1 JOIN w USING (k) WHERE t.id = $2"));
  REQUIRE(q.from.size() == 4);
  CHECK(q.from[1].kind == JoinKind::Inner);
  CHECK(q.from[2].kind == JoinKind::Left);
  CHECK(q.from[3].using_columns == std::vector<std::string>{"k"});
  // The ON conjuncts of each join come first, in order, marked with the join; the WHERE's last, marked 0.
  REQUIRE(q.where.size() == 4);
  CHECK(q.where[0].on == 1);
  CHECK(q.where[1].on == 2);
  CHECK(q.where[2].on == 2);
  CHECK(q.where[3].on == 0);
  // A comma list is joins with no ON.
  auto list = std::get<Select>(parse("SELECT 1 FROM a, b, c"));
  CHECK(list.from.size() == 3);
  CHECK(list.where.empty());
  // CROSS JOIN is an inner join with no condition.
  CHECK(std::get<Select>(parse("SELECT 1 FROM a CROSS JOIN b")).from.size() == 2);
  // At most 32 tables, the 33rd refused as unsupported (0A000) at its
  // position; an alias of a join is refused. FULL is the whole FROM of two
  // tables, never in a chain, in parentheses or after a comma (#712).
  auto tables = [](int n) {
    std::string sql = "SELECT 1 FROM t0";
    for (auto i = 1; i < n; ++i) sql += " JOIN t" + std::to_string(i) + " ON TRUE";
    return sql;
  };
  CHECK(std::get<Select>(parse(tables(32))).from.size() == 32);
  try {
    (void)parse(tables(33));
    FAIL("33 tables parsed");
  } catch (const SqlError& e) {
    CHECK(std::string{e.what()} == "joins of more than 32 tables are not supported");
    CHECK(std::string{e.sqlstate()} == "0A000");
    CHECK(e.pos() == static_cast<std::int32_t>(tables(33).rfind("t32")));
  }
  auto full = std::get<Select>(parse("SELECT 1 FROM a FULL JOIN b ON a.k = b.k"));
  REQUIRE(full.from.size() == 2);
  CHECK(full.from[1].kind == JoinKind::Full);
  CHECK(full.where.size() == 1);
  CHECK(full.where[0].on == 1);
  CHECK(std::get<Select>(parse("SELECT 1 FROM a FULL OUTER JOIN b USING (k)")).from[1].kind == JoinKind::Full);
  for (auto sql : {"SELECT 1 FROM a FULL JOIN b ON a.k = b.k JOIN c ON c.k = b.k", "SELECT 1 FROM c JOIN a FULL JOIN b ON a.k = b.k ON c.k = a.k",
                   "SELECT 1 FROM c, a FULL JOIN b ON a.k = b.k", "SELECT 1 FROM c JOIN b ON c.k = b.k FULL JOIN a ON a.k = b.k",
                   "SELECT 1 FROM a FULL JOIN (b JOIN c ON b.k = c.k) ON a.k = b.k"}) {
    INFO(sql);
    std::string why;
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      why = e.what();
    }
    CHECK(why == "a FULL JOIN that is not the whole FROM of two tables is not supported yet");
  }
  CHECK_THROWS_AS(parse("SELECT 1 FROM (a JOIN b ON a.k = b.k) AS j"), SqlError);
}

TEST_CASE("parser: an inner join in parentheses or after a comma is flattened, each ON seeing its own join",
          "[sql][parser][join]") {
  // a JOIN (b JOIN c ON …) ON …: three items; the inner ON sees b and c, the outer one all three.
  auto nested = std::get<Select>(parse("SELECT 1 FROM a JOIN (b JOIN c ON b.k = c.k) ON a.k = b.k"));
  REQUIRE(nested.from.size() == 3);
  CHECK(nested.from[2].table == ObjectName{"", "c"});
  REQUIRE(nested.where.size() == 2);
  CHECK(nested.where[0].on == 2);
  CHECK(nested.where[0].on_from == 1);
  CHECK(nested.where[1].on == 2);
  CHECK(nested.where[1].on_from == 0);
  // A join after a comma sees the items from its own first one; a comma item has no ON.
  auto list = std::get<Select>(parse("SELECT 1 FROM a, b JOIN c ON b.k = c.k AND c.id BETWEEN 1 AND 2, d"));
  REQUIRE(list.from.size() == 4);
  REQUIRE(list.where.size() == 2);
  for (const auto& c : list.where) {
    CHECK(c.on == 2);
    CHECK(c.on_from == 1);
  }
  CHECK(list.where[1].args[0].on_from == 1);  // BETWEEN's own conjuncts too
  // A LEFT JOIN before a comma keeps its kind; one after it too, its ON its own join's.
  auto outer = std::get<Select>(parse("SELECT 1 FROM a LEFT JOIN b ON a.k = b.k, c LEFT JOIN d ON c.k = d.k"));
  CHECK(outer.from[1].kind == JoinKind::Left);
  CHECK(outer.from[3].kind == JoinKind::Left);
  CHECK(outer.where[1].on_from == 2);
  // A join's item records its join's first item: where a RIGHT JOIN's group starts.
  auto right = std::get<Select>(parse("SELECT 1 FROM a, b JOIN c ON b.k = c.k RIGHT JOIN d ON c.k = d.k"));
  CHECK(right.from[3].kind == JoinKind::Right);
  CHECK(right.from[3].join_from == 1);
  CHECK(right.from[2].join_from == 1);
  CHECK(std::get<Select>(parse("SELECT 1 FROM a JOIN b ON a.k = b.k RIGHT JOIN c ON b.k = c.k")).from[2].join_from == 0);
  // A qualifier naming an item before the ON's own join is 42P01, with PostgreSQL's DETAIL; an alias is named.
  for (auto [sql, entry] : std::vector<std::pair<std::string_view, std::string>>{
           {"SELECT 1 FROM a JOIN (b JOIN c ON a.k = c.k) ON a.k = b.k", "a"},
           {"SELECT 1 FROM a, b JOIN c ON a.k = c.k", "a"},
           {"SELECT 1 FROM a x, b JOIN c ON x.k = c.k", "x"},
           {"SELECT 1 FROM a x, b JOIN c ON b.k = c.k OR a.k = 1", "x"},
           // An alias in the ON's own join hides its table's name, so the earlier item is still named.
           {"SELECT 1 FROM a, a z JOIN c ON a.k = c.k", "a"},
           {"SELECT 1 FROM a, b x JOIN c ON x.k = c.k JOIN a y ON y.k = a.k", "a"}}) {
    CAPTURE(sql);
    try {
      (void)parse(sql);
      FAIL("accepted");
    } catch (const SqlError& e) {
      CHECK(e.sqlstate() == "42P01");
      CHECK(std::string{e.what()}.starts_with("invalid reference to FROM-clause entry for table"));
      CHECK(e.detail() == "There is an entry for table \"" + entry + "\", but it cannot be referenced from this part of the query.");
    }
  }
  // Outer joins in parentheses or of a join in parentheses, and USING or NATURAL whose left side is not every
  // item before it, are refused.
  for (auto sql : {"SELECT 1 FROM a JOIN (b LEFT JOIN c ON b.k = c.k) ON true",
                   "SELECT 1 FROM a LEFT JOIN (b JOIN c ON b.k = c.k) ON true",
                   "SELECT 1 FROM a, b JOIN c USING (k)", "SELECT 1 FROM a JOIN (b JOIN c ON b.k = c.k) USING (k)",
                   "SELECT 1 FROM a JOIN (b NATURAL JOIN c) ON true"}) {
    CAPTURE(sql);
    CHECK_THROWS_AS(parse(sql), SqlError);
  }
}

TEST_CASE("parser: a column list on a table alias is kept with the alias", "[sql][parser][join]") {
  auto s = std::get<Select>(parse("SELECT m.x, y FROM t AS m (x, y)"));
  CHECK(s.from[0].name() == "m");
  CHECK(s.from[0].column_aliases == std::vector<std::string>{"x", "y"});
  CHECK(s.targets[0].table == "m");
}

TEST_CASE("parser: an alias is rewritten to its table, and kept where a table is named twice", "[sql][parser][join]") {
  // Once: the qualifier names the table, and the item has no alias.
  auto once = std::get<Select>(parse("SELECT x.id FROM t AS x JOIN u y ON x.k = y.k"));
  CHECK(once.targets[0].table == "t");
  CHECK(once.from[0].alias.empty());
  CHECK(once.where[0].rhs.table == "u");
  // Twice: the aliases are what tell the two apart.
  auto twice = std::get<Select>(parse("SELECT x.id, y.id FROM t x JOIN t y ON x.k = y.k"));
  CHECK(twice.targets[0].table == "x");
  CHECK(twice.targets[1].table == "y");
  CHECK(twice.from[0].name() == "x");
  CHECK(twice.from[1].name() == "y");
  CHECK(twice.where[0].rhs.table == "y");
  // The table's own name is visible where an item is not aliased.
  auto mixed = std::get<Select>(parse("SELECT t.id, y.id FROM t JOIN t y ON t.k = y.k"));
  CHECK(mixed.targets[0].table == "t");
  CHECK(mixed.from[1].name() == "y");
  // Two items of one name, or a name an alias hides, are errors (42712, 42P01).
  CHECK_THROWS_AS(parse("SELECT 1 FROM t, t"), SqlError);
  CHECK_THROWS_AS(parse("SELECT 1 FROM t x, u x"), SqlError);
  CHECK_THROWS_AS(parse("SELECT t.id FROM t x JOIN t y ON x.k = y.k"), SqlError);
  // A subquery's qualifier naming the outer query's alias is the outer
  // table's; one naming the subquery's own table stays its own.
  auto outer = std::get<Select>(parse("SELECT id FROM t AS o WHERE EXISTS (SELECT 1 FROM u WHERE u.k = o.k)"));
  REQUIRE(outer.where[0].subquery != nullptr);
  const auto& inner = outer.where[0].subquery->where[0];
  CHECK(inner.lhs.table == "u");
  CHECK(inner.rhs.table == "t");
  CHECK_THROWS_AS(parse("SELECT id FROM t AS o WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.k)"), SqlError);  // hidden by o
  // The outer table read again in the subquery: o would become its own t.
  CHECK_THROWS_AS(parse("SELECT id FROM t AS o WHERE EXISTS (SELECT 1 FROM t WHERE t.k = o.k)"), SqlError);
  // A subquery's qualifier naming the table it aliases may name the outer
  // query's: the subquery keeps its alias and that qualifier, for the binder.
  auto self = std::get<Select>(parse("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM t AS x WHERE x.k = t.k)"));
  REQUIRE(self.where[0].subquery != nullptr);
  CHECK(self.where[0].subquery->from[0].alias == "x");
  CHECK(self.where[0].subquery->where[0].lhs.table == "x");
  CHECK(self.where[0].subquery->where[0].rhs.table == "t");
  CHECK_THROWS_AS(parse("SELECT t.k FROM t AS x"), SqlError);  // no query around it
}

TEST_CASE("parser: DECLARE, FETCH, MOVE and CLOSE", "[sql][parser][cursor]") {
  auto declare = [](std::string_view sql) { return std::get<DeclareCursor>(*parse_cursor(sql)); };
  auto fetch = [](std::string_view sql) { return std::get<FetchCursor>(*parse_cursor(sql)); };

  SECTION("DECLARE: the options and the query") {
    auto d = declare("DECLARE c CURSOR FOR SELECT 1");
    CHECK(d.name == "c");
    CHECK(d.scroll == DeclareCursor::Scroll::Default);
    CHECK_FALSE(d.hold);
    CHECK_FALSE(d.binary);
    CHECK_FALSE(d.for_update);
    // The statement's own length, so a position into the query is one into the statement.
    CHECK(d.query == std::string(21, ' ') + "SELECT 1");
    d = declare("DECLARE \"C d\" BINARY INSENSITIVE NO SCROLL CURSOR WITH HOLD FOR SELECT a FROM t FOR UPDATE OF t");
    CHECK(d.name == "C d");
    CHECK(d.scroll == DeclareCursor::Scroll::NoScroll);
    CHECK(d.binary);
    CHECK(d.hold);
    CHECK(d.for_update);
    CHECK(declare("DECLARE c SCROLL CURSOR WITHOUT HOLD FOR SELECT 1").scroll == DeclareCursor::Scroll::Scroll);
    CHECK_FALSE(declare("DECLARE c SCROLL CURSOR WITHOUT HOLD FOR SELECT 1").hold);
    // CURSOR is also a name.
    CHECK(declare("DECLARE cursor CURSOR FOR SELECT 1").name == "cursor");
    CHECK(declare("DECLARE c CURSOR FOR SELECT a FROM t FOR READ ONLY").query.ends_with("FOR READ ONLY"));
  }

  SECTION("FETCH and MOVE: direction and count as PostgreSQL's tree has them") {
    using D = FetchCursor::Direction;
    auto f = fetch("FETCH c");
    CHECK(f.name == "c");
    CHECK(f.direction == D::Forward);
    CHECK(f.count == 1);
    CHECK_FALSE(f.move);
    CHECK(fetch("FETCH NEXT FROM c").count == 1);
    CHECK(fetch("FETCH 4 IN c").count == 4);
    CHECK(fetch("FETCH FORWARD 3 c").count == 3);
    CHECK(fetch("FETCH FORWARD c").count == 1);
    CHECK(fetch("FETCH ALL c").count == FetchCursor::kAll);
    CHECK(fetch("FETCH FORWARD ALL FROM c").count == FetchCursor::kAll);
    CHECK(fetch("FETCH 0 c").count == 0);
    CHECK(fetch("FETCH -2 c").count == -2);  // a negative count, Forward: PostgreSQL reads it as backward
    CHECK(fetch("FETCH PRIOR c").direction == D::Backward);
    CHECK(fetch("FETCH BACKWARD 2 c").count == 2);
    CHECK(fetch("FETCH ABSOLUTE 3 c").direction == D::Absolute);
    CHECK(fetch("FETCH LAST c").count == -1);  // LAST is ABSOLUTE -1
    CHECK(fetch("FETCH RELATIVE 2 c").direction == D::Relative);
    auto m = fetch("MOVE FORWARD 2 IN c");
    CHECK(m.move);
    CHECK(m.count == 2);
  }

  SECTION("CLOSE") {
    auto c = std::get<CloseCursor>(*parse_cursor("CLOSE c"));
    CHECK(c.name == "c");
    CHECK_FALSE(c.all);
    CHECK(std::get<CloseCursor>(*parse_cursor("CLOSE ALL")).all);
  }

  SECTION("anything else is parse()'s, and a syntax error is an error") {
    CHECK_FALSE(parse_cursor("SELECT 1").has_value());
    CHECK_FALSE(parse_cursor("BEGIN").has_value());
    CHECK_THROWS_AS(parse_cursor("FETCH"), SqlError);
    CHECK_THROWS_AS(parse_cursor("OPEN c"), SqlError);  // not PostgreSQL's
    CHECK_THROWS_AS(parse_cursor("FETCH c INTO t"), SqlError);
  }

  SECTION("DELETE FROM ONLY ( t ) is the tree of DELETE FROM t") {
    CHECK(std::get<Delete>(parse("DELETE FROM ONLY ( t )")).table == ObjectName{"", "t"});
  }
}

TEST_CASE("parser: UPDATE and DELETE ... WHERE CURRENT OF name the cursor and have no other WHERE", "[sql][parser][cursor]") {
  auto u = std::get<Update>(parse("UPDATE t SET v = $1 WHERE CURRENT OF \"My C\""));
  CHECK(u.current_of == "My C");
  CHECK(u.where.empty());
  CHECK(u.set.size() == 1);
  auto d = std::get<Delete>(parse("DELETE FROM ONLY t WHERE CURRENT OF c"));
  CHECK(d.current_of == "c");
  CHECK(d.where.empty());
  CHECK(std::get<Update>(parse("UPDATE t SET v = 1 WHERE id = 1")).current_of.empty());
  // PostgreSQL's grammar takes it as the whole clause; so does the dialect's.
  CHECK_THROWS_AS(parse("UPDATE t SET v = 1 WHERE id = 1 AND CURRENT OF c"), SqlError);
  CHECK_THROWS_AS(parse("DELETE FROM t WHERE CURRENT OF $1"), SqlError);
  CHECK_THROWS_AS(parse("SELECT 1 FROM t WHERE CURRENT OF c"), SqlError);
}

TEST_CASE("parser: CREATE PROCEDURE reads its signature and checks its body's PL/pgSQL syntax", "[sql][parser][procedure]") {
  auto sql = std::string{
      "CREATE OR REPLACE PROCEDURE neword(no_w_id INTEGER, INOUT no_c_last VARCHAR(16), OUT total NUMERIC(12, 2), "
      "IN tstamp TIMESTAMP) LANGUAGE plpgsql AS $$ DECLARE x INT := 1; BEGIN SELECT 1 INTO x; END $$"};
  auto p = std::get<CreateProcedure>(parse(sql));
  CHECK(p.procedure == ObjectName{"", "neword"});
  CHECK(p.replace);
  CHECK(p.definition == sql);
  REQUIRE(p.args.size() == 4);
  CHECK((p.args[0].mode == ProcedureArgAst::Mode::In && p.args[0].def.name == "no_w_id" && p.args[0].def.type == "int4"));
  CHECK((p.args[1].mode == ProcedureArgAst::Mode::InOut && p.args[1].def.type == "varchar" &&
         p.args[1].def.typmods == std::vector<std::int32_t>{16}));
  CHECK((p.args[2].mode == ProcedureArgAst::Mode::Out && p.args[2].def.typmods == std::vector<std::int32_t>{12, 2}));
  CHECK((p.args[3].mode == ProcedureArgAst::Mode::In && p.args[3].def.type == "timestamp"));
  CHECK(std::get<CreateProcedure>(parse("CREATE PROCEDURE p() LANGUAGE plpgsql AS 'BEGIN END'")).args.empty());

  auto state = [](std::string_view s) -> std::string {
    try {
      (void)parse(s);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()};
    }
    return "accepted";
  };
  CHECK(state("CREATE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN SELEC 1; END $$") == "42601");  // the body's syntax
  CHECK(state("CREATE PROCEDURE p() LANGUAGE plpgsql AS $$ BEGIN x := ; END $$") == "42601");
  CHECK(state("CREATE PROCEDURE p() AS $$ BEGIN END $$") == "42P13");  // no language
  CHECK(state("CREATE PROCEDURE p() LANGUAGE sql AS $$ SELECT 1 $$") == "0A000");
  CHECK(state("CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC SELECT 1; END") == "0A000");
  CHECK(state("CREATE PROCEDURE p() LANGUAGE plpgsql SECURITY DEFINER AS $$ BEGIN END $$") == "0A000");
  CHECK(state("CREATE PROCEDURE p(a INT DEFAULT 1) LANGUAGE plpgsql AS $$ BEGIN END $$") == "0A000");
  CHECK(state("CREATE PROCEDURE p(INT) LANGUAGE plpgsql AS $$ BEGIN END $$") == "0A000");  // unnamed
  CHECK(state("CREATE PROCEDURE p(VARIADIC a INT[]) LANGUAGE plpgsql AS $$ BEGIN END $$") == "0A000");
  CHECK(state("CREATE PROCEDURE p(a INT[]) LANGUAGE plpgsql AS $$ BEGIN END $$") == "42601");
  CHECK(std::get<CreateProcedure>(parse("CREATE PROCEDURE s.p() LANGUAGE plpgsql AS $$ BEGIN END $$")).procedure ==
        ObjectName{"s", "p"});
  CHECK(state("CREATE PROCEDURE d.s.p() LANGUAGE plpgsql AS $$ BEGIN END $$") == "0A000");
  CHECK(state("CREATE FUNCTION f() RETURNS INT LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$") == "0A000");
  CHECK(state("CALL p(1)") == "0A000");
}

TEST_CASE("parser: DROP PROCEDURE with or without an argument list", "[sql][parser][procedure]") {
  auto d = std::get<DropProcedure>(parse("DROP PROCEDURE p"));
  CHECK((d.procedure == ObjectName{"", "p"} && !d.arg_types && !d.if_exists));
  d = std::get<DropProcedure>(parse("DROP PROCEDURE IF EXISTS p()"));
  CHECK((d.if_exists && d.arg_types && d.arg_types->empty()));
  // An argument marked OUT is left out, as PostgreSQL leaves it out.
  d = std::get<DropProcedure>(parse("DROP PROCEDURE p(INTEGER, INOUT VARCHAR(5), OUT NUMERIC)"));
  REQUIRE(d.arg_types);
  REQUIRE(d.arg_types->size() == 2);
  CHECK((*d.arg_types)[0].type == "int4");
  CHECK((*d.arg_types)[1].typmods == std::vector<std::int32_t>{5});
  CHECK_THROWS_AS(parse("DROP PROCEDURE p, q"), SqlError);
  CHECK_THROWS_AS(parse("DROP PROCEDURE p CASCADE"), SqlError);
}

TEST_CASE("parser: a procedure body the layer does not run is refused at CREATE", "[sql][parser][procedure]") {
  auto state = [](std::string_view body) -> std::string {
    try {
      (void)parse("CREATE PROCEDURE p(a INT) LANGUAGE plpgsql AS $$ DECLARE x INT; " + std::string{body} + " $$");
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()};
    }
    return "accepted";
  };
  CHECK(state("BEGIN x := a + 1; IF x > 1 THEN x := 0; ELSIF x < 0 THEN NULL; ELSE x := 2; END IF; END") == "accepted");
  CHECK(state("BEGIN FOR i IN 1..a LOOP x := i; CONTINUE WHEN i = 2; END LOOP; END") == "accepted");
  CHECK(state("BEGIN WHILE x > 0 LOOP x := x - 1; END LOOP; LOOP EXIT WHEN x = 0; END LOOP; END") == "accepted");
  CHECK(state("BEGIN SELECT a INTO STRICT x FROM t; UPDATE t SET b = x; PERFORM 1; RETURN; END") == "accepted");
  CHECK(state("BEGIN x := 1; EXCEPTION WHEN OTHERS THEN x := 2; END") == "0A000");
  CHECK(state("BEGIN COMMIT; END") == "0A000");
  CHECK(state("BEGIN ROLLBACK; END") == "0A000");
  CHECK(state("BEGIN RAISE NOTICE 'x'; END") == "0A000");
  CHECK(state("BEGIN <<l>> LOOP EXIT l; END LOOP; END") == "0A000");
  CHECK(state("BEGIN FOR i IN 1..10 BY 2 LOOP NULL; END LOOP; END") == "0A000");
  CHECK(state("BEGIN EXECUTE 'SELECT 1'; END") == "0A000");
  CHECK(state("BEGIN DECLARE a INT; BEGIN NULL; END; END") == "0A000");  // shadows the argument
}

TEST_CASE("parser: CALL is read apart from the statements, its arguments as expressions", "[sql][parser][procedure]") {
  auto c = parse_call("call neword(1, 2, 0.0, '', TO_TIMESTAMP('20261103120000','YYYYMMDDHH24MISS')::timestamp without time zone)");
  REQUIRE(c);
  CHECK(c->procedure == ObjectName{"", "neword"});
  REQUIRE(c->args.size() == 5);
  CHECK(c->args[4].kind == Expr::Kind::Cast);
  CHECK(c->args[4].rhs->kind == Expr::Kind::Func);
  CHECK(c->args[4].rhs->func == "to_timestamp");
  CHECK_FALSE(parse_call("SELECT 1"));
  CHECK(parse_call("CALL p()")->args.empty());
  CHECK_THROWS_AS(parse_call("CALL p(a => 1)"), SqlError);
  CHECK(parse_call("CALL s.p(1)")->procedure == ObjectName{"s", "p"});
  CHECK_THROWS_AS(parse_call("CALL d.s.p(1)"), SqlError);
  CHECK_THROWS_AS(parse("CALL p(1)"), SqlError);  // not a prepared statement
}

TEST_CASE("parser: TRUE, FALSE or NULL as a WHERE or ON conjunct; a number is 42804", "[sql][parser]") {
  auto sel = std::get<Select>(parse("SELECT a.id FROM a JOIN b ON TRUE WHERE FALSE AND (a.id = 1 OR NULL)"));
  REQUIRE(sel.where.size() == 3);
  CHECK((sel.where[0].kind == Compare::Kind::Const && sel.where[0].truth == std::optional<bool>{true} && sel.where[0].on == 1));
  CHECK((sel.where[1].kind == Compare::Kind::Const && sel.where[1].truth == std::optional<bool>{false} && sel.where[1].on == 0));
  REQUIRE(sel.where[2].kind == Compare::Kind::Or);
  CHECK((sel.where[2].args[1].kind == Compare::Kind::Const && !sel.where[2].args[1].truth));
  for (auto [sql, message] : {std::pair{"SELECT id FROM t WHERE 1", "argument of WHERE must be type boolean, not type integer"},
                              {"SELECT a.id FROM a JOIN b ON 1.5", "argument of JOIN/ON must be type boolean, not type numeric"},
                              // Under AND, OR or NOT, the operator is named; past int4 an integer is a bigint.
                              {"SELECT id FROM t WHERE id = 1 AND 1", "argument of AND must be type boolean, not type integer"},
                              {"SELECT id FROM t WHERE id = 1 OR (NOT 2)", "argument of NOT must be type boolean, not type integer"},
                              {"SELECT id FROM t WHERE id = 1 OR 2.5", "argument of OR must be type boolean, not type numeric"},
                              {"SELECT id FROM t WHERE 9999999999", "argument of WHERE must be type boolean, not type bigint"},
                              {"SELECT id FROM t WHERE 99999999999999999999", "argument of WHERE must be type boolean, not type numeric"}}) {
    INFO(sql);
    try {
      (void)parse(sql);
      FAIL("accepted");
    } catch (const SqlError& e) {
      CHECK(std::string{e.what()} == message);
      CHECK(e.sqlstate() == "42804");
    }
  }
}

TEST_CASE("parser: CREATE TABLE AS and SELECT … INTO read as one statement, refusing what the layer has not built",
          "[sql][parser][ctas]") {
  {
    auto s = std::get<CreateTableAs>(parse("CREATE TABLE IF NOT EXISTS t (x, y) AS SELECT a, b FROM u WITH NO DATA"));
    CHECK(s.form == CreateTableAs::Form::CreateTableAs);
    CHECK(s.table == ObjectName{"", "t"});
    CHECK(s.columns == std::vector<std::string>{"x", "y"});
    CHECK(s.if_not_exists);
    CHECK_FALSE(s.with_data);
    REQUIRE(s.query.from.size() == 1);
    CHECK(s.query.from[0].table == ObjectName{"", "u"});
  }
  {
    auto s = std::get<CreateTableAs>(parse("SELECT a INTO t FROM u WHERE a = 1"));
    CHECK(s.form == CreateTableAs::Form::SelectInto);
    CHECK(s.table == ObjectName{"", "t"});
    CHECK(s.with_data);
    CHECK(s.query.where.size() == 1);
    CHECK(std::holds_alternative<CreateTableAs>(parse("SELECT a INTO TABLE t FROM u")));
  }
  // A set operation as CREATE TABLE AS's query.
  CHECK(std::get<CreateTableAs>(parse("CREATE TABLE t AS SELECT 1 UNION SELECT 2")).query.set != nullptr);
  auto state = [](std::string_view sql) -> std::string {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()};
    }
    return "parsed";
  };
  CHECK(state("CREATE TEMP TABLE t AS SELECT 1") == "0A000");
  CHECK(state("CREATE UNLOGGED TABLE t AS SELECT 1") == "0A000");
  CHECK(state("SELECT 1 INTO TEMP t") == "0A000");
  CHECK(state("CREATE TABLE t WITH (fillfactor = 50) AS SELECT 1") == "0A000");
  CHECK(state("CREATE TABLE t USING heap AS SELECT 1") == "0A000");
  CHECK(state("CREATE TABLE t ON COMMIT DROP AS SELECT 1") == "42P16");  // PostgreSQL's: ON COMMIT needs TEMP
  CHECK(state("CREATE MATERIALIZED VIEW m AS SELECT 1") == "0A000");
  CHECK(state("CREATE TABLE t AS EXECUTE p") == "0A000");
  // INTO in a set operation: the first arm's is PostgreSQL's statement's, a
  // gap here; any other arm's is PostgreSQL's error.
  CHECK(state("SELECT 1 INTO t UNION SELECT 2") == "0A000");
  CHECK(state("SELECT 1 UNION SELECT 2 INTO t") == "42601");
  CHECK(rejected_at("SELECT 1 UNION SELECT 2 INTO t") == 29);
  // INTO in a subquery stays refused.
  CHECK(state("SELECT (SELECT 1 INTO t)") == "42601");
}

TEST_CASE("parser: INSERT … SELECT reads a query in place of VALUES", "[sql][parser][insert]") {
  auto s = std::get<Insert>(parse("INSERT INTO t (a, b) SELECT x, $1 FROM u WHERE y = $2 RETURNING a"));
  CHECK(s.rows.empty());
  CHECK(s.columns == std::vector<std::string>{"a", "b"});
  REQUIRE(s.query);
  REQUIRE(s.query->targets.size() == 2);
  CHECK(s.query->from[0].table == ObjectName{"", "u"});
  CHECK(s.returning.size() == 1);
  auto u = std::get<Insert>(parse("INSERT INTO t SELECT x FROM u UNION SELECT 1"));
  REQUIRE(u.query);
  CHECK(u.query->set != nullptr);
  CHECK(!std::get<Insert>(parse("INSERT INTO t VALUES (1)")).query);
}

TEST_CASE("parser: ON CONFLICT DO NOTHING keeps its target's columns; the other forms are 0A000 or 42P10", "[sql][parser]") {
  auto any = std::get<Insert>(parse("INSERT INTO t VALUES ($1) ON CONFLICT DO NOTHING"));
  REQUIRE(any.on_conflict);
  CHECK(any.on_conflict->columns.empty());
  auto cols = std::get<Insert>(parse("INSERT INTO t SELECT a, b FROM u ON CONFLICT (b, a) DO NOTHING"));
  REQUIRE(cols.on_conflict);
  CHECK(cols.on_conflict->columns == std::vector<std::string>{"b", "a"});
  CHECK_FALSE(std::get<Insert>(parse("INSERT INTO t VALUES ($1)")).on_conflict);
  CHECK_FALSE(any.on_conflict->update);
  // DO UPDATE keeps its SET list, in order.
  auto upd = std::get<Insert>(parse("INSERT INTO t VALUES ($1, $2) ON CONFLICT (a) DO UPDATE SET b = excluded.b, c = t.c + 1"));
  REQUIRE(upd.on_conflict);
  REQUIRE(upd.on_conflict->update);
  REQUIRE(upd.on_conflict->update->size() == 2);
  CHECK((*upd.on_conflict->update)[0].column == "b");
  CHECK((*upd.on_conflict->update)[0].value.table == "excluded");
  CHECK((*upd.on_conflict->update)[1].column == "c");
  auto state = [](std::string_view s) -> std::string {
    try {
      (void)parse(s);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()};
    }
    return "accepted";
  };
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a) DO UPDATE SET b = 1 WHERE t.b > 0") == "0A000");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT DO UPDATE SET b = 1") == "42601");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT ON CONSTRAINT t_pkey DO NOTHING") == "0A000");
  // A WHERE on the target infers a partial unique index (the binder's).
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a) WHERE a > 0 DO NOTHING") == "accepted");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT ((a + 1)) DO NOTHING") == "0A000");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a COLLATE \"C\") DO NOTHING") == "0A000");
  // An ordering on a target column is PostgreSQL's 42P10.
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a DESC) DO NOTHING") == "42P10");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a ASC) DO NOTHING") == "42P10");
  CHECK(state("INSERT INTO t VALUES (1) ON CONFLICT (a NULLS FIRST) DO NOTHING") == "42P10");
}

// docs/catalog_design.md, *Stages of schemas*, before stage 1: a type's
// qualifier was dropped, so foo.int4 read as int4. PostgreSQL 17's errors.
TEST_CASE("parser: a qualified type name other than pg_catalog's is refused", "[sql][parser]") {
  auto refusal = [](std::string_view sql) -> std::pair<std::string, std::string> {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return {std::string{e.sqlstate()}, e.what()};
    }
    return {"parsed", ""};
  };
  // A user schema's qualifier is the binder's to refuse: only the catalog
  // tells a missing schema (3F000) from a missing type (42704). The parser
  // keeps it, never reading the type as its last name.
  CHECK(std::get<CreateTable>(parse("CREATE TABLE t (a foo.int4)")).columns[0].type_schema == "foo");
  CHECK(std::get<Select>(parse("SELECT 1::foo.int4")).targets[0].cast_schema == "foo");
  // public holds enums, so its qualifier is the binder's too.
  CHECK(std::get<CreateTable>(parse("CREATE TABLE t (a public.int4)")).columns[0].type_schema == "public");
  CHECK(std::get<Select>(parse("SELECT 1::public.int4")).targets[0].cast_schema == "public");
  CHECK(refusal("SELECT 1::information_schema.int4").first == "42704");
  CHECK(refusal("CREATE TABLE t (a foo.int4[])").first == "parsed");  // the schema before the array, by the binder
  auto three = refusal("SELECT 1::a.b.int4");
  CHECK(three.first == "0A000");
  CHECK(three.second == "cross-database references are not implemented: a.b.int4");
  auto four = refusal("SELECT 1::a.b.c.int4");
  CHECK(four.first == "42601");
  CHECK(four.second == "improper qualified name (too many dotted names): a.b.c.int4");
  // pg_catalog holds no type under the grammar's SQL spellings.
  auto alias = refusal("SELECT 1::pg_catalog.integer");
  CHECK(alias.first == "42704");
  CHECK(alias.second == "type \"pg_catalog.integer\" does not exist");
  CHECK(refusal("CREATE TABLE t (a pg_catalog.\"boolean\")").first == "42704");
  // A procedure argument's type is named unquoted, as PostgreSQL 17 does.
  CHECK(refusal("CREATE PROCEDURE p(a public.int4) LANGUAGE plpgsql AS 'BEGIN END'").first == "parsed");
  CHECK(refusal("CREATE PROCEDURE p(a pg_catalog.integer) LANGUAGE plpgsql AS 'BEGIN END'").second ==
        "type pg_catalog.integer does not exist");
  CHECK(refusal("DROP PROCEDURE p(information_schema.int4)").second == "type \"information_schema.int4\" does not exist");
  // CREATE TABLE IF NOT EXISTS keeps the refusal for the binder, which
  // raises it only if the name is free.
  CHECK(refusal("CREATE TABLE IF NOT EXISTS t (a foo.int4)") == std::pair<std::string, std::string>{"parsed", ""});
  auto ine = std::get<CreateTable>(parse("CREATE TABLE IF NOT EXISTS t (a int, b pg_catalog.integer)"));
  REQUIRE(ine.refusal.has_value());
  CHECK(ine.refusal->sqlstate() == "42704");
  CHECK(ine.columns.empty());
  // pg_catalog's types stay, as does the qualifier libpg_query gives INT.
  auto t = std::get<CreateTable>(parse("CREATE TABLE t (a pg_catalog.int4, b int, c pg_catalog.varchar(3))"));
  REQUIRE(t.columns.size() == 3);
  CHECK(t.columns[0].type == "int4");
  CHECK(t.columns[1].type == "int4");
  CHECK(t.columns[2].type == "varchar");
  auto s = std::get<Select>(parse("SELECT 1::pg_catalog.int8"));
  CHECK(s.targets[0].cast_type == "int8");
}

TEST_CASE("parser: a named argument of a plain function is refused by name (42601)", "[sql][parser][jsonb]") {
  auto error_of = [](const char* sql) {
    try {
      (void)parse(sql);
    } catch (const SqlError& e) {
      return std::string{e.sqlstate()} + " " + e.what();
    }
    return std::string{"parsed"};
  };
  CHECK(error_of("SELECT jsonb_set_lax(j, '{a}', NULL, null_value_treatment => 'delete_key') FROM t") ==
        "42601 named arguments of function jsonb_set_lax are not supported yet");
  CHECK(error_of("SELECT jsonb_build_array(VARIADIC ARRAY[1,2])") == "42601 function jsonb_build_array takes plain arguments");
}
