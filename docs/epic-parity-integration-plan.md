# Epic 对齐集成与优化计划（Possess 骨干）

- 状态：已实现并通过编译与 MCP 回归（Wave 0-3 + 2026-12-24 外部评审闭环 + 功能补强；分支 `feat/epic-parity-integration`）
- 分支：`feat/epic-parity-integration`（自 `main` @ `809a84e`）
- 日期：2026-12-22（计划） / 2026-12-23（闭环）
- 目标引擎：UE 5.8.4（Linux ARM64 / DGX Spark 为首个验证平台）
- 目标：以 `possess-unreal-mcp` 的 `McpToolSchema + McpAutomationBridge` 为骨干，补齐 Epic 官方 MCP/Skills 契约能力，吸收 Enginewright 的写入可靠性与运行时验证、UEAgent 的目录/策略/回读/Skills，并用“git 管理的代码修订 + UBT 构建 + 编辑器重启”替代 Linux 上不可用的 Live Coding。

> 2026-12-23 闭环说明：外部评审指出的主要缺口已复核并修复：WS-4 补齐 `pie_actors/pie_input/pie_travel/pie_walk_to/game_run/game_run_status/perf_capture/perf_scene/perf_gpu_profile`；`run_ubt` 的 `wait` 参数生效（`wait=false` 异步 + `get_build_status` 轮询 `.rc`）；Readback 在 Transaction 提交前验证，失败时标记 `READBACK_MISMATCH` 并由事务钩子回滚；`bAllowCodeExec` 默认关闭（可用 `MCP_ALLOW_CODE_EXEC=1` 显式开启）；`call_tool` 补齐顶层 `action` 解析；`apply_patch` 路径限制到项目/Saved；tools/list 保持默认 22 canonical（新增 `?tools=ext` 与 `enable_toolset` 扩展发现，core 模式不再回灌非 core 工具）；文档/基准数字已同步。2026-12-23 复核：UBT 编译通过；`Automation RunTests Mcp` 52/52 Success；离线套件、smoke、protocol、schema snapshot、WS-5 中间件与 runtime 核心 action 实机通过。已复跑：PIE start/state/actors/walk/input/stop（headless）、`pie_travel`（OpenWorld）、`perf_gpu_profile`（stat gpu）、`game_run`+`game_run_status`（ZenServer 就绪）、`run_ubt wait=false`+`get_build_status` 轮询、`enable_toolset` 扩展族可见性、GUI 非黑截图。仍待复跑：`editor_restart` 完整 E2E。

> 2026-12-24 功能补强（对照 Enginewright / UEAgent 差距项 G-C/G-F/G-G/G-I）：
> - `runtime` 扩展 25 个 action：补齐 `ui_click`/`ui_key`/`ui_input_audit`/`widget_render`/`text_overflow_audit`/`savegame_get`/`savegame_set`/`level_audit`/`image_compare`；`pie_input` 迁移到 `FInputKeyEventArgs::CreateSimulated`；`pie_input.key` 必填；`perf_gpu_profile` 白名单扩展为 10 个 profile/stat 命令。
> - `enable_toolset`：未知 domain/pack 拒绝；domain+pack 互斥；pack 展开为 domain 集合（含 built-in `play/actors/levels/assets/blueprint_authoring/data_tables/code/inspection`）；`enable_toolset` 后 `all`/`core` 也追加扩展族。
> - 新增 `system_control.contract_selftest` 只读契约自检（policy 默认、catalog 覆盖、precondition 拒绝向量、readback 注册），实测 11/11 通过。
> - 新增 `tests/contracts/vectors/{refuse,registry,readback}_vectors.json`，`run_vectors.py` 离线校验并在 `--live` 下重放（refuse/registry/selftest 全通过）。
> - 工具数：23 canonical（新增 `contract_selftest` 属于 `system_control`，不新增 canonical 工具）+ 25 runtime；tools/list 三模式仍为 all=22 / core=11 / compact=26 / ext=6（golden 已 re-pin 以包含新 action）。
> - 验证：UBT 编译通过；启动 Action routing validation passed（22 canonical、1040 published actions）；`tests/py/run_all.py --with-editor` 全绿；`run_vectors.py --live` 全绿；`Automation RunTests Mcp` 中 Possess 自有 14 项全过（引擎 39 项 AI.ModelContextProtocol 测试在 -nullrhi 下依赖 HTTP 端口，失败与本次改动无关）。

---

## 0. 基线与约束

### 0.1 现有架构（本仓库实测）

```
MCP client
  │ POST /mcp  (Streamable HTTP，JSON-RPC 2025-03-26，pull-only，GET→405)
  ▼
McpToolSchema 模块（只依赖 Core/CoreUObject/Json，无编辑器依赖）
  ├─ McpSchemaBuilder.h/.cpp           链式构造 inputSchema JSON
  ├─ McpCallRegistry.h                  FMcpCall 抽象基类 + FMcpCallRegistry
  ├─ McpDeriveDecl.cpp                 schema 片段 → 校验用 FMcpCallDecl
  ├─ McpJsonRpc.h/.cpp                 ParseRequest / BuildResponse / BuildToolResult
  ├─ McpToolDefinition.h / McpToolRegistry.h   22 个 facade 工具
  ├─ McpConsolidatedActionRouting.h    action 枚举表
  └─ McpStartupValidation.cpp          启动一致性校验
  ▼
McpAutomationBridge 模块（Editor 模块；约 155k 行、128 个 handler TU）
  ├─ MCP/McpNativeTransport.h/.cpp     FRunnable socket 传输（2569 行）
  │    ├─ accept 线程 + 每连接线程池
  │    ├─ initialize / tools/list 在连接线程同步应答
  │    └─ tools/call：校验 → 停泊 socket 到 PendingConnections → 入 GameThread 队列
  ├─ MCP/McpCallExecute.cpp            FMcpCall::Execute 共享入口（envelope 检查 → Run）
  ├─ MCP/Calls/McpCalls_*.cpp          23 个文件，~1040 个 RegisterCall 动作声明类
  ├─ McpAutomationBridgeSubsystem.*    UEditorSubsystem；队列 + SendAutomationResponse/Error
  ├─ McpAutomationBridge_ProcessRequest.cpp  单队列消费、reentrancy 保护、日志捕获
  ├─ McpAutomationBridge_*Handlers.cpp 128 个按域 handler 文件
  └─ MCP/Decls/McpDeclRegistration.h   兼容空壳（已由 schema-from-decls 取代）
```

关键扩展点（当前实现）：

