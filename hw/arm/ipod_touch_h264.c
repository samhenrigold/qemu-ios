#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "migration/qemu-file-types.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "trace.h"
#ifdef IT_AVCODEC_AUDIO_ONLY    /* no H.264 decoder: this device is, and saves, what a build without FFmpeg's does */
#undef IT_HAVE_AVCODEC
#endif
#ifdef IT_HAVE_AVCODEC
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>

#endif
#ifdef EMSCRIPTEN               /* the browser's VideoDecoder, whatever FFmpeg is there for the sound */
#define H264_WEB
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#endif
#if defined(IT_HAVE_AVCODEC) || defined(H264_WEB)
#define H264_DECODER
#endif

/* Experimental 7E18 M2H264 bit reader and native progressive I/P
 * reconstruction. The machine h264-decode option must be explicitly enabled. */
typedef struct IPodH264State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x4000 / 4];
    GByteArray *rbsp;
    unsigned bit;
    bool exhausted;
    qemu_irq irq;
    bool irq_level;
    unsigned frame_num_bits; /* SPS frame_num width of the current picture */
#ifdef IT_HAVE_AVCODEC
    AVCodecContext *codec;
    AVFrame *frame;
#endif
#ifdef H264_WEB
    struct H264WebPicture *decoding; /* its interrupt is still to come, and 0x1000 reads 1 */
    unsigned web_pictures;           /* in the page's hands, given up by the guest or not */
    bool more_slices;                /* the guest has its interrupt, and the picture is not decoded yet */
    QEMUTimer *more_late;
#endif
#ifdef H264_DECODER
    bool partial;
    unsigned partial_start;
    uint32_t partial_key[3];
    uint32_t partial_references[16][2];
    unsigned partial_reference_count;
    GPtrArray *partial_slices;
    size_t partial_bytes;
#endif
} IPodH264State;

#ifdef H264_DECODER
typedef struct H264SoftwareSlice {
    uint32_t regs[0xd8 / 4], weights[32];
    unsigned references[16], bit;
    GByteArray *rbsp;
} H264SoftwareSlice;

static void h264_software_slice_free(gpointer opaque)
{
    H264SoftwareSlice *slice = opaque;
    g_byte_array_unref(slice->rbsp);
    g_free(slice);
}
#endif

static void h264_set_irq(IPodH264State *s, bool level)
{
    s->irq_level = level;
    if (level) qemu_irq_raise(s->irq);
    else qemu_irq_lower(s->irq);
}

static void h264_host_decoder_close(IPodH264State *s)
{
#ifdef IT_HAVE_AVCODEC
    avcodec_free_context(&s->codec);
    av_frame_free(&s->frame);
#endif
}

static void h264_decoder_close(IPodH264State *s)
{
    h264_host_decoder_close(s);
#ifdef H264_WEB
    s->decoding = NULL;
    s->more_slices = false;
#endif
#ifdef H264_DECODER
    s->partial = false;
    g_clear_pointer(&s->partial_slices, g_ptr_array_unref);
    s->partial_bytes = 0;
#endif
}

static uint32_t h264_bits(IPodH264State *s, unsigned count)
{
    uint32_t value = 0;
    if (count > 32 || s->bit > s->rbsp->len * 8 ||
        count > s->rbsp->len * 8 - s->bit) {
        if (!s->exhausted) {
            warn_report("H264: bitstream read beyond input");
        }
        s->exhausted = true;
        return 0;
    }
    for (unsigned i = 0; i < count; i++, s->bit++) {
        value = (value << 1) |
            ((s->rbsp->data[s->bit / 8] >> (7 - s->bit % 8)) & 1);
    }
    return value;
}

static void h264_nal(IPodH264State *s)
{
    uint64_t base = (uint64_t)(s->regs[0x1200 / 4] & 0x3fffff) << 10;
    uint32_t start = s->regs[0x180c / 4] & 0x7fffff;
    uint32_t end = s->regs[0x1810 / 4] & 0x7fffff;
    g_autofree uint8_t *input = NULL;
    s->bit = 0;
    s->exhausted = false;
    g_byte_array_set_size(s->rbsp, 0);
    s->regs[0x1628 / 4] = 0x100; /* ready, invalid NAL type on DMA failure */
    if (end <= start || end - start > 4 * 1024 * 1024 ||
        base + start < 0x08000000 || base + end > 0x10000000) {
        return;
    }
    input = g_malloc(end - start);
    if (address_space_read(&address_space_memory, base + start,
                          MEMTXATTRS_UNSPECIFIED, input, end - start)) {
        return;
    }
    /* The driver supplies one NAL, after the container's length prefix.
     * 0x1628 reports nal_ref_idc/type and consumes its one-byte header. */
    s->regs[0x1628 / 4] |= input[0] & 0x7f;
    unsigned zeros = 0;
    for (unsigned i = 1; i < end - start; i++) {
        if (zeros == 2 && input[i] == 3) {
            zeros = 0;
            continue;
        }
        g_byte_array_append(s->rbsp, input + i, 1);
        zeros = input[i] == 0 ? MIN(zeros + 1, 2) : 0;
    }
}

#ifdef H264_DECODER
/* Build a coded NAL from parsed hardware fields. The macroblock payload is
 * preserved bit-for-bit; original software-only SPS/PPS IDs are irrelevant. */
static void h264_put(uint8_t *buf, unsigned *bit, uint32_t value, unsigned n)
{
    for (unsigned i = n; i; i--, (*bit)++) {
        buf[*bit / 8] |= ((value >> (i - 1)) & 1) << (7 - *bit % 8);
    }
}

static void h264_ue(uint8_t *buf, unsigned *bit, unsigned value)
{
    unsigned n = 32 - clz32(value + 1);
    h264_put(buf, bit, 0, n - 1);
    h264_put(buf, bit, value + 1, n);
}

static void h264_se(uint8_t *buf, unsigned *bit, int value)
{
    h264_ue(buf, bit, value <= 0 ? -2 * value : 2 * value - 1);
}

/* Widen a u(v) field in place by n leading zero bits (bits pos.. shift up). */
static void h264_insert_zeros(uint8_t *buf, unsigned pos, unsigned n, unsigned *total)
{
    for (unsigned i = *total; i-- > pos;) {
        unsigned v = (buf[i / 8] >> (7 - i % 8)) & 1, j = i + n;
        buf[j / 8] = (buf[j / 8] & ~(0x80 >> (j % 8))) | (v << (7 - j % 8));
    }
    for (unsigned i = pos; i < pos + n; i++) buf[i / 8] &= ~(0x80 >> (i % 8));
    *total += n;
}

static GByteArray *h264_escape(uint8_t *buf, unsigned bit)
{
    GByteArray *nal = g_byte_array_new();
    unsigned zeros = 0;
    for (unsigned i = 0; i < (bit + 7) / 8; i++) {
        if (zeros == 2 && buf[i] <= 3) {
            uint8_t escape = 3;
            g_byte_array_append(nal, &escape, 1);
            zeros = 0;
        }
        g_byte_array_append(nal, buf + i, 1);
        zeros = buf[i] == 0 ? zeros + 1 : 0;
    }
    return nal;
}

