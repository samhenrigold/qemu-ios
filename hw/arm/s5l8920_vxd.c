/*
 * VXD (Imagination MSVDX with an MTX core), the H.264/MPEG-4 decoder of the
 * S5L8920 and A4 (AppleVXD375), also used by A6's AppleVXD390 driver.
 *
 * The MTX runs Imagination's DXVA firmware (BUILD_DXVA_FW1.00.10.0963 inside
 * AppleVXD375). This model doesn't run it: it plays its part (H) at the
 * firmware's interfaces, the comms area at +0x2fd8..+0x2fff and the two
 * message rings in MTX data RAM, which the host sees at +0x2000.
 *
 * Only H.264 decodes (s5l8920_vxd_h264.c); MPEG-4 renders complete without a
 * picture. IT_VXD_TRACE=FILE logs the conversation to FILE.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "qemu/bswap.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "s5l8920_vxd_h264.h"

#define TYPE_S5L8920_VXD "s5l8920.vxd"
OBJECT_DECLARE_SIMPLE_TYPE(S5L8920VXDState, S5L8920_VXD)

/* Core registers (offsets as in Imagination's MSVDX register map). */
#define MTX_ENABLE          0x000
#define MTX_KICK            0x080
#define MTX_RW_DATA         0x0f8
#define MTX_RW_REQUEST      0x0fc
#define   MTX_DREADY        0x80000000u
#define MTX_RAM_DATA        0x104
#define MTX_RAM_CONTROL     0x108
#define MTX_RAM_STATUS      0x10c
#define MTX_SYSC_CDMAS0     0x348
#define DMAC_COUNT          0x504
#define   DMAC_EN           0x10000
#define DMAC_IRQ_STAT       0x50c
#define   DMAC_FIN          0x20000
#define VXD_CONTROL         0x600
#define   VXD_SOFT_RESETS   0x11110100u
#define VXD_INT_STATUS      0x608
#define VXD_INT_CLEAR       0x60c
#define VXD_HOST_INT_ENABLE 0x610
#define   VXD_INT_MTX       0x4000
#define MTX_RAM_BANK        0x6f0

/* The comms area, as AppleVXD375 2.53.1 lays it out (MSVDXStart, sendMessage). */
#define COMMS_BASE          0x2000
#define COMMS_FLAGS         0x2fd8
#define COMMS_SIGNATURE     0x2fe0
#define   COMMS_SIGNATURE_VALUE 0xa5a5a5a5u
#define COMMS_TO_HOST_BUF   0x2fe4  /* byte offset from 0x2000 << 16 | size in words */
#define COMMS_TO_HOST_RD    0x2fe8
#define COMMS_TO_HOST_WR    0x2fec
#define COMMS_TO_MTX_BUF    0x2ff0
#define COMMS_TO_MTX_RD     0x2ff4
#define COMMS_TO_MTX_WR     0x2ffc

/* Where this firmware puts its rings (its choice; the host reads them back). */
#define TO_MTX_OFF          0x800
#define TO_MTX_WORDS        0x100
#define TO_HOST_OFF         0xc00
#define TO_HOST_WORDS       0xf0

#define MSG_PADDING         0x00
#define MSG_INIT            0x80
#define MSG_RENDER          0x81
#define   RENDER_NO_RESPONSE 0x0800 /* word 7 flags: no CMD_COMPLETED for this one */
#define   RENDER_HOST_INT   0x4000  /* word 7 flags: interrupt the host at its end (a picture's last slice) */
#define MSG_CMD_COMPLETED   0xc0

#define MTX_RAM_WORDS       0x10000

/*
 * A render completes after its decode time, not at once: the A4's VXD keeps up with 720p30 H.264 (108,000
 * macroblocks a second, about 9 us each). Each message costs 30 us to set up and a picture's last slice 8 us for
 * each of the picture's macroblocks (word 6 gives the picture's last one, not the slice's), one after another, as
 * the MTX takes its messages in order.
 */
#define VXD_SETUP_NS        30000
#define VXD_MB_NS           8000
#define VXD_PENDING         16
#define VXD_STREAMS         16
#define VXD_TARGETS         32

typedef struct VXDTarget {
    int64_t seq;
    uint32_t ptd, luma, chroma, stride;
} VXDTarget;

typedef struct VXDStream {
    VXDH264 *codec;
    uint32_t tag;
    uint64_t used;
    /* Reordered output belongs to this stream's original render buffer. */
    VXDTarget target[VXD_TARGETS];
    int64_t seq;
} VXDStream;

