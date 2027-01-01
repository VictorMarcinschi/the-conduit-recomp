<#
Setup of The Conduit for Windows (Wii, PAL RCJP8P or USA RCJE8P): from your own copy of the game to a playable game,
all built on this PC (docs/PACKAGING.md). Nothing from the disc is part of this project: the setup checks your
files, recompiles the game's code and builds the executable locally. It never decrypts and holds no keys: disc images
are extracted by your own DolphinTool.exe (it comes with Dolphin, see INSTALL.txt; gamefiles.ps1).

  setup.cmd                                     (uses gamedata\extracted, or asks for your copy)
  setup.cmd -Game "E:\dumps\The Conduit.iso"     (a disc image: .iso .wbfs .rvz .wia .gcz .ciso)
  setup.cmd -Game "E:\dumps\The Conduit.7z"      (.zip .7z .rar holding an image or the extracted folder)
  setup.cmd -GameFolder E:\dumps\RCJP8P         (copied into gamedata\extracted, then checked)
  setup.cmd -GameFolder E:\dumps\RCJP8P -InPlace (read where it is; that folder must then stay)

Options: -DolphinTool <path of DolphinTool.exe or its folder> (for disc images; found by itself where Dolphin is installed)
  -InstallTools vs,vulkan,dolphin   downloads and installs those that are missing (buildtools.ps1); vs and vulkan need
  -AcceptLicenses vs,vulkan         too: you accept the Microsoft Visual Studio and the Vulkan SDK licence terms
  -ToolsOnly                        only checks (and installs) the build tools
  -UserDir userdata  -Jobs <n> (parallel compiles; default from the memory)  -NoShortcut
  -NonInteractive (fail instead of asking)  -SkipBuild (reuse an existing build)
  -NoTuned  builds the game code without the recorded play that makes it faster (docs/PERFORMANCE.md)
  -PcOff <list>  PC additions to turn off in the shortcut (play.cmd): fps,res,fullscreen,bodies,
                 frames,present,preload,shaders,idle,quit or all.
                 Default: none, so the game's own PC defaults apply (60 fps, resolution fit to the display,
                 fullscreen, dead enemies stay, frames in flight, frames shown when made: launcher/main.cpp
                 apply_pc_defaults).
  -PcOn <list>   ray-traced extras to turn on in the shortcut: ao,gi,shadows (gi needs ao). Default: none.
  -ResScale <auto|720p|1080p|1440p|4k|1..8>  a fixed internal resolution instead of auto (play.cmd)
Every step is idempotent: run it again after fixing whatever it stopped at; finished steps are skipped.

-Wizard: run as the engine of the installation wizard (setup.exe, tools\wizard). Implies -NonInteractive,
writes UTF-8 and adds marker lines to the normal output (docs/PACKAGING.md "Marker protocol"):
  ##LOG <path>  ##STEP <n>/<total> <title>  ##PROGRESS <done>/<total> | ##PROGRESS -  (busy, no count)
  ##STOP <what>  ##STOP+ <more text>   (exit 1)
  ##RESULT exe|args|workdir|icon|target|targetargs <value>   ##DONE   (exit 0)
-Launcher: run as RecompLauncher's setup step (TheConduit.exe --prepare, recomplauncher.json; docs/PACKAGING.md
"RecompLauncher"). The wizard's engine without a window and without shortcuts, printing "progress <0..1> <text>"
lines instead of the marker lines, the reason last when it stops, "wrong-input game <reason>" when the game files
are wrong, and "progress 1 Already built" (exit 0) when this release was built before from the same files. Saves
go to %RECOMPLAUNCHER_DATA%\user when that is set.
The setup records what it creates in gamedata\install_manifest.ini (the uninstaller removes only what is listed
there; tools\installer\uninstall.ps1).
#>
param(
    [Alias('Game')][string]$GameFolder = '', [switch]$InPlace, [string]$DolphinTool = '',
    [string]$InstallTools = '', [string]$AcceptLicenses = '', [switch]$ToolsOnly,
    [string]$UserDir = 'userdata', [int]$Jobs = 0,
    [switch]$NoShortcut, [switch]$NonInteractive, [switch]$SkipBuild, [switch]$NoTuned,
    [string]$PcOff = '', [string]$PcOn = '', [string]$ResScale = 'auto',
    [switch]$Wizard, [switch]$Launcher
)
$ErrorActionPreference = 'Stop'
if ($Launcher) {  # RecompLauncher's setup step: the wizard's engine, no window, no shortcuts
    $Wizard = $true
    $NoShortcut = $true
    if ($env:RECOMPLAUNCHER_DATA -and $UserDir -eq 'userdata') { $UserDir = Join-Path $env:RECOMPLAUNCHER_DATA 'user' }
}
if ($Wizard) {
    $NonInteractive = $true
    try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false } catch {}
}
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location -LiteralPath $Repo  # (everywhere -LiteralPath: [ ] in a folder name are wildcards otherwise)
$TitleId = 'RCJP8P'
$GameName = 'The Conduit'
$HashList = Join-Path $Repo 'tools\recomp\config\RCJP8P\extract_sha1.txt'
$Gamedata = Join-Path $Repo 'gamedata'
$Extracted = Join-Path $Gamedata 'extracted'
$BuildDir = Join-Path $Repo 'build\release'
$Exe = Join-Path $BuildDir 'conduit.exe'
$Steps = 6

New-Item -ItemType Directory -Force $Gamedata | Out-Null
$LogFile = Join-Path $Gamedata ("setup_{0}.log" -f (Get-Date -Format 'yyyyMMdd_HHmmss'))
try { Start-Transcript -LiteralPath $LogFile -Append | Out-Null } catch {}

