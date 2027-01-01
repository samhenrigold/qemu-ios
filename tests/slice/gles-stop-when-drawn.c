/* The browser keeps an iPod at the end of its app's frame (hw/arm/spike-probe.c live_awaits_frame): the processor that
 * shows the frame stops, but only if the page asked. A stop nobody asked for, or one left over from a wish that ran out
 * of time, would freeze the app for good: nothing starts that processor again.
 *
 * SLICE hw/arm/gles-host.c range static uint32_t gles_cur_ctx;\n/* 1 + | #else\nstatic void gles_frame_shown
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define qatomic_set(p, v) (*(p) = (v))
#define qatomic_read(p) (*(p))
#define smp_mb() ((void)0)
#define qatomic_xchg(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
static int stops;
static void cpu_stop_current(void) { stops++; }
#include "slice.h"

static void draw(uint32_t ctx) { gles_cur_ctx = ctx; gles_half_drawn = ctx + 1; }
static void show(uint32_t ctx) { gles_cur_ctx = ctx; gles_frame_shown(); }

int main(void)
{
    draw(0); show(0);
    assert(!stops);                             /* nobody asked */

    assert(!gles_stop_when_drawn(true));        /* between frames: at once, and the wish is not left behind */
    draw(0); show(0);
    assert(!stops);

    draw(3);
    assert(gles_stop_when_drawn(true));
    show(1);                                    /* another app's picture is not the end of this one's */
    assert(!stops && gles_stop_when_drawn(true));
    show(3);
    assert(stops == 1 && !gles_stop_when_drawn(true));

    draw(3);
    assert(gles_stop_when_drawn(true));
    gles_stop_when_drawn(false);                /* out of time */
    show(3);
    assert(stops == 1);
    puts("stop at the end of a frame: ok");
    return 0;
}