struct S5L8920VXDState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[0x1000 / 4];
    uint32_t comms[0x1000 / 4];
    uint32_t ram[2][MTX_RAM_WORDS];   /* code (MCMID 0x10..), data (0x18..) */
    VXDStream streams[VXD_STREAMS];
    uint64_t stream_clock;
    uint32_t ram_addr;                /* word address for MTX_RAM_DATA */
    QEMUTimer *done;                  /* the oldest pending render's end */
    uint32_t pending;                 /* renders decoded, not yet completed */
    uint32_t fence[VXD_PENDING];      /* their fences and ends, oldest first */
    bool compact[VXD_PENDING];       /* DEVA messages carry a 16-bit header fence */
    int64_t due[VXD_PENDING];
    int64_t busy_until;               /* when the last of them ends */
    FILE *trace;
    bool h2;                          /* "h2": the S5L8920's and S5L8922's block: its shorter row strides */
    bool a6;                          /* "a6": AppleVXD390's messages, streams and strides (s5l8950.c) */
};

static void vxd_streams_clear(S5L8920VXDState *s)
{
    for (unsigned i = 0; i < VXD_STREAMS; i++) {
        vxd_h264_free(s->streams[i].codec);
    }
    memset(s->streams, 0, sizeof(s->streams));
    s->stream_clock = 0;
}

static VXDStream *vxd_stream(S5L8920VXDState *s, uint32_t tag)
{
    VXDStream *oldest = &s->streams[0];
    for (unsigned i = 0; i < VXD_STREAMS; i++) {
        VXDStream *stream = &s->streams[i];
        if (stream->codec && stream->tag == tag) {
            stream->used = ++s->stream_clock;
            return stream;
        }
        if (!stream->codec || (oldest->codec && stream->used < oldest->used)) {
            oldest = stream;
        }
    }
    /* The firmware tags its page-directory word with a decoder context.
     * Translation masks the low bits; codec/reference state must retain them.
     * Camera Roll interleaves thumbnail IDRs with playback P pictures under
     * the same page directory. Sharing one DPB lets the former reset the latter.
     * Bound host state; an evicted idle stream resumes at its next IDR. */
    vxd_h264_free(oldest->codec);
    *oldest = (VXDStream){ .codec = vxd_h264_new(), .tag = tag,
                           .used = ++s->stream_clock };
    return oldest;
}

#define VXD_LOG(s, ...) do { if ((s)->trace) fprintf((s)->trace, "vxd: " __VA_ARGS__); } while (0)

static void vxd_update_irq(S5L8920VXDState *s)
{
    qemu_set_irq(s->irq, !!(s->regs[VXD_INT_STATUS / 4] & s->regs[VXD_HOST_INT_ENABLE / 4]));
}

static uint32_t *vxd_comms(S5L8920VXDState *s, hwaddr off)
{
    return &s->comms[(off - COMMS_BASE) / 4];
}

/* The MSVDX MMU: a two-level table, 4 KiB pages, valid bit 0 (PD from the message, as reg 0x694). */
static bool vxd_translate(uint32_t ptd, uint32_t va, hwaddr *pa)
{
    uint32_t pde = address_space_ldl_le(&address_space_memory, (ptd & ~0xfffu) + (va >> 22) * 4,
                                        MEMTXATTRS_UNSPECIFIED, NULL);
    if (!(pde & 1)) {
        return false;
    }
    uint32_t pte = address_space_ldl_le(&address_space_memory, (pde & ~0xfffu) + ((va >> 12) & 0x3ff) * 4,
                                        MEMTXATTRS_UNSPECIFIED, NULL);
    if (!(pte & 1)) {
        return false;
    }
    *pa = (pte & ~0xfffu) | (va & 0xfff);
    return true;
}

/* Guest memory through the MMU, a page at a time. */
static bool vxd_rw(uint32_t ptd, uint32_t va, void *buf, size_t len, bool write)
{
    uint8_t *p = buf;

    while (len) {
        hwaddr pa;
        size_t n = MIN(len, 0x1000 - (va & 0xfff));
        if (!vxd_translate(ptd, va, &pa) ||
            address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED, p, n, write) != MEMTX_OK) {
            return false;
        }
        p += n;
        va += n;
        len -= n;
    }
    return true;
}

#define VXD_BS_SEGS          64

/* What one render command buffer asks of the decoder (psb's DXVA command set). */
typedef struct VXDRender {
    uint32_t fe[5];          /* VEC H264 FE SPS0, PPS0, CUR_PIC0, SLICE0, SLICE1 */
    uint32_t sr_offset;
    uint32_t bs_va, bs_len;  /* the bitstream LLDMA, to the VEC shift register: its start, its total length */
    uint32_t seg_va[VXD_BS_SEGS], seg_len[VXD_BS_SEGS];   /* and its descriptors' pieces */
    unsigned segs;
    uint32_t size, mode, luma, chroma, row_stride;
} VXDRender;

#define CMD_REGVALPAIR_WRITE 0x1
#define CMD_RENDEC_WRITE     0x2
#define CMD_RENDEC_INLINE    0x5
#define CMD_COMPLETION       0x6
#define CMD_HEADER           0x7
#define CMD_HEADER_EXT       0x9
#define CMD_LLDMA            0xa
#define CMD_SR_SETUP         0xb
#define CMD_SLLDMA           0xc
#define VEC_H264_FE_SPS0     0x04800a00
#define LLDMA_PERIPH_SHIFTREG 0x820
#define LLDMA_LAST           0x80000000u
#define CMDS_DISPLAY_PICTURE_SIZE 0x1000   /* MSVDX_CMDS registers, as RENDEC chunks address them */
#define CMDS_OPERATING_MODE       0x1008
#define CMDS_LUMA_RECONSTRUCTED   0x100c
#define CMDS_CHROMA_RECONSTRUCTED 0x1010
#define CMDS_EXTENDED_ROW_STRIDE  0x1040

