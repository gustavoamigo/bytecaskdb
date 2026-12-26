# Text search

Status: **stage 4 of 7 built**: searches over a table scan, ranked and
shown, in a configuration named as they run, of documents made as they are
read or stored in a column. The design was
approved by the owner on 2026-12-25 (#933), then widened at their request
from Mattermost's searches to PostgreSQL applications in general; the index
is as approved. *Stages* says which PR builds what.

PostgreSQL 17's full-text search in the SQL layer, with PostgreSQL's results,
and one kind of search index behind `CREATE INDEX … USING gin`. Three
decisions of the owner frame it:

- **PostgreSQL decides the semantics** (2026-12-07): its parser, stemmers
  and `tsquery` code are used, not another engine's.
- **One index design, built once** (2026-12-25): no first version to be
  replaced later. The layout below was chosen among five: three measured on
  the engine with 10 million chat posts, one refused for the conflicts it
  caused in a smaller test, one ruled out (*Why this layout*).
- **Any PostgreSQL application** (2026-12-25), not only Mattermost.

## What applications use

| Who | What they send |
|---|---|
| PostgreSQL's manual, chapter 12 | `to_tsvector('english', body)` in a query and in an index; a column `GENERATED ALWAYS AS (to_tsvector(…)) STORED` with a GIN index on it; the configuration in a column of the table; `ts_rank`, `ts_rank_cd` and `ts_headline`, often over `FROM t, to_tsquery(…) query` |
| Django 5.2, `contrib.postgres.search` | By default `to_tsvector(…) @@ plainto_tsquery(…)`, with no configuration. On request: a configuration, constant or in a column; phrase, web and raw queries; `setweight` and `\|\|`; `ts_rank` and `ts_rank_cd` with weights and normalization; `ts_headline`; a `tsvector` column; a GIN index over an expression |
| Rails, `pg_search` | By default `to_tsvector('simple', …) @@ (to_tsquery('simple', …) && …)`, one `to_tsquery` a word, ordered by `ts_rank`. On request: prefixes, negation, `\|\|`; `setweight`; `ts_headline`; a `tsvector` column |
| Mattermost, `master` on 2026-12-25 (#889) | `to_tsvector` of an expression `@@ to_tsquery`, and nothing else |

- **Filling a stored column** is left to a trigger in Django's and
  `pg_search`'s documentation. The layer has no triggers. A generated column
  does the same work.
- **`unaccent` and `pg_trgm`** are options in both. They are extensions, not
  part of text search, and stay out (*Refused*).
- `pg_search` also wraps each search in a subquery in `FROM`, which the layer
  refuses today, whatever it holds. That is work of its own.

### Mattermost's searches, which set the performance target

Posts and files search so:

```sql
WHERE to_tsvector('english', Message) @@ to_tsquery('english', $1)
ORDER BY CreateAt DESC LIMIT 100
```

- The primary keys are random 26-character ids, so row-key order says
  nothing about age.
- File search joins three such predicates with `OR`.
- Channel search joins it to a `LIKE '%…%'` with `OR`, or takes the `UNION`
  of the two, and orders by name. The `OR` scans the table, with an index or
  without.
- An excluded phrase, `-"bar baz"`, becomes `& !(bar <-> baz)`.
- Its GIN indexes are over expressions: `name || ' ' || displayname || …`
  and `translate(name, '.,-', '   ')`, besides plain columns. Two more are
  `jsonb_path_ops` indexes, which are out of scope here.

## Types, functions and operators

| Built | Form | PR |
|---|---|---|
| Types | `tsvector` (OID 3614) and `tsquery` (OID 3615), as the type of an expression, a parameter and a result, in text and binary form | 2 |
| Functions | `to_tsvector`, `to_tsquery`, `plainto_tsquery`, `phraseto_tsquery`, `websearch_to_tsquery`, each `([config,] text)` | 2 |
| Matching | `tsvector @@ tsquery`, `tsquery @@ tsvector`, `text @@ tsquery`, `text @@ text` | 2 |
| Casts | `text` to and from both types, with PostgreSQL's input grammar | 2 |
| In a `tsquery` | `& \| !`, `<->`, `<N>`, `:*`, weights `:A` to `:D`, parentheses | 2 |
| Configurations | All 29 that PostgreSQL installs: `simple` and 28 languages, named by a constant, qualified by `pg_catalog` or not, with or without a cast to `regconfig` | 2 |
| Text | `translate(text, text, text)` | 2 |
| Ranking | `ts_rank`, `ts_rank_cd`, with weights and normalization | 3 |
| Highlighting | `ts_headline` of `text`, with its options | 3 |
| Building a `tsvector` | `setweight`, `tsvector \|\| tsvector`, `strip`, `length`, `to_tsvector(jsonb)` | 3 |
| Building a `tsquery` | `&&`, `\|\|`, `!!`, `<->`, `tsquery_phrase`, `numnode`, `querytree` | 3 |
| The configuration at run time | from a parameter, from a column (`lang::regconfig`), or from `default_text_search_config`, which `SET` changes | 3 |
| A query in `FROM` | `FROM t, to_tsquery(…) query`: any function of one value, whose arguments may read the items before it (`frontend_design.md`, *A function in FROM*) | 3 |
| Stored | columns of both types, `=`, `<>`, `IN`, `DISTINCT`, `GROUP BY`, joins and set operations of them, and generated columns (*Values and stored columns*) | 4 |

- **The form without a configuration** reads `default_text_search_config` as
  it runs: a server session's setting (`server_design.md`), or
  `ExecutionOptions::text_search_config`; `pg_catalog.english` unless set.
  A plan takes it as it takes the time, as a hidden parameter each run fills,
  so one plan serves every setting. PostgreSQL calls these forms stable, not
  immutable, and takes no index of one.
- **A configuration that is not a constant** is read as `regconfig`'s input
  reads a name: a parameter's as the statement begins, whether or not a row
  needs it, and a column's at each row that calls the function.
- A configuration PostgreSQL does not install is 42704, as there.
- **Constants are folded.** A call whose arguments are all constants, its
  configuration too, is computed as the statement is compiled.
- **Ranks** are `REAL`s, computed in single precision by PostgreSQL's code.
- The errors are PostgreSQL's: 42601 for a malformed `tsquery`, 22023 for a
  phrase distance over 16,384, a weight that is none, a rank's weight past 1
  or an unknown headline option, 2202E for fewer than four weights, 54000 for
  a query or a word past its size
  limits or a document over 1 MB of lexemes. Its NOTICEs (a
  query of only stop words, a word too long to be indexed) are the
  statement's: `Rows::notices`, and a cursor's `describe` and `fetch`.

### Values and stored columns

- **A value's bytes** are PostgreSQL's own for the type, without the length
  header, in a plan and in a row alike. `@@` and `ts_rank` read them
  where they lie, and PostgreSQL keeps the format from one release to the
  next. They are a little-endian host's; the analyzer does not compile on
  another. Bytes read back from a file are checked first (`pg_ts_is_vector`,
  `pg_ts_is_query`): PostgreSQL's code trusts them, so a damaged row is an
  error before it is read.
- **Outside a plan** a value is a text. A result is its output function's. A
  constant or a parameter is held as one that always reads back to the same
  value (`PG_TS_EXACT`), whatever form the client sent: PostgreSQL's text of
  a `tsquery` leaves out the parentheses of `a | (b | c)`. A result column
  the client reads in binary is its send function's bytes instead, made from
  the value while the statement runs, within its memory, its deadline and its
  cancel (`ExecutionOptions::result_formats`).
- **A column** of either type takes a value of that type, a literal or a
  parameter, and a `DEFAULT`. It can't be a key, `UNIQUE` or a part of an
  ordinary index.
- **Equal values have equal bytes,** so `=`, a hash and a sort that groups
  read the bytes alone. For a `tsvector` that is PostgreSQL's equality. Its
  equality of `tsquery` values leaves out each word's weights and prefix
  mark (*Differences from PostgreSQL*).
- **Generated columns** (`catalog_design.md`, *Generated columns*):
  `GENERATED ALWAYS AS (expr) STORED`, for a column of any type and any
  expression PostgreSQL calls immutable. A search must name its
  configuration: the forms without one are stable, so 42P17.
- **Lexemes in a column stay as written.** A new analyzer version does not
  change them, as an upgrade of PostgreSQL does not. A generated column's
  row takes the new words when a statement next writes a column its
  expression reads. An index on the column holds what the column holds, so
  the two agree.

### Refused

Each function, operator and type of search index here is 0A000. None needs
a change to the index.

| Refused | Why |
|---|---|
| `CREATE TEXT SEARCH …`: own configurations, dictionaries (synonyms, thesaurus, Ispell) and parsers; `unaccent` | They read files on the server or are extensions, and the lexemes of an index would then depend on them |
| Triggers, `tsvector_update_trigger` among them | The layer has none. A generated column does it |
| `USING gist`; `USING gin` over several columns, `jsonb`, `text[]` or trigrams (`pg_trgm`) | Other kinds of index. The layout has room for the last three and for several columns (*Later needs*) |
| `ORDER BY`, `<` and the like of the two types | PostgreSQL's order of them means nothing to a reader. `MIN` and `MAX` are 42883, as there |
| A key, `UNIQUE` or an ordinary index of a column of them | For the same reason |
| A domain over either type, a procedure's argument or variable of one, an array of them (`array_agg`) | Not built |
| `ts_rank`'s weights from a column | An array of `REAL` is no type of the layer. A constant or a parameter gives them |
| `ts_rewrite`, `ts_stat`, `ts_delete`, `ts_filter`, `unnest(tsvector)`, `array_to_tsvector`, `tsvector_to_array`, `jsonb_to_tsvector`, `ts_headline(jsonb)`, `@>` of queries | Rare, and `ts_rewrite` and `ts_stat` run a query given as text |
| `ts_debug`, `ts_parse`, `ts_lexize`, `ts_token_type` | For testing a configuration, and there is none to write |
| A column of type `regconfig` | A `text` column cast to it does, but not in an index, as in PostgreSQL |

## The analyzer: PostgreSQL's own code

The analyzer is the code that turns text into lexemes, and what ranks and
shows them. It is PostgreSQL 17's C files, compiled as they are but for four
places, because PostgreSQL runs one session in a process, and the layer many
(`xmake.lua`, which fails where a file no longer has one of them):

- a static scratch array of `tsrank.c` is each thread's own;
- one loop of `ts_rank` and one of `ts_headline`, which PostgreSQL finishes
  whatever its timeout is, can be stopped (*Cancellation* below);
- a query of over 1 MB whose stop words are dropped is 54000. PostgreSQL
  writes past the end of a buffer there, and one of its processes ends.

| Files | What |
|---|---|
| `tsearch/wparser_def.c`, `ts_parse.c`, `to_tsany.c`, `ts_locale.c`, and `wparser.c` for `ts_headline` | the parser, and the functions over it |
| `utils/adt/tsvector.c`, `tsvector_parser.c`, `tsvector_op.c` | `tsvector`, `@@` |
| `utils/adt/tsquery.c`, `tsquery_util.c`, `tsquery_cleanup.c`, and `tsquery_op.c` for the operators | `tsquery` |
| `utils/adt/tsrank.c` | ranking |
| `utils/hash/pg_crc.c`, `port/qsort_arg.c` | what those call |
| `snowball/libstemmer/stem_UTF_8_*.c`, `api.c`, `utilities.c`, `snowball/stopwords/*.stop` | the 28 stemmers (BSD-3-Clause), 360 KB of code together, and the 15 lists of stop words |
| `common/unicode_category.c`, `unicode_case.c`, and the width tables of `common/wchar.c` | character classes, case and width |

- **Fetched, not vendored,** as libpg_query is: an xmake package pinned to
  the 17.12 release and its checksum. All but the stemmers is under the
  PostgreSQL licence.
- **The version is the proof machine's PostgreSQL, to the minor:** 17.7
  drops a 2,047-byte word that 17.12 keeps. CI's image is `postgres:17.12`,
  and the two are raised together.
- **The runtime is libpg_query's.** It already carries `palloc`, `ereport`
  and most encoding functions. `tsearch/`, about 1,200 lines of C of ours,
  supplies the rest: calling one function from another, `text` values,
  arrays, the
  binary forms' reads and writes, character classes, and the dictionaries and
  configurations, which PostgreSQL reads from its catalog, as constant tables
  and functions.
- **One module, `sql/tsearch.cppm`,** is the only importer of it. An error
  raised inside comes out as a value holding its SQLSTATE and message; no
  `longjmp` crosses a C++ frame.
- **A checked stack.** libpg_query's `check_stack_depth` never fires, and
  50,000 nested parentheses would crash. The files are compiled with a check
  of ours: past 1 MB of stack, or what a smaller thread has to spare, 54001,
  PostgreSQL's code.
- **Cancellation.** The parser is quadratic on some inputs, in PostgreSQL
  too: 16,000 characters of repeated `a_` take about 2 s. It asks for
  interrupts as it goes (`CHECK_FOR_INTERRUPTS`), which libpg_query
  ignores; ours asks the running statement whether it was cancelled or its
  time is up. So does every allocation. Two loops do neither, and take
  seconds: `ts_rank` over a query of many prefixes, and `ts_headline` given a
  `MaxFragments` of millions. A line in each asks too. A constant is analyzed
  as its statement is compiled, so compiling ends the same way.
- **Memory.** What the analyzer allocates counts towards the statement's
  budget while it runs: at the default 64 MB, about 4 MB of text in one
  document. `ts_rank_cd` takes 32 KB for each word and operator of its query,
  so one of about 1,000 words is past it.
- **A query is not parsed at every row.** A plan keeps the last few texts it
  made a query from, so `to_tsquery('english', $1)` is parsed once. A
  document is analyzed at each row, and at each place of the statement that
  calls `to_tsvector` for it. A search that ranks what it finds analyzes the
  rows it finds once more for the rank, as PostgreSQL does, and once more to
  sort by it where there is no `LIMIT`. A stored column (stage 4) is analyzed
  once, as it is written.

The library was compared with PostgreSQL 17.12 on 178,000 inputs, 86,000 of
them over the 29 configurations, with no difference.

### Characters: `C.UTF-8`

The parser classifies and lowers characters by the database's locale. Text
search behaves as a PostgreSQL database with `LC_CTYPE = C.UTF-8`; nothing
else in the layer changes.

| Text | `C` | `C.UTF-8` |
|---|---|---|
| `“quoted” words` | `'“quoted”' 'word'` | `'quot' 'word'` |
| `it’s Bob’s` | `'it’' 'bob’'` | `'bob'` |
| `CAFÉ` | `'cafÉ'` | `'café'` |

Phones type curly quotes by default, so under `C` a search for `bob` would
miss the second text. The classes and case mappings are PostgreSQL's own
Unicode 15.1 tables, compiled in, with glibc's rule that a decimal digit
outside ASCII is a letter (without it, numbers in Arabic or Devanagari
digits give no lexeme), and a list of the 37 other characters where glibc's
`C.UTF-8` differs. **The operating system's locale is never asked:**
the same text gives the same lexemes on every host, which the index
depends on.

### The analyzer version

A `u32` constant, raised by any change that gives some text other lexemes, or
other documents that can't be indexed: a new PostgreSQL release, new Unicode
tables, a fix, another limit. An index built by another
version is rebuilt (*Building*).

## Search indexes: what is stored

`CREATE INDEX name ON t USING gin (expr)` makes a **search index**. `expr` is
a column of type `tsvector`, or any expression of that type PostgreSQL calls
immutable: `to_tsvector('english', title || ' ' || body)`, or `setweight(…) ||
setweight(…)`. The index holds a set of *entries*, one per item and row: here
an item is a lexeme of the row's `tsvector`. The row is the truth; the index
only says where to look. From here on nothing depends on which `expr` it is.

### The catalog record

A search index's entry in its table's record has no parts. After its
predicate, which may then be empty, it holds:

```
u8 access_method            ; 1: search index
u16 n { blob expression, u8 operator_class }   ; n = 1; class 1: tsvector_ops
```

The expression is its text, configuration included, bound again by each
statement, as a predicate or a `CHECK` is (`catalog_design.md`, *Partial
indexes*). A build from before it refuses the record.

In memory a table keeps its search indexes in a list of their own. Code that
walks `Table::indexes` derives entries and access paths from an index's
parts, and one without parts would write the primary key as its entry. Names,
`DROP` and row maintenance look at both lists. A search index takes no bit
of the partial-index mask: its predicate is the item function's to evaluate.

### Keys and values

Under the index's prefix, `03 <index_id>`:

| Key | Value |
|---|---|
| `00 <id:8>` | A **pending record**: `u8` format 1, row key, then the items whose entries may have changed |
| `01 <level:1> <entry>` | A **page**: `u8` format 1, then sorted entries from `<entry>` on |
| `02` | The **state record**: `u8` format 1, `u8` state (building or ready), `u32` analyzer version, and while building the next row key to read and the last. None means building, from the start |

- An **entry** is the item, encoded as a text key part (`types_design.md`,
  *Key encoding*), then the row's primary-key parts as its row key has them.
  Entries therefore sort by item, then in the table's key order.
- A **page** holds about 64 KB of entries. Each is `varint shared, varint
  (rest << 1 | present), rest`: the bytes it shares with the entry before
  it, and whether it is present or **removed**.
- **Levels.** Pages sit in levels 1 to 8. In one level they cover disjoint
  ranges. Level 8, the bottom, holds the bulk and no removed entry. Where two
  levels hold the same entry, the lower number is newer and wins.
- All lengths in values are varints. Page size, the ratio between levels and
  every other number in *The background pass* are policy, written in no byte.

**The rule everything rests on:** for an entry that no pending record names,
the newest level that holds it says whether it is present, and it is absent
if none does. For one a pending record names, the row says.

## Writing a row

`bc_insert`, the upserts, `bc_update`, `bc_delete`, `bc_del_range` and a
foreign key's cascade add, per search index, **one pending record** to the
row's own batch, next to the ordinary index entries they already write. It
names the items the old row has and the new one lacks, and the reverse.

- **It never says added or removed.** Two transactions may commit their
  pending records in the opposite order of their ids, so an order taken from
  the ids would be wrong. The record says only "ask the row".
- **Ids** come from an in-memory counter per index. It is seeded from the
  greatest stored one when the database opens, before the pass can delete a
  record; at the first insert, as `LiveCatalog::next_row_id` is, would be too
  late, and an id that an open snapshot still holds would be used again. The
  put is guarded absent. No two transactions write the same key, so an index
  write never causes a 40001.
- **An update that changes no item writes nothing.** One that changes no
  column the expression or predicate reads, nor the key, does not compute
  the items. One that moves the primary key writes two records: every item
  under the old key, every item under the new.
- **A new row that can't be indexed is refused here:** a document past
  PostgreSQL's limit or an entry that would not fit in an engine key
  (54000), or an error in the expression. **An old one counts as having no
  items**, since no page can hold any, so it can be deleted or repaired.
- **At `SERIALIZABLE`** a transaction whose other writes cancel out (a row
  inserted and deleted again) drops its pending records and their guards with
  them, and stays a reader.

**Who computes the items.** The runtime computes a `lower(col)` index part
itself. Any other expression takes generated code, but deletes and cascades
run in the runtime, with no plan at hand. So each search index has an **item
function**: C generated from its expression and predicate, which takes a row
and returns its items, none for a row outside the predicate. Writes, the
background pass, a build and a search's pending rows all call that one
function, so they can't disagree.

- **It runs on a context of its own**, not the caller's: a `DELETE … WHERE id
  = $1` declares neither the indexed column nor the expression's constants,
  and a cascade's child table is not in the plan at all. Its arena is reset
  after each row. Its cancel flag and deadline are the caller's.
- **It has a memory limit of its own for one row**, the same for writers,
  folds and builds, and outside the caller's budget. A row that passes it
  can't be indexed. With the caller's budget, a row that one writer could
  insert would stop every fold with a smaller one.
- **It tells three outcomes apart:** items, a row that can't be indexed and
  why, and any other failure (a cancel, no memory left). The SQLSTATE does
  not: 54000 is both an over-long document and a spent budget.
- **`Database` compiles it on first use**, reached through a hook beside the
  live catalog, and keeps it on the `Catalog` object, a transaction's private
  one included. It is never looked up by version number, which two open
  transactions may share.
- **It evaluates only what PostgreSQL calls immutable:** `to_tsvector`
  without a configuration is 42P17 in an index, as there.

## The background pass

One thread, owned by `Database` as the `AtInterval` flusher is, turns pending
records into pages. It starts with the first search index, and nothing else
writes pages, so its batches never conflict with each other. A search is
right whenever it runs; only its speed depends on it.

1. **Fold.** Take the catalog and a snapshot together (`LiveCatalog::pin`)
   and read up to 20,000 pending records or 8 MB of them. For each, run the
   item function on the row as the snapshot has it: an item it has is
   present, one it lacks, or a missing row, is removed. Merge the sorted
   entries into the topmost level that holds a page, or into the wanted top
   if that is higher. Never below an existing page: older entries would win.
2. **Delete the pending records read**, after the last page batch.
3. **Settle.** A level over its size moves pages down, one at a time, round
   robin. Only the lower pages a moved entry falls in are rewritten. Removed
   entries are dropped at the bottom.

**Levels wanted, and their sizes.** A bottom of 64 pages or fewer is the only
level. Level 7 is added above that, level 6 above 512, and so on by eights. A
level no longer wanted is emptied. A level holds at most an eighth of the
pages of the next, but the topmost may hold 64, or an eighth of the bottom if
that is less.

**When.** At 5,000 pending records or 2 MB of them, or 30 s after the oldest
was seen. At open it runs once for every search index, to finish a *Settle*
that was cut short.

**Bounds.** A batch is cut at about 1 MB, and what is left of a source page
is put back under its new first entry in the same batch. A page under a
quarter full is joined with its neighbour. The upper levels are small, so
dead entries are a bounded share of the index, and one whose rows are all
deleted shrinks to its state record.

**Conflicts.** Every batch guards the table's catalog record unchanged, so a
DDL of the table makes it take a new catalog and start again. A user's
transaction never guards a key the pass writes, at `SERIALIZABLE` either
(*Searching*), and writes no page, nor any state record but that of an index
it creates, which the pass can't know yet. So the pass never makes one retry.

**Crashes.** The batches are not synced. The data file keeps a prefix of
them, and pending records are deleted last, so a crash loses at most work
that the pass repeats with the same result. There is no recovery step.

**Pending records are deleted one by one,** not by range. A range delete
would save 33 bytes a record, but in the trial 10,000 of them made
reopening the database take 20 to 48 s instead of under 1 s.

**Vacuum.** Rewritten pages are dead bytes that vacuum reclaims, about 9 KB
per post in the trial. An embedded host that never calls
`Database::vacuum` grows by that much; the Python module gains the call.

**Overload.** If writes outrun the pass, pending records pile up and every
search reads them all. Writers are never slowed or blocked. The numbers are
in *Limits*.

**Failures.** An error is logged, and the pass goes on to the next index and
tries again after 30 s, so one index does not stop the others. The thread
ends on a degraded engine, as the flusher does.

**Stopping.** `close()` sets a flag that the pass reads before each row and
each batch, and that the analyzer's interrupt check reads inside one. A
step that has not committed is abandoned. On a follower the pass does not
run: the leader's pages arrive as any other write.

## Building

`CREATE INDEX` commits the index's catalog record and a state record
*building* in one batch, at once, whatever the table's size. The commit
conflicts with open writers of the table as any DDL does, so every later
writer adds pending records. Then the pass:

1. deletes the index's pages;
2. reads the table in row-key order, a step at a time, each at a fresh
   snapshot, and folds its rows as above. Each step saves the next row key in
   the state record, so a crash resumes there. The scan ends at the greatest
   row key of its first snapshot, saved too: any later row has a pending
   record, and inserts at the end of the table could keep a scan from
   catching up;
3. writes the state *ready*.

Between steps it folds pending records as usual. A row changed behind the
scan has one, so no write is lost and none waits. A step is bounded as a
fold is.

- **In autocommit** the statement returns when the index is ready. If it is
  cancelled, or its build fails or meets a row that can't be indexed, it
  drops the index with a DDL of its own, by id, and reports the error. A DDL
  is refused while another is in progress, so the drop is tried again until
  the index is gone. The wait also ends, with an error, when another session
  drops the index or its table, and when `close()` begins or the engine is
  degraded; in those two the index stays, still building.
- **In a transaction block** the build starts after `COMMIT`, which doesn't
  wait.
- **A row that can't be indexed**, met by a build no statement waits for,
  is logged and the build waits there: it tries that row again every 30 s,
  and goes on once the row is changed or deleted. Nothing is dropped behind
  the user's back.
- **On an empty table** the index is *ready* at once, in the DDL's batch,
  which then guards the table's row range unchanged, as a backfill does
  today. Without the guard, a row committed since the DDL's snapshot would be
  in no page and no pending record.
- **Until it is ready, searches scan the table**, with the same rows. No plan
  is recompiled when it becomes ready.
- **A different analyzer version** in the state record means that the index is
  rebuilt. At open, before it takes a write, `Database` replaces the record
  with *building*, its own version and no next key, so that an older build
  opened later never reads the old *ready* over a half-rebuilt index. A
  follower, which can't write, scans the table instead. The version is not in
  the catalog, so a rebuild is no DDL and conflicts with nobody. Step 1 is
  what removes the old version's entries, which no pending record would name.

**DROP INDEX, DROP TABLE** remove the catalog record and leave the entries,
since a range delete in the DDL's batch would conflict with the pass. The
pass deletes the ranges of dropped search indexes afterwards. At open,
`Database` looks for index ids under `03` that the catalog lacks, one seek
per index, and starts the pass for them. The catalog and the snapshot are
taken together, or an index just created could pass for a dropped one. Ids
are never reused, so nothing reads what is left.

**`CONCURRENTLY`** is taken for a search index, since migrations of Django and
Rails write it, and changes nothing: the build lets writers through anyway. In
a transaction block it is 25001, as in PostgreSQL.

**Not taken,** all 0A000: `UNIQUE`, as in PostgreSQL, more than one column, and
`USING gin` over anything but a `tsvector`.

## Searching

`bc_search` opens a cursor over the rows of a search index that may satisfy
a `tsquery`, in row-key order or its reverse. With each row it says whether
the plan must **recheck** the predicate on it.

- **One item:** a range of entries in each level, merged, the newest level
  winning per entry. Nothing is held in memory.
- **`a & b`** walks the rarer side and seeks in the other; **`a | b`** merges.
- **Yes, no or maybe.** Phrases and weights need positions, which the index
  does not store. As in PostgreSQL's GIN, a phrase or a weighted item that
  the index can't rule out is *maybe*, NOT *maybe* is *maybe*, and a *maybe*
  row is returned to be rechecked. Only a certain *yes* is subtracted:
  `foo & !(bar <-> baz)` keeps a row that holds all three apart.
- **`foo:*`** is a range of items. Levels are compared per entry, not per row:
  a row may have lost `foobar` in a new level and still hold `foobaz` in an
  old one. Its rows are collected and sorted.
- **Pending records** are read first, all of them, through the transaction's
  view. A row whose record names an item of the query is asked by the item
  function, and the levels' answer for it is ignored. So a transaction finds
  its own uncommitted writes. A record that names none costs only its read:
  about 0.35 µs cached and 2.4 µs not, for a chat post.
- **The table is scanned instead**, every row rechecked, when the index is
  not ready, when the query can match a row with none of its items (`!a`),
  or when the rows that the statement's searches hold, for prefixes and
  pending records together, would take more than half its memory budget. The
  runtime decides, before it returns a row, since queries are
  parameters. So an index never makes a statement fail that a scan would
  not.

**`SERIALIZABLE`.** A search records the table's row range as read, as a
table scan does, and none of the index's keys: the pass rewrites those, and
would otherwise make the transaction retry though no row changed.

### In the planner

`expr @@ query` can use a search index when its left side is the index's
expression, compared after binding, and `query` does not depend on the row.
An index with a predicate is used only where a partial index would be: the
statement's own conjuncts contain it, and no outer join NULL-extends the
table (`planner_design.md`, *A partial index*). `OR` of several such
predicates on one table reads each index and merges.

Every matching row is read from the table, and that is the cost that
matters: about 0.2 ms each when it is not cached. For `ORDER BY CreateAt DESC
LIMIT 100` there are two plans, and which is better depends on the word:

- **search, then sort:** reads one row per match. Best for rare words.
- **walk the `CreateAt` index from the newest**, testing each row, and stop
  at 100. Best for common words.

The plan holds both and picks one when it runs, as it does for ranges
(`planner_design.md`, *Choosing at run time*): the count comes from the
index's pages, exact to a page, at one or two page reads per level.

`ORDER BY ts_rank(…) DESC LIMIT 20` has one plan: read, rank and sort every
match, as PostgreSQL does. The rank needs the positions of the words, and they
are in the row. Over an expression each match is analyzed again; over a stored
column it is not.

## Why this layout

Three layouts were loaded with 10 million posts, each two of 2.1 million
real chat messages, on the engine itself: 124 million entries, 26-character
keys. Times do not include reading the posts. The lists kept by the writer
were tested for conflicts only.

| | One key per entry | Lists per word, kept by the writer | **Pages in levels** | Pending records, packed lists per word |
|---|---|---|---|---|
| Process memory after opening | 2.3 GB | not measured | **50 MB** | 150 MB |
| Disk | 10.9 GB | not measured | **5.6 GB** | 6.5 GB |
| Word in 10,000 posts, uncached / cached | 2,070 / 17 ms | not measured | **7 / 1.7 ms** | 3 / 0.9 ms |
| Commits refused with 40001, 8 writers | 0% | 25 to 59% | **0%** | none by design |
| Reopening the database | 14 to 20 s | not measured | **0.8 to 0.9 s** | 4 s |

- The engine keeps 14 to 19 bytes in memory per key and reads a record per
  key on a scan, so one key per entry pays for each entry twice.
- Lists the writers update make every two posts with a common word conflict.
- Packed lists per word are as fast, but need a key per distinct word and
  never give back all the space of deleted rows.
- Files outside the engine are ruled out by the repository's rule that the
  data file is the only record.

With `bigint` keys the same index takes 1 GB.

**Later needs, checked against the layout.** Other item functions serve
`jsonb`, `text[]` and trigrams for `LIKE '%x%'`. Several columns take a column
byte before the item. Results sorted by date inside the index take the date
before the row key. None changes an existing index's bytes. Positions stored
in the index would be a page format 2, beside format 1. The wider scope of
2026-12-25 (stored columns, other languages, ranking) was checked too, and
changed nothing here.

## Limits

| Limit | Figure |
|---|---|
| Sustained inserts | The pass folded 15,000 posts a second without analyzing them; about 12,000 with it is an estimate. Past that, searches slow down: a median of 35 ms and a worst of 89 ms while 147,000 records piled up |
| Common words sorted by date | Worst at 10 million posts for a word in about 30,000: roughly 6 s uncached, under 1 s cached (estimate) |
| Ranked searches | Every match is read: about 0.2 ms each uncached, so 2 s for a word in 10,000 rows (by calculation) |
| Write latency, 8 writers at 960 commits a second | Median 0.06 ms, 99th percentile 0.5 to 0.7 ms, slowest 28 to 58 ms over two runs, unsynced, searches and vacuum running |
| 100 million posts | About 700,000 pages and 15 MB of key directory, by calculation; not tested |

## Differences from PostgreSQL

Values and queries:

- A character added to Unicode after 15.1 may be classified differently from
  a PostgreSQL on a newer glibc.
- A query nested past the 1 MB of stack the check allows, or of 10,000 words
  joined by `&`, is 54001 where PostgreSQL's default of 2 MB still takes it.
- PostgreSQL adds up the distances around a stop word it drops, so
  `to_tsquery('english', 'cat <9000> the <9000> dog')` is `'cat' <18000>
  'dog'`, a text its own input refuses. Here such a query is 22023, the error
  that input gives, so that every value has a text that reads back: a
  constant and a parameter are held as one.
- A document past the statement's memory budget is 54000 (*Memory*), and so
  is a `ts_rank_cd` of a query of about 1,000 words.
- A NOTICE that many rows raise is given once, the first 64 KB of different
  ones are given, and a failed statement gives none.
- A call whose arguments are all constants, its configuration too, is
  computed as the statement is compiled, here as there. PostgreSQL leaves out
  what constants decide wherever it stands, as in
  `true OR body @@ to_tsquery('english', 'fox &')`; the layer does only in a
  select list's constant `AND` or `OR`, and in a constant `CASE` or `COALESCE`
  of `@@` or of the two types.
- A prepared statement gives such a NOTICE at each execution, and a procedure
  gives those of its body's own expressions at each `CALL`, reached or not.
  PostgreSQL's cached plan gives them once.
- A call without a configuration, and `text @@ text`, is computed when a row
  needs it, so its malformed search text is no error over an empty table.
  PostgreSQL computes one in a `WHERE` as it plans, to estimate its rows.
- A cursor reads the configuration its session has as it is declared.
  PostgreSQL's reads the one at each `FETCH`.
- `ts_rank`'s weights as an array of two dimensions are 0A000, where
  PostgreSQL's error is 2202E.
- A search text that is a parameter is read when a row first needs it, so a
  malformed one is no error where none does, as in PostgreSQL's generic plan.
  Its custom plan reads it as the statement is planned.
- A parameter a client declares as `json` or `jsonb` is 0A000 as the text of a
  search function or `@@`: PostgreSQL searches its strings.
- A parameter the client declares as a `tsvector` or a `tsquery` is 0A000
  where the statement reads another type: PostgreSQL would choose the operator
  by the declared type, and the layer does not. One declared as `text` beside
  a `tsvector` and `||` is a `tsvector` here, and a text there.
- A parameter used as a configuration and again as a text is the text the
  client gave: `$1::text` is `pg_catalog.simple`, where PostgreSQL prints
  `simple`.
- A binary `tsvector` with a position of 0 is 42601, which PostgreSQL stores
  and then prints as text it refuses. One with a lexeme written twice, which
  no output function writes, has the two merged.
- Two `tsquery` values are equal where they are the same query. PostgreSQL's
  equality is that of their words and operators: to it `a:A`, `a:*` and `a`
  are equal, though they match different documents. It shows in `=`, `<>`,
  `IN`, `NULLIF`, `CASE x WHEN`, `DISTINCT`, `COUNT(DISTINCT)`, `GROUP BY`,
  joins and set operations.
- A configuration qualified by the database's name, or given by its OID, as
  a binary parameter of `regconfig` is, is 0A000. So are
  `get_current_ts_config()` and a `regconfig` that is no argument of a search
  function (`SELECT 'english'::regconfig`).
- `length(text, encoding)` and a cast of a string to `"char"` that is no
  weight of `setweight` are 42883.
- A text search in a partial index's `WHERE` is 0A000: the index would hold
  rows chosen by an analyzer whose version nothing records.

The index:

- `CREATE INDEX` in a block returns before the index is built. A row that
  can't be indexed is then reported in the log, not to the client.
- `CREATE INDEX CONCURRENTLY` drops the index if its build fails. PostgreSQL
  leaves it, marked invalid.

## Tests

- **Lexemes, matches, ranks and headlines:** the proof machine compares every
  function of *Types, functions and operators*, in each of the 29
  configurations, with a PostgreSQL 17.12 whose database is `C.UTF-8`.
  Functional cases are recorded from it, the statements of *What applications
  use* among them. Fuzz targets cover the document and query parsers, and
  the functions over what they make.
- **Generated columns:** after random inserts, updates and an `ADD COLUMN`,
  each equals its expression over its row.
- **The index against its rows:** random writes, folds cut short at every
  batch, builds, drops and rebuilds, on small pages so that every level is
  reached; at each step, searches are compared with a scan of the rows at
  the same snapshot. A second test runs them with concurrent writers. The
  trial's version of both, without builds, drops or prefixes, found no
  difference in 210,000 comparisons, and a broken fold failed the
  concurrent one at once.
- **Queries:** random `tsquery` trees over random rows, with `!` above
  phrases, weights and prefixes, give the same rows with and without the
  index, and as a transaction's own writes.
- **Emptying:** an index whose rows are all deleted holds no key but its
  state record.
- **Structure:** the random test counts page splits, joins, moves down, new
  levels and emptied levels, and requires each to have happened next to a
  crash.
- **Mutations.** Each of these is a patch that a named test must fail on:
  the greatest pending id wins; a prefix is merged per row; removed entries
  are dropped above the bottom; a fold writes below an existing level; ids
  are seeded at the first insert; an old *ready* record outlives the open; the
  empty table's guard is left out; a phrase under NOT is subtracted; the
  cleanup's catalog is older than its snapshot.
- **Waits:** `CREATE INDEX` returns when the database is closed, the engine
  degrades or the index is dropped during its build.
- **Conflicts:** the pass running throughout, no user transaction gets a 40001
  at any isolation level that it would not get if its searches scanned the
  table.

## Guarantees

`CONTRACT.md` changes with the PR that proves each row:

| Change | Row | Stage |
|---|---|---|
| Added | `to_tsvector`, the `tsquery` functions and `@@` give PostgreSQL 17's results and errors in a `C.UTF-8` database | 2 |
| Widened | The same of ranking, headlines and the functions that build a `tsvector` or a `tsquery`, and of a configuration named as the statement runs | 3 |
| Added | A function in `FROM` is a value beside each row, as PostgreSQL's | 3 |
| Added | A generated column holds its expression over its row, whatever statement wrote the row | 4 |
| Widened | A column may be a `tsvector` or a `tsquery`, and `INSERT`'s `VALUES` take any expression `SET` takes | 4 |
| Added | A statement returns the same rows with a search index as without it, in a transaction that wrote some of them too | 5 |
| Added | A search index adds no write conflict: keeping one never fails a transaction | 5 |
| Widened | Index expressions: `USING gin` over a `tsvector` is taken | 5 |
| Widened | A search index adds no write conflict: building or emptying one never fails a transaction either | 6 |
| Widened | An index with a `WHERE` on a table with rows: a search index is built there | 6 |
| Narrowed | Each DDL is atomic: a search index is created in one commit and filled after it, and a dropped one's entries are removed later; no search can tell. A `CREATE INDEX` that fails after its commit drops the index with a second one, and one ended by `close()`, a crash or a degraded engine leaves it, still building | 6 |
| Narrowed | A write racing a DDL's backfill is a conflict: not during the build of a search index, only at the commit that creates it, and the one that drops it if its build fails | 6 |

## Stages

| PR | Contents |
|---|---|
| 1 | This document |
| 2 | The analyzer package with all 29 configurations, the types, the five functions and `@@`, over a table scan, `translate`, and the pinned PostgreSQL in CI. Mattermost's text search predicates and Django's default search run |
| 3 | Ranking, headlines, the functions and operators that build a `tsvector` or a `tsquery`, the configuration at run time, a query in `FROM` |
| 4 | Columns of the two types, and generated columns |
| 5 | The catalog record, item functions, pending records, the pass, `bc_search` and the plan that uses it for one predicate, for an index created on an empty table |
| 6 | Building on a table with rows, `CONCURRENTLY`, drops, rebuilds, vacuum in the Python module |
| 7 | The planner: `OR` of search indexes, the run-time choice for `ORDER BY … LIMIT`, and a benchmark at 10 million posts |
