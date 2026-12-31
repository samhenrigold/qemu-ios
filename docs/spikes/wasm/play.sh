#!/bin/bash
# Serves saved apps for playing by hand in a browser on this Mac: play.sh BUILD [APP...], then open the addresses it
# prints. The mouse touches, H is Home, the arrow keys tilt; sound starts at the first click. Ctrl-C stops it.
# What the guest writes stays in the tab: a reload starts again from the saved state.
set -euo pipefail
cd "$(dirname "$0")"
BUILD=$1; shift
W=$HOME/Developer/ltm-scratch.noindex/wasm PORT=${PORT:-8201}
[ $# -gt 0 ] || set -- doodle cube ibeer taptap twitterfon
trap 'kill $(jobs -p) 2>/dev/null' EXIT
for app; do
  BLOCKS=$W/apps/blocks/app-$app.tbs
  [ -f "$BLOCKS" ] && export IT_TB_PRELOAD=$BLOCKS || unset IT_TB_PRELOAD
  SERVE=$PORT FROM=app-rt-$app SPIKE_CONT=1 SPIKE_LIVE=1 SPIKE_CANVAS=1 SPIKE_FRAMES=flip AUDIO=webaudio,timer-period=5000 \
    ./run.sh "play-$app" 0 -- node run-chrome.mjs "$BUILD/qemu-system-arm.mjs" -- -incoming "file:$W/run/app-rt-$app/state.bin" > /dev/null &
  echo "$app  http://127.0.0.1:$PORT/"
  PORT=$((PORT + 1))
done
wait