/* a6: the commands AppleVXD390 adds (extended header, inline rendec, context transfer); off, AppleVXD375's. */
static bool vxd_parse_commands(uint32_t ptd, uint32_t commands,
                                unsigned words, VXDRender *r, bool packed, bool a6)
{
    uint32_t d[8];
    if (!words || words > 0xffff) return false;
    g_autofree uint32_t *c = g_new0(uint32_t, words + 8);
    if (!vxd_rw(ptd, commands, c, words * 4, false)) {
        return false;
    }
    memset(r, 0, sizeof(*r));
    for (unsigned i = 0; i < words;) {
        unsigned n = c[i] & 0xfffff;
        switch (c[i] >> 28) {
        case CMD_HEADER:
            i += 5;
            break;
        case CMD_HEADER_EXT:
            if (!a6) { i++; break; }
            if (words - i < 8) return false;
            i += 8;
            break;
        case CMD_REGVALPAIR_WRITE:
            if (packed) {
                unsigned count = (c[i] >> 16) & 0xfff;
                uint32_t reg = 0x04800000 | (c[i] & 0xffff);
                if (count > words - i - 1) return false;
                for (unsigned j = 0; j < count; j++, reg += 4) {
                    if (reg >= VEC_H264_FE_SPS0 && reg < VEC_H264_FE_SPS0 + 0x14)
                        r->fe[(reg - VEC_H264_FE_SPS0) / 4] = c[i + 1 + j];
                }
                i += 1 + count;
                break;
            }
            for (unsigned k = 0; k < n && i + 2 + 2 * k < words; k++) {
                uint32_t reg = c[i + 1 + 2 * k];
                if (reg >= VEC_H264_FE_SPS0 && reg < VEC_H264_FE_SPS0 + 0x14) {
                    r->fe[(reg - VEC_H264_FE_SPS0) / 4] = c[i + 2 + 2 * k];
                }
            }
            i += 1 + 2 * n;
            break;
        case CMD_RENDEC_WRITE:
            /*
             * Chunks: a header ((2 * words - 1) << 16 | register << 2 | 3), then the words for that register and
             * the ones after it. Wanted: MSVDX_CMDS' picture size, operating mode and the reconstructed
             * picture's two bases.
             */
            for (unsigned k = i + 1; k < i + 1 + n && k < words;) {
                unsigned count = ((c[k] >> 16) + 1) / 2, reg = (c[k] & 0xffff) >> 2;
                for (unsigned j = 0; j < count && k + 1 + j < words; j++) {
                    uint32_t v = c[k + 1 + j];
                    switch (reg + 4 * j) {
                    case CMDS_DISPLAY_PICTURE_SIZE: r->size = v; break;
                    case CMDS_OPERATING_MODE: r->mode = v; break;
                    case CMDS_LUMA_RECONSTRUCTED: r->luma = v; break;
                    case CMDS_CHROMA_RECONSTRUCTED: r->chroma = v; break;
                    case CMDS_EXTENDED_ROW_STRIDE: r->row_stride = v & 0x3ffc0; break;
                    }
                }
                k += 1 + count;
            }
            i += 1 + n;
            break;
        case CMD_RENDEC_INLINE: {
            if (!a6) { i++; break; }
            /* A6 packs the register and count into the command itself. */
            unsigned count = (c[i] >> 16) & 0xfff;
            unsigned reg = packed ? c[i] & 0xffff : (c[i] & 0xffff) >> 2;
            if (count > words - i - 1) return false;
            for (unsigned j = 0; j < count; j++) {
                uint32_t v = c[i + 1 + j];
                switch (reg + 4 * j) {
                case CMDS_DISPLAY_PICTURE_SIZE: r->size = v; break;
                case CMDS_OPERATING_MODE: r->mode = v; break;
                case CMDS_LUMA_RECONSTRUCTED: r->luma = v; break;
                case CMDS_CHROMA_RECONSTRUCTED: r->chroma = v; break;
                case CMDS_EXTENDED_ROW_STRIDE: r->row_stride = v & 0x3ffc0; break;
                }
            }
            i += 1 + count;
            break;
        }
        case CMD_SR_SETUP:
            r->sr_offset = c[i + 1];
            i += 3;
            break;
        case CMD_LLDMA:
        case CMD_SLLDMA:
            if (packed) {
                if (words - i < 2) return false;
                r->bs_len = c[i] & 0x0fffffff;
                r->bs_va = c[i + 1];
                r->seg_va[0] = r->bs_va;
                r->seg_len[0] = r->bs_len;
                r->segs = 1;
                i += 2;
                break;
            }
            /*
             * A descriptor moves at most 0xffff bytes: a longer slice NAL (a 1024x768 movie's IDR, 290 KB) is a
             * list, word 7 the next descriptor >> 4, word 1 bit 31 on the last. Only the first one read, every
             * picture over 64 KiB failed.
             */
            for (uint32_t ll = (c[i] & 0x0fffffff) << 4, k = 0; k < VXD_BS_SEGS; ll = d[7] << 4, k++) {
                if (!vxd_rw(ptd, ll, d, sizeof(d), false) || d[2] != LLDMA_PERIPH_SHIFTREG) {
                    break;
                }
                if (!k) {
                    r->bs_va = d[6];
                    r->bs_len = 0;
                }
                r->seg_va[k] = d[6];
                r->seg_len[k] = d[1] & 0xffff;
                r->bs_len += d[1] & 0xffff;
                r->segs = k + 1;
                if ((d[1] & LLDMA_LAST) || !d[7]) {
                    break;
                }
            }
            i++;
            break;
        case 0xe: /* Packed firmware-context transfer: count, then IOVA. */
            if (!packed || !a6) { i++; break; }
            if (words - i < 2) return false;
            i += 2; /* The host decoder retains the reconstruction state. */
            break;
        case CMD_COMPLETION:
            i = words;
            break;
        default:
            i++;
            break;
        }
    }
    return r->bs_va && r->luma;
}

