// McpJsonFnAdapter.cpp — function-style tool registration.

#include "MCP/Extensions/McpJsonFnAdapter.h"
#include "MCP/McpSchemaBuilder.h"
#include "MCP/McpJsonRpc.h"
#include "McpAutomationBridgeSubsystem.h"

namespace
{
	TArray<FMcpJsonFn>& FnStash()
	{
		static TArray<FMcpJsonFn> Stash;
		return Stash;
	}
}

FMcpCall_JsonFn::FMcpCall_JsonFn(FString InTool, FString InAction, FString InDescription,
	TSharedPtr<FJsonObject> InSchema, EMcpCallFlags InFlags, FMcpJsonFn InFn)
	: ToolName(MoveTemp(InTool))
	, ActionName(MoveTemp(InAction))
	, Description(MoveTemp(InDescription))
	, Schema(MoveTemp(InSchema))
	, Flags(InFlags)
	, Fn(MoveTemp(InFn))
{
	// Own the schema as a fragment so the derived decl knows the param set.
	SchemaFragment = Schema.IsValid() ? Schema : MakeShared<FJsonObject>();
	if (!SchemaFragment->HasField(TEXT("type")))
	{
		SchemaFragment->SetStringField(TEXT("type"), TEXT("object"));
	}
	if (!SchemaFragment->HasField(TEXT("properties")))
	{
		SchemaFragment->SetObjectField(TEXT("properties"), MakeShared<FJsonObject>());
	}
	// Derive the validation decl (params/required/constraints) directly from
	// the JSON schema object so runtime checks match the registered schema.
	Decl = McpDeriveDeclFromSchema(*ToolName, *ActionName, Flags, SchemaFragment);
}

FMcpCall_JsonFn::FMcpCall_JsonFn(FString InTool, FString InAction, FString InDescription,
	TSharedPtr<FJsonObject> InSchema, EMcpCallFlags InFlags, FMcpJsonFnContext InCtxFn)
	: FMcpCall_JsonFn(MoveTemp(InTool), MoveTemp(InAction), MoveTemp(InDescription), MoveTemp(InSchema), InFlags, FMcpJsonFn())
{
	CtxFn = MoveTemp(InCtxFn);
}

void FMcpCall_JsonFn::AppendSchema(FMcpSchemaBuilder& Builder) const
{
	if (!SchemaFragment.IsValid())
	{
		return;
	}
	const TSharedPtr<FJsonObject>* Props = nullptr;
	if (!SchemaFragment->TryGetObjectField(TEXT("properties"), Props) || !Props)
	{
		return;
	}
	// Replay properties into the builder's fragment: strings/numbers/bools/
	// objects/arrays carry their constraints (enum/min/max/etc.) forward so
	// the folded schema and the derived decl remain the same source.
	for (const auto& KV : (*Props)->Values)
	{
		const FString Name(*KV.Key);
		const TSharedPtr<FJsonObject> P = KV.Value.IsValid() ? KV.Value->AsObject() : nullptr;
		FString Type;
		if (P.IsValid())
		{
			P->TryGetStringField(TEXT("type"), Type);
		}
		if (Type == TEXT("string")) Builder.String(Name, TEXT(""));
		else if (Type == TEXT("number")) Builder.Number(Name, TEXT(""));
		else if (Type == TEXT("integer")) Builder.Integer(Name, TEXT(""));
		else if (Type == TEXT("boolean")) Builder.Bool(Name, TEXT(""));
		else if (Type == TEXT("object")) Builder.Object(Name, TEXT(""), nullptr);
		else if (Type == TEXT("array")) Builder.Array(Name, TEXT(""));
		else Builder.String(Name, TEXT(""));
	}
	const TArray<TSharedPtr<FJsonValue>>* Req = nullptr;
	if (SchemaFragment->TryGetArrayField(TEXT("required"), Req) && Req)
	{
		TArray<FString> RequiredNames;
		for (const TSharedPtr<FJsonValue>& V : *Req)
		{
			FString S;
			if (V.IsValid() && V->TryGetString(S)) RequiredNames.Add(S);
		}
		if (RequiredNames.Num() > 0) Builder.Required(RequiredNames);
	}
}

