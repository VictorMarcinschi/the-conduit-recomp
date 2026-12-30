# Downloads and installs missing build tools (dot-sourced by setup.ps1; docs/PACKAGING.md "Installing the build tools").
#
# Only what -InstallTools names, and only with the vendor's licence accepted by the player: -AcceptLicenses is what a
# tick, a button or a typed "y" passes on. Nothing here accepts for the player. Every download is checked before it
# runs: a pinned SHA-256 where the vendor keeps old versions, and the vendor's Authenticode signature on programs.
# Uses setup.ps1's Say / Fail / Progress / Record / Again and gamefiles.ps1's Run-Tool / Find-7Zip.

$Tools = [ordered]@{
    vs = @{
        name = 'Visual Studio Community with the C++ tools'; size = 'about 10 GB'; needGB = 12
        terms = 'Microsoft Visual Studio license terms'; termsUrl = 'https://visualstudio.microsoft.com/license-terms/'
        url = 'https://aka.ms/vs/stable/vs_community.exe'; file = 'vs_community.exe'; signer = 'Microsoft Corporation'
    }
    vulkan = @{
        name = 'the Vulkan SDK'; size = 'about 300 MB to download'; needGB = 3
        terms = 'Vulkan SDK license'; termsUrl = 'https://vulkan.lunarg.com/license/'
        url = 'https://sdk.lunarg.com/sdk/download/1.4.363.1/windows/vulkansdk-windows-X64-1.4.363.1.exe'
        file = 'vulkansdk-windows-X64-1.4.363.1.exe'; signer = 'LunarG, Inc.'
        sha256 = 'C02932BD9A968B22D404536108ADAACAC908C081CD6B0113F5BFEFC523DD0A6A'
    }
    dolphin = @{  # (GPL: nothing to accept for using it)
        name = 'Dolphin (for its DolphinTool.exe)'; size = '20 MB'; needGB = 1
        url = 'https://dl.dolphin-emu.org/releases/2609b/dolphin-2609b-x64.7z'; file = 'dolphin-2609b-x64.7z'
        sha256 = '926EB7594D885B4FBA8FD9807058D90618EFAB4B3D75D1EF297022BA14925133'
    }
}
$DolphinDir = Join-Path $Gamedata 'dolphin'
$VsParts = '--add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended --add Microsoft.VisualStudio.Component.VC.Llvm.Clang --add Microsoft.VisualStudio.Component.VC.CMake.Project'

function In-List([string]$list, [string]$k) { return @($list -split '[,; ]+') -contains $k }

# a line of its own for the launchers while a long step runs: the bar stays, the text changes
function Tell([string]$text) {
    Say $text
    if ($Launcher) { Launcher-Progress (($script:StepN - 1) / $Steps) $text }
}

function Get-Download($t, [string]$dir) {
    $to = Join-Path $dir $t.file
    Tell "Downloading $($t.name) ..."
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $title = $script:StepTitle
    try {
        $rq = [Net.WebRequest]::CreateHttp($t.url)
        $rq.UserAgent = 'setup'; $rq.Timeout = 60000; $rq.ReadWriteTimeout = 60000
        $rs = $rq.GetResponse()
        if ($rs.ResponseUri.Scheme -ne 'https') { throw 'the download was sent to an address without encryption' }
        $total = $rs.ContentLength; $done = [int64]0
        $in = $rs.GetResponseStream(); $out = [IO.File]::Create($to)
        $script:StepTitle = "Downloading $($t.name)"; $script:LastPct = -1
        try {
            $buf = [byte[]]::new(1MB)
            while (($n = $in.Read($buf, 0, $buf.Length)) -gt 0) { $out.Write($buf, 0, $n); $done += $n; Progress $done $total }
        } finally { $out.Close(); $in.Close(); $rs.Close() }
        if ($total -gt 0 -and $done -ne $total) { throw 'the download ended early' }
    } catch {
        Fail "downloading $($t.name) from $($t.url) failed: $($_.Exception.Message). Check the internet connection, then $(Again)."
    } finally { $script:StepTitle = $title; $script:LastPct = -1 }
    return $to
}

