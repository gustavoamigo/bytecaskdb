#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Checks the P models of the cluster design.

A model is clean when its reference checks pass and every mutant fails for the
reason its row names. See README.md for what each backend can and cannot show.

  run.py                 every model
  run.py outcomes        one model
  run.py outcomes tcFoo  one check of it, with its output

Each model is a directory with one .pproj and either
  checks.txt   rows of `testcase | ok or bug:<text> | pex or check | budget | what`
               budget: seconds for pex, schedules for check
  mutants/     patches of a PVerifier proof, each with a `Breaks: <invariant>` line
"""

import argparse
import concurrent.futures
import dataclasses
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
BUILD = HERE.parent.parent / "build" / "cluster-model-check"
JOBS = max(1, (os.cpu_count() or 2) // 4)
# The verifier starts one JVM per goal and core, so two proofs fill a machine.
PROOF_JOBS = 2
PROOF_TIMEOUT = 1800  # seconds; see README.md, Running the checks
ENV = {**os.environ, "JAVA_OPTS": "-XX:+UseSerialGC -XX:TieredStopAtLevel=1 -Xss16m"}

# P 3.1 reads the verifier's output only after it has exited, so output that
# fills the pipe hangs both. It parses the FAILED and UNDEF lines and the exit
# status; the shim drops the rest that grows with the proof. It also raises the
# time limit of a query: P writes 600 for seconds, z3 reads milliseconds, and a
# busy machine then leaves a good proof undecided. More time proves nothing false.
UCLID_SHIM = """#!/bin/bash
set -o pipefail
sed -i 's/":Timeout", 600)/":Timeout", 10000)/' "${{@: -1}}" || exit
{real} "$@" | {{ grep -v '^ *PASSED ->' || true; }}
"""


def install_uclid_shim():
    real = shutil.which("uclid")
    if real is None:
        raise RuntimeError("uclid is not on PATH; see README.md, Running the checks")
    shim = BUILD / "bin" / "uclid"
    shim.parent.mkdir(parents=True, exist_ok=True)
    staged = shim.with_name(f"uclid.{os.getpid()}")
    staged.write_text(UCLID_SHIM.format(real=shlex.quote(real)))
    staged.chmod(0o755)
    staged.replace(shim)  # another run may be using it
    ENV["PATH"] = f"{shim.parent}{os.pathsep}{os.environ['PATH']}"


@dataclasses.dataclass
class Result:
    name: str
    ok: bool
    detail: str
    seconds: float
    output: str = ""


def run(args, cwd, timeout):
    """The combined output, and whether it ended by itself."""
    try:
        done = subprocess.run(args, cwd=cwd, timeout=timeout, text=True, env=ENV,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return done.stdout, True
    except subprocess.TimeoutExpired as e:
        out = e.stdout or b""
        return out.decode(errors="replace") if isinstance(out, bytes) else out, False


def stage(model, name):
    """A copy of the model to build in, so nothing is generated in the source."""
    target = BUILD / name
    shutil.rmtree(target, ignore_errors=True)
    shutil.copytree(model, target, ignore=shutil.ignore_patterns(
        "PGenerated", "PCheckerOutput", "mutants"))
    return target


def compile_model(directory, mode, timeout=600):
    out, ended = run(["p", "compile", "--mode", mode], directory, timeout)
    if not ended or "Compilation succeeded" not in out:
        why = "failed" if ended else f"did not end in {timeout} s"
        raise RuntimeError(f"{directory.name}: compile --mode {mode} {why}\n{out}")
    return out


def read_checks(path):
    for line in path.read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            fields = [f.strip() for f in line.split("|")]
            if len(fields) != 5:
                raise RuntimeError(f"{path}: expected 5 fields: {line}")
            yield fields


def check(directory, testcase, expect, backend, budget):
    start = time.monotonic()
    outdir = f"PCheckerOutput/{backend}-{testcase}"
    if backend == "pex":
        out, ended = run(["p", "check", "--mode", "pex", "-tc", testcase, "-o", outdir,
                          "--timeout", budget, "--memout", "4", "--sch-pex", "dfs",
                          "--checker-args", ":--schedules-per-task:1000000"],
                         directory, int(budget) + 60)
        found = re.search(r"Result: (.*?)\s*(?:\x1b|$)", out, re.M)
        verdict = found.group(1) if found else "no result"
        clean = verdict == "correct for any depth"
        bug = verdict.startswith("found cex") and "too many choices" not in out.lower()
        states = re.search(r"Explored ([\d,]+) distinct states", out)
        detail = verdict + (f", {states.group(1)} states" if states else "")
    elif backend == "check":
        out, ended = run(["p", "check", "-tc", testcase, "-o", outdir, "-s", budget,
                          "--seed", "1"], directory, 600)
        found = re.search(r"Found (\d+) bug", out)
        clean = ended and found is not None and found.group(1) == "0"
        bug = found is not None and found.group(1) != "0"
        schedules = re.search(r"Explored (\d+) schedules", out)
        detail = ("no bug" if clean else "bug" if bug else "no result") + (
            f" in {schedules.group(1)} schedules" if schedules else "")
    else:
        raise RuntimeError(f"{testcase}: unknown backend {backend}")

    if expect == "ok":
        ok = clean
    else:
        text = expect.removeprefix("bug:").strip()
        traces = "\n".join(f.read_text(errors="replace")
                           for f in (directory / outdir).rglob("*") if f.suffix in (".txt", ".log"))
        named = text in out or text in traces
        ok = bug and named
        detail += "" if not bug else f", {text!r}" if named else f", but not {text!r}"
    return Result(f"{testcase} [{backend}]", ok, detail, time.monotonic() - start, out)


def prove(directory):
    """Whether every goal is proven, how many, and the output."""
    try:
        out = compile_model(directory, "pverifier", PROOF_TIMEOUT)
    except RuntimeError as e:
        return False, 0, str(e)
    verified = re.search(r"Verified (\d+) invariants", out)
    complete = (verified is not None and int(verified.group(1)) > 0
                and "Failed to verify" not in out and "Remaining Goals" not in out
                and "default P proof obligations" in out)
    return complete, int(verified.group(1)) if verified else 0, out


def prove_reference(model):
    start = time.monotonic()
    complete, count, out = prove(stage(model, model.name))
    return Result(f"{model.name} [proof]", complete, f"{count} invariants",
                  time.monotonic() - start, out)


def unsound_uses(source):
    """What P 3.1's verifier accepts silently and a proof must not contain.

    `prove X` checks that a step keeps X. That X holds at the start is checked
    only for the names in `prove default using ...`, and `using Y` assumes Y
    after the step as well as before it. So every invariant must be named under
    default, and `using` may only name what is proven above it.
    """
    source = re.sub(r"//.*", "", source)
    if re.search(r"\bassume\b", source):
        yield "an assume can make a proof vacuous"
    groups = {}
    for group, body in re.findall(r"\b(?:Lemma|Theorem)\s+(\w+)\s*\{(.*?)\}", source, re.S):
        groups[group] = {f"{group}_{i}" for i in re.findall(r"\binvariant\s+(\w+)\s*:", body)}
    outside = re.sub(r"\b(?:Lemma|Theorem)\s+\w+\s*\{.*?\}", "", source, flags=re.S)
    outside = re.sub(r"\bforeach\b.*?\{", "", outside, flags=re.S)
    declared = set(re.findall(r"\binvariant\s+(\w+)\s*:", outside)).union(*groups.values())

    def expand(names):
        return set().union(*(groups.get(n, {n}) for n in re.findall(r"\w+", names)))

    proven = set()
    default = None
    for goals, used in re.findall(r"\bprove\s+([\w\s,]+?)(?:\s+using\s+([\w\s,]+?))?\s*;", source):
        if goals.strip() == "default":
            default = expand(used)
            continue
        if early := expand(used) - proven:
            yield f"{goals.strip()} uses {sorted(early)} before their proof"
        proven |= expand(goals)
    if missing := declared - (default or set()):
        yield f"not in `prove default using`, so never checked at the start: {sorted(missing)}"
    if missing := declared - proven:
        yield f"never proven: {sorted(missing)}"


def refuse_false(model):
    """`false` must fail at the start, or the init-conditions contradict."""
    start = time.monotonic()
    directory = stage(model, f"{model.name}-false")
    for source in directory.rglob("*.p"):
        source.write_text(re.sub(r"\bprove\s+default\s+using\b", "prove default using planted_false,",
                                 source.read_text()))
    source.write_text(source.read_text() + "\ninvariant planted_false: false;\n")
    _, _, out = prove(directory)
    refused = "Failed to verify invariant planted_false at base case" in out
    return Result(f"{model.name}: `false` is refused", refused, "",
                  time.monotonic() - start, out)


def prove_mutant(model, patch):
    start = time.monotonic()
    name = f"{model.name}: {patch.stem}"
    breaks = re.search(r"^Breaks: (\S+)", patch.read_text(), re.M).group(1)
    directory = stage(model, f"{model.name}-{patch.stem}")
    applied, _ = run(["patch", "-p1", "-i", str(patch)], directory, 30)
    if "FAILED" in applied or "patching file" not in applied:
        return Result(name, False, "patch does not apply", 0, applied)
    _, _, out = prove(directory)
    caught = re.search(rf"Failed to verify.*{re.escape(breaks)}", out) is not None
    return Result(name, caught, f"{breaks} {'no longer proven' if caught else 'still proven'}",
                  time.monotonic() - start, out)


def check_proof(model, pool):
    sources = "\n".join(p.read_text() for p in sorted(model.rglob("*.p")))
    for problem in unsound_uses(sources):
        yield Result(f"{model.name}: sound use of the verifier", False, problem, 0)
    variants = [pool.submit(prove_reference, model), pool.submit(refuse_false, model)]
    variants += [pool.submit(prove_mutant, model, p)
                 for p in sorted((model / "mutants").glob("*.patch"))]
    for v in variants:
        yield v.result()


def ambiguous_names(model, rows):
    """`p check -tc X` runs every test whose name starts with X, not only X."""
    names = {n for source in model.rglob("PTst/*.p")
             for n in re.findall(r"^\s*test\s+(?:param\s*\(.*?\)\s*)?(\w+)", source.read_text(), re.M)}
    for testcase, _, backend, *_ in rows:
        longer = sorted(n for n in names if n != testcase and n.startswith(testcase))
        if backend == "check" and longer:
            yield Result(f"{testcase} [check]", False, f"also runs {', '.join(longer)}: rename it", 0)


def check_model(model, only, pool):
    rows = [r for r in read_checks(model / "checks.txt") if only is None or r[0] == only]
    yield from ambiguous_names(model, rows)
    directory = stage(model, model.name)
    for mode, backend in (("bugfinding", "check"), ("pex", "pex")):
        if any(r[2] == backend for r in rows):
            compile_model(directory, mode)
    yield from pool.map(lambda r: check(directory, *r[:4]), rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("model", nargs="?")
    parser.add_argument("testcase", nargs="?")
    args = parser.parse_args()

    models = sorted(p.parent for p in HERE.glob("*/*.pproj"))
    if args.model:
        models = [m for m in models if m.name == args.model]
        if not models:
            parser.error(f"no model named {args.model}")

    if any(not (m / "checks.txt").exists() for m in models):
        install_uclid_shim()

    failed = 0
    with (concurrent.futures.ThreadPoolExecutor(JOBS) as pool,
          concurrent.futures.ThreadPoolExecutor(PROOF_JOBS) as proof_pool):
        for model in models:
            results = (check_model(model, args.testcase, pool)
                       if (model / "checks.txt").exists() else check_proof(model, proof_pool))
            print(f"== {model.name}", flush=True)
            for r in results:
                failed += not r.ok
                print(f"{'ok  ' if r.ok else 'FAIL'} {r.name}: {r.detail} ({r.seconds:.0f} s)", flush=True)
                if r.output and (args.testcase or not r.ok):
                    print(r.output)
    print(f"{failed} failed" if failed else "all as expected")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
