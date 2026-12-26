# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
"""Text search against PostgreSQL (docs/text_search_design.md, *Tests*): each
of the 29 configurations over documents in its language, and random documents
and queries, with to_tsvector, the four query functions, the casts, @@, the
functions and operators over both types, ranks and headlines, the
configuration of a row and of the session, a function in FROM, and columns
of both types, written and compared.
Values are compared as text, errors by SQLSTATE.

PostgreSQL classifies characters by its database's locale, so the oracle is a
C.UTF-8 database (the c_utf8_dsn fixture)."""

from __future__ import annotations

import json
import random
import unicodedata

import pytest
from hypothesis import given, note
from hypothesis import strategies as st

import oracle as o
from test_sql_machine import Sides

# Every configuration, with a sentence in its language: its stemmer's endings,
# its stop words and its script.
SENTENCES = {
    "simple": "The Quick brown foxes are JUMPING",
    "arabic": "الكتب الجديدة موجودة في المكتبات الكبيرة",
    "armenian": "Գրքերը գրադարանում են և աշակերտները կարդում են",
    "basque": "Liburuak liburutegietan daude eta ikasleek irakurtzen dituzte",
    "catalan": "Els llibres nous són a les biblioteques de les ciutats",
    "danish": "Bøgerne ligger på bordene i bibliotekerne og læses af børnene",
    "dutch": "De boeken liggen op de tafels en worden door kinderen gelezen",
    "english": "The libraries were happily running their generously organized readings",
    "finnish": "Kirjat ovat kirjastoissa ja lapset lukevat niitä mielellään",
    "french": "Les bibliothèques étaient fermées et les étudiantes lisaient ailleurs",
    "german": "Die Bücher lägen in den Bibliotheken und würden täglich gelesen",
    "greek": "Τα βιβλία βρίσκονται στις βιβλιοθήκες και τα διαβάζουν οι μαθητές",
    "hindi": "किताबें पुस्तकालयों में हैं और बच्चे उन्हें पढ़ते हैं",
    "hungarian": "A könyvek a könyvtárakban vannak és a gyerekek olvassák őket",
    "indonesian": "Buku-buku itu berada di perpustakaan dan dibacakan kepada anak-anak",
    "irish": "Tá na leabhair sna leabharlanna agus léann na páistí iad",
    "italian": "Le biblioteche erano chiuse e gli studenti leggevano altrove",
    "lithuanian": "Knygos yra bibliotekose ir vaikai jas mielai skaito",
    "nepali": "किताबहरू पुस्तकालयहरूमा छन् र बालबालिकाहरूले पढ्छन्",
    "norwegian": "Bøkene ligger på bordene i bibliotekene og leses av barna",
    "portuguese": "As bibliotecas estavam fechadas e os estudantes liam noutros lugares",
    "romanian": "Cărțile sunt în bibliotecile orașelor și copiii le citesc",
    "russian": "Книги лежали на столах в библиотеках, и дети их читали",
    "serbian": "Књиге су у библиотекама и деца их радо читају",
    "spanish": "Las bibliotecas estaban cerradas y los estudiantes leían en otros lugares",
    "swedish": "Böckerna ligger på borden i biblioteken och läses av barnen",
    "tamil": "புத்தகங்கள் நூலகங்களில் உள்ளன மாணவர்கள் படிக்கிறார்கள்",
    "turkish": "Kitaplar kütüphanelerde duruyor ve çocuklar onları okuyorlar",
    "yiddish": "די ביכער זענען אין די ביבליאָטעקן און קינדער לייענען זיי",
}
FUNCTIONS = ["to_tsquery", "plainto_tsquery", "phraseto_tsquery", "websearch_to_tsquery"]

