#!/bin/bash
# Race speed A/B on the test machine's page 1 (see testlib.sh), the one place speed is measured:
# pages 2 and 3 are closed first, the variants run alternately, and each run starts a fresh Chrome.
#
#   Tools/web/web-speed.sh [--pairs N] [--threading dual|single] VARIANT...
#     VARIANT = BUILD[:QUERY]: BUILD is a folder deployed with web-deploy.sh --as BUILD, QUERY
#     extra page query, e.g.  base  new  new:'&env=DOLPHIN_JITWASM_NO_RAS=1'
#
# Each run boots the Mario Kart Wii race state uncapped and measures emulated against real time
# from 15 s to 45 s. Prints every run and each variant's mean. Speed varies about +-1% between
# runs; the first run after a restart of the machine's Chrome is often low.
. "$(dirname "$0")/testlib.sh"
pairs=3 threading=dual variants=()
while [ $# -gt 0 ]; do
  case $1 in
    --pairs) pairs=$2; shift ;;
    --threading) threading=$2; shift ;;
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

status() {
  page_ctl 1 status '{}' 10 | "$PY" -c "import sys,json; v=json.load(sys.stdin)['value']; t=v['emulatedTime']; print(t['emulated'], t['real'])"
}
declare -A sums counts
for ((round = 1; round <= pairs; round++)); do
  for v in "${variants[@]}"; do
    build=${v%%:*} query=; [ "$v" != "$build" ] && query=${v#*:}
    dell "copy /y $web\\builds\\$build\\* $web\\site\\ >nul" > /dev/null || die "no build $build"
    page_restart 1
    page_ctl 1 reload "{\"query\":\"remote=full&config=Dolphin.Core.EmulationSpeed=0$query\"}" 20 > /dev/null
    sleep 5
    page_ctl 1 speedLimit '{"on":false}' 10 > /dev/null
    page_ctl 1 boot "{\"game\":\"mkwii-usa.rvz\",\"state\":\"mkw_race\",\"threading\":\"$threading\"}" 60 > /dev/null
    sleep 15; a=$(status); sleep 30; b=$(status)
    speed=$("$PY" -c "a='$a'.split(); b='$b'.split(); print('%.1f' % (100 * (float(b[0]) - float(a[0])) / (float(b[1]) - float(a[1]))))")
    echo "round $round  $v: $speed%"
    sums[$v]=$("$PY" -c "print(${sums[$v]:-0} + $speed)"); counts[$v]=$((${counts[$v]:-0} + 1))
  done
done
echo "means:"
for v in "${variants[@]}"; do
  echo "  $v: $("$PY" -c "print('%.1f%%' % (${sums[$v]} / ${counts[$v]}))")"
done
