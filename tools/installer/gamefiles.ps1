# Game files from a disc image or an archive (dot-sourced by setup.ps1; docs/PACKAGING.md "Disc images and archives").
#
# A disc image (.iso .wbfs .rvz .wia .gcz .ciso) is encrypted. This project holds no keys and never decrypts: the
# player's own DolphinTool.exe (it comes with Dolphin) extracts the DATA partition. An archive (.zip .7z .rar) with
# the extracted folder or an image in it is unpacked with 7-Zip, or with Windows' tar.exe. Everything is unpacked into
# gamedata\import_tmp, moved from there into gamedata\extracted and checked file by file like a copied folder.
# Uses setup.ps1's Say / Fail / Fail-Input / Busy / Progress / Record / Again and its $Gamedata, $Repo, $expBytes.

$ImageExt = @('.iso', '.wbfs', '.rvz', '.wia', '.gcz', '.ciso')
$ArchiveExt = @('.zip', '.7z', '.rar')
$GameIds = @('RCJP8P', 'RCJE8P')
$Staging = Join-Path $Gamedata 'import_tmp'            # ours alone: emptied before and after every import
$ImportStamp = Join-Path $Gamedata 'import_source.txt'  # the image / archive gamedata\extracted was made from
$ToolStamp = Join-Path $Gamedata 'dolphintool.txt'      # where DolphinTool.exe was found

