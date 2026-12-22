// McpToolCatalog.cpp — immutable searchable snapshot of the tool/action surface.

#include "MCP/McpToolCatalog.h"
#include "MCP/McpToolRegistry.h"
#include "MCP/McpToolDefinition.h"
#include "Misc/ScopeLock.h"

namespace
{
	FCriticalSection& CatalogMutex()
	{
		static FCriticalSection Mutex;
		return Mutex;
	}

	TSharedPtr<const FMcpToolCatalog>& SnapshotSlot()
	{
		static TSharedPtr<const FMcpToolCatalog> Snapshot;
		return Snapshot;
	}

	FString Lower(const FString& In)
	{
		return In.ToLower();
	}

	TArray<FString> Tokenize(const FString& Text)
	{
		TArray<FString> Tokens;
		FString Current;
		for (int32 i = 0; i < Text.Len(); ++i)
		{
			const TCHAR C = Text[i];
			if (FChar::IsAlnum(C))
			{
				Current.AppendChar(FChar::ToLower(C));
			}
			else if (!Current.IsEmpty())
			{
				if (Current.Len() >= 2)
				{
					Tokens.Add(Current);
				}
				Current.Empty();
			}
		}
		if (Current.Len() >= 2)
		{
			Tokens.Add(Current);
		}
		return Tokens;
	}

	// Simple stop-word set so "the" / "to" do not dominate search.
	bool IsStopWord(const FString& Token)
	{
		static const TSet<FString> Stop = {
			TEXT("the"), TEXT("and"), TEXT("for"), TEXT("with"), TEXT("from"),
			TEXT("this"), TEXT("that"), TEXT("into"), TEXT("onto"), TEXT("are"),
			TEXT("was"), TEXT("not"), TEXT("can"), TEXT("will"), TEXT("use"),
			TEXT("or"), TEXT("of"), TEXT("to"), TEXT("in"), TEXT("on"), TEXT("by"),
		};
		return Stop.Contains(Token);
	}
}

FString FMcpToolCatalog::MakeKey(const FString& Tool, const FString& Action)
{
	return Tool.ToLower() + TEXT(".") + Action.ToLower();
}

void FMcpToolCatalog::AddEntry(const TSharedPtr<const FMcpCatalogEntry>& Entry)
{
	if (!Entry.IsValid())
	{
		return;
	}
	const FString Key = MakeKey(Entry->Tool, Entry->Action);
	if (ByKey.Contains(Key))
	{
		return;
	}
	ByKey.Add(Key, Entry);
	AllEntries.Add(Entry);
	DomainCounts.FindOrAdd(Entry->Domain.IsEmpty() ? Entry->Tool : Entry->Domain)++;
	if (!Entry->Pack.IsEmpty())
	{
		PackCounts.FindOrAdd(Entry->Pack)++;
	}
	if (Entry->bCore)
	{
		CoreKeys.Add(Key);
	}
}

TSharedPtr<const FMcpToolCatalog> FMcpToolCatalog::GetCurrent()
{
	FScopeLock Lock(&CatalogMutex());
	if (!SnapshotSlot().IsValid())
	{
		Refresh();
	}
	return SnapshotSlot();
}

void FMcpToolCatalog::Refresh()
{
	TSharedRef<FMcpToolCatalog> Fresh = MakeShared<FMcpToolCatalog>();

	const FMcpCallRegistry& Calls = FMcpCallRegistry::Get();
	const FMcpToolRegistry& Tools = FMcpToolRegistry::Get();
	for (const FMcpCallDecl* Decl : Calls.GetAllDecls())
	{
		if (!Decl || !Decl->Tool || !Decl->Action)
		{
			continue;
		}
		auto Entry = MakeShared<FMcpCatalogEntry>();
		Entry->Tool = Decl->Tool;
		Entry->Action = Decl->Action;
		Entry->Decl = Decl;

		const FString ToolName(Decl->Tool);
		Entry->Category = Tools.GetToolCategory(ToolName);
		Entry->Domain = Decl->Domain ? FString(Decl->Domain) : ToolName;
		Entry->Pack = Decl->Pack ? FString(Decl->Pack) : FString();
		Entry->bCore = Decl->bCore || Entry->Category == TEXT("core");
		Entry->bMutating = Decl->bMutating;
		Entry->bReadOnly = Decl->bReadOnly;
		Entry->bCodeExec = Decl->bCodeExec;

		if (const FMcpToolDefinition* Def = Tools.FindTool(ToolName))
		{
			Entry->Description = Def->GetDescription();
		}

		Entry->SearchText = Lower(
			Entry->Tool + TEXT(" ") + Entry->Action + TEXT(" ") +
			Entry->Domain + TEXT(" ") + Entry->Category + TEXT(" ") + Entry->Description);
		Fresh->AddEntry(Entry);
	}

	FScopeLock Lock(&CatalogMutex());
	SnapshotSlot() = Fresh;
}

