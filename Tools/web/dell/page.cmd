@echo off
rem Starts test page %1 (1, 2 or 3) on the test machine: its development server (serve.mjs, if not
rem running) and a fresh Chrome with its own profile, showing the page with remote control on.
rem Run by the scheduled tasks DolphinWeb, DolphinWeb2 and DolphinWeb3 in the signed-in desktop
rem session (see Tools/web/testlib.sh). Arg 2: extra page query. Expects this folder's files in
rem %WEB% (default C:\dev\web) with site, site2, site3 and library under it.
setlocal
if "%WEB%"=="" set WEB=C:\dev\web
if "%1"=="1" (set PORT=8080& set SITE=site& set PROFILE=chrome-test-profile& set DEBUG=9333& set CHANNEL=full& set X=0)
if "%1"=="2" (set PORT=8090& set SITE=site2& set PROFILE=chrome-second& set DEBUG=9334& set CHANNEL=two& set X=1150)
if "%1"=="3" (set PORT=8092& set SITE=site3& set PROFILE=chrome-third& set DEBUG=9335& set CHANNEL=three& set X=300)
if "%PORT%"=="" (echo usage: page.cmd 1^|2^|3 & exit /b 1)
powershell -NoProfile -Command "Get-CimInstance Win32_Process -Filter \"Name='chrome.exe'\" | Where-Object { $_.CommandLine -like '*%PROFILE%*' -and $_.CommandLine -notlike '*--type=*' } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }"
powershell -NoProfile -Command "if (-not (Get-NetTCPConnection -LocalPort %PORT% -State Listen -ErrorAction SilentlyContinue)) { Start-Process -WindowStyle Minimized 'C:\Program Files\nodejs\node.exe' -ArgumentList '%WEB%\serve.mjs','%WEB%\%SITE%','%PORT%','--library','%WEB%\library' }"
ping -n 3 127.0.0.1 >nul
rem The flags keep Chrome from throttling the page when it's covered or in the background.
start "" "C:\Program Files\Google\Chrome\Application\chrome.exe" --user-data-dir=%WEB%\%PROFILE% --no-first-run --no-default-browser-check --disable-backgrounding-occluded-windows --disable-renderer-backgrounding --disable-background-timer-throttling --autoplay-policy=no-user-gesture-required --disable-features=UseEcoQoSForBackgroundProcess,IntensiveWakeUpThrottling --hide-crash-restore-bubble --remote-debugging-port=%DEBUG% --new-window --window-position=%X%,0 --window-size=1100,800 "http://localhost:%PORT%/?remote=%CHANNEL%%~2"
