#!/usr/bin/env python3
"""Handler-source vs action-declaration lint (offline; no editor).

Python port of tests/schema/action-decl-lint.ps1. Re-derives branch-local
payload reads from handler source (action-comparison markers + brace-scope
attribution) and fails when a handler branch reads a param its action's
declaration does not list.

One-directional by design: declared-but-never-parsed params are NOT flagged.
Allowlist: tests/schema/action-decl-lint-allowlist.txt (`tool.action.param`).
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC_ROOT = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private"
DECLS_DIR = SRC_ROOT / "MCP/Decls"
GOLDEN_PATH = pathlib.Path(__file__).with_name("tools-schema.golden.json")
ALLOW_FILE = pathlib.Path(__file__).with_name("action-decl-lint-allowlist.txt")

READ_FN = r'(?:[A-Za-z0-9_]*(?:TryGet|Get|Has)[A-Za-z0-9_]*Field[A-Za-z0-9_]*|GetPayload[A-Za-z0-9_]+|Parse[A-Za-z0-9_]*FromJson)'
PAYLOAD_RECV = r'[A-Za-z0-9_]*(?:Payload|Params)'
PAYLOAD_READ_RE = re.compile(
    r'(?:\b' + PAYLOAD_RECV + r'(?:\.Get\(\))?\s*->\s*' + READ_FN + r'(?:<[^<>]*>)?\s*\(\s*|\b' + READ_FN + r'\s*\(\s*' + PAYLOAD_RECV + r'\s*,\s*)TEXT\("([^"]+)"\)'
)
MARKER_RE = re.compile(
    r'\b(?:Lower[A-Za-z0-9_]*|[A-Za-z0-9_]*SubAction|[A-Za-z0-9_]*Action(?:Name|Lower|Str)?)\s*(?:==|\.Equals\s*\(|\.StartsWith\s*\()\s*TEXT\("([A-Za-z0-9_\-]+)"\)'
)


def _allow(path: pathlib.Path) -> set[str]:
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

    decl_params: dict[str, list[str]] = {}
    for f in sorted(DECLS_DIR.glob("McpDecl_*.h")):
        text = f.read_text(encoding="utf-8", errors="replace")
        arrays: dict[str, list[str]] = {}
        for m in re.finditer(r'inline const FMcpParamDecl (\w+)\[\] = \{(.*?)\};', text, re.S):
            arrays[m.group(1)] = re.findall(r'\{ TEXT\("([^"]+)"\)', m.group(2))
        for m in re.finditer(r'\{ TEXT\("([^"]+)"\), TEXT\("([^"]+)"\), (\w+|\{\})\s*,\s*(EMcpCallFlags::\w+) \}', text):
            key = f"{m.group(1)}.{m.group(2)}"
            arr_ref = m.group(3)
            decl_params[key] = arrays.get(arr_ref, [])

    schema_derived_tools: set[str] = set()
    calls_dir = SRC_ROOT / "MCP/Calls"
    if calls_dir.exists():
        for f in sorted(calls_dir.glob("McpCalls_*.cpp")):
            text = f.read_text(encoding="utf-8", errors="replace")
            tool_m = re.search(r'//\s*LINT-TOOL:\s*([a-z_]+)', text)
            if not tool_m:
                raise SystemExit(f"{f.name}: missing '// LINT-TOOL: <tool>' marker")
            tool = tool_m.group(1)
            if re.search(r'//\s*LINT-SCHEMA-DERIVED', text):
                schema_derived_tools.add(tool)
            arrays: dict[str, list[str]] = {}
            for m in re.finditer(r'inline const FMcpParamDecl (\w+)\[\] = \{(.*?)\};', text, re.S):
                arrays[m.group(1)] = re.findall(r'\{ TEXT\("([^"]+)"\)', m.group(2))
            for m in re.finditer(r'MCP_\w+_CALL\(\s*\w+\s*,\s*"([^"]+)"\s*,\s*([\w:]+|\{\})\s*,', text):
                key = f"{tool}.{m.group(1)}"
                arr_ref = m.group(2)
                decl_params[key] = arrays.get(arr_ref, [])

    if len(decl_params) < 500:
        raise SystemExit(f"decl parse produced only {len(decl_params)} entries - format change?")

    import json

    golden = json.loads(GOLDEN_PATH.read_text(encoding="utf-8"))
    tool_of_action: dict[str, list[str]] = {}
    for tool in golden:
        enum = tool.get("inputSchema", {}).get("properties", {}).get("action", {}).get("enum")
        if enum:
            for a in enum:
                tool_of_action.setdefault(a, []).append(tool["name"])
    all_actions = set(tool_of_action)

    # Unambiguous action -> owning tool mapping is used for file affinity: a file
    # is considered to serve a tool when it defines a uniquely-owned action.
    findings: list[str] = []
    handler_files = sorted(SRC_ROOT.glob("McpAutomationBridge_*.cpp"))
    for f in handler_files:
        text = f.read_text(encoding="utf-8", errors="replace")

        brace_pos: list[int] = []
        brace_depth: list[int] = []
        depth = 0
        for i, c in enumerate(text):
            if c == "{":
                depth += 1
                brace_pos.append(i)
                brace_depth.append(depth)
            elif c == "}":
                brace_pos.append(i)
                brace_depth.append(depth)
                depth -= 1

        ranges = []
        affinity: set[str] = set()
        for m in MARKER_RE.finditer(text):
            name = m.group(1)
            if name not in all_actions:
                continue
            # Find the first opening brace at or after the marker.
            bi = 0
            while bi < len(brace_pos) and (brace_pos[bi] < m.start() or text[brace_pos[bi]] != "{"):
                bi += 1
            if bi >= len(brace_pos):
                continue
            open_pos = brace_pos[bi]
            open_depth = brace_depth[bi]
            ci = bi + 1
            while ci < len(brace_pos) and not (brace_depth[ci] == open_depth and text[brace_pos[ci]] == "}"):
                ci += 1
            if ci >= len(brace_pos):
                continue
            ranges.append((open_pos, brace_pos[ci], name))
            owners = tool_of_action[name]
            if len(owners) == 1:
                affinity.add(owners[0])

        for m in PAYLOAD_READ_RE.finditer(text):
            param = m.group(1)
            if param in ("action", "subAction", "bypassParamCheck"):
                continue
            enclosing = [r for r in ranges if r[0] < m.start() and m.start() < r[1]]
            if not enclosing:
                continue
            min_span = min(r[1] - r[0] for r in enclosing)
            for r in enclosing:
                if r[1] - r[0] != min_span:
                    continue
                owners = tool_of_action[r[2]]
                if len(owners) == 1:
                    charged = owners
                else:
                    charged = [o for o in owners if o in affinity]
                for tool in charged:
                    if tool in schema_derived_tools:
                        continue
                    key = f"{tool}.{r[2]}"
                    if key not in decl_params:
                        continue
                    if param not in decl_params[key]:
                        line = text.count("\n", 0, m.start()) + 1
                        findings.append(f"{key}.{param}  ({f.name}:{line})")

    findings = sorted(set(findings))

    if args.update_allowlist:
        lines = [
            "# Exemptions for action-decl-lint (tool.action.param per line; # comments).",
            "# Regenerate: python3 tests/schema/action-decl-lint.py --update-allowlist",
            "# An entry is either a read on a path the declaration deliberately excludes",
            "# (dead branch, alias resolved elsewhere) or a real decl gap to fix instead of pinning.",
            "",
        ] + [f.split("  ")[0] for f in findings]
        ALLOW_FILE.write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"Allowlist updated: {ALLOW_FILE} ({len(findings)} entries)")
        return 0

    allow = _allow(ALLOW_FILE)
    violations = [f for f in findings if f.split("  ")[0] not in allow]
    if not violations:
        print(f"PASS  handler reads match action declarations ({len(decl_params)} decls; allowlist {len(allow)})")
        return 0

    print(f"FAIL  handler reads missing from declarations: {len(violations)}", file=sys.stderr)
    for v in violations[:500]:
        print(f"  {v}", file=sys.stderr)
    print("  fix: add the param to the action's McpDecl_*.h entry, or pin with --update-allowlist after review.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
