#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validates bytecaskdb-cluster/CONTRACT.md and all checks.txt test references.

Checks every table row with a `Proved by` or `Backed by` column:
  - Refuses empty or unrecognized cells.
  - Allows `not verified` (with optional parenthetical note) and, inside
    `## Conditions`, `n/a: ...`.
  - Validates every comma-separated proof/backing token:
      `model:tcName`              exists in model-check/<model>/checks.txt AND PTst/*.p
      `proof-*:InvariantName`     exists as an invariant, Lemma, or Theorem in Proof.p
      `proof-*:mutant:name`       exists as model-check/proof-*/mutants/<name>.patch
      "Catch2 test name"          exists as TEST_CASE("...") in repository test sources
      `scripts/...` or `.../run.py` path exists in the repository
      `<path/CONTRACT.md>` (*Heading*) file exists and contains that Markdown heading
  - Also checks every checks.txt file under bytecaskdb-cluster/model-check/ so no
    row or comment names a nonexistent P test case.

Usage: scripts/check_cluster_contract.py [--root DIR] [--contract PATH]
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

SEPARATOR_RE = re.compile(r"^\|[\s:|-]+\|$")
HEADING_RE = re.compile(r"^#{1,6}\s+(.+?)\s*$", re.M)
TEST_CASE_RE = re.compile(
    r'\b(?:TEST_CASE|TEMPLATE_TEST_CASE)\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)'
)
TEST_CASE_METHOD_RE = re.compile(
    r'\bTEST_CASE_METHOD\(\s*[^,]+,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)'
)
STR_LIT_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')
MODEL_TC_RE = re.compile(r"^`([a-z0-9_-]+):(tc[A-Za-z0-9_]+)`$")
PROOF_MUTANT_RE = re.compile(r"^`(proof-[a-z0-9_-]+):mutant:([A-Za-z0-9_-]+)`$")
PROOF_INV_RE = re.compile(r"^`(proof-[a-z0-9_-]+):([A-Za-z0-9_]+)`$")
CATCH2_RE = re.compile(r'^"([^"]+)"$')
PATH_RE = re.compile(r"^`((?:scripts|bytecaskdb-cluster)/[^`\s]+)`$")
CONTRACT_REF_RE = re.compile(r"^`((?:[A-Za-z0-9_/-]+/)?CONTRACT\.md)`\s+\(\*([^*]+)\*\)$")


def normalize_heading(text: str) -> str:
    text = text.replace("`", "").replace("**", "").replace("*", "")
    return re.sub(r"\s+", " ", text).strip().lower()


def split_table_cells(row: str) -> list[str]:
    out: list[str] = []
    cur = ""
    in_code = False
    for ch in row.strip().strip("|"):
        if ch == "`":
            in_code = not in_code
        if ch == "|" and not in_code:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    out.append(cur.strip())
    return out


def split_tokens(cell: str) -> list[str]:
    """Splits a cell on commas outside backticks, double quotes, and parens."""
    tokens: list[str] = []
    cur = ""
    in_code = False
    in_quote = False
    depth = 0
    for ch in cell:
        if ch == "`" and not in_quote:
            in_code = not in_code
        elif ch == '"' and not in_code:
            in_quote = not in_quote
        elif not in_code and not in_quote:
            if ch == "(":
                depth += 1
            elif ch == ")" and depth > 0:
                depth -= 1
            elif ch == "," and depth == 0:
                if cur.strip():
                    tokens.append(cur.strip())
                cur = ""
                continue
        cur += ch
    if cur.strip():
        tokens.append(cur.strip())
    return tokens


def strip_trailing_note(token: str) -> tuple[str, bool]:
    """Strips an optional trailing ` (...)` explanatory note when it is NOT a
    CONTRACT.md (*Section*) reference. Returns (core_token, had_note)."""
    if CONTRACT_REF_RE.match(token):
        return token, False
    if not token.endswith(")"):
        return token, False
    # Find matching opening paren for the final ')'.
    depth = 0
    in_code = False
    for i in range(len(token) - 1, -1, -1):
        ch = token[i]
        if ch == "`":
            in_code = not in_code
        elif not in_code:
            if ch == ")":
                depth += 1
            elif ch == "(":
                depth -= 1
                if depth == 0:
                    prefix = token[:i].rstrip()
                    if prefix:
                        return prefix, True
                    return token, False
    return token, False


