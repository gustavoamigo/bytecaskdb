# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
#
# Scenario matrix for resume() correctness proof.

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Generator, Tuple


class DegradeVia(Enum):
    H = "rotation_file_creation"  # io_rotate_file_creation: write committed, rotation fails
    C = "bulk_end_append"         # fail_at=3 on 2-op batch: BulkEnd+isolation all fail
    F = "commit_sync"             # io_data_file_sync on sync=true: bytes in page cache
    G = "rotation_sync"           # io_data_file_sync on sync=false + small max_file_bytes
    B2 = "append_partial_write"   # short_write: a torn trailing entry on disk
    B3 = "append_throw_after"     # throw_after: a complete entry the caller was never told about
    F_RANGE = "commit_sync_range" # commit_sync, but the unpublished entry is a range tombstone
    F_BATCH = "commit_sync_batch" # commit_sync, with a committed batch below the failure


@dataclass(frozen=True)
class DegradeShape:
    label: str
    degrade_via: DegradeVia
    io_backend: str = "pread"  # pread | mmap | buffer_pool


class ResumeFailureClass(Enum):
    SUCCESS = "success"
    R1 = "truncate_fails"        # io_resume_truncate
    R1_AFTER_CUT = "truncate_fails_after_cut"  # io_resume_truncate, post-syscall
    R2 = "sync_fails"            # io_resume_sync
    R3 = "next_file_creation_fails"  # io_dir_sync_open: resume() succeeds, the write after it cannot create the active file
    DOUBLE = "double_resume"     # resume succeeds, then resume again (no-op)
    CASCADE = "cascade_r2_r3"    # R2 fails, then R3 after a clean resume(), clean succeeds


DEGRADE_SHAPES = [
    DegradeShape("degrade_H", DegradeVia.H),
    DegradeShape("degrade_C", DegradeVia.C),
    DegradeShape("degrade_F", DegradeVia.F),
    DegradeShape("degrade_G", DegradeVia.G),
    DegradeShape("degrade_H_mmap", DegradeVia.H, io_backend="mmap"),
    DegradeShape("degrade_C_mmap", DegradeVia.C, io_backend="mmap"),
    DegradeShape("degrade_H_pool", DegradeVia.H, io_backend="buffer_pool"),
    DegradeShape("degrade_C_pool", DegradeVia.C, io_backend="buffer_pool"),
    DegradeShape("degrade_B2", DegradeVia.B2),
    DegradeShape("degrade_B3", DegradeVia.B3),
    DegradeShape("degrade_F_range", DegradeVia.F_RANGE),
    DegradeShape("degrade_F_batch", DegradeVia.F_BATCH),
]

RESUME_FAILURE_CLASSES = list(ResumeFailureClass)


def is_valid_combination(
    degrade: DegradeShape, failure: ResumeFailureClass
) -> bool:
    # R1 requires orphaned bytes in the active file so that the truncation
    # branch in resume() is actually reached. degrade_H, degrade_F, and
    # degrade_G have no orphaned bytes (writes committed cleanly or bytes
    # are valid entries in the page cache — valid_offset == file.size())
    # so the guard `if (file.size() != valid_offset)` skips truncate
    # entirely — the fault point is unreachable and the test would pass
    # vacuously. degrade_C leaves an orphaned BulkBegin; degrade_B2 leaves a
    # torn entry and degrade_B3 a complete one the caller was never told
    # about. All three reach truncate.
    # R1_AFTER_CUT fails the same truncate after it has cut the file, so it
    # needs the same shapes.
    if failure in (
        ResumeFailureClass.R1,
        ResumeFailureClass.R1_AFTER_CUT,
    ) and degrade.degrade_via not in (
        DegradeVia.C,
        DegradeVia.B2,
        DegradeVia.B3,
    ):
        return False
    # R2 (sync) and CASCADE (R2, then R3) require the file to NOT be sealed so
    # that resume() enters the truncate/sync/seal block. degrade_H seals
    # the file during rotation before the fault fires, so resume() skips
    # that block entirely — the sync fault point is unreachable.
    if degrade.degrade_via == DegradeVia.H and failure in (
        ResumeFailureClass.R2,
        ResumeFailureClass.CASCADE,
    ):
        return False
    return True


def generate_matrix() -> Generator[
    Tuple[DegradeShape, ResumeFailureClass], None, None
]:
    for degrade in DEGRADE_SHAPES:
        for failure in RESUME_FAILURE_CLASSES:
            if is_valid_combination(degrade, failure):
                yield (degrade, failure)
