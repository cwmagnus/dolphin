# Runs the Node build of Dolphin on the test machine with a time limit (for Tools/web/web-*.sh).
#   run-node.ps1 -Seconds N -Log FILE -WorkDir BINARIES -Env "A=1;B=2" -Args "emulator arguments"
#                [-NodeFlags "--expose-gc ..."]
# (Env is split at semicolons: input scripts have commas.)
# stdout goes to FILE, stderr to FILE.err. Prints "exit CODE" or "timeout after N s".
param([int]$Seconds = 600, [Parameter(Mandatory)][string]$Log, [Parameter(Mandatory)][string]$WorkDir,
      [string]$Env = '', [string]$Args = '', [string]$NodeFlags = '', [string]$Node = 'C:\Program Files\nodejs\node.exe')
foreach ($kv in ($Env -split ';' | Where-Object { $_ })) {
  $name, $value = $kv -split '=', 2
  Set-Item "env:$name" $value
}
$argList = @($NodeFlags -split ' ' | Where-Object { $_ }) + @('dolphin-emu-nogui.js') + ($Args -split ' ' | Where-Object { $_ })
$p = Start-Process -FilePath $Node -ArgumentList $argList -WorkingDirectory $WorkDir `
     -RedirectStandardOutput $Log -RedirectStandardError "$Log.err" -PassThru -WindowStyle Hidden
# Without touching the handle now, ExitCode stays empty after the process ends.
$null = $p.Handle
if ($p.WaitForExit($Seconds * 1000)) { "exit $($p.ExitCode)" }
else { Stop-Process -Id $p.Id -Force; "timeout after $Seconds s" }