function Clear-Staging {
    $d = Get-Item -LiteralPath $Staging -Force -ErrorAction SilentlyContinue
    if (-not $d -or ($d.Attributes -band [IO.FileAttributes]::ReparsePoint)) { return }  # (never through a link)
    # cmd's rd removes links inside as links; PowerShell 5.1's Remove-Item can follow them
    & $env:ComSpec /d /c "rd /s /q `"$Staging`"" 2>$null | Out-Null
}

# 'folder', 'image', 'archive', 'other' or '' (not there)
function Game-Kind([string]$p) {
    if (Test-Path -LiteralPath $p -PathType Container) { return 'folder' }
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { return '' }
    $e = [IO.Path]::GetExtension($p).ToLowerInvariant()
    if ($ImageExt -contains $e) { return 'image' }
    if ($ArchiveExt -contains $e) { return 'archive' }
    return 'other'
}

# a part of a split copy -> its first part, which stands for all of them: CleanRip's .part0.iso, .wbf1 beside a .wbfs
# (DolphinTool reads the others itself), .part1.rar
function First-Part([string]$p) {
    $f = $p -replace '(?i)\.part\d+\.iso$', '.part0.iso' -replace '(?i)\.wbf\d$', '.wbfs'
    if ($p -match '(?i)\.part(\d+)\.rar$') { $f = $p -replace '(?i)\.part\d+\.rar$', ('.part' + '1'.PadLeft($Matches[1].Length, '0') + '.rar') }
    if ($f -ne $p -and (Test-Path -LiteralPath $f -PathType Leaf)) { return $f }
    return $p
}

# The game ID of a disc image from its unencrypted disc header, '' when it cannot be read here (GCZ is compressed;
# DolphinTool then decides). Where the header is: ISO at 0; WBFS after the first sector of the disc (WiiBrew "WBFS");
# WIA / RVZ at 0x58 (a copy in the second file header); CISO after its 0x8000-byte block map.
function Image-Id([string]$p) {
    $b = [byte[]]::new(0x20)
    $fs = [IO.File]::Open($p, 'Open', 'Read', 'ReadWrite')
    try {
        if ($fs.Read($b, 0, 16) -lt 16) { return '' }
        $magic = [Text.Encoding]::ASCII.GetString($b, 0, 4)
        $at = 0
        if ($magic -ceq 'WBFS') { $at = [int64]1 -shl $b[8] }
        elseif ($magic -ceq "WIA$([char]1)" -or $magic -ceq "RVZ$([char]1)") { $at = 0x58 }
        elseif ($magic -ceq 'CISO') { $at = 0x8000 }
        $fs.Position = $at
        if ($fs.Read($b, 0, 0x20) -lt 0x20) { return '' }
        if ($b[0x18] -ne 0x5D -or $b[0x19] -ne 0x1C -or $b[0x1A] -ne 0x9E -or $b[0x1B] -ne 0xA3) { return '' }  # the Wii's disc magic
        return [Text.Encoding]::ASCII.GetString($b, 0, 6)
    } finally { $fs.Close() }
}

# images directly in a folder or one folder below it (split .wbf1 parts belong to their .wbfs); The Conduit's first
function Find-Image([string]$dir, [switch]$Deep) {
    $all = @(Get-ChildItem -LiteralPath $dir -File -Recurse:$Deep -ErrorAction SilentlyContinue)
    if (-not $Deep) {
        foreach ($d in @(Get-ChildItem -LiteralPath $dir -Directory -ErrorAction SilentlyContinue)) {
            $all += @(Get-ChildItem -LiteralPath $d.FullName -File -ErrorAction SilentlyContinue)
        }
    }
    $img = @($all | Where-Object { $ImageExt -contains $_.Extension.ToLowerInvariant() } | ForEach-Object { $_.FullName })
    foreach ($i in $img) { if ($GameIds -contains (Image-Id $i)) { return $i } }
    if ($img.Count) { return $img[0] }
    return $null
}

# the extracted game anywhere below a folder: the DATA partition of The Conduit before any other sys\main.dol
function Find-GameRootDeep([string]$dir) {
    $roots = @(Get-ChildItem -LiteralPath $dir -File -Recurse -Filter main.dol -ErrorAction SilentlyContinue |
        Where-Object { $_.Directory.Name -eq 'sys' } | ForEach-Object { $_.Directory.Parent.FullName })
    foreach ($r in $roots) { if ($GameIds -contains (Test-GameId $r)) { return $r } }
    if ($roots.Count) { return $roots[0] }
    return $null
}

function Folder-Bytes([string]$dir) {
    $n = [int64]0
    foreach ($f in @(Get-ChildItem -LiteralPath $dir -File -Recurse -ErrorAction SilentlyContinue)) { $n += $f.Length }
    return $n
}

# Runs a program without a window and with no input (so it cannot wait for a password); the progress is what has
# arrived in $watch of $total bytes. Returns its exit code and its output.
function Run-Tool([string]$exe, [string]$arguments, [string]$watch = '', [int64]$total = 0) {
    $si = New-Object Diagnostics.ProcessStartInfo $exe, $arguments
    $si.UseShellExecute = $false; $si.CreateNoWindow = $true
    $si.RedirectStandardInput = $true; $si.RedirectStandardOutput = $true; $si.RedirectStandardError = $true
    $p = [Diagnostics.Process]::Start($si)
    $p.StandardInput.Close()
    $o = $p.StandardOutput.ReadToEndAsync(); $e = $p.StandardError.ReadToEndAsync()
    Busy
    while (-not $p.WaitForExit(1000)) {
        if ($watch -and $total -gt 0) { Progress ([Math]::Min((Folder-Bytes $watch), $total)) $total }
    }
    $p.WaitForExit()
    return [pscustomobject]@{ code = $p.ExitCode; out = $o.Result; err = $e.Result }
}
function Last-Line([string]$s) { return "$(@($s -split "`r?`n" | Where-Object { $_.Trim() }) | Select-Object -Last 1)".Trim() }

function Need-Space([int64]$bytes, [string]$what) {
    $free = Free-GB $Gamedata
    $need = [Math]::Round($bytes / 1GB, 1)
    if ($free -ge 0 -and $free -lt $need) { Fail "not enough disk space to $what`: about $need GB are needed on this drive for a moment, $free GB are free. Free some space, then $(Again)." }
}

