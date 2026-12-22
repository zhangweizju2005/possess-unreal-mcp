---
name: possess-skill-builder
description: Author a new Agent Skill for the Possess MCP bridge (SKILL.md under Resources/Skills/<name>). Use when the user wants to encode a reusable Unreal workflow for AI agents.
---

# Skill builder

A skill is a directory `Resources/Skills/<skill-name>/SKILL.md` with YAML
frontmatter (`name`, `description`) followed by numbered steps and a verify
section. The bridge serves skills as MCP prompts (`prompts/list` / `prompts/get`)
and resources (`possess://skills/<name>`).

## Steps

1. Pick a kebab-case name starting with `possess-` that reflects the workflow.
2. Write the frontmatter: `name` matches the directory; `description` states
   when the skill applies (trigger words included).
3. Write **Steps** naming concrete actions and params, using `find_tools` and
   `describe_tool` first.
4. Write **Verify** with observable checks (returned fields, `isError` false).
5. Add `template.md` if the skill scaffolds files.
6. Rebuild and confirm `prompts/list` and `resources/list` include the skill.
