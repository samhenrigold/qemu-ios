#!/bin/bash
# Guest CPU throughput on each board family, in bare-metal loops (no iOS): the measuring stick for CPU-engine (TCG) changes.
#
# usage: tcg-bench.sh [--quick] [--runs N] [--family NAME]... [--loop N]...     QEMU= selects the binary (default
# build/qemu-system-arm); TIMEOUT= bounds each run.
#
# tests/ipod/tcg-bench.S, built once per board, loop and mode, runs as a bootrom (S5L8720 iPod-Touch, A4 ipad1), as
# the iBoot the S5L8900 iPod-Touch-1G enters, or as a kboot image (S5L8920 n88, A6 iPhone-5), one loop for N iterations, as A32 and (on the
# Cortex-A8 and the Swift) Thumb-2; the loops are 1 calls and returns across pages with push/pop, 2 an ldm/stm copy,
# 3 a pointer chase, 4 pure ALU, 5 indirect calls through a table. Each run's host CPU seconds (user + system) are
# its own getrusage; the loop's cost is the minimum over --runs runs less the minimum of the same board's runs with
# no loop (its boot and exit), and the guest instructions per second are the loop's instructions over that. A run
# that doesn't exit 0 (the loop counted wrong, or it never finished) is a FAIL. The ends of the output are
# the host's load average, which decides how far the numbers can be trusted: compare runs at a similar load.
# --quick (about a minute) runs each loop for fewer instructions and once. A family whose board can't run the
# program prints SKIP and why; the final line is PASS or FAIL.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/tests/ipod/tcg-bench.S"
. "$ROOT/tests/ipod/bare-rom.sh"

TARGET=1500000000 RUNS=3 QUICK=0 FAMS=() LOOPS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --quick) QUICK=1 TARGET=250000000 RUNS=1 ;;
        --runs) RUNS="$2"; shift ;;
        --family) FAMS+=("$2"); shift ;;
        --loop) LOOPS+=("$2"); shift ;;
        *) echo "FAIL usage: tcg-bench.sh [--quick] [--runs N] [--family NAME]... [--loop N]..."; exit 1 ;;
    esac
    shift
done
[ ${#LOOPS[@]} = 0 ] && LOOPS=(1 2 3 4 5)
WT=(0 1 1 1 4 1)                                       # each loop's share of TARGET (pure ALU is 4x as fast a guest)
IPI=(0 9 37 11 17 8)                                  # guest instructions per iteration of each loop
LNAME=(boot calls-push/pop ldm/stm-copy pointer-chase pure-ALU indirect-calls)
# NAME MACHINE RAM IMAGE-SIZE LOAD-BASE(0: bootrom at 0) THUMB(1: also Thumb-2)
FAMILIES="S5L8900 iPod-Touch-1G 0x08000000 65536 0x18000000 0
S5L8720 iPod-Touch 0x08000000 131072 0 0
S5L8920 n88 0x40000000 40960 0x40000000 1
A4 ipad1 0x40000000 65536 0 1
A6 iPhone-5 0x80000000 40960 0x80000000 1"

truncate -s 1048576 "$TMP/nor.bin"; mkdir "$TMP/nand"; printf 'x' > "$TMP/boot"
# cpu CMD...: sets RC and CPU (user + system host seconds of the child)
cpu() {
    local out
    out="$(python3 -I -c 'import resource, subprocess, sys
try: rc = subprocess.run(sys.argv[1:], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=int(sys.argv[1] and 300)).returncode
except subprocess.TimeoutExpired: rc = 124
r = resource.getrusage(resource.RUSAGE_CHILDREN)
print(rc, r.ru_utime + r.ru_stime)' "$@")"
    RC="${out% *}" CPU="${out#* }"
}
# build NAME RAM SIZE BASE LOOP N THUMB: the image (kboot: with its trailer) in $TMP/img
build() {
    CC_TARGET=$([ "$7" = 1 ] && echo armv7a-none-eabi || echo armv6k-none-eabi)
    CC_EXTRA="-DLOOP=$5 -DN=$6 -DTHUMB=$7"
    image "$2" "$3" "$TMP/img" "$4" || return 1
    case "$1" in S5L8900 | S5L8720 | A4) return 0 ;; esac
    python3 -I - "$TMP/img" "$4" <<'PY'
import struct, sys
t = open(sys.argv[1], 'rb').read(); b = int(sys.argv[2], 0)
open(sys.argv[1], 'wb').write(t + b'K48KBOOT' + struct.pack('<IIII', b, b, b + 0x800, len(t)))
PY
}
# opts NAME: the -M options after the machine name
opts() {
    case "$1" in
        S5L8900) echo ",bootrom=$TMP/boot,iboot=$TMP/img,nand=$TMP/nand" ;;
        S5L8720) echo ",bootrom=$TMP/img,nor=$TMP/nor.bin,nand=$TMP/nand" ;;
        *) if [ "$2" = 0 ]; then echo ",bootrom=$TMP/img"; else echo ",kboot=$TMP/img"; fi ;;
    esac
}
# one NAME MACHINE RAM SIZE BASE LOOP N THUMB: sets MINCPU (min over runs) or fails with WHY
one() {
    local i extra=()
    [ "$1" = S5L8900 ] && extra=(-drive "if=pflash,format=raw,file=$TMP/nor.bin")   # the board wants its NOR
    build "$1" "$3" "$4" "$5" "$6" "$7" "$8" || { WHY="couldn't build the program"; return 1; }
    MINCPU=
    for ((i = 0; i < RUNS; i++)); do
        cpu ${TIMEOUT:-} "$QEMU" -M "$2$(opts "$1" "$5")" -display none -nodefaults -monitor none -serial none -nic none \
            -audio driver=none ${extra[@]+"${extra[@]}"} -semihosting-config enable=on,target=native </dev/null
        [ "$RC" = 0 ] || { WHY="exit status $RC (loop $6, $([ "$8" = 1 ] && echo T32 || echo A32))"; return 1; }
        MINCPU="$(awk -v a="$MINCPU" -v b="$CPU" 'BEGIN { print (a == "" || b + 0 < a + 0) ? b : a }')"
    done
}

