# Wait for the ab3 A/B to finish, then run MKW 300s with -Count (noreg, matching the ctrl arm).
$wt = 'C:\dev\dolphin\wasm-tests'
$node = 'C:\dev\node\node.exe'
$bin = 'C:\dev\dolphin\build\wasm-node-release\Binaries\dolphin-emu-nogui.js'
$wd = 'C:\dev\dolphin\build\wasm-node-release\Binaries'
$deadline = (Get-Date).AddMinutes(60)
while (-not (Test-Path "$wt\ab3.done") -and (Get-Date) -lt $deadline) { Start-Sleep 5 }
try {
  & "$wt\run_remote.ps1" -Node $node -Bin $bin -Dol '/host/mkwii-usa.rvz' -HostDir $wt -Core 6 -TimeoutSec 300 -WorkDir $wd -Log "$wt\mkw_count_b.log" -NoRegions -Count
} catch {
  Add-Content "$wt\mkw_count_b.err" $_
}
Set-Content "$wt\mkw_count_b.done" "DONE $(Get-Date -Format o)"
