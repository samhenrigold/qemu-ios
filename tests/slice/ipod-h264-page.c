/* The browser build's H.264 path around the page's VideoDecoder, which answers whenever it likes.
 *
 * - The interrupt of a picture's last slice comes once the picture is in guest memory; an earlier slice's at once.
 * - A damaged picture leaves the one before it and an interrupt; without a decoder the guest gets the engine's error.
 * - A reset while the page decodes drops the picture; a guest that starts pictures without end gets errors.
 * - A picture whose next slice was announced by chance and never comes is decoded all the same, before the next one.
 * - A state saved while the page decodes sends the same picture again when loaded.
 *
 * SLICE hw/arm/ipod_touch_h264.c range typedef struct IPodH264State | static const MemoryRegionOps
 * SLICE hw/arm/ipod_touch_h264.c range static int h264_put_rbsp | static const VMStateInfo vmstate_h264_rbsp
 * SLICE hw/arm/ipod_touch_h264.c range static int h264_put_slices | static const VMStateInfo vmstate_h264_slices
 * SLICE hw/arm/ipod_touch_h264.c range static int h264_pre_load | #ifdef H264_DECODER\n#define H264_PICTURE_FIELDS
 * PKG glib-2.0
 */
#include <glib.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define H264_WEB
#define H264_DECODER
typedef int VMStateField, JSONWriter, SysBusDevice, MemoryRegion, qemu_irq;
typedef uint64_t hwaddr;
typedef struct { GByteArray *bytes; unsigned offset; int error; } QEMUFile;
static void qemu_put_buffer(QEMUFile *f, const uint8_t *p, size_t n) { g_byte_array_append(f->bytes, p, n); }
static size_t qemu_get_buffer(QEMUFile *f, uint8_t *p, size_t n)
{
    size_t got = MIN(n, f->bytes->len - f->offset);
    memcpy(p, f->bytes->data + f->offset, got);
    f->offset += got;
    if (got != n) f->error = -EIO;
    return got;
}
static void qemu_put_be32(QEMUFile *f, uint32_t v) { v = GUINT32_TO_BE(v); qemu_put_buffer(f, (uint8_t *)&v, 4); }
static uint32_t qemu_get_be32(QEMUFile *f) { uint32_t v = 0; qemu_get_buffer(f, (uint8_t *)&v, 4); return GUINT32_FROM_BE(v); }
static int qemu_file_get_error(QEMUFile *f) { return f->error; }
static uint32_t ldl_be_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return GUINT32_FROM_BE(v); }
#define clz32(x) __builtin_clz(x)
#define ctz32(x) __builtin_ctz(x)
#define trace_ipod_touch_h264_read(...) ((void)0)
#define trace_ipod_touch_h264_write(...) ((void)0)
#define warn_report(...) ((void)0)
#define warn_report_once(...) ((void)0)
#define MEMTXATTRS_UNSPECIFIED 0
enum { RAM = 0x08000000, TOP = 0x10000000, LUMA = 32 * 32 };
static uint8_t *ram;
static int address_space_memory;
static int address_space_read(void *as, hwaddr a, int attrs, void *p, size_t n)
{
    assert(a >= RAM && a + n <= TOP);
    memcpy(p, ram + a - RAM, n);
    return 0;
}
static int address_space_write(void *as, hwaddr a, int attrs, const void *p, size_t n)
{
    assert(a >= RAM && a + n <= TOP);
    memcpy(ram + a - RAM, p, n);
    return 0;
}
static int raised, seen;            /* seen: what the guest finds in its picture when the interrupt comes */
static void qemu_irq_raise(int irq) { raised++; seen = ram[0x10000]; }
static void qemu_irq_lower(int irq) {}

