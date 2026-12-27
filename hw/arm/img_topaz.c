/*
 * Imagination Topaz HP register interface used by the A6 VXE380 provider.
 * The virtual device advertises one pipe and the 3.3 register interface;
 * those identify this implementation, rather than a measured chip revision.
 * h264_encoder.c codes the pictures. The A5, A5X, A6 and A6X have it at one place.
 *
 * Two firmwares' interfaces, for the driver brings its own firmware: iOS 6 and later, and iOS 5 (A5 only), whose
 * driver starts with a NULL command. iOS 5's has no response ring: each command but the 0x80 ones writes back
 * its word and ticket. Its coded buffers are in the video context, and FIRMWARE_REG_2 (0x104) bit 24 + n
 * against FIRMWARE_REG_3 (0x108), which the driver flips once it has emptied one, says buffer n is full. The field
 * offsets are from the drivers' own printer of the context (9A334 80aa6264, 10B329, 11D257, 14G60).
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "h264_encoder.h"
#include "trace.h"

#define TYPE_IMG_TOPAZ "img.topaz-hp"
#define TOPAZ_SIZE 0x100000
#define TOPAZ_MTX_BASE 0x82880000
#define TOPAZ_MTX_SIZE 0x20000
OBJECT_DECLARE_SIMPLE_TYPE(IMGTopazState, IMG_TOPAZ)
struct IMGTopazState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t regs[TOPAZ_SIZE / 4];
    uint8_t mtx_ram[TOPAZ_MTX_SIZE];
    uint32_t mtx_registers[0x10000];
    uint32_t commands[64];
    uint32_t command_count;
    uint32_t video_context, width, height;
    uint32_t coded[4][3];   /* Address, capacity, available. */
    uint32_t sources[8][3]; /* Y, UV, source index. */
    uint32_t source_count, qp, frame_count;
    uint32_t reconstruction;
    uint8_t *reference; /* The last picture as decoded, coded size; NULL makes the next one an IDR. */
    uint32_t since_idr; /* References, the IDR included. */
    uint32_t anchor, last_anchor, between; /* Display order: the last two references, and the B pictures since. */
    bool force_idr;
    bool context_saved;
    bool firmware_loaded, firmware_started;
    bool ios5;
    uint32_t picture_type;
    H264EncoderRate rate;
    bool host_rate;
};

static bool topaz_dma(IMGTopazState *s, uint32_t va, uint8_t *dst,
                      size_t length, bool write)
{
    if (!length || (uint64_t)va + length > UINT64_C(0x100000000)) {
        return false;
    }
    uint32_t root = s->regs[0x30 / 4] & ~0xfffu;
    while (length) {
        MemTxResult result;
        uint32_t pde =
            address_space_ldl_le(&address_space_memory, root + (va >> 22) * 4,
                                 MEMTXATTRS_UNSPECIFIED, &result);
        if (result != MEMTX_OK || !(pde & 1))
            return false;
        uint32_t pte = address_space_ldl_le(
            &address_space_memory, (pde & ~0xfffu) + ((va >> 12) & 0x3ff) * 4,
            MEMTXATTRS_UNSPECIFIED, &result);
        if (result != MEMTX_OK || !(pte & 1))
            return false;
        size_t n = MIN(length, 0x1000 - (va & 0xfff));
        hwaddr pa = (pte & ~0xfffu) | (va & 0xfff);
        result = write ? address_space_write(&address_space_memory, pa,
                                             MEMTXATTRS_UNSPECIFIED, dst, n)
                       : address_space_read(&address_space_memory, pa,
                                            MEMTXATTRS_UNSPECIFIED, dst, n);
        if (result != MEMTX_OK)
            return false;
        va += n;
        dst += n;
        length -= n;
    }
    return true;
}
static bool topaz_mtx_dma(IMGTopazState *s, uint32_t control)
{
    uint32_t target = s->regs[0xb44 / 4];
    size_t length = (control & 0xffff) * 4;
    if (target < TOPAZ_MTX_BASE ||
        (uint64_t)target + length > TOPAZ_MTX_BASE + TOPAZ_MTX_SIZE) {
        return false;
    }
    return topaz_dma(s, s->regs[0x400 / 4],
                     s->mtx_ram + (target - TOPAZ_MTX_BASE), length,
                     control & 0x4000000);
}
static void topaz_irq(IMGTopazState *s)
{
    bool pending = (s->regs[4 / 4] & s->regs[0xc / 4] & 0x7fffffff) != 0;
    qemu_set_irq(s->irq, pending && (s->regs[0xc / 4] & 0x80000000));
}
static unsigned topaz_response_space(IMGTopazState *s)
{
    return (s->regs[0x108 / 4] - s->regs[0x104 / 4] - 1) & 31;
}
static bool topaz_response(IMGTopazState *s, uint32_t context, uint32_t type,
                           uint32_t token, uint32_t value)
{
    unsigned producer = s->regs[0x104 / 4] & 31;
    uint8_t pointer[4], response[16] = {0};
    if (!topaz_response_space(s) || !topaz_dma(s, context + 0xc4 + producer * 4,
                                               pointer, sizeof(pointer), false))
        return false;
    stl_le_p(response, type);
    stl_le_p(response + 8, token);
    stl_le_p(response + 12, value);
    if (!topaz_dma(s, ldl_le_p(pointer), response, sizeof(response), true))
        return false;
    s->regs[0x104 / 4] = (s->regs[0x104 / 4] & ~31u) | ((producer + 1) & 31);
    s->regs[4 / 4] |= 2;
    topaz_irq(s);
    return true;
}
/* Reference storage is tiled: 16-byte columns, 32 luma rows or 16
 * interleaved-chroma rows per tile. Pad the bottom/right with edge pixels. */
