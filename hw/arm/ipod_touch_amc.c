/*
 * AMC -- the S5L8720's audio media codec ("amc,s5l8720x").
 *
 * amc-mode=decode enables HLE of the 7E18 AAC/HE-AAC/MP3/ALAC programs, with linked DMA,
 * bounded decoding, real PCM output and completion ownership. See
 * docs/research/ipod-media.md for validation and the remaining limitations.
 * The register-only bring-up history below describes the original stubs.
 *
 * Device tree: /device-tree/arm-io/amc,
 *     reg = <0x00500000 0x00003000  0x1a000000 0x00030000>, interrupts = <0x12>.
 * arm-io's ranges translate those to 0x38500000 (registers, 12 KB) and
 * 0x22000000 (a 192 KB buffer window, which the machine already backs with
 * RAM). Driven by AppleAMC_r2, which owns the IOAudio2 output transformer
 * streams -- i.e. it is on the path of *every* sound the system plays.
 *
 * Why this exists: the register window was not mapped at all. The first access
 * from the driver therefore hit unassigned memory, which QEMU reports as
 * MEMTX_DECODE_ERROR and the ARM core turns into an external data abort -- a
 * kernel-mode abort, so XNU panics and the guest stops dead the moment any
 * sound is played. Even with the window merely present and reading zero the
 * driver still never returns: AppleAMC_r2 waits for its work to finish with an
 * unbounded
 *
 *     do { IOSleep(0); status = read(AMC + 0xa98); }
 *     while ((status & this->pending_mask) == 0);
 *
 * (VA 0xc060c6dc in the 3.1.3 kernelcache; the same shape appears four more
 * times in the driver's self test). There is no timeout and no bail-out, and it
 * runs on the thread that started playback.
 *
 * Historical register-only path (still the default): it is a plain register file plus one
 * piece of behavior -- an interrupt source reports itself pending as soon as
 * the driver enables it. That is what lets the wait above complete and the
 * driver unwind normally. No audio is produced; the AMC is a hardware AAC/MP3
 * decode/encode engine with its own DE program, MMU and linked-list DMA, and
 * emulating that is a much larger job. Not hanging is the point here.
 *
 * IT_AMC_STATE=1 goes further and answers the handshake. The whole AMC stack
 * starts lazily on the first sound -- a boot with no sound played produces zero
 * AMC accesses -- and what it then runs is the driver's SELF TEST, not a stream.
 * (The kick at 0x984 has lr = 0xc060c6d4, inside the self-test routine, and the
 * 0x938-0x97c descriptor is byte-identical on every cycle and holds no buffer
 * addresses.) Measured against a real sound, Clock > Timer > When Timer Ends >
 * tap a sound, the driver:
 *
 *   - starts engines in banks 0x000 and 0x180 (command 4 -> state 7, 0x10, 0x60)
 *   - fills the descriptor, writes the command at 0x99c, kicks 0x984 then 0x988
 *   - takes the completion interrupt, reads 0xa98/0xb18, acknowledges bit 2 at
 *     0xc48, and tears the job down again
 *   - does that four times, then settles into an IOAudio2 workloop tick writing
 *     the 4-bit selector at 0x1000 (a symptom, not the blocker: ~14.5k writes on
 *     the real arm1176, versus ~870k under -cpu max, which NOPs WFI)
 *
 * and brings the I2S controller up (`enable <- 1`) for the first time, then
 * halts TX. Nothing plays, and the guest's own kernel log says why -- read it
 * with imgtools/klog.py, since -serial only ever carries iBoot:
 *
 *     Assertion failed in ".../AppleAMCDriver_r2.cpp" at line 934   (x4)
 *                                                        line 1095  (x4)
 *                                                        line 1751  (x4)
 *                                                        line 2678  (x4)
 *     AppleEmbeddedAudioDevice: could not start DMA: device is not ready
 *
 * Line 934 is `sp[0x54] == halfword[[this+0x48c]+4] << 1` (935 repeats it for
 * sp[0x58]), and its failure path returns 0xe00002bc (kIOReturnError). The
 * embedded-audio layer then refuses to start DMA, which is precisely why no
 * PL080 channel is ever pointed at the I2S TX FIFO at 0x3ca00010 and no PCM is
 * ever produced.
 *
 * DO NOT try to satisfy that by making a register report a count. That plan was
 * pursued and disproven three ways:
 *
 *   1. The virtual call at [vtable+0x41c] (0xc060c788) that fills the compared
 *      counts reads no AMC register at all -- a full trace of a cycle shows the
 *      last reads before the assert are one R 0a98 and one R 0b18. The position
 *      registers at 0xa44 + n*0x14 are not the input to this assertion.
 *   2. The expected count is ZERO. this = 0xc0ac6800 (cross-checked:
 *      [this+0x40c] = 4, the bit-2 mask the driver acks), [this+0x48c] =
 *      0xea744000, and all 16 bytes there read zero on every one of the four
 *      cycles. Advancing a position register moves AWAY from the expected value.
 *   3. Neither compared slot comes from hardware. 0xc060c788 resolves to
 *      0xc06089d8, which is small enough to read exhaustively, and in BOTH of
 *      its branches it stores the same thing into both slots:
 *      sp[0x54] = sp[0x58] = table[[this+0x7c]], a constant out of the driver's
 *      own __DATA (table at 0xc0626ebc, index 1 here, so 0x1000). The engine
 *      contributes nothing to the left-hand side of either assertion.
 *      (An earlier note here claimed these slots held stale kernel pointers the
 *      results call never wrote. That was wrong -- the values read off the stack
 *      were a later cycle's overwrite, not the value at the assert.)
 *
 * The real contract is MEMORY-SIDE. The engine is expected to write its results
 * into memory it already owns -- see AMC_RESULT_OFFSET in the header: the block
 * at [this+0x48c] is a mapping of physical 0x22028000, a fixed offset inside the
 * buffer aperture, which is why no register ever carries its address. This model
 * wrote nothing anywhere, and that block staying all-zero is the first failure.
 * Line 934 is only where the driver notices.
 *
 * Build from this: the guest does stage real data. The 0x22000000 aperture holds
 * 37672 non-zero bytes -- four 8 KB blocks at +0x10000/+0x14000/+0x18000/
 * +0x1c000 plus ~18 KB over +0x25400..+0x2d500 -- the engine's program and
 * working buffers. (Those +0x10000 offsets match the position accessor's other
 * two out-fields, which resolve to [table+4]+0x10000 and [table+8]+0x10000 on
 * AMC 2.0.) And the consumer at 0xc060e36c is a ring-buffer PCM copy: it takes
 * the 0xa44 position, computes a source address into the aperture, and copies
 * word pairs with an 8/0x10 stride (stereo deinterleave). So a model that
 * genuinely moves bytes and writes a real result block can be honest, where
 * satisfying a comparison would only buy silence.
 *
 * One more correction: the 106 reads of 0xa44 before the kick are NOT a spin.
 * They are a bounded loop (0xc0613344-0xc0613378) over 106 items, the count
 * coming from a call to 0xc0612df4, one read per item, building a scatter list.
 *
 * Two traps that cost real time here: AppleAMC_r2 is ARM (A32), not Thumb --
 * Thumb-decoding these VAs yields plausible nonsense. And the kernelcache in
 * ~/Developer/ipod2g-re is NOT the one that boots (4.5% byte match over this
 * address range; its AppleAMC_r2 is at 0xc02ac000, not 0xc060c000), so every
 * runtime VA must be read out of guest RAM via QMP pmemsave, VA - 0xB8000000.
 */

#include "hw/arm/ipod_touch_amc.h"
#include "hw/arm/ipod_touch_guard.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "system/address-spaces.h"
#include "qemu/error-report.h"
#include "cpu.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "migration/qemu-file.h"
#include "trace.h"
#include "hw/trace-printf.h"
/* The engine's own memory, the aperture: AMC 2.1's DMA reads only this. */
static bool amc_local(IPodTouchAMCState *s, uint32_t addr, size_t size)
{
    uint32_t limit = s->rev21 ? AMC_APERTURE_21 : AMC_BUF_SIZE;
    return addr < limit && size <= limit - addr;
}

static bool amc_dram(IPodTouchAMCState *s, uint32_t addr, size_t size)
{
    return addr >= s->dram_base && addr - s->dram_base < s->dram_size &&
           size <= s->dram_size - (addr - s->dram_base);
}

/*
 * A DMA address: bits 1:0 of a descriptor pointer tag its space,
 * 1 = system memory, 2 = engine-local (7B500 c06e99f8). Returns the physical
 * address, or -1 when it is not inside that space.
 */
static hwaddr amc_dma_addr(IPodTouchAMCState *s, bool local, uint32_t addr,
                           size_t size)
{
    if (local) {
        uint32_t at = s->rev21 ? addr : (addr + AMC_WINDOW1_20) % AMC_BUF_SIZE;
        return amc_local(s, addr, size) && amc_local(s, at, size) ? s->buf_base + at : -1;
    }
    return amc_dram(s, addr, size) ? addr : -1;
}

#ifdef IT_HAVE_AVCODEC
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#endif

#define AMC_REG(off) (s->regs[(off) / 4])

static bool amc_trace(void)
{
    return trace_event_get_state_backends(TRACE_IPOD_TOUCH_AMC_LOG);
}

