#!/bin/bash
# Test harness for the WebAssembly port: CPU core correctness and benchmarks.
#
# Usage: Tools/web/run_tests.sh [--selftest | --bench | --game [SECONDS] | --all]
#
# --selftest  Builds eight random-instruction DOLs (Tools/web/make-test-dol.py) and runs each on
#             the interpreter (CPUCore 0), CachedInterpreter (5), JitWasm (6) and JitWasm without
#             regions, comparing the register/buffer checksum against selftest_expected.txt.
# --bench     Runs the two CPU benchmarks (tight loop, and the same split into short blocks) on
#             each CPU core with the speed cap disabled, and prints median emulation speed.
# --game      Boots a real game image headlessly on JitWasm and the Cached Interpreter and reports
#             emulation speed and errors - a stability/perf smoke test. The image comes from
#             DOLPHIN_GAME or $DOLPHIN_TEST_DIR/mkwii-usa.rvz; SECONDS defaults to 120.
#
# Environment overrides:
#   DOLPHIN_WASM_BUILD     build directory containing dolphin-emu-nogui.js
#                          (default: build/wasm-node-release/Binaries)
#   DOLPHIN_NODE           node executable (searched on PATH, then emsdk's node)
#   DOLPHIN_PYTHON         python for make-test-dol.py (searched on PATH, then emsdk's)
#   DOLPHIN_TEST_DIR       scratch directory for DOLs and logs (default: build/wasm-tests)
#   DOLPHIN_TEST_JOBS      parallelism, default 6. Each process commits its whole wasm heap up
#                          front, so too many at once can exhaust the machine's commit charge and
#                          fail startup with "WebAssembly.Memory(): could not allocate memory".
#   DOLPHIN_TEST_TIMEOUT   per-run timeout in seconds (default: 15 selftest, 30 bench)
#   DOLPHIN_GAME           game image for --game (default: $DOLPHIN_TEST_DIR/mkwii-usa.rvz)
#   DOLPHIN_GAME_TIME      default --game duration in seconds (default: 120)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
BUILD=${DOLPHIN_WASM_BUILD:-$REPO/build/wasm-node-release/Binaries}
WORK=${DOLPHIN_TEST_DIR:-$REPO/build/wasm-tests}
JOBS=${DOLPHIN_TEST_JOBS:-6}
EXPECTED=$HERE/selftest_expected.txt
MODE=${1:---all}

die() { echo "run_tests: $*" >&2; exit 1; }
[ -f "$BUILD/dolphin-emu-nogui.js" ] || die "no dolphin-emu-nogui.js in $BUILD (build with Tools/web/build.ps1 -Node first)"

# Find node: PATH, then emsdk's.
if [ -z "${DOLPHIN_NODE:-}" ]; then
  DOLPHIN_NODE=$(command -v node 2>/dev/null)
  if [ -z "$DOLPHIN_NODE" ]; then
    for c in "${EMSDK:-}"/node/*/node.exe /c/dev/emsdk/node/*/node.exe; do
      [ -x "$c" ] && DOLPHIN_NODE=$c && break
    done
  fi
fi
[ -n "${DOLPHIN_NODE:-}" ] && [ -x "$DOLPHIN_NODE" ] || die "node not found; set DOLPHIN_NODE"

# Find a python that actually runs (Windows Store aliases answer but fail).
find_python() {
  for c in "${DOLPHIN_PYTHON:-}" python3 python "${EMSDK:-}"/python/*/python.exe /c/dev/emsdk/python/*/python.exe; do
    [ -n "$c" ] && [ -x "$c" ] && "$c" -c pass >/dev/null 2>&1 && { echo "$c"; return; }
  done
}
PY=$(find_python)

mkdir -p "$WORK" || die "cannot create $WORK"

# Runs execute from the build directory (the .data preload resolves relative to the cwd) with the
# scratch directory mounted at /host via DOLPHIN_HOST_DIR.
cd "$BUILD" || die "cannot enter $BUILD"
export DOLPHIN_HOST_DIR="$(cygpath -w "$WORK" 2>/dev/null || echo "$WORK")"
# Git Bash rewrites arguments like /host/selftest_1.dol into host paths (C:/Program
# Files/Git/host/...) before handing them to native programs, and this build ignores
# MSYS2_ARG_CONV_EXCL. MSYS_NO_PATHCONV turns conversion off globally, so anything passed
# to a Windows program below uses cygpath -w forms; on Linux (no cygpath) the fallbacks
# keep the plain paths and the variable is a no-op.
export MSYS_NO_PATHCONV=1
wpath() { cygpath -w "$1" 2>/dev/null || echo "$1"; }
DOLPHIN_NODE_WIN=$(wpath "$DOLPHIN_NODE")
BIN_WIN=$(wpath "$BUILD/dolphin-emu-nogui.js")

