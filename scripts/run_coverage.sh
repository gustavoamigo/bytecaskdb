#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
COV_DIR="$PROJECT_DIR/coverage"

# Clean previous run
rm -rf "$COV_DIR"
mkdir -p "$COV_DIR/html"

# Detect and export the Clang target triple so xmake.lua can pass --target=
# to the linker. See scripts/run_sanitizer.sh for rationale.
export CLANG_TARGET_TRIPLE
CLANG_TARGET_TRIPLE="$(clang --print-target-triple)"

# -P: a git worktree nested in the checkout would otherwise build the
# enclosing project.
XMAKE_P=(-P "$PROJECT_DIR")

# MC/DC is held at 100% on the durability and recovery code, on the key
# directory (the B+ tree and the version chain that frees its nodes; the
# tree tests are compiled into bytecask_tests) and on the engine's shared
# internals (engine state, the file table, the background worker), after the
# conditions marked `mcdc-exempt:` at their site (scripts/mcdc_report.py).
# MCDC_MAX_EXEMPT caps those marks: raising it is a reviewed change.
# change_index.cppm is not listed: it has no decision with two or more
# conditions, so the build records no MC/DC for it, and the report refuses a
# required file without data. The engine's implementation units
# (bytecaskdb/*.cpp but the PIMPL header's unit, the set add_engine_files()
# in xmake.lua compiles; split out of bytecask.cppm, #331) are required when
# they hold a decision of two or more conditions, which needs && or ||: so
# code moved out of the interface stays under the gate, and a unit joins it
# when it gains one. Expanded in PROJECT_DIR, as the script may run from
# anywhere.
MCDC_REQUIRED=(bytecaskdb/data_file.cppm bytecaskdb/hint_file.cppm
               bytecaskdb/bytecask.cppm bytecaskdb/change_iterator.cppm
               bytecaskdb/blind_btree.cppm bytecaskdb/btree_core.cppm
               bytecaskdb/version_chain.cppm bytecaskdb/internals.cppm
               bytecaskdb/u32_map.cppm bytecaskdb/concurrency.cppm
               bytecaskdb/delete_log.cppm)
mapfile -t -O "${#MCDC_REQUIRED[@]}" MCDC_REQUIRED \
    < <(cd "$PROJECT_DIR" &&
        grep -lE '&&|\|\|' bytecaskdb/*.cpp | grep -vx bytecaskdb/bytecask_hpp.cpp)
MCDC_MAX_EXEMPT=4

# Configure and build with coverage instrumentation
echo "==> Configuring with coverage..."
# -o build: xmake keeps the last configured output directory.
xmake f "${XMAKE_P[@]}" --toolchain=clang --coverage=true -m debug -o build -y

echo "==> Building..."
xmake build "${XMAKE_P[@]}" bytecask_tests

BYTECASK_TEST_BIN="$PROJECT_DIR/build/linux/x86_64/debug/bytecask_tests"

if [ ! -x "$BYTECASK_TEST_BIN" ]; then
    echo "ERROR: could not find bytecask_tests binary at $BYTECASK_TEST_BIN"
    exit 1
fi

echo "==> Running tests..."
LLVM_PROFILE_FILE="$COV_DIR/bytecask_tests.profraw" "$BYTECASK_TEST_BIN"

echo "==> Merging profile data..."
llvm-profdata merge -sparse "$COV_DIR"/*.profraw -o "$COV_DIR/coverage.profdata"

echo "==> Exporting MC/DC..."
llvm-cov export "$BYTECASK_TEST_BIN" -instr-profile="$COV_DIR/coverage.profdata" \
    -ignore-filename-regex='tests/|catch2|crc32c|/usr/' \
    -format=text > "$COV_DIR/coverage.json"

echo "==> Generating summary..."
llvm-cov report "$BYTECASK_TEST_BIN" \
    -instr-profile="$COV_DIR/coverage.profdata" \
    -ignore-filename-regex='tests/|catch2|crc32c|/usr/' \
    -show-mcdc-summary

echo ""
echo "==> Generating HTML report..."
llvm-cov show "$BYTECASK_TEST_BIN" \
    -instr-profile="$COV_DIR/coverage.profdata" \
    -ignore-filename-regex='tests/|catch2|crc32c|/usr/' \
    -show-mcdc \
    -format=html \
    -output-dir="$COV_DIR/html"

echo ""
echo "==> Generating lcov report (for VS Code Coverage Gutters)..."
llvm-cov export "$BYTECASK_TEST_BIN" \
    -instr-profile="$COV_DIR/coverage.profdata" \
    -ignore-filename-regex='tests/|catch2|crc32c|/usr/' \
    -format=lcov > "$PROJECT_DIR/lcov.info"

echo ""
echo "==> MC/DC (see scripts/mcdc_report.py)..."
mcdc_status=0
python3 "$SCRIPT_DIR/mcdc_report.py" "$COV_DIR/coverage.json" \
    --root "$PROJECT_DIR" \
    --require-full "${MCDC_REQUIRED[@]}" \
    --max-exempt "$MCDC_MAX_EXEMPT" | tee "$COV_DIR/html/mcdc.txt" \
    || mcdc_status=$?

echo ""
echo "Coverage HTML report: $COV_DIR/html/index.html"
echo "VS Code: install Coverage Gutters extension, then Ctrl+Shift+P > Coverage Gutters: Display Coverage"

# Restore default config
echo "==> Restoring default build config..."
xmake f "${XMAKE_P[@]}" --coverage= -m release -o build -y

if [ "$mcdc_status" -ne 0 ]; then
    echo "ERROR: MC/DC gate failed (see the MC/DC section above)."
    exit "$mcdc_status"
fi
