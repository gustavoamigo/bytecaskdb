CREATE TABLE doc (id BIGINT PRIMARY KEY, title TEXT, body TEXT, n INTEGER, twice BIGINT GENERATED ALWAYS AS (n * 2) STORED NOT NULL, words TSVECTOR GENERATED ALWAYS AS (to_tsvector('english', coalesce(title, '') || ' ' || coalesce(body, ''))) STORED);
CREATE UNIQUE INDEX doc_twice ON doc (twice);