#define AMCT(fmt, ...) do { if (amc_trace()) { \
    TRACE_PRINTF(trace_ipod_touch_amc_log, "[AMC] " fmt, ##__VA_ARGS__); } } while (0)

#ifdef IT_HAVE_AVCODEC
/* ponytail: HLE of the 7E18 AAC-LC/HE-AAC, MP3 and ALAC decoder programs, and of any
 * other program whose stream parameters are AAC's (amc_aac_rate). Other DE programs
 * need their buffer/parameter contract mapped before use. */
typedef enum AMCProgram {
    AMC_UNKNOWN = -1, AMC_MP3, AMC_AAC, AMC_HEAAC, AMC_ALAC,
} AMCProgram;

#define AMC_REPLAY_MAX_BYTES (64u * 1024 * 1024)
#define AMC_REPLAY_MAX_PACKETS 65536u
#define AMC_REPLAY_MAX_FRAMES 262144u

typedef struct AMCReplayPacket {
    GBytes *bytes;
    unsigned frames;
} AMCReplayPacket;

static void amc_replay_packet_free(void *opaque)
{
    AMCReplayPacket *packet = opaque;
    g_bytes_unref(packet->bytes);
    g_free(packet);
}

typedef struct AMCDecoder {
    AVCodecContext *codec;
    AVFrame *frame;
    bool input_pending;
    bool dma_pending;
    bool failed;
    bool error_reported;
    GByteArray *pcm;
    GQueue output_sizes;
    size_t cursor;
    unsigned slot;
    unsigned rate;
    unsigned channels;
    unsigned capacity;
    unsigned buffers;
    enum AVCodecID codec_id;
    uint8_t extra[64];
    unsigned extra_size;
    GPtrArray *history;
    size_t history_bytes;
    unsigned history_frames;
    bool history_overflow;
} AMCDecoder;

static void amc_replay_forget(AMCDecoder *d)
{
    g_clear_pointer(&d->history, g_ptr_array_unref);
    d->history_bytes = 0;
    d->history_frames = 0;
}

/* A stream that exceeds the replay budget keeps playing, but cannot be saved
 * faithfully until AMC_JOB_CMD starts a new stream. Never retain a partial
 * history and silently restore an approximation of codec overlap/reservoir. */
static void amc_replay_record(AMCDecoder *d, const uint8_t *data, size_t length)
{
    if (d->history_overflow) return;
    if (length > AMC_REPLAY_MAX_BYTES - d->history_bytes ||
        (d->history && d->history->len == AMC_REPLAY_MAX_PACKETS)) {
        d->history_overflow = true;
        amc_replay_forget(d);
        return;
    }
    if (!d->history) d->history = g_ptr_array_new_with_free_func(amc_replay_packet_free);
    AMCReplayPacket *packet = g_new0(AMCReplayPacket, 1);
    packet->bytes = g_bytes_new(data, length);
    g_ptr_array_add(d->history, packet);
    d->history_bytes += length;
}

static void amc_replay_received(AMCDecoder *d)
{
    if (d->history_overflow || !d->history || !d->history->len) return;
    if (d->history_frames == AMC_REPLAY_MAX_FRAMES) {
        d->history_overflow = true;
        amc_replay_forget(d);
        return;
    }
    AMCReplayPacket *packet = g_ptr_array_index(d->history, d->history->len - 1);
    packet->frames++;
    d->history_frames++;
}

static AMCProgram amc_program(IPodTouchAMCState *s)
{
    /* 0x938 + 4 * n are the DE's 18 memory windows (AppleAMC-176 c07fc244
     * packs each: bit 31 valid, bits 28:18 an aperture page, 17:9 and 8:0
     * the program's pages). The driver loads them with a program, so they
     * place a program, not name a codec, and they move between builds: iOS
     * 6's AAC decoder has its own (0x940 = 0x83007020). These are 7E18's
     * programs, whose output contracts differ (amc_output_capacity).
     * Initialization runs before the stream's parameter block is populated,
     * so any other layout is AMC_UNKNOWN: it takes AAC's contract, and its
     * stream decodes only if its parameter block is AAC's (amc_aac_rate). */
    if (AMC_REG(0x940) == 0x84007e00 && AMC_REG(0x944) == 0xa000ac40 &&
        AMC_REG(0x960) == 0xc6008000 && AMC_REG(0x964) == 0x84fc8241 &&
        AMC_REG(0x968) == 0xc600c043 && AMC_REG(0x96c) == 0x8464e464 &&
        AMC_REG(0x970) == 0xbf212e73 && AMC_REG(0x974) == 0xc013f7fb) {
        return AMC_HEAAC;
    }
    if (AMC_REG(0x968) != 0xc013f7fb) {
        return AMC_UNKNOWN;
    }
    if (AMC_REG(0x940) == 0x84006e00 && AMC_REG(0x960) == 0xc600b800 &&
        AMC_REG(0x964) == 0x848cba5d) {
        return AMC_AAC;
    }
    if (AMC_REG(0x940) == 0x84004600 && AMC_REG(0x960) == 0xc6005c00 &&
        AMC_REG(0x964) == 0x8544602f) {
        return AMC_MP3;
    }
    if (AMC_REG(0x940) == 0x84007e00 && AMC_REG(0x944) == 0x85808240 &&
        AMC_REG(0x960) == 0xc6008800 && AMC_REG(0x964) == 0x84d49848) {
        return AMC_ALAC;
    }
    return AMC_UNKNOWN;
}

/*
 * The sample rate in an AAC decoder's parameter block (block + AMC_PARAMS), as
 * an index into amc_rates, or -1 if it is not an AAC block. Its first halfword
 * says which fields follow. 7E18's AAC-LC program takes a rate index at +6
 * (fields 7); its HE-AAC program and iOS 6's AAC program take the rate in Hz
 * across +4/+6 with +8/+10 zero (fields 0x1f; n90ap-10B329's ringtone:
 * 1f00 0000 0000 44ac 0000 0000). ALAC's block has the same fields, but its
 * +4 is a sample depth, which no rate starts with.
 */
static const unsigned amc_rates[] = { 96000, 88200, 64000, 48000, 44100,
    32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };

static int amc_aac_rate(const uint8_t *config)
{
    unsigned rate = ((uint32_t)lduw_le_p(config + 4) << 16) | lduw_le_p(config + 6);

    if (lduw_le_p(config) == 7) {
        return lduw_le_p(config + 6) < ARRAY_SIZE(amc_rates) ? lduw_le_p(config + 6) : -1;
    }
    if (lduw_le_p(config) != 0x1f || lduw_le_p(config + 8) || lduw_le_p(config + 10)) {
        return -1;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(amc_rates); i++) {
        if (amc_rates[i] == rate) {
            return i;
        }
    }
    return -1;
}

static unsigned amc_output_capacity(AMCProgram codec)
{
    switch (codec) {
    case AMC_UNKNOWN:
    case AMC_AAC: return 4096;
    case AMC_HEAAC: return 8192;
    case AMC_MP3: return 4608;
    case AMC_ALAC: return 16384;
    default: return 0;
    }
}

static void amc_decoder_close(IPodTouchAMCState *s)
{
    AMCDecoder *d = s->decoder;
    if (d) {
        avcodec_free_context(&d->codec);
        av_frame_free(&d->frame);
        g_byte_array_unref(d->pcm);
        g_queue_clear(&d->output_sizes);
        amc_replay_forget(d);
        g_free(d);
        s->decoder = NULL;
    }
}

static void amc_decode_fail(IPodTouchAMCState *s)
{
    AMCDecoder *d = s->decoder;
    if (!d) {
        AMCProgram program = amc_program(s);
        d = g_new0(AMCDecoder, 1);
        d->pcm = g_byte_array_new();
        d->capacity = amc_output_capacity(program);
        d->buffers = program == AMC_ALAC ? 1 : 2;
        s->decoder = d;
    }
    d->failed = true;
    amc_replay_forget(d);
    d->input_pending = false;
    d->dma_pending = d->capacity != 0;
    avcodec_free_context(&d->codec);
    av_frame_free(&d->frame);
    /* Output reports failure once the guest releases a buffer. As with a
     * successful input, queued output must precede end-of-input completion.
     * An unknown program has no output buffer through which to report it. */
    AMC_REG(0x100) = 0;
    if (!d->capacity) s->pending |= s->dma_done;
}

static bool amc_decode_dma(IPodTouchAMCState *s, uint32_t head)
{
    AMCDecoder *d = s->decoder;
    AVPacket *packet = NULL;
    g_autoptr(GByteArray) input = g_byte_array_new();
    bool ok = false;

    /* Bank 4 linked DMA: next, control (byte count in high half), source.
     * Bound both descriptor walking and total input before touching memory. */
    for (unsigned links = 0; head; links++) {
        uint32_t words[3];
        hwaddr link = amc_dma_addr(s, (head & 3) == 2, head & ~3u, sizeof(words));
        if (links == 64 || link == -1 ||
            address_space_read(&address_space_memory, link,
                MEMTXATTRS_UNSPECIFIED, words, sizeof(words))) {
            return false;
        }
        uint32_t next = le32_to_cpu(words[0]);
        uint32_t control = le32_to_cpu(words[1]);
        uint32_t src = le32_to_cpu(words[2]);
        size_t size = control >> 16;
        AMCT("DMA link %08x: control %08x src %08x", head, control, src);
        /* The input itself: AMC 2.1 sources are engine-local, 2.0's DRAM. */
        hwaddr from = amc_dma_addr(s, s->rev21, src, size);
        if (!size || from == -1 || input->len + size > 1024 * 1024) {
            return false;
        }
        unsigned offset = input->len;
        g_byte_array_set_size(input, offset + size);
        if (address_space_read(&address_space_memory, from,
            MEMTXATTRS_UNSPECIFIED, input->data + offset, size)) {
            return false;
        }
        head = next;
    }
    if (!input->len) {
        return false;
    }
    if (!d) {
        AMCProgram program = amc_program(s);
        enum AVCodecID codec_id = program == AMC_MP3 ? AV_CODEC_ID_MP3 :
            program == AMC_ALAC ? AV_CODEC_ID_ALAC : AV_CODEC_ID_AAC;
        const AVCodec *codec = avcodec_find_decoder(codec_id);
        d = g_new0(AMCDecoder, 1);
        s->decoder = d;
        d->pcm = g_byte_array_new();
        d->codec = avcodec_alloc_context3(codec);
        d->frame = av_frame_alloc();
        if (!codec || !d->codec || !d->frame) {
            goto done;
        }
        uint8_t config[12];
        if (address_space_read(&address_space_memory, s->buf_base + s->result_offset + AMC_PARAMS,
            MEMTXATTRS_UNSPECIFIED, config, sizeof(config))) {
            goto done;
        }
        d->capacity = amc_output_capacity(program);
        /* ALAC aliases both client buffers to one hardware output region
         * (7E18 GetOutputBuffers, c0608a34); a second region would overwrite
         * the parameter block (block + AMC_PARAMS). */
        d->buffers = program == AMC_ALAC ? 1 : 2;
        if (codec_id == AV_CODEC_ID_AAC) {
            /* Ignoring SBR/PS outside the selected DE program is expected.
             * Keep library diagnostics in the trace; returned decode errors
             * still go through our guest-visible failure path. */
            d->codec->log_level_offset = amc_trace() ? 0 : AV_LOG_DEBUG - AV_LOG_ERROR;
            int index = amc_aac_rate(config);
            unsigned frequency = index;
            /* Each of 7E18's AAC programs takes one form of the block. */
            if (index < 0 || (program == AMC_AAC && lduw_le_p(config) != 7) ||
                (program == AMC_HEAAC && lduw_le_p(config) != 0x1f)) {
                goto done;
            }
            /* The HE-AAC program's rate is the core's; SBR doubles it. The
             * raw FIL elements carry SBR side data. Any other program has
             * AAC-LC's output contract, so it gets the core alone. */
            /* bounded: amc_aac_rate returns -1 (refused above) or an amc_rates index */
            d->rate = amc_rates[frequency] * (program == AMC_HEAAC ? 2 : 1);
            unsigned config_size = program == AMC_HEAAC ? 7 : 5;
            d->codec->extradata = av_mallocz(config_size + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!d->codec->extradata) {
                goto done;
            }
            d->codec->extradata_size = config_size;
            d->codec->extradata[0] = (2 << 3) | (frequency >> 1);
            /* libavcodec promotes CPE streams to stereo from their syntax.
             * Starting with stereo gives mono a spurious silent channel. */
            d->codec->extradata[1] = (frequency << 7) | (1 << 3);
            if (program == AMC_HEAAC) {
                unsigned output_frequency;
                for (output_frequency = 0; output_frequency < ARRAY_SIZE(amc_rates);
                     output_frequency++) {
                    if (amc_rates[output_frequency] == d->rate) {
                        break;
                    }
                }
                if (output_frequency == ARRAY_SIZE(amc_rates)) {
                    goto done;
                }
                /* 7E18 negotiates the core channel count even for HE-AAC v2
                 * (mono in the captured PS stream). Explicit SBR on / PS off
                 * keeps the PCM layout consistent with that guest format;
                 * implicit PS instead played interleaved stereo as mono.
                 * Sync extension: 2b7, AOT 5, SBR=1, rate, 548, PS=0. */
                uint64_t extension = (UINT64_C(0x2b7) << 29) |
                    (UINT64_C(5) << 24) | (UINT64_C(1) << 23) |
                    ((uint64_t)output_frequency << 19) | (UINT64_C(0x548) << 8);
                for (unsigned i = 0; i < 5; i++) {
                    d->codec->extradata[2 + i] = extension >> (32 - 8 * i);
                }
            } else {
                /* AudioQueue can select the LC program for an HE stream.
                 * That program decodes only the core; implicit SBR/PS would
                 * change its negotiated rate and output-buffer contract.
                 * Sync extension: 2b7, AOT 5, SBR=0. */
                d->codec->extradata[2] = 0x56;
                d->codec->extradata[3] = 0xe5;
                d->codec->extradata[4] = 0;
            }
        } else if (codec_id == AV_CODEC_ID_ALAC) {
            unsigned element = input->data[0] >> 5;
            unsigned depth = lduw_le_p(config + 4);
            if (lduw_le_p(config) != 0x1f || element > 1 ||
                lduw_le_p(config + 6) > 255 || lduw_le_p(config + 8) > 31 ||
                lduw_le_p(config + 10) > 255 ||
                (depth != 16 && depth != 20 && depth != 24 && depth != 32)) {
                goto done;
            }
            /* The DE parameters carry depth and Rice coding settings. ALAC's
             * first element identifies mono/stereo. Its rate is irrelevant to
             * decompression and absent from this hardware interface: 1 below
             * is only the positive metadata value required by libavcodec.
             * I2S's independent codec clock determines playback speed. */
            d->codec->extradata = av_mallocz(36 + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!d->codec->extradata) {
                goto done;
            }
            uint8_t *cookie = d->codec->extradata;
            d->codec->extradata_size = 36;
            stl_be_p(cookie, 36);
            memcpy(cookie + 4, "alac", 4);
            stl_be_p(cookie + 12, 4096);
            cookie[17] = depth;
            cookie[18] = lduw_le_p(config + 6);
            cookie[19] = lduw_le_p(config + 10);
            cookie[20] = lduw_le_p(config + 8);
            cookie[21] = element + 1;
            stl_be_p(cookie + 32, 1);
        } else {
            if (lduw_le_p(config) != 1) {
                goto done;
            }
        }
        if (avcodec_open2(d->codec, codec, NULL) < 0) {
            goto done;
        }
        d->codec_id = codec_id;
        d->extra_size = d->codec->extradata_size;
        assert(d->extra_size <= sizeof(d->extra));
        if (d->extra_size) memcpy(d->extra, d->codec->extradata, d->extra_size);
    }
    packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, input->len) < 0) {
        goto done;
    }
    memcpy(packet->data, input->data, input->len);
    if (avcodec_send_packet(d->codec, packet) < 0) {
        goto done;
    }
    amc_replay_record(d, input->data, input->len);
    d->input_pending = true;
    ok = true;
    AMCT("decode DMA consumed %u bytes", input->len);
