// McpPreconditionStage.cpp — pre-dispatch precondition checks derived from
// FMcpParamDecl constraints (WS-5a). Rules:
//   - intRange: numeric value must be within [IntRangeMin, IntRangeMax]
//   - nameLike: name/path length below MaxLength (default 960) and the
//     combined asset-path + name margin stays under NAME_SIZE (1024)
//   - vectorShape: arrays of the expected arity or objects with expected axes
//     holding finite numbers (wrong shape would silently read as zero)
//   - double_slash_path: content paths ("/Root//...") abort/err in the engine
//   - null: required params must not be JSON null; null optional values are
//     removed from the payload so handlers treat them as absent
//
// Refusals use errorCode PRECONDITION_FAILED with a structured details object
// in the response data (reason, param, value, expected).

#include "MCP/Middleware/McpPreconditionStage.h"
#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/McpCallRegistry.h"
#include "McpAutomationBridgeSubsystem.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeLock.h"

DEFINE_LOG_CATEGORY_STATIC(LogMcpPrecondition, Log, All);

namespace McpPreconditionPrivate
{
	constexpr int32 NameLengthLimit = 960;      // NAME_SIZE(1024) - 64 affix margin
	constexpr int32 SubobjectPathMargin = 160;  // matches UEAgent
	constexpr int32 NameSize = 1024;
	constexpr int32 MaxWalkDepth = 16;

	TSharedPtr<FJsonObject> MakeDetails(const TCHAR* Reason, const FString& Param,
		const FString& Value = FString(), const FString& Expected = FString())
	{
		auto Details = MakeShared<FJsonObject>();
		Details->SetStringField(TEXT("reason"), Reason);
		if (!Param.IsEmpty()) Details->SetStringField(TEXT("param"), Param);
		if (!Value.IsEmpty()) Details->SetStringField(TEXT("value"), Value.Left(256));
		if (!Expected.IsEmpty()) Details->SetStringField(TEXT("expected"), Expected);
		return Details;
	}

	bool Refuse(FMcpCallContext& Ctx, const FString& Message, TSharedPtr<FJsonObject> Details)
	{
		Ctx.ErrorCode = TEXT("PRECONDITION_FAILED");
		Ctx.Message = Message;
		if (Ctx.Subsystem)
		{
			Ctx.Subsystem->SendAutomationResponse(Ctx.ResponseHandle, Ctx.RequestId, false,
				Message, MoveTemp(Details), TEXT("PRECONDITION_FAILED"));
		}
		UE_LOG(LogMcpPrecondition, Warning, TEXT("%s.%s refused: %s"), *Ctx.Tool, *Ctx.Action, *Message);
		return false;
	}

	bool IsFiniteNumber(const TSharedPtr<FJsonValue>& V, double& OutNumber)
	{
		if (!V.IsValid() || V->Type != EJson::Number) return false;
		const double N = V->AsNumber();
		if (!FMath::IsFinite(N)) return false;
		OutNumber = N;
		return true;
	}

	FString DescribeValue(const TSharedPtr<FJsonValue>& V)
	{
		if (!V.IsValid()) return TEXT("missing");
		switch (V->Type)
		{
		case EJson::String:  return FString::Printf(TEXT("string \"%s\""), *V->AsString().Left(80));
		case EJson::Number:  return FString::Printf(TEXT("number %g"), V->AsNumber());
		case EJson::Boolean: return V->AsBool() ? TEXT("boolean true") : TEXT("boolean false");
		case EJson::Array:   return FString::Printf(TEXT("array of %d elements"), V->AsArray().Num());
		case EJson::Object:  return TEXT("object");
		case EJson::Null:    return TEXT("null");
		default:             return TEXT("unknown");
		}
	}

