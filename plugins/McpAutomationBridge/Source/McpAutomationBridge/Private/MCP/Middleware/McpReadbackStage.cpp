// McpReadbackStage.cpp — write verification hooks + built-in checks (WS-5b).

#include "MCP/Middleware/McpReadbackStage.h"
#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/McpCallRegistry.h"
#include "McpAutomationBridgeSubsystem.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/ConsoleManager.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogMcpReadback, Log, All);

FMcpReadbackRegistry& FMcpReadbackRegistry::Get()
{
	static FMcpReadbackRegistry Instance;
	return Instance;
}

FString FMcpReadbackRegistry::MakeKey(const FString& Tool, const FString& Action)
{
	return Tool.ToLower() + TEXT(".") + Action.ToLower();
}

void FMcpReadbackRegistry::RegisterCheck(const FString& Key, FMcpReadbackSpec Spec)
{
	FScopeLock Lock(&Mutex);
	Checks.Add(Key.ToLower(), MoveTemp(Spec));
}

const FMcpReadbackSpec* FMcpReadbackRegistry::FindCheck(const FString& Tool, const FString& Action) const
{
	FScopeLock Lock(&Mutex);
	return Checks.Find(MakeKey(Tool, Action));
}

namespace
{
	TArray<TSharedPtr<FJsonValue>> Vec3Array(const FVector& V)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		Out.Add(MakeShared<FJsonValueNumber>(V.X));
		Out.Add(MakeShared<FJsonValueNumber>(V.Y));
		Out.Add(MakeShared<FJsonValueNumber>(V.Z));
		return Out;
	}

	bool ReadVec3Field(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field, FVector& Out)
	{
		if (!Obj.IsValid()) return false;
		const TSharedPtr<FJsonObject>* Sub = nullptr;
		if (Obj->TryGetObjectField(Field, Sub) && Sub && Sub->IsValid())
		{
			double X = 0, Y = 0, Z = 0;
			const bool bX = (*Sub)->TryGetNumberField(TEXT("x"), X) || (*Sub)->TryGetNumberField(TEXT("X"), X);
			const bool bY = (*Sub)->TryGetNumberField(TEXT("y"), Y) || (*Sub)->TryGetNumberField(TEXT("Y"), Y);
			const bool bZ = (*Sub)->TryGetNumberField(TEXT("z"), Z) || (*Sub)->TryGetNumberField(TEXT("Z"), Z);
			if (bX || bY || bZ)
			{
				Out = FVector(X, Y, Z);
				return true;
			}
		}
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (Obj->TryGetArrayField(Field, Arr) && Arr && Arr->Num() >= 3)
		{
			Out = FVector((*Arr)[0]->AsNumber(), (*Arr)[1]->AsNumber(), (*Arr)[2]->AsNumber());
			return true;
		}
		return false;
	}

	bool VecNear(const FVector& A, const FVector& B, double Tol = 1e-2)
	{
		return FMath::Abs(A.X - B.X) <= Tol && FMath::Abs(A.Y - B.Y) <= Tol && FMath::Abs(A.Z - B.Z) <= Tol;
	}