| 扩展点 | 文件 | 说明 |
|---|---|---|
| 声明与校验 | `Source/McpToolSchema/Public/MCP/McpCallRegistry.h`、`McpSchemaBuilder.h`、`McpDeriveDecl.cpp` | `FMcpCall` 子类声明 `AppendSchema` 片段，`McpDeriveDecl` 反向解析为 `FMcpCallDecl` |
| 传输校验 | `Source/McpAutomationBridge/Private/MCP/McpNativeTransport.cpp:1424` `HandleToolsCall`，foreign/missing/any-of 集中在 `:1900-2150` | 已有 `bypassParamCheck` 降级、journal、timing |
| 异步响应 | `Source/McpAutomationBridge/Private/MCP/McpNativeTransport.cpp:2319` `CompletePendingRequest` + `McpAutomationBridgeSubsystem.h:130` `SendAutomationResponse/Error` | 响应由 `FMcpJsonRpc::BuildToolResult` 构造 |
| 队列/调度 | `McpAutomationBridgeSubsystem.h:253` `QueueAutomationRequest`、`:465` `ProcessAutomationRequest` | 单 GameThread ticker 队列；`BatchCaptureIds` 已在 |
| 设置 | `Source/McpAutomationBridge/Public/McpAutomationBridgeSettings.h` | `bEnableNativeMCP`、`NativeMCPPort`（默认 3000）、`bRequireCapabilityToken` |
| 测试 | `tests/schema/*.ps1`、`tests/schema/tools-schema.golden.json` | **全部 PowerShell**；当前机器无 `pwsh`，需要 Python 化 |

### 0.2 目标缺口（来自前一阶段分析）

| 编号 | 缺口 | 来源参照 |
|---|---|---|
| G-A | 严格参数校验（type / enum / min-max / nameLike / vectorShape / intRange）+ 别名/旋转对象 | Enginewright `FEWRegistry::Check`；UEAgent `McpPreconditions` |
| G-B | 写后回读（readback）、单调用一个 undo step、批量原子回滚 | Enginewright `EWProps::WriteValues`、`BatchTool`；UEAgent `McpReadback` |
| G-C | 发现与上下文控制：core/compact/all、packs/domains、`find_tools/describe_tool/call_tool/enable_toolset` | UEAgent；Enginewright `search/describe/call` |
| G-D | 策略与治理：read-only、禁用域/工具、code-exec 开关、拒绝信封、Activity 面板 | UEAgent `FMcpToolPolicy`、`McpActivity` |
| G-E | MCP prompts / resources / Skills 生态 | UEAgent `McpPrompts`、`McpSkills`、`Resources/Skills` |
| G-F | 图像 MCP content block（截图/渲染返回 PNG，可缩放限流） | Enginewright `FEWResult::Images`；UEAgent `McpImageContent` |
| G-G | 运行时验证：`game_run`、PIE 多玩家/输入/走位、UI 可点性/`ui_state`、截图对比/像素统计、性能采样 | Enginewright `Tools/GameRunTools.cpp` 等 |
| G-H | 代码修订 + UBT 诊断 + 重启编辑器闭环（Linux 替代 Live Coding） | 新设计（见 §7），参考 Enginewright `ewtool.py`、Possess 已有 `run_ubt` |
| G-I | 跨平台离线测试（无 pwsh）、契约向量自检 | UEAgent `Resources/ContractTests/*.json` |

约束：
- 不破坏现有 22 个工具、1015 个 action 的语义；新功能默认由设置开关控制（向后兼容）。
- 本机无 `pwsh`，新增/迁移测试统一 Python 3.12。
- Linux ARM64 上 `WITH_LIVE_CODING == 0`，`live_coding_compile` 不应作为承诺能力。
- 并行开发必须文件所有权隔离；共享头文件只在契约冻结与受控集成时修改。

---

## 1. 目标架构与新增模块

```
L0 Transport        McpNativeTransport（保留）
                      + prompts/resources 方法（2025-03-26/06-18 兼容）
                      + 会话域状态 / 可选 list_changed SSE / progress
L1 Contract Kernel  McpToolSchema 模块（纯数据）
                      + McpSchemaBuilder 约束扩展
                      + FMcpParamDecl / FMcpCallDecl 扩展（annotations/domain/pack/transactional）
                      + McpToolCatalog（不可变快照：工具/动作/描述/注解/搜索）
                      + McpToolPolicy（只读/禁用域/工具/code-exec 判定）
                      + McpJsonRpc 多 content block（text + image）
                      + 新：McpResult（统一结果结构）
L2 Dispatch/Middleware（McpAutomationBridge / Private/MCP/Middleware）：有序阶段
                      ① policy ② PIE ownership/safety ③ preconditions
                      ④ transaction (FScopedTransaction) ⑤ execute (FMcpCall::Run)
                      ⑥ readback ⑦ image extraction ⑧ activity/journal
                      新：FMcpDispatchPipeline（阶段注册）
                      新：FMcpCall_JsonFn 适配器（承接 Enginewright/UEAgent 工具）
L3 Discovery/Meta   工具家族：find_tools / describe_tool / call_tool / enable_toolset
                      packs/domains 过滤；?tools=core|all|compact
L4 Tool expansions  原有 22 工具 + 新家族：
                      - runtime/verify 工具（移植自 Enginewright 的验证面）
                      - manage_code（git 修订 + build/restart；替代 Live Coding）
                      - system_control 扩展：execute_python（带 PIE 守卫）
L5 Resources/Skills  IMcpResourceProvider / IMcpPromptProvider
                      - ueagent 风格：possess://guide、possess://skills/<name>
                      - 从 plugins/McpAutomationBridge/Resources/Skills 加载
L6 Settings/UI       UMcpAutomationBridgeSettings 扩：策略/图像/目录开关
                      Activity 记录 + 面板/状态栏/Recent 列表
```

### 1.1 新增文件布局（按 workstream 独占）

```
plugins/McpAutomationBridge/Source/McpToolSchema/
  Public/MCP/
    McpToolCatalog.h          [WS-1]
    McpToolPolicy.h           [WS-1]
    McpResult.h               [WS-1]
    McpSchemaBuilder.h        [WS-1 修改，其余 WS 只读]
    McpCallRegistry.h         [WS-1 修改，其余 WS 只读]
    McpJsonRpc.h              [WS-1 修改]
    McpResourceRegistry.h     [WS-2 新增，WS-5 读取]
  Private/MCP/
    McpToolCatalog.cpp        [WS-1]
    McpToolPolicy.cpp         [WS-1]
    McpResourceRegistry.cpp   [WS-2]

plugins/McpAutomationBridge/Source/McpAutomationBridge/Private/MCP/
  Middleware/
    McpDispatchPipeline.h/.cpp     [WS-3]
    McpPolicyStage.cpp             [WS-3]
    McpPieSafetyStage.cpp          [WS-3]
    McpPreconditionStage.cpp       [WS-5a]
    McpTransactionStage.cpp        [WS-3]
    McpReadbackStage.cpp           [WS-5a]
    McpImageStage.cpp              [WS-3]
    McpActivityStage.cpp           [WS-3]
  Extensions/
    McpJsonFnAdapter.h/.cpp        [WS-3]
    McpCatalogMetaTools.cpp        [WS-2]
    McpRuntimeTools.cpp            [WS-4]
    McpRuntimePieTools.cpp         [WS-4]
    McpRuntimeImageTools.cpp       [WS-4]
    McpRuntimePerfTools.cpp        [WS-4]
    McpCodeRevisionTools.cpp       [WS-6]
    McpBuildTools.cpp              [WS-6]
    McpSkillsPrompts.cpp           [WS-5a]
  Tests/
    McpTestCatalog.cpp             [WS-1]
    McpTestPolicy.cpp              [WS-1]
    McpTestResult.cpp              [WS-1]
    McpTestPreconditions.cpp       [WS-5a]
    McpTestReadback.cpp            [WS-5a]
    McpTestPipeline.cpp            [WS-3]
    McpTestCodeRevision.cpp        [WS-6]

tests/
  py/run_all.py                    [WS-0]
  schema/schema_snapshot_test.py   [WS-0 从 ps1 迁移]
  schema/decl_lint.py              [WS-0]
  schema/param_reconcile.py        [WS-0]
  contracts/run_vectors.py         [WS-5a]
  mcp/smoke_http.py                [WS-0]
  runtime/test_runtime_tools.py    [WS-4]
  code/test_git_revision.py        [WS-6]

tools/
  ubt_env.sh                       [WS-0 封装 UBT 构建环境]
```

