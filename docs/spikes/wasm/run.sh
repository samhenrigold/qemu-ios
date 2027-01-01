#!/bin/bash
# Boots a prepared device headlessly as LightTouchMac's helper does (BootRecipe), silent,
# with a fresh NAND and NOR clone in $RUN, and the spike probe on stderr. machine.py has each board's command line.
# usage: run.sh NAME SECONDS -- QEMU-COMMAND... [-- EXTRA QEMU ARGS]
#   QEMU-COMMAND: e.g. build-native/qemu-system-arm, or "node --stack-size=... build-wasm/qemu-system-arm.js"
# env: KEEP=1 reuses $RUN's NAND clone and NOR, FROM=<run> clones another run's instead of the base's
# (to resume its saved state) and the device's BASE with it, BASE is a base firmwarekit prepared (default: the app's
# built-in n72ap-7E18.itbase, unpacked), AUDIO is the audio backend (none),
# WIFI=on gives a device of 1.x its Wi-Fi card, for a cold boot: a state keeps it, and runs from that state have it too.
set -euo pipefail
NAME=$1 SECS=$2; shift 3
CMD=(); while [ $# -gt 0 ] && [ "$1" != "--" ]; do CMD+=("$1"); shift; done; [ $# -gt 0 ] && shift
RUN=$HOME/Developer/ltm-scratch.noindex/wasm/run/$NAME
[ -n "${BASE:-}" ] || BASE=$(cat "$(dirname "$RUN")/${FROM:-$NAME}/base" 2>/dev/null || echo "$HOME/Developer/ltm-scratch.noindex/wasm/n72")
if [ -z "${KEEP:-}" ]; then
  chmod -R u+w "$RUN" 2>/dev/null || true; rm -rf "$RUN"; mkdir -p "$RUN"
  NOR=$BASE/nor.bin NAND=$BASE/nand
  if [ -n "${FROM:-}" ]; then NOR=$(dirname "$RUN")/$FROM/nor-rw.bin NAND=$(dirname "$RUN")/$FROM/nand; fi
  cp -c "$NOR" "$RUN/nor-rw.bin"; cp -cR "$NAND" "$RUN/nand"; chflags -R nouchg "$RUN"; chmod -R u+w "$RUN"
  echo "$BASE" > "$RUN/base"
  if [ "${WIFI:-}" = on ] || [ -e "$(dirname "$RUN")/${FROM:-$NAME}/wifi" ]; then touch "$RUN/wifi"; fi
fi
BOARD=(); while IFS= read -r line; do BOARD+=("$line"); done < <(python3 "$(dirname "$0")/machine.py" "$BASE" "$RUN")
START=$(python3 -c 'import time;print(time.time())')
DEVICE=$RUN/device.json IT_TVOUT_READY=1 SPIKE_PROBE=$SECS SPIKE_SHOT=$RUN/screen.ppm "${CMD[@]}" "${BOARD[@]}" -display none -no-shutdown \
  -audio "${AUDIO:-none}" -serial "file:$RUN/serial.log" "$@" 2> "$RUN/stderr.log" || true
END=$(python3 -c 'import time;print(time.time())')
# First lit second (luma > 0.03 after a dark spell) and the process's wall time.
awk -v s="$START" -v e="$END" -v n="$NAME" '
  /^spike / { split($2,a,"="); split($5,l,"="); t=a[2]; if (l[2] <= 0.03) dark=1; else if (dark && !lit) lit=t; last=$0 }
  END { printf "%s: wall %.1f s, first lit after dark at probe t=%s, last: %s\n", n, e-s, lit ? lit : "never", last }' "$RUN/stderr.log"