#if WITH_EDITOR
	// ── cvar readback: read the value back through IConsoleManager ──
	TSharedPtr<FJsonObject> ProbeCvar(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload)
	{
		FString Key;
		if (Payload.IsValid()) Payload->TryGetStringField(TEXT("key"), Key);
		if (Key.IsEmpty()) return nullptr;
		IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(*Key);
		if (!CVar) return nullptr;
		auto Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("value"), CVar->GetString());
		return Out;
	}

	FString VerifyCvar(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
		const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)
	{
		FString Requested;
		if (Payload.IsValid()) Payload->TryGetStringField(TEXT("value"), Requested);
		Requested.TrimStartAndEndInline();
		if (Requested.IsEmpty()) return FString(); // read-only query form
		FString Actual;
		if (After.IsValid()) After->TryGetStringField(TEXT("value"), Actual);
		Actual.TrimStartAndEndInline();
		// Numeric cvars may be normalized ("1" vs "1.0"); compare numerically.
		double ReqNum = 0, ActNum = 0;
		if (Requested.IsNumeric() && Actual.IsNumeric() &&
			FMath::IsNearlyEqual(FCString::Atod(*Requested), FCString::Atod(*Actual), 1e-4))
		{
			return FString();
		}
		if (!Requested.Equals(Actual, ESearchCase::IgnoreCase))
		{
			FString Key;
			if (Payload.IsValid()) Payload->TryGetStringField(TEXT("key"), Key);
			return FString::Printf(TEXT("set_cvar '%s' requested '%s' but readback is '%s'"),
				*Key, *Requested, *Actual);
		}
		return FString();
	}

	// ── actor transform readback ──
	TSharedPtr<FJsonObject> ProbeActorTransform(UMcpAutomationBridgeSubsystem& S, const TSharedPtr<FJsonObject>& Payload)
	{
		FString ActorName;
		if (Payload.IsValid()) Payload->TryGetStringField(TEXT("actorName"), ActorName);
		AActor* Actor = ActorName.IsEmpty() ? nullptr : S.FindActorByName(ActorName);
		if (!Actor) return nullptr;
		auto Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("actorName"), Actor->GetActorLabel());
		Out->SetArrayField(TEXT("location"), Vec3Array(Actor->GetActorLocation()));
		Out->SetArrayField(TEXT("scale"), Vec3Array(Actor->GetActorScale3D()));
		Out->SetArrayField(TEXT("rotation"), Vec3Array(FVector(Actor->GetActorRotation().Pitch, Actor->GetActorRotation().Yaw, Actor->GetActorRotation().Roll)));
		return Out;
	}

	FString VerifyActorTransform(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
		const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)
	{
		if (!After.IsValid()) return FString(); // fail open
		FVector ReqLoc, ReqRot, ReqScale;
		bool bHasLoc = ReadVec3Field(Payload, TEXT("location"), ReqLoc);
		bool bHasRot = ReadVec3Field(Payload, TEXT("rotation"), ReqRot);
		bool bHasScale = ReadVec3Field(Payload, TEXT("scale"), ReqScale);
		FVector ActLoc, ActRot, ActScale;
		ReadVec3Field(After, TEXT("location"), ActLoc);
		ReadVec3Field(After, TEXT("rotation"), ActRot);
		ReadVec3Field(After, TEXT("scale"), ActScale);
		if (bHasLoc && !VecNear(ReqLoc, ActLoc))
		{
			return FString::Printf(TEXT("set_transform requested location (%g,%g,%g) but actor is at (%g,%g,%g)"),
				ReqLoc.X, ReqLoc.Y, ReqLoc.Z, ActLoc.X, ActLoc.Y, ActLoc.Z);
		}
		if (bHasScale && !VecNear(ReqScale, ActScale))
		{
			return FString::Printf(TEXT("set_transform requested scale (%g,%g,%g) but actor scale is (%g,%g,%g)"),
				ReqScale.X, ReqScale.Y, ReqScale.Z, ActScale.X, ActScale.Y, ActScale.Z);
		}
		if (bHasRot && !VecNear(ReqRot, ActRot, 0.1))
		{
			// Rotation wraps: compare normalized
			auto NormDelta = [](double A, double B)
			{
				double D = FMath::Fmod(A - B + 540.0, 360.0) - 180.0;
				return FMath::Abs(D);
			};
			if (NormDelta(ReqRot.X, ActRot.X) > 0.1 || NormDelta(ReqRot.Y, ActRot.Y) > 0.1 || NormDelta(ReqRot.Z, ActRot.Z) > 0.1)
			{
				return FString::Printf(TEXT("set_transform requested rotation (%g,%g,%g) but actor rotation is (%g,%g,%g)"),
					ReqRot.X, ReqRot.Y, ReqRot.Z, ActRot.X, ActRot.Y, ActRot.Z);
			}
		}
		return FString();
	}

	// ── actor visibility readback ──
	TSharedPtr<FJsonObject> ProbeActorVisibility(UMcpAutomationBridgeSubsystem& S, const TSharedPtr<FJsonObject>& Payload)
	{
		FString ActorName;
		if (Payload.IsValid()) Payload->TryGetStringField(TEXT("actorName"), ActorName);
		AActor* Actor = ActorName.IsEmpty() ? nullptr : S.FindActorByName(ActorName);
		if (!Actor) return nullptr;
		auto Out = MakeShared<FJsonObject>();
		Out->SetBoolField(TEXT("visible"), !Actor->IsHidden());
		return Out;
	}

	FString VerifyActorVisibility(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
		const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)
	{
		if (!After.IsValid()) return FString();
		bool bRequested = true;
		if (Payload.IsValid() && !Payload->TryGetBoolField(TEXT("visible"), bRequested)) return FString();
		bool bActual = false;
		if (!After->TryGetBoolField(TEXT("visible"), bActual)) return FString();
		if (bRequested != bActual)
		{
			return FString::Printf(TEXT("set_visibility requested visible=%s but actor reports visible=%s"),
				bRequested ? TEXT("true") : TEXT("false"), bActual ? TEXT("true") : TEXT("false"));
		}
		return FString();
	}

	// ── spawn readback: actor must exist after the call ──
	TSharedPtr<FJsonObject> ProbeSpawnExists(UMcpAutomationBridgeSubsystem& S, const TSharedPtr<FJsonObject>& Payload)
	{
		FString ActorName;
		if (Payload.IsValid())
		{
			Payload->TryGetStringField(TEXT("actorName"), ActorName);
			if (ActorName.IsEmpty()) Payload->TryGetStringField(TEXT("name"), ActorName);
		}
		if (ActorName.IsEmpty()) return nullptr;
		AActor* Actor = S.FindActorByName(ActorName, /*bExactMatchOnly*/ true);
		auto Out = MakeShared<FJsonObject>();
		Out->SetBoolField(TEXT("exists"), Actor != nullptr);
		return Out;
	}

	FString VerifySpawnExists(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
		const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)
	{
		if (!After.IsValid()) return FString();
		bool bExists = false;
		if (After->TryGetBoolField(TEXT("exists"), bExists) && !bExists)
		{
			FString ActorName;
			if (Payload.IsValid())
			{
				Payload->TryGetStringField(TEXT("actorName"), ActorName);
				if (ActorName.IsEmpty()) Payload->TryGetStringField(TEXT("name"), ActorName);
			}
			return FString::Printf(TEXT("spawn reported success but actor '%s' does not exist"), *ActorName);
		}
		return FString();
	}
