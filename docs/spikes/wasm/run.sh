#!/bin/bash
# Boots n72ap-7E18 headlessly as LightTouchMac's helper does (BootRecipe.iPod), silent,
# with a fresh overlay and NOR clone in $RUN, and the spike probe on stderr.
# usage: run.sh NAME SECONDS -- QEMU-COMMAND... [-- EXTRA QEMU ARGS]
#   QEMU-COMMAND: e.g. build-native/qemu-system-arm, or "node --stack-size=... build-wasm/qemu-system-arm.js"
# env: KEEP=1 reuses $RUN's NAND clone and NOR, FROM=<run> clones another run's instead of the base's
# (to resume its saved state), BASE overrides the unpacked base
# (firmwarekit unpack-base of the app's built-in n72ap-7E18.itbase), AUDIO is the audio backend (none).
set -euo pipefail
NAME=$1 SECS=$2; shift 3
CMD=(); while [ $# -gt 0 ] && [ "$1" != "--" ]; do CMD+=("$1"); shift; done; [ $# -gt 0 ] && shift
BASE=${BASE:-$HOME/Developer/ltm-scratch.noindex/wasm/n72}
ROM=$HOME/Developer/qemu-ios-files/bootrom_240_4
RUN=$HOME/Developer/ltm-scratch.noindex/wasm/run/$NAME
if [ -z "${KEEP:-}" ]; then
  chmod -R u+w "$RUN" 2>/dev/null || true; rm -rf "$RUN"; mkdir -p "$RUN"
  NOR=$BASE/nor.bin NAND=$BASE/nand
  if [ -n "${FROM:-}" ]; then NOR=$(dirname "$RUN")/$FROM/nor-rw.bin NAND=$(dirname "$RUN")/$FROM/nand; fi
  cp -c "$NOR" "$RUN/nor-rw.bin"; cp -cR "$NAND" "$RUN/nand"; chmod -R u+w "$RUN"
fi
M="iPod-Touch,boot-args=amfi_allow_any_signature=1 cs_enforcement_disable=1,direct-iboot=$BASE/iBoot.bin,direct-llb="
M+=",bootrom=$ROM,nand=$RUN/nand,nor=$BASE/nor.bin,nor-rw=$RUN/nor-rw.bin,gid-blobs=$BASE/gid-blobs.bin"
M+=$(python3 -c 'import json,sys; print("".join(f",{k}={v}" for k,v in sorted(json.load(open(sys.argv[1]))["machine"].items())))' "$BASE/device.lock.json")
START=$(python3 -c 'import time;print(time.time())')
IT_TVOUT_READY=1 SPIKE_PROBE=$SECS SPIKE_SHOT=$RUN/screen.ppm "${CMD[@]}" -M "$M" -m 128M -display none -no-shutdown \
  -audio "${AUDIO:-none}" -serial "file:$RUN/serial.log" "$@" 2> "$RUN/stderr.log" || true
END=$(python3 -c 'import time;print(time.time())')
# First lit second (luma > 0.03 after a dark spell) and the process's wall time.
awk -v s="$START" -v e="$END" -v n="$NAME" '
  /^spike / { split($2,a,"="); split($5,l,"="); t=a[2]; if (l[2] <= 0.03) dark=1; else if (dark && !lit) lit=t; last=$0 }
  END { printf "%s: wall %.1f s, first lit after dark at probe t=%s, last: %s\n", n, e-s, lit ? lit : "never", last }' "$RUN/stderr.log"
