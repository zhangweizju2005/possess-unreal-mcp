// =============================================================================
// McpTestPreconditions.cpp
// =============================================================================
// WS-5 automation tests: precondition refusals derived from decl constraints
// (intRange, nameLike, double-slash content path, null required) and the
// readback registry. Runs under `Automation RunTests Mcp.Preconditions`.

#include "Misc/AutomationTest.h"
#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/Middleware/McpPreconditionStage.h"
#include "MCP/Middleware/McpReadbackStage.h"
#include "MCP/McpCallRegistry.h"

#if WITH_AUTOMATION_TESTS

namespace
{
	FMcpCallContext MakeCtx(const FString& Tool, const FString& Action, TSharedPtr<FJsonObject> Payload)
	{
		FMcpCallContext Ctx;
		Ctx.Tool = Tool;
		Ctx.Action = Action;
		Ctx.Payload = MoveTemp(Payload);
		return Ctx;
	}

	TSharedPtr<FJsonObject> Obj(std::initializer_list<TPair<FString, TSharedPtr<FJsonValue>>> Fields)
	{
		auto Out = MakeShared<FJsonObject>();
		for (const auto& Pair : Fields)
		{
			Out->SetField(Pair.Key, Pair.Value);
		}
		return Out;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPreconditionsIntRangeTest, "Mcp.Preconditions.IntRange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPreconditionsIntRangeTest::RunTest(const FString& Parameters)
{
	FMcpCallContext Ctx = MakeCtx(TEXT("system_control"), TEXT("run_tests"),
		Obj({{TEXT("action"), MakeShared<FJsonValueString>(TEXT("run_tests"))},
		     {TEXT("maxTests"), MakeShared<FJsonValueNumber>(9999)}}));
	const bool bOk = McpPreconditionStage::Run(Ctx);
	TestFalse(TEXT("out-of-range maxTests refused"), bOk);
	TestEqual(TEXT("error code"), Ctx.ErrorCode, FString(TEXT("PRECONDITION_FAILED")));

	// In-range passes.
	FMcpCallContext Good = MakeCtx(TEXT("system_control"), TEXT("run_tests"),
		Obj({{TEXT("action"), MakeShared<FJsonValueString>(TEXT("run_tests"))},
		     {TEXT("maxTests"), MakeShared<FJsonValueNumber>(10)}}));
	TestTrue(TEXT("in-range maxTests allowed"), McpPreconditionStage::Run(Good));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPreconditionsNameLikeTest, "Mcp.Preconditions.NameLike",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPreconditionsNameLikeTest::RunTest(const FString& Parameters)
{
	FMcpCallContext Ctx = MakeCtx(TEXT("manage_asset"), TEXT("create_material"),
		Obj({{TEXT("action"), MakeShared<FJsonValueString>(TEXT("create_material"))},
		     {TEXT("name"), MakeShared<FJsonValueString>(FString::ChrN(1000, TEXT('A')))},
		     {TEXT("path"), MakeShared<FJsonValueString>(TEXT("/Game/Materials"))}}));
	TestFalse(TEXT("1000-char name refused"), McpPreconditionStage::Run(Ctx));
	TestEqual(TEXT("error code"), Ctx.ErrorCode, FString(TEXT("PRECONDITION_FAILED")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPreconditionsDoubleSlashTest, "Mcp.Preconditions.DoubleSlash",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPreconditionsDoubleSlashTest::RunTest(const FString& Parameters)
{
	FMcpCallContext Ctx = MakeCtx(TEXT("manage_asset"), TEXT("create_material"),
		Obj({{TEXT("action"), MakeShared<FJsonValueString>(TEXT("create_material"))},
		     {TEXT("name"), MakeShared<FJsonValueString>(TEXT("M_Probe"))},
		     {TEXT("path"), MakeShared<FJsonValueString>(TEXT("/Game//Bad"))}}));
	TestFalse(TEXT("double slash refused"), McpPreconditionStage::Run(Ctx));
	TestEqual(TEXT("error code"), Ctx.ErrorCode, FString(TEXT("PRECONDITION_FAILED")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPreconditionsNullTest, "Mcp.Preconditions.NullRequired",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPreconditionsNullTest::RunTest(const FString& Parameters)
{
	auto Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("action"), TEXT("set_transform"));
	Payload->SetField(TEXT("actorName"), MakeShared<FJsonValueNull>());
	FMcpCallContext Ctx = MakeCtx(TEXT("control_actor"), TEXT("set_transform"), Payload);
	TestFalse(TEXT("null required refused"), McpPreconditionStage::Run(Ctx));
	TestEqual(TEXT("error code"), Ctx.ErrorCode, FString(TEXT("PRECONDITION_FAILED")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpReadbackRegistryTest, "Mcp.Readback.Registry",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpReadbackRegistryTest::RunTest(const FString& Parameters)
{
	FMcpDispatchPipeline::Get().EnsureBuiltinStages();
	FMcpReadbackRegistry& Registry = FMcpReadbackRegistry::Get();
	TestNotNull(TEXT("built-in cvar check"), Registry.FindCheck(TEXT("system_control"), TEXT("set_cvar")));
	TestNotNull(TEXT("built-in transform check"), Registry.FindCheck(TEXT("control_actor"), TEXT("set_transform")));
	TestNotNull(TEXT("built-in visibility check"), Registry.FindCheck(TEXT("control_actor"), TEXT("set_visibility")));
	TestNotNull(TEXT("built-in spawn check"), Registry.FindCheck(TEXT("control_actor"), TEXT("spawn")));
	TestNull(TEXT("unknown check absent"), Registry.FindCheck(TEXT("inspect"), TEXT("runtime_report")));

	// Extensions can register custom checks.
	FMcpReadbackSpec Spec;
	Spec.Before = [](UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>&) -> TSharedPtr<FJsonObject>
	{
		return MakeShared<FJsonObject>();
	};
	Spec.Verify = [](UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>&,
		const TSharedPtr<FJsonObject>&, const TSharedPtr<FJsonObject>&) -> FString
	{
		return FString();
	};
	Registry.RegisterCheck(TEXT("test_tool.test_action"), MoveTemp(Spec));
	TestNotNull(TEXT("custom check registered"), Registry.FindCheck(TEXT("test_tool"), TEXT("test_action")));
	return true;
}

#endif // WITH_AUTOMATION_TESTS