static bool vxd_parse_render(uint32_t ptd, uint32_t lldma, VXDRender *r, bool a6)
{
    uint32_t d[8];
    if (!vxd_rw(ptd, lldma, d, sizeof(d), false) || d[2] != 0x350) return false;
    return vxd_parse_commands(ptd, d[6], d[1] & 0xffff, r, false, a6);
}

static bool vxd_parse_packed(uint32_t ptd, uint32_t commands, unsigned words, VXDRender *r)
{
    uint32_t first;
    return vxd_rw(ptd, commands, &first, sizeof(first), false) &&
        first == ((uint32_t)CMD_HEADER_EXT << 28) &&
        vxd_parse_commands(ptd, commands, words, r, true, true);
}

/* A coded slice's NAL header byte: forbidden bit clear, type 1 or 5. */
static bool vxd_slice_nal(uint8_t h)
{
    return !(h & 0x80) && ((h & 0x1f) == 1 || (h & 0x1f) == 5);
}

/*
 * Where the slice's NAL starts in buf, which holds `back` bytes before the bitstream DMA's start and the `len` bytes
 * it reads, and whether the stream is Annex B; -1 if no slice NAL is found. The DMA ends where the NAL ends and starts at or after its header. The
 * guest's buffer holds the sample as the movie stores it, a 4-byte length before each NAL (4.x on), so the NAL's
 * start is found from its length; or as an Annex B stream (3.1.3's AppleVXD375Framework), the NAL after the last
 * start code before the DMA's start (a NAL's payload never holds 00 00 01).
 */
static int vxd_nal_start(const uint8_t *buf, int back, unsigned len, bool *annexb)
{
    for (int i = back - 4; i >= 0; i--) {
        if (ldl_be_p(buf + i) == back + len - (i + 4) && vxd_slice_nal(buf[i + 4])) {
            *annexb = false;
            return i + 4;
        }
    }
    for (int i = back; i >= 3; i--) {
        if (!buf[i - 3] && !buf[i - 2] && buf[i - 1] == 1) {
            *annexb = true;
            return vxd_slice_nal(buf[i]) ? i : -1;     /* the nearest start code is this NAL's, slice or not */
        }
    }
    return -1;
}

/*
 * Whether the bytes after a slice's NAL start another slice of the same picture: a slice NAL, after a start code
 * (00 00 01 or 00 00 00 01) in an Annex B stream or a 4-byte length in a sample (00 00 01 xx is a length there),
 * whose first_mb_in_slice (the header's first ue(v)) isn't 0, which it is when its first bit is 1.
 */
static bool vxd_more_slices(const uint8_t next[6], bool annexb)
{
    unsigned h = annexb ? (!next[0] && !next[1] && next[2] == 1 ? 3 : ldl_be_p(next) == 1 ? 4 : 0)
                        : (ldl_be_p(next) - 1u > 0x3fffff ? 0 : 4);
    return h && vxd_slice_nal(next[h]) && !(next[h + 1] & 0x80);   /* bounded: h is 0, 3 or 4 */
}