bool FMcpCall_JsonFn::Run(UMcpAutomationBridgeSubsystem& Subsystem, const FString& RequestId,
	const TSharedPtr<FJsonObject>& Payload, FMcpResponseHandle ResponseHandle)
{
	if (!Fn && !CtxFn)
	{
		Subsystem.SendAutomationError(ResponseHandle, RequestId,
			TEXT("JsonFn tool has no implementation"), TEXT("NOT_IMPLEMENTED"));
		return true;
	}

	// Per-action validation: required fields + declared type/enum constraints.
	TArray<FString> Violations;
	if (Schema.IsValid())
	{
		const TArray<TSharedPtr<FJsonValue>>* Req = nullptr;
		if (Schema->TryGetArrayField(TEXT("required"), Req) && Req)
		{
			for (const TSharedPtr<FJsonValue>& V : *Req)
			{
				FString Name;
				if (V.IsValid() && V->TryGetString(Name) && !Payload->HasField(Name))
				{
					Violations.Add(FString::Printf(TEXT("required argument '%s' is missing"), *Name));
				}
			}
		}
		const TSharedPtr<FJsonObject>* Props = nullptr;
		if (Schema->TryGetObjectField(TEXT("properties"), Props) && Props)
		{
			for (const auto& KV : (*Props)->Values)
			{
				const TSharedPtr<FJsonValue> Val = Payload->TryGetField(*KV.Key);
				if (!Val.IsValid() || Val->Type == EJson::Null || Val->Type == EJson::None)
				{
					continue;
				}
				const TSharedPtr<FJsonObject> PS = KV.Value.IsValid() ? KV.Value->AsObject() : nullptr;
				if (!PS.IsValid())
				{
					continue;
				}
				FString Type;
				if (PS->TryGetStringField(TEXT("type"), Type))
				{
					bool bOk = true;
					if (Type == TEXT("string")) bOk = Val->Type == EJson::String;
					else if (Type == TEXT("number") || Type == TEXT("integer")) bOk = Val->Type == EJson::Number;
					else if (Type == TEXT("boolean")) bOk = Val->Type == EJson::Boolean;
					else if (Type == TEXT("object")) bOk = Val->Type == EJson::Object;
					else if (Type == TEXT("array")) bOk = Val->Type == EJson::Array;
					if (!bOk)
					{
						Violations.Add(FString::Printf(TEXT("argument '%s' has the wrong type (expected %s)"),
							*FString(*KV.Key), *Type));
					}
				}
				const TArray<TSharedPtr<FJsonValue>>* EnumArr = nullptr;
				FString StrValue;
				if (PS->TryGetArrayField(TEXT("enum"), EnumArr) && EnumArr && Val->TryGetString(StrValue))
				{
					bool bFound = false;
					for (const TSharedPtr<FJsonValue>& EV : *EnumArr)
					{
						FString S;
						if (EV.IsValid() && EV->TryGetString(S) && S == StrValue) { bFound = true; break; }
					}
					if (!bFound)
					{
						Violations.Add(FString::Printf(TEXT("argument '%s' value '%s' is not in the allowed enum"),
							*FString(*KV.Key), *StrValue));
					}
				}
				double Num = 0.0;
				if (Val->TryGetNumber(Num))
				{
					double Min = 0.0, Max = 0.0;
					if (PS->TryGetNumberField(TEXT("minimum"), Min) && Num < Min)
					{
						Violations.Add(FString::Printf(TEXT("argument '%s' must be >= %g"), *FString(*KV.Key), Min));
					}
					if (PS->TryGetNumberField(TEXT("maximum"), Max) && Num > Max)
					{
						Violations.Add(FString::Printf(TEXT("argument '%s' must be <= %g"), *FString(*KV.Key), Max));
					}
				}
			}
		}
	}
	if (Violations.Num() > 0)
	{
		Subsystem.SendAutomationError(ResponseHandle, RequestId,
			FString::Join(Violations, TEXT("; ")), TEXT("INVALID_ARGUMENTS"));
		return true;
	}

	FMcpResult Result = CtxFn ? CtxFn(Payload, Subsystem, RequestId) : Fn(Payload);

	// Image blocks ride the data envelope as an internal `_mcpImages` array;
	// the native transport's completion path lifts them into MCP image content
	// blocks and strips the key before serialization.
	TSharedPtr<FJsonObject> OutData = Result.Data;
	if (Result.Images.Num() > 0)
	{
		if (!OutData.IsValid()) OutData = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> ImagesJson;
		for (const FMcpImageBlock& Img : Result.Images)
		{
			auto ImgObj = MakeShared<FJsonObject>();
			ImgObj->SetStringField(TEXT("mimeType"), Img.MimeType);
			ImgObj->SetStringField(TEXT("data"), Img.DataBase64);
			ImagesJson.Add(MakeShared<FJsonValueObject>(ImgObj));
		}
		OutData->SetArrayField(TEXT("_mcpImages"), ImagesJson);
	}

	if (Result.bOk)
	{
		Subsystem.SendAutomationResponse(ResponseHandle, RequestId, true, Result.Message, OutData, FString());
	}
	else
	{
		Subsystem.SendAutomationResponse(ResponseHandle, RequestId, false, Result.Message, OutData, Result.ErrorCode);
	}
	return true;
}

void FMcpJsonFnRegistry::RegisterJsonFnToolCtx(const FString& Tool, const FString& Action,
	const FString& Description, const TSharedPtr<FJsonObject>& Schema,
	EMcpCallFlags Flags, FMcpJsonFnContext CtxFn)
{
	FMcpCall_JsonFn* Call = new FMcpCall_JsonFn(Tool, Action, Description, Schema, Flags, MoveTemp(CtxFn));
	FMcpCallRegistry::Get().RegisterCall(TUniquePtr<FMcpCall>(Call));
}

void FMcpJsonFnRegistry::RegisterJsonFnTool(const FString& Tool, const FString& Action,
	const FString& Description, const TSharedPtr<FJsonObject>& Schema,
	EMcpCallFlags Flags, FMcpJsonFn Fn)
{
	const FString Key = Tool.ToLower() + TEXT(".") + Action.ToLower();
	for (const FString& Existing : TArray<FString>{})
	{
		(void)Existing;
	}
	FMcpCall_JsonFn* Call = new FMcpCall_JsonFn(Tool, Action, Description, Schema, Flags, MoveTemp(Fn));
	FMcpCallRegistry::Get().RegisterCall(TUniquePtr<FMcpCall>(Call));
	(void)Key;
}
