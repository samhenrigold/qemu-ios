/* One job of the S5L8900's decoder as AppleH264BPD writes it: two slices in a table, planar surfaces wider than the
 * picture, a list that asks for more references than there are. Built as ipod-h264-slices.c is.
 *
 * SLICE hw/arm/ipod_touch_h264.c range typedef struct IPodH264State | static bool h264_decode(IPodH264State *s)
 * SLICE hw/arm/ipod_touch_h264.c range #define BPD_OUT | static void bpd_set_irq
 * PKG glib-2.0 $ROOT/build/ffmpeg-pkgconfig/libavcodec.pc $ROOT/build/ffmpeg-pkgconfig/libavutil.pc
 * CFLAGS -Xlinker -rpath -Xlinker
 * PKG --variable=libdir $ROOT/build/ffmpeg-pkgconfig/libavcodec.pc
 */
#define IT_HAVE_AVCODEC 1
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <glib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int SysBusDevice, MemoryRegion, qemu_irq;
typedef uint64_t hwaddr;
#define qemu_irq_raise(irq) ((void)0)
#define qemu_irq_lower(irq) ((void)0)
#define clz32(x) __builtin_clz(x)
#define le32_to_cpu(x) GUINT32_FROM_LE(x)
#define MEMTXATTRS_UNSPECIFIED 0
#define warn_report(...) fprintf(stderr, __VA_ARGS__)
static int address_space_memory;
static uint8_t ram[0x20000];
static int address_space_read(void *as, hwaddr a, int attrs, void *p, size_t n)
{
    assert(a >= 0x08000000 && a + n <= 0x08000000 + sizeof(ram));
    memcpy(p, ram + (a - 0x08000000), n);
    return 0;
}
static int address_space_write(void *as, hwaddr a, int attrs, const void *p, size_t n)
{
    assert(a >= 0x08000000 && a + n <= 0x08000000 + sizeof(ram));
    memcpy(ram + (a - 0x08000000), p, n);
    return 0;
}
#include "slice.h"

enum { STRIDE = 80, CSTRIDE = 48, SIDE = 64, OUT = 0x10000, REF = 0x4000, TABLE = 0x1000, BITS = 0x2000 };

static void planes(uint32_t *r, uint32_t at)
{
    r[0] = 0x08000000 + at;
    r[1] = r[0] + STRIDE * SIDE;
    r[2] = r[1] + CSTRIDE * SIDE / 2;
}

int main(void)
{
    S5L8900H264State s = { .decoder = g_new0(IPodH264State, 1) };
    s.decoder->rbsp = g_byte_array_new();
    uint32_t *r = s.regs, *table = (uint32_t *)(ram + TABLE);
    planes(r + BPD_OUT / 4, OUT);
    planes(r, REF);
    memset(ram + OUT, 0xa5, 0x4000);
    for (unsigned y = 0; y < SIDE; y++)
        for (unsigned x = 0; x < SIDE; x++) ram[REF + y * STRIDE + x] = 40 + x * 2 + y;
    for (unsigned y = 0; y < SIDE / 2; y++) {
        memset(ram + (r[1] - 0x08000000) + y * CSTRIDE, 90, SIDE / 2);
        memset(ram + (r[2] - 0x08000000) + y * CSTRIDE, 170, SIDE / 2);
    }
    r[BPD_SLICES / 4] = 0x08000000 + TABLE;
    r[BPD_SIZE / 4] = 4 | 4 << 8;
    r[BPD_STRIDE / 4] = STRIDE | CSTRIDE << 16;
    r[BPD_CTRL / 4] = 2u << 16;
    for (unsigned i = 0; i < 2; i++) {      /* each eight skipped macroblocks: ue(8), stop bit, from bit 3 on */
        uint32_t *slice = table + i * 8;
        slice[0] = i << 21 | 8 << 10 | 0 << 6 | 26;
        slice[1] = 1 << 10 | 1 << 8;        /* two active references, no deblocking */
        slice[4] = 11;
        slice[5] = 0x08000000 + BITS + i * 16;
        slice[6] = 2;
        ram[BITS + i * 16 + 1] = 0x13 >> 3;
        ram[BITS + i * 16 + 2] = (uint8_t)(0x13 << 5);
    }
    assert(bpd_decode(&s));
    for (unsigned y = 0; y < SIDE; y++)
        for (unsigned x = 0; x < STRIDE; x++)
            assert(ram[OUT + y * STRIDE + x] == (x < SIDE ? 40 + x * 2 + y : 0xa5));
    for (unsigned c = 1; c < 3; c++)
        for (unsigned y = 0; y < SIDE / 2; y++)
            for (unsigned x = 0; x < CSTRIDE; x++)
                assert(ram[r[BPD_OUT / 4 + c] - 0x08000000 + y * CSTRIDE + x] == (x < SIDE / 2 ? c == 1 ? 90 : 170 : 0xa5));
    /* No reference at all, and a picture its slices don't cover. */
    r[0] = 0;
    assert(!bpd_decode(&s));
    planes(r, REF);
    r[BPD_CTRL / 4] = 1u << 16;
    assert(!bpd_decode(&s));
    puts("PASS: a two-slice job, planar strides, a short reference list, no reference, a missing slice");
}
