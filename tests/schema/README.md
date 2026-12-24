# Schema regression tests

Canonical entrypoint (cross-platform, no PowerShell required):

```bash
python3 tests/py/run_all.py
```

This runs the Python schema/docs/contract checks (param reconciliation, action-decl lint, silent-success lint, docs reference, contract vectors, git revision static). The legacy `.ps1` scripts remain in this directory for Windows/PowerShell compatibility but are not the primary CI/local path.

## Python checks (canonical)

```bash
python3 tests/schema/param-reconciliation-test.py
python3 tests/schema/action-decl-lint.py
python3 tests/schema/silent-success-lint.py
python3 tests/docs/docs-reference-test.py
python3 tests/contracts/run_vectors.py
python3 tests/code/test_git_revision.py
```

## schema-snapshot-test.ps1 (legacy/live)

Pins `tools/list` against the checked-in golden (`tools-schema.golden.json`). Needs a running
editor with the bridge live.

```powershell
pwsh -File tests/schema/schema-snapshot-test.ps1               # compare
pwsh -File tests/schema/schema-snapshot-test.ps1 -UpdateGolden # re-pin after a deliberate change
```

**Live-Coding trap:** tool schemas are cached at registration, so after a schema edit
applied via `live_coding_compile` the live `tools/list` still serves the OLD schema —
`-UpdateGolden` then silently re-pins the stale one (caught 2026-07-03: a param removal
"passed" until the next cold boot rebuilt the cache and the golden mismatched). Re-pin
only against a cold-booted editor running a full rebuild of the schema change.

## param-reconciliation-test.ps1 (legacy)

Offline (no editor) static check of schemas vs. handler source. Python version above is canonical.

```powershell
pwsh -File tests/schema/param-reconciliation-test.ps1                  # check
pwsh -File tests/schema/param-reconciliation-test.ps1 -UpdateAllowlist # re-pin
```

## action-decl-lint.ps1 (legacy)

Handler source vs the authored action declarations (`Private/MCP/Calls/McpCalls_*.cpp` / contract declarations;
see `docs/action-declarations.md`). Python version above is canonical.

```powershell
pwsh -File tests/schema/action-decl-lint.ps1                  # check
pwsh -File tests/schema/action-decl-lint.ps1 -UpdateAllowlist # re-pin after review
```
