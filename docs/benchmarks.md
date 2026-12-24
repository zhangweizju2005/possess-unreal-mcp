# Benchmarks and verification record

Measured on DGX Spark (GB10, aarch64, Ubuntu 24.04.5, UE 5.8.4 dgx-spark-arm64).
Post-review closure pass: 2026-12-23 (tool counts, automation tests and live MCP suites re-verified after the P0/P1 fixes; byte sizes are the prior baseline for the unchanged default contract).
Feature parity pass: 2026-12-24 (runtime 25 actions, enable_toolset pack expansion, contract_selftest, vector suites; measured live on the rebuilt editor).

## tools/list payload sizes (port 3123, live editor)

| mode | tools | bytes |
|---|---|---|
| all (default, 22 canonical) | 22 | 236491 |
| core (7 core + 4 meta) | 11 | 81004 |
| compact (22 compact + 4 meta) | 26 | 27131 |
| ext (extension families + 4 meta) | 6 | not measured |

Counts re-verified live 2026-12-23 (`all=22`, `core=11`, `compact=26`, `ext=6`); byte sizes are the prior baseline. `?tools=core` cuts the payload ~66%; `compact` ~89%. Extension families (`runtime`, `manage_code`) appear only in `ext` or after `enable_toolset`; `find_tools` discovers them in every mode.

## Automation tests (headless `-nullrhi`)

`Automation RunTests Mcp` (2026-12-23, live editor): **52 tests, 52 Success, 0 failure**, including
`Mcp.Automation.Bootstrap`, `Mcp.Contract.*` (4), `Mcp.Middleware.*` (3),
`Mcp.Preconditions.*` (4), `Mcp.Readback.Registry` and `Mcp.Runtime.Registrations`.

## Offline suite (`python3 tests/py/run_all.py`)

- param reconciliation: PASS (1331 declared, 1134 payload-read, allowlist 34, stale 1)
- action-decl lint: PASS (1036 decls)
- silent-success lint: PASS (48/59 converted, 11 allowlisted)
- docs reference: PASS (38 living docs, 56 allowlist pins)
- contract vectors: PASS
- git revision static: PASS

## Live checks

- `tests/mcp/smoke_http.py`: 22 tools + inspect.runtime_report — PASS
- `tests/mcp/test_protocol.py`: protocol negotiation (4 versions), modes,
  find_tools/describe_tool/call_tool/enable_toolset, resources/prompts,
  read-only refusal — PASS
- `tests/runtime/test_runtime_tools.py`: pie_state, world_audit (148 actors),
  ui_state, screenshot (1854x1048 PNG, 45 KB base64, MCP image block),
  image_stats — PASS
- `manage_code`: git status/checkpoint/diff/commit/restore/log and
  `run_ubt` (incremental "Target is up to date", exit 0) against a temp git
  repo / SparkMH — PASS

## Post-review regression (2026-12-23)

- `tests/mcp/smoke_http.py`: 22 tools + `inspect.runtime_report` — PASS.
- `tests/mcp/test_protocol.py`: negotiation (4 cases), `all=22`, `core=11`,
  `compact=26`, `ext=6` (runtime/manage_code + 4 meta), meta tools,
  resources/prompts — PASS.
- `tests/schema/schema_snapshot_test.py`: published schema matches the
  22-tool golden — PASS.
- `tests/mcp/test_ws5_middleware.py --expect-codeexec-denied`: preconditions,
  readback, unsafe `run_ubt` target, out-of-root `apply_patch`, and default
  code-exec denial — 11 PASS.
- `tests/runtime/test_runtime_tools.py --with-pie` (headless `-nullrhi`):
  pie_state/world_audit/ui_state/screenshot/image_stats/perf_capture/
  perf_scene plus pie_start → pie_state(isPIE) → pie_actors → pie_walk_to →
  pie_input → pie_stop — 17 PASS.
- `runtime.game_run` headless: launched pid 803457, `game_run_status`
  reported `running` with `processAlive=true`, `logSaysExited=false`;
  the process was terminated afterwards. Its log showed it was still waiting
  on ZenServer, so "game reached a playable world" is NOT verified.
  `runtime.pie_travel` and `perf_gpu_profile` were not exercised.
- `manage_code.run_ubt {wait:false}`: returned `status=running` with a build
  id/pid; `get_build_status` then reported `succeeded`, exitCode 0,
  `finished=true`, duration ~3 s.
- `enable_toolset {domain:"runtime"}`: `tools/list?tools=core` grew from 11
  to 12 and included `runtime`.
