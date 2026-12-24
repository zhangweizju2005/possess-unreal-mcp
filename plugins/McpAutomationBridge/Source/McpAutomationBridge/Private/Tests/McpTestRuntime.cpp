// =============================================================================
// McpTestRuntime.cpp
// =============================================================================
// WS-4 runtime verification tool registrations (schema/catalog presence).

#include "Misc/AutomationTest.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpToolCatalog.h"
#include "MCP/McpToolPolicy.h"

#if WITH_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpRuntimeRegistrationsTest, "Mcp.Runtime.Registrations",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpRuntimeRegistrationsTest::RunTest(const FString& Parameters)
{
	FMcpToolCatalog::Refresh();
	const TSharedPtr<const FMcpToolCatalog> Catalog = FMcpToolCatalog::GetCurrent();
	TestTrue(TEXT("catalog available"), Catalog.IsValid());
	if (!Catalog.IsValid())
	{
		return false;
	}

	const TCHAR* Expected[] = {
		TEXT("pie_state"), TEXT("pie_start"), TEXT("pie_stop"), TEXT("pie_actors"),
		TEXT("pie_input"), TEXT("pie_travel"), TEXT("pie_walk_to"),
		TEXT("world_audit"), TEXT("ui_state"), TEXT("screenshot"), TEXT("image_stats"),
		TEXT("game_run"), TEXT("game_run_status"),
		TEXT("perf_capture"), TEXT("perf_scene"), TEXT("perf_gpu_profile"),
		TEXT("ui_click"), TEXT("ui_key"), TEXT("ui_input_audit"),
		TEXT("widget_render"), TEXT("text_overflow_audit"),
		TEXT("savegame_get"), TEXT("savegame_set"),
		TEXT("level_audit"), TEXT("image_compare")
	};

	for (const TCHAR* Action : Expected)
	{
		const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), Action);
		TestNotNull(FString::Printf(TEXT("runtime.%s decl registered"), Action), Decl);
		const TSharedPtr<const FMcpCatalogEntry> Entry = Catalog->FindEntry(TEXT("runtime"), Action);
		TestTrue(FString::Printf(TEXT("runtime.%s catalog entry"), Action), Entry.IsValid());
	}

	// Spot-check a mutating flag.
	const FMcpCallDecl* StartDecl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("pie_start"));
	if (StartDecl)
	{
		TestTrue(TEXT("pie_start mutating"), EnumHasAnyFlags(StartDecl->Flags, EMcpCallFlags::Mutating));
	}

	// game_run_status used to be registered with a null schema lambda; the
	// registration guard must keep it (and the whole module) loadable.
	TestNotNull(TEXT("game_run_status decl registered"),
		FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("game_run_status")));

	// pie_walk_to without coordinates used to move the pawn to the origin.
	const FMcpCallDecl* WalkDecl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("pie_walk_to"));
	if (WalkDecl)
	{
		for (const TCHAR* Required : {TEXT("x"), TEXT("y"), TEXT("z")})
		{
			const FMcpParamDecl* Param = WalkDecl->Params.FindByPredicate(
				[Required](const FMcpParamDecl& P) { return P.Name && FString(P.Name) == Required; });
			TestNotNull(FString::Printf(TEXT("pie_walk_to.%s declared"), Required), Param);
			if (Param)
			{
				TestTrue(FString::Printf(TEXT("pie_walk_to.%s required"), Required), Param->bRequired);
			}
		}
	}

	// Code execution is opt-in by default.
	TestFalse(TEXT("code exec denied by default"), FMcpPolicyConfig().bAllowCodeExec);

	// runtime-ui/audit family: required params and code-exec/read-only flags.
	const FMcpCallDecl* ClickDecl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("ui_click"));
	if (TestNotNull(TEXT("ui_click decl"), ClickDecl))
	{
		const FMcpParamDecl* Btn = ClickDecl->Params.FindByPredicate(
			[](const FMcpParamDecl& P) { return P.Name && FString(P.Name) == TEXT("button"); });
		if (TestNotNull(TEXT("ui_click.button declared"), Btn))
		{
			TestTrue(TEXT("ui_click.button required"), Btn->bRequired);
		}
		TestTrue(TEXT("ui_click mutating"), EnumHasAnyFlags(ClickDecl->Flags, EMcpCallFlags::Mutating));
	}
	const FMcpCallDecl* SetDecl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("savegame_set"));
	if (TestNotNull(TEXT("savegame_set decl"), SetDecl))
	{
		TestTrue(TEXT("savegame_set mutating"), EnumHasAnyFlags(SetDecl->Flags, EMcpCallFlags::Mutating));
	}
	const FMcpCallDecl* CompareDecl = FMcpCallRegistry::Get().FindDecl(TEXT("runtime"), TEXT("image_compare"));
	if (TestNotNull(TEXT("image_compare decl"), CompareDecl))
	{
		TestTrue(TEXT("image_compare reads only"), !EnumHasAnyFlags(CompareDecl->Flags, EMcpCallFlags::Mutating));
	}
	const FMcpCallDecl* SelftestDecl = FMcpCallRegistry::Get().FindDecl(TEXT("system_control"), TEXT("contract_selftest"));
	TestNotNull(TEXT("system_control.contract_selftest decl"), SelftestDecl);
	return true;
}

#endif // WITH_AUTOMATION_TESTS
