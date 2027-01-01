/*
 * AMC 1.0, the S5L8900's audio codec engine (/arm-io/amc, "amc,s5l8900x": the first iPhone and iPod touch), which plays
 * every song and movie soundtrack there. Its driver (AppleAMC-102.1.5, 4A102 c02f2000) loads a DSP program for MP3,
 * AAC or ALAC, feeds it the stream by DMA and takes one decoded frame per interrupt. The 2.0 and 2.1 engines
 * (ipod_touch_amc.c) share the name, not the registers.
 *
 * The DSP isn't run: libavcodec decodes behind the program's own contract, which is in the engine's memory (offsets
 * from the aperture, halfwords):
 *   parameters  0x2a000 (MP3, AAC, HE-AAC), 0x28078 (ALAC): word 0 says which fields follow
 *   output      0xf200: +2 the buffers, +4 each one's size in samples, +8, +0xa its owner (1 the DSP, 0 the driver),
 *               +0xc, +0xe its samples, +0x10, +0x12 where it is, in halfwords; HE-AAC 0x2bfec, with buffers from
 *               0xf000; ALAC 0x287f2, with the one buffer at 0xf000
 * 3.x's driver (AppleAMC-144, 7E18 c0715cd8) compares the program's buffers with its own table as the program starts,
 * and gives up on a difference: no parameters, no sound.
 * The input is one stream of frames with no lengths, which run on from one DMA into the next.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "trace.h"
#ifdef IT_HAVE_AVCODEC
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#endif

#define AMC1_APERTURE   0x22000000
#define AMC1_KICK       0x004       /* the driver's doorbell */
#define AMC1_RUN        0x340       /* 0 holds the DSP, 1 lets the program go */
#define AMC1_HALT       0x400       /* 1 stops the DSP where it is, while the driver saves or restores it */
#define AMC1_CONTEXT    0x410       /* the DSP's registers, put back after the driver cut its power */
#define AMC1_INT_CLEAR  0xb04
#define AMC1_INT_ENABLE 0xb0c
#define AMC1_INT_DISABLE 0xb10
#define AMC1_STATUS     0xb18
#define AMC1_PENDING    0xb1c       /* those of STATUS that are enabled */
#define AMC1_DMA_SRC    0x1004
#define AMC1_DMA_WORDS  0x1008
#define AMC1_DMA_GO     0x100c
#define AMC1_DMA_AT     0x1010
#define AMC1_DMA_INT    0x1018
#define AMC1_DMA_DONE   0x101c      /* write 1 to clear */

#define AMC1_RESET_DONE 0x100
#define AMC1_READY      0x200
#define AMC1_FRAME      0x400

#define AMC1_PARAMS      0x2a000
#define AMC1_PARAMS_ALAC 0x28078
#define AMC1_PARAMS_PAD  0x0002     /* word 0 of an update that gives only word 2 */
#define AMC1_ERROR       0x2a012
#define AMC1_ERROR_ALAC  0x2808a
#define AMC1_OUT         0xf200
#define AMC1_OUT_HEAAC   0x2bfec
#define AMC1_OUT_ALAC    0x287f2
#define AMC1_PCM         0xa        /* the first buffer, in halfwords from AMC1_OUT: right after the block */
#define AMC1_PCM_SAMPLES_MP3 0x900
#define AMC1_PCM_SAMPLES_AAC 0x800
#define AMC1_PCM_SAMPLES_HEAAC 0x1000
#define AMC1_PCM_ALAC    0xf000     /* and HE-AAC's first */
#define AMC1_PCM_SAMPLES_ALAC 0x2000

#define AMC1_CODE        0x1c004    /* a word of the program that is AMC1_CODE_MP3 in the MP3 program alone */
#define AMC1_CODE_MP3    0x2268

#define AMC1_FRAME_MAX  0x800       /* more than any MP3 or AAC frame */
#define AMC1_FRAME_MAX_ALAC 0x6100
#define AMC1_DMA_PIECE  0x200
#define AMC1_DELAY_NS   (200 * SCALE_US)

#define TYPE_S5L8900_AMC "s5l8900.amc"
OBJECT_DECLARE_SIMPLE_TYPE(S5L8900AMCState, S5L8900_AMC)

