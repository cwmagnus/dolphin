#!/bin/bash
# Copies a build to the test machine (see testlib.sh).
#
#   Tools/web/web-deploy.sh [--build] [--from DIR] PAGE...     browser build to test pages 1-3
#   Tools/web/web-deploy.sh [--build] [--from DIR] --as NAME   browser build to builds/NAME (for
#                                                              web-speed.sh A/B runs)
#   Tools/web/web-deploy.sh [--build] --node                   Node build (verifier, selftest)
#
# --build runs Tools/web/build.ps1 first. --from takes the build from another Binaries folder
# (default build/wasm-release/Binaries, or build/wasm-node-release/Binaries with --node).
. "$(dirname "$0")/testlib.sh"
build=0 node=0 from= as= pages=()
while [ $# -gt 0 ]; do
  case $1 in
    --build) build=1 ;;
    --node) node=1 ;;
    --from) from=$2; shift ;;
    --as) as=$2; shift ;;
    [123]) pages+=("$1") ;;
    *) die "unknown argument $1" ;;
  esac
  shift
done

if [ $build = 1 ]; then
  args=(-Target dolphin-nogui -Emsdk "${EMSDK:-C:/dev/emsdk}")
  [ $node = 1 ] && args+=(-Node)
  powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$WEB_TOOLS/build.ps1")" "${args[@]}" \
    > "$REPO/build/web_build.log" 2>&1 || { tail -20 "$REPO/build/web_build.log"; die "build failed"; }
fi

if [ $node = 1 ]; then
  from=${from:-$REPO/build/wasm-node-release/Binaries}
  dell_put "$from"/dolphin-emu-nogui.* "$DOLPHIN_DELL_NODE_BUILD/" || die "copy failed"
  echo "deployed the Node build ($(git -C "$(lpath "$REPO")" rev-parse --short HEAD)$(git -C "$(lpath "$REPO")" diff --quiet || echo +changes))"
  exit 0
fi

from=${from:-$REPO/build/wasm-release/Binaries}
files=("$from"/dolphin-emu-nogui.* "$from"/index.html "$from"/main.js "$from"/slowlog.js "$from"/embed.js "$from"/dolphin-embed.js "$from"/embed-example.html "$from"/jit-warmup-worker.js "$from"/audio-worklet.js)
web=$(winpath "$DOLPHIN_DELL_WEB")
stage=builds/${as:-_deploy}
dell "mkdir $web\\$(winpath "$stage") 2>nul" > /dev/null
dell_put "${files[@]}" "$DOLPHIN_DELL_WEB/$stage/" || die "copy failed"
for p in "${pages[@]}"; do
  site=$(page_site "$p")
  dell "del /q $web\\$site\\captures\\*.png 2>nul & copy /y $web\\$(winpath "$stage")\\* $web\\$site\\ >nul" > /dev/null
done
desc="$(git -C "$(lpath "$REPO")" rev-parse --short HEAD)$(git -C "$(lpath "$REPO")" diff --quiet || echo +changes)"
[ -n "$as" ] && echo "deployed $desc as builds/$as"
[ ${#pages[@]} -gt 0 ] && echo "deployed $desc to page(s) ${pages[*]}"
exit 0
