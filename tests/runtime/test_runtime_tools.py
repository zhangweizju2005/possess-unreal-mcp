#!/usr/bin/env python3
"""Live test for the WS-4 runtime verification tool family.

Requires a running editor with the bridge enabled. Covers:
  runtime.pie_state, runtime.world_audit, runtime.ui_state,
  runtime.screenshot (returns an MCP image content block),
  runtime.image_stats (computes statistics for the last screenshot).

Note: under -nullrhi the captured viewport is black, so image_stats reports
zero means — the assertions only check structure, dimensions and PNG bytes.
Run with a GUI editor to assert non-zero luminance.
"""

from __future__ import annotations

import argparse
import base64
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient, parse_tool_payload  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--expect-nonblack", action="store_true",
                    help="assert the screenshot has non-zero luminance (GUI editor)")
    args = ap.parse_args()

    ok = True
    def check(cond, name):
        nonlocal ok
        print(("PASS  " if cond else "FAIL  ") + name)
        if not cond:
            ok = False

    c = McpClient(args.url)
    c.initialize(client_name="ws4-runtime")

    r = c.call_tool("runtime", {"action": "pie_state"})
    p = parse_tool_payload(r)
    check(not r.get("isError") and isinstance(p, dict) and "isPIE" in str(p), "runtime.pie_state returns state")

    r = c.call_tool("runtime", {"action": "world_audit", "topClasses": 5})
    p = parse_tool_payload(r)
    text = json.dumps(p)
    check(not r.get("isError") and "worldName" in text and "actors" in text, "runtime.world_audit returns world summary")

    r = c.call_tool("runtime", {"action": "ui_state"})
    p = parse_tool_payload(r)
    check(not r.get("isError") and "slateInitialized" in json.dumps(p), "runtime.ui_state returns Slate focus state")

    r = c.call_tool("runtime", {"action": "screenshot", "target": "window", "save": True}, timeout=180)
    imgs = [b for b in r.get("content", []) if b.get("type") == "image"]
    def payload_data(result):
        env = parse_tool_payload(result)
        if isinstance(env, dict) and isinstance(env.get("data"), dict):
            return env["data"]
        return env if isinstance(env, dict) else {}

    data = payload_data(r)
    check(not r.get("isError"), "runtime.screenshot succeeds")
    check(len(imgs) == 1 and imgs[0].get("mimeType") == "image/png", "screenshot returns one PNG image content block")
    png_bytes = base64.b64decode(imgs[0]["data"]) if imgs else b""
    check(png_bytes[:8] == b"\x89PNG\r\n\x1a\n", "image block decodes to valid PNG bytes")
    check(data.get("width", 0) > 0 and data.get("height", 0) > 0, "screenshot reports width/height")
    path = data.get("path")
    check(bool(path) and pathlib.Path(path).exists(), "screenshot PNG saved to disk")

    r = c.call_tool("runtime", {"action": "image_stats"})
    stats = payload_data(r)
    check(not r.get("isError") and stats.get("width", 0) > 0 and "meanLuminance" in stats,
          "runtime.image_stats returns luminance statistics")
    if args.expect_nonblack:
        check(stats.get("meanLuminance", 0) > 0, "screenshot has non-zero luminance")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
