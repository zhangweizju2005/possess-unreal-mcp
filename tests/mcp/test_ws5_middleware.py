#!/usr/bin/env python3
"""WS-5 middleware live tests: preconditions, readback, code-exec gating.

Requires a running editor with the bridge enabled.

Sections (each runs when its expectation holds):
  - precondition refusals: intRange (run_tests.maxTests=9999), double-slash
    content path, nameLike length > 960, required param null
  - readback: set_cvar succeeds with readback.ok=true; set_transform and
    set_visibility on a spawned test actor return readback.ok=true;
    spawn returns readback.ok=true
  - code-exec: denied by default; --expect-codeexec-denied asserts the refusal
    (POLICY_REFUSED / code_execution_disabled), --expect-codeexec-allowed
    asserts success and requires the editor to be started with
    MCP_ALLOW_CODE_EXEC=1.
  - hardening: run_ubt rejects unsafe target tokens and apply_patch rejects a
    patch path outside the project/Saved roots.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "mcp"))

from mcp_client import DEFAULT_URL, McpClient, parse_tool_payload  # noqa: E402


def payload_data(env):
    """Merge the envelope's errorCode/policyVerdict with the data payload.

    Precondition refusals put the reason fields in data while errorCode and
    policyVerdict live on the structuredContent envelope itself.
    """
    if isinstance(env, dict):
        d = env.get("data") if isinstance(env.get("data"), dict) else {}
        merged = dict(d)
        for key in ("errorCode", "policyVerdict"):
            if key in env and key not in merged:
                merged[key] = env[key]
        return merged
    return {}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--expect-codeexec-denied", action="store_true")
    ap.add_argument("--expect-codeexec-allowed", action="store_true")
    args = ap.parse_args()

    ok = True
    def check(cond, name):
        nonlocal ok
        print(("PASS  " if cond else "FAIL  ") + name)
        if not cond:
            ok = False

    c = McpClient(args.url)
    c.initialize(client_name="ws5-middleware")

    def call(tool, arguments, timeout=120):
        r = c.call_tool(tool, arguments, timeout=timeout)
        return r

    # --- preconditions: intRange ---
    r = call("system_control", {"action": "run_tests", "maxTests": 9999})
    env = parse_tool_payload(r)
    d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "PRECONDITION_FAILED" and d.get("reason") == "integer_out_of_range",
          "precondition intRange refuses maxTests=9999")

    # --- preconditions: double-slash content path ---
    r = call("manage_asset", {"action": "create_material", "name": "M_Ws5Probe", "path": "/Game//Bad"})
    env = parse_tool_payload(r)
    d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "PRECONDITION_FAILED" and d.get("reason") == "double_slash_path",
          "precondition double_slash_path refuses /Game//Bad")

    # --- preconditions: nameLike length ---
    r = call("manage_asset", {"action": "create_material", "name": "A" * 1000, "path": "/Game/Materials"})
    env = parse_tool_payload(r)
    d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "PRECONDITION_FAILED" and d.get("reason") == "name_too_long",
          "precondition nameLike refuses 1000-char name")

    # --- preconditions: null required param ---
    r = call("control_actor", {"action": "set_transform", "actorName": None})
    env = parse_tool_payload(r)
    d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "PRECONDITION_FAILED" and d.get("reason") == "null_required_param",
          "precondition null refuses required actorName=null")

    # --- readback: set_cvar ---
    r = call("system_control", {"action": "set_cvar", "key": "r.ScreenPercentage", "value": "85"})
    env = parse_tool_payload(r)
    d = payload_data(env)
    rb = d.get("readback", {}) if isinstance(d, dict) else {}
    check(not r.get("isError") and rb.get("checked") == True and rb.get("ok") == True,
          "readback attaches checked/ok for set_cvar")

    # --- readback: actor lifecycle ---
    actor = "WS5_ReadbackActor"
    r = call("control_actor", {"action": "spawn", "className": "StaticMeshActor", "actorName": actor,
                               "location": {"x": 100, "y": 200, "z": 300}})
    env = parse_tool_payload(r); d = payload_data(env)
    rb = d.get("readback", {}) if isinstance(d, dict) else {}
    check(not r.get("isError") and rb.get("ok") == True, "spawn returns readback.ok=true")

    r = call("control_actor", {"action": "set_transform", "actorName": actor,
                               "location": {"x": 400, "y": 500, "z": 600}})
    env = parse_tool_payload(r); d = payload_data(env)
    rb = d.get("readback", {}) if isinstance(d, dict) else {}
    check(not r.get("isError") and rb.get("ok") == True, "set_transform returns readback.ok=true")

    r = call("control_actor", {"action": "set_visibility", "actorName": actor, "visible": False})
    env = parse_tool_payload(r); d = payload_data(env)
    rb = d.get("readback", {}) if isinstance(d, dict) else {}
    check(not r.get("isError") and rb.get("ok") == True, "set_visibility returns readback.ok=true")

    call("control_actor", {"action": "delete", "actorName": actor})

    # --- hardening: unsafe build token / out-of-root patch path ---
    r = call("manage_code", {"action": "run_ubt", "target": "Bad/Target"})
    env = parse_tool_payload(r); d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "INVALID_ARGUMENT",
          "run_ubt rejects an unsafe target token")

    r = call("manage_code", {"action": "apply_patch", "path": "/etc/hostname"})
    env = parse_tool_payload(r); d = payload_data(env)
    check(bool(r.get("isError")) and d.get("errorCode") == "PATH_NOT_ALLOWED",
          "apply_patch rejects a path outside the project/Saved roots")

    # --- code-exec gating ---
    if args.expect_codeexec_denied:
        r = call("system_control", {"action": "execute_python", "code": "print(123)"})
        env = parse_tool_payload(r); d = payload_data(env)
        check(bool(r.get("isError")) and d.get("errorCode") == "POLICY_REFUSED" and
              d.get("policyVerdict") == "code_execution_disabled",
              "execute_python refused under MCP_ALLOW_CODE_EXEC=0")
    if args.expect_codeexec_allowed:
        r = call("system_control", {"action": "execute_python", "code": "print('ws5-ok')"})
        env = parse_tool_payload(r); d = payload_data(env)
        check(not r.get("isError") and "ws5-ok" in json.dumps(d),
              "execute_python allowed with default policy")

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
