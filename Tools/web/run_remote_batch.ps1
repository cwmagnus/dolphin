# Remote-side batch runner for Tools/web/run_tests.sh (DOLPHIN_REMOTE mode).
# Runs a whole job list on this machine with bounded parallelism, one child powershell per job
# (each executing run_remote.ps1, which owns the per-job timeout/kill), then exits when all are
# done. This keeps the whole suite to a single SSH session instead of one per test, which
# Win32-OpenSSH cannot sustain under parallel load.
param(
  [Parameter(Mandatory)][string]$JobFile,   # lines: label|dolname|core|timeoutSec|noRegions(0/1)|fpBatch(0/1)|batchRegions(0/1)
  [Parameter(Mandatory)][string]$Node,
  [Parameter(Mandatory)][string]$Bin,
  [Parameter(Mandatory)][string]$WorkDir,   # cwd for the runs (.data preload resolves here)
  [Parameter(Mandatory)][string]$HostDir,   # mounted at /host inside the emulated FS
  [Parameter(Mandatory)][string]$OutDir,    # where run_remote.ps1 lives and writes logs
  [int]$Jobs = 6
)
$ErrorActionPreference = 'Continue'
$spec = @(Get-Content $JobFile | Where-Object { $_.Trim() })
$runner = Join-Path $OutDir 'run_remote.ps1'
$running = @()
$idx = 0
while ($idx -lt $spec.Count -or $running.Count -gt 0) {
  while ($idx -lt $spec.Count -and $running.Count -lt $Jobs) {
    $f = $spec[$idx].Split('|'); $idx++
    $label = $f[0]; $dol = $f[1]; $core = [int]$f[2]; $tmo = [int]$f[3]
    $nr = @(); if ($f.Count -gt 4 -and $f[4] -eq '1') { $nr = @('-NoRegions') }
    if ($f.Count -gt 5 -and $f[5] -eq '1') { $nr += '-FpBatch' }
    if ($f.Count -gt 6 -and $f[6] -eq '1') { $nr += '-BatchRegions' }
    # NOTE: the concatenation must happen outside the @() array literal - in argument mode
    # '/host/' + $dol is NOT evaluated and splits into two tokens.
    $dolPath = '/host/' + $dol
    $psArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $runner,
      '-Node', $Node, '-Bin', $Bin, '-Dol', $dolPath, '-HostDir', $HostDir,
      '-Core', $core, '-TimeoutSec', $tmo, '-WorkDir', $WorkDir,
      '-Log', (Join-Path $OutDir ($label + '.log'))) + $nr
    $p = Start-Process powershell -ArgumentList $psArgs -PassThru -WindowStyle Hidden
    $running += [pscustomobject]@{ P = $p; Label = $label }
    Write-Host "[remote-batch] started $label"
  }
  Start-Sleep -Milliseconds 400
  $running = @($running | Where-Object { -not $_.P.HasExited })
}
Write-Host "[remote-batch] all $($spec.Count) jobs finished"
exit 0
