// McpRuntimeTestTypes.h — reflected test fixtures for runtime tool automation.
// UHT does not process .cpp files, so these private UCLASSes live in a header.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/SaveGame.h"
#include "McpRuntimeTestTypes.generated.h"

/** Minimal concrete USaveGame used by runtime.savegame_get/set tests. */
UCLASS()
class UMcpRuntimeTestSaveGame : public USaveGame
{
	GENERATED_BODY()

public:
	UPROPERTY()
	int32 Level = 0;

	UPROPERTY()
	FString Label;

	UPROPERTY()
	bool bCompleted = false;
};
