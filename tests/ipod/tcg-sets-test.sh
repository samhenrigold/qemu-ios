#!/bin/bash
# A recorded set of blocks (accel/tcg/tb-trace.c) is a hint: with a right one, a wrong one, a hostile one or half of one
# the guest runs what is in its memory, through writes to the code as well, and a right one has a block translated that
# never runs. tests/ipod/tcg-sets.S. QEMU= selects the binary (default build/qemu-system-arm).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKS=
SRC="$ROOT/tests/ipod/tcg-sets.S"
. "$ROOT/tests/ipod/bare-rom.sh"
mkdir "$TMP/nand"
truncate -s 1048576 "$TMP/nor.bin"

# run NAME ROM: prints what the program did and " ahead" if the page's other function was translated
run() {
    rm -f "$TMP/out" "$TMP/log"
    ${TIMEOUT:+$TIMEOUT 60} "$QEMU" -M "iPod-Touch,bootrom=$2,nor=$TMP/nor.bin,nand=$TMP/nand" -display none -monitor none \
        -serial none -nic none -audio driver=none -semihosting-config enable=on,target=native,chardev=sh \
        -chardev "file,id=sh,path=$TMP/out" -d in_asm -D "$TMP/log" </dev/null >/dev/null 2>"$TMP/err"
    printf '%s%s' "$(tr -d '\n' < "$TMP/out")" "$(grep -q '^0x08010100:' "$TMP/log" && echo ' ahead')"
}
check() {
    local got; got="$(IT_TB_SET="$TMP/$1.tbs" run "$1" "$TMP/plain.rom")"
    tell "$@"
}
# the guest has the page in memory, never runs it and sleeps
idle() {
    local got; got="$(SPIKE_PROBE=30 SPIKE_EVERY_MS=50 SPIKE_SCRIPT="500:q" IT_TB_SET="$TMP/$1.tbs" run "$1" "$TMP/idle.rom")"
    tell "$@"
}
tell() {
    if [ "$got" = "$2" ]; then echo "PASS $3"; else echo "FAIL $3 ($got; $(tail -1 "$TMP/err"))"; fail=1; fi
}

image 0x08000000 131072 "$TMP/plain.rom" && CC_EXTRA=-DRECORD image 0x08000000 131072 "$TMP/record.rom" &&
    CC_EXTRA=-DIDLE image 0x08000000 131072 "$TMP/idle.rom" ||
    { echo "FAIL couldn't build the program"; exit 1; }
python3 -I - "$TMP/plain.rom" "$TMP/record.rom" "$TMP/idle.rom" <<'PY'
import random, sys
for name in sys.argv[1:]:
    rom, noise = bytearray(open(name, 'rb').read()), random.Random(1)
    for page in 0x1000, 0x2000:
        rom[page + 0x200:page + 0x1000] = noise.randbytes(0xe00)
    open(name, 'wb').write(rom)
PY
SPIKE_PROBE=30 SPIKE_EVERY_MS=50 SPIKE_SCRIPT="300:q" IT_TB_RECORD="$TMP/right.tbs" run record "$TMP/record.rom" >/dev/null
[ -s "$TMP/right.tbs" ] || { echo "FAIL nothing was recorded"; exit 1; }
python3 -I - "$TMP" <<'PY' || exit 1
import struct, sys
tmp = sys.argv[1]
right = open(tmp + '/right.tbs', 'rb').read()
assert right[:8] == b'ITBS1\0\0\0', 'not a set'
nstates, npages = struct.unpack_from('<II', right, 8)
states, at, pages = right[16:16 + 12 * nstates], 16 + 12 * nstates, []
for _ in range(npages):
    page, content, blocks = struct.unpack_from('<IQI', right, at)
    pages.append((page, content, right[at + 16:at + 16 + 3 * blocks]))
    at += 16 + 3 * blocks
assert at == len(right) and 0x8010 in [p[0] for p in pages], 'the page is not in it'

def content_of(data):
    h, m = 0xcbf29ce484222325, (1 << 64) - 1
    for word, in struct.iter_unpack('<Q', data):
        h = ((h << 5 | h >> 59) & m ^ word) * 0x9e3779b97f4a7c15 & m
    return h ^ h >> 32
rom = open(tmp + '/plain.rom', 'rb').read()
assert content_of(rom[0x1000:0x2000]) in [p[1] for p in pages if p[0] == 0x8010], 'the content hash is another'

def put(name, states, pages, extra=b''):
    out = b'ITBS1\0\0\0' + struct.pack('<II', len(states) // 12, len(pages)) + states
    for page, content, blocks in pages:
        out += struct.pack('<IQI', page, content, len(blocks) // 3) + blocks
    open(f'{tmp}/{name}.tbs', 'wb').write(out + extra)
put('wrong', states, [(p, c ^ 1, b) for p, c, b in pages])
put('elsewhere', states, [(p ^ 1, c, b) for p, c, b in pages])
# Every halfword of the program's pages and of the noise, in each state the guest was in, hot
hostile = b''.join(struct.pack('<HB', i | 0x8000, s) for i in range(2048) for s in range(min(nstates, 2)))
own = [(0, content_of(rom[:0x1000])), (0x8010, content_of(rom[0x1000:0x2000])), (0x8010, content_of(rom[0x2000:0x3000]))]
put('hostile', states, [(p, c, hostile) for p, c in own])
# States no guest of this kind can be in, and a state that is not there
strange = b''.join(struct.pack('<QI', f ^ 0x5a5a5a5a, 1 << f % 32) for f in range(200))
put('strange', strange, [(p, c, b''.join(struct.pack('<HB', i, i % 256) for i in range(2048))) for p, c in own])
put('many', states, [(p, c, b) for p, c in own for b in [hostile] * 20])
for i, n in enumerate([0, 7, 12, 15, 17, 16 + 12 * nstates + 5, len(right) - 1]):
    open(f'{tmp}/cut{i}.tbs', 'wb').write(right[:n])
lie = bytearray(right); lie[8:16] = b'\xff' * 8
open(tmp + '/lie0.tbs', 'wb').write(lie)
lie = bytearray(right); lie[12:16] = b'\xff' * 4
open(tmp + '/lie1.tbs', 'wb').write(lie)
lie = bytearray(right); struct.pack_into('<I', lie, 16 + 12 * nstates + 12, 0xffffffff)
open(tmp + '/lie2.tbs', 'wb').write(lie)
PY
touch "$TMP/empty"
got="$(run none "$TMP/plain.rom")"
[ "$got" = abcdE ] && echo "PASS no set: nothing translated that does not run" || { echo "FAIL no set ($got)"; fail=1; }
check right "abcdE ahead" "the recorded set: a block of the page translated before it runs"
check wrong abcdE "a set for other content"
check elsewhere abcdE "a set for other addresses"
check hostile "abcdE ahead" "blocks starting everywhere, in code, data and noise"
check many "abcdE ahead" "the same twenty times"
check strange abcdE "CPU states the guest was not in"
for i in 0 1 2 3 4 5 6; do check cut$i abcdE "a set cut short ($i)"; done
for i in 0 1 2; do check lie$i abcdE "a set with false counts ($i)"; done
idle right "i ahead" "asleep: a page found in memory is translated"
idle wrong i "asleep: no page with that content"
idle hostile "i ahead" "asleep: blocks starting everywhere"
idle strange i "asleep: CPU states the guest was not in"
exit $fail
