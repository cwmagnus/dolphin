#!/bin/bash
# Runs two variants of the same deterministic run in Node on the test machine and finds where
# they first differ: the timeslice (emulated time) and the registers there.
#
#   Tools/web/web-bisect.sh [--deploy] [--seconds N] [--emulated N] [--state FILE] [--input SCRIPT]
#                           --a 'NAME=VALUE;...' --b 'NAME=VALUE;...'
#
# Both runs use single core, $DOLPHIN_JITWASM_DETERMINISTIC, input on emulated time
# ($DOLPHIN_INPUT_EMULATED) and a trace of every timeslice ($DOLPHIN_TRACE). A and B add their own
# switches, e.g. --a '' --b 'DOLPHIN_JITWASM_NO_RAS=1' (a correct JIT feature changes nothing),
# or --a 'DOLPHIN_JITWASM_TIER_UP=1000000000' (all Cached Interpreter) --b ''. Defaults: the
# Mario Kart Wii race state, holding A, ending after --emulated seconds of emulated time (default
# 30; --seconds is the wall-clock limit, default 600). Exit code 0 if the traces agree, 1 if not.
# Two runs of the same variant should agree; if they don't, something isn't deterministic yet.
. "$(dirname "$0")/testlib.sh"
seconds=600 emulated=30 state=mkw_race.sav input='3000:X:3000000' a= b= deploy=0 game=mkwii-usa.rvz
while [ $# -gt 0 ]; do
  case $1 in
    --deploy) deploy=1 ;;
    --seconds) seconds=$2; shift ;;
    --emulated) emulated=$2; shift ;;
    --state) state=$2; shift ;;
    --input) input=$2; shift ;;
    --game) game=$2; shift ;;
    --a) a=$2; shift ;;
    --b) b=$2; shift ;;
    *) die "unknown argument $1" ;;
  esac
  shift
done
[ $deploy = 1 ] && "$WEB_TOOLS/web-deploy.sh" --node
dell_put "$WEB_TOOLS/dell/run-node.ps1" "$WEB_TOOLS/dell/trace-diff.mjs" "$DOLPHIN_DELL_WEB/" || die "copy failed"
web=$(winpath "$DOLPHIN_DELL_WEB")
tests=$(winpath "$DOLPHIN_DELL_TESTS")
emu_args="-p headless -v Null -e /host/$game -C Dolphin.Core.CPUCore=6 -C Dolphin.Core.EmulationSpeed=0"
# Single core, and a fixed real-time clock instead of the host's.
emu_args+=" -C Dolphin.Core.CPUThread=False -C Dolphin.Core.EnableCustomRTC=True"
# No emulated Wii Remote: its pointer smooths input on the host clock (ControllerEmu::Cursor).
emu_args+=" -C Wiimote.Wiimote1.Source=0"
[ -n "$state" ] && emu_args+=" -s /host/$state"
base="DOLPHIN_HOST_DIR=$tests;DOLPHIN_JITWASM_DETERMINISTIC=1;DOLPHIN_INPUT_EMULATED=1"
base+=";DOLPHIN_INPUT_SCRIPT=${input:+$input,}$((emulated * 1000)):@exit"

# run LABEL EXTRA_ENV: one run, its trace in DOLPHIN_DELL_TESTS/trace_LABEL.txt.
run() {
  local env="$base;DOLPHIN_TRACE=/host/trace_$1.txt"
  [ -n "$2" ] && env+=";$2"
  dell "powershell -NoProfile -ExecutionPolicy Bypass -File $web\\run-node.ps1 -Seconds $seconds -Log $web\\bisect_$1.txt -WorkDir $(winpath "$DOLPHIN_DELL_NODE_BUILD") -Env \"$env\" -Args \"$emu_args\"" > /dev/null
}
run a "$a" & run b "$b" & wait
result=$(dell "\"C:\\Program Files\\nodejs\\node.exe\" $web\\trace-diff.mjs $tests\\trace_a.txt $tests\\trace_b.txt")
echo "$result"
case $result in same*) exit 0 ;; esac

# Registers of both at the first differing timeslice and the one before.
read -r _ line before ticks_a ticks_b <<< "$(echo "$result" | head -1)"
for at in "$before" "$ticks_a"; do
  run a "$a;DOLPHIN_TRACE_DUMP=$at" & run b "$b;DOLPHIN_TRACE_DUMP=$at" & wait
  for v in a b; do
    dell "type $web\\bisect_$v.txt" | sed -n '/^\[trace\] registers/,/msr/p' > "$REPO/build/wasm-tests/bisect_${v}_$at.txt"
  done
  echo "registers at ticks $at (A | B, differing lines):"
  diff "$REPO/build/wasm-tests/bisect_a_$at.txt" "$REPO/build/wasm-tests/bisect_b_$at.txt" | grep '^[<>]' | head -20 || echo "  (none)"
done
exit 1