#define EMSCRIPTEN_KEEPALIVE
#define EM_JS(type, name, params, ...) static type name params
static struct { double picture; uint8_t *pixels; GByteArray *stream; } page[8];
static int asked;
EM_JS(void, h264_web_page, (double picture, double stream, double ends, int count, double pixels, int width, int height, int range), {})
{
    uint8_t *sps = (uint8_t *)(uintptr_t)stream;
    assert(width == 32 && height == 32);
    /* what the page clears is video_full_range_flag: between a video_format of 5 and the last 7 fields, unset */
    assert(range > 32 && (((sps[range / 8 - 1] << 16 | sps[range / 8] << 8 | sps[range / 8 + 1]) >> (8 - range % 8)) & 0x7ff) == 0x580);
    page[asked].picture = picture;
    page[asked].pixels = (uint8_t *)(uintptr_t)pixels;
    page[asked].stream = g_byte_array_new();
    g_byte_array_append(page[asked++].stream, (uint8_t *)(uintptr_t)stream, ((uint32_t *)(uintptr_t)ends)[count - 1]);
}
#undef EM_JS
#define EM_JS(...) struct h264_unused
#define emscripten_proxy_get_system_queue() 0
#define emscripten_main_runtime_thread_id() 0
#define emscripten_proxy_async(queue, thread, fn, arg) fn(arg)
#define qemu_get_aio_context() 0
typedef struct { int64_t due; } QEMUTimer;
enum { QEMU_CLOCK_VIRTUAL };
static int64_t qemu_clock_get_ms(int clock) { return 0; }
static void timer_mod(QEMUTimer *t, int64_t due) { t->due = due; }
#define aio_bh_schedule_oneshot(context, fn, arg) fn(arg)
#include "slice.h"

static void answer(int which, int result)
{
    memset(page[which].pixels, 77, LUMA * 3 / 2);
    h264_web_done(page[which].picture, result);
    g_byte_array_unref(page[which].stream);
}
/* A P slice of a 32x32 picture from macroblock `first`, in guest memory as in a file: its length, then it. */
static void slice(IPodH264State *s, unsigned first, bool followed)
{
    uint32_t at = 0x40000 + first * 16, *r = s->regs;
    uint8_t nal[] = { 0, 0, 0, 4, 0x41, first ? 0x60 : 0xc0, 0xaa, 0x80, 0, 0, 0, followed ? 4 : 0, 0x41, 0x60, 0xaa, 0x80 };

    memcpy(ram + at, nal, sizeof(nal));
    r[0x1200 / 4] = (RAM + at) >> 10;
    r[0x180c / 4] = (at & 1023) + 4;
    r[0x1810 / 4] = (at & 1023) + 8;
    h264_write(s, 0x1600, 0x801, 4);
    assert(h264_bits(s, 8) == nal[5]);
    r[0x1030 / 4] = r[0x1034 / 4] = 2;
    r[0x1028 / 4] = 26; r[0x105c / 4] = 1; r[0x100c / 4] = 1; r[0x10d4 / 4] = 2;
    r[0x106c / 4] = 0x0201; r[0x100 / 4] = 0x0403;
    for (int i = 0; i < 4; i++) r[0x1200 / 4 + 1 + i] = (RAM + 0x10000 + i * 0x1000) >> 10;
    r[0x1038 / 4] = first / 2; r[0x103c / 4] = first % 2;
    h264_write(s, 0x1000, 1, 4);
}
static void fresh(void)
{
    asked = raised = 0;
    seen = -1;
    memset(ram + 0x10000, 1, LUMA);
    memset(ram + 0x12000, 50, LUMA);        /* the picture before */
    memset(ram + 0x13000, 60, LUMA / 2);
}

