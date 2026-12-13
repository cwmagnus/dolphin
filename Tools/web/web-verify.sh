#!/bin/bash
# Runs the JIT verifier ($DOLPHIN_JITWASM_VERIFY, see Tools/web/SWITCHES.md) on the test machine in
# headless Node: every compiled function's result is checked against the Interpreter.
#
#   Tools/web/web-verify.sh [--deploy] [--seconds N] [--game IMAGE] [--state FILE] [--dol FILE]
#                           [--input SCRIPT] [--env NAME=VALUE]...
#
# Defaults: the Mario Kart Wii race state for 900 s, holding A. --dol runs a program instead of a
# game (e.g. selftest_1.dol). Files are in $DOLPHIN_DELL_TESTS. --deploy copies
# build/wasm-node-release/Binaries first. Prints the verifier's summary and, if it found a
# difference, its report; exits 3 then; exits 1 if emulation crashed. For correctness only: Node's
# speed doesn't count.
. "$(dirname "$0")/testlib.sh"
seconds=900 game=mkwii-usa.rvz state=mkw_race.sav dol= input='3000:X:3000000' envs=() deploy=0
while [ $# -gt 0 ]; do
  case $1 in
    --deploy) deploy=1 ;;
    --seconds) seconds=$2; shift ;;
    --game) game=$2; shift ;;
    --state) state=$2; shift ;;
    --dol) dol=$2; state=; input=; shift ;;
    --input) input=$2; shift ;;
    --env) envs+=("$2"); shift ;;
    *) die "unknown argument $1" ;;
  esac
  shift
done
[ $deploy = 1 ] && "$WEB_TOOLS/web-deploy.sh" --node

image=/host/${dol:-$game}
emu_args="-p headless -v Null -e $image -C Dolphin.Core.CPUCore=6 -C Dolphin.Core.EmulationSpeed=0"
[ -n "$state" ] && emu_args+=" -s /host/$state"
env_list="DOLPHIN_HOST_DIR=$(winpath "$DOLPHIN_DELL_TESTS");DOLPHIN_JITWASM_VERIFY=1"
[ -n "$input" ] && env_list+=";DOLPHIN_INPUT_SCRIPT=$input"
for e in "${envs[@]}"; do env_list+=";$e"; done

dell_put "$WEB_TOOLS/dell/run-node.ps1" "$DOLPHIN_DELL_WEB/" || die "copy failed"
log=$(winpath "$DOLPHIN_DELL_WEB")\\verify.txt
dell "powershell -NoProfile -ExecutionPolicy Bypass -File $(winpath "$DOLPHIN_DELL_WEB")\\run-node.ps1 -Seconds $seconds -Log $log -WorkDir $(winpath "$DOLPHIN_DELL_NODE_BUILD") -Env \"$env_list\" -Args \"$emu_args\""
out=$(dell "type $log $log.err 2>nul")
echo "$out" | grep -a '^\[verify\]' | grep -av 'DIFFERENCE' | tail -1
if echo "$out" | grep -aq 'DIFFERENCE'; then
  echo "$out" | sed -n '/DIFFERENCE/,/function.s listing/p'
  exit 3
fi
if echo "$out" | grep -aq 'RuntimeError\|Aborted(\|An error occurred'; then
  echo "emulation crashed:"
  echo "$out" | grep -a -A12 'An error occurred\|RuntimeError\|Aborted(' | head -30
  exit 1
fi
echo "no differences"
