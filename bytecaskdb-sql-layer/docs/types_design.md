# SQL types, value semantics and the shared codec

Status: **built** (#490; declared widths in rows and keys, #780): the codec is `bytecaskdb-sql-layer/codec/`, with
its property tests in `tests/codec_test.cpp`. This covers how SQL values
map onto the plan API's physical types (`plan_api_design.md`), what
nulls, comparisons and arithmetic mean, which functions the compiler may
call, and the two on-disk formats: the key encoding and the row format,
which the MariaDB plugin would share (*What the plugin adopts*). Nothing in
the engine changes for it.

The plan API deals in `i64`, `f64`, `bool` and `bytes`, and `num`, a NUMERIC's text held as bytes are, `jsonb`, a jsonb value behind its own handle (*jsonb*), and a text search type's (`text_search_design.md`). Everything SQL knows
beyond those four is a rule the compiler applies: a scale, an epoch, a range
check, a collation. Those rules live here.

## Types

The binder accepts these types and rejects every other. A rejected type is a
bind error with the position of the type name. A type name is unqualified or
qualified by `pg_catalog.`; the parser refuses any other qualifier
(`frontend_design.md`, *Type names*).

| SQL type | Physical | Stored as |
|---|---|---|
| `SMALLINT`, `INTEGER`, `BIGINT` | `i64` | The value, in 2, 4 or 8 bytes in a row and in a key (*Row format*, *Key encoding*). Every width is one integer type in the plan language and in arithmetic. The declared width is a catalog property, checked on assignment. |
| `DOUBLE PRECISION`, `REAL` | `f64` | IEEE 754 binary64. A `REAL` is stored as its `float` rounding, widened, as PostgreSQL stores a float4: 0.1 reads back as 0.100000001490116…, and a finite value past `FLT_MAX` that does not round to infinity as `FLT_MAX`. A `REAL` key or index part is keyed the same way, from a row or a parameter, so a lookup, a bound or an `UPDATE`/`DELETE` by key finds the row by the value it was written with, as a `$1` typed real does in PostgreSQL. A value is rounded in three places: the row writer, keyed by the column's declared type; the key encoder, keyed by the part; and the binder, which parses a `REAL` DEFAULT straight to `float`, rounded once as PostgreSQL's `float4in` rounds, so the catalog holds the value a row stores. A DEFAULT literal that overflows, or underflows to zero, is out of range; one that rounds to a denormal is kept. A `DOUBLE PRECISION` DEFAULT is parsed as a double the same way. |
| `BOOLEAN` | `bool` | 0 or 1. |
| `BYTEA` | `bytes` | The bytes. |
| `TEXT`, `VARCHAR(n)` | `bytes` | UTF-8. Compared as bytes (binary collation). `n` counts code points and is a catalog property, checked on assignment. |
| `NAME` | `bytes` | UTF-8 of at most 63 bytes, a longer value cut at a character boundary, tag `SqlKind::Name` (17). Keyed and compared as `TEXT` (*NAME*). |
| `CHAR(n)`, `CHARACTER(n)` (`CHAR` is `CHAR(1)`) | `bytes` | UTF-8 without its trailing spaces, tag `SqlKind::Char` (16). `n` counts code points and is a catalog property. A result returns it padded with spaces to `n` code points (*CHAR(n)*). |
| `DECIMAL(p, s)`, `NUMERIC(p, s)`, p ≤ 18 | `i64` | The value times 10^s, exactly. `p` and `s` are catalog properties of the column. `s` defaults to 0. |
| `NUMERIC`, `DECIMAL`, `DEC` without a precision | `num` (`PhysType::Num`) | PostgreSQL's text of the value (`numeric_out`): every digit and the scale it was written with (1.50 stays 1.50, 1.5e1 is 15.0), `NaN`, `Infinity`, `-Infinity`, in a row's variable region as bytes are. Tag `SqlKind::Numeric` (14). A column's type only (*NUMERIC without a precision*). |
| `TIMESTAMP` | `i64` | Microseconds since 1970-01-01 00:00:00, no time zone; from 4714-11-24 BC, PostgreSQL's first. |
| `TIMESTAMP WITH TIME ZONE`, `TIMESTAMPTZ` | `i64` | The same microseconds, as an instant in UTC; told apart from `TIMESTAMP` by its catalog type tag (`SqlKind::TimestampTz`, 15), not by its bytes. Keys and rows encode it as a `TIMESTAMP`. |
| `DATE` | `i64` | Days since 1970-01-01, in PostgreSQL's range: 4714-11-24 BC to 5874897-12-31. |
| `TIME` | `i64` | Microseconds since midnight, in [0, 86 400 000 000]: 24:00:00 included, as in PostgreSQL. |
| `TIME WITH TIME ZONE`, `TIMETZ` (precision 6) | `i64` | A `TIME` and its UTC offset, packed so that integer order is PostgreSQL's `timetz_cmp`, tag `SqlKind::TimeTz` (18) (*TIME WITH TIME ZONE*). |
| An enum (`CREATE TYPE … AS ENUM`) | `i64` | Its label's position in the type, from 0, in 4 bytes in a row and in a key, tag `SqlKind::Enum` (20); the SqlType's `length` is the type's id (*Enums*). |
| `jsonb` | `jsonb` (`PhysType::Jsonb`, a `bc_jsonb` in a plan) | The value in its binary layout (`jsonb_design.md`, *Binary layout of a jsonb value*): the format byte 0xF8, then one node, in a row's variable region. Tag `SqlKind::Jsonb` (19). Never a key part (*jsonb*). |
| `tsvector`, `tsquery` | `PhysType::TsVector`, `TsQuery` (a `bc_tsv`, a `bc_tsq` in a plan) | The bytes PostgreSQL stores for the type, without its length header, in a row's variable region (`text_search_design.md`, *Values and stored columns*). Equal values are equal bytes. Tags `SqlKind::TsVector` and `TsQuery`. Never a key part. |

`AVG` of an integer or `DECIMAL` is a `NUMERIC` of no declared precision
too, carried in a result row as its text, since its digits can pass 64
bits (`planner_design.md`, *Aggregates*). A `SUM` of a `BIGINT` or
`DECIMAL` is a `DECIMAL` of no declared precision, its scaled `i64`.

Rejected, each for a reason that is not "later": `NUMERIC(p, s)` with
p > 18 (does not fit `i64`); `CHAR(8 CHARACTERS)`
and `CHAR(8 OCTETS)`, which are not PostgreSQL syntax;
`TIMESTAMP(p) WITH TIME ZONE` for p other than 6, and `TIME(p) WITH TIME ZONE` for p under 6, which would round on store;
`INTERVAL`, `UUID`, arrays, composite types, `BIT`, `MONEY`,
`SERIAL` (sequences are a runtime service, deferred in the plan API).

### NUMERIC without a precision

A column declared `NUMERIC`, `DECIMAL` or `DEC` without a precision holds
a value of any digits, as PostgreSQL's does, stored as its `numeric_out`
text. Every write reads its value as `numeric_in` reads text (`numeric_in`
in `sql/text.cppm`): surrounding spaces, an exponent, `_` between digits,
`0x`, `0o` and `0b` integers, `NaN` and the infinities; at most 131072
digits before the point and 16383 after (22003, *value overflows numeric
format*); anything else 22P02. A number literal is read from its text, so
it is not bounded by `DECIMAL`'s 18 digits; a `DECIMAL(p, s)` or integer
constant is written at its own scale. The runtime reads a parameter or a
value set into the column (`bc_row_set_param`, `bc_row_set_bytes`) the same
way, so the column only ever holds that form, whatever text a client sent;
bytes that are not UTF-8 are refused before it reads them (22021, as for a
`TEXT` column). The Python binding sends a `decimal.Decimal` as its text,
untagged, so a string column takes it as text where PostgreSQL refuses a
numeric (42804).

Stored as text, its bytes are not its order or its equality (1.5 = 1.50 in
PostgreSQL), so until the column has an order-preserving key form and
arithmetic it is carried, never compared: a primary key, unique, index or
foreign-key column of it, a comparison (WHERE, ON, a join's USING, a
parameter beside it), ORDER BY, GROUP BY, DISTINCT, a set operation other
than UNION ALL, arithmetic, an aggregate other than COUNT, a cast of it or
to it, a subquery of it, a domain or a procedure argument of it are 0A000.
A comparison with a value of no number type is PostgreSQL's 42883 (no
operator, `numeric = boolean`), and a string literal that is no number
22P02, before the 0A000.
It is written, read, returned (RETURNING, a view's column), tested with IS
[NOT] NULL, counted, defaulted (DEFAULT, ADD COLUMN) and carried by CASE and
COALESCE of NUMERICs and by INSERT … SELECT from another NUMERIC.

The plan language has one integer type: a column declared `INTEGER` is an
`i64` in every `bc_*` call, and `2147483647 + 1` is not an overflow but an
assignment that fails its range check. Storage is narrower: the codec
writes a column at its declared width and widens it on read, so a width is
the codec's business and never the plan's. That is safe because the range
check comes first: a value the row builder accepts fits its column's
width, and the codec refuses one that does not rather than truncate it.

**Declared widths and lengths are checked on assignment, not on read.**
The row builder checks every value a statement writes (`bc_row_set_*`,
`bc_row_set_param`) against its column's declared type and refuses one that
does not fit with `BC_E_CONSTRAINT`, `BC_C_RANGE` and the table's id, the
message naming the column: outside [−2^15, 2^15) for `SMALLINT` or
[−2^31, 2^31) for `INTEGER`, a `REAL` that overflows or underflows `float`,
`TEXT` or `VARCHAR` that is not well-formed UTF-8 or holds a NUL, more
than `n` code points for `VARCHAR(n)` (counted in the same pass), more than `p − s` integer digits
for `DECIMAL(p, s)`, a `DATE`, `TIMESTAMP` or `TIME` outside PostgreSQL's
range for it (the table above). SQL reports it as SQLSTATE 22003, 22001 for
a string too long, or 22008 for a date or time. `REAL` overflow is decided
as PostgreSQL decides it: by whether the value rounds to an infinite
`float`. A `DEFAULT` is checked the same way
at `CREATE TABLE` and `ADD COLUMN`. Reads trust the row.

**A compared parameter is typed by its column, as PostgreSQL types a
`$n`.** A parameter a `WHERE` compares with a column takes that column's
type without its modifier: `VARCHAR(n)` as `TEXT`, `DECIMAL(p, s)`
unbounded. It has one such type: a parameter compared with columns of two
(`DOUBLE PRECISION` and `REAL`, `INTEGER` and `BIGINT`, `DECIMAL`s of two
scales, whose one scaled integer would be two numbers) is refused at bind,
where PostgreSQL runs it, since one value could be keyed as two. A
`DECIMAL` of scale 0 counts as a `BIGINT` here: its integer is the number
itself, so the two share a `$n`. It is checked against that type before the plan runs, so a
value outside it is `BC_C_RANGE` whether or not the plan would read it (a
key whose other part is NULL): 
`3000000000` for an `INTEGER` key or bound, `1e39` or `1e-50` for a `REAL`,
text that is not UTF-8. It is never wrapped, rounded to a neighbour, or
taken to find nothing. A modifier is checked only on a write: a `VARCHAR(2)`
key compared with `'abc'` finds nothing, as in PostgreSQL. A parameter only
assigned (`INSERT`, `SET`) is checked by the row builder, in column order,
as PostgreSQL's assignment checks the values a driver sends typed. Only the
compiler's plans run, so the plan API does not check a key value again where
it is built (`bc_key_*`). `NOT NULL` is checked when the row ends, after these, so a row
holding both reports the range, as PostgreSQL does. A `VARCHAR(n)` value
whose excess is only spaces is refused, where PostgreSQL truncates it.

### jsonb

A column declared `jsonb` holds any JSON value PostgreSQL 17's `jsonb_in`
accepts, in the binary layout `jsonb_design.md` describes, and returns
`jsonb_out`'s text byte for byte. Everything about the type, its input
grammar, normalisation, output, layout, limits and stages, is in
`jsonb_design.md`; this section says where it meets the codec. Stages 1
to 4 are built: the column, its text in and out, casts with text,
`DEFAULT`, `IS [NOT] NULL`, `COUNT`, `CASE` and `COALESCE`; the accessors
`->`, `->>`, `#>`, `#>>`, `jsonb_typeof`, `jsonb_array_length`, and casts
to `boolean`, the integers, `real`, `double precision` and `numeric`
(`frontend_design.md`, *jsonb's accessors and casts out*); containment,
existence, modification and construction, `to_jsonb` of every type but
`CHAR(n)` among them (*jsonb's containment, existence, modification and
construction*); comparison, `ORDER BY`, `GROUP BY`, `DISTINCT` and set
operations by the jsonb sort key (stage 2). `json` is stage 1c and refused
(0A000).

- **Physical type.** `PhysType::Jsonb` (6), `BC_T_JSONB` in the plan API,
  a variable column (`is_fixed` is false), never a table's or index's key
  part (`keyable` is false), and a sort, group or set key's part by its
  jsonb sort key (`sortable` is true, `bc_sort_key_jsonb`). Every predicate on `PhysType` is an exhaustive switch, so a type
  added later cannot fall through one.
- **Row.** The stored value, format byte and node, in the variable region,
  as bytes are. `bc_row_set_param` reads a parameter's text with the parser
  (22P02 and the rest, as `BC_E_DATA`), and `bc_row_set_jsonb` writes a
  node after the full check of the layout; `bc_col_jsonb` checks the
  format byte and hands the node out as a `bc_jsonb`. A row never holds the
  text. An accessor reads only the tables it needs from the stored node, a
  key by binary search and an index by one table read, and gives a slice of
  it with the row's lifetime; `->>` of a string is its stored bytes.
- **Catalog.** A default is held in memory as the stored value the rows
  take, and written to the table record as its canonical text, parsed again
  at load; text that does not parse, or is not canonical, is a damaged
  catalog (`catalog_design.md`).
- **Keys.** None yet: a jsonb primary key, `UNIQUE` or index column is
  0A000 (`refuse_key_type`). Its key form would be stage 2's sort key
  (`jsonb_design.md`, *jsonb as a sort key and group key*), which orders
  sorts, groups and sets today but does not decode.
- **Edges.** A result, a parameter, a constant and Python's value are the
  canonical text; the binary form never leaves the layer.

## Enums

An enum type (`CREATE TYPE name AS ENUM ('a', 'b', …)`,
`catalog_design.md`, *Domains, shell types and sequences*) is a
column's type. A value is its label's position in the type, from 0, an
`i64` stored and keyed at 4 bytes as an `INTEGER` is, so integer order is
the declared order PostgreSQL compares in (`enum_cmp`), in `ORDER BY`, a
key, an index, `MIN` and `MAX`.

**The labels travel with the type.** A `SqlType` of kind `Enum` carries
its type's id in `length` and a shared, immutable `EnumType` (name and
labels) that the catalog version fills on every column, layout and type it
holds (`rebuild_lookups`), and the binder on every type it resolves. Its
identity is the id: two enums are the same type only when their ids are.
So the text functions read and write labels with no catalog at hand:
`from_text` reads a label as its position as `enum_in` does (the text
exactly, no space trimmed; 22P02 `invalid input value for enum mood:
"x"`), and `to_text` writes a position as its label. Every edge sees
labels: a result's text, a parameter's text (typed by the column, the
type's OID on the wire), the Python binding's `str`, a DEFAULT, a literal.
A parameter given as a `str` or bytes to the API is read as a label
(`Database::plan_params`).

**Inside a plan a value is its position.** The plan API knows nothing of
labels. Where a value meets text per row, the binder writes the labels
into the plan: `m::text` (and an assignment of an enum to a string column)
is `CASE WHEN m = 0 THEN 'sad' WHEN m = 1 THEN 'ok' … END`. Text computed
per row cast to an enum is not built (0A000); a literal or a `$n` cast to
one is read at bind or as the parameter arrives.

**What an enum meets, as in PostgreSQL 17.** Its own type and a literal or
parameter read as it: `=`, `<>`, `<`, `<=`, `>`, `>=`, `IN`, `MIN`, `MAX`,
`GROUP BY`, `DISTINCT`. Another enum or a text value is 42883 (`operator
does not exist: mood = text`), arithmetic and `SUM` 42883, a text value
assigned to it 42804, an integer cast to it 42846. A cast to or from text
is its input and output function.

**On the wire** an enum's OID is PostgreSQL's `FirstNormalObjectId`
(16384) plus its type's id (`enum_oid`), length 4: never a built-in
type's OID, which a client would decode the label as. A parameter in
binary format is its label's bytes, as `enum_recv` reads it, and so is
a result asked for in binary, as `enum_send` writes it.

**Not built.** `ALTER TYPE … ADD VALUE` and `RENAME VALUE` (positions
would have to move; PostgreSQL's float sort orders avoid that), a
domain or array of an enum, an enum procedure argument or PL/pgSQL
variable, `to_jsonb` of an enum, `LIKE` or a text function of one, and
`DROP TYPE … CASCADE` of a type a column has (PostgreSQL drops the column).

## Arrays

A column may be a one-dimensional array of `TEXT` or `VARCHAR(n)`
(`text[]`, `varchar(n)[]`), as Mattermost's `retentionidsfordeletion.ids`
is (#889 phase 2f). `SqlKind::TextArray`; the type's `length` is the
elements' n, 0 for `TEXT`, `kVarcharElements` for a `VARCHAR` without one.

- **Its value is its text.** A value is read as PostgreSQL 17's `array_in`
  reads it, written back as `array_out` writes it, and stored so
  (`text_array_in`): `'{ a , "b c", NULL }'` is stored
  and returned as `{a,"b c",NULL}`. A malformed literal is 22P02, an element
  past a `VARCHAR(n)`'s length 22001, as PostgreSQL reports them. A
  string constant, `DEFAULT`, or parameter takes it, a parameter in
  binary format as `array_recv` reads it (`arrays_design.md`, *Binary
  format*).
- **On the wire** its OID is `_text` (1009) or `_varchar` (1015, with the
  elements' typmod), and its text is `array_out`'s. A result asked for in
  binary is `array_send`'s: no dimension for an empty array, else one with
  lower bound 1, the has-NULL flag, the element OID (`text` or `varchar`),
  then each element's length and bytes, -1 for a NULL.
- **In a plan** it is `PhysType::TextArray`, a `bc_tarr`, which no text
  call takes: its text's byte order is not PostgreSQL's array order. It
  compares, orders, groups and joins by its array sort key, is cast to and
  from text, is built by `ARRAY[…]`, is searched by `ANY` and `ALL`, is taken by the array
  operators, subscripts and functions, and is read as
  rows by `unnest` (`arrays_design.md`, *Semantics matched*). An array where a jsonb path goes is read as one.
- **Not yet** (`arrays_design.md`, *Stages*). More than one dimension,
  dimension decoration (`'[1:2]={a,b}'`) and arrays of other types are
  0A000, and so are slices and `unnest` of an array read from a column.

## CHAR(n)

PostgreSQL's `char(n)` pads a value with spaces to `n` and ignores the
trailing spaces when it compares, converts to text or counts its
characters; `octet_length` counts them. The layer keeps the part that is
observable and stores no padding: **a `CHAR(n)` value is stored without its
trailing spaces, and returned padded to `n` code points.** The padding is
added where a result row is decoded (`Database::results`), so the embedded
API and the wire protocol return it alike (OID 1042, modifier `n + 4`); a
NULL is not padded. Every write passes
`RowWriter::set_bytes`, which cuts the spaces, and the binder cuts them from
a constant compared with or assigned to a `CHAR(n)` column. The consequences
are PostgreSQL's:

- `octet_length` of a `CHAR(n)` column is its value's bytes and one for each
  character it lacks of `n` (`Binder::padded_octets`). Of any other value of
  the type it is 0A000: `COALESCE(c, 'x')` is one byte in PostgreSQL.
- `'ab'` and `'ab   '` are one value: they compare equal, group, sort and
  `DISTINCT` together, and compare as the shorter run of the other's
  characters. Two `CHAR`s of different `n` compare the same way.
- A `CHAR(n)` beside a `TEXT` value compares as text with the `CHAR`'s spaces cut and the other's kept, as PostgreSQL's
  implicit cast does: `CHAR(10)` `'foo'` equals `TEXT` `'foo'` and differs
  from `'foo '`. Beside a `VARCHAR` PostgreSQL compares the two as
  `bpchar`, the `VARCHAR`'s trailing spaces ignored too: the binder cuts
  them (`Binder::compare_values`, an `rtrim` of the `VARCHAR` operand), so
  `ch = 'ab '::varchar` is true of `'ab'` (#900), in a select list, a
  `WHERE` and an `ON`, where the pair is a filter, never a key. So is an
  untyped literal's. A `VARCHAR` is a
  `VARCHAR(n)` value or a `::varchar` cast; a `VARCHAR` column of no length
  is stored as `TEXT` and compares as one, where PostgreSQL's compares as
  `bpchar`.
- A value of more than `n` code points is cut when the excess is only
  spaces and refused otherwise (22001, `value too long for type
  character(n)`). This is PostgreSQL's rule; `VARCHAR(n)` refuses both.
- The rules `LIKE`, `UNION` and parameters have for `TEXT` and `VARCHAR`
  are not extended to `CHAR(n)` (below). `MIN` and `MAX` of a `CHAR(n)`
  column are PostgreSQL's `max(bpchar)`: `character` of no length, the
  stored value compared without its trailing spaces and printed padded to
  `n` (`frontend_design.md`, *MIN and MAX of text*).

Refused with a message, each for a reason:

- **A primary key, `UNIQUE` or index column** (0A000). A key built from a
  parameter would keep the spaces the row cuts, and the two would not
  find each other.
- **A parameter compared with a `CHAR(n)` column** (42601), for the same
  reason: a constant is cut when the statement is bound, a parameter would
  have to be cut at run time. A parameter that is only assigned works.
- **A `CHAR(n)` column and a `VARCHAR` column joined by `USING` or
  `NATURAL`** (42601): one key encoding serves that join, and the
  `VARCHAR`'s stored trailing spaces would have to be cut.
- **A cast to `CHAR(n)`, `LIKE` on a `CHAR(n)`** (PostgreSQL's `bpchar`
  `LIKE` keeps the padding significant, which stored values do not),
  and **a set operation** that meets one and a different type.
- **A `CHAR` of no length** (`bpchar`), which PostgreSQL leaves unbounded,
  as a column's type. The one value of that type is `MIN` or `MAX` of a
  `CHAR(n)` column, and a use that would lose the `n` it prints to is
  refused (0A000).

## NAME

PostgreSQL's `name`: an identifier string of at most `NAMEDATALEN - 1`,
63, bytes (`kNameBytes`). PostgreSQL's `namein` cuts a longer value to its
first 63 bytes, fewer when the cut would split a character, and so does
the layer (`name_prefix`, in `codec/row_codec.cppm`), in each place a
value becomes a `name`:
- **Written.** `RowWriter::set_bytes` cuts every value stored in a `NAME`
  column, as it cuts a `CHAR(n)`'s spaces: a literal, a `$n`, another
  column's value through `INSERT … SELECT` or `SET`, a `DEFAULT`. The
  row builder checks it is UTF-8 first (22021), never its length.
- **Read as a `name`.** A literal compared with a `NAME` column, or cast
  `'…'::name`, is read by `from_text`, which cuts it, and a typed string
  constant cast to `name` (`'…'::text::name`) is cut by `cast_typed`; a `$n` typed `name`
  (compared with a `NAME` column, or `$1::name`) is cut by
  `Database::plan_params` before the plan runs. So a key built from either
  is the key a stored row has, and a `NAME` is a primary key, `UNIQUE` or
  index column as `TEXT` is.
- **Not cut.** A `TEXT` value compared with a `NAME` stays whole, as
  PostgreSQL's `name = text` compares it: a 70-byte text equals no
  `NAME`.

It compares, sorts, groups and keys bytewise, as `TEXT` does: PostgreSQL's
`name` has the `C` collation, the layer's one collation. Results are `name`,
OID 19, length 64. Every rule the binder has for `TEXT` and `VARCHAR`
(`is_string`) holds for it, with PostgreSQL's union resolution where it
meets another string type (`frontend_design.md`, *NAME*). The session
functions are `name` values (`frontend_design.md`, *Session functions*).
Appended as tag 17, so a catalog that holds one is closed to an earlier
build.

**Text is valid UTF-8.** The row builder refuses a `TEXT`, `VARCHAR`, `CHAR` or `NAME` value
that is not well-formed UTF-8, or holds a NUL, when it is written
(`BC_C_RANGE`, 22021), as it refuses any value outside its type; the
compiler never emits a validity check. A key value that is not UTF-8 is
refused the same way. Comparison and ordering are bytewise,
which is code-point order for well-formed UTF-8. That is the layer's one
collation, PostgreSQL's `COLLATE "C"`: an `ORDER BY` on text gives that
order, which a PostgreSQL database with another default collation does
not. Other collations' sort keys come later, in the slot the MariaDB plugin uses them: the key encoder writes a
text key part as the collation's weights, as `bytes`, and the row keeps the
original text (*Key encoding*, below). Nothing else changes when they arrive.

**Decimal.** `DECIMAL(p, s)` with p ≤ 18 fits `i64` with room to spare: the
largest 18-digit value is below 2^60. The scale is the column's, fixed in the
catalog, so a column holds every value as the same multiple of 10^−s and
`memcmp` order on the key encoding is numeric order. Assigning a value with
more fractional digits than `s` rounds half away from zero, as PostgreSQL's
cast to `numeric(p, s)` does.

**Time.** Microseconds in `i64` reach ±292 000 years; days in `i64` reach
further. `TIMESTAMP` and `DATE` values are instants and days with no time
zone; conversions between them are integer arithmetic on the day length
(`DATE` from `TIMESTAMP` is the floor division, which the compiler emits
with the adjustment for negative values that `bc_div` truncation needs).

**Time zone.** The session time zone is always UTC and the layer has no time
zone database. A `TIMESTAMP WITH TIME ZONE` literal's numeric offset (`Z`,
`+02`, `-04:30`, `+0530`, `+hh:mm:ss`, under 16 hours) is subtracted at input,
and a literal with none is UTC, as it is in a PostgreSQL session set to UTC.
Output is UTC with the `+00` suffix. A `timestamp` read as a `timestamptz`
(and the reverse) is therefore the same microseconds, and a `date` becomes
midnight UTC. `AT TIME ZONE` is not built.

## TIME WITH TIME ZONE

PostgreSQL's `timetz`: a time of day, 00:00:00 to 24:00:00, and the UTC
offset it was written with, within ±15:59:59 (PostgreSQL's bound, 22009
past it). PostgreSQL stores the two side by side in 12 bytes; the layer
packs them into one `i64` (`timetz_pack`, `catalog/catalog.cppm`):

```
(time − offset × 10^6) × 2^17 + (57599 − offset)
```

with `time` in microseconds and `offset` in seconds east of UTC. The first
term is the UTC time; the second, below 2^17, is the offset, the most
eastern first. So the integer order is PostgreSQL's `timetz_cmp` (the UTC
time, then the zone in seconds west), and two values are equal only when
both their time and their offset are: `12:00+01` and `11:00+00` are the
same instant, and differ, `12:00+01` first, as in PostgreSQL. The value is
within ±2^55, so a `TIME WITH TIME ZONE` is an 8-byte `i64` in a row and in
a key, and keys, `ORDER BY`, `MIN`, `MAX`, `DISTINCT` and `GROUP BY` take
that order with nothing added. A value `timetz_pack` cannot write (an
embedded `$n` of another integer) is "time out of range" (22008).

- **Text.** Input is a `TIME` (*Literals*' forms), optionally after a date
  PostgreSQL reads and drops (a space between them: a date joined by ISO
  8601's `T` is 22007, as in PostgreSQL), and an optional offset as a timestamptz
  takes one (`Z`, `+02`, `-04:30`, `+0530`, `+hh:mm:ss`). One with none
  is at the session's zone, UTC, offset 0. A zone name or abbreviation
  (`PST`) is 22007: the layer has no time zone database. Output is
  PostgreSQL's: the time, then the offset as `+hh`, with `:mm` and `:ss`
  only where they are not zero (`12:00:00+05:30`, `24:00:00-15:59:59`). It
  is OID 1266 on the wire, text format.
- **Precision.** 6, the microseconds it holds; above 6 is 6. Under 6 would
  round each value stored, which is not built (0A000, #866).
- **Casts and comparison.** To a `TIME` drops the offset; a `TIME`, or a
  timestamptz's UTC time, is one at offset 0, as PostgreSQL's casts read
  it in a UTC session; a `TIME` compared with one is read so. Assigned to
  a column, the same two casts apply (to a `TIME`, and from a
  timestamptz). It meets no
  date or timestamp otherwise (42846, 42883).
- **The clock.** `CURRENT_TIME[(p)]` is one, `LOCALTIME`'s reading at
  offset 0 (`frontend_design.md`, *The time*).
- **Arithmetic.** PostgreSQL's operators over it all take or give an
  `interval` or a timestamptz (`timetz ± interval`, `timetz ± time`,
  `date + timetz`); the layer has no `interval` and refuses them (42601).
  `SUM` and `AVG` of one are 42883, as there.

## Null

SQL's three-valued logic, as PostgreSQL has it:

- A comparison with a null operand is *unknown*. `WHERE` keeps a row only
  when its predicate is *true*; `unknown` is dropped like `false`. `NOT
  unknown` is `unknown`; `AND` and `OR` are Kleene's. `IS NULL`, `IS NOT
  NULL`, `IS DISTINCT FROM` are the only operators that yield a boolean
  from a null.
- Arithmetic and functions with a null operand yield null, except
  `COALESCE`, `NULLIF`, `IS [NOT] NULL` and the aggregates.
- **In keys nulls sort first.** The marker byte `0x00` precedes every
  present value's `0x01`. Under `DESC` the whole part is inverted and nulls
  sort last. So an `ORDER BY` on an index gives `NULLS FIRST` for `ASC` and
  `NULLS LAST` for `DESC`, as MariaDB and SQLite do; PostgreSQL's default is
  the reverse. Today's plans give PostgreSQL's placement for one nullable
  ordered `ASC` index part directly after the equality prefix, by scanning
  its present values and its NULL part as two ranges
  (`docs/planner_design.md`, *NULLs in an ordered part*); other nullable
  orders are refused (#533). A sort key (*Key encoding*, *Sort keys*)
  places each part's NULLs where the plan says, `FIRST` or `LAST` in
  either direction.
- **A null parameter in a key lookup matches nothing**: `WHERE id = $1`
  with `$1` null returns no rows and `UPDATE`/`DELETE` affect none. The
  compiler emits the null test before building the key.
- **A range never includes nulls.** `NULL < x` is unknown, so a scan of a
  nullable key column with no lower bound starts at the successor of the
  null part, past the null entries that sort first; a lower bound excludes
  them already through its present marker. (Under `DESC` the nulls sort
  last and the upper end is the one bounded the same way.)
- **Aggregates** skip nulls: `SUM`, `MIN`, `MAX`, `AVG` and `COUNT(x)`
  ignore null inputs; over no rows `COUNT` is 0 and the others are null.
  `COUNT(*)` counts rows.
- **`DISTINCT` and `GROUP BY` treat nulls as equal**: all null values form
  one group, which the key encoding gives for free (one marker byte, one
  group key).
- **Unique indexes treat nulls as distinct**, PostgreSQL's default: two rows
  with a null in a unique column do not collide. The compiler skips the
  uniqueness check when any indexed column of the row is null. Secondary
  index keys always carry the primary key after the index columns, so null
  entries coexist.
- A `NOT NULL` column assigned null is `bc_raise(BC_C_NOT_NULL, column_id)`;
  the compiler emits the test on the parameter, and `bc_row_end` refuses the
  row (`BC_E_LAYOUT`) if the compiler did not.

## Comparison and arithmetic

**Operands of one type compare as that type.** Integers, decimals of one
scale, timestamps, dates, times and booleans compare as `i64`; doubles as
`f64`; text and binary as bytes.

**Mixed operands convert toward the wider type**, once, before the operator:

| Left | Right | Both become |
|---|---|---|
| integer | decimal(p, s) | decimal(·, s): the integer is scaled by 10^s (`bc_mul`, checked) |
| decimal(p1, s1) | decimal(p2, s2) | decimal(·, max(s1, s2)): the smaller scale is raised (`bc_mul`, checked) |
| integer or decimal | double | double (`bc_i64_to_f64`, then a division by 10^s for a decimal; exact only below 2^53) |
| boolean | integer | integer, 0 or 1 |
| date | timestamp | timestamp: days × 86 400 000 000 |

Anything else is a type error at bind time: there is no implicit conversion
between text and a number, or between a time and a number.

**Integer arithmetic is checked.** The subset has no raw integer operators;
the compiler emits the helpers, which set `BC_E_ARITH` and return zero on:

| Helper | Raises on |
|---|---|
| `bc_add`, `bc_sub`, `bc_mul` | the mathematical result outside `i64` |
| `bc_add_bigint`, `bc_sub_bigint` | the same, for a BIGINT column's `SET col = col ± $n`: `BC_C_RANGE` "bigint out of range" (22003), as the row builder's check of a narrower type |
| `bc_div` | a zero divisor; `INT64_MIN / −1`. Truncates toward zero, as C and PostgreSQL do. |
| `bc_mod` | a zero divisor. The result takes the dividend's sign; `INT64_MIN % −1` is 0. |
| `bc_neg` | `INT64_MIN` |
| `bc_f64_to_i64` | NaN, or a value outside `i64` after truncation toward zero |

`BC_E_ARITH` ends the plan and is reported to the client as a numeric
overflow or a division by zero; the compiler does not retry it.

**Decimal arithmetic** is integer arithmetic on the scaled values with a
result scale fixed by the operator: `+` and `−` keep the common scale; `×`
has scale s1 + s2; `÷` has the common scale, computed as (a × 10^s) ÷ b and
rounded half away from zero, which the compiler emits with `bc_mul`,
`bc_div` and `bc_mod`. Any intermediate outside `i64` is `BC_E_ARITH`:
a product of two 18-digit values is one, and the layer says so rather
than widening. Assignment to a column rounds to the column's scale and
range-checks the integer digits (*Types*).

**Double arithmetic is plain IEEE 754.** `+ − × ÷` are the C operators, the
plan language allows them, and every input has a defined result: `1.0 / 0.0`
is infinity and `0.0 / 0.0` is NaN. PostgreSQL raises on a double division
by zero and the layer does not; it is the one place where the IEEE result is
kept, because the subset has no way to raise a numeric error from a double
expression and a branch per division is not worth the case. Comparison
follows PostgreSQL: NaN equals NaN and is greater than every other value,
including infinity, so sorting, `MAX` and the key encoding agree. `−0.0`
equals `0.0`.

**Text and binary compare bytewise** (`bc_bytes_cmp`), the memcmp order,
which the key encoding reproduces. Equality is `bc_bytes_eq`; `LIKE 'abc%'`
on a key column becomes a prefix scan (`bc_bytes_prefix` on a row column).

**Casts.** `CAST` exists between: integer and double (`bc_i64_to_f64` is
always defined; `bc_f64_to_i64` truncates and raises as above); integer and
decimal (scaling, checked; decimal to integer truncates toward zero);
decimal and double; boolean and integer (0 and 1; any non-zero integer is
true); timestamp and date (floor and multiplication); text and binary
(identity, with the UTF-8 check on the way to text, done by the runtime).
Casts to and from text (`'42'::INTEGER`, `now()::TEXT`) are not supported.
A string literal is read as the type it meets, with that type's input
function, when the statement is bound (`frontend_design.md`, *Literals*).

## The function library

The compiler may emit these. Each is either an operator the
language has, or a helper declared in `bc_plan.h`, or a value the runtime
binds as a hidden parameter. Helpers not yet declared are added to the
header, with tests, by the compiler PR that first emits them (#492); this
document fixes the set, not the signatures.

| Function | How |
|---|---|
| `COALESCE`, `NULLIF`, `CASE`, `IS [NOT] NULL`, `IS DISTINCT FROM` | `if`/`else` in the plan |
| `ABS`, `GREATEST`, `LEAST` on numbers | comparisons and `bc_neg` |
| `COUNT`, `SUM`, `MIN`, `MAX`, `AVG` | locals when the scan's order groups the keys, `bc_agg_*` otherwise; `SUM` of integers is checked |
| `OCTET_LENGTH` on bytes and text | a helper |
| `LENGTH` (code points), `SUBSTRING` (by code point), `||`, `CONCAT` on text | helpers that walk UTF-8 in the API, not in the plan: the subset has no counted loop |
| `SUBSTRING` by byte, `||` on `BYTEA` | the same helpers on bytes |
| `TRANSLATE` on text | `bc_translate` |
| `to_tsvector`, the `tsquery` functions, `@@`, ranks, headlines and the operators of both types | `bc_tsv_*`, `bc_tsq_*` and `bc_ts_*` (`plan_api_design.md`, *Text search in the plan API*) |
| `CURRENT_TIMESTAMP`, `NOW()`, `CURRENT_DATE` | a hidden parameter the runtime binds at `bc_ctx_begin`: a plan cannot see the clock, so every call in one statement sees one instant. Built for `CURRENT_DATE`, `LOCALTIME` and `LOCALTIMESTAMP`, as a hidden parameter bound by the API at each run, not by the plan API (`frontend_design.md`, *The time*); `CURRENT_TIMESTAMP[(p)]` and `NOW()` are `TIMESTAMP WITH TIME ZONE`, `CURRENT_TIME[(p)]` `TIME WITH TIME ZONE` |
| `EXTRACT(field FROM x)` of a date, time or timestamp | `bc_extract`: integer arithmetic on the day count or microseconds and the civil-date helper, the result a `DECIMAL`'s scaled value (built: `frontend_design.md`, *The dialect*) |
| `DATE_TRUNC` to a day or coarser | integer arithmetic on the microsecond value and a civil-date helper |
| `CAST` | *Casts*, above |

Excluded: `UPPER`, `LOWER`, `TRIM`, `POSITION`, `LIKE` beyond a
prefix, regular expressions (all need character semantics or a collation);
`ROUND`, `TRUNC`, `FLOOR`, `CEIL` on doubles (arithmetic on doubles stays
plain); `RANDOM`, sequences and `gen_random_uuid` (a plan is pure); text
formatting and parsing functions; window functions; `ARRAY_AGG` of other
than text (`arrays_design.md`) and `STRING_AGG`. Each is an addition to the library, none changes a type.

## Key encoding

Every key is `namespace(1) id(4, big-endian) parts…`. Parts are encoded so
that `memcmp` order on the whole key is the typed order of its parts, and so
that the key parses back into its parts without a length prefix. The
namespaces are `0x01` catalog, `0x02` table rows, `0x03` index entries.

| Part | Encoding |
|---|---|
| nullable marker | One byte before a nullable part: `0x00` null, `0x01` present. A null part is the marker alone. A non-nullable part has no marker. |
| `i64` | Big-endian two's complement with the sign bit flipped, at the column's declared width: 2 bytes for `SMALLINT`, 4 for `INTEGER` and `DATE`, 8 for every other integer type. |
| `f64` | The IEEE 754 bits, big-endian; a positive value (sign clear) has its sign bit flipped, a negative value every bit flipped. Before encoding `−0.0` becomes `0.0` and every NaN becomes the one quiet NaN `0x7FF8000000000000`, so equal values make equal bytes and NaN sorts above `+∞`, as *Comparison* orders it. Decoding returns those canonical values. A `REAL` part is its `float` rounding's 32 bits by the same transform, its NaN `0x7FC00000`. |
| `bool` | One byte, `0x00` false, `0x01` true. |
| `bytes` | Every `0x00` byte becomes `0x00 0xFF`; the part ends with `0x00 0x00`. Self-delimiting: a decoder reads to the first `0x00` not followed by `0xFF`. A string sorts before every string it is a prefix of, and the two-byte terminator keeps that true whatever the next part's first byte is: `0x00 0x00` is below `0x00 0xFF`, which is the smallest thing a longer string can continue with. |
| `array` | Each element is `0x20`, its bytes and `0x00`, a NULL one `0x30`; the part ends with `0x10`. An element holds no NUL byte, so the part delimits itself (`arrays_design.md`, *The array sort key*). |
| `DESC` part | The part's bytes as above, marker included, with every bit inverted. Decoding inverts byte by byte before interpreting, so the part stays self-delimiting. Nulls sort last. |

Integer SQL types of every width, decimals, timestamps, dates and times
(with a time zone too, packed for it: *TIME WITH TIME ZONE*) are
`i64` parts; the order they need is the integer order of their stored value,
which the sign flip gives at any width. Text is a `bytes` part, compared as bytes; when
collations arrive, a text part under a non-binary collation is the collation's sort key
(its weights) written as `bytes`, the row holding the original text. This is
the slot the plugin's `key_format` 2 uses for `CHARSET_INFO::strnxfrm`
weights, and the decoder for such a part returns the weights, not the text:
a covering read of a collated text column goes to the row.

**Integer parts at their declared width.** A `SMALLINT`, `INTEGER` or
`DATE` part takes 2 or 4 bytes, a `REAL` 4, where every one took 8 before
#780: an `order_line` key of TPROC-C is 17 bytes, not 37. A part's width is
its column's, so a row's value always fits its key, and an index entry's
primary-key suffix is the row key's. A value from anywhere else must fit
too, and does:

- A parameter is checked against its column's type before the plan runs
  (*Types*), and `$n ± k` against `INTEGER`, the only type it is compared
  with.
- A join keys the inner side only by a column whose part holds every value
  of the column it is compared with (`keyable`, below). The binder joins
  only columns of one type today, so every join it binds passes; one that
  did not would be a filter of the inner rows, not a key.
- A scalar subquery's value may be a wider integer than its column
  (`int_col < (SELECT COUNT(*) …)`), and past the column's range a narrow
  part cannot hold it, nor bound a range with it: clamping to the edge gets
  one side of every operator wrong. The binder types such a parameter as
  the subquery's own type, under `ANY` and `ALL` too, and the search keys
  only a comparison whose operand's width fits the part (`keyable`): this
  one is a filter on the row, compared as 64-bit integers, as PostgreSQL compares `int4` with
  `int8`. A subquery of the column's width still keys the lookup.

Behind those, `key_put_i64` refuses a value past its part's width and
writes nothing; the plan API's key builder then answers `bc_key_fits` false
and `bc_key_end` `BC_E_LIMIT`, and `bc_key_param` or `bc_key_params` given
such a parameter is `BC_E_LIMIT` too, so no key is ever truncated. A `DECIMAL`
part stays 8 bytes: a parameter compared with a `DECIMAL(p, s)` is typed
without its precision (*Types*), so its key must hold any `i64`. Sort and
group keys (`bc_sort_key_*`, `bc_col_key`) are never stored and keep 8-byte
integer parts.

**Sort keys.** A sort key (`bc_sort_key_*`, `plan_api_design.md`, *Sort
keys*) is what a sorter orders by, never stored and never an engine key: no
namespace or id, and parts the plan chooses, each with a direction and a
NULL placement. Every part starts with a marker byte that is never
inverted: `0x01` before a value, and a NULL is its marker alone, `0x00`
for `NULLS FIRST` or `0x02` for `NULLS LAST`. The value follows as a
non-nullable part of the table above, inverted under `DESC`. So NULL
placement does not depend on direction, and `memcmp` order on the key is
PostgreSQL's `ORDER BY` order part by part: `i64` in integer order, `f64`
in PostgreSQL's `float8` order (`−0.0` equal to `0.0`, NaN equal to NaN
and above `+∞`), `false` before `true`, and `bytes` bytewise, a value
before every value it is a prefix of, as `BYTEA` and `TEXT COLLATE "C"`
order. The `bytes` terminator keeps a part's end its own, so a tie on one
part leaves the order to the next. A sort key does not parse back: the
plan keeps each part's type and placement the same in every row.

**Why not the plugin's variable-length formats.** The plugin has been
through three: a 2-byte length prefix before the bytes, which sorted by
length; a value-ordered form that pads every part to its declared width and
moves the length behind the bytes, which needs a padding rule per collation
and stores the width whatever the value's length; and collation weights with
a trailing length under `NO PAD`. The escaped, terminated form above sorts
by value, stores no width, needs no padding rule, and under a binary
comparison two values are equal if and only if their bytes are, so nothing
has to be trimmed. The sign flip, the IEEE transform and the `DESC`
inversion are the plugin's, unchanged.

**A secondary index key** is `0x03 index_id(4)` followed by the index
columns as parts (nullable where the column is, `DESC` where the index says
so) followed by the primary key's parts, encoded exactly as they are in the
row key. `0x02 table_id(4)` plus that suffix is the row key, which is how
`bc_scan_row` finds an entry's row.
Because every part is self-delimiting, the suffix is found by skipping the
index columns with the index's catalog layout, and `bc_key_part_*` decodes
any part by position, index columns first. The prefix is `0x03 index_id`,
not the plugin's `0x03 table_id index_id`: index ids are global, so the
table id would add four bytes and no information
(`docs/catalog_design.md`, *Secondary-key prefix*).

**`bc_key_successor`** of a prefix is the smallest key above every key that
starts with it: the last byte below `0xFF` incremented and everything after
it dropped. A prefix that is all `0xFF` has no successor and yields the empty
view, which `bc_scan_open` reads as "to the end". A partial key is a prefix
of every key that extends it, so `[key, successor(key))` is the range of a
`WHERE col = $1` on the first index column, and `[successor(key(a)), …)` is
`col > a`; there is no exclusive-low or inclusive-high flag.

**Limits.** A key over 65 535 bytes, the engine's hard ceiling, is
`BC_E_LIMIT` at `bc_key_end`; a key over the engine's configured limit
(`max_key_bytes`, 4096 by default) is `BC_E_LIMIT` at commit. A text key
part escapes each `0x00`, so its encoded length is at most twice its bytes
plus two.

**Decoding is total.** `KeyReader` reads a part of a given layout or reports
the key malformed: a truncated part, a marker that is neither `0x00` nor
`0x01`, a `0x00` in a bytes part followed by anything but `0x00` or `0xFF`.
It never reads past the key, and once a key is malformed every later read
fails too.

## Row format

```
u16   layout_generation   ; which offset table decodes this row
u16   bitmap_bytes        ; size of the null bitmap, 1 to 32,767, in the low 15 bits;
                          ; bit 15 set: var_end entries are u32, else u16
u16   var_table           ; offset of var_end: where the fixed region ends
u16   nvar                ; entries in var_end
u8[]  null_bitmap         ; bit set = present, indexed by permanent column id
      fixed columns       ; each at its declared width, at permanent offsets, little-endian
u16[] or u32[] var_end    ; nvar end offsets, relative to the start of var data
u8[]  var data
```

The header is 8 bytes. A fixed column takes its type's width
(`fixed_width`): `BOOLEAN` 1 byte, 0 or 1 (a decoder reads any non-zero
byte as true); `SMALLINT` and `DECIMAL(p ≤ 4)` 2; `INTEGER`, `DATE` and
`DECIMAL(p ≤ 9)` 4; `REAL` 4, its `float`'s bits; `BIGINT`, `DECIMAL(p ≤
18)`, `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `TIMETZ` and `DOUBLE PRECISION` 8. Integers
are two's complement, sign-extended on read; a `REAL` is widened to the
`double` it was rounded from, exactly. Fixed columns are packed, with no
padding. Variable column `k` occupies `[var_end[k−1], var_end[k])` of the
var data, with `var_end[−1]` taken as 0. All integers are little-endian.
The row sits at an arbitrary offset in a record or an arena, so decoders
copy bytes and nothing depends on alignment.

**A width is never a truncation.** The row builder checks a value against
its column's declared type before the codec sees it (*Types*), and a value
of the type fits the width: `DATE`'s range is PostgreSQL's, which fits 32
bits, and a `DECIMAL(p, s)` holds fewer than `10^p` units. `RowWriter`
checks again and refuses an integer past its column's width rather than
cut it.

**`var_end` is 2 bytes while it can be.** A row whose variable data is at
most 65,535 bytes writes 2-byte `var_end` entries and clears bit 15 of
the bitmap's size field; a larger one writes 4-byte entries and sets it. The writer knows the data's
length before it writes the header, so the choice costs nothing, and a
`stock` row of TPROC-C, eleven variable columns, saves 22 bytes.

**Columns have permanent ids and positions.** A column's id is its bit in
the bitmap and is never reused. Its position, a byte offset for a fixed
column or a slot for a variable one, is assigned when the column is added
and never changes within a layout generation. New columns append to their
region; a dropped column leaves its position reserved. A type change is a
new column, so a column's width never changes either: the width follows
from the declared type, which is the column's for life.

**The bitmap says present.** A column whose bit is set has a value at its
position; a column whose bit is clear is null, whether the writer set it
null or did not know the column. That second case is what makes short rows
work: a row written before a column was added has the column's bit clear
and reads as null with no further test. `bc_col_null(row, col)` answers from
the bit, once the column is known not to be damaged (below). One decoder,
`row_column`, reads every column of a stored row, and says it is absent, a
value, or malformed. Absent is a clear bit, or no bit: NULL. Malformed is a
header that does not parse, or a set bit for a column the row does not
hold: a fixed column past the fixed region, a variable slot past `nvar`, or
a `var_end` that runs past the row. Malformed is `BC_E_CORRUPT` on every
path that reads a column (`bc_col_*`, `bc_emit_col`, `bc_row_from`, a
key built from a row, SQL results, `Database::table_rows`), never read as 0,
empty or NULL (#520). Plans name columns by id, and the runtime maps an id to its position and width; the decoder still refuses an
offset inside the header or bitmap, a column that runs past the fixed
region, and a width its type is never stored in. Nothing is read past the
end.

**The row's length is its record's.** The header holds no length: the
engine hands every row over with its length, so a stored one would only
repeat it. What a stored length caught, a row cut short or one with bytes
past its end, the last `var_end` catches instead: the variable data must
end exactly where the row does (`var_table + entry × nvar + var_end[nvar − 1]`,
or the end of the `var_end` table when there are no variable columns), or
the header does not parse. That is one load, so the check stays constant
time.

**The bitmap is sized at create, with a ceiling.** `bitmap_bytes` is the
fewest bytes that hold every column id of the table with at least 16 ids to
spare, fixed when the layout generation is created; its size is 15 bits of
the header, so a table's ids stop near 262,000, and one that needs more is
refused at create. The bit it leaves picks the `var_end` width, so the
header stays 8 bytes. Adding a column uses the next id; when the next id has no bit, `ADD
COLUMN` is refused until an `ALTER TABLE … REBUILD` starts a new generation
with a larger bitmap. The size is in the row so that every structural check
is local to the row: the fixed region starts at `8 + bitmap_bytes`, the
var_end table at `var_table`, the var data after `nvar` entries of 2 or 4
bytes, and each is checked against the row's length. The sizes in the
header exist for the same reason: appending a fixed column lengthens the
fixed region, so a reader holding an older layout's constants cannot find
`var_end` from them; the row says where it is.

**Header or trailer.** The alternative weighed was a trailer: `var_table`
and `nvar` at the row's end, read backwards from its length. The two carry
the same bytes. A writer gains nothing from the trailer: `var_table` and
`nvar` come from the layout, known before the first byte is written, and the
var_end offsets are not known until the variable data is laid out in either
design. A reader loses a little: a row cut short loses its description with
its tail, where a header survives truncation and names what is missing. So
the fields are in the header.

**A row may pass 64 KiB.** The 4-byte `var_end` entries take a row past it,
up to the engine's value limit: 256 MiB less a byte as a hard ceiling,
enforced by `bc_row_end` as `BC_E_LIMIT`, and the configured
`max_value_bytes`, enforced by the engine at commit. `var_table` stays u16:
it bounds the fixed region and the bitmap together, and a layout that would
pass it is refused at create, or its `ADD COLUMN` until a `REBUILD`.

**The format is versioned through the catalog.** A row carries no format
version of its own: every row belongs to a table, and every table's record
in the catalog carries the record format, which names the row format its
positions are for. This row format, and the key encoding above, are those
of record format 7 (#780). Formats 1 to 6, whose rows put every fixed column
in an 8-byte word under a 12-byte header and whose keys put every integer
in 8 bytes, are refused when the catalog loads, with an error that says the
database is from an earlier build, so no row or key of theirs is ever
decoded under this format (`catalog_design.md`, *Serialization*).

**Why the narrow format (#780).** The 8-byte words cost the layer about a
third more bytes per write than the MariaDB plugin on the same TPROC-C
data: an `order_line` record was 176 bytes against the plugin's 105, its
value 120 (12 header, 8 bitmap, 72 fixed, 4 `var_end`, 24 data) and its key
37 against 21. With declared widths it is 108 bytes, its value 72 (8 header,
4 bitmap, 34 fixed, 2 `var_end`, 24 data) and its key 17, and the rows a
New-Order writes take 5,162 bytes where they took 6,690 (`sql_layer_bench`
prints each table's). The plan language keeps one
integer type; only the codec knows widths, so nothing above it changed. A
narrower format must not cost more CPU than it saves: the decoder reads a
width it already holds in the column's slot, with one fixed-size load per
width. In process (`sql_layer_tprocc`, 4 warehouses, 4 threads, 60 s, two
runs each, one machine), a load's `.data` went from 538 MB to 398 MB, the
bytes written per transaction from 4,524 to 3,430 (−24%), and CPU per
transaction stayed within the runs' noise (484 µs before, 478 after);
throughput moved within the same noise. A column read costs about 2 ns
more in `sql_layer_bench`, the row's end checked on every read.

**Generations.** `layout_generation` names the offset table that decodes the
row. A plan's constants are its own generation's; a row of another
generation is `BC_E_LAYOUT` to `bc_row_from` and takes the catalog's slow
path for reads, which is not built yet (#503). Rebuilds are rare and
explicit, and updates rewrite rows into the current generation.

**Result rows** use the same format with a layout derived from the plan's
`result_types`: column `i` has id `i`, is nullable, and is a fixed column
or a variable one by its type, at the width of `plain_sql_type`'s type
(`BIGINT`, `DOUBLE PRECISION`, `BOOLEAN`). The runtime decodes them with
that layout.

## What the plugin adopts

Deferred (#488). The plugin keeps its own key and row codecs. It would adopt
the shared ones as
it adopted its last two key formats: a new per-table `key_format` value
means "the shared key encoding" and a new row-format version means "the
shared row format"; new tables use them and existing tables keep theirs
until `ALTER TABLE … FORCE`. No flag day, and a database written through
MariaDB becomes readable by the sql-layer table by table. What that costs
the plugin is in the plugin: a conversion of `key_copy()` and `record[0]`
layouts into the codec's neutral input, a mapping from MariaDB's types onto
the physical types above, and the collation weights taken from
`CHARSET_INFO` and written as `bytes` parts. The sql-layer gains nothing
from the plugin and includes nothing of it; the plugin links the sql-layer's
archive through a header bridge (#488).

Two things the codec does not decide, the catalog does
(`docs/catalog_design.md`): index keys are prefixed by the index
id alone, and an index records `DESC` per part and whether it is unique. A
unique index has the same entries as any other; its check is a scan of the
index-part prefix. The codec takes a `KeyPart{type, nullable, desc}` per
part and is indifferent to the prefix.

## Validation

Property tests in `tests/codec_test.cpp`, each over thousands of random
values with the edges mixed in:

- every part type round-trips through `KeyReader`, with and without a
  marker, `ASC` and `DESC`;
- `memcmp` order on encoded keys equals the typed order, for each type and
  for composite keys with ties on the leading parts: negative integers,
  negative and special doubles (`±0.0`, `±∞`, NaN), prefixes of byte
  strings, nulls first under `ASC` and last under `DESC`;
- sort keys (`tests/plan_sort_key_test.cpp`) sort as PostgreSQL's `ORDER
  BY` orders, for each type, direction and NULL placement and for keys of
  several parts, with `±0.0`, NaN, `±∞`, the empty string, embedded zero
  bytes and prefixes among the values, and equal keys exactly where
  PostgreSQL sees equal values;
- `bc_key_successor` bounds every key under its prefix;
- a key cut at any byte, or with a bad marker or escape, is reported, not
  over-read;
- `SMALLINT`, `INTEGER` and `DATE` parts take 2 and 4 bytes, order and
  round-trip at their range's edges, and refuse a value one past it; a
  `REAL` part orders as its `float` rounding in 4 bytes;
- rows of every physical type round-trip, every column type takes its
  declared width and holds its range's edges, an integer past its width is
  refused, a row written before a column was added reads the column as
  null, a row written after reads under the older layout, the bitmap
  ceiling refuses the column that has no bit, `var_end` turns to 4 bytes
  past 64 KiB of variable data, a bitmap past 255 bytes reads, and a row
  over the limit, cut short or longer than its variable data is refused.

`tests/plan_api_types_test.cpp` checks that an integer past its key part's
width makes `bc_key_fits` false and the key `BC_E_LIMIT`, never a key cut
short, and `tests/api_test.cpp` that a database of an earlier format does not
open, and the one place a value can be wider than its key part: an `INTEGER` and a `SMALLINT` key compared with a `BIGINT` or
`INTEGER` subquery's value past their range, under every operator.

The plan API's tests (`tests/plan_api_test.cpp`) cover the calls on top:
`bc_key_part_*` on an index scan, `bc_raise` and the duplicate-key path,
scans with empty bounds and in reverse, the `f64` and `bool` calls, and
every fault path (`BC_E_HANDLE` on a wrong part, a stale view, a raised
error that is not retried).
