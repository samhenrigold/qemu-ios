/* The A4's and 3GS's video encoder, driven as H2H264VideoEncoder.kext does: reset, firmware, start, a session's
 * parameter sets, pictures out of guest memory into the stream ring and round its end, a picture coded again in the
 * last one's place, a session saved and restored, and each command's one interrupt. What the ring holds decodes to
 * the reconstruction the model wrote into the guest's memory. Without the model the firmware's DMA never answers, and
 * the driver's first client (mediaserverd) waits in the kernel for good.
 * SLICE:encoder hw/arm/h264_encoder.c range typedef struct Bits { | void h264_encoder_picture(
 * SLICE:encoder hw/arm/h264_encoder.c fn h264_encoder_picture h264_encoder_rate
 * SLICE hw/arm/s5l8920_venc.c range #define TYPE_S5L8920_VENC | static const MemoryRegionOps
 * CFLAGS -I$ROOT/hw/arm
 * PKG glib-2.0 libavcodec libavutil
 */
#include <assert.h>
#include <glib.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#define ROUND_UP(n, d) (((n) + (d) - 1) / (d) * (d))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "h264_encoder.h"
#include "encoder.h"

typedef uint64_t hwaddr;
typedef int SysBusDevice, MemoryRegion, qemu_irq, QEMUTimer, DeviceState;
#define OBJECT_DECLARE_SIMPLE_TYPE(T, N) typedef struct T T; static T *N(void *d) { return d; }
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define MEMTX_OK 0
#define MEMTXATTRS_UNSPECIFIED 0
#define QEMU_CLOCK_VIRTUAL 0
#define LOG_GUEST_ERROR 0
static unsigned faults;
#define qemu_log_mask(...) (faults++)
#define cpu_to_be32 GUINT32_TO_BE
#define cpu_to_le32 GUINT32_TO_LE
#define le32_to_cpu GUINT32_FROM_LE
static bool line, armed;
static void qemu_set_irq(int irq, int level) { line = level; }
static int64_t qemu_clock_get_ns(int clock) { return 0; }
static void timer_mod(QEMUTimer *t, int64_t at) { armed = true; }
static void timer_del(QEMUTimer *t) { armed = false; }
static uint8_t ram[0x100000];
static int address_space_memory;
static int address_space_rw(void *as, hwaddr pa, int attrs, void *buf, size_t n, bool write)
{
    if (pa > sizeof(ram) || n > sizeof(ram) - pa) {
        return 1;
    }
    memcpy(write ? ram + pa : buf, write ? buf : ram + pa, n);
    return 0;
}
#include "slice.h"

/* The DART: the driver's addresses are 0x3c000000 up. */
static hwaddr xlate(void *opaque, unsigned sid, uint32_t va)
{
    assert(sid == 2);
    return va - 0x3c000000 < sizeof(ram) ? va - 0x3c000000 : (hwaddr)-1;
}

enum { W = 64, H = 48, SIZE = W * H * 3 / 2, SRC = 0x10000, REC = 0x20000, LOG = 0x40000, STATE = 0x41000,
       RING = 0x50000, RING_END = 0x51000, VA = 0x3c000000 };
static S5L8920VencState s;
static AVCodecContext *decoder;

static void w(unsigned r, uint32_t v) { venc_write(&s, r, v, 4); }
static uint32_t r(unsigned reg) { return venc_read(&s, reg, 4); }

/* Runs a command to its interrupt, checks that it is that one, and clears it as the driver does. */
static void finish(uint32_t interrupt)
{
    assert(armed && !line);
    armed = false;
    venc_done(&s);
    assert(line && r(0x514) == interrupt);
    w(0x508, 1);
    assert(!line && !r(0x514));
}

static GByteArray *command(unsigned op)
{
    GByteArray *out = g_byte_array_new();
    uint32_t from = r(0x34);

    w(0xc0c, op);
    w(0x114, 1);
    finish(0x100);
    assert(!(r(0x34) & 31) && r(0x34) >= VA + RING && r(0x34) < VA + RING_END);
    for (unsigned i = 0; i < r(0xa0c); i++) {
        g_byte_array_append(out, ram + (from - VA), 1);
        from = from + 1 == VA + RING_END ? VA + RING : from + 1;
    }
    return out;
}

static void decode(const GByteArray *a, const uint8_t *recon)
{
    AVPacket *packet = av_packet_alloc();
    AVFrame *f = av_frame_alloc();

    assert(av_new_packet(packet, a->len) == 0);
    memcpy(packet->data, a->data, a->len);
    assert(avcodec_send_packet(decoder, packet) == 0 && avcodec_receive_frame(decoder, f) == 0);
    for (unsigned y = 0; y < H; y++) {
        assert(!memcmp(f->data[0] + y * f->linesize[0], recon + y * W, W));
    }
    for (unsigned i = 0; i < W * H / 2; i++) {
        assert(f->data[1 + i % 2][i / W * f->linesize[1] + i % W / 2] == recon[W * H + i]);
    }
    av_packet_free(&packet);
    av_frame_free(&f);
}

