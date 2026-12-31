# ByteCaskDB File Format Reference — V02

This document specifies the V02 on-disk format for ByteCaskDB databases. It is
the authoritative reference for anyone who needs to read, write, or validate
ByteCaskDB files outside the engine itself.

## Database Directory Layout

A ByteCaskDB database is a directory containing pairs of files sharing the same
stem:

```
my_db/
├── data_20260407123456_a7f2b31e6c04d915_V02.data   ← active data file (append-only)
├── data_20260407123455_3b1e04c9f7a2e8b0_V02.data   ← sealed data file (read-only)
├── data_20260407123455_3b1e04c9f7a2e8b0_V02.hint   ← companion hint file (read-only)
├── data_20260407123454_c904f18255de7a63_V02.data
├── data_20260407123454_c904f18255de7a63_V02.hint
└── ...
```

| Extension    | Role |
|--------------|------|
| `.data`      | Stores the full key and value for every write operation. Append-only during normal operation. |
| `.hint`      | Compact index for a sealed data file. Stores the key and file offset, but not the value. Used to rebuild the in-memory key directory at startup without re-reading values. |
| `.data.tmp`  | Partial data file being written by vacuum. Discarded at startup. |
| `.hint.tmp`  | Partial hint file being written. Discarded at startup. |

### File Naming

```
data_{YYYYMMDDHHmmss}_{RRRRRRRRRRRRRRRR}_V{XX}
```

| Field              | Description |
|--------------------|-------------|
| `YYYYMMDDHHmmss`   | UTC timestamp at second precision. Records when the file was created on disk — **not** the age of its content. After vacuum, a file may contain entries much older than its timestamp. |
| `RRRRRRRRRRRRRRRR`   | 8-byte random hex salt (16 characters). The timestamp only separates files by the second, so within one second the salt separates them alone; 64 bits keeps a repeat negligible (~1e-13 at 2,000 files in one second). Drawn per file from the system entropy source, not from a seeded PRNG. |
| `V{XX}`            | File format version. `V02` is the current version (20-byte CRC-protected file header carrying `vacuum_floor`; V01 files are not read). |

The timestamp is a human-readable debug hint. Filename ordering carries no
semantic meaning for content ordering — entry sequence numbers inside the files
are the authoritative ordering mechanism. Each data file has at most one
companion hint file with the same stem.

A stem is never reused. Reusing one would reopen a sealed file for write, and
entries appended past its end are invisible to recovery, because a file that
already has a `.hint` is skipped by hint generation. The salt makes a repeat
negligible; the engine does not rely on that alone, and refuses the name
outright: every data file is created with `O_EXCL`, any stem with an existing
`.hint` is rejected, and vacuum claims its final name atomically rather than
replacing whatever is there. Any of those firing aborts the process — see
*Fatal invariants* in [`CONTRACT.md`](../CONTRACT.md).

Salt width is not part of the parsing contract. Recovery validates the 20-byte
V02 header and keys on the `V{XX}` suffix without parsing the stem's interior,
so salt-length changes do not depend on a fixed stem length.

Examples:
- `data_20260407123456_a7f2b31e6c04d915_V02.data`
- `data_20260407123456_a7f2b31e6c04d915_V02.hint`

---

## EntryType

Both file formats share the same entry type discriminant:

| Value | Name        | Description                                    |
|-------|-------------|------------------------------------------------|
| 0x01  | `Put`       | Standard key-value write.                      |
| 0x02  | `Delete`    | Tombstone — the key is present, value is empty. |
| 0x03  | `BulkBegin` | Start-of-batch marker — key and value are empty. |
| 0x04  | `BulkEnd`   | End-of-batch marker — key and value are empty.  |
| 0x05  | `RangeDel`  | Range tombstone — key is start_key, value is end_key. Deletes all keys in [start, end). |
| 0x06  | `ChangeMarker` | A promotion — key is empty, value is the marker's 8-byte id. Names the history from this sequence on. |

A zero byte in the `EntryType` field always means corrupt or uninitialized
storage. No valid type maps to 0, so the scanner can detect truncated writes
without a separate magic number. Any other value outside this table is
damage: the scanner stops at it as it does at a failed CRC, so in the newest
file it is cut with the tail, and anywhere else the open is refused.

Every type appears in both files. A hint file carries `BulkBegin` and
`BulkEnd` with no key, and a `ChangeMarker` with its id (see the hint entry
extensions below).

---

## Data File Format (`.data`)

Every `.data` file starts with a fixed 20-byte CRC-protected file header
(`kDataFileHeaderSize = 20`), followed by an append-only stream of entries
starting at byte offset `20`. Entries are never modified or removed in place.

### File Header Layout (20 bytes)