static void topaz_tile_picture(uint8_t *dst, const uint8_t *src, unsigned width,
                               unsigned height)
{
    unsigned pitch = ROUND_UP(width, 16), rows = ROUND_UP(height, 32);
    for (unsigned plane = 0; plane < 2; plane++) {
        unsigned tile_h = 32 >> plane, h = height >> plane;
        for (unsigned y = 0; y < (rows >> plane); y++) {
            for (unsigned x = 0; x < pitch; x++) {
                size_t at = (size_t)(y / tile_h) * pitch * tile_h +
                            (x / 16) * 16 * tile_h + (y % tile_h) * 16 + x % 16;
                unsigned col = plane && x >= width ? width - 2 + (x & 1)
                                                   : MIN(x, width - 1);
                dst[at] = src[(size_t)MIN(y, h - 1) * width + col];
            }
        }
        if (!plane) {
            src += (size_t)width * height;
            dst += (size_t)pitch * rows;
        }
    }
}
/* Writes a command's word and ticket back where it asks. */
static bool topaz_writeback(IMGTopazState *s, const uint32_t *c)
{
    uint8_t reply[16] = {0};
    stl_le_p(reply, c[0]);
    stl_le_p(reply + 4, c[3]);
    if (!topaz_dma(s, c[2], reply, sizeof(reply), true))
        return false;
    if (s->ios5) {
        s->regs[4 / 4] |= 2;
        topaz_irq(s);
    }
    return true;
}
/* What a picture needs of the video context. Two layouts serve every driver from 5.0 to 10.3.4: iOS 5's (5.1's a
 * word further on than 5.0's) and iOS 6's. */
