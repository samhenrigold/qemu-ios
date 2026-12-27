/* The generic timer's count is exact at a frequency that isn't a whole number of nanoseconds a tick (24 MHz, the
 * iPhone 5's): ten minutes are ten minutes, and a timer set for a count expires when the count is there, not before
 * and no more than a tick after; the far future stays within a QEMUTimer. At 1 GHz and 62.5 MHz it is what it was.
 *
 * SLICE target/arm/cpu.c fn gt_ns_to_ticks gt_ticks_to_ns
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define NANOSECONDS_PER_SECOND 1000000000LL
#define MIN(a, b) ((a) < (b) ? (a) : (b))
typedef struct {
    uint64_t gt_cntfrq_hz;
} ARMCPU;
static uint64_t muldiv64(uint64_t a, uint32_t b, uint32_t c) { return (unsigned __int128)a * b / c; }
static uint64_t muldiv64_round_up(uint64_t a, uint32_t b, uint32_t c) { return ((unsigned __int128)a * b + c - 1) / c; }
#include "slice.h"

int main(void)
{
    ARMCPU a6 = {24000000}, virt = {1000000000}, old = {62500000};

    assert(gt_ns_to_ticks(&a6, 600 * NANOSECONDS_PER_SECOND) == 600ull * 24000000);
    for (uint64_t t = 0; t < 1000000; t += 7) {
        uint64_t ns = gt_ticks_to_ns(&a6, t);

        assert(gt_ns_to_ticks(&a6, ns) == t && (!ns || gt_ns_to_ticks(&a6, ns - 1) < t));
    }
    assert(gt_ticks_to_ns(&a6, UINT64_MAX) == INT64_MAX);
    assert(gt_ticks_to_ns(&virt, 12345) == 12345 && gt_ns_to_ticks(&virt, 12345) == 12345);
    assert(gt_ticks_to_ns(&old, 1000) == 16000 && gt_ns_to_ticks(&old, 16015) == 1000);
    puts("ok");
    return 0;
}
