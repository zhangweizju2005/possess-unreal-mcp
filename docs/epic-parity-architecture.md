# Epic parity integration — architecture and usage

This document describes the implemented state of the `feat/epic-parity-integration`
branch (see `docs/epic-parity-integration-plan.md` for the plan). The Possess
plugin remains the backbone: `McpToolSchema` is the pure contract kernel and
`McpAutomationBridge` is the editor-side adapter/executor.

## Layers

| Layer | Module | What it provides |
|---|---|---|
| L0 Transport | `McpNativeTransport` | Pull-only HTTP `/mcp`: protocol negotiation (`2025-03-26`/`2025-06-18`/`2025-11-25`), session state, `prompts/*` and `resources/*`, image content blocks, meta-tool short-circuit |
| L1 Contract kernel | `McpToolSchema` | schema constraints + derived decls (`McpDeriveDecl`), `McpToolCatalog`, `McpToolPolicy`, `FMcpResult`/`FMcpImageBlock`, `McpResourceRegistry` |
| L2 Middleware | `MCP/Middleware` | `McpDispatchPipeline` with stages Policy(100) / Pie(200) / Precondition(300) / Transaction(400) / Execute(500) / Image(700) / Activity(800), plus Readback hooks (350 snapshot, 450 verify before the transaction commits) |
| L3 Discovery | transport meta tools | `find_tools`, `describe_tool`, `call_tool`, `enable_toolset` (validated domains; packs expand to domains incl. built-ins `play`, `actors`, `levels`, `assets`, `blueprint_authoring`, `data_tables`, `code`, `inspection`); `?tools=core|all|compact|ext` |
| L4 Tool families | `MCP/Extensions` | `runtime.*` verification tools (WS-4), `manage_code.*` git/build tools (WS-6) via `McpJsonFnRegistry::RegisterJsonFnTool` |
| L5 Skills | `Resources/Skills/*/SKILL.md` | served as MCP prompts (`prompts/list`/`get`) and resources (`possess://skills/<name>[/SKILL.md]`), plus built-in `possess://guide` |
| L6 Tests | `tests/` | offline Python mirrors of the schema/docs lints, MCP smoke, protocol and runtime checks |

## Schema constraints

`FMcpSchemaBuilder` writes JSON Schema keywords that `McpDeriveDecl` reads back
into `FMcpParamDecl` (single source):

```cpp
B.String(TEXT("targetName"), TEXT("..."))
 .NameLike()              // x-mcp-nameLike + maxLength 960
 .MaxLength(64)
 .AliasOf(TEXT("actorName"));
B.String(TEXT("mode"), TEXT("...")).Enum({TEXT("spawn"), TEXT("delete")});
B.Integer(TEXT("count"), TEXT("...")).IntRange(1, 100);
B.Number(TEXT("vector"), TEXT("...")).VectorShape(EMcpVectorShape::Vector);
B.String(TEXT("label"), TEXT("...")).Default(TEXT("x")).Minimum(0).Maximum(1);
```

Derived decls carry `EnumValues`, `Minimum/Maximum`, `MaxLength`, `bNameLike`,
`VectorShape`, `IntRange`, `AliasOf`, `DefaultJson`, plus action annotations
(`Domain`, `bCore`, `bMutating`, `bTransactional`, `bReadOnly`, `bCodeExec`,
`bObserves`).

## Policy

Environment variables (evaluated on `FMcpToolPolicy::Rebuild`, overridable in
process via `SetRuntimePolicy`):

- `MCP_READONLY=1` refuses mutating actions (`POLICY_REFUSED`, verdict `read_only`).
- `MCP_DISABLE_DOMAINS=domain1,domain2` refuses those domains/tools.
- `MCP_DISABLE_TOOLS=tool,tool.action` refuses specific tools or actions.
- `MCP_ALLOW_CODE_EXEC=0` refuses `EMcpCallFlags::CodeExec` actions.

Refusals are structured envelopes `{success:false, errorCode:"POLICY_REFUSED",
policyVerdict, tool, action, message}` and are returned as `isError:true`
tool results. The transport applies policy before validation/dispatch; the
pipeline's Policy stage is the safety net (e.g. inside batch items).

