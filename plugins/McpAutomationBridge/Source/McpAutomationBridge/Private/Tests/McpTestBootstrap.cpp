// =============================================================================
// McpTestBootstrap.cpp
// =============================================================================
// WS-0 baseline automation test for the MCP bridge contract surface.
//
// Asserts the published tool registry and the schema-from-decls action
// registry are populated after startup, and that a derived action decl has
// the expected shape. Runs under `Automation RunTests Mcp.Automation`.
// =============================================================================

#include "Misc/AutomationTest.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpToolRegistry.h"

#if WITH_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMcpBootstrapContractTest, "Mcp.Automation.Bootstrap",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpBootstrapContractTest::RunTest(const FString& Parameters)
{
    // 22 canonical facade tools registered by McpTool_*.cpp static init.
    FMcpToolRegistry& Tools = FMcpToolRegistry::Get();
    TestEqual(TEXT("tool count"), Tools.GetToolCount(), 22);
    for (const FString& Name : Tools.GetToolNames())
    {
        TestNotNull(TEXT("tool definition present"), Tools.FindTool(Name));
    }

    // Schema-from-decls registry populated by the subsystem's registration calls.
    FMcpCallRegistry& Calls = FMcpCallRegistry::Get();
    TestTrue(TEXT("many action declarations registered"), Calls.NumDecls() >= 1000);

    // A known action resolves to a decl with its tool/action pair.
    const FMcpCallDecl* Decl = Calls.FindDecl(TEXT("inspect"), TEXT("runtime_report"));
    TestNotNull(TEXT("inspect.runtime_report decl"), Decl);
    if (Decl)
    {
        TestEqual(TEXT("decl tool"), FString(Decl->Tool), FString(TEXT("inspect")));
        TestEqual(TEXT("decl action"), FString(Decl->Action), FString(TEXT("runtime_report")));
    }
    return true;
}

#endif // WITH_AUTOMATION_TESTS
