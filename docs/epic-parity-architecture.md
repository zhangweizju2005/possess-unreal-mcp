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
| L2 Middleware | `MCP/Middleware` | `McpDispatchPipeline` with stages Policy(100) / Pie(200) / Precondition(300) / Transaction(400) / Execute(500) / Readback(600) / Image(700) / Activity(800) |
| L3 Discovery | transport meta tools | `find_tools`, `describe_tool`, `call_tool`, `enable_toolset`; `?tools=core|all|compact` |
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

## Git + UBT + restart loop (`manage_code`)

| action | notes |
|---|---|
| `status` / `diff` / `log` | git read-only over the project root (`MCP_CODE_ROOT` overrides for tests) |
| `checkpoint` / `restore` | `refs/possess/checkpoints/<label>` refs |
| `export_patch` / `apply_patch` | unified diffs in `Saved/McpPatches`; `git apply --check` before apply |
| `commit` | stages allowlisted paths (`Source`, `Config`, `Plugins/*/Source`) |
| `run_ubt` | runs UBT with the Linux ARM64 toolchain env injected, parses Clang + MSVC diagnostics into `{file,line,column,severity,message}` |
| `get_build_status` | last build status/exitCode/logPath |
| `editor_restart` | schedules editor exit + detached relaunch (2s delay) |
| `wait_editor_ready` | confirms reachability |

Path allowlist refuses `..`, absolute paths, `Intermediate/`, `Binaries/`,
`Saved/`, `.git/`; allowed prefixes are `Source/`, `Config/`, `*/Source/`.

## Live Coding on Linux

`WITH_LIVE_CODING == 0` on Linux. The replacement is the `manage_code` loop:
`checkpoint` → edit → `diff` → `run_ubt` (diagnostics) → `editor_restart` →
verify via MCP; rollback with `restore`. Header/`UCLASS`/`Build.cs` changes need
a full UBT build + restart (no hot-patch path is attempted).
