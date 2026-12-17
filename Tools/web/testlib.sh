# Shared helpers for the web test scripts (web-*.sh), sourced by them.
#
# The test machine ("the Dell") runs three Chrome test pages, each with its own development
# server (Tools/web/dell/serve.mjs) and Chrome profile, started by the scheduled tasks
# DolphinWeb, DolphinWeb2 and DolphinWeb3 (Tools/web/dell/page.cmd 1|2|3). This machine talks to
# their servers through SSH port forwards and queues remote-control commands (Source/Web/main.js,
# "remote") on them.
#
# Configuration: Tools/web/test.local.env (not in git), for example
#   DOLPHIN_DELL=user@host                 SSH destination of the test machine
#   DOLPHIN_DELL_KEY=C:/path/to/key        its private key
#   DOLPHIN_DELL_WEB=C:/dev/web            the folder with site*, library, builds, chrome profiles
#   DOLPHIN_DELL_NODE=C:/PROGRA~1/nodejs/node.exe
#   DOLPHIN_DELL_NODE_BUILD=C:/dev/dolphin/build/wasm-node-release/Binaries
#   DOLPHIN_DELL_TESTS=C:/dev/dolphin/wasm-tests   selftest DOLs, game images and save states

WEB_TOOLS=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$WEB_TOOLS/../.." && pwd)
[ -f "$WEB_TOOLS/test.local.env" ] && . "$WEB_TOOLS/test.local.env"
: "${DOLPHIN_DELL_WEB:=C:/dev/web}"
: "${DOLPHIN_DELL_NODE:=C:/PROGRA~1/nodejs/node.exe}"
: "${DOLPHIN_DELL_NODE_BUILD:=C:/dev/dolphin/build/wasm-node-release/Binaries}"
: "${DOLPHIN_DELL_TESTS:=C:/dev/dolphin/wasm-tests}"
export MSYS_NO_PATHCONV=1

die() { echo "$(basename "$0"): $*" >&2; exit 1; }
[ -n "${DOLPHIN_DELL:-}" ] || die "set DOLPHIN_DELL (and DOLPHIN_DELL_KEY) in Tools/web/test.local.env"

ssh_opts=(-o BatchMode=yes -o ConnectTimeout=15)
[ -n "${DOLPHIN_DELL_KEY:-}" ] && ssh_opts+=(-i "$DOLPHIN_DELL_KEY")
# dell CMD...: runs a cmd.exe command line on the test machine; prints its output without CRs.
dell() { ssh -n "${ssh_opts[@]}" "$DOLPHIN_DELL" "$*" | tr -d '\r'; }
# dell_put LOCAL... REMOTE_DIR / dell_get REMOTE LOCAL
dell_put() { local dest=${!#}; scp -q "${ssh_opts[@]}" "${@:1:$#-1}" "$DOLPHIN_DELL:$dest" < /dev/null; }
dell_get() { scp -q "${ssh_opts[@]}" "$DOLPHIN_DELL:$1" "$2" < /dev/null; }
# A Windows path with backslashes, for cmd.exe on the test machine.
winpath() { echo "$1" | tr '/' '\\'; }
# A local path as Windows programs here (node, python) take it: MSYS_NO_PATHCONV is set.
lpath() { cygpath -w "$1" 2> /dev/null || echo "$1"; }

# Page N (1-3): its server port on the Dell, the local forward, remote-control channel, site
# folder, scheduled task and Chrome profile.
page_port()    { case $1 in 1) echo 8080;; 2) echo 8090;; 3) echo 8092;; *) die "no page $1";; esac; }
# $DOLPHIN_LOCAL_PORTS moves them, for when something here has the port.
page_local()   { case $1 in 1) echo $((8081 + ${DOLPHIN_LOCAL_PORTS:-0}));; 2) echo $((8091 + ${DOLPHIN_LOCAL_PORTS:-0}));; 3) echo $((8093 + ${DOLPHIN_LOCAL_PORTS:-0}));; esac; }
page_channel() { case $1 in 1) echo full;; 2) echo two;; 3) echo three;; esac; }
page_site()    { case $1 in 1) echo site;; 2) echo site2;; 3) echo site3;; esac; }
page_task()    { case $1 in 1) echo DolphinWeb;; 2) echo DolphinWeb2;; 3) echo DolphinWeb3;; esac; }
page_profile() { case $1 in 1) echo chrome-test-profile;; 2) echo chrome-second;; 3) echo chrome-third;; esac; }

# Starts the SSH forward to page N's server unless something already listens locally.
ensure_forward() {
  local local_port; local_port=$(page_local "$1")
  curl -s -o /dev/null --max-time 2 "http://127.0.0.1:$local_port/" && return 0
  ssh -f -N -o ServerAliveInterval=15 -o ServerAliveCountMax=4 "${ssh_opts[@]}" -o ExitOnForwardFailure=yes \
    -L "$local_port:127.0.0.1:$(page_port "$1")" "$DOLPHIN_DELL" < /dev/null || die "forward for page $1 failed"
  sleep 1
}

# page_ctl N OP [JSON_ARGS] [WAIT_SECONDS]: queues a remote-control command on page N and prints
# its JSON result ({"value": ...}); fails after WAIT_SECONDS.
page_ctl() {
  local n=$1 op=$2 args=${3:-\{\}} wait=${4:-30} port id r
  port=$(page_local "$n")
  id=$(curl -s --max-time 20 -X POST -H 'X-Dolphin-Control: 1' -H 'Content-Type: application/json' \
    -d "{\"op\":\"$op\",\"args\":$args,\"channel\":\"$(page_channel "$n")\"}" \
    "http://127.0.0.1:$port/control" | sed 's/[^0-9]//g')
  [ -n "$id" ] || { echo "page $n: no server" >&2; return 1; }
  local deadline=$((SECONDS + wait))
  while ((SECONDS <= deadline)); do
    r=$(curl -s --max-time 20 -w '\n%{http_code}' "http://127.0.0.1:$port/control/result?id=$id")
    if [ "$(echo "$r" | tail -1)" = 200 ]; then echo "$r" | head -n -1; return 0; fi
    sleep 0.25
  done
  echo "page $n: timeout waiting for $op" >&2; return 1
}

# Restarts page N's Chrome (and its server if needed) through its scheduled task, then waits.
page_restart() { dell "schtasks /Run /TN $(page_task "$1") >nul"; sleep 8; }
# Closes page N's Chrome.
page_close() {
  dell "powershell -NoProfile -C \"Get-CimInstance Win32_Process -Filter \\\"Name='chrome.exe'\\\" | ? { \$_.CommandLine -match '$(page_profile "$1")' } | % { Stop-Process -Id \$_.ProcessId -Force -ErrorAction SilentlyContinue }\""
}

# A python that actually runs (the Windows Store aliases answer but fail).
find_python() {
  local c
  for c in "${DOLPHIN_PYTHON:-}" python3 python py; do
    [ -n "$c" ] && "$c" -c pass >/dev/null 2>&1 && { echo "$c"; return; }
  done
}