done:
    av_packet_free(&packet);
    return ok;
}

static void amc_decode_drain(IPodTouchAMCState *s)
{
    AMCDecoder *d = s->decoder;
    if (!d || !d->input_pending) {
        return;
    }
    if (d->cursor) {
        g_byte_array_remove_range(d->pcm, 0, d->cursor);
        d->cursor = 0;
    }
    AVFrame *frame = d->frame;
    int err = 0;
    while (d->pcm->len < 65536 &&
           (err = avcodec_receive_frame(d->codec, frame)) == 0) {
        amc_replay_received(d);
        unsigned channels = frame->ch_layout.nb_channels;
        if ((frame->format != AV_SAMPLE_FMT_FLTP &&
             frame->format != AV_SAMPLE_FMT_S16P &&
             frame->format != AV_SAMPLE_FMT_S32P) ||
            (channels != 1 && channels != 2) ||
            (d->rate && frame->sample_rate != d->rate) ||
            (d->channels && channels != d->channels) ||
            frame->nb_samples <= 0 || frame->nb_samples > 4096 ||
            frame->nb_samples * channels * 2 > d->capacity) {
            err = AVERROR_INVALIDDATA;
            break;
        }
        unsigned offset = d->pcm->len;
        d->channels = channels;
        d->rate = frame->sample_rate;
        g_byte_array_set_size(d->pcm, offset + frame->nb_samples * channels * 2);
        for (int i = 0; i < frame->nb_samples; i++) {
            for (unsigned ch = 0; ch < channels; ch++) {
                int sample;
                if (frame->format == AV_SAMPLE_FMT_S16P) {
                    sample = ((const int16_t *)frame->extended_data[ch])[i];
                } else if (frame->format == AV_SAMPLE_FMT_S32P) {
                    sample = ((const int32_t *)frame->extended_data[ch])[i] >> 16;
                } else {
                    float value = ((const float *)frame->extended_data[ch])[i];
                    sample = isfinite(value) ? lrintf(
                        MAX(-1.0f, MIN(value, 32767.0f / 32768.0f)) * 32768) : 0;
                }
                stw_le_p(d->pcm->data + offset + (i * channels + ch) * 2, sample);
            }
        }
        g_queue_push_tail(&d->output_sizes,
            GUINT_TO_POINTER(frame->nb_samples * channels * 2));
        av_frame_unref(frame);
    }
    if (err == AVERROR(EAGAIN)) {
        d->input_pending = false;
    } else if (err < 0) {
        warn_report("AMC: invalid compressed frame (%d)", err);
        amc_decode_fail(s);
    }
}

/* Engine 0's oldest transfer job moves the frame just published. */
static void amc_xfer_run(IPodTouchAMCState *s)
{
    uint32_t n = s->xfer[0], from = s->xfer[1], to = s->xfer[2];
    hwaddr dram = s->rev21 ? -1 : amc_dma_addr(s, false, to, n);
    g_autofree uint8_t *pcm = g_malloc(MAX(n, 1));
    address_space_read(&address_space_memory, s->buf_base + from,
                       MEMTXATTRS_UNSPECIFIED, pcm, n);
    if (!s->rev21) {
        if (dram != -1) {
            address_space_write(&address_space_memory, dram, MEMTXATTRS_UNSPECIFIED, pcm, n);
        }
    } else if (to == AMC_PORT_LOCAL_21) {
        n = MIN(n, AMC_PORT_BYTES - s->port_len);
        memcpy(s->port + s->port_len, pcm, n);
        s->port_len += n;
        if (s->port_kick) {
            s->port_kick(s->port_opaque);
        }
    } else {
        address_space_write(&address_space_memory, s->buf_base + to,
                            MEMTXATTRS_UNSPECIFIED, pcm, n);
    }
    AMCT("engine 0: %u bytes %05x -> %05x", n, from, to);
    memmove(s->xfer, s->xfer + 3, sizeof(s->xfer) - 3 * sizeof(s->xfer[0]));
    s->xfers--;
}

static void amc_decode_publish(IPodTouchAMCState *s)
{
    AMCDecoder *d = s->decoder;
    uint8_t header[0x12];
    const hwaddr base = s->buf_base + s->result_offset;
    bool failed = d && d->failed && g_queue_is_empty(&d->output_sizes);
    unsigned bytes = failed ? d->capacity :
        d ? GPOINTER_TO_UINT(g_queue_peek_head(&d->output_sizes)) : 0;
    if (!bytes || d->error_reported || (!failed && d->pcm->len - d->cursor < bytes) ||
        address_space_read(&address_space_memory, base, MEMTXATTRS_UNSPECIFIED,
                           header, sizeof(header))) {
        return;
    }
    /* These are alternating buffers of interleaved S16 samples, not L/R
     * planes. The completion handler advances one buffer per interrupt.
     * AMC 2.1's driver from 3.2 on collects every frame with an engine 0
     * transfer job (amc_engine0), and enables engine 0's completion to do
     * so, so there a frame waits for a job and goes to its slot. The job
     * moves a whole slot, and its size is the driver's: 8 KiB for iOS 6's
     * AAC program (n90ap-10B329), whose samples are 32 bits (below); the
     * slot's sample count gives the frame's length. 3.1's (n88ap-7E18: sources
     * 0x101004) enables the DE's completion and not engine 0's, and takes
     * each frame from its slot on that completion, as AMC 2.0's does; 6.1.3
     * enables 0x111000. So a frame goes by job unless the driver enabled
     * the DE's completion and not engine 0's. On AMC 2.0 8C148 enables
     * 0x45000 and collects by job, 7E18 0x1004 and doesn't. */
    bool jobs = s->rev21 ? (s->int_mask[0] & AMC_E0_DONE) || !(s->int_mask[0] & 4) :
                           (s->int_mask[0] & AMC_E0_DONE_20) != 0;
    unsigned slot = d->slot, offset = slot * d->capacity;
    if (jobs) {
        /* A slot holds the larger of a job and the program's capacity: an S16 mono frame's job (2 KiB,
         * Voice Memos on n81ap-10B500) leaves its slots 4 KiB apart, a 32-bit stereo one's (8 KiB)
         * fills them. */
        uint32_t size = s->xfer[0], from = s->xfer[1] - (s->result_offset + 0x100);
        uint32_t stride = MAX(size, d->capacity);
        if (!s->xfers || size < bytes ||
            from % stride || from / stride >= d->buffers) {
            return;
        }
        slot = from / stride;
        offset = from;
    } else if ((s->pending & 4) || lduw_le_p(header + 0xa + slot * 4) ||
               /* 7E18's driver acknowledges a frame, then reads both slots' status, and rings AMC_ENC_GO if one is
                * free (c0609be0, c0609ffc). A frame made in between fills both: it masks the interrupt and the
                * stream is silent from then on. A driver that never rings gets its frames as before.
                * shortcut: AMC 2.0 only, drop the test for 2.1 if a 3.1 iPhone 3GS's sound stops this way. */
               (!s->rev21 && AMC_REG(AMC_ENC_GO) == AMC_GO_TAKEN)) {
        return;
    }
    if (failed) {
        uint8_t error[4];
        /* c0609b5c reads status bit 0 and this code from block + AMC_ERROR, passing it
         * to the output stream. 100 is the driver's own "no output" error
         * (c0609c58). Supply silence, never stale PCM, for that failed frame. */
        stw_le_p(error, 1);
        stw_le_p(error + 2, 100);
        address_space_write(&address_space_memory, s->buf_base + s->result_offset + AMC_ERROR,
                            MEMTXATTRS_UNSPECIFIED, error, sizeof(error));
        g_byte_array_set_size(d->pcm, bytes);
        memset(d->pcm->data, 0, bytes);
        d->cursor = 0;
    }
    /* The AAC program of 5.x and 6.x (n90ap-9B206, 10A5316k and 10B329; n88ap-10B500)
     * gives a frame 32-bit samples, 24-bit values sign-extended: its jobs' slots are
     * twice an S16 frame, and the driver plays the whole slot as 32-bit stereo. S16
     * there played as full-scale noise; at 8.24 (<< 9) the ringtone clips at its peaks,
     * at << 8 it matches a decode of the m4r. iOS 7's slots (n90ap-11D257) are an S16
     * frame's. */
    bool wide = jobs && s->xfer[0] == 2 * d->capacity;
    g_autofree uint8_t *out = wide ? g_malloc(2 * bytes) : NULL;
    for (unsigned i = 0; wide && i < bytes / 2; i++) {
        stl_le_p(out + 4 * i, (int16_t)lduw_le_p(d->pcm->data + d->cursor + 2 * i) * 256);
    }
    if (address_space_write(&address_space_memory,
        base + 0x100 + offset, MEMTXATTRS_UNSPECIFIED,
        wide ? out : d->pcm->data + d->cursor, wide ? 2 * bytes : bytes)) {
        return;
    }
    stw_le_p(header + 2, d->buffers);
    stw_le_p(header + 4, d->capacity / 2);
    stw_le_p(header + 0xa + slot * 4, 1);
    stw_le_p(header + 0xc + slot * 4, bytes / 2);
    /* Not the other slot's status: the guest clears it from its own thread when it is done with that buffer. Written
     * back as read above, a slot freed meanwhile was full again, and the driver waited for its release for good. */
    if (address_space_write(&address_space_memory, base + 2, MEMTXATTRS_UNSPECIFIED, header + 2, 4) ||
        address_space_write(&address_space_memory, base + 0xa + slot * 4, MEMTXATTRS_UNSPECIFIED,
                            header + 0xa + slot * 4, 4)) {
        return;
    }
    d->cursor += bytes;
    if (failed) {
        d->error_reported = true;
    } else {
        g_queue_pop_head(&d->output_sizes);
    }
    d->slot = (slot + 1) % d->buffers;
    if (jobs) {
        amc_xfer_run(s);
    } else {
        s->pending |= 4;
        if (AMC_REG(AMC_ENC_GO) == 1) {
            AMC_REG(AMC_ENC_GO) = AMC_GO_TAKEN;
        }
    }
    AMCT("decode output %u samples, remaining %zu", bytes / 2,
         d->pcm->len - d->cursor);
}