# What the parser tells apart, quotes and escapes, and a query's syntax.
TOKENS = ["fat", "cats", "Running", "the", "of", "naïve", "ÉCLAIRS", "straße", "日本語", "машины", "it’s", "don't", "foo-bar", "x_y",
          "http://a.example.com/x?y=1", "jane@example.com", "example.org", "/usr/local/bin", "1.5e3", "-7", "v1.2.3", "<b>", "&amp;",
          "\\", "'", '"', ":", ":*", ":AB", "&", "|", "!", "-", "or", "(", ")", "<->", "<3>", "😀", "e\u0301", "٣", "\t", "\n"]

# A character PostgreSQL's operating system and the layer both know: assigned
# since Unicode 3.2 (a newer one may be classified differently: *Differences
# from PostgreSQL*).
characters = st.characters(blacklist_categories=("Cs",), blacklist_characters="\x00").filter(
    lambda c: unicodedata.ucd_3_2_0.category(c) != "Cn")
documents = st.lists(st.tuples(st.sampled_from(TOKENS) | st.text(characters, max_size=5),
                               st.sampled_from([" ", " ", " ", "", "-", ".", ",", "/", "_", "@"])),
                     max_size=10).map(lambda pieces: "".join(piece + gap for piece, gap in pieces))

# A query to_tsquery and tsqueryin read, its words any but a backslash's.
words = st.sampled_from(["fat", "cats", "running", "the", "naïve", "日本語", "foo-bar", "two words", "it''s", "x.y"])
queries = st.recursive(
    st.tuples(words, st.sampled_from(["", "", ":*", ":A", ":b*"])).map(lambda w: f"'{w[0]}'{w[1]}"),
    lambda q: st.one_of(q.map(lambda a: f"!({a})"),
                        st.tuples(q, st.sampled_from(["&", "|", "<->", "<2>"]), q).map(lambda t: f"({t[0]}) {t[1]} ({t[2]})")),
    max_leaves=5)


# A tsvector's text: words with positions, some weighted, and some without.
vectors = st.lists(st.tuples(words, st.lists(st.tuples(st.integers(1, 40) | st.just(16383), st.sampled_from(["", "", "A", "B", "C", "D"])), max_size=4)),
                   max_size=6).map(lambda ws: " ".join(f"'{w}'" + (":" if ps else "") + ",".join(f"{p}{x}" for p, x in ps) for w, ps in ws))
weights = st.lists(st.sampled_from(["0", "0.1", "0.25", "0.4", "1", "-1", "1.5", "NULL"]), min_size=3, max_size=5) | st.lists(
    st.floats(0, 1, width=32).map(repr), min_size=4, max_size=4)
options = st.lists(st.sampled_from(["StartSel=<<", "StopSel = \">>\"", "MaxWords=6", "MaxWords=12", "MinWords=1", "MinWords=4", "ShortWord=0", "ShortWord=5",
                                    "HighlightAll=true", "HighlightAll=off", "MaxFragments=1", "MaxFragments=3", "FragmentDelimiter=\" | \"",
                                    "MinWords=9", "MaxWords=x", "Nope=1"]), max_size=5).map(", ".join)
json_values = st.recursive(st.text(characters.filter(lambda c: c.isprintable()), max_size=12) | st.sampled_from(["the fat cats", "Running dogs", 1.5, True, None]),
                           lambda v: st.lists(v, max_size=4) | st.dictionaries(st.sampled_from(["a", "b", "cats"]), v, max_size=3), max_leaves=8)


class Search(Sides):
    def __init__(self, dsn: str):
        self.dsn = dsn
        self.open_sides()

    def search(self, sql: str, params=()) -> None:
        """Both sides, and the SQLSTATE of a refusal exactly: `both` takes a
        42601 for any other refusal of the layer's."""
        layer = self.both(sql, params)
        pg = o.run_pg(self.pg.conn, sql, params) if layer.sqlstate else layer
        assert layer.sqlstate == pg.sqlstate, f"{sql} {params!r}: the layer {layer.detail}, PostgreSQL {pg.detail}"


