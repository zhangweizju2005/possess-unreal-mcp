// McpDispatchPipeline.cpp — ordered middleware runner + built-in stages.

#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/Middleware/McpActivityLog.h"
#include "MCP/Middleware/McpPreconditionStage.h"
#include "MCP/Middleware/McpReadbackStage.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpToolCatalog.h"
#include "MCP/McpToolPolicy.h"
#include "McpAutomationBridgeSubsystem.h"
#include "McpAutomationBridgeGlobals.h"
#if WITH_EDITOR
#include "Editor.h"
#endif
#include "HAL/PlatformTime.h"
#include "Misc/ScopeLock.h"

DEFINE_LOG_CATEGORY_STATIC(LogMcpDispatch, Log, All);

namespace
{
	thread_local FMcpCallContext* GActiveMcpCallContext = nullptr;
}

FMcpCallContext* FMcpDispatchPipeline::GetActiveContext()
{
	return GActiveMcpCallContext;
}

FMcpDispatchPipeline& FMcpDispatchPipeline::Get()
{
	static FMcpDispatchPipeline Instance;
	return Instance;
}

void FMcpDispatchPipeline::AddStage(FName Name, int32 Order, FMcpStageFn Fn)
{
	FScopeLock Lock(&Mutex);
	for (FStageEntry& Entry : Stages)
	{
		if (Entry.Name == Name)
		{
			Entry.Order = Order;
			Entry.Fn = MoveTemp(Fn);
			return;
		}
	}
	FStageEntry Entry;
	Entry.Name = Name;
	Entry.Order = Order;
	Entry.Fn = MoveTemp(Fn);
	Stages.Add(MoveTemp(Entry));
}

void FMcpDispatchPipeline::RemoveStage(FName Name)
{
	FScopeLock Lock(&Mutex);
	Stages.RemoveAll([Name](const FStageEntry& Entry) { return Entry.Name == Name; });
}

void FMcpDispatchPipeline::AddHook(FName Name, int32 Order, FStageHooks InHooks)
{
	FScopeLock Lock(&Mutex);
	for (FHookEntry& Entry : Hooks)
	{
		if (Entry.Name == Name)
		{
			Entry.Order = Order;
			Entry.Hooks = MoveTemp(InHooks);
			return;
		}
	}
	FHookEntry Entry;
	Entry.Name = Name;
	Entry.Order = Order;
	Entry.Hooks = MoveTemp(InHooks);
	Hooks.Add(MoveTemp(Entry));
}

bool FMcpDispatchPipeline::Run(FMcpCallContext& Ctx, const FMcpExecutorFn& Executor)
{
	EnsureBuiltinStages();

	TArray<FStageEntry> LocalStages;
	TArray<FHookEntry> LocalHooks;
	{
		FScopeLock Lock(&Mutex);
		LocalStages = Stages;
		LocalHooks = Hooks;
	}
	LocalStages.Sort([](const FStageEntry& A, const FStageEntry& B)
	{
		if (A.Order != B.Order) return A.Order < B.Order;
		return A.Name.LexicalLess(B.Name);
	});
	LocalHooks.Sort([](const FHookEntry& A, const FHookEntry& B)
	{
		if (A.Order != B.Order) return A.Order < B.Order;
		return A.Name.LexicalLess(B.Name);
	});

	const double StartSeconds = FPlatformTime::Seconds();

	struct FActiveContextScope
	{
		FMcpCallContext* Previous = nullptr;
		explicit FActiveContextScope(FMcpCallContext* Ctx)
		{
			Previous = GActiveMcpCallContext;
			GActiveMcpCallContext = Ctx;
		}
		~FActiveContextScope()
		{
			GActiveMcpCallContext = Previous;
		}
	} ActiveScope(&Ctx);

	// Pre stages (Order < Execute).
	for (const FStageEntry& Stage : LocalStages)
	{
		if (Stage.Order >= StageExecute)
		{
			break;
		}
		if (Stage.Fn && !Stage.Fn(Ctx))
		{
			Ctx.bAborted = true;
			break;
		}
	}

	// Before hooks (e.g. readback snapshot, transaction begin) — all hooks, in
	// ascending Order, act as wrappers around the executor.
	if (!Ctx.bAborted)
	{
		for (const FHookEntry& Hook : LocalHooks)
		{
			if (Hook.Hooks.Before && !Hook.Hooks.Before(Ctx))
			{
				Ctx.bAborted = true;
				break;
			}
		}
	}

	// Terminal executor.
	if (!Ctx.bAborted && Executor)
	{
		Ctx.bExecuted = true;
		const bool bOk = Executor(Ctx);
		if (!bOk)
		{
			Ctx.bSucceeded = false;
		}
	}

	// After hooks (transaction commit/cancel, readback verify) in reverse order,
	// then post stages.
	for (int32 HookIdx = LocalHooks.Num() - 1; HookIdx >= 0; --HookIdx)
	{
		if (LocalHooks[HookIdx].Hooks.After)
		{
			LocalHooks[HookIdx].Hooks.After(Ctx);
		}
	}
	for (const FStageEntry& Stage : LocalStages)
	{
		if (Stage.Order > StageExecute && Stage.Fn)
		{
			Stage.Fn(Ctx);
		}
	}

	const double DurationMs = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
	FMcpActivityLog::Get().Record(Ctx.Tool, Ctx.Action, DurationMs, Ctx.bSucceeded, Ctx.ErrorCode, Ctx.SessionId);
	return Ctx.bExecuted && !Ctx.bAborted;
}

