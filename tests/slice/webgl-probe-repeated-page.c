/* A refresh that gives the page no new picture, in the browser build's probe.
 *
 * A game that flips twice for each picture (GTA: Chinatown Wars) has the panel turn to a page that is already shown.
 * The GPU path then presents nothing. The probe took that for a picture drawn by the CPU, and gave the page the
 * console's surface, which nobody had drawn to since the restore: every second picture was white.
 *
 * SLICE hw/arm/spike-probe.c range char spike_probe_frames; | static void probe_dump
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __EMSCRIPTEN__ 1
typedef void QemuConsole;
typedef struct { uint32_t pixels[64]; } DisplaySurface;
enum { QEMU_CLOCK_REALTIME, QEMU_CLOCK_VIRTUAL };
#define MAIN_THREAD_ASYNC_EM_ASM(...) abort()
static int64_t probe_start;
static int64_t qemu_clock_get_us(int clock) { return 0; }
static int64_t qemu_clock_get_ns(int clock) { return 0; }
static bool icount_enabled(void) { return false; }
static int64_t icount_get_raw(void) { return 0; }
static uint64_t rol64(uint64_t v, unsigned n) { return v << n | v >> (64 - n); }
static DisplaySurface console;
static DisplaySurface *qemu_console_surface(QemuConsole *con) { return &console; }
static void *surface_data(DisplaySurface *s) { return s->pixels; }
static int surface_stride(DisplaySurface *s) { return 32; }
static int surface_width(DisplaySurface *s) { return 8; }
static int surface_height(DisplaySurface *s) { return 8; }
static bool lcd_console_behind;
static void *first_cpu;
static void tb_trace_preload_soon(void *cpu) { abort(); }
static uint32_t presents;
static unsigned stale;
static uint32_t webgl_presents(void) { return presents; }
static bool webgl_present_pixels(const void *p, int w, int h) { stale++; presents++; return true; }
#include "slice.h"

static ProbeEvent refresh(bool flip, bool gpu)
{
    spike_probe_swaps += flip;
    presents += gpu;
    lcd_console_behind |= gpu;
    spike_probe_frame(NULL, 0);
    return g_array_index(events, ProbeEvent, events->len - 1);
}

int main(void)
{
    setenv("SPIKE_CANVAS", "1", 1);
    spike_probe_frames = 'h';
    events = g_array_new(false, false, sizeof(ProbeEvent));

    assert(refresh(true, false).picture == 0 && stale == 1);    /* drawn by the CPU */
    for (int i = 1; i < 4; i++) {
        ProbeEvent first = refresh(true, true), again = refresh(true, false);
        assert(first.picture == i && again.picture == i && again.swaps == first.swaps + 1);
        refresh(false, false);
        assert(events->len == 1 + 2 * i);
    }
    assert(stale == 1);

    lcd_console_behind = false;                                 /* and by the CPU again, the same pixels as before */
    assert(refresh(false, false).picture == 4 && stale == 2);
    puts("PASS: a page shown twice stays the picture it is");
    return 0;
}
