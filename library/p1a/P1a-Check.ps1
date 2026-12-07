# Sample Library Dudu - P-1a automated check (owner PC), wrapper revision 2. Windows PowerShell 5.1. Offline: no network use.
#
# FIRST SESSION (the only one this package allows): a disposable copy of at most 300 sounds from ONE backed-up folder
#   Run P-1a check.cmd -CopyFrom "E:\Samples\Drums" -Samples "D:\DuduTrial\SampleCopy"
#   (-Samples must be a new or empty folder; -CopyCount 1..300, default 300; -SkipBench skips the ~20 min benchmark)
#   Run P-1a check.cmd -Rollback        removes only the Trial folders this script created and can positively identify
#
# Order (it stops at the first failure, says why, and still writes the evidence zip):
#   1 verify SampleLibraryDudu.exe and sld_bench.exe against PROVENANCE.txt     7 app session 1: your walkthrough
#   2 prove the folders' real identities (no links/junctions, local NTFS only)   8 app session 2: reopen check
#   3 copy <= 300 sounds (originals only read; links in them never followed)     9 diagnose the app's data folder
#   4 fingerprint the copy BEFORE (every file hashed; empty/incomplete = STOP)   10 (you can leave now) benchmark, gated
#   5 record the PC                                                              11 fingerprint AFTER; any change = STOP
#   6 app self-tests (index/audition/keys; quit sequence)                        12 redacted evidence zip
# Memory of the app and of every worker is sampled 4 times a second in 6, 7 and 8 and compared with the budgets
# (app 800 MiB, each worker 512 MiB, at most 2 workers). Every check ends PASS, FAIL or SKIPPED in summary.txt.
#
# -Ci* options exist only for the CI control suite (they are recorded in the evidence; never use them in the trial).

