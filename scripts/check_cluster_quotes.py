#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verifies that every doc quote in bytecaskdb-cluster/model-check/**/*.p
matches its design document verbatim (after whitespace and inline-markdown
normalization).

Quote comment syntax inside .p files:
  // > [cluster] "Verbatim quote from bytecaskdb-cluster/docs/cluster_design.md"
  // > [sql] "Verbatim quote from bytecaskdb-sql-layer/docs/cluster_design.md"

Multi-line quotes continue on immediately following `// >` lines:
  // > [cluster] "First part of a quote
  // > that continues on the next line."

Optional section-heading references outside double quotes are also checked
against actual Markdown headings in the target document:
  // > [cluster] *Which log is the best*: "Verbatim quote..."
  // > [sql] *Hidden row ids that nodes cannot share*

Every model directory and every behavioral PSrc/*.p file (excluding pure
type/helper/proof-invariant files Common.p, Types.p, Proof.p) must contain at
least one verified doc quote so quotes cannot be deleted to bypass CI.

Usage: scripts/check_cluster_quotes.py [--root DIR]
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

DOC_TAGS = {
    "cluster": "bytecaskdb-cluster/docs/cluster_design.md",
    "sql": "bytecaskdb-sql-layer/docs/cluster_design.md",
}

EXEMPT_PSRC_FILES = {"Common.p", "Types.p", "Proof.p"}

LINK_RE = re.compile(r"\[([^\]]+)\]\([^)]+\)")
HEADING_RE = re.compile(r"^#{1,6}\s+(.+?)\s*$", re.M)
TAG_RE = re.compile(r"^\[([A-Za-z0-9_-]+)\]\s*(.*)$")
QUOTED_RE = re.compile(r'"([^"]+)"')
STAR_HEADING_RE = re.compile(r"\*([^*]+)\*")


def normalize_markdown(text: str) -> str:
    """Strips inline markdown (links, backticks, emphasis), table pipes, and
    blockquote prefixes, and collapses whitespace to single spaces."""
    text = LINK_RE.sub(r"\1", text)
    # Remove leading blockquote markers and list bullets at line starts.
    lines = []
    for line in text.splitlines():
        s = line.strip()
        while s.startswith(">"):
            s = s[1:].lstrip()
        if s.startswith("- "):
            s = s[2:]
        lines.append(s)
    text = "\n".join(lines)
    text = text.replace("`", "")
    text = text.replace("**", "").replace("*", "")
    text = text.replace("|", " ")
    return re.sub(r"\s+", " ", text).strip()


def extract_headings(markdown: str) -> set[str]:
    return {normalize_markdown(m.group(1)) for m in HEADING_RE.finditer(markdown)}


def extract_quote_blocks(path: pathlib.Path) -> tuple[list[tuple[int, str, str]], list[str]]:
    """Returns ([(start_line, tag, body), ...], [syntax_errors])."""
    blocks: list[tuple[int, str, str]] = []
    errors: list[str] = []
    cur_line = 0
    cur_tag: str | None = None
    cur_parts: list[str] = []

    def flush() -> None:
        nonlocal cur_line, cur_tag, cur_parts
        if cur_tag is not None:
            blocks.append((cur_line, cur_tag, " ".join(cur_parts).strip()))
        cur_line = 0
        cur_tag = None
        cur_parts = []

    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        # Only inspect comment portion after //.
        idx = raw.find("//")
        if idx < 0:
            flush()
            continue
        comment = raw[idx + 2:].lstrip()
        if not comment.startswith(">") or comment.startswith((">=", ">>")):
            flush()
            continue
        if not (comment == ">" or comment.startswith(("> ", ">\t"))):
            flush()
            errors.append(
                f"{path}:{lineno}: malformed doc-quote comment "
                f"(expected `// > [cluster|sql] ...`): {raw.strip()}"
            )
            continue
        after_gt = comment[1:].lstrip()
        m = TAG_RE.match(after_gt)
        if m:
            flush()
            tag, rest = m.group(1), m.group(2).strip()
            if tag not in DOC_TAGS:
                errors.append(
                    f"{path}:{lineno}: unknown doc tag [{tag}] "
                    f"(expected one of {', '.join(sorted(DOC_TAGS))})"
                )
                continue
            cur_line = lineno
            cur_tag = tag
            if rest:
                cur_parts.append(rest)
        else:
            if cur_tag is None:
                errors.append(
                    f"{path}:{lineno}: `// >` quote line without a preceding "
                    f"[cluster] or [sql] tag"
                )
                continue
            if after_gt:
                cur_parts.append(after_gt)
    flush()
    return blocks, errors


def check_repo(root: pathlib.Path) -> tuple[int, int, list[str]]:
    """Checks all .p files under bytecaskdb-cluster/model-check/.
    Returns (quote_count, heading_count, errors)."""
    docs_norm: dict[str, str] = {}
    docs_headings: dict[str, set[str]] = {}
    errors: list[str] = []

    for tag, rel in DOC_TAGS.items():
        doc_path = root / rel
        if not doc_path.exists():
            errors.append(f"missing design doc for [{tag}]: {rel}")
            continue
        raw = doc_path.read_text(encoding="utf-8")
        docs_norm[tag] = normalize_markdown(raw)
        docs_headings[tag] = extract_headings(raw)

    if errors:
        return 0, 0, errors

    mc_root = root / "bytecaskdb-cluster" / "model-check"
    if not mc_root.exists():
        return 0, 0, [f"missing directory: {mc_root}"]

    models = sorted(p.parent for p in mc_root.glob("*/*.pproj"))
    if not models:
        return 0, 0, [f"no .pproj models found under {mc_root}"]

    total_quotes = 0
    total_headings = 0

    for model in models:
        model_quotes = 0
        for pfile in sorted(model.rglob("*.p")):
            rel = pfile.relative_to(root)
            blocks, syntax_errors = extract_quote_blocks(pfile)
            for err in syntax_errors:
                errors.append(err.replace(str(pfile), str(rel), 1))

            file_quotes = 0
            for start_line, tag, body in blocks:
                if body.count('"') % 2 != 0:
                    errors.append(
                        f"{rel}:{start_line}: unmatched double quote in `// > [{tag}]` block"
                    )
                    continue
                quotes = QUOTED_RE.findall(body)
                outside = QUOTED_RE.sub("", body)
                headings = STAR_HEADING_RE.findall(outside)
                if not quotes and not headings:
                    errors.append(
                        f'{rel}:{start_line}: `// > [{tag}]` block contains neither '
                        f'a "..." quote nor a *Heading* reference'
                    )
                    continue
                for q in quotes:
                    total_quotes += 1
                    file_quotes += 1
                    model_quotes += 1
                    nq = normalize_markdown(q)
                    if not nq:
                        errors.append(f"{rel}:{start_line}: empty quote in `// > [{tag}]`")
                    elif nq not in docs_norm[tag]:
                        errors.append(
                            f'{rel}:{start_line}: [{tag}] quote not found verbatim in '
                            f'{DOC_TAGS[tag]}: "{q}"'
                        )
                for h in headings:
                    total_headings += 1
                    nh = normalize_markdown(h)
                    if nh not in docs_headings[tag]:
                        errors.append(
                            f"{rel}:{start_line}: [{tag}] heading *{h}* not found in "
                            f"{DOC_TAGS[tag]}"
                        )

            if pfile.parent.name == "PSrc" and pfile.name not in EXEMPT_PSRC_FILES:
                if file_quotes == 0:
                    errors.append(
                        f"{rel}: behavioral model file has zero `// >` doc quotes"
                    )

        if model_quotes == 0:
            errors.append(
                f"{model.relative_to(root)}: model directory has zero `// >` doc quotes"
            )

    return total_quotes, total_headings, errors


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parent.parent))
    args = ap.parse_args(argv)
    root = pathlib.Path(args.root).resolve()

    quotes, headings, errors = check_repo(root)
    for err in errors:
        print(err)
    print(
        f"check_cluster_quotes: {quotes} quote(s), {headings} heading(s) checked, "
        f"{len(errors)} error(s)"
    )
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