static bool amc_replay_restore(AMCDecoder *d)
{
    if (!d || d->failed) return true;
    if (!d->history || !d->history->len || d->history_overflow ||
        (d->codec_id != AV_CODEC_ID_AAC && d->codec_id != AV_CODEC_ID_MP3 &&
         d->codec_id != AV_CODEC_ID_ALAC)) return false;
    const AVCodec *codec = avcodec_find_decoder(d->codec_id);
    d->codec = avcodec_alloc_context3(codec);
    d->frame = av_frame_alloc();
    if (!codec || !d->codec || !d->frame) return false;
    d->codec->log_level_offset = amc_trace() ? 0 : AV_LOG_DEBUG - AV_LOG_ERROR;
    if (d->extra_size) {
        d->codec->extradata = av_mallocz(d->extra_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!d->codec->extradata) return false;
        memcpy(d->codec->extradata, d->extra, d->extra_size);
        d->codec->extradata_size = d->extra_size;
    }
    if (avcodec_open2(d->codec, codec, NULL) < 0) return false;
    AVPacket *packet = av_packet_alloc();
    bool ok = packet != NULL;
    for (unsigned i = 0; ok && i < d->history->len; i++) {
        AMCReplayPacket *saved = g_ptr_array_index(d->history, i);
        size_t length;
        const uint8_t *data = g_bytes_get_data(saved->bytes, &length);
        ok = av_new_packet(packet, length) >= 0;
        if (!ok) break;
        memcpy(packet->data, data, length);
        ok = avcodec_send_packet(d->codec, packet) >= 0;
        av_packet_unref(packet);
        for (unsigned n = 0; ok && n < saved->frames; n++) {
            ok = avcodec_receive_frame(d->codec, d->frame) == 0;
            av_frame_unref(d->frame);
        }
        /* Older packets were exhausted before the next send. The final
         * packet may still have unread frames behind the PCM queue's bound. */
        if (ok && (i + 1 < d->history->len || !d->input_pending)) {
            ok = avcodec_receive_frame(d->codec, d->frame) == AVERROR(EAGAIN);
            av_frame_unref(d->frame);
        }
    }
    av_packet_free(&packet);
    return ok;
}

/*
 * The AAC encoder program (Voice Memos; mapped on the iPod touch 4G's 6.1.6, n81ap-10B500, from
 * AppleAMC-176 and a trace of a recording). The driver runs it like this:
 *
 *  - PCM in: CDMA 0x17, the channel that drains the output port for decode, streams the PCM TO the
 *    port instead (ipod_touch_amc_port_avail, amc_port_write), and an engine 0 job moves one frame of
 *    it into the DE's slot (block + 0x100 and + 0x1100, alternating). The job's words name the slot
 *    and the port as a decode job's do; the move runs the other way. A frame is 1024 samples of S16.
 *    The job's completion (AMC_E0_DONE) is acknowledged by command 0x20 to engine 0's bank, and
 *    AMC_ENC_GO then says the frame is there: the program encodes it at that write (amc_encode).
 *  - Parameters at block + AMC_PARAMS: fields 0x7f, then 32-bit channels (+4), rate (+8) and bit rate
 *    (+0xc): 1, 44100, 64000 from Voice Memos.
 *  - Packets out: raw AAC access units into the bank 5 list's buffer (AMC_ENC_OUT_HEAD; one link,
 *    9728 bytes at aperture 0x30400), one after another from where the list was set; the driver
 *    copies them to the app (80952f04, 809531a0). It reads each from the status block (block +
 *    AMC_ERROR): flags +0 (bit 1 a packet, bit 0 an error code at +2) and the packet's length in BITS
 *    at +4.
 *  - The driver sets a slot's status (header + 0xa + 4 * slot) to 1 as it fills it; the program clears
 *    it as it takes the frame, and any other value is a failed frame that ends the stream.
 *  - Each frame completes with the DE's interrupt (4), packet or not: the first frame only primes the
 *    encoder. Until this program existed the stream stalled on its first frame and the guest's
 *    AudioCodecs polled for packets at 100% CPU, so a recording could not be stopped.
 */
typedef struct AMCEncoder {
    AVCodecContext *codec;
    AVFrame *frame;
    AVPacket *packet;
    bool failed;
} AMCEncoder;

static void amc_encoder_close(IPodTouchAMCState *s)
{
    AMCEncoder *e = s->encoder;
    if (e) {
        avcodec_free_context(&e->codec);
        av_frame_free(&e->frame);
        av_packet_free(&e->packet);
        g_free(e);
        s->encoder = NULL;
    }
    if (s->enc_in) g_byte_array_set_size(s->enc_in, 0);
    s->enc_out_head = s->enc_out_offset = 0;
    s->enc_slot = s->enc_bytes = 0;
}

static AMCEncoder *amc_encoder_open(IPodTouchAMCState *s)
{
    uint8_t params[16];
    AMCEncoder *e = g_new0(AMCEncoder, 1);
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);

    s->encoder = e;
    if (address_space_read(&address_space_memory, s->buf_base + s->result_offset + AMC_PARAMS,
                           MEMTXATTRS_UNSPECIFIED, params, sizeof(params))) {
        e->failed = true;
        return e;
    }
    unsigned channels = ldl_le_p(params + 4), rate = ldl_le_p(params + 8), bitrate = ldl_le_p(params + 12);
    AMCT("encoder: %u Hz, %u channel(s), %u bit/s (fields %04x)", rate, channels, bitrate, lduw_le_p(params));
    e->codec = codec ? avcodec_alloc_context3(codec) : NULL;
    e->frame = av_frame_alloc();
    e->packet = av_packet_alloc();
    if (!e->codec || !e->frame || !e->packet || (channels != 1 && channels != 2) ||
        rate < 8000 || rate > 48000) {
        warn_report("AMC: AAC encoder unavailable for %u Hz, %u channel(s)", rate, channels);
        e->failed = true;
        return e;
    }
    e->codec->sample_rate = rate;
    e->codec->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&e->codec->ch_layout, channels);
    e->codec->bit_rate = bitrate >= 8000 && bitrate <= 320000 ? bitrate : 64000;
    e->codec->profile = AV_PROFILE_AAC_LOW;
    e->codec->time_base = (AVRational){ 1, rate };
    e->codec->flags |= AV_CODEC_FLAG_BITEXACT;  /* no "Lavc" tag in the first packet */
    if (avcodec_open2(e->codec, codec, NULL) < 0) {
        warn_report("AMC: AAC encoder failed to open");
        e->failed = true;
        return e;
    }
    e->frame->format = AV_SAMPLE_FMT_FLTP;
    e->frame->sample_rate = rate;
    e->frame->nb_samples = e->codec->frame_size;
    e->frame->pts = 0;
    av_channel_layout_copy(&e->frame->ch_layout, &e->codec->ch_layout);
    if (av_frame_get_buffer(e->frame, 0) < 0) {
        e->failed = true;
    }
    return e;
}

/* Write len bytes into the bank 5 list's buffer at the stream's offset. */
static bool amc_encoder_out(IPodTouchAMCState *s, const uint8_t *data, uint32_t len)
{
    uint32_t head = s->enc_out_head, skip = s->enc_out_offset, done = 0;
    for (unsigned links = 0; head && done < len; links++) {
        uint32_t w[3];
        hwaddr link = amc_dma_addr(s, (head & 3) == 2, head & ~3u, sizeof(w));
        if (links == 64 || link == -1 ||
            address_space_read(&address_space_memory, link, MEMTXATTRS_UNSPECIFIED, w, sizeof(w))) {
            return false;
        }
        uint32_t size = le32_to_cpu(w[1]) >> 16, dst = le32_to_cpu(w[2]);
        if (skip >= size) {
            skip -= size;
        } else {
            uint32_t n = MIN(size - skip, len - done);
            hwaddr to = amc_dma_addr(s, s->rev21, dst + skip, n);
            if (to == -1 || address_space_write(&address_space_memory, to, MEMTXATTRS_UNSPECIFIED,
                                                data + done, n)) {
                return false;
            }
            done += n;
            skip = 0;
        }
        head = le32_to_cpu(w[0]);
    }
    s->enc_out_offset += done;
    return done == len;
}

/* Engine 0's job for the encoder: one frame of the port's PCM into the DE's slot. */
static void amc_encoder_take(IPodTouchAMCState *s, uint32_t slot, uint32_t n)
{
    unsigned have = s->enc_in ? MIN(s->enc_in->len, n) : 0;
    if (have) {
        address_space_write(&address_space_memory, s->buf_base + slot, MEMTXATTRS_UNSPECIFIED,
                            s->enc_in->data, have);
        g_byte_array_remove_range(s->enc_in, 0, have);
    }
    s->enc_slot = slot;
    s->enc_bytes = have;
    AMCT("encoder: %u of %u bytes port -> slot %05x, %u left", have, n, slot,
         s->enc_in ? s->enc_in->len : 0);
}

