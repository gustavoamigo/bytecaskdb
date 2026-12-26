# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
"""Generated columns against PostgreSQL (docs/catalog_design.md, *Generated
columns*): tables of random generated columns under random statements, every
way the layer writes a row among them. Both sides must change the same rows,
fail alike, and hold the same table after each statement."""

from __future__ import annotations

import decimal

import pytest
from hypothesis import given, note
from hypothesis import strategies as st

import oracle as o
from test_sql_machine import Sides, values

# The columns the expressions read, all nullable but the key.
COLUMNS = {
    "i": o.INTEGER,
    "b": o.BIGINT,
    "k": o.SMALLINT,
    "n": o.numeric(8, 2),
    "r": o.REAL,
    "f": o.DOUBLE,
    "s": o.varchar(8),
    "t": o.TEXT,
    "o": o.BOOLEAN,
    "y": o.BYTEA,
}

# Generated columns: a type, a constraint now and then, and the expression.
# Every kind of value a column holds, each of the expressions' failures (an
# overflow, a division by zero, a value the column does not take), and what
# keeps a branch from being evaluated.
GENERATED = [
    ("INTEGER", "i"),
    ("INTEGER", "i + 1"),
    ("INTEGER NOT NULL", "coalesce(i, 0) - id"),
    ("BIGINT", "b * 2"),
    ("BIGINT", "i::bigint * i"),
    ("SMALLINT", "i"),
    ("INTEGER", "100 / nullif(i, 0)"),
    ("INTEGER", "100 / k"),
    ("INTEGER", "CASE WHEN k <> 0 THEN 100 / k ELSE -1 END"),
    ("INTEGER", "i % 7"),
    ("NUMERIC(8,2)", "n"),
    ("NUMERIC(6,1)", "n"),
    ("NUMERIC(12,2)", "n + n"),
    ("NUMERIC(8,2) NOT NULL", "n"),
    ("REAL", "r"),
    ("REAL", "f"),
    ("DOUBLE PRECISION", "r"),
    ("TEXT", "t"),
    ("TEXT", "s || '!'"),
    ("VARCHAR(5)", "t"),
    ("VARCHAR(12) NOT NULL", "coalesce(s, 'none')"),
    ("TEXT", "id::text || ':' || coalesce(t, s, '?')"),
    ("INTEGER", "length(t)"),
    ("TEXT", "substring(t, 2, 3)"),
    ("TEXT", "CASE WHEN o THEN t WHEN NOT o THEN s END"),
    ("BOOLEAN", "o"),
    ("BOOLEAN", "i > 0 OR t = 'a'"),
    ("BOOLEAN NOT NULL", "i IS NULL"),
    ("BOOLEAN", "s = 'a' AND o"),
    ("BYTEA", "y"),
    ("tsvector", "to_tsvector('english', coalesce(t, '') || ' ' || coalesce(s, ''))"),
    ("tsvector", "setweight(to_tsvector('simple', t), 'A') || to_tsvector('simple', s)"),
    ("tsquery", "plainto_tsquery('simple', t)"),
    ("INTEGER", "7"),
    ("TEXT", "NULL"),
]


def fitting(t: o.Type) -> st.SearchStrategy:
    """A value its column takes: a statement fails by what its generated
    columns hold, never by which of two values is read first."""
    if t.kind == "int":
        return st.integers(-3, 3) | st.integers(t.low, t.high)
    if t.kind == "decimal":
        return st.integers(t.low, t.high).map(lambda n: decimal.Decimal(n).scaleb(-t.scale))
    if t.kind == "real":
        return st.floats(width=32)
    if t.kind == "text":
        return st.sampled_from(["", "a", "fat", "the cats", "naïve", "日本 x"]) | values(t).filter(lambda v: not t.length or len(v) <= t.length)
    return values(t)


NAMES = [f"g{n}" for n in range(1, 5)]
IDS = st.integers(1, 12)
defs = st.lists(st.sampled_from(GENERATED), min_size=1, max_size=4)


