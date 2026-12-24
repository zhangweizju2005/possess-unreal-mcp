#!/usr/bin/env python3
"""Live protocol regression test for the Possess MCP transport (WS-2).

Requires a running editor with the bridge enabled (port 3123 by default).
Covers: protocol version negotiation, tools/list ?tools= modes, discovery meta
tools (find_tools/describe_tool/call_tool/enable_toolset), prompts/resources
endpoints, and tool policy refusal under MCP_READONLY (when --expect-readonly
is passed, the editor must have been started with MCP_READONLY=1).
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient, parse_tool_payload  # noqa: E402


def post_raw(url: str, body: dict, sid: str | None = None):
    headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
    if sid:
        headers["Mcp-Session-Id"] = sid
    req = urllib.request.Request(url, data=json.dumps(body).encode(), headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=60) as resp:
        return resp.headers, resp.read().decode()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--expect-readonly", action="store_true")
    args = ap.parse_args()

    ok = True
    def check(cond, name):
        nonlocal ok
        print(("PASS  " if cond else "FAIL  ") + name)
        if not cond:
            ok = False

    # 1) protocol negotiation
    for ver, expected in [
        ("2025-03-26", "2025-03-26"),
        ("2025-06-18", "2025-06-18"),
        ("2025-11-25", "2025-11-25"),
        ("2024-11-05", "2025-11-25"),
    ]:
        c = McpClient(args.url)
        r = c.initialize(client_name="ws2-proto", protocol=ver)
        got = r.get("result", {}).get("protocolVersion")
        check(got == expected, f"initialize {ver} -> {expected} (got {got})")

    # 2) tools/list modes
    headers, body = post_raw(args.url, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
        "params": {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "ws2-modes", "version": "1"}}})
    sid = headers.get("Mcp-Session-Id")
    counts = {}
    names = {}
    for mode in ("all", "core", "compact", "ext"):
        _, raw = post_raw(args.url + "?tools=" + mode, {"jsonrpc": "2.0", "id": 2, "method": "tools/list"}, sid)
        tools = json.loads(raw)["result"]["tools"]
        counts[mode] = len(tools)
        names[mode] = {t.get("name") for t in tools}
    check(counts.get("all") == 22, f"tools/list all has 22 tools (got {counts.get('all')})")
    check(counts.get("core", 0) < counts.get("all", 0) and counts.get("core", 0) >= 11, f"tools/list core subset ({counts.get('core')})")
    check(counts.get("compact", 0) >= 26, f"tools/list compact includes meta tools ({counts.get('compact')})")
    check({"runtime", "manage_code"} <= names.get("ext", set()), f"tools/list ext exposes extension families ({sorted(names.get('ext', set()))})")
    check("runtime" not in names.get("all", set()), "tools/list all stays backward compatible (no extension families)")

    # 3) discovery meta tools
    c = McpClient(args.url)
    c.initialize(client_name="ws2-meta")
    r = c.call_tool("find_tools", {"query": "runtime report", "limit": 5})
    payload = parse_tool_payload(r)
    matches = payload.get("data", {}).get("matches", []) if isinstance(payload, dict) else []
    check(not r.get("isError") and any(m.get("tool") == "inspect" and m.get("action") == "runtime_report" for m in matches),
          "find_tools finds inspect.runtime_report")

    r = c.call_tool("describe_tool", {"name": "inspect.runtime_report"})
    payload = parse_tool_payload(r)
    data = payload.get("data", {}) if isinstance(payload, dict) else {}
    check(not r.get("isError") and data.get("tool") == "inspect" and "params" in data, "describe_tool returns params + annotations")

    r = c.call_tool("call_tool", {"name": "system_control.get_build_status", "arguments": {}})
    check(not r.get("isError") and "status" in r["content"][0]["text"], "call_tool forwards to tools/call")

    r = c.call_tool("enable_toolset", {"domain": "manage_audio"})
    check(not r.get("isError"), "enable_toolset accepts a domain")

    r = c.call_tool("enable_toolset", {"domain": "no_such_domain_zzz"})
    check(bool(r.get("isError")), "enable_toolset rejects an unknown domain")

    r = c.call_tool("enable_toolset", {"pack": "no_such_pack_zzz"})
    check(bool(r.get("isError")), "enable_toolset rejects an unknown pack")

    r = c.call_tool("enable_toolset", {"domain": "manage_audio", "pack": "play"})
    check(bool(r.get("isError")), "enable_toolset rejects domain+pack together")

    r = c.call_tool("enable_toolset", {"pack": "play"})
    payload = parse_tool_payload(r)
    data = payload.get("data", {}) if isinstance(payload, dict) else {}
    check(not r.get("isError") and "runtime" in data.get("enabledDomains", []),
          "enable_toolset pack 'play' expands to runtime")

    # 4) prompts/resources
    resources = c.request("resources/list").get("result", {}).get("resources", [])
    check(any(r.get("uri") == "possess://guide" for r in resources), "resources/list exposes possess://guide")
    contents = c.request("resources/read", {"uri": "possess://guide"}).get("result", {}).get("contents", [])
    check(bool(contents) and "Possess MCP bridge" in contents[0].get("text", ""), "resources/read returns guide text")
    prompts = c.request("prompts/list").get("result", {}).get("prompts", [])
    check(isinstance(prompts, list), "prompts/list responds")

    # 5) policy refusal (read-only process)
    if args.expect_readonly:
        r = c.call_tool("control_actor", {"action": "spawn", "className": "StaticMeshActor", "name": "ShouldBeRefused"})
        payload = parse_tool_payload(r)
        check(bool(r.get("isError")) and isinstance(payload, dict) and payload.get("errorCode") == "POLICY_REFUSED" or
              "POLICY_REFUSED" in json.dumps(r), "read-only policy refuses control_actor.spawn")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
