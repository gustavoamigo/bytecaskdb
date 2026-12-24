# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
#
# Type stubs for the _bytecaskdb C extension module (nanobind).

from __future__ import annotations

import enum
import os
from typing import Iterable, Iterator, overload

class ByteCaskError(Exception):
    """Base of the engine's own errors: a state the database is in.

    I/O failures are ``OSError`` and invalid arguments ``ValueError``; neither
    is a ``ByteCaskError``.
    """

class DbDegraded(ByteCaskError, RuntimeError):
    """Raised by write operations when the engine is in a degraded state.

    Reads remain available. Call ``DB.resume()`` to attempt recovery.
    """

class DbClosed(ByteCaskError, ValueError):
    """Raised by every ``DB`` operation after ``DB.close()``."""

class DbFollowerMode(ByteCaskError, RuntimeError):
    """Raised by normal write operations when the engine is in follower mode.

    Use ``DB.ingest()`` for replication writes in follower mode.
    """

class DbChangeMarkerMismatch(ByteCaskError, RuntimeError):
    """Raised by ``DB.ingest()`` for a slice of a history that is not this
    node's: the two diverged at a promotion. Nothing was written;
    re-bootstrap from the source's manifest.
    """

# ---------------------------------------------------------------------------
# Enums
# ---------------------------------------------------------------------------

class Mode(enum.Enum):
    """Engine replication mode."""

    Leader = ...
    Follower = ...

class EntryType(enum.Enum):
    """Data entry type tag."""

    Put = ...
    Delete = ...
    BulkBegin = ...
    BulkEnd = ...
    RangeDel = ...
    ChangeMarker = ...
    """A promotion, or a leader's first write after an open or a resume: key empty, value = the marker's 8-byte little-endian id."""

class IoBackend(enum.Enum):
    """Selects how data files are read.

    ``Pread`` (default) issues ``pread(2)`` per read; ``Mmap`` memory-maps
    sealed files for zero-copy reads; ``BufferPool`` serves sealed files
    from a bounded, engine-owned cache (see ``BufferPoolOptions``).
    """

    Pread = ...
    Mmap = ...
    BufferPool = ...

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------

class BufferPoolOptions:
    """Configuration for ``Options.buffer_pool``.

    Only read when ``Options.io_backend`` is ``IoBackend.BufferPool``.
    """

    capacity_bytes: int
    """Total pool footprint in bytes (frames plus index). Must be at least
    2x ``max_file_bytes``. 0 (default) is rejected by ``DB.open()`` when
    ``io_backend`` is ``IoBackend.BufferPool``."""

    direct_io: bool
    """If True (default), fill frames with O_DIRECT so the pool is the only
    consumer of memory for sealed-file data. Falls back to buffered fills
    per file when the filesystem refuses O_DIRECT."""

    def __init__(self) -> None: ...

class Options:
    """Configuration for ``DB.open()``."""

    max_file_bytes: int
    """Active file rotation threshold in bytes (default 64 MiB)."""

    recovery_threads: int
    """Number of threads for parallel hint-file replay at open (default 4; 0 is refused at open)."""

    fail_recovery_on_crc_errors: bool
    """If True (default), any CRC error during recovery raises.
    If False, corrupt entries are skipped and a warning is printed."""

    max_key_bytes: int
    """Max key size in bytes (default 4096; hard ceiling 65535, open rejects more)."""

    max_value_bytes: int
    """Max value size in bytes (default 4 MiB; hard ceiling 2^28 - 1, open rejects more)."""

    initial_mode: Mode
    """Initial engine mode (default Mode.Leader)."""

    io_backend: IoBackend
    """How data files are read (default IoBackend.Pread)."""

    buffer_pool: BufferPoolOptions
    """Only read when ``io_backend`` is ``IoBackend.BufferPool``."""

    def __init__(self) -> None: ...

