<#
Uninstall of The Conduit for Windows (docs/PACKAGING.md "Uninstall"). Uses
the install record, marker protocol and link-safe removal. Removes ONLY what the installation
recorded in <folder>\gamedata\install_manifest.ini and the package's own files listed in <folder>\MANIFEST.txt,
never a path outside the install folder (except the recorded shortcuts, and only those that point into the
folder), never the target of a junction or symbolic link (links are removed as links), and never a game folder
that was used in place elsewhere. Run by the uninstall wizard (setup.exe --uninstall), which starts it from a copy
in %TEMP%; it also works from a console:

  powershell -ExecutionPolicy Bypass -File uninstall.ps1 -Root "D:\Games\The Conduit" -Keep saves,game

-Keep: what stays (comma-separated; "none" = nothing): saves (the user folder: the game's NAND with your saves and
  settings), game (your extracted game files in gamedata\extracted). The program itself (the package's files,
  build\, generated\, play.cmd, the icon, the setup logs) is always removed, and so are the shortcuts and the
  Settings > Apps entry. When something is kept, the folder stays with README-kept.txt; otherwise it is removed.
-Wizard: marker lines for the wizard (as setup.ps1: ##LOG ##STEP ##PROGRESS ##STOP ##STOP+ ##RESULT ##DONE), implies
  -NonInteractive. ##RESULT keys: removed <text>, kept <one line per kept item>, readme <path>, rootgone 1.
Without -Wizard and -NonInteractive it lists what it will do and asks first.
#>
param(
    [Parameter(Mandatory)][string]$Root,
    [string]$Keep = 'saves,game',
    [string]$Log = '',
    [switch]$Wizard, [switch]$NonInteractive
)
$ErrorActionPreference = 'Stop'
if ($Wizard) {
    $NonInteractive = $true
    try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false } catch {}
}
$TitleId = 'RCJP8P'
$Steps = 4
if (-not $Log) { $Log = Join-Path $env:TEMP ("conduit_uninstall_{0}.log" -f (Get-Date -Format 'yyyyMMdd_HHmmss')) }
try { Start-Transcript -Path $Log -Append | Out-Null } catch {}
# (never inside the folder being removed)
Set-Location ([IO.Path]::GetTempPath())

function Say([string]$m) { Write-Host $m }
function Note([string]$m) { Write-Host $m -ForegroundColor Gray }
function Mark([string]$m) { if ($Wizard) { Write-Host "##$m" } }
$script:LastPct = -1
function Progress([double]$done, [double]$total) {
    if (-not $Wizard -or $total -le 0) { return }
    $pct = [int][Math]::Floor(100 * $done / $total)
    if ($pct -ne $script:LastPct) { $script:LastPct = $pct; Mark ("PROGRESS {0}/{1}" -f [int64]$done, [int64]$total) }
}
function Step([int]$n, [string]$title) {
    Write-Host ''
    Mark ("STEP {0}/{1} {2}" -f $n, $Steps, $title)
    Write-Host ("== Step {0}/{1}: {2}" -f $n, $Steps, $title) -ForegroundColor Cyan
}
function Fail([string]$m) {
    Write-Host ''
    if ($Wizard) {
        $lines = @($m -split "`r?`n")
        Mark "STOP $($lines[0])"
        foreach ($l in @($lines | Select-Object -Skip 1)) { Mark "STOP+ $l" }
    }
    Write-Host "UNINSTALL STOPPED: $m" -ForegroundColor Red
    Write-Host "The log is in $Log"
    try { Stop-Transcript | Out-Null } catch {}
    exit 1
}