int main(void)
{
    IPodH264State *s = g_new0(IPodH264State, 1), *loaded = g_new0(IPodH264State, 1);

    ram = calloc(1, TOP - RAM);
    s->rbsp = g_byte_array_new();
    s->more_late = g_new0(QEMUTimer, 1);
    loaded->more_late = g_new0(QEMUTimer, 1);

    fresh();
    slice(s, 0, true);
    assert(raised == 1 && !asked && s->regs[0x1074 / 4] == 1 && s->more_slices);
    slice(s, 2, false);
    assert(raised == 1 && asked == 1 && s->regs[0x1000 / 4] == 1);
    answer(0, 1);
    assert(raised == 2 && seen == 77 && s->regs[0x1074 / 4] == 1 && !s->regs[0x1000 / 4]);

    fresh();
    slice(s, 0, false);
    answer(0, -1);
    assert(raised == 1 && seen == 50 && ram[0x11000] == 60 && s->regs[0x1074 / 4] == 1);

    fresh();
    slice(s, 0, false);
    answer(0, 0);
    assert(raised == 1 && seen == 1 && s->regs[0x1074 / 4] == 2);

    fresh();
    slice(s, 0, false);
    h264_write(s, 0x1004, 0x7ff, 4);
    answer(0, 1);
    assert(!raised && ram[0x10000] == 1);

    fresh();
    for (int i = 0; i < 6; i++) slice(s, 0, false);
    assert(asked == 4 && raised == 2 && s->regs[0x1074 / 4] == 2);
    for (int i = 0; i < 4; i++) answer(i, 1);
    assert(raised == 2);

    fresh();
    slice(s, 0, true);
    slice(s, 2, false);
    QEMUFile f = { g_byte_array_new() };
    memcpy(loaded->regs, s->regs, sizeof(s->regs));
    loaded->rbsp = g_byte_array_new();
    h264_pre_load(loaded);
    loaded->partial = s->partial;
    loaded->partial_start = s->partial_start;
    memcpy(loaded->partial_key, s->partial_key, sizeof(s->partial_key));
    memcpy(loaded->partial_references, s->partial_references, sizeof(s->partial_references));
    loaded->partial_reference_count = s->partial_reference_count;
    assert(!h264_put_slices(&f, &s->partial_slices, 0, NULL, NULL));
    assert(!h264_get_slices(&f, &loaded->partial_slices, 0, NULL) && !h264_post_load(loaded, 2));
    assert(asked == 2 && page[0].stream->len == page[1].stream->len &&
           !memcmp(page[0].stream->data, page[1].stream->data, page[0].stream->len));
    raised = 0;
    answer(1, 1);
    assert(raised == 1 && seen == 77 && loaded->regs[0x1074 / 4] == 1);
    answer(0, 1);

    fresh();
    slice(s, 0, true);
    slice(s, 0, false);                         /* another picture, and the second slice never came */
    assert(raised == 1 && asked == 1 && s->regs[0x1000 / 4] == 1);
    answer(0, 1);
    assert(raised == 1 && ram[0x10000] == 77 && asked == 2);
    ram[0x10000] = 0;
    answer(1, 1);
    assert(raised == 2 && seen == 77 && !s->regs[0x1000 / 4]);

    fresh();
    slice(s, 0, true);
    h264_more_late(s);                          /* nothing at all came */
    assert(asked == 1);
    answer(0, 1);
    assert(raised == 1 && ram[0x10000] == 77 && !s->more_slices);

    fresh();
    slice(s, 0, true);
    h264_more_late(s);
    slice(s, 2, false);                         /* it came late: the whole picture once more */
    answer(0, 1);
    assert(raised == 1 && ram[0x10000] == 1 && asked == 2);
    answer(1, 1);
    assert(raised == 2 && seen == 77);

    fresh();
    slice(s, 0, true);
    h264_write(s, 0x1004, 0x7ff, 4);
    h264_more_late(s);
    slice(s, 0, false);
    assert(asked == 1);
    answer(0, 1);
    assert(raised == 2 && seen == 77);

    /* no length, a length without end, and the end of memory */
    s->regs[0x1200 / 4] = (TOP - 1024) >> 10;
    for (unsigned end = 1000; end <= 1024; end++) {
        s->regs[0x1810 / 4] = end;
        memset(ram + TOP - RAM - 24, end & 1 ? 0xff : 0, 24);
        assert(!h264_more_slices(s));
    }
    puts("PASS: a picture, its interrupt and the page");
    return 0;
}