@pytest.fixture
def sides(c_utf8_dsn):
    s = Search(c_utf8_dsn)
    yield s
    s.teardown()


def quoted(text: str) -> str:
    return o.sql_literal(o.TEXT, text)


def test_the_configurations_are_postgresqls(sides):
    named = sides.pg.conn.execute("SELECT cfgname FROM pg_ts_config WHERE cfgnamespace = 'pg_catalog'::regnamespace").fetchall()
    assert sorted(n for (n,) in named) == sorted(SENTENCES)


@pytest.mark.parametrize("config", SENTENCES)
def test_a_configuration_agrees_with_postgresql(sides, config):
    """Documents in the configuration's language, and each used as a query
    over the others."""
    rng = random.Random(config)
    pieces = SENTENCES[config].split()
    docs = [SENTENCES[config], *(" ".join(rng.choices(pieces, k=rng.randint(1, 5))) for _ in range(20)),
            # A word cut short or run on, as no dictionary has it.
            *(" ".join(w[: rng.randint(1, len(w))] + rng.choice(["", "s", w[-2:]]) for w in rng.choices(pieces, k=4)) for _ in range(20)),
            *(SENTENCES[config].upper(), SENTENCES["english"], SENTENCES["russian"], "", " ")]
    sides.both("CREATE TABLE d (id INTEGER PRIMARY KEY, doc TEXT)")
    for i, doc in enumerate(docs):
        sides.both("INSERT INTO d VALUES ($1, $2)", (i, doc))
    sides.search(f"SELECT id, to_tsvector('{config}', doc) FROM d ORDER BY id")
    for f in FUNCTIONS[1:]:
        sides.search(f"SELECT id, {f}('{config}', doc) FROM d ORDER BY id")
    for query in docs[:12]:
        for f in FUNCTIONS[1:]:
            sides.search(f"SELECT id FROM d WHERE to_tsvector('{config}', doc) @@ {f}('{config}', $1) ORDER BY id", (query,))
        # to_tsquery's operators, and its words quoted.
        operators = iter(rng.choices(["&", "|", "<->", "& !"], k=100))
        query = "".join(f" {next(operators)} {quoted(w)}" if n else quoted(w) for n, w in enumerate(query.split()))
        sides.search(f"SELECT to_tsquery('{config}', $1)", (query,))
        sides.search(f"SELECT id FROM d WHERE to_tsvector('{config}', doc) @@ to_tsquery('{config}', $1) ORDER BY id", (query,))


def test_random_documents_and_queries_agree_with_postgresql(sides):
    """Any document, and any text as each kind of query: as parameters, and
    as constants, which the binder folds."""

    @given(config=st.sampled_from(sorted(SENTENCES)), f=st.sampled_from(FUNCTIONS), doc=documents, query=queries | documents)
    def agree(config, f, doc, query):
        note(repr((config, f, doc, query)))
        sides.search(f"SELECT to_tsvector('{config}', $1)", (doc,))
        sides.search(f"SELECT {f}('{config}', $1)", (query,))
        sides.search(f"SELECT to_tsvector('{config}', $1) @@ {f}('{config}', $2)", (doc, query))
        sides.search(f"SELECT to_tsvector('{config}', {quoted(doc)}) @@ {f}('{config}', {quoted(query)})")

    agree()


def test_random_texts_cast_to_each_type_agree_with_postgresql(sides):
    """tsvectorin and tsqueryin over any text, and @@ of what they read."""

    @given(vector=documents, query=queries | documents)
    def agree(vector, query):
        note(repr((vector, query)))
        sides.search("SELECT $1::tsvector, $1::tsvector::text::tsvector", (vector,))
        sides.search("SELECT $1::tsquery, $1::tsquery::text::tsquery", (query,))
        sides.search("SELECT $1::tsvector @@ $2::tsquery", (vector, query))
        sides.search(f"SELECT {quoted(vector)}::tsvector @@ {quoted(query)}::tsquery")

    agree()