static GByteArray *h264_pps(int chroma, bool cabac, bool weighted,
                             bool constrained, unsigned id)
{
    uint8_t config[64] = {0};
    unsigned bit = 0;
    h264_put(config, &bit, 0x68, 8);
    h264_ue(config, &bit, id); h264_ue(config, &bit, 0);
    h264_put(config, &bit, cabac, 1);
    h264_put(config, &bit, 0, 1); /* no bottom-field POC */
    h264_ue(config, &bit, 0); /* one slice group */
    h264_ue(config, &bit, 0); h264_ue(config, &bit, 0);
    h264_put(config, &bit, weighted, 1);
    h264_put(config, &bit, 0, 2); /* no B weighting */
    h264_se(config, &bit, 0); h264_se(config, &bit, 0);
    h264_se(config, &bit, chroma);
    /* Deblocking control present, constrained intra flag, no redundant count. */
    h264_put(config, &bit, 4 | (constrained << 1), 3);
    h264_put(config, &bit, 1, 1);
    return h264_escape(config, bit);
}

static bool h264_planes(IPodH264State *s, uint32_t slots, unsigned bytes,
                        uint32_t *y, uint32_t *uv)
{
    /* 0x106c and the L0 table contain Y/C address-register indices. */
    if (slots & ~0x7f7fu) {
        return false; /* field tags are not progressive frame addresses */
    }
    uint64_t ya = (uint64_t)s->regs[0x1200 / 4 + (slots & 127)] << 10;
    uint64_t ca = (uint64_t)s->regs[0x1200 / 4 + ((slots >> 8) & 127)] << 10;
    if (ya < 0x08000000 || ca < 0x08000000 || ya + bytes > 0x10000000 ||
        ca + bytes / 2 > 0x10000000) {
        return false;
    }
    *y = ya; *uv = ca;
    return true;
}

typedef struct H264References {
    unsigned count;
    unsigned indices[16];
    unsigned list[16];
} H264References;

/* The picture's width and height in macroblocks are the guest's: 1..128 each
 * (2048 pixels), so every size computed from them stays far from wrapping. */
static bool h264_size_ok(IPodH264State *s)
{
    unsigned mw = s->regs[0x1030 / 4], mh = s->regs[0x1034 / 4];
    return mw && mw <= 128 && mh && mh <= 128;
}

static bool h264_references(IPodH264State *s, H264References *refs)
{
    uint32_t y[16], uv[16];
    unsigned active = s->regs[0x1040 / 4] + 1;
    unsigned bytes = s->regs[0x1030 / 4] * s->regs[0x1034 / 4] * 256;
    refs->count = 0;
    if (!active || active > 16 || !h264_size_ok(s)) return false;
    for (unsigned i = 0; i < active; i++) {
        uint32_t ry, ruv;
        if (!h264_planes(s, s->regs[0x100 / 4 + i], bytes, &ry, &ruv)) return false;
        unsigned j;
        for (j = 0; j < refs->count; j++) {
            if (y[j] == ry && uv[j] == ruv) break;
        }
        refs->list[i] = j;
        if (j == refs->count) {
            y[j] = ry; uv[j] = ruv;
            refs->indices[j] = i;
            refs->count++;
        }
    }
    return true;
}

