// McpDispatchPipeline.h — ordered middleware around action dispatch (WS-3).
//
// Stages run in ascending Order before the terminal executor (Order 500).
// A stage returning false short-circuits the call (it must have responded or
// refused). The executor performs the actual FMcpCall::Execute / JsonFn call.
//
// Stage order constants (contract):
//   Policy=100, Pie=200, Precondition=300, Transaction=400, Execute=500,
//   Readback=600, Image=700, Activity=800.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "MCP/McpResponseHandle.h"
#include "MCP/McpResult.h"

class UMcpAutomationBridgeSubsystem;
class FMcpCall;

/** Per-dispatch context threaded through every pipeline stage. */
struct FMcpCallContext
{
	FString RequestId;
	FString Tool;
	FString Action;
	FString Domain;
	FString SessionId;
	TSharedPtr<FJsonObject> Payload;
	FMcpResponseHandle ResponseHandle;
	UMcpAutomationBridgeSubsystem* Subsystem = nullptr;

	bool bFromBatch = false;
	bool bDryRun = false;
	int32 TransactionIndex = -1;   // set by the Transaction hook when one is opened
	bool bAborted = false;
	bool bExecuted = false;
	bool bSucceeded = false;
	FString ErrorCode;
	FString Message;

	/** JSON-encoded result payload the executor produced (for activity/readback). */
	TSharedPtr<FJsonObject> ResultData;

	/** Response captured by the subsystem while this context is active (WS-5b
	 *  readback/amend before the final route). */
	bool bResponseCaptured = false;
	bool CapturedSuccess = false;
	FString CapturedMessage;
	FString CapturedErrorCode;
	TSharedPtr<FJsonObject> CapturedResult;

	/** Readback check scratch (before snapshot + final report). */
	TSharedPtr<FJsonObject> ReadbackBefore;
	TSharedPtr<FJsonObject> ReadbackReport;

	/** Transaction bookkeeping (set by the Transaction hook; readback may undo). */
	bool bTransactionOpened = false;
	bool bTransactionEnded = false;
};

using FMcpStageFn = TFunction<bool(FMcpCallContext&)>;
using FMcpExecutorFn = TFunction<bool(FMcpCallContext&)>;

class MCPAUTOMATIONBRIDGE_API FMcpDispatchPipeline
{
public:
	static constexpr int32 StagePolicy = 100;
	static constexpr int32 StagePie = 200;
	static constexpr int32 StagePrecondition = 300;
	static constexpr int32 StageTransaction = 400;
	static constexpr int32 StageExecute = 500;
	static constexpr int32 StageReadback = 600;
	static constexpr int32 StageImage = 700;
	static constexpr int32 StageActivity = 800;

	static FMcpDispatchPipeline& Get();

	/** Register a middleware stage. Duplicate names replace the previous entry. */
	void AddStage(FName Name, int32 Order, FMcpStageFn Fn);

	/** Remove a stage by name (tests / dynamic features). */
	void RemoveStage(FName Name);

	/** Run subtler dispatch phases (e.g. transaction start/finish) as wrappers. */
	struct FStageHooks
	{
		FMcpStageFn Before;
		FMcpStageFn After;
	};
	void AddHook(FName Name, int32 Order, FStageHooks Hooks);

	/** Run all pre-execution stages and the executor, then post stages. */
	bool Run(FMcpCallContext& Ctx, const FMcpExecutorFn& Executor);

	/** Execute one registered FMcpCall through the pipeline. */
	bool RunCall(FMcpCall& Call, FMcpCallContext& Ctx);

	/** True once the built-in stages are registered (idempotent). */
	void EnsureBuiltinStages();

	/** Active context on the current thread while Run() executes (response buffer
	 *  capture); nullptr outside a pipeline run. */
	static FMcpCallContext* GetActiveContext();

private:
	struct FStageEntry
	{
		FName Name;
		int32 Order = 0;
		FMcpStageFn Fn;
	};
	struct FHookEntry
	{
		FName Name;
		int32 Order = 0;
		FStageHooks Hooks;
	};

	FCriticalSection Mutex;
	TArray<FStageEntry> Stages;
	TArray<FHookEntry> Hooks;
	bool bBuiltinsRegistered = false;
};
