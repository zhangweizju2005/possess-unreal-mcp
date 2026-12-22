#!/usr/bin/env python3
"""Static checks for the WS-6 manage_code (git revision) tool family.

Verifies the tool surface and path allowlist rules exist in source; does not
require an editor. The live end-to-end loop (checkpoint → edit → diff → run_ubt
→ commit → restore) is exercised manually and by tests/mcp/test_protocol.py's
sibling runtime checks.
"""

from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/Extensions/McpCodeRevisionTools.cpp"
MODULE = ROOT / "plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/McpAutomationBridgeModule.cpp"


def check(name: str, cond: bool) -> bool:
    print(("PASS  " if cond else "FAIL  ") + name)
    return cond


def main() -> int:
    ok = True
    text = SRC.read_text(encoding="utf-8") if SRC.exists() else ""
    ok &= check("McpCodeRevisionTools.cpp exists", SRC.exists())
    for action in ("status", "diff", "log", "checkpoint", "restore", "export_patch",
                   "apply_patch", "commit", "run_ubt", "get_build_status",
                   "editor_restart", "wait_editor_ready"):
        ok &= check(f"manage_code action registered: {action}", f'Register(TEXT("{action}")' in text)

    ok &= check("path allowlist rejects Intermediate/Binaries/Saved", "Intermediate/" in text and "Binaries/" in text and "Saved/" in text)
    ok &= check("allowlist accepts Source/Config/Plugins-Source", 'Norm.StartsWith(TEXT("Source/"))' in text and 'TEXT("Config/")' in text)
    ok &= check("checkpoint uses refs/possess/checkpoints", "refs/possess/checkpoints" in text)
    ok &= check("UBT diagnostics parse Clang and MSVC forms", "error:" in text and "ParseDiagnostics" in text)
    ok &= check("run_ubt injects Linux ARM64 toolchain env", "LINUX_MULTIARCH_ROOT" in text and "DOTNET_ROOT" in text)
    ok &= check("module registers manage_code tools", "McpCodeRevisionTools::RegisterAll()" in MODULE.read_text(encoding="utf-8") if MODULE.exists() else False)
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
