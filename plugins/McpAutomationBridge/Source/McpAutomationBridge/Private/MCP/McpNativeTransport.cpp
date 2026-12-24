#include "MCP/McpNativeTransport.h"
#include "MCP/McpToolCatalog.h"
#include "MCP/McpToolPolicy.h"
#include "MCP/McpResourceRegistry.h"
#include "MCP/McpToolDefinition.h"
#include "MCP/McpJsonRpc.h"
#include "MCP/McpToolRegistry.h"
#include "MCP/McpToolDefinition.h"
#include "MCP/McpCallRegistry.h"
#include "McpAutomationBridgeSubsystem.h"
#include "McpAutomationBridgeSettings.h"
#include "Misc/Guid.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "IPAddress.h"
#include "Async/Async.h"
#include "HAL/PlatformProcess.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogMcpNativeTransport, Log, All);

// Best-effort description of any active Slate modal window. A request that times
// out can then report whether the editor was blocked on a modal dialog (the
// classic game-thread starvation) versus a genuine handler hang — so we KNOW
// instead of guessing. Game-thread only (Slate access).
static FString McpDescribeActiveModalWindow()
{
	if (!FSlateApplication::IsInitialized())
	{
		return TEXT("slate-uninitialized");
	}
	FSlateApplication& Slate = FSlateApplication::Get();
	TSharedPtr<SWindow> Modal = Slate.GetActiveModalWindow();
	if (!Modal.IsValid())
	{
		return TEXT("none");
	}
	const FString Title = Modal->GetTitle().ToString();
	return Title.IsEmpty() ? TEXT("<untitled modal>") : FString::Printf(TEXT("'%s'"), *Title);
}

// ─── Call journal ─────────────────────────────────────────────────────────────
// One JSONL line per tools/call outcome, day-keyed under Saved/McpJournal/, so
// failure rates and param-name usage are queryable after UE's own logs rotate
// away (scripts/journal-stats.ps1 aggregates). Reject sites record why="<check>"
// with the offending names; completions record why="handler" with the measured
// duration (timeouts arrive there as code=TIMEOUT via CleanupStaleRequests).
// Param NAMES only, never values — values can be huge and are irrelevant to the
// stats. Callers run on the socket thread, thread pool, and game thread, hence
// the mutex; a write failure must not fail the call, so it degrades to one
// warning per session.

namespace McpCallJournal
{

static void Record(const FString& Tool, const FString& Action, bool bOk,
	const FString& Code, const FString& Why, const TArray<FString>& ArgNames,
	const TArray<FString>& Offending, double DurationMs, const FString& SessionId,
	const FString& RequestId = FString(), int64 ResponseBytes = -1)
{
	TSharedPtr<FJsonObject> Line = MakeShared<FJsonObject>();
	Line->SetStringField(TEXT("ts"), FDateTime::UtcNow().ToIso8601());
	Line->SetStringField(TEXT("tool"), Tool);
	Line->SetStringField(TEXT("action"), Action);
	Line->SetBoolField(TEXT("ok"), bOk);
	// rid joins this line to its timing.jsonl row: journal ms is the transport
	// total (received→responded, queue wait included), the ledger's ms is
	// game-thread execution — the difference is time spent parked. bytes is
	// the serialized response size (fat responses slow the CLIENT: they bloat
	// the agent's context and its next think).
	if (!RequestId.IsEmpty())
	{
		Line->SetStringField(TEXT("rid"), RequestId);
	}
	if (ResponseBytes >= 0)
	{
		Line->SetNumberField(TEXT("bytes"), static_cast<double>(ResponseBytes));
	}
	if (!Code.IsEmpty())
	{
		Line->SetStringField(TEXT("code"), Code);
	}
	Line->SetStringField(TEXT("why"), Why);
	TArray<TSharedPtr<FJsonValue>> ArgsJson;
	for (const FString& A : ArgNames)
	{
		ArgsJson.Add(MakeShared<FJsonValueString>(A));
	}
	Line->SetArrayField(TEXT("args"), ArgsJson);
	if (Offending.Num() > 0)
	{
		TArray<TSharedPtr<FJsonValue>> OffJson;
		for (const FString& O : Offending)
		{
			OffJson.Add(MakeShared<FJsonValueString>(O));
		}
		Line->SetArrayField(TEXT("offending"), OffJson);
	}
	Line->SetNumberField(TEXT("ms"), FMath::RoundToDouble(DurationMs * 10.0) / 10.0);
	if (!SessionId.IsEmpty())
	{
		Line->SetStringField(TEXT("session"), SessionId);
	}

	FString Out;
	TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
	FJsonSerializer::Serialize(Line.ToSharedRef(), Writer);
	Out += LINE_TERMINATOR;

	// Filename is local-day (matches the session the user was in); ts is UTC.
	const FString Path = FPaths::ProjectSavedDir() / TEXT("McpJournal") /
		FString::Printf(TEXT("calls-%s.jsonl"), *FDateTime::Now().ToString(TEXT("%Y%m%d")));

	static FCriticalSection JournalMutex;
	static bool bWarnedWriteFailure = false;
	FScopeLock Lock(&JournalMutex);
	if (!FFileHelper::SaveStringToFile(Out, *Path,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
			&IFileManager::Get(), FILEWRITE_Append) &&
		!bWarnedWriteFailure)
	{
		bWarnedWriteFailure = true;
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("call journal write failed (%s); journaling disabled-in-effect until it succeeds again"),
			*Path);
	}
}

}  // namespace McpCallJournal

// ─── Recursive nested-kind validation (McpCallRegistry decl walk) ─────────────
// The per-action decl carries nested member/element kinds AND per-member required
// flags derived from each fragment's authored sub-schema; these walk a present
// payload subtree against them. Kind matching mirrors the top-level type check
// (integer folds to Number, so any JSON number satisfies it), and member lookup is
// case-insensitive because UE property/FName matching is. One walk yields three
// findings kept apart: a wrong nested kind, a payload member of an object that
// declares members but has no case-insensitive declared match (undeclared), and a
// declared-required member missing from a present object. Objects with no declared
// members are open bags and constrain nothing.

static bool McpJsonMatchesKind(EJson Type, EMcpParamKind Kind)
{
	switch (Kind)
	{
	case EMcpParamKind::String: return Type == EJson::String;
	case EMcpParamKind::Number: return Type == EJson::Number;
	case EMcpParamKind::Bool:   return Type == EJson::Boolean;
	case EMcpParamKind::Object: return Type == EJson::Object;
	case EMcpParamKind::Array:  return Type == EJson::Array;
	case EMcpParamKind::Any:
	default:                    return true;
	}
}

static const TCHAR* McpKindDisplayName(EMcpParamKind Kind)
{
	switch (Kind)
	{
	case EMcpParamKind::String: return TEXT("string");
	case EMcpParamKind::Number: return TEXT("number");
	case EMcpParamKind::Bool:   return TEXT("boolean");
	case EMcpParamKind::Object: return TEXT("object");
	case EMcpParamKind::Array:  return TEXT("array");
	default:                    return TEXT("any");
	}
}

static const TCHAR* McpJsonValueDisplayName(EJson Type)
{
	switch (Type)
	{
	case EJson::String:  return TEXT("string");
	case EJson::Number:  return TEXT("number");
	case EJson::Boolean: return TEXT("boolean");
	case EJson::Object:  return TEXT("object");
	case EJson::Array:   return TEXT("array");
	default:             return TEXT("null");
	}
}

// One walk's findings, kept apart so each maps to its own rejection block + detail
// array (mirroring the sibling top-level checks).
struct FMcpNestedWalkErrors
{
	TArray<FString> Kind;            // a nested value of the wrong JSON type
	TArray<FString> Undeclared;      // a payload member with no case-insensitive declared match
	TArray<FString> MissingRequired; // a declared-required member absent from a present object
};

static void McpCheckNestedNode(const FString& Path, const FMcpParamDecl& Node,
	const TSharedPtr<FJsonValue>& Val, FMcpNestedWalkErrors& Out)
{
	if (!Val.IsValid() || Val->Type == EJson::Null || Val->Type == EJson::None)
	{
		return; // absent/null does not constrain (matches the top-level type check)
	}
	if (Node.Kind != EMcpParamKind::Any && !McpJsonMatchesKind(Val->Type, Node.Kind))
	{
		Out.Kind.Add(FString::Printf(TEXT("%s: expected %s, got %s"),
			*Path, McpKindDisplayName(Node.Kind), McpJsonValueDisplayName(Val->Type)));
		return; // wrong kind — do not descend into a mismatched value
	}
	if (Node.Kind == EMcpParamKind::Object && Node.Members.Num() > 0)
	{
		const TSharedPtr<FJsonObject>* Sub = nullptr;
		if (Val->TryGetObject(Sub) && Sub && Sub->IsValid())
		{
			// Match each payload key to a declared member ignoring case (payload "X"
			// matches declared "x"); an unmatched key is undeclared. Matched paths use
			// the declared spelling; the undeclared path can only use the payload key.
			for (const auto& Field : (*Sub)->Values)
			{
				const FMcpParamDecl* Match = nullptr;
				for (const FMcpParamDecl& Member : Node.Members)
				{
					if (Field.Key.ToView().Equals(Member.Name, ESearchCase::IgnoreCase))
					{
						Match = &Member;
						break;
					}
				}
				if (!Match)
				{
					TArray<FString> Declared;
					for (const FMcpParamDecl& Member : Node.Members) { Declared.Add(Member.Name); }
					Out.Undeclared.Add(FString::Printf(
						TEXT("%s.%s: not a declared member (declared: %s)"),
						*Path, *Field.Key, *FString::Join(Declared, TEXT(", "))));
					continue;
				}
				McpCheckNestedNode(FString::Printf(TEXT("%s.%s"), *Path, Match->Name),
					*Match, Field.Value, Out);
			}
			// A present object must carry its required members (case-insensitive).
			for (const FMcpParamDecl& Member : Node.Members)
			{
				if (!Member.bRequired) { continue; }
				bool bPresent = false;
				for (const auto& Field : (*Sub)->Values)
				{
					if (Field.Key.ToView().Equals(Member.Name, ESearchCase::IgnoreCase)) { bPresent = true; break; }
				}
				if (!bPresent)
				{
					Out.MissingRequired.Add(FString::Printf(
						TEXT("%s.%s is required when %s is provided"),
						*Path, Member.Name, *Path));
				}
			}
		}
	}
	else if (Node.Kind == EMcpParamKind::Array && Node.Element.Num() > 0)
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (Val->TryGetArray(Arr) && Arr)
		{
			const FMcpParamDecl& Element = Node.Element[0];
			for (int32 i = 0; i < Arr->Num(); ++i)
			{
				McpCheckNestedNode(FString::Printf(TEXT("%s[%d]"), *Path, i),
					Element, (*Arr)[i], Out);
			}
		}
	}
}

// ─── Lifecycle ──────────────────────────────────────────────────────────────

FMcpNativeTransport::FMcpNativeTransport(UMcpAutomationBridgeSubsystem* InSubsystem)
	: Subsystem(InSubsystem)
{
}

FMcpNativeTransport::~FMcpNativeTransport()
{
	Shutdown();
}

bool FMcpNativeTransport::Start(int32 Port, const FString& PluginDir,
	const FString& InUserInstructions, const FString& InListenHost, bool bInAllowNonLoopback)
{
	if (Port <= 0 || Port > 65535)
	{
		UE_LOG(LogMcpNativeTransport, Error,
			TEXT("Invalid Native MCP port %d. Port must be between 1 and 65535."), Port);
		return false;
	}

	ListenPort = Port;
	UserInstructions = InUserInstructions;
	bAllowNonLoopback = bInAllowNonLoopback;

	// Validate listen host against loopback policy
	ListenHost = InListenHost.IsEmpty() ? TEXT("127.0.0.1") : InListenHost;
	if (ListenHost.Equals(TEXT("localhost"), ESearchCase::IgnoreCase))
	{
		ListenHost = TEXT("127.0.0.1");
	}
	else if (ListenHost == TEXT("[::1]"))
	{
		ListenHost = TEXT("::1");
	}

	bool bIsLoopback = ListenHost == TEXT("127.0.0.1") || ListenHost == TEXT("::1");
	if (!bIsLoopback && !bAllowNonLoopback)
	{
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("ListenHost '%s' is not loopback and AllowNonLoopback is false — falling back to 127.0.0.1"),
			*ListenHost);
		ListenHost = TEXT("127.0.0.1");
	}
	else if (!bIsLoopback)
	{
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("SECURITY: Binding to non-loopback address '%s'. Native MCP is exposed to your local network."),
			*ListenHost);
	}

	// Load server identity & instructions from server-info.json
	{
		FString ServerInfoPath = FPaths::Combine(PluginDir, TEXT("Resources/MCP/server-info.json"));
		FString JsonString;
		if (FFileHelper::LoadFileToString(JsonString, *ServerInfoPath))
		{
			TSharedPtr<FJsonObject> JsonObj;
			TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonString);
			if (FJsonSerializer::Deserialize(Reader, JsonObj) && JsonObj.IsValid())
			{
				JsonObj->TryGetStringField(TEXT("name"), ServerName);
				JsonObj->TryGetStringField(TEXT("version"), ServerVersion);
				JsonObj->TryGetStringField(TEXT("instructions"), BaseInstructions);

				UE_LOG(LogMcpNativeTransport, Log,
					TEXT("Loaded server-info.json: %s v%s"), *ServerName, *ServerVersion);
			}
			else
			{
				UE_LOG(LogMcpNativeTransport, Warning,
					TEXT("Failed to parse server-info.json -- using defaults"));
			}
		}
		else
		{
			UE_LOG(LogMcpNativeTransport, Warning,
				TEXT("server-info.json not found at %s -- using defaults"), *ServerInfoPath);
		}
	}

	UE_LOG(LogMcpNativeTransport, Log,
		TEXT("Tool registry: %d self-describing tools registered"),
		FMcpToolRegistry::Get().GetToolCount());

	// Create stop event and launch accept thread
	StopEvent = FPlatformProcess::GetSynchEventFromPool(true);
	BindCompleteEvent = FPlatformProcess::GetSynchEventFromPool(false);
	bStopping.store(false);
	bBindSuccess.store(false);

	Thread = FRunnableThread::Create(this, TEXT("McpNativeHTTPServer"), 0, TPri_Normal);
	if (!Thread)
	{
		UE_LOG(LogMcpNativeTransport, Error, TEXT("Failed to create HTTP server thread"));
		FPlatformProcess::ReturnSynchEventToPool(BindCompleteEvent);
		BindCompleteEvent = nullptr;
		FPlatformProcess::ReturnSynchEventToPool(StopEvent);
		StopEvent = nullptr;
		return false;
	}

	// Wait for the thread to complete bind/listen before reporting success
	BindCompleteEvent->Wait();
	FPlatformProcess::ReturnSynchEventToPool(BindCompleteEvent);
	BindCompleteEvent = nullptr;

	if (!bBindSuccess.load())
	{
		UE_LOG(LogMcpNativeTransport, Error,
			TEXT("Failed to start native MCP server on %s:%d — bind/listen failed"), *ListenHost, Port);
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
		FPlatformProcess::ReturnSynchEventToPool(StopEvent);
		StopEvent = nullptr;
		return false;
	}

	UE_LOG(LogMcpNativeTransport, Log,
		TEXT("Native MCP server started on http://%s:%d/mcp"), *ListenHost, Port);
	return true;
}

void FMcpNativeTransport::Stop()
{
	// FRunnable::Stop() — lightweight signal, called by Thread->Kill()
	bStopping.store(true);
	if (StopEvent)
	{
		StopEvent->Trigger();
	}
	// Close listen socket to unblock Accept()
	if (ListenSocket)
	{
		ListenSocket->Close();
	}
}