typedef enum { AMC1_NONE, AMC1_MP3, AMC1_AAC, AMC1_ALAC, AMC1_HEAAC } AMC1Codec;

struct S5L8900AMCState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *timer;
    uint32_t regs[0x3000 / 4];
    uint32_t pending, mask;
    bool running, kicked, fresh, dma_active, dma_done;
    uint32_t slot;
    uint32_t kind;          /* AMC1Codec, from the stream's first parameters: an update names only what it changes */
    uint32_t fifo_len;
    uint8_t fifo[AMC1_FRAME_MAX_ALAC + 0x40000];
#ifdef IT_HAVE_AVCODEC
    AVCodecContext *codec, *probe;  /* probe only measures frames */
    AVFrame *frame;
#endif
};

static uint32_t amc1_status(S5L8900AMCState *s)
{
    return s->pending | AMC1_RESET_DONE | (s->running ? AMC1_READY : 0);
}

static void amc1_update_irq(S5L8900AMCState *s)
{
    qemu_set_irq(s->irq, (amc1_status(s) & s->mask) || ((s->regs[AMC1_DMA_INT / 4] & 1) && s->dma_done));
}

static uint16_t amc1_get(uint32_t at)
{
    return address_space_lduw_le(&address_space_memory, AMC1_APERTURE + at, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void amc1_put(uint32_t at, uint16_t value)
{
    address_space_stw_le(&address_space_memory, AMC1_APERTURE + at, value, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void amc1_put_buffers(uint32_t out, unsigned first, unsigned samples)
{
    amc1_put(out + 0x2, 2);
    amc1_put(out + 0x4, samples);
    for (unsigned i = 0; i < 2; i++) {
        amc1_put(out + 0x8 + i * 2, 1);
        amc1_put(out + 0xc + i * 2, 0);
        amc1_put(out + 0x10 + i * 2, first + i * samples);
    }
}

/* The program has started: its buffers are its own, and no stream is described yet. */
static void amc1_start(S5L8900AMCState *s)
{
    amc1_put(AMC1_PARAMS, 0);
    amc1_put(AMC1_PARAMS_ALAC, 0);
    amc1_put(AMC1_ERROR, 0);
    amc1_put(AMC1_ERROR_ALAC, 0);
    amc1_put_buffers(AMC1_OUT, AMC1_PCM,
                     amc1_get(AMC1_CODE) == AMC1_CODE_MP3 ? AMC1_PCM_SAMPLES_MP3 : AMC1_PCM_SAMPLES_AAC);
    amc1_put_buffers(AMC1_OUT_HEAAC, 0, AMC1_PCM_SAMPLES_HEAAC);
    amc1_put(AMC1_OUT_ALAC + 0x2, 1);
    amc1_put(AMC1_OUT_ALAC + 0x4, AMC1_PCM_SAMPLES_ALAC);
    amc1_put(AMC1_OUT_ALAC + 0x8, 1);
    amc1_put(AMC1_OUT_ALAC + 0xa, 0);
    s->running = s->fresh = true;
    s->kicked = false;
    s->regs[AMC1_HALT / 4] = 0;     /* the reset ends a halt: a sound cut short leaves the DSP halted */
}

#ifdef IT_HAVE_AVCODEC
static void amc1_close(S5L8900AMCState *s)
{
    avcodec_free_context(&s->codec);
    avcodec_free_context(&s->probe);
    av_frame_free(&s->frame);
}

static AMC1Codec amc1_codec(void)
{
    if (amc1_get(AMC1_PARAMS_ALAC)) return AMC1_ALAC;
    switch (amc1_get(AMC1_PARAMS)) {
    case 0x1b: return AMC1_AAC;
    case 0x7f: return AMC1_HEAAC;
    case 0x03: return AMC1_MP3;
    default: return AMC1_NONE;      /* 0x23 is ACELP, an Audible book */
    }
}

static AVCodecContext *amc1_open(S5L8900AMCState *s, AMC1Codec kind)
{
    const AVCodec *codec = avcodec_find_decoder(kind == AMC1_MP3 ? AV_CODEC_ID_MP3 :
                                                kind == AMC1_ALAC ? AV_CODEC_ID_ALAC : AV_CODEC_ID_AAC);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) return NULL;
    c->log_level_offset = AV_LOG_DEBUG - AV_LOG_ERROR;      /* a probe's failures are its answers */
    if (kind != AMC1_MP3) {
        c->extradata_size = kind == AMC1_AAC ? 5 : kind == AMC1_HEAAC ? 7 : 36;
        c->extradata = av_mallocz(c->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!c->extradata) {
            avcodec_free_context(&c);
            return NULL;
        }
    }
    if (kind == AMC1_AAC) {
        /* AAC-LC at the rate's index, mono until a pair says stereo, and no SBR: the program plays the core. */
        unsigned rate = amc1_get(AMC1_PARAMS + 10) & 15;
        c->extradata[0] = 2 << 3 | rate >> 1;
        c->extradata[1] = rate << 7 | 1 << 3;
        c->extradata[2] = 0x56;
        c->extradata[3] = 0xe5;
    } else if (kind == AMC1_HEAAC) {
        /* The core's rate in Hz; SBR doubles it. No parametric stereo: the driver takes the core's channels. */
        static const unsigned rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025,
                                          8000, 7350 };
        unsigned hertz = amc1_get(AMC1_PARAMS + 6) << 16 | amc1_get(AMC1_PARAMS + 8), core = 0, doubled = 0;
        for (unsigned i = 0; i < ARRAY_SIZE(rates); i++) {
            if (rates[i] == hertz) core = i;
            if (rates[i] == hertz * 2) doubled = i;
        }
        c->extradata[0] = 2 << 3 | core >> 1;
        c->extradata[1] = core << 7 | 1 << 3;
        c->extradata[2] = 0x56;
        c->extradata[3] = 0xe5;
        c->extradata[4] = 0x80 | doubled << 3 | 0x548 >> 8;
        c->extradata[5] = 0x548 & 0xff;
    } else if (kind == AMC1_ALAC) {
        uint8_t *cookie = c->extradata;
        stl_be_p(cookie, 36);
        memcpy(cookie + 4, "alac", 4);
        stl_be_p(cookie + 12, 4096);
        cookie[17] = amc1_get(AMC1_PARAMS_ALAC + 10);       /* bits a sample */
        cookie[18] = amc1_get(AMC1_PARAMS_ALAC + 12);
        cookie[19] = amc1_get(AMC1_PARAMS_ALAC + 16);
        cookie[20] = amc1_get(AMC1_PARAMS_ALAC + 14);
        cookie[21] = (s->fifo[0] >> 5 & 1) + 1;     /* the first element is one channel or a pair */
        stl_be_p(cookie + 32, 44100);       /* the program isn't told, and doesn't use it */
    }
    if (avcodec_open2(c, codec, NULL) < 0) avcodec_free_context(&c);
    return c;
}

/* The first frame of `length` bytes, into s->frame. */
static bool amc1_decode(S5L8900AMCState *s, AVCodecContext *c, unsigned length)
{
    AVPacket *packet = av_packet_alloc();
    bool ok = packet && av_new_packet(packet, length) >= 0;
    if (ok) {
        memcpy(packet->data, s->fifo, length);
        av_frame_unref(s->frame);
        ok = avcodec_send_packet(c, packet) >= 0 && avcodec_receive_frame(c, s->frame) >= 0;
    }
    av_packet_free(&packet);
    return ok;
}

static bool amc1_fits(S5L8900AMCState *s, unsigned length)
{
    avcodec_flush_buffers(s->probe);
    return amc1_decode(s, s->probe, length);
}

/* The length of the frame an MPEG layer 3 header starts, or 0. */
static unsigned amc1_mp3_length(const uint8_t *h)
{
    static const uint16_t rates[4] = { 44100, 48000, 32000, 0 };
    static const uint16_t kbps[2][16] = {
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 },
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 },
    };
    unsigned version = h[1] >> 3 & 3, rate = rates[h[2] >> 2 & 3], bits = kbps[version == 3][h[2] >> 4];
    if (h[0] != 0xff || h[1] >> 5 != 7 || version == 1 || (h[1] >> 1 & 3) != 1 || !rate || !bits) return 0;
    rate >>= version == 3 ? 0 : version == 2 ? 1 : 2;
    return (version == 3 ? 144 : 72) * bits * 1000 / rate + (h[2] >> 1 & 1);
}