class WriteOptions:
    """Per-write options passed to ``put``, ``del_``, ``apply_batch``, etc."""

    sync: bool
    """If True (default), call fdatasync after write."""

    solo: bool
    """If True, bypass group commit and route to the solo writer."""

    def __init__(self) -> None: ...

class CommitResult:
    """Outcome of a committed write. Read-only.

    ``sequence`` is the highest sequence assigned to the write (0 means
    nothing was written: empty plan, guard-only plan, or empty-range
    ``del_range``). ``durable`` is ``True`` iff fdatasync confirmed the
    write before return.
    """

    @property
    def sequence(self) -> int: ...
    @property
    def durable(self) -> bool: ...

class ReadOptions:
    """Per-read options passed to ``get``, ``iter_from``, etc."""

    verify_checksums: bool
    """If True (default), CRC-verify each value read from disk."""

    def __init__(self) -> None: ...

class VacuumOptions:
    """Options for ``DB.vacuum()``."""

    fragmentation_threshold: float
    """Minimum fragmentation ratio [0.0, 1.0] for a file to be eligible."""

    retain_after: int
    """Keep entries above this sequence even when dead, so ``changes_since``
    from any sequence >= *retain_after* stays complete. Set by the
    replication service to the lowest ``durable_sequence()`` among its
    followers; -1, the default, means no restriction."""

    def __init__(self) -> None: ...

# ---------------------------------------------------------------------------
# Iterators
# ---------------------------------------------------------------------------

class EntryIterator:
    """Forward iterator yielding ``(key, value)`` tuples in ascending key order."""

    def __iter__(self) -> EntryIterator: ...
    def __next__(self) -> tuple[bytes, bytes]: ...

class KeyIterator:
    """Forward iterator yielding keys in ascending order. No disk I/O."""

    def __iter__(self) -> KeyIterator: ...
    def __next__(self) -> bytes: ...

class ReverseEntryIterator:
    """Reverse iterator yielding ``(key, value)`` tuples in descending key order."""

    def __iter__(self) -> ReverseEntryIterator: ...
    def __next__(self) -> tuple[bytes, bytes]: ...

class ReverseKeyIterator:
    """Reverse iterator yielding keys in descending order. No disk I/O."""

    def __iter__(self) -> ReverseKeyIterator: ...
    def __next__(self) -> bytes: ...

class ChangeIterator:
    """Forward iterator yielding ``DataEntry`` objects in sequence order."""

    def __iter__(self) -> ChangeIterator: ...
    def __next__(self) -> DataEntry: ...

# ---------------------------------------------------------------------------
# Replication: ChangeMarker / ChangeHeader / ChangeBatch
# ---------------------------------------------------------------------------

class ChangeMarker:
    """The identity of a history from a promotion, or from a leader's first
    write after an open or a resume, on: the ``ChangeMarker`` entry's own
    sequence and a random id.

    A node's marker at a sequence is its last marker at or below it,
    ``ORIGIN_MARKER`` if it holds none. Two nodes with the same marker at a
    sequence hold the same history up to it. Immutable; compares by value.
    """

    def __init__(self, since_sequence: int = 0, id: int = 0) -> None: ...

    @property
    def since_sequence(self) -> int:
        """The marker entry's own sequence; 0 for ``ORIGIN_MARKER``."""
        ...

    @property
    def id(self) -> int:
        """The random 64-bit id the entry holds; 0 for ``ORIGIN_MARKER``."""
        ...

    def __eq__(self, other: object) -> bool: ...
    def __hash__(self) -> int: ...

ORIGIN_MARKER: ChangeMarker
"""The history before any marker: the marker at every position of a
database that holds none. Equal to ``ChangeMarker(0, 0)``."""

class ChangeHeader:
    """Where a slice of a history starts: the source's marker at
    ``from_sequence``, and ``from_sequence``. The slice holds the source's
    entries above it, in order. Immutable; compares by value.
    """

    def __init__(
        self, marker: ChangeMarker = ..., from_sequence: int = 0
    ) -> None: ...

    @property
    def marker(self) -> ChangeMarker:
        """The source's marker at ``from_sequence``."""
        ...

    @property
    def from_sequence(self) -> int:
        """The slice holds the source's entries above this sequence."""
        ...

    def __eq__(self, other: object) -> bool: ...