> 注：新增文件全部位于上述目录，未列出的文件视为受现有 owner 控制（见 §6）。

---

## 2. 契约冻结（Wave 1 的前置 0.5–1 天，由 WS-1 产出）

在多人并行前，先由 **WS-1（Kernel owner）** 提交以下头文件（可先 stub 实现），其它 WS 只读使用，不修改：

### 2.1 schema / 校验

```cpp
// McpSchemaBuilder.h / McpCallRegistry.h（只扩展，不破坏现有调用）
enum class EMcpParamKind : uint8 { String, Number, Bool, Object, Array, Any };

enum class EMcpVectorShape : uint8 { None, Vector, Vector2D, Rotator };

struct FMcpParamDecl {
    const TCHAR* Name = nullptr;
    EMcpParamKind Kind = EMcpParamKind::Any;
    bool bRequired = false;
    TConstArrayView<FMcpParamDecl> Members;   // object
    TConstArrayView<FMcpParamDecl> Element;   // array
    // --- new ---
    TConstArrayView<const TCHAR*> EnumValues; // closed enum
    bool bHasMinimum = false; double Minimum = 0;
    bool bHasMaximum = false; double Maximum = 0;
    int32 MaxLength = 0;                      // nameLike 960 等
    bool bNameLike = false;
    EMcpVectorShape VectorShape = EMcpVectorShape::None;
    bool bHasIntRange = false; double IntRangeMin = 0, IntRangeMax = 0;
    const TCHAR* AliasOf = nullptr;
    const TCHAR* DefaultJson = nullptr;
};

struct FMcpCallDecl {
    const TCHAR* Tool = nullptr;
    const TCHAR* Action = nullptr;
    TConstArrayView<FMcpParamDecl> Params;
    EMcpCallFlags Flags = EMcpCallFlags::None;
    TConstArrayView<TConstArrayView<const TCHAR*>> RequiredGroups;
    // --- new ---
    const TCHAR* Domain = nullptr;            // 目录域
    const TCHAR* Pack = nullptr;              // 可选按需包
    bool bCore = false;
    bool bMutating = false;
    bool bTransactional = true;               // false: 不可撤销步骤（资产创建/删除/保存等）
    bool bReadOnly = false;
    bool bDestructive = false;
    bool bIdempotent = false;
    bool bCodeExec = false;
    bool bObserves = false;                   // 只写 Saved 下图像
};
```

`FMcpSchemaBuilder` 增加链式约束方法：
`Enum(...)`、`Minimum(...)`、`Maximum(...)`、`Default(...)`、`Items(...)`、`AdditionalProperties(bool)`、`NameLike()`、`VectorShape(...)`、`IntRange(...)`、`AliasOf(...)`；`Build()` 把这些写入 JSON Schema，`McpDeriveDecl()` 反向读出到 `FMcpParamDecl`（schema 与校验同源）。

### 2.2 结果与响应

```cpp
// McpJsonRpc.h
struct FMcpImageBlock { FString MimeType; FString DataBase64; };

struct FMcpResult {
    bool bOk = true;
    FString ErrorCode;
    FString Message;
    TSharedPtr<FJsonObject> Data;
    TArray<FString> Warnings;
    TArray<FMcpImageBlock> Images;
    static FMcpResult Ok(TSharedPtr<FJsonObject> Data = nullptr);
    static FMcpResult Error(const FString& Code, const FString& Message);
};

// 现有签名保留，新增重载：
static TSharedPtr<FJsonObject> BuildToolResult(
    bool bSuccess, const FString& Message,
    const TSharedPtr<FJsonObject>& Data = nullptr,
    const FString& ErrorCode = FString(),
    const TArray<FMcpImageBlock>& Images = {});
```

### 2.3 中间件与适配器

```cpp
// Middleware/McpDispatchPipeline.h
struct FMcpCallContext {
    FString RequestId, Tool, Action, Domain, SessionId;
    TSharedPtr<FJsonObject> Payload;
    FMcpResponseHandle ResponseHandle;
    bool bFromBatch = false;
    bool bDryRun = false;
    bool bAborted = false;
};
using FMcpStageFn = TFunction<bool(FMcpCallContext&)>; // false = 终止（已响应/已拒绝）

class FMcpDispatchPipeline {
public:
    static FMcpDispatchPipeline& Get();
    void AddStage(FName Name, int32 Order, FMcpStageFn Fn);
    bool Run(FMcpCallContext& Ctx); // 按 Order 执行，末尾调用最终 dispatch（WS-3 内建）
};
```

阶段序号约定（Kernel 头文件中定义常量）：
`Policy=100, Pie=200, Precondition=300, Transaction=400, Execute=500, Readback=600, Image=700, Activity=800`。

```cpp
// Middleware/McpJsonFnAdapter.h（WS-3 提供；WS-4/WS-6 注册工具时使用）
using FMcpJsonFn = TFunction<FMcpResult(const TSharedPtr<FJsonObject>& Args)>;
void RegisterJsonFnTool(const FString& Tool, const FString& Action,
    const FString& Description, const FString& SchemaJson, FMcpCallFlags Flags,
    FMcpJsonFn Fn); // 内部创建 FMcpCall_JsonFn 并 RegisterCall；AppendSchema 从 SchemaJson 折叠
```

### 2.4 目录/策略/资源接口

