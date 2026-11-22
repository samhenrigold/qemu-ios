#!/bin/bash
# Device accesses in the middle of a block, without icount and with it.
#
# Without -icount a block no longer stores can_do_io, so a device access mid-block runs where it is instead of
# rewinding the block (cpu_io_recompile) and running it alone; a device write that changes this CPU's memory map
# then drops the TLB's entries at once, so the rest of the block sees the new map. Under -icount a block still
# stores it and the access is rewound, as before. tests/ipod/tcg-io.S, run as the iPod touch 2G's bootrom
# (tests/ipod/bare-rom.sh), remaps address 0 with CLOCK1 CONFIG3 and loads and stores there in the same block.
# Under -d exec no access may be rewound without icount, and at least one must be with it.
# QEMU= selects the binary (default build/qemu-system-arm).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS="a a device register read mid-block reads what the write before it stored
b a load in the block that shows DRAM at 0 reads DRAM, though the TLB mapped the boot ROM there
c a load after the write that shows the boot ROM again reads the ROM
de a store while DRAM was shown went to DRAM, and the ROM's word is unchanged"

SRC="$ROOT/tests/ipod/tcg-io.S"
. "$ROOT/tests/ipod/bare-rom.sh"
mkdir "$TMP/nand"
truncate -s 1048576 "$TMP/nor.bin"
rewound() { grep -c 'cpu_io_recompile: rewound' "$1" 2>/dev/null; }

BARE_ARGS="-d exec -D $TMP/plain.log"
board ARM1176 iPod-Touch 0x08000000 131072 ",nor=$TMP/nor.bin,nand=$TMP/nand"
n=$(rewound "$TMP/plain.log")
if [ "$n" = 0 ]; then echo "PASS ARM1176: no access rewound"; else echo "FAIL ARM1176: $n accesses rewound"; fail=1; fi

BARE_ARGS="-icount shift=0 -d exec -D $TMP/icount.log"
board ARM1176-icount iPod-Touch 0x08000000 131072 ",nor=$TMP/nor.bin,nand=$TMP/nand"
n=$(rewound "$TMP/icount.log")
if [ "$n" -gt 0 ]; then echo "PASS ARM1176-icount: $n accesses rewound"; else echo "FAIL ARM1176-icount: none rewound"; fail=1; fi
exit $fail
