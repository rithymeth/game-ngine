#!/usr/bin/env python3
"""The test runner must own its scratch leaf, not infer ownership from sibling names."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def launch(command, root):
    env = dict(os.environ, AETHER_TEST_TEMP_DIR=str(root),
               AETHER_TEST_FILTER="AetherScratch_IntentionalUnmatchedControl")
    return subprocess.run(command, env=env, capture_output=True, text=True, timeout=20)


def check(result, root, sentinels):
    if result.returncode != 1 or "No tests matched AETHER_TEST_FILTER." not in result.stderr:
        raise AssertionError(f"Expected ordinary no-match exit, got {result.returncode}:\n"
                             f"{result.stdout}{result.stderr}")
    if set(root.iterdir()) != set(sentinels):
        raise AssertionError(f"Foreign directory removed or owned scratch left behind: {list(root.iterdir())}")
    for path in sentinels:
        if (path / "marker").read_text(encoding="utf-8") != "unowned":
            raise AssertionError(f"Foreign scratch altered: {path}")


def main():
    runner = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="aether-scratch-check-") as tmp:
        root = Path(tmp)
        malformed = root / ("aether-tests-" + "9" * 36)
        malformed.mkdir()
        (malformed / "marker").write_text("unowned", encoding="utf-8")
        check(launch([runner], root), root, [malformed])

        if os.name == "posix":
            # exec preserves the PID, making the current-PID collision deterministic
            # without creating namespaces or relying on concurrent scheduling.
            seed_and_exec = (
                "import os, pathlib, sys;"
                "p=pathlib.Path(os.environ['AETHER_TEST_TEMP_DIR']) / ('aether-tests-' + str(os.getpid()));"
                "p.mkdir();(p/'marker').write_text('unowned', encoding='utf-8');"
                "print(p.name, flush=True);os.execv(sys.argv[1], [sys.argv[1]])"
            )
            malformed_marker = malformed / "marker"
            malformed_marker.unlink()
            malformed.rmdir()
            result = launch([sys.executable, "-c", seed_and_exec, runner], root)
            owned_by_peer = root / result.stdout.splitlines()[0]
            check(result, root, [owned_by_peer])
    return 0


if __name__ == "__main__":
    sys.exit(main())
