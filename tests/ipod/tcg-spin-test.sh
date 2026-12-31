#!/bin/bash
# The loops iPhone OS 3's kernel spins in when it goes idle leave the registers and flags they should. The wasm build
# does not run them (skip_idle_spin in target/arm/tcg/translate.c), so QEMU= is worth pointing at that one, compiled
# or interpreted; any other runs the same program. tests/ipod/tcg-spin.S, run by tests/ipod/bare-rom.sh.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="ab cleaning one way of the data cache: r0 and the flags
c all four ways
fg from an r0 that is no multiple of 32, or on its last round
de counting down: r3 and the flags
h in User mode the cache operation is undefined"

SRC="$ROOT/tests/ipod/tcg-spin.S"
. "$ROOT/tests/ipod/bare-rom.sh"
boards
