#!/usr/bin/env python3
"""MCP HTTP smoke test for the Possess native bridge (stdlib only).

Starts a session, asserts the 22 published tools, and executes one read-only
call. Intended for a running editor with the bridge enabled (bEnableNativeMCP)
listening on the configured port (3123 in SparkMH).

Usage:
  python3 tests/mcp/smoke_http.py
  python3 tests/mcp/smoke_http.py --url http://127.0.0.1:3123/mcp
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient, McpError, parse_tool_payload  # noqa: E402

EXPECTED_TOOLS = [
    "animation_physics", "build_environment", "control_actor", "control_editor",
    "inspect", "manage_ai", "manage_asset", "manage_audio", "manage_blueprint",
    "manage_character", "manage_combat", "manage_effect", "manage_gas",
    "manage_geometry", "manage_input", "manage_interaction", "manage_inventory",
    "manage_level", "manage_level_structure", "manage_networking",
    "manage_sequence", "system_control",
]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--timeout", type=float, default=60.0)
    args = ap.parse_args()

    client = McpClient(args.url, timeout=args.timeout)
    try:
        init = client.initialize(client_name="possess-smoke-http")
        print(f"initialize OK (session={client.session_id}, protocol={init.get('result', {}).get('protocolVersion')})")
    except McpError as exc:
        print(f"FAIL  {exc}", file=sys.stderr)
        return 1

    tools = client.list_tools()
    names = sorted(t.get("name", "") for t in tools)
    if names != sorted(EXPECTED_TOOLS):
        print(f"FAIL  tools/list mismatch: got {len(names)} tools: {names}", file=sys.stderr)
        return 1
    print(f"PASS  tools/list returns {len(names)} tools")

    try:
        result = client.call_tool("inspect", {"action": "runtime_report"})
    except McpError as exc:
        print(f"FAIL  read-only tool call failed: {exc}", file=sys.stderr)
        return 1
    if result.get("isError"):
        print(f"FAIL  inspect.runtime_report returned isError: {result}", file=sys.stderr)
        return 1
    payload = parse_tool_payload(result)
    text = json.dumps(payload) if not isinstance(payload, str) else payload
    if "worldName" not in text:
        print(f"FAIL  inspect.runtime_report response missing worldName: {text[:300]}", file=sys.stderr)
        return 1
    print("PASS  inspect.runtime_report returned a runtime report")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
