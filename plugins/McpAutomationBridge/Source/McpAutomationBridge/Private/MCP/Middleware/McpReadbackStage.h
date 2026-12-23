// McpReadbackStage.h — write verification for mutating actions (WS-5b).
//
// Before execution the stage takes a snapshot via a registered probe; after
// execution it compares the readback against the request / snapshot and:
//   - attaches `readback: {checked, ok, detail}` to a successful response
//   - converts a silent-success (handler said success but state did not move)
//     into a failure with errorCode READBACK_MISMATCH
//
// Built-in checks cover the core write actions (cvar, actor transform,
// visibility, spawn, project settings). Extensions register more via
// RegisterCheck (never via handler edits).

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

class UMcpAutomationBridgeSubsystem;
struct FMcpCallContext;

/** Probe callback: returns a JSON object describing current state, or null
 *  when the state cannot be read (treated as "could not verify" — fail open). */
using FMcpReadbackProbe = TFunction<TSharedPtr<FJsonObject>(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload)>;

/** Verify callback: returns empty string on pass, or a human message when the
 *  readback contradicts the request (silent success). */
using FMcpReadbackVerify = TFunction<FString(UMcpAutomationBridgeSubsystem&, const TSharedPtr<FJsonObject>& Payload,
	const TSharedPtr<FJsonObject>& Before, const TSharedPtr<FJsonObject>& After)>;

struct FMcpReadbackSpec
{
	FMcpReadbackProbe Before;
	FMcpReadbackVerify Verify;
};

class MCPAUTOMATIONBRIDGE_API FMcpReadbackRegistry
{
public:
	static FMcpReadbackRegistry& Get();

	/** Register/replace a check for "tool.action" (case-insensitive). */
	void RegisterCheck(const FString& Key, FMcpReadbackSpec Spec);

	/** Find a check for (tool, action); nullptr when none. */
	const FMcpReadbackSpec* FindCheck(const FString& Tool, const FString& Action) const;

private:
	mutable FCriticalSection Mutex;
	TMap<FString, FMcpReadbackSpec> Checks;
	static FString MakeKey(const FString& Tool, const FString& Action);
};

namespace McpReadbackStage
{
	/** Register hooks/stage and built-in checks (idempotent). */
	void Register();

	/** Stage entry (called after Execute). */
	bool Run(FMcpCallContext& Ctx);
}
