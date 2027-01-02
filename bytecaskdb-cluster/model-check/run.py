#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Checks the P models of the cluster design.

A model is clean when its reference checks pass and every mutant fails for the
reason its row names. See README.md for what each backend can and cannot show.

  run.py                         every model
  run.py outcomes                one model
  run.py outcomes tcFoo          one check of it, with its output
  run.py --validate-only         fast static validation (no P/Java needed)
  run.py failover --tier pr      curated PR subset of failover (~5-20 min per CI shard)
  run.py failover --shard 1/4    deterministic 1-indexed shard of checks.txt

Each model is a directory with one .pproj and either
  checks.txt   rows of `testcase | ok or bug:<text> | pex[:strategy] or check | budget | what`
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
PROOF_TIMEOUT = 7200  # seconds; see README.md, Running the checks
ENV = {**os.environ, "JAVA_OPTS": "-XX:+UseSerialGC -XX:TieredStopAtLevel=1 -Xss16m"}

# Curated PR subset (~5-20 min per CI shard) for `failover`, covering core commits, reads,
# refusals, catch_up, Unknown, vacuum, 5-node boundary snapshots, POSIX dir swaps,
# offline tail rewind, db()/wait() applications, handover, membership, repeated
# messages, and representative mutants for each area.
PR_TIER_TESTS = {
    "failover": {
        # Core commits, reads, refusals, catch_up, Unknown, restarts, copies
        "tcCommits",
        "tcCommitsInParts",
        "tcRestart",
        "tcDiskLoss",
        "tcEngineFails",
        "tcCopyNames",
        "tcReads",
        "tcRefusal",
        "tcCatchUp",
        "tcUnknown",
        "tcVacuum",
        "tcStart",
        "tcProceeds",
        "tcCatchUpIdle",
        "tcBoundIdle",
        # Five-node vacuum & commit-unit boundary snapshots
        "tcFiveSnapshotGap",
        "tcNoUnitBoundarySnapshots",
        # POSIX two-step directory swaps (PSrc/Dirs.p)
        "tcDirsSteps",
        "tcDirsSyncedAtRemoval",
        "tcDirsOldNotCleared",
        # Offline tail rewind via DB::truncate_after & vacuum-floor clamping
        # (tcRewindVacuum and tcRewindVacuumPromoted run in nightly due to 500s+ runtime)
        "tcRewind",
        "tcRewindReads",
        "tcRewindUnregistered",
        "tcRewindPastVacuum",
        "tcVacuumUnclamped",
        # db() snapshots, wait() & plans on db() (PTst/Applications.p)
        "tcBaseTwoWrites",
        "tcBaseWait",
        # wait() for an abandoned position, both Ack levels (PTst/Waits.p)
        "tcWaitAsks",
        "tcWaitIdleThreeTerms",
        "tcWaitOnlyAtEnd",
        "tcWaitNeverAsks",
        "tcWaitOtherOnHeld",
        # Ack::Caller when the leader is replaced (PTst/Callers.p)
        "tcCallerThree",
        "tcCallerOfFive",
        "tcCallerLeaderLost",
        "tcCallerAnyTerm",
        "tcCallerAnyNamed",
        "tcCallerNotHeard",
        # Handover (PTst/Handover.p)
        "tcHandover",
        "tcHandoverOfFive",
        "tcHandoverEarly",
        # Membership & lost record (PTst/Members.p)
        "tcMembersThree",
        "tcMembersTwoWrites",
        "tcMembersGone",
        "tcMembersLostRecord",
        # Recovery with the old directories in place, and bounded pruning (PTst/Recovery.p)
        "tcRecoverTail",
        "tcLostControllerAtOnce",
        "tcLostFirstTermOne",
        "tcRecoverAfterCommit",
        "tcLostRedoAsGone",
        "tcLostMarkersDropped",
        "tcRecoverAdded",
        "tcRecoverNext",
        "tcLostNextByRank",
        "tcLostOneListStarts",
        "tcLostOneListEmptied",
        "tcRestOfFive",
        "tcPruneAllOlder",
        # Repeated messages (PTst/Repeated.p)
        "tcTwiceTwoWrites",
        "tcTwiceIdle",
        # Key mutants across protocol areas
        "tcRegisterUnfenced",
        "tcMarkersPruned",
        "tcReportWithoutPromise",
        "tcLongestLogWins",
        "tcAckAlone",
        "tcAckBeforeOwnMarker",
        "tcReadAllAfterRestart",
        "tcShownAtOnce",
        "tcAnswerUnconfirmed",
        "tcCopyKeptOnLead",
        "tcCopyOfTwoDirectories",
        "tcReportAcrossSwap",
        "tcPullAcrossSwap",
        "tcPromiseAcrossSwap",
        "tcPromiseAcrossRewind",
        "tcRetainMajority",
        "tcBoundKept",
        "tcReportsKept",
        "tcChangeBeforeMarker",
        "tcLostAnyMajority",
        "tcLostLastList",
    },
}

