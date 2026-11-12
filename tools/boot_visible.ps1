# Bounded VISIBLE run (window, approved runs only):
# BelowNormal priority, hard timeout, muted, own run folder, display kept awake,
# refuses to start while another game process runs, only ever stops the process it started.
#   tools\boot_visible.ps1 [-Seconds 30] [-Tag name] [-Config Debug|Release] [-ExtraArgs '...']
param(
  [double]$Seconds = 30,
  [string]$Tag = 'boot',
  [ValidateSet('Debug', 'Release', 'Trace')][string]$Config = 'Release',
  [string]$ExtraArgs = '',
  [string]$User = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $root "build\$($Config.ToLower())\conduit.exe"
if (-not (Test-Path $exe)) { throw "not built: $exe (run tools\build.ps1)" }

$running = Get-Process -Name conduit -ErrorAction SilentlyContinue
if ($running) { throw "conduit.exe already running (PID $($running.Id -join ', ')): not starting another run." }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$runDir = Join-Path $root "logs\runs\$Tag-$stamp"
New-Item -ItemType Directory -Force $runDir | Out-Null
if (-not $User) { $User = Join-Path $root 'userdata\test' }  # never the real save folder
$log = Join-Path $runDir 'game.log'

Add-Type -Namespace Wrc -Name Power -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern uint SetThreadExecutionState(uint esFlags);
'@
# ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED
[void][Wrc.Power]::SetThreadExecutionState([uint32]2147483651)

$env:WRC_MUTE = '0'  # visible runs play sound (headless runs mute)
# A screenshot every 5 s (300 VI frames) into the run folder, to match the log with the screen.
if (-not $env:WRC_SHOT_EVERY) { $env:WRC_SHOT_EVERY = '300' }
$argList = @('--seconds', $Seconds, '--user', "`"$User`"", '--log', "`"$log`"")
if ($ExtraArgs) { $argList += $ExtraArgs }
$psi = @{
  FilePath = $exe; ArgumentList = $argList; WorkingDirectory = $root; PassThru = $true
  RedirectStandardError = (Join-Path $runDir 'stderr.txt'); RedirectStandardOutput = (Join-Path $runDir 'stdout.txt')
}
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process @psi
$null = $p.Handle  # cache the handle now, or ExitCode reads back empty after exit
try { $p.PriorityClass = 'BelowNormal' } catch {}
$limitMs = [int](($Seconds + 30) * 1000)  # game's own --seconds plus a grace period
$timedOut = -not $p.WaitForExit($limitMs)
if ($timedOut) {
  Write-Warning "timeout after $([int]$sw.Elapsed.TotalSeconds) s: stopping the run we started (PID $($p.Id))"
  Stop-Process -Id $p.Id -Force
  $p.WaitForExit()
}
[void][Wrc.Power]::SetThreadExecutionState([uint32]2147483648)

# Summary
$lines = if (Test-Path $log) { Get-Content $log } else { @() }
$warn = @($lines | Select-String ' WRN ').Count
$err = @($lines | Select-String ' ERR ').Count
"run       : $runDir"
"exit code : $($p.ExitCode)$(if ($timedOut) { ' (timed out)' })"
"elapsed   : {0:N1} s" -f $sw.Elapsed.TotalSeconds
"warnings  : $warn   errors: $err"
foreach ($pat in 'unimplemented', 'unhandled', 'unresolved', 'skipped', 'fault') {
  $hits = @($lines | Select-String -SimpleMatch $pat)
  if ($hits.Count) { "--- $pat ($($hits.Count)) ---"; $hits | Select-Object -First 15 | ForEach-Object { $_.Line } }
}
"--- last lines ---"
$lines | Select-Object -Last 15