## Middleware pipeline

`ProcessAutomationRequest` wraps the terminal `FMcpCall::Execute` call in
`FMcpDispatchPipeline::Run`:

- **Policy(100)** — `FMcpToolPolicy::Evaluate`.
- **PieSafety(200)** — refuses mutating asset/class edits (compile/save/create)
  while PIE is active unless `force:true`.
- **Transaction(400)** — before/after hooks open one undo step
  (`Possess: Tool.Action`) for mutating transactional calls, cancelled on
  failure; batch sub-calls are skipped (batch owns its transaction).
- **Execute(500)** — the terminal executor.
- **Activity(800)** — bounded ring (200 entries) recorded for every run.

`system_control.batch` accepts `atomic:true`: all items run inside one
transaction; on any failure the transaction is cancelled (rollback) and not
saved.

## Preconditions (WS-5a)

`McpPreconditionStage` (stage order 300) checks constraints declared on
`FMcpParamDecl`, so rules come from the same schema fragment as the published
schema:

- `intRange` — numeric value within `[IntRangeMin, IntRangeMax]`
  (e.g. `run_tests.maxTests`, `get_log.count`, `set_scalability.level`).
- `nameLike` — name/path length at most `MaxLength` (default 960 = `NAME_SIZE
  - 64`), and path + name + 160-char margin must stay under `NAME_SIZE` (1024).
- `vectorShape` — `Vector`/`Vector2D` arrays need the right arity of finite
  numbers; `Rotator` also accepts an object of pitch/yaw/roll numbers; unknown
  members or wrong shapes are refused (handlers would read them as zero).
- `double_slash_path` — any content path containing `//` (e.g. `/Game//Bad`).
- `null` — a required param sent as JSON `null` is refused; null optional
  fields are stripped from the payload so handlers treat them as absent.

Refusals return `errorCode: PRECONDITION_FAILED` with data
`{reason, param, value, expected}`.

## Readback (WS-5b)

`FMcpReadbackRegistry` maps `tool.action` to `{Before, Verify}` probes. The
pipeline reads a pre-state (hook order 350), runs the executor, then verifies
the post-state in an after hook at order 450. After hooks run in reverse order,
so the readback runs before the Transaction hook (400) commits or cancels:

- On pass, the response data gets `readback: {checked: true, ok: true}`.
- On mismatch, the captured response is turned into a failure with
  `errorCode: READBACK_MISMATCH`, `readback.ok: false`, and the detail message
  (silent success becomes an error). The Transaction hook then cancels the undo
  scope, so UObject-backed changes (actor transform/visibility/spawn) are rolled
  back. Console-variable and ini writes are not part of the undo transaction;
  for those the mismatch is reported but not reverted.
- Built-in checks: `system_control.set_cvar`, `control_actor.set_transform`,
  `control_actor.set_visibility`, `control_actor.spawn`,
  `system_control.set_project_setting`. Extensions register via
  `FMcpReadbackRegistry::Get().RegisterCheck`.

## Contract selftest (`system_control.contract_selftest`)

A read-only, in-editor contract check (mirrors `tests/contracts/vectors/*.json`
offline): policy defaults, catalog coverage (22 canonical tools + all runtime
actions), precondition refusal vectors, and built-in readback checks. Returns
`{passed, failed, total, ok, checks[]}`; optional `includeDecls:true` adds a
compact per-action decl table.

## Code execution gating

`system_control.execute_python` carries `EMcpCallFlags::CodeExec`:
- Code execution is denied by default; `MCP_ALLOW_CODE_EXEC=1` opts in.
  When denied the call returns `POLICY_REFUSED`
  (`policyVerdict: code_execution_disabled`).
- Under PIE the PieSafety stage refuses Python code that would compile/save
  assets (`compile_blueprint`, `save_loaded_asset`, `save_packages`, ...)
  unless `force:true`; reading the live world during PIE stays allowed.

## JsonFn tools

