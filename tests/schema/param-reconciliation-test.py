#!/usr/bin/env python3
"""Static schema-vs-handler param reconciliation test (offline).

Python port of tests/schema/param-reconciliation-test.ps1. Scans tool facades
(McpTool_*.cpp) and schema-from-decls fragments (Calls/McpCalls_*.cpp) for
declared params, and handler sources for payload reads, then reports both
drift directions:
  1. declared-but-never-read
  2. payload-read-but-undeclared

Allowlist: tests/schema/param-reconciliation-allowlist.txt (one name per line).
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC_ROOT = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private"
SCHEMA_ROOT = ROOT / "plugins/McpAutomationBridge/Source/McpToolSchema"
ALLOW_FILE = pathlib.Path(__file__).with_name("param-reconciliation-allowlist.txt")

DECL_RE = re.compile(
    r'\.\s*(?:String|StringEnum|Number|Bool|Integer|Object|Array|ArrayOfObjects|FreeformObject)\s*\(\s*TEXT\("([^"]+)"\)'
)

READ_FN = r'(?:[A-Za-z0-9_]*(?:TryGet|Get|Has|Extract)[A-Za-z0-9_]*Field[A-Za-z0-9_]*|GetPayload[A-Za-z0-9_]+|Parse[A-Za-z0-9_]*FromJson)'
ANY_READ_RE = re.compile(r'\b' + READ_FN + r'(?:<[^<>]*>)?\s*\(\s*[^";]{0,120}?TEXT\("([^"]+)"\)')
FALLBACK_RE = re.compile(r'WithFallback\s*\(\s*[^";]{0,80}?TEXT\("[^"]+"\)\s*,\s*TEXT\("([^"]+)"\)')
PAYLOAD_READ_RE = re.compile(
    r'(?:\b[A-Za-z0-9_]*Payload(?:\.Get\(\))?\s*->\s*' + READ_FN + r'(?:<[^<>]*>)?\s*\(\s*|\b' + READ_FN + r'\s*\(\s*[A-Za-z0-9_]*Payload\s*,\s*)TEXT\("([^"]+)"\)'
)


def _read_allow(path: pathlib.Path) -> set[str]:
    out: set[str] = set()
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            entry = line.split("#", 1)[0].strip()
            if entry:
                out.add(entry)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--update-allowlist", action="store_true")
    args = ap.parse_args()

    tools_dir = SCHEMA_ROOT / "Private/MCP/Tools"
    calls_dir = SRC_ROOT / "MCP/Calls"

    tool_files = sorted(tools_dir.glob("McpTool_*.cpp"))
    if calls_dir.exists():
        tool_files += sorted(calls_dir.glob("McpCalls_*.cpp"))
    if not tool_files:
        print(f"FAIL  no McpTool_*.cpp found under {tools_dir}", file=sys.stderr)
        return 1

    declared: dict[str, list[str]] = {}
    for f in tool_files:
        text = f.read_text(encoding="utf-8", errors="replace")
        for m in DECL_RE.finditer(text):
            declared.setdefault(m.group(1), [])
            if f.name not in declared[m.group(1)]:
                declared[m.group(1)].append(f.name)

    handler_files: list[pathlib.Path] = [p for p in SRC_ROOT.iterdir() if p.is_file() and p.suffix in (".cpp", ".h")]
    mcp_dir = SRC_ROOT / "MCP"
    if mcp_dir.exists():
        for p in mcp_dir.rglob("*"):
            if p.is_file() and p.suffix in (".cpp", ".h") and p.parent.name != "Tools":
                handler_files.append(p)
    for p in SCHEMA_ROOT.rglob("*"):
        if p.is_file() and p.suffix in (".cpp", ".h") and p.parent.name != "Tools":
            handler_files.append(p)

    any_reads: set[str] = set()
    payload_reads: dict[str, list[str]] = {}
    for f in handler_files:
        text = f.read_text(encoding="utf-8", errors="replace")
        for m in ANY_READ_RE.finditer(text):
            any_reads.add(m.group(1))
        for m in FALLBACK_RE.finditer(text):
            any_reads.add(m.group(1))
        for m in PAYLOAD_READ_RE.finditer(text):
            name = m.group(1)
            payload_reads.setdefault(name, [])
            if f.name not in payload_reads[name]:
                payload_reads[name].append(f.name)

    dead_raw = sorted(k for k in declared if k not in any_reads)
    undeclared_raw = sorted(k for k in payload_reads if k not in declared)

    if args.update_allowlist:
        lines = [
            "# Exemptions for tests/schema/param-reconciliation-test.ps1 (one name per line, # comments).",
            "# Regenerate: python3 tests/schema/param-reconciliation-test.py --update-allowlist",
            "",
            "# -- declared in a tool schema, no handler read found --",
            *dead_raw,
            "",
            "# -- read from the request payload, not declared in any tool schema --",
            *undeclared_raw,
        ]
        ALLOW_FILE.write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"Allowlist updated: {ALLOW_FILE} ({len(dead_raw)} dead + {len(undeclared_raw)} undeclared)")
        return 0

    allow = _read_allow(ALLOW_FILE)
    dead = [k for k in dead_raw if k not in allow]
    undeclared = [k for k in undeclared_raw if k not in allow]
    stale = sorted(k for k in allow if k not in dead_raw and k not in undeclared_raw)

    if not dead and not undeclared:
        print(
            f"PASS  schema/handler param names reconcile ({len(declared)} declared, {len(payload_reads)} payload-read; "
            f"allowlist {len(allow)}, stale {len(stale)})"
        )
        if stale:
            print("  stale allowlist entries (no longer violations; prune or re-pin): " + ", ".join(stale))
        return 0

    print(f"FAIL  declared-but-never-read: {len(dead)} param(s)", file=sys.stderr)
    for name in dead:
        print(f"  {name}  ({', '.join(declared[name])})", file=sys.stderr)
    print(f"FAIL  payload-read-but-undeclared: {len(undeclared)} key(s)", file=sys.stderr)
    for name in undeclared:
        print(f"  {name}  ({', '.join(payload_reads[name])})", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
