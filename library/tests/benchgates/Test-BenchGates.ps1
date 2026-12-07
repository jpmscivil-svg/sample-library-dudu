# WO-L2 (BenchGates): runs BenchGates from library/p1a/P1a-Check.ps1 (the function itself, taken from the script's
# syntax tree, under the script's own strict mode) on every fixture written by fixtures.py --emit, and checks the same
# output contract as test_check_budgets.py: 31 gate lines in order with the expected PASS/FAIL (each expected FAIL naming
# its field, or "input rejected"), "INPUT REJECTED: <reason>" first for a whole-file rejection, the exact summary line
# last, Exit 0 only at 31 of 31 passed, and no throw. Runs under Windows PowerShell 5.1 (as the owner) and PowerShell 7.
#   powershell -File Test-BenchGates.ps1 -Fixtures <dir from fixtures.py --emit> [-Script <P1a-Check.ps1>]
param([Parameter(Mandatory)][string]$Fixtures, [string]$Script = (Join-Path $PSScriptRoot '..\..\p1a\P1a-Check.ps1'))
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$labels = @('corpus indexed', 'sources registered', 'L-P1 start, warm (ms)', 'L-P2 filter p95 idle (ms)', 'L-P2 filter p95 while indexing (ms)',
    'L-P4 audition prefetched p95 (ms)', 'L-P4 audition not-yet-decoded p95 (ms)', 'L-P7 index bytes per file', 'L-P7 WAL+SHM after indexing (bytes)',
    'L-P7 WAL+SHM peak while indexing (bytes)', 'L-P8 UI process (MiB)', 'audition cache budget (bytes)', 'worker peak (MiB)', 'worker cap',
    'L-P12 cancel takes effect', 'L-P12 shutdown (ms)', 'L-P13 idle CPU (%)', 'L-P3 similarity p95 (ms)', 'L-P7 vector bytes per audio',
    'similarity analysis complete', 'similarity queries answered', 'L-P3 cold similarity incl. index rebuild (ms)', '50k items tagged',
    'L-P2 rule query p95, 50k tagged (ms)', 'L-P2 first page cold, background count p95 (ms)', 'background counts exact and correct',
    'rapid view changes: newest count, in order', 'L-P2 page p95 during rapid view changes (ms)', 'L-P2 page p95 while editing + indexing (ms)',
    'count exact once the data is still', 'L-P8 UI peak incl. background count (MiB)')   # BenchGates labels (observer calibration C-L2-1)

$errs = $null; $ast = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $Script).Path, [ref]$null, [ref]$errs)
if ($errs) { $errs | Out-Host; throw "P1a-Check.ps1 does not parse" }
$fn = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'BenchGates' }, $true))
if ($fn.Count -ne 1) { throw "BenchGates not found exactly once in $Script" }
. ([scriptblock]::Create($fn[0].Extent.Text))
$MiB = 1048576; $Budget = @{ ui = [int64](800 * $MiB); worker = [int64](512 * $MiB); workers = 2 }   # as the script (scale 1)

