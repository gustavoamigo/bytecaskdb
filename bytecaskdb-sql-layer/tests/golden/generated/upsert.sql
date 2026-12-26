INSERT INTO doc (id, title, body, n) VALUES ($1, $2, $3, $4) ON CONFLICT (id) DO UPDATE SET title = EXCLUDED.title, body = doc.body, n = EXCLUDED.twice, twice = DEFAULT
