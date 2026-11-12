# Headless decompile of functions from the RCJP8P Ghidra project into a text file (gamedata/).
#   tools\ghidra\decompile.ps1 -Out gamedata\analysis\decomp\os_thread.c OSCreateThread 0x8013F000 ...
param(
  [Parameter(Mandatory)][string]$Out,
  [Parameter(Mandatory, ValueFromRemainingArguments)][string[]]$Functions
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$env:JAVA_HOME = 'D:\Tools\jdk-21.0.12.1+1'
$proj = Join-Path $root 'gamedata\analysis\ghidra'
$outPath = if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $root $Out }
New-Item -ItemType Directory -Force (Split-Path $outPath) | Out-Null
$log = "$outPath.log"
$args2 = @($proj, 'RCJP8P', '-process', 'main.dol', '-noanalysis', '-readOnly', '-scriptPath', (Join-Path $root 'tools\ghidra'),
  '-postScript', 'Decompile.java', $outPath) + $Functions
$p = Start-Process -FilePath 'D:\Tools\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat' -ArgumentList $args2 -NoNewWindow -PassThru -RedirectStandardOutput $log
$null = $p.Handle
try { $p.PriorityClass = 'BelowNormal' } catch {}
if (-not $p.WaitForExit(600000)) { Stop-Process -Id $p.Id -Force; throw 'decompile timed out' }
if (-not (Test-Path $outPath)) { Get-Content $log -Tail 20; throw 'no output' }
"wrote $outPath"
