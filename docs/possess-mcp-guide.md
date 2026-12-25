# Possess MCP — 使用指南

本文档描述 Possess 原生 MCP 服务器的完整使用方式，包括 UE 集成步骤、Agent 连接与操作、以及 Skills 系统。

## 目录

1. [概述](#概述)
2. [UE 集成](#ue-集成)
3. [Agent 连接](#agent-连接)
4. [工具使用](#工具使用)
5. [Skills 系统](#skills-系统)
6. [分阶段操作指南](#分阶段操作指南)
7. [架构说明](#架构说明)

---

## 概述

Possess 是一个原生 MCP（Model Context Protocol）服务器，直接运行在 Unreal Engine 编辑器插件中。AI 客户端（Claude Code、Cursor、VS Code）通过纯 HTTP 连接直接控制编辑器，无需 Node/Python/.NET sidecar 进程。

**核心特性：**
- 22 个 canonical 工具家族 + 2 个扩展家族（runtime、manage_code）+ 4 个元工具
- 1040+ action 声明，全部通过 schema 反向推导
- 前置校验（Precondition）+ 回读验证（Readback）+ 事务 + 策略门控
- Skills 系统：5 个内置 skill，通过 MCP prompts/resources 暴露
- Linux ARM64 完整支持（DGX Spark）

---

## UE 集成

### 1. 安装插件

将 `plugins/McpAutomationBridge` 复制到项目 `Plugins/` 目录（UE 会自动发现嵌套的 `.uplugin`），然后重新编译编辑器。

### 2. 启用原生 MCP

在项目 `Config/DefaultGame.ini` 中添加（**不要**编辑 `Saved/Config/<Platform>/Game.ini`，编辑器重启时会修剪）：

```ini
[/Script/McpAutomationBridge.McpAutomationBridgeSettings]
bEnableNativeMCP=True
NativeMCPPort=3123
bRequireCapabilityToken=False
```

### 3. 编译

**完整重建**（头文件、新文件、Build.cs 变更）：
```bash
# Linux
source tools/ubt_env.sh
ubt_build "YourProjectEditor Linux Development"

# Windows
Engine/Build/BatchFiles/Build.bat YourProjectEditor Win64 Development -Project=YourProject.uproject -WaitMutex -NoUBA
```

**.cpp-only 变更**：可通过 `system_control` → `live_coding_compile` 热补丁（仅 Windows；Linux 使用 `manage_code.run_ubt`）。

### 4. 验证

启动编辑器后，MCP 端点应监听 `http://127.0.0.1:3123/mcp`。编辑器状态栏会显示 MCP 端点地址。

---

## Agent 连接

### Claude Code

在 `~/.claude.json` 中添加：

```json
{
  "mcpServers": {
    "unreal-mcp": {
      "type": "http",
      "url": "http://127.0.0.1:3123/mcp"
    }
  }
}
```

### Cursor / VS Code

在 MCP 设置中添加 HTTP 服务器：
- URL: `http://127.0.0.1:3123/mcp`
- 类型: HTTP (Streamable)

### 连接验证

```bash
python3 tests/mcp/smoke_http.py
# 预期: initialize OK, tools/list returns 22 tools, inspect.runtime_report returned a runtime report
```

---

## 工具使用

### 发现工具

Possess 提供 4 个元工具用于工具发现：

| 元工具 | 用途 |
|---|---|
| `find_tools` | 关键词搜索 action catalog，返回匹配的 (tool, action) 对 |
| `describe_tool` | 查看单个 action 的参数、约束、注解、策略判定 |
| `call_tool` | 通过名称调用 action（等价于 tools/call） |
| `enable_toolset` | 会话级启用 domain/pack，扩展可见工具 |

### 工具模式

| 模式 | 工具数 | 说明 |
|---|---|---|
| `?tools=all`（默认） | 22 | 22 个 canonical 工具，向后兼容 |
| `?tools=core` | 11 | 7 个核心工具 + 4 个元工具 |
| `?tools=compact` | 26 | 22 个工具精简 schema（仅 action enum） + 4 个元工具 |
| `?tools=ext` | 6 | 扩展家族（runtime、manage_code）+ 4 个元工具 |

### Canonical 工具家族（22 个）

| 工具 | 说明 |
|---|---|
| `manage_asset` | 资产查询、导入、复制、重命名、移动、删除、文件夹、元数据 |
| `manage_blueprint` | Blueprint 创建、组件、变量、函数、图、编译 |
| `control_actor` | Actor 生成、变换、可见性、删除、复制 |
| `control_editor` | 编辑器控制、视口、选择、撤销 |
| `manage_level` | 关卡创建、导出、导入、验证、子关卡 |
| `build_environment` | 环境搭建（天空、大气、雾、光照） |
| `animation_physics` | 动画、物理、碰撞 |
| `system_control` | 系统控制、UBT 构建、日志、控制台变量、Python 执行、批处理 |
| `manage_sequence` | Sequencer 序列编辑 |
| `inspect` | 运行时报告、详情查询 |
| `manage_audio` | 音频资产与组件 |
| `manage_geometry` | 几何体操作 |
| `manage_effect` | 特效（Niagara、粒子） |
| `manage_gas` | Gameplay Ability System |
| `manage_character` | 角色与动画 |
| `manage_combat` | 战斗系统 |
| `manage_ai` | AI、行为树、黑板 |
| `manage_inventory` | 背包与物品 |
| `manage_interaction` | 交互组件 |
| `manage_networking` | 网络与复制 |
| `manage_input` | Enhanced Input |
| `manage_level_structure` | 关卡结构、World Partition |

### 扩展工具家族（2 个）

| 工具 | 说明 |
|---|---|
| `runtime` | PIE 状态、世界审计、UI 状态、截图、图像统计、性能、输入 |
| `manage_code` | Git 状态/差异/日志/检查点/恢复/补丁/提交、UBT 构建、编辑器重启 |

### 调用示例

```json
// 发现工具
{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"find_tools","arguments":{"query":"spawn actor","limit":5}}}

// 描述工具
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"describe_tool","arguments":{"name":"control_actor.spawn"}}}

// 调用工具
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"control_actor","arguments":{"action":"spawn","className":"StaticMeshActor","actorName":"MyActor"}}}

// 批处理（原子事务）
{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"system_control","arguments":{"action":"batch","calls":[{"tool":"control_actor","action":"spawn","arguments":{"className":"StaticMeshActor","actorName":"A"}},{"tool":"control_actor","action":"spawn","arguments":{"className":"StaticMeshActor","actorName":"B"}}],"atomic":true}}}
```

### 可靠性特性

- **前置校验（Precondition）**：参数范围、名称长度、向量形状、双斜杠路径、null 必填字段在执行前检查
- **回读验证（Readback）**：写操作后读回状态，不一致时转为 `READBACK_MISMATCH` 错误
- **事务**：每个 mutating action 自动包裹在一个 undo step 中，失败时取消
- **批处理回滚**：`atomic:true` 时，任何子调用失败回滚整个事务
- **策略门控**：`MCP_READONLY=1` 拒绝 mutating，`MCP_ALLOW_CODE_EXEC=0` 拒绝代码执行，`MCP_DISABLE_DOMAINS` 禁用域

---

## Skills 系统

### 什么是 Skill

Skill 是一个目录 `Resources/Skills/<skill-name>/SKILL.md`，包含 YAML frontmatter（`name`、`description`）和编号步骤。Possess 将 skills 作为 MCP prompts 和 resources 暴露。

### 内置 Skills（5 个）

| Skill | 用途 |
|---|---|
| `possess-tool-map` | 发现和使用 Possess 工具的指南 |
| `possess-blueprint-actor` | 构建 Blueprint Actor 的完整流程 |
| `possess-level-lighting` | 设置和验证关卡光照 |
| `possess-project-audit` | 项目健康检查与审计 |
| `possess-skill-builder` | 编写新 Skill 的指南 |

### 使用 Skill

```json
// 列出 skills
{"jsonrpc":"2.0","id":1,"method":"prompts/list"}

// 获取 skill 内容
{"jsonrpc":"2.0","id":2,"method":"prompts/get","params":{"name":"possess-blueprint-actor"}}

// 读取 skill 资源
{"jsonrpc":"2.0","id":3,"method":"resources/read","params":{"uri":"possess://skills/possess-blueprint-actor/SKILL.md"}}
```

### 编写新 Skill

1. 创建目录 `Resources/Skills/possess-<name>/`
2. 编写 `SKILL.md`，包含 YAML frontmatter 和编号步骤
3. 重新编译编辑器
4. 验证 `prompts/list` 和 `resources/list` 包含新 skill

---

## 分阶段操作指南

### 阶段 1：发现与规划

1. `find_tools { "query": "<task keywords>" }` — 搜索相关 action
2. `describe_tool { "name": "<tool>.<action>" }` — 查看参数和约束
3. `enable_toolset { "domain": "<domain>" }` — 启用需要的工具域

### 阶段 2：执行操作

1. 使用 `tools/call` 或 `call_tool` 执行 action
2. 检查响应中的 `isError`、`errorCode`、`readback.ok`
3. 对 mutating 操作，使用 `system_control.batch { atomic: true }` 包裹多步操作

### 阶段 3：验证

1. `runtime.screenshot` + `runtime.image_stats` — 视觉验证
2. `runtime.world_audit` / `runtime.pie_state` — 世界状态验证
3. `system_control.get_build_status` — 构建状态
4. `manage_code.run_ubt { wait: false }` — 异步构建，轮询 `get_build_status`

### 阶段 4：代码修订（Linux 替代 Live Coding）

1. `manage_code.checkpoint { "label": "before-change" }` — 创建检查点
2. 编辑源文件
3. `manage_code.diff` — 查看变更
4. `manage_code.run_ubt { wait: false }` — 异步构建
5. `manage_code.get_build_status` — 轮询构建结果
6. 如果构建失败：`manage_code.restore { "label": "before-change" }` — 回滚
7. 如果构建成功：`manage_code.editor_restart` — 重启编辑器
8. `tests/mcp/smoke_http.py` — 验证 MCP 重新可用

---

## 架构说明

### 分层

| 层 | 模块 | 说明 |
|---|---|---|
| L0 传输 | `McpNativeTransport` | Pull-only HTTP `/mcp`，协议协商，session 管理，prompts/resources，image blocks |
| L1 契约内核 | `McpToolSchema` | Schema 约束 + derived decls，Catalog，Policy，Result/Image |
| L2 中间件 | `MCP/Middleware` | Pipeline（Policy/Pie/Precondition/Transaction/Execute/Image/Activity）+ Readback hooks |
| L3 发现 | 元工具 | `find_tools`、`describe_tool`、`call_tool`、`enable_toolset`；`?tools=core/all/compact/ext` |
| L4 工具家族 | `MCP/Extensions` | `runtime.*`（验证）、`manage_code.*`（git/build） via `RegisterJsonFnTool` |
| L5 Skills | `Resources/Skills/*/SKILL.md` | MCP prompts + resources |
| L6 测试 | `tests/` | Python 离线/实机测试，C++ Automation 测试 |

### 环境变量

| 变量 | 默认值 | 说明 |
|---|---|---|
| `MCP_READONLY` | `0` | `1` 拒绝所有 mutating 操作 |
| `MCP_ALLOW_CODE_EXEC` | `0` | `1` 允许 `execute_python` |
| `MCP_DISABLE_DOMAINS` | 空 | 逗号分隔的禁用域 |
| `MCP_DISABLE_TOOLS` | 空 | 逗号分隔的禁用工具 |
| `MCP_CODE_ROOT` | 项目目录 | 覆盖 `manage_code` 的根目录（测试用） |

### 与 UE 官方 MCP 的关系

Possess 和 UE 官方 MCP 是**互补**的两个方向：

- **UE 官方 MCP**：UE → Agent（Sampling、Elicitation、Logging、Subscribe、Roots、Completion）
- **Possess**：Agent → UE（深度编辑、资产操作、构建、运行时验证、代码修订、可靠性）

Possess 在工具面广度 × 深度 × 可靠性 × Linux 支持维度上超越 UE 官方 MCP，但不支持 UE → Agent 方向的推送能力。两者可同时运行。

---

*生成日期：2026-12-25*
EOF
echo "doc created"