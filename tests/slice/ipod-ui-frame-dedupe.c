/* An unchanged frame is not republished; a changed one is (LightTouchMac #26). Published pixels are opaque
 * (API 2.6), and a change in alpha alone is no change.
 *
 * SLICE contrib/ios-app/qemu-ios-ui.c define IOS_OPAQUE
 * SLICE contrib/ios-app/qemu-ios-ui.c fn ios_row_unchanged ios_capture
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static inline int ldl_he_p(const void *p) { int v; memcpy(&v, p, 4); return v; }
typedef int QemuMutex;
static void qemu_mutex_lock(QemuMutex *m) { assert(!*m); *m = 1; }
static void qemu_mutex_unlock(QemuMutex *m) { assert(*m); *m = 0; }
static void ios_init_frame_lock(void) {}
static void ios_report_first_lit_frame(const uint8_t *p, int w, int h) {}
typedef void (*qemu_ios_frame_cb)(void *);
#define IOS_FRAME_BUFFERS 3
static struct {
 QemuMutex frame_lock; void *buf[3]; size_t buf_size; GSList *retired;
 int published, width, height; uint64_t serial; qemu_ios_frame_cb cb; void *cb_opaque;
} ios = { .published = -1 };
typedef struct { int w, h, stride; uint8_t *data; } DisplaySurface;
static int surface_width(DisplaySurface *s) { return s->w; }
static int surface_height(DisplaySurface *s) { return s->h; }
static int surface_stride(DisplaySurface *s) { return s->stride; }
static void *surface_data(DisplaySurface *s) { return s->data; }
static int surface_bits_per_pixel(DisplaySurface *s) { return 32; }
#include "slice.h"
int main(void) {
 enum { W = 4, H = 3, STRIDE = 20 };   /* padded rows: only W*4 bytes count */
 uint8_t px[H * STRIDE]; memset(px, 7, sizeof px);
 DisplaySurface s = { W, H, STRIDE, px };
 ios_capture(&s); assert(ios.serial == 1);
 ios_capture(&s); assert(ios.serial == 1);            /* identical: kept */
 px[STRIDE - 1] = 9; ios_capture(&s); assert(ios.serial == 1);  /* padding only */
 px[2 * STRIDE + 2] = 8; ios_capture(&s); assert(ios.serial == 2);  /* last row */
 ios_capture(&s); assert(ios.serial == 2);
 const uint8_t *out = ios.buf[ios.published];
 for (int i = 0; i < W * H; i++) {   /* B, G, R as drawn; alpha 255 */
  assert(out[4 * i + 3] == 0xff);
  assert(!memcmp(out + 4 * i, px + (i / W) * STRIDE + (i % W) * 4, 3));
 }
 px[STRIDE + 7] = 0; ios_capture(&s); assert(ios.serial == 2);   /* a pixel's alpha alone */
 px[STRIDE + 6] = 1; ios_capture(&s); assert(ios.serial == 3);   /* the same pixel's red */
 s.w = 2; ios_capture(&s); assert(ios.serial == 4);   /* new size publishes */
 puts("PASS: unchanged frames keep their serial; changed pixels and sizes publish, opaque; alpha alone is no change");
}