static void amc1_drop(S5L8900AMCState *s, unsigned length)
{
    s->fifo_len -= length;
    memmove(s->fifo, s->fifo + length, s->fifo_len);
}

/*
 * The bytes the stream's next frame takes; 0 until all of it is in. AAC and ALAC frames don't say: the shortest prefix
 * that decodes is the frame, since each ends with an element that says so.
 */
static unsigned amc1_frame_length(S5L8900AMCState *s, AMC1Codec kind)
{
    if (kind == AMC1_MP3) {
        while (s->fifo_len >= 4) {
            unsigned length = amc1_mp3_length(s->fifo);
            if (length) return length <= s->fifo_len ? length : 0;
            amc1_drop(s, 1);
        }
        return 0;
    }
    unsigned max = kind == AMC1_ALAC ? AMC1_FRAME_MAX_ALAC : AMC1_FRAME_MAX;
    unsigned low = 0, high = MIN(s->fifo_len, max);
    if (!high || !amc1_fits(s, high)) {
        return s->fifo_len >= max ? s->fifo_len : 0;    /* not a stream: all of it, as one bad frame */
    }
    while (high - low > 1) {
        unsigned middle = (low + high) / 2;
        if (amc1_fits(s, middle)) high = middle;
        else low = middle;
    }
    return high;
}