/* The go (AMC_ENC_GO): the slot's frame encoded, its packet (if any) published, the DE's completion. */
static void amc_encode(IPodTouchAMCState *s)
{
    AMCEncoder *e = s->encoder ? s->encoder : amc_encoder_open(s);
    uint32_t slot = s->enc_slot;
    unsigned have = s->enc_bytes;
    g_autofree uint8_t *pcm = g_malloc0(MAX(have, 1));
    uint8_t status[6] = { 0 };
    int got = 0;

    if (!slot) {
        return;                         /* no frame waiting (the driver kicks it twice) */
    }
    s->enc_slot = s->enc_bytes = 0;
    address_space_read(&address_space_memory, s->buf_base + slot, MEMTXATTRS_UNSPECIFIED, pcm, have);
    if (!e->failed) {
        unsigned channels = e->codec->ch_layout.nb_channels, samples = e->frame->nb_samples;
        if (av_frame_make_writable(e->frame) < 0) {
            e->failed = true;
        }
        for (unsigned ch = 0; !e->failed && ch < channels; ch++) {
            float *out = (float *)e->frame->extended_data[ch];
            for (unsigned i = 0; i < samples; i++) {
                unsigned at = (i * channels + ch) * 2;
                out[i] = at + 2 <= have ? (int16_t)lduw_le_p(pcm + at) / 32768.0f : 0.0f;
            }
        }
        if (!e->failed && avcodec_send_frame(e->codec, e->frame) < 0) {
            e->failed = true;
        }
        e->frame->pts = e->frame->pts + samples;
        while (!e->failed && (got = avcodec_receive_packet(e->codec, e->packet)) == 0) {
            if (e->packet->size > 0xfff8 / 8 || !amc_encoder_out(s, e->packet->data, e->packet->size)) {
                warn_report("AMC: encoded packet of %d bytes does not fit the output list", e->packet->size);
                e->failed = true;
            } else {
                stw_le_p(status, 2);
                stw_le_p(status + 4, e->packet->size * 8);
            }
            av_packet_unref(e->packet);
        }
    }
    if (e->failed) {
        stw_le_p(status, 1);
        stw_le_p(status + 2, 100);      /* the driver's own "no output" (as decode's failure) */
    }
    AMCT("encode: %u bytes from slot %05x, packet %u bits", have, slot, lduw_le_p(status + 4));
    address_space_write(&address_space_memory, s->buf_base + s->result_offset + AMC_ERROR,
                        MEMTXATTRS_UNSPECIFIED, status, 6);
    /* The driver marks a slot it filled (header + 0xa + 4 * slot = 1); the program clears it as it takes
     * the frame, and the driver reads anything else as a failed frame. */
    if (slot >= s->result_offset + 0x100) {
        uint16_t taken = 0;
        unsigned index = (slot - (s->result_offset + 0x100)) / AMC_ENC_SLOT_STRIDE;
        address_space_write(&address_space_memory, s->buf_base + s->result_offset + 0xa + 4 * index,
                            MEMTXATTRS_UNSPECIFIED, &taken, sizeof(taken));
    }
    s->pending |= 4;
}

#else
static void amc_decoder_close(IPodTouchAMCState *s) {}
static void amc_encoder_close(IPodTouchAMCState *s) {}
static bool amc_decode_dma(IPodTouchAMCState *s, uint32_t head) { return false; }
static void amc_decode_publish(IPodTouchAMCState *s) {}
static void amc_decode_drain(IPodTouchAMCState *s) {}
#endif

/* Initialization publishes the number and capacity of the two output buffers.
 * The driver compares this capacity against its decoder-program table before
 * it supplies any compressed input. Stream completions separately report the
 * actual sample count at header +0xc / +0x10. */
#define AMC_SELFTEST_SAMPLES 0x800

static void amc_write_result_block(IPodTouchAMCState *s)
{
    hwaddr base = s->buf_base + s->result_offset;
    uint16_t capacity = AMC_SELFTEST_SAMPLES;
    uint16_t buffers = 2;
    uint16_t back = 0;
    const char *env = getenv("IT_AMC_FRAMES");

#ifdef IT_HAVE_AVCODEC
    if (s->codec_decode) {
        AMCProgram program = amc_program(s);
        capacity = amc_output_capacity(program) / 2;
        buffers = program == AMC_ALAC ? 1 : 2;
    }
#endif

    if (env) {
        capacity = (uint16_t)strtoul(env, NULL, 0);
    }

    address_space_write(&address_space_memory, base + AMC_RESULT_BUFFERS,
                        MEMTXATTRS_UNSPECIFIED, &buffers, sizeof(buffers));
    address_space_write(&address_space_memory, base + AMC_RESULT_CAPACITY,
                        MEMTXATTRS_UNSPECIFIED, &capacity, sizeof(capacity));

    address_space_read(&address_space_memory, base + AMC_RESULT_CAPACITY,
                       MEMTXATTRS_UNSPECIFIED, &back, sizeof(back));
    if (back != capacity) {
        warn_report_once("ipod amc: result block at 0x%" HWADDR_PRIx
                         " did not take the write (read back 0x%04x, wanted "
                         "0x%04x) -- is the buffer aperture still RAM?",
                         base, back, capacity);
    }
    AMCT("result block %" HWADDR_PRIx ": buffers %u capacity %u",
         base, buffers, capacity);
}

/*
 * IT_AMC_PC=<hex offset> logs the guest PC and LR for accesses to that register,
 * which is how you find out *which* driver loop is hammering it. Capped so a
 * spin does not fill the disk.
 */
static void amc_log_caller(hwaddr addr, uint32_t val)
{
    static int64_t want = -2;
    static int budget = 64;
    CPUARMState *env;

    if (want == -2) {
        const char *v = getenv("IT_AMC_PC");
        want = v ? strtoll(v, NULL, 16) : -1;
    }
    if (want < 0 || (hwaddr)want != addr || budget <= 0 || !current_cpu) {
        return;
    }
    budget--;
    env = &ARM_CPU(current_cpu)->env;
    /*
     * Walk the r7 frame chain. This driver is ARM, not Thumb, and every
     * non-leaf function opens with `push {r4-r7, lr}; add r7, sp, #0xc`, so a
     * frame is { r4, r5, r6, saved r7, saved lr } with r7 pointing at the
     * saved r7. That means the caller's callee-saved registers are readable
     * too, which is the only way to get at the AppleAMC_r2 instance: the self
     * test holds it in r5, and r5 is long gone by the time the register access
     * happens several frames deeper. Each entry prints as lr/r5.
     */
    fprintf(stderr, "[AMC] %04x <- %08x  pc=%08x lr=%08x  stack:",
            (unsigned)addr, val, env->regs[15], env->regs[14]);
    uint32_t fp = env->regs[7];
    for (int i = 0; i < 8 && fp; i++) {
        uint32_t frame[5] = { 0 };      /* r4, r5, r6, r7, lr */
        if (cpu_memory_rw_debug(current_cpu, fp - 12, (uint8_t *)frame,
                                sizeof(frame), false) != 0) {
            break;
        }
        fprintf(stderr, " %08x/r5=%08x", frame[4], frame[1]);
        if (frame[3] <= fp) {
            break;              /* not a plausible frame chain any more */
        }
        fp = frame[3];
    }
    fprintf(stderr, "\n");

    /*
     * IT_AMC_DEREF=<hex>[,<hex>...]: at the probed access, treat r5 as the
     * AppleAMC_r2 instance and dump each [r5 + <hex>], following it one level
     * if it looks like a pointer. The self test's final assertions
     * (AppleAMCDriver_r2.cpp lines 934/935) compare the bytes the engine
     * produced against halfword [[r5+0x48c]+4] << 1, so that is where the
     * expected count lives -- but print the raw word too, because a deref that
     * merely reads zeroes is indistinguishable from a wrong r5 otherwise.
     */
    /*
     * IT_AMC_FRAME=<hex lr> walks out to the frame whose saved lr is that
     * value and dumps the 32 words below its r7. The self test
     * (0xc060c4d0: push {r4-r7,lr}; add r7,sp,#0xc; push {r8,sl,fp};
     * sub sp,sp,#0x68) therefore has its locals at r7-0x80 + n, so its sp[0x54]
     * and sp[0x58] -- the two counts assertion 934/935 tests -- land at r7-0x2c
     * and r7-0x28. Nothing writes those until after the last AMC access of a
     * cycle, so read them at the FIRST access of the next cycle: the self test
     * is re-entered from the same call site, so the frame is at the same
     * address and the slot still holds the previous cycle's value.
     */
    const char *want_frame = getenv("IT_AMC_FRAME");
    if (want_frame) {
        /* Walk to the frame whose saved lr is <hex> -- that frame is the
         * caller we care about -- and dump the 32 words below its r7. */
        uint32_t target = strtoul(want_frame, NULL, 16);
        uint32_t fp = env->regs[7];
        for (int i = 0; i < 8 && fp; i++) {
            uint32_t frame[5] = { 0 };
            if (cpu_memory_rw_debug(current_cpu, fp - 12, (uint8_t *)frame,
                                    sizeof(frame), false) != 0) {
                break;
            }
            if (frame[4] == target) {
                uint32_t words[32];
                if (cpu_memory_rw_debug(current_cpu, fp - sizeof(words),
                                        (uint8_t *)words, sizeof(words),
                                        false) == 0) {
                    fprintf(stderr, "[AMC] frame r7=%08x:", fp);
                    for (unsigned j = 0; j < ARRAY_SIZE(words); j++) {
                        fprintf(stderr, " %d:%08x",
                                (int)(j * 4) - (int)sizeof(words), words[j]);
                    }
                    fprintf(stderr, "\n");
                }
                break;
            }
            if (frame[3] <= fp) {
                break;
            }
            fp = frame[3];
        }
    }

    /*
     * IT_AMC_V2P=<hex va>[,...]: print the physical page behind a guest kernel
     * VA. The driver's result buffer lives in the kernel map (0xea74....), well
     * outside the 1:1 window, so a pmemsave dump cannot reach it and neither
     * can any offline analysis -- but the only question that matters about it
     * is whether its physical address is one the engine was ever told.
     */
    /* IT_AMC_MEM=<hex va>[,...]: 64 bytes of guest memory at each VA. */
    const char *mem = getenv("IT_AMC_MEM");
    for (const char *p = mem; p && *p; ) {
        uint64_t va = strtoull(p, NULL, 16);
        uint8_t buf[64];
        if (cpu_memory_rw_debug(current_cpu, va, buf, sizeof(buf), false) == 0) {
            fprintf(stderr, "[AMC] mem %08x:", (uint32_t)va);
            for (unsigned i = 0; i < sizeof(buf); i++) {
                fprintf(stderr, "%02x", buf[i]);
            }
            fprintf(stderr, "\n");
        } else {
            fprintf(stderr, "[AMC] mem %08x: <unreadable>\n", (uint32_t)va);
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }

    const char *v2p = getenv("IT_AMC_V2P");
    if (v2p) {
        fprintf(stderr, "[AMC] v2p:");
        for (const char *p = v2p; p && *p; ) {
            uint64_t va = strtoull(p, NULL, 16);
            hwaddr pa = cpu_get_phys_page_debug(current_cpu, va & ~0xfffULL);
            fprintf(stderr, " %08x->%08x", (uint32_t)va,
                    pa == -1 ? 0xffffffffu
                             : (uint32_t)(pa | (va & 0xfff)));
            p = strchr(p, ',');
            if (p) {
                p++;
            }
        }
        fprintf(stderr, "\n");
    }

    const char *deref = getenv("IT_AMC_DEREF");
    if (deref) {
        fprintf(stderr, "[AMC] r4=%08x r5=%08x r6=%08x sl=%08x",
                env->regs[4], env->regs[5], env->regs[6], env->regs[10]);
        for (const char *p = deref; p && *p; ) {
            uint32_t off = strtoul(p, NULL, 16), word = 0;
            uint8_t buf[16];
            if (cpu_memory_rw_debug(current_cpu, env->regs[5] + off,
                                    (uint8_t *)&word, 4, false) != 0) {
                fprintf(stderr, "  [r5+%x]=<unreadable>", off);
            } else if (word >= 0xc0000000 &&
                       cpu_memory_rw_debug(current_cpu, word, buf,
                                           sizeof(buf), false) == 0) {
                fprintf(stderr, "  [r5+%x]=%08x ->", off, word);
                for (unsigned i = 0; i < sizeof(buf); i++) {
                    fprintf(stderr, "%02x", buf[i]);
                }
            } else {
                fprintf(stderr, "  [r5+%x]=%08x", off, word);
            }
            p = strchr(p, ',');
            if (p) {
                p++;
            }
        }
        fprintf(stderr, "\n");
    }
}


/*
 * Level-triggered, with a real acknowledge path so it cannot storm: the line
 * only goes high once the driver has both enabled a source and touched a
 * control register, and any write to the acknowledge register drops it again.
 */
static void amc_update_irq(IPodTouchAMCState *s)
{
    /*
     * IT_AMC_STATE: the driver never writes the enable register (0xa8c) -- it
     * only ever *disables* everything at init -- so int_mask stays 0 and the
     * line could never rise. That leaves the completion interrupt permanently
     * unserviced, which is what strands the stream: the engine's workloop tick
     * keeps running but nothing ever advances it. Under the handshake, an armed
     * job raises the line regardless of the mask and the acknowledge drops it.
     */
    bool level = s->codec_decode ? (s->pending & s->int_mask[0]) != 0 :
                 s->irq_armed &&
                 (s->state_handshake ||
                  s->int_mask[0] != 0 || s->int_mask[1] != 0);

    qemu_set_irq(s->irq, level);
}

static void ipod_touch_amc_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size);

