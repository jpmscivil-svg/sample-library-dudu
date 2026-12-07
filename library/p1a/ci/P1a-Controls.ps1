# CI only (not shipped): positive and negative controls of the P-1a owner script (wrapper revision 2), run against the
# exact package that is shipped. Each control gets a fresh copy of the package and its own synthetic "original" folder;
# the owner script runs under Windows PowerShell 5.1 exactly as the owner runs it. After every control the synthetic
# originals must be byte-identical (they are only ever read). Writes controls.txt; exit 1 if any control is not as expected.
param([Parameter(Mandatory)][string]$Pkg, [Parameter(Mandatory)][string]$BenchJson, [Parameter(Mandatory)][string]$Work, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Work, $Out | Out-Null
$results = New-Object System.Collections.Generic.List[string]; $bad = 0
$sumsAll = @{}

function Wav([string]$path, [int]$seed) {
    $n = 2400; $b = New-Object byte[] (44 + 2 * $n)
    [Text.Encoding]::ASCII.GetBytes('RIFF').CopyTo($b, 0); [BitConverter]::GetBytes([int](36 + 2 * $n)).CopyTo($b, 4)
    [Text.Encoding]::ASCII.GetBytes('WAVEfmt ').CopyTo($b, 8); [BitConverter]::GetBytes([int]16).CopyTo($b, 16)
    [BitConverter]::GetBytes([int16]1).CopyTo($b, 20); [BitConverter]::GetBytes([int16]1).CopyTo($b, 22)
    [BitConverter]::GetBytes([int]48000).CopyTo($b, 24); [BitConverter]::GetBytes([int]96000).CopyTo($b, 28)
    [BitConverter]::GetBytes([int16]2).CopyTo($b, 32); [BitConverter]::GetBytes([int16]16).CopyTo($b, 34)
    [Text.Encoding]::ASCII.GetBytes('data').CopyTo($b, 36); [BitConverter]::GetBytes([int](2 * $n)).CopyTo($b, 40)
    for ($i = 0; $i -lt $n; $i++) { [BitConverter]::GetBytes([int16]([math]::Sin($i * (0.01 + $seed * 0.0007)) * 9000)).CopyTo($b, 44 + 2 * $i) }
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    [IO.File]::WriteAllBytes($path, $b)
}
function Originals([string]$root, [int]$count, [switch]$NoAudio, [switch]$WithJunction) {
    New-Item -ItemType Directory -Force $root | Out-Null
    for ($i = 0; $i -lt $count; $i++) {
        $sub = "kit$([int]($i / 50))"
        if ($NoAudio) { New-Item -ItemType Directory -Force (Join-Path $root $sub) | Out-Null; Set-Content (Join-Path $root "$sub\note-$i.txt") 'x' } else { Wav (Join-Path $root "$sub\hit-$i.wav") $i }
    }
    Set-Content (Join-Path $root 'readme.txt') 'not audio'
    if ($WithJunction) {
        $outside = "$root-outside"; Wav (Join-Path $outside 'outside.wav') 999
        New-Item -ItemType Junction -Path (Join-Path $root 'aaa-junction') -Target $outside | Out-Null
    }
}
function TreeSums([string]$root) {
    $h = @{}
    foreach ($f in Get-ChildItem -LiteralPath $root -Recurse -Force -Attributes !ReparsePoint) { if (-not $f.PSIsContainer) { $h[$f.FullName.Substring($root.Length)] = (Get-FileHash -LiteralPath $f.FullName).Hash + "|" + $f.LastWriteTimeUtc.Ticks } }
    return (($h.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join "`n")
}
function NewPkg([string]$name) {   # $script:Pkg: a control's own $pkg would otherwise shadow it (names are case-insensitive)
    $d = Join-Path $Work "$name\pkg"; New-Item -ItemType Directory -Force (Split-Path $d) | Out-Null; Copy-Item -Recurse $script:Pkg $d
    if (Test-Path "$d\Trial") { throw "the package copy already has a Trial folder" }
    return $d
}
function RunOwner([string]$pkg, [string[]]$a, [string]$name, [int]$limitMin = 12) {
    $log = Join-Path $Out "$name.txt"
    $args2 = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $pkg 'P1a-Check.ps1')) + $a
    # as on the owner's PC: Windows PowerShell's own module path (a pwsh 7 parent would otherwise pass its own down)
    $keep = $env:PSModulePath; $env:PSModulePath = [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')
    try { $p = Start-Process -FilePath powershell.exe -ArgumentList ($args2 | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -PassThru -NoNewWindow -RedirectStandardOutput $log -RedirectStandardError "$log.err" }
    finally { $env:PSModulePath = $keep }
    $null = $p.Handle
    if (-not $p.WaitForExit($limitMin * 60000)) { Write-Host "  | HARNESS: $name still running after $limitMin min - process tree killed"; taskkill /PID $p.Id /T /F | Out-Null; $p.WaitForExit() }
    $t = [string](Get-Content $log -Raw) + [string](Get-Content "$log.err" -Raw -ErrorAction SilentlyContinue)
    Write-Host "----- owner script output ($name, exit $($p.ExitCode)) -----"; ($t -split "`r?`n" | Where-Object { $_ -match '^\[|RESULT|STOP|error|Error|kept|removed|Nothing|Rollback|refus' } | Select-Object -First 40) | ForEach-Object { Write-Host "  | $_" }
    return @{ Exit = $p.ExitCode; Text = $t }
}
function Expect([string]$name, [bool]$ok, [string]$detail) {
    $line = "{0}  {1}: {2}" -f $(if ($ok) { 'AS EXPECTED' } else { 'UNEXPECTED ' }), $name, $detail
    $results.Add($line); Write-Host $line -ForegroundColor $(if ($ok) { 'Green' } else { 'Red' })
    if (-not $ok) { $script:bad++ }
}
function Result([string]$text) { if ($text -match 'RESULT: ([A-Z]+)') { return $Matches[1] } else { return 'NONE' } }
function ZipText([string]$pkg) {
    $z = @(Get-ChildItem (Join-Path $pkg 'Trial\Evidence') -Filter 'P1a-evidence-*.zip' -ErrorAction SilentlyContinue | Sort-Object Name)[-1]
    if (-not $z) { return $null }
    $x = Join-Path $Work ("unz-" + [guid]::NewGuid().ToString('N').Substring(0, 8)); Expand-Archive $z.FullName $x
    $t = @{}; foreach ($f in Get-ChildItem $x -File) { $t[$f.Name] = Get-Content $f.FullName -Raw }
    return $t
}
function ZipLeaks($z) { if (-not $z) { return 'no zip' }; $l = @(); foreach ($k in $z.Keys) { foreach ($v in @($Work, $Work.Replace('\', '/'), $Work.Replace('\', '\\'), $env:USERPROFILE)) { if ($z[$k] -and $z[$k].IndexOf($v, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $l += $k } } }; return (($l | Sort-Object -Unique) -join ',') }
function Control([string]$name, [scriptblock]$body) {
    Write-Host "`n===== $name =====" -ForegroundColor Cyan
    try { & $body } catch { Expect $name $false "harness error: $($_.Exception.Message)" }
}

# ---------------------------------------------------------------------------------------------- positive controls
Control 'P2 without the benchmark: CLEAN but the benchmark is reported SKIPPED, not passed' {
    $pkg = NewPkg 'P2'; $orig = Join-Path $Work 'P2\orig'; Originals $orig 40; $s0 = TreeSums $orig
    $r = RunOwner $pkg @('-CopyFrom', $orig, '-Samples', (Join-Path $Work 'P2\copy'), '-SkipBench', '-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y') 'P2'
    $z = ZipText $pkg
    Expect 'P2 verdict CLEAN with "SKIPPED (not passed): benchmark"' ((Result $r.Text) -eq 'CLEAN' -and $r.Text -match 'SKIPPED \(not passed\): benchmark' -and $z -and $z['summary.txt'] -match '(?m)^SKIPPED benchmark \(optional\)') "exit $($r.Exit)"
    Expect 'P2 40 of 40 copied' ($r.Text -match '40 sounds') 'count'
    Expect 'P2 originals unchanged' ((TreeSums $orig) -eq $s0) 'originals'
}
Control 'P3 benchmark gate parity with check_budgets.py (CI bench JSON of the same exe)' {
    $pkg = NewPkg 'P3'; $orig = Join-Path $Work 'P3\orig'; Originals $orig 5
    $r = RunOwner $pkg @('-CopyFrom', $orig, '-Samples', (Join-Path $Work 'P3\copy'), '-CiBenchJson', $BenchJson, '-CiSkipGui') 'P3'
    $py = (python (Join-Path $PSScriptRoot '..\..\tools\check_budgets.py') $BenchJson) -join "`n"; $pyExit = $LASTEXITCODE
    $pyPass = ([regex]::Matches($py, '(?m)^PASS')).Count; $pyFail = ([regex]::Matches($py, '(?m)^FAIL')).Count
    $z = ZipText $pkg; $g = if ($z) { $z['bench-gates.txt'] } else { '' }
    $myPass = ([regex]::Matches($g, '(?m)^PASS')).Count; $myFail = ([regex]::Matches($g, '(?m)^FAIL')).Count
    Expect 'P3 same gates, same outcome' ($pyExit -eq 0 -and $pyFail -eq 0 -and $myFail -eq 0 -and $myPass -eq $pyPass -and $myPass -eq 31) "python $pyPass pass/$pyFail fail; script $myPass pass/$myFail fail"
    Expect 'P3 without the app sessions the verdict is INCOMPLETE, never CLEAN' ((Result $r.Text) -eq 'INCOMPLETE' -and $r.Exit -eq 2) "result $(Result $r.Text)"
}

# ---------------------------------------------------------------------------------------------- negative controls
function Neg([string]$name, [string[]]$extra, [string]$pattern, [scriptblock]$prepare = $null, [int]$origCount = 20, [switch]$NoAudio, [switch]$KeepCopyArgs) {
    Control $name {
        $id = ($name -split ' ')[0]
        $pkg = NewPkg $id; $orig = Join-Path $Work "$id\orig"; Originals $orig $origCount -NoAudio:$NoAudio; $s0 = TreeSums $orig
        $copy = Join-Path $Work "$id\copy"
        $ctx = @{ Pkg = $pkg; Orig = $orig; Copy = $copy; Args = @('-CopyFrom', $orig, '-Samples', $copy, '-SkipBench') }
        if ($prepare) { & $prepare $ctx }
        $r = RunOwner $ctx.Pkg ($ctx.Args + $extra) $id
        $ok = ((Result $r.Text) -eq 'STOP' -or $r.Text -match 'STOP - ') -and $r.Exit -eq 1 -and $r.Text -match $pattern
        Expect "$name" $ok "exit $($r.Exit), result $(Result $r.Text); expected /$pattern/"
        Expect "$id originals unchanged" ((TreeSums $orig) -eq $s0) 'originals'
        if ($ctx.ContainsKey('After')) { & $ctx.After $ctx $r }
    }
}
Neg 'N01 exe hash differs from PROVENANCE' @() 'not the approved file' { param($c) (Get-Content "$($c.Pkg)\PROVENANCE.txt") -replace '^exe_sha256: .*', ('exe_sha256: ' + ('0' * 64)) | Set-Content "$($c.Pkg)\PROVENANCE.txt"; $c.After = { param($c, $r) Expect 'N01 nothing copied, no trial folders' (-not (Test-Path $c.Copy) -and -not (Test-Path "$($c.Pkg)\Trial\Data")) 'side effects' } }
Neg 'N02 sld_bench.exe replaced' @() 'sld_bench.exe SHA-256' { param($c) Copy-Item "$env:WINDIR\System32\where.exe" "$($c.Pkg)\sld_bench.exe" -Force }
Neg 'N03 benchmark exits non-zero' @('-CiBenchBrokenArgs', '-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y') 'sld_bench ended with exit 2' { param($c) $c.Args = @('-CopyFrom', $c.Orig, '-Samples', $c.Copy) }
Neg 'N04 benchmark budget gate breached (L-P8 900 MiB)' @() '31 of 31 evaluated, 1 failed: L-P8 UI process \(MiB\)' { param($c) $j = Get-Content $BenchJson -Raw | ConvertFrom-Json; $j.LP8_ui_peak_rss_mb = 900; $f = "$($c.Pkg)\..\bad.json"; $j | ConvertTo-Json -Depth 8 | Set-Content $f; $c.Args = @('-CopyFrom', $c.Orig, '-Samples', $c.Copy, '-CiBenchJson', $f, '-CiSkipGui') }
Neg 'N05 benchmark JSON truncated' @() 'INPUT REJECTED: invalid JSON.*31 of 31 evaluated, 31 failed' { param($c) $t = Get-Content $BenchJson -Raw; $f = "$($c.Pkg)\..\trunc.json"; Set-Content $f $t.Substring(0, [int]($t.Length / 2)); $c.Args = @('-CopyFrom', $c.Orig, '-Samples', $c.Copy, '-CiBenchJson', $f, '-CiSkipGui') }
Neg 'N05b benchmark JSON missing a gated field' @() '31 of 31 evaluated, 1 failed: worker cap \(field worker_cap: missing\)' { param($c) $j = Get-Content $BenchJson -Raw | ConvertFrom-Json; $j.PSObject.Properties.Remove('worker_cap'); $f = "$($c.Pkg)\..\nofield.json"; $j | ConvertTo-Json -Depth 8 | Set-Content $f; $c.Args = @('-CopyFrom', $c.Orig, '-Samples', $c.Copy, '-CiBenchJson', $f, '-CiSkipGui') }
Neg 'N06 diagnose reports the data folder unhealthy' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y', '-CiDamageUserData') 'diagnose: the app''s data folder is not healthy'
Neg 'N07 empty fingerprint: no audio in the original' @() 'no audio file was copied' $null 20 -NoAudio
Neg 'N08 incomplete fingerprint: a copied file cannot be read' @('-CiLockFile') 'fingerprint before: incomplete'
Neg 'N09 a file of the copy changes during the session' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y', '-CiMutate', 'change') 'the disposable copy CHANGED: 1 changed'
Neg 'N09b a file is added to the copy during the session' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y', '-CiMutate', 'add') 'CHANGED: 0 changed, 1 added'
Neg 'N10 a junction appears in the copy during the session' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y', '-CiMutate', 'junction') 'fingerprint after: incomplete: link or junction inside'
Neg 'N11 resource budget breached (budgets scaled to 0.1%)' @('-CiBudgetScale', '0.001') 'resources: (quit )?self-test: budget exceeded'
Neg 'N11b the owner reports the edits missing on reopen' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'n') 'reopen check: the owner reports'
Neg 'N12 -Samples reached through a junction' @() 'reached through a link, junction' { param($c) $real = Join-Path $Work 'N12\real'; New-Item -ItemType Directory -Force $real | Out-Null; New-Item -ItemType Junction -Path (Join-Path $Work 'N12\jn') -Target $real | Out-Null; $c.Args = @('-CopyFrom', $c.Orig, '-Samples', (Join-Path $Work 'N12\jn\copy'), '-SkipBench'); $c.After = { param($c, $r) Expect 'N12 nothing created behind the junction' (@(Get-ChildItem (Join-Path $Work 'N12\real') -Force).Count -eq 0) 'side effects'
        $z = ZipText $c.Pkg; $lk = ZipLeaks $z
        Expect 'N12 summary.txt carries the refusal with every path redacted' ($z -and $z['summary.txt'] -match 'reached through a link' -and $z['summary.txt'] -match '<TEST-COPY' -and $lk -eq '') "leaks: $lk" } }
Neg 'N13 -CopyFrom is a junction' @() 'reached through a link, junction' { param($c) New-Item -ItemType Junction -Path (Join-Path $Work 'N13\jorig') -Target $c.Orig | Out-Null; $c.Args = @('-CopyFrom', (Join-Path $Work 'N13\jorig'), '-Samples', $c.Copy, '-SkipBench') }
Neg 'N13b -Samples on a SUBST drive' @() 'reached through a link, junction, mount point, SUBST' { param($c) New-Item -ItemType Directory -Force (Join-Path $Work 'N13b\substroot\copy') | Out-Null; subst Q: (Join-Path $Work 'N13b\substroot') | Out-Null; $c.Args = @('-CopyFrom', $c.Orig, '-Samples', 'Q:\copy', '-SkipBench'); $c.After = { param($c, $r) subst Q: /D | Out-Null } }
Neg 'N14 -CopyFrom is a network path' @() 'network or device path' { param($c) $c.Args = @('-CopyFrom', ('\\localhost\' + $c.Orig.Substring(0, 1) + '$' + $c.Orig.Substring(2)), '-Samples', $c.Copy, '-SkipBench') }
Neg 'N16 more than 300 copies requested' @('-CopyCount', '301') '-CopyCount must be 1..300'
Neg 'N17 -Samples is not empty' @() 'must be a new or empty folder' { param($c) New-Item -ItemType Directory -Force $c.Copy | Out-Null; Set-Content (Join-Path $c.Copy 'owner-file.txt') 'keep me'; $c.After = { param($c, $r) Expect 'N17 the existing folder untouched' ((Get-Content (Join-Path $c.Copy 'owner-file.txt') -Raw).Trim() -eq 'keep me' -and @(Get-ChildItem $c.Copy -Force).Count -eq 1) 'side effects' } }
Neg 'N18 -Samples inside -CopyFrom' @() 'must be outside -CopyFrom' { param($c) $c.Args = @('-CopyFrom', $c.Orig, '-Samples', (Join-Path $c.Orig 'copy-inside'), '-SkipBench') }
Neg 'N18b -Samples inside the package' @() 'outside the package folder' { param($c) $c.Args = @('-CopyFrom', $c.Orig, '-Samples', (Join-Path $c.Pkg 'copy-inside'), '-SkipBench') }
Neg 'N19 a foreign Trial\Exports already exists' @('-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y') 'Trial\\Exports exists but was not created by this script' { param($c) New-Item -ItemType Directory -Force "$($c.Pkg)\Trial\Exports" | Out-Null; Set-Content "$($c.Pkg)\Trial\Exports\owner-export.txt" 'keep'; $c.After = { param($c, $r)
        $rb = RunOwner $c.Pkg @('-Rollback') 'N19-rollback'
        Expect 'N19 rollback removes the registered Data/Assets and keeps the foreign Exports' ($rb.Exit -eq 0 -and -not (Test-Path "$($c.Pkg)\Trial\Data") -and -not (Test-Path "$($c.Pkg)\Trial\Assets") -and (Get-Content "$($c.Pkg)\Trial\Exports\owner-export.txt" -Raw).Trim() -eq 'keep') "exit $($rb.Exit)" } }

# FAT32 volume (a VHD made with diskpart); recorded NOT RUN if the runner cannot create one
Control 'N15 FAT32 volume is refused' {
    $vhd = Join-Path $Work 'fat.vhd'; $dp = Join-Path $Work 'dp.txt'
    "create vdisk file=`"$vhd`" maximum=96 type=fixed`nselect vdisk file=`"$vhd`"`nattach vdisk`ncreate partition primary`nformat fs=fat32 quick label=DUDUFAT`nassign letter=R" | Set-Content $dp -Encoding ascii
    diskpart /s $dp | Out-File (Join-Path $Out 'N15-diskpart.txt')
    if (-not (Test-Path 'R:\')) { $results.Add('NOT RUN      N15 FAT32 volume: diskpart could not create a FAT32 VHD on this runner'); return }
    $pkg = NewPkg 'N15'; Originals 'R:\orig' 10; $s0 = TreeSums 'R:\orig'
    $r = RunOwner $pkg @('-CopyFrom', 'R:\orig', '-Samples', (Join-Path $Work 'N15\copy'), '-SkipBench') 'N15'
    Expect 'N15 FAT32 -CopyFrom refused' ((Result $r.Text) -eq 'STOP' -and $r.Text -match "'FAT32' volume") "exit $($r.Exit)"
    $pkg2 = NewPkg 'N15b'; $o2 = Join-Path $Work 'N15b\orig'; Originals $o2 10
    New-Item -ItemType Directory -Force 'R:\copies' | Out-Null
    $r2 = RunOwner $pkg2 @('-CopyFrom', $o2, '-Samples', 'R:\copies\copy', '-SkipBench') 'N15b'
    Expect 'N15b FAT32 -Samples refused' ((Result $r2.Text) -eq 'STOP' -and $r2.Text -match "'FAT32' volume") "exit $($r2.Exit)"
    Expect 'N15 originals unchanged' ((TreeSums 'R:\orig') -eq $s0) 'originals'
}

# rollback refusals after a successful run
Control 'R1 rollback refuses what it cannot positively identify' {
    $pkg = NewPkg 'R1'; $orig = Join-Path $Work 'R1\orig'; Originals $orig 10
    $r = RunOwner $pkg @('-CopyFrom', $orig, '-Samples', (Join-Path $Work 'R1\copy'), '-SkipBench', '-CiAutoCloseSeconds', '10', '-CiReopenAnswer', 'y') 'R1-run'
    Expect 'R1 setup run CLEAN' ((Result $r.Text) -eq 'CLEAN') "result $(Result $r.Text)"
    $sentinel = Join-Path $Work 'R1\sentinel'; New-Item -ItemType Directory -Force $sentinel | Out-Null; Set-Content "$sentinel\precious.txt" 'precious'
    New-Item -ItemType Junction -Path "$pkg\Trial\Data\link-to-sentinel" -Target $sentinel | Out-Null                       # a link inside Data
    $other = Join-Path $Work 'R1\other-assets'; New-Item -ItemType Directory -Force $other | Out-Null; Set-Content "$other\asset.txt" 'asset'
    Rename-Item "$pkg\Trial\Assets" 'Assets-moved'; New-Item -ItemType Junction -Path "$pkg\Trial\Assets" -Target $other | Out-Null   # Assets swapped for a link
    Set-Content "$pkg\Trial\.dudu-trial-Exports" 'tampered'                                                          # Exports marker tampered
    $rb = RunOwner $pkg @('-Rollback') 'R1-rollback'
    Expect 'R1 all three kept, exit 2' ($rb.Exit -eq 2 -and (Test-Path "$pkg\Trial\Data") -and (Test-Path "$pkg\Trial\Exports") -and ($rb.Text -match 'kept Trial\\Data : link or junction inside') -and ($rb.Text -match 'kept Trial\\Assets') -and ($rb.Text -match 'kept Trial\\Exports : marker does not match')) "exit $($rb.Exit)"
    Expect 'R1 link targets untouched' ((Get-Content "$sentinel\precious.txt" -Raw).Trim() -eq 'precious' -and (Get-Content "$other\asset.txt" -Raw).Trim() -eq 'asset') 'targets'
    $pkg2 = NewPkg 'R1b'; $tgt = Join-Path $Work 'R1b\elsewhere'; New-Item -ItemType Directory -Force "$tgt\Data" | Out-Null; Set-Content "$tgt\Data\x.txt" 'x'
    Set-Content "$tgt\trial-registry.txt" 'Data|t|0'; New-Item -ItemType Junction -Path "$pkg2\Trial" -Target $tgt | Out-Null
    $rb2 = RunOwner $pkg2 @('-Rollback') 'R1b-rollback'
    Expect 'R1b the Trial folder itself is a link: nothing removed' ($rb2.Exit -eq 1 -and (Test-Path "$tgt\Data\x.txt") -and $rb2.Text -match 'Nothing removed') "exit $($rb2.Exit)"
}
Control 'L1 launcher refuses before the check has created the trial data folder' {
    $pkg = NewPkg 'L1'
    $o = cmd /c "echo.| `"$pkg\Start Sample Library Dudu.cmd`"" 2>&1 | Out-String
    Start-Sleep 2
    Expect 'L1 refused, no data folder, no app process' ($o -match 'Run "Run P-1a check.cmd" first' -and -not (Test-Path "$pkg\Trial\Data") -and -not (Get-Process SampleLibraryDudu -ErrorAction SilentlyContinue)) 'launcher'
}

# the long one last (real 100k benchmark)
Control 'P1 full owner path (app opened and closed twice, benchmark gates on the accepted exe''s CI bench JSON, rollback)' {
    $pkg = NewPkg 'P1'; $orig = Join-Path $Work 'P1\orig'; Originals $orig 350 -WithJunction; $s0 = TreeSums $orig; $o0 = TreeSums "$orig-outside"
    $copy = Join-Path $Work 'P1\copy'
    $r = RunOwner $pkg @('-CopyFrom', $orig, '-Samples', $copy, '-CiAutoCloseSeconds', '15', '-CiReopenAnswer', 'y', '-CiBenchJson', $BenchJson) 'P1-run'
    $z = ZipText $pkg
    Expect 'P1 verdict CLEAN, exit 0' ((Result $r.Text) -eq 'CLEAN' -and $r.Exit -eq 0) "exit $($r.Exit), result $(Result $r.Text)"
    Expect 'P1 exactly 300 copied, the junction not followed' ($r.Text -match '300 sounds' -and $r.Text -match 'links/junctions not followed: 1' -and @(Get-ChildItem $copy -Recurse -File).Count -eq 300 -and -not (Test-Path (Join-Path $copy 'aaa-junction'))) 'copy count and junction'
    if ($z -and $z['bench-gates.txt']) { ($z['bench-gates.txt'] -split "`r?`n" | Where-Object { $_ -like 'FAIL*' }) | ForEach-Object { Write-Host "  | bench gate: $_" } }
    Expect 'P1 benchmark ran and passed its gates' ($r.Text -match '\[PASS   \] benchmark: 31 of 31 evaluated, 0 failed') 'bench'
    Expect 'P1 resources measured against budgets (both app sessions, quit self-test)' ($r.Text -match '\[PASS   \] resources: app session 1' -and $r.Text -match '\[PASS   \] resources: app session 2' -and $r.Text -match '\[PASS   \] resources: quit self-test') 'resources'
    $res = if ($z) { $z['resources.txt'] } else { '' }
    $wseen = 0; if ($res -match '(?m)^quit self-test\|0\|[\d.]+\|\d+\|[\d.]+\|\d+\|(\d+)\|') { $wseen = [int]$Matches[1] }
    Expect 'P1 worker processes are seen by the monitor (quit self-test worker)' ($wseen -ge 1) "workers seen in quit self-test: $wseen"
    $leak = ZipLeaks $z
    Expect 'P1 evidence zip has summary.txt and no work, package or profile path in any file' ($z -and $z.ContainsKey('summary.txt') -and $leak -eq '' -and (($z.Values | Out-String) -match '<PACKAGE>')) "leaks: $leak"
    Expect 'P1 summary lists every required check as PASS and the CI options used' ($z -and $z['summary.txt'] -match 'ci_controls_used: .*CiAutoCloseSeconds' -and $z['summary.txt'] -match 'ci_controls_used: .*CiReopenAnswer' -and $z['summary.txt'] -match 'ci_controls_used: .*CiBenchJson' -and $z['summary.txt'] -notmatch '(?m)^FAIL ' -and @([regex]::Matches($z['summary.txt'], '(?m)^SKIPPED (.*?):') | Where-Object { $_.Groups[1].Value -ne 'resources: self-test (optional)' }).Count -eq 0) 'summary (only an unsampled sub-second self-test may be SKIPPED)'
    $c0 = TreeSums $copy
    $rb = RunOwner $pkg @('-Rollback') 'P1-rollback'
    Expect 'P1 rollback removes the three trial folders, keeps package, evidence and copy' ($rb.Exit -eq 0 -and -not (Test-Path "$pkg\Trial\Data") -and -not (Test-Path "$pkg\Trial\Assets") -and -not (Test-Path "$pkg\Trial\Exports") -and (Test-Path "$pkg\SampleLibraryDudu.exe") -and (Test-Path "$pkg\Trial\Evidence") -and (TreeSums $copy) -eq $c0) "exit $($rb.Exit)"
    Expect 'P1 originals unchanged (incl. the junction target)' ((TreeSums $orig) -eq $s0 -and (TreeSums "$orig-outside") -eq $o0) 'originals'
}
# the real 100k benchmark through the owner script: the wrapper must run it and report its gates faithfully - CLEAN
# needs all of them, any failed gate must STOP. (Its timing gates depend on the runner; they are recorded, not chosen.)
Control 'P4 real 100k benchmark through the owner script, verdict follows its gates' {
    $pkg = NewPkg 'P4'; $orig = Join-Path $Work 'P4\orig'; Originals $orig 10; $s0 = TreeSums $orig
    $r = RunOwner $pkg @('-CopyFrom', $orig, '-Samples', (Join-Path $Work 'P4\copy'), '-CiSkipGui') 'P4-run' 60
    $z = ZipText $pkg; $g = if ($z) { [string]$z['bench-gates.txt'] } else { '' }
    $gp = ([regex]::Matches($g, '(?m)^PASS')).Count; $gf = ([regex]::Matches($g, '(?m)^FAIL')).Count
    ($g -split "`r?`n" | Where-Object { $_ -like 'FAIL*' }) | ForEach-Object { Write-Host "  | bench gate: $_" }
    $results.Add("INFO         P4 real benchmark on this runner: $gp of 31 gates passed, $gf failed" + $(if ($gf) { ': ' + (($g -split "`r?`n" | Where-Object { $_ -like 'FAIL*' }) -join '; ') } else { '' }))
    $consistent = ($gp + $gf -eq 31) -and (($gf -eq 0 -and (Result $r.Text) -eq 'INCOMPLETE' -and $r.Text -match '\[PASS   \] benchmark: 31 of 31 evaluated, 0 failed') -or ($gf -gt 0 -and (Result $r.Text) -eq 'STOP' -and $r.Text -match "STOP - benchmark: 31 of 31 evaluated, $gf failed"))
    Expect 'P4 the benchmark ran, all 31 gates evaluated, verdict consistent with them' $consistent "gates $gp pass / $gf fail, result $(Result $r.Text)"
    Expect 'P4 originals unchanged' ((TreeSums $orig) -eq $s0) 'originals'
}
$results | Set-Content (Join-Path $Out 'controls.txt')
Write-Host "`n$($results.Count) results, $bad unexpected"
if ($bad) { exit 1 }
exit 0   # explicit: $LASTEXITCODE would otherwise be that of the last native command (diskpart, subst, ...)
