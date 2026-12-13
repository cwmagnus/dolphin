#!/bin/bash
# Plays FIFO logs (Dolphin's fifo.ci test set) on the test machine's pages with frame dumping,
# compares the frames with the software renderer's, and reports.
#
#   Tools/web/web-fifo.sh [options] [LOG.dff...]
#     --pages "1 2 3"      pages to spread the logs over (default "2 3"; page 1 is for speed runs)
#     --feature NAME       the logs Tools/web/fifo_features.txt lists for NAME (repeatable)
#     --all                every log in the library
#     --backend OGL|SW     video backend (default OGL); SW refreshes the references
#     --query '&env=X=1'   extra page query (switches, ?config=...)
#     --label NAME         results folder name (default a timestamp)
#     --baseline TABLE     an earlier run's table.txt: also print the logs that changed
#     --deploy             deploy build/wasm-release/Binaries to the pages first
#     --record-features    note which features each log uses ($DOLPHIN_WEB_FEATURE_LOG) in
#                          features.txt; with --all also rewrite Tools/web/fifo_features.txt
#
# Each log always plays on the same page (picked by a hash of its name), so the page's Chrome
# shader cache and Dolphin's pipeline list for it (in the page's storage) are warm next time.
# Logs live in the test machine's library ($DOLPHIN_DELL_WEB/library). Results go to
# build/wasm-tests/fifo/runs/LABEL/: the frames, table.txt (one line per log, largest
# difference first, from fifo_compare.mjs) and side by side images of each log's worst frame.
# The software renderer's frames are kept in build/wasm-tests/fifo/sw. Exit code 1 if a log
# produced no frames (it timed out or crashed). $FIFO_TIMEOUT: seconds per log (default 400).
. "$(dirname "$0")/testlib.sh"
pages=(2 3) logs=() features=() all=0 backend=OGL query= label=$(date +%Y%m%d-%H%M%S) baseline= deploy=0
record=0
while [ $# -gt 0 ]; do
  case $1 in
    --pages) read -ra pages <<< "$2"; shift ;;
    --feature) features+=("$2"); shift ;;
    --all) all=1 ;;
    --backend) backend=$2; shift ;;
    --query) query=$2; shift ;;
    --label) label=$2; shift ;;
    --baseline) baseline=$2; shift ;;
    --deploy) deploy=1 ;;
    --record-features) record=1 ;;
    -*) die "unknown option $1" ;;
    *) logs+=("$1") ;;
  esac
  shift
done

FIFO=$REPO/build/wasm-tests/fifo
SW=$FIFO/sw
RUN=$FIFO/runs/$label
[ "$backend" = SW ] && RUN=$SW
mkdir -p "$RUN" "$SW"

for f in "${features[@]}"; do
  found=$(awk -v f="$f" '$1 == f { for (i = 2; i <= NF; i++) print $i }' "$WEB_TOOLS/fifo_features.txt")
  [ -n "$found" ] || die "no feature '$f' in fifo_features.txt"
  logs+=($found)
done
if [ $all = 1 ]; then
  mapfile -t logs < <(dell "dir /b $(winpath "$DOLPHIN_DELL_WEB")\\library\\*.dff")
fi
[ ${#logs[@]} -gt 0 ] || die "no logs given (LOG.dff, --feature or --all)"
mapfile -t logs < <(printf '%s\n' "${logs[@]}" | sed 's/\.dff$//; s/$/.dff/' | sort -u)

[ $deploy = 1 ] && "$WEB_TOOLS/web-deploy.sh" "${pages[@]}"
for p in "${pages[@]}"; do ensure_forward "$p"; done

case $backend in SW) backend_name="Software Renderer";; *) backend_name=OGL;; esac
[ $record = 1 ] && query+="&env=DOLPHIN_WEB_FEATURE_LOG=1"
settings="&config=Dolphin.Movie.DumpFrames=True&config=Graphics.Settings.DumpFramesAsImages=True"
settings+="&config=Dolphin.Movie.DumpFramesSilent=True&config=Dolphin.FifoPlayer.LoopReplay=False"
settings+="&config=Graphics.Settings.ShaderCompilationMode=0&config=Graphics.Hacks.EFBScaledCopy=False"
settings+="&config=Graphics.Hacks.EFBEmulateFormatChanges=True&config=Graphics.Hacks.ImmediateXFBEnable=True"