	// Validate a vector-like param against its declared shape.
	bool ValidateVectorShape(const TSharedPtr<FJsonValue>& V, EMcpVectorShape Shape,
		const FString& ParamName, FString& OutMessage, FString& OutValue)
	{
		OutValue = DescribeValue(V);
		int32 ExpectedCount = 3;
		const TCHAR* ExpectedText = TEXT("an array of 3 numbers or an object with x/y/z numbers");
		const TCHAR* Axes[3] = {TEXT("x"), TEXT("y"), TEXT("z")};
		if (Shape == EMcpVectorShape::Vector2D)
		{
			ExpectedCount = 2;
			ExpectedText = TEXT("an array of 2 numbers or an object with x/y numbers");
		}
		else if (Shape == EMcpVectorShape::Rotator)
		{
			ExpectedCount = 3;
			ExpectedText = TEXT("[Pitch, Yaw, Roll] or an object of pitch/yaw/roll numbers");
			Axes[0] = TEXT("pitch"); Axes[1] = TEXT("yaw"); Axes[2] = TEXT("roll");
		}
		if (!V.IsValid() || V->Type == EJson::Null || V->Type == EJson::None)
		{
			return true; // absent/null handled by the null rule
		}
		if (V->Type == EJson::Array)
		{
			const TArray<TSharedPtr<FJsonValue>>& Arr = V->AsArray();
			if (Arr.Num() != ExpectedCount)
			{
				OutMessage = FString::Printf(TEXT("%s is %s, expected %s (required count %d)."),
					*ParamName, *OutValue, ExpectedText, ExpectedCount);
				return false;
			}
			for (int32 i = 0; i < Arr.Num(); ++i)
			{
				double N = 0.0;
				if (!IsFiniteNumber(Arr[i], N))
				{
					OutMessage = FString::Printf(TEXT("%s[%d] is %s, expected a finite number."),
						*ParamName, i, *DescribeValue(Arr[i]));
					return false;
				}
			}
			return true;
		}
		if (V->Type == EJson::Object)
		{
			const TSharedPtr<FJsonObject> Obj = V->AsObject();
			if (!Obj.IsValid())
			{
				OutMessage = FString::Printf(
					TEXT("%s.%s is %s, expected %s. Wrong vector shapes are read as zero by the handler; fix the value shape or omit it."),
					*ParamName, *OutValue, ExpectedText, ExpectedText);
				return false;
			}
			for (const auto& KV : Obj->Values)
			{
				const FString Key = FString(*KV.Key);
				const FString KeyLower = Key.ToLower();
				bool bKnown = false;
				for (int32 i = 0; i < ExpectedCount; ++i)
				{
					if (KeyLower == Axes[i]) { bKnown = true; break; }
				}
				if (!bKnown)
				{
					OutMessage = FString::Printf(TEXT("%s has unexpected member \"%s\" (%s); expected only %s."),
						*ParamName, *Key, ExpectedText, ExpectedText);
					return false;
				}
				double N = 0.0;
				if (!IsFiniteNumber(KV.Value, N))
				{
					OutMessage = FString::Printf(TEXT("%s.%s is %s, expected a finite number."),
						*ParamName, *Key, *DescribeValue(KV.Value));
					return false;
				}
			}
			return true;
		}
		OutMessage = FString::Printf(
			TEXT("%s.%s is %s, expected %s. Wrong vector shapes are read as zero by the handler; fix the value shape or omit it."),
			*ParamName, *OutValue, ExpectedText, ExpectedText);
		return false;
	}

	// A content path with "//" (e.g. /Game/Path//Asset): the engine would build
	// an invalid package name. Mirrors UEAgent's IsDoubleSlashContentPath.
	bool IsDoubleSlashContentPath(const FString& Value)
	{
		if (!Value.StartsWith(TEXT("/")) || !Value.Contains(TEXT("//")))
		{
			return false;
		}
		int32 Index = 0;
		while (Index < Value.Len() && Value[Index] == TEXT('/')) ++Index;
		const int32 RootStart = Index;
		while (Index < Value.Len() && (FChar::IsAlnum(Value[Index]) || Value[Index] == TEXT('_') || Value[Index] == TEXT('-')))
		{
			++Index;
		}
		if (Index == RootStart || Index == Value.Len() || Value[Index] != TEXT('/'))
		{
			return false;
		}
		return !IFileManager::Get().FileExists(*Value) && !IFileManager::Get().DirectoryExists(*Value);
	}