class ChangeBatch:
    """One ``DB.changes_since()`` result, which is one ``DB.ingest()`` call.

    ``header`` is known up front; ``entries`` are read lazily as they are
    iterated, one pass. Iterating the batch iterates its entries.
    """

    @property
    def header(self) -> ChangeHeader: ...
    @property
    def entries(self) -> ChangeIterator: ...
    def __iter__(self) -> ChangeIterator: ...

# ---------------------------------------------------------------------------
# DataEntry / FileInfo / FileManifest
# ---------------------------------------------------------------------------

class DataEntry:
    """A replication data entry."""

    def __init__(
        self,
        sequence: int,
        entry_type: EntryType,
        key: bytes | bytearray | memoryview,
        value: bytes | bytearray | memoryview,
    ) -> None: ...

    @property
    def sequence(self) -> int: ...
    @property
    def entry_type(self) -> EntryType: ...
    @property
    def key(self) -> bytes: ...
    @property
    def value(self) -> bytes: ...

class FileInfo:
    """Sealed file descriptor."""

    @property
    def file_id(self) -> int: ...
    @property
    def data_path(self) -> str: ...
    @property
    def hint_path(self) -> str: ...

class FileManifest:
    """Manifest of sealed files with a point-in-time snapshot."""

    @property
    def snapshot(self) -> Snapshot: ...
    @property
    def files(self) -> list[FileInfo]: ...
    @property
    def through_sequence(self) -> int: ...

# ---------------------------------------------------------------------------
# Snapshot
# ---------------------------------------------------------------------------

class Snapshot:
    """Frozen, read-only view of the database at a point in time.

    Holds open any referenced data files until released. Supports use
    as a context manager (``with db.snapshot() as snap:``).

    After being consumed by ``WritePlan(snapshot)``, all methods raise
    ``RuntimeError("Snapshot already consumed by WritePlan")``.
    """

    def get(self, key: bytes, opts: ReadOptions | None = None) -> bytes | None:
        """Return the value for *key*, or ``None`` if not found.

        Raises ``RuntimeError`` if the snapshot has been consumed.
        """
        ...

    def contains_key(self, key: bytes, opts: ReadOptions | None = None) -> bool:
        """Return ``True`` if *key* exists. Pure in-memory, no disk I/O.

        Raises ``RuntimeError`` if the snapshot has been consumed.
        """
        ...

    def iter_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> EntryIterator:
        """Return an iterator over ``(key, value)`` pairs in ascending order,
        starting at the first key >= *from_key*."""
        ...

    def keys_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> KeyIterator:
        """Return an iterator over keys in ascending order. No disk I/O."""
        ...

    def riter_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> ReverseEntryIterator:
        """Return an iterator over ``(key, value)`` pairs in descending order,
        starting at the last key <= *from_key*."""
        ...

    def rkeys_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> ReverseKeyIterator:
        """Return an iterator over keys in descending order. No disk I/O."""
        ...

    def __enter__(self) -> Snapshot: ...
    def __exit__(self, *args: object) -> None: ...

# ---------------------------------------------------------------------------
# WritePlan
# ---------------------------------------------------------------------------

