# Possess — a native MCP server inside Unreal Engine

**Possess your editor.** In Unreal, a controller *possesses* a pawn to take control of it;
Possess lets an AI client do the same to the editor. It's a Model Context Protocol (MCP) server
built **directly into a C++ Unreal Engine editor plugin** — AI clients (Claude Code, Cursor,
VS Code) connect over plain HTTP straight to the running editor. No Node/Python/.NET sidecar
process, no SSE: the editor itself is the server (pure request → response).

**What an AI client can do with it:**

- **Author Blueprints for real** — add/wire nodes, functions, variables, components; set CDO and
  SCS-template defaults (writes propagate to loaded instances); auto-arrange graphs.
- **Drive the editor and PIE** — spawn/possess/inspect actors, start/stop PIE, read live Behavior
  Tree and Blackboard state off a running agent while the game simulates.
- **Author content, not just tweak it** — materials (node graphs, decals), animation montages with
  AnimNotify→event wiring, Niagara systems, Enhanced Input actions/mappings, collision channels.
- **Build its own C++** — hot-patch `.cpp` changes into the running editor via Live Coding, or fire
  full UBT builds and poll structured compiler errors back.
- **Fail loudly** — typed parameters with boundary validation, strict property import, fail-in-place
  setters with applied/failed receipts. Silent no-ops are treated as bugs, and ~1,000 actions are
  certified against their schemas at boot.

Developed and dogfooded daily on **UE 5.7** while building a real action-combat game — most actions
have been exercised in anger, and the 3,500-line [TODO.md](TODO.md) is the raw bug/fix journal of that.

> **Origin note.** This began as a fork of `ChiR24/Unreal_mcp` but has fully diverged: the upstream
> TypeScript server, Node tooling, and tests are gone, and the native C++ plugin in
> [`plugins/McpAutomationBridge/`](plugins/McpAutomationBridge/) — largely rewritten since — is the
> whole product.

## How it works

```
AI client ──HTTP POST /mcp (JSON-RPC 2.0)──► McpAutomationBridge plugin (in the editor)
```

The plugin runs a raw-socket HTTP server inside the editor that speaks MCP (2025-03-26):
`initialize` / `tools/list` / `tools/call`. It exposes ~22 consolidated parent tools
(`manage_asset`, `manage_blueprint`, `inspect`, `control_actor`, `system_control`, …), each
multiplexing many `action`s that dispatch to C++ handlers.

A `tools/call` passes through three native layers (see [docs/extending-the-bridge.md](docs/extending-the-bridge.md)):

1. **Tool schema** — `Private/MCP/Tools/McpTool_<Tool>.cpp` (`FMcpSchemaBuilder`); the `action` enum is
   sourced from `Private/MCP/McpConsolidatedActionRouting.h`.
2. **Action routing** — `McpConsolidatedActionRouting.h` maps the `action` string to a handler group.
3. **Handler** — `Private/McpAutomationBridge_<Area>Handlers.cpp` does the engine work and responds.

## Install

It's a normal UE plugin. Clone this repo into your project's `Plugins/` directory (or copy just
`plugins/McpAutomationBridge` into it — UE discovers the nested `.uplugin` automatically), then
rebuild the editor. Developed and tested on **UE 5.7**; other 5.x versions are untried.

## Enable & connect

1. **Enable native MCP** in the project's `Config/DefaultGame.ini` (the settings class is
   `defaultconfig`; do **not** edit `Saved/Config/<Platform>/Game.ini` — the editor prunes it on
   restart and the bridge silently goes dark):
   ```ini
   [/Script/McpAutomationBridge.McpAutomationBridgeSettings]
   bEnableNativeMCP=True
   NativeMCPPort=3123
   ```
2. **Register the server** with your client. For Claude Code (user scope, `~/.claude.json`):
   ```json
   { "mcpServers": { "unreal-mcp": { "type": "http", "url": "http://127.0.0.1:3123/mcp" } } }
   ```
3. Open the project in UE (plugin built + running), then (re)start the client so the tools load. The
   editor status bar shows the MCP endpoint when it's live.

Tools only work while the editor is open with the plugin running. Changing a tool's `inputSchema`
reaches the client only on a fresh MCP handshake — restart the client after a rebuild that touches schemas.

