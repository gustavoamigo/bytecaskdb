# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
"""Text search against PostgreSQL (docs/text_search_design.md, *Tests*): each
of the 29 configurations over documents in its language, and random documents
and queries, with to_tsvector, the four query functions, the casts and @@.
Values are compared as text, errors by SQLSTATE.

PostgreSQL classifies characters by its database's locale, so the oracle is a
C.UTF-8 database (the c_utf8_dsn fixture)."""

from __future__ import annotations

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