def test_random_calls_of_the_functions_agree_with_postgresql(sides):
    """The functions and operators over both types and their ranks, of any
    values of theirs: as parameters, and as constants, which the binder folds."""

    @given(v=vectors, w=vectors | documents, q=queries, r=queries | documents, weight=st.sampled_from("ABCDabcdx"), ranks=weights,
           method=st.integers(-1, 64), distance=st.integers(-1, 5) | st.sampled_from([16384, 16385]), lexemes=st.lists(words, max_size=3))
    def agree(v, w, q, r, weight, ranks, method, distance, lexemes):
        note(repr((v, w, q, r, weight, ranks, method, distance, lexemes)))
        chosen = "{" + ",".join(f'"{x}"' for x in lexemes) + "}"
        array = "{" + ",".join(ranks) + "}"
        for sql, params in [
            ("SELECT strip($1::tsvector), length($1::tsvector), $1::tsvector || $2::tsvector", (v, w)),
            (f"SELECT setweight($1::tsvector, '{weight}'), setweight($1::tsvector, '{weight}', $2::text[])", (v, chosen)),
            ("SELECT numnode($1::tsquery), querytree($1::tsquery), !! $1::tsquery", (r,)),
            ("SELECT $1::tsquery && $2::tsquery, $1::tsquery || $2::tsquery, $1::tsquery <-> $2::tsquery", (q, r)),
            (f"SELECT tsquery_phrase($1::tsquery, $2::tsquery, {distance})", (q, r)),
            (f"SELECT ts_rank($1::tsvector, $2::tsquery, {method}), ts_rank_cd($1::tsvector, $2::tsquery, {method})", (v, q)),
            (f"SELECT ts_rank('{array}', $1::tsvector, $2::tsquery), ts_rank_cd('{array}', $1::tsvector, $2::tsquery, {method})", (v, q)),
            ("SELECT $1::tsvector || $1::tsvector @@ ($2::tsquery <-> $2::tsquery)", (v, q)),
        ]:
            sides.search(sql, params)
            for i, p in enumerate(params, 1):
                sql = sql.replace(f"${i}", quoted(p))
            sides.search(sql)

    agree()


def test_random_headlines_agree_with_postgresql(sides):
    """ts_headline of any document and query, with its options."""

    @given(config=st.sampled_from(["english", "simple", "russian"]), f=st.sampled_from(FUNCTIONS), query=queries,
           doc=st.lists(documents | st.sampled_from([SENTENCES["english"], SENTENCES["russian"]]), max_size=5).map(" ".join), opts=options)
    def agree(config, f, query, doc, opts):
        note(repr((config, f, query, doc, opts)))
        sides.search(f"SELECT ts_headline('{config}', $1, {f}('{config}', $2))", (doc, query))
        sides.search(f"SELECT ts_headline('{config}', $1, {f}('{config}', $2), $3)", (doc, query, opts))
        sides.search(f"SELECT ts_headline('{config}', {quoted(doc)}, {f}('{config}', {quoted(query)}), {quoted(opts)})")

    agree()


def test_random_jsonb_documents_agree_with_postgresql(sides):
    """to_tsvector of a jsonb value: its strings, in the order PostgreSQL
    stores them, a gap between each two."""

    @given(config=st.sampled_from(["english", "simple"]), value=json_values)
    def agree(config, value):
        text = json.dumps(value)
        note(text)
        sides.search(f"SELECT to_tsvector('{config}', $1::jsonb)", (text,))
        sides.search(f"SELECT to_tsvector('{config}', {quoted(text)}::jsonb)")

    agree()