```
 ┌─────────────────────────────────────────────────────┐
 │  0 –  3   magic         4 bytes  "BCDF"             │
 ├─────────────────────────────────────────────────────┤
 │  4 –  7   version       u32 LE   2                  │
 ├─────────────────────────────────────────────────────┤
 │  8 – 15   vacuum_floor  u64 LE   8 bytes            │
 ├─────────────────────────────────────────────────────┤
 │ 16 – 19   crc32c        u32 LE   4 bytes (over 0–15)│
 └─────────────────────────────────────────────────────┘
```

| Offset | Size | Field          | Type   | Description |
|--------|------|----------------|--------|-------------|
| 0      | 4    | `magic`        | bytes  | ASCII `"BCDF"` (`0x42 0x43 0x44 0x46`) |
| 4      | 4    | `version`      | u32 LE | Format version (`2`) |
| 8      | 8    | `vacuum_floor` | u64 LE | Highest decision sequence compacted into (or dropped by) this file; `0` on active files |
| 16     | 4    | `crc32c`       | u32 LE | CRC-32C (Castagnoli) over bytes `0..15` |

A sealed `.data` file of exactly 20 bytes with `vacuum_floor > 0` is a
header-only floor file: it holds zero entries and records that vacuum dropped a
whole file at or below `vacuum_floor` when no other remaining sealed file
carried a floor at least that high.

### Entry Layout

```
 ┌─────────────────────────────────────────────────────┐
 │  0 –  7   sequence     u64 LE   8 bytes             │
 ├─────────────────────────────────────────────────────┤
 │  8        entry_type   u8       1 byte              │
 ├─────────────────────────────────────────────────────┤
 │  9 – 10   key_size     u16 LE   2 bytes             │
 ├─────────────────────────────────────────────────────┤
 │  11 – 14  value_size   u32 LE   4 bytes             │
 ├─────────────────────────────────────────────────────┤  ← 15-byte fixed header
 │  15 – …   key data              key_size bytes      │
 ├─────────────────────────────────────────────────────┤
 │  … – …    value data            value_size bytes    │  (0 for Delete/BulkBegin/BulkEnd)
 ├─────────────────────────────────────────────────────┤
 │  last 4   crc32c       u32 LE   4 bytes             │
 └─────────────────────────────────────────────────────┘
```

Total entry size: `15 + key_size + value_size + 4` bytes.

### Header Fields

| Offset | Size | Field        | Type   | Constraints | Description |
|--------|------|--------------|--------|-------------|-------------|
| 0      | 8    | `sequence`   | u64 LE | Globally monotonic, never 0 | Log Sequence Number (LSN) |
| 8      | 1    | `entry_type` | u8     | One of the values in the EntryType table | Entry kind |
| 9      | 2    | `key_size`   | u16 LE | 0 for `BulkBegin`/`BulkEnd`/`ChangeMarker`; 1–65535 otherwise | Key length in bytes |
| 11     | 4    | `value_size` | u32 LE | 0 for `Delete`/`BulkBegin`/`BulkEnd`; 8 for `ChangeMarker`; for `RangeDel`, holds `end_key` length | Value length in bytes |

**Hard limits**: The wire format imposes absolute ceilings of 65,535 bytes for keys (u16) and 4,294,967,295 bytes for values (u32); the engine's in-memory packing lowers the value ceiling to 268,435,455 bytes (2^28 − 1), and a data file's entries all start below 2^32 bytes. The engine enforces configurable limits via `Options::max_key_bytes` (default 4 KiB) and `Options::max_value_bytes` (default 4 MiB), validated at the API boundary before any data is written to disk.

### Trailing CRC

| Offset from entry start              | Size | Type   | Description |
|--------------------------------------|------|--------|-------------|
| `15 + key_size + value_size`         | 4    | u32 LE | CRC-32C (Castagnoli) over all preceding bytes of this entry (header + key + value) |

The CRC is placed at the **end** of the entry so both write and read can proceed
in a single pass: write all fields and accumulate the checksum in one loop, then
append it.

### Log Sequence Number (LSN)

The LSN is a **globally monotonic** counter across all data files and engine
sessions. It is never per-file. This is a correctness invariant: recovery
determines which of two entries for the same key is fresher by comparing LSNs
from potentially different data files. A per-file counter reset would allow
stale data to silently overwrite live data.

On startup, the engine scans all hint files to find `max_lsn`, then seeds new
writes at `max_lsn + 1`.

### Atomic Batch Framing

`apply_batch` wraps its writes in `BulkBegin`/`BulkEnd` markers. Both markers
have empty key and value (`key_size = 0`, `value_size = 0`). A batch that is
not closed by a matching `BulkEnd` before a crash is discarded entirely during
recovery — no partial-batch entries enter the key directory.

