#!/bin/bash
# Runs a game image headlessly on this machine in several configurations at once and compares
# them: emulated seconds reached, speed per 30 s of emulated time, and blocks compiled at matched
# emulated times (configurations that emulate the same thing compile the same blocks; a speed
# that comes with a different block count is a divergence, not a speedup).
#
# Usage: Tools/web/mkw_local.sh SECONDS LABEL[:VAR=1[,VAR=2...]] ...   (SECONDS 0 = analyze only)
#   e.g. Tools/web/mkw_local.sh 120 ctrl noreg:DOLPHIN_JITWASM_NO_REGIONS=1
# BUILD=<dir> as one of a label's variables runs that Binaries directory instead (an A/B of two
# builds). Instances running at once slow each other down by 10-20% and hide differences: for
# numbers to compare, run one label per invocation. "mean" is the speed over emulated seconds
# 40-100 (emulated time over wall time), which for Mario Kart Wii is the intro movie.
# Environment: DOLPHIN_GAME (default /host/mkwii-usa.rvz), DOLPHIN_TEST_DIR, DOLPHIN_WASM_BUILD,
# DOLPHIN_NODE_ARGS (extra node options), DOLPHIN_EXTRA_ARGS (extra emulator options, e.g.
# "-C Dolphin.Core.CPUThread=True" for dual core), DOLPHIN_STATE (a save state to start from, as the
# emulator sees it: /host/... is $DOLPHIN_TEST_DIR), DOLPHIN_MEAN (FROM-TO in emulated seconds
# for "mean", default 40-100), DOLPHIN_INPUT_SCRIPT (see node-pre.js).
# Logs go to $DOLPHIN_TEST_DIR/local_<label>.log.
#
# Real gameplay instead of the intro movie: a state saved in a Mario Kart Wii race, e.g. made with
#   DOLPHIN_INPUT_SCRIPT=$(python -c "print(','.join(f'{t}:X' for t in range(15000,112000,1500)) +
#       ',115000:@save:/host/mkw_race.sav')") Tools/web/mkw_local.sh 130 mksave
# (the A button every 1.5 s gets from the title screen into a Grand Prix race), then
#   DOLPHIN_STATE=/host/mkw_race.sav DOLPHIN_INPUT_SCRIPT=3000:X:600000 DOLPHIN_MEAN=250-330 #       Tools/web/mkw_local.sh 60 race
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${DOLPHIN_WASM_BUILD:-$REPO/build/wasm-node-release/Binaries}
WORK=${DOLPHIN_TEST_DIR:-$REPO/build/wasm-tests}
GAME=${DOLPHIN_GAME:-/host/mkwii-usa.rvz}
SECS=$1; shift
export MSYS_NO_PATHCONV=1
export DOLPHIN_HOST_DIR="$(cygpath -w "$WORK" 2>/dev/null || echo "$WORK")"
cd "$BUILD" || exit 1
labels=()
for spec in "$@"; do
  label=${spec%%:*}; labels+=("$label")
  [ "$SECS" = 0 ] && continue  # 0 seconds: only analyze the logs of an earlier run
  vars=(); [ "$spec" != "$label" ] && IFS=, read -ra vars <<< "${spec#*:}"
  dir=$BUILD
  for v in "${vars[@]}"; do [ "${v%%=*}" = BUILD ] && dir=${v#BUILD=}; done  # another build's Binaries
  ( cd "$dir" && env "${vars[@]}" X_UNUSED=1 timeout -s KILL "$SECS" node ${DOLPHIN_NODE_ARGS:-} dolphin-emu-nogui.js -p headless \
      -v Null -e "$GAME" ${DOLPHIN_STATE:+-s "$DOLPHIN_STATE"} -C Dolphin.Core.CPUCore=6 -C Dolphin.Core.EmulationSpeed=0 ${DOLPHIN_EXTRA_ARGS:-} \
      > "$WORK/local_$label.log" 2>&1 ) 2>/dev/null &
done
wait 2>/dev/null
PY=
for c in "${DOLPHIN_PYTHON:-}" python3 python py; do  # the Windows Store aliases answer but fail
  [ -n "$c" ] && "$c" -c pass >/dev/null 2>&1 && { PY=$c; break; }
done
[ -n "$PY" ] || { echo "mkw_local: no working python" >&2; exit 1; }
cd "$WORK" && "$PY" - "${DOLPHIN_MEAN:-40-100}" "${labels[@]}" <<'PYEOF'
import re, sys, statistics
lo, hi = (float(x) for x in sys.argv.pop(1).split('-'))
for label in sys.argv[1:]:
    samples, comp, err = [], {}, ''
    for line in open(f'local_{label}.log', encoding='utf-8', errors='replace'):
        m = re.search(r'speed (\d+)%\s+emulated ([\d.]+)s', line)
        if m:
            samples.append((float(m.group(2)), int(m.group(1))))
        m = re.search(r'\[jit\] compiled (\d+)', line)
        if m and samples:
            for t in (30, 60, 90, 120, 180, 240, 300, 450, 600):
                if samples[-1][0] >= t and t not in comp:
                    comp[t] = int(m.group(1))
        if 'RuntimeError' in line or 'Fatal' in line or 'Aborted' in line:
            err = '  !! ' + line.strip()[:70]
    end = samples[-1][0] if samples else 0.0
    buckets = {}
    for e, s in samples:
        buckets.setdefault(int(e // 30) * 30, []).append(s)
    wall = sum((e - pe) / s for (pe, _), (e, s) in zip(samples, samples[1:]) if lo <= pe and e <= hi and s)
    emu = sum(e - pe for (pe, _), (e, s) in zip(samples, samples[1:]) if lo <= pe and e <= hi and s)
    mean = f'  mean {emu / wall:.1f}%' if wall else ''
    row = ' '.join(f'{t}s:{int(statistics.median(v))}%' for t, v in sorted(buckets.items()))
    print(f'{label:14} emulated {end:7.1f}s{mean}{err}\n    speed  {row}\n    blocks {comp}')
PYEOF
