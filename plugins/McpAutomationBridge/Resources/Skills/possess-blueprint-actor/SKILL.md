---
name: possess-blueprint-actor
description: Build a Blueprint actor in Unreal (asset, components, event graph, compile, place in level) with Possess MCP tools. Use when the user asks for a new actor Blueprint such as a door, pickup, trigger, or turret.
---

# Blueprint actor

Builds an actor Blueprint from a description: the asset, components, the event
graph, a clean compile, and one instance placed in the level.

## Steps

1. **Plan** components (mesh, collision, lights) and logic (events -> actions).
   Name the Blueprint `BP_<Thing>`; pick a folder like `/Game/Blueprints`.
2. **Create**: `manage_blueprint` action `create_blueprint` with `name`,
   `parent_class` (`Actor`), and `path`. The action is transactional.
3. **Components**: `manage_blueprint` action `add_component` for each component
   (`component_type` e.g. `StaticMesh`, `Box`, `Sphere`, `PointLight`, plus
   `component_name`, optional `location`/`rotation`/`scale`).
4. **Graph**: author nodes/pins with the Blueprint graph actions
   (`add_node`, `connect_nodes`, `set_pin_default`, or `write_graph_dsl`/`read_graph_dsl`).
   Read the graph first with `read_graph_dsl` instead of guessing pin names.
5. **Compile**: `manage_blueprint` action `compile_blueprint` (or
   `inspect` actions to read errors); fix until it reports success with no errors.
6. **Place**: `control_actor` action `spawn_blueprint` with the asset path and a
   location in view of the camera.

## Verify

- `compile_blueprint` succeeds with no errors.
- `inspect` (`runtime_report` / `get_blueprint_details`) confirms the placed actor
  exists with the expected components.
