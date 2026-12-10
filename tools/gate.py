#!/usr/bin/env python3
"""Report the explicit production-gate table without treating unknown as success.

Also refuses a `pass` row when a CI job that substantiates it is disabled in
.github/workflows/ci.yml: the table must not claim coverage the workflow no
longer runs.
"""

import argparse
import json
import re
import sys
from pathlib import Path


VALID = {"pass", "fail", "n/a yet"}
CI_WORKFLOW = Path(__file__).resolve().parents[1] / ".github/workflows/ci.yml"

# Gate name -> the CI jobs (keys under `jobs:`) that prove it. A pass row with
# any of these disabled is a claim the workflow does not back. Add a row here
# when a gate starts citing another lane.
CI_SUBSTANTIATING_JOBS = {
    "linux_build_and_tests": ("linux", "linux-full"),
    "sanitizers": ("linux-full", "tsan"),
    "benchmark_regressions": ("linux-full",),
    "platform_builds": ("windows", "windows-package-validation", "macos", "android",
                        "android-emulator", "ios", "ios-simulator", "clean-machine-sdk"),
    "release_artifacts": ("release", "windows-sign-release"),
}


def read_gates(path: Path):
    document = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(document, dict) or document.get("version") != 1:
        raise ValueError("gate file must be an object with version 1")
    gates = document.get("gates")
    if not isinstance(gates, list) or not gates:
        raise ValueError("gate file must contain a non-empty gates list")
    names = set()
    for gate in gates:
        if not isinstance(gate, dict) or not isinstance(gate.get("name"), str) or not gate["name"]:
            raise ValueError("each gate needs a non-empty name")
        if gate["name"] in names:
            raise ValueError(f"duplicate gate: {gate['name']}")
        names.add(gate["name"])
        if gate.get("status") not in VALID:
            raise ValueError(f"{gate['name']}: status must be one of {sorted(VALID)}")
        if not isinstance(gate.get("evidence"), str) or not gate["evidence"]:
            raise ValueError(f"{gate['name']}: evidence is required")
    return gates


def disabled_ci_jobs(path: Path) -> dict:
    """Map every job id under `jobs:` to whether its own `if:` is `${{ false }}`."""
    jobs = {}
    in_jobs = False
    current = None
    for line in path.read_text(encoding="utf-8").splitlines():
        if not in_jobs:
            if line.strip() == "jobs:":
                in_jobs = True
            continue
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if not line.startswith(" "):
            break
        match = re.fullmatch(r"  ([A-Za-z0-9_-]+):\s*", line)
        if match:
            current = match.group(1)
            jobs[current] = False
            continue
        if current and re.match(r"^    if:\s*.*\$\{\{\s*false\s*\}\}", line):
            jobs[current] = True
    return jobs


def check_ci_claims(gates, workflow: Path) -> list:
    mapped = [gate for gate in gates if gate["name"] in CI_SUBSTANTIATING_JOBS]
    if not mapped:
        return []
    if not workflow.is_file():
        return [f"CI workflow is missing: {workflow}"]
    jobs = disabled_ci_jobs(workflow)
    problems = []
    for gate in mapped:
        wanted = CI_SUBSTANTIATING_JOBS[gate["name"]]
        missing = [job for job in wanted if job not in jobs]
        if missing:
            problems.append(f"{gate['name']}: CI job(s) not found in {workflow.name}: {', '.join(missing)}")
            continue
        disabled = [job for job in wanted if jobs[job]]
        if gate["status"] == "pass" and disabled:
            problems.append(
                f"{gate['name']}: pass, but CI job(s) that prove it are disabled: {', '.join(disabled)}")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--table", type=Path, default=Path(__file__).resolve().parents[1] / "docs/design/production_gates.json")
    parser.add_argument("--require-complete", action="store_true", help="fail while any gate remains n/a yet")
    parser.add_argument("--json", action="store_true", help="print a machine-readable report")
    args = parser.parse_args()
    try:
        gates = read_gates(args.table)
    except (OSError, json.JSONDecodeError, ValueError) as error:
        print(f"gate table error: {error}", file=sys.stderr)
        return 2
    ci_problems = check_ci_claims(gates, CI_WORKFLOW)
    for problem in ci_problems:
        print(f"gate/CI mismatch: {problem}", file=sys.stderr)
    if args.json:
        print(json.dumps({"gates": gates}, indent=2))
    else:
        for gate in gates:
            print(f"{gate['status'].upper():8} {gate['name']}: {gate['evidence']}")
    failed = any(gate["status"] == "fail" for gate in gates)
    incomplete = any(gate["status"] == "n/a yet" for gate in gates)
    return int(bool(ci_problems) or failed or (args.require_complete and incomplete))


if __name__ == "__main__":
    raise SystemExit(main())
