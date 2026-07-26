# mcp_session_report.ps1 — digest the bridge's ledgers into "what's taking time".
#
# Sources (all written by the running bridge):
#   Saved/McpAutomationBridge/timing.jsonl   game-thread exec ms per dispatch (+code/err on failure)
#   Saved/McpJournal/calls-*.jsonl           transport totals: received→responded ms, bytes, session, rid
#
# The interesting decomposition per call:
#   transport total (journal ms) = queue wait + game-thread exec (ledger ms) + serialize/write
# and BETWEEN calls, within one MCP session:
#   think gap = next call's arrival (journal ts - journal ms) - this call's completion (journal ts)
# which is the LLM's think+generate+wire time — the number that dominates wall clock.
#
# Usage: pwsh scripts/mcp_session_report.ps1 [-ProjectSaved <path>] [-Last <n>]
param(
    [string]$ProjectSaved = "c:\GitHub\MacGruber_GMTKJam26\Saved",
    [int]$Last = 5   # show the N most recent MCP sessions
)

function Percentile($sorted, $p) {
    if ($sorted.Count -eq 0) { return 0 }
    $i = [Math]::Min([Math]::Floor($sorted.Count * $p), $sorted.Count - 1)
    return $sorted[$i]
}
function FmtMs($ms) {
    if ($ms -ge 60000) { return "{0:n1}min" -f ($ms / 60000) }
    if ($ms -ge 1000) { return "{0:n1}s" -f ($ms / 1000) }
    return "{0:n0}ms" -f $ms
}

# ---- load ------------------------------------------------------------------
$ledger = @()
foreach ($f in @("$ProjectSaved\McpAutomationBridge\timing.jsonl.old",
                 "$ProjectSaved\McpAutomationBridge\timing.jsonl")) {
    if (Test-Path $f) {
        $ledger += Get-Content $f | Where-Object { $_.Trim() } |
            ForEach-Object { try { $_ | ConvertFrom-Json } catch {} }
    }
}
$journal = @()
if (Test-Path "$ProjectSaved\McpJournal") {
    foreach ($f in (Get-ChildItem "$ProjectSaved\McpJournal\calls-*.jsonl" | Sort-Object Name)) {
        $journal += Get-Content $f.FullName | Where-Object { $_.Trim() } |
            ForEach-Object { try { $_ | ConvertFrom-Json } catch {} }
    }
}
$completions = @($journal | Where-Object { $_.why -eq 'handler' } |
    ForEach-Object { $_ | Add-Member -NotePropertyName tsp -NotePropertyValue ([datetime]$_.ts) -PassThru } |
    Sort-Object tsp)
$rejects = @($journal | Where-Object { $_.why -and $_.why -ne 'handler' })
$ledgerByRid = @{}
foreach ($row in $ledger) { if ($row.rid) { $ledgerByRid[$row.rid] = $row } }

if ($completions.Count -eq 0) { Write-Host "No journal completions found under $ProjectSaved."; exit 1 }

# ---- group into sessions (MCP session id; fallback bucket by 30-min gaps) --
$bySession = $completions | Group-Object { if ($_.session) { $_.session } else { 'no-session' } }
$sessions = foreach ($g in $bySession) {
    [pscustomobject]@{ Id = $g.Name; Calls = @($g.Group | Sort-Object tsp)
                       Start = ($g.Group | Measure-Object tsp -Minimum).Minimum }
}
$sessions = @($sessions | Sort-Object Start | Select-Object -Last $Last)

