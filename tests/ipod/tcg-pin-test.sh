#!/bin/bash
# What leaves generated code sees of the guest registers TCG keeps in host registers from TB to TB, on the iPad
# (Cortex-A8).
#
# On the aarch64 backend r0-r5, r7, SP and LR live in x20-x28 across goto_tb chains and the jump cache probe
# (tcg_global_pin_i32): the prologue loads them, the epilogue stores them, and between the two they are stored only
# before a helper call that reads globals (and reloaded after one that may write them), on a qemu_ld/st slow path
# and on the probe's miss path. tests/ipod/tcg-pin.S, run as the iPad's bootrom (tests/ipod/bare-rom.sh), checks
# each in ARM and Thumb. QEMU= selects the binary (default build/qemu-system-arm).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="a registers set in an earlier TB, through a goto_tb chain and probe exits to and from another page, at a data abort
b Thumb: the same
c SP and LR across a mode change in the TB that sets them; registers set just before an undefined instruction
d Thumb: the same
e registers set before a skipped conditional helper call, at a data abort after it
f Thumb: the same, in an IT block
g registers, SP and LR set just before an indirect branch to an unmapped page, at the prefetch abort out of the probe
h Thumb: the same
i an IRQ in a loop of chained TBs: what it records, and the registers after 1000 passes
j Thumb: the same
k a push with SP at an unmapped page and an LDM with its base in the list aborting at its last word: SP and the base as they were
l Thumb: the same"

SRC="$ROOT/tests/ipod/tcg-pin.S"
. "$ROOT/tests/ipod/bare-rom.sh"
board Cortex-A8 ipad1 0x40000000 65536 ""
exit $fail
