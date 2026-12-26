INSERT INTO doc (id, title, n) VALUES ($1, lower($2) || '!', length($2) + 1)
