#!/bin/bash
# The full correctness run, about an hour: before pushing a change to the JIT or to rendering.
#
#   Tools/web/web-full.sh [--no-deploy]
#
# Deploys both builds (Node, and the browser build to pages 1-3), starts dell/nightly.mjs on the
# test machine (the scheduled task DolphinNightly, which has no schedule any more: it needs the
# signed-in session) and prints its report: the selftest, 30 minutes of the JIT verifier,
# deterministic runs with JIT features off, and every FIFO log against the software renderer and
# the run before. Nothing else may run on the test machine meanwhile.
. "$(dirname "$0")/testlib.sh"
deploy=1
while [ $# -gt 0 ]; do
  case $1 in
    --no-deploy) deploy=0 ;;
    *) die "unknown argument $1" ;;
  esac
  shift
done
start=$SECONDS
web=$(winpath "$DOLPHIN_DELL_WEB")
running() { dell "schtasks /Query /TN DolphinNightly /FO LIST" | grep -q "Status:.*Running"; }
running && die "a full run is already going"
if [ $deploy = 1 ]; then
  "$WEB_TOOLS/web-deploy.sh" --node || die "deploy failed"
  "$WEB_TOOLS/web-deploy.sh" 1 2 3 || die "deploy failed"
fi
dell_put "$WEB_TOOLS/dell/nightly.mjs" "$WEB_TOOLS/dell/trace-diff.mjs" "$DOLPHIN_DELL_WEB/" || die "copy failed"
page_close 1
dell "del $web\\nightly\\latest.txt 2>nul & schtasks /Run /TN DolphinNightly" > /dev/null || die "could not start it"
sleep 20
running || die "it did not start"
# A lost connection is not the end of the run: only a status that isn't Running is.
while sleep 30; do
  status=$(dell "schtasks /Query /TN DolphinNightly /FO LIST" | grep "Status:") || continue
  case $status in *Running*) ;; *) break ;; esac
  ((SECONDS - start < 10800)) || die "still running after 3 hours"
done
report=$(dell "type $web\\nightly\\latest.txt") || die "no report: see $web\\nightly\\run.log"
echo "$report"
echo "$(((SECONDS - start) / 60)) min"
! echo "$report" | grep -q "FAILED\|DIFFER\|ERROR\|no frames from\|[1-9][0-9]* with differences"
