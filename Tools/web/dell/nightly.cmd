@echo off
rem Run by the scheduled task DolphinNightly on the test machine: see nightly.mjs.
cd /d C:\dev\web
"C:\Program Files\nodejs\node.exe" nightly.mjs > C:\dev\web\nightly\run.log 2>&1
