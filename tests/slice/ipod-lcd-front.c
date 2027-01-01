/* A page committed twice is shown as it was committed, until the next commit or until the panel's planes change.
 *
 * A movie turns the video plane on without a commit of window 1. When the last commit before it was a repeat, its copy
 * stayed on the panel: Real Racing 2 kept its loading screen while its intro played unseen.
 *
 * SLICE hw/arm/ipod_touch_lcd.c fn lcd_needs_plane_composition lcd_commit lcd_latch
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t w1_framebuffer_base, last_commit_base, scanout_base, plane_regs[0x300 / 4], plane_scanout[0x300 / 4];
    unsigned pw, ph, front_gen;
    uint8_t *front;
    bool front_valid, invalidate, s5l8900;
} IPodTouchLCDState;
static uint32_t spike_probe_swaps;
static uint32_t lcd_scanout_base(IPodTouchLCDState *s) { return s->w1_framebuffer_base; }
static void gles_scanout_flush(uint64_t base) {}
static uint64_t lcd_bus_pa(IPodTouchLCDState *s, uint32_t a, uint32_t n) { return a; }
static void lcd_bus_read(IPodTouchLCDState *s, uint32_t a, uint8_t *b, uint32_t n) { memset(b, a >> 12, n); }
#include "slice.h"

int main(void)
{
    IPodTouchLCDState s = { .w1_framebuffer_base = 0xf600000, .pw = 320, .ph = 480 };
    uint32_t *r = s.plane_regs;

    r[1] = 0x10; r[0x20 / 4] = 0x700; r[0x28 / 4] = 320; r[0x30 / 4] = 320 << 16 | 480;
    lcd_commit(&s);
    assert(!s.front_valid);
    lcd_commit(&s);
    lcd_latch(&s);
    assert(s.front_valid && !s.invalidate);     /* drawn in place: the committed copy is the picture */

    r[1] = 0x108;                               /* the video plane, window 1 off */
    assert(s.front_valid);                      /* not before the panel takes it */
    lcd_latch(&s);
    assert(!s.front_valid && s.invalidate);

    r[1] = 0x10;
    lcd_latch(&s);
    assert(!s.front_valid);                     /* nor is the old copy back after the movie */
    lcd_commit(&s);
    assert(s.front_valid);

    s.s5l8900 = true;                           /* its registers mean something else */
    r[1] = 0x108;
    lcd_latch(&s);
    assert(s.front_valid);
    g_free(s.front);
    puts("PASS: a page drawn in place, and a movie over it");
    return 0;
}