/*
 * AMC 2.1 engine 0: a linked list of {next, control, src, dst} moves that the
 * driver queues to collect a decoded frame (7B500 c06e2b28, links built by
 * c06e9b08): a 5-word job and its commit word into the transfer unit (dst
 * AMC_XFER_FIFO, in the third DT window), the acknowledgment of the DE's
 * completion (dst 0xc48) and a cleared slot status (dst block + 8). Control
 * holds the byte count in its high half and the destination space in bits
 * 3:2: 2 = an AMC register, 1 = engine-local memory, 0 = the transfer unit.
 * The list runs at once; the job, {?, bytes, from, ?, to} (both engine-local),
 * is queued at its commit and moves the next frame the DE finishes, to the
 * output port when `to` is AMC_PORT_LOCAL_21. AMC 2.0 has no port: there a
 * link waits for the frame itself (AMC_E0_ON_FRAME) and copies it to the
 * client's buffer in DRAM, and the last one raises the engine's completion
 * (8C148 8067df34). The driver takes the frame on
 * CDMA 0x17's completion. Engine 0 raises no completion of its own (the
 * driver enables 1 << 16, [this+0x46c], but that ISR path re-kicks before the
 * CDMA completion has released its IODMACommand: "line 3419" busy, a leaked
 * list slot per frame, and Music stalls after 16 frames).
 * ponytail: the two unknown job words and the transfer unit's other registers
 * are not modeled; add them when a driver uses another channel.
 */
static bool amc_engine0(IPodTouchAMCState *s, uint32_t head)
{
    uint32_t job[5] = { 0 };
    bool have_job = false;
    for (unsigned links = 0; head; links++) {
        uint32_t w[4];
        uint8_t data[64];
        hwaddr link = amc_dma_addr(s, s->rev21 || (head & 2), head & ~3u, sizeof(w));
        if (links == AMC_E0_LINKS || link == -1 ||
            address_space_read(&address_space_memory, link,
                               MEMTXATTRS_UNSPECIFIED, w, sizeof(w))) {
            return false;
        }
        uint32_t control = le32_to_cpu(w[1]), src = le32_to_cpu(w[2]);
        uint32_t dst = le32_to_cpu(w[3]), bytes = control >> 16;
        hwaddr at = amc_dma_addr(s, s->rev21 || (control & 3) == 1, src, bytes);
        if (!s->rev21 && ((control >> 7) & 31) == AMC_E0_ON_FRAME) {
            if (!bytes || (bytes & 3) || (control & 15) != 1 || at == -1 || !amc_dram(s, dst, bytes) ||
                s->xfers == AMC_XFER_QUEUE) {
                return false;
            }
            uint32_t *x = s->xfer + 3 * s->xfers++;
            x[0] = bytes; x[1] = at - s->buf_base; x[2] = dst;
            s->e0_resume = le32_to_cpu(w[0]);
            return true;
        }
        if (!bytes || bytes > sizeof(data) || (bytes & 3) || (!s->rev21 && (control & 3) > 1) || at == -1 ||
            address_space_read(&address_space_memory, at,
                               MEMTXATTRS_UNSPECIFIED, data, bytes)) {
            return false;
        }
        switch ((control >> 2) & 3) {
        case 2:     /* AMC register */
            /* Inside the register file, and never the list's own head: a link
             * that wrote AMC_E0_HEAD would run a list from inside this one. */
            if (!IT_RANGE("amc", dst, bytes, sizeof(s->regs)) || (dst & 3) ||
                dst == AMC_E0_HEAD) {
                return false;
            }
            for (unsigned i = 0; i < bytes; i += 4) {
                ipod_touch_amc_write(s, dst + i, ldl_le_p(data + i), 4);
            }
            break;
        case 1:     /* engine-local memory */
            if (amc_dma_addr(s, true, dst, bytes) == -1) {
                return false;
            }
            address_space_write(&address_space_memory, amc_dma_addr(s, true, dst, bytes),
                                MEMTXATTRS_UNSPECIFIED, data, bytes);
            break;
        default:    /* DRAM on AMC 2.0, the transfer unit on 2.1 */
            if (!s->rev21) {
                if (!amc_dram(s, dst, bytes)) {
                    return false;
                }
                address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, data, bytes);
                break;
            }
            if (dst != AMC_XFER_FIFO) {
                return false;
            }
            if (bytes == sizeof(job)) {
                memcpy(job, data, sizeof(job));
                have_job = true;
            } else if (have_job) {
                uint32_t n = le32_to_cpu(job[1]), from = le32_to_cpu(job[2]);
                uint32_t to = le32_to_cpu(job[4]);
                if (!amc_local(s, from, n) || !amc_local(s, to, n) ||
                    s->xfers == AMC_XFER_QUEUE) {
                    return false;
                }
#ifdef IT_HAVE_AVCODEC
                if (to == AMC_PORT_LOCAL_21 && s->enc_in && s->enc_in->len) {
                    /* The encoder program's job: only it streams PCM into the port (see amc_encode). */
                    amc_encoder_take(s, from, n);
                    s->pending |= AMC_E0_DONE;      /* the move itself is done (the driver enables it) */
                    have_job = false;
                    head = le32_to_cpu(w[0]);
                    continue;
                }
#endif
                uint32_t *x = s->xfer + 3 * s->xfers++;
                x[0] = n; x[1] = from; x[2] = to;
                have_job = false;
                /* Engine 0 runs its list in order: the links after a transfer (the frame's completion, the
                 * slot status the driver copies out and clears) run once it has moved the frame. Run at
                 * once, they hand the driver the slot status from before the frame: iOS 7's AppleAMC
                 * (n90ap 11D257) then restarts the stream after a few frames, and a ringtone plays as
                 * silence. 3.2's lists end at the job's completion, which the order doesn't change. */
                s->e0_resume = le32_to_cpu(w[0]);
                return true;
            }
            break;
        }
        if (!s->rev21 && (control & AMC_E0_RAISE)) {
            s->pending |= AMC_E0_DONE_20;
        }
        head = le32_to_cpu(w[0]);
    }
    return true;
}

