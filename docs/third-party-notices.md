# Third-party notices

This repository's Epic parity integration borrows design patterns and API
shapes from two MIT-licensed community projects. No source files were copied
verbatim; the implementations in `plugins/McpAutomationBridge` are written
against the Possess contract kernel and JsonFn adapter.

## Enginewright (`enginewright-unreal-mcp`)

- Upstream: https://github.com/shanyup/enginewright-unreal-mcp
- License: MIT (Copyright (c) 2026 Shanyup Studios)
- Referenced areas: runtime verification tools (PIE/game run/perf/image/UI),
  widget rendering and text audit measurement approach, level audit, savegame
  read/write with readback, batch atomicity, and type/constraint validation.

## UEAgent (`UEAgent`)

- Upstream: https://github.com/CarlxsMG/UEAgent
- License: MIT (Copyright (c) 2026 CarlxsMG)
- Referenced areas: `?tools` discovery modes and meta tools, tool policy,
  prompts/resources/skills layout, precondition/readback framework, and
  contract-vector test format.

Both projects remain under their respective MIT licenses. Their copyright and
permission notices apply to any derived portions; see the upstream `LICENSE`
files for the full text.
