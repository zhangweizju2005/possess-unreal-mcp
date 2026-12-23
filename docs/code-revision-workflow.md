# `manage_code` — git-managed code revision workflow (Linux Live Coding replacement)

Linux Unreal Engine 5.8.4 builds have no Live Coding module. Use the
`manage_code` tool family for the edit → build → restart loop. All git commands
operate on the project root (override with `MCP_CODE_ROOT` for tests).

## Loop

1. **`manage_code { action: "checkpoint", label: "before-edit" }`** — points
   `refs/possess/checkpoints/before-edit` at HEAD.
2. Edit source files under `Source/`, `Config/`, or `Plugins/*/Source/`.
3. **`manage_code { action: "diff", path: "Source/MyFile.cpp" }`** — stat of the
   change. Denied paths (`Intermediate/`, `Binaries/`, `Saved/`, `..`, absolute)
   return `PATH_NOT_ALLOWED`.
4. **`manage_code { action: "run_ubt", wait: true }`** — runs UBT with the
   Linux ARM64 toolchain env and returns parsed diagnostics:
   `{status, exitCode, logPath, errorCount, warningCount, diagnostics:[{file,line,column,severity,message}]}`.
   Clang (`file:line:col: error: ...`) and MSVC (`file(line): error C####: ...`)
   formats are both parsed.
5. **`manage_code { action: "editor_restart" }`** — saves dirty packages
   (`save: true`), writes `Saved/McpRestart/relaunch.sh` + `relaunch.log`, exits
   the editor in ~2s, and the detached watcher relaunches after the old pid
   exits (reusing `-nullrhi` for headless test editors). Wait for port 3123 and
   verify with `tools/list` / `smoke_http.py`.
6. **`manage_code { action: "commit", message: "...", path: "Source/MyFile.cpp" }`**
   — stages allowlisted paths only and commits.
7. On failure: **`manage_code { action: "restore", label: "before-edit", path: ... }`**
   restores files from the checkpoint ref (working tree only).

## Diagnostics example

```json
{
  "status": "failed",
  "exitCode": 6,
  "errorCount": 1,
  "diagnostics": [
    { "file": ".../MyFile.cpp", "line": 42, "column": 10, "severity": "error",
      "message": "use of undeclared identifier 'Foo'" }
  ]
}
```

## Notes

- `editor_restart` relaunches with `-vulkan -RenderOffscreen -unattended`
  by default and logs to `/tmp/ue_restart.log`.
- `wait_editor_ready` is a reachability confirmation; the call itself proves
  the MCP endpoint is live.
- UBT runs `-WaitMutex`, so concurrent builds queue instead of failing.
- No force-push or history rewriting is ever performed by these tools.
