#!/usr/bin/env python3
"""Offline docs-reference check (Python port of docs-reference-test.ps1).

Checks every tracked living .md (excluding point-in-time records such as
CHANGELOG/TODO/dated reviews) for:
  1. relative markdown links resolving inside the repo
  2. backticked Mcp*/Handle* file paths existing in the tree
  3. backticked Mcp*/Handle* symbols appearing in source
  4. known-rot tripwire phrases

Allowlist: tests/docs/docs-reference-allowlist.txt (format: doc|kind|token).
"""

from __future__ import annotations

import argparse
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
ALLOW_FILE = pathlib.Path(__file__).with_name("docs-reference-allowlist.txt")

SKIP_DOCS = [
    re.compile(r'(^|/)CHANGELOG\.md$'),
    re.compile(r'(^|/)TODO\.md$'),
    re.compile(r'^docs/architecture-review-\d{4}'),
    re.compile(r'^docs/dogfood-audit-\d{4}'),
    re.compile(r'^docs/hardening-\d{4}'),
    re.compile(r'^docs/dead-name-sweep-\d{4}'),
    re.compile(r'^docs/transport-mid-call-drop-problem\.md$'),
]

NEG_CONTEXT = re.compile(
    r'(?i)(deleted|removed|dropped|gone|dead|superseded|moot|legacy|unused|no longer|pruned|prunes|\bnot\b|don\'t|never |was |were |historical|upstream)'
)

TRIPWIRES = [
    (re.compile(r'ws://127\.0\.0\.1'), 'WebSocket endpoint (transport deleted)'),
    (re.compile(r'npx unreal-engine-mcp-server'), 'TS server install step (deleted)'),
    (re.compile(r'`src/tools/'), 'TS source path (deleted)'),
    (re.compile(r'TypeScript and C\+\+'), 'dual-implementation claim (TS deleted)'),
    (re.compile(r'JSON-RPC 2\.0 \+ SSE'), 'SSE framing (de-streamed)'),
    (re.compile(r'default branch `dev`'), 'main is the default branch (2026-07-03)'),
    (re.compile(r'Saved/Config'), 'settings live in Config/DefaultGame.ini (Saved/ is pruned)'),
]


def tracked_files() -> list[str]:
    out = subprocess.run(["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=True)
    return [line for line in out.stdout.splitlines() if line]


def read_allow() -> set[str]:
    allow: set[str] = set()
    if ALLOW_FILE.exists():
        for line in ALLOW_FILE.read_text(encoding="utf-8").splitlines():
            t = line.strip()
            if t and not t.startswith("#"):
                allow.add(t)
    return allow


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--update-allowlist", action="store_true")
    args = ap.parse_args()

    allow = read_allow()
    tracked = tracked_files()
    md_files = [f for f in tracked if f.endswith(".md")]
    living_docs = [d for d in md_files if not any(p.search(d) for p in SKIP_DOCS)]
    tracked_lower = [t.lower() for t in tracked]
    basenames = {pathlib.Path(t).name.lower() for t in tracked}

    corpus_parts: list[str] = []
    for f in tracked:
        if re.search(r'\.(cpp|h|cs|ps1|psm1|py|json|ini|uplugin|sh)$', f):
            p = ROOT / f
            if p.exists():
                corpus_parts.append(p.read_text(encoding="utf-8", errors="replace"))
    corpus = "\n".join(corpus_parts)

    def test_tracked_suffix(tok: str) -> bool:
        t = tok.replace("\\", "/").lower()
        if t in basenames:
            return True
        return any(p.endswith(t) or pathlib.Path(p).name.endswith(t) for p in tracked_lower)

    findings: list[tuple[str, int, str, str, str]] = []

    def add_finding(doc: str, line: int, kind: str, token: str, why: str) -> None:
        # The checked-in allowlist has historical entries keyed by basename for
        # docs/ (from before the docs/ move); accept either spelling.
        keys = (f"{doc}|{kind}|{token}", f"{pathlib.Path(doc).name}|{kind}|{token}")
        if not any(k in allow for k in keys):
            findings.append((doc, line, kind, token, why))

    for doc in living_docs:
        doc_path = ROOT / doc
        doc_dir = doc_path.parent
        lines = doc_path.read_text(encoding="utf-8", errors="replace").splitlines()
        in_fence = False
        for idx, line in enumerate(lines):
            if re.match(r'^\s*```', line):
                in_fence = not in_fence
                continue
            window = [line]
            if idx > 0:
                window.append(lines[idx - 1])
            if idx < len(lines) - 1:
                window.append(lines[idx + 1])
            exempt = bool(NEG_CONTEXT.search(" ".join(window)))

            # 1. relative markdown links
            for m in re.finditer(r'\[[^\]]*\]\(([^)#\s]+)(#[^)]*)?\)', line):
                target = m.group(1)
                if re.match(r'^(https?|mailto):', target):
                    continue
                try:
                    resolved = (doc_dir / target).resolve()
                except OSError:
                    continue
                if not str(resolved).startswith(str(ROOT.resolve())):
                    continue
                if not resolved.exists():
                    add_finding(doc, idx + 1, "link", target, "link target missing")

            if in_fence or exempt:
                continue

            for m in re.finditer(r'`([^`]+)`', line):
                tok = m.group(1).strip()

                # 2. file-path tokens
                if re.match(r'^[A-Za-z0-9_./\\-]+\.(md|cpp|h|ps1|cs|json|ini|uplugin|bat|sh|ts)$', tok):
                    base = pathlib.Path(tok.replace("\\", "/")).name
                    ours = bool(re.match(r'mcp[a-z_]', base, re.I)) or tok.endswith(".ts") or tok.startswith(("docs/", "tests/", "scripts/"))
                    if ours and not test_tracked_suffix(tok):
                        add_finding(doc, idx + 1, "path", tok, "no such file in tree")
                    continue

                # 3. bridge symbols
                if re.match(r'^[A-Za-z_][A-Za-z0-9_:()]*$', tok) and re.search(r'(Mcp|^Handle[A-Z])', tok):
                    core = re.sub(r'\(.*\)$', '', tok)
                    for part in core.split("::"):
                        if len(part) >= 4 and part not in corpus:
                            add_finding(doc, idx + 1, "symbol", part, "not found in source")

            # 4. tripwires
            for pattern, why in TRIPWIRES:
                if pattern.search(line):
                    add_finding(doc, idx + 1, "tripwire", pattern.pattern, why)

    if args.update_allowlist:
        header = [
            "# docs-reference-test allowlist — deliberate references to deleted/historical things.",
            "# Format: <doc-relpath>|<kind>|<token>.",
        ]
        pins = sorted({f"{d}|{k}|{t}" for d, _l, k, t, _w in findings})
        ALLOW_FILE.write_text("\n".join(header + pins) + "\n", encoding="utf-8")
        print(f"Pinned {len(pins)} findings to {ALLOW_FILE}")
        return 0

    if not findings:
        print(f"docs-reference-test: PASS ({len(living_docs)} living docs, {len(allow)} allowlist pins)")
        return 0

    print(f"docs-reference-test: FAIL — {len(findings)} finding(s)", file=sys.stderr)
    for doc, line, kind, token, why in findings:
        print(f"  {doc}:{line} [{kind}] {token} — {why}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