def load_models(mc_root: pathlib.Path):
    """Loads checks.txt rows, PTst test names, Proof.p symbols, and mutants."""
    checks_rows: dict[str, set[str]] = {}
    ptst_tests: dict[str, set[str]] = {}
    proof_symbols: dict[str, set[str]] = {}
    proof_mutants: dict[str, set[str]] = {}
    errors: list[str] = []

    for pproj in sorted(mc_root.glob("*/*.pproj")):
        model = pproj.parent
        checks_file = model / "checks.txt"
        if checks_file.exists():
            tests = {
                n
                for src in model.rglob("PTst/*.p")
                for n in re.findall(
                    r"^\s*test\s+(?:param\s*\(.*?\)\s*)?(\w+)",
                    src.read_text(encoding="utf-8"),
                    re.M,
                )
            }
            ptst_tests[model.name] = tests
            row_names: set[str] = set()
            for lineno, line in enumerate(
                checks_file.read_text(encoding="utf-8").splitlines(), 1
            ):
                stripped = line.strip()
                if not stripped:
                    continue
                if stripped.startswith("#"):
                    for tc in re.findall(r"\btc[A-Z]\w+\b", stripped):
                        if tc not in tests:
                            errors.append(
                                f"{checks_file.relative_to(mc_root.parent.parent)}:{lineno}: "
                                f"comment references nonexistent test `{tc}`"
                            )
                    continue
                fields = [f.strip() for f in stripped.split("|")]
                if len(fields) != 5:
                    errors.append(
                        f"{checks_file.relative_to(mc_root.parent.parent)}:{lineno}: "
                        f"expected 5 fields"
                    )
                    continue
                tc = fields[0]
                if tc in row_names:
                    errors.append(
                        f"{checks_file.relative_to(mc_root.parent.parent)}:{lineno}: "
                        f"duplicate test row `{tc}`"
                    )
                row_names.add(tc)
                if tc not in tests:
                    errors.append(
                        f"{checks_file.relative_to(mc_root.parent.parent)}:{lineno}: "
                        f"checks.txt names nonexistent test `{tc}`"
                    )
            checks_rows[model.name] = row_names
        else:
            proof_p = model / "PSrc" / "Proof.p"
            if not proof_p.exists():
                errors.append(f"missing Proof.p in {model.name}")
                continue
            src = re.sub(r"//.*", "", proof_p.read_text(encoding="utf-8"))
            syms: set[str] = set()
            for group, body in re.findall(
                r"\b(?:Lemma|Theorem)\s+(\w+)\s*\{(.*?)\}", src, re.S
            ):
                syms.add(group)
                for inv in re.findall(r"\binvariant\s+(\w+)\s*:", body):
                    syms.add(inv)
                    syms.add(f"{group}_{inv}")
            outside = re.sub(r"\b(?:Lemma|Theorem)\s+\w+\s*\{.*?\}", "", src, flags=re.S)
            for inv in re.findall(r"\binvariant\s+(\w+)\s*:", outside):
                syms.add(inv)
            proof_symbols[model.name] = syms
            proof_mutants[model.name] = {
                p.stem for p in (model / "mutants").glob("*.patch")
            }

    return checks_rows, ptst_tests, proof_symbols, proof_mutants, errors


def load_catch2_tests(root: pathlib.Path) -> set[str]:
    names: set[str] = set()
    for base in (
        root / "tests",
        root / "bytecaskdb-sql-layer" / "tests",
        root / "bytecaskdb-cluster" / "tests",
    ):
        if not base.exists():
            continue
        for src in base.rglob("*.cpp"):
            text = src.read_text(encoding="utf-8", errors="replace")
            for pat in (TEST_CASE_RE, TEST_CASE_METHOD_RE):
                for m in pat.finditer(text):
                    joined = "".join(STR_LIT_RE.findall(m.group(1)))
                    if joined:
                        names.add(joined)
    return names


def load_contract_headings(root: pathlib.Path) -> dict[str, set[str]]:
    out: dict[str, set[str]] = {}
    for rel in (
        "CONTRACT.md",
        "bytecaskdb-sql-layer/CONTRACT.md",
        "bytecaskdb-cluster/CONTRACT.md",
    ):
        p = root / rel
        if p.exists():
            text = p.read_text(encoding="utf-8")
            out[rel] = {normalize_heading(m.group(1)) for m in HEADING_RE.finditer(text)}
    return out