static bool h264_slice_nals(IPodH264State *s, GByteArray **sps,
                            GByteArray **pps, GByteArray **slice,
                            const H264References *reference_map,
                            unsigned *pcm_bit_offset)
{
    uint8_t config[64] = {0};
    unsigned bit = 0, width = s->regs[0x1030 / 4], height = s->regs[0x1034 / 4];
    int chroma = ((s->regs[0x1024 / 4] & 31) ^ 16) - 16;
    int qp = s->regs[0x1028 / 4];
    unsigned deblock = s->regs[0x105c / 4];
    int alpha = s->regs[0x1060 / 4], beta = s->regs[0x1064 / 4];
    unsigned type = s->regs[0x102c / 4], refs = s->regs[0x1040 / 4] + 1;
    unsigned cabac = s->regs[0x1020 / 4], cabac_init = s->regs[0x10cc / 4];
    unsigned weighted = s->regs[0x104c / 4];
    unsigned luma_denom = s->regs[0x1054 / 4], chroma_denom = s->regs[0x1058 / 4];
    /* Progressive I/P slices. B/field pictures need additional state mapped. */
    if (!width || !height || width > 128 || height > 128 ||
        (type != 0 && type != 2) || cabac > 1 || cabac_init > 2 ||
        (type == 0 && (!refs || refs > 16)) || weighted > 1 ||
        (type == 0 && weighted && (luma_denom > 7 || chroma_denom > 7)) ||
        s->regs[0x100c / 4] != 1 || s->regs[0x1010 / 4] ||
        s->regs[0x1018 / 4] > 1 || s->regs[0x1038 / 4] >= height ||
        s->regs[0x103c / 4] >= width ||
        s->regs[0x10d4 / 4] != 2 || qp < 0 || qp > 51 ||
        chroma < -12 || chroma > 12 || deblock > 2 ||
        alpha < -12 || alpha > 12 || beta < -12 || beta > 12 ||
        alpha % 2 || beta % 2 ||
        s->exhausted || s->bit >= s->rbsp->len * 8) {
        return false;
    }
    H264References references = {0};
    if (reference_map) references = *reference_map;
    else if (type == 0 && !h264_references(s, &references)) return false;
    bool idr = type == 2 && !references.count;
    /* CAVLC I_PCM padding follows the NAL's byte alignment, so the payload
     * must keep its alignment after header replacement. Without a decoder
     * option carrying the original alignment (pcm_bit_offset == NULL), widen
     * frame_num (5..12 bits) until the synthetic header preserves it, unless
     * the picture's first slice has set the width. The
     * offset path keeps 16-bit frame numbers for retained/replayed slices.
     * shortcut: I_PCM in a later CAVLC slice then loses its alignment, pad
     * those headers another way if an encoder is found that does this. */
    unsigned frame_num_bits = pcm_bit_offset ? 16 : s->frame_num_bits ? s->frame_num_bits : 5;
    bool widen = !pcm_bit_offset && !s->frame_num_bits;
    *pps = h264_pps(chroma, cabac, weighted, s->regs[0x1018 / 4], 0);
    g_autofree uint8_t *picture = g_malloc0(s->rbsp->len + 512);
    h264_put(picture, &bit, idr ? 0x65 : 0x41, 8);
    h264_ue(picture, &bit, s->regs[0x1038 / 4] * width + s->regs[0x103c / 4]);
    h264_ue(picture, &bit, type);
    h264_ue(picture, &bit, 0);
    unsigned frame_num_pos = bit;
    h264_put(picture, &bit, idr ? 0 : references.count, frame_num_bits);
    if (idr) h264_ue(picture, &bit, 0);
    if (type == 0) {
        h264_put(picture, &bit, 1, 1); /* override active L0 count */
        h264_ue(picture, &bit, refs - 1);
        /* Weighted prediction may repeat a picture in L0. Seeding duplicates
         * as different pictures changes deblocking reference identity even
         * though the pixel planes are identical. Reorder the unique DPB into
         * the guest's actual list, including repeated entries. */
        bool reordered = references.count != refs;
        for (unsigned i = 0; i < refs; i++) reordered |= references.list[i] != i;
        h264_put(picture, &bit, reordered, 1);
        if (reordered) {
            int previous = references.count;
            for (unsigned i = 0; i < refs; i++) {
                int next = references.count - 1 - references.list[i];
                int delta = previous - next;
                h264_ue(picture, &bit, delta < 0 ? 1 : 0);
                h264_ue(picture, &bit, delta ? abs(delta) - 1 : 65535);
                previous = next;
            }
            h264_ue(picture, &bit, 3);
        }
        if (weighted) {
            h264_ue(picture, &bit, luma_denom);
            h264_ue(picture, &bit, chroma_denom);
            for (unsigned i = 0; i < refs; i++) {
                uint32_t luma = s->regs[0x400 / 4 + i];
                uint32_t chroma = s->regs[0x480 / 4 + i];
                bool luma_default = luma == (1u << luma_denom);
                uint32_t cw = 1u << chroma_denom;
                bool chroma_default = chroma == (cw | (cw << 16));
                h264_put(picture, &bit, !luma_default, 1);
                if (!luma_default) {
                    h264_se(picture, &bit, (int8_t)luma);
                    h264_se(picture, &bit, (int8_t)(luma >> 8));
                }
                h264_put(picture, &bit, !chroma_default, 1);
                if (!chroma_default) {
                    for (unsigned ch = 0; ch < 2; ch++) {
                        h264_se(picture, &bit, (int8_t)(chroma >> (ch * 16)));
                        h264_se(picture, &bit, (int8_t)(chroma >> (ch * 16 + 8)));
                    }
                }
            }
        }
    }
    h264_put(picture, &bit, 0, idr ? 2 : 1); /* reference marking */
    if (cabac && type != 2) {
        h264_ue(picture, &bit, cabac_init);
    }
    h264_se(picture, &bit, qp - 26);
    h264_ue(picture, &bit, deblock);
    if (deblock != 1) {
        /* 7E18 c05b3778/c05b3788 expand the syntax offsets for hardware. */
        h264_se(picture, &bit, alpha / 2); h264_se(picture, &bit, beta / 2);
    }
    /* Retain the RBSP stop bit, replacing only its byte-alignment padding. */
    unsigned payload = s->bit, end = s->rbsp->len * 8;
    if (pcm_bit_offset) {
        *pcm_bit_offset = cabac ? 0 : (payload - bit) & 7;
    } else if (widen && !cabac && ((payload - bit) & 7)) {
        unsigned pad = (payload - bit) & 7;
        h264_insert_zeros(picture, frame_num_pos, pad, &bit);
        frame_num_bits += pad;
    }
    s->frame_num_bits = frame_num_bits;
    unsigned sps_bit = 0;
    h264_put(config, &sps_bit, 0x67, 8);
    h264_put(config, &sps_bit, (cabac || weighted) ? 77 : 66, 8); /* Main/Baseline */
    h264_put(config, &sps_bit, (cabac || weighted) ? 0x40 : 0xc0, 8);
    h264_put(config, &sps_bit, 51, 8);
    h264_ue(config, &sps_bit, 0); /* SPS ID */
    h264_ue(config, &sps_bit, frame_num_bits - 4);
    h264_ue(config, &sps_bit, 2); /* decode-order POC */
    h264_ue(config, &sps_bit, 16); /* hardware L0 references, seeded losslessly */
    h264_put(config, &sps_bit, 0, 1);
    h264_ue(config, &sps_bit, width - 1);
    h264_ue(config, &sps_bit, height - 1);
    h264_put(config, &sps_bit, 6, 3); /* frame-only, direct8x8, no crop */
    if (pcm_bit_offset) {
        h264_put(config, &sps_bit, 1, 2); /* no VUI */
    } else {
        /* VUI: video_full_range_flag, 9 bits from the end, and nothing else. */
        h264_put(config, &sps_bit, 0x9b, 8); h264_put(config, &sps_bit, 1, 8);
    }
    *sps = h264_escape(config, sps_bit);
    if (cabac) {
        while (bit % 8) {
            h264_put(picture, &bit, 1, 1);
        }
        payload = (payload + 7) & ~7;
    }
    while (!cabac && end > s->bit && !(s->rbsp->data[(end - 1) / 8] & (1 << (7 - (end - 1) % 8)))) {
        end--;
    }
    for (unsigned i = payload; i < end; i++) {
        h264_put(picture, &bit, (s->rbsp->data[i / 8] >> (7 - i % 8)) & 1, 1);
    }
    *slice = h264_escape(picture, bit);
    return true;
}

static GByteArray *h264_reference_pixels(IPodH264State *s, uint32_t y,
                                        uint32_t uv, unsigned frame)
{
    if (!h264_size_ok(s)) {
        return NULL;
    }
    unsigned width = MIN(s->regs[0x1030 / 4], 128) * 16, height = MIN(s->regs[0x1034 / 4], 128) * 16;
    unsigned bytes = width * height;
    g_autofree uint8_t *pixels = g_malloc(bytes * 3 / 2);
    if (address_space_read(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED, pixels, bytes) ||
        address_space_read(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED,
                           pixels + bytes, bytes / 2)) {
        return NULL;
    }
    /* Native decoders hide their reference-picture buffers. Seed them with
     * lossless I_PCM pictures from the actual guest DMA planes, in L0 order.
     * This avoids an invented second DPB with stale guest ownership. P frames
     * need reference pixels only; B-direct motion vectors are not covered. */
    g_autofree uint8_t *picture = g_malloc0(bytes * 3 / 2 + bytes / 128 + 128);
    unsigned bit = 0;
    h264_put(picture, &bit, frame ? 0x41 : 0x65, 8);
    h264_ue(picture, &bit, 0); h264_ue(picture, &bit, 2);
    h264_ue(picture, &bit, s->regs[0x1020 / 4] ? 1 : 0);
    h264_put(picture, &bit, frame, s->frame_num_bits ? s->frame_num_bits : 16);
    if (!frame) {
        h264_ue(picture, &bit, 0); h264_put(picture, &bit, 0, 2);
    } else {
        h264_put(picture, &bit, 0, 1);
    }
    h264_se(picture, &bit, 0); h264_ue(picture, &bit, 1); /* no filtering */
    for (unsigned row = 0; row < height; row += 16) {
        for (unsigned col = 0; col < width; col += 16) {
            h264_ue(picture, &bit, 25); /* I_PCM */
            bit = (bit + 7) & ~7;
            for (unsigned r = 0; r < 16; r++, bit += 128) {
                memcpy(picture + bit / 8, pixels + (row + r) * width + col, 16);
            }
            for (unsigned ch = 0; ch < 2; ch++) {
                for (unsigned r = 0; r < 8; r++) {
                    for (unsigned c = 0; c < 8; c++, bit += 8) {
                        picture[bit / 8] = pixels[bytes + (row / 2 + r) * width + col + c * 2 + ch];
                    }
                }
            }
        }
    }
    h264_put(picture, &bit, 1, 1);
    return h264_escape(picture, bit);
}

