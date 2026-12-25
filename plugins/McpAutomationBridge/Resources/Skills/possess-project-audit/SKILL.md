---
name: possess-project-audit
description: Audit an Unreal project's content and runtime state with Possess MCP tools: actor counts, class distribution, missing references, and settings. Use when asked for a project health check or overview.
---

# Project audit

## Steps

1. **Catalog**: `find_tools` and `describe_tool` to confirm available actions.
2. **World**: `runtime.world_audit` (actor total, lights, cameras, pawns,
   top classes) and `inspect` action `runtime_report` for full actor details.
3. **Assets**: `manage_asset` query actions (`search_assets`, `get_asset_properties`) for
   content inventory; `manage_level` for map and world partition details.
4. **UI**: `runtime.ui_state` confirms Slate focus/modal state when auditing the
   editor session.
5. **Settings**: `system_control` `get_project_settings` and `set_cvar` for
   runtime configuration (set_cvar reads the current value when value is omitted).
6. **Policy**: `describe_tool` includes `policyVerdict`; check it under
   `MCP_READONLY=1` / disabled domains.

## Verify

- Report the collected numbers (`actors`, `lights`, `topClasses`) and any
  `isError` responses rather than claiming success.
