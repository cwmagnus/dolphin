# Wait for plain_a to finish, then run MKW 300s with -Count (+ block profile) on node a.
$wt = 'C:\dev\dolphin\wasm-tests'
$node = 'C:\dev\node\node.exe'
$bin = 'C:\dev\dolphin\build\wasm-node-release\Binaries\dolphin-emu-nogui.js'
$wd = 'C:\dev\dolphin\build\wasm-node-release\Binaries'
$deadline = (Get-Date).AddMinutes(30)
while (-not (Test-Path "$wt\mkw_plain_a.done") -and (Get-Date) -lt $deadline) { Start-Sleep 5 }
$env:DOLPHIN_JITWASM_PROFILE = '/host/mkw_profile_a.txt'
try {
  & "$wt\run_remote.ps1" -Node $node -Bin $bin -Dol '/host/mkwii-usa.rvz' -HostDir $wt -Core 6 -TimeoutSec 300 -WorkDir $wd -Log "$wt\mkw_count_a.log" -Count
} catch {
  Add-Content "$wt\mkw_count_a.err" $_
}
Set-Content "$wt\mkw_count_a.done" "DONE $(Get-Date -Format o)"
