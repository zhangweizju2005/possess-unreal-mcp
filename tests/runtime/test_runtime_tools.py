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
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient, parse_tool_payload  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--expect-nonblack", action="store_true",
                    help="assert the screenshot has non-zero luminance (GUI editor)")
    ap.add_argument("--with-pie", action="store_true",
                    help="also start/stop a PIE session and exercise pie_actors/pie_input/pie_walk_to (GUI editor)")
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
            merged = dict(env["data"])
            for key in ("errorCode", "policyVerdict"):
                if key in env and key not in merged:
                    merged[key] = env[key]
            return merged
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

    r = c.call_tool("runtime", {"action": "perf_capture"})
    p = payload_data(r)
    check(not r.get("isError") and "physicalUsedMB" in p, "runtime.perf_capture returns memory/frame stats")

    r = c.call_tool("runtime", {"action": "perf_scene"})
    p = payload_data(r)
    check(not r.get("isError") and "actors" in p, "runtime.perf_scene returns a scene summary")

    # --- Enginewright/UEAgent-parity audit tools ---
    r = c.call_tool("runtime", {"action": "ui_input_audit"})
    p = payload_data(r)
    check(not r.get("isError") and "actionMappings" in p and "bindings" in p,
          "runtime.ui_input_audit returns input mapping summary")

    r = c.call_tool("runtime", {"action": "level_audit", "maxList": 5})
    p = payload_data(r)
    check(not r.get("isError") and "actorsScanned" in p and "hidden" in p,
          "runtime.level_audit returns actor audit groups")

    r = c.call_tool("runtime", {"action": "ui_key", "key": "Enter"})
    p = payload_data(r)
    check(not r.get("isError") and p.get("key") == "Enter", "runtime.ui_key dispatches a Slate key event")

    r = c.call_tool("runtime", {"action": "ui_click", "button": "NoSuchButton_ZZZ"})
    p = payload_data(r)
    check(bool(r.get("isError")) and p.get("errorCode") == "BUTTON_NOT_FOUND",
          "runtime.ui_click reports unknown button cleanly")

    r = c.call_tool("runtime", {"action": "widget_render", "path": "/Game/UI/WBP_ZZZ"})
    p = payload_data(r)
    check(bool(r.get("isError")) and p.get("errorCode") in ("RHI_UNAVAILABLE", "ASSET_NOT_FOUND"),
          "runtime.widget_render refuses cleanly (no asset / nullrhi)")

    r = c.call_tool("runtime", {"action": "text_overflow_audit", "path": "/Game/Nope/WBP_ZZZ"})
    p = payload_data(r)
    check(bool(r.get("isError")) and p.get("errorCode") in ("ASSET_NOT_FOUND", "NO_LEVEL"),
          "runtime.text_overflow_audit reports unknown widget")

    # savegame lifecycle in a throwaway slot created from the plugin test class.
    # Unique name so the "created" path is exercised on repeated runs.
    slot = f"McpRuntimeTestSlot_{int(time.time())}"
    r = c.call_tool("runtime", {"action": "savegame_set", "slot": slot,
                                "class": "/Script/McpAutomationBridge.McpRuntimeTestSaveGame",
                                "values": {"Level": 7, "Label": "hello", "bCompleted": True}})
    p = payload_data(r)
    check(not r.get("isError") and p.get("created") is True and p.get("values", {}).get("Level") == 7,
          "runtime.savegame_set creates a slot and verifies readback")

    r = c.call_tool("runtime", {"action": "savegame_get", "slot": slot})
    p = payload_data(r)
    check(not r.get("isError") and p.get("values", {}).get("Label") == "hello",
          "runtime.savegame_get reads the slot fields back")

    r = c.call_tool("runtime", {"action": "savegame_set", "slot": slot, "values": {"Level": 42}})
    p = payload_data(r)
    check(not r.get("isError") and p.get("values", {}).get("Level") == 42 and p.get("values", {}).get("Label") == "hello",
          "runtime.savegame_set updates one field and keeps the rest")

    r = c.call_tool("runtime", {"action": "savegame_set", "slot": slot, "values": {"NoSuchField_ZZZ": 1}})
    p = payload_data(r)
    check(bool(r.get("isError")) and p.get("errorCode") == "INVALID_VALUES",
          "runtime.savegame_set rejects an unknown UPROPERTY without writing")

    # image_compare: a screenshot against itself is identical.
    shot = data.get("path")
    if shot and pathlib.Path(shot).exists():
        r = c.call_tool("runtime", {"action": "image_compare", "a": shot, "b": shot})
        p = payload_data(r)
        check(not r.get("isError") and p.get("identical") is True,
              "runtime.image_compare reports identical for the same PNG")

    if args.with_pie:
        r = c.call_tool("runtime", {"action": "pie_start", "players": 1})
        check(not r.get("isError"), "runtime.pie_start requests a PIE session")
        state = {}
        for _ in range(30):
            time.sleep(1)
            r = c.call_tool("runtime", {"action": "pie_state"})
            state = payload_data(r)
            if state.get("isPIE"):
                break
        check(bool(state.get("isPIE")), "runtime.pie_state reports the PIE session")

        r = c.call_tool("runtime", {"action": "pie_actors", "limit": 5})
        p = payload_data(r)
        check(not r.get("isError") and "actors" in p, "runtime.pie_actors lists PIE actors")

        r = c.call_tool("runtime", {"action": "pie_walk_to", "x": 0, "y": 0, "z": 100})
        check(not r.get("isError"), "runtime.pie_walk_to moves the pawn")

        r = c.call_tool("runtime", {"action": "pie_input", "key": "SpaceBar"})
        check(not r.get("isError"), "runtime.pie_input injects a key")

        r = c.call_tool("runtime", {"action": "pie_stop"})
        check(not r.get("isError"), "runtime.pie_stop ends the PIE session")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