static GByteArray *h264_replay_slice(IPodH264State *s, H264SoftwareSlice *job,
                                    GByteArray **sps, GByteArray **pps,
                                    unsigned *pcm_bit_offset)
{
    IPodH264State saved = {.rbsp = job->rbsp, .bit = job->bit};
    H264References references = {.count = s->partial_reference_count};
    GByteArray *slice = NULL;
    saved.frame_num_bits = s->frame_num_bits;
    memcpy(saved.regs + 0x1000 / 4, job->regs, sizeof(job->regs));
    memcpy(saved.regs + 0x400 / 4, job->weights, 16 * sizeof(uint32_t));
    memcpy(saved.regs + 0x480 / 4, job->weights + 16, 16 * sizeof(uint32_t));
    memcpy(references.list, job->references, sizeof(references.list));
    if (!h264_slice_nals(&saved, sps, pps, &slice, &references,
                         pcm_bit_offset)) return NULL;
    s->frame_num_bits = saved.frame_num_bits;
    return slice;
}

/* Keeps the started slice with those of its picture. False for one that is no part of it, or that no decoder here takes. */
static bool h264_collect_slice(IPodH264State *s)
{
    uint32_t y, uv, key[3];
    unsigned mw = s->regs[0x1030 / 4], mh = s->regs[0x1034 / 4];
    if (!mw || mw > 128 || !mh || mh > 128) return false;
    unsigned bytes = mw * mh * 256;
    unsigned first = s->regs[0x1038 / 4] * mw + s->regs[0x103c / 4];
    unsigned type = s->regs[0x102c / 4];
    unsigned refs = type == 0 ? s->regs[0x1040 / 4] + 1 : 0;
    if ((type != 0 && type != 2) || (type == 0 && (!refs || refs > 16))) return false;
    if (!h264_planes(s, s->regs[0x106c / 4], bytes, &y, &uv)) return false;
    key[0] = y; key[1] = uv;
    key[2] = mw | (mh << 8) | ((s->regs[0x1024 / 4] & 31) << 16) |
             (s->regs[0x1020 / 4] << 21) | (s->regs[0x104c / 4] << 22) |
             (s->regs[0x1018 / 4] << 23);
    if (first && (!s->partial || first <= s->partial_start ||
                  memcmp(key, s->partial_key, sizeof(key)))) return false;
    H264References references = {0};
    if (!first) {
        s->partial_reference_count = 0;
        s->partial_bytes = 0;
        if (!s->partial_slices) {
            s->partial_slices = g_ptr_array_new_with_free_func(h264_software_slice_free);
        }
        g_ptr_array_set_size(s->partial_slices, 0);
        memcpy(s->partial_key, key, sizeof(key));
    }
    for (unsigned i = 0; i < refs; i++) {
        uint32_t ry, ruv;
        if (!h264_planes(s, s->regs[0x100 / 4 + i], bytes, &ry, &ruv)) return false;
        unsigned j;
        for (j = 0; j < s->partial_reference_count; j++) {
            if (ry == s->partial_references[j][0] &&
                ruv == s->partial_references[j][1]) break;
        }
        if (j == s->partial_reference_count) {
            if (j == 16) return false;
            s->partial_references[j][0] = ry;
            s->partial_references[j][1] = ruv;
            s->partial_reference_count++;
        }
        references.list[i] = j;
    }
    size_t retained = sizeof(H264SoftwareSlice) + s->rbsp->len;
    if (retained > 64 * 1024 * 1024 - s->partial_bytes) return false;
    H264SoftwareSlice *job = g_new0(H264SoftwareSlice, 1);
    memcpy(job->regs, s->regs + 0x1000 / 4, sizeof(job->regs));
    memcpy(job->weights, s->regs + 0x400 / 4, 16 * sizeof(uint32_t));
    memcpy(job->weights + 16, s->regs + 0x480 / 4, 16 * sizeof(uint32_t));
    memcpy(job->references, references.list, sizeof(job->references));
    job->bit = s->bit;
    job->rbsp = g_byte_array_sized_new(s->rbsp->len);
    g_byte_array_append(job->rbsp, s->rbsp->data, s->rbsp->len);
    g_ptr_array_add(s->partial_slices, job);
    s->partial_bytes += retained;
    s->partial_start = first;
    return true;
}

/* A finished picture into guest memory. */
static bool h264_store_picture(uint32_t y, uint32_t uv, const uint8_t *pixels, unsigned bytes)
{
    if (address_space_write(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED, pixels, bytes) ||
        address_space_write(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED, pixels + bytes, bytes / 2)) return false;
    const char *dump_path = getenv("IT_VIDEO_DUMP");
    FILE *dump = dump_path ? fopen(dump_path, "ab") : NULL;
    if (dump) {
        if (fwrite(pixels, 1, bytes * 3 / 2, dump) != bytes * 3 / 2) {
            warn_report("H264: diagnostic frame dump failed");
        }
        fclose(dump);
    }
    return true;
}
#endif

#ifdef IT_HAVE_AVCODEC
/* One hardware job is one slice. libavcodec's chunk mode retains a partial
 * picture between jobs; a single-slice picture completes in its own job.
 * ponytail: commit DMA on picture completion. Replay only when a later slice
 * adds a reference; retain at most 64 MiB of slice data per picture. An external
 * reference-buffer backend would remove replay and allow per-slice DMA. */
static int h264_software_packet(IPodH264State *s, const GByteArray *nal,
                                unsigned pcm_bit_offset)
{
    if (av_opt_set_int(s->codec->priv_data, "cavlc_pcm_bit_offset",
                       pcm_bit_offset, 0) < 0) return -1;
    AVPacket *packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, nal->len + 4) < 0) {
        av_packet_free(&packet);
        return -1;
    }
    memcpy(packet->data, "\0\0\0\1", 4);
    memcpy(packet->data + 4, nal->data, nal->len);
    int err = avcodec_send_packet(s->codec, packet);
    av_packet_free(&packet);
    if (err < 0) return -1;
    err = avcodec_receive_frame(s->codec, s->frame);
    if (err == AVERROR(EAGAIN)) return 0;
    if (err < 0 || (s->frame->flags & AV_FRAME_FLAG_CORRUPT) ||
        s->frame->decode_error_flags) return -1;
    return 1;
}