make_dols() {
  [ -n "$PY" ] || die "python not found; set DOLPHIN_PYTHON (needed by make-test-dol.py)"
  (
    cd "$WORK" || exit 1
    # $PY is a Windows program and MSYS_NO_PATHCONV is set, so hand it a Windows path.
    local gen; gen=$(wpath "$HERE/make-test-dol.py")
    for s in 1 2 3 4 5 6 7 8; do
      [ -f selftest_$s.dol ] || "$PY" "$gen" --selftest=$s selftest_$s.dol || exit 1
    done
    [ -f bench.dol ]        || "$PY" "$gen" --bench bench.dol || exit 1
    [ -f bench_blocks.dol ] || "$PY" "$gen" --bench-blocks bench_blocks.dol || exit 1
    [ -f bench_fp.dol ]     || "$PY" "$gen" --bench-fp bench_fp.dol || exit 1
    [ -f bench_fp_nofma.dol ] || "$PY" "$gen" --bench-fp-nofma bench_fp_nofma.dol || exit 1
  ) || die "make-test-dol.py failed (see above)"
}

run() {  # run <label> <dol> <core> <timeout> [env...]
  local label=$1 dol=$2 core=$3 tmo=$4; shift 4
  # EmulationSpeed=0 disables the 100% speed cap so benchmarks aren't throttled; harmless for
  # selftests, which finish in a couple of seconds either way.
  env "$@" timeout -s KILL "$tmo" "$DOLPHIN_NODE_WIN" "$BIN_WIN" -p headless -v Null \
    -e "$dol" -C Dolphin.Core.CPUCore=$core -C Dolphin.Core.EmulationSpeed=0 > "$WORK/$label.log" 2>&1
}

throttle() {
  while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n; done
}

do_selftest() {
  make_dols
  local out=$WORK/selftest_results.txt; : > "$out"
  local s var core
  for s in 1 2 3 4 5 6 7 8; do
    for var in interp ci jit noreg; do
      case $var in
        interp) core=0 ;;
        ci)     core=5 ;;
        jit)    core=6 ;;
        noreg)  core=6 ;;
      esac
      if [ "$var" = noreg ]; then
        ( DOLPHIN_JITWASM_NO_REGIONS=1 run "stab_${s}_${var}" "/host/selftest_$s.dol" $core "${DOLPHIN_TEST_TIMEOUT:-15}" ) &
      else
        ( run "stab_${s}_${var}" "/host/selftest_$s.dol" $core "${DOLPHIN_TEST_TIMEOUT:-15}" ) &
      fi
      throttle
    done
  done
  wait
  local fails=0 line s var cs ecore exp
  for s in 1 2 3 4 5 6 7 8; do
    for var in interp ci jit noreg; do
      cs=$(grep -o 'checksum [0-9a-f]*' "$WORK/stab_${s}_${var}.log" | head -1 | awk '{print $2}')
      echo "seed=$s var=$var checksum=${cs:-NONE}" >> "$out"
    done
  done
  while read -r line; do
    s=${line#seed=}; s=${s%% *}
    var=${line#*var=}; var=${var%% *}
    cs=${line#*checksum=}
    case $var in interp) ecore=0 ;; ci) ecore=5 ;; *) ecore=6 ;; esac
    exp=$(grep "seed=$s core=$ecore " "$EXPECTED" | awk '{print $NF}')
    if [ "$cs" != "$exp" ]; then echo "MISMATCH: $line expected=${exp:-?}" >&2; fails=$((fails+1)); fi
  done < "$out"
  local total=$((8*4))
  if [ "$fails" -eq 0 ]; then echo "selftest: $total runs, all checksums match"
  else echo "selftest: $total runs, $fails MISMATCHES" >&2; return 1; fi
}