/* A picture as the driver asks for it: type 1 P, 2 IDR; its buffers alternate. */
static GByteArray *picture(unsigned op, unsigned type, unsigned t, unsigned ref)
{
    for (unsigned i = 0; i < SIZE; i++) {
        unsigned x = i % W + 3 * t, y = i / W + t;
        ram[SRC + i] = 60 + (x * x / 40 + y * 2) % 120;
    }
    w(0x3d4, 1 | type << 1);
    w(0x800, VA + SRC);
    w(0x804, VA + SRC + W * H);
    w(0x334, VA + REC + ref * 0x4000);
    w(0x338, VA + REC + ref * 0x4000 + W * H);
    w(0x33c, VA + REC + !ref * 0x4000);
    w(0x340, VA + REC + !ref * 0x4000 + W * H);
    return command(op);
}

int main(void)
{
    g_autoptr(GByteArray) sets = NULL, a = NULL, b = NULL, c = NULL, d = NULL;
    uint32_t log[11];

    decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    decoder->thread_count = 1;
    decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
    decoder->err_recognition = AV_EF_EXPLODE;
    assert(avcodec_open2(decoder, decoder->codec, NULL) == 0);
    s5l8920_venc_set_iommu((DeviceState *)&s, xlate, NULL);
    s.dart_sid = 2;

    w(0x34, 0xbad0add);
    w(0x130, 1);
    assert(!r(0x34));
    w(0x518, 0x1a2);
    w(0xc, 20744 / 4);
    w(0, 1);
    finish(0x20);
    w(0x18, VA + RING);
    w(0x1c, VA + RING_END);
    w(0x348, (VA + LOG) | 1u << 31);
    w(0x108, 1);
    w(0x134, 1);
    assert(r(0x34) == VA + RING && r(0xa00) != 0xdeaddead);

    w(0x118, W);
    w(0x11c, H);
    w(0x300, 30 << 2);
    w(0x330, 1u << 31);
    w(0x900, 26);
    sets = command(1);
    assert(r(0xa08) >> 16 && (r(0xa08) >> 16) + (r(0xa08) & 0xffff) == sets->len && sets->data[4] == 0x67);
    assert(sets->data[(r(0xa08) >> 16) + 4] == 0x68 && !((r(0xa08) & 0xffff) % 2));     /* two PPS of one length */

    a = picture(2, 1, 0, 0);            /* a session's first is an IDR, whatever is asked */
    assert(a->data[4] == 0x65);
    g_byte_array_prepend(a, sets->data, sets->len);
    decode(a, ram + REC + 0x4000);
    memcpy(log, ram + LOG, sizeof(log));
    assert(GUINT32_FROM_BE(log[1]) == W * H / 256 && GUINT32_FROM_BE(log[3]) == r(0xa0c) * 8 && !log[6]);
    assert(r(0xa00) == W * H / 256);

    b = picture(2, 1, 1, 1);            /* too large for the driver: not kept */
    w(0x900, 40);
    c = picture(3, 1, 1, 1);
    assert(c->len < b->len && !memcmp(c->data, b->data, 7) && r(0x918) == 40);     /* the same frame_num */
    decode(c, ram + REC);
    w(0xc08, (VA + STATE) | 1u << 31);
    command(7);
    for (unsigned t = 2; t < 40; t++) { /* round the ring's end more than once */
        g_autoptr(GByteArray) p = picture(2, t % 16 ? 1 : 2, t, t & 1 ? 1 : 0);
        assert((p->data[4] == 0x65) == !(t % 16));
        /* frame_num counts from the IDR: after first_mb, slice_type and the PPS's id, 3 bits of a P slice. */
        assert(!(t % 16) || ((p->data[5] << 16 | p->data[6] << 8 | p->data[7]) >> 5 & 0xffff) == t % 16);
        decode(p, ram + REC + (t & 1 ? 0 : 0x4000));
    }

    /* Restored: the pictures go on from the saved one, with nothing but the guest's memory. */
    memset(s.clients, 0, sizeof(s.clients));
    command(6);
    d = picture(2, 1, 2, 0);
    assert(d->data[4] == 0x61);

    w(0xc0c, 4);                        /* the session's end is answered by nothing */
    w(0x114, 1);
    assert(!armed && !line);
    w(0x10c, 1);
    finish(0x80);
    assert(!faults);

    /* A size out of all bounds, buffers that are not there and a ring too small: a command that fails, answered. */
    w(0x118, 0xfffffff0);
    w(0xc0c, 1);
    w(0x114, 1);
    finish(0x100);
    picture(2, 1, 0, 0);
    w(0x118, W);
    command(1);
    w(0x800, 0x1000);
    w(0xc0c, 2);
    w(0x114, 1);
    finish(0x100);
    w(0x1c, VA + RING + 64);
    w(0x34, VA + RING);
    w(0x800, VA + SRC);
    w(0x114, 1);
    finish(0x100);
    w(0xc0c, 0xff02);
    w(0x114, 1);
    assert(!armed && faults >= 4);
    puts("ok");
    return 0;
}
