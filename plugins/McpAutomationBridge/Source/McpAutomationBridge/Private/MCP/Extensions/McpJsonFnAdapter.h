// McpJsonFnAdapter.h — register function-style tools without touching the
// central McpCalls.h hub (WS-3 contract).
//
// The adapter creates an FMcpCall_JsonFn whose schema is authored from a
// JSON fragment string (built by FMcpSchemaBuilder::Build and serialized, or
// composed by the caller) and whose Run() invokes the supplied FMcpJsonFn.
// Handlers return FMcpResult; the adapter renders it through BuildToolResult
// (including optional image blocks).

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpResult.h"

using FMcpJsonFn = TFunction<FMcpResult(const TSharedPtr<FJsonObject>& Args)>;
using FMcpJsonFnContext = TFunction<FMcpResult(const TSharedPtr<FJsonObject>& Args, class UMcpAutomationBridgeSubsystem& Subsystem, const FString& RequestId)>;

class MCPAUTOMATIONBRIDGE_API FMcpCall_JsonFn : public FMcpCall
{
public:
	FMcpCall_JsonFn(FString InTool, FString InAction, FString InDescription,
		TSharedPtr<FJsonObject> InSchema, EMcpCallFlags InFlags, FMcpJsonFn InFn);
	FMcpCall_JsonFn(FString InTool, FString InAction, FString InDescription,
		TSharedPtr<FJsonObject> InSchema, EMcpCallFlags InFlags, FMcpJsonFnContext InCtxFn);

	virtual const FMcpCallDecl& GetDecl() const override { return Decl; }
	virtual void AppendSchema(FMcpSchemaBuilder& Builder) const override;

protected:
	virtual bool Run(class UMcpAutomationBridgeSubsystem& Subsystem, const FString& RequestId,
		const TSharedPtr<FJsonObject>& Payload, FMcpResponseHandle ResponseHandle) override;

private:
	FString ToolName;
	FString ActionName;
	FString Description;
	TSharedPtr<FJsonObject> Schema;
	EMcpCallFlags Flags;
	FMcpJsonFn Fn;
	FMcpJsonFnContext CtxFn;
	TSharedPtr<FJsonObject> SchemaFragment;
	FMcpCallDecl Decl;
};

/**
 * Register a function-style tool into FMcpCallRegistry.
 * @param Tool       tool name (facade)
 * @param Action     action name
 * @param Description one-line tool description (shown by find_tools/describe_tool)
 * @param Schema     input schema object (properties + required); action param is optional
 * @param Flags      action flags (Mutating/RequiresEditor/...)
 * @param Fn         implementation returning FMcpResult
 */
class MCPAUTOMATIONBRIDGE_API FMcpJsonFnRegistry
{
public:
	static void RegisterJsonFnTool(const FString& Tool, const FString& Action,
		const FString& Description, const TSharedPtr<FJsonObject>& Schema,
		EMcpCallFlags Flags, FMcpJsonFn Fn);

	/** Context-aware variant: fn receives the subsystem + RequestId (for
	 *  delegating to existing handlers such as run_ubt). */
	static void RegisterJsonFnToolCtx(const FString& Tool, const FString& Action,
		const FString& Description, const TSharedPtr<FJsonObject>& Schema,
		EMcpCallFlags Flags, FMcpJsonFnContext CtxFn);
};