/* Decode one slice (vxd_nal_start says where its NAL is). */
static int vxd_decode(S5L8920VXDState *s, uint32_t ptd, const VXDRender *r)
{
    enum { BACK = 64 };
    /* OPERATING_MODE bits 26..24. The A4's first two are the S5L8920's 352 and 720 rounded up to 64 bytes: a 3GS
     * gives a 320x240 picture 0x15000 bytes of luma and has the scaler read it at 352 (issue 156, an export). */
    static const unsigned all_strides[2][8] = {
        { 384, 768, 1280, 1920, 512, 1024, 2048, 4096 }, { 352, 720, 1280, 1920, 512, 1024, 2048, 4096 },
    };
    const unsigned *strides = all_strides[s->h2];
    if (!r->segs || !r->bs_len || r->bs_len > 16 * 1024 * 1024) return -1;
    uint32_t end = r->segs ? r->seg_va[r->segs - 1] + r->seg_len[r->segs - 1] : 0;   /* no segs: refused below */
    g_autofree uint8_t *buf = g_malloc(BACK + r->bs_len);

    if (r->bs_va < BACK || !r->bs_len || !vxd_rw(ptd, r->bs_va - BACK, buf, BACK, false)) {
        return -1;
    }
    for (unsigned i = 0, at = BACK; i < r->segs; at += r->seg_len[i++]) {
        if (!vxd_rw(ptd, r->seg_va[i], buf + at, r->seg_len[i], false)) {
            return -1;
        }
    }
    bool annexb;
    int nal = vxd_nal_start(buf, BACK, r->bs_len, &annexb);
    if (nal < 0) {
        VXD_LOG(s, "no slice NAL before %08x (len %x sr %x)\n", r->bs_va, r->bs_len, r->sr_offset);
        if (s->trace) {
            for (unsigned i = 0; i < BACK + MIN(r->bs_len, 32u); i++) {
                fprintf(s->trace, "%s%02x", i == BACK ? " | " : " ", buf[i]);
            }
            fprintf(s->trace, "\n");
        }
        return -1;
    }
    /* The picture's last slice unless the sample's next NAL is another slice of it. */
    uint8_t next[6];
    bool last = !vxd_rw(ptd, end, next, sizeof(next), false) || !vxd_more_slices(next, annexb);
    VXDSlice sl = {
        .nal = buf + nal, .len = BACK + r->bs_len - nal,
        .sr_bit = (BACK - nal) * 8 + r->sr_offset,
        .sps0 = r->fe[0], .pps0 = r->fe[1], .pic0 = r->fe[2], .slice0 = r->fe[3], .slice1 = r->fe[4],
        .last = last,
    };
    /* AppleVXD375 boards decode one stream, as they were qualified with */
    VXDStream *stream = vxd_stream(s, s->a6 ? ptd : 0);
    unsigned stride = s->a6 && (r->mode & (1u << 28)) ? r->row_stride : strides[(r->mode >> 24) & 7];
    if (!stride || stride > 16320) return -1;
    if (last) {
        stream->seq++;
        stream->target[stream->seq % VXD_TARGETS] = (VXDTarget){ stream->seq, ptd, r->luma, r->chroma, stride };
        sl.tag = stream->seq;
    }
    VXDPicture pic;
    int got = vxd_h264_decode(stream->codec, &sl, &pic);
    if (s->trace) {
        fprintf(s->trace, "decode regs %08x %08x %08x %08x %08x sr=%u nal=%d bytes=%u last=%d\n",
                r->fe[0], r->fe[1], r->fe[2], r->fe[3], r->fe[4], sl.sr_bit, nal, (unsigned)sl.len, last);
    }
    for (int more = got; more > 0; more = vxd_h264_next(stream->codec, &pic)) {
        const VXDTarget *t = &stream->target[(uint64_t)pic.tag % VXD_TARGETS];
        if (pic.tag < 0 || t->seq != pic.tag) {
            VXD_LOG(s, "picture %" PRId64 " has no buffer\n", pic.tag);
            continue;
        }
        if (s->a6 && t->stride < (unsigned)pic.width) return -1;
        unsigned w = s->a6 ? pic.width : MIN((unsigned)pic.width, t->stride), hgt = pic.height;
        g_autofree uint8_t *row = g_malloc(w);
        for (unsigned y = 0; y < hgt; y++) {
            vxd_rw(t->ptd, t->luma + y * t->stride, (void *)(pic.plane[0] + y * pic.stride[0]), w, true);
        }
        for (unsigned y = 0; y < hgt / 2; y++) {
            for (unsigned x = 0; x < w / 2; x++) {
                row[2 * x] = pic.plane[1][y * pic.stride[1] + x];
                row[2 * x + 1] = pic.plane[2][y * pic.stride[2] + x];
            }
            vxd_rw(t->ptd, t->chroma + y * t->stride, row, w, true);
        }
        VXD_LOG(s, "picture %" PRId64 " %ux%u to %08x/%08x stride %u\n", pic.tag, w, hgt, t->luma, t->chroma,
                t->stride);
    }
    return got;
}

