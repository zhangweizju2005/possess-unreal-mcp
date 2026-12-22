// =============================================================================
// McpTestPipeline.cpp
// =============================================================================
// WS-3 middleware tests: stage ordering, short-circuit on refusal, activity
// ring recording. Runs without editor world state under `Automation RunTests
// Mcp.Middleware`.

#include "Misc/AutomationTest.h"
#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/Middleware/McpActivityLog.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpToolPolicy.h"

#if WITH_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPipelineOrderingTest, "Mcp.Middleware.PipelineOrdering",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPipelineOrderingTest::RunTest(const FString& Parameters)
{
	FMcpDispatchPipeline& Pipeline = FMcpDispatchPipeline::Get();
	Pipeline.EnsureBuiltinStages();

	TArray<FString> Trace;
	Pipeline.AddStage(TEXT("TestA"), 350, [&Trace](FMcpCallContext&) -> bool { Trace.Add(TEXT("A")); return true; });
	Pipeline.AddStage(TEXT("TestB"), 650, [&Trace](FMcpCallContext&) -> bool { Trace.Add(TEXT("B")); return true; });

	FMcpCallContext Ctx;
	Ctx.Tool = TEXT("inspect");
	Ctx.Action = TEXT("runtime_report");
	Ctx.bFromBatch = true; // skip transaction hooks in this test

	bool bExecuted = false;
	const bool bOk = Pipeline.Run(Ctx, [&Trace, &bExecuted](FMcpCallContext&) -> bool
	{
		Trace.Add(TEXT("Exec"));
		bExecuted = true;
		return true;
	});

	TestTrue(TEXT("pipeline ok"), bOk);
	TestTrue(TEXT("executor ran"), bExecuted);
	const int32 IndexA = Trace.Find(TEXT("A"));
	const int32 IndexExec = Trace.Find(TEXT("Exec"));
	const int32 IndexB = Trace.Find(TEXT("B"));
	TestTrue(TEXT("A before Exec"), IndexA >= 0 && IndexExec >= 0 && IndexA < IndexExec);
	TestTrue(TEXT("B after Exec"), IndexB >= 0 && IndexExec >= 0 && IndexExec < IndexB);
	Pipeline.RemoveStage(TEXT("TestA"));
	Pipeline.RemoveStage(TEXT("TestB"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpPipelineShortCircuitTest, "Mcp.Middleware.PipelineShortCircuit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpPipelineShortCircuitTest::RunTest(const FString& Parameters)
{
	FMcpDispatchPipeline& Pipeline = FMcpDispatchPipeline::Get();
	bool bAfterRan = false;
	Pipeline.AddStage(TEXT("TestBlock"), 150, [](FMcpCallContext& Ctx) -> bool
	{
		Ctx.ErrorCode = TEXT("TEST_BLOCK");
		return false;
	});
	Pipeline.AddStage(TEXT("TestAfter"), 750, [&bAfterRan](FMcpCallContext&) -> bool
	{
		bAfterRan = true;
		return true;
	});

	FMcpCallContext Ctx;
	Ctx.Tool = TEXT("inspect");
	Ctx.Action = TEXT("runtime_report");
	bool bExecuted = false;
	const bool bOk = Pipeline.Run(Ctx, [&bExecuted](FMcpCallContext&) -> bool
	{
		bExecuted = true;
		return true;
	});
	TestFalse(TEXT("pipeline aborted"), bOk);
	TestFalse(TEXT("executor skipped"), bExecuted);
	TestTrue(TEXT("post stage still runs"), bAfterRan);
	Pipeline.RemoveStage(TEXT("TestBlock"));
	Pipeline.RemoveStage(TEXT("TestAfter"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpActivityLogTest, "Mcp.Middleware.ActivityLog",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpActivityLogTest::RunTest(const FString& Parameters)
{
	FMcpActivityLog& Log = FMcpActivityLog::Get();
	const int32 Before = Log.TotalRecorded();
	Log.Record(TEXT("inspect"), TEXT("get_level_details"), 12.5, true, FString(), TEXT("session-1"));
	TestEqual(TEXT("total recorded +1"), Log.TotalRecorded(), Before + 1);
	const TArray<FMcpActivityEntry> Recent = Log.Recent(1);
	TestEqual(TEXT("recent one entry"), Recent.Num(), 1);
	if (Recent.Num() == 1)
	{
		TestEqual(TEXT("recent tool"), Recent[0].Tool, FString(TEXT("inspect")));
		TestEqual(TEXT("recent ok"), Recent[0].bOk, true);
	}
	return true;
}

#endif // WITH_AUTOMATION_TESTS
