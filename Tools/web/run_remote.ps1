# Remote-side runner for Tools/web/run_tests.sh (DOLPHIN_REMOTE mode).
# Starts dolphin-emu-nogui.js under node with a hard kill timeout, the same contract as the
# local `timeout -s KILL` path: exit 0 if the process finished in time, 124 if it had to be
# killed (mirrors `timeout`'s exit status), and the merged stdout+stderr in -Log.
param(
  [Parameter(Mandatory)][string]$Node,        # node.exe on the remote machine
  [Parameter(Mandatory)][string]$Bin,         # dolphin-emu-nogui.js
  [Parameter(Mandatory)][string]$Dol,         # DOL image as the emscripten FS sees it: /host/<name> when -HostDir is set
  [Parameter(Mandatory)][int]$Core,           # Dolphin.Core.CPUCore value
  [Parameter(Mandatory)][int]$TimeoutSec,     # hard kill timeout
  [Parameter(Mandatory)][string]$WorkDir,     # cwd for the run (.data preload resolves here)
  [Parameter(Mandatory)][string]$Log,         # output log path
  [string]$HostDir,                           # optional DOLPHIN_HOST_DIR
  [switch]$NoRegions,                         # DOLPHIN_JITWASM_NO_REGIONS=1
  [switch]$FpBatch,                           # DOLPHIN_JITWASM_FP_BATCH=1
  [switch]$BatchRegions,                      # DOLPHIN_JITWASM_BATCH_REGIONS=1
  [switch]$Count                              # DOLPHIN_JITWASM_COUNT=1 (executed instruction/block counters)
)
if ($HostDir) { $env:DOLPHIN_HOST_DIR = $HostDir }
if ($NoRegions) { $env:DOLPHIN_JITWASM_NO_REGIONS = '1' }
if ($FpBatch) { $env:DOLPHIN_JITWASM_FP_BATCH = '1' }
if ($BatchRegions) { $env:DOLPHIN_JITWASM_BATCH_REGIONS = '1' }
if ($Count) { $env:DOLPHIN_JITWASM_COUNT = '1' }
$err = "$Log.err"
$p = Start-Process -FilePath $Node -PassThru -NoNewWindow -WorkingDirectory $WorkDir `
  -RedirectStandardOutput $Log -RedirectStandardError $err `
  -ArgumentList @($Bin, '-p', 'headless', '-v', 'Null', '-e', $Dol, `
    '-C', "Dolphin.Core.CPUCore=$Core", '-C', 'Dolphin.Core.EmulationSpeed=0')
$killed = $false
if (-not $p.WaitForExit($TimeoutSec * 1000)) {
  $killed = $true
  try { $p.Kill() } catch { }
  try { $p.WaitForExit() } catch { }
}
if (Test-Path $err) {
  $e = Get-Content $err -Raw
  if ($e) { Add-Content -Path $Log -Value $e }
  Remove-Item $err -Force
}
if ($killed) { exit 124 }
exit 0
