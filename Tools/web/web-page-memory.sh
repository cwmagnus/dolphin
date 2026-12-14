#!/bin/bash
# Memory of Chrome's renderer process while a page runs a save state uncapped, per variant.
#
#   Tools/web/web-page-memory.sh [--seconds N] [--every N] [--limit MIB] [--state NAME] VARIANT...
#     VARIANT = BUILD[:QUERY], BUILD a folder of builds/ on the test machine (web-deploy.sh --as),
#     QUERY extra page query, e.g.  new  old  new:'&env=DOLPHIN_JITWASM_CACHE_MB=32'
#
# Runs the variants one after another on page 1 (default 120 s each, a sample every 20 s) and
# prints one line per variant: the samples in MiB. A variant that passes --limit (default 6000)
# stops there. A small JIT cache (DOLPHIN_JITWASM_CACHE_MB) makes the JIT discard code all the
# time, which shows in a minute whether discarded code is given back.
. "$(dirname "$0")/testlib.sh"
seconds=120 every=20 limit=6000 state=mkw_race variants=()
while [ $# -gt 0 ]; do
  case $1 in
    --seconds) seconds=$2; shift ;;
    --every) every=$2; shift ;;
    --limit) limit=$2; shift ;;
    --state) state=$2; shift ;;
    -*) die "unknown option $1" ;;
    *) variants+=("$1") ;;
  esac
  shift
done
[ ${#variants[@]} -gt 0 ] || die "give at least one VARIANT"
web=$(winpath "$DOLPHIN_DELL_WEB")
renderer_mib() {
  dell "powershell -NoProfile -C \"\$t=0; Get-CimInstance Win32_Process -Filter \\\"Name='chrome.exe'\\\" | ? { \$_.CommandLine -match 'chrome-test-profile' -and \$_.CommandLine -match 'type=renderer' } | % { \$t += (Get-Process -Id \$_.ProcessId).PrivateMemorySize64 }; [math]::Round(\$t/1MB)\""
}
for v in "${variants[@]}"; do
  build=${v%%:*} query=; [ "$v" != "$build" ] && query=${v#*:}
  dell "copy /y $web\\builds\\$build\\* $web\\site\\ >nul && copy /y $web\\library\\*.sav $web\\site\\captures\\ >nul" > /dev/null
  page_restart 1 > /dev/null 2>&1; ensure_forward 1
  page_ctl 1 reload "{\"query\":\"remote=full&config=Dolphin.Core.EmulationSpeed=0$query\"}" 20 > /dev/null
  sleep 5
  page_ctl 1 speedLimit '{"on":false}' 10 > /dev/null
  page_ctl 1 boot "{\"game\":\"mkwii-usa.rvz\",\"state\":\"$state\",\"threading\":\"dual\"}" 60 > /dev/null
  samples=
  for ((t = every; t <= seconds; t += every)); do
    sleep "$every"
    m=$(renderer_mib); samples+=" $m"
    [ "${m:-0}" -gt "$limit" ] && { samples+=" (over $limit, stopped)"; break; }
  done
  speed=$(page_ctl 1 status '{}' 10 | "$PY" -c "import sys,json; t=json.load(sys.stdin)['value']['emulatedTime']; print(round(100*t['emulated']/t['real']))" 2>/dev/null)
  page_ctl 1 stop '{}' 30 > /dev/null 2>&1
  printf '%-40s %s MiB  (speed %s%%)\n' "$v" "$samples" "${speed:-?}"
done