# DolphinTool.exe: what the player gave (the file, Dolphin.exe next to it, or its folder), where it was last time,
# a Dolphin folder in this project's folder, PATH, the usual program folders, and Dolphin's shortcuts. It is never
# looked for next to the image or in Downloads: a program that came along with a download is not run unasked.
function Tool-In([string]$p) {
    if (-not $p) { return $null }
    if (Test-Path -LiteralPath $p -PathType Leaf) {
        if ([IO.Path]::GetFileName($p) -ieq 'DolphinTool.exe') { return (Resolve-Path -LiteralPath $p).ProviderPath }
        $p = Split-Path -Parent $p
    }
    if (-not $p -or -not (Test-Path -LiteralPath $p -PathType Container)) { return $null }
    foreach ($d in @($p) + @(Get-ChildItem -LiteralPath $p -Directory -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })) {
        $t = Join-Path $d 'DolphinTool.exe'
        if (Test-Path -LiteralPath $t -PathType Leaf) { return (Resolve-Path -LiteralPath $t).ProviderPath }
    }
    return $null
}
function Find-DolphinTool([string]$given) {
    if ($given) {
        $t = Tool-In $given
        if (-not $t) { Fail-Input "there is no DolphinTool.exe at $given. Choose the DolphinTool.exe in your Dolphin folder." 'dolphintool' }
        return $t
    }
    if (Test-Path -LiteralPath $ToolStamp) { if ($t = Tool-In ("$(Get-Content -LiteralPath $ToolStamp -Raw)".Trim())) { return $t } }
    $cmd = Get-Command DolphinTool.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    if ($t = Tool-In $DolphinDir) { return $t }
    foreach ($base in @($Repo, $env:ProgramFiles, ${env:ProgramFiles(x86)}, (Join-Path $env:LOCALAPPDATA 'Programs')) | Where-Object { $_ }) {
        foreach ($d in @(Get-ChildItem -LiteralPath $base -Directory -Filter 'Dolphin*' -ErrorAction SilentlyContinue)) {
            if ($t = Tool-In $d.FullName) { return $t }
        }
    }
    $ws = New-Object -ComObject WScript.Shell
    foreach ($k in 'Programs', 'CommonPrograms', 'DesktopDirectory', 'CommonDesktopDirectory') {
        $dir = [Environment]::GetFolderPath($k)
        if (-not $dir) { continue }
        foreach ($l in @(Get-ChildItem -LiteralPath $dir -Recurse -File -Filter '*Dolphin*.lnk' -ErrorAction SilentlyContinue)) {
            try { $to = $ws.CreateShortcut($l.FullName).TargetPath } catch { continue }
            if ([IO.Path]::GetFileName("$to") -ieq 'Dolphin.exe' -and ($t = Tool-In $to)) { return $t }
        }
    }
    return $null
}

function Expand-Image([string]$image, [string]$out) {
    $id = Image-Id $image
    if ($id -and $GameIds -notcontains $id) { Fail-Input "this disc image is game $id, not The Conduit PAL (RCJP8P) or USA (RCJE8P). Other versions are not supported." }
    $tool = Find-DolphinTool $DolphinTool
    if (-not $tool -and -not $NonInteractive -and -not (In-List $InstallTools 'dolphin')) {
        Say 'A disc image needs DolphinTool.exe, which comes with Dolphin (https://dolphin-emu.org/download/): this project never decrypts.'
        $given = Ask 'Path of DolphinTool.exe or of your Dolphin folder, or just Enter to download Dolphin (20 MB)'
        if ($given) { $tool = Find-DolphinTool $given } else { $script:InstallTools += ',dolphin' }
    }
    if (-not $tool -and (In-List $InstallTools 'dolphin')) { $tool = Get-Dolphin }
    if (-not $tool) {
        Fail-Input ("reading a disc image needs DolphinTool.exe, because this project never decrypts discs itself. It comes with Dolphin " +
            "(https://dolphin-emu.org/download/): download Dolphin, unpack it, then $(if ($Launcher) { 'choose its DolphinTool.exe' } elseif ($Wizard) { "put its folder into $Repo and press Retry" } else { 'run setup.cmd with -DolphinTool <path of DolphinTool.exe>, or with -InstallTools dolphin to have it downloaded' }).") 'dolphintool'
    }
    Say "extracting the DATA partition of $image with $tool ..."
    Need-Space $expBytes 'extract the disc image'
    New-Item -ItemType Directory -Force $out | Out-Null
    $r = Run-Tool $tool "extract -q -g -i `"$image`" -o `"$out`"" $out $expBytes
    $root = Find-GameRootDeep $out
    if ($r.code -ne 0 -or -not $root) {
        $why = Last-Line "$($r.out)`n$($r.err)"
        Fail-Input "DolphinTool could not extract this disc image$(if ($why) { " ($why)" }). The image is damaged or incomplete, or this Dolphin is too old to extract images (get the current one)."
    }
    Set-Content -LiteralPath $ToolStamp -Value $tool -Encoding UTF8
    Record 'items' 'dolphintool' 'gamedata\dolphintool.txt'
    return $root
}