# Plays one log on page $1 and copies its frames to $RUN. Prints a status line.
play() {
  local p=$1 dff=$2 name=${2%.dff} r i n state site
  site=$(page_site "$p")
  page_restart "$p"
  page_ctl "$p" reload "{\"query\":\"remote=$(page_channel "$p")$settings$query\"}" 20 > /dev/null
  sleep 5
  page_ctl "$p" uploadDumps '{"prefix":"stale"}' 60 > /dev/null
  page_ctl "$p" importGame "{\"name\":\"$dff\"}" 120 > /dev/null
  page_ctl "$p" boot "{\"game\":\"$dff\",\"threading\":\"single\",\"backend\":\"$backend_name\"}" 60 > /dev/null
  for ((i = 0; i < ${FIFO_TIMEOUT:-400}; i += 2)); do
    r=$(page_ctl "$p" status '{}' 10)
    echo "$r" | grep -q '"running":false' && break
    sleep 2
  done
  state=$(echo "$r" | grep -o '"status":"[^"]*"' | head -1)
  n=$(page_ctl "$p" uploadDumps "{\"prefix\":\"$name-$backend\"}" 300 | grep -o '[0-9]\+' | head -1)
  dell_get "$DOLPHIN_DELL_WEB/$site/captures/$name-$backend-framedump_*.png" "$RUN/" 2> /dev/null
  if [ $record = 1 ]; then
    echo "$name $(page_ctl "$p" log '{"lines":3000}' 20 | grep -o '\[feature\] [a-z0-9-]*' | cut -d' ' -f2 | sort -u | tr '\n' ' ')" >> "$RUN/features.$p.txt"
  fi
  echo "page $p: $name: ${n:-0} frames, $state"
}

# Each log goes to the page its name hashes to.
status_file=$RUN/status.txt; : > "$status_file"
rm -f "$RUN"/features.*.txt
for idx in "${!pages[@]}"; do
  (
    for dff in "${logs[@]}"; do
      [ $(( $(echo -n "$dff" | cksum | cut -d' ' -f1) % ${#pages[@]} )) = "$idx" ] || continue
      play "${pages[$idx]}" "$dff" | tee -a "$status_file"
    done
  ) &
done
wait
if [ $record = 1 ]; then
  sort "$RUN"/features.*.txt > "$RUN/features.txt"
  if [ $all = 1 ]; then
    # feature log log ...
    { echo "# Which FIFO logs use which features, from web-fifo.sh --all --record-features ($label)."
      echo "# Format: FEATURE LOG... (web-fifo.sh --feature FEATURE plays these)."
      awk '{ for (i = 2; i <= NF; i++) logs[$i] = logs[$i] " " $1 } END { for (f in logs) print f logs[f] }' \
        "$RUN/features.txt" | sort
    } > "$WEB_TOOLS/fifo_features.txt"
    echo "rewrote Tools/web/fifo_features.txt"
  fi
fi

failed=$(grep -c ': 0 frames' "$status_file")
[ "$backend" = SW ] && { echo "references updated in $SW ($failed logs without frames)"; exit $((failed > 0)); }

# Compare with the references.
for f in "$SW"/*-SW-framedump_*.png; do
  [ -f "$f" ] || continue
  log=$(basename "$f"); log=${log%-SW-framedump_*}
  [ -n "$(ls "$RUN/$log"-OGL-framedump_*.png 2> /dev/null)" ] && cp -n "$f" "$RUN/"
done
node "$(lpath "$WEB_TOOLS/fifo_compare.mjs")" --dir "$(lpath "$RUN")" "$(lpath "$RUN/worst")" > "$RUN/table.txt"
echo "results: $RUN/table.txt ($failed logs without frames)"
head -15 "$RUN/table.txt"
if [ -n "$baseline" ]; then
  echo "changes against $baseline (at least 0.2% of pixels):"
  PY=$(find_python)
  "$PY" -I - "$(lpath "$baseline")" "$(lpath "$RUN/table.txt")" <<'EOF'
import re, sys
def load(path):
    d = {}
    for line in open(path):
        m = re.match(r'\s*([\d.]+)%\s+mean\s+[\d.]+.*?frame \S+\s+(\S+)', line)
        if m:
            d[m.group(2)] = float(m.group(1))
    return d
a, b = load(sys.argv[1]), load(sys.argv[2])
changed = sorted(((b[k] - a[k], k) for k in a if k in b), key=lambda x: x[0])
for delta, k in changed:
    if abs(delta) >= 0.2:
        print(f"  {k:40s} {a[k]:6.2f}% -> {b[k]:6.2f}%")
missing = [k for k in b if k not in a]
if missing:
    print("  new:", " ".join(missing))
EOF
fi
exit $((failed > 0))
