// =============================================================================
// McpTestContract.cpp
// =============================================================================
// WS-1 contract-kernel automation tests: schema constraints round-trip,
// catalog snapshot/search, policy verdicts, and FMcpResult rendering.
// Run with `Automation RunTests Mcp.Contract`.

#include "Misc/AutomationTest.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpSchemaBuilder.h"
#include "MCP/McpToolCatalog.h"
#include "MCP/McpToolPolicy.h"
#include "MCP/McpJsonRpc.h"

#if WITH_AUTOMATION_TESTS

namespace
{
	void McpTestContractSchemaFn(FMcpSchemaBuilder& B)
	{
		B.String(TEXT("targetName"), TEXT("Actor to target"))
		 .NameLike()
		 .MaxLength(64)
		 .Default(TEXT("WorldSettings"))
		 .AliasOf(TEXT("actorName"))
		 .String(TEXT("mode"), TEXT("Operation mode"))
		 .Enum({TEXT("spawn"), TEXT("delete")})
		 .Integer(TEXT("count"), TEXT("How many"))
		 .IntRange(1, 100)
		 .Minimum(1)
		 .Maximum(100)
		 .Number(TEXT("vector"), TEXT("Location"))
		 .VectorShape(EMcpVectorShape::Vector)
		 .Required({TEXT("targetName")});
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpContractSchemaConstraintsTest, "Mcp.Contract.SchemaConstraints",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpContractSchemaConstraintsTest::RunTest(const FString& Parameters)
{
	const FMcpCallDecl& Decl = McpDeriveDecl(TEXT("test_tool"), TEXT("constrained"),
		EMcpCallFlags::Mutating, &McpTestContractSchemaFn);

	TestEqual(TEXT("param count"), Decl.Params.Num(), 4);
	const FMcpParamDecl* Target = nullptr;
	const FMcpParamDecl* Mode = nullptr;
	const FMcpParamDecl* Count = nullptr;
	const FMcpParamDecl* Vector = nullptr;
	for (const FMcpParamDecl& Param : Decl.Params)
	{
		if (!Param.Name) continue;
		const FString Name(Param.Name);
		if (Name == TEXT("targetName")) Target = &Param;
		else if (Name == TEXT("mode")) Mode = &Param;
		else if (Name == TEXT("count")) Count = &Param;
		else if (Name == TEXT("vector")) Vector = &Param;
	}

	TestNotNull(TEXT("targetName param"), Target);
	if (Target)
	{
		TestTrue(TEXT("required"), Target->bRequired);
		TestTrue(TEXT("nameLike"), Target->bNameLike);
		TestEqual(TEXT("maxLength"), Target->MaxLength, 64);
		TestEqual(TEXT("aliasOf"), Target->AliasOf ? FString(Target->AliasOf) : FString(), FString(TEXT("actorName")));
		TestEqual(TEXT("defaultJson"), Target->DefaultJson ? FString(Target->DefaultJson) : FString(), FString(TEXT("\"WorldSettings\"")));
	}
	TestNotNull(TEXT("mode param"), Mode);
	if (Mode)
	{
		TestEqual(TEXT("enum count"), Mode->EnumValues.Num(), 2);
		if (Mode->EnumValues.Num() == 2)
		{
			TestEqual(TEXT("enum value 0"), FString(Mode->EnumValues[0]), FString(TEXT("spawn")));
			TestEqual(TEXT("enum value 1"), FString(Mode->EnumValues[1]), FString(TEXT("delete")));
		}
	}
	TestNotNull(TEXT("count param"), Count);
	if (Count)
	{
		TestTrue(TEXT("hasIntRange"), Count->bHasIntRange);
		TestEqual(TEXT("intRange min"), Count->IntRangeMin, 1.0);
		TestEqual(TEXT("intRange max"), Count->IntRangeMax, 100.0);
		TestTrue(TEXT("hasMinimum"), Count->bHasMinimum);
		TestTrue(TEXT("hasMaximum"), Count->bHasMaximum);
	}
	TestNotNull(TEXT("vector param"), Vector);
	if (Vector)
	{
		TestEqual(TEXT("vectorShape"), static_cast<int32>(Vector->VectorShape), static_cast<int32>(EMcpVectorShape::Vector));
	}

	// Action annotations derived from flags.
	TestTrue(TEXT("mutating"), Decl.bMutating);
	TestTrue(TEXT("transactional"), Decl.bTransactional);
	TestFalse(TEXT("readOnly false"), Decl.bReadOnly);
	TestEqual(TEXT("domain defaults to tool"), Decl.Domain ? FString(Decl.Domain) : FString(), FString(TEXT("test_tool")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpContractCatalogTest, "Mcp.Contract.Catalog",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpContractCatalogTest::RunTest(const FString& Parameters)
{
	FMcpToolCatalog::Refresh();
	TSharedPtr<const FMcpToolCatalog> Catalog = FMcpToolCatalog::GetCurrent();
	TestTrue(TEXT("catalog present"), Catalog.IsValid());
	if (!Catalog.IsValid())
	{
		return false;
	}

	TestTrue(TEXT("catalog has entries"), Catalog->NumEntries() >= 1000);
	TestNotNull(TEXT("known action found"), Catalog->Find(TEXT("inspect"), TEXT("runtime_report")));
	TestNull(TEXT("unknown action missing"), Catalog->Find(TEXT("inspect"), TEXT("no_such_action_zzz")));

	const TArray<FString> Domains = Catalog->Domains();
	TestTrue(TEXT("domains non-empty"), Domains.Num() > 0);
	TestTrue(TEXT("domains include inspect"), Domains.Contains(TEXT("inspect")));

	const TArray<TSharedPtr<const FMcpCatalogEntry>> Hits = Catalog->Search(TEXT("runtime report"), 10);
	TestTrue(TEXT("search returns hits"), Hits.Num() > 0);
	if (Hits.Num() > 0)
	{
		bool bFoundRuntimeReport = false;
		for (const auto& Hit : Hits)
		{
			if (Hit->Tool == TEXT("inspect") && Hit->Action == TEXT("runtime_report"))
			{
				bFoundRuntimeReport = true;
				break;
			}
		}
		TestTrue(TEXT("search finds inspect.runtime_report"), bFoundRuntimeReport);
	}

	TestTrue(TEXT("core flag derives from tool category"), Catalog->IsCore(TEXT("inspect"), TEXT("runtime_report")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpContractPolicyTest, "Mcp.Contract.Policy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpContractPolicyTest::RunTest(const FString& Parameters)
{
	FMcpCallDecl MutDecl;
	MutDecl.Tool = TEXT("control_actor");
	MutDecl.Action = TEXT("spawn");
	MutDecl.Domain = TEXT("control_actor");
	MutDecl.Flags = EMcpCallFlags::Mutating | EMcpCallFlags::RequiresEditor;
	MutDecl.bMutating = true;
	MutDecl.bTransactional = true;

	FMcpCallDecl CodeDecl;
	CodeDecl.Tool = TEXT("system_control");
	CodeDecl.Action = TEXT("execute_python");
	CodeDecl.Domain = TEXT("system_control");
	CodeDecl.Flags = EMcpCallFlags::Mutating | EMcpCallFlags::CodeExec;
	CodeDecl.bMutating = true;
	CodeDecl.bCodeExec = true;

	FMcpPolicyConfig Config;
	FMcpToolPolicy::SetRuntimePolicy(Config);
	TestEqual(TEXT("default allowed"),
		static_cast<int32>(FMcpToolPolicy::GetCurrent()->Evaluate(MutDecl)),
		static_cast<int32>(FMcpToolPolicy::EVerdict::Allowed));

	Config.bReadOnly = true;
	FMcpToolPolicy::SetRuntimePolicy(Config);
	TestEqual(TEXT("read-only refuses mutation"),
		static_cast<int32>(FMcpToolPolicy::GetCurrent()->Evaluate(MutDecl)),
		static_cast<int32>(FMcpToolPolicy::EVerdict::ReadOnly));

	Config.bReadOnly = false;
	Config.DisabledDomains.Add(TEXT("control_actor"));
	FMcpToolPolicy::SetRuntimePolicy(Config);
	TestEqual(TEXT("disabled domain"),
		static_cast<int32>(FMcpToolPolicy::GetCurrent()->Evaluate(MutDecl)),
		static_cast<int32>(FMcpToolPolicy::EVerdict::DisabledDomain));

	Config.DisabledDomains.Empty();
	Config.DisabledTools.Add(TEXT("control_actor.spawn"));
	FMcpToolPolicy::SetRuntimePolicy(Config);
	TestEqual(TEXT("disabled tool"),
		static_cast<int32>(FMcpToolPolicy::GetCurrent()->Evaluate(MutDecl)),
		static_cast<int32>(FMcpToolPolicy::EVerdict::DisabledTool));

	Config = FMcpPolicyConfig();
	Config.bAllowCodeExec = false;
	FMcpToolPolicy::SetRuntimePolicy(Config);
	TestEqual(TEXT("code exec disabled"),
		static_cast<int32>(FMcpToolPolicy::GetCurrent()->Evaluate(CodeDecl)),
		static_cast<int32>(FMcpToolPolicy::EVerdict::CodeExecution));

	const TSharedRef<FJsonObject> Envelope =
		FMcpToolPolicy::GetCurrent()->MakeRefusalEnvelope(TEXT("system_control"), TEXT("execute_python"),
			FMcpToolPolicy::EVerdict::CodeExecution);
	TestEqual(TEXT("refusal error code"), Envelope->GetStringField(TEXT("errorCode")), FString(TEXT("POLICY_REFUSED")));
	TestEqual(TEXT("refusal verdict"), Envelope->GetStringField(TEXT("policyVerdict")), FString(TEXT("code_execution_disabled")));
	TestFalse(TEXT("refusal success=false"), Envelope->GetBoolField(TEXT("success")));

	// Restore the default runtime policy so later tests are not affected.
	FMcpToolPolicy::SetRuntimePolicy(FMcpPolicyConfig());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMcpContractResultTest, "Mcp.Contract.Result",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpContractResultTest::RunTest(const FString& Parameters)
{
	FMcpResult Ok = FMcpResult::Ok(MakeShared<FJsonObject>(), TEXT("done"));
	auto Data = MakeShared<FJsonObject>();
	Data->SetNumberField(TEXT("value"), 7);
	Ok.Data = Data;
	Ok.Images.Add(FMcpImageBlock{TEXT("image/png"), TEXT("iVBORw0KGgo=")});
	const TSharedPtr<FJsonObject> OkJson = FMcpJsonRpc::BuildToolResult(Ok);
	TestFalse(TEXT("ok isError false"), OkJson->GetBoolField(TEXT("isError")));
	const TArray<TSharedPtr<FJsonValue>>& OkContent = OkJson->GetArrayField(TEXT("content"));
	TestEqual(TEXT("ok content blocks"), OkContent.Num(), 2);
	if (OkContent.Num() == 2)
	{
		const TSharedPtr<FJsonObject> TextBlock = OkContent[0]->AsObject();
		const TSharedPtr<FJsonObject> ImageBlock = OkContent[1]->AsObject();
		TestEqual(TEXT("first block text"), TextBlock->GetStringField(TEXT("type")), FString(TEXT("text")));
		TestEqual(TEXT("second block image"), ImageBlock->GetStringField(TEXT("type")), FString(TEXT("image")));
		TestEqual(TEXT("image mime"), ImageBlock->GetStringField(TEXT("mimeType")), FString(TEXT("image/png")));
		TestEqual(TEXT("image data"), ImageBlock->GetStringField(TEXT("data")), FString(TEXT("iVBORw0KGgo=")));
	}

	FMcpResult Err = FMcpResult::Error(TEXT("POLICY_REFUSED"), TEXT("denied"));
	const TSharedPtr<FJsonObject> ErrJson = FMcpJsonRpc::BuildToolResult(Err);
	TestTrue(TEXT("err isError true"), ErrJson->GetBoolField(TEXT("isError")));
	const TSharedPtr<FJsonObject> Structured = ErrJson->GetObjectField(TEXT("structuredContent"));
	TestFalse(TEXT("err success=false"), Structured->GetBoolField(TEXT("success")));
	TestEqual(TEXT("err errorCode"), Structured->GetStringField(TEXT("errorCode")), FString(TEXT("POLICY_REFUSED")));
	return true;
}

#endif // WITH_AUTOMATION_TESTS
