#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/Middleware/McpDispatchPipeline.h"
#include "MCP/Middleware/McpActivityLog.h"
#if WITH_EDITOR
#include "Editor.h"
#endif
#include "MCP/McpNativeTransport.h"
#include "McpAutomationBridgeGlobals.h"
#include "McpAutomationBridgeHelpers.h"
#include "McpAutomationBridgeSubsystem.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"

// Per-request timing ledger: one JSONL line per dispatched request, so slow
// sessions can be diagnosed from data instead of ad-hoc client-side timing.
// "ms" is game-thread dispatch time only — queue wait (PIE load, GC, modal)
// and transport are not included, so (client wall time - ms) ≈ time the
// request spent parked outside the handler. Async kickoff handlers (run_ubt)
// record only their synchronous portion. Declared in
// McpAutomationBridgeHelpers.h; the batch handler writes per-item rows too.
void McpAppendRequestTiming(const FString &Tool, const FString &PayloadAction,
                            const FString &Handler, double DurationMs,
                            bool bHandled, bool bEngineErrors,
                            const FString &ErrorCode,
                            const FString &ErrorMessage,
                            const FString &RequestId) {
  static const FString TimingPath =
      FPaths::ProjectSavedDir() / TEXT("McpAutomationBridge/timing.jsonl");
  // Rotate once per session so the ledger never grows unbounded.
  static bool bRotationChecked = false;
  if (!bRotationChecked) {
    bRotationChecked = true;
    if (IFileManager::Get().FileSize(*TimingPath) > 10 * 1024 * 1024) {
      IFileManager::Get().Move(*(TimingPath + TEXT(".old")), *TimingPath,
                               /*Replace=*/true);
    }
  }
  FString RidField;
  if (!RequestId.IsEmpty()) {
    RidField = FString::Printf(TEXT(",\"rid\":\"%s\""),
                               *RequestId.ReplaceQuotesWithEscapedQuotes());
  }
  FString ErrorFields;
  if (!ErrorCode.IsEmpty()) {
    // Single line, quotes escaped, newlines flattened — tracebacks stay
    // greppable without breaking the JSONL framing. Keep the TAIL of long
    // messages: a python traceback's exception line is at the end, and the
    // head is boilerplate exec-wrapper frames (live lesson, first night out).
    FString Msg = ErrorMessage;
    if (Msg.Len() > 600) {
      Msg = TEXT("[...]") + Msg.Right(600);
    }
    Msg = Msg.Replace(TEXT("\r"), TEXT(" "))
              .Replace(TEXT("\n"), TEXT(" "))
              .Replace(TEXT("\t"), TEXT(" "))
              .Replace(TEXT("\\"), TEXT("/"));
    ErrorFields = FString::Printf(
        TEXT(",\"code\":\"%s\",\"err\":\"%s\""),
        *ErrorCode.ReplaceQuotesWithEscapedQuotes(),
        *Msg.ReplaceQuotesWithEscapedQuotes());
  }
  const FString Line = FString::Printf(
      TEXT("{\"ts\":\"%s\",\"tool\":\"%s\",\"action\":\"%s\",\"handler\":\"%s\","
           "\"ms\":%.1f,\"ok\":%s,\"engineErrors\":%s%s%s}\n"),
      *FDateTime::UtcNow().ToIso8601(),
      *Tool.ReplaceQuotesWithEscapedQuotes(),
      *PayloadAction.ReplaceQuotesWithEscapedQuotes(),
      *Handler.ReplaceQuotesWithEscapedQuotes(), DurationMs,
      bHandled ? TEXT("true") : TEXT("false"),
      bEngineErrors ? TEXT("true") : TEXT("false"),
      *RidField, *ErrorFields);
  FFileHelper::SaveStringToFile(Line, *TimingPath,
                                FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
                                &IFileManager::Get(), FILEWRITE_Append);
}

