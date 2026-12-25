<#
Builds the release package of The Conduit for Windows: package\The Conduit\ and
package\TheConduitRecomp-<version>-Windows-x64.zip in the project folder (docs/PACKAGING.md "Package"). A portable
zip, no installer: RecompLauncher (recomplauncher.json at the top) runs TheConduit.exe --prepare to set the game up
on the first start; without it, setup.cmd does the same in a console.

From the committed source tree (git archive HEAD; commit first: what is not committed is not packaged), without
CLAUDE.md, this script and docs\images (screenshots of the running game). INSTALL.txt goes to the top, VERSION.txt
gets the version, revision and date, and TheConduit.exe (the launcher, frontend\) is built from the packaged source at -j 3 and
below-normal priority (static C runtime, our own code only). setup.exe (the wizard, tools\wizard) only with
-WithWizard. MANIFEST.txt lists every packaged file with its size (the uninstaller removes exactly those).

The package is refused (deleted, exit 1) when anything in it could hold game data, keys or build output: Wii disc
and game file types (.dol .rel .iso .wbfs .rvz .ciso .gcz .wia .gcm .gcs .bnr .tpl .brres .arc .u8 .bik .thp .wad
.tik .tmd .cert .bin .img .dkey .key), images and icons (.png .jpg .ico: the game's art and screenshots), captures and
recordings (.gxcap .wav .dmp), build output (.exe .dll .obj .lib .pdb except setup.exe at the top), the folders
gamedata, userdata*, generated*, build*, package, logs, and any file over 20 MB.
The package is for people with their own disc: it never contains game data.

  powershell -ExecutionPolicy Bypass -File tools\installer\make_package.ps1
  -Version v0.1.0  the release version: in VERSION.txt and the zip's name (TheConduitRecomp-v0.1.0-Windows-x64.zip)
  -WithWizard   also builds setup.exe, the installation wizard (not in releases: RecompLauncher takes portable zips
                only, and TheConduit.exe --prepare with setup.cmd cover the setup)
  -SelfTest     also checks the refusal: a scratch copy of the package with planted files must be refused
The package always holds TheConduit.exe (frontend\, the launcher and the program recomplauncher.json starts) and recomplauncher.json
at its top, built from the packaged source with Visual Studio (docs/PACKAGING.md "RecompLauncher").
#>
param([string]$Version = '', [switch]$WithWizard, [switch]$SkipWizard, [switch]$SelfTest)
$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $Repo
$git = (Get-Command git -ErrorAction SilentlyContinue).Source
if (-not $git) { $git = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\TeamFoundation\Team Explorer\Git\cmd\git.exe' }
if (-not (Test-Path $git)) { throw 'git not found' }
$dirty = & $git status --porcelain --untracked-files=no
if ($dirty) { Write-Host "note: uncommitted changes are not packaged:`n$($dirty -join "`n")" -ForegroundColor Yellow }
$rev = (& $git rev-parse --short HEAD).Trim()

$out = Join-Path $Repo 'package'
$dir = Join-Path $out 'The Conduit'
$zipName = if ($Version) { "TheConduitRecomp-$Version-Windows-x64.zip" } else { "TheConduitRecomp-$rev-Windows-x64.zip" }
$zip = Join-Path $out $zipName
New-Item -ItemType Directory -Force $out | Out-Null
if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }  # (only the package's own folder)
$tmp = Join-Path $out 'source.zip'
& $git archive --format=zip -o $tmp HEAD
if ($LASTEXITCODE -ne 0) { throw 'git archive failed' }
Expand-Archive -LiteralPath $tmp -DestinationPath $dir
Remove-Item -LiteralPath $tmp
foreach ($p in @('CLAUDE.md', 'tools\installer\make_package.ps1', 'docs\images')) {
    $f = Join-Path $dir $p
    if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Recurse -Force }
}
Move-Item -LiteralPath (Join-Path $dir 'tools\installer\INSTALL.txt') -Destination (Join-Path $dir 'INSTALL.txt')
Set-Content -LiteralPath (Join-Path $dir 'VERSION.txt') -Value "The Conduit for Windows$(if ($Version) { " $Version" }), source revision $rev, packaged $(Get-Date -Format yyyy-MM-dd)" -Encoding ASCII
Write-Host ("packaged the source tree of revision {0} ({1} files)" -f $rev, @(Get-ChildItem -LiteralPath $dir -Recurse -File).Count)

# --- TheConduit.exe (always) and setup.exe (-WithWizard): built from the packaged source, each in its own build
# folder, -j 3, below-normal priority. Our own code only; static C runtime.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = @(& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)[0]
if (-not $vs) { throw 'Visual Studio with the C++ tools is needed to build TheConduit.exe' }
function Build-Tool([string]$src, [string]$exeName, [string]$dest) {
    $b = Join-Path $out ("build_" + [IO.Path]::GetFileNameWithoutExtension($dest))
    if (Test-Path $b) { Remove-Item -Recurse -Force $b }
    $cmdFile = "$b.cmd"
    @(
        '@echo off',
        "set ""PATH=${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer;%PATH%""",
        "call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul",
        "cmake -S `"$dir\$src`" -B `"$b`" -G Ninja -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release || exit /b 1",
        "cmake --build `"$b`" -j 3 || exit /b 1"
    ) | Set-Content -Path $cmdFile -Encoding ASCII
    $log = "$b.log"
    $p = Start-Process cmd.exe -ArgumentList '/c', "`"$cmdFile`"" -PassThru -WindowStyle Hidden -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    try { $p.PriorityClass = 'BelowNormal' } catch {}
    $null = $p.Handle
    if (-not $p.WaitForExit(600000)) { $p.Kill(); throw "building $dest took longer than 10 minutes" }
    Get-Content $log, "$log.err" -ErrorAction SilentlyContinue | Select-String -Pattern 'error|warning' | ForEach-Object { Write-Host $_.Line }
    if ($p.ExitCode -ne 0) { throw "building $dest failed (see $log)" }
    Copy-Item -LiteralPath (Join-Path $b $exeName) -Destination (Join-Path $dir $dest)
    Remove-Item -Recurse -Force $b, $cmdFile, $log, "$log.err"
    Write-Host ("{0}: {1:N0} KB" -f $dest, ((Get-Item (Join-Path $dir $dest)).Length / 1KB))
}
Build-Tool 'frontend' 'TheConduit.exe' 'TheConduit.exe'
if ($WithWizard) { Build-Tool 'tools\wizard' 'conduit-setup.exe' 'setup.exe' }
if (-not (Test-Path -LiteralPath (Join-Path $dir 'recomplauncher.json'))) { throw 'recomplauncher.json is missing at the top of the package' }

# --- MANIFEST.txt: every packaged file (the uninstaller removes exactly these) ------------------------------------
$all = @(Get-ChildItem -LiteralPath $dir -Recurse -File | Sort-Object FullName)
$man = @('# The files of this package: "<size><TAB><path>". The uninstaller (setup.exe --uninstall) removes exactly these,') +
       @('# plus what the installation recorded in gamedata\install_manifest.ini.') +
       @($all | ForEach-Object { "$($_.Length)`t$($_.FullName.Substring($dir.Length + 1))" })
[IO.File]::WriteAllLines((Join-Path $dir 'MANIFEST.txt'), [string[]]$man, (New-Object Text.UTF8Encoding $false))

# --- the refusal list: nothing from the disc, nothing made from it, no build output --------------------------------
function Find-Forbidden([string]$root) {
    foreach ($f in Get-ChildItem -LiteralPath $root -Recurse -File -Force) {
        $rel = $f.FullName.Substring($root.Length + 1)
        $parts = $rel -split '\\'
        $why = $null
        if ($parts.Count -gt 1 -and ($parts[0..($parts.Count - 2)] | Where-Object { $_ -match '^(gamedata|userdata.*|generated.*|build|build_.*|package|logs|captures)$' })) { $why = 'a user / build folder' }
        elseif ($f.Extension -match '^\.(dol|rel|iso|wbfs|rvz|ciso|gcz|wia|gcm|gcs|bnr|tpl|brres|arc|u8|bik|thp|wad|tik|tmd|cert|bin|img|dkey|key)$') { $why = 'a Wii disc / game file type' }
        elseif ($f.Extension -match '^\.(png|jpg|jpeg|bmp|ico)$') { $why = 'an image or icon (game art / screenshots)' }
        elseif ($f.Extension -match '^\.(gxcap|wav|dmp|log)$') { $why = 'a capture, recording or log' }
        elseif ($f.Extension -match '^\.(exe|dll|obj|lib|pdb|ilk|exp)$' -and $rel -notin @('setup.exe', 'TheConduit.exe')) { $why = 'build output' }
        elseif ($f.Length -gt 20MB) { $why = 'larger than 20 MB' }
        if ($why) { "$rel ($why)" }
    }
}
$bad = @(Find-Forbidden $dir)
if ($bad.Count) {
    Remove-Item -LiteralPath $dir -Recurse -Force
    throw "the package would contain files that may hold game data, keys or build output; nothing was packaged:`n  $($bad -join "`n  ")"
}
Write-Host 'refusal list: nothing found' -ForegroundColor Green

if ($SelfTest) {  # a scratch copy with planted files: the check must refuse it, each plant named
    $st = Join-Path $env:TEMP ("conduit_package_selftest_{0}" -f $PID)
    Copy-Item -LiteralPath $dir -Destination $st -Recurse
    $plants = @('tools\main.dol', 'docs\opening.bnr', 'runtime\shot.png', 'gamedata\keep.txt', 'tests\icon.ico', 'build_x\y.txt',
                'tools\boot.bin', 'launcher\x.pdb', 'docs\files\01_01.gcm', 'userdata\nand\save.dat', 'logs\game.log')
    foreach ($pl in $plants) { New-Item -ItemType Directory -Force (Split-Path -Parent (Join-Path $st $pl)) | Out-Null; Set-Content -LiteralPath (Join-Path $st $pl) -Value 'planted' }
    $big = Join-Path $st 'docs\big.txt'
    $fs = [IO.File]::Create($big); $fs.SetLength(21MB); $fs.Close()
    $found = @(Find-Forbidden $st)
    $missed = @($plants + 'docs\big.txt' | Where-Object { $p = $_; -not ($found | Where-Object { $_.StartsWith($p + ' ') }) })
    Remove-Item -LiteralPath $st -Recurse -Force
    if ($missed.Count) { throw "self-test: the refusal list missed: $($missed -join ', ')" }
    Write-Host ("self-test: all {0} planted files refused" -f ($plants.Count + 1)) -ForegroundColor Green
}

if (Test-Path $zip) { Remove-Item $zip }
# the files at the zip's top (recomplauncher.json next to TheConduit.exe), not inside a folder
Compress-Archive -Path (Join-Path $dir '*') -DestinationPath $zip
$files = @(Get-ChildItem -LiteralPath $dir -Recurse -File)
Write-Host ("package: {0} ({1} files, {2:N1} MB), {3} ({4:N1} MB), revision {5}" -f $dir, $files.Count, (($files | Measure-Object Length -Sum).Sum / 1MB), $zip, ((Get-Item $zip).Length / 1MB), $rev) -ForegroundColor Green