def test_the_configuration_of_a_row_and_of_the_session_agree_with_postgresql(sides):
    """One read from a column, whose name is any text, and a call's that names
    none, SET between two runs of one prepared statement."""
    names = [*SENTENCES, "pg_catalog.german", "ENGLISH", '"simple"', " danish ", None]
    sides.both("CREATE TABLE d (id INTEGER PRIMARY KEY, lang TEXT, doc TEXT)")
    for i, name in enumerate(names):
        plain = (name or "simple").strip().lower().strip('"').removeprefix("pg_catalog.")
        sides.both("INSERT INTO d VALUES ($1, $2, $3)", (i, name, SENTENCES[plain]), types=(o.INTEGER, o.TEXT, o.TEXT))
    sides.search("SELECT id, to_tsvector(lang::regconfig, doc), plainto_tsquery(lang::regconfig, doc) FROM d ORDER BY id")
    sides.search("SELECT id, ts_headline(lang::regconfig, doc, phraseto_tsquery(lang::regconfig, doc)) FROM d ORDER BY id")
    for bad in ["klingon", "a b", "", "public.english", "English.x", '"English"', "a.b.c", "a.b.c.d"]:
        sides.search("SELECT to_tsvector($1, 'the cats')", (bad,))
        sides.search(f"SELECT to_tsvector({quoted(bad)}::regconfig, 'the cats')")
        sides.both("INSERT INTO d VALUES (1000, $1, 'the cats')", (bad,), types=(o.TEXT,))
        sides.search("SELECT to_tsvector(lang::regconfig, doc) FROM d WHERE id = 1000")
        sides.both("DELETE FROM d WHERE id = 1000")
    if sides.wire is None:
        return
    for config in [*SENTENCES, "pg_catalog.english"]:  # SET is the server's
        for sql, params in [(f"SET default_text_search_config = '{config}'", ()), ("SHOW default_text_search_config", ()),
                            ("SELECT id, to_tsvector(doc), doc @@ 'cats' FROM d ORDER BY id", ()),
                            ("SELECT to_tsvector('the cats'), websearch_to_tsquery($1), ts_headline('the cats', to_tsquery('cat'))", ("the cats",))]:
            wire, pg = o.run_wire(sides.wire, sql, params), o.run_pg(sides.pg.conn, sql, params)
            assert (wire.sqlstate, wire.rows) == (pg.sqlstate, pg.rows), f"{config}: {sql}"


def test_a_function_in_from_agrees_with_postgresql(sides):
    """A query, a document or any value beside each row, read everywhere a
    column is, over random searches of a table."""
    rng = random.Random(934)
    sides.both("CREATE TABLE d (id BIGINT PRIMARY KEY, n BIGINT, title VARCHAR(80), body TEXT)")
    for i in range(40):
        title, body = (None if rng.random() < 0.15 else " ".join(rng.choices(TOKENS[:20], k=rng.randint(0, 6)))[:80] for _ in range(2))
        sides.both("INSERT INTO d VALUES ($1, $2, $3, $4)", (i, i % 5, title, body), types=(o.BIGINT, o.BIGINT, o.varchar(80), o.TEXT))

    @given(query=queries | documents, f=st.sampled_from(FUNCTIONS), shape=st.sampled_from([
        "SELECT id, ts_rank_cd(to_tsvector(body), q) AS rank FROM d, {q} q WHERE q @@ to_tsvector(body) ORDER BY rank DESC, id LIMIT 7",
        "SELECT q, id FROM {q} AS q, d WHERE to_tsvector(title) @@ q.q ORDER BY 2",
        "SELECT * FROM d, {q} AS q(word) WHERE to_tsvector(title) @@ word ORDER BY id DESC",
        "SELECT q.*, d.n FROM d JOIN {q} q ON to_tsvector(body) @@ q ORDER BY id",
        "SELECT id, ts_headline(body, q, 'MinWords=1, MaxWords=5'), length(v), v FROM d, to_tsvector(body) v, {q} q WHERE v @@ q ORDER BY id",
        "SELECT id, ts_rank(v.v || w, q) FROM d CROSS JOIN LATERAL to_tsvector('english', title) v CROSS JOIN LATERAL setweight(to_tsvector(body), 'B') w(w), "
        "{q} q WHERE numnode(q) > 0 ORDER BY id",
        "SELECT a.id, b.id FROM d a, d b, {q} q WHERE a.n = b.id AND to_tsvector(a.body) @@ q AND NOT to_tsvector(b.body) @@ q ORDER BY 1, 2",
        "SELECT a.id, b.n FROM d a JOIN {q} q ON to_tsvector(a.body) @@ q LEFT JOIN d b ON b.id = a.id + 20 AND to_tsvector(b.title) @@ q ORDER BY 1",
        "SELECT n, count(*) FROM d, {q} q WHERE to_tsvector(body) @@ q GROUP BY n HAVING count(*) > 1 ORDER BY n",
        "SELECT id FROM d WHERE id IN (SELECT e.id + 1 FROM d e, {q} q WHERE to_tsvector(e.body) @@ q) ORDER BY id",
        "SELECT id FROM d, {q} q WHERE EXISTS (SELECT 1 FROM d e WHERE e.id = d.n AND to_tsvector(e.body) @@ q) ORDER BY id",
        "SELECT id FROM d, {q} q WHERE to_tsvector(body) @@ q UNION ALL SELECT n FROM d, {q} z WHERE to_tsvector(title) @@ z ORDER BY 1",
        "SELECT q, numnode, length FROM {q} q, numnode(q), length(querytree(q))"]))
    def agree(query, f, shape):
        note(repr((shape, f, query)))
        sides.search(shape.replace("{q}", f"{f}('english', $1)"), (query,))
        sides.search(shape.replace("{q}", f"{f}({quoted(query)})"))

    agree()


