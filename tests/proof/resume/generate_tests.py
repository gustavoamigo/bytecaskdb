#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Gustavo Amigo
#
# Generates prove_resume.cpp from the resume scenario matrix.
#
# Usage (from project root):
#     python3 tests/proof/resume/generate_tests.py

from __future__ import annotations

import sys
from pathlib import Path
from typing import List

_project_root = Path(__file__).resolve().parent.parent.parent.parent
if str(_project_root) not in sys.path:
    sys.path.insert(0, str(_project_root))

from tests.proof.resume.expected_delta import ResumeDelta, resume_delta
from tests.proof.resume.fault_point_resolver import resolve_resume_fault
from tests.proof.resume.scenario_matrix import (
    DegradeShape,
    DegradeVia,
    ResumeFailureClass,
    generate_matrix,
)

# ---------------------------------------------------------------------------
# C++ code generation
# ---------------------------------------------------------------------------


def _build_open_opts(degrade: DegradeShape, max_file_bytes: int | None = None) -> str:
    """Build C++ designated-initializer list for Options from degrade shape."""
    parts: List[str] = []
    if max_file_bytes is not None:
        parts.append(f".max_file_bytes = {max_file_bytes}")
    if degrade.io_backend == "mmap":
        parts.append(".io_backend = bytecask::IoBackend::Mmap")
    elif degrade.io_backend == "buffer_pool":
        parts.append(".io_backend = bytecask::IoBackend::BufferPool")
        parts.append(".buffer_pool = {.capacity_bytes = 1048576}")
    return ", ".join(parts)