typedef struct TopazContext {
    uint32_t y_stride, uv_stride, bits_per_picture, least_qp, most_qp;
    uint32_t coded[4]; /* iOS 5: apCodedBufferBase. */
} TopazContext;
static bool topaz_context(IMGTopazState *s, TopazContext *c)
{
    uint8_t f[0x278];
    uint32_t at = s->video_context + (s->ios5 ? 0x168 : 0x284); /* ui16SrcYStride */
    if (!topaz_dma(s, at, f, sizeof(f), false))
        return false;
    if (s->ios5 && !lduw_le_p(f + 2) && !topaz_dma(s, at + 4, f, sizeof(f), false))
        return false;
    c->y_stride = MAX(lduw_le_p(f), s->width);
    c->uv_stride = MAX(lduw_le_p(f + 2), s->width);
    for (unsigned i = 0; i < 4; i++)
        c->coded[i] = ldl_le_p(f + 4 + i * 4);
    c->bits_per_picture = ldl_le_p(f + (s->ios5 ? 0x13c : 0x240)); /* sInParams.i32BitsPerFrm */
    c->least_qp = f[s->ios5 ? 0x173 : 0x271];                      /* ui8MinQPVal, ui8MaxQPVal */
    c->most_qp = f[s->ios5 ? 0x174 : 0x272];
    return true;
}
/* The coded buffer for the next picture. False if there is none to fill. */
static bool topaz_coded_buffer(IMGTopazState *s, const TopazContext *c, unsigned *slot, uint32_t *dst,
                               uint32_t *capacity)
{
    if (!s->ios5) {
        for (*slot = 0; *slot < 4 && !s->coded[*slot][2]; ++*slot) {
        }
        if (*slot == 4)
            return false;
        *dst = s->coded[*slot][0];
        *capacity = s->coded[*slot][1];
        return true;
    }
    uint32_t full = s->regs[0x104 / 4] ^ s->regs[0x108 / 4];
    *slot = s->frame_count & 1;
    if (full & (1u << (24 + *slot)))
        *slot ^= 1;
    *dst = c->coded[*slot];
    *capacity = s->width * s->height * 3 / 2; /* What the driver allows. */
    return !(full & (1u << (24 + *slot))) && *dst;
}
/* Reads the source, whose lines may be longer than the picture is wide. */
static bool topaz_source(IMGTopazState *s, const TopazContext *c, uint8_t *pixels)
{
    for (unsigned plane = 0; plane < 2; plane++) {
        uint32_t pitch = plane ? c->uv_stride : c->y_stride;
        for (unsigned y = 0; y < s->height >> plane; y++, pixels += s->width) {
            if (!topaz_dma(s, s->sources[0][plane] + y * pitch, pixels, s->width, false))
                return false;
        }
    }
    return true;
}
/* IMG_FRAME_TYPE as the PICMGMT command gives it for the next picture. It gives none for a B picture. */
enum { TOPAZ_I = 0, TOPAZ_P = 1, TOPAZ_B = 2, TOPAZ_IDR = 3 };
static bool topaz_encode(IMGTopazState *s, const uint32_t *c)
{
    unsigned slot;
    uint32_t dst, capacity;
    TopazContext context;
    if (!s->source_count || !s->width || !topaz_context(s, &context) ||
        !topaz_coded_buffer(s, &context, &slot, &dst, &capacity) ||
        (!s->ios5 && topaz_response_space(s) < 2))
        return false;
    size_t ysize = (size_t)s->width * s->height;
    unsigned cw = ROUND_UP(s->width, 16), ch = ROUND_UP(s->height, 16);
    size_t coded = (size_t)cw * ch * 3 / 2;
    g_autofree uint8_t *pixels = g_malloc(ysize + ysize / 2);
    g_autofree uint8_t *source = g_malloc(coded), *recon = g_malloc(coded);
    if (!topaz_source(s, &context, pixels))
        return false;
    trace_a6_vxe_source(s->frame_count, s->force_idr, s->sources[0][0],
                        s->sources[0][1], ldl_le_p(pixels),
                        ldl_le_p(pixels + ysize));
    h264_encoder_pad(source, pixels, s->width, s->height);
    unsigned type = s->picture_type;
    if (s->force_idr || !s->frame_count || !s->reference)
        type = TOPAZ_IDR;
    /* A B picture is coded after the reference shown behind it. Places need only be in order, so a reference leaves
     * room before it for those that may follow. */
    uint32_t poc;
    if (type == TOPAZ_IDR) {
        poc = s->anchor = s->last_anchor = s->between = s->since_idr = 0;
    } else if (type == TOPAZ_B) {
        poc = s->last_anchor + 2 * MIN(++s->between, 7);
    } else {
        s->last_anchor = s->anchor;
        poc = s->anchor += 16;
        s->between = 0;
    }
    bool controlled = context.bits_per_picture && !s->host_rate;
    if (!s->frame_count || !controlled)
        s->rate = (H264EncoderRate){.qp = s->qp};
    H264EncoderPicture picture = {
        .width = cw,
        .height = ch,
        .source = source,
        .reference = type == TOPAZ_IDR || type == TOPAZ_I ? NULL : s->reference,
        .recon = recon,
        .qp = s->rate.qp,
        .frame_num = s->since_idr,
        .idr_pic_id = s->frame_count & 1,
        .idr = type == TOPAZ_IDR,
        .disposable = type == TOPAZ_B,
        .reorder = true,
        .poc = poc,
    };
    g_autoptr(GByteArray) access = g_byte_array_new();
    /* The native client extracts parameter sets from the first coded buffer into avcC. Later avc1 samples must
     * contain picture NALs only: repeated headers make the native playback parser skip the keyframe. */
    if (!s->frame_count) {
        unsigned mbs = cw * ch / 256, level = mbs <= 1620 ? 30 : mbs <= 3600 ? 31 : mbs <= 8192 ? 40 : 51;
        h264_encoder_sps(access, 77, level, s->width, s->height, 1, true);
        h264_encoder_pps(access, 0);
    }
    h264_encoder_picture(&picture, access);
    size_t length = access->len;
    if (controlled)
        h264_encoder_rate(&s->rate, context.bits_per_picture, 30, length * 8, !picture.reference, context.least_qp,
                          context.most_qp);
    /* Native clients read the reconstruction and use it as a later source (iOS 7's IntraWasInter pass). */
    if (s->reconstruction) {
        size_t room = (size_t)cw * ROUND_UP(s->height, 32) * 3 / 2;
        g_autofree uint8_t *tiled = g_malloc(room);
        topaz_tile_picture(tiled, recon, cw, ch);
        if (!topaz_dma(s, s->reconstruction, tiled, room, true))
            return false;
    }
    if (length + 64 > capacity ||
        (uint64_t)dst + 64 + length > UINT64_C(0x100000000))
        return false;
    uint8_t header[64] = {0};
    stl_le_p(header, length);
    if (s->ios5) {
        /* Picture type [1:0], source slot [5:2]. */
        stl_le_p(header + 4, type | ((s->sources[0][2] & 15) << 2));
    } else {
        /* Firmware feedback: storage number [1:0], source slot [5:2],
         * complete picture [10], coded picture [11], picture type [15:14]:
         * IDR, I, P, B. A byte count alone describes an uncoded picture to the
         * native driver. */
        static const uint8_t types[4] = {1, 2, 3, 0};
        stl_le_p(header + 4, (s->frame_count & 3) | ((s->sources[0][2] & 15) << 2) |
                                 (1u << 10) | (1u << 11) | ((uint32_t)types[type] << 14));
        header[0x1a] = picture.qp;
    }
    stl_le_p(header + 8, 1u << 16); /* One coded slice. */
    if (!topaz_dma(s, dst, header, sizeof(header), true) ||
        !topaz_dma(s, dst + sizeof(header), access->data, length, true))
        return false;
    if (s->ios5) {
        s->regs[0x104 / 4] ^= 1u << (24 + slot);
        if (!topaz_writeback(s, c))
            return false;
    } else if (!topaz_response(s, s->video_context, 1, slot, 0) ||
               !topaz_response(s, s->video_context, 0, c[3], 0))
        return false;
    s->coded[slot][2] = false;
    s->source_count--;
    memmove(s->sources, s->sources + 1,
            s->source_count * sizeof(s->sources[0]));
    if (type != TOPAZ_B) {
        g_free(s->reference);
        s->reference = g_steal_pointer(&recon);
        s->since_idr++;
    }
    s->picture_type = TOPAZ_B;
    s->frame_count++;
    s->force_idr = false;
    s->reconstruction = 0;
    return true;
}
static void topaz_commands(IMGTopazState *s)
{
    while (s->command_count >= 4) {
        uint32_t *c = s->commands;
        trace_a6_vxe_command(c[0], c[1], c[2], c[3]);
        switch (c[0] & 0x7f) {
        case 0: /* NULL */
            s->ios5 = true;
            if (!topaz_writeback(s, c))
                return;
            break;
        case 4: { /* SETVIDEO */
            uint8_t context[12];
            if (!topaz_dma(s, c[1], context, sizeof(context), false))
                return;
            uint32_t w = lduw_le_p(context + 8), h = lduw_le_p(context + 10);
            if (!w || !h || w > 4096 || h > 4096 || ((w | h) & 1))
                return;
            if ((!s->ios5 && !topaz_response(s, c[1], 0, c[3], 0)) ||
                !topaz_writeback(s, c))
                return;
            if (s->width != w || s->height != h || s->video_context != c[1]) {
                g_clear_pointer(&s->reference, g_free);
                s->frame_count = 0;
                s->host_rate = false;
            }
            s->video_context = c[1];
            s->context_saved = false;
            s->width = w;
            s->height = h;
            s->qp = 24;
            break;
        }
        case 5: { /* GETVIDEO: save the current encoding context. */
            if (!s->video_context || c[1] != s->video_context ||
                (!s->ios5 && !topaz_response_space(s)))
                return;
            /* Codec/DPB state belongs to this virtual device, rather than
             * executing MTX RAM. It remains live across the guest's context
             * save/restore; guest-owned context fields are left intact. */
            if (!topaz_writeback(s, c) ||
                (!s->ios5 && !topaz_response(s, c[1], 0, c[3], 0)))
                return;
            s->context_saved = true;
            break;
        }
        case 6: { /* Picture management controls. */
            uint8_t control[8];
            if (!topaz_dma(s, c[1], control, sizeof(control), false))
                return;
            uint32_t kind = ldl_le_p(control), value = ldl_le_p(control + 4);
            trace_a6_vxe_control(kind, value);
            switch (kind) {
            case 0:
                s->picture_type = value & 3;
                break;
            case 2: /* 5.0's quantizer, a byte; its 4 is the bit rate (5.1's 7), which is always over 51. */
                value &= 0xff;
                if (!s->ios5 || value > 51)
                    return;
                /* fall through */
            case 4:
                if (value > 51) {
                    if (!s->ios5)
                        return;
                    break;
                }
                /* A driver that moves the quantizer controls the rate. */
                s->host_rate |= s->frame_count && s->qp != value;
                s->qp = value;
                break;
            case 5: /* Flush through the supplied completed-frame count. */
                /* The low-delay backend emits each picture synchronously.
                 * There are no delayed B pictures to drain, but do not pass
                 * this barrier while sources or requested frames remain. */
                if (s->source_count)
                    return;
                break;
            case 3: /* End of stream: every picture is already out. */
            case 7: /* Rate control, which the driver does as well. */
                break;
            default:
                return;
            }
            break;
        }
        case 7: { /* Provide source, reference or coded buffer. */
            uint8_t buffer[36];
            if (!topaz_dma(s, c[1], buffer, sizeof(buffer), false))
                return;
            unsigned kind = ldl_le_p(buffer);
            trace_a6_vxe_buffer(kind, ldl_le_p(buffer + 4),
                                ldl_le_p(buffer + 8), ldl_le_p(buffer + 12));
            if (s->ios5 && kind) {
                if (kind == 2)
                    s->reconstruction = ldl_le_p(buffer + 4);
                else if (kind != 1)
                    return;
            } else if (kind == 4) {
                unsigned slot = ldl_le_p(buffer + 12) & 0xff;
                uint32_t capacity = ldl_le_p(buffer + 8);
                if (slot >= 4 || capacity < 64 || capacity > 32 * 1024 * 1024)
                    return;
                s->coded[slot][0] = ldl_le_p(buffer + 4);
                s->coded[slot][1] = capacity;
                s->coded[slot][2] = true;
            } else if (kind == 0) {
                if (s->source_count == G_N_ELEMENTS(s->sources))
                    return;
                uint32_t *source = s->sources[s->source_count++];
                source[0] = ldl_le_p(buffer + 8);
                source[1] = ldl_le_p(buffer + 12);
                source[2] = s->ios5 ? buffer[0x21] : ldl_le_p(buffer + 4);
            } else if (kind == 3 || (kind == 1 && !s->reconstruction)) {
                /* Where the driver wants this picture's reconstruction (3 on 7.1.2, 1 before). */
                s->reconstruction = ldl_le_p(buffer + 4);
            } else if (kind != 1) {
                return;
            }
            break;
        }
        case 2: /* DO_HEADER, before a stream's first picture, which topaz_encode gives its headers. No answer. */
            if (!s->ios5)
                return;
            break;
        case 3: /* ENCODE_FRAME */
            if (!topaz_encode(s, c))
                return;
            break;
        default:
            return;
        }
        s->command_count -= 4;
        memmove(s->commands, s->commands + 4,
                s->command_count * sizeof(s->commands[0]));
        topaz_irq(s);
    }
}
static uint64_t topaz_read(void *opaque, hwaddr off, unsigned size)
{
    IMGTopazState *s = opaque;
    switch (off) {
    case 4: {
        uint32_t value = s->regs[off / 4] & 0x7fffffff;
        return value | ((value & s->regs[0xc / 4]) ? 0x80000000u : 0);
    }
    case 0x44:
        /* MTX_DEBUG_MSTR: four 32-KiB RAM banks, including the last bank.
         * Bank count [11:8], bank-size exponent [19:16], last-bank exponent
         * [27:24]; each exponent describes bytes as 1 << (value + 2). */
        return (s->regs[off / 4] & 0xe7) | 0x0d0d0400;
    case 0x58:
        return 1; /* MULTICORE_HW_CFG: one encoding pipe. */
    case 0x64:
        return 64 - s->command_count; /* Command FIFO free words. */
    case 0x3d0:
        return 0x30300; /* CORE_REV */
    default:
        return s->regs[off / 4];
    }
}
static void topaz_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    IMGTopazState *s = opaque;
    if (off == 0x10) {
        s->regs[4 / 4] &= ~value;
        topaz_irq(s);
        return;
    }
    s->regs[off / 4] = value;
    if (off == 0xc)
        topaz_irq(s);
    if (off == 0 && (value & 1)) {
        /* GETVIDEO saves codec state outside volatile MTX hardware. Native
         * drivers reset the MTX during idle power gating, then SETVIDEO the
         * saved context before submitting the next picture. */
        if (!s->context_saved) {
            g_clear_pointer(&s->reference, g_free);
            s->frame_count = 0;
        }
        s->source_count = 0;
        s->reconstruction = 0;
        memset(s->coded, 0, sizeof(s->coded));
        s->firmware_loaded = s->firmware_started = s->ios5 = false;
        s->command_count = 0;
        s->regs[0x104 / 4] = 0;
        s->regs[0x108 / 4] = 0;
        s->regs[4 / 4] = 0;
        topaz_irq(s);
    } else if (off == 0x404 && (value & 0x10000)) {
        bool ok = topaz_mtx_dma(s, value);
        if (ok && !(value & 0x4000000) && s->regs[0xb44 / 4] == TOPAZ_MTX_BASE)
            s->firmware_loaded = true;
        s->regs[off / 4] &= ~0x10000u;
        s->regs[0xb40 / 4] &= ~0x10000u;
        s->regs[0x40c / 4] = ok ? 0x20000 : 1;
    } else if (off == 0x8fc) {
        unsigned reg = value & 0xffff;
        if (value & 0x10000) {
            s->regs[0x8f8 / 4] = s->mtx_registers[reg];
        } else {
            s->mtx_registers[reg] = s->regs[0x8f8 / 4];
        }
        s->regs[off / 4] |= 0x80000000u;
    } else if (off == 0x880 && (value & 1) && s->firmware_loaded &&
               s->mtx_registers[5] == 0x80900000) {
        /* The firmware ABI's bootstrap handshake. Encoding commands use
         * the separate host FIFO and writeback buffers. */
        if (!s->firmware_started) {
            s->regs[0x104 / 4] = 0xed5;
            s->firmware_started = true;
        } else {
            topaz_commands(s);
        }
    } else if (off == 0x60 && s->command_count < G_N_ELEMENTS(s->commands)) {
        s->commands[s->command_count++] = value;
    } else if (off == 0x108 && s->firmware_started) {
        topaz_commands(s);
    }
}
static const MemoryRegionOps topaz_ops = {
    .read = topaz_read,
    .write = topaz_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};