class WritePlan:
    """Atomic write plan for ``DB.apply_batch()``.

    Construct without arguments for a simple unconditional batch.
    Construct with a ``Snapshot`` to enable ``ensure_unchanged`` /
    ``ensure_range_unchanged`` and automatic write-write conflict detection.

    After apply, all further calls raise ``RuntimeError``.
    """

    @overload
    def __init__(self) -> None: ...
    @overload
    def __init__(self, snapshot: Snapshot) -> None: ...
    def __init__(self, snapshot: Snapshot | None = None) -> None: ...

    def put(self, key: bytes, value: bytes) -> None:
        """Stage a key-value write."""
        ...

    def del_(self, key: bytes) -> None:
        """Stage a key deletion."""
        ...

    def del_range(self, from_key: bytes, to_key: bytes) -> None:
        """Stage a range deletion: all keys in ``[from_key, to_key)``.

        Raises ``ValueError`` if ``from_key >= to_key``.
        """
        ...

    def ensure_present(self, key: bytes) -> None:
        """Guard: *key* must exist at commit time."""
        ...

    def ensure_absent(self, key: bytes) -> None:
        """Guard: *key* must be absent at commit time."""
        ...

    def ensure_unchanged(self, key: bytes) -> None:
        """Guard: *key* must not have changed since the plan's snapshot.

        Raises ``ValueError`` if the plan has no snapshot.
        """
        ...

    def ensure_range_unchanged(self, from_key: bytes, to_key: bytes) -> None:
        """Guard: no key in ``[from_key, to_key)`` changed since the snapshot.

        Raises ``ValueError`` if the plan has no snapshot or if
        ``from_key >= to_key``.
        """
        ...

    @property
    def has_snapshot(self) -> bool:
        """``True`` if this plan was constructed with a snapshot."""
        ...

# ---------------------------------------------------------------------------
# DB
# ---------------------------------------------------------------------------

