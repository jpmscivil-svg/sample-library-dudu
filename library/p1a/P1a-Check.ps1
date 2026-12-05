# Sample Library Dudu - P-1a automated check (owner PC). Windows PowerShell 5.1 or later. Offline: no network use.
#
#   Run P-1a check.cmd -Samples "D:\DuduTrial\SampleCopy"                    the test folder (start with a disposable copy)
#   Run P-1a check.cmd -Samples "D:\DuduTrial\SampleCopy" -CopyFrom "E:\Samples\Drums" -CopyCount 300
#                                                                            first copies 300 audio files (read-only on the source)
#   Run P-1a check.cmd -Samples "E:\Samples" -MetadataOnly                    a very large folder: sizes/times/attributes, no content hashes
#   Run P-1a check.cmd -SkipBench | -SkipGui | -Rollback
#
# What it does, in order (it stops at the first problem and says why):
#   1. verifies SampleLibraryDudu.exe against PROVENANCE.txt (SHA-256)          5. digest of the test folder BEFORE (read-only)
#   2. records the PC (Windows, CPU, RAM, disks, display scale)                 6. opens the app for your walkthrough; waits until you close it
#   3. app self-tests on synthetic files (incl. the quit sequence)              7. reopens it once to confirm your Kit draft is still there
#   4. 100k-file synthetic benchmark (~10-30 min; -SkipBench to skip)           8. diagnose + digest AFTER; any change to the test folder = STOP
#   9. writes Trial\Evidence\P1a-evidence-<time>.zip: folder paths replaced, changed files hashed; review it before sharing
# It writes ONLY inside this package folder (Trial\...). It never deletes or changes anything in your sample folders.
# -Rollback removes only the Trial\Data, Trial\Assets, Trial\Exports folders this script created (marked), nothing else.

param(
    [string]$Samples = "",
    [string]$CopyFrom = "",
    [int]$CopyCount = 300,
    [switch]$MetadataOnly,
    [switch]$SkipBench,
    [switch]$SkipGui,
    [switch]$Rollback
)

$ErrorActionPreference = 'Stop'
$Here = $PSScriptRoot
$Exe = Join-Path $Here 'SampleLibraryDudu.exe'
$Bench = Join-Path $Here 'sld_bench.exe'
$Trial = Join-Path $Here 'Trial'
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$Ev = Join-Path $Trial "Evidence\$Stamp"
$Private = Join-Path $Ev 'private-not-for-sharing'
$Marker = '.dudu-trial-created'
$script:Stop = $null
$script:Summary = New-Object System.Collections.Generic.List[string]