foreach ($s in $sessions) {
    $calls = $s.Calls
    $span = ($calls[-1].tsp - $calls[0].tsp).TotalMinutes
    Write-Host ""
    Write-Host ("=== session {0}  ({1:g}, {2} calls, span {3:n0} min)" -f `
        $s.Id.Substring(0, [Math]::Min(8, $s.Id.Length)), $calls[0].tsp.ToLocalTime(), $calls.Count, $span) -ForegroundColor Cyan

    # transport totals + exec split (needs rid join; older rows lack it)
    $totals = @($calls | ForEach-Object { $_.ms } | Sort-Object)
    $execJoined = @(); $queueEst = @()
    foreach ($c in $calls) {
        if ($c.rid -and $ledgerByRid.ContainsKey($c.rid)) {
            $exec = $ledgerByRid[$c.rid].ms
            $execJoined += $exec
            $queueEst += [Math]::Max(0, $c.ms - $exec)
        }
    }
    Write-Host ("  bridge total ms:  p50 {0}  p95 {1}  worst {2}" -f `
        (FmtMs (Percentile $totals 0.5)), (FmtMs (Percentile $totals 0.95)), (FmtMs $totals[-1]))
    if ($queueEst.Count -gt 0) {
        $qs = @($queueEst | Sort-Object)
        Write-Host ("  queue-wait est.:  p50 {0}  p95 {1}  worst {2}   (joined {3}/{4} via rid)" -f `
            (FmtMs (Percentile $qs 0.5)), (FmtMs (Percentile $qs 0.95)), (FmtMs $qs[-1]), $queueEst.Count, $calls.Count)
    }

    # think gaps: next arrival (ts - ms) minus this completion (ts)
    $gaps = @()
    for ($i = 1; $i -lt $calls.Count; $i++) {
        $arrival = $calls[$i].tsp.AddMilliseconds( - [double]$calls[$i].ms)
        $g = ($arrival - $calls[$i - 1].tsp).TotalSeconds
        if ($g -ge 0 -and $g -lt 1800) { $gaps += $g }
    }
    if ($gaps.Count -gt 0) {
        $gs = @($gaps | Sort-Object)
        $think = ($gaps | Measure-Object -Sum).Sum
        $bridge = ($totals | Measure-Object -Sum).Sum / 1000
        $pct = if (($think + $bridge) -gt 0) { 100 * $think / ($think + $bridge) } else { 0 }
        Write-Host ("  think gaps (LLM): p50 {0:n1}s  p90 {1:n1}s  active think {2:n1} min = {3:n0}% of active time" -f `
            (Percentile $gs 0.5), (Percentile $gs 0.9), ($think / 60), $pct) -ForegroundColor Yellow
        $b = @(0, 0, 0, 0, 0)
        foreach ($g in $gaps) {
            if ($g -lt 2) { $b[0]++ } elseif ($g -lt 10) { $b[1]++ } elseif ($g -lt 30) { $b[2]++ }
            elseif ($g -lt 120) { $b[3]++ } else { $b[4]++ }
        }
        Write-Host ("  gap buckets:      <2s:{0}  2-10s:{1}  10-30s:{2}  30-120s:{3}  2-30m:{4}" -f `
            $b[0], $b[1], $b[2], $b[3], $b[4])
    }

    # failures, slowest, fattest
    $fails = @($calls | Where-Object { -not $_.ok })
    if ($fails.Count -gt 0) {
        $fg = ($fails | Group-Object code | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', '
        Write-Host ("  failures:         {0}/{1} — {2}" -f $fails.Count, $calls.Count, $fg) -ForegroundColor Red
    }
    $slow = @($calls | Sort-Object { [double]$_.ms } -Descending | Select-Object -First 3)
    Write-Host ("  slowest:          " + (($slow | ForEach-Object { "$($_.tool).$($_.action) $(FmtMs $_.ms)" }) -join '; '))
    $fat = @($calls | Where-Object { $_.bytes } | Sort-Object { [double]$_.bytes } -Descending | Select-Object -First 3)
    if ($fat.Count -gt 0) {
        Write-Host ("  fattest replies:  " + (($fat | ForEach-Object { "$($_.tool).$($_.action) {0:n0}KB" -f ($_.bytes / 1KB) }) -join '; '))
    }

    # batchable streaks: same tool, arrival within 60s of previous completion
    $bestLen = 0; $bestTool = ''; $len = 1
    for ($i = 1; $i -lt $calls.Count; $i++) {
        $arrival = $calls[$i].tsp.AddMilliseconds( - [double]$calls[$i].ms)
        $gap = ($arrival - $calls[$i - 1].tsp).TotalSeconds
        if ($calls[$i].tool -eq $calls[$i - 1].tool -and $gap -lt 60) { $len++ }
        else { $len = 1 }
        if ($len -gt $bestLen) { $bestLen = $len; $bestTool = $calls[$i].tool }
    }
    $batchRows = @($ledger | Where-Object { $_.handler -like 'batch:*' }).Count
    if ($bestLen -ge 5) {
        Write-Host ("  BATCH CANDIDATE:  {0} consecutive {1} calls — pack these into system_control batch" -f `
            $bestLen, $bestTool) -ForegroundColor Magenta
    }
}
if ($rejects.Count -gt 0) {
    Write-Host ""
    $rg = ($rejects | Group-Object why | Sort-Object Count -Descending |
        ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', '
    Write-Host ("validation rejects (all time loaded): {0} — {1}" -f $rejects.Count, $rg)
}
