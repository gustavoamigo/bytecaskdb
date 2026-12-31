# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
#
# Scenario matrix for the corruption axis (#104 class M4).
#
# Classes A through H all mean the same thing at the POSIX level: a syscall
# returned an error. This axis is over the *bytes* rather than the *calls* — a
# read that succeeds and hands back something wrong. Every degrade shape in the
# resume matrix leaves a well-formed active file whose orphaned bytes parse and
# whose CRCs hold; degrade_B2 reaches the scan's error branch by construction,
# but a torn tail is the only position a short write can produce.
#
# The contract under test is fail-stop, not recovery. Damage inside bytes that
# were already published leaves no consistent state to resume into, so the
# engine promises only to detect it and refuse: resume() throws, stays
# degraded and truncates nothing. It promises nothing about what the damaged
# file still holds.
#
# The entry layout makes a position addressable without parsing: a data entry
# is 15 bytes of header, then key, then value, then a 4-byte CRC, and the
# header is sequence(u64) entry_type(u8) key_size(u16) value_size(u32). With
# 2-byte keys and 2-byte values every entry is 23 bytes, so entry i begins at
# 23*i and each field sits at a fixed offset inside it.
#
# A leader's first write appends a ChangeMarker ahead of itself (CONTRACT.md,
# "A leader's first write starts a new history"): 15 bytes of header, an empty
# key, an 8-byte id and a 4-byte CRC. The DB under test is opened on an empty
# directory, so its data file begins with that marker and entry i begins at
# OPEN_MARKER_BYTES + 23*i. The marker stays outside the damage: a cold open
# keeps it, along with every entry committed before the damaged one.

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Generator, List, Tuple

# V02 20-byte data file header preceding all entries.
FILE_HEADER_BYTES = 20
# 15 header + 2 key + 2 value + 4 crc
ENTRY_BYTES = 23
MARKER_BYTES = 19  # header + crc, no key or value
# The ChangeMarker: header + 8-byte id + crc.
OPEN_MARKER_BYTES = 15 + 8 + 4


class CorruptField(Enum):
    # Flip a byte of the key, which the entry CRC covers: the entry parses and
    # fails verification.
    CRC = "crc"
    # A value_size that runs past the end of the file — what #36 sized a read
    # buffer from before the bound was added.
    VALUE_SIZE = "value_size"
    # A byte that is not a valid EntryType.
    ENTRY_TYPE = "entry_type"
    # A zeroed sequence, which the scan already treats as end of file.
    SEQUENCE = "sequence"



class Position(Enum):
    FIRST = "first"      # entry 0 — the scan parses only the marker
    MIDDLE = "middle"    # entry 2
    LAST = "last"        # entry 5, the final entry
    IN_BATCH = "in_batch"  # an entry between BulkBegin and BulkEnd


# Field byte offsets within an entry.
FIELD_OFFSET = {
    CorruptField.SEQUENCE: 0,
    CorruptField.ENTRY_TYPE: 8,
    CorruptField.VALUE_SIZE: 11,
    CorruptField.CRC: 15,  # first key byte
}


@dataclass(frozen=True)
class CorruptionShape:
    label: str
    position: Position

    @property
    def batched(self) -> bool:
        return self.position == Position.IN_BATCH

    @property
    def corrupt_entry_index(self) -> int:
        return {Position.FIRST: 0, Position.MIDDLE: 2, Position.LAST: 5}.get(
            self.position, 0
        )

    @property
    def corrupt_offset(self) -> int:
        """Byte offset of the corrupted entry's start."""
        if self.position == Position.IN_BATCH:
            # 20-byte header, open marker, k0, k1, BulkBegin, then first batch entry.
            return FILE_HEADER_BYTES + OPEN_MARKER_BYTES + 2 * ENTRY_BYTES + MARKER_BYTES
        return FILE_HEADER_BYTES + OPEN_MARKER_BYTES + self.corrupt_entry_index * ENTRY_BYTES

    @property
    def committed_before(self) -> int:
        """Where the committed records before the damage end — what a cold
        open truncates the file to. Inside the batch that is where the batch
        begins: an incomplete batch is dropped whole."""
        if self.position == Position.IN_BATCH:
            return FILE_HEADER_BYTES + OPEN_MARKER_BYTES + 2 * ENTRY_BYTES
        return self.corrupt_offset

    @property
    def keys_before(self) -> List[str]:
        """The keys a cold open keeps: those committed before the damage."""
        if self.position == Position.IN_BATCH:
            return ["k0", "k1"]
        return [f"k{i}" for i in range(self.corrupt_entry_index)]

    @property
    def published_extent(self) -> int:
        """Bytes published before the damage — what resume() must not cut."""
        if self.position == Position.IN_BATCH:
            # 20-byte header, open marker, k0, k1, BulkBegin, b0, b1, BulkEnd.
            return FILE_HEADER_BYTES + OPEN_MARKER_BYTES + 4 * ENTRY_BYTES + 2 * MARKER_BYTES
        return FILE_HEADER_BYTES + OPEN_MARKER_BYTES + 6 * ENTRY_BYTES


CORRUPTION_SHAPES = [
    CorruptionShape("first_entry", Position.FIRST),
    CorruptionShape("mid_file", Position.MIDDLE),
    CorruptionShape("last_entry", Position.LAST),
    CorruptionShape("inside_batch", Position.IN_BATCH),
]

CORRUPT_FIELDS = list(CorruptField)


def is_valid_combination(shape: CorruptionShape, field: CorruptField) -> bool:
    # A marker carries no key or value, so there is no key byte to flip and no
    # value_size to overstate; IN_BATCH corrupts a real entry inside the batch,
    # so every field applies there too.
    return True


def generate_matrix() -> Generator[
    Tuple[CorruptionShape, CorruptField], None, None
]:
    for shape in CORRUPTION_SHAPES:
        for field in CORRUPT_FIELDS:
            if is_valid_combination(shape, field):
                yield (shape, field)
