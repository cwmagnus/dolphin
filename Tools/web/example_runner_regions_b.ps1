# Wait for count_b, then run MKW 300s with DEFAULT config (regions ON, no -Count) on node b:
# same-machine regions-vs-noreg comparison against the ab3 ctrl arm.
$wt = 'C:\dev\dolphin\wasm-tests'
$node = 'C:\dev\node\node.exe'
$bin = 'C:\dev\dolphin\build\wasm-node-release\Binaries\dolphin-emu-nogui.js'
$wd = 'C:\dev\dolphin\build\wasm-node-release\Binaries'
$deadline = (Get-Date).AddMinutes(90)
while (-not (Test-Path "$wt\mkw_count_b.done") -and (Get-Date) -lt $deadline) { Start-Sleep 5 }
try {
  & "$wt\run_remote.ps1" -Node $node -Bin $bin -Dol '/host/mkwii-usa.rvz' -HostDir $wt -Core 6 -TimeoutSec 300 -WorkDir $wd -Log "$wt\mkw_regions_b.log"
} catch {
  Add-Content "$wt\mkw_regions_b.err" $_
}
Set-Content "$wt\mkw_regions_b.done" "DONE $(Get-Date -Format o)"
