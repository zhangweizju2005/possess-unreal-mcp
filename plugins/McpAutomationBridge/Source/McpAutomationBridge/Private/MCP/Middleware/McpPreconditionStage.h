// McpPreconditionStage.h — pre-dispatch precondition checks derived from
// FMcpParamDecl constraints (WS-5a): intRange, nameLike/max length,
// vectorShape, double-slash content paths, and null handling.

#pragma once

#include "CoreMinimal.h"

struct FMcpCallContext;

namespace McpPreconditionStage
{
	/** Register the middleware stage (idempotent; called by pipeline). */
	void Register();

	/** Stage entry: false = refused (response already sent). */
	bool Run(FMcpCallContext& Ctx);
}