function Say([string]$m, [string]$c = 'Gray') { Write-Host $m -ForegroundColor $c; $script:Summary.Add($m) }
function Fail([string]$m) {
    $script:Stop = $m
    Write-Host ""
    Write-Host "==================== STOP ====================" -ForegroundColor Red
    Write-Host $m -ForegroundColor Red
    Write-Host "Do not continue the trial. Send the evidence zip (or this message) to Claude." -ForegroundColor Red
    Write-Host "==============================================" -ForegroundColor Red
    $script:Summary.Add("STOP: $m")
}
function TrialDir([string]$name) {
    $d = Join-Path $Trial $name
    if (-not (Test-Path $d)) { New-Item -ItemType Directory -Force $d | Out-Null; Set-Content -Path (Join-Path $d $Marker) -Value "created by P1a-Check.ps1 $Stamp" }
    return $d
}
function Inside([string]$a, [string]$b) {   # is path a inside (or equal to) path b
    $fa = [IO.Path]::GetFullPath($a).TrimEnd('\') + '\'; $fb = [IO.Path]::GetFullPath($b).TrimEnd('\') + '\'
    return $fa.StartsWith($fb, [StringComparison]::OrdinalIgnoreCase)
}
$script:Salt = [guid]::NewGuid().ToString('N')
function HashText([string]$t) {
    $sha = [Security.Cryptography.SHA256]::Create()
    return ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($script:Salt + $t.ToLowerInvariant()))) -replace '-', '').Substring(0, 16).ToLowerInvariant()
}
function Digest([string]$root, [bool]$content) {
    $rows = @{}
    $rootFull = [IO.Path]::GetFullPath($root).TrimEnd('\')
    foreach ($i in (Get-ChildItem -LiteralPath $rootFull -Recurse -Force -ErrorAction Stop)) {
        $rel = $i.FullName.Substring($rootFull.Length).TrimStart('\')
        if ($i.PSIsContainer) { $rows[$rel] = "dir|$($i.Attributes)|$($i.CreationTimeUtc.Ticks)"; continue }
        $h = '-'
        if ($content) { $h = (Get-FileHash -LiteralPath $i.FullName -Algorithm SHA256).Hash }
        $rows[$rel] = "file|$($i.Length)|$($i.CreationTimeUtc.Ticks)|$($i.LastWriteTimeUtc.Ticks)|$($i.Attributes)|$h"
    }
    return $rows
}
function RunExe([string[]]$argList, [string]$outFile, [int]$timeoutSec) {
    $p = Start-Process -FilePath $Exe -ArgumentList $argList -PassThru -NoNewWindow -RedirectStandardOutput $outFile -RedirectStandardError "$outFile.stderr.txt"
    $null = $p.Handle
    if (-not $p.WaitForExit($timeoutSec * 1000)) { try { $p.Kill() } catch {} ; return -999 }
    return $p.ExitCode
}
function Q([string]$s) { return '"' + $s + '"' }

# ------------------------------------------------------------------------------------------------------------ rollback
if ($Rollback) {
    foreach ($n in 'Data', 'Assets', 'Exports') {
        $d = Join-Path $Trial $n
        if ((Test-Path $d) -and (Test-Path (Join-Path $d $Marker))) { Remove-Item -LiteralPath $d -Recurse -Force; Write-Host "removed $d" }
        elseif (Test-Path $d) { Write-Host "kept $d (not created by this script)" -ForegroundColor Yellow }
    }
    Write-Host "Rollback done. Your sample folders were never written to; nothing there needs undoing."
    exit 0
}

New-Item -ItemType Directory -Force $Private | Out-Null
Set-Content (Join-Path $Private 'path-hash-salt.txt') $script:Salt
Say "Sample Library Dudu P-1a check - $Stamp" 'Cyan'

# ------------------------------------------------------------------------------------------------- 1. exe verification
$prov = Join-Path $Here 'PROVENANCE.txt'
if (-not (Test-Path $Exe) -or -not (Test-Path $prov)) { Fail "SampleLibraryDudu.exe or PROVENANCE.txt is missing from $Here" }
else {
    $want = ((Get-Content $prov | Where-Object { $_ -match '^exe_sha256:' }) -replace '^exe_sha256:\s*', '').Trim().ToUpperInvariant()
    $got = (Get-FileHash -LiteralPath $Exe -Algorithm SHA256).Hash
    Say "exe SHA-256 expected $want"
    Say "exe SHA-256 actual   $got"
    if ($want -ne $got) { Fail "The executable is not the approved one (SHA-256 differs). Do not run it." }
    else { Say "1. executable verified (matches PROVENANCE.txt)" 'Green' }
    Copy-Item $prov (Join-Path $Ev 'PROVENANCE.txt')
}

# --------------------------------------------------------------------------------------------- 2. checks on the folders
if (-not $script:Stop) {
    if ($Samples -eq '') { Fail "Give the test folder: Run P-1a check.cmd -Samples ""D:\DuduTrial\SampleCopy"" (start with a disposable copy)" }
    elseif ((Inside $Samples $Here) -or (Inside $Here $Samples)) { Fail "The test folder and this package folder must not contain each other." }
    elseif ($CopyFrom -ne '' -and ((Inside $Samples $CopyFrom) -or (Inside $CopyFrom $Samples))) { Fail "-Samples (the copy) and -CopyFrom (the original) must be separate folders." }
}
if (-not $script:Stop -and $CopyFrom -ne '') {
    if (-not (Test-Path -LiteralPath $CopyFrom)) { Fail "-CopyFrom folder not found: $CopyFrom" }
    elseif ((Test-Path -LiteralPath $Samples) -and (Get-ChildItem -LiteralPath $Samples -Force | Select-Object -First 1)) { Fail "-Samples must be a new or empty folder when -CopyFrom is used." }
    else {
        Say "copying up to $CopyCount audio files from the original (read-only) into the disposable test folder..."
        New-Item -ItemType Directory -Force $Samples | Out-Null
        $src = [IO.Path]::GetFullPath($CopyFrom).TrimEnd('\')
        $n = 0
        foreach ($f in (Get-ChildItem -LiteralPath $src -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in '.wav', '.wave', '.aif', '.aiff', '.flac' })) {
            if ($n -ge $CopyCount) { break }
            $dst = Join-Path $Samples ($f.FullName.Substring($src.Length).TrimStart('\'))
            New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
            Copy-Item -LiteralPath $f.FullName -Destination $dst
            $n++
        }
        Say "copied $n files"
    }
}
if (-not $script:Stop) {
    if (-not (Test-Path -LiteralPath $Samples)) { Fail "Test folder not found: $Samples" }
    else {
        $drive = (Get-Item -LiteralPath $Samples).PSDrive.Name
        $fs = $null; try { $fs = (Get-Volume -DriveLetter $drive -ErrorAction Stop).FileSystemType } catch { $fs = $null }
        Say "test folder volume ${drive}: $fs"
        if ($fs -and $fs -ne 'NTFS') { Fail "The test folder is on $fs. This trial supports NTFS sources only (N19 D)." }
    }
}

# ---------------------------------------------------------------------------------------------------- 3. the PC itself
if (-not $script:Stop) {
    $os = Get-CimInstance Win32_OperatingSystem; $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $envLines = @("windows: $($os.Caption) $($os.Version) build $($os.BuildNumber)",
             "cpu: $($cpu.Name) cores $($cpu.NumberOfCores) threads $($cpu.NumberOfLogicalProcessors)",
             "ram_gb: $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1))")
    try { foreach ($v in Get-Volume -ErrorAction Stop | Where-Object { $_.DriveLetter }) { $envLines += "volume $($v.DriveLetter): $($v.FileSystemType) size_gb $([math]::Round($v.Size / 1GB, 1)) free_gb $([math]::Round($v.SizeRemaining / 1GB, 1))" } } catch { $envLines += "volumes: unavailable" }
    try { $envLines += "display_scale_percent: $([math]::Round((Get-ItemProperty 'HKCU:\Control Panel\Desktop\WindowMetrics' -Name AppliedDPI -ErrorAction Stop).AppliedDPI / 96 * 100))" } catch { $envLines += "display_scale_percent: unknown" }
    try { $envLines += "defender_realtime: $((Get-MpComputerStatus -ErrorAction Stop).RealTimeProtectionEnabled)" } catch { $envLines += "defender_realtime: unknown" }
    $envLines += "package: $Here (drive $((Get-Item $Here).PSDrive.Name))"
    $envLines | Set-Content (Join-Path $Ev 'env.txt')
    Say "2. PC recorded (env.txt)" 'Green'
}

# ------------------------------------------------------------------------------------------------- 4. app self-tests
if (-not $script:Stop) {
    $st = Join-Path $Trial "Selftest-$Stamp"; New-Item -ItemType Directory -Force "$st\src", "$st\qsrc" | Out-Null
    # a 0.1 s 48 kHz mono 16-bit synthetic WAV (no owner material)
    $n = 4800; $bytes = New-Object byte[] (44 + 2 * $n)
    [Text.Encoding]::ASCII.GetBytes('RIFF').CopyTo($bytes, 0); [BitConverter]::GetBytes([int](36 + 2 * $n)).CopyTo($bytes, 4)
    [Text.Encoding]::ASCII.GetBytes('WAVEfmt ').CopyTo($bytes, 8); [BitConverter]::GetBytes([int]16).CopyTo($bytes, 16)
    [BitConverter]::GetBytes([int16]1).CopyTo($bytes, 20); [BitConverter]::GetBytes([int16]1).CopyTo($bytes, 22)
    [BitConverter]::GetBytes([int]48000).CopyTo($bytes, 24); [BitConverter]::GetBytes([int]96000).CopyTo($bytes, 28)
    [BitConverter]::GetBytes([int16]2).CopyTo($bytes, 32); [BitConverter]::GetBytes([int16]16).CopyTo($bytes, 34)
    [Text.Encoding]::ASCII.GetBytes('data').CopyTo($bytes, 36); [BitConverter]::GetBytes([int](2 * $n)).CopyTo($bytes, 40)
    for ($i = 0; $i -lt $n; $i++) { [BitConverter]::GetBytes([int16]([math]::Sin($i * 0.0577) * 12000)).CopyTo($bytes, 44 + 2 * $i) }
    [IO.File]::WriteAllBytes("$st\src\selftest-tone.wav", $bytes); [IO.File]::WriteAllBytes("$st\qsrc\selftest-tone.wav", $bytes)
    $rc = RunExe @('--selftest', (Q "$st\data"), (Q "$st\src")) (Join-Path $Ev 'selftest.json') 300
    $j = Get-Content (Join-Path $Ev 'selftest.json') -Raw -ErrorAction SilentlyContinue
    if ($rc -ne 0 -or $j -notmatch '"ok":true' -or $j -notmatch '"audition":"ok"' -or $j -notmatch '"keys":"ok"') { Fail "App self-test failed (exit $rc). See selftest.json." }
    else { Say "3a. app self-test passed (index, Discover, audition worker, keyboard flow)" 'Green' }
}
if (-not $script:Stop) {
    $rc = RunExe @('--selftest-quit', (Q "$st\qdata"), (Q "$st\qsrc")) (Join-Path $Ev 'selftest-quit.json') 120
    $j = Get-Content (Join-Path $Ev 'selftest-quit.json') -Raw -ErrorAction SilentlyContinue
    if ($rc -ne 0 -or $j -notmatch '"complete":true') { Fail "App quit self-test failed (exit $rc). See selftest-quit.json." }
    else { Say "3b. quit sequence self-test passed: $(($j | Select-String -Pattern '"ms":\d+').Matches[0].Value) total" 'Green' }
    Remove-Item -LiteralPath $st -Recurse -Force -ErrorAction SilentlyContinue
}

# ------------------------------------------------------------------------------------------------------- 5. benchmark
if (-not $script:Stop -and -not $SkipBench) {
    $bd = Join-Path $Trial "Bench-$Stamp"
    $free = 0; try { $free = (Get-PSDrive -Name (Get-Item $Here).PSDrive.Name).Free / 1GB } catch { $free = 0 }
    if (-not (Test-Path $Bench)) { Say "4. benchmark skipped: sld_bench.exe not in the package" 'Yellow' }
    elseif ($free -lt 6) { Say "4. benchmark skipped: needs ~6 GB free on the package drive (has $([math]::Round($free,1)) GB)" 'Yellow' }
    else {
        Say "4. benchmark: 100 000 synthetic files (about 10-30 minutes; uses ~2 GB temporarily)..." 'Cyan'
        New-Item -ItemType Directory -Force $bd | Out-Null
        $t0 = Get-Date
        $p = Start-Process -FilePath $Bench -ArgumentList @('--exe', (Q $Exe), '--dir', (Q $bd), '--files', '100000', '--queries', '200') -PassThru -NoNewWindow `
             -RedirectStandardOutput (Join-Path $Ev 'bench.json') -RedirectStandardError (Join-Path $Ev 'bench-log.txt')
        $null = $p.Handle
        $p.WaitForExit()
        Say "   benchmark exit $($p.ExitCode) after $([math]::Round(((Get-Date) - $t0).TotalMinutes, 1)) min (bench.json)"
        Remove-Item -LiteralPath $bd -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# --------------------------------------------------------------------------------- 6. digest BEFORE, app session, AFTER
if (-not $script:Stop -and -not $SkipGui) {
    $content = -not $MetadataOnly
    Say "5. digest of the test folder BEFORE (read-only; content hashes: $content)..." 'Cyan'
    $before = Digest $Samples $content
    Say "   $($before.Count) objects"
    $data = TrialDir 'Data'; $assets = TrialDir 'Assets'; $exports = TrialDir 'Exports'
    Write-Host ""
    Write-Host "6. The app opens now. Walkthrough (about 15 minutes) - see P1a-INSTRUCTIONS.txt, part C:" -ForegroundColor Cyan
    Write-Host "   a) Add source folder:  $Samples"
    Write-Host "   b) Set assets folder:  $assets"
    Write-Host "   c) Add export folder:  $exports"
    Write-Host "   d) Index sources, then search / filter / audition a few sounds (keyboard too), rate, tag, favourite"
    Write-Host "   e) Similar / Like a file, Health, Kit Builder: assign 4 pads, preview, Export one kit to the export folder"
    Write-Host "   f) Optional: drag the exported kit into REAPER / Sampler Dudu"
    Write-Host "   g) Close the app normally (window X). This script waits."
    $t0 = Get-Date
    $p = Start-Process -FilePath $Exe -ArgumentList @('--data', (Q $data)) -PassThru -RedirectStandardError (Join-Path $Ev 'app-session1-stderr.txt')
    $null = $p.Handle
    $p.WaitForExit()
    $mins = [math]::Round(((Get-Date) - $t0).TotalMinutes, 1)
    Say "   session 1 closed after $mins min, exit code $($p.ExitCode)"
    if ($p.ExitCode -eq 3) { Fail "The app's quit timed out (10 s watchdog, exit 3): it closed itself without finishing. See app-session1-stderr.txt; the reopen step will show what was kept." }
    elseif ($p.ExitCode -ne 0) { Fail "The app did not close normally (exit $($p.ExitCode)). See app-session1-stderr.txt." }
}
if (-not $script:Stop -and -not $SkipGui) {
    Write-Host ""
    Write-Host "7. Reopen check: the app opens again. Check that your Kit draft and your ratings/tags are still there, then close it." -ForegroundColor Cyan
    $p = Start-Process -FilePath $Exe -ArgumentList @('--data', (Q $data)) -PassThru -RedirectStandardError (Join-Path $Ev 'app-session2-stderr.txt')
    $null = $p.Handle
    $p.WaitForExit()
    $ans = Read-Host "   Were the Kit draft and your edits still there? (y/n)"
    Say "   reopen: exit code $($p.ExitCode); owner says edits kept: $ans"
    if ($p.ExitCode -ne 0) { Fail "The app did not close normally on reopen (exit $($p.ExitCode))." }
    elseif ($ans -notmatch '^[yY]') { Fail "Edits or the Kit draft were not there after reopening." }
}
if (-not $SkipGui -and $before) {
    $rc = RunExe @('--diagnose', (Q (Join-Path $Trial 'Data'))) (Join-Path $Ev 'diagnose.txt') 300
    Say "8. diagnose exit $rc (diagnose.txt)"
    Say "   digest of the test folder AFTER..." 'Cyan'
    $after = Digest $Samples (-not $MetadataOnly)
    $changed = @(); $added = @(); $removed = @()
    foreach ($k in $before.Keys) { if (-not $after.ContainsKey($k)) { $removed += $k } elseif ($after[$k] -ne $before[$k]) { $changed += $k } }
    foreach ($k in $after.Keys) { if (-not $before.ContainsKey($k)) { $added += $k } }
    $lines = @("objects_before: $($before.Count)", "objects_after: $($after.Count)", "changed: $($changed.Count)", "added: $($added.Count)", "removed: $($removed.Count)",
               "content_hashes: $(-not $MetadataOnly)", "(paths below are hashed - the private list with names stays in private-not-for-sharing)")
    $priv = @()
    foreach ($k in $changed) { $lines += "changed $(HashText $k) $($before[$k]) -> $($after[$k])"; $priv += "changed $k" }
    foreach ($k in $added) { $lines += "added $(HashText $k)"; $priv += "added $k" }
    foreach ($k in $removed) { $lines += "removed $(HashText $k)"; $priv += "removed $k" }
    $lines | Set-Content (Join-Path $Ev 'source-digest-compare.txt'); $priv | Set-Content (Join-Path $Private 'source-changes-with-names.txt')
    if ($changed.Count + $added.Count + $removed.Count -gt 0) { Fail "The test folder CHANGED during the trial ($($changed.Count) changed, $($added.Count) added, $($removed.Count) removed). Stop: see source-digest-compare.txt." }
    else { Say "9. test folder unchanged: $($before.Count) objects identical before and after" 'Green' }
}

# ----------------------------------------------------------------------------------------------------- 7. evidence zip
foreach ($f in Get-ChildItem -LiteralPath (Join-Path $Trial 'Data') -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\reports\\' }) {
    Copy-Item $f.FullName (Join-Path $Ev ("datafolder-" + $f.Name)) -ErrorAction SilentlyContinue
}
# replace your folder paths with placeholders in everything that goes into the zip (app reports may still name single files)
$redact = @()
if ($Samples -ne '' -and (Test-Path -LiteralPath $Samples)) { $redact += ,@([IO.Path]::GetFullPath($Samples).TrimEnd('\'), '<TEST-FOLDER>') }
if ($CopyFrom -ne '') { $redact += ,@([IO.Path]::GetFullPath($CopyFrom).TrimEnd('\'), '<ORIGINAL-FOLDER>') }
$redact += ,@($Here.TrimEnd('\'), '<PACKAGE>')
$redact += ,@($env:USERPROFILE, '<USERPROFILE>')
foreach ($f in Get-ChildItem -LiteralPath $Ev -File) {
    $t = [IO.File]::ReadAllText($f.FullName)
    foreach ($r in $redact) { foreach ($v in @($r[0], $r[0].Replace('\', '/'), $r[0].Replace('\', '\\'))) { $t = $t -ireplace [regex]::Escape($v), $r[1] } }
    [IO.File]::WriteAllText($f.FullName, $t)
}
$verdict = 'CLEAN'; if ($script:Stop) { $verdict = "STOP: $($script:Stop)" }
$script:Summary.Insert(0, "verdict: $verdict")
$script:Summary | Set-Content (Join-Path $Ev 'summary.txt')
$zip = Join-Path $Trial "Evidence\P1a-evidence-$Stamp.zip"
Get-ChildItem -LiteralPath $Ev -File | Compress-Archive -DestinationPath $zip -Force
Write-Host ""
if ($script:Stop) { Write-Host "RESULT: STOP - $($script:Stop)" -ForegroundColor Red } else { Write-Host "RESULT: CLEAN" -ForegroundColor Green }
Write-Host "Evidence: $zip"
Write-Host "Folder paths in it are replaced by placeholders and changed files are listed only as hashes (the named list is in $Private)."
Write-Host "App reports inside may still name individual sound files: look through the zip before you share it."
