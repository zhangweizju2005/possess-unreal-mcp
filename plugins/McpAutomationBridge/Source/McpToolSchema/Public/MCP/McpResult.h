// McpResult.h — shared success/error result shape for MCP tool calls.
//
// FMcpResult is the contract-kernel result type: handlers returning
// FMcpResult through RegisterJsonFnTool (WS-3) or the middleware stages carry
// structured data plus optional image blocks, and FMcpJsonRpc::BuildToolResult
// renders them into MCP content[] + structuredContent.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/** One MCP image content block (base64 PNG/JPEG). */
struct FMcpImageBlock
{
	FString MimeType = TEXT("image/png");
	FString DataBase64;
};

/**
 * Result of one tool action, independent of transport/serialization.
 * bOk=false sets isError on the MCP result and errorCode in the envelope.
 */
struct FMcpResult
{
	bool bOk = true;
	FString ErrorCode;
	FString Message;
	TSharedPtr<FJsonObject> Data;
	TArray<FString> Warnings;
	TArray<FMcpImageBlock> Images;

	static FMcpResult Ok(TSharedPtr<FJsonObject> InData = nullptr, const FString& InMessage = FString())
	{
		FMcpResult R;
		R.bOk = true;
		R.Data = MoveTemp(InData);
		R.Message = InMessage;
		return R;
	}

	static FMcpResult Error(const FString& InErrorCode, const FString& InMessage)
	{
		FMcpResult R;
		R.bOk = false;
		R.ErrorCode = InErrorCode;
		R.Message = InMessage;
		return R;
	}
};