def test_random_writes_of_stored_search_values_agree_with_postgresql(sides):
    """Columns of both types and one generated from a text, under random
    writes; and what compares their values. A tsquery that compares holds no
    weight or prefix, which PostgreSQL's = does not read
    (docs/text_search_design.md, *Differences from PostgreSQL*)."""
    sides.both("CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT, v tsvector, q tsquery, p tsquery NOT NULL DEFAULT 'none', "
               "w tsvector GENERATED ALWAYS AS (to_tsvector('english', coalesce(body, ''))) STORED)")
    ids = st.integers(1, 15)
    plain = st.lists(words, min_size=1, max_size=3).map(lambda ws: " & ".join(f"'{w}'" for w in ws))
    writes = st.one_of(
        st.tuples(st.just("INSERT INTO d VALUES ({}, $1, $2, $3, $4) ON CONFLICT (id) DO UPDATE SET body = EXCLUDED.body, v = EXCLUDED.v, "
                          "q = EXCLUDED.q, p = EXCLUDED.p"), ids, st.none() | documents, st.none() | vectors, st.none() | queries, plain),
        st.tuples(st.just("INSERT INTO d (id, body, v) VALUES ({}, $1, setweight(to_tsvector('simple', $1), 'B')) ON CONFLICT DO NOTHING"), ids, documents),
        st.tuples(st.sampled_from([
            "UPDATE d SET v = v || w WHERE id = {} AND length(v) < 60",
            "UPDATE d SET v = w, p = p || 'x'::tsquery WHERE id > {} AND numnode(p) < 9",
            "UPDATE d SET q = !! q, v = strip(v) WHERE id = {}",
            "UPDATE d SET body = body || ' cats' WHERE id = {} AND length(body) < 200",
            "UPDATE d SET v = NULL WHERE v = w AND id < {}",
            "INSERT INTO d (id, body, v, q) SELECT id + 100, body, w, p FROM d WHERE id <= {} AND w IS NOT NULL ON CONFLICT DO NOTHING",
            "DELETE FROM d WHERE id = {}"]), ids))

    def unordered(sql):
        layer, pg = sides.layer(sql), o.run_pg(sides.pg.conn, sql)
        assert (layer.error, sorted(map(repr, layer.rows))) == (pg.error, sorted(map(repr, pg.rows))), f"{sql}: the layer {layer.detail}"

    @given(batch=st.lists(writes, min_size=1, max_size=5), search=queries, vector=vectors)
    def agree(batch, search, vector):
        for sql, k, *params in batch:
            sides.both(sql.format(k), tuple(params), types=(o.TEXT,) * len(params))
        sides.search("SELECT * FROM d ORDER BY id")
        sides.search("SELECT id FROM d WHERE v @@ $1::tsquery OR w @@ q ORDER BY id", (search,))
        sides.search("SELECT id, ts_rank(w, p), numnode(q) FROM d WHERE v = $1::tsvector OR v <> w ORDER BY id", (vector,))
        sides.search("SELECT v, count(*), min(id), count(DISTINCT p) FROM d GROUP BY v ORDER BY min(id)")
        sides.search("SELECT count(DISTINCT v), count(DISTINCT w), count(DISTINCT p), count(q) FROM d")
        sides.search("SELECT a.id, b.id FROM d a JOIN d b ON a.v = b.w AND a.id <> b.id ORDER BY 1, 2")
        sides.search("SELECT id, nullif(v, w), CASE p WHEN 'none' THEN id END, coalesce(v, w) FROM d WHERE p IN ('none', '''fat''') ORDER BY id")
        for sql in ("SELECT DISTINCT v FROM d", "SELECT DISTINCT p, w IS NULL FROM d", "SELECT v FROM d UNION SELECT w FROM d",
                    "SELECT v FROM d INTERSECT SELECT w FROM d", "SELECT w FROM d EXCEPT ALL SELECT v FROM d"):
            unordered(sql)

    agree()


