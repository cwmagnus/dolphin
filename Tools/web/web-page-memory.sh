#!/bin/bash
# Memory of Chrome's renderer process while a page runs a save state uncapped, per variant.
#
#   Tools/web/web-page-memory.sh [--seconds N] [--every N] [--limit MIB] [--state NAME] VARIANT...
#     VARIANT = BUILD[:QUERY], BUILD a folder of builds/ on the test machine (web-deploy.sh --as),
#     QUERY extra page query, e.g.  new  old  new:'&env=DOLPHIN_JITWASM_CACHE_MB=32'
#
# Runs the variants one after another on page 1 (default 120 s each, a sample every 20 s) and
# prints one line per variant: the samples in MiB. A variant that passes --limit
# (default 6000) stops there. A small JIT cache (DOLPHIN_JITWASM_CACHE_MB) makes the JIT discard
# code all the time, which shows in a minute whether discarded code is given back.
# --parallel runs three variants at a time, one per test page. Only for what doesn't depend on
# speed: the pages' windows overlap, and Chrome holds a covered page to about 60 FPS, so the
# pages compile and discard code at different rates.
. "$(dirname "$0")/testlib.sh"
seconds=120 every=20 limit=6000 state=mkw_race parallel=0 variants=()
while [ $# -gt 0 ]; do
  case $1 in
    --seconds) seconds=$2; shift ;;
    --every) every=$2; shift ;;
    --limit) limit=$2; shift ;;
    --state) state=$2; shift ;;
    --parallel) parallel=1 ;;
    -*) die "unknown option $1" ;;
    *) variants+=("$1") ;;
  esac
  shift
done
[ ${#variants[@]} -gt 0 ] || die "give at least one VARIANT"
web=$(winpath "$DOLPHIN_DELL_WEB")
renderer_mib() {
  dell "powershell -NoProfile -C \"\$t=0; Get-CimInstance Win32_Process -Filter \\\"Name='chrome.exe'\\\" | ? { \$_.CommandLine -match '$(page_profile "$1")' -and \$_.CommandLine -match 'type=renderer' } | % { \$t += (Get-Process -Id \$_.ProcessId).PrivateMemorySize64 }; [math]::Round(\$t/1MB)\""
}
run_variant() {
  local n=$1 v=$2 build query samples= m t
  build=${v%%:*} query=; [ "$v" != "$build" ] && query=${v#*:}
  dell "copy /y $web\\builds\\$build\\* $web\\$(page_site "$n")\\ >nul && copy /y $web\\library\\*.sav $web\\$(page_site "$n")\\captures\\ >nul" > /dev/null
  page_restart "$n" > /dev/null 2>&1; ensure_forward "$n"
  page_ctl "$n" reload "{\"query\":\"remote=$(page_channel "$n")&config=Dolphin.Core.EmulationSpeed=0$query\"}" 20 > /dev/null
  sleep 5
  # Each page's Chrome profile has its own copy of the game (a no-op when it is there).
  page_ctl "$n" importGame '{"name":"mkwii-usa.rvz"}' 900 > /dev/null
  page_ctl "$n" speedLimit '{"on":false}' 10 > /dev/null
  page_ctl "$n" boot "{\"game\":\"mkwii-usa.rvz\",\"state\":\"$state\",\"threading\":\"dual\"}" 60 > /dev/null
  for ((t = every; t <= seconds; t += every)); do
    sleep "$every"
    m=$(renderer_mib "$n"); samples+=" $m"
    [ "${m:-0}" -gt "$limit" ] && { samples+=" (over $limit, stopped)"; break; }
  done
  page_ctl "$n" stop '{}' 30 > /dev/null 2>&1
  printf '%-44s %s MiB\n' "$v" "$samples"
}
if [ $parallel = 0 ]; then
  for v in "${variants[@]}"; do run_variant 1 "$v"; done
  exit
fi
for ((i = 0; i < ${#variants[@]}; i += 3)); do
  for n in 1 2 3; do
    v=${variants[i + n - 1]}
    [ -n "$v" ] && run_variant "$n" "$v" &
  done
  wait
done
