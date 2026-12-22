# Skills served by the Possess MCP bridge

Skills live in `plugins/McpAutomationBridge/Resources/Skills/<name>/SKILL.md`
(YAML frontmatter `name`/`description` + Steps + Verify). At editor startup
`McpSkillsPrompts::Register` registers a provider with `FMcpResourceRegistry`,
which exposes each skill as:

- MCP prompt: `prompts/list` returns `{name, title, description}`;
  `prompts/get {name}` returns a user message containing the skill body.
- MCP resource: `resources/list`/`resources/read` for
  `possess://skills/<name>/SKILL.md` (raw markdown including frontmatter) and
  `possess://skills/<name>`.
- Built-in `possess://guide` documents the discovery flow and tool modes.

Shipped skills (adapted from UEAgent's skill set to Possess tool names):

| skill | purpose |
|---|---|
| `possess-tool-map` | find/describe/call tools; modes; batch |
| `possess-blueprint-actor` | create a Blueprint actor: asset, components, graph, compile, place |
| `possess-level-lighting` | lighting setup and verification (screenshot luminance) |
| `possess-project-audit` | world/asset/settings audit summary |
| `possess-skill-builder` | author a new `Resources/Skills/<name>/SKILL.md` |

To add a skill: create the directory + `SKILL.md` with matching frontmatter
`name`, restart the editor, and confirm `prompts/list` shows it.
