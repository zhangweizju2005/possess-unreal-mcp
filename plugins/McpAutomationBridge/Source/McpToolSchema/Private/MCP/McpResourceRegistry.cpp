// McpResourceRegistry.cpp — prompts/resources provider fan-out + built-in guide.

#include "MCP/McpResourceRegistry.h"
#include "Misc/ScopeLock.h"

namespace
{
	/** Minimal built-in provider: documents the discovery flow and tool modes. */
	class FMcpBuiltinResourceProvider final : public IMcpResourceProvider
	{
	public:
		void ListResources(TArray<FMcpResourceDesc>& OutResources) const override
		{
			FMcpResourceDesc Guide;
			Guide.Uri = TEXT("possess://guide");
			Guide.Name = TEXT("guide");
			Guide.Title = TEXT("Possess MCP bridge guide");
			Guide.Description = TEXT("How to discover and call tools on this Unreal editor bridge.");
			Guide.MimeType = TEXT("text/markdown");
			Guide.Text = TEXT(
				"# Possess MCP bridge\n\n"
				"- `tools/list` returns the 22 canonical tools. Add `?tools=core` for the core set "
				"(plus discovery meta tools) or `?tools=compact` for a small listing.\n"
				"- Discovery meta tools: `find_tools` searches the action catalog, `describe_tool` "
				"shows constraints for one tool/action, `call_tool` forwards to a tool/action, and "
				"`enable_toolset` narrows or extends the session's visible domains.\n"
				"- Refusals carry `errorCode: POLICY_REFUSED` (read-only mode, disabled domains/tools, "
				"or code execution disabled).\n"
				"- `system_control.batch` runs up to 64 small calls in one request.\n");
			OutResources.Add(Guide);
		}

		bool ReadResource(const FString& Uri, FMcpResourceDesc& OutResource) const override
		{
			TArray<FMcpResourceDesc> All;
			ListResources(All);
			for (const FMcpResourceDesc& R : All)
			{
				if (R.Uri.Equals(Uri, ESearchCase::IgnoreCase))
				{
					OutResource = R;
					return true;
				}
			}
			return false;
		}
	};
}

FMcpResourceRegistry& FMcpResourceRegistry::Get()
{
	static FMcpResourceRegistry Instance;
	return Instance;
}

FMcpResourceRegistry::FMcpResourceRegistry()
{
	Providers.Add(MakeShared<FMcpBuiltinResourceProvider>());
}

void FMcpResourceRegistry::RegisterProvider(TSharedPtr<IMcpResourceProvider> Provider)
{
	if (!Provider.IsValid())
	{
		return;
	}
	FScopeLock Lock(&Mutex);
	Providers.Add(MoveTemp(Provider));
}

TArray<FMcpResourceDesc> FMcpResourceRegistry::ListResources() const
{
	TArray<FMcpResourceDesc> Out;
	TSet<FString> Seen;
	FScopeLock Lock(&Mutex);
	for (const TSharedPtr<IMcpResourceProvider>& Provider : Providers)
	{
		if (!Provider.IsValid())
		{
			continue;
		}
		TArray<FMcpResourceDesc> Local;
		Provider->ListResources(Local);
		for (FMcpResourceDesc& R : Local)
		{
			const FString Key = R.Uri.ToLower();
			if (Seen.Contains(Key))
			{
				continue;
			}
			Seen.Add(Key);
			Out.Add(MoveTemp(R));
		}
	}
	return Out;
}

bool FMcpResourceRegistry::ReadResource(const FString& Uri, FMcpResourceDesc& OutResource) const
{
	FScopeLock Lock(&Mutex);
	for (const TSharedPtr<IMcpResourceProvider>& Provider : Providers)
	{
		if (Provider.IsValid() && Provider->ReadResource(Uri, OutResource))
		{
			return true;
		}
	}
	return false;
}

TArray<FMcpPromptDesc> FMcpResourceRegistry::ListPrompts() const
{
	TArray<FMcpPromptDesc> Out;
	TSet<FString> Seen;
	FScopeLock Lock(&Mutex);
	for (const TSharedPtr<IMcpResourceProvider>& Provider : Providers)
	{
		if (!Provider.IsValid())
		{
			continue;
		}
		TArray<FMcpPromptDesc> Local;
		Provider->ListPrompts(Local);
		for (FMcpPromptDesc& P : Local)
		{
			const FString Key = P.Name.ToLower();
			if (Seen.Contains(Key))
			{
				continue;
			}
			Seen.Add(Key);
			Out.Add(MoveTemp(P));
		}
	}
	return Out;
}

bool FMcpResourceRegistry::GetPrompt(const FString& Name, const TMap<FString, FString>& Arguments,
	FMcpPromptDesc& OutPrompt) const
{
	{
		FScopeLock Lock(&Mutex);
		bool bFound = false;
		for (const TSharedPtr<IMcpResourceProvider>& Provider : Providers)
		{
			if (Provider.IsValid() && Provider->GetPrompt(Name, Arguments, OutPrompt))
			{
				bFound = true;
				break;
			}
		}
		if (!bFound)
		{
			return false;
		}
	}

	// Substitute {arg} placeholders in the prompt text.
	for (const TPair<FString, FString>& Pair : Arguments)
	{
		OutPrompt.Text.ReplaceInline(*FString::Printf(TEXT("{%s}"), *Pair.Key), *Pair.Value);
	}
	return true;
}