static void amc_decode_tick(void *opaque)
{
    IPodTouchAMCState *s = opaque;
    amc_decode_drain(s);
#ifdef IT_HAVE_AVCODEC
    AMCDecoder *d = s->decoder;
    if ((AMC_REG(0x100) & 3) &&
        (!d || (!d->input_pending && !d->dma_pending && !d->failed))) {
        if (amc_decode_dma(s, AMC_REG(0x100))) {
            AMC_REG(0x100) = 0;
            ((AMCDecoder *)s->decoder)->dma_pending = true;
            amc_decode_drain(s);
        } else {
            warn_report("AMC: DMA decode failed");
            amc_decode_fail(s);
        }
    }
#endif
    amc_decode_publish(s);
    /* Engine 0's list goes on once its transfer has moved the frame (amc_engine0). */
    if (s->e0_resume && !s->xfers) {
        uint32_t head = s->e0_resume;
        s->e0_resume = 0;
        if (!amc_engine0(s, head)) {
            warn_report("AMC: engine 0 command list rejected");
        }
    }
#ifdef IT_HAVE_AVCODEC
    d = s->decoder;
    /* AudioQueue treats completion of its final input as end-of-stream.
     * Copying compressed bytes into libavcodec is not completion: publish
     * their decoded output before returning that input DMA to the guest. */
    if (d && d->dma_pending && !d->input_pending &&
        (!d->failed || d->error_reported) &&
        g_queue_is_empty(&d->output_sizes)) {
        d->dma_pending = false;
        s->pending |= s->dma_done;
    }
#endif
    amc_update_irq(s);
    /*
     * The tick runs while a stream does. With no decoder and no decode DMA queued it has nothing to move
     * and no state to change, so it stops (it was 1,000 wake-ups a second on an idle device); the next
     * register write, which is how a stream starts, brings it back (ipod_touch_amc_write).
     */
#ifdef IT_HAVE_AVCODEC
    if (s->decoder || (AMC_REG(0x100) & 3)) {
        timer_mod(s->decode_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
#endif
}

/* Returns the controller index for a per-controller register, or -1. */
static int amc_ctrl_of(hwaddr addr, hwaddr base)
{
    if (addr == base) {
        return 0;
    }
    if (addr == base + AMC_CTRL_STRIDE) {
        return 1;
    }
    return -1;
}

/*
 * If addr is an engine's command register, return that engine's bank base;
 * otherwise -1. See the bank list in the header.
 */
static const uint32_t amc_banks[] = { 0x00, 0x20, 0x40, 0x60,
                                      0x100, 0x180, 0x200, 0x230 };

static int amc_bank_cmd(hwaddr addr)
{
    int i;

    for (i = 0; i < ARRAY_SIZE(amc_banks); i++) {
        if (addr == amc_banks[i] + AMC_BANK_CMD) {
            return amc_banks[i];
        }
    }
    return -1;
}

static uint64_t ipod_touch_amc_read(void *opaque, hwaddr addr, unsigned size)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(opaque);
    uint32_t res;
    int c;

    if ((c = amc_ctrl_of(addr, AMC_INT_MASK)) >= 0) {
        res = s->int_mask[c];
    } else if ((c = amc_ctrl_of(addr, AMC_INT_STATUS)) >= 0 ||
               (c = amc_ctrl_of(addr, AMC_INT_RAWSTATUS)) >= 0) {
        /*
         * Every enabled source reads back as pending. The driver's wait loops
         * are all of the form "spin until (status & my_mask) != 0", so this is
         * the minimum that lets them finish; reporting only what we could
         * genuinely justify (nothing) is what hangs them.
         */
        res = s->codec_decode ? (c ? 0 : s->pending) : s->int_mask[c];
        /*
         * IT_AMC_STATE: the driver's final wait before a stream can move is
         *
         *     do { IOSleep(0); } while ((read(0xa98) & pending_mask) == 0);
         *
         * and it reaches it having only ever written the *disable* register
         * (0xa90 <- 0x07ffffff, 0xb10 <- 0xffffffff) -- it never enables a
         * source, so int_mask is 0 and the mask-mirroring above answers 0 and
         * the loop never ends. We do not know which bit it is waiting on, so
         * report every source pending; whatever the mask is, it is satisfied.
         *
         * STILL REQUIRED, re-measured after the result block landed. Once the
         * self test passes, the driver does finally write the real enable
         * register 0xa8c -- which looked like it might retire this fake. It
         * does not: that write happens *after* the wait above, so the wait is
         * still unsatisfiable without us. Measured with IT_AMC_NOFAKE=1, one
         * variable, same warm overlay: 696 AMC accesses with the fake, and
         * 1,716,145 with it off, with the I2S controller never brought up at
         * all. Do not delete this without re-running that A/B.
         */
        if (!s->codec_decode && s->state_handshake && res == 0 && c == 0 &&
            !getenv("IT_AMC_NOFAKE")) {
            /* Controller 0 only: reporting controller 1 pending as well made
             * the driver service a source that does not exist. */
            res = s->irq_armed ? 0xffffffff : 0;
        }
    } else if (s->rev21 && addr == AMC_WINDOW_SIZE) {
        /* ponytail: one window, offset 0, over the whole aperture (windows 1
         * and 2 read 0). Real 2.1 values are unmeasured; the driver needs only
         * its input bounce buffer at +0x20400 to translate. */
        res = AMC_APERTURE_21;
    } else if (!s->rev21 && s->codec_decode && (addr == AMC_WINDOW_SIZE || addr == AMC_WINDOW_SIZE + AMC_POS_STRIDE)) {
        res = addr == AMC_WINDOW_SIZE ? AMC_WINDOW0_20 : AMC_WINDOW1_20;
    } else {
        res = AMC_REG(addr);
    }

    AMCT("R %04x -> %08x", (unsigned)addr, res);
    amc_log_caller(addr, res);
    return res;
}

static void ipod_touch_amc_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(opaque);
    int c;

    AMCT("W %04x <- %08x", (unsigned)addr, (uint32_t)val);
    amc_log_caller(addr, (uint32_t)val);
    AMC_REG(addr) = (uint32_t)val;

    if ((c = amc_ctrl_of(addr, AMC_INT_ENABLE)) >= 0) {
        s->int_mask[c] |= (uint32_t)val;
    } else if ((c = amc_ctrl_of(addr, AMC_INT_DISABLE)) >= 0) {
        s->int_mask[c] &= ~(uint32_t)val;
    } else if (addr == AMC_INT_ACK) {
        s->irq_armed = false;      /* acknowledged -- drop the line */
        s->pending &= ~(uint32_t)val;
    } else if (s->state_handshake && amc_bank_cmd(addr) >= 0) {
        /*
         * IT_AMC_STATE=1, experimental -- NOT part of the proven freeze fix.
         *
         * At VA 0xc0612854 the driver writes command 4 to an engine's command
         * register and then polls that engine's state register up to ten times
         * for (state & 7) == 7 before giving up; at VA 0xc06129f0 it requires
         * (state & 7) == 0 before issuing command 0x10. Neither can be met by a
         * register that only reads back what was written, so answer them: a
         * start command completes immediately and any later command clears it.
         *
         * Measured: with only engine 4 (bank 0x100) answered, the driver got
         * its 7 first try and advanced to commands 0x10 and 0x60, then stalled
         * polling engine 5 (bank 0x180, state at 0x194) 24 times. Hence the
         * full bank table rather than a single hard-coded pair.
         */
        AMC_REG(amc_bank_cmd(addr) + AMC_BANK_STATE) =
            (val == AMC_CMD_START) ? AMC_STATE_DONE : 0;
    } else if (!s->state_handshake) {
        s->irq_armed = true;       /* some work was started */
    } else if (addr == AMC_JOB_GO || addr == AMC_JOB_GO2 || addr == AMC_JOB_CMD) {
        /*
         * Only a job start arms the line. Arming on *any* write (which is all
         * the freeze fix needed) turns the completion interrupt into a storm
         * once the line can actually rise: the handler's own register writes
         * (0x804, 0x858) re-arm it the instant it acknowledges at 0xc48.
         *
         * The job is the 0x938-0x97c descriptor block followed by 0x99c and
         * then 0x984/0x988; those three are the only writes that mean "go".
         */
        s->irq_armed = true;
        if (addr == AMC_JOB_GO) {
            /*
             * We report completion immediately, so the results the engine would
             * have DMAed have to be in place by the time the driver looks --
             * i.e. now, not at the acknowledge. Only on the first of the two
             * kick registers, so a job writes its block once.
             */
            amc_write_result_block(s);
            if (s->codec_decode) {
                s->pending |= 4;
            }
        }
    }

    if (addr == AMC_ENC_OUT_HEAD && (val & 3)) {
        /* A new output buffer for the encoder program: its packets start again at offset 0. */
        s->enc_out_head = val;
        s->enc_out_offset = 0;
    }
    if (s->codec_decode) {
        if (addr == AMC_JOB_CMD) {
            uint8_t clear[0x12] = { 0 };
            amc_decoder_close(s);
            amc_encoder_close(s);
            s->pending = 0;
            s->xfers = s->port_len = s->e0_resume = 0;
            AMC_REG(0x100) = 0;
            AMC_REG(AMC_ENC_GO) = 0;
            address_space_write(&address_space_memory,
                s->buf_base + s->result_offset, MEMTXATTRS_UNSPECIFIED,
                clear, sizeof(clear));
            address_space_write(&address_space_memory, s->buf_base + s->result_offset + AMC_ERROR,
                MEMTXATTRS_UNSPECIFIED, clear, 4);
            /* A new stream must not inherit a failure or DMA descriptor
             * from the previous stream. */
            timer_mod(s->decode_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
        } else if (addr == 0x110 && val == 0x20) {
            /* Bank 4 acknowledges its completed linked DMA before rearming. */
            s->pending &= ~s->dma_done;
        } else if (addr == AMC_ENC_GO && val == 1 && !s->rev21 && (s->pending & 4)) {
            AMC_REG(AMC_ENC_GO) = AMC_GO_TAKEN;     /* a stream's first frame is there before its first go */
#ifdef IT_HAVE_AVCODEC
        } else if (addr == AMC_ENC_GO && val == 1 && s->enc_slot) {
            amc_encode(s);
#endif
        } else if (addr == 0x010 && val == 0x20) {
            /* Engine 0 acknowledges its completion the same way (the encoder program raises it). */
            s->pending &= ~(s->rev21 ? AMC_E0_DONE : AMC_E0_DONE_20);
        } else if (!s->rev21 && addr == 0x010 && val == AMC_CMD_START) {
            /* Engine 0 is reset, as when a stream stops: its client's buffer may be gone. */
            s->xfers = s->e0_resume = 0;
        } else if (addr == AMC_E0_HEAD) {
            if (!amc_engine0(s, val)) {
                warn_report("AMC: engine 0 command list rejected");
            }
        }
        if (!timer_pending(s->decode_timer)) {
            timer_mod(s->decode_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
        }
    }
    amc_update_irq(s);
}

static const MemoryRegionOps amc_ops = {
    .read = ipod_touch_amc_read,
    .write = ipod_touch_amc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void ipod_touch_amc_reset(DeviceState *dev)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(dev);

    amc_decoder_close(s);
    amc_encoder_close(s);
    timer_del(s->decode_timer);
    s->pending = 0;
    s->xfers = s->port_len = s->e0_resume = 0;
    s->codec_decode = s->mode == AMC_MODE_DECODE;
    if (s->codec_decode) {
        timer_mod(s->decode_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->int_mask, 0, sizeof(s->int_mask));
    s->irq_armed = false;
    s->state_handshake = s->mode != AMC_MODE_REGISTERS;
    amc_update_irq(s);
}

uint32_t ipod_touch_amc_port_avail(void *opaque, hwaddr addr, bool to_device)
{
    IPodTouchAMCState *s = opaque;
    if (to_device) {
        /* The encoder program's input: PCM the driver streams in on the output port's channel. */
        unsigned held = s->enc_in ? s->enc_in->len : 0;
        s->port_sunk = false;
        return held < AMC_PORT_BYTES ? AMC_PORT_BYTES - held : 0;
    }
    return s->port_len;
}

/* The DMA engine reads the port a word at a time. */
static uint64_t amc_port_read(void *opaque, hwaddr addr, unsigned size)
{
    IPodTouchAMCState *s = opaque;
    uint32_t v = 0;
    unsigned n = MIN(size, s->port_len);
    memcpy(&v, s->port, n);
    memmove(s->port, s->port + n, s->port_len - n);
    s->port_len -= n;
    return le32_to_cpu(v);
}

static void amc_port_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    IPodTouchAMCState *s = opaque;
    uint8_t b[8];

    /* Only the encoder program's input arrives here (ipod_touch_amc_port_avail). */
    if (!s->enc_in) {
        s->enc_in = g_byte_array_new();
    }
    if (s->enc_in->len >= AMC_PORT_BYTES) {
        return;
    }
    stq_le_p(b, val);
    g_byte_array_append(s->enc_in, b, size);
    if (!s->port_sunk && s->port_sink) {
        s->port_sunk = true;
        s->port_sink(s->port_opaque);       /* taken: the chain completes when it stops pushing */
    }
}

static const MemoryRegionOps amc_port_ops = {
    .read = amc_port_read,
    .write = amc_port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void ipod_touch_amc_init(Object *obj)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &amc_ops, s, "amc", AMC_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    memory_region_init_io(&s->port_mr, obj, &amc_port_ops, s, "amc-port", AMC_PORT_SIZE);
    sysbus_init_mmio(sbd, &s->port_mr);
    sysbus_init_irq(sbd, &s->irq);
    s->decode_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, amc_decode_tick, s);
}

static void ipod_touch_amc_finalize(Object *obj)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(obj);
    timer_free(s->decode_timer);
    amc_decoder_close(s);
    amc_encoder_close(s);
    if (s->enc_in) {
        g_byte_array_unref(s->enc_in);
    }
}

