#!/bin/bash
# A thread that yields over and over makes each trap once, from ARM and from Thumb code, and goes on without an
# interrupt. The wasm build sleeps a little at some of them (rest_in_yield_loop in target/arm/tcg/op_helper.c), so QEMU= is
# worth pointing at that one; any other runs the same program. tests/ipod/tcg-yield.S, run by tests/ipod/bare-rom.sh.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="ab ARM, every other trap for the time: 100, each returning to the instruction after it
cd Thumb, all yields: the same"

SRC="$ROOT/tests/ipod/tcg-yield.S"
. "$ROOT/tests/ipod/bare-rom.sh"
boards