/* s->frame as interleaved 16-bit samples at `at`; their number. */
static unsigned amc1_store(S5L8900AMCState *s, uint32_t at, unsigned capacity)
{
    const AVFrame *f = s->frame;
    unsigned channels = f->ch_layout.nb_channels, count = f->nb_samples * channels;
    if (!count || count > capacity) return 0;
    g_autofree uint8_t *pcm = g_malloc(count * 2);
    for (unsigned i = 0; i < count; i++) {
        const void *plane = f->extended_data[i % channels];
        int sample = 0;
        switch (f->format) {
        case AV_SAMPLE_FMT_S16P: sample = ((const int16_t *)plane)[i / channels]; break;
        case AV_SAMPLE_FMT_S32P: sample = ((const int32_t *)plane)[i / channels] >> 16; break;
        case AV_SAMPLE_FMT_FLTP: {
            float value = ((const float *)plane)[i / channels];
            sample = isfinite(value) ? lrintf(CLAMP(value, -1.0f, 32767.0f / 32768.0f) * 32768) : 0;
            break;
        }
        }
        stw_le_p(pcm + i * 2, sample);
    }
    address_space_write(&address_space_memory, AMC1_APERTURE + at, MEMTXATTRS_UNSPECIFIED, pcm, count * 2);
    return count;
}

/*
 * The stream's next piece from the DMA, or the DMA's completion once all of it is in and the decoder wants more: not
 * before the buffer's frames are out, as 3.x takes the end of a song's last buffer for the end of the song.
 */
static bool amc1_feed(S5L8900AMCState *s)
{
    uint32_t at = s->regs[AMC1_DMA_AT / 4];
    uint32_t end = s->regs[AMC1_DMA_SRC / 4] + MIN(s->regs[AMC1_DMA_WORDS / 4], 0x10000) * 4;
    if (!s->dma_active) return false;
    if (at >= end) {
        s->dma_active = false;
        s->dma_done = true;
        return false;
    }
    unsigned bytes = MIN(MIN(end - at, AMC1_DMA_PIECE), sizeof(s->fifo) - s->fifo_len);
    if (at >= 0x08000000 && at < 0x10000000 && bytes <= 0x10000000 - at &&
        !address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, s->fifo + s->fifo_len, bytes)) {
        s->fifo_len += bytes;
    }
    s->regs[AMC1_DMA_AT / 4] = at + bytes;
    return true;
}

