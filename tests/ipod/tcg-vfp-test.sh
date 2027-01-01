#!/bin/bash
# VFP arithmetic bit by bit: every result and the FPSCR after it, for edge values, random ones and nine FPSCR modes,
# folded into a hash per operation that must be softfloat's (tests/ipod/tcg-vfp-hashes.h, from a native build). The
# wasm build does the usual cases by itself (tcg_wasm_out_float_fast in tcg/wasm64/tcg-target.c.inc), so QEMU= is worth
# pointing at that one. tests/ipod/tcg-vfp.S, run by tests/ipod/bare-rom.sh. DUMP=1 prints the hashes.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="abcd add, subtract, multiply and divide singles
e the square root of a single
fghi integers to singles, signed and unsigned, and back, towards zero and rounded
jk doubles to singles and to integers
lm multiply-add and -subtract singles
n compare singles
opqr add, subtract, multiply and divide doubles
s the square root of a double
tuv integers and singles to doubles
w multiply-add doubles
x compare doubles"

SRC="$ROOT/tests/ipod/tcg-vfp.S"
CC_EXTRA="-I$ROOT/tests/ipod ${DUMP:+-DDUMP}"
. "$ROOT/tests/ipod/bare-rom.sh"
if [ -n "${DUMP:-}" ]; then
    trap 'for f in "$TMP"/*.out; do echo "$(basename "$f"): $(tr -d "\n" < "$f")"; done; rm -rf "$TMP"' EXIT
fi
boards
