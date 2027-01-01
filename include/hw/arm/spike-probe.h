#ifndef HW_ARM_SPIKE_PROBE_H
#define HW_ARM_SPIKE_PROBE_H

#include "ui/console.h"

void spike_probe_init(void);

/* SPIKE_FRAMES: 'h' (hash) or 'f' (flip) while the display's refreshes are sampled, else 0. */
extern char spike_probe_frames;
extern uint32_t spike_probe_swaps;
#ifdef __EMSCRIPTEN__
extern bool lcd_console_behind;     /* the page has a newer picture than the console (ipod_touch_lcd.c) */
#endif
void spike_probe_frame(QemuConsole *con, int64_t t0);

#endif
