// McpToolCatalog.h — immutable searchable snapshot of the tool/action surface.
//
// Built from FMcpCallRegistry (actions + decls) and FMcpToolRegistry (facade
// tools + categories). Rebuild on demand (Refresh) and hand out a
// thread-safe snapshot; search is token/BM25-lite over action names, tool
// names, descriptions and domains.

#pragma once

#include "CoreMinimal.h"
#include "MCP/McpCallRegistry.h"
#include "Dom/JsonObject.h"

/** One catalog entry: a registered (tool, action) decl plus its facade metadata. */
struct FMcpCatalogEntry
{
	FString Tool;
	FString Action;
	FString Category;
	FString Domain;
	FString Pack;
	FString Description;
	const FMcpCallDecl* Decl = nullptr;
	bool bCore = false;
	bool bMutating = false;
	bool bReadOnly = false;
	bool bCodeExec = false;

	/** Stable searchable text (lowercased). */
	FString SearchText;
};

class MCPTOOLSCHEMA_API FMcpToolCatalog
{
public:
	/** Current immutable snapshot. Never null after first call (may be empty). */
	static TSharedPtr<const FMcpToolCatalog> GetCurrent();

	/** Rebuild from the live registries and atomically replace the snapshot. */
	static void Refresh();

	/** nullptr when tool/action unknown (case-insensitive). */
	const FMcpCallDecl* Find(const FString& Tool, const FString& Action) const;

	/** Search entries by query tokens. Empty query returns core entries first. */
	TArray<TSharedPtr<const FMcpCatalogEntry>> Search(const FString& Query, int32 Limit = 15) const;

	/** Distinct domains (tool names) sorted. */
	TArray<FString> Domains() const;

	/** Distinct optional packs sorted (empty when none). */
	TArray<FString> Packs() const;

	/** True when the (tool, action) is marked core (always visible). */
	bool IsCore(const TCHAR* Tool, const TCHAR* Action) const;

	/** Entry lookup (case-insensitive); nullptr when unknown. */
	TSharedPtr<const FMcpCatalogEntry> FindEntry(const FString& Tool, const FString& Action) const;

	int32 NumEntries() const;
	TArray<TSharedPtr<const FMcpCatalogEntry>> Entries() const;

private:
	TMap<FString, TSharedPtr<const FMcpCatalogEntry>> ByKey;
	TArray<TSharedPtr<const FMcpCatalogEntry>> AllEntries;
	TMap<FString, int32> DomainCounts;
	TMap<FString, int32> PackCounts;
	TSet<FString> CoreKeys;

	static FString MakeKey(const FString& Tool, const FString& Action);
	void AddEntry(const TSharedPtr<const FMcpCatalogEntry>& Entry);
};