do_bench() {
  make_dols
  local tmo="${DOLPHIN_TEST_BENCH_TIMEOUT:-30}"
  run bench_ci             /host/bench.dol        5 "$tmo" & throttle
  run bench_jitwasm        /host/bench.dol        6 "$tmo" & throttle
  run bench_jitwasm_noreg  /host/bench.dol        6 "$tmo" DOLPHIN_JITWASM_NO_REGIONS=1 & throttle
  run blocks_ci            /host/bench_blocks.dol 5 "$tmo" & throttle
  run blocks_jitwasm       /host/bench_blocks.dol 6 "$tmo" & throttle
  run blocks_jitwasm_noreg /host/bench_blocks.dol 6 "$tmo" DOLPHIN_JITWASM_NO_REGIONS=1 & throttle
  run fp_ci                /host/bench_fp.dol      5 "$tmo" & throttle
  run fp_jitwasm           /host/bench_fp.dol      6 "$tmo" & throttle
  run fp_jitwasm_noreg     /host/bench_fp.dol      6 "$tmo" DOLPHIN_JITWASM_NO_REGIONS=1 & throttle
  run fp_nofma_jitwasm     /host/bench_fp_nofma.dol 6 "$tmo" & throttle
  run fp_nofma_ci          /host/bench_fp_nofma.dol 5 "$tmo" & throttle
  wait
  # speed = % of real GameCube speed (EmulationSpeed=0 disables the 100% cap);
  # median of the last 10 status lines, plus peak and blocks compiled.
  "$DOLPHIN_NODE_WIN" - "$(wpath "$WORK")" <<'EOF'
const fs = require('fs'), path = require('path');
const dir = process.argv[2];
const labels = ['bench_ci', 'bench_jitwasm', 'bench_jitwasm_noreg',
                'blocks_ci', 'blocks_jitwasm', 'blocks_jitwasm_noreg',
                'fp_ci', 'fp_jitwasm', 'fp_jitwasm_noreg',
                'fp_nofma_jitwasm', 'fp_nofma_ci'];
const rows = [];
for (const label of labels) {
  const log = fs.readFileSync(path.join(dir, label + '.log'), 'latin1');
  const sp = [...log.matchAll(/speed (\d+)%/g)].map(m => +m[1]);
  const jit = [...log.matchAll(/compiled (\d+)/g)].map(m => +m[1]);
  const tail = sp.slice(-10).sort((a, b) => a - b);
  rows.push([label, tail[tail.length >> 1] ?? 0, sp.length ? Math.max(...sp) : 0, jit.at(-1) ?? '?']);
}
let out = 'benchmark (uncapped: EmulationSpeed=0; speed = % of real GameCube speed)\n\n';
for (const [n, med, peak, jit] of rows)
  out += `${n.padEnd(22)} median ${String(med).padStart(5)}%  peak ${String(peak).padStart(5)}%  (blocks compiled: ${jit})\n`;
fs.writeFileSync(path.join(dir, 'bench_results.txt'), out);
process.stdout.write(out);
EOF
}

# Boots a game image on JitWasm and the CI, and reports speed, JIT stats and any errors. This is
# the closest headless gets to a real-game smoke test: it catches crashes, illegal-opcode loops
# and big speed regressions, but not rendering or input problems.
do_game() {
  local secs=${1:-${DOLPHIN_GAME_TIME:-120}}
  local game=${DOLPHIN_GAME:-$WORK/mkwii-usa.rvz}
  [ -f "$game" ] || die "game image not found: $game (set DOLPHIN_GAME)"
  local tmo=$((secs + 45))
  run game_jitwasm "/host/$(basename "$game")" 6 "$tmo" & throttle
  run game_ci      "/host/$(basename "$game")" 5 "$tmo" & throttle
  wait
  "$DOLPHIN_NODE_WIN" - "$(wpath "$WORK")" <<'EOF'
const fs = require('fs'), path = require('path');
const dir = process.argv[2];
let out = '';
for (const label of ['game_jitwasm', 'game_ci']) {
  const log = fs.readFileSync(path.join(dir, label + '.log'), 'latin1');
  const sp = [...log.matchAll(/speed (\d+)%/g)].map(m => +m[1]);
  const jit = [...log.matchAll(/compiled (\d+)\s+cache clears (\d+)\s+yields (\d+)\s+skips (\d+)/g)].pop();
  const bad = log.split('\n').filter(l => /error|fail|panic|assert|invalid|unexpected/i.test(l));
  const tail = sp.slice(-60).sort((a, b) => a - b);
  out += `${label.padEnd(14)} median ${String(tail[tail.length >> 1] ?? 0).padStart(5)}%`
       + `  peak ${String(sp.length ? Math.max(...sp) : 0).padStart(5)}%`
       + (jit ? `  (blocks ${jit[1]}, clears ${jit[2]}, yields ${jit[3]}, skips ${jit[4]})` : '')
       + `  errors ${bad.length}\n`;
  for (const l of bad.slice(0, 5)) out += `    ${l}\n`;
}
fs.writeFileSync(path.join(dir, 'game_results.txt'), out);
process.stdout.write(out);
EOF
}

case $MODE in
  --selftest) do_selftest ;;
  --bench)    do_bench ;;
  --game)     do_game "${2:-}" ;;
  --all)      do_selftest && do_bench ;;
  *) die "unknown mode '$MODE' (use --selftest, --bench, --game or --all)" ;;
esac
