// McpRuntimeAuditTools.h — Enginewright/UEAgent-parity runtime verification
// actions (UI interaction, widget rendering, savegames, level/text audits,
// image comparison). Registered into the existing `runtime` JsonFn family.

#pragma once

namespace McpRuntimeAuditTools
{
	/** Register runtime.* audit/interaction actions (idempotent). */
	void RegisterAll();
}