function Say([string]$m) { Write-Host $m }
function Note([string]$m) { Write-Host $m -ForegroundColor Gray }
function Todo([string]$m) { Write-Host $m -ForegroundColor Yellow }
# marker lines for the wizard (-Wizard only; one line each, the wizard hides them from its terminal view)
function Mark([string]$m) {
    if ($Launcher) { Launcher-Line $m; return }
    if ($Wizard) { Write-Host "##$m" }
}
# RecompLauncher's protocol (docs/PACKAGING.md "RecompLauncher"): "progress <0..1> <text>", one per step and percent
$script:StepN = 0; $script:StepTitle = ''
function Launcher-Progress([double]$f, [string]$text) {
    Write-Host ("progress {0} {1}" -f $f.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture), $text)
}
function Launcher-Line([string]$m) {
    if ($m -match '^STEP (\d+)/(\d+) (.*)$') {
        $script:StepN = [int]$Matches[1]; $script:StepTitle = $Matches[3]
        Launcher-Progress (($script:StepN - 1) / $Steps) $script:StepTitle
    } elseif ($m -match '^PROGRESS (\d+)/(\d+)$' -and [double]$Matches[2] -gt 0) {
        Launcher-Progress ((($script:StepN - 1) + [double]$Matches[1] / [double]$Matches[2]) / $Steps) $script:StepTitle
    } elseif ($m -eq 'DONE') { Launcher-Progress 1 'Ready to play' }
}
function Again { if ($Launcher) { 'press Set Up again' } elseif ($Wizard) { 'press Retry' } else { 'run setup.cmd again' } }
$script:LastPct = -1
function Progress([double]$done, [double]$total) {  # at most one marker per percent
    if (-not $Wizard -or $total -le 0) { return }
    $pct = [int][Math]::Floor(100 * $done / $total)
    if ($pct -ne $script:LastPct) { $script:LastPct = $pct; Mark ("PROGRESS {0}/{1}" -f [int64]$done, [int64]$total) }
}
function Busy { $script:LastPct = -1; Mark 'PROGRESS -' }
function Step([int]$n, [string]$title, [string]$what) {
    Write-Host ''
    Mark ("STEP {0}/{1} {2}" -f $n, $Steps, $title)
    Write-Host ("== Step {0}/{1}: {2}" -f $n, $Steps, $title) -ForegroundColor Cyan
    if ($what) { Note $what }
}
function Fail([string]$m) {
    Clear-Staging
    Write-Host ''
    if ($Launcher) {
        Write-Host "Nothing is lost: fix the problem and press Set Up again. Finished steps are skipped. Full log: $LogFile"
        Write-Host "SETUP STOPPED: $m"
        try { Stop-Transcript | Out-Null } catch {}
        exit 1
    }
    if ($Wizard) {
        $lines = @($m -split "`r?`n")
        Mark "STOP $($lines[0])"
        foreach ($l in @($lines | Select-Object -Skip 1)) { Mark "STOP+ $l" }
    }
    Write-Host "SETUP STOPPED: $m" -ForegroundColor Red
    Write-Host ''
    if ($Wizard) { Write-Host 'Nothing is lost: fix the problem and press Retry. Finished steps are skipped.' -ForegroundColor Yellow }
    else { Write-Host 'Nothing is lost: fix the problem above and run setup.cmd again. Finished steps are skipped.' -ForegroundColor Yellow }
    Write-Host "The full setup log is in $LogFile"
    try { Stop-Transcript | Out-Null } catch {}
    exit 1
}
# the player's game files are wrong: RecompLauncher asks for them again (wrong-input), then the usual stop
function Fail-Input([string]$m, [string]$id = 'game') {
    if ($Launcher) { Write-Host ("wrong-input $id {0}" -f (($m -split "`r?`n")[0])) }
    Fail $m
}
# runs a program, shows its output and turns progress it prints into ##PROGRESS markers.
# $Pattern: regex with a 'd' group (done) and a 't' group (total).
# (stderr is not redirected: PowerShell 5.1 would turn its lines into errors; it reaches the wizard directly)
function Invoke-Shown([string]$exe, [string[]]$argv, [string]$Pattern = '') {
    Busy
    & $exe @argv | ForEach-Object {
        $line = "$_"
        if ($Pattern -and $line -match $Pattern) { Progress ([double]$Matches.d) ([double]$Matches.t) }
        $line
    } | Out-Host
    return $LASTEXITCODE
}
function Ask([string]$q) {
    if ($NonInteractive) { Fail "$q (not given; -NonInteractive)" }
    return (Read-Host $q).Trim().Trim('"')
}
function Confirm([string]$q) {
    if ($NonInteractive) { return $true }
    return (Read-Host "$q [Y/n]").Trim() -notmatch '^[nN]'
}
function Abs([string]$p) { if ([IO.Path]::IsPathRooted($p)) { [IO.Path]::GetFullPath($p) } else { [IO.Path]::GetFullPath((Join-Path $Repo $p)) } }
function Inside-Repo([string]$p) {
    try { return [IO.Path]::GetFullPath($p).TrimEnd('\').StartsWith($Repo.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase) } catch { return $false }
}
function Rel([string]$p) {  # relative to this folder when inside it
    $f = [IO.Path]::GetFullPath($p).TrimEnd('\')
    if (Inside-Repo $f) { return $f.Substring($Repo.TrimEnd('\').Length + 1) }
    return $f
}
function Free-GB([string]$path) {
    try { $d = (Get-Item -LiteralPath $path).PSDrive; return [math]::Round($d.Free / 1GB, 1) } catch { return -1 }
}

# --- install manifest: what this setup created (gamedata\install_manifest.ini, UTF-16 like the Windows INI API) -----
# [install] title / version / root / date; [items] what the uninstaller may remove (paths relative to this folder;
# an absolute path = outside it, recorded for information and never removed); [shortcuts] / [registry] are added by
# the wizard's last page (or step 6 here when it makes the shortcuts).
$ManifestFile = Join-Path $Gamedata 'install_manifest.ini'
function Record([string]$section, [string]$k, [string]$v) {
    $ini = [ordered]@{}
    $cur = $null
    if (Test-Path -LiteralPath $ManifestFile) {
        foreach ($l in Get-Content -LiteralPath $ManifestFile) {
            if ($l -match '^\s*\[(.+)\]\s*$') { $cur = $Matches[1]; if (-not $ini.Contains($cur)) { $ini[$cur] = [ordered]@{} } }
            elseif ($cur -and $l -match '^([^=;#]+)=(.*)$') { $ini[$cur][$Matches[1].Trim()] = $Matches[2] }
        }
    }
    if (-not $ini.Contains($section)) { $ini[$section] = [ordered]@{} }
    $ini[$section][$k] = $v
    $out = foreach ($s in $ini.Keys) { "[$s]"; foreach ($kk in $ini[$s].Keys) { "$kk=$($ini[$s][$kk])" }; '' }
    Set-Content -LiteralPath $ManifestFile -Value $out -Encoding Unicode
}

# --- native helpers: CPU features, and the shortcut icon from the user's own opening.bnr ---------------------------
# opening.bnr (WiiBrew "Opening.bnr"): an IMET header, then a U8 archive with meta\icon.bin; icon.bin is an IMD5
# header + LZ77 (type 0x10) data holding another U8 archive with arc\timg\*.tpl. TPL images (YAGCD / WiiBrew "TPL"):
# 4x4 / 4x4 / 4x4 tiles of RGB565 (4), RGB5A3 (5) or RGBA8 (6, two 32-byte halves AR / GB). The icon is drawn from
# the user's disc at install time and kept in gamedata\ (never packaged).
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.IO;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class WrcSetup {
    [DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint feature);
    static uint BE32(byte[] b, int o) { return (uint)(b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]); }
    static int BE16(byte[] b, int o) { return b[o] << 8 | b[o + 1]; }
    static int FindU8(byte[] b, int from) {
        for (int i = from; i + 4 <= b.Length; i++) if (b[i] == 0x55 && b[i + 1] == 0xAA && b[i + 2] == 0x38 && b[i + 3] == 0x2D) return i;
        return -1;
    }
    // a file of a U8 archive by its name (any folder), or null
    static byte[] U8File(byte[] b, int bas, string name) {
        int root = bas + (int)BE32(b, bas + 4);
        int n = (int)BE32(b, root + 8);
        int strings = root + n * 12;
        for (int i = 1; i < n; i++) {
            int e = root + i * 12;
            if (b[e] != 0) continue;  // a folder
            int no = (b[e + 1] << 16 | b[e + 2] << 8 | b[e + 3]);
            int s = strings + no, z = s;
            while (z < b.Length && b[z] != 0) z++;
            string nm = System.Text.Encoding.ASCII.GetString(b, s, z - s);
            if (!string.Equals(nm, name, StringComparison.OrdinalIgnoreCase)) continue;
            int off = (int)BE32(b, e + 4), size = (int)BE32(b, e + 8);
            var r = new byte[size];
            Array.Copy(b, bas + off, r, 0, size);
            return r;
        }
        return null;
    }
    static byte[] Lz77(byte[] b, int p) {
        if (b[p] != 0x10) throw new Exception("not LZ77 type 0x10");
        int n = b[p + 1] | b[p + 2] << 8 | b[p + 3] << 16;
        var o = new byte[n];
        int q = 0;
        p += 4;
        while (q < n) {
            int f = b[p++];
            for (int k = 0; k < 8 && q < n; k++) {
                if ((f & (0x80 >> k)) != 0) {
                    int x = b[p] << 8 | b[p + 1]; p += 2;
                    int len = (x >> 12) + 3, dist = (x & 0xFFF) + 1;
                    for (int j = 0; j < len && q < n; j++, q++) o[q] = o[q - dist];
                } else o[q++] = b[p++];
            }
        }
        return o;
    }
    static Bitmap Tpl(byte[] t) {
        if (BE32(t, 0) != 0x0020AF30) return null;
        int tab = (int)BE32(t, 8);
        int hdr = (int)BE32(t, tab);
        int h = BE16(t, hdr), w = BE16(t, hdr + 2);
        uint fmt = BE32(t, hdr + 4);
        int data = (int)BE32(t, hdr + 8);
        if (fmt < 4 || fmt > 6 || w <= 0 || h <= 0) return null;
        var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb);
        int p = data;
        for (int by = 0; by < h; by += 4)
            for (int bx = 0; bx < w; bx += 4) {
                if (fmt == 6) {  // RGBA8: 16 AR pairs, then 16 GB pairs
                    for (int i = 0; i < 16; i++) {
                        int x = bx + (i & 3), y = by + (i >> 2);
                        int a = t[p + i * 2], r = t[p + i * 2 + 1], g = t[p + 32 + i * 2], bl = t[p + 32 + i * 2 + 1];
                        if (x < w && y < h) bmp.SetPixel(x, y, Color.FromArgb(a, r, g, bl));
                    }
                    p += 64;
                    continue;
                }
                for (int i = 0; i < 16; i++) {
                    int x = bx + (i & 3), y = by + (i >> 2);
                    int v = BE16(t, p); p += 2;
                    int a, r, g, bl;
                    if (fmt == 4) { a = 255; r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; bl = (v & 31) * 255 / 31; }
                    else if ((v & 0x8000) != 0) { a = 255; r = ((v >> 10) & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; bl = (v & 31) * 255 / 31; }
                    else { a = ((v >> 12) & 7) * 255 / 7; r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; bl = (v & 15) * 17; }
                    if (x < w && y < h) bmp.SetPixel(x, y, Color.FromArgb(a, r, g, bl));
                }
            }
        return bmp;
    }
    // opening.bnr -> a 256x256 PNG icon (.ico); returns the TPL name it used
    public static string BannerIcon(string bnr, string ico, string[] names) {
        byte[] b = File.ReadAllBytes(bnr);
        int u8 = FindU8(b, 0);
        if (u8 < 0) throw new Exception("no U8 archive in " + bnr);
        byte[] icon = U8File(b, u8, "icon.bin");
        if (icon == null) throw new Exception("no icon.bin in the banner");
        int p = 0;
        if (icon.Length > 4 && icon[0] == 'I' && icon[1] == 'M' && icon[2] == 'D' && icon[3] == '5') p = 0x20;
        if (icon[p] == 'L' && icon[p + 1] == 'Z' && icon[p + 2] == '7' && icon[p + 3] == '7') p += 4;
        byte[] arc = icon[p] == 0x10 ? Lz77(icon, p) : icon;
        int inner = FindU8(arc, 0);
        if (inner < 0) throw new Exception("no archive in icon.bin");
        foreach (string n in names) {
            byte[] t = U8File(arc, inner, n);
            if (t == null) continue;
            using (Bitmap src = Tpl(t)) {
                if (src == null) continue;
                using (var bmp = new Bitmap(256, 256, PixelFormat.Format32bppArgb))
                using (var g = Graphics.FromImage(bmp)) {
                    g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.HighQualityBicubic;
                    g.PixelOffsetMode = System.Drawing.Drawing2D.PixelOffsetMode.HighQuality;
                    float f = Math.Min(256f / src.Width, 256f / src.Height);
                    int w = (int)(src.Width * f), h = (int)(src.Height * f);
                    g.DrawImage(src, (256 - w) / 2, (256 - h) / 2, w, h);
                    var png = new MemoryStream();
                    bmp.Save(png, ImageFormat.Png);
                    byte[] d = png.ToArray();
                    using (var o = new BinaryWriter(File.Create(ico))) {
                        o.Write((ushort)0); o.Write((ushort)1); o.Write((ushort)1);       // ICONDIR: one image
                        o.Write((byte)0); o.Write((byte)0); o.Write((byte)0); o.Write((byte)0);  // 256 x 256
                        o.Write((ushort)1); o.Write((ushort)32); o.Write((uint)d.Length); o.Write((uint)22);
                        o.Write(d);
                    }
                }
            }
            return n;
        }
        throw new Exception("no usable TPL image in icon.bin");
    }
}
'@

# --- the expected game files: tools\recomp\config\<game ID>\extract_sha1.txt ("<sha1> <size> <path>", hashes only) ---
# The USA disc (RCJE8P) has the same main.dol as the European one; CDGame.txt, boot.bin and fst.bin differ.
function Read-HashList([string]$file) {
    foreach ($line in Get-Content -LiteralPath $file) {
        if ($line -match '^\s*#' -or -not $line.Trim()) { continue }
        $w = $line -split '\s+', 3
        [pscustomobject]@{ sha = $w[0].ToUpperInvariant(); size = [int64]$w[1]; path = $w[2].Trim() }
    }
}
$expect = @(Read-HashList $HashList)
$expBytes = [int64](($expect | Measure-Object size -Sum).Sum)
$dolExp = $expect | Where-Object { $_.path -eq 'sys/main.dol' } | Select-Object -First 1

# the folder that holds sys\main.dol: the folder itself, DATA\ below it, or any one folder below it
function Find-GameRoot([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return $null }
    $dir = (Resolve-Path -LiteralPath $dir).Path.TrimEnd('\')
    if (Test-Path -LiteralPath (Join-Path $dir 'sys\main.dol')) { return $dir }
    foreach ($d in @(Get-ChildItem -LiteralPath $dir -Directory -ErrorAction SilentlyContinue | Sort-Object { $_.Name -ne 'DATA' })) {
        if (Test-Path -LiteralPath (Join-Path $d.FullName 'sys\main.dol')) { return $d.FullName }
    }
    return $null
}
function Test-GameId([string]$root) {
    $boot = Join-Path $root 'sys\boot.bin'
    if (-not (Test-Path -LiteralPath $boot)) { return '' }
    $b = [byte[]]::new(6)
    $fs = [IO.File]::OpenRead($boot); try { [void]$fs.Read($b, 0, 6) } finally { $fs.Close() }
    return [Text.Encoding]::ASCII.GetString($b)
}
. (Join-Path $PSScriptRoot 'gamefiles.ps1')   # disc images and archives
. (Join-Path $PSScriptRoot 'buildtools.ps1')  # downloads and installs missing build tools

# built for this release from these game files before? (RecompLauncher runs the setup step after every new release;
# with no game folder given, a finished build of the same release and the same verified files is kept as it is)
$ReleaseStamp = Join-Path $BuildDir 'wrc_release_stamp.txt'
$VersionFile = Join-Path $Repo 'VERSION.txt'
$VerifiedFile = Join-Path $Gamedata 'setup_verified.txt'
function Release-Stamp {
    $v = if (Test-Path -LiteralPath $VersionFile) { (Get-Content -LiteralPath $VersionFile -Raw).Trim() } else { 'source tree' }
    $g = if (Test-Path -LiteralPath $VerifiedFile) { (Get-Content -LiteralPath $VerifiedFile -Raw).Trim() } else { '' }
    return "$v`n$g"
}
if ($Launcher -and -not $GameFolder -and (Test-Path -LiteralPath $Exe) -and (Test-Path -LiteralPath $ReleaseStamp) -and
    (Test-Path -LiteralPath $VerifiedFile) -and ((Get-Content -LiteralPath $ReleaseStamp -Raw).Trim() -eq (Release-Stamp))) {
    Launcher-Progress 1 'Already built'
    try { Stop-Transcript | Out-Null } catch {}
    exit 0
}

# =====================================================================================================
Mark "LOG $LogFile"
Write-Host "$GameName for Windows - setup" -ForegroundColor Green
Say "Project folder: $Repo"
Say 'Everything is built on this PC from your own game files; nothing is uploaded, and build tools are downloaded only if you ask for it.'
Say "Setup log: $LogFile"
Say ''
Say 'The setup goes through these steps (finished ones are skipped when you run it again):'
Say '  1  check this computer                         (seconds)'
Say '  2  check Visual Studio and the Vulkan SDK,     (a few minutes)'
Say '     build the recompiler'
Say '  3  your game files: extract or copy, verify    (one to a few minutes)'
Say '  4  recompile the game code                     (seconds)'
Say '  5  build the game                              (2-10 minutes, depending on the CPU)'
Say '  6  icon, play.cmd and shortcuts                (seconds)'
Say ''
Say 'Before you start, have ready:'
Say '  - Visual Studio 2022 or newer with the C++ workload, Clang and CMake tools; the Vulkan SDK'
Say '  - your own copy of The Conduit (PAL RCJP8P or USA RCJE8P): a disc image (then also Dolphin, for its DolphinTool.exe),'
Say '    the extracted DATA partition, or a .zip / .7z / .rar with either'
Record 'install' 'title' $TitleId
Record 'install' 'root' $Repo
$ver = Join-Path $Repo 'VERSION.txt'
Record 'install' 'version' $(if (Test-Path -LiteralPath $ver) { (Get-Content -LiteralPath $ver -TotalCount 1) } else { 'development folder' })
Record 'install' 'date' (Get-Date -Format 'yyyy-MM-dd HH:mm')
Record 'items' 'log' 'gamedata\setup_*.log'            # (also the wizard's setup_wizard_<date>.log)
Record 'items' 'choices' 'gamedata\setup_wizard.ini'   # (the wizard's remembered choices)

Step 1 'Checking this computer' 'Windows 64-bit, a CPU with AVX2 and FMA, enough memory and disk space, a Vulkan graphics card.'
if (-not [Environment]::Is64BitOperatingSystem) { Fail 'Windows is 32-bit. The game needs 64-bit Windows 10 or 11.' }
$os = (Get-CimInstance Win32_OperatingSystem)
Say "Windows: $($os.Caption) ($($os.Version))"
$cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1)
$avx2 = [WrcSetup]::IsProcessorFeaturePresent(40)  # PF_AVX2_INSTRUCTIONS_AVAILABLE (FMA3 comes with every AVX2 CPU)
Say "CPU: $($cpu.Name.Trim()), $($cpu.NumberOfLogicalProcessors) threads, AVX2 $(if ($avx2) { 'yes' } else { 'NO' })"
if (-not $avx2) { Fail 'this CPU has no AVX2. The game is built for AVX2 + FMA3 CPUs (Intel Haswell / AMD Zen, 2013 and newer).' }
$ramGB = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
Say "Memory: $ramGB GB"
if ($Jobs -le 0) { $Jobs = [Math]::Max(1, [Math]::Min([int]$cpu.NumberOfLogicalProcessors, [int][Math]::Floor($ramGB / 3))) }
Say "Parallel compiles: $Jobs (-Jobs <n> changes it)"
$gpus = @(Get-CimInstance Win32_VideoController | Where-Object { $_.Name } | ForEach-Object { $_.Name.Trim() })
Say "Graphics: $($gpus -join ', ')"
if (-not (Test-Path -LiteralPath (Join-Path $env:SystemRoot 'System32\vulkan-1.dll'))) {
    Todo '  No Vulkan runtime (vulkan-1.dll) in Windows: install the newest driver for your graphics card. The game draws with Vulkan 1.3.'
}
Note '  (The game needs a Vulkan 1.3 card; the ray-traced extras need ray queries, 4K at 60 fps a fast card.)'
$haveGame = [bool](Find-GameRoot $Extracted) -or ($InPlace -and $GameFolder)
$haveBuild = Test-Path -LiteralPath $Exe
$needGB = 1 + $(if ($haveGame) { 0 } else { 3 }) + $(if ($haveBuild) { 0 } else { 2 })
$free = Free-GB $Repo
Say "Free disk space on this drive: $free GB (still needed: about $needGB GB)"
if ($free -ge 0 -and $free -lt $needGB) {
    Todo '  Probably not enough space: the game files are 2.5 GB, the build about 1.5 GB, the recompiled code 60 MB.'
    if (-not (Confirm 'Continue anyway?')) { Fail 'not enough disk space: free some space or move this folder to a larger drive' }
}

Step 2 'Visual Studio, Vulkan SDK, recompiler' 'The game is compiled on this PC with Visual Studio''s clang-cl; its shaders with the Vulkan SDK. This builds the recompiler first.'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsWhy = @"
What to do:
  1. Download Visual Studio 2022 or newer, Community edition is enough: https://visualstudio.microsoft.com/
  2. In the Visual Studio Installer choose the workload "Desktop development with C++".
  3. Under "Individual components" also tick "C++ Clang tools for Windows" and
     "C++ CMake tools for Windows" (search for "Clang" and "CMake").
  4. Install (about 10 GB), then $(Again).
If Visual Studio is installed already: Visual Studio Installer > Modify, and add the missing parts.
"@
# the Vulkan SDK: headers, the loader's import library and glslangValidator (CMakeLists.txt; tools\build.ps1 takes
# VULKAN_SDK from the machine environment when this process started before the SDK was installed)
$sdkWhy = @"
What to do: install the Vulkan SDK (1.3 or newer, free) from https://vulkan.lunarg.com/sdk/home#windows
(the "SDK Installer" for Windows; the default components are enough), then $(Again).
"@
# each returns the reason the tool cannot be used, '' when it is there
function Check-Vs {
    if (-not (Test-Path -LiteralPath $vswhere)) { return "Visual Studio was not found.`n$vsWhy" }
    $script:vs = @(& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)[0]
    if (-not $vs) { return "Visual Studio is installed, but without the C++ tools.`n$vsWhy" }
    if (-not (Test-Path -LiteralPath (Join-Path $vs 'VC\Tools\Llvm\x64\bin\clang-cl.exe'))) { return "clang-cl is missing in $vs (the component ""C++ Clang tools for Windows"").`n$vsWhy" }
    $cmDir = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake'
    if (-not (Test-Path -LiteralPath (Join-Path $cmDir 'CMake\bin\cmake.exe')) -or -not (Test-Path -LiteralPath (Join-Path $cmDir 'Ninja\ninja.exe'))) {
        return "CMake / Ninja are missing in $vs (the component ""C++ CMake tools for Windows"").`n$vsWhy"
    }
    return ''
}
function Check-Sdk {
    $script:sdk = @($env:VULKAN_SDK, [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'User'), [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'Machine')) |
        Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'Include\vulkan\vulkan.h')) } | Select-Object -First 1
    if (-not $sdk) { return "the Vulkan SDK was not found (VULKAN_SDK is not set, or has no Include\vulkan\vulkan.h).`n$sdkWhy" }
    foreach ($f in 'Lib\vulkan-1.lib', 'Bin\glslangValidator.exe') {
        if (-not (Test-Path -LiteralPath (Join-Path $sdk $f))) { return "the Vulkan SDK in $sdk is incomplete: $f is missing.`n$sdkWhy" }
    }
    return ''
}
Require-BuildTools ([ordered]@{ vs = { Check-Vs }; vulkan = { Check-Sdk } })
Say "Visual Studio: $vs (clang-cl, CMake and Ninja present)"
$env:VULKAN_SDK = $sdk
Say "Vulkan SDK: $sdk"
if ($ToolsOnly) { Say 'The build tools are ready.'; Mark 'DONE'; try { Stop-Transcript | Out-Null } catch {}; exit 0 }
# (vcvars, which tools\build.ps1 enters, calls vswhere by name)
$env:PATH = (Split-Path -Parent $vswhere) + ';' + $env:PATH
$recomp = Join-Path $BuildDir 'wrc_recomp.exe'
$buildPs = Join-Path $Repo 'tools\build.ps1'
$ninja = '^\[(?<d>\d+)/(?<t>\d+)\]'
# the game code is optimised with a recording of play when it is there; CMake leaves it out when the compiler cannot read it
$tuned = if (-not $NoTuned -and (Test-Path -LiteralPath (Join-Path $Repo 'tools\recomp\config\RCJP8P\guest.profdata'))) { 'on' } else { 'off' }
Record 'items' 'build' 'build'
if (-not $SkipBuild) {
    if ((Invoke-Shown 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $buildPs, '-Config', 'Release', '-Jobs', "$Jobs", '-Tuned', $tuned, '-Target', 'wrc_recomp') $ninja) -ne 0) {
        Fail 'building the recompiler failed (see the messages above)'
    }
}
if (-not (Test-Path -LiteralPath $recomp)) { Fail "the recompiler was not built ($recomp)" }
Say 'recompiler ready'

Step 3 'Your game files' 'Your copy of the game: every file is checked before anything is built.'
$src = $null
if (-not $GameFolder) {
    $src = Find-GameRoot $Extracted
    if ($src) { Say "using the game files in $src" }
    else {
        Say "There are no game files in $Extracted yet."
        Say 'Give your disc image (.iso, .wbfs, ...), the folder of its extracted DATA partition (it holds sys\ and files\), or an archive with either.'
        if ($Launcher) { Fail-Input 'there are no game files yet: choose your disc image, its extracted DATA partition (the folder with sys and files), or an archive with either.' }
        $GameFolder = Ask 'Path of your disc image, extracted folder or archive (the game files are put into gamedata\extracted)'
    }
}
# the file list for the disc in a folder (the USA disc has its own)
function Use-Disc([string]$root) {
    $script:id = Test-GameId $root
    $script:usa = $script:id -eq 'RCJE8P'
    $script:expect = @(Read-HashList $(if ($script:usa) { Join-Path $Repo 'tools\recomp\config\RCJE8P\extract_sha1.txt' } else { $HashList }))
    $script:expBytes = [int64](($script:expect | Measure-Object size -Sum).Sum)
}
# what the game files look like now: the folder, file count, bytes and the newest write time
function Files-Stamp([string]$root) {
    $nFiles = 0; $sumBytes = [int64]0; $newest = [int64]0
    foreach ($e in $expect) {
        $f = Get-Item -LiteralPath (Join-Path $root $e.path) -ErrorAction SilentlyContinue
        if (-not $f) { continue }
        $nFiles++; $sumBytes += $f.Length
        if ($f.LastWriteTimeUtc.Ticks -gt $newest) { $newest = $f.LastWriteTimeUtc.Ticks }
    }
    return "{0}`t{1}`t{2}`t{3}" -f $root, $nFiles, $sumBytes, $newest
}
$stampFile = Join-Path $Gamedata 'setup_verified.txt'
$copyNeeded = $false
$imported = ''  # the stamp of the image or archive the files come from in this run
if ($GameFolder) {
    $GameFolder = First-Part $GameFolder
    $kind = Game-Kind $GameFolder
    if (-not $kind) { Fail-Input "not found: $GameFolder" }
    if ($kind -eq 'other') { Fail-Input "this file is not a disc image ($($ImageExt -join ' ')) or an archive ($($ArchiveExt -join ' ')): $GameFolder" }
    if ($kind -eq 'folder') {
        $src = Find-GameRoot $GameFolder
        if (-not $src -and ($image = Find-Image $GameFolder)) { $GameFolder = $image; $kind = 'image' }  # (a folder that holds the image)
    }
    if ($kind -eq 'folder') {
        if (-not $src) { Fail-Input "there is no sys\main.dol in $GameFolder or one folder below it, and no disc image: choose the folder of the extracted DATA partition (it holds sys\ and files\), a disc image or an archive" }
        $copyNeeded = -not $InPlace -and -not ($src.StartsWith($Extracted + '\', [StringComparison]::OrdinalIgnoreCase))
    } else {
        if ($InPlace) { Note '-InPlace is for an extracted folder: the game files of an image or archive go into gamedata\extracted' }
        $imported = Source-Stamp $GameFolder
        $have = Find-GameRoot $Extracted
        if ($have) { Use-Disc $have }
        if ($have -and (Test-Path -LiteralPath $ImportStamp) -and ((Get-Content -LiteralPath $ImportStamp -Raw).Trim() -eq $imported) -and
            (Test-Path -LiteralPath $stampFile) -and ((Get-Content -LiteralPath $stampFile -Raw).Trim() -eq (Files-Stamp $have))) {
            Say "the files of $GameFolder are in $have already"
            $src = $have; $imported = ''
        } else {
            $src = Import-Game (Get-Item -LiteralPath $GameFolder).FullName $kind
        }
    }
}
Use-Disc $src
if ($usa) { Say 'USA disc (RCJE8P): same program as the European disc' }
elseif ($id -ne $TitleId) { Fail-Input "the game files in $src are $(if ($id) { "game $id" } else { 'not a Wii disc (no sys\boot.bin)' }), not The Conduit PAL ($TitleId) or USA (RCJE8P). Other versions are not supported." }
$target = Join-Path $Extracted 'DATA'
if ($copyNeeded) {
    if (Test-Path -LiteralPath $stampFile) { Remove-Item -LiteralPath $stampFile -Force }  # (until the new files are checked)
    Record 'items' 'game' (Rel $Extracted)  # (recorded before the copy: a stopped copy leaves part of it)
    Say "copying the game files from $src to $target (2.5 GB) ..."
    $done = [int64]0; $n = 0
    foreach ($e in $expect) {
        $from = Join-Path $src $e.path
        $to = Join-Path $target $e.path
        if (-not (Test-Path -LiteralPath $from)) { Fail-Input "a game file is missing in ${src}: $($e.path). Extract the DATA partition again (the whole partition)." }
        # (sys\ is always copied: boot.bin and fst.bin have the same size on the European and the USA disc)
        if ($e.path -like 'sys/*' -or -not (Test-Path -LiteralPath $to) -or (Get-Item -LiteralPath $to).Length -ne $e.size) {
            New-Item -ItemType Directory -Force (Split-Path -Parent $to) | Out-Null
            Copy-Item -LiteralPath $from -Destination $to -Force
            $n++
        }
        $done += $e.size
        Progress $done $expBytes
    }
    Say "copied $n files ($(@($expect).Count - $n) were there already)"
    $src = $target
}
$game = $src
if ($imported) { Record 'items' 'game' (Rel $Extracted) }
elseif (Inside-Repo $game) { Record 'items' 'game' (Rel $(if ($game.StartsWith($Extracted + '\', [StringComparison]::OrdinalIgnoreCase)) { $Extracted } else { $game })) }
else { Record 'items' 'game_external' $game }
# verified before and nothing changed since? (files from an image or archive are always checked, before they replace any)
Record 'items' 'verified' 'gamedata\setup_verified.txt'
$stamp = Files-Stamp $game
if (-not $imported -and (Test-Path -LiteralPath $stampFile) -and ((Get-Content -LiteralPath $stampFile -Raw).Trim() -eq $stamp)) {
    Say "game files: verified before and unchanged ($(@($expect).Count) files, $([math]::Round($expBytes / 1GB, 2)) GB)"
} else {
    Say "checking all $(@($expect).Count) game files (size and SHA-1) ..."
    $bad = New-Object System.Collections.Generic.List[string]
    $done = [int64]0
    $sha1 = [Security.Cryptography.SHA1]::Create()
    foreach ($e in $expect) {
        $p = Join-Path $game $e.path
        if (-not (Test-Path -LiteralPath $p)) { $bad.Add("missing: $($e.path)"); continue }
        $len = (Get-Item -LiteralPath $p).Length
        if ($len -ne $e.size) { $bad.Add("wrong size: $($e.path) ($len bytes, expected $($e.size))"); continue }
        $fs = [IO.File]::OpenRead($p)
        try { $h = [BitConverter]::ToString($sha1.ComputeHash($fs)).Replace('-', '') } finally { $fs.Close() }
        if ($h -ne $e.sha) { $bad.Add("different content: $($e.path) (SHA-1 $($h.Substring(0, 12).ToLowerInvariant())..., expected $($e.sha.Substring(0, 12).ToLowerInvariant())...)") }
        $done += $e.size
        Progress $done $expBytes
    }
    if ($bad.Count) {
        Fail-Input ("$(if ($imported) { 'this copy is damaged or incomplete: {0} of its {1} game files' } else { '{0} of the {1} game files in {2}' }) do not match the disc ($id):`n  {3}`n$(if ($imported) { 'Dump your disc again' } else { 'Extract the DATA partition of your disc again (INSTALL.txt)' }). A modified or other version of the game cannot be used." -f $bad.Count, @($expect).Count, $game, (@($bad | Select-Object -First $(if ($Launcher) { 3 } else { 30 })) -join "`n  "))
    }
    if ($imported) {
        if (Test-Path -LiteralPath $stampFile) { Remove-Item -LiteralPath $stampFile -Force }
        foreach ($e in $expect) {
            $to = Join-Path $target $e.path
            New-Item -ItemType Directory -Force (Split-Path -Parent $to) | Out-Null
            Move-Item -LiteralPath (Join-Path $game $e.path) -Destination $to -Force
        }
        Clear-Staging
        $game = $target
        $stamp = Files-Stamp $game
    }
    Set-Content -LiteralPath $stampFile -Value $stamp -Encoding UTF8
    Say "game files: all $(@($expect).Count) files verified ($([math]::Round($expBytes / 1GB, 2)) GB), SHA-1 of main.dol $($dolExp.sha.Substring(0, 8).ToLowerInvariant())... as expected"
}
if ($imported) {
    Set-Content -LiteralPath $ImportStamp -Value $imported -Encoding UTF8
    Record 'items' 'imported' 'gamedata\import_source.txt'
}

Step 4 'Recompiling the game code' 'The Wii program (main.dol, PowerPC) is translated to C++ on this PC (seconds).'
$dol = Join-Path $game 'sys\main.dol'
$gen = Join-Path $Repo 'generated'
$cfg = Join-Path $Repo 'tools\recomp\config\RCJP8P'
Record 'items' 'generated' 'generated'
# skipped when the inputs are the same as last time (main.dol, the two config files, the recompiler)
$genStamp = Join-Path $gen 'wrc_setup_stamp.txt'
$inputs = (@($dol, (Join-Path $cfg 'analysis.txt'), (Join-Path $cfg 'hle.txt'), $recomp) | ForEach-Object { (Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash }) -join ' '
if ((Test-Path -LiteralPath $genStamp) -and ((Get-Content -LiteralPath $genStamp -Raw).Trim() -eq $inputs) -and @(Get-ChildItem -LiteralPath $gen -Filter *.cpp).Count) {
    Say "recompiled before from the same inputs: $(@(Get-ChildItem -LiteralPath $gen -Filter *.cpp).Count) files in $gen"
} else {
    $t0 = Get-Date
    New-Item -ItemType Directory -Force $gen | Out-Null
    if ((Invoke-Shown $recomp @('generate', $dol, (Join-Path $cfg 'analysis.txt'), (Join-Path $cfg 'hle.txt'), $gen)) -ne 0) { Fail 'recompiling main.dol failed (see the messages above)' }
    Set-Content -LiteralPath $genStamp -Value $inputs -Encoding ASCII
    Say ("  done in {0:N0} s ({1} files)" -f ((Get-Date) - $t0).TotalSeconds, @(Get-ChildItem -LiteralPath $gen -Filter *.cpp).Count)
}

Step 5 'Building the game' "The recompiled code and the runtime are compiled into conduit.exe: the longest step ($Jobs at a time). The PC stays usable, but slower."
if (Test-Path -LiteralPath $ReleaseStamp) { Remove-Item -LiteralPath $ReleaseStamp -Force }
if (-not $SkipBuild) {
    $t0 = Get-Date
    $buildGame = { param($t) Invoke-Shown 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $buildPs, '-Config', 'Release', '-Jobs', "$Jobs", '-Tuned', $t, '-Target', 'conduit') $ninja }
    $code = & $buildGame $tuned
    if ($code -ne 0 -and $tuned -eq 'on') {
        Todo 'The build with the recorded play failed; building once more without it (the game is the same, a little slower).'
        $code = & $buildGame 'off'
    }
    if ($code -ne 0) {
        Fail "building the game failed (see the messages above). If the compiler ran out of memory, $(if ($Launcher) { 'close other programs and press Set Up again' } else { "$(if ($Wizard) { 'press Back, set fewer parallel compiles in the options (' } else { 'run setup.cmd -Jobs ' })$([Math]::Max(1, [int]($Jobs / 2)))$(if ($Wizard) { ') and press Retry' })" })"
    }
    Say ("built in {0:N1} minutes" -f ((Get-Date) - $t0).TotalMinutes)
}
if (-not (Test-Path -LiteralPath $Exe)) { Fail "the game executable was not built ($Exe)" }
if (-not (Test-Path -LiteralPath (Join-Path $BuildDir 'shaders\gx_uber_vert.h'))) { Fail "the game was built without its Vulkan renderer (CMake did not find the Vulkan SDK). Check the Vulkan SDK installation and $(Again).`n$sdkWhy" }
Say "game: $Exe"

if ($Launcher) { Step 6 'Finishing' 'Your saves folder and play.cmd; RecompLauncher starts the game.' }
elseif ($Wizard) { Step 6 'Finishing' 'Your saves folder, play.cmd and the shortcuts'' icon; the wizard offers the shortcuts on its last page.' }
else { Step 6 'Finishing' 'Your saves folder, play.cmd, and "The Conduit" shortcuts on the desktop and in the Start menu.' }
$User = Abs $UserDir
New-Item -ItemType Directory -Force $User | Out-Null
Record 'items' 'user' (Rel $User)
Say "saves and settings: $User (the game's NAND: $User\nand\title\00010000\$(if ($usa) { '52434a45' } else { '52434a50' }))"
$runArgs = "--gamedata `"$game`" --user `"$User`""
# the PC additions the user turned off, the ray-traced extras turned on (default: none, so the game's own PC defaults apply)
$off = @{}
foreach ($k in ($PcOff -split '[,; ]+' | Where-Object { $_ })) { $off[$k.ToLowerInvariant()] = $true }
$envLines = @()
if ($off.ContainsKey('all')) { $envLines += 'set WRC_PC_DEFAULTS=0' }
else {
    $map = [ordered]@{ fps = 'WRC_FPS=30'; res = 'WRC_RES_SCALE=1'; fullscreen = 'WRC_FULLSCREEN=0'; ao = 'WRC_RT_AO=0'; gi = 'WRC_RT_GI=0'; shadows = 'WRC_RT_SHADOWS=0'; bodies = 'WRC_KEEP_BODIES=0'; frames = 'WRC_FRAME_DEFER=0'; present = 'WRC_PRESENT_AT_COPY=0'; preload = 'WRC_PRELOAD=0'; shaders = 'WRC_SHADER_SPEC=0'; idle = 'WRC_IDLE_FPS=0'; quit = 'WRC_QUIT_MENU=0' }
    foreach ($k in $map.Keys) { if ($off.ContainsKey($k)) { $envLines += "set $($map[$k])" } }
    if (-not $off.ContainsKey('res') -and $ResScale -and $ResScale -ne 'auto') { $envLines += "set WRC_RES_SCALE=$ResScale" }
}
$onMap = [ordered]@{ ao = 'WRC_RT_AO=1'; gi = 'WRC_RT_GI=1'; shadows = 'WRC_RT_SHADOWS=1' }
$on = @($PcOn -split '[,; ]+' | Where-Object { $_ } | ForEach-Object { $_.ToLowerInvariant() })
foreach ($k in $onMap.Keys) { if ($on -contains $k) { $envLines += "set $($onMap[$k])" } }
$play = Join-Path $Repo 'play.cmd'
@('@echo off', 'rem Starts The Conduit (written by the setup). The lines below change PC additions; without them the',
  'rem game uses its PC defaults: 60 fps, resolution fit to the display, fullscreen, dead enemies stay, frames in flight, frames shown when made, level files in memory, shaders per material, slower idle pause menu, Quit to Desktop in the main menu. Ray tracing is off (WRC_RT_AO=1, WRC_RT_GI=1, WRC_RT_SHADOWS=1 turn it on).', 'setlocal') +
  $envLines + @("start `"`" `"$Exe`" $runArgs") | Set-Content -LiteralPath $play -Encoding ASCII
Record 'items' 'play' 'play.cmd'
Say "play.cmd: $play$(if ($envLines) { " (sets: $(($envLines | ForEach-Object { $_.Substring(4) }) -join ', '))" } else { ' (the PC defaults)' })"
# the shortcut's icon: the emblem of your disc's banner (files\opening.bnr), kept in gamedata\ with your files
$icon = Join-Path $Gamedata 'conduit.ico'
$bnr = Join-Path $game 'files\opening.bnr'
if (-not (Test-Path -LiteralPath $icon) -and (Test-Path -LiteralPath $bnr)) {
    try { $used = [WrcSetup]::BannerIcon($bnr, $icon, @('ASE_icon.tpl', 'raptor_icon_small.tpl')); Say "shortcut icon: $icon (from $used in your disc's banner)" }
    catch { Note "no shortcut icon from the banner ($($_.Exception.Message)); the shortcuts use the program's own" }
}
if (Test-Path -LiteralPath $icon) { Record 'items' 'icon' (Rel $icon) }
# what the shortcuts start: the launcher (the game itself where there is none), or play.cmd (minimised) when PC additions are turned off
if ($envLines) {
    $target = Join-Path $env:SystemRoot 'System32\cmd.exe'
    $targetArgs = "/c `"$play`""
} elseif (Test-Path -LiteralPath ($menu = Join-Path $Repo 'TheConduit.exe')) {  # the launcher: settings, controls, play
    $target = $menu; $targetArgs = "--user `"$User`""
} else { $target = $Exe; $targetArgs = $runArgs }
# (the wizard makes the shortcuts on its Ready page, from these)
Mark "RESULT exe $Exe"
Mark "RESULT args $runArgs"
Mark "RESULT target $target"
Mark "RESULT targetargs $targetArgs"
Mark "RESULT workdir $Repo"
if (Test-Path -LiteralPath $icon) { Mark "RESULT icon $icon" }
if (-not $NoShortcut) {
    $ws = New-Object -ComObject WScript.Shell
    foreach ($s in @(@{ k = 'desktop'; d = [Environment]::GetFolderPath('Desktop') }, @{ k = 'start'; d = [Environment]::GetFolderPath('Programs') })) {
        $path = Join-Path $s.d 'The Conduit.lnk'
        Record 'shortcuts' $s.k $path  # (recorded first: the uninstaller removes what the record lists)
        $lnk = $ws.CreateShortcut($path)
        $lnk.TargetPath = $target
        $lnk.Arguments = $targetArgs
        $lnk.WorkingDirectory = $Repo
        $lnk.Description = 'The Conduit (static recompilation, built from your own game files)'
        if ($envLines) { $lnk.WindowStyle = 7 }  # (minimised: play.cmd's console)
        if (Test-Path -LiteralPath $icon) { $lnk.IconLocation = "$icon,0" } elseif (-not $envLines) { $lnk.IconLocation = "$Exe,0" }
        $lnk.Save()
        Say "shortcut: $path"
    }
}

Write-Host ''
Write-Host 'Setup complete. The Conduit is ready.' -ForegroundColor Green
if ($Launcher) { Say 'Start it from RecompLauncher (or TheConduit.exe / play.cmd in this folder).' }
else { Say 'Start it with the "The Conduit" shortcut (or play.cmd in this folder).' }
Say '  - Keyboard and mouse (WASD, mouse aim) or an Xbox controller; INSTALL.txt lists the keys.'
Say '  - F11 or Alt+Enter: window / fullscreen.   F1: the controls.   F2: free the mouse.   F6 / F7 / F8: ray-traced extras on / off (when the game was started with them).'
Say "Your saves are in $User; your game files in $game. Never share these folders."
Set-Content -LiteralPath $ReleaseStamp -Value (Release-Stamp) -Encoding UTF8
Mark 'DONE'
try { Stop-Transcript | Out-Null } catch {}
exit 0
