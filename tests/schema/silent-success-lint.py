#!/usr/bin/env python3
"""Silent-success convention lint (offline; no editor).

Python port of tests/schema/silent-success-lint.ps1. Enumerates "bag setter"
handlers (>= 2 optional-field reads) and fails any that neither carries a
write-report convention marker nor is justified in
silent-success-allowlist.txt.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC_ROOT = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private"
ALLOW_FILE = pathlib.Path(__file__).with_name("silent-success-allowlist.txt")

CONV_MARKERS = (
    "FMcpWriteReport", "SendWriteReportResponse", "NO_CHANGES_REQUESTED",
    "PROPERTY_WRITE_FAILED", "appliedProperties",
)
FUNC_RE = re.compile(r'bool\s+(?:UMcpAutomationBridgeSubsystem|McpHandlers::\w+)::(Handle\w+)\s*\(')
SETTER_NAME_RE = re.compile(r'(?:Configure|Setup|Modify|Update|Adjust|Set[A-Z])')
OPTIONAL_READ_RE = re.compile(
    r'(?:(?:Payload|LocalPayload|Params)\s*->\s*(?:HasField|TryGetObjectField)\s*\(\s*TEXT\("[^"]+"\))'
    r'|(?:Get(?:Json\w*Field|Payload\w+)\s*\(\s*(?:Payload|LocalPayload|Params)\s*,\s*TEXT\("[^"]+"\)\s*,)'
)
MIN_OPTIONAL_READS = 2


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--list-converted", action="store_true")
    args = ap.parse_args()

    converted: list[str] = []
    unconverted: list[tuple[str, str]] = []

    for f in sorted(SRC_ROOT.glob("McpAutomationBridge_*.cpp")):
        text = f.read_text(encoding="utf-8", errors="replace")
        for fm in FUNC_RE.finditer(text):
            fname = fm.group(1)
            if not SETTER_NAME_RE.search(fname):
                continue
            open_idx = text.find("{", fm.end())
            if open_idx < 0:
                continue
            depth = 0
            end_idx = -1
            for i in range(open_idx, len(text)):
                c = text[i]
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                    if depth == 0:
                        end_idx = i
                        break
            if end_idx < 0:
                continue
            body = text[open_idx:end_idx + 1]
            if len(OPTIONAL_READ_RE.findall(body)) < MIN_OPTIONAL_READS:
                continue
            line = text.count("\n", 0, fm.start()) + 1
            if any(mk in body for mk in CONV_MARKERS):
                converted.append(f"{fname}  ({f.name}:{line})")
            else:
                unconverted.append((fname, f"{f.name}:{line}"))

    allow: set[str] = set()
    if ALLOW_FILE.exists():
        for line in ALLOW_FILE.read_text(encoding="utf-8").splitlines():
            entry = line.split("#", 1)[0].strip()
            if entry:
                allow.add(entry)

    violations = [(n, w) for n, w in unconverted if n not in allow]
    total = len(converted) + len(unconverted)

    if args.list_converted:
        print(f"Converted bag-setters ({len(converted)}):")
        for item in sorted(converted):
            print(f"  {item}")

    if not violations:
        print(f"PASS  silent-success: {len(converted)}/{total} bag-setters converted; {len(allow)} allowlisted, 0 unconverted.")
        return 0

    print(f"FAIL  silent-success: {len(violations)} bag-setter(s) not converted and not allowlisted (of {total} total; {len(converted)} converted).", file=sys.stderr)
    for name, where in sorted(violations):
        print(f"  {name}  ({where})", file=sys.stderr)
    print("  fix: convert to FMcpWriteReport + SendWriteReportResponse, or allowlist with a reason.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