void UMcpAutomationBridgeSubsystem::ProcessAutomationRequest(
    const FString &RequestId, const FString &Action,
    const TSharedPtr<FJsonObject> &Payload,
    FMcpResponseHandle RequestingSocket,
    ERequestOrigin Origin) {
  // This large implementation was extracted from the original subsystem
  // translation unit to keep the core file smaller and focused. It
  // contains the main dispatcher that delegates to specialized handler
  // functions (property/blueprint/sequence/asset handlers) and retains
  // the queuing/scope-exit safety logic expected by callers.

  // Ensure automation processing happens on the game thread
  // This trace is intentionally verbose — routine requests can be high
  // frequency and will otherwise flood the logs. Developers can enable
  // Verbose logging to see these messages when required.
  UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
         TEXT(">>> ProcessAutomationRequest ENTRY: RequestId=%s action='%s' "
              "(thread=%s)"),
         *RequestId, *Action,
         IsInGameThread() ? TEXT("GameThread") : TEXT("SocketThread"));
  UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
         TEXT("ProcessAutomationRequest invoked (thread=%s) RequestId=%s "
              "action=%s activeSockets=%d"),
         IsInGameThread() ? TEXT("GameThread") : TEXT("SocketThread"),
         *RequestId, *Action, 0);
  if (!IsInGameThread()) {
    QueueAutomationRequest(RequestId, Action, Payload, RequestingSocket, Origin);
    return;
  }

  // Guard against unsafe engine states (Saving, GC, Async Loading)
  // Calling StaticFindObject (via ResolveClassByName) during these states can
  // cause crashes.
  if (GIsSavingPackage || IsGarbageCollecting() || IsAsyncLoading()) {
    UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
           TEXT("Deferring ProcessAutomationRequest due to active "
                "Serialization/GC/Loading: RequestId=%s Action=%s"),
           *RequestId, *Action);

    QueueAutomationRequest(RequestId, Action, Payload, RequestingSocket, Origin);
    return;
  }

  UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
         TEXT("Starting ProcessAutomationRequest on GameThread: RequestId=%s "
              "action=%s bProcessingAutomationRequest=%s"),
         *RequestId, *Action,
         bProcessingAutomationRequest ? TEXT("true") : TEXT("false"));

  // (WebSocket request telemetry removed — pull-only / HTTP)

  // Reentrancy guard / enqueue
  if (bProcessingAutomationRequest) {
    QueueAutomationRequest(RequestId, Action, Payload, RequestingSocket, Origin);
    UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
           TEXT("Enqueued automation request %s for action %s (processing in "
                "progress)."),
           *RequestId, *Action);
    return;
  }

  bProcessingAutomationRequest = true;
  CurrentRequestOrigin = Origin;
  LastResponseErrorCode.Reset();
  LastResponseErrorMessage.Reset();
  bool bDispatchHandled = false;
  bool bErrorCaptureStarted = false;
  FString ConsumedHandlerLabel = TEXT("unknown-handler");
  FString PayloadAction;
  if (Payload.IsValid()) {
    Payload->TryGetStringField(TEXT("action"), PayloadAction);
  }
  const double DispatchStartSeconds = FPlatformTime::Seconds();

  auto HandleAndLog = [&](const TCHAR *HandlerLabel, auto &&Callable) -> bool {
    const bool bResult = Callable();
    if (bResult) {
      bDispatchHandled = true;
      ConsumedHandlerLabel = HandlerLabel;
    }
    return bResult;
  };

  {
    ON_SCOPE_EXIT {
      // =====================================================================
      // End Error Capture and check for captured errors
      // =====================================================================
      TArray<FString> CapturedErrors;
      bool bHadEngineErrors = false;
      if (bErrorCaptureStarted)
      {
        CapturedErrors = EndErrorCapture();
        bHadEngineErrors = HasCapturedErrors();
      }
      
      if (bHadEngineErrors && bDispatchHandled)
      {
        UE_LOG(LogMcpAutomationBridgeSubsystem, Warning,
               TEXT("ProcessAutomationRequest: Handler reported success but "
                    "engine errors were detected for RequestId=%s action='%s'. "
                    "Errors: %s"),
               *RequestId, *Action,
               CapturedErrors.Num() > 0 ? *FString::Join(CapturedErrors, TEXT("; ")) : TEXT("unknown"));
        
        // The handler response path converts successful responses to
        // ENGINE_ERROR failures when captured errors exist. Keep this warning as
        // a secondary audit trail for handlers that returned after logging an
        // engine error.
      }
      
      bProcessingAutomationRequest = false;
      CurrentRequestOrigin = ERequestOrigin::Unspecified;
      const double DispatchEndSeconds = FPlatformTime::Seconds();
      const double DurationMs =
          (DispatchEndSeconds - DispatchStartSeconds) * 1000.0;
      if (bDispatchHandled) {
        UE_LOG(LogMcpAutomationBridgeSubsystem, Verbose,
               TEXT("ProcessAutomationRequest: Completed handler='%s' "
                    "RequestId=%s action='%s' (%.3f ms) engineErrors=%s"),
               *ConsumedHandlerLabel, *RequestId, *Action, DurationMs,
               bHadEngineErrors ? TEXT("true") : TEXT("false"));
        // A handler holding the game thread past a second stalls the whole
        // editor; surface it without requiring Verbose logging.
        if (DurationMs > 1000.0) {
          UE_LOG(LogMcpAutomationBridgeSubsystem, Warning,
                 TEXT("Slow automation request: action='%s' took %.0f ms on "
                      "the game thread (RequestId=%s)"),
                 *Action, DurationMs, *RequestId);
        }
      } else {
        UE_LOG(LogMcpAutomationBridgeSubsystem, Warning,
               TEXT("ProcessAutomationRequest: No handler consumed "
                    "RequestId=%s action='%s' (%.3f ms)"),
               *RequestId, *Action, DurationMs);
      }
      McpAppendRequestTiming(Action, PayloadAction, ConsumedHandlerLabel,
                             DurationMs, bDispatchHandled, bHadEngineErrors,
                             LastResponseErrorCode, LastResponseErrorMessage,
                             RequestId);
    };

    try {
      // =========================================================================
      // Begin Error Capture for this request (inside try block)
      // =========================================================================
      // This captures engine-level errors (like ensure failures) that occur
      // during handler execution. SendAutomationResponse checks the capture and
      // turns otherwise successful responses into ENGINE_ERROR failures so tool
      // responses stay aligned with the Unreal log.
      // Note: BeginErrorCapture is placed inside the try block to avoid
      // capturing our own catch-block error logging.
      BeginErrorCapture();
      bErrorCaptureStarted = true;

      // Map this requestId to the requesting socket so responses can be
      // delivered reliably
      // (WebSocket socket-registration removed — pull-only / HTTP)

      // A consuming handler must have responded or declared the deferral
      // via MarkRequestDeferred: handlers execute synchronously (the
      // AsyncTask re-queue completions were inlined), so an undeclared
      // still-parked request here is a handler bug. Fail it now instead
      // of leaving the client to the 300s reaper.
      auto FailIfSilentlyConsumed = [&]() {
        const bool bDeclaredDeferred = DeferredRequestIds.Remove(RequestId) > 0;
        if (!bDeclaredDeferred && Origin == ERequestOrigin::NativeHTTP &&
            NativeTransport && NativeTransport->HasPendingRequest(RequestId)) {
          UE_LOG(LogMcpAutomationBridgeSubsystem, Error,
                 TEXT("Handler for action '%s' consumed RequestId=%s without "
                      "sending a response."),
                 *Action, *RequestId);
          SendAutomationError(
              RequestingSocket, RequestId,
              FString::Printf(TEXT("Handler for '%s' consumed the request "
                                   "without sending a response."),
                              *Action),
              TEXT("HANDLER_NO_RESPONSE"));
        }
      };

      // ---------------------------------------------------------
      // Single dispatch: the call registry (docs/action-declarations.md).
      // The key is (tool, payload action). A miss — or a call that declines
      // by returning false — falls through to the UNKNOWN_ACTION error below.
      // ---------------------------------------------------------
      if (FMcpCall *Call = FMcpCallRegistry::Get().FindCall(Action, PayloadAction)) {
        const FString CallLabel = Action + TEXT(".") + PayloadAction;
        FMcpCallContext Ctx;
        Ctx.RequestId = RequestId;
        Ctx.Tool = Action;
        Ctx.Action = PayloadAction;
        Ctx.Payload = Payload;
        Ctx.ResponseHandle = RequestingSocket;
        Ctx.Subsystem = this;
        FMcpExecutorFn Executor = [&](FMcpCallContext &InCtx) -> bool {
          const bool bExecuted =
              Call->Execute(*this, RequestId, Payload, RequestingSocket);
          if (InCtx.bResponseCaptured)
          {
            InCtx.bSucceeded = InCtx.CapturedSuccess;
            InCtx.ErrorCode = InCtx.CapturedErrorCode;
            InCtx.Message = InCtx.CapturedMessage;
          }
          else
          {
            InCtx.bSucceeded = LastResponseErrorCode.IsEmpty();
            InCtx.ErrorCode = LastResponseErrorCode;
            InCtx.Message = LastResponseErrorMessage;
          }
          return bExecuted && InCtx.bSucceeded;
        };
        const bool bPipelineHandled = FMcpDispatchPipeline::Get().Run(Ctx, Executor);
        // Route the (possibly readback-amended) captured response through the
        // normal response path now that the pipeline's active context is gone.
        if (Ctx.bResponseCaptured)
        {
          bDispatchHandled = true;
          SendAutomationResponse(RequestingSocket, RequestId,
                                 Ctx.CapturedSuccess, Ctx.CapturedMessage,
                                 Ctx.CapturedResult, Ctx.CapturedErrorCode,
                                 Origin);
        }
        // A stage short-circuit (policy/PIE/precondition refusal) or the
        // captured response path already answered the request: the call is
        // handled even though Run returned false.
        const bool bHandledByPipeline = bPipelineHandled || Ctx.bAborted || Ctx.bResponseCaptured;
        if (HandleAndLog(*CallLabel, [&]() { return bHandledByPipeline; })) {
          if (Ctx.bResponseCaptured)
          {
            // Response already routed above; do not re-error as silent.
            return;
          }
          FailIfSilentlyConsumed();
          return;
        }
      }

      // Unhandled action. For consolidated tools the dispatch Action is the
      // tool name; the sub-action the caller actually sent lives in the payload.
      bDispatchHandled = true;
      ConsumedHandlerLabel = TEXT("SendAutomationError (unknown action)");
      FString UnknownSubAction;
      if (Payload.IsValid()) {
        Payload->TryGetStringField(TEXT("action"), UnknownSubAction);
      }
      SendAutomationError(
          RequestingSocket, RequestId,
          (!UnknownSubAction.IsEmpty() && UnknownSubAction != Action)
              ? FString::Printf(TEXT("Unknown action '%s' for tool '%s'"),
                                *UnknownSubAction, *Action)
              : FString::Printf(TEXT("Unknown automation action: %s"), *Action),
          TEXT("UNKNOWN_ACTION"));
    } catch (const std::exception &E) {
      UE_LOG(LogMcpAutomationBridgeSubsystem, Error,
             TEXT("Unhandled exception processing automation request %s: %s"),
             *RequestId, ANSI_TO_TCHAR(E.what()));
      bDispatchHandled = true;
      ConsumedHandlerLabel = TEXT("Exception handler");
      SendAutomationError(
          RequestingSocket, RequestId,
          FString::Printf(TEXT("Internal error: %s"), ANSI_TO_TCHAR(E.what())),
          TEXT("INTERNAL_ERROR"));
    } catch (...) {
      UE_LOG(
          LogMcpAutomationBridgeSubsystem, Error,
          TEXT("Unhandled unknown exception processing automation request %s"),
          *RequestId);
      bDispatchHandled = true;
      ConsumedHandlerLabel = TEXT("Exception handler (unknown)");
      SendAutomationError(RequestingSocket, RequestId,
                          TEXT("Internal error (unknown)."),
                          TEXT("INTERNAL_ERROR"));
    }
  }
}

// ProcessPendingAutomationRequests() intentionally implemented in the
// primary subsystem translation unit (McpAutomationBridgeSubsystem.cpp)
// to ensure the linker emits the symbol into the module's object file.