void FMcpNativeTransport::Shutdown()
{
	Stop();  // Signal the accept thread

	// Wait for accept thread to finish
	if (Thread)
	{
		Thread->Kill(true);  // Calls Stop() again (no-op — already signaled)
		delete Thread;
		Thread = nullptr;
	}

	// Accept thread is joined; single-threaded from here. Destroy the listen
	// socket exactly once (Stop() only Close()s it to unblock the accept wait).
	if (ListenSocket)
	{
		ListenSocket->Close();
		if (ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM))
		{
			SocketSub->DestroySocket(ListenSocket);
		}
		ListenSocket = nullptr;
	}

	// Wait for in-flight connection handlers and async writes to finish.
	// IMPORTANT: Shutdown runs on GameThread. HandleToolsCall dispatches
	// ProcessAutomationRequest → CompletePendingRequest to GameThread via
	// AsyncTask. If we block GameThread with a plain spin-wait, those tasks
	// can never execute and PendingAsyncWrites never reaches 0 → deadlock.
	// Solution: pump GameThread tasks while waiting so queued handlers drain.
	{
		double WaitStart = FPlatformTime::Seconds();
		constexpr double WarnAfter = 15.0;
		bool bWarned = false;
		while (ActiveConnectionCount.load() > 0 || PendingAsyncWrites.load() > 0)
		{
			if (IsInGameThread())
			{
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			}
			FPlatformProcess::Sleep(0.01f);
			double Elapsed = FPlatformTime::Seconds() - WaitStart;
			if (!bWarned && Elapsed > WarnAfter)
			{
				UE_LOG(LogMcpNativeTransport, Warning,
					TEXT("Shutdown stalled: %d active connections, %d pending async writes after %.0fs"),
					ActiveConnectionCount.load(), PendingAsyncWrites.load(), Elapsed);
				bWarned = true;
			}
		}
	}

	if (StopEvent)
	{
		FPlatformProcess::ReturnSynchEventToPool(StopEvent);
		StopEvent = nullptr;
	}

	// Answer any still-parked tools/call connections with an error, then close them.
	// WriteMutex is taken per-connection to synchronize with in-flight async writes.
	{
		ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		FScopeLock Lock(&PendingConnectionsMutex);
		for (auto& [RequestId, Conn] : PendingConnections)
		{
			if (Conn.IsValid())
			{
				FScopeLock WriteLock(&Conn->WriteMutex);
				if (Conn->Socket)
				{
					// Pull-only: the socket is still awaiting its single HTTP response, so
					// send a plain JSON-RPC error response (not an SSE frame — that would be
					// a malformed reply with no status line/headers).
					FString ErrorJson = FMcpJsonRpc::BuildError(
						Conn->JsonRpcId, FMcpJsonRpc::ErrorInternalError,
						TEXT("Server shutting down"));
					SendHttpResponse(Conn->Socket, 503, TEXT("application/json"),
						ErrorJson, {}, Conn->CorsOrigin);

					Conn->Socket->Close();
					if (SocketSub)
					{
						SocketSub->DestroySocket(Conn->Socket);
					}
					Conn->Socket = nullptr;
				}
			}
		}
		PendingConnections.Empty();
	}

	{
		FScopeLock Lock(&SessionMutex);
		ActiveSessions.Empty();
	}

	UE_LOG(LogMcpNativeTransport, Log, TEXT("Native MCP server stopped"));
}

// ─── Socket Helper ──────────────────────────────────────────────────────────

bool FMcpNativeTransport::SendAllBytes(FSocket* Socket, const uint8* Data, int32 Length)
{
	static constexpr double WriteTimeoutSeconds = 5.0;
	const double Deadline = FPlatformTime::Seconds() + WriteTimeoutSeconds;

	int32 TotalSent = 0;
	while (TotalSent < Length)
	{
		const double Remaining = Deadline - FPlatformTime::Seconds();
		if (Remaining <= 0.0)
		{
			return false;
		}
		if (!Socket->Wait(ESocketWaitConditions::WaitForWrite,
			FTimespan::FromSeconds(FMath::Min(Remaining, 1.0))))
		{
			return false;
		}
		int32 BytesSent = 0;
		if (!Socket->Send(Data + TotalSent, Length - TotalSent, BytesSent))
		{
			return false;
		}
		if (BytesSent <= 0)
		{
			return false;
		}
		TotalSent += BytesSent;
	}
	return true;
}

// ─── Accept Loop (FRunnable::Run) ───────────────────────────────────────────

uint32 FMcpNativeTransport::Run()
{
	ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!SocketSub)
	{
		UE_LOG(LogMcpNativeTransport, Error, TEXT("Failed to get socket subsystem"));
		bBindSuccess.store(false);
		if (BindCompleteEvent) BindCompleteEvent->Trigger();
		return 1;
	}

	ListenSocket = SocketSub->CreateSocket(NAME_Stream,
		TEXT("McpNativeHTTPListenSocket"), FName());
	if (!ListenSocket)
	{
		UE_LOG(LogMcpNativeTransport, Error, TEXT("Failed to create listen socket"));
		bBindSuccess.store(false);
		if (BindCompleteEvent) BindCompleteEvent->Trigger();
		return 1;
	}

	ListenSocket->SetReuseAddr(true);
	ListenSocket->SetNonBlocking(false);

	TSharedRef<FInternetAddr> BindAddr = SocketSub->CreateInternetAddr();
	bool bIsValid = false;
	BindAddr->SetIp(*ListenHost, bIsValid);
	BindAddr->SetPort(ListenPort);

	if (!bIsValid)
	{
		UE_LOG(LogMcpNativeTransport, Error,
			TEXT("Invalid listen host: %s — falling back to 127.0.0.1"), *ListenHost);
		BindAddr->SetIp(TEXT("127.0.0.1"), bIsValid);
	}

	if (!ListenSocket->Bind(*BindAddr))
	{
		UE_LOG(LogMcpNativeTransport, Error,
			TEXT("Failed to bind to %s:%d"), *ListenHost, ListenPort);
		SocketSub->DestroySocket(ListenSocket);
		ListenSocket = nullptr;
		bBindSuccess.store(false);
		if (BindCompleteEvent) BindCompleteEvent->Trigger();
		return 1;
	}

	if (!ListenSocket->Listen(5))
	{
		UE_LOG(LogMcpNativeTransport, Error, TEXT("Failed to listen on socket"));
		SocketSub->DestroySocket(ListenSocket);
		ListenSocket = nullptr;
		bBindSuccess.store(false);
		if (BindCompleteEvent) BindCompleteEvent->Trigger();
		return 1;
	}

	// Signal Start() that bind/listen succeeded
	bBindSuccess.store(true);
	if (BindCompleteEvent) BindCompleteEvent->Trigger();

	UE_LOG(LogMcpNativeTransport, Verbose,
		TEXT("Accept loop started on port %d"), ListenPort);

	double LastAcceptThreadSweepSeconds = 0.0;
	while (!bStopping.load())
	{
		// Timed wait instead of a blocking Accept so this thread can also run
		// the stale-request sweep. The game-thread sweep (Tick) starves during
		// blocking modals and long synchronous handlers — exactly when parked
		// requests need to time out — so this thread is the reliable reaper.
		bool bHasPendingConnection = false;
		if (!ListenSocket->WaitForPendingConnection(bHasPendingConnection, FTimespan::FromSeconds(1.0)))
		{
			if (bStopping.load())
			{
				break;
			}
			FPlatformProcess::Sleep(0.25f);
		}

		if (FPlatformTime::Seconds() - LastAcceptThreadSweepSeconds > 5.0)
		{
			LastAcceptThreadSweepSeconds = FPlatformTime::Seconds();
			CleanupStaleRequests();
		}

		if (!bHasPendingConnection)
		{
			continue;
		}

		FSocket* ClientSocket = ListenSocket->Accept(TEXT("McpNativeHTTPClient"));

		if (bStopping.load() || !ListenSocket)
		{
			if (ClientSocket)
			{
				ClientSocket->Close();
				SocketSub->DestroySocket(ClientSocket);
			}
			break;
		}

		if (ClientSocket)
		{
			ClientSocket->SetNoDelay(true);
			int32 Count = ActiveConnectionCount.fetch_add(1);
			if (Count >= MaxConcurrentConnections)
			{
				ActiveConnectionCount.fetch_sub(1);
				SendHttpResponse(ClientSocket, 503, TEXT("text/plain"), TEXT("Service Unavailable"));
				ClientSocket->Close();
				SocketSub->DestroySocket(ClientSocket);
			}
			else
			{
				// Lifetime safety: ActiveConnectionCount is incremented before dispatch,
				// and Shutdown waits for it to drain before destroying this transport.
				FMcpNativeTransport* Transport = this;
				Async(EAsyncExecution::ThreadPool, [Transport, ClientSocket]()
				{
					Transport->HandleConnection(ClientSocket);
					Transport->ActiveConnectionCount.fetch_sub(1);
				});
			}
		}
		else
		{
			// Accept failed (transient) — brief sleep before retrying
			FPlatformProcess::Sleep(0.01f);
		}
	}

	// ListenSocket is destroyed by Shutdown() after this thread is joined.
	// Destroying it here raced Stop()'s Close() (Thread->Kill re-invokes Stop
	// from the game thread) — use-after-free on editor exit.

	UE_LOG(LogMcpNativeTransport, Verbose, TEXT("Accept loop exited"));
	return 0;
}

// ─── Connection Handler ─────────────────────────────────────────────────────