# P 3.1 reads the verifier's output only after it has exited, so output that
# fills the pipe hangs both. It parses the FAILED and UNDEF lines and the exit
# status; the shim drops the rest that grows with the proof. P also discards
# uclid's stdout/stderr rather than forwarding it, so the shim records any
# non-zero exit or missing `Finished execution for module` line to a per-proof
# marker file (`UCLID_SHIM_ERR_FILE`) checked by `prove()`. It also raises the
# time limit of a query: P writes 600 for seconds, z3 reads milliseconds, and a
# busy machine then leaves a good proof undecided. More time proves nothing false.
UCLID_SHIM = """#!/bin/bash
sed -i 's/":Timeout", 600)/":Timeout", 30000)/' "${{@: -1}}" || exit
tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT
{real} "$@" >"$tmp" 2>&1
rc=$?
grep -v '^ *PASSED ->' "$tmp" || true
if [ "$rc" -ne 0 ] || ! grep -q 'Finished execution for module' "$tmp"; then
  msg="UCLID_SHIM_ERROR: uclid exited with status $rc (non-zero exit or missing 'Finished execution for module')"
  if [ -n "${{UCLID_SHIM_ERR_FILE:-}}" ]; then
    {{
      echo "$msg"
      grep -v '^ *PASSED ->' "$tmp" | head -n 40 || true
    }} >> "$UCLID_SHIM_ERR_FILE"
  fi
  echo "$msg" >&2
  if [ "$rc" -ne 0 ]; then
    exit "$rc"
  fi
  exit 1
fi
"""


def write_uclid_shim(real, shim):
    shim.parent.mkdir(parents=True, exist_ok=True)
    staged = shim.with_name(f"{shim.name}.{os.getpid()}")
    staged.write_text(UCLID_SHIM.format(real=shlex.quote(str(real))))
    staged.chmod(0o755)
    staged.replace(shim)  # another run may be using it


def install_uclid_shim():
    real = shutil.which("uclid")
    if real is None:
        raise RuntimeError("uclid is not on PATH; see README.md, Running the checks")
    shim = BUILD / "bin" / "uclid"
    write_uclid_shim(real, shim)
    ENV["PATH"] = f"{shim.parent}{os.pathsep}{os.environ['PATH']}"


@dataclasses.dataclass
class Result:
    name: str
    ok: bool
    detail: str
    seconds: float
    output: str = ""


