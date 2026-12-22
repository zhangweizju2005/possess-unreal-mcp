// McpActivityLog.h — bounded ring of recent tool calls for status/mention.
//
// Records (tool, action, ms, ok, errorCode, session) for the last N calls.
// Cheap append-only; read by the status bar / activity dump (WS-3).

#pragma once

#include "CoreMinimal.h"
#include "Misc/ScopeLock.h"

struct FMcpActivityEntry
{
	FString Tool;
	FString Action;
	FString SessionId;
	FString ErrorCode;
	double DurationMs = 0.0;
	bool bOk = false;
	double Timestamp = 0.0;
};

class MCPAUTOMATIONBRIDGE_API FMcpActivityLog
{
public:
	static FMcpActivityLog& Get();

	void Record(const FString& Tool, const FString& Action, double DurationMs,
		bool bOk, const FString& ErrorCode, const FString& SessionId);

	TArray<FMcpActivityEntry> Recent(int32 MaxCount = 50) const;
	int32 TotalRecorded() const { return TotalCount; }

private:
	static constexpr int32 RingSize = 200;
	mutable FCriticalSection Mutex;
	TArray<FMcpActivityEntry> Ring;
	int32 NextIndex = 0;
	int32 TotalCount = 0;
};
