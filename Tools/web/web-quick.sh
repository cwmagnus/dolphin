#!/bin/bash
# The quick check for iterating (about a minute): everything at once on the test machine, in Node.
#
#   Tools/web/web-quick.sh [--no-deploy] [--bless] [--emulated N] [--env 'NAME=VALUE;...']
#
# 1. The selftest: 56 runs, all CPU cores and JIT variants, checksums against the expected ones.
# 2. Deterministic runs of short pieces of Mario Kart Wii (single core, see web-bisect.sh), each
#    trace compared with the one kept from the last --bless. A change that shouldn't change what
#    the game does (a speedup, a refactoring, a memory fix) must leave every timeslice the same;
#    if one differs, the line says where, and web-bisect.sh shows the registers there.
#
# --bless keeps this build's traces as the ones to compare with: after a change that is meant to
# change timing, and whenever the states or the trace format change. --env adds switches to the
# deterministic runs (to check a switch against the kept traces without a rebuild).
# This is for correctness while iterating. Speed is web-speed.sh (--quick for one short pair),
# pictures web-fifo.sh --feature, and the full set runs every night (dell/nightly.mjs).
. "$(dirname "$0")/testlib.sh"
deploy=1 bless=0 emulated=5 extra=
while [ $# -gt 0 ]; do
  case $1 in
    --no-deploy) deploy=0 ;;
    --bless) bless=1 ;;
    --emulated) emulated=$2; shift ;;
    --env) extra=$2; shift ;;
    *) die "unknown argument $1" ;;
  esac
  shift
done
start=$SECONDS
[ $deploy = 1 ] && { "$WEB_TOOLS/web-deploy.sh" --node > /dev/null || die "deploy failed"; }
dell_put "$WEB_TOOLS/dell/run-node.ps1" "$WEB_TOOLS/dell/trace-diff.mjs" "$WEB_TOOLS/dell/nightly.mjs" "$DOLPHIN_DELL_WEB/" || die "copy failed"
web=$(winpath "$DOLPHIN_DELL_WEB")
tests=$(winpath "$DOLPHIN_DELL_TESTS")
node='"C:\Program Files\nodejs\node.exe"'
states=(mkw_race mkw_race_start mkw_race_mid)
out=$(mktemp -d)

dell "cd /d $web && $node nightly.mjs --skip verify,consistency,fifo --no-report" 2>&1 | grep "selftest" > "$out/selftest" &
for state in "${states[@]}"; do
  (
    args="-p headless -v Null -e /host/mkwii-usa.rvz -C Dolphin.Core.CPUCore=6 -C Dolphin.Core.EmulationSpeed=0"
    args+=" -C Dolphin.Core.CPUThread=False -C Dolphin.Core.EnableCustomRTC=True -C Wiimote.Wiimote1.Source=0"
    args+=" -s /host/$state.sav"
    env="DOLPHIN_HOST_DIR=$tests;DOLPHIN_JITWASM_DETERMINISTIC=1;DOLPHIN_INPUT_EMULATED=1"
    env+=";DOLPHIN_INPUT_SCRIPT=1000:X:3000000,$((emulated * 1000)):@exit;DOLPHIN_TRACE=/host/quick_$state.txt"
    [ -n "$extra" ] && env+=";$extra"
    ran=$(dell "powershell -NoProfile -ExecutionPolicy Bypass -File $web\\run-node.ps1 -Seconds 300 -Log $web\\quick_$state.txt -WorkDir $(winpath "$DOLPHIN_DELL_NODE_BUILD") -Env \"$env\" -Args \"$args\"")
    if [ "$ran" != "exit 0" ]; then
      echo "$state: FAILED ($ran), log in $web\\quick_$state.txt" > "$out/$state"
    elif [ $bless = 1 ]; then
      dell "copy /y $tests\\quick_$state.txt $tests\\quick_golden_${emulated}_$state.txt >nul"
      echo "$state: kept ($(dell "find /c /v \"\" < $tests\\quick_$state.txt") timeslices)" > "$out/$state"
    else
      result=$(dell "if exist $tests\\quick_golden_${emulated}_$state.txt ($node $web\\trace-diff.mjs $tests\\quick_golden_${emulated}_$state.txt $tests\\quick_$state.txt) else (echo no kept trace: run with --bless first)" | head -1)
      case $result in
        same*) echo "$state: $result" ;;
        *) echo "$state: FAILED: $result" ;;
      esac > "$out/$state"
    fi
  ) &
done
wait
cat "$out/selftest"; for state in "${states[@]}"; do cat "$out/$state"; done
echo "$((SECONDS - start)) s"
grep -q "FAILED\|no kept" "$out"/* && { rm -r "$out"; exit 1; }
grep -q "all checksums match" "$out/selftest" || { rm -r "$out"; exit 1; }
rm -r "$out"
