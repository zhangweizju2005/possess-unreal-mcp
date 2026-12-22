#!/usr/bin/env python3
"""Schema snapshot test: pins the published tools/list contract.

Equivalent of tests/schema/schema-snapshot-test.ps1 (Linux-friendly, stdlib
only). Fetches tools/list from the live bridge, canonicalizes it (tools sorted
by name, object keys sorted recursively), and diffs against the checked-in
golden. Any tool added/removed, action enum change, param add/remove, or
description edit fails the test until the golden is intentionally updated.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient  # noqa: E402


def canonicalize(node):
    if isinstance(node, dict):
        return {k: canonicalize(node[k]) for k in sorted(node)}
    if isinstance(node, list):
        return [canonicalize(v) for v in node]
    return node


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--golden", default=str(pathlib.Path(__file__).with_name("tools-schema.golden.json")))
    ap.add_argument("--update-golden", action="store_true")
    args = ap.parse_args()

    client = McpClient(args.url)
    client.initialize(client_name="schema-snapshot-test")
    tools = client.list_tools()
    if not tools:
        print("FAIL  tools/list returned no tools", file=sys.stderr)
        return 1

    canon = canonicalize(sorted(tools, key=lambda t: t.get("name", "")))
    golden_path = pathlib.Path(args.golden)

    if args.update_golden:
        golden_path.write_text(json.dumps(canon, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(f"Golden updated: {golden_path} ({len(tools)} tools)")
        return 0

    if not golden_path.exists():
        print("FAIL  golden missing; run with --update-golden to create it", file=sys.stderr)
        return 1

    expected = json.loads(golden_path.read_text(encoding="utf-8"))
    if canon == expected:
        print(f"PASS  published schema matches golden ({len(tools)} tools)")
        return 0

    actual_tmp = pathlib.Path("/tmp/tools-schema.actual.json")
    actual_tmp.write_text(json.dumps(canon, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    gold_by = {t["name"]: t for t in expected}
    live_by = {t["name"]: t for t in canon}
    print("FAIL  published schema differs from golden", file=sys.stderr)
    for name in sorted(set(gold_by) | set(live_by)):
        if gold_by.get(name) != live_by.get(name):
            print(f"  differs: {name}", file=sys.stderr)
    print(f"  actual written to: {actual_tmp}", file=sys.stderr)
    print(f"  diff hint: diff -u {golden_path} {actual_tmp}", file=sys.stderr)
    print("  if the change is intentional: re-run with --update-golden and commit the golden.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