/* The firmware's start: its signature and where its rings are. */
static void vxd_firmware_start(S5L8920VXDState *s)
{
    timer_del(s->done);          /* a restarted firmware has nothing in flight */
    s->pending = 0;
    *vxd_comms(s, COMMS_TO_MTX_BUF) = TO_MTX_OFF << 16 | TO_MTX_WORDS;
    *vxd_comms(s, COMMS_TO_HOST_BUF) = TO_HOST_OFF << 16 | TO_HOST_WORDS;
    *vxd_comms(s, COMMS_SIGNATURE) = COMMS_SIGNATURE_VALUE;
    VXD_LOG(s, "firmware started (flags %x)\n", *vxd_comms(s, COMMS_FLAGS));
}

static void vxd_post(S5L8920VXDState *s, const uint32_t *msg, unsigned words)
{
    uint32_t wr = *vxd_comms(s, COMMS_TO_HOST_WR) % TO_HOST_WORDS;   /* the guest writes the index */
    for (unsigned i = 0; i < words; i++) {
        s->comms[TO_HOST_OFF / 4 + wr] = msg[i];
        wr = (wr + 1) % TO_HOST_WORDS;
    }
    *vxd_comms(s, COMMS_TO_HOST_WR) = wr;
    s->regs[VXD_INT_STATUS / 4] |= VXD_INT_MTX;
    vxd_update_irq(s);
}

/* Posts every pending completion whose time has come, oldest first; the timer waits for the next. */
static void vxd_complete(void *opaque)
{
    S5L8920VXDState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned n = 0;

    while (n < s->pending && s->due[n] <= now) {
        uint32_t done[5] = { MSG_CMD_COMPLETED << 8 | 12, s->fence[n], 0 };
        if (s->compact[n]) {
            done[0] = (s->fence[n] << 16) | MSG_CMD_COMPLETED << 8 | 20;
            done[1] = 0; /* No decoder error flags. */
        }
        vxd_post(s, done, s->compact[n] ? 5 : 3);
        n++;
    }
    s->pending -= n;
    memmove(s->fence, s->fence + n, s->pending * sizeof(s->fence[0]));
    memmove(s->compact, s->compact + n, s->pending * sizeof(s->compact[0]));
    memmove(s->due, s->due + n, s->pending * sizeof(s->due[0]));
    if (s->pending) {
        timer_mod(s->done, s->due[0]);
    }
}

static void vxd_message(S5L8920VXDState *s, const uint32_t *msg, unsigned words)
{
    uint8_t id = msg[0] >> 8;

    if (s->trace) {
        fprintf(s->trace, "message words");
        for (unsigned i = 0; i < MIN(words, 12); i++) {
            fprintf(s->trace, " %08x", msg[i]);
        }
        fprintf(s->trace, "\n");
    }

    /* Padding wraps the command ring; INIT configures firmware resources.
     * Neither submits a picture or owns a decode fence. A synthetic
     * CMD_COMPLETED for fence zero can retire the native client's first job
     * early, or leave an unclaimed reply holding its interrupt asserted. */
    if (s->a6 && (id == MSG_PADDING || id == MSG_INIT)) {
        VXD_LOG(s, "message %02x: no picture completion\n", id);
        return;
    }
    bool compact = s->a6 && words == 5 && id == MSG_RENDER;
    uint32_t fence = compact ? msg[0] >> 16 : words > 4 ? msg[4] : 0;
    uint32_t flags = compact ? msg[1] & 0xffff : words > 7 ? msg[7] : 0;
    uint32_t ptd = compact ? msg[3] : words > 1 ? msg[1] : 0;
    if (s->trace && compact && id == MSG_RENDER) {
        uint32_t head[32];
        uint32_t dma[8];
        unsigned count = MIN(msg[1] >> 16, G_N_ELEMENTS(head));
        if (count && vxd_rw(ptd, msg[2], dma, sizeof(dma), false) &&
            dma[2] == 0x350 && vxd_rw(ptd, dma[6], head, count * 4, false)) {
            fprintf(s->trace, "command head");
            for (unsigned i = 0; i < count; i++) {
                fprintf(s->trace, " %08x", head[i]);
            }
            fprintf(s->trace, "\n");
        }
    }
    VXDRender r = {0};
    bool parsed = id == MSG_RENDER && words >= 3 &&
        vxd_parse_render(ptd, msg[2], &r, s->a6);
    if (!parsed && compact && id == MSG_RENDER)
        parsed = vxd_parse_packed(ptd, msg[2], msg[1] >> 16, &r);
    if (compact && !r.mode) r.mode = msg[4];
    int got = parsed ? vxd_decode(s, ptd, &r) : -2;
    VXD_LOG(s, "message %02x fence %u slice %08x: %s\n", id, fence, words > 6 ? msg[6] : 0,
            got == 1 ? "picture" : got == 0 ? "slice" : got == -1 ? "FAILED" : "not a render");
    /*
     * A render takes its decode time, decoded or not. The legacy fence/flags are in words 4/7;
     * DEVA packs them in the high half of word 0 / low half of word 1. Only a message whose flags
     * ask for the host's interrupt (FW_VA_RENDER_HOST_INT, a picture's last slice) or that doesn't waive the
     * reply (FW_VA_RENDER_NO_RESPONCE_MSG, every other slice) gets a CMD_COMPLETED: a picture completes once, at its
     * end. Completed at each slice, a two-slice picture's fence came back while its second slice was still decoding.
     */
    int64_t cost = VXD_SETUP_NS;
    if (got != -2 && (flags & RENDER_HOST_INT)) {
        unsigned wmb = ((r.size & 0xfff) + 16) / 16;
        unsigned blocks = compact ? wmb * ((((r.size >> 12) & 0xfff) + 16) / 16) :
            ((msg[6] >> 24) * wmb + ((msg[6] >> 16) & 0xff) + 1);
        cost += (int64_t)blocks * VXD_MB_NS;
    }
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->busy_until = MAX(now, s->busy_until) + cost;
    if (id == MSG_RENDER && (flags & (RENDER_HOST_INT | RENDER_NO_RESPONSE)) == RENDER_NO_RESPONSE) {
        return;
    }
    if (s->pending == VXD_PENDING) {          /* more outstanding than the driver ever queues: end the oldest now */
        s->due[0] = 0;
        vxd_complete(s);
    }
    s->fence[s->pending] = fence;
    s->compact[s->pending] = compact;
    s->due[s->pending++] = s->busy_until;
    if (!timer_pending(s->done)) {
        timer_mod(s->done, s->due[0]);
    }
}