```cpp
// McpToolCatalog.h
class FMcpToolCatalog {
public:
    static TSharedPtr<const FMcpToolCatalog> GetCurrent(); // 不可变快照，线程安全
    static void Refresh(); // 从 McpCallRegistry + FMcpToolRegistry 重建并原子替换
    const FMcpCallDecl* Find(const FString& Tool, const FString& Action) const;
    TArray<TObjectPtr<const FMcpCallDecl>> Search(const FString& Query, int32 Limit = 15) const;
    TArray<FString> Domains() const;
    TArray<FString> Packs() const;
    bool IsCore(const TCHAR* Tool, const TCHAR* Action) const;
};

// McpToolPolicy.h
class FMcpToolPolicy {
public:
    enum class EVerdict : uint8 { Allowed, DisabledTool, DisabledDomain, CodeExecution, ReadOnly };
    static TSharedRef<const FMcpToolPolicy> GetCurrent();
    static void Rebuild(); // 读 UMcpAutomationBridgeSettings + 环境变量/命令行
    EVerdict Evaluate(const FMcpCallDecl& Decl) const;
    bool IsReadOnly() const;
    FString Describe() const;
    TSharedRef<FJsonObject> MakeRefusalEnvelope(const FString& Tool, const FString& Action, EVerdict) const;
};

// McpResourceRegistry.h（WS-2 定义；WS-5 注册）
struct FMcpResourceDesc { FString Uri, Name, Title, Description, MimeType, Text; };
class FMcpResourceRegistry {
public:
    static FMcpResourceRegistry& Get();
    void RegisterProvider(TSharedPtr<class IMcpResourceProvider> Provider); // 支持 prompts/list/get、resources/list/read
};
```

---

## 3. Workstreams（模块化拆分）

每个 WS 一个 agent，独占其文件；并行前置条件见 §4。

### WS-0 — 构建与测试 Bootstrap（Owner: Agent-0）
**目标**：在当前 Linux ARM64 UE 5.8.4 上把 Possess 插件编过并启动；建立 Python 测试骨架与基线。

任务：
- [ ] `tools/ubt_env.sh`：封装 UBT 构建环境（`PATH=$UE_WORK/clang/bin`、`LINUX_MULTIARCH_ROOT`、`HOME`、`DOTNET_ROOT`、`UE_USE_SYSTEM_DOTNET=1`、`UE_PYTHON_DIR`、`UE_FBX_STUB_DIR`）。
- [ ] 将 `plugins/McpAutomationBridge` 复制进 `SparkMH/Plugins/McpAutomationBridge`，在 `SparkMH.uproject` 启用插件，在 `Config/DefaultGame.ini` 配置：
  ```ini
  [/Script/McpAutomationBridge.McpAutomationBridgeSettings]
  bEnableNativeMCP=True
  NativeMCPPort=3123
  ```
- [ ] 在 Linux ARM64 完成首次编译（修复 UE 5.8.4 API / 头文件 / 模块依赖；可选插件缺失应自动跳过）。
- [ ] 启动校验：`UnrealEditor-Cmd ... -nullrhi -unattended -ExecCmds="quit"`，日志确认 `McpNativeTransport` 监听 3123，`tools/list` 返回 22 个工具。
- [ ] 补齐 `Binaries/LinuxArm64 -> Linux` 软链检查、首次启动脚本 `tests/mcp/smoke_http.py`（初始化 → tools/list → call 只读工具）。
- [ ] 将 `tests/schema/*.ps1` 迁为 Python：`schema_snapshot_test.py`、`decl_lint.py`、`param_reconcile.py`；生成 `tests/py/run_all.py`；`tests/schema/tools-schema.golden.json` 作为基线。
- [ ] 添加 `Private/Tests/` 中最小 automation test 并通过 `Automation RunTests Mcp` 发现。

产出：可编译、可启动、可测试的基线；GL0 报告（构建日志、tools/list 快照、smoke 结果）。
验收：`python3 tests/py/run_all.py` 全绿；`smoke_http.py` 返回 22 个工具且 1 个只读调用成功。

### WS-1 — Contract Kernel（Owner: Agent-1；**契约冻结先由本 WS 提交**）
**目标**：扩展 `McpToolSchema`，提供 schema 约束、annotations、Catalog、Policy、Result 基础。

任务：
- [ ] 先提交 §2.1–§2.4 的头文件声明与桩编译（0.5 天），宣布契约冻结。
- [ ] `McpSchemaBuilder` 链式约束 + `Build()` 输出完整 JSON Schema。
- [ ] `McpDeriveDecl` 从 schema 读回约束到 `FMcpParamDecl`（含 enum/min/max/nameLike/vectorShape/intRange/aliasOf）。
- [ ] `McpToolCatalog`：从 `FMcpCallRegistry` + `FMcpToolRegistry` 构建快照；token 搜索（名字权重 3、描述/域权重 1，停用词，词形简单归一），`Find/Search/Domains/Packs/IsCore`。
- [ ] `McpToolPolicy`：设置与环境源（`MCP_READONLY`、`MCP_DISABLE_DOMAINS`、`MCP_DISABLE_TOOLS`、`MCP_ALLOW_CODE_EXEC`）；`Evaluate`、`MakeRefusalEnvelope`、`Describe`。
- [ ] `McpJsonRpc::BuildToolResult` 增加 images 参数，输出 `content:[text, image...]` + `structuredContent` + `isError`。
- [ ] 自动化测试 `McpTestCatalog.cpp`、`McpTestPolicy.cpp`、`McpTestResult.cpp`（纯数据结构，可在 `-nullrhi` 运行）。
- [ ] 文档：`docs/action-declarations.md` 增补约束写法与标注约定。

验收：`Automation RunTests Mcp.Contract` 通过；schema golden 无回归（允许新增字段）；`Describe` 输出字段齐全。

### WS-2 — Transport & Protocol（Owner: Agent-2）
**目标**：扩展 `McpNativeTransport` 的协议与发现接口，并接入 Catalog/Policy。

任务：
- [ ] `initialize` 协议版本协商支持 `2025-03-26` / `2025-06-18` / `2025-11-25`（回显客户端支持版本，否则最新）。
- [ ] `tools/list` 支持 `?tools=core|all|compact`（通过 HTTP URL query 或环境默认）；默认 `core`（核心工具 + 4 个 meta 工具）与 `all` 兼容现有行为，需明确默认策略并在 settings 可切。
- [ ] 新元工具：`find_tools{query,domain?,limit?}`、`describe_tool{name}`、`call_tool{name,arguments}`、`enable_toolset{pack|domain}`；需要会话级 `Domains` 集合。
- [ ] 会话：`Mcp-Session-Id` 会话记录已启用 packs/domains 与 policy generation；`enable_toolset` 更新会话域，按需返回列表变化（若客户端支持 SSE 可发 `notifications/tools/list_changed`；先实现非推送兼容）。
- [ ] prompts/resources：`prompts/list`、`prompts/get`、`resources/list`、`resources/read`，通过 `IMcpResourceProvider` 转发（先空实现，由 WS-5 注册内容）。
- [ ] `tools/call` 前调用 `FMcpToolPolicy::Evaluate`；拒绝走 `MakeRefusalEnvelope` 且不改现有校验逻辑。
- [ ] 记录每次请求的 `SessionId`、policy generation、目录快照版本；保持现有 `bypassParamCheck` 和 journal/timing。
- [ ] SSE/progress 可后续可选（不在本阶段强制）；GET 维持 405。

