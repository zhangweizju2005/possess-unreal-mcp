// McpActivityLog.cpp — bounded ring of recent tool calls.

#include "MCP/Middleware/McpActivityLog.h"
#include "HAL/PlatformTime.h"

FMcpActivityLog& FMcpActivityLog::Get()
{
	static FMcpActivityLog Instance;
	return Instance;
}

void FMcpActivityLog::Record(const FString& Tool, const FString& Action, double DurationMs,
	bool bOk, const FString& ErrorCode, const FString& SessionId)
{
	FScopeLock Lock(&Mutex);
	FMcpActivityEntry Entry;
	Entry.Tool = Tool;
	Entry.Action = Action;
	Entry.SessionId = SessionId;
	Entry.ErrorCode = ErrorCode;
	Entry.DurationMs = DurationMs;
	Entry.bOk = bOk;
	Entry.Timestamp = FPlatformTime::Seconds();

	if (Ring.Num() < RingSize)
	{
		Ring.Add(MoveTemp(Entry));
	}
	else
	{
		Ring[NextIndex] = MoveTemp(Entry);
		NextIndex = (NextIndex + 1) % RingSize;
	}
	++TotalCount;
}

TArray<FMcpActivityEntry> FMcpActivityLog::Recent(int32 MaxCount) const
{
	FScopeLock Lock(&Mutex);
	TArray<FMcpActivityEntry> Out;
	const int32 Count = FMath::Min(Ring.Num(), FMath::Max(0, MaxCount));
	Out.Reserve(Count);
	// Newest first.
	for (int32 i = 0; i < Count; ++i)
	{
		const int32 Idx = (Ring.Num() < RingSize)
			? (Ring.Num() - 1 - i)
			: ((NextIndex - 1 - i) % RingSize + RingSize) % RingSize;
		Out.Add(Ring[Idx]);
	}
	return Out;
}