static void vxd_kick(S5L8920VXDState *s)
{
    uint32_t rd = *vxd_comms(s, COMMS_TO_MTX_RD), wr = *vxd_comms(s, COMMS_TO_MTX_WR);
    /* At most one ring's worth per kick (a wrap counts as a word): the guest writes
     * both indices, and one that never meets the other would spin with the BQL held. */
    unsigned budget = TO_MTX_WORDS + 1;

    if (wr >= TO_MTX_WORDS) {
        qemu_log_mask(LOG_GUEST_ERROR, "vxd: to-MTX write index %u out of range\n", wr);
        return;
    }
    while (rd != wr && rd < TO_MTX_WORDS && budget) {
        uint32_t msg[TO_MTX_WORDS];
        unsigned words = ((s->comms[TO_MTX_OFF / 4 + rd] & 0xff) + 3) / 4;
        if (!words) {
            rd = 0;   /* a padding word: the host wrapped */
            budget--;
            continue;
        }
        if (words > budget) {
            break;
        }
        budget -= words;
        for (unsigned i = 0; i < words && i < TO_MTX_WORDS; i++) {
            msg[i] = s->comms[TO_MTX_OFF / 4 + rd];
            rd = (rd + 1) % TO_MTX_WORDS;
        }
        vxd_message(s, msg, MIN(words, TO_MTX_WORDS));
    }
    *vxd_comms(s, COMMS_TO_MTX_RD) = rd;
}

static uint64_t vxd_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8920VXDState *s = opaque;
    uint32_t v;

    if (off >= COMMS_BASE && off < COMMS_BASE + 0x1000) {
        return *vxd_comms(s, off);
    }
    if (off >= 0x1000) {
        VXD_LOG(s, "read %05" HWADDR_PRIx "\n", off);
        return 0;
    }
    switch (off) {
    case MTX_RW_REQUEST:
        v = s->regs[off / 4] | MTX_DREADY;
        break;
    case MTX_RAM_STATUS:
    case MTX_SYSC_CDMAS0:
        v = 1;
        break;
    case MTX_RAM_DATA: {
        uint32_t ctl = s->regs[MTX_RAM_CONTROL / 4];
        v = s->ram[((ctl >> 20) & 0xff) >= 0x18][s->ram_addr % MTX_RAM_WORDS];
        if (ctl & 2) {
            s->ram_addr++;
        }
        break;
    }
    case MTX_RAM_BANK:
        v = 0xd << 16;   /* 32 KiB banks */
        break;
    default:
        v = s->regs[off / 4];
        break;
    }
    return v;
}