	bool FindDoubleSlashPath(const TSharedPtr<FJsonValue>& Value, const FString& Where, int32 Depth,
		FString& OutWhere, FString& OutValue)
	{
		if (!Value.IsValid() || Depth > MaxWalkDepth) return false;
		if (Value->Type == EJson::String)
		{
			if (IsDoubleSlashContentPath(Value->AsString()))
			{
				OutWhere = Where;
				OutValue = Value->AsString();
				return true;
			}
			return false;
		}
		if (Value->Type == EJson::Array)
		{
			const TArray<TSharedPtr<FJsonValue>>& Items = Value->AsArray();
			for (int32 i = 0; i < Items.Num(); ++i)
			{
				if (FindDoubleSlashPath(Items[i], FString::Printf(TEXT("%s[%d]"), *Where, i), Depth + 1, OutWhere, OutValue))
				{
					return true;
				}
			}
			return false;
		}
		if (Value->Type == EJson::Object && Value->AsObject().IsValid())
		{
			for (const auto& Field : Value->AsObject()->Values)
			{
				const FString Key(*Field.Key);
				if (FindDoubleSlashPath(Field.Value, Where.IsEmpty() ? Key : Where + TEXT(".") + Key, Depth + 1, OutWhere, OutValue))
				{
					return true;
				}
			}
		}
		return false;
	}

	// Remove JSON-null fields from an object recursively (only top-level payload
	// object keys for now, matching "tools/call drops null arguments").
	int32 StripNullFields(const TSharedPtr<FJsonObject>& Obj)
	{
		int32 Removed = 0;
		if (!Obj.IsValid()) return 0;
		TArray<FString> NullKeys;
		for (const auto& KV : Obj->Values)
		{
			if (!KV.Value.IsValid() || KV.Value->Type == EJson::Null)
			{
				NullKeys.Add(FString(*KV.Key));
			}
		}
		for (const FString& Key : NullKeys)
		{
			Obj->RemoveField(Key);
			++Removed;
		}
		return Removed;
	}
}

void McpPreconditionStage::Register()
{
	FMcpDispatchPipeline::Get().AddStage(TEXT("Precondition"),
		FMcpDispatchPipeline::StagePrecondition,
		&McpPreconditionStage::Run);
}