class DB:
    """ByteCaskDB database handle.

    Open or create a database with ``DB.open(path)``. Non-copyable
    and non-moveable — one handle per database directory.
    """

    @staticmethod
    def open(
        path: str | os.PathLike[str],
        opts: Options | None = None,
    ) -> DB:
        """Open or create a database at *path*."""
        ...

    def get(
        self, key: bytes, opts: ReadOptions | None = None
    ) -> bytes | None:
        """Return the value for *key*, or ``None`` if not found."""
        ...

    def put(
        self,
        key: bytes,
        value: bytes,
        opts: WriteOptions | None = None,
    ) -> CommitResult:
        """Write *key* -> *value*. Overwrites any existing value.

        Returns the assigned ``CommitResult``. Cannot conflict.
        """
        ...

    def del_(
        self, key: bytes, opts: WriteOptions | None = None
    ) -> CommitResult | None:
        """Delete *key*.

        Returns the assigned ``CommitResult``, or ``None`` if the key was
        absent (nothing written).
        """
        ...

    def del_range(
        self,
        from_key: bytes,
        to_key: bytes,
        opts: WriteOptions | None = None,
    ) -> CommitResult:
        """Delete all keys in ``[from_key, to_key)`` with a single disk append.

        Returns the assigned ``CommitResult``. Cannot conflict. Raises
        ``ValueError``, before anything is written, if ``from_key >= to_key``.
        """
        ...

    def contains_key(self, key: bytes, opts: ReadOptions | None = None) -> bool:
        """Return ``True`` if *key* exists. Pure in-memory, no disk I/O."""
        ...

    def apply_batch(
        self, plan: WritePlan, opts: WriteOptions | None = None
    ) -> CommitResult | None:
        """Atomically apply *plan*. Consumes *plan*.

        Returns the assigned ``CommitResult`` if committed, or ``None`` on
        conflict (a guard failed or the implicit write-write check detected
        a conflict). An empty or guard-only plan that passes commits as a
        no-op: ``CommitResult(sequence=0, durable=True)``.
        """
        ...

    def snapshot(self) -> Snapshot:
        """Return a frozen, read-only view of the database at this instant."""
        ...

    def iter_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> EntryIterator:
        """Return an iterator over ``(key, value)`` pairs in ascending order."""
        ...

    def keys_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> KeyIterator:
        """Return an iterator over keys in ascending order. No disk I/O."""
        ...

    def riter_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> ReverseEntryIterator:
        """Return an iterator over ``(key, value)`` pairs in descending order."""
        ...

    def rkeys_from(
        self,
        from_key: bytes = b"",
        opts: ReadOptions | None = None,
    ) -> ReverseKeyIterator:
        """Return an iterator over keys in descending order. No disk I/O."""
        ...

    def vacuum(self, opts: VacuumOptions | None = None) -> bool:
        """Run one vacuum pass. Return ``True`` if a file was vacuumed."""
        ...

    def resume(self) -> None:
        """Attempt recovery from a degraded state."""
        ...

    def close(self) -> None:
        """Make every write durable, write the hint files and release the
        directory lock.

        Raises ``OSError``, or ``DbDegraded``, if an acknowledged write is
        not durable or the shutdown failed; the DB is closed either way.
        Afterwards every operation raises ``DbClosed``. Idempotent.
        """
        ...

    def __enter__(self) -> DB: ...
    def __exit__(self, *args: object) -> None: ...

    @property
    def is_degraded(self) -> bool:
        """``True`` if the engine is in a degraded state."""
        ...

    @property
    def degraded_reason(self) -> str:
        """Diagnostic string describing why the engine degraded, or empty."""
        ...

    @property
    def mode(self) -> Mode:
        """Current engine mode."""
        ...

    def set_mode(self, mode: Mode) -> None:
        """Switch engine mode. No in-flight write straddles the transition.

        A leader stepping down fdatasyncs first: every write it acknowledged,
        sync or not, is durable and so shippable by ``changes_since``. A
        follower promoted appends a ``ChangeMarker`` entry at the next
        sequence and syncs it before the mode changes; the first write after
        a promotion takes the sequence after the marker's. Leader to Leader
        writes nothing. A leader's first write after an open or a resume is
        preceded by a ``ChangeMarker`` too, so a node that wrote as a leader
        cannot follow another one: open a follower with
        ``initial_mode=Mode.Follower``. A failed write or sync
        raises and leaves the mode; so does a promotion on a degraded engine
        (``DbDegraded``).
        """
        ...

    def durable_sequence(self, min_sequence: int = 0, timeout_ms: int = 0) -> int:
        """Block until the durable sequence >= *min_sequence* or *timeout_ms*
        expires; returns the durable sequence.

        ``min_sequence == 0``, an already-reached target, or
        ``timeout_ms == 0`` all return immediately without blocking.
        """
        ...

    def create_manifest(self) -> FileManifest:
        """Return a manifest of sealed files with a snapshot."""
        ...

    def changes_since(
        self, snapshot: Snapshot, from_sequence: int, max_bytes: int | None = None
    ) -> ChangeBatch:
        """One slice of this node's history for ``ingest``.

        The whole units above *from_sequence* that were durable at
        *snapshot*, cut after the unit that passes *max_bytes* (``None``:
        no cut), never inside an atomic batch, with a header naming the
        marker at *from_sequence*. A batch that straddles *from_sequence*
        is left out: a node positioned at a unit boundary below it already
        holds it. Change markers above *from_sequence* come through as
        entries of type ``EntryType.ChangeMarker``.
        """
        ...

    def ingest(
        self, header: ChangeHeader, entries: Iterable[DataEntry]
    ) -> None:
        """Apply one slice, as ``changes_since`` produced it. Follower mode
        only.

        Before anything is written: a slice starting past
        ``durable_sequence()`` is a gap (``ValueError``); one from a
        history that diverged at a promotion is a fork
        (``DbChangeMarkerMismatch``). A slice that is not strictly
        increasing above ``header.from_sequence``, holds a change marker
        inside a batch, or ends inside an atomic batch is malformed
        (``ValueError``): cut slices after a ``BulkEnd`` or a standalone
        entry. Entries at or below ``durable_sequence()`` are skipped, so a
        slice can be re-delivered after any failure; the rest is appended,
        synced and published whole.
        """
        ...

    def stats(self) -> dict[str, int]:
        """Return all operational counters and gauges (bytes written,
        fsyncs, buffer pool hits/misses, degraded state, open files, etc.)
        as a dict. Designed for pull-based scraping."""
        ...