static bool h264_decode_software(IPodH264State *s)
{
    g_autoptr(GByteArray) sps = NULL, pps = NULL, slice = NULL;
    g_autofree uint8_t *pixels = NULL;
    unsigned pcm_bit_offset;
    unsigned first = s->regs[0x1038 / 4] * s->regs[0x1030 / 4] + s->regs[0x103c / 4];
    unsigned previous_count = s->partial_reference_count;
    if (!h264_collect_slice(s)) goto fail;
    unsigned width = s->regs[0x1030 / 4] * 16, height = s->regs[0x1034 / 4] * 16, bytes = width * height;
    unsigned references = s->partial_reference_count;
    slice = h264_replay_slice(s, s->partial_slices->pdata[s->partial_slices->len - 1],
                              &sps, &pps, &pcm_bit_offset);
    if (!slice) goto fail;
    bool recreate = !s->codec;
    if (recreate) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!codec) goto fail;
        s->codec = avcodec_alloc_context3(codec);
        s->frame = av_frame_alloc();
        if (!s->codec || !s->frame) goto fail;
        s->codec->thread_count = 1;
        s->codec->flags2 |= AV_CODEC_FLAG2_CHUNKS;
        s->codec->err_recognition = AV_EF_EXPLODE;
        /* Keep macroblock coverage checks. The packaged FFmpeg chunk fix
         * defers concealment until picture completion, not each slice. */
        if (av_opt_set_int(s->codec->priv_data, "enable_er", 1, 0) < 0 ||
            avcodec_open2(s->codec, codec, NULL) < 0) goto fail;
    }
    if (recreate || !first || references != previous_count) {
        avcodec_flush_buffers(s->codec);
        av_frame_unref(s->frame);
        if (h264_software_packet(s, sps, 0) != 0 ||
            h264_software_packet(s, pps, 0) != 0) goto fail;
        if (s->regs[0x1020 / 4]) {
            g_autoptr(GByteArray) seed_pps = h264_pps(0, false, false, false, 1);
            if (h264_software_packet(s, seed_pps, 0) != 0) goto fail;
        }
        /* Guest DMA owns every reference. Start each
         * picture with an IDR and seed the active L0 list from its real planes. */
        for (unsigned i = 0; i < references; i++) {
            unsigned index = references - 1 - i;
            g_autoptr(GByteArray) ref = h264_reference_pixels(s,
                s->partial_references[index][0], s->partial_references[index][1], i);
            if (!ref || h264_software_packet(s, ref, 0) != 1) goto fail;
            av_frame_unref(s->frame);
        }
        for (unsigned i = 0; i + 1 < s->partial_slices->len; i++) {
            unsigned replay_offset;
            g_autoptr(GByteArray) replay_sps = NULL, replay_pps = NULL;
            g_autoptr(GByteArray) replay = h264_replay_slice(s,
                s->partial_slices->pdata[i], &replay_sps, &replay_pps, &replay_offset);
            if (!replay || h264_software_packet(s, replay, replay_offset) != 0) goto fail;
        }
    }
    int complete = h264_software_packet(s, slice, pcm_bit_offset);
    if (complete < 0) goto fail;
    s->partial = !complete;
    if (!complete) return true;
    g_ptr_array_set_size(s->partial_slices, 0);
    s->partial_bytes = 0;
    AVFrame *frame = s->frame;
    if (frame->format != AV_PIX_FMT_YUV420P || frame->width != width ||
        frame->height != height || frame->linesize[0] < width ||
        frame->linesize[1] < width / 2 || frame->linesize[2] < width / 2) goto fail;
    pixels = g_malloc(bytes * 3 / 2); /* bounded: h264_collect_slice refuses more than 128 macroblocks a side */
    for (unsigned row = 0; row < height; row++) {
        memcpy(pixels + row * width, frame->data[0] + row * frame->linesize[0], width);
    }
    for (unsigned row = 0; row < height / 2; row++) {
        for (unsigned x = 0; x < width / 2; x++) {
            pixels[bytes + row * width + x * 2] = frame->data[1][row * frame->linesize[1] + x];
            pixels[bytes + row * width + x * 2 + 1] = frame->data[2][row * frame->linesize[2] + x];
        }
    }
    if (!h264_store_picture(s->partial_key[0], s->partial_key[1], pixels, bytes)) goto fail;
    av_frame_unref(frame);
    return true;
fail:
    h264_decoder_close(s);
    return false;
}
#endif

static void h264_done(IPodH264State *s, bool ok)
{
    s->regs[0x1074 / 4] = ok ? 1 : 2;
    s->regs[0x1070 / 4] = ok ?
        ((s->regs[0x1034 / 4] - 1) << 16) | (s->regs[0x1030 / 4] - 1) : 0;
    s->regs[0x1000 / 4] = 0;
    h264_set_irq(s, true);
}

#ifdef H264_WEB
/* A whole picture on its way through the page's VideoDecoder, which answers later: the guest gets its interrupt then. */
typedef struct H264WebPicture {
    IPodH264State *s;
    uint32_t y, uv, reference[2];
    unsigned width, height, count, range;
    bool told;                  /* the guest has its interrupt already (h264_more_slices) */
    int result;                 /* 1 decoded, 0 no decoder for this, -1 damaged */
    GByteArray *stream;
    uint32_t ends[17];          /* of the references, each a picture, and then this one */
    uint8_t *pixels;
} H264WebPicture;

enum { H264_WEB_PICTURES = 4 }; /* a guest that never waits for one gets errors beyond this */

/* One decoder, in a worker of its own: a picture leaves half a megabyte of garbage, and WebKit, which counts the whole
 * emulator into the heap of each thread that has its memory, let that grow by hundreds of megabytes before it
 * collected. Every picture starts with a key frame, so a damaged one leaves nothing behind, and one whose decoder the
 * browser took away meanwhile is asked of another. WebKit hands out full range and stretches what is not, Chrome keeps
 * what the stream says: whichever the frame has is what the next stream claims, and the values stay as they are. */
EM_JS(void, h264_web_page, (double picture, double stream, double ends, int count, double pixels, int width, int height, int range), {
  const worker = () => {
    const config = { codec: 'avc1.42C033', optimizeForLatency: true };
    let queue = Promise.resolve(), fullRange = false, supported, decoder, frame, turn, spare;
    const late = (ms) => new Promise((_, no) => setTimeout(() => no(new Error('late')), ms));
    const close = () => {
      if (decoder && decoder.state !== 'closed') decoder.close();
      frame?.close();
      decoder = frame = turn = null;
    };
    const decode = async ({ chunks, width, height, range }, mine) => {
      supported ||= globalThis.VideoDecoder ? await VideoDecoder.isConfigSupported(config) : { supported: false };
      if (!supported.supported) return null;
      if (turn !== mine) throw new Error('late');
      if (decoder?.state !== 'configured') {
        close();
        turn = mine;
        decoder = new VideoDecoder({ output: (next) => { frame?.close(); frame = next; }, error: () => {} });
        decoder.configure(config);
      }
      const flag = 0x80 >> (range & 7), luma = width * height;
      if (fullRange) chunks[0][range >> 3] |= flag;
      else chunks[0][range >> 3] &= ~flag;
      chunks.forEach((data, i) => decoder.decode(new EncodedVideoChunk({ type: i ? 'delta' : 'key', timestamp: i, data })));
      await decoder.flush();
      if (turn !== mine) throw new Error('late');
      const got = frame;
      frame = null;
      try {
        if (got?.timestamp !== chunks.length - 1 || got.visibleRect.width !== width || got.visibleRect.height !== height) throw new Error('no picture');
        if (got.colorSpace.fullRange !== fullRange) {
          fullRange = !fullRange;
          throw new Error('range');
        }
        const out = spare?.length === luma * 3 / 2 ? spare : new Uint8Array(luma * 3 / 2);
        spare = null;
        if (got.format === 'NV12') {
          await got.copyTo(out, { layout: [{ offset: 0, stride: width }, { offset: luma, stride: width }] });
        } else if (got.format === 'I420') {
          const planes = new Uint8Array(got.allocationSize());
          const [y, u, v] = await got.copyTo(planes);
          for (let row = 0; row < height; row++) out.set(planes.subarray(y.offset + row * y.stride, y.offset + row * y.stride + width), row * width);
          for (let row = 0, to = luma; row < height / 2; row++) {
            for (let x = 0; x < width / 2; x++) {
              out[to++] = planes[u.offset + row * u.stride + x];
              out[to++] = planes[v.offset + row * v.stride + x];
            }
          }
        } else throw new Error(`format ${got.format}`);
        return out;
      } finally {
        got?.close();
      }
    };
    const answer = async (asked) => {
      for (let tries = 0; tries < 3; tries++) {
        try {
          const out = await Promise.race([decode(asked, turn = {}), late(2000)]);
          return postMessage({ picture: asked.picture, result: out ? 1 : 0, out }, out ? [out.buffer] : []);
        } catch {
          close();
        }
      }
      postMessage({ picture: asked.picture, result: -1 });
    };
    setInterval(() => {  // include/qemu/collect.h
      try {
        for (let i = 0; i < 16; i++) new WebAssembly.Memory({ initial: 16384, maximum: 16384 });
      } catch {}
    }, 30000);
    onmessage = ({ data }) => {
      if (data.spare) spare = data.spare;
      else queue = queue.then(() => answer(data));
    };
  };

  const web = Module.h264 ||= { asked: new Map() };
  const done = (picture, result) => {
    web.asked.delete(picture);
    _h264_web_done(picture, result);
  };
  if (!web.worker) {
    web.worker = new Worker(URL.createObjectURL(new Blob([`(${worker})()`], { type: 'text/javascript' })));
    web.worker.onmessage = ({ data: { picture, result, out } }) => {
      if (!web.asked.has(picture)) return;
      if (out) {
        HEAPU8.set(out, web.asked.get(picture));
        web.worker.postMessage({ spare: out }, [out.buffer]);
      }
      done(picture, result);
    };
    web.worker.onerror = () => {
      web.failed = true;
      for (const picture of [...web.asked.keys()]) done(picture, 0);
    };
  }
  web.asked.set(picture, pixels);
  if (web.failed) return done(picture, 0);
  const chunks = Array.from({ length: count }, (_, i) => HEAPU8.slice(i ? stream + HEAPU32[ends / 4 + i - 1] : stream, stream + HEAPU32[ends / 4 + i]));
  web.worker.postMessage({ picture, chunks, width, height, range }, chunks.map(({ buffer }) => buffer));
});