function Judge($gr, [string]$kind, [int[]]$fails, [hashtable]$fields) {
    $p = New-Object System.Collections.Generic.List[string]
    $lines = @($gr.Lines)
    $gl = @($lines | Where-Object { $_ -like 'PASS  *' -or $_ -like 'FAIL  *' })
    if ($gl.Count -ne 31) { $p.Add("$($gl.Count) gate lines, expected 31") }
    for ($i = 1; $i -le [math]::Min(31, $gl.Count); $i++) {
        $l = $gl[$i - 1]; $status = $l.Substring(0, 4); $rest = $l.Substring(6)
        if (-not $rest.StartsWith($labels[$i - 1] + ':', [StringComparison]::Ordinal)) { $p.Add("gate $i label: $rest") }
        $want = if ($fails -contains $i) { 'FAIL' } else { 'PASS' }
        if ($status -ne $want) { $p.Add("gate $i $status, expected ${want}: $l") }
        if ($want -eq 'FAIL') {
            if ($kind -eq 'rejected' -and $l -notlike '*input rejected*') { $p.Add("gate $i lacks 'input rejected'") }
            if ($fields.ContainsKey($i)) { foreach ($f in $fields[$i]) {
                if ($f -eq 'missing') { if ($l -notlike '*: missing*') { $p.Add("gate $i lacks reason 'missing': $l") } }
                elseif ($l.IndexOf("field $f", [StringComparison]::Ordinal) -lt 0) { $p.Add("gate $i does not name field ${f}: $l") } } }
        }
    }
    $summary = "31 of 31 evaluated, $($fails.Count) failed"
    if ($lines.Count -eq 0 -or $lines[-1] -cne $summary) { $p.Add("last line '$(if ($lines.Count) { $lines[-1] })', expected '$summary'") }
    if ($gr.Summary -cne $summary) { $p.Add("Summary '$($gr.Summary)'") }
    if ($kind -eq 'rejected') { if ($lines.Count -eq 0 -or -not $lines[0].StartsWith('INPUT REJECTED: ')) { $p.Add("first line is not 'INPUT REJECTED: <reason>'") } }
    elseif (@($lines | Where-Object { $_ -like 'INPUT REJECTED*' }).Count) { $p.Add('unexpected INPUT REJECTED') }
    foreach ($l in @($lines) + @([string]$gr.Verdict)) {                     # one line each: input text never adds or splits a line
        if ([regex]::IsMatch($l, '[\x00-\x1f\x7f-\x9f\u2028\u2029]')) { $p.Add("a control or line-break character inside a line: $($l.Substring(0, [math]::Min(80, $l.Length)))") }
    }
    $wantExit = if ($fails.Count -eq 0) { 0 } else { 1 }
    if ($gr.Exit -ne $wantExit) { $p.Add("Exit $($gr.Exit), expected $wantExit") }
    if (($gr.Verdict -like '*31 of 31 evaluated*') -ne $true) { $p.Add("verdict '$($gr.Verdict)' lacks 'N of 31 evaluated'") }
    return ,$p
}

$bad = 0; $n = 0; $goodRows = $null
foreach ($row in Get-Content -LiteralPath (Join-Path $Fixtures 'manifest.tsv')) {
    if (-not $row) { continue }
    $c = $row.Split("`t"); $id = $c[0]; $kind = $c[1]
    [int[]]$fails = @(); if ($c[2]) { $fails = @($c[2].Split(',') | ForEach-Object { [int]$_ }) }
    $fields = @{}; if ($c[3]) { foreach ($e in $c[3].Split(';')) { $kv = $e.Split('=', 2); $fields[[int]$kv[0]] = @($kv[1].Split('|')) } }
    $text = [IO.File]::ReadAllBytes((Join-Path $Fixtures "$id.json"))
    $n++
    $p = New-Object System.Collections.Generic.List[string]
    try { $gr = BenchGates $text; $p = Judge $gr $kind $fails $fields }
    catch { $p.Add("THROWN: $($_.Exception.Message)"); $gr = $null }
    if ($gr) {
        $rows = @(@($gr.Lines) | Where-Object { $_ -like 'PASS  *' -or $_ -like 'FAIL  *' }) + @($gr.Summary)
        if ($kind -eq 'good') { $goodRows = $rows -join "`n" }
        if ($kind -eq 'info' -and ($rows -join "`n") -cne $goodRows) { $p.Add('gate rows or summary differ from the good JSON') }
    }
    if ($p.Count) { $bad++; Write-Host ("UNEXPECTED ${id}: " + (@($p | Select-Object -First 4) -join ' | ')) }
}
# no bench.json at all ($null), and the same good JSON already parsed by ConvertFrom-Json (the old calling form)
$n++; try { $p = Judge (BenchGates $null) 'rejected' (1..31) @{} } catch { $p = @("THROWN: $($_.Exception.Message)") }
if ($p.Count) { $bad++; Write-Host ("UNEXPECTED null input: " + ($p -join ' | ')) }
$n++; try { $p = Judge (BenchGates ([IO.File]::ReadAllText((Join-Path $Fixtures 'good.json')) | ConvertFrom-Json)) 'good' @() @{} } catch { $p = @("THROWN: $($_.Exception.Message)") }
if ($p.Count) { $bad++; Write-Host ("UNEXPECTED parsed-object input: " + ($p -join ' | ')) }
Write-Host "BenchGates contract (PowerShell $($PSVersionTable.PSVersion)): $($n - $bad) of $n fixtures as expected"
if ($bad) { exit 1 } else { exit 0 }
