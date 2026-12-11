# Detached A/B runner for node b: clean 600s control vs batch on identical hardware.
$wt = 'C:\dev\dolphin\wasm-tests'
$node = 'C:\dev\node\node.exe'
$bin = 'C:\dev\dolphin\build\wasm-node-release\Binaries\dolphin-emu-nogui.js'
$wd = 'C:\dev\dolphin\build\wasm-node-release\Binaries'
Get-Process node -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep 2
try {
  & "$wt\run_remote.ps1" -Node $node -Bin $bin -Dol '/host/mkwii-usa.rvz' -HostDir $wt -Core 6 -TimeoutSec 600 -WorkDir $wd -Log "$wt\ab3_ctrl.log" -NoRegions
  & "$wt\run_remote.ps1" -Node $node -Bin $bin -Dol '/host/mkwii-usa.rvz' -HostDir $wt -Core 6 -TimeoutSec 600 -WorkDir $wd -Log "$wt\ab3_batch.log" -NoRegions -FpBatch
} catch {
  Add-Content "$wt\ab3.err" $_
}
Set-Content "$wt\ab3.done" "DONE $(Get-Date -Format o)"
