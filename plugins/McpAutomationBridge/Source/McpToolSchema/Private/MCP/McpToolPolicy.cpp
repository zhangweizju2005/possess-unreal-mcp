// McpToolPolicy.cpp — tool-level governance snapshot.

#include "MCP/McpToolPolicy.h"
#include "HAL/PlatformMisc.h"
#include "Misc/ScopeLock.h"

namespace
{
	FCriticalSection& PolicyMutex()
	{
		static FCriticalSection Mutex;
		return Mutex;
	}

	FMcpPolicyConfig& RuntimeConfigSlot()
	{
		static FMcpPolicyConfig Config;
		return Config;
	}

	TSharedPtr<const FMcpToolPolicy>& PolicySlot()
	{
		static TSharedPtr<const FMcpToolPolicy> Policy;
		return Policy;
	}

	TSet<FString> ParseEnvList(const TCHAR* VarName)
	{
		TSet<FString> Out;
		const FString Value = FPlatformMisc::GetEnvironmentVariable(VarName);
		if (Value.IsEmpty())
		{
			return Out;
		}
		TArray<FString> Parts;
		Value.ParseIntoArray(Parts, TEXT(","), true);
		for (const FString& Part : Parts)
		{
			const FString Trimmed = Part.TrimStartAndEnd().ToLower();
			if (!Trimmed.IsEmpty())
			{
				Out.Add(Trimmed);
			}
		}
		return Out;
	}

	bool EnvBool(const TCHAR* VarName, bool bDefault)
	{
		const FString Value = FPlatformMisc::GetEnvironmentVariable(VarName).ToLower();
		if (Value == TEXT("1") || Value == TEXT("true") || Value == TEXT("yes") || Value == TEXT("on"))
		{
			return true;
		}
		if (Value == TEXT("0") || Value == TEXT("false") || Value == TEXT("no") || Value == TEXT("off"))
		{
			return false;
		}
		return bDefault;
	}
}

const TCHAR* FMcpToolPolicy::VerdictToString(EVerdict Verdict)
{
	switch (Verdict)
	{
	case EVerdict::Allowed:             return TEXT("allowed");
	case EVerdict::DisabledTool:        return TEXT("disabled_tool");
	case EVerdict::DisabledDomain:      return TEXT("disabled_domain");
	case EVerdict::CodeExecution:       return TEXT("code_execution_disabled");
	case EVerdict::ReadOnly:            return TEXT("read_only");
	case EVerdict::NonTransactional:    return TEXT("non_transactional_disabled");
	default:                            return TEXT("unknown");
	}
}

TSharedPtr<const FMcpToolPolicy> FMcpToolPolicy::GetCurrent()
{
	FScopeLock Lock(&PolicyMutex());
	if (!PolicySlot().IsValid())
	{
		Rebuild();
	}
	return PolicySlot();
}

void FMcpToolPolicy::SetRuntimePolicy(const FMcpPolicyConfig& Config)
{
	FScopeLock Lock(&PolicyMutex());
	RuntimeConfigSlot() = Config;
	PolicySlot().Reset();
}

void FMcpToolPolicy::Rebuild()
{
	FMcpPolicyConfig Effective;
	{
		FScopeLock Lock(&PolicyMutex());
		Effective = RuntimeConfigSlot();
	}

	// Environment variables overlay the runtime config.
	Effective.bReadOnly = EnvBool(TEXT("MCP_READONLY"), Effective.bReadOnly);
	Effective.bAllowCodeExec = EnvBool(TEXT("MCP_ALLOW_CODE_EXEC"), Effective.bAllowCodeExec);
	Effective.bAllowNonTransactional = EnvBool(TEXT("MCP_ALLOW_NON_TRANSACTIONAL"), Effective.bAllowNonTransactional);
	for (const FString& Domain : ParseEnvList(TEXT("MCP_DISABLE_DOMAINS")))
	{
		Effective.DisabledDomains.Add(Domain);
	}
	for (const FString& Tool : ParseEnvList(TEXT("MCP_DISABLE_TOOLS")))
	{
		Effective.DisabledTools.Add(Tool);
	}

	TSharedRef<FMcpToolPolicy> Fresh = MakeShared<FMcpToolPolicy>();
	Fresh->Config = Effective;

	FScopeLock Lock(&PolicyMutex());
	PolicySlot() = Fresh;
}