# the reason a downloaded file must not be used, or ''
function Test-Download($t, [string]$file) {
    if ($t.sha256 -and (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $t.sha256) { return 'its SHA-256 is not the expected one' }
    if ($t.signer) {
        $s = Get-AuthenticodeSignature -LiteralPath $file
        $org = if ($s.SignerCertificate) { $s.SignerCertificate.Subject } else { '' }
        if ($s.Status -ne 'Valid' -or $org -notmatch ('(^|, )O="?' + [regex]::Escape($t.signer) + '"?(,|$)')) { return "it is not signed by $($t.signer)" }
    }
    return ''
}

# an installer with administrator rights (Windows asks the player) and no window of its own; its exit code
function Run-Installer([string]$exe, [string]$arguments, [string]$name) {
    Tell "Installing $name`: Windows asks for permission, answer Yes ..."
    $si = New-Object Diagnostics.ProcessStartInfo $exe, $arguments
    $si.UseShellExecute = $true; $si.Verb = 'runas'; $si.WindowStyle = 'Hidden'; $si.WorkingDirectory = $env:SystemRoot
    try { $p = [Diagnostics.Process]::Start($si) } catch {
        $e = $_.Exception; while ($e.InnerException) { $e = $e.InnerException }
        if ($e.NativeErrorCode -eq 1223) { Fail "$name was not installed: Windows' question for permission was answered with No. To try again, $(Again)." }
        Fail "the installer of $name could not be started: $($e.Message)"
    }
    $t0 = Get-Date
    while (-not $p.WaitForExit(30000)) { Tell ("Installing {0} ({1:N0} min so far) ..." -f $name, [Math]::Max(1, ((Get-Date) - $t0).TotalMinutes)) }
    return $p.ExitCode
}

function Install-BuildTool([string]$k) {
    $t = $Tools[$k]
    $drive = $env:SystemDrive
    $free = Free-GB "$drive\"
    if ($free -ge 0 -and $free -lt $t.needGB) { Fail "not enough disk space for $($t.name): about $($t.needGB) GB are needed on $drive, $free GB are free. Free some space, then $(Again)." }
    # a Visual Studio that lacks parts gets them; its own installer, signed and in Program Files, does it
    $vsSetup = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\setup.exe'
    $have = if ($k -eq 'vs' -and (Test-Path -LiteralPath $vswhere) -and (Test-Path -LiteralPath $vsSetup)) { @(& $vswhere -latest -products * -version '[17,' -property installationPath)[0] }
    $dir = Join-Path ([IO.Path]::GetTempPath()) ("conduit-tools-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory $dir | Out-Null
    $hold = $null
    try {
        if ($have) {
            $exe = $vsSetup; $name = "the missing parts of Visual Studio"
            $arguments = "modify --installPath `"$have`" $VsParts --quiet --norestart"
        } else {
            $name = $t.name
            $exe = Get-Download $t $dir
            $hold = [IO.File]::Open($exe, 'Open', 'Read', 'Read')  # (nothing can change it between the check and its start)
            $why = Test-Download $t $exe
            if ($why) { Fail "the download of $($t.name) was not used: $why. Try again later, or install it by hand." }
            $arguments = if ($k -eq 'vs') { "$VsParts --quiet --norestart --wait" } else { '--accept-licenses --default-answer --confirm-command install' }
        }
        $code = Run-Installer $exe $arguments $name
    } finally {
        if ($hold) { $hold.Close() }
        Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue
    }
    if ($code -eq 3010 -or $code -eq 1641) { Say '  (Windows wants a restart to finish; the setup tries to go on without)' }
    elseif ($code -in 1001, 1618) { Fail "$name could not be installed: another installation is running. Wait until it is done, then $(Again)." }
    elseif ($code -eq 1003) { Fail "$name could not be installed: Visual Studio is open. Close it, then $(Again)." }
    elseif ($code -ne 0) { Fail "$name could not be installed (its installer ended with code $code). To try again, $(Again), or install it by hand." }
}

# Dolphin for DolphinTool.exe: unpacked into gamedata\dolphin, no installation; returns the tool
function Get-Dolphin {
    $t = $Tools.dolphin
    $dir = Join-Path $Staging 'download'
    New-Item -ItemType Directory -Force $dir | Out-Null
    $file = Get-Download $t $dir
    $why = Test-Download $t $file
    if ($why) { Fail "the download of $($t.name) was not used: $why." }
    Record 'items' 'dolphin' 'gamedata\dolphin'
    New-Item -ItemType Directory -Force $DolphinDir | Out-Null
    $seven = Find-7Zip
    $r = if ($seven) { Run-Tool $seven "x -y -bso0 -bsp0 -o`"$DolphinDir`" `"$file`"" }
         else { Run-Tool (Join-Path $env:SystemRoot 'System32\tar.exe') "-xf `"$file`" -C `"$DolphinDir`"" }
    Remove-Item -LiteralPath $file -Force
    $tool = Tool-In $DolphinDir
    if ($r.code -ne 0 -or -not $tool) { Fail "Dolphin was downloaded, but this Windows cannot unpack it. Install 7-Zip (https://www.7-zip.org), then $(Again)." }
    return $tool
}

# What is missing of the build tools: installs what may be installed, stops when something is still missing.
# $check: tool -> a script block that returns the reason it is missing, or ''
function Require-BuildTools($check) {
    $missing = @($check.Keys | Where-Object { & $check[$_] })
    if (-not $missing) { return }
    if (-not $InstallTools -and -not $NonInteractive) {
        Say ''
        Say 'Missing on this PC:'
        foreach ($k in $missing) { Say "  - $($Tools[$k].name) ($($Tools[$k].size))"; Say "    $($Tools[$k].terms): $($Tools[$k].termsUrl)" }
        if ((Read-Host 'Download and install now? "y" also accepts the licence terms above [y/N]').Trim() -match '^[yY]') {
            $script:InstallTools = $script:AcceptLicenses = $missing -join ','
        }
    }
    foreach ($k in $missing) {
        if (-not (In-List $InstallTools $k)) { continue }
        $t = $Tools[$k]
        if (-not (In-List $AcceptLicenses $k)) { Fail "$($t.name) was not installed: its licence terms have to be accepted first ($($t.terms), $($t.termsUrl); -AcceptLicenses $k)." }
        Say "$($t.name): installing; $($t.terms) accepted by you ($($t.termsUrl))"
        Install-BuildTool $k
        for ($i = 0; $i -lt 12 -and (& $check[$k]); $i++) { Start-Sleep 5 }  # (Visual Studio's installer can still be finishing)
    }
    $still = @($check.Keys | Where-Object { & $check[$_] })
    if (-not $still) { return }
    if ($Launcher) {
        Write-Host "missing-tools $($still -join ',')"
        Fail "this PC still needs $(($still | ForEach-Object { $Tools[$_].name }) -join ' and '). The set-up can download and install that if you allow it (in RecompLauncher: the ticks on the setup screen), or install it by hand. $(@($still | ForEach-Object { & $check[$_] } | ForEach-Object { ($_ -split "`r?`n")[0] }) -join ' ')"
    }
    Fail (($still | ForEach-Object { & $check[$_] }) -join "`n")
}
