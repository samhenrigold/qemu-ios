/* The S5L8900's audio engine on a stream of real frames: the buffers 3.x's driver checks as a program starts, DMA
 * buffers that end inside a frame and complete once their frames are out, one buffer handed over for each frame and
 * none until the driver took the last or while it has the DSP halted, the next buffer after a pause, HE-AAC in its own
 * buffers, 3.x's padding, Apple Lossless in one channel, and MP3's frame lengths.
 *
 * SLICE hw/arm/s5l8900_amc.c range #define AMC1_APERTURE | #define TYPE_S5L8900_AMC
 * SLICE hw/arm/s5l8900_amc.c range typedef enum { AMC1_NONE | static void amc1_timer
 * PKG glib-2.0 libavcodec libavutil
 */
#define IT_HAVE_AVCODEC 1
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <glib.h>
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int SysBusDevice, MemoryRegion, qemu_irq, QEMUTimer;
typedef uint64_t hwaddr;
#define SCALE_US 1000
#define MEMTXATTRS_UNSPECIFIED 0
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define qemu_set_irq(irq, level) ((void)(irq), (void)(level))
#define trace_s5l8900_amc_frame(...) ((void)0)
static int address_space_memory;
static uint8_t aperture[0x30000], dram[0x40000];
static uint8_t *at(hwaddr a, size_t n)
{
    if (a >= 0x22000000) return assert(a + n <= 0x22000000 + sizeof(aperture)), aperture + (a - 0x22000000);
    return assert(a >= 0x08000000 && a + n <= 0x08000000 + sizeof(dram)), dram + (a - 0x08000000);
}
static int address_space_read(void *as, hwaddr a, int attrs, void *p, size_t n) { memcpy(p, at(a, n), n); return 0; }
static int address_space_write(void *as, hwaddr a, int attrs, const void *p, size_t n) { memcpy(at(a, n), p, n); return 0; }
static void address_space_set(void *as, hwaddr a, uint8_t c, size_t n, int attrs) { memset(at(a, n), c, n); }
static uint16_t address_space_lduw_le(void *as, hwaddr a, int attrs, void *r) { uint16_t v; memcpy(&v, at(a, 2), 2); return v; }
static void address_space_stw_le(void *as, hwaddr a, uint32_t v, int attrs, void *r) { uint16_t h = v; memcpy(at(a, 2), &h, 2); }
static void stl_be_p(void *p, uint32_t v) { v = GUINT32_TO_BE(v); memcpy(p, &v, 4); }
static void stw_le_p(void *p, uint16_t v) { memcpy(p, &v, 2); }
typedef struct S5L8900AMCState S5L8900AMCState;
#include "slice.h"

/* What 7E18 asserts of a program's two buffers (c0715d34 to c0715e5c): where they are and their size in bytes. */
static void check_buffers(uint32_t out, uint32_t first, unsigned bytes)
{
    assert(amc1_get(out + 2) == 2 && amc1_get(out + 4) * 2 == bytes);
    assert(amc1_get(out + 0x12) - amc1_get(out + 0x10) == (int)bytes / 2);
    assert(!first || out + amc1_get(out + 0x10) * 2 == first);
}