监测/测试：
- 手动 + Python 脚本：initialize 协商四种版本；`tools/list` 三种模式数量断言；`find_tools`/`describe_tool`/`call_tool` 往返；`enable_toolset` 后会话可见工具增多；policy 只读拒写。

验收：新增 automation/HTTP 测试全绿；原 `tools/list` 全量与 golden 一致（若默认 core 需在计划中启用 settings `bDefaultToolsMode` 默认 `all` 以保证兼容）。

### WS-3 — Dispatch Middleware（Owner: Agent-3）
**目标**：在 `McpAutomationBridge` 内实现统一中间件链；让任何 `FMcpCall`（现有 + JsonFn 新工具）共享 policy/PIE/事务/回读/图像/活动。

任务：
- [ ] 新建 `Private/MCP/Middleware/McpDispatchPipeline.{h,cpp}`（阶段注册、顺序、错误短路）；将 `ProcessAutomationRequest` 的 `Run` 调用改为经 pipeline 执行（仅这一步修改 `ProcessRequest.cpp` 和 `McpAutomationBridgeSubsystem.*`，由 WS-3 独占）。
- [ ] `McpPolicyStage`：调用 WS-1 的 `McpToolPolicy`（`RequestedAction` 解析后判断；支持 `force` 仅用于 PIE 类拒绝，不放行只读）。
- [ ] `McpPieSafetyStage`：PIE 中拒绝 `bMutating && (compile/save class)`，提供 `force:true` 例外；从 `FMcpCallDecl` 的标注生成（先固定表，后续补生成脚本）。
- [ ] `McpTransactionStage`：对 `bMutating && bTransactional` 的调用包 `FScopedTransaction("Possess: Tool.Action")`；`bTransactional=false` 不加；记录是否在 batch 内（batch 拥有单一事务）。
- [ ] `McpImageStage`：从结果中的截图/渲染列表构建 `FMcpImageBlock`（缩放上限 1568px / 1MB、最多 4 张、可配置），写入 `FMcpResult::Images` → `BuildToolResult`。
- [ ] `McpActivityStage`：内存环形记录最近 N=200 次调用（tool/action/ms/ok/errorCode/session），供状态栏/面板读取；不落大文件。
- [ ] `McpJsonFnAdapter`：`RegisterJsonFnTool` 公有 API + `FMcpCall_JsonFn` 实现；自动注册，无需改 `McpCalls.h` hub。
- [ ] 原子 batch：在现有 `system_control.batch` 上增加 `atomic` 参数（默认 true 的 opt-in 或按兼容策略），失败时 `UndoTransaction(false)` + 不保存；`stopOnError` 保留；标记不可事务 action 并拒绝进入原子批。
- [ ] Dispatch/中间件自动化测试 `McpTestPipeline.cpp`。

验收：单调用事务/回滚、PIE 拒绝、policy 拒绝、JsonFn 注册工具、原子 batch 失败回滚均在 `Automation RunTests` 通过；现有 22 工具行为不回归。

### WS-4 — Enginewright 运行时验证工具移植（Owner: Agent-4）
**目标**：通过 `RegisterJsonFnTool` 新增验证工具族（优先 Linux 可用），不改现有 handler。

职责域：新建 `Private/MCP/Extensions/McpRuntime*Tools.cpp`，注册到独立域 `runtime`/`verify`（或工具 `manage_runtime` 的 actions，需在契约冻结时确定）。
建议动作（取自 Enginewright，按 Linux 友好顺序）：
- [ ] PIE：`pie_start(players?)`、`pie_stop`、`pie_state`、`pie_input`、`pie_travel`、`pie_walk_to`、`pie_actors`
- [ ] 截图/图像：`screenshot`、`screenshot_ab`、`image_stats`（均值/直方图/饱和度/差异）、`image_compose`
- [ ] UI：`ui_state`、`ui_click`、`ui_key`、`ui_prompts`、`ui_input_audit`（依赖 CommonUI 时降级）
- [ ] 运行游戏：`game_run`、`game_run_status`（Linux 用 `UnrealEditor ... -game` 或独立可执行，日志判定）
- [ ] 性能：`perf_capture`、`perf_scene`、`perf_gpu_profile`
- [ ] 其他：`widget_render`、`savegame_get/set`、`level_audit`、`text_overflow_audit`
- [ ] 移植公共工具：`EWCommon` 中 `PollUntil/FindAssets/ResolveObject/EncodePng/LogLinesSince` 的等价实现放在本 WS 自己的 `McpRuntimeCommon.h/.cpp`（不要复制整个 Enginewright 模块）。

适配要点：
- 仅用 UE 5.8.4 已有头文件；不引入 `MovieRenderPipeline*` 硬依赖（MRQ 暂不移植）。
- 图像走 `FMcpImageBlock`，不依赖 Enginewright 的 `FEWResult`。
- 平台宏：仅 Windows 的 `LiveCoding` 分支不移植；Linux/Windows 通用优先。
- 通过 `RegisterJsonFnTool` 注册，参数 schema 用 WS-1 builder 或 JSON 字符串。

验收：`tests/runtime/test_runtime_tools.py` 在编辑器运行下验证：PIE 启动/停止、截图返回 image block、`image_stats` 数值、`ui_state` 在测试 Widget（若存在）可读；`Automation RunTests Mcp.Runtime`。

### WS-5 — UEAgent 契约/技能能力移植（Owner: Agent-5）
**目标**：移植 UEAgent 的高复用层：Skills/prompts/resources、前置校验、Readback 框架、契约向量；不移植其 1827 命令本体。

任务：
- [ ] `McpPreconditionStage` + 参数规则（先无探测型）：
  - 参数 `nameLike` 长度上限（960 及组合限制）；`intRange`；`vectorShape`（`[x,y,z]`/`[x,y]`/`[pitch,yaw,roll]` 或 `{roll,pitch,yaw}` 对象）；字符串参数出现 `//`（内容路径拒绝）；`null` 值处理。
  - 从 `FMcpParamDecl` 约束读取，不维护第二份表。
- [ ] `McpReadbackStage` + 注册表：`RegisterReadbackCheck(Command, Check{Before?, InResponse?, FollowUp?})`；先实现属性/资产/Blueprint 小家族，其余逐步扩。
- [ ] Skills/Prompts/Resources：`Resources/Skills/` 目录（从 UEAgent 7 个 skills 选取/改写为 Possess 工具名：`possess-tool-map`、`possess-blueprint-actor`、`possess-level-lighting`、`possess-project-audit`、`possess-skill-builder`）；`IMcpResourceProvider` 提供 `possess://guide`、`possess://skills/<name>[/<file>]`；`McpSkills` 安装到 `<Project>/.claude/skills` 与 `.agents/skills`（提供 console/脚本入口，不自动写入用户目录）。
- [ ] `execute_python` 移植（可选 P2）：使用 `IPythonScriptPlugin`，默认受 `MCP_ALLOW_CODE_EXEC` 策略门控；PIE 中拒绝改变 Blueprint/保存的脚本。
- [ ] 契约向量：建立 `tests/contracts/vectors/*.json`（参考 UEAgent `Resources/ContractTests/{refuse,registry,readback}_vectors.json` 的字段结构），`run_vectors.py` 离线校验纯数据阶段（不需要编辑器），以及编辑器内 `mcp.contract.selftest` 等价命令。

