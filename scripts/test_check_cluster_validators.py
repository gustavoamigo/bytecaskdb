#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit tests for check_cluster_contract.py and check_cluster_quotes.py.

Verifies both positive cases and negative failure modes (broken quotes, bad
section headings, zero-quote behavioral model files, empty/unrecognized
CONTRACT.md cells, missing model/proof/mutant/Catch2 references, and dead
checks.txt entries).

Usage: python3 scripts/test_check_cluster_validators.py
"""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import check_cluster_contract as cc  # noqa: E402
import check_cluster_quotes as cq  # noqa: E402

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def _make_mini_repo(root: pathlib.Path) -> None:
    (root / "bytecaskdb-cluster" / "docs").mkdir(parents=True)
    (root / "bytecaskdb-sql-layer" / "docs").mkdir(parents=True)
    (root / "bytecaskdb-cluster" / "docs" / "cluster_design.md").write_text(
        "# Cluster Design\n\n"
        "## Choosing a leader\n\n"
        "A node **adopts** `term` first, and only then reads its position.\n",
        encoding="utf-8",
    )
    (root / "bytecaskdb-sql-layer" / "docs" / "cluster_design.md").write_text(
        "# SQL Cluster\n\n"
        "## Hidden row ids\n\n"
        "Each node draws from a range of its own.\n",
        encoding="utf-8",
    )
    (root / "CONTRACT.md").write_text(
        "# Engine Contract\n\n## Conditions\n\n## `ingest`\n",
        encoding="utf-8",
    )
    (root / "tests").mkdir(parents=True)
    (root / "tests" / "sample_test.cpp").write_text(
        'TEST_CASE("sample engine "\n          "multiline test", "[sample]") {}\n',
        encoding="utf-8",
    )
    # Mini model
    m = root / "bytecaskdb-cluster" / "model-check" / "demo"
    (m / "PSrc").mkdir(parents=True)
    (m / "PTst").mkdir(parents=True)
    (m / "Demo.pproj").write_text("<Project/>\n", encoding="utf-8")
    (m / "PSrc" / "Machine.p").write_text(
        "// > [cluster] *Choosing a leader*: \"A node adopts term first,\n"
        "// > and only then reads its position.\"\n"
        "// > [sql] *Hidden row ids*: \"Each node draws from a range of its own.\"\n"
        "machine M {}\n",
        encoding="utf-8",
    )
    (m / "PTst" / "Tests.p").write_text(
        "test tcGood [main=T]: { T, M };\n",
        encoding="utf-8",
    )
    (m / "checks.txt").write_text(
        "tcGood | ok | pex | 60 | good check\n",
        encoding="utf-8",
    )
    # Mini proof
    pr = root / "bytecaskdb-cluster" / "model-check" / "proof-demo"
    (pr / "PSrc").mkdir(parents=True)
    (pr / "mutants").mkdir(parents=True)
    (pr / "ProofDemo.pproj").write_text("<Project/>\n", encoding="utf-8")
    (pr / "PSrc" / "System.p").write_text(
        '// > [cluster] "A node adopts term first"\n'
        "machine S {}\n",
        encoding="utf-8",
    )
    (pr / "PSrc" / "Proof.p").write_text(
        "Theorem safety {\n  invariant P1: true;\n}\n",
        encoding="utf-8",
    )
    (pr / "mutants" / "drop_rule.patch").write_text(
        "Breaks: P1\n",
        encoding="utf-8",
    )
    (root / "bytecaskdb-cluster" / "CONTRACT.md").write_text(
        "# Cluster Contract\n\n"
        "## Conditions\n\n"
        "| Condition | What is required | If it does not hold | Proved by |\n"
        "|---|---|---|---|\n"
        "| **Env** | req | fail | n/a: env assumption |\n\n"
        "## Package guarantees\n\n"
        "| Guarantee | Proved by |\n"
        "|---|---|\n"
        '| **G1** | `demo:tcGood`, `proof-demo:P1`, `proof-demo:mutant:drop_rule`, "sample engine multiline test" |\n'
        "| **G2** | not verified |\n\n"
        "## Model and proof assumptions\n\n"
        "| Assumption | Model/Proof | Backed by |\n"
        "|---|---|---|\n"
        "| A1 | `demo` | `CONTRACT.md` (*`ingest`*), `bytecaskdb-cluster/CONTRACT.md` (*Conditions*) |\n",
        encoding="utf-8",
    )


class ClusterQuotesValidatorTest(unittest.TestCase):
    def test_repo_passes(self):
        quotes, headings, errors = cq.check_repo(REPO_ROOT)
        self.assertEqual(errors, [])
        self.assertGreater(quotes, 200)
        self.assertGreater(headings, 20)

    def test_mini_repo_positive(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            quotes, headings, errors = cq.check_repo(root)
            self.assertEqual(errors, [])
            self.assertEqual(quotes, 3)
            self.assertEqual(headings, 2)

    def test_catches_broken_quote(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            p = root / "bytecaskdb-cluster/model-check/demo/PSrc/Machine.p"
            p.write_text(
                '// > [cluster] "This sentence is not in the design doc."\n'
                "machine M {}\n",
                encoding="utf-8",
            )
            _, _, errors = cq.check_repo(root)
            self.assertTrue(any("not found verbatim" in e for e in errors), errors)

    def test_catches_broken_heading(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            p = root / "bytecaskdb-cluster/model-check/demo/PSrc/Machine.p"
            p.write_text(
                '// > [cluster] *No Such Heading*: "A node adopts term first"\n'
                "machine M {}\n",
                encoding="utf-8",
            )
            _, _, errors = cq.check_repo(root)
            self.assertTrue(any("heading *No Such Heading* not found" in e for e in errors), errors)

    def test_catches_zero_quote_behavioral_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            p = root / "bytecaskdb-cluster/model-check/demo/PSrc/Machine.p"
            p.write_text("machine M {}\n", encoding="utf-8")
            _, _, errors = cq.check_repo(root)
            self.assertTrue(any("zero `// >` doc quotes" in e for e in errors), errors)

    def test_catches_missing_space_after_gt(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            p = root / "bytecaskdb-cluster/model-check/demo/PSrc/Machine.p"
            p.write_text(
                '// >[cluster] "A node adopts term first"\n'
                "machine M {}\n",
                encoding="utf-8",
            )
            _, _, errors = cq.check_repo(root)
            self.assertTrue(any("malformed doc-quote comment" in e for e in errors), errors)


class ClusterContractValidatorTest(unittest.TestCase):
    def test_repo_passes(self):
        stats = cc.check_contract(REPO_ROOT, REPO_ROOT / "bytecaskdb-cluster" / "CONTRACT.md")
        self.assertEqual(stats["errors"], [])
        self.assertGreater(stats["guarantee_rows"], 50)
        self.assertGreater(stats["assumption_rows"], 15)

    def test_mini_repo_positive(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            stats = cc.check_contract(root, root / "bytecaskdb-cluster" / "CONTRACT.md")
            self.assertEqual(stats["errors"], [])

    def test_catches_empty_cell(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(c.read_text().replace("| not verified |", "|  |"), encoding="utf-8")
            stats = cc.check_contract(root, c)
            self.assertTrue(any("empty `proved by` cell" in e for e in stats["errors"]), stats["errors"])

    def test_catches_unrecognized_token(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(c.read_text().replace("| not verified |", "| probably tested somewhere |"), encoding="utf-8")
            stats = cc.check_contract(root, c)
            self.assertTrue(any("unrecognized" in e for e in stats["errors"]), stats["errors"])

    def test_catches_missing_model_test_and_dead_checks_row(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            ch = root / "bytecaskdb-cluster/model-check/demo/checks.txt"
            ch.write_text(
                ch.read_text() + "tcEmptyTells | ok | pex | 60 | nonexistent\n",
                encoding="utf-8",
            )
            stats = cc.check_contract(root, root / "bytecaskdb-cluster" / "CONTRACT.md")
            self.assertTrue(any("nonexistent test `tcEmptyTells`" in e for e in stats["errors"]), stats["errors"])

    def test_catches_missing_proof_mutant_and_bad_contract_heading(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text()
                .replace("`proof-demo:mutant:drop_rule`", "`proof-demo:mutant:no_such_mutant`")
                .replace("(*`ingest`*)", "(*NoSuchSection*)"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(any("mutant `no_such_mutant` not found" in e for e in stats["errors"]), stats["errors"])
            self.assertTrue(any("heading *NoSuchSection* not found" in e for e in stats["errors"]), stats["errors"])

    def test_catches_table_header_typo(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text().replace("| Guarantee | Proved by |", "| Guarantee | Proof |"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(
                any("missing `Proved by` or `Backed by` column" in e for e in stats["errors"]),
                stats["errors"],
            )

    def test_trailing_space_on_separator_still_checks_rows(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            # Trailing whitespace on the separator line must NOT drop the table rows.
            c.write_text(
                c.read_text().replace("|---|---|\n| **G1**", "|---|---|   \n| **G1**"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertEqual(stats["errors"], [])
            self.assertEqual(stats["guarantee_rows"], 2)
            # And a broken token inside that table is still caught!
            c.write_text(
                c.read_text().replace("| not verified |", "| unrecognized prose |"),
                encoding="utf-8",
            )
            stats2 = cc.check_contract(root, c)
            self.assertTrue(any("unrecognized" in e for e in stats2["errors"]), stats2["errors"])

    def test_catches_missing_trailing_pipe(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text().replace("| **G2** | not verified |", "| **G2** | not verified"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(
                any("malformed table row" in e for e in stats["errors"]),
                stats["errors"],
            )

    def test_catches_blank_line_splitting_table(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text().replace("\n| **G2** |", "\n\n| **G2** |"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(
                any("orphaned or malformed table line" in e for e in stats["errors"]),
                stats["errors"],
            )

    def test_catches_missing_leading_pipe_on_last_row(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text().replace("| **G2** | not verified |", "**G2** | not verified |"),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(
                any("malformed table row" in e for e in stats["errors"]),
                stats["errors"],
            )

    def test_catches_unclosed_code_fence(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            _make_mini_repo(root)
            c = root / "bytecaskdb-cluster" / "CONTRACT.md"
            c.write_text(
                c.read_text().replace(
                    "## Package guarantees",
                    "```text\nforgets to close fence\n\n## Package guarantees",
                ),
                encoding="utf-8",
            )
            stats = cc.check_contract(root, c)
            self.assertTrue(
                any("unclosed fenced code block" in e for e in stats["errors"]),
                stats["errors"],
            )


class RunPyValidationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "cluster_run",
            REPO_ROOT / "bytecaskdb-cluster" / "model-check" / "run.py",
        )
        cls.mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.mod)

    def test_empty_selection_fails(self):
        model = REPO_ROOT / "bytecaskdb-cluster" / "model-check" / "failover"
        results = list(self.mod.check_model(model, only="tcCommits", pool=None, shard=(2, 4)))
        self.assertEqual(len(results), 1)
        self.assertFalse(results[0].ok)
        self.assertIn("no checks selected", results[0].detail)

    def test_invalid_sch_pex_rejected(self):
        with self.assertRaises(RuntimeError):
            self.mod.parse_backend("pex:bfs")
        self.assertEqual(self.mod.parse_backend("pex"), ("pex", "dfs"))
        self.assertEqual(self.mod.parse_backend("pex:random"), ("pex", "random"))

    def test_missing_patch_binary_fails_validate_only(self):
        import unittest.mock
        model = REPO_ROOT / "bytecaskdb-cluster" / "model-check" / "proof-outcomes"
        with unittest.mock.patch.object(self.mod.shutil, "which", return_value=None):
            results = list(self.mod.validate_model(model))
        self.assertEqual(len(results), 1)
        self.assertFalse(results[0].ok)
        self.assertIn("patch binary not found", results[0].detail)

    def test_uclid_shim_and_prove_detect_failures_without_p_forwarding(self):
        import os
        import subprocess
        import unittest.mock

        p_misleading_ok = (
            "Verified 125 invariants\n"
            "default P proof obligations\n"
            "Compilation succeeded\n"
        )

        def run_case(stub_script: str):
            with tempfile.TemporaryDirectory() as tmp:
                tmp_path = pathlib.Path(tmp)
                proof_dir = tmp_path / "proof"
                proof_dir.mkdir()
                ucl_file = proof_dir / "model.ucl"
                ucl_file.write_text('set_option(":Timeout", 600)\n', encoding="utf-8")

                stub_uclid = tmp_path / "real_uclid.sh"
                stub_uclid.write_text("#!/bin/bash\n" + stub_script, encoding="utf-8")
                stub_uclid.chmod(0o755)

                shim = tmp_path / "bin" / "uclid"
                self.mod.write_uclid_shim(stub_uclid, shim)

                def fake_p_run(args, cwd, timeout, extra_env=None):
                    # Simulate P 3.1 invoking the uclid shim and discarding its
                    # stdout/stderr while still reporting a misleading 0 exit.
                    env = {**os.environ, **(extra_env or {})}
                    subprocess.run([str(shim), str(ucl_file)], cwd=cwd, env=env,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    return p_misleading_ok, True, 0

                with unittest.mock.patch.object(self.mod, "run", side_effect=fake_p_run):
                    ok, count, out = self.mod.prove(proof_dir)
                err_file = proof_dir / ".uclid_shim_err"
                err_text = err_file.read_text(encoding="utf-8") if err_file.exists() else ""
                ucl_after = ucl_file.read_text(encoding="utf-8")
                return ok, count, out, err_text, ucl_after

        # (a) stub uclid exits 1 with a syntax error -> marker written & prove() fails
        ok, count, out, err_text, ucl_after = run_case(
            'echo "Syntax error at line 3" >&2\nexit 1\n'
        )
        self.assertFalse(ok)
        self.assertEqual(count, 0)
        self.assertIn("UCLID_SHIM_ERROR", err_text)
        self.assertIn("Syntax error at line 3", err_text)
        self.assertIn("UCLID_SHIM_ERROR", out)
        self.assertIn('":Timeout", 30000)', ucl_after)

        # (b) stub uclid prints Parser error and exits 0 (no Finished execution line) -> fails
        ok, count, out, err_text, _ = run_case(
            'echo "Parser error at line 12: unexpected token datatype"\nexit 0\n'
        )
        self.assertFalse(ok)
        self.assertEqual(count, 0)
        self.assertIn("UCLID_SHIM_ERROR", err_text)
        self.assertIn("Parser error at line 12", err_text)
        self.assertIn("UCLID_SHIM_ERROR", out)

        # (c) stub uclid prints PASSED + Finished execution for module main and exits 0 -> passes
        ok, count, out, err_text, _ = run_case(
            'echo "  PASSED -> inv1"\necho "Finished execution for module main"\nexit 0\n'
        )
        self.assertTrue(ok)
        self.assertEqual(count, 125)
        self.assertEqual(err_text, "")

        # (d) p compile itself exits non-zero -> prove() fails
        with tempfile.TemporaryDirectory() as tmp:
            proof_dir = pathlib.Path(tmp)
            fake_nonzero = (p_misleading_ok, True, 1)
            with unittest.mock.patch.object(self.mod, "run", return_value=fake_nonzero):
                ok, count, _ = self.mod.prove(proof_dir)
                self.assertFalse(ok)
                self.assertEqual(count, 0)


if __name__ == "__main__":
    unittest.main()
