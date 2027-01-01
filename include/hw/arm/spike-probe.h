#ifndef HW_ARM_SPIKE_PROBE_H
#define HW_ARM_SPIKE_PROBE_H

#include "ui/console.h"

void spike_probe_init(void);

/* gles-host-snapshot.c.inc: whether the machine's state leaves the GL bridge's out, and that one by itself. */
void gles_snapshot_apart(bool apart);
void gles_snapshot_to(FILE *out);
bool gles_snapshot_from(FILE *in, size_t size);

/* SPIKE_FRAMES: 'h' (hash) or 'f' (flip) while the display's refreshes are sampled, else 0. */
extern char spike_probe_frames;
extern uint32_t spike_probe_swaps;
extern bool lcd_console_behind;     /* the page has a newer picture than the console (ipod_touch_lcd.c) */
void spike_probe_frame(QemuConsole *con, int64_t t0);

#endif
