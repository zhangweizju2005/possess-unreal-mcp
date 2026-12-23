#!/usr/bin/env python3
"""Unified offline test runner for the Possess bridge (WS-0 baseline).

Runs the pure-Python static checks that need no editor:
  - tests/schema/param-reconciliation-test.py
  - tests/schema/action-decl-lint.py
  - tests/schema/silent-success-lint.py
  - tests/docs/docs-reference-test.py

With --with-editor it additionally runs the live MCP smoke (requires a running
editor with the bridge enabled) and schema snapshot check.

Usage:
  python3 tests/py/run_all.py
  python3 tests/py/run_all.py --with-editor
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]

OFFLINE = [
    "tests/schema/param-reconciliation-test.py",
    "tests/schema/action-decl-lint.py",
    "tests/schema/silent-success-lint.py",
    "tests/docs/docs-reference-test.py",
    "tests/contracts/run_vectors.py",
    "tests/code/test_git_revision.py",
]

ONLINE = [
    "tests/schema/schema_snapshot_test.py",
    "tests/mcp/smoke_http.py",
    "tests/mcp/test_protocol.py",
    "tests/mcp/test_ws5_middleware.py",
    "tests/runtime/test_runtime_tools.py",
]


def run(script: str, extra: list[str]) -> bool:
    path = ROOT / script
    if not path.exists():
        print(f"SKIP  {script} (missing)")
        return True
    print(f"==>   {script}")
    rc = subprocess.run([sys.executable, str(path), *extra]).returncode
    if rc != 0:
        print(f"FAIL  {script} (exit {rc})")
        return False
    print(f"PASS  {script}")
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--with-editor", action="store_true", help="also run live MCP checks")
    ap.add_argument("--url", default=None)
    args = ap.parse_args()

    extra = ["--url", args.url] if args.url else []
    ok = True
    for script in OFFLINE:
        ok &= run(script, [])
    if args.with_editor:
        for script in ONLINE:
            ok &= run(script, extra)

    print("\nRESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
