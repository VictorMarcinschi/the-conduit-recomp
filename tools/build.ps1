# Configure and build inside the VS developer shell (clang-cl + Ninja from the VS install).
#   tools\build.ps1 [-Config Debug|Release] [-Jobs N] [-Target conduit] [-Tuned on|off]
# -Tuned on: guest code optimised with the recorded play in tools\recomp\config\RCJP8P\guest.profdata (setup.ps1 does this;
# docs/PERFORMANCE.md); off: without; not given: as this build folder was configured last (a new one: without).
param(
  [ValidateSet('Debug', 'Release', 'Trace')][string]$Config = 'Debug',
  [int]$Jobs = 6,
  [string]$Target = '',
  [ValidateSet('', 'on', 'off')][string]$Tuned = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ tools not found.' }
if (-not (Get-Command clang-cl -ErrorAction SilentlyContinue)) {
  Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
  Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}
# The Vulkan SDK installer sets VULKAN_SDK machine-wide; shells started before the install lack it.
if (-not $env:VULKAN_SDK) { $env:VULKAN_SDK = [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'Machine') }
$preset = $Config.ToLower()
Push-Location -LiteralPath $root
try {
  # Builds run below normal priority so they never starve a running game or the desktop.
  [System.Diagnostics.Process]::GetCurrentProcess().PriorityClass = 'BelowNormal'
  $configArgs = @('--preset', $preset)
  if ($Tuned -eq 'on') { $configArgs += '-DWRC_PGO=' + (Join-Path $root 'tools\recomp\config\RCJP8P\guest.profdata').Replace('\', '/') }
  elseif ($Tuned -eq 'off') { $configArgs += '-DWRC_PGO=' }
  cmake @configArgs
  if ($LASTEXITCODE) { throw "configure failed ($LASTEXITCODE)" }
  $buildArgs = @('--build', '--preset', $preset, '--parallel', $Jobs)
  if ($Target) { $buildArgs += @('--target', $Target) }
  cmake @buildArgs
  if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
} finally { Pop-Location }