def iter_contract_cells(text: str):
    """Yields (lineno, section, col_kind, cell) for every Proved by / Backed by row.

    Special `col_kind` error sentinels yielded so callers report explicit errors
    instead of silently dropping rows:
      - "__missing_col__": table header lacks `Proved by` or `Backed by`
      - "__malformed_row__": table row is missing its leading/trailing `|` or has wrong column count
      - "__orphan_pipe__": non-empty `|` line outside any valid Markdown table
      - "__unclosed_fence__": fenced code block is still open at EOF
    """
    lines = text.splitlines()
    section = ""
    in_fence = False
    fence_start = 0
    i = 0
    while i < len(lines):
        raw = lines[i]
        stripped = raw.strip()
        if stripped.startswith("```"):
            if not in_fence:
                fence_start = i + 1
            in_fence = not in_fence
            i += 1
            continue
        if in_fence:
            i += 1
            continue
        m_sec = re.match(r"^##\s+(.+?)\s*$", stripped)
        if m_sec:
            section = normalize_heading(m_sec.group(1))
            i += 1
            continue
        if (
            i + 1 < len(lines)
            and stripped.startswith("|")
            and stripped.endswith("|")
            and SEPARATOR_RE.match(lines[i + 1].strip())
        ):
            header = [c.lower() for c in split_table_cells(stripped)]
            col = next(
                (
                    n
                    for n, c in enumerate(header)
                    if c.startswith("proved by") or c.startswith("backed by")
                ),
                None,
            )
            if col is None:
                yield i + 1, section, "__missing_col__", raw
            col_kind = header[col] if col is not None else ""
            j = i + 2
            while j < len(lines) and lines[j].strip():
                row_stripped = lines[j].strip()
                if not row_stripped.startswith("|"):
                    if "|" in row_stripped:
                        yield j + 1, section, "__malformed_row__", lines[j]
                        j += 1
                        continue
                    break
                if not row_stripped.endswith("|"):
                    yield j + 1, section, "__malformed_row__", lines[j]
                elif col is not None:
                    row = split_table_cells(row_stripped)
                    if len(row) != len(header):
                        yield j + 1, section, "__malformed_row__", lines[j]
                    else:
                        yield j + 1, section, col_kind, row[col]
                j += 1
            i = j
        elif stripped.startswith("|"):
            yield i + 1, section, "__orphan_pipe__", raw
            i += 1
        else:
            i += 1
    if in_fence:
        yield fence_start, section, "__unclosed_fence__", lines[fence_start - 1]


