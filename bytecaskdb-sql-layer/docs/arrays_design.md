# Queries over text arrays

Status: **approved by the owner on 2026-12-25, as recommended under
*Decisions for the owner*; all five stages built** (plan API revision 32). It
follows #945 (Mattermost plan phase 2f), which stores and returns
`text[]` and `varchar(n)[]` columns and refuses everything else an array
does (`types_design.md`, *Arrays*). This document covers what comes next:
comparing and ordering arrays, `ANY` and `ALL` over an array, `ARRAY[…]`,
the array operators and functions, `unnest`, binary-format array
parameters, and arrays as keys and index columns. The element type stays
text (`text`, `varchar(n)`); one dimension, lower bound 1, as today.
Behaviour is PostgreSQL 17's; every PG 17 claim below is checked against
a local PG 17 server by the functional cases each stage adds.

**The design in one paragraph.** A stored array stays what #945 stores:
its `array_out` text. Inside a plan an array gets its own physical type
and handle, `BC_T_TEXT_ARRAY` and `bc_tarr`, so a C compiler refuses a plan
that hands one to a text call. Equality, order, grouping and hashing go
through one order-preserving byte encoding, the **array sort key**, built
from the elements; the same encoding is a stored key part, so an array can
be a primary key, `UNIQUE` or index column. `x = ANY(arr)` and `x <> ALL(arr)`
over a row-independent array (a parameter, a constant) fill the runtime set
that `IN (SELECT …)` already uses, so each row costs one set lookup;
over a column, each row's elements are read. `unnest` of a row-independent
array is a system relation the statement fills before it reads it; `unnest` of a
column (a lateral function scan) waits for the leaf jsonb's set-returning
functions need. GIN indexes are not built.

## What applications send