`McpJsonFnRegistry::RegisterJsonFnTool` (and `...Ctx` variant) registers a
function-style action without touching the central `McpCalls.h` hub. The
schema is declared as a JSON object (`FMcpSchemaBuilder::Build`); the decl is
derived from it (`McpDeriveDeclFromSchema`), so validation matches the
published schema. Functions return `FMcpResult` (Ok/Error + optional image
blocks). Image blocks ride `data._mcpImages` to the transport, which lifts them
into MCP `image` content blocks and strips the internal key.

## Runtime verification tools (`runtime`)

| action | notes |
|---|---|
| `pie_state` | PIE status, play world name, actor count |
| `pie_start` / `pie_stop` | request PIE session start/stop (transactions off) |
| `world_audit` | editor world actor/light/camera/pawn/static-mesh counts + top classes |
| `ui_state` | Slate keyboard-focused widget type, modal/active-window state |
| `screenshot` | captures PIE viewport (`game`) or active window (`window`/`auto`) to PNG; returns MCP image block + width/height/bytes/path (saved under `Saved/McpScreenshots`) |
| `image_stats` | decodes a PNG (path or last screenshot) → mean R/G/B/luminance/saturation + 16-bucket histogram |
| `pie_actors` / `pie_input` / `pie_travel` / `pie_walk_to` | PIE actor list, simulated key via `FInputKeyEventArgs::CreateSimulated`, level travel via `OpenLevel`, pawn teleport (x/y/z required) |
| `game_run` / `game_run_status` | detached `-game` process with token-validated args; status includes process liveness + log `logSaysReady`/`logSaysExited` markers |
| `perf_capture` / `perf_scene` / `perf_gpu_profile` | memory + frame stats, actor/ticking-component census, allowlisted profile/stat console commands |
| `ui_click` / `ui_key` | UMG button click by name/label/tooltip (`event` broadcast or Slate `SimulateClick`); Slate key event with optional focus transfer |
| `ui_input_audit` | legacy `UInputSettings` action/axis mapping summary + key conflict detection |
| `widget_render` | render a Widget Blueprint / UserWidget class to PNG (needs a real RHI; cleanly refuses under `-nullrhi`) |
| `text_overflow_audit` | measure TextBlocks with `FSlateFontMeasure` against slot width; wrapping/ScaleBox aware |
| `savegame_get` / `savegame_set` | list/read slots; write UPROPERTY values via reflection with scratch-instance validation and disk readback; refused during PIE |
| `level_audit` | hidden actors, idle static-mesh actors, placeholder/kit meshes (read-only) |
| `image_compare` | per-pixel PNG difference (mean/max, % over tolerance, optional diff PNG) |

## Git + UBT + restart loop (`manage_code`)

| action | notes |
|---|---|
| `status` / `diff` / `log` | git read-only over the project root (`MCP_CODE_ROOT` overrides for tests) |
| `checkpoint` / `restore` | `refs/possess/checkpoints/<label>` refs |
| `export_patch` / `apply_patch` | unified diffs in `Saved/McpPatches`; `git apply --check` before apply |
| `commit` | stages allowlisted paths (`Source`, `Config`, `Plugins/*/Source`) |
| `run_ubt` | runs UBT with the Linux ARM64 toolchain env injected, parses Clang + MSVC diagnostics into `{file,line,column,severity,message}` |
| `get_build_status` | last build status/exitCode/logPath |
| `editor_restart` | saves dirty packages, writes a `Saved/McpRestart/relaunch.sh` watcher, exits in 2s, watcher relaunches after the pid exits (reusing `-nullrhi` flags for headless editors) |
| `wait_editor_ready` | confirms reachability |

Path allowlist refuses `..`, absolute paths, `Intermediate/`, `Binaries/`,
`Saved/`, `.git/`; allowed prefixes are `Source/`, `Config/`, `*/Source/`.

## Live Coding on Linux

`WITH_LIVE_CODING == 0` on Linux. The replacement is the `manage_code` loop:
`checkpoint` → edit → `diff` → `run_ubt` (diagnostics) → `editor_restart` →
verify via MCP; rollback with `restore`. Header/`UCLASS`/`Build.cs` changes need
a full UBT build + restart (no hot-patch path is attempted).