static void h264_web_send(void *opaque)
{
    H264WebPicture *p = opaque;

    h264_web_page((uintptr_t)p, (uintptr_t)p->stream->data, (uintptr_t)p->ends, p->count, (uintptr_t)p->pixels,
                  p->width, p->height, p->range);
}

static void h264_start(IPodH264State *s);

static void h264_web_finish(void *opaque)
{
    H264WebPicture *p = opaque;
    IPodH264State *s = p->s;
    unsigned bytes = p->width * p->height;

    s->web_pictures--;
    if (s->decoding == p) {
        bool ok = p->result != 0;
        s->decoding = NULL;
        if (!ok) {
            warn_report_once("H264: this browser decodes no such video");
        } else if (p->result < 0) {     /* the picture before, or black */
            warn_report_once("H264: a damaged picture");
            memset(p->pixels, 16, bytes);
            memset(p->pixels + bytes, 128, bytes / 2);
            if (p->reference[0]) {
                address_space_read(&address_space_memory, p->reference[0], MEMTXATTRS_UNSPECIFIED, p->pixels, bytes);
                address_space_read(&address_space_memory, p->reference[1], MEMTXATTRS_UNSPECIFIED, p->pixels + bytes, bytes / 2);
            }
        }
        ok = ok && h264_store_picture(p->y, p->uv, p->pixels, bytes);
        if (!p->told) {
            h264_done(s, ok);
        } else {
            s->more_slices = false;
            if (s->regs[0x1000 / 4]) h264_start(s);     /* the next picture waited for this one */
        }
    }
    g_byte_array_unref(p->stream);
    g_free(p->pixels);
    g_free(p);
}

/* On the page's thread, which must not wait for the BQL. */
EMSCRIPTEN_KEEPALIVE void h264_web_done(double picture, int result);
EMSCRIPTEN_KEEPALIVE void h264_web_done(double picture, int result)
{
    H264WebPicture *p = (void *)(uintptr_t)picture;

    p->result = result;
    aio_bh_schedule_oneshot(qemu_get_aio_context(), h264_web_finish, p);
}

static void h264_web_nal(H264WebPicture *p, const GByteArray *nal)
{
    g_byte_array_append(p->stream, (const uint8_t *)"\0\0\0\1", 4);
    g_byte_array_append(p->stream, nal->data, nal->len);
}

/* The collected slices as one picture, behind the references they want. */
static bool h264_web_submit(IPodH264State *s, bool told)
{
    g_autoptr(GPtrArray) slices = g_ptr_array_new_with_free_func((GDestroyNotify)g_byte_array_unref);
    g_autoptr(GByteArray) sps = NULL, pps = NULL;
    unsigned references = s->partial_reference_count;
    H264WebPicture *p;

    /* By its first slice: the registers can be the next picture's already. */
    unsigned mw = s->partial_key[2] & 255, mh = s->partial_key[2] >> 8 & 255;
    const H264SoftwareSlice *first = s->partial_slices->pdata[0];
    /* shortcut: no CABAC (Main profile), which the iPod does not promise and no app of ours has: both engines decode
     * the whole stream as its first picture, and the references are CAVLC. Write their I_PCM in CABAC if it is wanted. */
    if (first->regs[0x20 / 4]) {
        warn_report_once("H264: no Main profile in the browser");
        return false;
    }
    if (s->web_pictures == H264_WEB_PICTURES || !mw || mw > 128 || !mh || mh > 128) return false;
    s->frame_num_bits = 0;
    for (unsigned i = 0; i < s->partial_slices->len; i++) {
        g_autoptr(GByteArray) slice_sps = NULL, slice_pps = NULL;
        GByteArray *slice = h264_replay_slice(s, s->partial_slices->pdata[i], &slice_sps, &slice_pps, NULL);
        if (!slice) return false;
        g_ptr_array_add(slices, slice);
        if (!i) {
            sps = g_steal_pointer(&slice_sps);
            pps = g_steal_pointer(&slice_pps);
        }
    }
    p = g_new0(H264WebPicture, 1);
    *p = (H264WebPicture){ .s = s, .y = s->partial_key[0], .uv = s->partial_key[1],
                           .width = mw * 16, .height = mh * 16, .told = told,
                           .stream = g_byte_array_new() };
    p->pixels = g_malloc(p->width * p->height * 3 / 2);
    p->range = (4 + sps->len) * 8 - ctz32(sps->data[sps->len - 1]) - 9;
    h264_web_nal(p, sps);
    h264_web_nal(p, pps);
    for (unsigned i = 0; i < references; i++) {
        uint32_t *at = s->partial_references[references - 1 - i];
        g_autoptr(GByteArray) reference = h264_reference_pixels(s, at[0], at[1], i);
        if (!reference) {
            g_byte_array_unref(p->stream);
            g_free(p->pixels);
            g_free(p);
            return false;
        }
        h264_web_nal(p, reference);
        p->ends[p->count++] = p->stream->len;
        memcpy(p->reference, at, sizeof(p->reference));
    }
    for (unsigned i = 0; i < slices->len; i++) h264_web_nal(p, slices->pdata[i]);
    p->ends[p->count++] = p->stream->len;
    s->decoding = p;
    s->web_pictures++;
    emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), h264_web_send, p);
    return true;
}