static void topaz_reset(DeviceState *dev)
{
    IMGTopazState *s = IMG_TOPAZ(dev);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->mtx_ram, 0, sizeof(s->mtx_ram));
    memset(s->mtx_registers, 0, sizeof(s->mtx_registers));
    memset(s->commands, 0, sizeof(s->commands));
    memset(s->coded, 0, sizeof(s->coded));
    memset(s->sources, 0, sizeof(s->sources));
    g_clear_pointer(&s->reference, g_free);
    s->source_count = s->frame_count = 0;
    s->reconstruction = 0;
    s->qp = 24;
    s->force_idr = s->host_rate = false;
    s->picture_type = TOPAZ_B;
    s->context_saved = false;
    s->command_count = 0;
    s->firmware_loaded = false;
    s->firmware_started = false;
    s->ios5 = false;
    s->video_context = s->width = s->height = 0;
    qemu_set_irq(s->irq, 0);
}
static void topaz_init(Object *obj)
{
    IMGTopazState *s = IMG_TOPAZ(obj);
    memory_region_init_io(&s->mmio, obj, &topaz_ops, s, TYPE_IMG_TOPAZ,
                          TOPAZ_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}
static void topaz_finalize(Object *obj)
{
    g_free(IMG_TOPAZ(obj)->reference);
}
static int topaz_post_load(void *opaque, int version_id)
{
    IMGTopazState *s = opaque;
    /* What topaz_commands and topaz_encode index and allocate by, held to what the FIFO and SETVIDEO allow. */
    if (s->command_count > G_N_ELEMENTS(s->commands) || s->source_count > G_N_ELEMENTS(s->sources) ||
        s->width > 4096 || s->height > 4096 || ((s->width | s->height) & 1) || !s->width != !s->height)
        return -EINVAL;
    /* Rebuild host-only codec state with a keyframe after migration. */
    g_clear_pointer(&s->reference, g_free);
    s->force_idr = true;
    topaz_irq(s);
    return 0;
}
static const VMStateDescription topaz_vmstate = {
    .name = TYPE_IMG_TOPAZ,
    .version_id = 3,
    .minimum_version_id = 1,
    .post_load = topaz_post_load,
    .fields = (const VMStateField[]){
        VMSTATE_UINT32_ARRAY(regs, IMGTopazState, TOPAZ_SIZE / 4),
        VMSTATE_UINT8_ARRAY(mtx_ram, IMGTopazState, TOPAZ_MTX_SIZE),
        VMSTATE_UINT32_ARRAY(mtx_registers, IMGTopazState, 0x10000),
        VMSTATE_UINT32_ARRAY(commands, IMGTopazState, 64),
        VMSTATE_UINT32(command_count, IMGTopazState),
        VMSTATE_UINT32_2DARRAY(coded, IMGTopazState, 4, 3),
        VMSTATE_UINT32_2DARRAY(sources, IMGTopazState, 8, 3),
        VMSTATE_UINT32(source_count, IMGTopazState),
        VMSTATE_UINT32(qp, IMGTopazState),
        VMSTATE_UINT32(frame_count, IMGTopazState),
        VMSTATE_UINT32_V(reconstruction, IMGTopazState, 2),
        VMSTATE_BOOL(force_idr, IMGTopazState),
        VMSTATE_BOOL(context_saved, IMGTopazState),
        VMSTATE_BOOL(firmware_loaded, IMGTopazState),
        VMSTATE_BOOL(firmware_started, IMGTopazState),
        VMSTATE_BOOL_V(ios5, IMGTopazState, 3),
        VMSTATE_UINT32_V(picture_type, IMGTopazState, 3),
        VMSTATE_UINT32_V(rate.qp, IMGTopazState, 3),
        VMSTATE_INT32_V(rate.debt, IMGTopazState, 3),
        VMSTATE_BOOL_V(host_rate, IMGTopazState, 3),
        VMSTATE_UINT32(video_context, IMGTopazState),
        VMSTATE_UINT32(width, IMGTopazState),
        VMSTATE_UINT32(height, IMGTopazState), VMSTATE_END_OF_LIST()}};
static void topaz_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_legacy_reset(dc, topaz_reset);
    dc->vmsd = &topaz_vmstate;
    dc->desc = "Imagination Topaz HP video encoder";
}
static const TypeInfo topaz_info = {
    .name = TYPE_IMG_TOPAZ,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IMGTopazState),
    .instance_init = topaz_init,
    .instance_finalize = topaz_finalize,
    .class_init = topaz_class_init,
};
static void topaz_register(void)
{
    type_register_static(&topaz_info);
}
type_init(topaz_register)