/* Gives one frame, and no more until the driver has seen it. */
static void amc1_pump(S5L8900AMCState *s)
{
    if (!s->running || !s->kicked || (s->regs[AMC1_HALT / 4] & 1)) return;
    if (s->fresh) {
        s->fresh = false;
        s->fifo_len = s->slot = 0;
        s->kind = AMC1_NONE;
        amc1_close(s);
    }
    if (s->kind == AMC1_NONE) s->kind = amc1_codec();
    AMC1Codec kind = s->kind;
    if (kind == AMC1_NONE) return;
    /* 3.x pads each buffer to a word, and after its last frame says by how many bytes (7E18 c07151f8, c0713810). */
    uint32_t params = kind == AMC1_ALAC ? AMC1_PARAMS_ALAC : AMC1_PARAMS;
    if (amc1_get(params) == AMC1_PARAMS_PAD) {
        unsigned pad = amc1_get(params + 4);
        while (s->fifo_len < pad && amc1_feed(s)) {
        }
        amc1_drop(s, MIN(pad, s->fifo_len));
        amc1_put(params, 0);
    }
    uint32_t out = kind == AMC1_ALAC ? AMC1_OUT_ALAC : kind == AMC1_HEAAC ? AMC1_OUT_HEAAC : AMC1_OUT;
    uint32_t slot = kind == AMC1_ALAC ? 0 : s->slot;
    if (!(s->pending & AMC1_FRAME) && amc1_get(out + 8 + slot * 2)) {
        if (!s->codec && (s->fifo_len || amc1_feed(s))) {
            s->codec = amc1_open(s, kind);
            s->probe = kind == AMC1_MP3 ? NULL : amc1_open(s, kind);
            s->frame = av_frame_alloc();
        }
        unsigned length = 0;
        if (s->codec && s->frame && (s->probe || kind == AMC1_MP3)) {
            while (!(length = amc1_frame_length(s, kind)) && amc1_feed(s)) {
            }
        }
        if (length) {
            unsigned capacity = kind == AMC1_ALAC ? AMC1_PCM_SAMPLES_ALAC :
                                kind == AMC1_HEAAC ? AMC1_PCM_SAMPLES_HEAAC :
                                kind == AMC1_MP3 ? AMC1_PCM_SAMPLES_MP3 : AMC1_PCM_SAMPLES_AAC;
            uint32_t at = kind == AMC1_ALAC ? AMC1_PCM_ALAC :
                          kind == AMC1_HEAAC ? AMC1_PCM_ALAC + slot * capacity * 2 :
                          AMC1_OUT + amc1_get(out + 0x10 + slot * 2) * 2;
            unsigned count = amc1_decode(s, s->codec, length) ? amc1_store(s, at, capacity) : 0;
            if (!count) {       /* a bad frame is a silent one: the driver counts them to know the end */
                count = kind == AMC1_MP3 ? 2048 : capacity;
                address_space_set(&address_space_memory, AMC1_APERTURE + at, 0, count * 2, MEMTXATTRS_UNSPECIFIED);
            }
            amc1_drop(s, length);
            amc1_put(out + (kind == AMC1_ALAC ? 0xa : 0xc) + slot * 2, count);
            amc1_put(out + 8 + slot * 2, 0);
            trace_s5l8900_amc_frame(kind, length, count, slot);
            s->slot ^= 1;
            s->pending |= AMC1_FRAME;
        }
    }
    amc1_update_irq(s);
}
#else
static void amc1_close(S5L8900AMCState *s) {}
static void amc1_pump(S5L8900AMCState *s) {}
#endif

static void amc1_timer(void *opaque)
{
    amc1_pump(opaque);
}

static void amc1_wake(S5L8900AMCState *s)
{
    if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AMC1_DELAY_NS);
    }
}

static uint64_t amc1_read(void *opaque, hwaddr addr, unsigned size)
{
    S5L8900AMCState *s = opaque;
    switch (addr) {
    case AMC1_STATUS: return amc1_status(s);
    case AMC1_PENDING: return amc1_status(s) & s->mask;
    case AMC1_DMA_DONE: return s->dma_done;
    default: return s->regs[addr / 4];
    }
}