/* The browser does not say when a picture is complete, and FFmpeg does. Its slices lie behind each other in the guest's
 * memory as in the file, each after its length. Should they not, every slice is taken for the last and the picture
 * decoded again with each: right, only slower. What lies there by chance can look like a slice as well: then the
 * picture is decoded when the next one starts, before it, or after H264_WEB_LATE_MS. */
enum { H264_WEB_LATE_MS = 20 };
static bool h264_more_slices(IPodH264State *s)
{
    uint64_t at = ((uint64_t)(s->regs[0x1200 / 4] & 0x3fffff) << 10) + (s->regs[0x1810 / 4] & 0x7fffff);
    unsigned width = s->regs[0x1030 / 4], first = s->regs[0x1038 / 4] * width + s->regs[0x103c / 4], zeros = 0;
    uint8_t next[9];

    if (at + sizeof(next) > 0x10000000 ||
        address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, next, sizeof(next))) return false;
    uint32_t length = ldl_be_p(next), bits = ldl_be_p(next + 5);
    if (length < 2 || length > 4 * 1024 * 1024 || ((next[4] ^ s->regs[0x1628 / 4]) & 0xff)) return false;
    zeros = bits ? clz32(bits) : 32;
    if (zeros > 14) return false;
    unsigned start = (bits >> (31 - 2 * zeros)) - 1;
    return start > first && start < width * s->regs[0x1034 / 4];
}
static void h264_more_late(void *opaque)
{
    IPodH264State *s = opaque;
    if (s->more_slices && !s->decoding && !h264_web_submit(s, true)) s->more_slices = false;
}
#endif

static bool h264_decode(IPodH264State *s)
{
#ifdef IT_HAVE_AVCODEC
    return h264_decode_software(s);
#elif defined(H264_WEB)
    s->decoding = NULL;
    s->partial = h264_collect_slice(s);
    s->more_slices = s->partial && h264_more_slices(s);
    if (s->more_slices) timer_mod(s->more_late, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + H264_WEB_LATE_MS);
    if (s->partial && (s->more_slices || h264_web_submit(s, false))) return true;
    h264_decoder_close(s);
    return false;
#else
    warn_report_once("H264: built without libavcodec; the iPod touch 2G decodes no video");
    return false;
#endif
}

static void h264_start(IPodH264State *s)
{
#ifdef H264_WEB
    if (s->more_slices && !s->regs[0x1038 / 4] && !s->regs[0x103c / 4]) {   /* another picture: this one waits */
        if (s->decoding || h264_web_submit(s, true)) return;
    }
#endif
    bool ok = h264_decode(s);
#ifdef H264_WEB
    if (s->decoding) return;
#endif
    h264_done(s, ok);
}

static uint64_t h264_read(void *opaque, hwaddr addr, unsigned size)
{
    IPodH264State *s = opaque;
    uint32_t value = s->regs[addr / 4];
    if (addr >= 0x1400 && addr < 0x1480) {
        unsigned count = (addr - 0x1400) / 4;
        value = h264_bits(s, count ? count : 32);
    } else if (addr == 0x1480) {
        /* 7E18 c05b64ac peeks for rbsp_trailing_bits before optional PPS
         * extensions. The lookahead is zero-padded and never consumes data. */
        unsigned saved = s->bit;
        unsigned count = saved < s->rbsp->len * 8 ?
            MIN(32, s->rbsp->len * 8 - saved) : 0;
        value = count ? h264_bits(s, count) : 0;
        if (count && count < 32) value <<= 32 - count;
        s->bit = saved;
    }
    trace_ipod_touch_h264_read(addr, value);
    return value;
}

static void h264_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    IPodH264State *s = opaque;
    trace_ipod_touch_h264_write(addr, value, s->bit);
    if (addr == 0x1074) {
        s->regs[addr / 4] &= ~value;
    } else {
        s->regs[addr / 4] = value;
    }
    if (addr == 0x1004) {
        /* 7E18 initializes the whole engine with 0x7ff. The 0x0c reset used
         * between NALs must preserve a picture assembled across slice jobs. */
        if ((value & 0x7ff) == 0x7ff) h264_decoder_close(s);
        s->regs[addr / 4] = 0; /* software reset bits self-clear */
    } else if (addr == 0x10c0 && value == 0) {
        h264_set_irq(s, false);
    } else if (addr == 0x1000 && value == 1) {
        h264_start(s);
    } else if (addr == 0x1600 && (value & 0x801) == 0x801) {
        h264_nal(s);
    } else if (addr == 0x1078 && (value == 1 || value == 3)) {
        /* Exp-Golomb look-ahead. c05b1bd8/c05b22a8 consume the reported
         * bits through the ordinary window, even for an inline result. */
        unsigned saved = s->bit, zeros = 0;
        while (zeros < 32 && !h264_bits(s, 1) && !s->exhausted) {
            zeros++;
        }
        if (s->exhausted || zeros == 32) {
            s->regs[0x107c / 4] = 0x80;
        } else if (zeros >= 12) {
            s->regs[0x107c / 4] = 0xc0 | zeros;
        } else {
            uint32_t code = (1u << zeros) - 1 + h264_bits(s, zeros);
            if (value == 3) {
                code = (code & 1) ? (code + 1) / 2 : -(code / 2);
            }
            s->regs[0x107c / 4] = (code << 8) | 0x80 | (zeros * 2 + 1);
        }
        s->bit = saved;
    }
}

static const MemoryRegionOps h264_ops = {
    .read = h264_read,
    .write = h264_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void h264_reset(DeviceState *dev)
{
    IPodH264State *s = (IPodH264State *)dev;
    h264_decoder_close(s);
    memset(s->regs, 0, sizeof(s->regs));
    g_byte_array_set_size(s->rbsp, 0);
    s->bit = 0;
    s->exhausted = false;
    h264_set_irq(s, false);
}

static void h264_init(Object *obj)
{
    IPodH264State *s = (IPodH264State *)obj;
    s->rbsp = g_byte_array_new();
#ifdef H264_WEB
    s->more_late = timer_new_ms(QEMU_CLOCK_VIRTUAL, h264_more_late, s);
#endif
    memory_region_init_io(&s->iomem, obj, &h264_ops, s, "h264", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void h264_finalize(Object *obj)
{
    h264_decoder_close((IPodH264State *)obj);
#ifdef H264_WEB
    timer_free(((IPodH264State *)obj)->more_late);
#endif
    g_byte_array_unref(((IPodH264State *)obj)->rbsp);
}

static int h264_put_rbsp(QEMUFile *f, void *pv, size_t size,
                         const VMStateField *field, JSONWriter *vmdesc)
{
    GByteArray *bytes = *(GByteArray **)pv;
    if (bytes->len > 4 * 1024 * 1024) return -E2BIG;
    qemu_put_be32(f, bytes->len);
    qemu_put_buffer(f, bytes->data, bytes->len);
    return qemu_file_get_error(f);
}

static int h264_get_rbsp(QEMUFile *f, void *pv, size_t size,
                         const VMStateField *field)
{
    GByteArray *bytes = *(GByteArray **)pv;
    uint32_t len = qemu_get_be32(f);
    if (len > 4 * 1024 * 1024) return -EINVAL;
    g_byte_array_set_size(bytes, len);
    if (qemu_get_buffer(f, bytes->data, len) != len) return -EIO;
    return qemu_file_get_error(f);
}

static const VMStateInfo vmstate_h264_rbsp = {
    .name = "h264-rbsp", .get = h264_get_rbsp, .put = h264_put_rbsp,
};

#ifdef H264_DECODER
/* Retain guest slice inputs, never native decoder objects. The existing replay
 * path rebuilds the decoder from these inputs and guest-owned reference planes. */
static int h264_put_slices(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field, JSONWriter *vmdesc)
{
    GPtrArray *slices = *(GPtrArray **)pv;
    unsigned count = slices ? slices->len : 0;
    if (count > 16384) return -E2BIG;
    qemu_put_be32(f, count);
    size_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        H264SoftwareSlice *slice = slices->pdata[i];
        total += sizeof(*slice) + slice->rbsp->len;
        if (total > 64 * 1024 * 1024) return -E2BIG;
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->regs); j++) qemu_put_be32(f, slice->regs[j]);
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->weights); j++) qemu_put_be32(f, slice->weights[j]);
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->references); j++) qemu_put_be32(f, slice->references[j]);
        qemu_put_be32(f, slice->bit);
        int result = h264_put_rbsp(f, &slice->rbsp, 0, NULL, NULL);
        if (result) return result;
    }
    return qemu_file_get_error(f);
}