- **Go drivers.** `lib/pq`'s `pq.Array(ids)` sends `{a,b}` in text format;
  `pgx` sends `text[]` in binary (`array_send`'s layout, element OID 25).
  Both are written as `WHERE id = ANY($1)`, `DELETE … WHERE id = ANY($1)`,
  `INSERT … SELECT unnest($1::text[])`, and Mattermost's stores use the
  first two for batch reads and deletes, `retentionidsfordeletion.ids`
  included.
- **Rust `tokio-postgres`** sends every parameter in binary, so a
  `Vec<String>` arrives as `array_send`'s bytes.
- **ORMs** read an array column, compare it with `=`, and sort or group
  by it rarely. `@>` and `&&` test tags (`WHERE tags @> ARRAY['x']`).

So the order of value is: `= ANY($1)` with a text-format or binary
parameter, then comparison and the constructors, then `unnest($1)`, then
the operators and functions, then keys.

## Semantics matched

**Equality and order** are PostgreSQL's `array_eq` and `array_cmp` for one
dimension: elements compared pairwise by the element type's order (bytes,
the layer's one collation, `C`); a NULL element equals a NULL element and
is greater than every non-NULL one; when one array is a prefix of the
other, the shorter is smaller, so `'{}' < '{a}' < '{a,b}' < '{a,NULL}' <
'{b}'`. `varchar(n)[]` of any lengths and `varchar[]` compare with each
other, but `text[]` with `varchar[]` is 42883, as in PG, whose array
operators take two arrays of one type; a cast settles it. An untyped
literal or `$n` is read as the other side's type. Comparing an array with
anything else is 42883 `operator does not exist: text[] = integer`.

**`x op ANY (arr)`** is true when `x op e` is true for some element,
NULL when none is and `x` or some element is NULL, false otherwise and for
`'{}'`; a NULL array gives NULL. `x op ALL (arr)` is `NOT (x op' ANY arr)`
with `op'` the negation of `op`, and true for `'{}'`. An untyped literal
or parameter on the right is `text[]` for an `x` of `text` or
`varchar(n)`, so `id = ANY($1)` with `id varchar(26)` takes `$1` as
`text[]` (OID 1009); beside an `x` of any other type it is an array of that
type, 0A000 until such arrays exist. `x = ANY(arr)` with `x` not a string
is 42883, and something other than an array on the right 42809, as in PG.
`CHAR(n)` beside a `varchar[]`, which PG compares as `bpchar`, is 0A000.

**Constructors and casts.** `ARRAY[e, …]` of text, varchar, unknown
literals and parameters is an array of its first typed element's type, so
`ARRAY[vc, tx]` is `varchar[]`, and `text[]` with none; elements all of one
`VARCHAR(n)` keep n. `'a'::varchar` counts as varchar here, but a column
declared `VARCHAR` with no length is a `text` one in the layer
(`frontend_design.md`, *Known differences*), so `varchar_array = ARRAY[col]`
over it is 42883; `ARRAY[col]::varchar[]` compares. `ARRAY[]` alone is
42P18, `ARRAY[]::text[]` is `'{}'`; nested `ARRAY[ARRAY[…]]` (two
dimensions) is 42601. `'…'::text[]`, `$1::text[]`
and `CAST(… AS varchar(n)[])` read `array_in`'s text, as a column does;
`ARRAY[1, 2]::text[]` casts each element, as PG does. `text[]` to `text`
is `array_out`'s text. An array of longer elements assigned to a
`varchar(n)[]` is 22001; an explicit cast to `varchar(n)[]` cuts each
element. An `ARRAY` of elements of another type is 0A000.

**Operators and functions** built, each with PG 17's NULL rules:

| Form | Result |
|---|---|
| `a @> b`, `a <@ b` | containment, duplicates ignored; a NULL element never matches, so `'{NULL}' @> '{NULL}'` is false |
| `a && b` | some non-NULL element in common |
| `a \|\| b`, `a \|\| e`, `e \|\| a` | concatenation, `array_cat`, `array_append`, `array_prepend` |
| `a[i]` | the i-th element, 1-based; NULL out of range or for a NULL `i` |
| `array_length(a, 1)` | length; NULL for `'{}'` and for a dimension other than 1 |
| `cardinality(a)` | length; 0 for `'{}'` |
| `array_position(a, e)` | first 1-based position, NULL when absent |
| `array_remove(a, e)`, `array_replace(a, e, r)` | as PG |
| `array_to_string(a, sep [, null_text])` | elements joined; NULL elements skipped without `null_text` |
| `string_to_array(s, sep [, null_text])` | PG's splitting, including `sep` NULL (one element per character) and `''` (one element) |

Their arguments resolve as PG's do. An untyped literal or `$n` beside an
array is an array for `||`, `@>`, `<@` and `&&` (so `a || 'x'` is 22P02),
and an element where the function takes one. `@>`, `<@` and `&&` take two
arrays of one type: `text[]` with `varchar[]` is 42883. `||`,
`array_append`, `array_prepend`, `array_cat`, `array_position`,
`array_remove` and `array_replace` mix the two, their result's elements
the first typed argument's. An element of a `varchar(n)[]` is a
`varchar(n)`. A subscript of another number type is cast to `integer`.

Two limits to know. The type a client declares for `$n` is not used
(`server_design.md`), so `a || $1` is always two arrays: with `$1` declared
`text`, `x` is 22P02 and `{x}` appends `x`, where PostgreSQL appends the
text itself; write `a || $1::text` or `array_append(a, $1)`. And reading
an array's elements charges each of them to the statement's budget, so
with the default 64 MB a function of an array of more than about 500,000
elements is 54000, though one that long can be stored.

Slices (`a[1:2]`), a second subscript, `array_position` with a start, a
subscript of a jsonb, and a `CHAR(n)` or `NAME` element beside a
`varchar[]` or before a `text[]` are 0A000. `array_dims`, `array_ndims`,
`array_lower`, `array_upper`, `array_positions` and `trim_array` are not
built. An array function is not folded, so it is no `DEFAULT` and no value
of an `INSERT … VALUES`; an `UPDATE`'s `SET` and an `INSERT … SELECT` take
one.

**`unnest(arr)`** gives one row per element, NULL elements included, none
for `'{}'` or NULL; `WITH ORDINALITY` adds the position. Built here: in
`FROM` over a row-independent array (`FROM unnest($1::text[]) AS u(id)`),
and in a select list with no `FROM` (`SELECT unnest($1::text[])`, which
`INSERT … SELECT` uses). `unnest` of a column (`FROM t, unnest(t.tags)`,
`LATERAL`) is refused (0A000 naming `unnest`) until the function-scan leaf
below exists.

**Aggregates.** `MIN` and `MAX` take an array and give the least or the
greatest by the array order above, `varchar(n)[]`'s as `varchar[]`.
`array_agg(x)` of a `text` or `varchar` value is the array of the group's
values, NULLs included, and NULL over no rows. It takes `DISTINCT`, whose
elements come in order with a NULL last, one NULL kept, and its own `ORDER
BY` with `DESC` and `NULLS FIRST`, its keys any expressions but a `NUMERIC`
without a precision, a `CHAR(n)` expression other than a column (0A000) and
an untyped `$n` (42601); beside `DISTINCT` that
may name the argument alone (42P10). Without either, the elements come in
the order the plan reads the rows, which PostgreSQL leaves open too; over a view with
an `ORDER BY` PostgreSQL happens to give the view's order, the layer the
table's. An untyped literal is 42725. `array_agg` of another type, arrays included, and
its `FILTER` are refused, and so is an `ORDER BY` inside any other
aggregate. `string_agg` is not built.

## Storage and the plan's value

The stored value stays `array_out` text (`PhysType::Bytes` in the row, as
#945 writes it). Reading it back needs a parse (`text_array_elements`), so
an operator costs a pass over the text. Arrays here are id lists and tag
sets, tens of short elements, and the parse is linear. The alternative, a
binary layout like jsonb's, saves that pass but changes what #945 already
writes to disk; its benefit grows with long arrays the target apps don't
store. *Decisions for the owner*, Q1.

Inside a plan the value is a `bc_tarr`: a view of that text, tagged as an
array. Reading a column makes no copy and no allocation (`bc_col_tarr`);
the sort key is written in one pass over the text (`text_array_sort_key`),
with no element decoded into memory of its own. The text is always `array_out`'s: a parameter given in any other form `array_in` reads
is rewritten before the plan runs. `PhysType` stays derived from `SqlKind` (`row_codec.cppm`), so
giving `TextArray` the new physical type changes nothing on disk. A
`varchar[]` column declared without a length is stored as such from stage
1 on (`kVarcharElements`); one #945 created is a `text[]`, as it was.

## The array sort key

The elements' bytes, in order, each tagged, then an end tag:

```
end of array : 0x10
element      : 0x20, its bytes, 0x00
NULL element : 0x30
```

- **Order.** `memcmp` order is `array_cmp`'s: the end tag (0x10) is below
  every element, so a prefix sorts first; a NULL (0x30) is above every
  element (0x20); within an element, its terminating 0x00 is below every
  continuation byte, so `a` < `ab`, and bytes compare as the `C` collation
  does. Byte equality is `array_eq`.
- **Prefix-free.** An element holds no NUL byte (text refuses 0x00 on
  input, as PG's UTF-8 check does; the builder fails a stored one as
  `BC_E_CORRUPT`), so its one 0x00 ends it and the end tag is unambiguous.
  The key concatenates with other parts and inverts for `DESC`, as every
  key part does (`types_design.md`, *Key encoding*).
- **Room.** PG places an array of another lower bound or of more dimensions
  just before or after the plain array of the same elements
  (`[0:1]={a,b}` < `{a,b}` < `{{a,b}}` < `{a,b,""}`). A later build can
  give such an array an end tag of its own, below 0x10 or between it and
  0x20, and leave every key already stored as it is.
- **Size.** At most twice the `array_out` text's length: an element's
  key is its bytes plus two, and its text is at least its bytes plus one
  separator or brace, two quotes for an empty element, four letters for a
  NULL. `sort_value_max_bytes` charges that bound before the key is built,
  and the builder checks its write position against it.
- **Values printed.** A group or `DISTINCT` prints its first row's value,
  never one decoded from the key, as jsonb's does.

**As a stored key part** (primary key, `UNIQUE`, an index column), the
part is the sort key under the usual nullable marker. It decodes back to
the elements, so a covering read rebuilds `array_out`'s text from the key
without the row (`KeyReader::read_text_array`). This is the one choice here that is costly to reverse:
once a key is written in this encoding, changing it means rewriting every
index holding an array. *Decisions for the owner*, Q2. A table with such a
key has a catalog record of a format of its own (`catalog_design.md`,
*Serialization*), so a build that knows array columns but not array keys
refuses the database.

## How each form is planned

- **Comparison, `ORDER BY`, `GROUP BY`, `DISTINCT`, set operations, `IN`
  lists, joins on an array** build the sort key where text builds its
  bytes (`bc_sort_key_tarr`, `bc_tarr_cmp`), and `uncompared` stops
  listing `TextArray`.
- **`x op ANY(arr)` and `x op ALL(arr)`, a conjunct over a column `x` of
  `text` or `varchar(n)`, row-independent `arr`.** The binder writes them
  as `x op ANY (SELECT arr)`, a subquery whose rows are arrays and whose
  elements are what is folded (`logical::Subquery::elements`,
  `bc_sub_elements`): `=` tests the *Set*, any other operator the *Bounds*
  (`planner_design.md`, *Subqueries*), with the two flags (an element was
  NULL; the array was non-empty). A NULL array folds as one NULL, which
  makes the result NULL. It runs once, before the plan's rows, so each row
  costs one set lookup, or one comparison, however long the array is. It is a
  filter, not a key lookup; using it to probe a key per element is #659's
  work for `IN (SELECT …)` and serves both once built.
- **Any other `ANY` or `ALL`** (`arr` read from the row, `x` an expression,
  in a select list, inside a subquery): one call per row, `bc_tarr_any`,
  which reads the elements and gives the three-valued result above.
- **The operators and functions** are one logical expression,
  `ArrayFn`, with the function in `logical::Expr::Array`, and one call per
  row each. A call parses each array's text, and `@>`, `<@` and `&&` sort
  the searched side, on every row, a parameter's array too. The binder reduces the forms: `a <@ b` is `b @> a`, and
  `array_append`, `array_prepend`, `array_cat` and every `||` are the
  concatenation of two arrays, an element beside one an `ARRAY[e]`.
  `@>`, `<@` and `||` are an array's where an operand is written as an array
  (`written_array`: a column, a cast, `ARRAY[…]`, a function giving one, a
  scalar subquery of any of them)
  and none is a jsonb. A function of parameters and constants alone is
  row-independent, so `x = ANY(string_to_array($1, ','))` fills the set
  once and `unnest(string_to_array($1, ','))` works.
- **`unnest` of a row-independent array** is a system relation
  (`catalog_design.md`, *System relations*) that no name finds: columns
  `unnest`, `ordinality` where it is asked for, and a hidden row id, the
  element's position. Each `unnest` of a statement takes one of 64
  (`Table::unnest`), read by an instance whose columns carry the alias's
  names. Its rows are filled before the plan reads anything, by a subquery
  `SELECT arr` of kind `Unnest` (`logical::Subquery`, `BC_SUB_UNNEST`),
  charged to the statement's budget and dropped with the execution. To the
  planner it is a table of 10 rows, PostgreSQL's estimate for an array it
  cannot see, so every join, sort, group and subquery takes it with no
  form of its own: `SELECT t.* FROM unnest($1::text[]) u(id) JOIN t USING
  (id)` reads each `id` by its primary key when `t` is large. The first
  draft of this document made it a derived relation, which is read only as
  a plan's first loop, not NULL-extended, and not sorted or grouped by text
  (#833, #834).
- **`SELECT unnest(arr), …` without `FROM`** is rewritten by the parser to
  `SELECT u, … FROM unnest(arr) u`, `u` a name no statement can write (it holds a NUL byte). The
  call may be cast. Two calls (PostgreSQL pads the shorter with NULLs), a
  call inside another expression, beside an aggregate or in a query with a
  `FROM` are 0A000.
- **An array key part** is found, ranged over and read as any other:
  `bc_key_tarr` writes it, `bc_key_part_tarr` reads it, and a parameter goes
  in by `bc_key_param`. An array whose key is past the engine's key limit
  (4,096 bytes by default, about 145 elements of 26 characters) is 54000 on
  insert, and matches nothing in a join.
- **`MIN` and `MAX`** hold the array's sort key in the group, so a row costs
  one key and one `memcmp`, and decode it once, when the group is read.
- **`array_agg`** is `logical::Fn::ArrayAgg`, its arguments the value and
  then its `ORDER BY` keys. Each row hands the group its element and a sort
  key of those keys (`bc_agg_collect`); the group is sorted by it when read
  (`bc_agg_collected`), equal keys in the order read. `DISTINCT` makes the
  value the key and keeps one element of each. A group's elements are held
  in memory, in one buffer that at least doubles as it grows, its whole
  capacity charged to the statement's budget (54000 past it).
- **`unnest` of a column, lateral** is an inner loop per outer row, which
  derived relations can't be. jsonb's set-returning functions need the same
  physical leaf (`jsonb_design.md`, *jsonb set-returning functions*), so
  this document defers it to one function-scan design shared by both.
  *Decisions for the owner*, Q3.

## Binary format

A parameter in binary format of `_text` (1009) or `_varchar` (1015) is
read as PG 17's `array_recv` reads it:
dimensions (0 or 1; more is 0A000 until other dimensions are, as PG would
accept them), the has-NULL flag (ignored, as PG does), the element OID
(the array type's, else 42804, `binary data has array element type …`; an OID
past PostgreSQL's built-in ones, which it lets through, is refused too),
then per dimension the length and lower bound (a lower bound other than 1
is 0A000), then each element's length and bytes, −1 for NULL. Each
element passes `text_recv`'s UTF-8 check (22021). The value is then stored
or used as its `array_out` text. A short message is 08P01, or 22P03 inside
an element, and bytes left over 22P03, as PG reports them.

## Indexes on arrays

- **B-tree** (`CREATE INDEX ON t (tags)`, `UNIQUE (ids)`, a primary key)
  keys by the sort key above. It serves `=` and ranges on the array as
  a whole, as PG's btree does; it does not serve `x = ANY(col)` or `@>`.
- **GIN** (`USING GIN (tags)`) stays refused, as every access method but
  btree is. The forms it serves in PG (`@>`, `&&`, `x = ANY(col)`) work by
  scanning. *Decisions for the owner*, Q4.

## Stages

Each stage is one PR with its functional cases (PG 17's results) and wire
tests, and bumps the plan API revision. The foreign-key thread is changing
the parser, planner and plan API at the same time, so each stage rebases on
whatever of it has merged and takes the next revision number then.

1. **The value and its comparison.** `bc_tarr` and `BC_T_TEXT_ARRAY`;
   casts with text and between `text[]`/`varchar(n)[]`; `ARRAY[…]`;
   binary-format array parameters; `=`, `<>`, `<`, `<=`, `>`, `>=`,
   `ORDER BY`, `GROUP BY`, `DISTINCT`, set operations by the sort key.
2. **`ANY` and `ALL`.** Over a row-independent array through the runtime
   set, over a column by the element loop; `IN` lists of arrays.
3. **`unnest`** of a row-independent array, in `FROM` and in a select
   list without `FROM`, `WITH ORDINALITY`.
4. **Operators and functions.** The table above.
5. **Keys and aggregates.** Arrays as primary key, `UNIQUE` and index
   columns (Q2); `array_agg(text)`, `MIN`/`MAX` of an array.

## Guarantees added

`CONTRACT.md` gains a row per stage: an array compares, orders and groups
as PostgreSQL 17's `array_cmp` (stage 1); `ANY`/`ALL` over an array give
PG's three-valued result (stage 2); a binary array parameter is read as
`array_recv` reads it (stage 1); an array key part orders as `array_cmp`
and decodes to the stored text (stage 5). The row #945 added ("an array is
not compared") is narrowed stage by stage.

## Decisions for the owner

- **Q1. Keep storing `array_out` text?** Recommended: yes. No change to
  what #945 writes; every operator parses the text first. The other
  choice, a binary layout, makes long arrays cheaper and rewrites the
  stored format.
- **Q2. Index key format: the array sort key above?** Recommended: yes.
  Its byte order is PG's array order and it decodes back to the value.
  Costly to change once indexes hold it, so its tags leave room for arrays
  of other bounds and dimensions (owner, 2026-12-25).
- **Q3. `unnest` of a column (lateral) later, with jsonb's set-returning
  functions in one function-scan design?** Recommended: yes. `unnest($1)`
  of a parameter covers the driver patterns now.
- **Q4. GIN not built?** Recommended: yes, until an app needs `@>` or
  `x = ANY(col)` to be fast on a large table.
- **Scope.** Arrays of other element types (`bigint[]` for `id =
  ANY($1)` over integer keys is the next most common driver pattern) and
  more dimensions are outside this design. Values of other element types
  that are never stored (parameters, `ANY`) would reuse stages 1 to 3
  with an element type in the handle; say if they should be in.