const FMcpCallDecl* FMcpToolCatalog::Find(const FString& Tool, const FString& Action) const
{
	const TSharedPtr<const FMcpCatalogEntry>* Found = ByKey.Find(MakeKey(Tool, Action));
	return (Found && Found->IsValid()) ? (*Found)->Decl : nullptr;
}

TSharedPtr<const FMcpCatalogEntry> FMcpToolCatalog::FindEntry(const FString& Tool, const FString& Action) const
{
	if (const TSharedPtr<const FMcpCatalogEntry>* Found = ByKey.Find(MakeKey(Tool, Action)))
	{
		return *Found;
	}
	return nullptr;
}

TArray<TSharedPtr<const FMcpCatalogEntry>> FMcpToolCatalog::Search(const FString& Query, int32 Limit) const
{
	const TArray<FString> QueryTokens = Tokenize(Query);

	if (QueryTokens.Num() == 0)
	{
		// Empty query: return core entries first, then the rest, in stable order.
		TArray<TSharedPtr<const FMcpCatalogEntry>> Out;
		for (const auto& Entry : AllEntries)
		{
			if (Entry->bCore)
			{
				Out.Add(Entry);
			}
		}
		for (const auto& Entry : AllEntries)
		{
			if (!Entry->bCore)
			{
				Out.Add(Entry);
			}
		}
		if (Limit > 0 && Out.Num() > Limit)
		{
			Out.SetNum(Limit);
		}
		return Out;
	}

	// Score: name token match (action/tool) weight 3; description/domain weight 1.
	struct FScored
	{
		TSharedPtr<const FMcpCatalogEntry> Entry;
		int32 Score = 0;
	};
	TArray<FScored> Scored;
	for (const auto& Entry : AllEntries)
	{
		const FString ActionLower = Entry->Action.ToLower();
		const FString ToolLower = Entry->Tool.ToLower();
		int32 Score = 0;
		bool bMatchAll = true;
		for (const FString& Token : QueryTokens)
		{
			if (IsStopWord(Token))
			{
				continue;
			}
			const bool bName = ActionLower.Contains(Token) || ToolLower.Contains(Token);
			const bool bBody = Entry->SearchText.Contains(Token);
			if (!bName && !bBody)
			{
				bMatchAll = false;
				break;
			}
			if (bName)
			{
				Score += ActionLower.StartsWith(Token) ? 6 : 3;
			}
			if (bBody)
			{
				Score += 1;
			}
		}
		if (!bMatchAll)
		{
			continue;
		}
		if (Score > 0 || QueryTokens.Num() == 0)
		{
			Scored.Add({Entry, Score});
		}
	}

	Scored.Sort([](const FScored& A, const FScored& B)
	{
		if (A.Score != B.Score)
		{
			return A.Score > B.Score;
		}
		if (A.Entry->Tool != B.Entry->Tool)
		{
			return A.Entry->Tool < B.Entry->Tool;
		}
		return A.Entry->Action < B.Entry->Action;
	});

	TArray<TSharedPtr<const FMcpCatalogEntry>> Out;
	const int32 MaxItems = Limit > 0 ? FMath::Min(Limit, Scored.Num()) : Scored.Num();
	Out.Reserve(MaxItems);
	for (int32 i = 0; i < MaxItems; ++i)
	{
		Out.Add(Scored[i].Entry);
	}
	return Out;
}

TArray<FString> FMcpToolCatalog::Domains() const
{
	TArray<FString> Out;
	DomainCounts.GetKeys(Out);
	Out.Sort();
	return Out;
}

TArray<FString> FMcpToolCatalog::Packs() const
{
	TArray<FString> Out;
	PackCounts.GetKeys(Out);
	Out.Sort();
	return Out;
}

bool FMcpToolCatalog::IsCore(const TCHAR* Tool, const TCHAR* Action) const
{
	if (!Tool || !Action)
	{
		return false;
	}
	return CoreKeys.Contains(MakeKey(FString(Tool), FString(Action)));
}

int32 FMcpToolCatalog::NumEntries() const
{
	return AllEntries.Num();
}

TArray<TSharedPtr<const FMcpCatalogEntry>> FMcpToolCatalog::Entries() const
{
	return AllEntries;
}