def test_random_searches_of_a_table_agree_with_postgresql(sides):
    """A search as one predicate of several, over rows with NULLs, in every
    plan the search costs."""
    rng = random.Random(933)
    sides.both("CREATE TABLE d (id BIGINT PRIMARY KEY, n INTEGER, title VARCHAR(80), body TEXT)")
    sides.both("CREATE INDEX d_n ON d (n)")

    def text(k: int) -> str | None:
        return None if rng.random() < 0.15 else " ".join(rng.choices(TOKENS[:20], k=rng.randint(0, k)))[:80]

    for i in range(60):
        sides.both("INSERT INTO d VALUES ($1, $2, $3, $4)", (i, i % 7, text(3), text(8)), types=(o.BIGINT, o.INTEGER, o.varchar(80), o.TEXT))

    @given(config=st.sampled_from(["english", "simple", "russian", "german"]), f=st.sampled_from(FUNCTIONS), query=queries,
           where=st.sampled_from(["to_tsvector('{c}', body) @@ {q}",
                                  "NOT to_tsvector('{c}', title) @@ {q}",
                                  "n = 3 AND to_tsvector('{c}', body) @@ {q}",
                                  "to_tsvector('{c}', title) @@ {q} OR to_tsvector('{c}', translate(body, './-', '   ')) @@ {q}",
                                  "to_tsvector('{c}', coalesce(title, '') || ' ' || coalesce(body, '')) @@ {q} AND id > 20",
                                  "(n < 2 OR to_tsvector('{c}', body) @@ {q}) AND title IS NOT NULL",
                                  "body @@ title OR body @@ {q}"]),
           tail=st.sampled_from([" ORDER BY id", " ORDER BY n DESC, id LIMIT 5"]))
    def agree(config, f, query, where, tail):
        sql = f"SELECT id FROM d WHERE {where.format(c=config, q=f"{f}('{config}', $1)")}"
        note(f"{sql}{tail} {query!r}")
        sides.search(sql + tail, (query,))
        sides.search(sql.replace("$1", quoted(query)) + tail)
        full = o.run_pg(sides.pg.conn, sql, (query,))
        if full.error is None:
            sides.alternatives_agree(sql, (query,), (o.TEXT,), full.rows, None, None)

    agree()
