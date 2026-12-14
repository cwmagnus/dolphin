#!/bin/bash
# Memory of variants of the same run, in Node on the test machine: where the process's memory goes.
#
#   Tools/web/web-memory.sh [--deploy] [--emulated N] [--state FILE] [--seconds N]
#                           [--node-flags "--expose-gc ..."] [--limit MIB] VARIANT...
#     VARIANT = NAME[:NAME=VALUE;...], e.g.  all  nojit:DOLPHIN_JITWASM_TIER_UP=1000000000
#
# The variants run at the same time from the same state (default the Mario Kart Wii race, holding
# A) until --emulated seconds of emulated time (default 60), so they compare at the same point of
# the game however fast each runs. Prints, per variant, the last memory report
# ($DOLPHIN_MEM_REPORT: linear memory, malloc'd, resident, peak resident, JS heap) and the JIT's
# installed WebAssembly. Differences between variants attribute memory to what they switch off.
# Node's memory is a guide for Chrome's, not the same: check conclusions on a page.
# A variant whose process passes --limit MiB (default 4000) stops there and shows "over": several
# leaking variants at once would otherwise push the test machine into swapping.
. "$(dirname "$0")/testlib.sh"
emulated=60 state=mkw_race.sav seconds=900 deploy=0 node_flags= limit=4000 variants=()
while [ $# -gt 0 ]; do
  case $1 in
    --deploy) deploy=1 ;;
    --emulated) emulated=$2; shift ;;
    --state) state=$2; shift ;;
    --seconds) seconds=$2; shift ;;
    --node-flags) node_flags=$2; shift ;;
    --limit) limit=$2; shift ;;
    -*) die "unknown option $1" ;;
    *) variants+=("$1") ;;
  esac
  shift
done
[ ${#variants[@]} -gt 0 ] || die "give at least one VARIANT"
[ $deploy = 1 ] && "$WEB_TOOLS/web-deploy.sh" --node
dell_put "$WEB_TOOLS/dell/run-node.ps1" "$DOLPHIN_DELL_WEB/" || die "copy failed"
web=$(winpath "$DOLPHIN_DELL_WEB")
emu_args="-p headless -v Null -e /host/mkwii-usa.rvz -C Dolphin.Core.CPUCore=6 -C Dolphin.Core.EmulationSpeed=0"
[ -n "$state" ] && emu_args+=" -s /host/$state"
base="DOLPHIN_HOST_DIR=$(winpath "$DOLPHIN_DELL_TESTS");DOLPHIN_MEM_REPORT=2;DOLPHIN_MEM_LIMIT_MB=$limit"
base+=";DOLPHIN_INPUT_EMULATED=1"
base+=";DOLPHIN_INPUT_SCRIPT=3000:X:3000000,$((emulated * 1000)):@exit"

for v in "${variants[@]}"; do
  name=${v%%:*} env=; [ "$v" != "$name" ] && env=${v#*:}
  dell "powershell -NoProfile -ExecutionPolicy Bypass -File $web\\run-node.ps1 -Seconds $seconds -Log $web\\memory_$name.txt -WorkDir $(winpath "$DOLPHIN_DELL_NODE_BUILD") -Env \"$base${env:+;$env}\" -Args \"$emu_args\"${node_flags:+ -NodeFlags \"$node_flags\"}" > /dev/null &
done
wait
printf '%-14s %8s %8s %8s %8s %8s %10s\n' variant linear malloc rss peak jsheap 'jit MiB'
for v in "${variants[@]}"; do
  name=${v%%:*}
  out=$(dell "type $web\\memory_$name.txt")
  mem=$(echo "$out" | grep -a '^\[mem\] linear' | tail -1)
  jit=$(echo "$out" | grep -a '^\[jit\]' | tail -1 | grep -o 'installed [0-9]* ([0-9.]* MiB)' | grep -o '[0-9.]* MiB' | cut -d' ' -f1)
  read -r linear malloc rss peak jsheap <<< "$(echo "$mem" | grep -o '[0-9]* MiB' | cut -d' ' -f1 | tr '\n' ' ')"
  over=; echo "$out" | grep -aq 'over the limit' && over=' over'
  printf '%-14s %8s %8s %8s %8s %8s %10s%s\n' "$name" "$linear" "$malloc" "$rss" "$peak" "$jsheap" "${jit:-?}" "$over"
done