## Build / iterate

- **Full rebuild** (headers, new files, `Build.cs`): close the editor, then
  `Engine/Build/BatchFiles/Build.bat <Project>Editor Win64 Development -Project=<uproject> -WaitMutex -NoUBA`
  (`-NoUBA` matters: a UBA-built binary breaks the next bullet's Live Coding hot-patching with `.voltbl` errors).
- **`.cpp`-only** changes can hot-patch a running editor via `system_control` → `live_coding_compile`
  (returns structured compiler errors on failure).
- **Builds from the bridge**: `system_control run_ubt` fires UBT detached and returns a `buildId`;
  poll `get_build_status` for progress, parsed errors, and the result.
- **Package** the plugin standalone with [`scripts/package-plugin.bat`](scripts/package-plugin.bat) /
  [`scripts/package-plugin.sh`](scripts/package-plugin.sh) (RunUAT `BuildPlugin`).

## Docs

- [docs/extending-the-bridge.md](docs/extending-the-bridge.md) — add or fix an action (the three native layers).
- [docs/handler-mapping.md](docs/handler-mapping.md) — action → handler-file/function lookup.
- [plugins/McpAutomationBridge/docs/safe-asset-saving.md](plugins/McpAutomationBridge/docs/safe-asset-saving.md) — saving assets without crashing the editor.
- [docs/Engine-API-Reference.md](docs/Engine-API-Reference.md) · [docs/native-automation-progress.md](docs/native-automation-progress.md) · [docs/Roadmap.md](docs/Roadmap.md)
- [plugins/McpAutomationBridge/AGENTS.md](plugins/McpAutomationBridge/AGENTS.md) — plugin internals / agent guide.

## License

MIT — see [LICENSE](LICENSE).

## Epic parity integration (WS-0..WS-6)

This branch adds the Epic-alignment capabilities on top of the Possess
backbone. See [docs/epic-parity-architecture.md](docs/epic-parity-architecture.md)
and [docs/epic-parity-integration-plan.md](docs/epic-parity-integration-plan.md).

- Contract kernel: schema constraints (`Enum/Minimum/Maximum/Default/Items/
  AdditionalProperties/NameLike/MaxLength/VectorShape/IntRange/AliasOf`),
  derived decls, `McpToolCatalog`, `McpToolPolicy`, `FMcpResult` + image blocks.
- Transport: protocol negotiation (`2025-03-26`/`2025-06-18`/`2025-11-25`),
  `?tools=all|core|compact|ext`, discovery meta tools (`find_tools`, `describe_tool`,
  `call_tool`, `enable_toolset` with domain validation and pack expansion),
  `prompts/*` + `resources/*`, policy gate
  (`MCP_READONLY`, `MCP_DISABLE_DOMAINS`, `MCP_DISABLE_TOOLS`, `MCP_ALLOW_CODE_EXEC`).
- Middleware: `McpDispatchPipeline` (Policy/PieSafety/Transaction + activity log),
  `system_control.batch { atomic: true }` rollback, `RegisterJsonFnTool`.
- Runtime verification (`runtime` tool family, 25 actions): PIE lifecycle
  (`pie_state/pie_start/pie_stop/pie_actors/pie_input/pie_travel/pie_walk_to`),
  audits (`world_audit/level_audit/ui_state/ui_input_audit/text_overflow_audit`),
  UI interaction (`ui_click/ui_key`), capture (`screenshot` → MCP image block,
  `image_stats`, `image_compare`, `widget_render`), savegames
  (`savegame_get/savegame_set`), standalone game runs (`game_run/game_run_status`),
  and performance (`perf_capture/perf_scene/perf_gpu_profile`).
- Skills: `Resources/Skills/*/SKILL.md` served as prompts/resources
  ([docs/skills.md](docs/skills.md)).
- Linux code-revision loop (`manage_code` tool family):
  git status/diff/log/checkpoint/restore/export_patch/apply_patch/commit,
  `run_ubt` with parsed diagnostics, `editor_restart`, `wait_editor_ready`
  ([docs/code-revision-workflow.md](docs/code-revision-workflow.md)).

Tests: `python3 tests/py/run_all.py` (offline) and
`python3 tests/py/run_all.py --with-editor` (live editor on port 3123).