param(
    [string]$Samples = "",
    [string]$CopyFrom = "",
    [int]$CopyCount = 300,
    [switch]$SkipBench,
    [switch]$Rollback,
    [switch]$CiSkipGui,
    [int]$CiAutoCloseSeconds = 0,
    [string]$CiReopenAnswer = "",
    [string]$CiBenchJson = "",
    [switch]$CiBenchBrokenArgs,
    [double]$CiBudgetScale = 1.0,
    [ValidateSet('', 'change', 'add', 'junction')][string]$CiMutate = "",
    [switch]$CiDamageUserData,
    [switch]$CiLockFile
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$Here = $PSScriptRoot.TrimEnd('\')
$Exe = Join-Path $Here 'SampleLibraryDudu.exe'
$Bench = Join-Path $Here 'sld_bench.exe'
$Trial = Join-Path $Here 'Trial'
$Registry = Join-Path $Trial 'trial-registry.txt'
function MarkerOf([string]$name) { return (Join-Path $Trial ".dudu-trial-$name") }   # beside the folder: the app refuses a data folder holding anything but its own files
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$MaxCopy = 300
$MiB = 1048576
$Budget = @{ ui = [int64](800 * $MiB * $CiBudgetScale); worker = [int64](512 * $MiB * $CiBudgetScale); workers = 2 }
$AudioExt = @('.wav', '.wave', '.aif', '.aiff', '.flac')
$CiUsed = @($PSBoundParameters.Keys | Where-Object { $_ -like 'Ci*' })

$script:Checks = New-Object System.Collections.Generic.List[object]
$script:Log = New-Object System.Collections.Generic.List[string]
$script:Stop = $null
$script:FsErr = ''
$script:Copied = 0

function Say([string]$m, [string]$c = 'Gray') { Write-Host $m -ForegroundColor $c; $script:Log.Add($m) }
function Check([string]$name, [string]$status, [string]$detail, [bool]$required = $true) {
    $script:Checks.Add([pscustomobject]@{ Name = $name; Status = $status; Detail = $detail; Required = $required })
    $col = 'Green'; if ($status -eq 'FAIL') { $col = 'Red' } elseif ($status -eq 'SKIPPED') { $col = 'Yellow' } elseif ($status -eq 'INFO') { $col = 'Gray' }
    Write-Host ("[{0,-7}] {1}: {2}" -f $status, $name, $detail) -ForegroundColor $col
    if ($status -eq 'FAIL' -and -not $script:Stop) { $script:Stop = "$name - $detail" }
}
function Stopped { return [bool]$script:Stop }

# ------------------------------------------------------------------------------------------- folder identity (Win32)
$fsSrc = @'
using System; using System.Text; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class DuduFs {
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern SafeFileHandle CreateFileW(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern uint GetFinalPathNameByHandleW(SafeFileHandle h, StringBuilder b, uint n, uint f);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool GetVolumeInformationByHandleW(SafeFileHandle h, StringBuilder vn, uint vns, out uint serial, out uint maxc, out uint flags, StringBuilder fs, uint fss);
  [StructLayout(LayoutKind.Sequential)]
  struct BHFI { public uint attr, c1, c2, a1, a2, w1, w2, vol, sizeHi, sizeLo, links, idxHi, idxLo; }
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool GetFileInformationByHandle(SafeFileHandle h, out BHFI i);
  // "final path|filesystem|volume serial-file index" of an existing file or folder (links followed by the OS), or throws
  public static string Identity(string path) {
    using (SafeFileHandle h = CreateFileW(path, 0x80, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
      if (h.IsInvalid) throw new Exception("cannot open (error " + Marshal.GetLastWin32Error() + ")");
      StringBuilder b = new StringBuilder(32768);
      if (GetFinalPathNameByHandleW(h, b, 32768, 0) == 0) throw new Exception("no final path (error " + Marshal.GetLastWin32Error() + ")");
      StringBuilder fs = new StringBuilder(64), vn = new StringBuilder(264); uint serial, maxc, flags;
      if (!GetVolumeInformationByHandleW(h, vn, 264, out serial, out maxc, out flags, fs, 64)) throw new Exception("no volume information (error " + Marshal.GetLastWin32Error() + ")");
      BHFI i; if (!GetFileInformationByHandle(h, out i)) throw new Exception("no file id (error " + Marshal.GetLastWin32Error() + ")");
      return b.ToString() + "|" + fs.ToString() + "|" + serial.ToString("X8") + "-" + i.idxHi.ToString("X8") + i.idxLo.ToString("X8");
    }
  }
  // CI controls only: what the window X does - WM_CLOSE to the process's top-level window titled exactly <title>
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static int CloseWindowTitled(int pid, string title) {
    int n = 0;
    EnumWindows(delegate (IntPtr h, IntPtr l) {
      uint p; GetWindowThreadProcessId(h, out p);
      if (p == (uint)pid) { StringBuilder t = new StringBuilder(256); GetWindowTextW(h, t, 256); if (t.ToString() == title) { PostMessageW(h, 0x0010, IntPtr.Zero, IntPtr.Zero); n++; } }
      return true; }, IntPtr.Zero);
    return n;
  }
}
'@
$script:FsOk = $true
try { Add-Type -TypeDefinition $fsSrc -ErrorAction Stop } catch { $script:FsOk = $false; $script:FsErr = $_.Exception.Message }

function Lexical([string]$p) { return [IO.Path]::GetFullPath($p).TrimEnd('\') }
# Proves a folder's identity: its real (final) path must be the path given - no junction, symbolic link, mount point,
# SUBST drive or short name anywhere in it - on a local fixed/removable drive formatted NTFS, and not a drive root.
function Ident([string]$p, [string]$what) {
    if (-not $script:FsOk) { return @{ Err = "$what : folder identities cannot be checked on this PC ($($script:FsErr))" } }
    if ($p -like '\\*') { return @{ Err = "$what is a network or device path ($p); only local NTFS folders are allowed" } }
    $lex = Lexical $p
    if ($lex.Length -le 2) { return @{ Err = "$what is a whole drive ($lex\); choose a folder" } }
    if (-not (Test-Path -LiteralPath $lex -PathType Container)) { return @{ Err = "$what not found or not a folder: $lex" } }
    try { $parts = [DuduFs]::Identity($lex).Split('|') } catch { return @{ Err = "$what : identity not provable: $($_.Exception.Message)" } }
    $final = $parts[0]
    if ($final.StartsWith('\\?\UNC\')) { return @{ Err = "$what resolves to a network share" } }
    if ($final.StartsWith('\\?\')) { $final = $final.Substring(4) }
    $final = $final.TrimEnd('\')
    if ($final -ine $lex) { return @{ Err = "$what is reached through a link, junction, mount point, SUBST drive or short name ($lex is not its real path); give the real folder path" } }
    $dt = [string](New-Object IO.DriveInfo ($final.Substring(0, 1))).DriveType
    if ($dt -ne 'Fixed' -and $dt -ne 'Removable') { return @{ Err = "$what is on a $dt drive; only local fixed or removable drives are allowed" } }
    if ($parts[1] -ne 'NTFS') { return @{ Err = "$what is on a '$($parts[1])' volume; this trial supports NTFS only (N19 D)" } }
    if ((Get-Item -LiteralPath $lex -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { return @{ Err = "$what is itself a link or junction" } }
    return @{ Path = $final; Id = $parts[2]; Fs = $parts[1]; Err = $null }
}
function Inside([string]$a, [string]$b) { return ($a.TrimEnd('\') + '\').StartsWith($b.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase) }

# Whole tree of a folder without following anything: the entries, or throws on a link/junction or any error
function Walk([string]$root) {
    $out = New-Object System.Collections.Generic.List[object]
    $stack = New-Object System.Collections.Generic.Stack[string]; $stack.Push($root)
    while ($stack.Count -gt 0) {
        $d = $stack.Pop()
        foreach ($e in (New-Object IO.DirectoryInfo $d).EnumerateFileSystemInfos('*', [IO.SearchOption]::TopDirectoryOnly)) {
            if ($e.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "link or junction inside the folder: $($e.FullName)" }
            $out.Add($e)
            if ($e.Attributes -band [IO.FileAttributes]::Directory) { $stack.Push($e.FullName) }
        }
    }
    return , $out
}
function Fingerprint([string]$root) {
    $rows = @{}; $files = 0; $bytes = [int64]0
    foreach ($e in (Walk $root)) {
        $rel = $e.FullName.Substring($root.Length).TrimStart('\')
        $e.Refresh()   # metadata from the object itself: a directory listing can show NTFS's lazily updated copy
        if ($e.Attributes -band [IO.FileAttributes]::Directory) { $rows[$rel] = "dir|$([int]$e.Attributes)|$($e.CreationTimeUtc.Ticks)"; continue }   # content changes show as added/removed entries
        $sha = [Security.Cryptography.SHA256]::Create()
        $fs = [IO.File]::Open($e.FullName, 'Open', 'Read', 'ReadWrite')
        try { $h = ([BitConverter]::ToString($sha.ComputeHash($fs)) -replace '-', '') } finally { $fs.Dispose() }
        $rows[$rel] = "file|$($e.Length)|$($e.CreationTimeUtc.Ticks)|$($e.LastWriteTimeUtc.Ticks)|$([int]$e.Attributes)|$h"
        $files++; $bytes += $e.Length
    }
    return @{ Rows = $rows; Files = $files; Bytes = $bytes }
}
# Deletes a folder this run created (or rollback positively identified); refuses if anything inside is a link/junction
function SafeDelete([string]$dir) {
    $null = Walk $dir
    Remove-Item -LiteralPath $dir -Recurse -Force
}
$script:Salt = [guid]::NewGuid().ToString('N')
function HashText([string]$t) {
    $sha = [Security.Cryptography.SHA256]::Create()
    return ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($script:Salt + $t.ToLowerInvariant()))) -replace '-', '').Substring(0, 16).ToLowerInvariant()
}
function Sha256File([string]$path) {
    $sha = [Security.Cryptography.SHA256]::Create(); $fs = [IO.File]::Open($path, 'Open', 'Read', 'Read')
    try { return ([BitConverter]::ToString($sha.ComputeHash($fs)) -replace '-', '') } finally { $fs.Dispose() }
}
function Q([string]$s) { return '"' + $s + '"' }
function MiBs([int64]$b) { return [math]::Round($b / $MiB, 1) }

# Runs the app (or bench) and samples the peak memory of it and of its worker processes once a second
function RunMonitored([string]$file, [string[]]$argList, [string]$stdout, [string]$stderr, [int]$timeoutSec, [string]$label, [int]$autoClose = 0, [scriptblock]$onFirstSample = $null) {
    $sp = @{ FilePath = $file; ArgumentList = $argList; PassThru = $true; RedirectStandardError = $stderr }
    if ($stdout) { $sp.RedirectStandardOutput = $stdout; $sp.NoNewWindow = $true }
    $p = Start-Process @sp
    $null = $p.Handle
    $r = [pscustomobject]@{ WmiErrors = 0; Label = $label; Exit = $null; Seconds = 0; UiPeak = [int64]0; WorkerPeak = [int64]0; WorkersMax = 0; WorkersSeen = 0; Samples = 0; TimedOut = $false; CloseSent = $false; CloseSentAt = $null }
    $seen = @{}; $t0 = Get-Date; $closeAt = $null; if ($autoClose -gt 0) { $closeAt = $t0.AddSeconds($autoClose) }
    $first = $true
    while (-not $p.WaitForExit(250)) {
        $r.Samples++
        try { $p.Refresh(); if ($p.PeakWorkingSet64 -gt $r.UiPeak) { $r.UiPeak = $p.PeakWorkingSet64 } } catch {}
        $kids = @(); try { $kids = @(([wmisearcher]"SELECT ProcessId, Name, PeakWorkingSetSize FROM Win32_Process WHERE ParentProcessId = $($p.Id)").Get() | Where-Object { $_.Name -ieq 'SampleLibraryDudu.exe' }) } catch { $r.WmiErrors++ }
        if ($kids.Count -gt $r.WorkersMax) { $r.WorkersMax = $kids.Count }
        foreach ($k in $kids) { $seen[[string]$k.ProcessId] = 1; $pk = [int64]$k.PeakWorkingSetSize * 1024; if ($pk -gt $r.WorkerPeak) { $r.WorkerPeak = $pk } }
        if ($first -and $onFirstSample) { & $onFirstSample }
        $first = $false
        if ($closeAt -and (Get-Date) -gt $closeAt) {
            $p.Refresh()
            if (-not $r.CloseSent -and [DuduFs]::CloseWindowTitled($p.Id, 'Sample Library Dudu') -gt 0) { $r.CloseSent = $true; $r.CloseSentAt = Get-Date }
            if ((-not $r.CloseSent -and (Get-Date) -gt $closeAt.AddSeconds(60)) -or ($r.CloseSent -and (Get-Date) -gt $r.CloseSentAt.AddSeconds(60))) {
                $r.TimedOut = $true; try { $p.Kill() } catch {}; break                     # CI: no window, or the close was not honoured
            }
        }
        if (((Get-Date) - $t0).TotalSeconds -gt $timeoutSec) { $r.TimedOut = $true; try { $p.Kill() } catch {}; break }
    }
    $p.WaitForExit()
    $r.Exit = $p.ExitCode; $r.Seconds = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1); $r.WorkersSeen = $seen.Count
    $script:Resources.Add($r)
    return $r
}
function ResourceCheck($r) {
    $d = "app peak $(MiBs $r.UiPeak) MiB (budget $(MiBs $Budget.ui)); workers: max $($r.WorkersMax) at once (budget $($Budget.workers)), $($r.WorkersSeen) seen, peak $(MiBs $r.WorkerPeak) MiB (budget $(MiBs $Budget.worker)); $($r.Samples) samples at 0.25 s"
    if ($r.Samples -eq 0) { Check "resources: $($r.Label)" 'SKIPPED' "ended within 0.25 s, nothing sampled (not passed); $d" $false; return }
    if ($r.WmiErrors -gt 0) { Check "resources: $($r.Label)" 'FAIL' "worker processes could not be listed in $($r.WmiErrors) of $($r.Samples) samples; $d"; return }
    $bad = @()
    if ($r.UiPeak -gt $Budget.ui) { $bad += 'app memory' }
    if ($r.WorkerPeak -gt $Budget.worker) { $bad += 'worker memory' }
    if ($r.WorkersMax -gt $Budget.workers) { $bad += 'worker count' }
    if ($bad.Count) { Check "resources: $($r.Label)" 'FAIL' ("budget exceeded (" + ($bad -join ', ') + "): $d") } else { Check "resources: $($r.Label)" 'PASS' $d }
}

# bench gates: the gates of library/tools/check_budgets.py (owner PCs have no Python). WO-L2 (PC05 v3 section 9.2): ALL 31 gates
# on every input. A field a gate reads that is missing, null, of the wrong JSON type, or a non-finite token (NaN,
# Infinity, -Infinity) is that gate's FAIL with the field and the reason - never a skip and never a throw. The JSON is
# read by the small parser below (not ConvertFrom-Json), so Windows PowerShell 5.1 and PowerShell 7 read the same
# types and a non-finite token is attributed to its field. Input: the bench JSON text ($null = no file; an object
# already parsed by ConvertFrom-Json is accepted too). Returns Lines (["INPUT REJECTED: <reason>"], 31 gate lines,
# "N of 31 evaluated, F failed"), Bad, Evaluated, Summary, Verdict, Exit (0 only at 31 of 31 evaluated and passed).
function BenchGates($b) {
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $mib = 1048576; $uiB = [int64](800 * $mib); $wkB = [int64](512 * $mib)
    $bv = Get-Variable -Name Budget -ValueOnly -ErrorAction SilentlyContinue
    if ($bv -is [hashtable] -and $bv.ContainsKey('ui') -and $bv.ContainsKey('worker')) { $uiB = [int64]$bv.ui; $wkB = [int64]$bv.worker }
    $script:bgTxt = ''; $script:bgPos = 0
    try { Add-Type -AssemblyName System.Numerics -ErrorAction Stop } catch {}   # BigInteger (Windows PowerShell 5.1); built in on PowerShell 7
    function BgFail([string]$m) { throw (New-Object System.FormatException $m) }
    function BgWs { while ($script:bgPos -lt $script:bgTxt.Length -and " `t`r`n".IndexOf($script:bgTxt[$script:bgPos]) -ge 0) { $script:bgPos++ } }
    # The JSON reader is iterative (an explicit stack, no recursion), so nesting depth never rejects a file: a deeply
    # nested INFO-only value can not change any gate (WO-L2 rule 1(iv)); the bound is the file size, as in Python.
    function BgScalar {
        $t = $script:bgTxt; $i = $script:bgPos
        if ($i -ge $t.Length) { BgFail "unexpected end at character $i" }
        $c = $t[$i]
        if ($c -eq '"') { return (BgStr) }
        foreach ($lit in @(@('true', $true), @('false', $false), @('null', $null), @('NaN', 'NaN'), @('Infinity', 'Infinity'), @('-Infinity', '-Infinity'))) {
            if ([string]::CompareOrdinal($t, $i, $lit[0], 0, $lit[0].Length) -eq 0) {
                $script:bgPos = $i + $lit[0].Length
                if ($lit[0] -in @('NaN', 'Infinity', '-Infinity')) { return [Tuple]::Create('nonfinite', [string]$lit[1]) }
                return $lit[1]
            }
        }
        $m = ([regex]'\G-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?').Match($t, $i)
        if (-not $m.Success -or $m.Length -eq 0) { BgFail "unexpected character at $i" }
        $script:bgPos = $i + $m.Length
        $s = $m.Value
        if (-not $m.Groups[2].Success -and -not $m.Groups[3].Success) {       # an integer literal (Appendix G type I)
            $l = [long]0; if ([long]::TryParse($s, [Globalization.NumberStyles]::AllowLeadingSign, $inv, [ref]$l)) { return $l }
            $d = [decimal]0; if ([decimal]::TryParse($s, [Globalization.NumberStyles]::AllowLeadingSign, $inv, [ref]$d)) { return $d }
            return [System.Numerics.BigInteger]::Parse($s, [Globalization.NumberStyles]::AllowLeadingSign, $inv)   # beyond decimal: still an exact integer
        }
        $x = [double]0
        $okParse = $true; try { $x = [double]::Parse($s, [Globalization.NumberStyles]::Float, $inv) } catch { $okParse = $false }   # .NET Framework: overflow throws
        if (-not $okParse -or [double]::IsInfinity($x)) {                       # .NET Core: overflow gives +/-Infinity; never a finite number
            if ($s.StartsWith('-')) { return [Tuple]::Create('nonfinite', '-Infinity') } else { return [Tuple]::Create('nonfinite', 'Infinity') }
        }
        return $x
    }
    function BgKey($t) {
        BgWs
        if ($script:bgPos -ge $t.Length -or $t[$script:bgPos] -ne '"') { BgFail "expected a key at character $($script:bgPos)" }
        $k = BgStr; BgWs
        if ($script:bgPos -ge $t.Length -or $t[$script:bgPos] -ne ':') { BgFail "expected ':' at character $($script:bgPos)" }
        $script:bgPos++
        return $k
    }
    function BgParse {
        $t = $script:bgTxt
        $stack = New-Object System.Collections.Generic.Stack[object]
        while ($true) {
            BgWs
            if ($script:bgPos -ge $t.Length) { BgFail "unexpected end at character $($script:bgPos)" }
            $c = $t[$script:bgPos]; $v = $null; $done = $true
            if ($c -eq '{') {
                $o = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)
                $script:bgPos++; BgWs
                if ($script:bgPos -lt $t.Length -and $t[$script:bgPos] -eq '}') { $script:bgPos++; $v = $o }
                else { $stack.Push(@{ Obj = $true; C = $o; K = (BgKey $t) }); $done = $false }
            }
            elseif ($c -eq '[') {
                $a = New-Object System.Collections.Generic.List[object]
                $script:bgPos++; BgWs
                if ($script:bgPos -lt $t.Length -and $t[$script:bgPos] -eq ']') { $script:bgPos++; $v = $a.ToArray() }
                else { $stack.Push(@{ Obj = $false; C = $a; K = $null }); $done = $false }
            }
            else { $v = BgScalar }
            if (-not $done) { continue }
            while ($true) {                                                     # hand the finished value to its container
                if ($stack.Count -eq 0) { return ,$v }
                $f = $stack.Peek()
                if ($f.Obj) { $f.C[$f.K] = $v } else { $f.C.Add($v) }          # a repeated key: the last one counts (as Python)
                BgWs
                if ($script:bgPos -lt $t.Length -and $t[$script:bgPos] -eq ',') {
                    $script:bgPos++
                    if ($f.Obj) { $f.K = BgKey $t }
                    break
                }
                $close = if ($f.Obj) { '}' } else { ']' }
                if ($script:bgPos -lt $t.Length -and $t[$script:bgPos] -eq $close) {
                    $script:bgPos++; [void]$stack.Pop()
                    if ($f.Obj) { $v = $f.C } else { $v = $f.C.ToArray() }
                    continue
                }
                BgFail "expected ',' or '$close' at character $($script:bgPos)"
            }
        }
    }
    function BgStr {
        $t = $script:bgTxt; $i = $script:bgPos + 1; $sb = New-Object System.Text.StringBuilder
        while ($true) {
            if ($i -ge $t.Length) { BgFail 'unterminated string' }
            $c = $t[$i]
            if ($c -eq '"') { $script:bgPos = $i + 1; return $sb.ToString() }
            if ([int]$c -lt 0x20) { BgFail "control character in a string at character $i" }
            if ($c -eq '\') {
                if ($i + 1 -ge $t.Length) { BgFail 'unterminated string' }
                $e = $t[$i + 1]
                switch -CaseSensitive ([string]$e) {
                    '"' { [void]$sb.Append('"') } '\' { [void]$sb.Append('\') } '/' { [void]$sb.Append('/') }
                    'b' { [void]$sb.Append([char]8) } 'f' { [void]$sb.Append([char]12) } 'n' { [void]$sb.Append([char]10) }
                    'r' { [void]$sb.Append([char]13) } 't' { [void]$sb.Append([char]9) }
                    'u' { if ($i + 6 -gt $t.Length -or $t.Substring($i + 2, 4) -notmatch '^[0-9a-fA-F]{4}$') { BgFail "bad \u escape at character $i" }
                          [void]$sb.Append([char][Convert]::ToInt32($t.Substring($i + 2, 4), 16)); $i += 4 }
                    default { BgFail "bad escape at character $i" }
                }
                $i += 2; continue
            }
            [void]$sb.Append($c); $i++
        }
    }
    function BgFromObject($v) {                                                  # an object from ConvertFrom-Json
        if ($null -eq $v) { return $null }
        if ($v -is [string] -or $v -is [bool]) { return $v }
        if ($v -is [int] -or $v -is [long] -or $v -is [int16] -or $v -is [byte]) { return [long]$v }
        if ($v -is [double] -or $v -is [single] -or $v -is [decimal]) {
            $d = [double]$v
            if ([double]::IsNaN($d)) { return [Tuple]::Create('nonfinite', 'NaN') }
            if ([double]::IsInfinity($d)) { if ($d -lt 0) { return [Tuple]::Create('nonfinite', '-Infinity') } else { return [Tuple]::Create('nonfinite', 'Infinity') } }
            return $d
        }
        if ($v -is [System.Collections.IDictionary]) {
            $o = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)
            foreach ($k in @($v.Keys)) { $o[[string]$k] = BgFromObject $v[$k] }
            return ,$o
        }
        if ($v -is [System.Management.Automation.PSCustomObject]) {
            $o = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)
            foreach ($p in $v.PSObject.Properties) { $o[$p.Name] = BgFromObject $p.Value }
            return ,$o
        }
        if ($v -is [System.Collections.IEnumerable]) { $a = @(); foreach ($x in $v) { $a += ,(BgFromObject $x) }; return ,$a }
        return [string]$v
    }
    function BgKind($v) {
        if ($null -eq $v) { return 'null' }
        if ($v -is [Tuple[string, string]]) { return "non-finite $($v.Item2)" }
        if ($v -is [bool]) { return 'boolean' }
        if (BgIsInt $v) { return 'integer' }
        if ($v -is [double]) { return 'number' }
        if ($v -is [string]) { return 'string' }
        if ($v -is [System.Collections.IDictionary]) { return 'object' }
        if ($v -is [array]) { return 'array' }
        return $v.GetType().Name
    }
    function BgIsInt($v) { return ($v -is [long] -or $v -is [decimal] -or $v -is [System.Numerics.BigInteger]) }
    function BgIsNum($v) { return ($v -is [double] -or (BgIsInt $v)) }
    function BgOne([string]$s) {                                                # one printed line: input text never ends or splits it
        return [regex]::Replace($s, '[\x00-\x1f\x7f-\x9f\u2028\u2029]', { param($m) '\u{0:x4}' -f [int][char]$m.Value })
    }
    function IEq($a, $b) { return ([System.Numerics.BigInteger]$a).Equals([System.Numerics.BigInteger]$b) }   # two valid integers, exactly
    function ILe($a, $b) { return ([System.Numerics.BigInteger]$a).CompareTo([System.Numerics.BigInteger]$b) -le 0 }
    # Appendix G v1.4 types: N number (finite, not a boolean), I integer literal, B boolean, S string; '' = valid
    function BgWhy([bool]$has, $v, [string]$ty) {
        if (-not $has) { return 'missing' }
        if ($null -eq $v) { return 'null' }
        if ($v -is [Tuple[string, string]]) { return "non-finite value $($v.Item2)" }
        switch ($ty) {
            'N' { if (BgIsNum $v) { return '' } else { return "wrong type: $(BgKind $v) (expected a number)" } }
            'I' { if (BgIsInt $v) { return '' } else { return "wrong type: $(BgKind $v) (expected an integer)" } }
            'B' { if ($v -is [bool]) { return '' } else { return "wrong type: $(BgKind $v) (expected true or false)" } }
            'S' { if ($v -is [string]) { return '' } else { return "wrong type: $(BgKind $v) (expected a string)" } }
        }
        return "unknown type $ty"
    }
    function BgFmt($v) {
        if ($null -eq $v) { return 'null' }
        if ($v -is [double]) { return $v.ToString('R', $inv) }
        if ($v -is [bool]) { if ($v) { return 'True' } else { return 'False' } }
        if (BgIsInt $v) { return $v.ToString($inv) }
        return [string]$v
    }
    $script:bgJ = $null; $script:bgP = $null
    function F([string]$k, [string]$ty) {                                       # a field; problems are collected, $null if invalid
        $has = $script:bgJ.ContainsKey($k); $v = $null; if ($has) { $v = $script:bgJ[$k] }
        $w = BgWhy $has $v $ty
        if ($w) { $script:bgP.Add("field ${k}: $w"); return $null }
        return $v
    }
    function D([string]$k) {                                                    # a p95/n object: p95 (N) and n (I) both required
        $has = $script:bgJ.ContainsKey($k); $v = $null; if ($has) { $v = $script:bgJ[$k] }
        if (-not ($v -is [System.Collections.IDictionary])) {
            $w = BgWhy $has $v 'N'; if ($has -and $null -ne $v -and -not ($v -is [Tuple[string, string]])) { $w = "wrong type: $(BgKind $v) (expected an object with p95 and n)" }
            $script:bgP.Add("field ${k}: $w"); return @($null, $null)
        }
        $hp = $v.ContainsKey('p95'); $p = $null; if ($hp) { $p = $v['p95'] }
        $hn = $v.ContainsKey('n'); $n = $null; if ($hn) { $n = $v['n'] }
        $wp = BgWhy $hp $p 'N'; $wn = BgWhy $hn $n 'I'
        if ($wp) { $script:bgP.Add("field $k.p95: $wp"); $p = $null }
        if ($wn) { $script:bgP.Add("field $k.n: $wn"); $n = $null }
        return @($p, $n)
    }
    function L([string]$k, [bool]$ok, [string]$why) { if (-not $ok) { $script:bgP.Add("field ${k}: $why") } }
    function Ok { return ($script:bgP.Count -eq 0) }
    function Dbl($v) { return [double]$v }
    # WO-L2 (gates 9, 10): "WAL+SHM <= 25% of index" decided EXACTLY, as rationals (BigInteger), never through a float
    # product that can overflow to infinity or become NaN (0 x a huge integer); the Python checker does the same
    function BgRat($v) {
        $one = [System.Numerics.BigInteger]::One
        if ($v -is [double]) {
            $bits = [BitConverter]::DoubleToInt64Bits($v)
            $ex = [int](($bits -shr 52) -band 0x7FF); $man = $bits -band 0xFFFFFFFFFFFFF
            if ($ex -eq 0) { $ex = 1 } else { $man = $man -bor 0x10000000000000 }
            $e = $ex - 1075; $n = [System.Numerics.BigInteger]$man; $d = $one
            if ($e -ge 0) { $n = [System.Numerics.BigInteger]::Multiply($n, [System.Numerics.BigInteger]::Pow(2, $e)) } else { $d = [System.Numerics.BigInteger]::Pow(2, -$e) }
            if ($bits -lt 0) { $n = [System.Numerics.BigInteger]::Negate($n) }
            return ,@($n, $d)
        }
        return ,@([System.Numerics.BigInteger]$v, $one)
    }
    function WalOk($v, $p, $f) {                                               # v <= p * f / 4, exactly
        $rv = BgRat $v; $rp = BgRat $p; $rf = BgRat $f; $M = [System.Numerics.BigInteger]
        $lhs = $M::Multiply($M::Multiply($M::Multiply($rv[0], $rp[1]), $rf[1]), 4)
        $rhs = $M::Multiply($M::Multiply($rp[0], $rf[0]), $rv[1])
        return ($lhs.CompareTo($rhs) -le 0)
    }
    function WalShow($p, $f) {                                                 # the limit as shown before WO-L2; beyond the float range, its magnitude
        $q = (Dbl $p) * (Dbl $f) * 0.25
        if (-not [double]::IsNaN($q) -and -not [double]::IsInfinity($q)) { return [string][math]::Floor($q) }
        $rp = BgRat $p; $rf = BgRat $f; $M = [System.Numerics.BigInteger]
        $n = $M::Multiply($rp[0], $rf[0]); $d = $M::Multiply($M::Multiply($rp[1], $rf[1]), 4)
        if ($n.IsZero) { return '0' }
        $k = [math]::Floor($M::Log10($M::Abs($n)) - $M::Log10($d))
        return $(if ($n.Sign -lt 0) { '-' } else { '' }) + '~1e+' + $k
    }
    $gates = @(
        @('corpus indexed', { if ($null -ne $script:bgJ -and $script:bgJ.ContainsKey('corpus_files') -and -not (BgWhy $true $script:bgJ['corpus_files'] 'I')) { "== $(BgFmt $script:bgJ['corpus_files'])" } else { '== corpus_files' } },
          { $i = F 'scan_identified' 'I'; $f = F 'corpus_files' 'I'; $c = F 'scan_completed' 'B'
            if (Ok) { L 'scan_completed' ($c -eq $true) 'not true'; L 'scan_identified' (IEq $i $f) "$(BgFmt $i) != corpus_files $(BgFmt $f)" }; BgFmt $i }),
        @('sources registered', { 'all ok' },
          { $v = @(F 'add_Src' 'S'; F 'add_Src2' 'S'; F 'add_Src3' 'S')
            if (Ok) { $n = 0; foreach ($k in 'add_Src', 'add_Src2', 'add_Src3') { L $k ([string]::Equals([string]$v[$n], 'ok', [StringComparison]::Ordinal)) "'$($v[$n])' is not 'ok'"; $n++ } }; ($v | ForEach-Object { BgFmt $_ }) -join ',' }),
        @('L-P1 start, warm (ms)', { '<= 2000' }, { $v = F 'LP1_start_warm_ms' 'N'; if (Ok) { L 'LP1_start_warm_ms' ((Dbl $v) -le 2000) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('L-P2 filter p95 idle (ms)', { '<= 100' }, { $d = D 'LP2_filter_idle_ms'; if (Ok) { L 'LP2_filter_idle_ms.p95' ((Dbl $d[0]) -le 100) "$(BgFmt $d[0]) > 100"; L 'LP2_filter_idle_ms.n' ((Dbl $d[1]) -ge 100) "$(BgFmt $d[1]) < 100" }; BgFmt $d[0] }),
        @('L-P2 filter p95 while indexing (ms)', { '<= 200' }, { $d = D 'LP2_filter_while_indexing_ms'; if (Ok) { L 'LP2_filter_while_indexing_ms.p95' ((Dbl $d[0]) -le 200) "$(BgFmt $d[0]) > 200"; L 'LP2_filter_while_indexing_ms.n' ((Dbl $d[1]) -ge 100) "$(BgFmt $d[1]) < 100" }; BgFmt $d[0] }),
        @('L-P4 audition prefetched p95 (ms)', { '<= 30' }, { $d = D 'LP4_audition_prefetched_ms'; if (Ok) { L 'LP4_audition_prefetched_ms.p95' ((Dbl $d[0]) -le 30) "$(BgFmt $d[0]) > 30" }; BgFmt $d[0] }),
        @('L-P4 audition not-yet-decoded p95 (ms)', { '<= 80 over >= 20' }, { $d = D 'LP4_audition_cold_ms'; if (Ok) { L 'LP4_audition_cold_ms.p95' ((Dbl $d[0]) -le 80) "$(BgFmt $d[0]) > 80"; L 'LP4_audition_cold_ms.n' ((Dbl $d[1]) -ge 20) "$(BgFmt $d[1]) < 20" }; BgFmt $d[0] }),
        @('L-P7 index bytes per file', { '<= 1536' }, { $v = F 'LP7_index_bytes_per_file' 'N'; if (Ok) { L 'LP7_index_bytes_per_file' ((Dbl $v) -le 1536) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('L-P7 WAL+SHM after indexing (bytes)', { '<= 25% of index' }, { $v = F 'LP7_wal_shm_bytes' 'N'; $p = F 'LP7_index_bytes_per_file' 'N'; $f = F 'indexed_files' 'N'
            if (Ok) { L 'LP7_wal_shm_bytes' (WalOk $v $p $f) "$(BgFmt $v) > 25% of index ($(WalShow $p $f))" }; BgFmt $v }),
        @('L-P7 WAL+SHM peak while indexing (bytes)', { '<= 25% of index' }, { $v = F 'LP7_wal_shm_peak_while_indexing_bytes' 'N'; $p = F 'LP7_index_bytes_per_file' 'N'; $f = F 'indexed_files' 'N'
            if (Ok) { L 'LP7_wal_shm_peak_while_indexing_bytes' (WalOk $v $p $f) "$(BgFmt $v) > 25% of index ($(WalShow $p $f))" }; BgFmt $v }),
        @('L-P8 UI process (MiB)', { "<= $([math]::Round($uiB / $mib, 1))" }, { $v = F 'LP8_ui_peak_rss_mb' 'N'; if (Ok) { L 'LP8_ui_peak_rss_mb' ((Dbl $v) * $mib -le $uiB) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('audition cache budget (bytes)', { '== 256 MiB' }, { $u = F 'audition_cache_budget' 'I'; $x = F 'audition_cache_bytes' 'I'
            if (Ok) { L 'audition_cache_budget' ((Dbl $u) -eq 268435456) "$(BgFmt $u) != 268435456"; L 'audition_cache_bytes' (ILe $x $u) "$(BgFmt $x) > audition_cache_budget $(BgFmt $u)" }; BgFmt $u }),
        @('worker peak (MiB)', { "<= $([math]::Round($wkB / $mib, 1))" }, { $v = F 'worker_peak_mb' 'N'; if (Ok) { L 'worker_peak_mb' ((Dbl $v) -gt 0 -and (Dbl $v) * $mib -le $wkB) "$(BgFmt $v) is not in (0, limit]" }; BgFmt $v }),
        @('worker cap', { '== 2' }, { $v = F 'worker_cap' 'I'; if (Ok) { L 'worker_cap' ((Dbl $v) -eq 2) "$(BgFmt $v) != 2" }; BgFmt $v }),
        @('L-P12 cancel takes effect', { 'true' }, { $v = F 'LP12_cancel_was_running' 'B'; if (Ok) { L 'LP12_cancel_was_running' ($v -eq $true) 'not true' }; BgFmt $v }),
        @('L-P12 shutdown (ms)', { '< 2000' }, { $v = F 'LP12_shutdown_ms' 'N'; if (Ok) { L 'LP12_shutdown_ms' ((Dbl $v) -lt 2000) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('L-P13 idle CPU (%)', { '< 1' }, { $v = F 'LP13_idle_cpu_percent' 'N'; if (Ok) { L 'LP13_idle_cpu_percent' ((Dbl $v) -lt 1) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('L-P3 similarity p95 (ms)', { '<= 150 over >= 100' }, { $d = D 'LP3_similar_ms'; if (Ok) { L 'LP3_similar_ms.p95' ((Dbl $d[0]) -le 150) "$(BgFmt $d[0]) > 150"; L 'LP3_similar_ms.n' ((Dbl $d[1]) -ge 100) "$(BgFmt $d[1]) < 100" }; BgFmt $d[0] }),
        @('L-P7 vector bytes per audio', { '<= 256' }, { $v = F 'LP7_vector_bytes_per_audio' 'N'; if (Ok) { L 'LP7_vector_bytes_per_audio' ((Dbl $v) -le 256) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('similarity analysis complete', { 'analysed == stored > 0, 0 failed, 0 remaining, no error' },
          { $a = F 'describe_analysed' 'I'; $s = F 'descriptors_stored' 'I'; $f = F 'describe_failed' 'I'; $r = F 'describe_remaining' 'I'; $e = F 'describe_errors' 'S'
            if (Ok) { L 'describe_analysed' ((Dbl $a) -gt 0) "$(BgFmt $a) is not > 0"; L 'descriptors_stored' (IEq $a $s) "$(BgFmt $s) != describe_analysed $(BgFmt $a)"
                      L 'describe_failed' ((Dbl $f) -eq 0) "$(BgFmt $f) != 0"; L 'describe_remaining' ((Dbl $r) -eq 0) "$(BgFmt $r) != 0"; L 'describe_errors' ([string]::Equals([string]$e, 'none', [StringComparison]::Ordinal)) "'$e' is not 'none'" }
            "$(BgFmt $a)/$(BgFmt $s)/$(BgFmt $f)/$(BgFmt $r)/$(BgFmt $e)" }),
        @('similarity queries answered', { '0 errors, 0 short' }, { $e = F 'similar_errors' 'I'; $s = F 'similar_short_results' 'I'
            if (Ok) { L 'similar_errors' ((Dbl $e) -eq 0) "$(BgFmt $e) != 0"; L 'similar_short_results' ((Dbl $s) -eq 0) "$(BgFmt $s) != 0" }; "$(BgFmt $e)/$(BgFmt $s)" }),
        @('L-P3 cold similarity incl. index rebuild (ms)', { '<= 2000' }, { $v = F 'LP3_similar_cold_ms' 'N'; if (Ok) { L 'LP3_similar_cold_ms' ((Dbl $v) -le 2000) "$(BgFmt $v) breaks the limit" }; BgFmt $v }),
        @('50k items tagged', { '>= 50000' }, { $v = F 'organise_tagged' 'I'; if (Ok) { L 'organise_tagged' ((Dbl $v) -ge 50000) "$(BgFmt $v) < 50000" }; BgFmt $v }),
        @('L-P2 rule query p95, 50k tagged (ms)', { '<= 100' }, { $d = D 'LP2_rule_query_50k_tagged_ms'; if (Ok) { L 'LP2_rule_query_50k_tagged_ms.p95' ((Dbl $d[0]) -le 100) "$(BgFmt $d[0]) > 100"; L 'LP2_rule_query_50k_tagged_ms.n' ((Dbl $d[1]) -ge 100) "$(BgFmt $d[1]) < 100" }; BgFmt $d[0] }),
        @('L-P2 first page cold, background count p95 (ms)', { '<= 100' }, { $d = D 'LP2_async_first_page_cold_ms'; if (Ok) { L 'LP2_async_first_page_cold_ms.p95' ((Dbl $d[0]) -le 100) "$(BgFmt $d[0]) > 100"; L 'LP2_async_first_page_cold_ms.n' ((Dbl $d[1]) -ge 8) "$(BgFmt $d[1]) < 8" }; BgFmt $d[0] }),
        @('background counts exact and correct', { '8 exact, 0 wrong' }, { $x = F 'LP2_async_count_exact' 'I'; $w = F 'LP2_async_count_wrong' 'I'
            if (Ok) { L 'LP2_async_count_exact' ((Dbl $x) -eq 8) "$(BgFmt $x) != 8"; L 'LP2_async_count_wrong' ((Dbl $w) -eq 0) "$(BgFmt $w) != 0" }; "$(BgFmt $x)/$(BgFmt $w)" }),
        @('rapid view changes: newest count, in order', { 'true, true' }, { $n = F 'LP2_async_rapid_newest_delivered' 'B'; $o = F 'LP2_async_rapid_in_order' 'B'
            if (Ok) { L 'LP2_async_rapid_newest_delivered' ($n -eq $true) 'not true'; L 'LP2_async_rapid_in_order' ($o -eq $true) 'not true' }; "$(BgFmt $n)/$(BgFmt $o)" }),
        @('L-P2 page p95 during rapid view changes (ms)', { '<= 100' }, { $d = D 'LP2_async_rapid_page_ms'; if (Ok) { L 'LP2_async_rapid_page_ms.p95' ((Dbl $d[0]) -le 100) "$(BgFmt $d[0]) > 100" }; BgFmt $d[0] }),
        @('L-P2 page p95 while editing + indexing (ms)', { '<= 200' }, { $d = D 'LP2_async_busy_page_ms'; if (Ok) { L 'LP2_async_busy_page_ms.p95' ((Dbl $d[0]) -le 200) "$(BgFmt $d[0]) > 200"; L 'LP2_async_busy_page_ms.n' ((Dbl $d[1]) -ge 10) "$(BgFmt $d[1]) < 10" }; BgFmt $d[0] }),
        @('count exact once the data is still', { 'true' }, { $v = F 'LP2_async_after_busy_exact_correct' 'B'; if (Ok) { L 'LP2_async_after_busy_exact_correct' ($v -eq $true) 'not true' }; BgFmt $v }),
        @('L-P8 UI peak incl. background count (MiB)', { "<= $([math]::Round($uiB / $mib, 1))" }, { $v = F 'LP8_ui_peak_rss_after_async_mb' 'N'; if (Ok) { L 'LP8_ui_peak_rss_after_async_mb' ((Dbl $v) * $mib -le $uiB) "$(BgFmt $v) breaks the limit" }; BgFmt $v })
    )
    # the input: JSON text (or a parsed object); anything that is not one JSON object is rejected as a whole
    $reject = ''
    try {
        if ($null -eq $b) { $reject = 'bench.json missing or unreadable' }
        elseif ($b -is [byte[]]) {                                                # the file's bytes: strict UTF-8, never a replacement character
            try { $b = (New-Object System.Text.UTF8Encoding($false, $true)).GetString($b) } catch { $reject = 'not UTF-8 text' }
        }
        if ($reject) { }
        elseif ($b -is [string]) {
            $script:bgTxt = $b; if ($script:bgTxt.Length -gt 0 -and $script:bgTxt[0] -eq [char]0xFEFF) { $script:bgTxt = $script:bgTxt.Substring(1) }   # one optional BOM
            $script:bgPos = 0
            if ($script:bgTxt.Trim().Length -eq 0) { $reject = 'empty file' }
            else {
                $root = BgParse; BgWs
                if ($script:bgPos -lt $script:bgTxt.Length) { BgFail "extra data at character $($script:bgPos)" }
                if ($root -is [System.Collections.IDictionary]) { $script:bgJ = $root } else { $reject = "the top level is $(BgKind $root), not an object" }
            }
        }
        else { $root = BgFromObject $b; if ($root -is [System.Collections.IDictionary]) { $script:bgJ = $root } else { $reject = "the top level is $(BgKind $root), not an object" } }
    } catch { $reject = "invalid JSON ($($_.Exception.Message))" }
    $lines = New-Object System.Collections.Generic.List[string]; $bad = 0; $ev = 0; $failed = New-Object System.Collections.Generic.List[string]
    if ($reject) { $lines.Add((BgOne "INPUT REJECTED: $reject")) }
    foreach ($g in $gates) {
        $lim = '?'; try { $lim = [string](& $g[1]) } catch {}
        if ($reject) { $lines.Add("FAIL  $($g[0]): input rejected (limit $lim)"); $bad++; $ev++; $failed.Add($g[0]); continue }
        $script:bgP = New-Object System.Collections.Generic.List[string]
        $val = ''
        try { $val = [string](& $g[2] | Select-Object -Last 1) } catch { $script:bgP.Add("field (gate): internal error $($_.Exception.GetType().Name)") }
        if ($script:bgP.Count -gt 0) { $lines.Add((BgOne "FAIL  $($g[0]): $($script:bgP -join '; ') (limit $lim)")); $bad++; $failed.Add((BgOne "$($g[0]) ($($script:bgP[0]))")) }
        else { $lines.Add((BgOne "PASS  $($g[0]): $val (limit $lim)")) }
        $ev++
    }
    $summary = "$ev of 31 evaluated, $bad failed"
    $lines.Add($summary)
    $verdict = $summary
    if ($reject) { $verdict = BgOne "INPUT REJECTED: $reject; $summary" }
    elseif ($bad -gt 0) { $verdict = "${summary}: " + (@($failed | Select-Object -First 3) -join '; ') + $(if ($bad -gt 3) { '; ...' } else { '' }) }
    $exit = 1; if ($ev -eq 31 -and $bad -eq 0) { $exit = 0 }
    return @{ Lines = $lines; Bad = $bad; Evaluated = $ev; Summary = $summary; Verdict = $verdict; Exit = $exit }
}

# ======================================================================================================== rollback
if ($Rollback) {
    Write-Host "Rollback: removes only Trial folders that this script created AND can positively identify." -ForegroundColor Cyan
    $tr = Ident $Trial 'the Trial folder'
    if ($tr.Err) { Write-Host "Nothing removed: $($tr.Err)" -ForegroundColor Red; exit 1 }
    if (-not (Test-Path -LiteralPath $Registry)) { Write-Host "Nothing removed: no trial registry (this script created no folders here)." -ForegroundColor Yellow; exit 0 }
    $bad = 0
    foreach ($line in @(Get-Content -LiteralPath $Registry)) {
        $f = $line.Split('|'); if ($f.Count -ne 3) { continue }
        $name = $f[0]; $token = $f[1]; $id = $f[2]
        if ($name -notmatch '^(Data|Assets|Exports)$') { Write-Host "kept $name (not a trial folder name)" -ForegroundColor Yellow; $bad++; continue }
        $d = Join-Path $Trial $name
        if (-not (Test-Path -LiteralPath $d)) { Write-Host "already gone: Trial\$name"; continue }
        $di = Ident $d "Trial\$name"
        $why = $null
        if ($di.Err) { $why = $di.Err }
        elseif (-not (Inside $di.Path $tr.Path)) { $why = 'not inside the Trial folder' }
        elseif ($di.Id -ne $id) { $why = 'not the folder this script created (its identity differs)' }
        elseif (-not (Test-Path -LiteralPath (MarkerOf $name))) { $why = 'marker missing' }
        elseif ((Get-Content -LiteralPath (MarkerOf $name) -Raw).Trim() -ne $token) { $why = 'marker does not match' }
        if ($why) { Write-Host "kept Trial\$name : $why" -ForegroundColor Yellow; $bad++; continue }
        try { SafeDelete $d; Remove-Item -LiteralPath (MarkerOf $name) -Force; Write-Host "removed Trial\$name" -ForegroundColor Green }
        catch { Write-Host "kept Trial\$name : $($_.Exception.Message)" -ForegroundColor Yellow; $bad++ }
    }
    Write-Host "Rollback done. Your original sample folder was only read; delete the disposable copy yourself when you no longer need it."
    if ($bad) { Write-Host "$bad folder(s) kept (see above). Nothing else was touched." -ForegroundColor Yellow; exit 2 }
    exit 0
}

# ======================================================================================================== the run
$tr0 = Ident $Here 'the package folder'
if (-not $tr0.Err -and (Test-Path -LiteralPath $Trial)) { $tr0 = Ident $Trial 'the Trial folder' }
if ($tr0.Err) { Write-Host "STOP - $($tr0.Err). Nothing was done." -ForegroundColor Red; exit 1 }
$Ev = Join-Path $Trial "Evidence\$Stamp"
$Private = Join-Path $Trial "Evidence\$Stamp-private-not-for-sharing"
New-Item -ItemType Directory -Force $Ev, $Private | Out-Null
Set-Content -LiteralPath (Join-Path $Private 'path-hash-salt.txt') -Value $script:Salt
$script:Resources = New-Object System.Collections.Generic.List[object]
$samplesId = $null; $fromId = $null; $before = $null; $pk = $null; $dirs = @{}
Say "Sample Library Dudu P-1a check (wrapper revision 2) - $Stamp" 'Cyan'
if ($CiUsed.Count) { Say "CI CONTROL RUN - options: $($CiUsed -join ', ')" 'Magenta' }

try {
    # ---------------------------------------------------------------------------------------------- 1. executables
    $prov = Join-Path $Here 'PROVENANCE.txt'
    if (-not (Test-Path -LiteralPath $Exe) -or -not (Test-Path -LiteralPath $prov)) { Check 'executable verified' 'FAIL' 'SampleLibraryDudu.exe or PROVENANCE.txt is missing' }
    else {
        $pl = @(Get-Content -LiteralPath $prov)
        $want = ([string](($pl | Where-Object { $_ -match '^exe_sha256:' }) -replace '^exe_sha256:\s*', '')).Trim().ToUpperInvariant()
        $got = Sha256File $Exe
        if ($want -and $want -eq $got) { Check 'executable verified' 'PASS' "SHA-256 $got = PROVENANCE.txt" } else { Check 'executable verified' 'FAIL' "SHA-256 $got differs from PROVENANCE.txt ($want): not the approved file, do not run it" }
        Copy-Item -LiteralPath $prov (Join-Path $Ev 'PROVENANCE.txt')
        if (Test-Path -LiteralPath $Bench) {
            $bw = ([string](($pl | Where-Object { $_ -match '^sld_bench_sha256:' }) -replace '^sld_bench_sha256:\s*', '')).Trim().ToUpperInvariant()
            $bg = Sha256File $Bench
            if ($bw -and $bw -eq $bg) { Check 'benchmark tool verified' 'PASS' "SHA-256 $bg = PROVENANCE.txt" $false } else { Check 'benchmark tool verified' 'FAIL' "sld_bench.exe SHA-256 $bg differs from PROVENANCE.txt ($bw)" }
        }
    }

    # ---------------------------------------------------------------------------------------- 2. folder identities
    if (-not (Stopped)) {
        $pk = Ident $Here 'the package folder'
        if ($pk.Err) { Check 'folders proven' 'FAIL' $pk.Err }
        elseif ($CopyFrom -eq '' -or $Samples -eq '') { Check 'folders proven' 'FAIL' 'give both -CopyFrom (one backed-up sample folder) and -Samples (a new or empty folder for the disposable copy)' }
        elseif ($CopyCount -lt 1 -or $CopyCount -gt $MaxCopy) { Check 'folders proven' 'FAIL' "-CopyCount must be 1..$MaxCopy (this package allows only a disposable copy of at most $MaxCopy sounds)" }
        else {
            $fi = Ident $CopyFrom 'the -CopyFrom folder'
            $si = $null
            if (-not $fi.Err) {
                $sl = Lexical $Samples
                if (-not (Test-Path -LiteralPath $sl)) {
                    $par = Ident ([IO.Path]::GetDirectoryName($sl)) 'the folder that will hold -Samples'
                    if ($par.Err) { $si = $par } elseif ((Inside $par.Path $fi.Path) -or (Inside $par.Path $pk.Path)) { $si = @{ Err = '-Samples must be outside -CopyFrom and outside the package folder' } } else { New-Item -ItemType Directory -Path $sl | Out-Null }
                }
                if (-not $si) { $si = Ident $Samples 'the -Samples folder' }
            }
            if ($fi.Err) { Check 'folders proven' 'FAIL' $fi.Err }
            elseif ($si.Err) { Check 'folders proven' 'FAIL' $si.Err }
            elseif ((Inside $si.Path $fi.Path) -or (Inside $fi.Path $si.Path)) { Check 'folders proven' 'FAIL' '-Samples and -CopyFrom must not contain each other' }
            elseif ((Inside $si.Path $pk.Path) -or (Inside $pk.Path $si.Path) -or (Inside $fi.Path $pk.Path) -or (Inside $pk.Path $fi.Path)) { Check 'folders proven' 'FAIL' 'the package folder must be separate from -Samples and -CopyFrom' }
            elseif (@(Get-ChildItem -LiteralPath $si.Path -Force).Count -gt 0) { Check 'folders proven' 'FAIL' '-Samples must be a new or empty folder (it receives the disposable copy)' }
            else { $samplesId = $si; $fromId = $fi; Check 'folders proven' 'PASS' 'package, original and copy folders: real paths (no links), local NTFS, separate; copy folder empty' }
        }
    }

    # ------------------------------------------------------------------------------------------- 3. disposable copy
    if (-not (Stopped)) {
        $n = 0; $skippedLinks = 0; $unreadable = 0; $bytes = [int64]0
        $stack = New-Object System.Collections.Generic.Stack[string]; $stack.Push($fromId.Path)
        while ($stack.Count -gt 0 -and $n -lt $CopyCount) {
            $d = $stack.Pop(); $entries = @()
            try { $entries = @((New-Object IO.DirectoryInfo $d).EnumerateFileSystemInfos('*', [IO.SearchOption]::TopDirectoryOnly) | Sort-Object Name -Descending) } catch { $unreadable++; continue }
            foreach ($e in $entries) {
                if ($e.Attributes -band [IO.FileAttributes]::ReparsePoint) { $skippedLinks++; continue }
                if ($e.Attributes -band [IO.FileAttributes]::Directory) { $stack.Push($e.FullName) }
            }
            foreach ($e in ($entries | Sort-Object Name)) {
                if ($n -ge $CopyCount) { break }
                if ($e.Attributes -band ([IO.FileAttributes]::ReparsePoint -bor [IO.FileAttributes]::Directory)) { continue }
                if ($AudioExt -notcontains $e.Extension.ToLowerInvariant()) { continue }
                $dst = Join-Path $samplesId.Path ($e.FullName.Substring($fromId.Path.Length).TrimStart('\'))
                $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dst))
                [IO.File]::Copy($e.FullName, $dst, $false)
                $n++; $bytes += $e.Length
            }
        }
        $script:Copied = $n
        $det = "$n sounds ($(MiBs $bytes) MiB) copied (limit $CopyCount); originals only read; links/junctions not followed: $skippedLinks; unreadable folders skipped: $unreadable"
        if ($n -eq 0) { Check 'disposable copy' 'FAIL' "no audio file was copied - nothing to test ($det)" } else { Check 'disposable copy' 'PASS' $det }
    }

    # ------------------------------------------------------------------------------------------ 4. fingerprint before
    if (-not (Stopped)) {
        $lock = $null; $fpErr = ''
        if ($CiLockFile) { $lf = @(Get-ChildItem -LiteralPath $samplesId.Path -Recurse -File)[0]; $lock = [IO.File]::Open($lf.FullName, 'Open', 'ReadWrite', 'None') }
        try { $before = Fingerprint $samplesId.Path } catch { $before = $null; $fpErr = $_.Exception.Message } finally { if ($lock) { $lock.Dispose() } }
        if (-not $before) { Check 'fingerprint before' 'FAIL' "incomplete: $fpErr" }
        elseif ($before.Files -eq 0) { $before = $null; Check 'fingerprint before' 'FAIL' 'empty: no files in the copy' }
        elseif ($before.Files -ne $script:Copied) { Check 'fingerprint before' 'FAIL' "incomplete: $($before.Files) files fingerprinted, $($script:Copied) copied" }
        else { Check 'fingerprint before' 'PASS' "$($before.Files) files ($(MiBs $before.Bytes) MiB) hashed with SHA-256, $($before.Rows.Count) objects" }
    }

    # ---------------------------------------------------------------------------------------------- 5. the PC
    if (-not (Stopped)) {
        $os = @(([wmisearcher]'SELECT Caption, Version, BuildNumber, TotalVisibleMemorySize FROM Win32_OperatingSystem').Get())[0]
        $cpu = @(([wmisearcher]'SELECT Name, NumberOfCores, NumberOfLogicalProcessors FROM Win32_Processor').Get())[0]
        $envLines = @("windows: $($os.Caption) $($os.Version) build $($os.BuildNumber)", "cpu: $($cpu.Name) cores $($cpu.NumberOfCores) threads $($cpu.NumberOfLogicalProcessors)",
                      "ram_gib: $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1))", "powershell: $($PSVersionTable.PSVersion) $($ExecutionContext.SessionState.LanguageMode)")
        foreach ($v in [IO.DriveInfo]::GetDrives()) { try { if ($v.IsReady) { $envLines += "volume $($v.Name.Substring(0, 1)): $($v.DriveFormat) $($v.DriveType) size_gib $([math]::Round($v.TotalSize / 1GB, 1)) free_gib $([math]::Round($v.AvailableFreeSpace / 1GB, 1))" } } catch {} }
        try { $envLines += "display_scale_percent: $([math]::Round((Get-ItemProperty 'HKCU:\Control Panel\Desktop\WindowMetrics' -Name AppliedDPI -ErrorAction Stop).AppliedDPI / 96 * 100))" } catch { $envLines += 'display_scale_percent: unknown' }
        try { $envLines += "defender_realtime: $((Get-MpComputerStatus -ErrorAction Stop).RealTimeProtectionEnabled)" } catch { $envLines += 'defender_realtime: unknown' }
        $envLines += "folders: copy $($samplesId.Fs), original $($fromId.Fs), package $($pk.Fs)"
        $envLines | Set-Content -LiteralPath (Join-Path $Ev 'env.txt')
        Check 'PC recorded' 'PASS' 'env.txt' $false
    }

    # ------------------------------------------------------------------------------------------- 6. app self-tests
    $st = Join-Path $Trial "Selftest-$Stamp"
    if (-not (Stopped)) {
        New-Item -ItemType Directory -Force "$st\src", "$st\qsrc" | Out-Null
        $nS = 4800; $wb = New-Object byte[] (44 + 2 * $nS)
        [Text.Encoding]::ASCII.GetBytes('RIFF').CopyTo($wb, 0); [BitConverter]::GetBytes([int](36 + 2 * $nS)).CopyTo($wb, 4)
        [Text.Encoding]::ASCII.GetBytes('WAVEfmt ').CopyTo($wb, 8); [BitConverter]::GetBytes([int]16).CopyTo($wb, 16)
        [BitConverter]::GetBytes([int16]1).CopyTo($wb, 20); [BitConverter]::GetBytes([int16]1).CopyTo($wb, 22)
        [BitConverter]::GetBytes([int]48000).CopyTo($wb, 24); [BitConverter]::GetBytes([int]96000).CopyTo($wb, 28)
        [BitConverter]::GetBytes([int16]2).CopyTo($wb, 32); [BitConverter]::GetBytes([int16]16).CopyTo($wb, 34)
        [Text.Encoding]::ASCII.GetBytes('data').CopyTo($wb, 36); [BitConverter]::GetBytes([int](2 * $nS)).CopyTo($wb, 40)
        for ($i = 0; $i -lt $nS; $i++) { [BitConverter]::GetBytes([int16]([math]::Sin($i * 0.0577) * 12000)).CopyTo($wb, 44 + 2 * $i) }
        [IO.File]::WriteAllBytes("$st\src\selftest-tone.wav", $wb); [IO.File]::WriteAllBytes("$st\qsrc\selftest-tone.wav", $wb)
        $r = RunMonitored $Exe @('--selftest', (Q "$st\data"), (Q "$st\src")) (Join-Path $Ev 'selftest.json') (Join-Path $Ev 'selftest-stderr.txt') 300 'self-test'
        $j = ''; if (Test-Path -LiteralPath (Join-Path $Ev 'selftest.json')) { $j = [string](Get-Content -LiteralPath (Join-Path $Ev 'selftest.json') -Raw) }
        if ($r.TimedOut -or $r.Exit -ne 0 -or $j -notmatch '"ok":true' -or $j -notmatch '"audition":"ok"' -or $j -notmatch '"keys":"ok"') { Check 'app self-test' 'FAIL' "exit $($r.Exit), timed out $($r.TimedOut); see selftest.json" }
        else { Check 'app self-test' 'PASS' 'index, Discover, audition worker, keyboard flow' }
        ResourceCheck $r
    }
    if (-not (Stopped)) {
        $r = RunMonitored $Exe @('--selftest-quit', (Q "$st\qdata"), (Q "$st\qsrc")) (Join-Path $Ev 'selftest-quit.json') (Join-Path $Ev 'selftest-quit-stderr.txt') 120 'quit self-test'
        $j = ''; if (Test-Path -LiteralPath (Join-Path $Ev 'selftest-quit.json')) { $j = [string](Get-Content -LiteralPath (Join-Path $Ev 'selftest-quit.json') -Raw) }
        if ($r.TimedOut -or $r.Exit -ne 0 -or $j -notmatch '"complete":true') { Check 'quit self-test' 'FAIL' "exit $($r.Exit) (3 = quit watchdog), timed out $($r.TimedOut); see selftest-quit.json" }
        else { $ms = ''; if ($j -match '"ms":(\d+)') { $ms = $Matches[1] }; Check 'quit self-test' 'PASS' "quit with a 300k-row removal running completed in $ms ms" }
        ResourceCheck $r
    }
    if (Test-Path -LiteralPath $st) { try { SafeDelete $st } catch { Say "self-test scratch folder kept: $($_.Exception.Message)" 'Yellow' } }

    # ------------------------------------------------------------------------------------- 7./8. the app sessions
    if (-not (Stopped) -and $CiSkipGui) { Check 'app session 1' 'SKIPPED' 'CI control without GUI'; Check 'reopen check' 'SKIPPED' 'CI control without GUI'; Check 'diagnose' 'SKIPPED' 'CI control without GUI' }
    elseif (-not (Stopped)) {
        if (-not (Test-Path -LiteralPath $Registry)) { New-Item -ItemType File -Path $Registry | Out-Null }
        foreach ($name in 'Data', 'Assets', 'Exports') {
            $d = Join-Path $Trial $name; $reg = @(Get-Content -LiteralPath $Registry | Where-Object { $_ -like "$name|*" })
            if (Test-Path -LiteralPath $d) {
                $di = Ident $d "Trial\$name"
                if ($di.Err -or $reg.Count -eq 0 -or $reg[-1].Split('|')[2] -ne $di.Id) { Check 'trial folders' 'FAIL' "Trial\$name exists but was not created by this script (or is a link); move it out of the package folder first"; break }
            } else {
                New-Item -ItemType Directory -Path $d | Out-Null; $tok = [guid]::NewGuid().ToString('N')
                Set-Content -LiteralPath (MarkerOf $name) -Value $tok
                $ni = Ident $d "Trial\$name"
                if ($ni.Err) { Check 'trial folders' 'FAIL' $ni.Err; break }
                Add-Content -LiteralPath $Registry -Value "$name|$tok|$($ni.Id)"
            }
            $dirs[$name] = $d
        }
    }
    if (-not (Stopped) -and -not $CiSkipGui) {
        Check 'trial folders' 'PASS' 'Trial\Data, Trial\Assets, Trial\Exports created and registered by this script (or reused from its earlier run)'
        Write-Host ""
        Write-Host "7. The app opens now. Walkthrough (about 15 minutes; P1a-INSTRUCTIONS.txt part C):" -ForegroundColor Cyan
        Write-Host "   a) Add source folder:  $($samplesId.Path)"
        Write-Host "   b) Set assets folder:  $($dirs.Assets)"
        Write-Host "   c) Add export folder:  $($dirs.Exports)"
        Write-Host "   d) Index, then search / filter / audition (keyboard too), rate, tag, favourite"
        Write-Host "   e) Similar / Like a file, Health; Kit Builder: 4 pads, preview, export one kit to the export folder"
        Write-Host "   f) Optional: drag the exported kit into REAPER / Sampler Dudu"
        Write-Host "   g) Close the app with the window X (it may take up to ~10 s). This script waits."
        $mutate = $null
        if ($CiMutate -ne '') {
            $mp = $samplesId.Path; $mk = $CiMutate
            $mutate = {
                if ($mk -eq 'change') { $f = @(Get-ChildItem -LiteralPath $mp -Recurse -File)[0]; [IO.File]::AppendAllText($f.FullName, 'x') }
                elseif ($mk -eq 'add') { Set-Content -LiteralPath (Join-Path $mp 'added-during-session.txt') -Value 'x' }
                else { New-Item -ItemType Junction -Path (Join-Path $mp 'junction-during-session') -Target $env:TEMP | Out-Null }
            }.GetNewClosure()
        }
        $s1 = RunMonitored $Exe @('--data', (Q $dirs.Data)) '' (Join-Path $Ev 'app-session1-stderr.txt') 86400 'app session 1' $CiAutoCloseSeconds $mutate
        if ($s1.TimedOut) { Check 'app session 1' 'FAIL' "CI auto-close: no window to close or the close was not honoured within 60 s (close sent: $($s1.CloseSent)); the app was ended" }
        elseif ($s1.Exit -eq 3) { Check 'app session 1' 'FAIL' "quit timed out after $($s1.Seconds) s: the 10 s watchdog ended the app (exit 3)" }
        elseif ($s1.Exit -ne 0) { Check 'app session 1' 'FAIL' "the app did not close normally (exit $($s1.Exit), $($s1.Seconds) s)" }
        else { Check 'app session 1' 'PASS' "closed normally after $([math]::Round($s1.Seconds / 60, 1)) min" }
        ResourceCheck $s1
    }
    if (-not (Stopped) -and -not $CiSkipGui) {
        Write-Host ""
        Write-Host "8. Reopen check: the app opens again. Check your Kit draft and your ratings/tags are still there, then close it." -ForegroundColor Cyan
        $r = RunMonitored $Exe @('--data', (Q $dirs.Data)) '' (Join-Path $Ev 'app-session2-stderr.txt') 86400 'app session 2' $CiAutoCloseSeconds
        $ans = $CiReopenAnswer; if ($ans -eq '') { $ans = Read-Host '   Were the Kit draft and your edits still there? (y/n)' }
        if ($r.TimedOut) { Check 'reopen check' 'FAIL' "CI auto-close: the app did not close within 60 s of the request (close sent: $($r.CloseSent))" }
        elseif ($r.Exit -ne 0) { Check 'reopen check' 'FAIL' "the app did not close normally on reopen (exit $($r.Exit))" }
        elseif ($ans -notmatch '^[yY]') { Check 'reopen check' 'FAIL' "the owner reports the Kit draft or edits missing after reopening (answer: $ans)" }
        else { Check 'reopen check' 'PASS' 'reopened, edits and Kit draft confirmed, closed normally'; Write-Host 'Thank you - the rest runs by itself (benchmark 10-30 min); you can leave the PC.' -ForegroundColor Cyan }
        ResourceCheck $r
    }

    # ------------------------------------------------------------------------------------------------- 9. diagnose
    if (-not (Stopped) -and -not $CiSkipGui) {
        if ($CiDamageUserData) { $u = Join-Path $dirs.Data 'userdata.sqlite'; $fsx = [IO.File]::Open($u, 'Open', 'ReadWrite'); $fsx.Write((New-Object byte[] 100), 0, 100); $fsx.Dispose() }
        $r = RunMonitored $Exe @('--diagnose', (Q $dirs.Data)) (Join-Path $Ev 'diagnose.json') (Join-Path $Ev 'diagnose-advice.txt') 300 'diagnose'
        $dj = ''; if (Test-Path -LiteralPath (Join-Path $Ev 'diagnose.json')) { $dj = [string](Get-Content -LiteralPath (Join-Path $Ev 'diagnose.json') -Raw) }
        if ($r.TimedOut -or $r.Exit -ne 0 -or -not $dj -or $dj -notmatch 'sld-diagnosis-1') { Check 'diagnose' 'FAIL' "the app's data folder is not healthy (exit $($r.Exit)); see diagnose.json and diagnose-advice.txt" }
        else { Check 'diagnose' 'PASS' 'both stores readable and consistent' }
    }
    # -------------------------------------------------------------------------------- 10. benchmark (unattended, after the sessions)
    if (-not (Stopped)) {
        $free = 0.0; try { $free = (New-Object IO.DriveInfo ($Here.Substring(0, 1))).AvailableFreeSpace / 1GB } catch {}
        $ran = $false; $bexit = $null
        if ($SkipBench) { Check 'benchmark' 'SKIPPED' 'skipped on request (-SkipBench); not passed' $false }
        elseif ($CiBenchJson -ne '') { Copy-Item -LiteralPath $CiBenchJson (Join-Path $Ev 'bench.json'); $bexit = 0; $ran = $true }
        elseif (-not (Test-Path -LiteralPath $Bench)) { Check 'benchmark' 'SKIPPED' 'sld_bench.exe not present (bench add-on zip not extracted); not passed' $false }
        elseif ($free -lt 6) { Check 'benchmark' 'SKIPPED' "needs 6 GB free on the package drive, has $([math]::Round($free, 1)) GB; not passed" $false }
        else {
            Say '10. benchmark: 100 000 synthetic files (about 10-30 minutes, unattended)...' 'Cyan'
            $bd = Join-Path $Trial "Bench-$Stamp"; New-Item -ItemType Directory -Force $bd | Out-Null
            $bargs = @('--exe', (Q $Exe), '--dir', (Q $bd), '--files', '100000', '--queries', '200'); if ($CiBenchBrokenArgs) { $bargs = @('--dir', (Q $bd)) }
            $r = RunMonitored $Bench $bargs (Join-Path $Ev 'bench.json') (Join-Path $Ev 'bench-log.txt') 5400 'benchmark'
            $bexit = $r.Exit; if ($r.TimedOut) { $bexit = 'timeout' }
            $ran = $true
            try { SafeDelete $bd } catch { Say "benchmark scratch folder kept: $($_.Exception.Message)" 'Yellow' }
        }
        if ($ran) {
            $bt = $null; try { $bt = [IO.File]::ReadAllBytes((Join-Path $Ev 'bench.json')) } catch { $bt = $null }
            if ("$bexit" -ne '0') { Check 'benchmark' 'FAIL' "sld_bench ended with exit $bexit (bench-log.txt)" $false }
            else {
                # WO-L2: every input gives all 31 gate lines and "N of 31 evaluated, F failed"; PASS only at 31 of 31 passed
                $gr = $null; $gerr = ''
                try { $gr = BenchGates $bt } catch { $gerr = $_.Exception.Message }
                if (-not $gr) { Check 'benchmark' 'FAIL' "bench gates could not be evaluated: $gerr" $false }
                else {
                    $gr.Lines | Set-Content -LiteralPath (Join-Path $Ev 'bench-gates.txt')
                    if ($gr.Exit -ne 0) { Check 'benchmark' 'FAIL' "$($gr.Verdict) (bench-gates.txt)" $false } else { Check 'benchmark' 'PASS' "$($gr.Summary) (bench-gates.txt)" $false }
                }
            }
        }
    }

}
catch { Check 'script' 'FAIL' "unexpected error: $($_.Exception.Message)" }

# --------------------------------------------------------------------------------- 11. fingerprint after (always)
if ($before) {
    $after = $null; $aerr = ''
    try { $after = Fingerprint $samplesId.Path } catch { $aerr = $_.Exception.Message }
    if (-not $after) { Check 'fingerprint after' 'FAIL' "incomplete: $aerr" }
    elseif ($after.Files -eq 0) { Check 'fingerprint after' 'FAIL' 'empty: the copy has no files any more' }
    else {
        $changed = @(); $added = @(); $removed = @()
        foreach ($k in $before.Rows.Keys) { if (-not $after.Rows.ContainsKey($k)) { $removed += $k } elseif ($after.Rows[$k] -ne $before.Rows[$k]) { $changed += $k } }
        foreach ($k in $after.Rows.Keys) { if (-not $before.Rows.ContainsKey($k)) { $added += $k } }
        $lines = @("objects_before: $($before.Rows.Count)", "objects_after: $($after.Rows.Count)", "files_before: $($before.Files)", "files_after: $($after.Files)", "changed: $($changed.Count)", "added: $($added.Count)", "removed: $($removed.Count)",
                   '(paths are salted hashes; the list with names is in the private folder)')
        $priv = @()
        foreach ($k in $changed) { $lines += "changed $(HashText $k) $($before.Rows[$k]) -> $($after.Rows[$k])"; $priv += "changed $k" }
        foreach ($k in $added) { $lines += "added $(HashText $k)"; $priv += "added $k" }
        foreach ($k in $removed) { $lines += "removed $(HashText $k)"; $priv += "removed $k" }
        $lines | Set-Content -LiteralPath (Join-Path $Ev 'copy-fingerprint-compare.txt'); $priv | Set-Content -LiteralPath (Join-Path $Private 'copy-changes-with-names.txt')
        if ($changed.Count + $added.Count + $removed.Count -gt 0) { Check 'fingerprint after' 'FAIL' "the disposable copy CHANGED: $($changed.Count) changed, $($added.Count) added, $($removed.Count) removed" }
        else { Check 'fingerprint after' 'PASS' "$($after.Files) files, all $($after.Rows.Count) objects identical before and after" }
    }
} else { Check 'fingerprint after' 'SKIPPED' 'no complete BEFORE fingerprint to compare with' }

# --------------------------------------------------------------------------------------------- 12. evidence zip
if ($script:Resources.Count) {
    $rl = @("budgets: app $(MiBs $Budget.ui) MiB, each worker $(MiBs $Budget.worker) MiB, at most $($Budget.workers) workers at once (peak working set; sampled every 0.25 s - a worker living under 0.25 s can be missed; the 256 MiB audition cache is inside the app and gated by the benchmark)",
            'label|exit|seconds|samples|app_peak_mib|workers_max_at_once|workers_seen|worker_peak_mib')
    foreach ($r in $script:Resources) { $rl += "$($r.Label)|$($r.Exit)|$($r.Seconds)|$($r.Samples)|$(MiBs $r.UiPeak)|$($r.WorkersMax)|$($r.WorkersSeen)|$(MiBs $r.WorkerPeak)" }
    $rl | Set-Content -LiteralPath (Join-Path $Ev 'resources.txt')
}
if (Test-Path -LiteralPath (Join-Path $Trial 'Data\reports')) { foreach ($f in Get-ChildItem -LiteralPath (Join-Path $Trial 'Data\reports') -File -ErrorAction SilentlyContinue) { Copy-Item -LiteralPath $f.FullName (Join-Path $Ev ("app-report-" + $f.Name)) } }

$redact = New-Object System.Collections.Generic.List[object]
$pairs = @(@($Samples, '<TEST-COPY>'), @($CopyFrom, '<ORIGINAL-FOLDER>'), @($Here, '<PACKAGE>'), @($env:USERPROFILE, '<USERPROFILE>'))
foreach ($pp in @(@($Samples, '<TEST-COPY-PARENT>'), @($CopyFrom, '<ORIGINAL-PARENT>'))) { if ($pp[0]) { try { $pairs += , @([IO.Path]::GetDirectoryName((Lexical $pp[0])), $pp[1]) } catch {} } }
foreach ($pair in $pairs) {
    if (-not $pair[0]) { continue }
    $vals = @(); try { $vals += Lexical $pair[0] } catch {}
    if ($pair[1] -eq '<TEST-COPY>' -and $samplesId) { $vals += $samplesId.Path }
    if ($pair[1] -eq '<ORIGINAL-FOLDER>' -and $fromId) { $vals += $fromId.Path }
    foreach ($v in @($vals | Where-Object { $_ -and $_.Length -gt 3 } | ForEach-Object { $_.TrimEnd('\') } | Sort-Object -Unique)) {
        foreach ($form in @($v, $v.Replace('\', '/'), $v.Replace('\', '\\'))) { $redact.Add(@($form, $pair[1])) }
    }
}
$script:RedactSorted = @($redact | Sort-Object { $_[0].Length } -Descending)
function Redact([string]$t) { foreach ($r in $script:RedactSorted) { $t = $t -ireplace [regex]::Escape($r[0]), $r[1] }; return $t }
function Leaks { $l = @(); foreach ($f in Get-ChildItem -LiteralPath $Ev -File) { $t = [IO.File]::ReadAllText($f.FullName); foreach ($r in $script:RedactSorted) { if ($t.IndexOf($r[0], [StringComparison]::OrdinalIgnoreCase) -ge 0) { $l += $f.Name; break } } }; return , $l }
function WriteSummary {
    $fail = @($script:Checks | Where-Object { $_.Status -eq 'FAIL' })
    $skipOpt = @($script:Checks | Where-Object { -not $_.Required -and $_.Status -eq 'SKIPPED' })
    $expected = @('executable verified', 'folders proven', 'disposable copy', 'fingerprint before', 'app self-test', 'quit self-test', 'trial folders', 'app session 1', 'reopen check', 'diagnose', 'fingerprint after', 'evidence redacted')
    $missing = @($expected | Where-Object { $n = $_; -not @($script:Checks | Where-Object { $_.Name -eq $n -and $_.Status -eq 'PASS' }).Count })
    if ($fail.Count) { $script:Verdict = "STOP - $($fail[0].Name): $($fail[0].Detail)" }
    elseif ($missing.Count) { $script:Verdict = "INCOMPLETE - required checks not passed: $($missing -join ', ')" }
    else {
        $script:Verdict = "CLEAN - all $($expected.Count) required checks passed"
        if ($skipOpt.Count) { $script:Verdict += "; SKIPPED (not passed): $(($skipOpt | ForEach-Object { $_.Name }) -join ', ')" }
    }
    if ($CiUsed.Count) { $script:Verdict += " [CI CONTROL RUN: $($CiUsed -join ', ')]" }
    $ci = 'none'; if ($CiUsed.Count) { $ci = $CiUsed -join ', ' }
    $s = @("verdict: $($script:Verdict)", "wrapper: P1a-Check.ps1 revision 2; run $Stamp", "ci_controls_used: $ci", '',
           'checks (PASS = done and passed; FAIL = done and failed; SKIPPED = not done, so not passed):')
    foreach ($c in $script:Checks) { $opt = ''; if (-not $c.Required) { $opt = ' (optional)' }; $s += ("{0,-7} {1}{2}: {3}" -f $c.Status, $c.Name, $opt, $c.Detail) }
    $s += ''; $s += 'log:'; $s += $script:Log
    [IO.File]::WriteAllText((Join-Path $Ev 'summary.txt'), (Redact ($s -join "`r`n")))
}
foreach ($f in Get-ChildItem -LiteralPath $Ev -File) { [IO.File]::WriteAllText($f.FullName, (Redact ([IO.File]::ReadAllText($f.FullName)))) }
$script:Checks.Add([pscustomobject]@{ Name = 'evidence redacted'; Status = 'PASS'; Detail = 'folder paths and the user profile replaced in every file, summary.txt included; changed files only as salted hashes'; Required = $true })
WriteSummary
$leaks = Leaks
if ($leaks.Count) {
    $last = $script:Checks[$script:Checks.Count - 1]; $last.Status = 'FAIL'; $last.Detail = "a folder path is still present in: $($leaks -join ', ') (no zip created)"
    WriteSummary
    Write-Host "RESULT: $(Redact $script:Verdict)" -ForegroundColor Red
    exit 1
}
$zip = Join-Path $Trial "Evidence\P1a-evidence-$Stamp.zip"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
[IO.Compression.ZipFile]::CreateFromDirectory($Ev, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
Write-Host ""
$col = 'Green'; if ($script:Verdict -like 'STOP*') { $col = 'Red' } elseif ($script:Verdict -like 'INCOMPLETE*') { $col = 'Yellow' }
Write-Host "RESULT: $($script:Verdict)" -ForegroundColor $col
if ($script:Verdict -like 'STOP*') { Write-Host 'Stop the trial here. Do not run it on any other folder. Send the evidence zip (or a photo of this screen) to Claude.' -ForegroundColor Red }
Write-Host "Evidence: $zip"
Write-Host "Folder paths are replaced by placeholders; changed files appear only as salted hashes (names stay in $Private)."
Write-Host 'App reports inside may name individual sound files: look through the zip before you share it.'
if ($script:Verdict -like 'STOP*') { exit 1 } elseif ($script:Verdict -like 'INCOMPLETE*') { exit 2 } else { exit 0 }