#endif // WITH_EDITOR

	// ── set_project_setting readback: the config key must hold the value ──
	TSharedPtr<FJsonObject> ProbeProjectSetting(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload)
	{
		FString Section, Key;
		if (!Payload.IsValid()) return nullptr;
		Payload->TryGetStringField(TEXT("section"), Section);
		Payload->TryGetStringField(TEXT("key"), Key);
		if (Section.IsEmpty() || Key.IsEmpty()) return nullptr;
		FString Normalized = Section;
		if (!Normalized.StartsWith(TEXT("/")) && !Normalized.StartsWith(TEXT("[")))
		{
			Normalized = FString::Printf(TEXT("/Script/%s"), *Section);
		}
		FString Value;
		const FString ConfigFile = FPaths::ProjectConfigDir() / TEXT("DefaultEngine.ini");
		if (!GConfig || !GConfig->GetString(*Normalized, *Key, Value, ConfigFile)) return nullptr;
		auto Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("value"), Value);
		return Out;
	}

	FString VerifyProjectSetting(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
		const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)
	{
		if (!After.IsValid() || !Payload.IsValid()) return FString();
		FString Requested;
		Payload->TryGetStringField(TEXT("value"), Requested);
		FString Actual;
		After->TryGetStringField(TEXT("value"), Actual);
		if (!Requested.Equals(Actual))
		{
			return FString::Printf(TEXT("set_project_setting requested '%s' but config reads '%s'"), *Requested, *Actual);
		}
		return FString();
	}
}

namespace McpReadbackStage
{
	static void RegisterBuiltins()
	{
#if WITH_EDITOR
		FMcpReadbackRegistry& Registry = FMcpReadbackRegistry::Get();
		Registry.RegisterCheck(TEXT("system_control.set_cvar"), {&ProbeCvar, &VerifyCvar});
		Registry.RegisterCheck(TEXT("control_actor.set_transform"), {&ProbeActorTransform, &VerifyActorTransform});
		Registry.RegisterCheck(TEXT("control_actor.set_visibility"), {&ProbeActorVisibility, &VerifyActorVisibility});
		Registry.RegisterCheck(TEXT("control_actor.spawn"), {&ProbeSpawnExists, &VerifySpawnExists});
		Registry.RegisterCheck(TEXT("system_control.set_project_setting"), {&ProbeProjectSetting, &VerifyProjectSetting});
#endif
	}