### Range Tombstone (RangeDel)

A `RangeDel` entry reuses the standard entry layout. The `key` field holds the
start key (inclusive bound) and the `value` field holds the end key (exclusive
bound). The semantics are `[start, end)` — a key `k` is deleted iff
`start <= k < end`.

On disk: `entry_type = 0x05`, `key_size = start_key length`,
`value_size = end_key length`. Entry size: `15 + start_key_size + end_key_size + 4` bytes.

### Size Constants

| Constant              | Value | Meaning |
|-----------------------|-------|---------|
| `kDataFileHeaderSize` | 20    | Fixed `.data` file header (magic + version + vacuum_floor + CRC) |
| `kHeaderSize`         | 15    | Fixed leading entry fields |
| `kCrcSize`            | 4     | Trailing entry CRC |

---

## Hint File Format (`.hint`)

Hint files are compact companion files to sealed data files. Each entry stores
enough metadata and the full key to reconstruct the in-memory key directory
without reading value bytes. `Put`, `Delete` and `RangeDel` entries are
written, `BulkBegin`/`BulkEnd` markers are carried through with no key, and a
`ChangeMarker` with no key and its id, so recovery rebuilds the engine's list
of markers from hints alone.

Ordering: the keyless markers, change markers and the range tombstones come
first, in data-file append order, then the `Put` and `Delete` entries sorted by key
ascending and, within one key, by sequence descending. One key may appear more
than once — the file is not deduplicated. Sorting is what lets recovery
bulk-load the key directory instead of inserting key by key, and it costs one
buffer per data file at hint-generation time, bounded by `max_file_bytes`.

A range tombstone's key is a range bound rather than a key of the file, so it
stays out of the sorted run where deduplicating by key could collide it with a
real key. Nothing depends on the order regardless: every reader resolves
entries by sequence, never by position, so a sorted hint file and an unsorted
one describe the same key directory.

### File Layout

The entries are stored in zstd frames, between a header and a trailer:

```
 ┌──────────────────────────────────────────────────────┐
 │  Header  (16 bytes)                                  │
 ├──────────────────────────────────────────────────────┤
 │  zstd frame 0  (entries, ~16 KiB before compression) │
 ├──────────────────────────────────────────────────────┤
 │  zstd frame 1                                        │
 ├──────────────────────────────────────────────────────┤
 │  ...                                                 │
 ├──────────────────────────────────────────────────────┤
 │  Trailer: ~CRC-32C  (4 bytes)                        │
 └──────────────────────────────────────────────────────┘
```

| Offset | Size | Field      | Value |
|--------|------|------------|-------|
| 0      | 8    | `magic`    | `"BCHINTZ"` followed by `0x81` |
| 8      | 1    | `version`  | 1 |
| 9      | 1    | `codec`    | 1 = zstd |
| 10     | 6    | reserved   | zero |

Each frame is a standard zstd frame (level 1) holding a whole number of
entries, cut once the entries reach 16 KiB (`kHintFrameBytes`), and recording
its decompressed size in its frame header. Frames are not indexed in the
file: a reader finds them by walking them one after another. Decompressed back to back, the frames are the
entries below, in the order above; compression changes how a hint file is
stored, not what it says.

The trailer is verified by `OpenForRead` before any entry is handed out: it
reads the whole file once, feeding the CRC as it goes, and checks the trailer
before it returns. A file whose version or codec the reader does not know is
refused like a damaged one, and rebuilt from its data file.

**Uncompressed layout.** Hint files written before compression hold the
entries back to back from offset 0, followed by a plain CRC-32C trailer over
them. They are no longer read: a file that does not start with the magic is
refused like a damaged one, and recovery rebuilds it from its data file in the
compressed layout. The first 8 bytes of such a file are the sequence of its
first entry, which never reaches 2^63; the magic's last byte, `0x81`, sets
that bit, so an old file can never pass for a new one. The compressed
layout's trailer is inverted so that a binary that knows only the
uncompressed layout fails its CRC and rebuilds the hint too, instead of
parsing frames as entries.

### Entry Layout

```
 ┌─────────────────────────────────────────────────────┐
 │  0 –  7   sequence     u64 LE   8 bytes             │
 ├─────────────────────────────────────────────────────┤
 │  8        entry_type   u8       1 byte              │
 ├─────────────────────────────────────────────────────┤
 │  9 – 16   file_offset  u64 LE   8 bytes             │
 ├─────────────────────────────────────────────────────┤
 │  17 – 20  value_size   u32 LE   4 bytes             │
 ├─────────────────────────────────────────────────────┤
 │  21 – 22  key_len      u16 LE   2 bytes             │
 ├─────────────────────────────────────────────────────┤  ← 23-byte fixed header
 │  23 – …   key data              key_len bytes       │
 └─────────────────────────────────────────────────────┘
```