def check_contract(root: pathlib.Path, contract_path: pathlib.Path):
    mc_root = root / "bytecaskdb-cluster" / "model-check"
    checks_rows, ptst_tests, proof_symbols, proof_mutants, errors = load_models(mc_root)
    catch2_names = load_catch2_tests(root)
    contract_headings = load_contract_headings(root)

    if not contract_path.exists():
        return {"errors": [f"missing contract file: {contract_path}"]}

    rel_contract = (
        contract_path.relative_to(root)
        if contract_path.is_relative_to(root)
        else contract_path
    )
    text = contract_path.read_text(encoding="utf-8")

    stats = {
        "guarantee_rows": 0,
        "guarantee_verified": 0,
        "guarantee_partial": 0,
        "guarantee_not_verified": 0,
        "condition_rows": 0,
        "assumption_rows": 0,
        "tokens_checked": 0,
        "errors": errors,
    }

    for lineno, section, col_kind, cell in iter_contract_cells(text):
        if col_kind == "__missing_col__":
            errors.append(
                f"{rel_contract}:{lineno}: table header missing `Proved by` or `Backed by` column: {cell}"
            )
            continue
        if col_kind == "__malformed_row__":
            errors.append(
                f"{rel_contract}:{lineno}: malformed table row (missing leading/trailing `|` or column count mismatch): {cell}"
            )
            continue
        if col_kind == "__orphan_pipe__":
            errors.append(
                f"{rel_contract}:{lineno}: orphaned or malformed table line outside a valid Markdown table: {cell}"
            )
            continue
        if col_kind == "__unclosed_fence__":
            errors.append(
                f"{rel_contract}:{lineno}: unclosed fenced code block hides remainder of file"
            )
            continue
        is_assumption = col_kind.startswith("backed by")
        is_condition = section == "conditions"
        if is_assumption:
            stats["assumption_rows"] += 1
        elif is_condition:
            stats["condition_rows"] += 1
        else:
            stats["guarantee_rows"] += 1

        stripped = cell.strip()
        if not stripped:
            errors.append(f"{rel_contract}:{lineno}: empty `{col_kind}` cell")
            continue

        # Allow `not verified` (optionally with parenthetical note) anywhere.
        core_nv, _ = strip_trailing_note(stripped)
        if core_nv == "not verified":
            if not is_assumption and not is_condition:
                stats["guarantee_not_verified"] += 1
            continue

        # Allow `n/a: ...` inside ## Conditions.
        if is_condition and stripped.startswith("n/a:"):
            continue

        tokens = split_tokens(stripped)
        if not tokens:
            errors.append(f"{rel_contract}:{lineno}: empty `{col_kind}` cell")
            continue

        row_has_not_verified_note = "not verified" in stripped.lower()
        if not is_assumption and not is_condition:
            if row_has_not_verified_note:
                stats["guarantee_partial"] += 1
            else:
                stats["guarantee_verified"] += 1

        for raw_tok in tokens:
            tok, _ = strip_trailing_note(raw_tok)
            if tok == "not verified":
                continue
            stats["tokens_checked"] += 1

            if m := MODEL_TC_RE.match(tok):
                model, tc = m.group(1), m.group(2)
                if model not in checks_rows:
                    errors.append(
                        f"{rel_contract}:{lineno}: unknown model `{model}` in `{tok}`"
                    )
                else:
                    if tc not in checks_rows[model]:
                        errors.append(
                            f"{rel_contract}:{lineno}: `{tc}` not in {model}/checks.txt"
                        )
                    if tc not in ptst_tests[model]:
                        errors.append(
                            f"{rel_contract}:{lineno}: `{tc}` not declared in {model}/PTst/*.p"
                        )
            elif m := PROOF_MUTANT_RE.match(tok):
                proof, mutant = m.group(1), m.group(2)
                if proof not in proof_mutants:
                    errors.append(
                        f"{rel_contract}:{lineno}: unknown proof `{proof}` in `{tok}`"
                    )
                elif mutant not in proof_mutants[proof]:
                    errors.append(
                        f"{rel_contract}:{lineno}: mutant `{mutant}` not found in {proof}/mutants/"
                    )
            elif m := PROOF_INV_RE.match(tok):
                proof, sym = m.group(1), m.group(2)
                if proof not in proof_symbols:
                    errors.append(
                        f"{rel_contract}:{lineno}: unknown proof `{proof}` in `{tok}`"
                    )
                elif sym not in proof_symbols[proof]:
                    errors.append(
                        f"{rel_contract}:{lineno}: symbol `{sym}` not declared in {proof}/PSrc/Proof.p"
                    )
            elif m := CATCH2_RE.match(tok):
                name = m.group(1)
                if name not in catch2_names:
                    errors.append(
                        f'{rel_contract}:{lineno}: Catch2 test "{name}" not found in tests/'
                    )
            elif m := CONTRACT_REF_RE.match(tok):
                doc_rel, heading = m.group(1), m.group(2)
                if doc_rel not in contract_headings:
                    errors.append(
                        f"{rel_contract}:{lineno}: unknown contract `{doc_rel}`"
                    )
                elif normalize_heading(heading) not in contract_headings[doc_rel]:
                    errors.append(
                        f"{rel_contract}:{lineno}: heading *{heading}* not found in `{doc_rel}`"
                    )
            elif m := PATH_RE.match(tok):
                rel_p = m.group(1)
                if not (root / rel_p).exists():
                    errors.append(
                        f"{rel_contract}:{lineno}: referenced path `{rel_p}` does not exist"
                    )
            else:
                errors.append(
                    f"{rel_contract}:{lineno}: unrecognized `{col_kind}` token: {raw_tok}"
                )

    return stats


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parent.parent))
    ap.add_argument("--contract", default=None)
    args = ap.parse_args(argv)

    root = pathlib.Path(args.root).resolve()
    contract_path = (
        pathlib.Path(args.contract).resolve()
        if args.contract
        else root / "bytecaskdb-cluster" / "CONTRACT.md"
    )
    stats = check_contract(root, contract_path)
    for err in stats["errors"]:
        print(err)
    print(
        f"check_cluster_contract: "
        f"{stats.get('guarantee_rows', 0)} guarantee row(s) "
        f"({stats.get('guarantee_verified', 0)} verified, "
        f"{stats.get('guarantee_partial', 0)} partially verified, "
        f"{stats.get('guarantee_not_verified', 0)} not verified), "
        f"{stats.get('condition_rows', 0)} condition row(s), "
        f"{stats.get('assumption_rows', 0)} assumption row(s), "
        f"{stats.get('tokens_checked', 0)} token(s) checked, "
        f"{len(stats['errors'])} error(s)"
    )
    return 1 if stats["errors"] else 0


if __name__ == "__main__":
    sys.exit(main())