static void amc1_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    S5L8900AMCState *s = opaque;
    s->regs[addr / 4] = value;
    trace_s5l8900_amc_write(addr, value);
    switch (addr) {
    case AMC1_KICK:
        s->kicked = true;
        amc1_wake(s);
        break;
    case AMC1_RUN:
        if (value && !s->running) amc1_start(s);
        if (!value) {
            s->running = s->dma_active = s->dma_done = false;
            s->pending = 0;
        }
        break;
    case AMC1_HALT:
        amc1_wake(s);
        break;
    case AMC1_CONTEXT:
        s->fresh = false;       /* the same stream goes on, in the buffer after the last one: the player counts them */
        break;
    case AMC1_INT_CLEAR:
        s->pending &= ~value;
        amc1_wake(s);
        break;
    case AMC1_INT_ENABLE:
        s->mask |= value;
        break;
    case AMC1_INT_DISABLE:
        s->mask &= ~value;
        break;
    case AMC1_DMA_GO:
        s->dma_active = value & 1;
        s->regs[AMC1_DMA_AT / 4] = s->regs[AMC1_DMA_SRC / 4];
        amc1_wake(s);
        break;
    case AMC1_DMA_DONE:
        if (value & 1) s->dma_done = false;
        break;
    }
    amc1_update_irq(s);
}

static const MemoryRegionOps amc1_ops = {
    .read = amc1_read, .write = amc1_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static void amc1_reset(DeviceState *dev)
{
    S5L8900AMCState *s = S5L8900_AMC(dev);
    memset(s->regs, 0, sizeof(s->regs));
    s->pending = s->mask = s->slot = s->kind = s->fifo_len = 0;
    s->running = s->kicked = s->fresh = s->dma_active = s->dma_done = false;
    timer_del(s->timer);
    amc1_close(s);
    amc1_update_irq(s);
}

static void amc1_init(Object *obj)
{
    S5L8900AMCState *s = S5L8900_AMC(obj);
    memory_region_init_io(&s->iomem, obj, &amc1_ops, s, "s5l8900-amc", sizeof(s->regs));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, amc1_timer, s);
}

static void amc1_finalize(Object *obj)
{
    S5L8900AMCState *s = S5L8900_AMC(obj);
    timer_free(s->timer);
    amc1_close(s);
}

static int amc1_post_load(void *opaque, int version_id)
{
    S5L8900AMCState *s = opaque;
    if (s->fifo_len > sizeof(s->fifo) || s->slot > 1 || s->kind > AMC1_HEAAC) return -EINVAL;
    amc1_close(s);      /* reopened at the next frame, which starts from silence */
    amc1_update_irq(s);
    return 0;
}

static const VMStateDescription amc1_vmstate = {
    .name = TYPE_S5L8900_AMC,
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = amc1_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, S5L8900AMCState),
        VMSTATE_UINT32_ARRAY(regs, S5L8900AMCState, 0x3000 / 4),
        VMSTATE_UINT32(pending, S5L8900AMCState),
        VMSTATE_UINT32(mask, S5L8900AMCState),
        VMSTATE_BOOL(running, S5L8900AMCState),
        VMSTATE_BOOL(kicked, S5L8900AMCState),
        VMSTATE_BOOL(fresh, S5L8900AMCState),
        VMSTATE_BOOL(dma_active, S5L8900AMCState),
        VMSTATE_BOOL(dma_done, S5L8900AMCState),
        VMSTATE_UINT32(slot, S5L8900AMCState),
        VMSTATE_UINT32_V(kind, S5L8900AMCState, 2),
        VMSTATE_UINT32(fifo_len, S5L8900AMCState),
        VMSTATE_UINT8_ARRAY(fifo, S5L8900AMCState, AMC1_FRAME_MAX_ALAC + 0x40000),
        VMSTATE_END_OF_LIST()
    },
};

static void amc1_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &amc1_vmstate;
    device_class_set_legacy_reset(dc, amc1_reset);
}

static const TypeInfo amc1_type = {
    .name = TYPE_S5L8900_AMC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8900AMCState),
    .instance_init = amc1_init,
    .instance_finalize = amc1_finalize,
    .class_init = amc1_class_init,
};

static void amc1_register(void)
{
    type_register_static(&amc1_type);
}
type_init(amc1_register)