void FMcpNativeTransport::HandleConnection(FSocket* ClientSocket)
{
	ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	FParsedHttpRequest HttpReq;
	if (!ReadHttpRequest(ClientSocket, HttpReq))
	{
		SendHttpResponse(ClientSocket, 400, TEXT("text/plain"), TEXT("Bad Request"));
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Only accept /mcp path
	if (HttpReq.Path != TEXT("/mcp"))
	{
		SendHttpResponse(ClientSocket, 404, TEXT("text/plain"), TEXT("Not Found"));
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Browser access to the native MCP endpoint is only allowed when capability
	// tokens are enabled; non-browser local clients do not require CORS.
	if (HttpReq.Method == TEXT("OPTIONS"))
	{
		if (IsAllowedCorsOrigin(HttpReq.Origin))
		{
			SendHttpResponse(ClientSocket, 204, TEXT("text/plain"), FString(), {}, HttpReq.Origin);
		}
		else
		{
			SendHttpResponse(ClientSocket, 403, TEXT("text/plain"),
				TEXT("CORS preflight requires capability-token protection"));
		}
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	if (!HttpReq.Origin.IsEmpty() && !IsAllowedCorsOrigin(HttpReq.Origin))
	{
		SendHttpResponse(ClientSocket, 403, TEXT("text/plain"), TEXT("Invalid Origin"));
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Capability token validation
	{
		const UMcpAutomationBridgeSettings* Settings = GetDefault<UMcpAutomationBridgeSettings>();
		if (Settings && Settings->bRequireCapabilityToken)
		{
			if (HttpReq.CapabilityToken.IsEmpty() || HttpReq.CapabilityToken != Settings->CapabilityToken)
			{
				UE_LOG(LogMcpNativeTransport, Warning, TEXT("Capability token mismatch - rejecting connection"));
				FString ErrorBody = FMcpJsonRpc::BuildError(
					MakeShared<FJsonValueNull>(), FMcpJsonRpc::ErrorInvalidRequest,
					TEXT("Invalid capability token"));
				SendHttpResponse(ClientSocket, 401, TEXT("application/json"), ErrorBody, {}, HttpReq.Origin);
				ClientSocket->Close();
				SocketSub->DestroySocket(ClientSocket);
				return;
			}
		}
	}

	// ── DELETE /mcp — session termination ──
	if (HttpReq.Method == TEXT("DELETE"))
	{
		FString SessionError;
		ESessionValidationResult SessionStatus = ValidateSession(HttpReq.SessionId, SessionError);
		if (SessionStatus != ESessionValidationResult::Valid)
		{
			SendHttpResponse(ClientSocket, GetSessionValidationStatusCode(SessionStatus),
				TEXT("text/plain"), SessionError, {}, HttpReq.Origin);
			ClientSocket->Close();
			SocketSub->DestroySocket(ClientSocket);
			return;
		}

		if (!HttpReq.SessionId.IsEmpty())
		{
			{
				FScopeLock Lock(&SessionMutex);
				if (ActiveSessions.Remove(HttpReq.SessionId) > 0)
				{
					UE_LOG(LogMcpNativeTransport, Log,
						TEXT("Session %s terminated by client (remaining: %d)"),
						*HttpReq.SessionId, ActiveSessions.Num());
				}
			}
		}
		SendHttpResponse(ClientSocket, 200, TEXT("text/plain"), FString(), {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// ── GET /mcp — pull-only: no server→client notification stream (405, spec-allowed) ──
	if (HttpReq.Method == TEXT("GET"))
	{
		SendHttpResponse(ClientSocket, 405, TEXT("text/plain"),
			TEXT("Method Not Allowed: this server does not offer an SSE notification stream"),
			{}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// ── POST /mcp — JSON-RPC ──
	if (HttpReq.Method != TEXT("POST"))
	{
		SendHttpResponse(ClientSocket, 405, TEXT("text/plain"), TEXT("Method Not Allowed"), {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	FMcpJsonRpcRequest Rpc = FMcpJsonRpc::ParseRequest(HttpReq.Body);
	if (!Rpc.bValid)
	{
		int32 ErrorCode = (Rpc.ErrorType == EMcpJsonRpcError::ParseError)
			? FMcpJsonRpc::ErrorParseError
			: FMcpJsonRpc::ErrorInvalidRequest;
		// Echo id for InvalidRequest if available; null for ParseError per JSON-RPC 2.0
		TSharedPtr<FJsonValue> ErrorId = (Rpc.ErrorType == EMcpJsonRpcError::ParseError)
			? MakeShared<FJsonValueNull>()
			: (Rpc.Id.IsValid() ? Rpc.Id : MakeShared<FJsonValueNull>());
		FString ErrorBody = FMcpJsonRpc::BuildError(ErrorId, ErrorCode,
			(Rpc.ErrorType == EMcpJsonRpcError::ParseError)
				? TEXT("Parse error") : TEXT("Invalid Request"));
		SendHttpResponse(ClientSocket, 400, TEXT("application/json"), ErrorBody, {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	if (Rpc.bIsNotification && Rpc.Method == TEXT("initialize"))
	{
		FString ErrorBody = FMcpJsonRpc::BuildError(
			MakeShared<FJsonValueNull>(), FMcpJsonRpc::ErrorInvalidRequest,
			TEXT("initialize must include an id"));
		SendHttpResponse(ClientSocket, 400, TEXT("application/json"), ErrorBody, {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Session validation (skip for initialize)
	if (Rpc.Method != TEXT("initialize"))
	{
		FString SessionError;
		ESessionValidationResult SessionStatus = ValidateSession(HttpReq.SessionId, SessionError);
		if (SessionStatus != ESessionValidationResult::Valid)
		{
			FString ErrorBody = FMcpJsonRpc::BuildError(
				Rpc.Id, FMcpJsonRpc::ErrorInvalidRequest, SessionError);
			SendHttpResponse(ClientSocket, GetSessionValidationStatusCode(SessionStatus),
				TEXT("application/json"), ErrorBody, {}, HttpReq.Origin);
			ClientSocket->Close();
			SocketSub->DestroySocket(ClientSocket);
			return;
		}
	}

	// Notifications (no id) — 202 Accepted after session validation.
	if (Rpc.bIsNotification)
	{
		UE_LOG(LogMcpNativeTransport, Log,
			TEXT("Received notification: %s"), *Rpc.Method);
		SendHttpResponse(ClientSocket, 202, TEXT("text/plain"), FString(), {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// ── Method dispatch ──

	if (Rpc.Method == TEXT("initialize"))
	{
		FString NewSessionId;
		FString ResponseBody = HandleInitialize(Rpc.Params, Rpc.Id, NewSessionId);
		TMap<FString, FString> Headers;
		Headers.Add(TEXT("Mcp-Session-Id"), NewSessionId);
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ResponseBody, Headers, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	if (Rpc.Method == TEXT("tools/list"))
	{
		FString ResponseBody = HandleToolsList(Rpc.Id, HttpReq.Query, HttpReq.SessionId);
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ResponseBody, {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// ── prompts/resources (read-only server content) ──
	if (Rpc.Method == TEXT("prompts/list") || Rpc.Method == TEXT("resources/list") ||
		Rpc.Method == TEXT("prompts/get") || Rpc.Method == TEXT("resources/read"))
	{
		FString ResponseBody;
		if (Rpc.Method == TEXT("prompts/list"))
		{
			auto ResultObj = MakeShared<FJsonObject>();
			TArray<TSharedPtr<FJsonValue>> PromptArr;
			for (const FMcpPromptDesc& P : FMcpResourceRegistry::Get().ListPrompts())
			{
				auto PObj = MakeShared<FJsonObject>();
				PObj->SetStringField(TEXT("name"), P.Name);
				if (!P.Title.IsEmpty()) PObj->SetStringField(TEXT("title"), P.Title);
				if (!P.Description.IsEmpty()) PObj->SetStringField(TEXT("description"), P.Description);
				if (P.Arguments.Num() > 0)
				{
					TArray<TSharedPtr<FJsonValue>> ArgArr;
					for (const FMcpPromptArgument& A : P.Arguments)
					{
						auto AObj = MakeShared<FJsonObject>();
						AObj->SetStringField(TEXT("name"), A.Name);
						if (!A.Description.IsEmpty()) AObj->SetStringField(TEXT("description"), A.Description);
						AObj->SetBoolField(TEXT("required"), A.bRequired);
						ArgArr.Add(MakeShared<FJsonValueObject>(AObj));
					}
					PObj->SetArrayField(TEXT("arguments"), ArgArr);
				}
				PromptArr.Add(MakeShared<FJsonValueObject>(PObj));
			}
			ResultObj->SetArrayField(TEXT("prompts"), PromptArr);
			ResponseBody = FMcpJsonRpc::BuildResponse(Rpc.Id, ResultObj);
		}
		else if (Rpc.Method == TEXT("resources/list"))
		{
			auto ResultObj = MakeShared<FJsonObject>();
			TArray<TSharedPtr<FJsonValue>> ResArr;
			for (const FMcpResourceDesc& R : FMcpResourceRegistry::Get().ListResources())
			{
				auto RObj = MakeShared<FJsonObject>();
				RObj->SetStringField(TEXT("uri"), R.Uri);
				RObj->SetStringField(TEXT("name"), R.Name);
				if (!R.Title.IsEmpty()) RObj->SetStringField(TEXT("title"), R.Title);
				if (!R.Description.IsEmpty()) RObj->SetStringField(TEXT("description"), R.Description);
				RObj->SetStringField(TEXT("mimeType"), R.MimeType);
				ResArr.Add(MakeShared<FJsonValueObject>(RObj));
			}
			ResultObj->SetArrayField(TEXT("resources"), ResArr);
			ResponseBody = FMcpJsonRpc::BuildResponse(Rpc.Id, ResultObj);
		}
		else if (Rpc.Method == TEXT("prompts/get"))
		{
			FString PromptName;
			if (Rpc.Params.IsValid()) Rpc.Params->TryGetStringField(TEXT("name"), PromptName);
			TMap<FString, FString> PromptArgs;
			const TSharedPtr<FJsonObject>* ArgsObj = nullptr;
			if (Rpc.Params.IsValid() && Rpc.Params->TryGetObjectField(TEXT("arguments"), ArgsObj) && ArgsObj)
			{
				for (const auto& Pair : (*ArgsObj)->Values)
				{
					FString V;
					if (Pair.Value.IsValid() && Pair.Value->TryGetString(V)) PromptArgs.Add(FString(*Pair.Key), V);
				}
			}
			FMcpPromptDesc Prompt;
			if (!FMcpResourceRegistry::Get().GetPrompt(PromptName, PromptArgs, Prompt))
			{
				FString Err = FMcpJsonRpc::BuildError(Rpc.Id, FMcpJsonRpc::ErrorInvalidParams,
					FString::Printf(TEXT("Unknown prompt '%s'"), *PromptName));
				SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Err, {}, HttpReq.Origin);
				ClientSocket->Close();
				SocketSub->DestroySocket(ClientSocket);
				return;
			}
			auto ResultObj = MakeShared<FJsonObject>();
			if (!Prompt.Description.IsEmpty()) ResultObj->SetStringField(TEXT("description"), Prompt.Description);
			TArray<TSharedPtr<FJsonValue>> Messages;
			auto Msg = MakeShared<FJsonObject>();
			Msg->SetStringField(TEXT("role"), TEXT("user"));
			auto Content = MakeShared<FJsonObject>();
			Content->SetStringField(TEXT("type"), TEXT("text"));
			Content->SetStringField(TEXT("text"), Prompt.Text);
			Msg->SetObjectField(TEXT("content"), Content);
			Messages.Add(MakeShared<FJsonValueObject>(Msg));
			ResultObj->SetArrayField(TEXT("messages"), Messages);
			ResponseBody = FMcpJsonRpc::BuildResponse(Rpc.Id, ResultObj);
		}
		else // resources/read
		{
			FString Uri;
			if (Rpc.Params.IsValid()) Rpc.Params->TryGetStringField(TEXT("uri"), Uri);
			FMcpResourceDesc Resource;
			if (!FMcpResourceRegistry::Get().ReadResource(Uri, Resource))
			{
				FString Err = FMcpJsonRpc::BuildError(Rpc.Id, FMcpJsonRpc::ErrorInvalidParams,
					FString::Printf(TEXT("Unknown resource '%s'"), *Uri));
				SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Err, {}, HttpReq.Origin);
				ClientSocket->Close();
				SocketSub->DestroySocket(ClientSocket);
				return;
			}
			auto ResultObj = MakeShared<FJsonObject>();
			TArray<TSharedPtr<FJsonValue>> Contents;
			auto Content = MakeShared<FJsonObject>();
			Content->SetStringField(TEXT("uri"), Resource.Uri);
			Content->SetStringField(TEXT("mimeType"), Resource.MimeType);
			Content->SetStringField(TEXT("text"), Resource.Text);
			Contents.Add(MakeShared<FJsonValueObject>(Content));
			ResultObj->SetArrayField(TEXT("contents"), Contents);
			ResponseBody = FMcpJsonRpc::BuildResponse(Rpc.Id, ResultObj);
		}
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ResponseBody, {}, HttpReq.Origin);
		ClientSocket->Close();
		SocketSub->DestroySocket(ClientSocket);
		return;
	}

	if (Rpc.Method == TEXT("tools/call"))
	{
		// HandleToolsCall takes ownership of the socket: it's parked until the
		// game-thread request completes, then a single application/json response
		// is written (pull-only — no SSE streaming).
		HandleToolsCall(Rpc.Params, Rpc.Id, ClientSocket, HttpReq.SessionId, HttpReq.Origin);
		return;  // Socket NOT closed here — parked until the response is sent
	}

	// Unknown method
	FString ErrorBody = FMcpJsonRpc::BuildError(
		Rpc.Id, FMcpJsonRpc::ErrorMethodNotFound,
		FString::Printf(TEXT("Unknown method: %s"), *Rpc.Method));
	SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ErrorBody, {}, HttpReq.Origin);
	ClientSocket->Close();
	SocketSub->DestroySocket(ClientSocket);
}

// ─── HTTP Parsing ───────────────────────────────────────────────────────────

bool FMcpNativeTransport::ReadHttpRequest(FSocket* Socket, FParsedHttpRequest& OutRequest)
{
	// Read headers: drain the socket in chunks (not one byte per syscall) and scan for
	// the CRLFCRLF terminator. When nothing is buffered, block on Socket->Wait(WaitForRead)
	// instead of sleep-spinning. Bytes read past the terminator are the start of the body
	// and are carried into the body phase below via LeftoverBodyBytes.
	static constexpr int32 MaxHeaderSize = 8192;
	const double Deadline = FPlatformTime::Seconds() + 5.0;  // 5s overall read timeout

	TArray<uint8> Buffer;
	Buffer.Reserve(2048);
	uint8 Chunk[2048];
	int32 HeaderEnd = INDEX_NONE;  // index one past the terminating \r\n\r\n

	while (HeaderEnd == INDEX_NONE)
	{
		uint32 PendingSize = 0;
		if (Socket->HasPendingData(PendingSize) && PendingSize > 0)
		{
			int32 BytesRead = 0;
			if (!Socket->Recv(Chunk, sizeof(Chunk), BytesRead))
			{
				UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP header read: recv error"));
				return false;
			}
			if (BytesRead > 0)
			{
				// Scan from the previous length (clamped to >=3) so a terminator split
				// across two chunks is still found via the 4-byte window.
				const int32 ScanFrom = FMath::Max(3, Buffer.Num());
				Buffer.Append(Chunk, BytesRead);
				for (int32 i = ScanFrom; i < Buffer.Num(); ++i)
				{
					if (Buffer[i - 3] == '\r' && Buffer[i - 2] == '\n'
						&& Buffer[i - 1] == '\r' && Buffer[i] == '\n')
					{
						HeaderEnd = i + 1;
						break;
					}
				}
				if (HeaderEnd != INDEX_NONE)
				{
					break;
				}
				if (Buffer.Num() > MaxHeaderSize)
				{
					UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP headers too large"));
					return false;
				}
				continue;  // keep draining whatever else is buffered before we block
			}
		}

		const double Now = FPlatformTime::Seconds();
		if (Now >= Deadline)
		{
			UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP header read timeout"));
			return false;
		}
		// Block until readable (or a 1s slice) instead of busy-polling. A socket that
		// reports readable but has no pending data means the peer closed the connection.
		if (Socket->Wait(ESocketWaitConditions::WaitForRead,
				FTimespan::FromSeconds(FMath::Min(Deadline - Now, 1.0))))
		{
			uint32 P = 0;
			if (!Socket->HasPendingData(P) || P == 0)
			{
				UE_LOG(LogMcpNativeTransport, Warning,
					TEXT("HTTP header read: peer closed connection"));
				return false;
			}
		}
	}

	// Parse headers (the [0, HeaderEnd) span; anything after is the start of the body).
	FUTF8ToTCHAR HeaderConverter(reinterpret_cast<const ANSICHAR*>(Buffer.GetData()), HeaderEnd);
	FString HeaderStr(HeaderConverter.Length(), HeaderConverter.Get());

	TArray<FString> Lines;
	HeaderStr.ParseIntoArray(Lines, TEXT("\r\n"));
	if (Lines.Num() == 0)
	{
		return false;
	}

	// Request line: "POST /mcp HTTP/1.1"
	TArray<FString> RequestParts;
	Lines[0].ParseIntoArrayWS(RequestParts);
	if (RequestParts.Num() < 2)
	{
		return false;
	}
	OutRequest.Method = RequestParts[0];
	{
		FString Target = RequestParts[1];
		FString PathPart, QueryPart;
		if (Target.Split(TEXT("?"), &PathPart, &QueryPart))
		{
			OutRequest.Path = PathPart;
			OutRequest.Query = QueryPart;
		}
		else
		{
			OutRequest.Path = Target;
			OutRequest.Query.Empty();
		}
	}

	// Parse headers
	OutRequest.ContentLength = 0;
	bool bHasContentLength = false;
	for (int32 i = 1; i < Lines.Num(); ++i)
	{
		FString Key, Value;
		if (Lines[i].Split(TEXT(":"), &Key, &Value))
		{
			Key.TrimStartAndEndInline();
			Value.TrimStartAndEndInline();

			if (Key.Equals(TEXT("Content-Length"), ESearchCase::IgnoreCase))
			{
				if (bHasContentLength)
				{
					UE_LOG(LogMcpNativeTransport, Warning, TEXT("Duplicate Content-Length header"));
					return false;
				}

				int32 ParsedContentLength = 0;
				if (!LexTryParseString(ParsedContentLength, *Value))
				{
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("Invalid Content-Length header: %s"), *Value);
					return false;
				}

				OutRequest.ContentLength = ParsedContentLength;
				bHasContentLength = true;
			}
			else if (Key.Equals(TEXT("Mcp-Session-Id"), ESearchCase::IgnoreCase))
			{
				OutRequest.SessionId = Value;
			}
			else if (Key.Equals(TEXT("Accept"), ESearchCase::IgnoreCase))
			{
				OutRequest.Accept = Value;
			}
			else if (Key.Equals(TEXT("X-MCP-Capability-Token"), ESearchCase::IgnoreCase))
			{
				OutRequest.CapabilityToken = Value;
			}
			else if (Key.Equals(TEXT("Origin"), ESearchCase::IgnoreCase))
			{
				OutRequest.Origin = Value;
			}
		}
	}

	// Read body
	static constexpr int32 MaxBodySize = 5 * 1024 * 1024;  // 5MB
	if (OutRequest.ContentLength < 0 || OutRequest.ContentLength > MaxBodySize)
	{
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("Invalid HTTP body size: %d bytes"), OutRequest.ContentLength);
		return false;
	}

	if (OutRequest.ContentLength > 0)
	{
		TArray<uint8> BodyBuf;
		BodyBuf.SetNumUninitialized(OutRequest.ContentLength);
		int32 TotalRead = 0;

		// Seed the body with any bytes we already read past the header terminator.
		const int32 LeftoverBodyBytes = Buffer.Num() - HeaderEnd;
		if (LeftoverBodyBytes > 0)
		{
			const int32 CopyN = FMath::Min(LeftoverBodyBytes, OutRequest.ContentLength);
			FMemory::Memcpy(BodyBuf.GetData(), Buffer.GetData() + HeaderEnd, CopyN);
			TotalRead = CopyN;
		}

		while (TotalRead < OutRequest.ContentLength)
		{
			uint32 PendingData = 0;
			if (Socket->HasPendingData(PendingData) && PendingData > 0)
			{
				int32 BytesRead = 0;
				if (!Socket->Recv(BodyBuf.GetData() + TotalRead,
					OutRequest.ContentLength - TotalRead, BytesRead))
				{
					UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP body read: recv error (read %d/%d)"), TotalRead, OutRequest.ContentLength);
					return false;
				}
				if (BytesRead > 0)
				{
					TotalRead += BytesRead;
					continue;
				}
			}

			const double Now = FPlatformTime::Seconds();
			if (Now >= Deadline)
			{
				UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP body read timeout (read %d/%d)"), TotalRead, OutRequest.ContentLength);
				return false;
			}
			// Block until more data arrives instead of sleep-spinning; readable-with-no-data
			// means the peer closed before sending the full body.
			if (Socket->Wait(ESocketWaitConditions::WaitForRead,
					FTimespan::FromSeconds(FMath::Min(Deadline - Now, 1.0))))
			{
				uint32 P = 0;
				if (!Socket->HasPendingData(P) || P == 0)
				{
					UE_LOG(LogMcpNativeTransport, Warning, TEXT("HTTP body read: peer closed connection (read %d/%d)"), TotalRead, OutRequest.ContentLength);
					return false;
				}
			}
		}

		FUTF8ToTCHAR BodyConverter(reinterpret_cast<const ANSICHAR*>(BodyBuf.GetData()), TotalRead);
		OutRequest.Body = FString(BodyConverter.Length(), BodyConverter.Get());
	}

	return true;
}

// ─── HTTP Response Helpers ──────────────────────────────────────────────────

bool FMcpNativeTransport::SendHttpResponse(FSocket* Socket, int32 StatusCode,
	const FString& ContentType, const FString& Body,
	const TMap<FString, FString>& ExtraHeaders,
	const FString& CorsOrigin)
{
	FString StatusText;
	switch (StatusCode)
	{
	case 200: StatusText = TEXT("OK"); break;
	case 202: StatusText = TEXT("Accepted"); break;
	case 204: StatusText = TEXT("No Content"); break;
	case 400: StatusText = TEXT("Bad Request"); break;
	case 403: StatusText = TEXT("Forbidden"); break;
	case 404: StatusText = TEXT("Not Found"); break;
	case 405: StatusText = TEXT("Method Not Allowed"); break;
	case 401: StatusText = TEXT("Unauthorized"); break;
	case 406: StatusText = TEXT("Not Acceptable"); break;
	case 429: StatusText = TEXT("Too Many Requests"); break;
	case 500: StatusText = TEXT("Internal Server Error"); break;
	case 503: StatusText = TEXT("Service Unavailable"); break;
	default:  StatusText = TEXT("Unknown"); break;
	}

	FTCHARToUTF8 BodyUtf8(*Body);
	const int32 BodyLength = BodyUtf8.Length();

	FString Response = FString::Printf(
		TEXT("HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: close\r\n"),
		StatusCode, *StatusText, *ContentType, BodyLength);
	AppendCorsHeaders(Response, CorsOrigin);

	for (const auto& [Key, Value] : ExtraHeaders)
	{
		Response += FString::Printf(TEXT("%s: %s\r\n"), *Key, *Value);
	}
	Response += TEXT("\r\n");

	// Send header + body
	FTCHARToUTF8 HeaderUtf8(*Response);
	if (!SendAllBytes(Socket, reinterpret_cast<const uint8*>(HeaderUtf8.Get()),
		HeaderUtf8.Length()))
	{
		return false;
	}

	if (BodyLength > 0)
	{
		if (!SendAllBytes(Socket, reinterpret_cast<const uint8*>(BodyUtf8.Get()),
			BodyLength))
		{
			return false;
		}
	}

	return true;
}

bool FMcpNativeTransport::IsCorsEnabled() const
{
	const UMcpAutomationBridgeSettings* Settings = GetDefault<UMcpAutomationBridgeSettings>();
	return (ListenHost == TEXT("127.0.0.1") || ListenHost == TEXT("::1"))
		&& Settings
		&& Settings->bRequireCapabilityToken
		&& !Settings->CapabilityToken.IsEmpty();
}

bool FMcpNativeTransport::IsAllowedCorsOrigin(const FString& Origin) const
{
	if (!IsCorsEnabled())
	{
		return false;
	}

	const FString TrimmedOrigin = Origin.TrimStartAndEnd();
	if (TrimmedOrigin.IsEmpty() || TrimmedOrigin.Equals(TEXT("null"), ESearchCase::IgnoreCase) ||
		TrimmedOrigin.Contains(TEXT("\r")) || TrimmedOrigin.Contains(TEXT("\n")))
	{
		return false;
	}

	FString Scheme;
	FString Remainder;
	if (!TrimmedOrigin.Split(TEXT("://"), &Scheme, &Remainder))
	{
		return false;
	}
	if (!Scheme.Equals(TEXT("http"), ESearchCase::IgnoreCase) &&
		!Scheme.Equals(TEXT("https"), ESearchCase::IgnoreCase))
	{
		return false;
	}
	if (Remainder.IsEmpty() || Remainder.Contains(TEXT("/")))
	{
		return false;
	}

	auto IsDigitsOnly = [](const FString& Value) -> bool
	{
		if (Value.IsEmpty())
		{
			return false;
		}
		for (const TCHAR Character : Value)
		{
			if (Character < '0' || Character > '9')
			{
				return false;
			}
		}
		return true;
	};
	auto IsValidPort = [&IsDigitsOnly](const FString& PortText) -> bool
	{
		if (!IsDigitsOnly(PortText))
		{
			return false;
		}

		int32 PortNumber = 0;
		if (!LexTryParseString(PortNumber, *PortText))
		{
			return false;
		}
		return PortNumber > 0 && PortNumber <= 65535;
	};

	FString Host = Remainder;
	if (Host.StartsWith(TEXT("[")))
	{
		int32 EndBracket = INDEX_NONE;
		if (!Host.FindChar(TEXT(']'), EndBracket) || EndBracket <= 1)
		{
			return false;
		}

		const FString PortSuffix = Host.Mid(EndBracket + 1);
		if (!PortSuffix.IsEmpty())
		{
			if (!PortSuffix.StartsWith(TEXT(":")) || !IsValidPort(PortSuffix.Mid(1)))
			{
				return false;
			}
		}

		const FString BracketedHost = Host.Mid(1, EndBracket - 1);
		if (BracketedHost != TEXT("::1"))
		{
			return false;
		}
		Host = BracketedHost;
	}
	else
	{
		FString HostOnly;
		FString Port;
		if (Host.Split(TEXT(":"), &HostOnly, &Port))
		{
			if (!IsValidPort(Port))
			{
				return false;
			}
			Host = HostOnly;
		}
	}

	return Host.Equals(TEXT("localhost"), ESearchCase::IgnoreCase) ||
		Host == TEXT("127.0.0.1") ||
		Host == TEXT("::1");
}

void FMcpNativeTransport::AppendCorsHeaders(FString& Response, const FString& Origin) const
{
	if (!IsAllowedCorsOrigin(Origin))
	{
		return;
	}

	Response += FString::Printf(TEXT("Access-Control-Allow-Origin: %s\r\n"), *Origin.TrimStartAndEnd());
	Response += TEXT("Vary: Origin\r\n");
	Response += TEXT("Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n");
	Response += TEXT("Access-Control-Allow-Headers: Content-Type, Accept, Mcp-Session-Id, MCP-Protocol-Version, X-MCP-Capability-Token\r\n");
	Response += TEXT("Access-Control-Expose-Headers: Mcp-Session-Id, MCP-Protocol-Version\r\n");
}

// ─── Persistent Notification Streams (GET /mcp) ────────────────────────────

// HandleGetMcp / WriteNotificationEvent / WriteNotificationKeepalive / CloseNotificationStream
// removed — pull-only transport offers no GET /mcp notification stream (see docs/pull-architecture.md).

// ─── Initialize ─────────────────────────────────────────────────────────────

FString FMcpNativeTransport::HandleInitialize(
	const TSharedPtr<FJsonObject>& Params, const TSharedPtr<FJsonValue>& Id,
	FString& OutSessionId)
{
	// Extract client info for logging
	FString ClientName = TEXT("unknown");
	FString ClientVersion = TEXT("unknown");
	if (Params.IsValid())
	{
		const TSharedPtr<FJsonObject>* ClientInfoObj = nullptr;
		if (Params->TryGetObjectField(TEXT("clientInfo"), ClientInfoObj) && ClientInfoObj)
		{
			(*ClientInfoObj)->TryGetStringField(TEXT("name"), ClientName);
			(*ClientInfoObj)->TryGetStringField(TEXT("version"), ClientVersion);
		}
	}

	// Protocol negotiation: echo the client's version when we speak it, else
	// answer with the newest supported version.
	FString RequestedVersion;
	if (Params.IsValid())
	{
		Params->TryGetStringField(TEXT("protocolVersion"), RequestedVersion);
	}
	static const TArray<FString> SupportedVersions = {
		TEXT("2025-03-26"), TEXT("2025-06-18"), TEXT("2025-11-25")
	};
	const FString NegotiatedVersion = SupportedVersions.Contains(RequestedVersion)
		? RequestedVersion : SupportedVersions.Last();

	OutSessionId = FGuid::NewGuid().ToString();
	int32 CurrentSessionCount;
	{
		FScopeLock Lock(&SessionMutex);
		ActiveSessions.Add(OutSessionId, FPlatformTime::Seconds());
		SessionEnabledDomains.Remove(OutSessionId);
		CurrentSessionCount = ActiveSessions.Num();
	}

	auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("protocolVersion"), NegotiatedVersion);

	auto Capabilities = MakeShared<FJsonObject>();
	auto ToolsCap = MakeShared<FJsonObject>();
	// Pull-only, and the tool set is fixed for the server's lifetime.
	ToolsCap->SetBoolField(TEXT("listChanged"), false);
	Capabilities->SetObjectField(TEXT("tools"), ToolsCap);
	Result->SetObjectField(TEXT("capabilities"), Capabilities);

	auto ServerInfo = MakeShared<FJsonObject>();
	ServerInfo->SetStringField(TEXT("name"), ServerName);
	ServerInfo->SetStringField(TEXT("version"), ServerVersion);
	Result->SetObjectField(TEXT("serverInfo"), ServerInfo);

	// Combine base instructions (from server-info.json) + user instructions (from settings)
	FString CombinedInstructions = BaseInstructions;
	if (!UserInstructions.IsEmpty())
	{
		if (!CombinedInstructions.IsEmpty())
		{
			CombinedInstructions += TEXT("\n\n");
		}
		CombinedInstructions += UserInstructions;
	}
	if (!CombinedInstructions.IsEmpty())
	{
		Result->SetStringField(TEXT("instructions"), CombinedInstructions);
	}

	UE_LOG(LogMcpNativeTransport, Log,
		TEXT("MCP session initialized: %s (client: %s %s, active sessions: %d)"),
		*OutSessionId, *ClientName, *ClientVersion, CurrentSessionCount);

	return FMcpJsonRpc::BuildResponse(Id, Result);
}

// ─── Tools List ─────────────────────────────────────────────────────────────

FString FMcpNativeTransport::HandleToolsList(const TSharedPtr<FJsonValue>& Id, const FString& Query, const FString& SessionId)
{
	auto MakeMetaTool = [](const TCHAR* Name, const TCHAR* Description, TSharedPtr<FJsonObject> Props, TArray<FString> Required) -> TSharedPtr<FJsonValue>
	{
		auto ToolObj = MakeShared<FJsonObject>();
		ToolObj->SetStringField(TEXT("name"), Name);
		ToolObj->SetStringField(TEXT("description"), Description);
		auto Schema = MakeShared<FJsonObject>();
		Schema->SetStringField(TEXT("type"), TEXT("object"));
		Schema->SetObjectField(TEXT("properties"), Props);
		if (Required.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> Req;
			for (const FString& R : Required) { Req.Add(MakeShared<FJsonValueString>(R)); }
			Schema->SetArrayField(TEXT("required"), Req);
		}
		ToolObj->SetObjectField(TEXT("inputSchema"), Schema);
		return MakeShared<FJsonValueObject>(ToolObj);
	};

	auto BuildMetaTools = [&MakeMetaTool]() -> TArray<TSharedPtr<FJsonValue>>
	{
		TArray<TSharedPtr<FJsonValue>> Meta;
		{
			auto Props = MakeShared<FJsonObject>();
			auto QueryProp = MakeShared<FJsonObject>(); QueryProp->SetStringField(TEXT("type"), TEXT("string")); QueryProp->SetStringField(TEXT("description"), TEXT("Search query over action names, tools, and descriptions."));
			auto DomainProp = MakeShared<FJsonObject>(); DomainProp->SetStringField(TEXT("type"), TEXT("string")); DomainProp->SetStringField(TEXT("description"), TEXT("Optional domain/tool filter."));
			auto LimitProp = MakeShared<FJsonObject>(); LimitProp->SetStringField(TEXT("type"), TEXT("integer")); LimitProp->SetStringField(TEXT("description"), TEXT("Max results (default 15)."));
			Props->SetObjectField(TEXT("query"), QueryProp);
			Props->SetObjectField(TEXT("domain"), DomainProp);
			Props->SetObjectField(TEXT("limit"), LimitProp);
			Meta.Add(MakeMetaTool(TEXT("find_tools"), TEXT("Search the action catalog by keywords; returns matching (tool, action) pairs."), Props, {TEXT("query")}));
		}
		{
			auto Props = MakeShared<FJsonObject>();
			auto NameProp = MakeShared<FJsonObject>(); NameProp->SetStringField(TEXT("type"), TEXT("string")); NameProp->SetStringField(TEXT("description"), TEXT("Tool or tool.action name."));
			auto ActionProp = MakeShared<FJsonObject>(); ActionProp->SetStringField(TEXT("type"), TEXT("string")); ActionProp->SetStringField(TEXT("description"), TEXT("Action name (when tool and action are passed separately)."));
			Props->SetObjectField(TEXT("name"), NameProp);
			Props->SetObjectField(TEXT("action"), ActionProp);
			Meta.Add(MakeMetaTool(TEXT("describe_tool"), TEXT("Describe one tool/action: params, constraints, required set, annotations, policy verdict."), Props, {}));
		}
		{
			auto Props = MakeShared<FJsonObject>();
			auto NameProp = MakeShared<FJsonObject>(); NameProp->SetStringField(TEXT("type"), TEXT("string")); NameProp->SetStringField(TEXT("description"), TEXT("'tool.action' or tool name."));
			auto ArgsProp = MakeShared<FJsonObject>(); ArgsProp->SetStringField(TEXT("type"), TEXT("object")); ArgsProp->SetStringField(TEXT("description"), TEXT("Arguments to forward (action injected from the name when absent)."));
			Props->SetObjectField(TEXT("name"), NameProp);
			Props->SetObjectField(TEXT("arguments"), ArgsProp);
			Meta.Add(MakeMetaTool(TEXT("call_tool"), TEXT("Invoke a tool/action by name; same dispatch as tools/call."), Props, {TEXT("name")}));
		}
		{
			auto Props = MakeShared<FJsonObject>();
			auto DomainProp = MakeShared<FJsonObject>(); DomainProp->SetStringField(TEXT("type"), TEXT("string")); DomainProp->SetStringField(TEXT("description"), TEXT("Domain/tool name to enable for this session."));
			auto PackProp = MakeShared<FJsonObject>(); PackProp->SetStringField(TEXT("type"), TEXT("string")); PackProp->SetStringField(TEXT("description"), TEXT("Optional pack name to enable."));
			Props->SetObjectField(TEXT("domain"), DomainProp);
			Props->SetObjectField(TEXT("pack"), PackProp);
			Meta.Add(MakeMetaTool(TEXT("enable_toolset"), TEXT("Enable a domain or pack for this session's discovery results."), Props, {}));
		}
		return Meta;
	};

	// Tools mode: query ?tools=core|all|compact, else the configured default.
	FString Mode = TEXT("all");
	if (const UMcpAutomationBridgeSettings* Settings = GetDefault<UMcpAutomationBridgeSettings>())
	{
		if (!Settings->DefaultToolsMode.IsEmpty())
		{
			Mode = Settings->DefaultToolsMode.ToLower();
		}
	}
	if (!Query.IsEmpty())
	{
		TArray<FString> Pairs;
		Query.ParseIntoArray(Pairs, TEXT("&"), true);
		for (const FString& Pair : Pairs)
		{
			FString Key, Value;
			if (Pair.Split(TEXT("="), &Key, &Value) && Key.Equals(TEXT("tools"), ESearchCase::IgnoreCase))
			{
				Mode = Value.ToLower();
			}
		}
	}

	TSharedPtr<FJsonObject> ToolsList = FMcpToolRegistry::Get().GetToolsResponse();
	if (!ToolsList.IsValid())
	{
		auto EmptyResult = MakeShared<FJsonObject>();
		EmptyResult->SetArrayField(TEXT("tools"), TArray<TSharedPtr<FJsonValue>>());
		return FMcpJsonRpc::BuildResponse(Id, EmptyResult);
	}

	const TArray<TSharedPtr<FJsonValue>>* ToolsArr = nullptr;
	if (!ToolsList->TryGetArrayField(TEXT("tools"), ToolsArr) || !ToolsArr)
	{
		return FMcpJsonRpc::BuildResponse(Id, ToolsList);
	}

	const TSet<FString> EnabledDomains = GetSessionEnabledDomains(SessionId);

	TArray<TSharedPtr<FJsonValue>> OutTools;
	if (Mode == TEXT("core"))
	{
		const TSet<FString> CoreNames = {
			TEXT("inspect"), TEXT("control_actor"), TEXT("control_editor"),
			TEXT("manage_asset"), TEXT("manage_blueprint"), TEXT("manage_level"),
			TEXT("system_control")
		};
		for (const TSharedPtr<FJsonValue>& ToolVal : *ToolsArr)
		{
			const TSharedPtr<FJsonObject> ToolObj = ToolVal->AsObject();
			if (!ToolObj.IsValid()) continue;
			FString Name;
			if (ToolObj->TryGetStringField(TEXT("name"), Name) &&
				(CoreNames.Contains(Name) || EnabledDomains.Contains(Name.ToLower()) || EnabledDomains.Contains(TEXT("*"))))
			{
				OutTools.Add(ToolVal);
			}
		}
		for (const TSharedPtr<FJsonValue>& Meta : BuildMetaTools())
		{
			OutTools.Add(Meta);
		}
	}
	else if (Mode == TEXT("compact"))
	{
		for (const TSharedPtr<FJsonValue>& ToolVal : *ToolsArr)
		{
			const TSharedPtr<FJsonObject> ToolObj = ToolVal->AsObject();
			if (!ToolObj.IsValid()) continue;
			FString Name;
			ToolObj->TryGetStringField(TEXT("name"), Name);
			auto Comp = MakeShared<FJsonObject>();
			Comp->SetStringField(TEXT("name"), Name);
			FString Desc;
			if (ToolObj->TryGetStringField(TEXT("description"), Desc))
			{
				Comp->SetStringField(TEXT("description"), Desc.Left(120));
			}
			// Compact inputSchema: only the action enum, no param prose.
			auto Schema = MakeShared<FJsonObject>();
			Schema->SetStringField(TEXT("type"), TEXT("object"));
			auto Props = MakeShared<FJsonObject>();
			const TSharedPtr<FJsonObject>* SrcProps = nullptr;
			const TSharedPtr<FJsonObject> SrcSchema = ToolObj->GetObjectField(TEXT("inputSchema"));
			if (SrcSchema.IsValid() && SrcSchema->TryGetObjectField(TEXT("properties"), SrcProps) && SrcProps)
			{
				const TSharedPtr<FJsonObject>* ActionProp = nullptr;
				if ((*SrcProps)->TryGetObjectField(TEXT("action"), ActionProp) && ActionProp)
				{
					const TArray<TSharedPtr<FJsonValue>>* EnumArr = nullptr;
					if ((*ActionProp)->TryGetArrayField(TEXT("enum"), EnumArr) && EnumArr)
					{
						auto ActObj = MakeShared<FJsonObject>();
						ActObj->SetStringField(TEXT("type"), TEXT("string"));
						ActObj->SetArrayField(TEXT("enum"), *EnumArr);
						Props->SetObjectField(TEXT("action"), ActObj);
					}
				}
			}
			Schema->SetObjectField(TEXT("properties"), Props);
			Comp->SetObjectField(TEXT("inputSchema"), Schema);
			OutTools.Add(MakeShared<FJsonValueObject>(Comp));
		}
		for (const TSharedPtr<FJsonValue>& Meta : BuildMetaTools())
		{
			OutTools.Add(Meta);
		}
	}
	else if (Mode == TEXT("ext"))
	{
		// Extension-only view: JsonFn tool families (runtime, manage_code) plus
		// the discovery meta tools. Kept out of `all` so the default tools/list
		// contract stays the 22 canonical tools.
		for (const TSharedPtr<FJsonValue>& Meta : BuildMetaTools())
		{
			OutTools.Add(Meta);
		}
	}
	else // all (default; backward compatible: the 22 canonical tools)
	{
		for (const TSharedPtr<FJsonValue>& ToolVal : *ToolsArr)
		{
			OutTools.Add(ToolVal);
		}
	}

	// Append JsonFn extension tool families (runtime, manage_code, ...) only for
	// the explicit `ext` mode or a session domain enabled via enable_toolset.
	// Filter against the FULL canonical set, never the mode-filtered output:
	// otherwise a `core` list would re-add the non-core canonical tools as
	// "extension families" and every mode would collapse to the same set.
	auto AppendExtensionFamilies = [&OutTools](const TSet<FString>& EnabledDomains, const bool bFilterByDomain)
	{
		TSet<FString> Known;
		for (const TSharedPtr<FJsonValue>& V : OutTools)
		{
			const TSharedPtr<FJsonObject> O = V->AsObject();
			FString N;
			if (O.IsValid() && O->TryGetStringField(TEXT("name"), N)) { Known.Add(N.ToLower()); }
		}
		const TSet<FString>& Canonical = FMcpToolRegistry::GetCanonicalToolNames();
		const TSharedPtr<const FMcpToolCatalog> Catalog = FMcpToolCatalog::GetCurrent();
		if (!Catalog.IsValid())
		{
			FMcpToolCatalog::Refresh();
		}
		const TSharedPtr<const FMcpToolCatalog> CatalogSafe = FMcpToolCatalog::GetCurrent();
		if (!CatalogSafe.IsValid())
		{
			return;
		}
		TMap<FString, TArray<FString>> ActionsByTool;
		for (const TSharedPtr<const FMcpCatalogEntry>& E : CatalogSafe->Entries())
		{
			if (!E.IsValid()) continue;
			const FString ToolLower = E->Tool.ToLower();
			if (Canonical.Contains(E->Tool) || Known.Contains(ToolLower)) continue;
			if (bFilterByDomain && !EnabledDomains.Contains(ToolLower) && !EnabledDomains.Contains(TEXT("*"))) continue;
			ActionsByTool.FindOrAdd(E->Tool).Add(E->Action);
		}
		for (auto& Pair : ActionsByTool)
		{
			Pair.Value.Sort();
			auto ToolObj = MakeShared<FJsonObject>();
			ToolObj->SetStringField(TEXT("name"), Pair.Key);
			ToolObj->SetStringField(TEXT("description"),
				FString::Printf(TEXT("Extension tool family '%s' (%d actions). Use describe_tool/call_tool for full schema and invocation."),
					*Pair.Key, Pair.Value.Num()));
			auto Schema = MakeShared<FJsonObject>();
			Schema->SetStringField(TEXT("type"), TEXT("object"));
			auto Props = MakeShared<FJsonObject>();
			auto ActionProp = MakeShared<FJsonObject>();
			ActionProp->SetStringField(TEXT("type"), TEXT("string"));
			TArray<TSharedPtr<FJsonValue>> EnumVals;
			for (const FString& A : Pair.Value) { EnumVals.Add(MakeShared<FJsonValueString>(A)); }
			ActionProp->SetArrayField(TEXT("enum"), EnumVals);
			Props->SetObjectField(TEXT("action"), ActionProp);
			Schema->SetObjectField(TEXT("properties"), Props);
			TArray<TSharedPtr<FJsonValue>> Req;
			Req.Add(MakeShared<FJsonValueString>(TEXT("action")));
			Schema->SetArrayField(TEXT("required"), Req);
			Schema->SetBoolField(TEXT("additionalProperties"), true);
			ToolObj->SetObjectField(TEXT("inputSchema"), Schema);
			OutTools.Add(MakeShared<FJsonValueObject>(ToolObj));
			Known.Add(Pair.Key.ToLower());
		}
	};
	if (Mode == TEXT("ext"))
	{
		AppendExtensionFamilies(EnabledDomains, /*bFilterByDomain=*/false);
	}
	else if (Mode == TEXT("core") || Mode == TEXT("all"))
	{
		// Session domains enabled via enable_toolset become visible in core/all too.
		AppendExtensionFamilies(EnabledDomains, /*bFilterByDomain=*/true);
	}

	auto ResultObj = MakeShared<FJsonObject>();
	ResultObj->SetArrayField(TEXT("tools"), OutTools);
	return FMcpJsonRpc::BuildResponse(Id, ResultObj);
}

int32 FMcpNativeTransport::GetTotalToolCount() const
{
	return FMcpToolRegistry::Get().GetToolCount();
}

// ─── Tools Call (park connection until GameThread handler completes) ────────

// Actions that cannot run inside system_control.batch: they complete their
// request asynchronously (MarkRequestDeferred) — a batch needs synchronous
// per-item responses — or are batch itself (no nesting).
static bool McpIsBatchableCall(const FString& Tool, const FString& Action, FString& OutWhy)
{
	if (Tool == TEXT("system_control") && Action == TEXT("batch"))
	{
		OutWhy = TEXT("nested batch is not allowed");
		return false;
	}
	if ((Tool == TEXT("manage_asset") && Action == TEXT("import")) ||
		(Tool == TEXT("control_editor") && Action == TEXT("open_level")) ||
		(Tool == TEXT("system_control") && Action == TEXT("run_benchmark")))
	{
		OutWhy = TEXT("the action completes asynchronously (deferred response) and cannot run in a batch — call it standalone");
		return false;
	}
	return true;
}

void FMcpNativeTransport::HandleToolsCall(
	const TSharedPtr<FJsonObject>& Params, const TSharedPtr<FJsonValue>& Id,
	FSocket* ClientSocket, const FString& SessionId, const FString& CorsOrigin)
{
	ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);

	if (!Params.IsValid())
	{
		FString ErrorBody = FMcpJsonRpc::BuildError(
			Id, FMcpJsonRpc::ErrorInvalidParams, TEXT("Missing params"));
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ErrorBody, {}, CorsOrigin);
		ClientSocket->Close();
		if (SocketSub) SocketSub->DestroySocket(ClientSocket);
		return;
	}

	FString ToolName;
	if (!Params->TryGetStringField(TEXT("name"), ToolName))
	{
		FString ErrorBody = FMcpJsonRpc::BuildError(
			Id, FMcpJsonRpc::ErrorInvalidParams, TEXT("Missing tool name"));
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ErrorBody, {}, CorsOrigin);
		ClientSocket->Close();
		if (SocketSub) SocketSub->DestroySocket(ClientSocket);
		return;
	}

	TSharedPtr<FJsonObject> Arguments;
	const TSharedPtr<FJsonValue> ArgsValue = Params->TryGetField(TEXT("arguments"));

	if (ArgsValue.IsValid() && ArgsValue->Type != EJson::Null)
	{
		if (ArgsValue->Type != EJson::Object)
		{
			FString ErrorBody = FMcpJsonRpc::BuildError(
				Id, FMcpJsonRpc::ErrorInvalidParams,
				TEXT("'arguments' must be an object if provided"));
			SendHttpResponse(ClientSocket, 200, TEXT("application/json"), ErrorBody, {}, CorsOrigin);
			ClientSocket->Close();
			if (SocketSub) SocketSub->DestroySocket(ClientSocket);
			return;
		}
		Arguments = ArgsValue->AsObject();
	}

	if (!Arguments.IsValid())
	{
		Arguments = MakeShared<FJsonObject>();
	}

	// Journal capture: raw client-sent key names, before the action/subAction
	// mirror below injects a key the client never sent.
	TArray<FString> ClientArgNames;
	for (const auto& ArgKV : Arguments->Values) { ClientArgNames.Add(FString(*ArgKV.Key)); }
	auto JournalReject = [&ToolName, &ClientArgNames, &SessionId](
		const FString& InAction, const TCHAR* Code, const TCHAR* Why,
		const TArray<FString>& Offending)
	{
		McpCallJournal::Record(ToolName, InAction, false, Code, Why,
			ClientArgNames, Offending, 0.0, SessionId);
	};

	// Normalize action/subAction both ways BEFORE validation: some handlers
	// read "subAction", and a legacy subAction-only payload must not be
	// rejected for a missing required "action". Both present but different is
	// rejected: only 'action' gets the schema-enum check, and handlers that
	// dispatch on 'subAction' would otherwise run a value validation never saw.
	if (Arguments.IsValid())
	{
		FString ActionVal;
		FString SubActionVal;
		const bool bHasAction = Arguments->TryGetStringField(TEXT("action"), ActionVal);
		const bool bHasSubAction = Arguments->TryGetStringField(TEXT("subAction"), SubActionVal);
		if (bHasAction && bHasSubAction && !SubActionVal.Equals(ActionVal, ESearchCase::IgnoreCase))
		{
			JournalReject(ActionVal, TEXT("INVALID_PARAMS"), TEXT("action_subaction"),
				{TEXT("action"), TEXT("subAction")});
			TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
				false,
				FString::Printf(
					TEXT("'action' ('%s') and 'subAction' ('%s') disagree. They are the same "
					     "field (the server mirrors one to the other); send 'action' only."),
					*ActionVal, *SubActionVal),
				nullptr, TEXT("INVALID_PARAMS"));
			FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
			SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
			ClientSocket->Close();
			if (SocketSub) SocketSub->DestroySocket(ClientSocket);
			return;
		}
		if (bHasAction && !bHasSubAction)
		{
			Arguments->SetStringField(TEXT("subAction"), ActionVal);
		}
		else if (bHasSubAction && !bHasAction)
		{
			Arguments->SetStringField(TEXT("action"), SubActionVal);
		}
	}

	// Resolved action for the journal and the action-agnostic reject sites below.
	FString CallAction;
	Arguments->TryGetStringField(TEXT("action"), CallAction);

	// ── Discovery meta tools (handled on the connection thread, no GameThread) ──
	{
		const bool bMetaTool = ToolName == TEXT("find_tools") || ToolName == TEXT("describe_tool") ||
			ToolName == TEXT("call_tool") || ToolName == TEXT("enable_toolset");
		auto SendMetaResult = [&](bool bOk, const FString& Message, TSharedPtr<FJsonObject> Data, const FString& ErrorCode)
		{
			TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(bOk, Message, Data, ErrorCode);
			FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
			SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
			ClientSocket->Close();
			if (SocketSub) SocketSub->DestroySocket(ClientSocket);
		};

		if (bMetaTool)
		{
			// Catalog is built once at registration time (see EnsureCatalogBuilt)
			// and only changes when new tools register; refresh on demand only
			// when the snapshot is missing.
			const TSharedPtr<const FMcpToolCatalog> CatalogIn = FMcpToolCatalog::GetCurrent();
			if (!CatalogIn.IsValid())
			{
				FMcpToolCatalog::Refresh();
			}
			const TSharedPtr<const FMcpToolCatalog> Catalog = FMcpToolCatalog::GetCurrent();
			if (!Catalog.IsValid())
			{
				SendMetaResult(false, TEXT("tool catalog unavailable"), nullptr, TEXT("CATALOG_UNAVAILABLE"));
				return;
			}
			if (ToolName == TEXT("find_tools"))
			{
				FString QueryText; FString DomainFilter; int32 Limit = 15;
				Arguments->TryGetStringField(TEXT("query"), QueryText);
				Arguments->TryGetStringField(TEXT("domain"), DomainFilter);
				Arguments->TryGetNumberField(TEXT("limit"), Limit);
				Limit = FMath::Clamp(Limit, 1, 50);
				TArray<TSharedPtr<const FMcpCatalogEntry>> Hits = Catalog->Search(QueryText, Limit * 3);
				auto Data = MakeShared<FJsonObject>();
				TArray<TSharedPtr<FJsonValue>> Arr;
				for (const auto& E : Hits)
				{
					if (!E.IsValid()) continue;
					if (!DomainFilter.IsEmpty() && !E->Domain.Equals(DomainFilter, ESearchCase::IgnoreCase) &&
						!E->Tool.Equals(DomainFilter, ESearchCase::IgnoreCase)) continue;
					auto O = MakeShared<FJsonObject>();
					O->SetStringField(TEXT("tool"), E->Tool);
					O->SetStringField(TEXT("action"), E->Action);
					O->SetStringField(TEXT("domain"), E->Domain);
					O->SetStringField(TEXT("category"), E->Category);
					if (!E->Description.IsEmpty()) O->SetStringField(TEXT("description"), E->Description.Left(200));
					O->SetBoolField(TEXT("core"), E->bCore);
					O->SetBoolField(TEXT("mutating"), E->bMutating);
					O->SetBoolField(TEXT("readOnly"), E->bReadOnly);
					Arr.Add(MakeShared<FJsonValueObject>(O));
					if (Arr.Num() >= Limit) break;
				}
				Data->SetArrayField(TEXT("matches"), Arr);
				Data->SetNumberField(TEXT("totalEntries"), Catalog->NumEntries());
				SendMetaResult(true, FString::Printf(TEXT("%d match(es)"), Arr.Num()), Data, FString());
				return;
			}
			if (ToolName == TEXT("describe_tool"))
			{
				FString Name; FString ActionArg;
				Arguments->TryGetStringField(TEXT("name"), Name);
				Arguments->TryGetStringField(TEXT("action"), ActionArg);
				FString DocTool = Name, DocAction = ActionArg;
				if (DocAction.IsEmpty() && Name.Split(TEXT("."), &DocTool, &DocAction)) {}
				else if (DocAction.IsEmpty()) { DocTool = Name; }
				const TSharedPtr<const FMcpCatalogEntry> Entry = Catalog->FindEntry(DocTool, DocAction);
				if (!Entry.IsValid())
				{
					// Also support describing a whole tool (name only) via its action enum.
					const TSharedPtr<const FMcpToolCatalog> Cat = Catalog;
					if (DocAction.IsEmpty())
					{
						auto ToolData = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> ActionsArr;
						for (const auto& E : Cat->Entries())
						{
							if (E.IsValid() && E->Tool.Equals(DocTool, ESearchCase::IgnoreCase))
							{
								auto AO = MakeShared<FJsonObject>();
								AO->SetStringField(TEXT("action"), E->Action);
								AO->SetBoolField(TEXT("mutating"), E->bMutating);
								ActionsArr.Add(MakeShared<FJsonValueObject>(AO));
							}
						}
						if (ActionsArr.Num() > 0)
						{
							ToolData->SetStringField(TEXT("tool"), DocTool);
							ToolData->SetArrayField(TEXT("actions"), ActionsArr);
							SendMetaResult(true, FString::Printf(TEXT("%s: %d actions"), *DocTool, ActionsArr.Num()), ToolData, FString());
							return;
						}
					}
					SendMetaResult(false, FString::Printf(TEXT("Unknown tool/action '%s%s%s'. Use find_tools to search."),
						*DocTool, DocAction.IsEmpty() ? TEXT("") : TEXT("."), *DocAction), nullptr, TEXT("UNKNOWN_TOOL"));
					return;
				}
				const FMcpCallDecl* Decl = Entry->Decl;
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("tool"), Entry->Tool);
				Data->SetStringField(TEXT("action"), Entry->Action);
				Data->SetStringField(TEXT("domain"), Entry->Domain);
				Data->SetStringField(TEXT("category"), Entry->Category);
				if (!Entry->Description.IsEmpty()) Data->SetStringField(TEXT("description"), Entry->Description);
				Data->SetBoolField(TEXT("core"), Entry->bCore);
				Data->SetBoolField(TEXT("mutating"), Entry->bMutating);
				Data->SetBoolField(TEXT("readOnly"), Entry->bReadOnly);
				Data->SetBoolField(TEXT("transactional"), Decl ? Decl->bTransactional : true);
				Data->SetBoolField(TEXT("codeExec"), Entry->bCodeExec);
				const TSharedPtr<const FMcpToolPolicy> Policy = FMcpToolPolicy::GetCurrent();
				if (Decl && Policy.IsValid())
				{
					Data->SetStringField(TEXT("policyVerdict"), FMcpToolPolicy::VerdictToString(Policy->Evaluate(*Decl)));
				}
				if (Decl)
				{
					TArray<TSharedPtr<FJsonValue>> ParamsArr;
					for (const FMcpParamDecl& Param : Decl->Params)
					{
						if (!Param.Name) continue;
						auto PO = MakeShared<FJsonObject>();
						PO->SetStringField(TEXT("name"), Param.Name);
						const TCHAR* KindName = TEXT("any");
						switch (Param.Kind)
						{
						case EMcpParamKind::String: KindName = TEXT("string"); break;
						case EMcpParamKind::Number: KindName = TEXT("number"); break;
						case EMcpParamKind::Bool:   KindName = TEXT("boolean"); break;
						case EMcpParamKind::Object: KindName = TEXT("object"); break;
						case EMcpParamKind::Array:  KindName = TEXT("array"); break;
						default: break;
						}
						PO->SetStringField(TEXT("type"), KindName);
						PO->SetBoolField(TEXT("required"), Param.bRequired);
						if (Param.EnumValues.Num() > 0)
						{
							TArray<TSharedPtr<FJsonValue>> EV;
							for (const TCHAR* V : Param.EnumValues) EV.Add(MakeShared<FJsonValueString>(V));
							PO->SetArrayField(TEXT("enum"), EV);
						}
						if (Param.bHasMinimum) PO->SetNumberField(TEXT("minimum"), Param.Minimum);
						if (Param.bHasMaximum) PO->SetNumberField(TEXT("maximum"), Param.Maximum);
						if (Param.MaxLength > 0) PO->SetNumberField(TEXT("maxLength"), Param.MaxLength);
						if (Param.bNameLike) PO->SetBoolField(TEXT("nameLike"), true);
						if (Param.bHasIntRange)
						{
							TArray<TSharedPtr<FJsonValue>> R;
							R.Add(MakeShared<FJsonValueNumber>(Param.IntRangeMin));
							R.Add(MakeShared<FJsonValueNumber>(Param.IntRangeMax));
							PO->SetArrayField(TEXT("intRange"), R);
						}
						if (Param.AliasOf) PO->SetStringField(TEXT("aliasOf"), Param.AliasOf);
						ParamsArr.Add(MakeShared<FJsonValueObject>(PO));
					}
					Data->SetArrayField(TEXT("params"), ParamsArr);
					TArray<TSharedPtr<FJsonValue>> ReqArr;
					for (const FMcpParamDecl& Param : Decl->Params)
					{
						if (Param.Name && Param.bRequired) ReqArr.Add(MakeShared<FJsonValueString>(Param.Name));
					}
					Data->SetArrayField(TEXT("required"), ReqArr);
					TArray<TSharedPtr<FJsonValue>> GroupsArr;
					for (const TConstArrayView<const TCHAR*>& Group : Decl->RequiredGroups)
					{
						TArray<TSharedPtr<FJsonValue>> Members;
						for (const TCHAR* M : Group) Members.Add(MakeShared<FJsonValueString>(M));
						GroupsArr.Add(MakeShared<FJsonValueArray>(Members));
					}
					if (GroupsArr.Num() > 0) Data->SetArrayField(TEXT("requiredGroups"), GroupsArr);
				}
				SendMetaResult(true, FString::Printf(TEXT("%s.%s"), *Entry->Tool, *Entry->Action), Data, FString());
				return;
			}
			if (ToolName == TEXT("enable_toolset"))
			{
				FString Domain; FString Pack;
				Arguments->TryGetStringField(TEXT("domain"), Domain);
				Arguments->TryGetStringField(TEXT("pack"), Pack);
				Domain = Domain.TrimStartAndEnd();
				Pack = Pack.TrimStartAndEnd();
				if (!Domain.IsEmpty() && !Pack.IsEmpty())
				{
					SendMetaResult(false, TEXT("pass either 'domain' or 'pack', not both"), nullptr, TEXT("INVALID_PARAMS"));
					return;
				}
				if (Domain.IsEmpty() && Pack.IsEmpty())
				{
					SendMetaResult(false, TEXT("enable_toolset requires 'domain' or 'pack'"), nullptr, TEXT("INVALID_PARAMS"));
					return;
				}

				// Resolve to one or more domains. A known domain enables itself; a
				// known pack expands to the domains of its member entries.
				TArray<FString> Targets;
				const TArray<FString> KnownDomains = Catalog->Domains();
				const TArray<FString> KnownPacks = Catalog->Packs();
				if (!Domain.IsEmpty())
				{
					bool bKnown = KnownDomains.ContainsByPredicate([&Domain](const FString& D)
					{
						return D.Equals(Domain, ESearchCase::IgnoreCase);
					});
					if (!bKnown && (Domain.Equals(TEXT("runtime"), ESearchCase::IgnoreCase) ||
						Domain.Equals(TEXT("manage_code"), ESearchCase::IgnoreCase)))
					{
						bKnown = true;
					}
					if (!bKnown)
					{
						// Domain may also be a tool name of a registered family.
						for (const auto& E : Catalog->Entries())
						{
							if (E.IsValid() && E->Tool.Equals(Domain, ESearchCase::IgnoreCase)) { bKnown = true; break; }
						}
					}
					if (!bKnown)
					{
						const FString AvailableJson = FString::Join(KnownDomains, TEXT(","));
						SendMetaResult(false, FString::Printf(TEXT("unknown domain '%s' (known: %s)"), *Domain, *AvailableJson.Left(300)), nullptr, TEXT("UNKNOWN_DOMAIN"));
						return;
					}
					Targets.Add(Domain);
				}
				else
				{
					// 1) Catalog-declared packs (action Pack annotation), then
					// 2) built-in UEAgent-style capability packs mapped to the
					//    canonical/extension families this bridge provides.
					for (const auto& E : Catalog->Entries())
					{
						if (E.IsValid() && E->Pack.Equals(Pack, ESearchCase::IgnoreCase) && !E->Domain.IsEmpty())
						{
							Targets.AddUnique(E->Domain);
						}
					}
					if (Targets.Num() == 0)
					{
						static const TMap<FString, TArray<FString>> BuiltinPacks = {
							{TEXT("play"), {TEXT("runtime")}},
							{TEXT("actors"), {TEXT("control_actor"), TEXT("inspect")}},
							{TEXT("levels"), {TEXT("manage_level"), TEXT("control_editor")}},
							{TEXT("assets"), {TEXT("manage_asset")}},
							{TEXT("blueprint_authoring"), {TEXT("manage_blueprint"), TEXT("inspect")}},
							{TEXT("data_tables"), {TEXT("manage_asset")}},
							{TEXT("code"), {TEXT("manage_code")}},
							{TEXT("inspection"), {TEXT("inspect")}}
						};
						if (const TArray<FString>* Found = BuiltinPacks.Find(Pack.ToLower()))
						{
							Targets = *Found;
						}
					}
					if (Targets.Num() == 0)
					{
						FString KnownList = FString::Join(KnownPacks, TEXT(","));
						if (!KnownList.IsEmpty()) KnownList += TEXT(",");
						KnownList += TEXT("actors,levels,assets,play,blueprint_authoring,data_tables,code,inspection");
						SendMetaResult(false, FString::Printf(TEXT("unknown pack '%s' (known packs: %s)"), *Pack, *KnownList), nullptr, TEXT("UNKNOWN_PACK"));
						return;
					}
				}

				for (const FString& T : Targets)
				{
					if (!EnableSessionDomain(SessionId, T))
					{
						SendMetaResult(false, TEXT("session not found"), nullptr, TEXT("INVALID_SESSION"));
						return;
					}
				}
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("enabled"), Domain.IsEmpty() ? Pack : Domain);
				Data->SetStringField(TEXT("kind"), Domain.IsEmpty() ? TEXT("pack") : TEXT("domain"));
				TArray<TSharedPtr<FJsonValue>> TargetArr;
				for (const FString& T : Targets) TargetArr.Add(MakeShared<FJsonValueString>(T));
				Data->SetArrayField(TEXT("enabledDomains"), TargetArr);
				SendMetaResult(true, FString::Printf(TEXT("enabled %s '%s' (%d domain(s))"),
					Domain.IsEmpty() ? TEXT("pack") : TEXT("domain"), Domain.IsEmpty() ? *Pack : *Domain, Targets.Num()),
					Data, FString());
				return;
			}
			if (ToolName == TEXT("call_tool"))
			{
				FString Name; FString ActionArg;
				Arguments->TryGetStringField(TEXT("name"), Name);
				Arguments->TryGetStringField(TEXT("action"), ActionArg);
				FString CallToolName = Name, CallActionName;
				if (!Name.Split(TEXT("."), &CallToolName, &CallActionName))
				{
					CallActionName = ActionArg;
				}
				const TSharedPtr<FJsonObject>* InnerArgs = nullptr;
				TSharedPtr<FJsonObject> Forward = MakeShared<FJsonObject>();
				if (Arguments->TryGetObjectField(TEXT("arguments"), InnerArgs) && InnerArgs && InnerArgs->IsValid())
				{
					for (const auto& Pair : (*InnerArgs)->Values)
					{
						Forward->SetField(Pair.Key, Pair.Value);
					}
				}
				// Also accept top-level action when name was tool-only.
				if (CallActionName.IsEmpty())
				{
					Forward->TryGetStringField(TEXT("action"), CallActionName);
					if (CallActionName.IsEmpty())
					{
						Forward->TryGetStringField(TEXT("subAction"), CallActionName);
					}
				}
				if (!CallActionName.IsEmpty() && !Forward->HasField(TEXT("action")))
				{
					Forward->SetStringField(TEXT("action"), CallActionName);
					Forward->SetStringField(TEXT("subAction"), CallActionName);
				}
				if (CallToolName.IsEmpty())
				{
					SendMetaResult(false, TEXT("call_tool requires 'name' as tool or tool.action"), nullptr, TEXT("INVALID_PARAMS"));
					return;
				}
				ToolName = CallToolName;
				Arguments = Forward;
				Forward->TryGetStringField(TEXT("action"), CallAction);
				// fall through: normal tools/call validation + dispatch below
			}
		}
	}

	// Argument validation against the published schema (arch review F7).
	// Shipped warn-first 2026-07-02; promoted to INVALID_PARAMS rejection
	// 2026-07-03 after the warnings proved quiet (11 editor sessions, hundreds
	// of calls, 5 warnings — every one a genuinely wrong call). Required-arg
	// and enum violations reject; unknown top-level keys stay log-only HERE
	// because the per-action decl check below owns unknown-key rejection and
	// is strictly stronger (this tool-level union would accept a param that
	// belongs to a different action), and envelope keys (bypassParamCheck)
	// are legitimately absent from the schema.
	auto CollectSchemaViolations = [](const FString& InToolName, const TSharedPtr<FJsonObject>& InArguments) -> TArray<FString>
	{
		TArray<FString> Violations;
		FMcpToolDefinition* Def = FMcpToolRegistry::Get().FindTool(InToolName);
		if (!Def || !InArguments.IsValid())
		{
			return Violations;
		}
		const TSharedPtr<FJsonObject> Schema = Def->BuildInputSchema();
		if (!Schema.IsValid())
		{
			return Violations;
		}
		// Per-action `oneOf` (Phase 3): validate against the branch whose `action`
		// const matches this request, so the required/enum/type checks below apply to
		// exactly the called action's params. Flat-fold tools use the schema directly.
		TSharedPtr<FJsonObject> Effective = Schema;
		const TArray<TSharedPtr<FJsonValue>>* OneOf = nullptr;
		if (Schema->TryGetArrayField(TEXT("oneOf"), OneOf) && OneOf)
		{
			FString ActionVal;
			InArguments->TryGetStringField(TEXT("action"), ActionVal);
			TSharedPtr<FJsonObject> Matched;
			for (const TSharedPtr<FJsonValue>& BranchVal : *OneOf)
			{
				const TSharedPtr<FJsonObject> Branch = BranchVal->AsObject();
				if (!Branch.IsValid())
				{
					continue;
				}
				const TSharedPtr<FJsonObject>* BranchProps = nullptr;
				const TSharedPtr<FJsonObject>* BranchAction = nullptr;
				FString BranchConst;
				if (Branch->TryGetObjectField(TEXT("properties"), BranchProps) &&
					(*BranchProps)->TryGetObjectField(TEXT("action"), BranchAction) &&
					(*BranchAction)->TryGetStringField(TEXT("const"), BranchConst) &&
					BranchConst == ActionVal)
				{
					Matched = Branch;
					break;
				}
			}
			// No matching branch => unknown/absent action; leave it to the action
			// router (FindDecl -> UNKNOWN_ACTION handling). Nothing to validate here.
			if (!Matched.IsValid())
			{
				return Violations;
			}
			Effective = Matched;
		}
		const TSharedPtr<FJsonObject>* Props = nullptr;
		Effective->TryGetObjectField(TEXT("properties"), Props);

		const TArray<TSharedPtr<FJsonValue>>* Required = nullptr;
		if (Effective->TryGetArrayField(TEXT("required"), Required))
		{
			for (const TSharedPtr<FJsonValue>& R : *Required)
			{
				FString Name;
				if (R->TryGetString(Name) && !InArguments->HasField(Name))
				{
					Violations.Add(FString::Printf(TEXT("required argument '%s' is missing"), *Name));
				}
			}
		}

		if (!Props)
		{
			return Violations;
		}
		for (const auto& Pair : InArguments->Values)
		{
			const TSharedPtr<FJsonObject>* PropSchema = nullptr;
			if (!(*Props)->TryGetObjectField(Pair.Key, PropSchema))
			{
				UE_LOG(LogMcpNativeTransport, Verbose,
					TEXT("%s: argument '%s' is not declared in the schema"), *InToolName, *Pair.Key);
				continue;
			}
			const TArray<TSharedPtr<FJsonValue>>* EnumArr = nullptr;
			FString Value;
			if ((*PropSchema)->TryGetArrayField(TEXT("enum"), EnumArr) && Pair.Value->TryGetString(Value))
			{
				bool bFound = false;
				for (const TSharedPtr<FJsonValue>& E : *EnumArr)
				{
					FString EnumValue;
					if (E->TryGetString(EnumValue) && EnumValue == Value)
					{
						bFound = true;
						break;
					}
				}
				if (!bFound)
				{
					// Suggest near-misses: enum values sharing any 3+ char
					// token of the rejected value (small enums list fully).
					TArray<FString> AllValues;
					for (const TSharedPtr<FJsonValue>& E : *EnumArr)
					{
						FString EnumValue;
						if (E->TryGetString(EnumValue))
						{
							AllValues.Add(EnumValue);
						}
					}
					FString Hint;
					if (AllValues.Num() <= 15)
					{
						Hint = FString::Printf(TEXT(" (allowed: %s)"), *FString::Join(AllValues, TEXT(", ")));
					}
					else
					{
						TArray<FString> Tokens;
						Value.ParseIntoArray(Tokens, TEXT("_"));
						TArray<FString> Suggestions;
						for (const FString& EnumValue : AllValues)
						{
							for (const FString& Token : Tokens)
							{
								if (Token.Len() >= 3 && EnumValue.Contains(Token, ESearchCase::IgnoreCase))
								{
									Suggestions.AddUnique(EnumValue);
									break;
								}
							}
							if (Suggestions.Num() >= 6)
							{
								break;
							}
						}
						Hint = Suggestions.Num() > 0
							? FString::Printf(TEXT(" (did you mean: %s?)"), *FString::Join(Suggestions, TEXT(", ")))
							: FString::Printf(TEXT(" (%d allowed values — see the tool schema)"), AllValues.Num());
					}
					Violations.Add(FString::Printf(TEXT("argument '%s' value '%s' is not in the schema enum%s"),
						*Pair.Key, *Value, *Hint));
				}
			}

			// Type check: a supplied argument's JSON type must match the type its
			// (folded) schema advertises — the exact shape the client was handed,
			// so a schema-compliant client can never trip this. It catches the
			// failure the typed-params migration set out to kill: an object/array
			// delivered as a stringified blob (or a scalar sent as the wrong
			// primitive) would otherwise reach the handler, fail a typed getter,
			// and silently default. Params with no declared "type" (none remain,
			// but stay permissive) and JSON null (an omitted optional) don't
			// constrain.
			FString DeclaredType;
			if ((*PropSchema)->TryGetStringField(TEXT("type"), DeclaredType) &&
				Pair.Value.IsValid() &&
				Pair.Value->Type != EJson::Null && Pair.Value->Type != EJson::None)
			{
				bool bTypeOk = true;
				if (DeclaredType == TEXT("string"))       { bTypeOk = (Pair.Value->Type == EJson::String); }
				else if (DeclaredType == TEXT("number") ||
						 DeclaredType == TEXT("integer"))  { bTypeOk = (Pair.Value->Type == EJson::Number); }
				else if (DeclaredType == TEXT("boolean")) { bTypeOk = (Pair.Value->Type == EJson::Boolean); }
				else if (DeclaredType == TEXT("object"))  { bTypeOk = (Pair.Value->Type == EJson::Object); }
				else if (DeclaredType == TEXT("array"))   { bTypeOk = (Pair.Value->Type == EJson::Array); }
				// Any other declared type string carries no runtime constraint.

				if (!bTypeOk)
				{
					auto JsonTypeName = [](EJson InType) -> const TCHAR*
					{
						switch (InType)
						{
						case EJson::String:  return TEXT("a string");
						case EJson::Number:  return TEXT("a number");
						case EJson::Boolean: return TEXT("a boolean");
						case EJson::Object:  return TEXT("an object");
						case EJson::Array:   return TEXT("an array");
						default:             return TEXT("null");
						}
					};
					Violations.Add(FString::Printf(
						TEXT("argument '%s' must be of type '%s' but was sent as %s"),
						*Pair.Key, *DeclaredType, JsonTypeName(Pair.Value->Type)));
				}
			}
		}
		return Violations;
	};
	const TArray<FString> SchemaViolations = CollectSchemaViolations(ToolName, Arguments);
	if (SchemaViolations.Num() > 0)
	{
		JournalReject(CallAction, TEXT("INVALID_PARAMS"), TEXT("schema"), SchemaViolations);
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("tools/call rejected (INVALID_PARAMS): %s: %s"),
			*ToolName, *FString::Join(SchemaViolations, TEXT("; ")));
		TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> ViolationsJson;
		for (const FString& V : SchemaViolations)
		{
			ViolationsJson.Add(MakeShared<FJsonValueString>(V));
		}
		Details->SetArrayField(TEXT("violations"), ViolationsJson);
		TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
			false,
			FString::Printf(TEXT("%s: %s"), *ToolName, *FString::Join(SchemaViolations, TEXT("; "))),
			Details, TEXT("INVALID_PARAMS"));
		FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
		ClientSocket->Close();
		if (SocketSub) SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Per-action param check against the declaration registry (McpDecl_*.h —
	// the server's authored contract; see docs/action-declarations.md).
	// Schemas declare params per TOOL, so a param sent to an action that
	// never reads it sails through the schema check and is silently ignored —
	// the biggest remaining silent-no-op class. Violations REJECT: the caller
	// is an LLM, and a named, explained refusal gets fixed in one turn while
	// a silent ignore never surfaces. Because a wrong declaration can only be
	// corrected with an edit + rebuild, the error names the escape hatch
	// (bypassParamCheck:true → proceed, findings ride the response as
	// paramWarnings) and routes the fix back to the repo.
	TArray<FString> BypassedParamWarnings;

	// Validation units: unit 0 is the outer call; a system_control.batch call
	// adds one unit per item, so every sub-call faces the SAME per-action decl
	// checks as a standalone call before anything dispatches. Batchability
	// (registry existence, no deferring actions, no nesting) is checked during
	// unit construction — a bad item rejects the whole batch up-front.
	struct FMcpValidationUnit
	{
		FString Tool;
		FString Action;
		TSharedPtr<FJsonObject> Args;
	};
	TArray<FMcpValidationUnit> ValidationUnits;
	{
		FString OuterAction;
		if (Arguments.IsValid())
		{
			Arguments->TryGetStringField(TEXT("action"), OuterAction);
		}
		ValidationUnits.Add({ToolName, OuterAction, Arguments});
		const TArray<TSharedPtr<FJsonValue>>* BatchCalls = nullptr;
		if (ToolName == TEXT("system_control") && OuterAction == TEXT("batch") &&
			Arguments.IsValid() && Arguments->TryGetArrayField(TEXT("calls"), BatchCalls))
		{
			for (int32 ItemIndex = 0; ItemIndex < BatchCalls->Num(); ++ItemIndex)
			{
				const TSharedPtr<FJsonObject>* Item = nullptr;
				if (!(*BatchCalls)[ItemIndex]->TryGetObject(Item))
				{
					continue; // unit 0's nested-kind check rejects non-object items
				}
				FString ItemTool, ItemAction;
				(*Item)->TryGetStringField(TEXT("tool"), ItemTool);
				(*Item)->TryGetStringField(TEXT("action"), ItemAction);
				if (ItemTool.IsEmpty() || ItemAction.IsEmpty())
				{
					continue; // unit 0's nested-required check rejects these
				}
				FString NotBatchableWhy;
				const bool bKnown = FMcpCallRegistry::Get().FindCall(ItemTool, ItemAction) != nullptr;
				if (!bKnown || !McpIsBatchableCall(ItemTool, ItemAction, NotBatchableWhy))
				{
					const FString Message = bKnown
						? FString::Printf(TEXT("batch calls[%d] (%s.%s): %s"),
							ItemIndex, *ItemTool, *ItemAction, *NotBatchableWhy)
						: FString::Printf(TEXT("batch calls[%d]: no call registered for '%s.%s'"),
							ItemIndex, *ItemTool, *ItemAction);
					const TCHAR* Code = bKnown ? TEXT("NOT_BATCHABLE") : TEXT("UNKNOWN_ACTION");
					JournalReject(ItemAction, Code,
						bKnown ? TEXT("not_batchable") : TEXT("unknown_action"),
						{FString::Printf(TEXT("%s.%s"), *ItemTool, *ItemAction)});
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("tools/call rejected (batch item): %s"), *Message);
					TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
					Details->SetNumberField(TEXT("itemIndex"), ItemIndex);
					Details->SetStringField(TEXT("tool"), ItemTool);
					Details->SetStringField(TEXT("action"), ItemAction);
					TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
						false, Message, Details, Code);
					FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
					SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
					ClientSocket->Close();
					if (SocketSub) SocketSub->DestroySocket(ClientSocket);
					return;
				}
				TSharedPtr<FJsonObject> ItemArgs = MakeShared<FJsonObject>();
				const TSharedPtr<FJsonObject>* ItemParams = nullptr;
				if ((*Item)->TryGetObjectField(TEXT("params"), ItemParams))
				{
					for (const auto& Pair : (*ItemParams)->Values)
					{
						ItemArgs->SetField(Pair.Key, Pair.Value);
					}
				}
				ItemArgs->SetStringField(TEXT("action"), ItemAction);
				ValidationUnits.Add({ItemTool, ItemAction, ItemArgs});
			}
		}
	}
	// The check blocks below read ToolName/Arguments directly; swap each unit
	// in and restore after the loop. Any reject path returns out of the whole
	// request, so a batch with one invalid item runs nothing (atomic).
	const FString SavedToolName = ToolName;
	const TSharedPtr<FJsonObject> SavedArguments = Arguments;
	for (const FMcpValidationUnit& Unit : ValidationUnits)
	{
	ToolName = Unit.Tool;
	Arguments = Unit.Args;
	if (Arguments.IsValid())
	{
		FString ActionValue;
		if (Arguments->TryGetStringField(TEXT("action"), ActionValue))
		{
			const FMcpCallDecl* Decl = FMcpCallRegistry::Get().FindDecl(ToolName, ActionValue);
			if (Decl)
			{
				// Policy gate: refuse disabled domains/tools, code execution, and
				// mutations in read-only mode before any validation or dispatch.
				if (const TSharedPtr<const FMcpToolPolicy> Policy = FMcpToolPolicy::GetCurrent())
				{
					const FMcpToolPolicy::EVerdict Verdict = Policy->Evaluate(*Decl);
					if (Verdict != FMcpToolPolicy::EVerdict::Allowed)
					{
						const TSharedRef<FJsonObject> Envelope =
							Policy->MakeRefusalEnvelope(ToolName, ActionValue, Verdict);
						JournalReject(ActionValue, TEXT("POLICY_REFUSED"),
							FMcpToolPolicy::VerdictToString(Verdict), {});
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call refused by policy: %s.%s (%s)"),
							*ToolName, *ActionValue, FMcpToolPolicy::VerdictToString(Verdict));
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Envelope->GetStringField(TEXT("message")), Envelope, TEXT("POLICY_REFUSED"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
				}
				TArray<FString> ForeignParams;
				for (const auto& Pair : Arguments->Values)
				{
					if (Pair.Key == TEXT("action") || Pair.Key == TEXT("subAction") ||
						Pair.Key == TEXT("bypassParamCheck"))
					{
						continue;
					}
					bool bDeclared = false;
					for (const FMcpParamDecl& Param : Decl->Params)
					{
						if (Pair.Key == Param.Name)
						{
							bDeclared = true;
							break;
						}
					}
					if (!bDeclared)
					{
						ForeignParams.Add(FString(*Pair.Key));
					}
				}
				if (ForeignParams.Num() > 0)
				{
					TArray<FString> Accepted;
					for (const FMcpParamDecl& Param : Decl->Params)
					{
						Accepted.Add(Param.Name);
					}
					Accepted.Sort();
					constexpr int32 MaxListed = 30;
					FString AcceptedStr = FString::Join(
						TArray<FString>(Accepted.GetData(), FMath::Min(Accepted.Num(), MaxListed)), TEXT(", "));
					if (Accepted.Num() > MaxListed)
					{
						AcceptedStr += FString::Printf(TEXT(" (+%d more)"), Accepted.Num() - MaxListed);
					}
					const FString AcceptedClause = Accepted.Num() > 0
						? FString::Printf(TEXT("Params this action reads: %s."), *AcceptedStr)
						: TEXT("This action takes no params besides 'action' itself.");

					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						// Steering, not a gap: callers repeatedly send `location` to the
						// node-authoring actions trying to hand-place nodes (6 rejects in
						// 10 journal days). Placement is arrange_graph's job.
						const bool bLocationOnNodeAuthoring =
							ForeignParams.Contains(TEXT("location")) &&
							ToolName == TEXT("manage_blueprint") &&
							(ActionValue == TEXT("create_node") || ActionValue == TEXT("add_node"));
						const FString SteeringClause = bLocationOnNodeAuthoring
							? TEXT(" Node placement is auto-managed: author the nodes, then run ")
							  TEXT("arrange_graph (nodes:[...] for a scoped block); x/y exist only ")
							  TEXT("as coarse pre-arrange hints.")
							: FString();
						const FString Message = FString::Printf(
							TEXT("%s.%s does not read: %s. %s ")
							TEXT("Remove or rename the unread param(s). If the handler source DOES read them, the ")
							TEXT("action's declaration is wrong: retry with bypassParamCheck:true to proceed ")
							TEXT("now, and report the miss (fork TODO.md) so its McpDecl_*.h entry gets fixed.%s"),
							*ToolName, *ActionValue, *FString::Join(ForeignParams, TEXT(", ")), *AcceptedClause,
							*SteeringClause);
						JournalReject(ActionValue, TEXT("INVALID_PARAMS"),
							TEXT("foreign_params"), ForeignParams);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (per-action params): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(ForeignParams, TEXT(", ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> ForeignJson, AcceptedJson;
						for (const FString& P : ForeignParams) { ForeignJson.Add(MakeShared<FJsonValueString>(P)); }
						for (const FString& P : Accepted) { AcceptedJson.Add(MakeShared<FJsonValueString>(P)); }
						Details->SetArrayField(TEXT("unreadParams"), ForeignJson);
						Details->SetArrayField(TEXT("acceptedParams"), AcceptedJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("INVALID_PARAMS"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& P : ForeignParams)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("param '%s' is not read by %s.%s (per-action table; bypassed)"),
							*P, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("per-action param check BYPASSED: %s.%s: %s — if these are real reads, fix the table"),
						*ToolName, *ActionValue, *FString::Join(ForeignParams, TEXT(", ")));
				}

				// Missing-required check — same pass, same bypassParamCheck path as
				// the foreign-param check above. Presence only (HasField): an
				// empty-string value passes this gate; the handler owns value
				// validation. A missing hard-required param is otherwise a silent
				// no-op, so it REJECTS in the same response shape.
				TArray<FString> MissingRequired;
				TArray<FString> RequiredParams;
				for (const FMcpParamDecl& Param : Decl->Params)
				{
					if (!Param.bRequired)
					{
						continue;
					}
					RequiredParams.Add(Param.Name);
					if (!Arguments->HasField(Param.Name))
					{
						MissingRequired.Add(Param.Name);
					}
				}
				if (MissingRequired.Num() > 0)
				{
					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						const FString Message = FString::Printf(
							TEXT("%s.%s is missing required param(s): %s. Required: %s. ")
							TEXT("Supply the missing param(s). If the handler does NOT actually require them, ")
							TEXT("the action's declaration is wrong: retry with bypassParamCheck:true to ")
							TEXT("proceed now, and report the miss (fork TODO.md) so its fragment's Required() gets fixed."),
							*ToolName, *ActionValue, *FString::Join(MissingRequired, TEXT(", ")),
							*FString::Join(RequiredParams, TEXT(", ")));
						JournalReject(ActionValue, TEXT("MISSING_REQUIRED"),
							TEXT("missing_required"), MissingRequired);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (missing required): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(MissingRequired, TEXT(", ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> MissingJson, RequiredJson;
						for (const FString& P : MissingRequired) { MissingJson.Add(MakeShared<FJsonValueString>(P)); }
						for (const FString& P : RequiredParams) { RequiredJson.Add(MakeShared<FJsonValueString>(P)); }
						Details->SetArrayField(TEXT("missingRequired"), MissingJson);
						Details->SetArrayField(TEXT("requiredParams"), RequiredJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("MISSING_REQUIRED"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& P : MissingRequired)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("required param '%s' is missing for %s.%s (per-action table; bypassed)"),
							*P, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("missing-required check BYPASSED: %s.%s: %s — if these are not truly required, fix the table"),
						*ToolName, *ActionValue, *FString::Join(MissingRequired, TEXT(", ")));
				}

				// Required any-of groups — presence-only, at-least-one-of per group.
				// Same pass and bypassParamCheck path as the missing-required check.
				TArray<TArray<FString>> FailedGroups;
				for (const TConstArrayView<const TCHAR*>& Group : Decl->RequiredGroups)
				{
					bool bAnyPresent = false;
					for (const TCHAR* Member : Group)
					{
						if (Arguments->HasField(Member)) { bAnyPresent = true; break; }
					}
					if (!bAnyPresent)
					{
						TArray<FString> Members;
						for (const TCHAR* Member : Group) { Members.Add(Member); }
						FailedGroups.Add(MoveTemp(Members));
					}
				}
				if (FailedGroups.Num() > 0)
				{
					TArray<FString> GroupClauses;
					for (const TArray<FString>& G : FailedGroups)
					{
						GroupClauses.Add(FString::Printf(TEXT("one of %s is required"),
							*FString::Join(G, TEXT("|"))));
					}
					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						const FString Message = FString::Printf(
							TEXT("%s.%s: %s. Supply at least one param from each group. If the ")
							TEXT("handler does NOT actually require it, the action's declaration is ")
							TEXT("wrong: retry with bypassParamCheck:true to proceed now, and report ")
							TEXT("the miss (fork TODO.md) so its fragment's RequiredAnyOf() gets fixed."),
							*ToolName, *ActionValue, *FString::Join(GroupClauses, TEXT("; ")));
						TArray<FString> OffendingGroups;
						for (const TArray<FString>& G : FailedGroups)
						{
							OffendingGroups.Add(FString::Join(G, TEXT("|")));
						}
						JournalReject(ActionValue, TEXT("MISSING_REQUIRED"),
							TEXT("required_group"), OffendingGroups);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (missing required group): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(GroupClauses, TEXT("; ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> GroupsJson;
						for (const TArray<FString>& G : FailedGroups)
						{
							TArray<TSharedPtr<FJsonValue>> MembersJson;
							for (const FString& M : G) { MembersJson.Add(MakeShared<FJsonValueString>(M)); }
							GroupsJson.Add(MakeShared<FJsonValueArray>(MembersJson));
						}
						Details->SetArrayField(TEXT("requiredGroups"), GroupsJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("MISSING_REQUIRED"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& Clause : GroupClauses)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("required group unsatisfied (%s) for %s.%s (per-action table; bypassed)"),
							*Clause, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("required-group check BYPASSED: %s.%s: %s — if not truly required, fix the table"),
						*ToolName, *ActionValue, *FString::Join(GroupClauses, TEXT("; ")));
				}

				// Recursive nested walk — for each present Object/Array param, one pass
				// yields three findings: wrong nested kind, an undeclared member, and a
				// missing required member. Each rejects in its own block with the same
				// bypass path and response shape as the sibling checks.
				FMcpNestedWalkErrors NestedErrors;
				for (const FMcpParamDecl& Param : Decl->Params)
				{
					const bool bStructured =
						(Param.Kind == EMcpParamKind::Object && Param.Members.Num() > 0) ||
						(Param.Kind == EMcpParamKind::Array && Param.Element.Num() > 0);
					if (!bStructured) { continue; }
					const TSharedPtr<FJsonValue> Val = Arguments->Values.FindRef(Param.Name);
					if (!Val.IsValid()) { continue; }
					McpCheckNestedNode(FString(Param.Name), Param, Val, NestedErrors);
				}
				if (NestedErrors.Kind.Num() > 0)
				{
					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						const FString Message = FString::Printf(
							TEXT("%s.%s has nested param(s) of the wrong type: %s. Fix the value's ")
							TEXT("shape. If the handler tolerates it, retry with bypassParamCheck:true ")
							TEXT("to proceed now, and report the miss (fork TODO.md)."),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.Kind, TEXT("; ")));
						JournalReject(ActionValue, TEXT("INVALID_PARAMS"),
							TEXT("nested_kind"), NestedErrors.Kind);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (nested kind): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.Kind, TEXT("; ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> ErrJson;
						for (const FString& E : NestedErrors.Kind) { ErrJson.Add(MakeShared<FJsonValueString>(E)); }
						Details->SetArrayField(TEXT("nestedKindViolations"), ErrJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("INVALID_PARAMS"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& E : NestedErrors.Kind)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("nested kind mismatch (%s) for %s.%s (bypassed)"),
							*E, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("nested-kind check BYPASSED: %s.%s: %s"),
						*ToolName, *ActionValue, *FString::Join(NestedErrors.Kind, TEXT("; ")));
				}

				// Undeclared nested member — a payload key of an object that declares
				// members but has no case-insensitive declared match. Open bags (no
				// declared members) never reach here. Same bypass path and shape.
				if (NestedErrors.Undeclared.Num() > 0)
				{
					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						const FString Message = FString::Printf(
							TEXT("%s.%s has undeclared nested member(s): %s. Remove them or fix the ")
							TEXT("key's spelling. If the handler DOES read them, the action's declaration ")
							TEXT("is wrong: retry with bypassParamCheck:true to proceed now, and report the ")
							TEXT("miss (fork TODO.md)."),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.Undeclared, TEXT("; ")));
						JournalReject(ActionValue, TEXT("INVALID_PARAMS"),
							TEXT("nested_undeclared"), NestedErrors.Undeclared);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (nested undeclared): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.Undeclared, TEXT("; ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> ErrJson;
						for (const FString& E : NestedErrors.Undeclared) { ErrJson.Add(MakeShared<FJsonValueString>(E)); }
						Details->SetArrayField(TEXT("undeclaredMembers"), ErrJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("INVALID_PARAMS"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& E : NestedErrors.Undeclared)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("undeclared nested member (%s) for %s.%s (bypassed)"),
							*E, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("nested-undeclared check BYPASSED: %s.%s: %s"),
						*ToolName, *ActionValue, *FString::Join(NestedErrors.Undeclared, TEXT("; ")));
				}

				// Missing required nested member — a declared-required member absent from
				// a PRESENT parent object (an absent optional parent stays legal; array
				// element objects enforce per element with indexed paths). Same bypass
				// path and shape as the missing-required sibling; code MISSING_REQUIRED.
				if (NestedErrors.MissingRequired.Num() > 0)
				{
					bool bBypass = false;
					Arguments->TryGetBoolField(TEXT("bypassParamCheck"), bBypass);
					if (!bBypass)
					{
						const FString Message = FString::Printf(
							TEXT("%s.%s is missing required nested member(s): %s. Supply them. If the ")
							TEXT("handler does NOT require them, the action's declaration is wrong: retry ")
							TEXT("with bypassParamCheck:true to proceed now, and report the miss (fork TODO.md)."),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.MissingRequired, TEXT("; ")));
						JournalReject(ActionValue, TEXT("MISSING_REQUIRED"),
							TEXT("nested_required"), NestedErrors.MissingRequired);
						UE_LOG(LogMcpNativeTransport, Warning,
							TEXT("tools/call rejected (nested missing required): %s.%s: %s"),
							*ToolName, *ActionValue, *FString::Join(NestedErrors.MissingRequired, TEXT("; ")));
						TSharedPtr<FJsonObject> Details = MakeShared<FJsonObject>();
						TArray<TSharedPtr<FJsonValue>> ErrJson;
						for (const FString& E : NestedErrors.MissingRequired) { ErrJson.Add(MakeShared<FJsonValueString>(E)); }
						Details->SetArrayField(TEXT("missingNestedRequired"), ErrJson);
						TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
							false, Message, Details, TEXT("MISSING_REQUIRED"));
						FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
						SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
						ClientSocket->Close();
						if (SocketSub) SocketSub->DestroySocket(ClientSocket);
						return;
					}
					for (const FString& E : NestedErrors.MissingRequired)
					{
						BypassedParamWarnings.Add(FString::Printf(
							TEXT("missing required nested member (%s) for %s.%s (bypassed)"),
							*E, *ToolName, *ActionValue));
					}
					UE_LOG(LogMcpNativeTransport, Warning,
						TEXT("nested-required check BYPASSED: %s.%s: %s"),
						*ToolName, *ActionValue, *FString::Join(NestedErrors.MissingRequired, TEXT("; ")));
				}
			}
		}
	}
	}
	ToolName = SavedToolName;
	Arguments = SavedArguments;

	// Registered action families without a facade tool (JsonFn extensions like
	// manage_code / runtime) are callable as long as a decl exists for the pair.
	const bool bHasFacadeTool = FMcpToolRegistry::Get().FindTool(ToolName) != nullptr;
	const bool bHasRegisteredAction =
		FMcpCallRegistry::Get().FindDecl(ToolName, CallAction) != nullptr;
	if (!bHasFacadeTool && !bHasRegisteredAction)
	{
		JournalReject(CallAction, TEXT("UNKNOWN_TOOL"), TEXT("unknown_tool"), {});
		TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
			false,
			FString::Printf(TEXT("Unknown tool '%s'. Use tools/list to see available tools."), *ToolName),
			nullptr, TEXT("UNKNOWN_TOOL"));
		FString Body = FMcpJsonRpc::BuildResponse(Id, ToolResult);
		SendHttpResponse(ClientSocket, 200, TEXT("application/json"), Body, {}, CorsOrigin);
		ClientSocket->Close();
		if (SocketSub) SocketSub->DestroySocket(ClientSocket);
		return;
	}

	// Pull-only: send nothing upfront. Park the connection and answer with a single
	// plain HTTP/JSON response once the GameThread handler completes (see
	// docs/pull-architecture.md). The socket is held until then.
	const FString RequestId = FGuid::NewGuid().ToString();

	{
		FScopeLock Lock(&PendingConnectionsMutex);
		// One local client sending serial requests should never approach this;
		// a runaway or misbehaving client must not grow the map unboundedly
		// while the game thread is stalled.
		constexpr int32 MaxParkedRequests = 64;
		if (PendingConnections.Num() >= MaxParkedRequests)
		{
			JournalReject(CallAction, TEXT("OVERLOADED"), TEXT("overloaded"), {});
			FString ErrorBody = FMcpJsonRpc::BuildError(
				Id, FMcpJsonRpc::ErrorInternalError,
				FString::Printf(TEXT("Too many requests in flight (%d parked); retry later"),
					PendingConnections.Num()));
			SendHttpResponse(ClientSocket, 503, TEXT("application/json"), ErrorBody, {}, CorsOrigin);
			ClientSocket->Close();
			if (SocketSub) SocketSub->DestroySocket(ClientSocket);
			return;
		}
		TSharedPtr<FPendingConnection> Conn = MakeShared<FPendingConnection>();
		Conn->Socket = ClientSocket;
		Conn->JsonRpcId = Id;
		Conn->StartTime = FPlatformTime::Seconds();
		Conn->ToolName = ToolName;
		Conn->SessionId = SessionId;
		Conn->CorsOrigin = CorsOrigin;
		Conn->Action = CallAction;
		Conn->ArgNames = MoveTemp(ClientArgNames);
		Conn->ParamWarnings = MoveTemp(BypassedParamWarnings);
		PendingConnections.Add(RequestId, Conn);
	}

	// Log the peer and session so multi-client traffic on the port is
	// attributable (the session id joins to the init line's client name/version;
	// an unfamiliar peer/session means another MCP client is hitting this port).
	FString PeerDesc = TEXT("unknown");
	if (SocketSub && ClientSocket)
	{
		TSharedRef<FInternetAddr> PeerAddr = SocketSub->CreateInternetAddr();
		if (ClientSocket->GetPeerAddress(*PeerAddr))
		{
			PeerDesc = PeerAddr->ToString(true);
		}
	}
	UE_LOG(LogMcpNativeTransport, Log,
		TEXT("tools/call: %s (RequestId=%s, session=%s, peer=%s)"),
		*ToolName, *RequestId,
		SessionId.IsEmpty() ? TEXT("<no-session>") : *SessionId,
		*PeerDesc);

	// Every tool dispatches by its own name; the handler reads the sub-action
	// from the payload (Pattern B tool-definition dispatch was removed unused).
	// action/subAction were mirrored bidirectionally before schema validation.
	const FString DispatchAction = ToolName;

	// Dispatch through the subsystem queue. The queue is drained by the core
	// ticker after world ticking, which is required for safe map transitions.
	TWeakObjectPtr<UMcpAutomationBridgeSubsystem> WeakSubsystem(Subsystem);
	FString CapturedRequestId = RequestId;
	FString CapturedDispatchAction = DispatchAction;
	TSharedPtr<FJsonObject> CapturedArguments = Arguments;

	if (UMcpAutomationBridgeSubsystem* Sub = WeakSubsystem.Get())
	{
		Sub->QueueAutomationRequest(
			CapturedRequestId, CapturedDispatchAction, CapturedArguments, nullptr,
			ERequestOrigin::NativeHTTP);
	}
}

// ─── Pending Connection Management ──────────────────────────────────────────

bool FMcpNativeTransport::CompletePendingRequest(
	const FString& RequestId, bool bSuccess, const FString& Message,
	const TSharedPtr<FJsonObject>& Result, const FString& ErrorCode)
{
	TSharedPtr<FPendingConnection> Conn;
	{
		FScopeLock Lock(&PendingConnectionsMutex);
		TSharedPtr<FPendingConnection>* Found = PendingConnections.Find(RequestId);
		if (!Found)
		{
			return false;
		}
		Conn = *Found;
		PendingConnections.Remove(RequestId);
	}

	if (!Conn.IsValid())
	{
		return true;  // Already cleaned up
	}

	// Serialize AND write on the thread pool: for fat results (multi-hundred-
	// node graph dumps, schema listings) JSON serialization is the expensive
	// half, and the game thread needs neither. Safe because the Result object
	// is handed off at the SendAutomationResponse call — audited 2026-07-03:
	// every send site passes a function-local it never touches again. That
	// handoff is the documented ownership contract (see the declaration).
	// Lift internal image blocks (if any) out of the handler data into MCP
	// image content blocks; strip the internal key before serialization.
	TArray<FMcpImageBlock> CapturedImages;
	TSharedPtr<FJsonObject> CapturedResult = Result;
	if (CapturedResult.IsValid() && CapturedResult->HasField(TEXT("_mcpImages")))
	{
		const TArray<TSharedPtr<FJsonValue>>* ImgArr = nullptr;
		if (CapturedResult->TryGetArrayField(TEXT("_mcpImages"), ImgArr) && ImgArr)
		{
			for (const TSharedPtr<FJsonValue>& IV : *ImgArr)
			{
				const TSharedPtr<FJsonObject> IO = IV.IsValid() ? IV->AsObject() : nullptr;
				if (!IO.IsValid()) continue;
				FMcpImageBlock Block;
				IO->TryGetStringField(TEXT("mimeType"), Block.MimeType);
				IO->TryGetStringField(TEXT("data"), Block.DataBase64);
				if (!Block.DataBase64.IsEmpty()) CapturedImages.Add(MoveTemp(Block));
			}
		}
		TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>();
		for (const auto& KV : CapturedResult->Values)
		{
			const FString Key(*KV.Key);
			if (Key != TEXT("_mcpImages")) Copy->SetField(KV.Key, KV.Value);
		}
		CapturedResult = Copy;
	}

	FString CapturedRequestId = RequestId;
	FString CapturedToolName = Conn->ToolName;
	FString CapturedSessionId = Conn->SessionId;
	bool bCapturedSuccess = bSuccess;
	const double DurationMs = (FPlatformTime::Seconds() - Conn->StartTime) * 1000.0;
	PendingAsyncWrites.fetch_add(1);

	Async(EAsyncExecution::ThreadPool,
		[this, Conn, Message, CapturedResult, CapturedImages, ErrorCode, DurationMs,
		 CapturedRequestId, CapturedToolName, CapturedSessionId, bCapturedSuccess]()
	{
		TSharedPtr<FJsonObject> ToolResult = FMcpJsonRpc::BuildToolResult(
			bCapturedSuccess, Message, CapturedResult, ErrorCode, CapturedImages);
		// Findings from a bypassed per-action param check ride the response so
		// the caller sees exactly what was flagged (text + envelope).
		if (Conn->ParamWarnings.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> WarnJson;
			for (const FString& W : Conn->ParamWarnings)
			{
				WarnJson.Add(MakeShared<FJsonValueString>(W));
			}
			const TSharedPtr<FJsonObject>* Structured = nullptr;
			if (ToolResult->TryGetObjectField(TEXT("structuredContent"), Structured))
			{
				(*Structured)->SetArrayField(TEXT("paramWarnings"), WarnJson);
			}
			const TArray<TSharedPtr<FJsonValue>>* Content = nullptr;
			if (ToolResult->TryGetArrayField(TEXT("content"), Content) && Content->Num() > 0)
			{
				TSharedPtr<FJsonObject> TextObj = (*Content)[0]->AsObject();
				if (TextObj.IsValid())
				{
					FString Text;
					TextObj->TryGetStringField(TEXT("text"), Text);
					Text += TEXT("\n\nParam warnings:\n- ") +
						FString::Join(Conn->ParamWarnings, TEXT("\n- "));
					TextObj->SetStringField(TEXT("text"), Text);
				}
			}
		}
		const FString ResponseBody = FMcpJsonRpc::BuildResponse(Conn->JsonRpcId, ToolResult);

		bool bWroteResponse = false;
		{
			FScopeLock WriteLock(&Conn->WriteMutex);
			if (!Conn->Socket)
			{
				PendingAsyncWrites.fetch_sub(1);
				return;  // Already cleaned up by Shutdown
			}

			// Pull-only: write a single plain HTTP/JSON response (no SSE framing).
			bWroteResponse = SendHttpResponse(Conn->Socket, 200,
				TEXT("application/json"), ResponseBody, {}, Conn->CorsOrigin);

			Conn->Socket->Close();
			ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			if (SocketSub)
			{
				SocketSub->DestroySocket(Conn->Socket);
			}
			Conn->Socket = nullptr;
		}
		if (bWroteResponse)
		{
			TouchSession(CapturedSessionId);
		}

		UE_LOG(LogMcpNativeTransport, Log,
			TEXT("tools/call completed: %s (tool=%s, success=%s)"),
			*CapturedRequestId, *CapturedToolName,
			bCapturedSuccess ? TEXT("true") : TEXT("false"));

		McpCallJournal::Record(CapturedToolName, Conn->Action, bCapturedSuccess,
			ErrorCode, TEXT("handler"), Conn->ArgNames, {}, DurationMs,
			CapturedSessionId, CapturedRequestId,
			static_cast<int64>(ResponseBody.Len()));

		PendingAsyncWrites.fetch_sub(1);
	});

	return true;
}

bool FMcpNativeTransport::HasPendingRequest(const FString& RequestId) const
{
	FScopeLock Lock(&PendingConnectionsMutex);
	return PendingConnections.Contains(RequestId);
}

void FMcpNativeTransport::CleanupStaleRequests()
{
	const double Now = FPlatformTime::Seconds();

	// Clean up timed-out parked connections
	TArray<FString> Expired;
	{
		FScopeLock Lock(&PendingConnectionsMutex);
		for (const auto& [RequestId, Conn] : PendingConnections)
		{
			if (Conn.IsValid() && Now - Conn->StartTime > RequestTimeoutSeconds)
			{
				Expired.Add(RequestId);
			}
		}
	}

	// Slate introspection is game-thread-only; the accept-thread sweep (which
	// fires exactly when the game thread is stalled) reports that instead.
	const bool bGameThread = IsInGameThread();
	const bool bAnyExpired = Expired.Num() > 0;
	const FString ActiveModal =
		!bAnyExpired ? FString()
		: bGameThread ? McpDescribeActiveModalWindow()
		              : TEXT("<unknown: game thread stalled; swept from accept thread>");
	const bool bSlateAppActive = bGameThread && FSlateApplication::IsInitialized() &&
		FSlateApplication::Get().IsActive();
	for (const FString& RequestId : Expired)
	{
		UE_LOG(LogMcpNativeTransport, Warning,
			TEXT("Parked request %s timed out after %.0f seconds "
			     "(activeModal: %s, slateAppActive: %s)"),
			*RequestId, RequestTimeoutSeconds, *ActiveModal,
			bGameThread ? (bSlateAppActive ? TEXT("true") : TEXT("false")) : TEXT("n/a"));
		CompletePendingRequest(RequestId, false, TEXT("Request timed out"),
			nullptr, TEXT("TIMEOUT"));
	}

	// Clean up inactive sessions
	{
		TArray<FString> ExpiredSessions;
		{
			FScopeLock Lock(&SessionMutex);
			for (const auto& [SessionId, LastActivity] : ActiveSessions)
			{
				if (Now - LastActivity > SessionTimeoutSeconds)
				{
					ExpiredSessions.Add(SessionId);
				}
			}
			for (const FString& SessionId : ExpiredSessions)
			{
				ActiveSessions.Remove(SessionId);
				UE_LOG(LogMcpNativeTransport, Log,
					TEXT("Session %s expired after %.0f min inactivity (remaining: %d)"),
					*SessionId, SessionTimeoutSeconds / 60.0, ActiveSessions.Num());
			}
		}
	}

	// (notification-stream cleanup + keepalive removed — pull-only transport)
}

// ─── Session Validation ─────────────────────────────────────────────────────

FMcpNativeTransport::ESessionValidationResult FMcpNativeTransport::ValidateSession(
	const FString& SessionId, FString& OutError)
{
	if (SessionId.IsEmpty())
	{
		OutError = TEXT("Missing Mcp-Session-Id header");
		return ESessionValidationResult::Missing;
	}

	FScopeLock Lock(&SessionMutex);
	double* LastActivity = ActiveSessions.Find(SessionId);
	if (!LastActivity)
	{
		OutError = TEXT("Invalid or expired session ID");
		return ESessionValidationResult::Invalid;
	}

	const double Now = FPlatformTime::Seconds();
	if (Now - *LastActivity > SessionTimeoutSeconds)
	{
		ActiveSessions.Remove(SessionId);
		OutError = TEXT("Invalid or expired session ID");
		return ESessionValidationResult::Invalid;
	}

	// Touch session activity
	*LastActivity = Now;
	return ESessionValidationResult::Valid;
}

int32 FMcpNativeTransport::GetSessionValidationStatusCode(ESessionValidationResult Result)
{
	switch (Result)
	{
	case ESessionValidationResult::Missing:
		return 400;
	case ESessionValidationResult::Invalid:
		return 404;
	case ESessionValidationResult::Valid:
	default:
		return 200;
	}
}

void FMcpNativeTransport::TouchSession(const FString& SessionId)
{
	if (SessionId.IsEmpty())
	{
		return;
	}
	FScopeLock Lock(&SessionMutex);
	double* LastActivity = ActiveSessions.Find(SessionId);
	if (LastActivity)
	{
		*LastActivity = FPlatformTime::Seconds();
	}
}

bool FMcpNativeTransport::EnableSessionDomain(const FString& SessionId, const FString& Domain)
{
	if (SessionId.IsEmpty() || Domain.IsEmpty())
	{
		return false;
	}
	FScopeLock Lock(&SessionMutex);
	if (!ActiveSessions.Contains(SessionId))
	{
		return false;
	}
	SessionEnabledDomains.FindOrAdd(SessionId).Add(Domain.ToLower());
	return true;
}

TSet<FString> FMcpNativeTransport::GetSessionEnabledDomains(const FString& SessionId) const
{
	FScopeLock Lock(&SessionMutex);
	if (const TSet<FString>* Found = SessionEnabledDomains.Find(SessionId))
	{
		return *Found;
	}
	return TSet<FString>();
}

// ─── Helpers ────────────────────────────────────────────────────────────────

// OnToolsListChanged / BroadcastToolsListChanged removed — pull-only transport has no
// server->client push stream (see docs/pull-architecture.md).

int32 FMcpNativeTransport::GetActiveSessionCount() const
{
	FScopeLock Lock(&SessionMutex);
	return ActiveSessions.Num();
}
