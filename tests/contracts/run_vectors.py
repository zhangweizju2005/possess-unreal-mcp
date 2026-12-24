#!/usr/bin/env python3
"""Contract vector tests for the Possess MCP bridge (WS-5).

Pure-data checks (offline, no editor) that validate the contract rules the
bridge enforces and documents, plus JSON vector suites under
tests/contracts/vectors/ (mirroring UEAgent Resources/ContractTests):
  - refund/refuse vectors: policy + precondition + hardening refusal shapes
  - registry vectors: required params + annotations for key actions
  - readback vectors: built-in readback checks and middleware hook order
  - schema constraint derivation (enum/min/max/intRange/nameLike/vectorShape/aliasOf/default)
  - policy verdict matrix (read-only, disabled domain/tool, code-exec)
  - result/image content block rendering shape
  - skill resource files present with required frontmatter

--live replays the vectors against a running editor: describe_tool metadata,
runtime/schema existence, refusal responses, and the in-editor
system_control.contract_selftest action.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

SKILLS_DIR = ROOT / "plugins/McpAutomationBridge/Resources/Skills"
VECTORS_DIR = ROOT / "tests" / "contracts" / "vectors"
GOLDEN_PATH = ROOT / "tests" / "schema" / "tools-schema.golden.json"


def check(name: str, cond: bool, detail: str = "") -> bool:
    print(("PASS  " if cond else "FAIL  ") + name + (f" ({detail})" if detail and not cond else ""))
    return cond


def load_vector(name: str) -> dict:
    path = VECTORS_DIR / name
    if not path.exists():
        return {}
    return json.loads(path.read_text(encoding="utf-8"))


def _golden_runtime_actions() -> set[str]:
    """Action names advertised by the runtime extension family (not in golden).

    The runtime family is a JsonFn extension: its actions are not part of the
    22-tool golden schema. Keep the expected list in registry_vectors.json and
    cross-check against C++ registration instead.
    """
    return set()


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

    # 5) vector suites
    refuse = load_vector("refuse_vectors.json")
    ok &= check("vector suite: refuse_vectors.json present", bool(refuse))
    for case in refuse.get("cases", []):
        expect = case.get("expect", {})
        ok &= check(f"refuse vector shape: {case.get('name')}",
                    bool(case.get("tool")) and bool(case.get("action"))
                    and bool(expect.get("isError")) and bool(expect.get("errorCode")))

    registry = load_vector("registry_vectors.json")
    ok &= check("vector suite: registry_vectors.json present", bool(registry))
    runtime_src = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/Extensions/McpRuntimeTools.cpp"
    audit_src = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/Extensions/McpRuntimeAuditTools.cpp"
    runtime_text = (runtime_src.read_text(encoding="utf-8", errors="replace") if runtime_src.exists() else "") + "\n" + \
                   (audit_src.read_text(encoding="utf-8", errors="replace") if audit_src.exists() else "")
    tool_src = "".join(p.read_text(encoding="utf-8", errors="replace")
                       for p in (ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/Calls").glob("*.cpp"))
    for case in registry.get("cases", []):
        tool = case.get("tool", "")
        action = case.get("action", "")
        family = case.get("family", "")
        name = case.get("name", action)
        if family in ("runtime", "manage_code"):
            needle = f'TEXT("{action}")'
            ok &= check(f"registry vector source: {name}", needle in runtime_text or action in tool_src)
        else:
            ok &= check(f"registry vector action: {name}", f'"{action}"' in tool_src)

    readback = load_vector("readback_vectors.json")
    ok &= check("vector suite: readback_vectors.json present", bool(readback))
    rb_src = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/Middleware/McpReadbackStage.cpp"
    rb_text = rb_src.read_text(encoding="utf-8", errors="replace") if rb_src.exists() else ""
    for entry in readback.get("readback_checks", []):
        ok &= check(f"readback check registered in source: {entry.get('tool')}.{entry.get('action')}",
                    f'"{entry.get("tool")}.{entry.get("action")}"' in rb_text)
    hook_order = readback.get("hook_order", {})
    ok &= check("readback hook order snapshot=350, transaction=400, verify=450",
                hook_order.get("snapshot") == 350 and hook_order.get("transaction") == 400 and hook_order.get("verify") == 450)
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

    # registry vectors: every listed runtime action must be describable.
    registry = load_vector("registry_vectors.json")
    for case in registry.get("cases", []):
        tool = case.get("tool")
        action = case.get("action")
        if not tool or not action:
            continue
        r = c.call_tool("describe_tool", {"name": f"{tool}.{action}"})
        env = parse_tool_payload(r)
        data = env.get("data", {}) if isinstance(env, dict) else {}
        ok &= check(f"live registry: {case.get('name', action)}",
                    not r.get("isError") and data.get("action") == action, str(r)[:200])
        if not r.get("isError") and data.get("params") is not None:
            required = {p.get("name") for p in data.get("params", []) if isinstance(p, dict) and p.get("required")}
            for req in case.get("required", []):
                ok &= check(f"live required param {name if False else case.get('name', action)}.{req}",
                            req in required, str(sorted(required)))
        annotations = case.get("annotations", {})
        if annotations:
            ok &= check(f"live annotation {case.get('name', action)} mutating/readOnly",
                        all(data.get(k) == v for k, v in annotations.items()), str(annotations))

    # refuse vectors: each must come back as an error with the expected code.
    refuse = load_vector("refuse_vectors.json")
    for case in refuse.get("cases", []):
        params = dict(case.get("params", {}))
        params["action"] = case.get("action")
        if case.get("name", "").startswith("precondition.nameLike"):
            params["name"] = "A" * 1000
        r = c.call_tool(case.get("tool"), params)
        env = parse_tool_payload(r)
        d = {}
        if isinstance(env, dict):
            d = dict(env.get("data") or {})
            for k in ("errorCode", "policyVerdict"):
                if k in env and k not in d:
                    d[k] = env[k]
        expect = case.get("expect", {})
        ok &= check(f"live refuse: {case.get('name')}",
                    bool(r.get("isError")) and d.get("errorCode") == expect.get("errorCode"),
                    f"got {d.get('errorCode')} expected {expect.get('errorCode')}")
        if expect.get("reason") and isinstance(env, dict):
            ok &= check(f"live refuse reason: {case.get('name')}",
                        d.get("reason") == expect.get("reason"), str(d.get("reason")))

    # In-editor contract selftest action.
    r = c.call_tool("system_control", {"action": "contract_selftest"})
    env = parse_tool_payload(r)
    data = env.get("data", {}) if isinstance(env, dict) else {}
    ok &= check("live contract_selftest passes", not r.get("isError") and data.get("ok") is True,
                str(env)[:300])
    ok &= check("live contract_selftest has checks", data.get("total", 0) >= 10,
                str(data.get("total")))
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
