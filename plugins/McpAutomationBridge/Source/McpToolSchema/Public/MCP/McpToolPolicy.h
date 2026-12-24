// McpToolPolicy.h — tool-level governance: read-only mode, disabled domains
// and tools, and code-execution gating.
//
// Policy is kept in the upstream schema module so both the transport (to
// refuse before dispatch) and the catalog (to annotate/filter) can consult the
// same verdict. Environment variables provide process-level control without a
// rebuild; the bridge settings populate overrides on startup (SetRuntimePolicy).

#pragma once

#include "CoreMinimal.h"
#include "MCP/McpCallRegistry.h"
#include "MCP/McpToolCatalog.h"
#include "Dom/JsonObject.h"

/** Immutable policy configuration snapshot. */
struct FMcpPolicyConfig
{
	bool bReadOnly = false;                    // refuse mutating calls
	TSet<FString> DisabledDomains;             // lowercased domain names
	TSet<FString> DisabledTools;               // lowercased "tool" or "tool.action"
	bool bAllowCodeExec = false;               // false refuses EMcpCallFlags::CodeExec (set MCP_ALLOW_CODE_EXEC=1 to opt in)
	bool bAllowNonTransactional = true;        // false refuses Mutating && !Transactional
};

class MCPTOOLSCHEMA_API FMcpToolPolicy
{
public:
	enum class EVerdict : uint8
	{
		Allowed,
		DisabledTool,
		DisabledDomain,
		CodeExecution,
		ReadOnly,
		NonTransactional,
	};

	/** Current immutable snapshot (environment-backed by default). */
	static TSharedPtr<const FMcpToolPolicy> GetCurrent();

	/** Replace the runtime policy config and rebuild the snapshot. */
	static void SetRuntimePolicy(const FMcpPolicyConfig& Config);

	/** Rebuild from environment variables (MCP_READONLY, MCP_DISABLE_DOMAINS,
	 *  MCP_DISABLE_TOOLS, MCP_ALLOW_CODE_EXEC) merged over the runtime config. */
	static void Rebuild();

	/** Evaluate a decl against the policy. */
	EVerdict Evaluate(const FMcpCallDecl& Decl) const;

	bool IsReadOnly() const { return Config.bReadOnly; }
	const FMcpPolicyConfig& GetConfig() const { return Config; }
	FString Describe() const;

	/** Refusal envelope (structuredContent-compatible) for a rejected call. */
	TSharedRef<FJsonObject> MakeRefusalEnvelope(const FString& Tool, const FString& Action,
		EVerdict Verdict) const;

	static const TCHAR* VerdictToString(EVerdict Verdict);

private:
	FMcpPolicyConfig Config;
};