验收：`tests/py/run_all.py` 包含 preconditions/readback 向量通过；MCP `prompts/list` 返回 >=5 个 skill prompts，`resources/list` 返回 `possess://guide`；`Automation RunTests Mcp.Preconditions`、`Mcp.Readback` 通过。

### WS-6 — Git 修订 + 构建/重启工具（Owner: Agent-6）
**目标**：实现 Linux 可用的“源码修订 → UBT 构建 → 诊断 → 重启编辑器 → 验证”闭环，替代 Live Coding；同时保留 `run_ubt`/`get_build_status` 作为底层。

工具集（新工具 `manage_code`，actions；或 `system_control` 新 actions，由 WS-0/WS-1 定名）：
- [ ] Git 只读：`status`、`diff`、`log`、`show`、`branches`、`blame`（限工作区路径）
- [ ] 修订：`checkpoint`（写 `refs/possess/checkpoints/<label>`）、`stash_create`、`stash_apply`、`restore_path`、`apply_patch`、`export_patch`、`commit`（按 pathspec）
- [ ] 工作区规则：只允许 `Source/`、`Config/`、`Plugins/*/Source/`（settings 可覆盖）；拒绝 `Intermediate/`、`Binaries/`、`Saved/`、`.git` 外路径与路径越界；不 force push / 不改写历史。
- [ ] 构建：复用/加固 `run_ubt`；增加 Linux 环境封装（`tools/ubt_env.sh` 或 C++ 中注入环境变量）；诊断解析器同时支持 Clang（`file:line:col: error:`）与 MSVC（`file(line): error Cxxxx:`），输出 `{file,line,column,severity,code,message}`；构建前记录工作区状态与 commit。
- [ ] 重启：`editor_restart(save?, build?)`（Linux 实现：优雅关闭当前编辑器进程，可选 UBT，再用 `tools/editor.sh`/编辑器命令行启动并等待 `Engine is initialized` / 端口监听）；Windows 可后续复用 Enginewright 逻辑。
- [ ] `wait_editor_ready(timeout)` 与 MCP 自检（重连 8000；端口设置）。
- [ ] 测试 `tests/code/test_git_revision.py`（临时 git 仓库验证 checkpoint/restore/patch/commit/路径拒绝）；`McpTestCodeRevision.cpp`（诊断解析器单测）。

验收：在临时仓库全流程通过；在 SparkMH 上对一处 C++ 注释改动执行 `UbT` 增量构建成功并解析诊断；重启后 MCP 重新可用。

### WS-7 — Test/CI 与性能加固（Owner: Agent-7）
**目标**：统一测试入口、覆盖新增路径、防止回归、保证上下文开销受控。

任务：
- [ ] `tests/py/run_all.py` 一键运行：python 静态测试 + 编辑器 automation（可用 `--with-editor` 开关）+ 契约向量 + HTTP smoke。
- [ ] 将 PowerShell 测试全部平移到 Python（与 WS-0 协作，最终只保留向后兼容的 ps1）。
- [ ] 新增：catalog token 搜索单测、policy 判定矩阵、schema 约束序列化 golden、image content 帧格式、SSE/协商版本表。
- [ ] 性能基准：`describe_toolset`/`tools/list` 不同模式返回字节数；`find_tools` 查询延迟（离线 < 5ms）；`McpActivity` 写入开销；事务包裹对普通 action 的耗时偏差。
- [ ] 运行 `clang-format`/现有样式检查（如 repo 有）。
- [ ] 生成/更新文档自动检查（`tests/docs`）。

验收：`python3 tests/py/run_all.py --with-editor` 全绿；基准记录写入 `docs/benchmarks.md`。

### WS-8 — 文档/迁移/发布（Owner: Agent-8，可晚加入）
任务：
- [ ] `docs/integration-plan` 之后的 `docs/epic-parity-architecture.md`（最终实现态）、`docs/code-revision-workflow.md`、`docs/skills.md`。
- [ ] 更新 `README.md`、`docs/Roadmap.md`、`CHANGELOG.md`、`docs/extending-the-bridge.md`（新 `RegisterJsonFnTool` 写法）。
- [ ] 配置迁移说明：旧配置保持默认，新增 settings 说明（policy/images/catalog mode/code tool 开关）。

---

## 4. 波次与并行调度（含依赖）

```
Wave 0 (顺序，Day 1)
  WS-0 Build/Test Bootstrap
        │
        ▼
  Gate G0: Linux ARM64 可编译 + 编辑器加载 + 22 工具 + Python 基线测试全绿

Wave 1 (WS-1 先出契约 0.5d；随后并行)
  WS-1 Contract Kernel ──(冻结头文件/桩)──┬─► WS-2 Transport & Protocol
                                           ├─► WS-6 Code Revision & Build
                                           └─► WS-5b Skills资源/契约向量（资产准备，不改内核）
  Gate G1: schema/catalog/policy 单测 + transport 元工具可调 + code git 单测

Wave 2 (并行)
  WS-3 Dispatch Middleware (依赖 WS-1；先接 pipeline 骨架)
  WS-4 Runtime Verification (依赖 WS-3 的 RegisterJsonFnTool；可在未接线时先写纯函数)
  WS-5a Preconditions/Readback/Skills (依赖 WS-3 stage 接口与 WS-1 catalog)
  Gate G2: 中间件/策略/回读/图像/preconditions 自动化测试通过；runtime 工具冒烟通过

Wave 3 (并行，收口)
  WS-7 Test/CI/Perf
  WS-8 Docs
  Gate G3: 全量测试 + 真实 E2E + 文档更新；无回归；合并候选
```

### 4.1 依赖矩阵

