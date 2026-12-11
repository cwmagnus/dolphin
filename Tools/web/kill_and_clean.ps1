Get-Process node -ErrorAction SilentlyContinue | Stop-Process -Force
Get-CimInstance Win32_Process | Where-Object { $_.CommandLine -and ($_.CommandLine -like '*runner_ab3*' -or $_.CommandLine -like '*runner_region_a*') } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Start-Sleep 1
Remove-Item C:\dev\dolphin\wasm-tests\ab3*.log, C:\dev\dolphin\wasm-tests\ab3.done, C:\dev\dolphin\wasm-tests\ab3.err, C:\dev\dolphin\wasm-tests\mkw_region_batch.* -Force -ErrorAction SilentlyContinue
Write-Host CLEAN_DONE