	void Register()
	{
		static bool bRegistered = false;
		if (bRegistered) return;
		bRegistered = true;
		RegisterBuiltins();

		FMcpDispatchPipeline& Pipeline = FMcpDispatchPipeline::Get();
		// Before hook: snapshot (Order 350, before Transaction begins at 400).
		Pipeline.AddHook(TEXT("ReadbackSnapshot"), 350, {
			[](FMcpCallContext& Ctx) -> bool
			{
				if (!Ctx.Subsystem || !Ctx.Payload.IsValid()) return true;
				const FMcpReadbackSpec* Spec = FMcpReadbackRegistry::Get().FindCheck(Ctx.Tool, Ctx.Action);
				if (!Spec || !Spec->Before) return true;
				Ctx.ReadbackBefore = Spec->Before(*Ctx.Subsystem, Ctx.Payload);
				return true;
			},
			[](FMcpCallContext&) -> bool { return true; }
		});

		// After hook: verify BEFORE Transaction(400) commits. After hooks run in
		// reverse order, so order 450 executes before 400's after-hook. On
		// mismatch we mark the call failed so the Transaction hook cancels the
		// undo scope instead of committing a silently-broken mutation.
		Pipeline.AddHook(TEXT("ReadbackVerify"), 450, {
			[](FMcpCallContext&) -> bool { return true; },
			[](FMcpCallContext& Ctx) -> bool
			{
				return McpReadbackStage::Run(Ctx);
			}
		});
	}

	bool Run(FMcpCallContext& Ctx)
	{
		if (!Ctx.Subsystem || !Ctx.Payload.IsValid() || Ctx.bAborted || !Ctx.bExecuted)
		{
			return true;
		}
		const FMcpReadbackSpec* Spec = FMcpReadbackRegistry::Get().FindCheck(Ctx.Tool, Ctx.Action);
		if (!Spec)
		{
			return true;
		}
		// Only verify when the handler reported success — failures already carry
		// their own error path.
		const bool bHandlerSucceeded = Ctx.bResponseCaptured ? Ctx.CapturedSuccess : Ctx.bSucceeded;
		if (!bHandlerSucceeded)
		{
			return true;
		}

		TSharedPtr<FJsonObject> After;
		if (Spec->Before)
		{
			// One re-read after the write, same game-thread step.
			After = Spec->Before(*Ctx.Subsystem, Ctx.Payload);
		}
		FString Failure;
		if (Spec->Verify)
		{
			Failure = Spec->Verify(*Ctx.Subsystem, Ctx.Payload, Ctx.ReadbackBefore, After);
		}

		auto Report = MakeShared<FJsonObject>();
		Report->SetBoolField(TEXT("checked"), true);
		Report->SetBoolField(TEXT("ok"), Failure.IsEmpty());
		if (!Failure.IsEmpty())
		{
			Report->SetStringField(TEXT("detail"), Failure);
		}

		if (Failure.IsEmpty())
		{
			// Attach the verified report to the captured response data.
			if (Ctx.bResponseCaptured && Ctx.CapturedResult.IsValid())
			{
				Ctx.CapturedResult->SetObjectField(TEXT("readback"), Report);
			}
			return true;
		}

		// Silent-success detected: turn the response into a failure so the
		// Transaction after-hook (which runs after this, lower order) cancels
		// the undo scope instead of committing a bad mutation.
		UE_LOG(LogMcpReadback, Warning, TEXT("readback mismatch for %s.%s: %s"),
			*Ctx.Tool, *Ctx.Action, *Failure);
		if (Ctx.bResponseCaptured)
		{
			Ctx.CapturedSuccess = false;
			Ctx.CapturedErrorCode = TEXT("READBACK_MISMATCH");
			Ctx.CapturedMessage = Failure;
			if (!Ctx.CapturedResult.IsValid()) Ctx.CapturedResult = MakeShared<FJsonObject>();
			Ctx.CapturedResult->SetObjectField(TEXT("readback"), Report);
			Ctx.CapturedResult->SetStringField(TEXT("errorCode"), TEXT("READBACK_MISMATCH"));
		}
		Ctx.bSucceeded = false;
		Ctx.ErrorCode = TEXT("READBACK_MISMATCH");
		Ctx.Message = Failure;
		return true; // response already captured; do not abort further post stages
	}
}