| WS | 依赖 | 可并行对象 | 独占目录/文件 |
|---|---|---|---|
| WS-0 | 无 | — | `tools/ubt_env.sh`、`tests/py`、`tests/mcp`、`tests/schema/*.py`、`Private/Tests/McpSmoke*` |
| WS-1 | WS-0 可编译基线 | WS-2/6 在契约冻结后并行 | `Source/McpToolSchema/…`、`McpToolCatalog/Policy/Result` |
| WS-2 | WS-1 契约（Catalog/Policy/ResourceRegistry） | WS-1 完成后与 WS-6 并行 | `MCP/McpNativeTransport.*`、`McpResourceRegistry.*`、`Extensions/McpCatalogMetaTools.cpp` |
| WS-3 | WS-1 契约 + `Pipeline` 接口 | 先写阶段骨架；WS-4/5a 依赖其 JsonFn 适配器 | `Middleware/McpDispatchPipeline*`、`McpPolicyStage/Pie/Transaction/Image/Activity`、`McpJsonFnAdapter*`、`ProcessRequest.cpp`、`McpAutomationBridgeSubsystem.*` |
| WS-4 | WS-3 JsonFn 适配器壳（可先约定） | 与 WS-5a 并行 | `Extensions/McpRuntime*.cpp`、`McpRuntimeCommon.*`、`tests/runtime` |
| WS-5a | WS-3 中间件阶段接口 + WS-1 decl 约束 | 与 WS-4 并行 | `Middleware/McpPreconditionStage/McpReadbackStage`、`Extensions/McpSkillsPrompts.cpp`、`Resources/Skills`、`tests/contracts` |
| WS-6 | WS-1 schema builder（新工具 schema） | 与 WS-2/5 并行 | `Extensions/McpCodeRevisionTools.cpp`、`McpBuildTools.cpp`、`tests/code` |
| WS-7 | 所有实现 | 后期 | `tests/**/run_*.py` 新增、`docs/benchmarks.md` |
| WS-8 | 所有实现 | 后期 | `docs/`、README、CHANGELOG |

---

## 5. 逐阶段 Gate 与验收标准

| Gate | 条件（必须全部满足） | 自动化检查 |
|---|---|---|
| G0 | Linux ARM64 SparkMH 构建成功；编辑器 `-nullrhi` 启动后 MCP 监听 3123；`tools/list` 22 工具；旧 golden 不变；Python 测试脚本可跑 | `python3 tests/py/run_all.py`；`python3 tests/mcp/smoke_http.py`；后台编辑器的 `-ExecCmds="Automation RunTests Mcp.Automation; Quit"` |
| G1 | 约束型 schema 校验生效（未知/缺必填/类型/枚举/范围拒绝并带建议）；`find_tools/describe_tool/call_tool/enable_toolset` 可调；prompts/resources 方法存在；git 修订工具单测通过 | `Automation RunTests Mcp.Contract`；`tests/py/run_all.py`；`tests/code/test_git_revision.py` |
| G2 | policy（read-only/禁用域/工具）拒绝路径；PIE 安全闸；单调用事务；readback 框架；图像 content block；原子 batch 失败回滚；runtime tools（PIE/截图/图像统计/性能最小集） | `Automation RunTests Mcp.Middleware`、`Mcp.Runtime`、`Mcp.Preconditions`；`tests/contracts/run_vectors.py` |
| G3 | 全量 E2E：编辑器启动→MCP 握手→调用新旧工具→截图返回 image→改 C++→UBT 构建→重启→再调；无回归；文档/配置更新；全套测试全绿 | `tests/py/run_all.py --with-editor` + 手工 E2E 记录 |

---

## 6. 多 Agent 并行协作规则

1. **文件所有权**：每个 WS 只能修改自己独占目录/文件（见 §1.1 与 §4.1 表格）。不得跨 WS 修改共享头文件。
2. **共享文件单写者**：
   - `McpSchemaBuilder.h/.cpp`、`McpCallRegistry.h/.cpp`、`McpDeriveDecl.cpp`、`McpJsonRpc.h/.cpp`、`McpToolCatalog.*`、`McpToolPolicy.*` 仅 WS-1 修改。
   - `McpNativeTransport.*`、`McpResourceRegistry.*` 仅 WS-2 修改。
   - `McpAutomationBridgeSubsystem.*`、`McpAutomationBridge_ProcessRequest.cpp`、`McpDispatchPipeline.*` 仅 WS-3 修改（其它 WS 通过注册函数扩展，不直接改）。
   - 新工具不修改 `McpCalls.h` 中央 hub：统一用 `RegisterJsonFnTool` 或各自 `static FMcpCallAutoRegistrar`（WS-1 提供宏）。
3. **契约变更流程**：需要改 §2 接口时，在分支上先由 WS-1 提交头文件变更 + 小版本注释，然后其它 WS 才合并；任何人发现需改接口，提交一个“contract change”小提交并通知。
4. **预设 stub 以解耦并行**：WS-2 的 prompts/resources 依赖 `IMcpResourceProvider`，WS-2 先提供空实现；WS-5 通过 registry 注册 provider，不依赖 WS-2 内部代码。
5. **提交规范**：每 WS 小步提交，前缀 `mcp(<ws>): <摘要>`；不合并未通过该 WS 自测的提交；不提交 `Binaries/`、`Intermediate/`（已在 `.gitignore`）。
6. **构建并发**：同一台机器只跑一个 UBT 构建（UBT 互斥）；各 agent 用 `tools/ubt_env.sh` 并串行启动构建；编译前检查是否有别的 UBT 正在运行。
7. **测试隔离**：编辑器的自动化测试/冒烟测试共用同一端口 3123，执行测试前确认无其它编辑器在监听；每个 WS 测试用独立临时项目路径或独立端口（settings/环境变量 `MCP_PORT`）。
8. **第三方代码**：移植 Enginewright/UEAgent 代码保留 MIT 版权头，并在 `docs/third-party-notices.md` 记录来源与许可证。

---

## 7. Live Coding 的 Linux 替代设计（摘要）

事实：Linux ARM64 UE 5.8.4 无 `ILiveCodingModule`（`WITH_LIVE_CODING==0`）；现有 `live_coding_compile` 为不可用桩。目标是用通用、可被 git 管理的代码修订工具链替代：

1. `manage_code.checkpoint`（`git update-ref refs/possess/checkpoints/<label>`）→ 修改 → `manage_code.diff` 审查。
2. 改动只允许 `Source/**`、`Plugins/**/Source/**`、`Config/**`（settings allowlist，路径规范/无 `..`）。
3. `manage_code.run_ubt` 调用 UBT 增量构建（`Build.sh ... -NoUBA -UBARootDir=... -MaxParallelActions=N`），必须注入工具链环境（`LINUX_MULTIARCH_ROOT`、`clang` PATH、`UE_PYTHON_DIR`、`UE_FBX_STUB_DIR` 等，封装在 `tools/ubt_env.sh`）；日志输出解析为 `{file,line,column,severity,code,message}`（同时支持 Clang 与 MSVC）。
4. `manage_code.editor_restart {build?:bool, wait?:bool}`：保存/关闭当前编辑器 → 可选构建 → 启动 → 探测 `Engine is initialized` 与 MCP 端口；返回在 `MCP` 重连后的就绪状态。
5. `manage_code.commit`（带构建/测试状态标签）或失败时 `manage_code.restore` 回到 checkpoint；`apply_patch/export_patch` 用于外部审阅。
6. 能力表：`live_coding_compile` 仅在 Win64 环境标记可用；Linux 上返回明确错误并提示使用“commit/diff check → run_ubt → editor_restart → smoke verify”流程。
7. 限制说明：头文件/UCLASS/UPROPERTY/UFUNCTION/Build.cs 变更必须完整构建 + 重启；任何声称能热补布局的路径都不采用。

