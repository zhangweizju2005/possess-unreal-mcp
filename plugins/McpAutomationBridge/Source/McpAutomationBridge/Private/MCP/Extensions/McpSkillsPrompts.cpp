// McpSkillsPrompts.cpp — MCP prompts + resources backed by Resources/Skills.
//
// WS-5: each skill directory (Resources/Skills/<name>/SKILL.md) becomes a
// prompt (prompts/list + prompts/get) and a resource
// (possess://skills/<name>/SKILL.md and possess://skills/<name>). Parsed at
// first use (lazy, idempotent); skills are plain markdown so updating a file
// only needs an editor restart to refresh.

#include "MCP/Extensions/McpSkillsPrompts.h"
#include "MCP/McpResourceRegistry.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "Containers/Map.h"

namespace
{
	struct FMcpSkillFile
	{
		FString Name;
		FString Description;
		FString Body;       // full markdown, frontmatter stripped
		FString RawMarkdown;
	};

	FString Trim(const FString& In)
	{
		return In.TrimStartAndEnd();
	}

	void ParseFrontmatter(const FString& Raw, FString& OutName, FString& OutDescription, FString& OutBody)
	{
		OutName.Empty();
		OutDescription.Empty();
		OutBody = Raw;
		if (!Raw.StartsWith(TEXT("---")))
		{
			return;
		}
		const int32 End = Raw.Find(TEXT("---"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 3);
		if (End == INDEX_NONE)
		{
			return;
		}
		const FString Header = Raw.Mid(3, End - 3);
		OutBody = Raw.Mid(End + 3).TrimStartAndEnd();
		TArray<FString> Lines;
		Header.ParseIntoArrayLines(Lines, false);
		for (const FString& Line : Lines)
		{
			FString Key, Value;
			if (Line.Split(TEXT(":"), &Key, &Value))
			{
				Key = Trim(Key);
				Value = Trim(Value);
				if (Key.Equals(TEXT("name"), ESearchCase::IgnoreCase)) OutName = Value;
				else if (Key.Equals(TEXT("description"), ESearchCase::IgnoreCase)) OutDescription = Value;
			}
		}
	}

	FString SkillsRoot()
	{
		// <Plugin>/Resources/Skills — resolved from the plugin base dir.
		FString PluginDir;
		if (IPluginManager::Get().FindPlugin(TEXT("McpAutomationBridge")).IsValid())
		{
			PluginDir = IPluginManager::Get().FindPlugin(TEXT("McpAutomationBridge"))->GetBaseDir();
		}
		if (PluginDir.IsEmpty())
		{
			return FString();
		}
		return FPaths::Combine(PluginDir, TEXT("Resources/Skills"));
	}

	const TArray<FMcpSkillFile>& LoadSkills()
	{
		static TArray<FMcpSkillFile> Skills;
		static bool bLoaded = false;
		if (bLoaded)
		{
			return Skills;
		}
		bLoaded = true;
		const FString Root = SkillsRoot();
		if (Root.IsEmpty() || !IFileManager::Get().DirectoryExists(*Root))
		{
			return Skills;
		}
		TArray<FString> Dirs;
		IFileManager::Get().FindFiles(Dirs, *(Root / TEXT("*")), false, true);
		Dirs.Sort();
		for (const FString& Dir : Dirs)
		{
			const FString SkillDir = Root / Dir;
			const FString SkillFile = SkillDir / TEXT("SKILL.md");
			if (!IFileManager::Get().FileExists(*SkillFile))
			{
				continue;
			}
			FString Raw;
			if (!FFileHelper::LoadFileToString(Raw, *SkillFile))
			{
				continue;
			}
			FMcpSkillFile Skill;
			Skill.RawMarkdown = Raw;
			ParseFrontmatter(Raw, Skill.Name, Skill.Description, Skill.Body);
			if (Skill.Name.IsEmpty())
			{
				Skill.Name = Dir;
			}
			Skills.Add(MoveTemp(Skill));
		}
		return Skills;
	}

	class FMcpSkillsProvider final : public IMcpResourceProvider
	{
	public:
		void ListResources(TArray<FMcpResourceDesc>& OutResources) const override
		{
			for (const FMcpSkillFile& Skill : LoadSkills())
			{
				FMcpResourceDesc R;
				R.Uri = FString::Printf(TEXT("possess://skills/%s"), *Skill.Name);
				R.Name = Skill.Name;
				R.Title = Skill.Name;
				R.Description = Skill.Description;
				R.MimeType = TEXT("text/markdown");
				R.Text = Skill.RawMarkdown;
				OutResources.Add(MoveTemp(R));

				// Also expose the explicit SKILL.md URI.
				FMcpResourceDesc R2 = OutResources.Last();
				R2.Uri = FString::Printf(TEXT("possess://skills/%s/SKILL.md"), *Skill.Name);
				OutResources.Add(MoveTemp(R2));
			}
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

		void ListPrompts(TArray<FMcpPromptDesc>& OutPrompts) const override
		{
			for (const FMcpSkillFile& Skill : LoadSkills())
			{
				FMcpPromptDesc P;
				P.Name = Skill.Name;
				P.Title = Skill.Name;
				P.Description = Skill.Description;
				P.Text = Skill.Body;
				OutPrompts.Add(MoveTemp(P));
			}
		}

		bool GetPrompt(const FString& Name, const TMap<FString, FString>& Arguments,
			FMcpPromptDesc& OutPrompt) const override
		{
			for (const FMcpSkillFile& Skill : LoadSkills())
			{
				if (Skill.Name.Equals(Name, ESearchCase::IgnoreCase))
				{
					OutPrompt.Name = Skill.Name;
					OutPrompt.Title = Skill.Name;
					OutPrompt.Description = Skill.Description;
					OutPrompt.Text = Skill.Body;
					return true;
				}
			}
			return false;
		}
	};

	bool gbSkillsProviderRegistered = false;
}

namespace McpSkillsPrompts
{
	void Register()
	{
		if (gbSkillsProviderRegistered)
		{
			return;
		}
		gbSkillsProviderRegistered = true;
		FMcpResourceRegistry::Get().RegisterProvider(MakeShared<FMcpSkillsProvider>());
	}
}