bool FMcpDispatchPipeline::RunCall(FMcpCall& Call, FMcpCallContext& Ctx)
{
	if (Ctx.Tool.IsEmpty())
	{
		Ctx.Tool = Call.GetDecl().Tool ? FString(Call.GetDecl().Tool) : FString();
	}
	if (Ctx.Action.IsEmpty())
	{
		Ctx.Action = Call.GetDecl().Action ? FString(Call.GetDecl().Action) : FString();
	}
	FMcpExecutorFn Executor = [&Call](FMcpCallContext& InCtx) -> bool
	{
		if (!InCtx.Subsystem)
		{
			return false;
		}
		return Call.Execute(*InCtx.Subsystem, InCtx.RequestId, InCtx.Payload, InCtx.ResponseHandle);
	};
	return Run(Ctx, Executor);
}

void FMcpDispatchPipeline::EnsureBuiltinStages()
{
	{
		FScopeLock Lock(&Mutex);
		if (bBuiltinsRegistered)
		{
			return;
		}
		bBuiltinsRegistered = true;
	}

	// StagePolicy: safety-net policy evaluation for calls that bypassed the
	// transport gate (e.g. batch sub-calls).
	AddStage(TEXT("Policy"), StagePolicy, [](FMcpCallContext& Ctx) -> bool
	{
		if (Ctx.bDryRun)
		{
			return true;
		}
		const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(Ctx.Tool, Ctx.Action);
		if (!Decl)
		{
			return true;
		}
		const TSharedPtr<const FMcpToolPolicy> Policy = FMcpToolPolicy::GetCurrent();
		if (!Policy.IsValid())
		{
			return true;
		}
		const FMcpToolPolicy::EVerdict Verdict = Policy->Evaluate(*Decl);
		if (Verdict == FMcpToolPolicy::EVerdict::Allowed)
		{
			return true;
		}
		Ctx.ErrorCode = TEXT("POLICY_REFUSED");
		const TSharedRef<FJsonObject> Envelope = Policy->MakeRefusalEnvelope(Ctx.Tool, Ctx.Action, Verdict);
		Envelope->TryGetStringField(TEXT("message"), Ctx.Message);
		if (Ctx.Subsystem)
		{
			Ctx.Subsystem->SendAutomationError(Ctx.ResponseHandle, Ctx.RequestId, Ctx.Message, TEXT("POLICY_REFUSED"));
		}
		UE_LOG(LogMcpDispatch, Warning, TEXT("Policy stage refused %s.%s (%s)"),
			*Ctx.Tool, *Ctx.Action, FMcpToolPolicy::VerdictToString(Verdict));
		return false;
	});

	// StagePie: refuse state-mutating asset/class edits while PIE is active
	// unless the payload carries force:true.
	AddStage(TEXT("PieSafety"), StagePie, [](FMcpCallContext& Ctx) -> bool
	{
#if WITH_EDITOR
		if (!GEditor || !GEditor->IsPlaySessionInProgress())
		{
			return true;
		}
		bool bForce = false;
		if (Ctx.Payload.IsValid())
		{
			Ctx.Payload->TryGetBoolField(TEXT("force"), bForce);
		}
		if (bForce)
		{
			return true;
		}
		const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(Ctx.Tool, Ctx.Action);
		if (!Decl || !Decl->bMutating)
		{
			return true;
		}
		// Code-execution actions (execute_python): during PIE refuse mutations
		// that would change compiled classes or save — same guard UEAgent applies
		// to Python scripts (a script that compiles/saves under PIE leaves PIE
		// with a stale world). force:true still wins above.
		if (Decl->bCodeExec)
		{
			FString Code;
			if (Ctx.Payload.IsValid())
			{
				Ctx.Payload->TryGetStringField(TEXT("code"), Code);
				if (Code.IsEmpty()) Ctx.Payload->TryGetStringField(TEXT("file"), Code);
			}
			const FString LowerCode = Code.ToLower();
			bool bPieUnsafe = false;
			for (const TCHAR* Token : {TEXT("compile_blueprint"), TEXT("save_loaded_asset"), TEXT("save_packages"),
				TEXT("save_current_level"), TEXT("save_map"), TEXT("save_asset"), TEXT("recompile")})
			{
				if (LowerCode.Contains(Token)) { bPieUnsafe = true; break; }
			}
			if (bPieUnsafe)
			{
				Ctx.ErrorCode = TEXT("PIE_SAFETY");
				Ctx.Message = FString::Printf(
					TEXT("%s.%s runs code that compiles/saves assets while PIE is active. Stop PIE first, or pass force:true to bypass (compiling under PIE leaves the play world stale)."),
					*Ctx.Tool, *Ctx.Action);
				if (Ctx.Subsystem)
				{
					Ctx.Subsystem->SendAutomationError(Ctx.ResponseHandle, Ctx.RequestId, Ctx.Message, TEXT("PIE_SAFETY"));
				}
				return false;
			}
			return true;
		}
		const FString ActionLower = Ctx.Action.ToLower();
		static const TArray<FString> PieBlocked = {
			TEXT("compile"), TEXT("save"), TEXT("create_blueprint"), TEXT("recompile"),
			TEXT("delete_asset"), TEXT("create_material"), TEXT("build_lighting")
		};
		bool bBlocked = false;
		for (const FString& Token : PieBlocked)
		{
			if (ActionLower.Contains(Token))
			{
				bBlocked = true;
				break;
			}
		}
		if (!bBlocked)
		{
			return true;
		}
		Ctx.ErrorCode = TEXT("PIE_SAFETY");
		Ctx.Message = FString::Printf(
			TEXT("%s.%s mutates editor assets/classes while PIE is active. Stop PIE first, or pass force:true to bypass."),
			*Ctx.Tool, *Ctx.Action);
		if (Ctx.Subsystem)
		{
			Ctx.Subsystem->SendAutomationError(Ctx.ResponseHandle, Ctx.RequestId, Ctx.Message, TEXT("PIE_SAFETY"));
		}
		return false;
#else
		return true;
#endif
	});

	// StageTransaction: wrap mutating transactional calls in one undo step.
	// Uses Before/After hooks so the transaction spans the executor only.
	AddHook(TEXT("Transaction"), StageTransaction, {
		[](FMcpCallContext& Ctx) -> bool
		{
#if WITH_EDITOR
			if (!GEditor || Ctx.bFromBatch || Ctx.bDryRun)
			{
				return true;
			}
			const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(Ctx.Tool, Ctx.Action);
			if (!Decl || !Decl->bMutating || !Decl->bTransactional)
			{
				return true;
			}
			if (Decl->bCodeExec)
			{
				return true; // scripts manage their own edits; avoid nested transactions
			}
			if (!GEditor->CanTransact() || GIsTransacting)
			{
				return true;
			}
			Ctx.TransactionIndex = GEditor->BeginTransaction(FText::FromString(FString::Printf(TEXT("Possess: %s.%s"), *Ctx.Tool, *Ctx.Action)));
			Ctx.bTransactionOpened = true;
			return true;
#else
			return true;
#endif
		},
		[](FMcpCallContext& Ctx) -> bool
		{
#if WITH_EDITOR
			if (GEditor && Ctx.TransactionIndex >= 0)
			{
				if (!Ctx.bSucceeded && !Ctx.ErrorCode.IsEmpty())
				{
					GEditor->CancelTransaction(Ctx.TransactionIndex);
				}
				else
				{
					GEditor->EndTransaction();
					Ctx.bTransactionEnded = true;
				}
				Ctx.TransactionIndex = -1;
			}
#endif
			return true;
		}
	});

	// Precondition stage (WS-5a): constraint-derived checks (intRange,
	// nameLike, vectorShape, double-slash content paths, null rules).
	McpPreconditionStage::Register();

	// Readback stage (WS-5b): before-snapshot hook + post-execute verification,
	// plus the built-in spec registry.
	McpReadbackStage::Register();

	// StageActivity is recorded by Run() itself after execution.
}