bool McpPreconditionStage::Run(FMcpCallContext& Ctx)
{
	if (Ctx.bDryRun || !Ctx.Payload.IsValid()) return true;
	const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(Ctx.Tool, Ctx.Action);
	if (!Decl) return true;

	// Null rule: required params must not be JSON null; optional null fields are
	// stripped so handlers' HasField sees them as absent.
	for (const FMcpParamDecl& Param : Decl->Params)
	{
		if (!Param.Name) continue;
		const TSharedPtr<FJsonValue> Val = Ctx.Payload->TryGetField(Param.Name);
		if (Val.IsValid() && Val->Type == EJson::Null && Param.bRequired)
		{
			return McpPreconditionPrivate::Refuse(Ctx,
				FString::Printf(TEXT("%s.%s: required parameter '%s' is null."), *Ctx.Tool, *Ctx.Action, Param.Name),
				McpPreconditionPrivate::MakeDetails(TEXT("null_required_param"), Param.Name));
		}
	}
	const int32 Stripped = McpPreconditionPrivate::StripNullFields(Ctx.Payload);
	if (Stripped > 0)
	{
		UE_LOG(LogMcpPrecondition, Verbose, TEXT("%s.%s: stripped %d null optional field(s)"),
			*Ctx.Tool, *Ctx.Action, Stripped);
	}

	// Per-param constraint checks.
	FString LongestPath, LongestName;
	for (const FMcpParamDecl& Param : Decl->Params)
	{
		if (!Param.Name) continue;
		const FString ParamName(Param.Name);
		const TSharedPtr<FJsonValue> Val = Ctx.Payload->TryGetField(Param.Name);

		// intRange
		if (Param.bHasIntRange)
		{
			double Number = 0.0;
			if (McpPreconditionPrivate::IsFiniteNumber(Val, Number))
			{
				if (Number < Param.IntRangeMin || Number > Param.IntRangeMax)
				{
					return McpPreconditionPrivate::Refuse(Ctx,
						FString::Printf(TEXT("%s.%s: %s=%g is outside the allowed integer range [%g, %g]."),
							*Ctx.Tool, *Ctx.Action, *ParamName, Number, Param.IntRangeMin, Param.IntRangeMax),
						McpPreconditionPrivate::MakeDetails(TEXT("integer_out_of_range"), ParamName,
							FString::Printf(TEXT("%g"), Number),
							FString::Printf(TEXT("[%g, %g]"), Param.IntRangeMin, Param.IntRangeMax)));
				}
			}
		}

		// nameLike: length limits (string, or array of strings)
		if (Param.bNameLike && Val.IsValid() && Val->Type != EJson::Null)
		{
			const int32 Limit = Param.MaxLength > 0 ? Param.MaxLength : McpPreconditionPrivate::NameLengthLimit;
			auto RecordAndCheck = [&](const FString& Name, const FString& Where) -> bool
			{
				if (Name.Len() > Limit)
				{
					return McpPreconditionPrivate::Refuse(Ctx,
						FString::Printf(TEXT("%s.%s: %s is %d characters long; names/paths must be at most %d characters (an FName holds at most %d and the tool adds affixes)."),
							*Ctx.Tool, *Ctx.Action, *Where, Name.Len(), Limit, McpPreconditionPrivate::NameSize - 1),
						McpPreconditionPrivate::MakeDetails(TEXT("name_too_long"), Where,
							FString::Printf(TEXT("%d chars"), Name.Len()),
							FString::Printf(TEXT("<= %d chars"), Limit)));
				}
				if (Name.StartsWith(TEXT("/")))
				{
					if (Name.Len() > LongestPath.Len()) LongestPath = Name;
				}
				else if (Name.Len() > LongestName.Len())
				{
					LongestName = Name;
				}
				return true;
			};
			if (Val->Type == EJson::String)
			{
				if (!RecordAndCheck(Val->AsString(), ParamName)) return false;
			}
			else if (Val->Type == EJson::Array)
			{
				const TArray<TSharedPtr<FJsonValue>>& Items = Val->AsArray();
				for (int32 i = 0; i < Items.Num(); ++i)
				{
					if (Items[i].IsValid() && Items[i]->Type == EJson::String)
					{
						if (!RecordAndCheck(Items[i]->AsString(), FString::Printf(TEXT("%s[%d]"), *ParamName, i)))
						{
							return false;
						}
					}
				}
			}
		}

		// vectorShape
		if (Param.VectorShape != EMcpVectorShape::None)
		{
			FString ShapeMsg, ShapeValue;
			if (!McpPreconditionPrivate::ValidateVectorShape(Val, Param.VectorShape, ParamName, ShapeMsg, ShapeValue))
			{
				return McpPreconditionPrivate::Refuse(Ctx,
					FString::Printf(TEXT("%s.%s: %s"), *Ctx.Tool, *Ctx.Action, *ShapeMsg),
					McpPreconditionPrivate::MakeDetails(TEXT("vector_shape"), ParamName, ShapeValue));
			}
		}
	}

	// Combined asset path + name margin (object created inside an asset):
	// path + name + margin must stay under NAME_SIZE.
	if (!LongestPath.IsEmpty() && !LongestName.IsEmpty())
	{
		int32 PathLen = LongestPath.Len();
		if (const int32 Dot = LongestPath.Find(TEXT("."), ESearchCase::CaseSensitive))
		{
			PathLen = FMath::Min(PathLen, Dot);
		}
		if (PathLen + LongestName.Len() + McpPreconditionPrivate::SubobjectPathMargin >= McpPreconditionPrivate::NameSize)
		{
			return McpPreconditionPrivate::Refuse(Ctx,
				FString::Printf(TEXT("%s.%s: path (%d chars) + name (%d chars) together reach the FName limit (%d chars including margin); shorten one."),
					*Ctx.Tool, *Ctx.Action, PathLen, LongestName.Len(), McpPreconditionPrivate::NameSize),
				McpPreconditionPrivate::MakeDetails(TEXT("path_name_too_long"), FString(),
					FString::Printf(TEXT("%d + %d"), PathLen, LongestName.Len())));
		}
	}

	// double-slash content path anywhere in the payload.
	FString BadWhere, BadValue;
	for (const auto& Field : Ctx.Payload->Values)
	{
		const FString Key(*Field.Key);
		if (McpPreconditionPrivate::FindDoubleSlashPath(Field.Value, Key, 0, BadWhere, BadValue))
		{
			return McpPreconditionPrivate::Refuse(Ctx,
				FString::Printf(TEXT("%s.%s: %s is '%s', a content path containing '//' (the engine rejects the package name and may abort the editor). Use a single slash."),
					*Ctx.Tool, *Ctx.Action, *BadWhere, *BadValue.Left(160)),
				McpPreconditionPrivate::MakeDetails(TEXT("double_slash_path"), BadWhere, BadValue));
		}
	}

	return true;
}