/* Stable wire state contains no AVCodecContext pointers. Replay restores its
 * overlap/reservoir separately, without publishing duplicate guest output. */
static int amc_put_decoder(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field, JSONWriter *vmdesc)
{
#ifdef IT_HAVE_AVCODEC
    AMCDecoder *d = *(AMCDecoder **)pv;
    qemu_put_be32(f, d != NULL);
    if (!d) return qemu_file_get_error(f);
    if (d->history_overflow && !d->failed) return -E2BIG;
    uint32_t values[] = {
        d->input_pending | (d->dma_pending << 1) | (d->failed << 2) |
            (d->error_reported << 3),
        d->cursor, d->slot, d->rate, d->channels, d->capacity, d->buffers,
        d->codec_id, d->extra_size, d->pcm->len,
        g_queue_get_length(&d->output_sizes), d->history ? d->history->len : 0,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(values); i++) qemu_put_be32(f, values[i]);
    qemu_put_buffer(f, d->extra, d->extra_size);
    qemu_put_buffer(f, d->pcm->data, d->pcm->len);
    for (GList *item = d->output_sizes.head; item; item = item->next) {
        qemu_put_be32(f, GPOINTER_TO_UINT(item->data));
    }
    for (unsigned i = 0; d->history && i < d->history->len; i++) {
        AMCReplayPacket *packet = g_ptr_array_index(d->history, i);
        size_t length;
        const uint8_t *data = g_bytes_get_data(packet->bytes, &length);
        qemu_put_be32(f, length);
        qemu_put_be32(f, packet->frames);
        qemu_put_buffer(f, data, length);
    }
#else
    qemu_put_be32(f, 0);
#endif
    return qemu_file_get_error(f);
}

static int amc_get_decoder(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field)
{
    uint32_t present = qemu_get_be32(f);
    if (present > 1 || *(void **)pv) return -EINVAL;
    if (!present) return qemu_file_get_error(f);
#ifdef IT_HAVE_AVCODEC
    uint32_t v[12];
    for (unsigned i = 0; i < ARRAY_SIZE(v); i++) v[i] = qemu_get_be32(f);
    if (qemu_file_get_error(f)) return qemu_file_get_error(f);
    if (v[0] > 15 || ((v[0] & 8) && !(v[0] & 4)) ||
        ((v[0] & 4) && (v[0] & 1)) || v[1] > v[9] || ((v[1] | v[9]) & 1) ||
        (v[5] != 4096 && v[5] != 4608 && v[5] != 8192 && v[5] != 16384 &&
         !(v[5] == 0 && (v[0] & 4))) ||
        v[6] != (v[5] == 16384 ? 1 : 2) || v[2] >= v[6] ||
        v[3] > 192000 || v[4] > 2 || v[8] > 64 ||
        v[9] > 65536 + 16384 || v[10] > v[9] / 2 ||
        v[11] > AMC_REPLAY_MAX_PACKETS ||
        (!(v[0] & 4) && !v[11]) || ((v[0] & 4) && v[11])) return -EINVAL;
    AMCDecoder *d = g_new0(AMCDecoder, 1);
    IPodTouchAMCState cleanup = { .decoder = d };
    int result = -EINVAL;
    d->input_pending = v[0] & 1;
    d->dma_pending = v[0] & 2;
    d->failed = v[0] & 4;
    d->error_reported = v[0] & 8;
    d->cursor = v[1]; d->slot = v[2]; d->rate = v[3]; d->channels = v[4];
    d->capacity = v[5]; d->buffers = v[6]; d->codec_id = v[7]; d->extra_size = v[8];
    d->pcm = g_byte_array_sized_new(v[9]);
    g_byte_array_set_size(d->pcm, v[9]);
    if (qemu_get_buffer(f, d->extra, v[8]) != v[8] ||
        qemu_get_buffer(f, d->pcm->data, v[9]) != v[9]) goto done;
    size_t queued = 0;
    for (unsigned i = 0; i < v[10]; i++) {
        unsigned bytes = qemu_get_be32(f);
        if (!bytes || (bytes & 1) || bytes > d->capacity || bytes > v[9] - queued) goto done;
        queued += bytes;
        g_queue_push_tail(&d->output_sizes, GUINT_TO_POINTER(bytes));
    }
    if (queued != d->pcm->len - d->cursor) goto done;
    d->history = g_ptr_array_new_with_free_func(amc_replay_packet_free);
    for (unsigned i = 0; i < v[11]; i++) {
        uint32_t length = qemu_get_be32(f), frames = qemu_get_be32(f);
        if (!length || length > 1024 * 1024 ||
            length > AMC_REPLAY_MAX_BYTES - d->history_bytes ||
            frames > AMC_REPLAY_MAX_FRAMES - d->history_frames) goto done;
        g_autofree uint8_t *bytes = g_malloc(length);
        if (qemu_get_buffer(f, bytes, length) != length) goto done;
        AMCReplayPacket *packet = g_new0(AMCReplayPacket, 1);
        packet->bytes = g_bytes_new_take(g_steal_pointer(&bytes), length);
        packet->frames = frames;
        g_ptr_array_add(d->history, packet);
        d->history_bytes += length;
        d->history_frames += frames;
    }
    result = qemu_file_get_error(f);
    if (!result) {
        *(void **)pv = d;
        cleanup.decoder = NULL;
    }
done:
    amc_decoder_close(&cleanup);
    return result;
#else
    return -EINVAL;
#endif
}

static const VMStateInfo vmstate_amc_decoder = {
    .name = "amc-decoder", .get = amc_get_decoder, .put = amc_put_decoder,
};

static int amc_pre_save(void *opaque)
{
#ifdef IT_HAVE_AVCODEC
    IPodTouchAMCState *s = opaque;
    AMCDecoder *d = s->decoder;
    if (d && d->history_overflow && !d->failed) {
        error_report("AMC snapshot replay limit exceeded (64 MiB / 65536 packets / "
                     "262144 frames); restart the audio stream before saving");
        return -E2BIG;
    }
#endif
    return 0;
}

static int amc_pre_load(void *opaque)
{
    amc_decoder_close(opaque);
    return 0;
}

/* Recreate codec history without consuming or publishing restored guest PCM. */
static int amc_post_load(void *opaque, int version_id)
{
    IPodTouchAMCState *s = opaque;
    if (s->xfers > AMC_XFER_QUEUE || s->port_len > AMC_PORT_BYTES || s->enc_bytes > AMC_PORT_BYTES) {
        return -EINVAL;
    }
    if (s->codec_decode != (s->mode == AMC_MODE_DECODE) ||
        s->state_handshake != (s->mode != AMC_MODE_REGISTERS)) {
        return -EINVAL;
    }
#ifdef IT_HAVE_AVCODEC  /* without it a decode-mode AMC loads and stays silent */
    if (!amc_replay_restore(s->decoder)) return -EINVAL;
#endif
    amc_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_ipod_touch_amc = {
    .name = TYPE_IPOD_TOUCH_AMC,
    .version_id = 5,
    .minimum_version_id = 1,
    .pre_save = amc_pre_save,
    .pre_load = amc_pre_load,
    .post_load = amc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, IPodTouchAMCState, AMC_MEM_SIZE / 4),
        VMSTATE_UINT32_ARRAY(int_mask, IPodTouchAMCState, AMC_NUM_CONTROLLERS),
        VMSTATE_BOOL(irq_armed, IPodTouchAMCState),
        VMSTATE_BOOL(state_handshake, IPodTouchAMCState),
        VMSTATE_BOOL(codec_decode, IPodTouchAMCState),
        VMSTATE_UINT32(pending, IPodTouchAMCState),
        VMSTATE_TIMER_PTR(decode_timer, IPodTouchAMCState),
        VMSTATE_SINGLE(decoder, IPodTouchAMCState, 2, vmstate_amc_decoder, void *),
        VMSTATE_UINT32_V(xfers, IPodTouchAMCState, 3),
        VMSTATE_UINT32_ARRAY_V(xfer, IPodTouchAMCState, AMC_XFER_QUEUE * 3, 3),
        VMSTATE_UINT8_ARRAY_V(port, IPodTouchAMCState, AMC_PORT_BYTES, 3),
        VMSTATE_UINT32_V(port_len, IPodTouchAMCState, 3),
        VMSTATE_UINT32_V(e0_resume, IPodTouchAMCState, 4),
        /* The encoder's place in its output and the frame it holds; the codec itself starts again. */
        VMSTATE_UINT32_V(enc_out_head, IPodTouchAMCState, 5),
        VMSTATE_UINT32_V(enc_out_offset, IPodTouchAMCState, 5),
        VMSTATE_UINT32_V(enc_slot, IPodTouchAMCState, 5),
        VMSTATE_UINT32_V(enc_bytes, IPodTouchAMCState, 5),
        VMSTATE_END_OF_LIST()
    },
};

static const Property amc_properties[] = {
    DEFINE_PROP_UINT8("mode", IPodTouchAMCState, mode, AMC_MODE_REGISTERS),
    DEFINE_PROP_UINT64("buf-base", IPodTouchAMCState, buf_base, AMC_BUF_BASE),
    /* Where the engine's linked DMA may read compressed input. */
    DEFINE_PROP_UINT32("dram-base", IPodTouchAMCState, dram_base, 0x08000000),
    DEFINE_PROP_UINT32("dram-size", IPodTouchAMCState, dram_size, 0x08000000),
    DEFINE_PROP_BOOL("rev21", IPodTouchAMCState, rev21, false),
};

static void ipod_touch_amc_realize(DeviceState *dev, Error **errp)
{
    IPodTouchAMCState *s = IPOD_TOUCH_AMC(dev);
    s->result_offset = s->rev21 ? AMC_RESULT_OFFSET_21 : AMC_RESULT_OFFSET;
    s->dma_done = s->rev21 ? AMC_DMA_DONE_21 : AMC_DMA_DONE;
    if (s->mode > AMC_MODE_DECODE) {
        error_setg(errp, "AMC mode must be registers, handshake or decode");
        return;
    }
#ifndef IT_HAVE_AVCODEC
    if (s->mode == AMC_MODE_DECODE) {
        warn_report("AMC decoding needs libavcodec: decoded audio is silent in this build");
    }
#endif
}

static void ipod_touch_amc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_ipod_touch_amc;
    dc->realize = ipod_touch_amc_realize;
    device_class_set_props(dc, amc_properties);
    device_class_set_legacy_reset(dc, ipod_touch_amc_reset);
}

static const TypeInfo ipod_touch_amc_info = {
    .name          = TYPE_IPOD_TOUCH_AMC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodTouchAMCState),
    .instance_init = ipod_touch_amc_init,
    .instance_finalize = ipod_touch_amc_finalize,
    .class_init    = ipod_touch_amc_class_init,
};

static void ipod_touch_amc_register_types(void)
{
    type_register_static(&ipod_touch_amc_info);
}

type_init(ipod_touch_amc_register_types)
