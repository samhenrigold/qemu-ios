#ifndef HW_ARM_SPIKE_PROBE_H
#define HW_ARM_SPIKE_PROBE_H

#include "ui/console.h"

void spike_probe_init(void);

/* The iPod kept between visits (hw/arm/spike-keep.c). base: notes what the saved state just loaded holds. save: writes the
 * devices to a file and returns which pages of memory differ from it, and where they are, malloc'd; the machine is
 * stopped. load: the reverse, from what keep.mjs wrote of them, into a machine that has loaded the same saved state and
 * not run; after an error it must not run. */
typedef struct SpikeKept { uint32_t block, page, at; } SpikeKept;
void spike_keep_base(void);
/* gles-host-snapshot.c.inc: whether the machine's state leaves the GL bridge's out, and that one by itself. */
void gles_snapshot_apart(bool apart);
void gles_snapshot_to(FILE *out);
bool gles_snapshot_from(FILE *in, size_t size);
/* gles-host.c: whether an app is in the middle of a frame, and if WANTed, its processor stops once it shows it. */
bool gles_stop_when_drawn(bool want);
/* ipod_touch_fmss.c: whether the guest waits for a piece of its disk that is on its way. */
bool fmss_awaits_page(void);
SpikeKept *spike_keep_save(const char *devices, bool all, uint32_t *count, Error **errp);
bool spike_keep_load(const char *memory, const char *devices, Error **errp);

/* SPIKE_FRAMES: 'h' (hash) or 'f' (flip) while the display's refreshes are sampled, else 0. */
extern char spike_probe_frames;
extern uint32_t spike_probe_swaps;
extern bool lcd_console_behind;     /* the page has a newer picture than the console (ipod_touch_lcd.c) */
void spike_probe_frame(QemuConsole *con, int64_t t0);

#endif
