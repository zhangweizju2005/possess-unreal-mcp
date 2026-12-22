// McpResourceRegistry.h — MCP prompts/resources providers (WS-2 transport
// surface, content registered later by WS-5 skills providers).
//
// Providers are registered once at startup; the registry fans out list/read
// calls. The built-in provider exposes `possess://guide`, a short usage guide
// for the discovery meta tools.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

struct FMcpResourceDesc
{
	FString Uri;
	FString Name;
	FString Title;
	FString Description;
	FString MimeType = TEXT("text/markdown");
	FString Text;
};

struct FMcpPromptArgument
{
	FString Name;
	FString Description;
	bool bRequired = false;
};

struct FMcpPromptDesc
{
	FString Name;
	FString Title;
	FString Description;
	TArray<FMcpPromptArgument> Arguments;
	FString Text; // rendered prompt text; placeholders {argName} substituted by GetPrompt
};

/** Provider interface implemented by skill/content modules (WS-5). */
class IMcpResourceProvider
{
public:
	virtual ~IMcpResourceProvider() = default;
	virtual void ListResources(TArray<FMcpResourceDesc>& OutResources) const {}
	virtual bool ReadResource(const FString& Uri, FMcpResourceDesc& OutResource) const { return false; }
	virtual void ListPrompts(TArray<FMcpPromptDesc>& OutPrompts) const {}
	virtual bool GetPrompt(const FString& Name, const TMap<FString, FString>& Arguments,
		FMcpPromptDesc& OutPrompt) const { return false; }
};

class MCPTOOLSCHEMA_API FMcpResourceRegistry
{
public:
	static FMcpResourceRegistry& Get();

	/** Register a provider; providers persist for process lifetime. */
	void RegisterProvider(TSharedPtr<IMcpResourceProvider> Provider);

	/** All resources across providers (first match on duplicate uri wins). */
	TArray<FMcpResourceDesc> ListResources() const;

	/** Read one resource by uri; false when unknown. */
	bool ReadResource(const FString& Uri, FMcpResourceDesc& OutResource) const;

	/** All prompts across providers. */
	TArray<FMcpPromptDesc> ListPrompts() const;

	/** Render a prompt with arguments (substitutes {arg} placeholders). */
	bool GetPrompt(const FString& Name, const TMap<FString, FString>& Arguments,
		FMcpPromptDesc& OutPrompt) const;

private:
	FMcpResourceRegistry();
	mutable FCriticalSection Mutex;
	TArray<TSharedPtr<IMcpResourceProvider>> Providers;
};