- GUI-mode screenshot (`DISPLAY=:0`, Vulkan window): 1854x1048 PNG,
  meanLuminance 97.8, mean R/G/B 99.5/97.4/97.4, saturation 0.103;
  `test_runtime_tools.py --expect-nonblack` PASS.
- `game_run` with ZenServer installed: launched pid 75307, `game_run_status`
  reported `running` with `processAlive=true`, then `logSaysReady=true`
  (Game Engine Initialized + LoadMap complete, OpenWorld). `perf_gpu_profile`
  issued `stat gpu` successfully. `pie_travel` to OpenWorld succeeded; PIE
  actor count 119 after travel. `pie_stop` requested.

## WS-5 middleware + restart + GUI verification (2026-12-23)

- Preconditions live: intRange (`run_tests.maxTests=9999`), double-slash
  (`/Game//Bad`), nameLike (1000 chars), null required (`actorName: null`) all
  refused with `PRECONDITION_FAILED` + structured reason.
- Readback live: `set_cvar`, `spawn`, `set_transform`, `set_visibility`
  return `readback: {checked: true, ok: true}`.
- Code-exec: denied by default (`POLICY_REFUSED` / `policyVerdict:
  code_execution_disabled`); `MCP_ALLOW_CODE_EXEC=1` opts in. The earlier
  "default runs" observation predates the default change.
- `manage_code.editor_restart` E2E: old pid 265820 exited ~6s after call,
  watcher relaunched pid 266372, MCP on 3123 back ~20s after exit, smoke_http
  PASS (22 tools + inspect.runtime_report).
- GUI-mode screenshot (DISPLAY=:0, `tools/editor.sh gui`): 1854x1048 PNG
  1,507,727 bytes, `meanLuminance=97.9`, meanR/G/B 100.0/97.4/96.7,
  histogram spread across all 16 buckets; `test_runtime_tools.py
  --expect-nonblack` PASS.

## Incremental build times

- plugin-only UBT incremental build after a small source edit: ~12 s
  (`Build.sh -NoUBA -MaxParallelActions=20`).
- editor headless boot to MCP listener: ~40-50 s.

## 2026-12-24 feature parity pass (enginewright/UEAgent gaps)

- UBT incremental build: `Result: Succeeded` (~14 s).
- Boot: `Action routing validation passed (22 canonical tools, 22 routing entries, 1040 published actions each backed by exactly one FMcpCall class)`; no assertion.
- `tests/contracts/run_vectors.py --live`: PASS — 3 JSON vector suites
  (`refuse_vectors.json`, `registry_vectors.json`, `readback_vectors.json`),
  live `describe_tool` registry checks, refusal replay, and
  `system_control.contract_selftest` (11/11 checks).
- `tests/py/run_all.py --with-editor`: PASS (offline + schema snapshot + smoke +
  protocol + WS-5 middleware + runtime).
- `tests/runtime/test_runtime_tools.py` (headless): 22 PASS, covering
  `ui_input_audit`, `level_audit`, `ui_key`, `ui_click` (unknown button),
  `widget_render` (clean RHI refusal under `-nullrhi`), `text_overflow_audit`,
  `savegame_set` create/update/refusal + `savegame_get`, and `image_compare`.
- Live `savegame_set` create/update/readback verified against slot
  `McpRuntimeTestSlot` using the plugin's runtime test SaveGame class
  (`/Script/McpAutomationBridge.McpRuntimeTestSaveGame`).
- `enable_toolset`: unknown domain/pack rejected; domain+pack rejected; pack
  `play` expands to `runtime`.
- `Automation RunTests` filter `Mcp`: Possess-owned tests 14/14 PASS. (The other
  39 engine `AI.ModelContextProtocol` tests need a live HTTP server and fail
  under this `-nullrhi` run; they are not a Possess regression.)
- GUI-mode (`DISPLAY=:0`, Vulkan) verification of the new actions:
  `widget_render` on `/Game/UI/WBP_McpAuditProbe` produced a valid 1280x720
  PNG (26,152 bytes, `nonBlackPercent` 1.74; 640x360 in PIE also OK) and
  `image_stats` read it back; `text_overflow_audit` with the renderer-driven
  layout reported `LongText` overflow (`desiredWidth 1133 px` vs
  `allottedWidth 120 px`, verdict `overflow`) and `verdict: overflow`;
  `ui_key Enter` dispatched cleanly; `ui_click NoSuchButton_ZZZ` and
  in-PIE `ui_click PlayButton` returned `BUTTON_NOT_FOUND` with
  `availableButtons: []` (the probe widget is not added to the PIE viewport).
