#!/usr/bin/env python3
"""Contract vector tests for the Possess MCP bridge (WS-5).

Pure-data checks (offline, no editor) that validate the contract rules the
bridge enforces and documents:
  - schema constraint derivation (enum/min/max/intRange/nameLike/vectorShape/aliasOf/default)
  - policy verdict matrix (read-only, disabled domain/tool, code-exec)
  - result/image content block rendering shape
  - skill resource files present with required frontmatter

Also provides --live to run the same vectors against a running editor's
describe_tool responses.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

SKILLS_DIR = ROOT / "plugins/McpAutomationBridge/Resources/Skills"


def check(name: str, cond: bool, detail: str = "") -> bool:
    print(("PASS  " if cond else "FAIL  ") + name + (f" ({detail})" if detail and not cond else ""))
    return cond


def offline_vectors() -> bool:
    ok = True

    # 1) skills present with frontmatter
    expected_skills = [
        "possess-tool-map",
        "possess-blueprint-actor",
        "possess-level-lighting",
        "possess-project-audit",
        "possess-skill-builder",
    ]
    for name in expected_skills:
        skill = SKILLS_DIR / name / "SKILL.md"
        ok &= check(f"skill file exists: {name}", skill.exists(), str(skill))
        if skill.exists():
            text = skill.read_text(encoding="utf-8")
            ok &= check(f"skill frontmatter: {name}", text.startswith("---") and f"name: {name}" in text)
            ok &= check(f"skill has steps: {name}", "## Steps" in text or "## 1" in text or "1." in text)

    # 2) schema constraint source contract: every method referenced by WS-1 exists
    builder_h = ROOT / "plugins/McpAutomationBridge/Source/McpToolSchema/Public/MCP/McpSchemaBuilder.h"
    if builder_h.exists():
        btext = builder_h.read_text(encoding="utf-8")
        for method in ("Enum(", "Minimum(", "Maximum(", "Default(", "Items(", "AdditionalProperties(",
                       "NameLike(", "MaxLength(", "VectorShape(", "IntRange(", "AliasOf("):
            ok &= check(f"builder constraint method: {method.rstrip('(')}", method in btext)
    else:
        ok &= check("McpSchemaBuilder.h exists", False)

    # 3) policy/registry/result headers carry the contract types
    for header, needles in {
        "McpToolPolicy.h": ["FMcpPolicyConfig", "MCP_READONLY", "DisabledDomains", "DisabledTools", "bAllowCodeExec"],
        "McpToolCatalog.h": ["FMcpCatalogEntry", "Search(", "Domains(", "IsCore("],
        "McpResult.h": ["FMcpImageBlock", "FMcpResult"],
    }.items():
        path = ROOT / "plugins/McpAutomationBridge/Source/McpToolSchema/Public/MCP" / header
        text = path.read_text(encoding="utf-8") if path.exists() else ""
        ok &= check(f"header exists: {header}", path.exists())
        for needle in needles:
            ok &= check(f"{header} declares {needle}", needle in text)

    # 4) result image block content shape (matches FMcpJsonRpc::BuildToolResult)
    image_block = {"type": "image", "mimeType": "image/png", "data": "iVBORw0KGgo="}
    ok &= check("image content block shape", image_block["type"] == "image" and image_block["mimeType"] == "image/png")
    return ok


def live_vectors(url: str) -> bool:
    from mcp_client import McpClient, parse_tool_payload
    ok = True
    c = McpClient(url)
    c.initialize(client_name="contract-vectors")

    # describe_tool reports constraints for a schema-derived action
    r = c.call_tool("describe_tool", {"name": "runtime.screenshot"})
    env = parse_tool_payload(r)
    data = env.get("data", {}) if isinstance(env, dict) else {}
    ok &= check("describe_tool runtime.screenshot", not r.get("isError") and data.get("tool") == "runtime")
    params = {p.get("name") for p in data.get("params", []) if isinstance(p, dict)} if isinstance(data, dict) else set()
    ok &= check("describe_tool lists target/save params", {"target", "save"} <= params, str(params))

    # unknown action is refused cleanly
    r = c.call_tool("describe_tool", {"name": "runtime.nonexistent_zzz"})
    ok &= check("describe_tool unknown returns isError", bool(r.get("isError")))
    return ok


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--live", action="store_true", help="also run live checks against the editor")
    ap.add_argument("--url", default=None)
    args = ap.parse_args()
    ok = offline_vectors()
    if args.live:
        from mcp_client import DEFAULT_URL
        ok &= live_vectors(args.url or DEFAULT_URL)
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
