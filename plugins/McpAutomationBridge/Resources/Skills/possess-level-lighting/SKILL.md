---
name: possess-level-lighting
description: Set up and verify lighting in an Unreal level with Possess MCP tools (lights, sky, exposure, lighting build check). Use when the user asks to light a level or fix exposure/dark scenes.
---

# Level lighting

## Steps

1. **Inspect** the existing level: `inspect` action `runtime_report` or
   `manage_level` action `validate_level` (actor counts) plus `runtime.world_audit` for lights/cameras.
2. **Place lights**: `control_actor` action `spawn` with `StaticMeshActor`-style
   types or `build_environment` light actions; set transforms with `set_transform`.
3. **Sky / atmosphere**: `build_environment` sky/atmosphere/fog actions and
   directional light rotation via `control_actor` `set_transform`.
4. **Exposure**: `control_actor` / `manage_asset` property setters for post-process
   volume exposure (use `get_asset_properties` first to avoid blind writes).
5. **Build**: trigger lighting build actions; wait for completion before capture.

## Verify

- `runtime.world_audit` reports `lights > 0` and the expected camera count.
- `runtime.screenshot` + `runtime.image_stats` reports a non-zero `meanLuminance`
  (run in a GUI editor; -nullrhi captures black).
