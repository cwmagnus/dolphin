# Builds the WebAssembly (Emscripten) version of Dolphin.
#
# Usage: Tools\web\build.ps1 [-Config release|debug] [-Node] [-Profiling] [-Configure] [-Target <name>]
#
# Output goes to build\wasm-<config>\Binaries (browser build; serve it with serve.py there) or,
# with -Node, build\wasm-node-release\Binaries (headless build for Node.js, release only).
# -Profiling links the same objects again with function names kept, into Binaries\profiling
# (target dolphin-nogui-profiling): only a relink, and the normal build stays as it is.
#
# Requires emsdk (https://github.com/emscripten-core/emsdk) installed and activated.
# Set $env:EMSDK or pass -Emsdk; defaults to D:\emsdk.

param(
  [ValidateSet('release', 'debug')] [string] $Config = 'release',
  [switch] $Node,
  [switch] $Configure,
  [switch] $ConfigureOnly,
  [switch] $KeepGoing,
  # Also/only link Binaries\profiling, with function names kept (for CPU profiles).
  [switch] $Profiling,
  [string] $Target = '',
  [string] $Emsdk = $(if ($env:EMSDK) { $env:EMSDK } else { 'D:\emsdk' })
)

# Native tools write progress to stderr; don't let PowerShell treat that as a terminating error.
$ErrorActionPreference = 'Continue'
$repo = Resolve-Path (Join-Path $PSScriptRoot '..\..')

if (-not (Test-Path (Join-Path $Emsdk 'upstream\emscripten'))) {
  throw "emsdk not found at '$Emsdk'. Install it or pass -Emsdk."
}

# Pull emsdk's environment (EMSDK, PATH to emcc/node/python) into this process.
$envLines = & cmd /c "`"$Emsdk\emsdk_env.bat`" >nul 2>&1 && set"
foreach ($line in $envLines) {
  if ($line -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

# Ninja may come from pip (python -m pip install --user ninja).
if (-not (Get-Command ninja -ErrorAction SilentlyContinue)) {
  $pipNinja = & python -c "import ninja,os;print(ninja.BIN_DIR)" 2>$null
  if ($pipNinja) { $env:PATH = "$pipNinja;$env:PATH" } else { throw 'ninja not found' }
}

Push-Location $repo
try {
  $preset = if ($Node) { 'wasm-node-release' } else { "wasm-$Config" }
  $buildDir = "build/$preset"
  if ($Profiling -and ($Target -eq '' -or $Target -eq 'dolphin-nogui')) {
    $Target = 'dolphin-nogui-profiling'
  }
  # build.ninja only exists after a configure succeeded.
  if ($Configure -or $ConfigureOnly -or -not (Test-Path "$buildDir/build.ninja")) {
    cmake --preset $preset
    if ($LASTEXITCODE) { throw "configure failed ($LASTEXITCODE)" }
  }
  if ($ConfigureOnly) { return }
  $buildArgs = @('--build', $buildDir)
  if ($Target) { $buildArgs += @('--target', $Target) }
  if ($KeepGoing) { $buildArgs += @('--', '-k', '0') }
  cmake @buildArgs
  if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
} finally {
  Pop-Location
}