function Find-7Zip {
    $reg = foreach ($k in 'HKLM:\SOFTWARE\7-Zip', 'HKCU:\SOFTWARE\7-Zip') { (Get-ItemProperty -LiteralPath $k -ErrorAction SilentlyContinue).Path }
    foreach ($d in @($reg) + @("$env:ProgramFiles\7-Zip", "${env:ProgramFiles(x86)}\7-Zip")) {
        if ($d -and (Test-Path -LiteralPath (Join-Path $d '7z.exe'))) { return (Join-Path $d '7z.exe') }
    }
    return (Get-Command 7z.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source
}

function Expand-GameArchive([string]$archive, [string]$out) {
    $seven = Find-7Zip
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    if (-not $seven -and -not (Test-Path -LiteralPath $tar)) { Fail "unpacking an archive needs 7-Zip (https://www.7-zip.org). Install it, or unpack the archive yourself and choose the folder or image, then $(Again)." }
    New-Item -ItemType Directory -Force $out | Out-Null
    # (a dummy password: an archive with one then fails instead of asking)
    $list = if ($seven) { Run-Tool $seven "l -slt -ba -px `"$archive`"" } else { Run-Tool $tar "--passphrase x -tvf `"$archive`"" }
    $size = [int64]0
    $sizes = if ($seven) { '(?m)^Size = (\d+)' } else { '(?m)^\S+\s+\d+\s+\S+\s+\S+\s+(\d+)\s' }
    foreach ($m in [regex]::Matches($list.out, $sizes)) { $size += [int64]$m.Groups[1].Value }
    $holdsImage = $list.out -match '(?im)\.(iso|wbfs|rvz|wia|gcz|ciso)\s*$'
    if ($list.code -eq 0 -and -not $holdsImage -and $list.out -notmatch '(?im)main\.dol\s*$') {
        Fail-Input 'there is neither a disc image nor an extracted disc (sys\main.dol) in this archive. (An archive inside an archive has to be unpacked first.)'
    }
    if ($list.code -eq 0) { Need-Space ($size + $(if ($holdsImage) { $expBytes } else { 0 })) 'unpack the archive' }
    Say "unpacking $archive with $(if ($seven) { '7-Zip' } else { 'Windows'' tar' }) ($([Math]::Round($size / 1GB, 1)) GB) ..."
    $r = if ($seven) { Run-Tool $seven "x -y -bso0 -bsp0 -px -o`"$out`" `"$archive`"" $out $size }
         else { Run-Tool $tar "--passphrase x -xf `"$archive`" -C `"$out`"" $out $size }
    if ($r.code -ne 0) {
        $all = "$($list.err)`n$($r.out)`n$($r.err)"
        if ($all -match '(?i)password|passphrase|encrypt') { Fail-Input 'this archive has a password. Unpack it yourself, then choose the folder or the disc image.' }
        $hint = if ($seven) { 'It is damaged or incomplete.' } else { 'It is damaged, or Windows cannot read this kind: install 7-Zip (https://www.7-zip.org), or unpack it yourself and choose the folder or image.' }
        Fail-Input "the archive could not be unpacked ($(Last-Line $all)). $hint"
    }
}

function Source-Stamp([string]$p) { $f = Get-Item -LiteralPath $p; return "{0}`t{1}`t{2}" -f $f.FullName, $f.Length, $f.LastWriteTimeUtc.Ticks }

# an image or archive -> the folder in $Staging that holds sys\ and files\
function Import-Game([string]$path, [string]$kind) {
    Record 'items' 'import' 'gamedata\import_tmp'  # (recorded first: a cancelled import leaves part of it)
    Clear-Staging
    New-Item -ItemType Directory -Force $Staging | Out-Null
    if ($kind -eq 'archive') {
        $un = Join-Path $Staging 'archive'
        Expand-GameArchive $path $un
        $root = Find-GameRootDeep $un
        if ($root) { return $root }
        $path = Find-Image $un -Deep
        if (-not $path) { Fail-Input 'there is neither a disc image nor an extracted disc (sys\main.dol) in this archive.' }
    }
    return Expand-Image $path (Join-Path $Staging 'disc')
}