验收场景：在 SparkMH 修改一个 `.cpp` 的注释/日志 → `run_ubt` 成功（增量）→ `editor_restart` → MCP 重新握手 → 调用只读工具验证；修改 `.h` 新增字段 → `run_ubt` 成功 → 重启生效；错误语法 → `parse diagnostics` 返回精确 file/line/column 并阻止 commit。

---

## 8. 测试与验证策略

| 层级 | 内容 | 命令 / 工具 | 何时跑 |
|---|---|---|---|
| L1 静态离线 | schema golden、decl lint、param reconciliation、的 Python 移植；新增目录搜索/策略判定纯函数 | `python3 tests/py/run_all.py --offline` | 每次提交前 |
| L2 单元（C++） | Catalog 搜索、Policy 判定矩阵、Schema 约束、Result 图像块、Precondition 参数规则、Readback 注册表、诊断解析器 | `UnrealEditor-Cmd $PROJECT -nullrhi -unattended -nosplash -ExecCmds="Automation RunTests Mcp; Quit"` | PR 合并前 |
| L3 契约向量 | `tests/contracts/vectors/*.json`：拒绝/注册/回读；python 离线跑纯规则或通过 MCP 调编辑器 | `python3 tests/contracts/run_vectors.py --url http://127.0.0.1:3123/mcp` | G1/G2 |
| L4 MCP 实机冒烟 | 启动 SparkMH（`tools/editor.sh cmd`/`offscreen`），`initialize`→`tools/list`→只读调用→策略拒写→图像返回→prompts/resources | `python3 tests/mcp/smoke_http.py` | 每次集成 |
| L5 运行时/E2E | PIE 启停/输入、截图/像素统计、UI 状态、game_run（若可）、`run_ubt`+`editor_restart` 闭环 | `tests/runtime/test_runtime_tools.py`、`tests/code/test_git_revision.py` | G2/G3 |
| L6 性能/回归 | tools/list 字节数、find_tools 延迟、Activity 开销、旧 22 工具 golden 无变化 | `tests/py/run_all.py --bench` | G3 |

补充：本机无 PowerShell，CI/本机统一 Python；旧 `tests/schema/*.ps1` 在 WS-0 迁移后仅保留兼容或删除（在 docs 说明）。

---

## 9. 风险与缓解

| 风险 | 影响 | 缓解 |
|---|---|---|
| UE 5.8.4 API 与 5.7 存在差异，首次编译报错 | 阻塞 WS-0 | 先做最小适配提交；隔离 `#if ENGINE_MINOR_VERSION` 分支；只保留 Linux ARM64 首先可编 |
| Linux 无 Live Coding | C++ 迭代慢 | 按 §7 的 git+UBT+restart 闭环；明确 `live_coding_compile` 不可用 |
| 共享头文件并发冲突 | 合并冲突 | 契约冻结 + 单写者原则；所有扩展通过注册函数/独立 TU |
| 移植 Enginewright/UEAgent 代码引入 Windows 假设 | 编译失败/运行时错 | 移植前 grep `PLATFORM_WINDOWS`/`cmd.exe`/`LiveCoding`；Linux 优先；仅注册跨平台动作 |
| 上下文膨胀（工具列表太大） | 客户端 token 成本 | 默认 `core` 模式 + `find_tools`/describe/call；`packs` 按需；参见 UEAgent `?tools` 模式 |
| 工具写操作破坏资产 | 数据损失 | 事务/回滚 + readback + 只读根 + 策略；WS-3/WS-5 的契约测试向量 |
| `bSavingPackage`/GC/PIE 状态下的调用 | 卡死或半写 | 沿用现有 `ProcessAutomationRequest` 的 defer/ticker 逻辑，新增阶段不改变该保护 |
| 无 pwsh | 测试不可跑 | WS-0 把 schema 测试全部 Python 化 |
| 构建时间/资源 | 开发反馈慢 | 增量 UBT（实测 10–30s）；`UBARootDir` 本地缓存；避免无谓全量重建 |

---

## 10. 第一次落地顺序（执行清单）

1. **Wave 0 立刻做**：WS-0 建 `tools/ubt_env.sh`，编译 Possess 到 SparkMH，跑通 smoke；移植 schema 测试到 Python。
2. **WS-1 契约冻结**：提交 §2 头文件 + 单元测试骨架；发契约冻结说明。
3. **并行启动**：WS-2（transport）、WS-6（code revision）、WS-5b（skills 资产/契约向量）。
4. **WS-3 中间件**：pipeline 骨架先接 `ProcessAutomationRequest`（保持行为），再接 Policy/PIE/Transaction/Image/Activity。
5. **WS-4 / WS-5a**：利用 `RegisterJsonFnTool` 注册验证工具与 preconditions/readback/stages/skills。
6. **Wave 3**：WS-7 全量测试 + 基准；WS-8 文档；完成 G3 后合并。

---

## 附录 A：外部参考文件（本机 `~/Github/`）

| 项目 | 参考路径 | 取用内容 |
|---|---|---|
| Enginewright | `~/Github/enginewright-unreal-mcp/Plugins/Enginewright/Source/Enginewright/Private/EWRegistry.cpp`（`FEWRegistry::Check`）、`Private/EWProps.cpp`（`WriteValues`）、`Private/Tools/BatchTool.cpp`、`Private/Tools/GameRunTools.cpp`、`Private/Tools/UITRuntimeTools.cpp`、`Private/Tools/ImageTools.cpp`、`Private/Tools/PerfTools.cpp`、`Scripts/ewtool.py` | 校验/回滚/原子 batch/图像/运行时验证/重启脚本 |
| UEAgent | `~/Github/UEAgent/Source/UEAgent/Private/Mcp/McpMetaTools.cpp`、`McpToolPolicy.cpp`、`McpPrompts.cpp`、`McpSkills.cpp`、`McpImageContent.cpp`、`McpPreconditions.cpp`（`Public/Mcp/`）、`McpReadback.h/.cpp`、`Resources/ContractTests/*.json`、`Resources/Skills/`、`Tools/codegen_*.py` | 元工具目录、策略、prompts/resources、Skills、图像块、precondition/readback 框架、契约向量 |
| 官方（本机引擎） | `/opt/UnrealEngine/Engine/Plugins/Experimental/ModelContextProtocol`、`/opt/UnrealEngine/Engine/Plugins/Experimental/Toolsets` | 协议/工具集行为基线（55 toolset 已编译） |
| SparkMH 构建 | `/home/cngc209/ue5-dgx-spark-arm64/tools/env.sh`、`tools/editor.sh` | 工具链环境与编辑器启动参数 |

## 附录 B：暂不纳入本计划

- 全量移植 Enginewright 的 Movie Render Queue（`MovieRenderPipeline*` 在 arm64 无二进制）。
- 全量移植 UEAgent 的 USD/CommonUI/Chooser/PoseSearch/Mass 等依赖缺失插件的域。
- Windows 专属 Live Coding 迁移到 Linux（架构上不可行；以 §7 替代）。
- 把现有 128 个 handler 文件重构成新风格（保持兼容，新增走 JsonFn/新 stage）。