load() { sysctl -n vm.loadavg | tr -d '{}'; }
echo "host load at start: $(load)   (quick=$QUICK runs=$RUNS target=$((TARGET / 1000000)) M guest instructions a run, x4 for pure ALU)"
printf '%-8s %-5s %-17s %10s %9s %9s\n' family mode loop "N" "cpu_s" "Minsn/s"
fail=0 skipped="" nrows=0 t0=$SECONDS
while read -r name machine ram size base t2; do
    [ ${#FAMS[@]} = 0 ] || printf '%s\n' "${FAMS[@]}" | grep -qx "$name" || continue
    if ! "$QEMU" -M help 2>/dev/null | grep -q "^$machine "; then
        echo "SKIP $name: this emulator has no machine $machine"; skipped+=" $name"; continue
    fi
    if ! one "$name" "$machine" "$ram" "$size" "$base" 0 1 0; then
        echo "SKIP $name: the bare program didn't run on $machine ($WHY)"; skipped+=" $name"; continue
    fi
    boot="$MINCPU"
    printf '%-8s %-5s %-17s %10s %9.3f %9s\n' "$name" - boot - "$boot" -
    for l in "${LOOPS[@]}"; do
        n=$((TARGET * ${WT[l]} / ${IPI[l]}))
        for t in $([ "$t2" = 1 ] && echo '0 1' || echo 0); do
            if ! one "$name" "$machine" "$ram" "$size" "$base" "$l" "$n" "$t"; then
                echo "FAIL $name: $WHY"; fail=1; continue
            fi
            net="$(echo "$MINCPU $boot" | awk '{ print $1 - $2 }')"
            rate="$(echo "$net $n ${IPI[l]}" | awk '{ if ($1 < 0.05) print "n/a"; else printf "%.1f", $2 * $3 / $1 / 1e6 }')"
            [ "$rate" = n/a ] && { echo "FAIL $name: loop $l ran in $net s of CPU over the boot's: too short to measure"; fail=1; }
            printf '%-8s %-5s %-17s %10s %9.3f %9s\n' "$name" "$([ "$t" = 1 ] && echo T32 || echo A32)" "${LNAME[l]}" "$n" "$MINCPU" "$rate"
            nrows=$((nrows + 1))
        done
    done
done <<< "$FAMILIES"
echo "host load at end: $(load)   elapsed $((SECONDS - t0)) s"
[ "$nrows" = 0 ] && { echo "FAIL no family ran"; exit 1; }
[ $fail = 0 ] || { echo "FAIL a loop didn't run or finish (above)"; exit 1; }
echo "PASS $nrows measurements${skipped:+, skipped:$skipped}, $((SECONDS - t0)) s"
