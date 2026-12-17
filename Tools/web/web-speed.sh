#!/bin/bash
# Race speed A/B on the test machine's page 1 (see testlib.sh), the one place speed is measured:
# pages 2 and 3 are closed first, the variants run alternately, and each run starts a fresh Chrome.
#
#   Tools/web/web-speed.sh [--quick] [--pairs N] [--warm S] [--threading dual|single] [--game FILE --state NAME] VARIANT...
#     VARIANT = BUILD[:QUERY]: BUILD is a folder deployed with web-deploy.sh --as BUILD, QUERY
#     extra page query. A BUILD that is no such folder is only a label: the run uses the build that
#     page 1 has (so then use only labels). E.g.  base  new  new:'&env=DOLPHIN_JITWASM_NO_RAS=1'
#
# Each run boots a save state uncapped (default Mario Kart Wii's mkw_race; the states are in the
# library: mkw_menu, mkw_vehicles, mkw_race_start, mkw_race_mid, see TESTING.md) and measures
# emulated against real time from 15 s to 45 s. Prints every run and each variant's mean. Speed varies about +-1% between
# runs; the first run after a restart of the machine's Chrome is often low.
# --quick: one run each, measured from 8 s to 20 s (about 40 s a variant). Enough to see a change
# of 3% or more while iterating; confirm with the full run before trusting a smaller one.
# --warm S: start measuring S seconds after the load (default 15), to leave out what is still
# being compiled then.
. "$(dirname "$0")/testlib.sh"
pairs=3 threading=dual variants=() state=mkw_race warm=15 window=30 game=mkwii-usa.rvz
while [ $# -gt 0 ]; do
  case $1 in
    --pairs) pairs=$2; shift ;;
    --quick) pairs=1 warm=8 window=12 ;;
    --warm) warm=$2; shift ;;
    --threading) threading=$2; shift ;;
    --state) state=$2; shift ;;
    --game) game=$2; shift ;;
    -*) die "unknown option $1" ;;
    *) variants+=("$1") ;;
  esac
  shift
done
[ ${#variants[@]} -gt 0 ] || die "give at least one VARIANT"
PY=$(find_python)
web=$(winpath "$DOLPHIN_DELL_WEB")
page_close 2; page_close 3
ensure_forward 1
# The page loads states from its server's captures folder.
dell "copy /y $web\\library\\*.sav $web\\site\\captures\\ >nul" > /dev/null

status() {
  page_ctl 1 status '{}' 10 | "$PY" -c "import sys,json; v=json.load(sys.stdin)['value']; t=v['emulatedTime']; print(t['emulated'], t['real'])"
}
used=$(mktemp)
declare -A sums counts
for ((round = 1; round <= pairs; round++)); do
  for v in "${variants[@]}"; do
    build=${v%%:*} query=; [ "$v" != "$build" ] && query=${v#*:}
    dell "if exist $web\\builds\\$build\\*.wasm (copy /y $web\\builds\\$build\\* $web\\site\\ >nul && echo copied) else (echo label)" > "$used"
    grep -q "copied\|label" "$used" || die "could not copy build $build"
    [ $round = 1 ] && grep -q label "$used" && echo "$build: page 1's current build"
    page_restart 1
    page_ctl 1 reload "{\"query\":\"remote=full&config=Dolphin.Core.EmulationSpeed=0$query\"}" 20 > /dev/null
    sleep 5
    page_ctl 1 speedLimit '{"on":false}' 10 > /dev/null
    page_ctl 1 boot "{\"game\":\"$game\",\"state\":\"$state\",\"threading\":\"$threading\"}" 60 > /dev/null
    sleep $warm; a=$(status); sleep $window; b=$(status)
    speed=$("$PY" -c "a='$a'.split(); b='$b'.split(); print('%.1f' % (100 * (float(b[0]) - float(a[0])) / (float(b[1]) - float(a[1]))))")
    echo "round $round  $v: $speed%"
    sums[$v]=$("$PY" -c "print(${sums[$v]:-0} + $speed)"); counts[$v]=$((${counts[$v]:-0} + 1))
  done
done
echo "means:"
for v in "${variants[@]}"; do
  echo "  $v: $("$PY" -c "print('%.1f%%' % (${sums[$v]} / ${counts[$v]}))")"
done