# --- removal that never follows links ----------------------------------------
# Directory trees are walked by hand: a junction or symbolic link (file or folder) is removed as the link itself,
# its target is never entered (PowerShell 5.1's Remove-Item -Recurse can follow junctions). Read-only files are
# deleted with FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE, so the attribute of other hard links to the same
# file (a hard-linked copy of the game files) is not changed. \\?\ paths: build folders can exceed 260 characters.
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class WrcRemove {
    public static long Files, Dirs, Links, Bytes, Done;
    public static List<string> Errors = new List<string>();
    public static Action<long> OnFile;
    static string L(string p) { return p.StartsWith(@"\\?\") ? p : @"\\?\" + p; }
    public static bool IsLink(string p) {
        try { return (File.GetAttributes(L(p)) & FileAttributes.ReparsePoint) != 0; } catch { return false; }
    }
    public static bool Exists(string p) { try { File.GetAttributes(L(p)); return true; } catch { return false; } }
    // true when any folder from root (exclusive) down to p (inclusive) is a link: p is then not really inside root
    public static bool BehindLink(string root, string p) {
        string r = root.TrimEnd('\\'), cur = p.TrimEnd('\\');
        while (cur.Length > r.Length) {
            if (IsLink(cur) && cur != p.TrimEnd('\\')) return true;
            int i = cur.LastIndexOf('\\'); if (i < 0) break; cur = cur.Substring(0, i);
        }
        return false;
    }
    public static long Count(string p, out long bytes) {  // files and bytes, without entering links
        bytes = 0; long n = 0;
        try {
            var a = File.GetAttributes(L(p));
            if ((a & FileAttributes.ReparsePoint) != 0) return 1;
            if ((a & FileAttributes.Directory) == 0) { bytes = new FileInfo(L(p)).Length; return 1; }
            foreach (var e in Directory.EnumerateFileSystemEntries(L(p))) { long b; n += Count(e.Substring(4), out b); bytes += b; }
        } catch { }
        return n;
    }
    [StructLayout(LayoutKind.Sequential)] struct DispositionEx { public uint Flags; }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetFileInformationByHandle(SafeFileHandle h, int cls, ref DispositionEx info, uint size);
    static bool DeleteIgnoringReadOnly(string p) {
        // DELETE access, FILE_FLAG_OPEN_REPARSE_POINT; FileDispositionInfoEx (21): DELETE | POSIX_SEMANTICS | IGNORE_READONLY
        using (var h = CreateFileW(L(p), 0x00010000, 7, IntPtr.Zero, 3, 0x00200000, IntPtr.Zero)) {
            if (h.IsInvalid) return false;
            var d = new DispositionEx { Flags = 0x1 | 0x2 | 0x10 };
            return SetFileInformationByHandle(h, 21, ref d, 4);
        }
    }
    static void DeleteFile(string p, long size) {
        try { File.Delete(L(p)); }
        catch (UnauthorizedAccessException) { if (!DeleteIgnoringReadOnly(p)) throw; }
        Files++; Bytes += size; Done++;
        if (OnFile != null) OnFile(Done);
    }
    public static void Delete(string p) {
        try {
            var a = File.GetAttributes(L(p));
            if ((a & FileAttributes.ReparsePoint) != 0) {  // the link itself, never what it points to
                if ((a & FileAttributes.Directory) != 0) Directory.Delete(L(p), false); else DeleteFile(p, 0);
                Links++; Done++;
                if (OnFile != null) OnFile(Done);
                return;
            }
            if ((a & FileAttributes.Directory) == 0) { DeleteFile(p, new FileInfo(L(p)).Length); return; }
            foreach (var e in new List<string>(Directory.EnumerateFileSystemEntries(L(p)))) Delete(e.Substring(4));
            Directory.Delete(L(p), false);
            Dirs++;
        } catch (Exception ex) { Errors.Add(p + ": " + ex.Message); }
    }
    public static bool IsEmptyDir(string p) {
        try {
            var a = File.GetAttributes(L(p));
            if ((a & FileAttributes.Directory) == 0 || (a & FileAttributes.ReparsePoint) != 0) return false;
            using (var en = Directory.EnumerateFileSystemEntries(L(p)).GetEnumerator()) return !en.MoveNext();
        } catch { return false; }
    }
    public static void RemoveDir(string p) { try { Directory.Delete(L(p), false); } catch { } }
}
'@

# --- the install folder and its manifest ---------------------------------------------------------------
Mark "LOG $Log"
Write-Host 'The Conduit for Windows - uninstall' -ForegroundColor Green
Step 1 'Checking the folder'
if (-not (Test-Path -LiteralPath $Root -PathType Container)) { Fail "the folder $Root does not exist" }
$Root = [IO.Path]::GetFullPath($Root).TrimEnd('\')
Say "Install folder: $Root"
if ([WrcRemove]::IsLink($Root)) { Fail "$Root is a link (junction or symbolic link) to another folder: the uninstaller does not work through links. Remove the link in Explorer instead." }
$forbidden = @($env:SystemRoot, $env:ProgramFiles, ${env:ProgramFiles(x86)}, $env:USERPROFILE, [Environment]::GetFolderPath('Desktop'),
               [Environment]::GetFolderPath('MyDocuments'), (Join-Path $env:USERPROFILE 'Downloads')) | Where-Object { $_ }
if ($Root.Length -le 3 -or ($forbidden | Where-Object { $_.TrimEnd('\') -ieq $Root })) { Fail "$Root is a drive or a system folder: refusing to uninstall from it" }
$manifest = Join-Path $Root 'gamedata\install_manifest.ini'
$howto = "To remove the game by hand: delete the folder $Root (after copying out anything you want to keep: userdata holds the saves) and the ""The Conduit"" shortcuts."
if (-not (Test-Path -LiteralPath $manifest)) { Fail "there is no install record in this folder (gamedata\install_manifest.ini): it was not installed by this setup, or the record was deleted. Nothing was removed.`n$howto" }
if (-not ((Test-Path -LiteralPath (Join-Path $Root 'VERSION.txt')) -or (Test-Path -LiteralPath (Join-Path $Root 'MANIFEST.txt')))) {
    Fail "this folder has an install record but no VERSION.txt / MANIFEST.txt: it is not an installed package (a development folder?). Nothing was removed.`n$howto"
}
$ini = @{}
$cur = $null
foreach ($l in Get-Content -LiteralPath $manifest) {
    if ($l -match '^\s*\[(.+)\]\s*$') { $cur = $Matches[1].ToLowerInvariant(); if (-not $ini.ContainsKey($cur)) { $ini[$cur] = [ordered]@{} } }
    elseif ($cur -and $l -match '^([^=;#]+)=(.*)$') { $ini[$cur][$Matches[1].Trim()] = $Matches[2].Trim() }
}
if (-not $ini.ContainsKey('install') -or $ini['install']['title'] -ne $TitleId) { Fail "the install record $manifest is not one of The Conduit ($TitleId). Nothing was removed.`n$howto" }
$items = if ($ini.ContainsKey('items')) { $ini['items'] } else { [ordered]@{} }

# running copies of the game from this folder
$running = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -and $_.Path.StartsWith($Root + '\', [StringComparison]::OrdinalIgnoreCase) } catch { $false } })
if ($running) { Fail "the game is running from this folder: $(($running | ForEach-Object { "$($_.ProcessName).exe (process $($_.Id))" }) -join ', '). Close it, then press Retry." }

$keepSet = @{}
foreach ($k in ($Keep -split '[,; ]+' | Where-Object { $_ -and $_ -ne 'none' })) { $keepSet[$k.ToLowerInvariant()] = $true }
function Full([string]$p) { if ([IO.Path]::IsPathRooted($p)) { [IO.Path]::GetFullPath($p).TrimEnd('\') } else { [IO.Path]::GetFullPath((Join-Path $Root $p)).TrimEnd('\') } }
function Inside([string]$p) { $p.StartsWith($Root + '\', [StringComparison]::OrdinalIgnoreCase) }

# what goes, by category: item key -> category (program items always go)
$category = @{ build = 'program'; generated = 'program'; icon = 'program'; play = 'program'; log = 'program'; choices = 'program'
               verified = 'program'; import = 'program'; imported = 'program'; dolphintool = 'program'; dolphin = 'program'; user = 'saves'; game = 'game' }
$catName = @{ saves = 'saves and settings'; game = 'game files' }
$plan = New-Object System.Collections.Generic.List[object]   # paths to remove
$kept = New-Object System.Collections.Generic.List[string]   # lines for README-kept / the result
foreach ($k in $items.Keys) {
    $v = $items[$k]
    if (-not $v) { continue }
    if ($k -eq 'game_external') { $kept.Add("game files used in place (never touched): $v"); continue }
    $cat = $category[$k]
    if (-not $cat) { Note "unknown entry in the install record, left alone: $k=$v"; continue }
    $paths = @()
    if ($v -match '[*?]') {  # a file pattern in one folder (the setup logs)
        $dir = Full (Split-Path $v -Parent)
        if ((Inside $dir) -and (Test-Path -LiteralPath $dir)) { $paths = @(Get-ChildItem -LiteralPath $dir -Filter (Split-Path $v -Leaf) -File -Force | ForEach-Object { $_.FullName }) }
    } else { $paths = @(Full $v) }
    foreach ($p in $paths) {
        if (-not (Inside $p)) { $kept.Add("$cat outside the install folder (never touched): $p"); continue }
        if ([WrcRemove]::BehindLink($Root, $p)) { $kept.Add("$cat behind a link (never followed): $p"); continue }
        if (-not [WrcRemove]::Exists($p)) { continue }
        if ($cat -ne 'program' -and $keepSet.ContainsKey($cat)) { $kept.Add("$($catName[$cat]): $p"); continue }
        $plan.Add([pscustomobject]@{ cat = $cat; path = $p })
    }
}
# the package's own files (MANIFEST.txt: "<size>`t<path>" per file, written by make_package.ps1)
$pkgList = Join-Path $Root 'MANIFEST.txt'
$pkgFiles = @()
if (Test-Path -LiteralPath $pkgList) {
    foreach ($l in Get-Content -LiteralPath $pkgList) {
        if ($l -match '^\s*#' -or $l -notmatch "^\d+`t(.+)$") { continue }
        $p = Full $Matches[1]
        if ((Inside $p) -and -not [WrcRemove]::BehindLink($Root, $p) -and [WrcRemove]::Exists($p)) { $pkgFiles += $p }
    }
    $pkgFiles += $pkgList
} else { Note 'no MANIFEST.txt: the package''s own files (tools, runtime, docs ...) stay; delete the folder by hand afterwards' }

$total = 0; $bytes = [int64]0
foreach ($e in $plan) { $b = [int64]0; $total += [WrcRemove]::Count($e.path, [ref]$b); $bytes += $b }
$total += $pkgFiles.Count
Say ("To remove: {0} items of the install record and {1} files of the package ({2:N0} files, {3:N1} GB in all)" -f $plan.Count, $pkgFiles.Count, $total, ($bytes / 1GB))
foreach ($e in $plan) { Say "  $($e.cat): $($e.path)" }
if ($kept.Count) { Say 'Kept:'; foreach ($k in $kept) { Say "  $k" } }
if (-not $NonInteractive) {
    if ((Read-Host 'Remove these now? [y/N]').Trim() -notmatch '^[yY]') { Fail 'cancelled: nothing was removed' }
}

Step 2 'Removing files'
[WrcRemove]::OnFile = [Action[long]] { param($n) Progress $n $total }
$dirsTouched = @{}
foreach ($e in $plan) {
    Say "removing $($e.path) ..."
    $before = [WrcRemove]::Errors.Count
    [WrcRemove]::Delete($e.path)
    if ([WrcRemove]::Errors.Count -gt $before) { Say "  could not remove everything: $([WrcRemove]::Errors[$before])" }
    $dirsTouched[(Split-Path $e.path -Parent)] = $true
}
if ($pkgFiles.Count) { Say "removing the program's files ($($pkgFiles.Count)) ..." }
foreach ($p in $pkgFiles) { [WrcRemove]::Delete($p); $dirsTouched[(Split-Path $p -Parent)] = $true }
# empty folders the removed items leave, up to the install folder (never the install folder itself here)
foreach ($d in @($dirsTouched.Keys | Sort-Object Length -Descending)) {
    $cur = $d
    while ((Inside $cur) -and [WrcRemove]::IsEmptyDir($cur)) { [WrcRemove]::RemoveDir($cur); $cur = Split-Path $cur -Parent }
}
$errs = [WrcRemove]::Errors
Say ("removed {0:N0} files, {1:N0} folders and {2} links ({3:N1} GB)" -f [WrcRemove]::Files, [WrcRemove]::Dirs, [WrcRemove]::Links, ([WrcRemove]::Bytes / 1GB))
if ($errs.Count) {
    Fail ("{0} files or folders could not be removed (in use, or no permission). The install record, the shortcuts and the Settings > Apps entry stay, so that Retry can finish the job.`n  {1}" -f $errs.Count, (@($errs | Select-Object -First 12) -join "`n  "))
}

Step 3 'Shortcuts and the Settings > Apps entry'
if ($ini.ContainsKey('shortcuts')) {
    $ws = New-Object -ComObject WScript.Shell
    foreach ($k in $ini['shortcuts'].Keys) {
        $lnk = $ini['shortcuts'][$k]
        if (-not $lnk -or -not (Test-Path -LiteralPath $lnk -PathType Leaf) -or $lnk -notlike '*.lnk') { continue }
        $sc = $null
        try { $sc = $ws.CreateShortcut($lnk) } catch {}
        # ours: the target is inside the folder, or cmd.exe starting this folder's play.cmd (PC additions turned off)
        $target = if ($sc) { $sc.TargetPath } else { '' }
        $mine = [bool]($target -and (Inside ([IO.Path]::GetFullPath($target))))
        if (-not $mine -and $sc -and $target -like '*\cmd.exe' -and $sc.Arguments -match '"([^"]+)"') { $mine = Inside ([IO.Path]::GetFullPath($Matches[1])) }
        if ($mine) { Remove-Item -LiteralPath $lnk -Force; Say "shortcut removed: $lnk" }
        else { Say "shortcut left alone (it points elsewhere: $target): $lnk" }
    }
}
if ($ini.ContainsKey('registry') -and $ini['registry']['key']) {
    $rk = 'HKCU:\' + $ini['registry']['key'].TrimStart('\')
    if ($ini['registry']['key'] -notlike 'Software\Microsoft\Windows\CurrentVersion\Uninstall\*') { Say "registry entry left alone (not an uninstall entry): $rk" }
    elseif (Test-Path $rk) {
        $loc = (Get-ItemProperty -LiteralPath $rk -ErrorAction SilentlyContinue).InstallLocation
        if ($loc -and ([IO.Path]::GetFullPath($loc).TrimEnd('\') -ieq $Root)) { Remove-Item -LiteralPath $rk -Recurse -Force; Say "Settings > Apps entry removed: $rk" }
        else { Say "Settings > Apps entry left alone (it belongs to another folder: $loc)" }
    }
}

Step 4 'Finishing'
[WrcRemove]::Delete($manifest)
# a README-kept.txt of an earlier uninstall (this folder was installed into again) is ours: written anew below if
# something is kept, otherwise it would keep the folder alive on its own
$oldReadme = Join-Path $Root 'README-kept.txt'
if ([WrcRemove]::Exists($oldReadme) -and -not [WrcRemove]::IsLink($oldReadme)) { [WrcRemove]::Delete($oldReadme) }
$gd = Join-Path $Root 'gamedata'
if ([WrcRemove]::IsEmptyDir($gd)) { [WrcRemove]::RemoveDir($gd) }
$left = @(Get-ChildItem -LiteralPath $Root -Force -ErrorAction SilentlyContinue)
Mark ("RESULT removed {0:N0} files, {1:N1} GB" -f [WrcRemove]::Files, ([WrcRemove]::Bytes / 1GB))
foreach ($k in $kept) { Mark "RESULT kept $k" }
if (-not $left) {
    [WrcRemove]::RemoveDir($Root)
    if (-not (Test-Path -LiteralPath $Root)) { Say "the folder $Root is removed"; Mark 'RESULT rootgone 1' }
} else {
    $readme = Join-Path $Root 'README-kept.txt'
    $txt = @(
        'The Conduit for Windows was uninstalled from this folder.',
        "($(Get-Date -Format 'yyyy-MM-dd HH:mm'); the program, its build and the shortcuts are gone.)",
        '',
        'What is still here, because you chose to keep it:'
    ) + @($kept | Where-Object { $_.IndexOf($Root, [StringComparison]::OrdinalIgnoreCase) -ge 0 } | ForEach-Object { "  $_" }) + @(
        '',
        'Everything in this folder:'
    ) + @($left | ForEach-Object { "  $($_.Name)$(if ($_.PSIsContainer) { '\' })" }) + @(
        '',
        'userdata\             your saves and settings (the game''s NAND: nand\title\00010000\52434a50)',
        'gamedata\extracted\   your extracted game files',
        '',
        'To install again: unpack the package into this folder and run setup.exe; it finds and reuses these files.',
        'To remove them too: delete this folder. They are your own copy of the game: never share them.'
    )
    [IO.File]::WriteAllLines($readme, [string[]]$txt, (New-Object Text.UTF8Encoding $true))
    Say "kept: $Root (see README-kept.txt)"
    Mark "RESULT readme $readme"
}
Write-Host ''
Write-Host 'Uninstall complete.' -ForegroundColor Green
Mark 'DONE'
try { Stop-Transcript | Out-Null } catch {}
exit 0