Total entry size: `23 + key_len` bytes.

### Header Fields

| Offset | Size | Field         | Type   | Description |
|--------|------|---------------|--------|-------------|
| 0      | 8    | `sequence`    | u64 LE | LSN copied from the data file entry |
| 8      | 1    | `entry_type`  | u8     | Any value of the EntryType table |
| 9      | 8    | `file_offset` | u64 LE | Byte offset of the entry in the companion `.data` file |
| 17     | 4    | `value_size`  | u32 LE | Value length in bytes (0 for `Delete` and the batch markers, 8 for `ChangeMarker`) |
| 21     | 2    | `key_len`     | u16 LE | Length of the key bytes that follow this header |

### File Trailer

| Offset from file start | Size | Type   | Description |
|------------------------|------|--------|-------------|
| `file_size - 4`        | 4    | u32 LE | Bitwise NOT of the CRC-32C (Castagnoli) over all bytes that precede this field |

Reading a hint file with a mismatched trailer CRC is a hard error. The engine
discards the hint file and regenerates it from the raw data file during recovery.

### Change Marker (ChangeMarker)

A promotion (`set_mode(Mode::Leader)` on a follower) appends one entry of type
`0x06` with an empty key and an 8-byte little-endian value, a random id. The
entry's own sequence and that id together identify the history from this
sequence on: two databases holding the same marker at a sequence hold the
same history up to it. Every promotion appends one, and so does a leader's
first write after an open or a `resume()`, just before itself; a database only
ever opened as a follower holds only the markers it ingested.
Vacuum copies every change marker and never removes a file holding one, so a
database's marker at any sequence is the same after any vacuum.

On disk: `entry_type = 0x06`, `key_size = 0`, `value_size = 8`, then the id.
Total size: 15 + 8 + 4 = 27 bytes.

### Size Constants

| Constant          | Value | Meaning |
|-------------------|-------|---------|
| `kHintHeaderSize` | 23    | Fixed header fields per entry |
| File header       | 16    | Magic, version, codec, reserved |
| `kHintFrameBytes` | 16384 | Entry bytes after which a frame is closed |
| File trailer      | 4     | CRC-32C trailer (one per file, not per entry) |

### RangeDel Hint Entry Extension

When `entry_type == RangeDel` (0x05), the hint entry appends the full end key
after the start key:

```
 [normal hint header: 23 bytes]
 [start_key:          key_len bytes]
 [end_key_len:        u16 LE, 2 bytes]
 [end_key:            end_key_len bytes]
```

The `value_size` field in the hint header holds the end key length (same as in
the data file).

Total RangeDel hint entry size: `23 + key_len + 2 + end_key_len` bytes.

### ChangeMarker Hint Entry Extension

When `entry_type == ChangeMarker` (0x06), `key_len` is 0, `value_size` is 8,
and the entry appends the marker's id after the header, as the data file
entry holds it in its value:

```
 [normal hint header: 23 bytes]
 [id:                 u64 LE, 8 bytes]
```

Total ChangeMarker hint entry size: 31 bytes. The hint file's version does
not change: a new entry type with its own extension is how `RangeDel` was
added, and a hint written before change markers existed holds none.

---

## Checksums

All checksums use **CRC-32C** (Castagnoli polynomial `0x1EDC6F41`), implemented
by the [google/crc32c](https://github.com/google/crc32c) library. The library
auto-detects hardware acceleration at runtime: SSE 4.2 on x86-64, dedicated CRC
instructions on AArch64, and a software fallback otherwise.

### Data file entries — per-entry CRC

Covers: the 15-byte header + key data + value data.  
Does not cover: the 4-byte CRC field itself.

### Hint files — per-file CRC

Covers: every byte from the start of the file up to (but not including) the
4-byte trailer: the header and the compressed frames. It is stored inverted.  
There is no per-entry or per-frame CRC in hint files, and zstd's own frame
checksum is not enabled: the file CRC catches the same damage, and a missing
frame as well, before any frame is decoded.

---

## Byte Order

All multi-byte integer fields in both file formats are **little-endian**.

---

## Hint File Atomicity

Hint files are written using a temp-then-rename protocol to guarantee they are
either complete or absent — a partial hint file never exists from the engine's
perspective:

1. Write the complete hint file to `data_{stem}.hint.tmp`.
2. Call `fdatasync` to flush all bytes to physical storage.
3. Atomically `rename(2)` to `data_{stem}.hint`.

Any `.hint.tmp` file found at startup is discarded as an incomplete write
interrupted by a crash. The engine regenerates the hint from the raw data file
during that recovery run.
