INSERT INTO doc (id, title, n) SELECT id + 1000, body, n FROM doc WHERE id < $1
