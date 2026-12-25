---
name: possess-tool-map
description: Find the right Possess MCP tool/action for an Unreal task (Blueprint, actor, asset, level, runtime, build) using find_tools and describe_tool instead of guessing names. Use when the user asks what tools are available or how to perform an editor operation.
---

# Possess tool map

The Possess bridge exposes 22 canonical tool families plus 2 extension families
(runtime, manage_code) and 4 discovery meta tools. Do not guess action names:
search the catalog, describe the action, then call it.

## Steps

1. **Search**: `find_tools { "query": "<task keywords>", "limit": 10 }` returns
   matching `(tool, action)` pairs with category, description, and annotations.
2. **Describe**: `describe_tool { "name": "<tool>.<action>" }` shows the params,
   required set, constraints (enum/min/max/nameLike), and policy verdict.
3. **Call**: `call_tool { "name": "<tool>.<action>", "arguments": { ... } }`
   (equivalent to `tools/call` with the action in arguments).
4. **Modes**: `tools/list?tools=core` lists the core families plus the 4 meta
   tools and any session-enabled extension families; `?tools=compact` trims schemas;
   `?tools=ext` lists extension families only. `enable_toolset` adds a domain to the
   current session.
5. **Batch**: `system_control.batch { calls: [...], atomic: true }` runs up to 64
   small calls in one undo transaction (any failure rolls back all mutations).

## Verify

- `find_tools` returns a `matches` array containing the expected tool/action.
- `describe_tool` lists the exact required params before you call.