static int h264_get_slices(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field)
{
    unsigned count = qemu_get_be32(f);
    if (count > 16384) return -EINVAL;
    g_autoptr(GPtrArray) slices = g_ptr_array_new_with_free_func(h264_software_slice_free);
    size_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        H264SoftwareSlice *slice = g_new0(H264SoftwareSlice, 1);
        slice->rbsp = g_byte_array_new();
        g_ptr_array_add(slices, slice);
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->regs); j++) slice->regs[j] = qemu_get_be32(f);
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->weights); j++) slice->weights[j] = qemu_get_be32(f);
        for (unsigned j = 0; j < G_N_ELEMENTS(slice->references); j++) {
            slice->references[j] = qemu_get_be32(f);
            if (slice->references[j] >= 16) return -EINVAL;
        }
        slice->bit = qemu_get_be32(f);
        int result = h264_get_rbsp(f, &slice->rbsp, 0, NULL);
        if (result) return result;
        total += sizeof(*slice) + slice->rbsp->len;
        if (total > 64 * 1024 * 1024 || slice->bit > slice->rbsp->len * 8) return -EINVAL;
    }
    if (qemu_file_get_error(f)) return qemu_file_get_error(f);
    g_clear_pointer((GPtrArray **)pv, g_ptr_array_unref);
    *(GPtrArray **)pv = g_steal_pointer(&slices);
    return 0;
}

static const VMStateInfo vmstate_h264_slices = {
    .name = "h264-slices", .get = h264_get_slices, .put = h264_put_slices,
};
#endif

static int h264_pre_load(void *opaque)
{
    IPodH264State *s = opaque;
    h264_decoder_close(s);
#ifdef H264_DECODER
    s->partial_start = 0;
    s->partial_reference_count = 0;
    memset(s->partial_key, 0, sizeof(s->partial_key));
    memset(s->partial_references, 0, sizeof(s->partial_references));
#endif
    return 0;
}

static int h264_post_load(void *opaque, int version_id)
{
    IPodH264State *s = opaque;
    if (s->bit > s->rbsp->len * 8) return -EINVAL;
#ifdef H264_DECODER
    if (s->partial_reference_count > 16 || s->partial_start >= 16384 ||
        (s->partial && (!s->partial_slices || !s->partial_slices->len)) ||
        (!s->partial && s->partial_slices && s->partial_slices->len)) return -EINVAL;
    s->partial_bytes = 0;
    for (unsigned i = 0; s->partial_slices && i < s->partial_slices->len; i++) {
        H264SoftwareSlice *slice = s->partial_slices->pdata[i];
        s->partial_bytes += sizeof(*slice) + slice->rbsp->len;
    }
#endif
    h264_host_decoder_close(s);
    h264_set_irq(s, s->irq_level);
#ifdef H264_WEB
    if (s->more_slices && !s->partial) return -EINVAL;
    if (s->more_slices) timer_mod(s->more_late, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + H264_WEB_LATE_MS);
    if (s->regs[0x1000 / 4] && s->more_slices) h264_start(s);
    else if (s->regs[0x1000 / 4] && !(s->partial && h264_web_submit(s, false))) h264_done(s, false);
#endif
    return 0;
}

#ifdef H264_DECODER
#define H264_PICTURE_FIELDS \
        VMSTATE_BOOL_V(partial, IPodH264State, 2), \
        VMSTATE_UINT32_V(partial_start, IPodH264State, 2), \
        VMSTATE_UINT32_ARRAY_V(partial_key, IPodH264State, 3, 2), \
        VMSTATE_UINT32_2DARRAY_V(partial_references, IPodH264State, 16, 2, 2), \
        VMSTATE_UINT32_V(partial_reference_count, IPodH264State, 2), \
        VMSTATE_SINGLE(partial_slices, IPodH264State, 2, vmstate_h264_slices, GPtrArray *)
#endif

#ifdef H264_WEB
/* Only within a picture, so that other states go on loading in a build without this, and its in this one. */
static bool h264_picture_needed(void *opaque)
{
    IPodH264State *s = opaque;
    return s->decoding || s->more_slices;
}

static const VMStateDescription h264_picture_vmstate = {
    .name = "ipod-h264/picture",
    .version_id = 2,
    .minimum_version_id = 2,
    .needed = h264_picture_needed,
    .fields = (const VMStateField[]) {
        H264_PICTURE_FIELDS,
        VMSTATE_BOOL(more_slices, IPodH264State),
        VMSTATE_END_OF_LIST()
    },
};
#endif

static const VMStateDescription h264_vmstate = {
    .name = "ipod-h264",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_load = h264_pre_load,
    .post_load = h264_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, IPodH264State, 0x4000 / 4),
        VMSTATE_UINT32(bit, IPodH264State),
        VMSTATE_BOOL(exhausted, IPodH264State),
        VMSTATE_BOOL(irq_level, IPodH264State),
        VMSTATE_SINGLE(rbsp, IPodH264State, 1, vmstate_h264_rbsp, GByteArray *),
#ifdef IT_HAVE_AVCODEC
        H264_PICTURE_FIELDS,
#endif
        VMSTATE_END_OF_LIST()
    },
#ifdef H264_WEB
    .subsections = (const VMStateDescription * const[]) { &h264_picture_vmstate, NULL },
#endif
};

static void h264_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &h264_vmstate;
    device_class_set_legacy_reset(dc, h264_reset);
}

static const TypeInfo h264_type = {
    .name = "ipodtouch.h264",
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodH264State),
    .instance_init = h264_init,
    .instance_finalize = h264_finalize,
    .class_init = h264_class_init,
};

static void h264_register(void)
{
    type_register_static(&h264_type);
}
type_init(h264_register)