FMcpToolPolicy::EVerdict FMcpToolPolicy::Evaluate(const FMcpCallDecl& Decl) const
{
	const FString ToolLower = Decl.Tool ? FString(Decl.Tool).ToLower() : FString();
	const FString ActionLower = Decl.Action ? FString(Decl.Action).ToLower() : FString();
	const FString DomainLower = Decl.Domain ? FString(Decl.Domain).ToLower() : ToolLower;

	if (Config.DisabledTools.Contains(ToolLower) || Config.DisabledTools.Contains(ActionLower) ||
		Config.DisabledTools.Contains(ToolLower + TEXT(".") + ActionLower))
	{
		return EVerdict::DisabledTool;
	}
	if (Config.DisabledDomains.Contains(DomainLower) || Config.DisabledDomains.Contains(ToolLower))
	{
		return EVerdict::DisabledDomain;
	}
	if (!Config.bAllowCodeExec && EnumHasAnyFlags(Decl.Flags, EMcpCallFlags::CodeExec))
	{
		return EVerdict::CodeExecution;
	}
	if (Config.bReadOnly && EnumHasAnyFlags(Decl.Flags, EMcpCallFlags::Mutating))
	{
		return EVerdict::ReadOnly;
	}
	if (!Config.bAllowNonTransactional && Decl.bMutating && !Decl.bTransactional)
	{
		return EVerdict::NonTransactional;
	}
	return EVerdict::Allowed;
}

FString FMcpToolPolicy::Describe() const
{
	FString Out = FString::Printf(TEXT("readOnly=%s allowCodeExec=%s disabledDomains=%d disabledTools=%d"),
		Config.bReadOnly ? TEXT("true") : TEXT("false"),
		Config.bAllowCodeExec ? TEXT("true") : TEXT("false"),
		Config.DisabledDomains.Num(), Config.DisabledTools.Num());
	return Out;
}

TSharedRef<FJsonObject> FMcpToolPolicy::MakeRefusalEnvelope(const FString& Tool, const FString& Action,
	EVerdict Verdict) const
{
	auto Envelope = MakeShared<FJsonObject>();
	Envelope->SetBoolField(TEXT("success"), false);
	Envelope->SetStringField(TEXT("errorCode"), TEXT("POLICY_REFUSED"));
	Envelope->SetStringField(TEXT("policyVerdict"), VerdictToString(Verdict));
	Envelope->SetStringField(TEXT("tool"), Tool);
	Envelope->SetStringField(TEXT("action"), Action);

	FString Reason;
	switch (Verdict)
	{
	case EVerdict::DisabledTool:
		Reason = FString::Printf(TEXT("%s.%s is disabled by policy (MCP_DISABLE_TOOLS)"), *Tool, *Action);
		break;
	case EVerdict::DisabledDomain:
		Reason = FString::Printf(TEXT("domain for %s.%s is disabled by policy (MCP_DISABLE_DOMAINS)"), *Tool, *Action);
		break;
	case EVerdict::CodeExecution:
		Reason = FString::Printf(TEXT("%s.%s executes code and code execution is disabled (MCP_ALLOW_CODE_EXEC=0)"), *Tool, *Action);
		break;
	case EVerdict::ReadOnly:
		Reason = FString::Printf(TEXT("%s.%s mutates editor state and the bridge is in read-only mode (MCP_READONLY=1)"), *Tool, *Action);
		break;
	case EVerdict::NonTransactional:
		Reason = FString::Printf(TEXT("%s.%s cannot run inside a transaction and non-transactional calls are disabled"), *Tool, *Action);
		break;
	default:
		break;
	}
	Envelope->SetStringField(TEXT("message"), Reason);
	return Envelope;
}
