#!/usr/bin/env python3
"""Fixture tests for gate.py's refusal of pass rows backed by disabled CI jobs."""

import sys
import tempfile
import textwrap
import unittest
from pathlib import Path


TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))

import gate  # noqa: E402


def workflow(*jobs):
    lines = ["name: ci", "on: push", "jobs:"]
    for name, disabled in jobs:
        lines.append(f"  {name}:")
        if disabled:
            lines.append("    if: ${{ false }} # Windows-only CI")
        lines.append("    runs-on: ubuntu-24.04")
        lines.append("    steps:")
        lines.append("      - name: step-level condition is not a job condition")
        lines.append("        if: ${{ false }}")
        lines.append("        run: true")
    return textwrap.dedent("\n".join(lines)) + "\n"


class GateCiClaimsTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="aether-gate-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.path = self.root / "ci.yml"

    def write(self, *jobs):
        self.path.write_text(workflow(*jobs), encoding="utf-8")

    @staticmethod
    def row(name, status):
        return [{"name": name, "status": status, "evidence": "fixture"}]

    def test_pass_row_with_every_substantiating_job_disabled_is_refused(self):
        self.write(("linux", True), ("linux-full", True))
        problems = gate.check_ci_claims(self.row("linux_build_and_tests", "pass"), self.path)
        self.assertEqual(len(problems), 1)
        self.assertIn("linux, linux-full", problems[0])

    def test_pass_row_with_one_disabled_lane_is_refused(self):
        self.write(("linux", False), ("linux-full", True))
        problems = gate.check_ci_claims(self.row("linux_build_and_tests", "pass"), self.path)
        self.assertEqual(len(problems), 1)
        self.assertIn("disabled: linux-full", problems[0])

    def test_active_jobs_and_non_pass_rows_are_accepted(self):
        self.write(("linux", False), ("linux-full", False))
        self.assertEqual(gate.check_ci_claims(self.row("linux_build_and_tests", "pass"), self.path), [])
        self.write(("linux", True), ("linux-full", True))
        self.assertEqual(gate.check_ci_claims(self.row("linux_build_and_tests", "n/a yet"), self.path), [])

    def test_missing_job_is_reported(self):
        self.write(("linux", False))
        problems = gate.check_ci_claims(self.row("linux_build_and_tests", "pass"), self.path)
        self.assertEqual(len(problems), 1)
        self.assertIn("not found", problems[0])
        self.assertIn("linux-full", problems[0])

    def test_step_level_false_does_not_disable_the_job(self):
        self.write(("linux", False), ("linux-full", False))
        jobs = gate.disabled_ci_jobs(self.path)
        self.assertEqual(jobs, {"linux": False, "linux-full": False})

    def test_table_without_mapped_gates_ignores_the_workflow(self):
        self.assertFalse(self.path.exists())
        self.assertEqual(gate.check_ci_claims(self.row("m8_product_validation", "pass"), self.path), [])


if __name__ == "__main__":
    unittest.main()