static void vxd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    S5L8920VXDState *s = opaque;

    if (off >= COMMS_BASE && off < COMMS_BASE + 0x1000) {
        *vxd_comms(s, off) = val;
        return;
    }
    if (off >= 0x1000) {
        VXD_LOG(s, "write %05" HWADDR_PRIx " = %08" PRIx64 "\n", off, val);
        return;
    }
    switch (off) {
    case MTX_ENABLE:
        s->regs[off / 4] = val;
        if (val & 1) {
            vxd_firmware_start(s);
        }
        return;
    case MTX_KICK:
        vxd_kick(s);
        return;
    case MTX_RAM_CONTROL:
        s->regs[off / 4] = val;
        s->ram_addr = (val >> 2) & 0x3ffff;
        return;
    case MTX_RAM_DATA: {
        uint32_t ctl = s->regs[MTX_RAM_CONTROL / 4];
        s->ram[((ctl >> 20) & 0xff) >= 0x18][s->ram_addr % MTX_RAM_WORDS] = val;
        if (ctl & 2) {
            s->ram_addr++;
        }
        return;
    }
    case DMAC_COUNT:
        s->regs[off / 4] = val;
        if (val & DMAC_EN) {
            /* ponytail: the firmware download isn't copied into MTX RAM; nothing here runs it. */
            VXD_LOG(s, "DMAC from %08x, %u words to periph %x\n", s->regs[0x500 / 4],
                    (unsigned)(val & 0xffff), s->regs[0x514 / 4]);
            s->regs[DMAC_IRQ_STAT / 4] |= DMAC_FIN;
        }
        return;
    case VXD_CONTROL:
        VXD_LOG(s, "control %08" PRIx64 " status %08x pending %u\n",
                val, s->regs[VXD_INT_STATUS / 4], s->pending);
        s->regs[off / 4] = val & ~VXD_SOFT_RESETS;   /* resets finish at once */
        return;
    case VXD_INT_CLEAR:
        VXD_LOG(s, "interrupt clear %08" PRIx64 " status %08x\n",
                val, s->regs[VXD_INT_STATUS / 4]);
        s->regs[VXD_INT_STATUS / 4] &= ~val;
        vxd_update_irq(s);
        return;
    case VXD_HOST_INT_ENABLE:
        VXD_LOG(s, "interrupt enable %08" PRIx64 " status %08x\n",
                val, s->regs[VXD_INT_STATUS / 4]);
        s->regs[off / 4] = val;
        vxd_update_irq(s);
        return;
    default:
        VXD_LOG(s, "reg %03" HWADDR_PRIx " = %08" PRIx64 "\n", off, val);
        s->regs[off / 4] = val;
        return;
    }
}

static const MemoryRegionOps vxd_ops = {
    .read = vxd_read,
    .write = vxd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void vxd_init(Object *obj)
{
    S5L8920VXDState *s = S5L8920_VXD(obj);

    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, vxd_complete, s);
    memory_region_init_io(&s->iomem, obj, &vxd_ops, s, TYPE_S5L8920_VXD, 0x100000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    const char *trace = getenv("IT_VXD_TRACE");
    if (trace && *trace) {
        s->trace = fopen(trace, "a");
        if (s->trace) {
            setvbuf(s->trace, NULL, _IOLBF, 0);
        }
    }
}

static void vxd_reset(DeviceState *dev)
{
    S5L8920VXDState *s = S5L8920_VXD(dev);

    vxd_streams_clear(s);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->comms, 0, sizeof(s->comms));
    s->ram_addr = 0;
    timer_del(s->done);
    s->pending = 0;
    s->busy_until = 0;
}

/*
 * The registers and the comms area (the rings, their indexes, the firmware's signature) are the state, and from
 * version 2 the renders still decoding: the host decoder starts over, so a restored device decodes again from the
 * stream's next IDR. MTX RAM is left out: only a firmware upload's read-back looks at it.
 */
static int vxd_post_load(void *opaque, int version_id)
{
    S5L8920VXDState *s = opaque;
    vxd_streams_clear(s);
    return s->pending <= VXD_PENDING ? 0 : -EINVAL;    /* counts fence[] and due[] */
}

static void vxd_finalize(Object *obj)
{
    S5L8920VXDState *s = S5L8920_VXD(obj);
    vxd_streams_clear(s);
    timer_free(s->done);
    if (s->trace) fclose(s->trace);
}

static const VMStateDescription vxd_vmstate = {
    .name = TYPE_S5L8920_VXD,
    .version_id = 3,
    .minimum_version_id = 1,
    .post_load = vxd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, S5L8920VXDState, 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(comms, S5L8920VXDState, 0x1000 / 4),
        VMSTATE_UINT32(ram_addr, S5L8920VXDState),
        VMSTATE_TIMER_PTR_V(done, S5L8920VXDState, 2),
        VMSTATE_UINT32_V(pending, S5L8920VXDState, 2),
        VMSTATE_UINT32_ARRAY_V(fence, S5L8920VXDState, VXD_PENDING, 2),
        VMSTATE_BOOL_ARRAY_V(compact, S5L8920VXDState, VXD_PENDING, 3),
        VMSTATE_INT64_ARRAY_V(due, S5L8920VXDState, VXD_PENDING, 2),
        VMSTATE_INT64_V(busy_until, S5L8920VXDState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static const Property vxd_properties[] = {
    DEFINE_PROP_BOOL("a6", S5L8920VXDState, a6, false),
    DEFINE_PROP_BOOL("h2", S5L8920VXDState, h2, false),
};

static void vxd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, vxd_reset);
    dc->vmsd = &vxd_vmstate;
    device_class_set_props(dc, vxd_properties);
    dc->desc = "S5L8920/A4 VXD (MSVDX) H.264 decoder";
}

static const TypeInfo vxd_info = {
    .name = TYPE_S5L8920_VXD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8920VXDState),
    .instance_init = vxd_init,
    .instance_finalize = vxd_finalize,
    .class_init = vxd_class_init,
};

static void vxd_register_types(void)
{
    type_register_static(&vxd_info);
}

type_init(vxd_register_types)