int main(void)
{
    /* A 1000 Hz tone of 30 AAC frames, back to back. */
    AVCodecContext *e = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_AAC));
    e->sample_rate = 44100;
    e->sample_fmt = AV_SAMPLE_FMT_FLTP;
    e->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    e->bit_rate = 128000;
    e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    assert(avcodec_open2(e, NULL, NULL) >= 0);
    AVFrame *f = av_frame_alloc();
    AVPacket *p = av_packet_alloc();
    unsigned length = 0, frames = 0;
    for (unsigned n = 0; frames < 30; n++) {
        f->nb_samples = 1024;
        f->format = AV_SAMPLE_FMT_FLTP;
        f->ch_layout = e->ch_layout;
        assert(av_frame_get_buffer(f, 0) >= 0);
        for (unsigned i = 0; i < 2048; i++) {
            ((float *)f->data[i & 1])[i / 2] = 0.5f * sinf(2 * M_PI * 1000 * (n * 1024 + i / 2) / 44100);
        }
        assert(avcodec_send_frame(e, f) >= 0);
        av_frame_unref(f);
        while (frames < 30 && avcodec_receive_packet(e, p) >= 0) {
            memcpy(dram + length, p->data, p->size);
            length += p->size;
            frames++;
            av_packet_unref(p);
        }
    }
    static S5L8900AMCState s;
    amc1_put(AMC1_CODE, AMC1_CODE_MP3);
    amc1_start(&s);
    check_buffers(0xf200, 0xf214, 0x1200);
    check_buffers(0x2bfec, 0, 0x2000);
    assert(amc1_get(0x287f2 + 2) == 1 && amc1_get(0x287f2 + 4) * 2 == 0x4000);
    amc1_put(AMC1_CODE, 0x04c2);
    amc1_start(&s);
    check_buffers(0xf200, 0xf214, 0x1000);
    amc1_put(AMC1_PARAMS, 0x1b);
    amc1_put(AMC1_PARAMS + 10, 4);
    s.kicked = true;
    unsigned fed = 0, got = 0, crossings = 0, idle = 0;
    int last = 0;
    while (idle < 4) {
        if (!s.dma_active && !s.dma_done && fed < length) {     /* the driver's next buffer, in whole words */
            s.regs[AMC1_DMA_SRC / 4] = s.regs[AMC1_DMA_AT / 4] = 0x08000000 + fed;
            s.regs[AMC1_DMA_WORDS / 4] = MIN(0x800, length - fed + 3) / 4;
            fed += 0x800;
            s.dma_active = true;
        }
        amc1_pump(&s);
        assert(!s.dma_done || !(s.pending & AMC1_FRAME));       /* not before the last of its frames is out */
        s.dma_done = false;
        if (!(s.pending & AMC1_FRAME)) {
            idle++;
            continue;
        }
        idle = 0;
        unsigned slot = got & 1, where = AMC1_OUT + amc1_get(AMC1_OUT + 0x10 + slot * 2) * 2;
        assert(!amc1_get(AMC1_OUT + 8 + slot * 2) && amc1_get(AMC1_OUT + 0xc + slot * 2) == 2048);
        amc1_pump(&s);      /* not until the driver has seen this one */
        s.pending = 0;
        amc1_put(AMC1_OUT + 8 + (slot ^ 1) * 2, 1);
        s.regs[AMC1_HALT / 4] = 1;
        amc1_pump(&s);      /* nor while it has the DSP halted */
        s.regs[AMC1_HALT / 4] = 0;
        if (got == 10) {    /* a pause: the DSP loses its power, and the driver puts back what it was doing */
            s.running = false;
            amc1_start(&s);
            amc1_put(AMC1_PARAMS, 0x1b);
            amc1_put(AMC1_PARAMS + 10, 4);
            s.fresh = false;
            s.kicked = true;
        }
        assert(s.slot == (slot ^ 1));
        for (unsigned i = 0; i < 1024; i++) {
            int16_t v = amc1_get(where + i * 4);
            if (got >= 4) crossings += last < 0 && v >= 0;
            last = v;
        }
        s.pending = 0;
        amc1_put(AMC1_OUT + 8 + slot * 2, 1);
        got++;
    }
    assert(got == frames);
    double hertz = crossings * 44100.0 / ((got - 4) * 1024);
    assert(fabs(hertz - 1000) < 5);
    amc1_close(&s);
    /* Silent HE-AAC at 22050 Hz, its SBR doubling it: the second frame in the second buffer. */
    const uint8_t heaac[] = { 0x21, 0, 3, 0x40, 0x68, 0x1b, 0x77, 0xdb, 0, 0x84, 0, 0, 0, 0, 0x0d, 0x18, 0, 0x0c, 0, 0x38 };
    memcpy(dram, heaac, sizeof(heaac));
    memcpy(dram + sizeof(heaac), heaac, sizeof(heaac));
    amc1_start(&s);
    amc1_put(AMC1_PARAMS, 0x7f);
    amc1_put(AMC1_PARAMS + 8, 22050);
    memset(aperture + 0xf000, 0xff, 0x4000);
    s.kicked = s.dma_active = true;
    s.regs[AMC1_DMA_SRC / 4] = s.regs[AMC1_DMA_AT / 4] = 0x08000000;
    s.regs[AMC1_DMA_WORDS / 4] = sizeof(heaac) * 2 / 4;
    for (unsigned i = 0; i < 2; i++) {
        amc1_pump(&s);
        assert(s.pending == AMC1_FRAME && !s.dma_done);
        assert(!amc1_get(0x2bfec + 8 + i * 2) && amc1_get(0x2bfec + 0xc + i * 2) == 4096);
        assert(!amc1_get(0xf000 + i * 0x2000) && !amc1_get(0xf000 + i * 0x2000 + 0x1ffe));
        s.pending = 0;
    }
    amc1_put(0x2bfec + 8, 1);
    amc1_pump(&s);
    assert(s.dma_done && !s.pending);
    amc1_close(&s);
    /* 3.x's buffers: whole frames and a byte to fill the word, which the driver names once the last of them is out. */
    const uint8_t padded_frame[] = { 0x20, 0x68, 0, 1, 0xa0, 0, 0x0e, 0xbd };
    amc1_start(&s);
    amc1_put(AMC1_PARAMS, 0x1b);
    amc1_put(AMC1_PARAMS + 10, 4);
    s.kicked = true;
    for (unsigned i = 0; i < 3; i++) {
        memcpy(dram, padded_frame, sizeof(padded_frame));
        s.regs[AMC1_DMA_SRC / 4] = s.regs[AMC1_DMA_AT / 4] = 0x08000000;
        s.regs[AMC1_DMA_WORDS / 4] = sizeof(padded_frame) / 4;
        s.dma_active = true;
        amc1_pump(&s);
        assert(s.pending == AMC1_FRAME && amc1_get(AMC1_OUT + 0xc + (i & 1) * 2) == 2048);
        amc1_put(AMC1_PARAMS, 2);
        amc1_put(AMC1_PARAMS + 4, 1);
        amc1_put(AMC1_OUT + 8 + (i & 1) * 2, 1);
        s.pending = 0;
        amc1_pump(&s);
        assert(s.dma_done && !s.pending && !s.fifo_len);
        s.dma_done = false;
    }
    amc1_close(&s);
    /* One channel of Apple Lossless: three samples, as they are. */
    const uint8_t alac[] = { 0, 0, 0x12, 0, 0, 0, 6, 9, 0xa5, 0xed, 0xae, 0xff, 0xff, 0xc0 };
    memcpy(dram, alac, sizeof(alac));
    s.regs[AMC1_HALT / 4] = 1;      /* as a ringtone's end leaves it */
    amc1_start(&s);
    const uint16_t params[] = { 3, 2, 0, 0, 0, 16, 40, 14, 10 };
    for (unsigned i = 0; i < ARRAY_SIZE(params); i++) amc1_put(AMC1_PARAMS_ALAC + i * 2, params[i]);
    s.kicked = s.dma_active = true;
    s.regs[AMC1_DMA_SRC / 4] = s.regs[AMC1_DMA_AT / 4] = 0x08000000;
    s.regs[AMC1_DMA_WORDS / 4] = (sizeof(alac) + 3) / 4;
    amc1_pump(&s);
    assert(s.pending == AMC1_FRAME && amc1_get(AMC1_OUT_ALAC + 0xa) == 3);
    assert(amc1_get(0xf000) == 1234 && (int16_t)amc1_get(0xf002) == -2345 && amc1_get(0xf004) == 32767);
    s.pending = 0;
    amc1_close(&s);
    const uint8_t mpeg1[4] = { 0xff, 0xfb, 0x90, 0x00 }, padded[4] = { 0xff, 0xfb, 0x92, 0x00 },
                  mpeg2[4] = { 0xff, 0xf3, 0x80, 0x00 }, junk[4] = { 0x49, 0x44, 0x33, 0x04 };
    assert(amc1_mp3_length(mpeg1) == 417 && amc1_mp3_length(padded) == 418);
    assert(amc1_mp3_length(mpeg2) == 208 && !amc1_mp3_length(junk));
    printf("PASS: %u frames across %u DMA buffers, %.0f Hz\n", got, (length + 0x7ff) / 0x800, hertz);
}