def run(args, cwd, timeout, extra_env=None):
    """The combined output, whether it ended by itself, and exit status."""
    env = {**ENV, **extra_env} if extra_env else ENV
    try:
        done = subprocess.run(args, cwd=cwd, timeout=timeout, text=True, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return done.stdout, True, done.returncode
    except subprocess.TimeoutExpired as e:
        out = e.stdout or b""
        return out.decode(errors="replace") if isinstance(out, bytes) else out, False, -1


def stage(model, name):
    """A copy of the model to build in, so nothing is generated in the source."""
    target = BUILD / name
    shutil.rmtree(target, ignore_errors=True)
    shutil.copytree(model, target, ignore=shutil.ignore_patterns(
        "PGenerated", "PCheckerOutput", "mutants"))
    return target


def compile_model(directory, mode, timeout=600, extra_env=None):
    out, ended, rc = run(["p", "compile", "--mode", mode], directory, timeout,
                         extra_env=extra_env)
    if not ended or rc != 0 or "Compilation succeeded" not in out:
        why = f"failed (exit {rc})" if ended else f"did not end in {timeout} s"
        raise RuntimeError(f"{directory.name}: compile --mode {mode} {why}\n{out}")
    return out


VALID_PEX_STRATEGIES = ("dfs", "random")


def parse_backend(spec):
    """Splits `pex`, `pex:<strategy>`, or `check` into (backend, strategy)."""
    if spec == "check":
        return "check", None
    if spec == "pex":
        return "pex", "dfs"
    if spec.startswith("pex:") and len(spec) > 4:
        strategy = spec.split(":", 1)[1]
        if strategy not in VALID_PEX_STRATEGIES:
            raise RuntimeError(
                f"unknown PEx scheduler strategy {strategy!r} "
                f"(expected one of {', '.join(VALID_PEX_STRATEGIES)})"
            )
        return "pex", strategy
    raise RuntimeError(f"unknown backend specification: {spec!r}")


def read_checks(path):
    for line in path.read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            fields = [f.strip() for f in line.split("|")]
            if len(fields) != 5:
                raise RuntimeError(f"{path}: expected 5 fields: {line}")
            yield fields


def ptst_names(model):
    return {n for source in model.rglob("PTst/*.p")
            for n in re.findall(r"^\s*test\s+(?:param\s*\(.*?\)\s*)?(\w+)",
                                source.read_text(), re.M)}


def declared_invariants(source):
    source = re.sub(r"//.*", "", source)
    groups = {}
    for group, body in re.findall(r"\b(?:Lemma|Theorem)\s+(\w+)\s*\{(.*?)\}", source, re.S):
        groups[group] = {f"{group}_{i}" for i in re.findall(r"\binvariant\s+(\w+)\s*:", body)}
    outside = re.sub(r"\b(?:Lemma|Theorem)\s+\w+\s*\{.*?\}", "", source, flags=re.S)
    outside = re.sub(r"\bforeach\b.*?\{", "", outside, flags=re.S)
    bare = set(re.findall(r"\binvariant\s+(\w+)\s*:", outside))
    # Also collect unqualified names inside Lemma/Theorem blocks, because PVerifier
    # prints `<group>_<inv>` or `<inv>` depending on context.
    inner_bare = {i for _, body in re.findall(r"\b(?:Lemma|Theorem)\s+(\w+)\s*\{(.*?)\}", source, re.S)
                  for i in re.findall(r"\binvariant\s+(\w+)\s*:", body)}
    return bare.union(*groups.values()) | inner_bare, set(groups.keys())


def check(directory, testcase, expect, backend_spec, budget, sch_pex_override=None):
    start = time.monotonic()
    backend, strategy = parse_backend(backend_spec)
    outdir = f"PCheckerOutput/{backend}-{testcase}"
    if backend == "pex":
        sch = sch_pex_override or strategy or "dfs"
        out, ended, _ = run(["p", "check", "--mode", "pex", "-tc", testcase, "-o", outdir,
                             "--timeout", budget, "--memout", "4", "--sch-pex", sch,
                             # By default PEx gives up once one choose has offered 250
                             # options in a schedule. A long one may, depending on the
                             # order of the search.
                             "--checker-args", ":--schedules-per-task:1000000"
                                               ":--max-choices-per-schedule:10000"],
                            directory, int(budget) + 60)
        found = re.search(r"Result: (.*?)\s*(?:\x1b|$)", out, re.M)
        verdict = found.group(1) if found else "no result"
        clean = verdict == "correct for any depth"
        bug = verdict.startswith("found cex") and "too many choices" not in out.lower()
        states = re.search(r"Explored ([\d,]+) distinct states", out)
        detail = verdict + (f", {states.group(1)} states" if states else "")
    elif backend == "check":
        out, ended, _ = run(["p", "check", "-tc", testcase, "-o", outdir, "-s", budget,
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


UCLID_ERROR_RE = re.compile(
    r"(?:UCLID_SHIM_ERROR|Parser error|Syntax error|Type error|"
    r"Exception in thread|Cannot run program|uclid: not found|"
    r"Command failed|0 assertions passed|exit(?:ed)? with (?:status|code) [1-9])",
    re.I,
)


def prove(directory):
    """Whether every goal is proven, how many, and the output."""
    err_file = directory / ".uclid_shim_err"
    err_file.unlink(missing_ok=True)
    extra_env = {"UCLID_SHIM_ERR_FILE": str(err_file)}
    try:
        out = compile_model(directory, "pverifier", PROOF_TIMEOUT, extra_env=extra_env)
    except RuntimeError as e:
        shim_err = err_file.read_text(errors="replace").strip() if err_file.exists() else ""
        msg = f"{e}\n{shim_err}" if shim_err else str(e)
        return False, 0, msg
    shim_err = err_file.read_text(errors="replace").strip() if err_file.exists() else ""
    if shim_err:
        out = f"{out}\n{shim_err}\n"
    verified = re.search(r"Verified (\d+) invariants", out)
    has_uclid_error = bool(shim_err) or (UCLID_ERROR_RE.search(out) is not None)
    complete = (verified is not None and int(verified.group(1)) > 0
                and not has_uclid_error
                and "Failed to verify" not in out and "Remaining Goals" not in out
                and "default P proof obligations" in out)
    return complete, int(verified.group(1)) if (verified and not has_uclid_error) else 0, out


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
    applied, _, _ = run(["patch", "-p1", "-i", str(patch)], directory, 30)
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
    names = ptst_names(model)
    for testcase, _, backend_spec, *_ in rows:
        backend, _ = parse_backend(backend_spec)
        longer = sorted(n for n in names if n != testcase and n.startswith(testcase))
        if backend == "check" and longer:
            yield Result(f"{testcase} [check]", False, f"also runs {', '.join(longer)}: rename it", 0)


def filter_rows(model_name, rows, only=None, tier="all", shard=None):
    if only is not None:
        rows = [r for r in rows if r[0] == only]
    elif tier == "pr" and model_name in PR_TIER_TESTS:
        allowed = PR_TIER_TESTS[model_name]
        rows = [r for r in rows if r[0] in allowed]
    if shard is not None:
        idx, total = shard
        rows = [r for pos, r in enumerate(rows) if pos % total == idx - 1]
    return rows


def parse_shard(spec):
    m = re.fullmatch(r"(\d+)/(\d+)", spec)
    if not m:
        raise argparse.ArgumentTypeError(f"invalid shard {spec!r}; expected i/N (1-indexed)")
    idx, total = int(m.group(1)), int(m.group(2))
    if total < 1 or idx < 1 or idx > total:
        raise argparse.ArgumentTypeError(f"shard {spec!r} out of range (1 <= i <= N)")
    return idx, total


def validate_model(model):
    """Static validation for a single model or proof (Python + patch only)."""
    start = time.monotonic()
    checks_path = model / "checks.txt"
    if checks_path.exists():
        rows = list(read_checks(checks_path))
        names = ptst_names(model)
        seen = set()
        errors = []
        for testcase, expect, backend_spec, budget, _ in rows:
            if testcase in seen:
                errors.append(f"duplicate row: {testcase}")
            seen.add(testcase)
            if testcase not in names:
                errors.append(f"checks.txt names nonexistent test: {testcase}")
            if expect != "ok" and not expect.startswith("bug:"):
                errors.append(f"{testcase}: invalid expected value {expect!r}")
            try:
                parse_backend(backend_spec)
            except RuntimeError as e:
                errors.append(f"{testcase}: {e}")
            if not budget.isdigit() or int(budget) <= 0:
                errors.append(f"{testcase}: non-positive budget {budget!r}")
        for dead in sorted(names - seen):
            errors.append(f"PTst test not listed in checks.txt: {dead}")
        for res in ambiguous_names(model, rows):
            errors.append(f"{res.name}: {res.detail}")
        # Also verify comments in checks.txt don't point to removed tc* names.
        for lineno, line in enumerate(checks_path.read_text().splitlines(), 1):
            if line.startswith("#"):
                for tc in re.findall(r"\btc[A-Z]\w+\b", line):
                    if tc not in names:
                        errors.append(f"checks.txt:{lineno}: comment references nonexistent test {tc}")
        if model.name in PR_TIER_TESTS:
            missing_pr = sorted(PR_TIER_TESTS[model.name] - seen)
            if missing_pr:
                errors.append(f"PR_TIER_TESTS references missing checks: {', '.join(missing_pr)}")
        detail = f"{len(rows)} rows, {len(names)} PTst tests" if not errors else "; ".join(errors)
        yield Result(f"{model.name} [validate]", not errors, detail, time.monotonic() - start)
    else:
        sources = "\n".join(p.read_text() for p in sorted(model.rglob("*.p")))
        errors = list(unsound_uses(sources))
        invs, _ = declared_invariants(sources)
        patches = sorted((model / "mutants").glob("*.patch"))
        if not patches:
            errors.append("no mutant patches found")
        patch_bin = shutil.which("patch")
        if patch_bin is None:
            errors.append("patch binary not found on PATH; cannot dry-run mutant patches")
        for patch in patches:
            m = re.search(r"^Breaks: (\S+)", patch.read_text(), re.M)
            if not m:
                errors.append(f"{patch.name}: missing `Breaks:` header")
            elif m.group(1) not in invs:
                errors.append(f"{patch.name}: Breaks `{m.group(1)}` not declared in Proof.p")
            if patch_bin is not None:
                r = subprocess.run([patch_bin, "--dry-run", "--fuzz=0", "-p1", "-i", str(patch.resolve())],
                                   cwd=model, capture_output=True, text=True)
                if r.returncode != 0:
                    errors.append(f"{patch.name}: patch does not apply cleanly (--fuzz=0)")
        detail = f"{len(invs)} invariants, {len(patches)} mutants" if not errors else "; ".join(errors)
        yield Result(f"{model.name} [validate]", not errors, detail, time.monotonic() - start)


def check_model(model, only, pool, tier="all", shard=None, sch_pex=None):
    all_rows = list(read_checks(model / "checks.txt"))
    rows = filter_rows(model.name, all_rows, only=only, tier=tier, shard=shard)
    if not rows:
        yield Result(f"{model.name}", False,
                     "no checks selected (check testcase / --tier / --shard)", 0)
        return
    yield from ambiguous_names(model, rows)
    directory = stage(model, model.name)
    backends = {parse_backend(r[2])[0] for r in rows}
    for mode, backend in (("bugfinding", "check"), ("pex", "pex")):
        if backend in backends:
            compile_model(directory, mode)
    yield from pool.map(lambda r: check(directory, *r[:4], sch_pex_override=sch_pex), rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("model", nargs="?")
    parser.add_argument("testcase", nargs="?")
    parser.add_argument("--validate-only", action="store_true",
                        help="Validate checks.txt, PTst tests, Proof.p soundness, and mutant patches without running P")
    parser.add_argument("--tier", choices=("all", "pr"), default="all",
                        help="Check tier: 'pr' runs curated PR subset for failover; 'all' runs every row")
    parser.add_argument("--shard", type=parse_shard, default=None,
                        help="1-indexed shard i/N across checks.txt rows (e.g. 1/4)")
    parser.add_argument("--sch-pex", choices=VALID_PEX_STRATEGIES, default=None,
                        help="Override PEx scheduler strategy (dfs or random)")
    args = parser.parse_args()

    models = sorted(p.parent for p in HERE.glob("*/*.pproj"))
    if args.model:
        models = [m for m in models if m.name == args.model]
        if not models:
            parser.error(f"no model named {args.model}")

    proof_models = [m.name for m in models if not (m / "checks.txt").exists()]
    if proof_models:
        if args.shard is not None:
            parser.error(f"--shard is not supported for PVerifier proof(s): {', '.join(proof_models)}")
        if args.tier != "all":
            parser.error(f"--tier {args.tier} is not supported for PVerifier proof(s): {', '.join(proof_models)}")
        if args.testcase is not None:
            parser.error(f"testcase filter {args.testcase!r} is not supported for PVerifier proof(s): {', '.join(proof_models)}")
        if args.sch_pex is not None:
            parser.error(f"--sch-pex is not supported for PVerifier proof(s): {', '.join(proof_models)}")

    if args.validate_only:
        failed = 0
        for model in models:
            for r in validate_model(model):
                failed += not r.ok
                print(f"{'ok  ' if r.ok else 'FAIL'} {r.name}: {r.detail} ({r.seconds:.2f} s)", flush=True)
        print(f"{failed} failed" if failed else "all valid")
        return 1 if failed else 0

    if any(not (m / "checks.txt").exists() for m in models):
        install_uclid_shim()

    failed = 0
    with (concurrent.futures.ThreadPoolExecutor(JOBS) as pool,
          concurrent.futures.ThreadPoolExecutor(PROOF_JOBS) as proof_pool):
        for model in models:
            results = (check_model(model, args.testcase, pool,
                                   tier=args.tier, shard=args.shard, sch_pex=args.sch_pex)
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