@st.composite
def statements(draw):
    """One statement of table g, its parameters and their types."""
    params, types = [], []

    def value(c: str) -> str:
        params.append(draw(st.none() | fitting(COLUMNS[c])))
        types.append(COLUMNS[c])
        return f"${len(params)}"

    some = draw(st.lists(st.sampled_from(sorted(COLUMNS)), min_size=1, max_size=4, unique=True))
    kind = draw(st.sampled_from(["insert", "insert", "insert", "upsert", "upsert", "update", "update", "set", "select", "delete", "default"]))
    if kind == "insert":
        sql = f"INSERT INTO g (id, {', '.join(some)}) VALUES ({draw(IDS)}, {', '.join(value(c) for c in some)})"
    elif kind == "default":
        sql = f"INSERT INTO g (g1, id, {some[0]}) VALUES (DEFAULT, {draw(IDS)}, {value(some[0])}) ON CONFLICT DO NOTHING"
    elif kind == "upsert":
        action = ", ".join([*(f"{c} = EXCLUDED.{c}" for c in some), *draw(st.sampled_from([[], ["g1 = DEFAULT"]]))])
        sql = (f"INSERT INTO g (id, {', '.join(some)}) VALUES ({draw(IDS)}, {', '.join(value(c) for c in some)}) "
               f"ON CONFLICT (id) DO UPDATE SET {action}")
    elif kind == "update":
        where = draw(st.sampled_from(["id = {}", "id > {}", "id <= {}"])).format(draw(IDS))
        sql = f"UPDATE g SET {', '.join(f'{c} = {value(c)}' for c in some)} WHERE {where}"
    elif kind == "set":
        action = draw(st.sampled_from(["i = i + 1", "id = id + 20", "t = s", "i = length(t), t = NULL", "o = NOT o, k = k", "b = i, i = k", "s = NULL"]))
        sql = f"UPDATE g SET {action} WHERE id = {draw(IDS)}"
    elif kind == "select":
        sql = f"INSERT INTO g (id, {', '.join(some)}) SELECT id + 40, {', '.join(some)} FROM g WHERE id < {draw(IDS)} ON CONFLICT DO NOTHING"
    else:
        sql = f"DELETE FROM g WHERE id = {draw(IDS)}"
    return sql, tuple(params), tuple(types)


class Tables(Sides):
    def __init__(self, dsn: str):
        self.dsn = dsn
        self.open_sides()

    def table(self) -> None:
        self.both("SELECT * FROM g ORDER BY id")


@pytest.fixture
def sides(c_utf8_dsn):
    s = Tables(c_utf8_dsn)
    yield s
    s.teardown()


def test_random_generated_columns_agree_with_postgresql(sides):
    """A table's generated columns, and one added to the rows it holds,
    computed for all of them or none."""

    @given(first=defs, added=defs, before=st.lists(statements(), max_size=12), after=st.lists(statements(), max_size=6), reopen=st.booleans())
    def agree(first, added, before, after, reopen):
        note(repr((first, added)))
        generated = ", ".join(f"{name} {t.replace(' NOT NULL', '')} GENERATED ALWAYS AS ({e}) STORED{' NOT NULL' if 'NOT NULL' in t else ''}"
                              for name, (t, e) in zip(NAMES, first))
        sides.both("DROP TABLE IF EXISTS g")
        sides.both(f"CREATE TABLE g (id INTEGER PRIMARY KEY, {', '.join(f'{c} {t.sql}' for c, t in COLUMNS.items())}, {generated})")
        for sql, params, types in before:
            sides.both(sql, params, types=types)
            sides.table()
        for n, (t, e) in enumerate(added):
            sides.both(f"ALTER TABLE g ADD COLUMN h{n} {t} GENERATED ALWAYS AS ({e}) STORED")
            sides.table()
        if reopen:
            sides.reopen()
        for sql, params, types in after:
            sides.both(sql, params, types=types)
            sides.table()

    agree()