def gen_degrade_setup(degrade: DegradeShape) -> str:
    """Generate C++ to establish the degraded state."""
    if degrade.degrade_via == DegradeVia.H:
        # The file holds the first write's 27-byte ChangeMarker, then 23-byte
        # entries: 50 bytes after k0 stays under the threshold, 73 after p0
        # crosses it, so p0's write is the one that rotates.
        opts = _build_open_opts(degrade, max_file_bytes=60)
        return (
            "    // Establish degrade_H: write k0, then fault on rotation after p0.\n"
            "    // The marker ahead of k0 (27 bytes) and k0 (23) stay under 60; p0\n"
            "    // takes the file across it.\n"
            f"    auto db = bytecask::DB::open(dir, {{{opts}}});\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            "    {\n"
            '      bytecask::testing::ScopedFaultInjector fi_degrade{"io_rotate_file_creation"};\n'
            "      REQUIRE_THROWS_AS(\n"
            '          db.put({.sync = true}, to_bytes("p0"), to_bytes("new0")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    elif degrade.degrade_via == DegradeVia.C:
        opts = _build_open_opts(degrade)
        if opts:
            open_call = f"bytecask::DB::open(dir, {{{opts}}})"
        else:
            open_call = "bytecask::DB::open(dir)"
        return (
            "    // Establish degrade_C: k0 committed; 2-op batch fails at BulkEnd\n"
            "    // (fail_at=3 cascades: BulkEnd + isolation sync + rotation all fail).\n"
            "    // Orphaned BulkBegin+p0+p1 remain in active file — truncation needed.\n"
            f"    auto db = {open_call};\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            "    {\n"
            "      bytecask::WritePlan plan;\n"
            '      plan.put(to_bytes("p0"), to_bytes("new0"));\n'
            '      plan.put(to_bytes("p1"), to_bytes("new1"));\n'
            "      bytecask::testing::ScopedFaultInjector fi_degrade{3};\n"
            "      REQUIRE_THROWS_AS(\n"
            "          db.apply_batch({.sync = true}, std::move(plan)),\n"
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    elif degrade.degrade_via == DegradeVia.F:
        opts = _build_open_opts(degrade)
        if opts:
            open_call = f"bytecask::DB::open(dir, {{{opts}}})"
        else:
            open_call = "bytecask::DB::open(dir)"
        return (
            "    // Establish degrade_F: k0 committed (sync=false); p0 appended but\n"
            "    // commit sync (fdatasync) fails. Bytes in page cache, key_dir not published.\n"
            f"    auto db = {open_call};\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            "    {\n"
            '      bytecask::testing::ScopedFaultInjector fi_degrade{"io_data_file_sync"};\n'
            "      REQUIRE_THROWS_AS(\n"
            '          db.put({.sync = true}, to_bytes("p0"), to_bytes("new0")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    elif degrade.degrade_via in (DegradeVia.B2, DegradeVia.B3):
        opts = _build_open_opts(degrade)
        open_call = (
            f"bytecask::DB::open(dir, {{{opts}}})" if opts
            else "bytecask::DB::open(dir)"
        )
        if degrade.degrade_via == DegradeVia.B2:
            what = (
                "    // Establish degrade_B2: k0 committed; p0's writev returns short,\n"
                "    // leaving a torn trailing entry whose CRC cannot hold. This is the\n"
                "    // one on-disk state that is genuinely malformed rather than merely\n"
                "    // orphaned — resume()'s scan stops on it.\n"
            )
            injector = (
                '      bytecask::testing::ScopedFaultInjector fi_degrade{\n'
                '          "io_data_file_append_partial", PW::short_write, 5};\n'
            )
        else:
            what = (
                "    // Establish degrade_B3: k0 committed; p0's writev wrote every byte\n"
                "    // and then returned an error. The entry is structurally complete on\n"
                "    // disk, but offset_ never advanced, so it sits past the file's\n"
                "    // committed offset.\n"
            )
            injector = (
                '      bytecask::testing::ScopedFaultInjector fi_degrade{\n'
                '          "io_data_file_append_partial", PW::throw_after};\n'
            )
        return (
            what
            + f"    auto db = {open_call};\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            "    {\n"
            "      using PW = bytecask::testing::PostWriteMode;\n"
            + injector
            + "      REQUIRE_THROWS_AS(\n"
            '          db.put({.sync = true}, to_bytes("p0"), to_bytes("new0")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    elif degrade.degrade_via == DegradeVia.F_BATCH:
        opts = _build_open_opts(degrade)
        open_call = (
            f"bytecask::DB::open(dir, {{{opts}}})" if opts
            else "bytecask::DB::open(dir)"
        )
        return (
            "    // Establish degrade_F_batch: a 2-op batch commits (sync=false), so\n"
            "    // the active file holds BulkBegin(2) p0(3) p1(4) BulkEnd(5) below the\n"
            "    // failure point; then k0's commit sync fails at sequence 6. The\n"
            "    // markers consume sequences the file's bounds have to account for.\n"
            "    // The ChangeMarker(1) is sealed in a file of its own first,\n"
            "    // so the resumed file's first entry is a batch marker.\n"
            f"    auto db = {open_call};\n"
            "    write_open_marker(db);\n"
            "    (void)db.create_manifest();  // seals the marker alone\n"
            "    {\n"
            "      bytecask::WritePlan plan;\n"
            '      plan.put(to_bytes("p0"), to_bytes("new0"));\n'
            '      plan.put(to_bytes("p1"), to_bytes("new1"));\n'
            "      REQUIRE(db.apply_batch({.sync = false}, std::move(plan)));\n"
            "    }\n"
            "    {\n"
            '      bytecask::testing::ScopedFaultInjector fi_degrade{"io_data_file_sync"};\n'
            "      REQUIRE_THROWS_AS(\n"
            '          db.put({.sync = true}, to_bytes("k0"), to_bytes("v0")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    elif degrade.degrade_via == DegradeVia.F_RANGE:
        opts = _build_open_opts(degrade)
        open_call = (
            f"bytecask::DB::open(dir, {{{opts}}})" if opts
            else "bytecask::DB::open(dir)"
        )
        return (
            "    // Establish degrade_F_range: k0 and k1 committed (sync=false); a\n"
            "    // del_range over [k, l) is appended but its commit sync fails. The\n"
            "    // range tombstone is on disk and the key directory was never told, so\n"
            "    // resume() has to replay it — and replaying a range tombstone means\n"
            "    // applying it, not just stepping over it.\n"
            f"    auto db = {open_call};\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            '    db.put({.sync = false}, to_bytes("k1"), to_bytes("v1"));\n'
            "    {\n"
            '      bytecask::testing::ScopedFaultInjector fi_degrade{"io_data_file_sync"};\n'
            "      REQUIRE_THROWS_AS(\n"
            '          db.del_range({.sync = true}, to_bytes("k"), to_bytes("l")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )
    else:  # DegradeVia.G
        opts = _build_open_opts(degrade, max_file_bytes=1)
        return (
            "    // Establish degrade_G: k0 committed (sync=false); p0 appended with\n"
            "    // sync=false on small max_file_bytes. Pre-rotation sync fails.\n"
            f"    auto db = bytecask::DB::open(dir, {{{opts}}});\n"
            '    db.put({.sync = false}, to_bytes("k0"), to_bytes("v0"));\n'
            "    {\n"
            '      bytecask::testing::ScopedFaultInjector fi_degrade{"io_data_file_sync"};\n'
            "      REQUIRE_THROWS_AS(\n"
            '          db.put({.sync = false}, to_bytes("p0"), to_bytes("new0")),\n'
            "          std::system_error);\n"
            "    }\n"
            "    REQUIRE(db.is_degraded());"
        )


def gen_key_checks(delta: ResumeDelta) -> List[str]:
    """Key visibility checks after a resume().

    Read the value back with get(), not contains_key(): a truncation that cut
    too far leaves the key directory intact while the bytes behind it are
    gone, which is exactly how the BC-036 bug stayed invisible to a test named
    for it.
    """
    lines: List[str] = []
    for key, value in delta.keys_present.items():
        lines.append(f'    {{')
        lines.append(f'      bytecask::Bytes out;')
        lines.append(
            f'      INFO("resumed value for key: {key}");'
        )
        lines.append(
            f'      CHECK(db.get({{}}, to_bytes("{key}"), out));'
        )
        lines.append(f'      CHECK(to_string(out) == "{value}");')
        lines.append(f'    }}')
    for key in delta.keys_absent:
        lines.append(f'    CHECK_FALSE(db.contains_key({{}}, to_bytes("{key}")));')
    return lines


def gen_fault_phase(fault_name: str) -> str:
    """Generate Phase 2: inject resume fault → stays degraded."""
    return (
        f"    // Phase 2: inject resume fault → resume() throws, stays degraded.\n"
        f"    {{\n"
        f'      bytecask::testing::ScopedFaultInjector fi_resume{{"{fault_name}"}};\n'
        f"      REQUIRE_THROWS_AS(db.resume(), std::system_error);\n"
        f"    }}\n"
        f"    REQUIRE(db.is_degraded());"
    )


def gen_fault_after_cut_phase(fault_name: str, delta: ResumeDelta) -> str:
    """Generate Phase 2 for a truncate that cuts the file and then fails.

    ftruncate can report an error after the file already shrank (#236). The
    engine stays degraded with the cut file still published, and every key
    published before the degrade must still read back: a logical end left
    past the new end of file sends a record read's over-read past EOF.
    """
    lines = [
        "    // Phase 2: the truncate cuts the file, then reports an error →",
        "    // resume() throws, stays degraded, published keys still read.",
        "    {",
        "      bytecask::testing::ScopedFaultInjector fi_resume{",
        f'          "{fault_name}", bytecask::testing::PostWriteMode::throw_after}};',
        "      REQUIRE_THROWS_AS(db.resume(), std::system_error);",
        "    }",
        "    REQUIRE(db.is_degraded());",
    ]
    for key, value in delta.keys_published.items():
        lines.append("    {")
        lines.append("      bytecask::Bytes out;")
        lines.append(f'      INFO("degraded read of published key: {key}");')
        lines.append(f'      CHECK(db.get({{}}, to_bytes("{key}"), out));')
        lines.append(f'      CHECK(to_string(out) == "{value}");')
        lines.append("    }")
    return "\n".join(lines)


def gen_next_write_fault_phases(fault_name: str, phase_num: int = 2) -> str:
    """Generate a clean resume(), then a write that cannot create its file.

    resume() seals the active file and leaves none; the next write creates
    one. A failure there degrades the engine with no active file, and the
    clean resume() that follows has none to reconcile.
    """
    return (
        f"    // Phase {phase_num}: clean resume; the next write cannot create the\n"
        f"    // active file → it throws and the engine degrades again.\n"
        f"    REQUIRE_NOTHROW(db.resume());\n"
        f"    {{\n"
        f'      bytecask::testing::ScopedFaultInjector fi_next{{"{fault_name}"}};\n'
        f"      REQUIRE_THROWS_AS(\n"
        f'          db.put({{.sync = true}}, to_bytes("n0"), to_bytes("next")),\n'
        f"          std::system_error);\n"
        f"    }}\n"
        f"    REQUIRE(db.is_degraded());"
    )


def gen_double_resume(delta: ResumeDelta) -> str:
    """Generate DOUBLE: first resume succeeds, second is a no-op."""
    lines: List[str] = []
    lines.append("    // First resume() succeeds.")
    lines.append("    REQUIRE_NOTHROW(db.resume());")
    lines.append("    REQUIRE_FALSE(db.is_degraded());")
    lines.extend(gen_key_checks(delta))
    lines.append("    assert_consistent(db);")
    lines.append("")
    lines.append("    // Second resume() is a no-op — engine already healthy.")
    lines.append("    REQUIRE_NOTHROW(db.resume());")
    lines.append("    REQUIRE_FALSE(db.is_degraded());")
    lines.extend(gen_key_checks(delta))
    lines.append("    assert_consistent(db);")
    return "\n".join(lines)


def gen_clean_resume_and_checks(delta: ResumeDelta, phase_num: int = 3) -> str:
    """Generate clean resume + key visibility checks."""
    lines: List[str] = []
    lines.append(
        f"    // Phase {phase_num}: clean resume → clears degraded flag."
        if delta.first_threw
        else "    // resume() succeeds on first attempt."
    )
    lines.append("    REQUIRE_NOTHROW(db.resume());")
    lines.append("    REQUIRE_FALSE(db.is_degraded());")
    lines.extend(gen_key_checks(delta))
    lines.append("    assert_consistent(db);")
    return "\n".join(lines)


def gen_recovery_check(degrade: DegradeShape, delta: ResumeDelta) -> str:
    """Generate assert_keys_recoverable call after db scope closes."""
    present = (
        "{" + ", ".join(f'{{"{k}", "{v}"}}' for k, v in delta.keys_present.items()) + "}"
    )
    absent = "{" + ", ".join(f'"{k}"' for k in delta.keys_absent) + "}"
    opts = _build_open_opts(degrade)
    if opts:
        return f"  assert_keys_recoverable(dir, {present}, {absent}, {{{opts}}});"
    return f"  assert_keys_recoverable(dir, {present}, {absent});"


def gen_bounds_check(degrade: DegradeShape) -> str:
    """Compare the whole resumed engine against a fresh recovery's."""
    opts = _build_open_opts(degrade)
    if opts:
        return f"  assert_matches_recovery(dir, fp, {{{opts}}});"
    return "  assert_matches_recovery(dir, fp);"


def gen_test(degrade: DegradeShape, failure: ResumeFailureClass) -> str:
    """Generate one complete TEST_CASE."""
    delta = resume_delta(degrade, failure)
    fault = resolve_resume_fault(failure)
    name = f"prove_resume__{degrade.label}__{failure.value}"

    parts: List[str] = []
    if degrade.io_backend != "pread":
        # WASM/Emscripten builds reject every non-pread back-end (see
        # DB::open); these buffered/mmap variants only make sense natively.
        parts.append("#ifndef __EMSCRIPTEN__")
    parts.append(f'TEST_CASE("{name}", "[prove_resume]") {{')
    parts.append("  TempDir td;")
    parts.append('  auto dir = td.path / "db";')
    # Power loss (#265): the cell runs under the page cache model, and the
    # directory is copied as the device holds it before ~DB syncs it.
    parts.append("  bytecask::testing::ScopedPageCacheModel cache;")
    parts.append('  auto cut = td.path / "cut";')
    parts.append("  bytecask::testing::EngineFingerprint fp;")
    parts.append("  {")
    parts.append(gen_degrade_setup(degrade))
    parts.append("")

    if failure == ResumeFailureClass.DOUBLE:
        parts.append(gen_double_resume(delta))
    elif failure == ResumeFailureClass.CASCADE:
        parts.append(gen_fault_phase(fault[0]))
        parts.append("")
        parts.append(gen_next_write_fault_phases(fault[1], phase_num=3))
        parts.append("")
        parts.append(gen_clean_resume_and_checks(delta, phase_num=4))
    elif failure == ResumeFailureClass.R1_AFTER_CUT:
        parts.append(gen_fault_after_cut_phase(fault, delta))
        parts.append("")
        parts.append(gen_clean_resume_and_checks(delta))
    elif failure == ResumeFailureClass.R3:
        parts.append(gen_next_write_fault_phases(fault))
        parts.append("")
        parts.append(gen_clean_resume_and_checks(delta))
    elif fault:
        parts.append(gen_fault_phase(fault))
        parts.append("")
        parts.append(gen_clean_resume_and_checks(delta))
    else:
        parts.append(gen_clean_resume_and_checks(delta))

    parts.append("")
    parts.append("    // resume() and a cold open read the same bytes; they must")
    parts.append("    // reconstruct the same engine.")
    parts.append("    fp = fingerprint(db);")
    parts.append("    cache.model.copy_device(dir, cut);  // power cut")
    parts.append("  }")
    parts.append("  assert_hints_durable(cache.model);")
    parts.append(gen_recovery_check(degrade, delta))
    parts.append(gen_bounds_check(degrade))
    # resume() claims durable everything it publishes: it rewrites and syncs
    # the active file before its scan (#240). The copy the cut left must
    # therefore agree with the resumed engine too. Without the rewrite, the
    # pages a failed fdatasync left clean and off the device are lost here.
    parts.append("  // ... and so must what the device held at the cut: resume()")
    parts.append("  // made durable what it published.")
    parts.append(gen_bounds_check(degrade).replace("(dir, fp", "(cut, fp"))
    parts.append("}")
    if degrade.io_backend != "pread":
        parts.append("#endif  // __EMSCRIPTEN__")
    return "\n".join(parts)


# ---------------------------------------------------------------------------
# File generation
# ---------------------------------------------------------------------------

FILE_HEADER = """\
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// AUTO-GENERATED by tests/proof/resume/generate_tests.py — DO NOT EDIT.
//
// Correctness proof tests for resume(). Each test establishes a degraded
// state, optionally injects a fault inside resume() (verifying it stays
// degraded), then performs a clean resume() and verifies recovery.

#include <map>\n#include <system_error>\n#include <utility>

#ifdef BYTECASK_TESTING
#include "fault_injector.h"
#endif
#include <catch2/catch_test_macros.hpp>

import bytecask;

#include "proof/invariants.h"

namespace {

using bytecask::testing::assert_consistent;
using bytecask::testing::assert_keys_recoverable;
using bytecask::testing::assert_hints_durable;
using bytecask::testing::assert_matches_recovery;
using bytecask::testing::fingerprint;
using bytecask::testing::to_bytes;
using bytecask::testing::to_string;
using bytecask::testing::write_open_marker;

struct TempDir {
  std::filesystem::path path;
  TempDir()
      : path{std::filesystem::temp_directory_path() /
             std::format(
                 "prove_resume_{}_{}",
                 std::chrono::system_clock::now().time_since_epoch().count(),
                 next_id())} {
    std::filesystem::create_directories(path);
  }
  ~TempDir() { std::filesystem::remove_all(path); }
 private:
  static auto next_id() -> unsigned {
    static unsigned counter = 0;
    return counter++;
  }
};

} // namespace

"""


def generate_file() -> str:
    tests: List[str] = []
    for degrade, failure in generate_matrix():
        tests.append(gen_test(degrade, failure))
    return FILE_HEADER + "\n\n".join(tests) + "\n"


def main() -> None:
    output_dir = Path(__file__).resolve().parent.parent / "generated"
    output_dir.mkdir(parents=True, exist_ok=True)
    output_path = output_dir / "prove_resume.cpp"
    content = generate_file()
    output_path.write_text(content)
    count = sum(1 for _ in generate_matrix())
    print(f"Generated {count} tests → {output_path}")


if __name__ == "__main__":
    main()
