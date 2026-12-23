# Benchmarks and verification record

Measured on DGX Spark (GB10, aarch64, Ubuntu 24.04.5, UE 5.8.4 dgx-spark-arm64).

## tools/list payload sizes (port 3123, live editor)

| mode | tools | bytes |
|---|---|---|
| all (default, 22 canonical) | 22 | 236491 |
| core (+ 4 meta tools) | 11 | 81004 |
| compact (+ 4 meta tools) | 26 | 27131 |

`?tools=core` cuts the payload ~66%; `compact` ~89%.

## Automation tests (headless `-nullrhi`)

- `Mcp.Automation.Bootstrap`: 1 test — PASS
- `Mcp.Contract.*`: 4 tests (Catalog, Policy, Result, SchemaConstraints) — PASS
- `Mcp.Middleware.*`: 3 tests (PipelineOrdering, PipelineShortCircuit, ActivityLog) — PASS

## Offline suite (`python3 tests/py/run_all.py`)

- param reconciliation: PASS (1330 declared, 1133 payload-read, allowlist 34)
- action-decl lint: PASS (1036 decls)
- silent-success lint: PASS (48/59 converted, 11 allowlisted)
- docs reference: PASS (34 living docs)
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

## WS-5 middleware + restart + GUI verification (2026-12-23)

- Preconditions live: intRange (`run_tests.maxTests=9999`), double-slash
  (`/Game//Bad`), nameLike (1000 chars), null required (`actorName: null`) all
  refused with `PRECONDITION_FAILED` + structured reason.
- Readback live: `set_cvar`, `spawn`, `set_transform`, `set_visibility`
  return `readback: {checked: true, ok: true}`.
- Code-exec: default `execute_python` runs; `MCP_ALLOW_CODE_EXEC=0` refuses
  with `POLICY_REFUSED` / `policyVerdict: code_execution_disabled`.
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
