#!/bin/bash
# Direct branches to another page, chained (goto_tb) behind a check of the code TLB, on the ARM1176 and Cortex-A8.
#
# A direct branch or call to another guest page links its TB to the target's like one within the page, and takes the
# link only while this CPU's code TLB entry for the target page is the one seen when the TB was translated (the same
# virtual page, executable, and the same host page); otherwise it leaves through the jump cache probe. A TLB change
# doesn't unlink TBs, so without the check a remapped page would still run the code of the page it mapped before.
# tests/ipod/tcg-xpage.S, run as the bootrom (tests/ipod/bare-rom.sh), calls a page from the one before it over and
# over and between the calls remaps it (TLBIMVA, TLBIALL), makes it execute-never (unmapped on the ARM1176), switches to an ASID that maps it
# elsewhere and back, gives its TLB slot to a page with the same addend, and rewrites its code, in kernel mode and in
# user mode (whose TLB entries TCG keeps for the ASID left). QEMU= selects the binary (default build/qemu-system-arm).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="a a direct call to the next page, linked
b the callee's page remapped, TLBIMVA: the calls reach the new page
c remapped back, TLBIALL: the old page again
de another ASID mapping the page elsewhere, then back
f the page made execute-never (unmapped on the ARM1176, where QEMU has no XN), TLBIMVA: the call takes a prefetch abort
g executable again
h remapped, its TLB slot taken by a page whose entry has the old page's addend
ij the callee's code rewritten, and back
klmn the same calls from user mode in ASID 1, 2, 1, 2 (kept user TLB entries)"

SRC="$ROOT/tests/ipod/tcg-xpage.S"
. "$ROOT/tests/ipod/bare-rom.sh"
boards
