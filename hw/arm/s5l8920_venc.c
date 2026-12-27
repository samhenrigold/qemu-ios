/*
 * The H.264 encoder of the S5L8920 (3GS), S5L8922 and A4 ('venc,s5l8920x', H2H264VideoEncoder.kext, at 0x88000000):
 * Samsung's MFC-like block, an ARM core of its own that runs the firmware the driver loads. The A5 and later have
 * Imagination's Topaz (img_topaz.c) in its place.
 *
 * This model doesn't run the firmware; it plays its part at the registers. The register names are the driver's own,
 * from the dump it prints when the block hangs (9B208, 80a1a5b8); what each does is from the driver and from its two
 * firmware images, the H2's and the H3's (A4), plain ARM code that reads this register file at its 0x500000.
 *
 *   reset     CODEC_PTR = anything, SW_RESET = 1; the driver polls CODEC_PTR until it reads 0
 *   firmware  FW_SIZE words from DMA_EXTADDR to DMA_INT_ADDR, DMA_START = 1; interrupt 0x20
 *   start     the stream ring in EXT_BUF_START/END, CPU_RESET = 1, FW_START = 1; CODEC_PTR reads the ring's start
 *             and FW_INFO anything but 0xdeaddead
 *   command   FW_CONTROL = client << 8 | operation, FRAME_START = 1; interrupt 0x100, but for stop, which has none
 *   stop      FW_END = 1; interrupt 0x80
 *
 * The operations: 1 a session begins, and its parameter sets go out (one SPS, two PPS); 2 code a picture; 3 code it
 * again, from the state before the last one; 4 the session ends; 6 and 7 restore and save the session, in the
 * guest's memory. The stream goes into the ring behind four-byte start codes, each command's output padded to 32
 * bytes; CODEC_PTR is where the next goes. The H2's output has no emulation prevention bytes, which its driver's
 * user side then inserts.
 *
 * Pictures are NV12, a line as long as the picture is wide. The reference is the guest's too, so a re-encode, a
 * restored session and a loaded snapshot need nothing of the model but its counters.
 *
 * IT_VENC_TRACE=FILE logs the commands to FILE.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "h264_encoder.h"
#include "hw/arm/s5l8930.h"

#define TYPE_S5L8920_VENC   "s5l8920.venc"
#define VENC_SIZE           0x1000

#define R_DMA_START         0x000
#define R_FW_SIZE           0x00c       /* words */
#define R_EXT_BUF_START     0x018       /* the stream ring */
#define R_EXT_BUF_END       0x01c
#define R_CODEC_PTR         0x034
#define R_FW_END            0x10c
#define R_FRAME_START       0x114
#define R_IMG_SIZE_X        0x118
#define R_IMG_SIZE_Y        0x11c
#define R_SW_RESET          0x130
#define R_FW_START          0x134
#define R_PROFILE           0x300       /* bits 1..0 baseline, main, high; from 2 level_idc */
#define R_REF_PIC_SEL       0x330       /* bits 11..8 the references less one */
#define R_REF_PICY          0x334
#define R_REF_PICC          0x338
#define R_RECON_PICY        0x33c
#define R_RECON_PICC        0x340
#define R_ENC_STAT_LOG      0x348       /* bit 31 enable; per-slice statistics */
#define R_FRAME_TYPE_CTL    0x3d4       /* bit 0 enable; bits 2..1 0 I, 1 P, 2 IDR */
#define R_INT_CLEAR         0x508
#define R_INT_STATUS        0x514
#define R_INT_MASK          0x518
#define R_CUR_Y             0x800       /* the source */
#define R_CUR_C             0x804
#define R_RC_CONFIG         0x900       /* bits 5..0 the quantizer; bit 9 the firmware controls the rate */
#define R_RC_FRAME_RATE     0x904
#define R_RC_BIT_RATE       0x908
#define R_RC_QBOUND         0x90c       /* bits 13..8 the greatest quantizer, 5..0 the least */
#define R_RC_QOUT           0x918
#define R_FW_INFO           0xa00       /* before the first picture; then its inter << 16 | intra macroblocks */
#define R_STAT_ACT          0xa04
#define R_HDR_SIZE          0xa08       /* SPS << 16 | PPS bytes */
#define R_UNIT_SIZE         0xa0c
#define R_VSTREAM_SIZE      0xa10
#define R_STATE_ADDR        0xc08       /* bit 31 enable */
#define R_FW_CONTROL        0xc0c

#define INT_FW_LOADED       0x020
#define INT_FW_ENDED        0x080
#define INT_DONE            0x100

#define FW_ALIVE            0x8930100c  /* what the H3 firmware puts in FW_INFO */

/* The A4's block codes 720p30, 108,000 macroblocks a second; the driver allows a command two seconds. */
#define VENC_MB_NS          9000

#define OP_SESSION          1
#define OP_PICTURE          2
#define OP_PICTURE_AGAIN    3
#define OP_RESTORE          6
#define OP_SAVE             7

#define VENC_CLIENTS        4           /* on the H2 two, and its driver's warm-up session for each */
#define VENC_STATE_MAGIC    0x636e6576  /* 'venc' */

OBJECT_DECLARE_SIMPLE_TYPE(S5L8920VencState, S5L8920_VENC)

/* A session, the part that outlives a command. In the guest's memory as saved: the magic and these words. */
typedef struct VencClient {
    uint32_t width, height;
    uint32_t frame_num;             /* the next picture's, from the last IDR */
    uint32_t idrs;
    H264EncoderRate rate;           /* controlled here (R_RC_CONFIG bit 9) */
} VencClient;
#define VENC_CLIENT_WORDS (sizeof(VencClient) / 4)

struct S5L8920VencState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[VENC_SIZE / 4];
    uint32_t clients[VENC_CLIENTS * 2][VENC_CLIENT_WORDS];     /* and each before its last picture */
    hwaddr (*xlate)(void *opaque, unsigned sid, uint32_t va);
    void *xlate_opaque;
    uint32_t dart_sid;
    bool h2;
    QEMUTimer *done;
    uint32_t pending;               /* the interrupt the running command ends with */
    FILE *trace;
};

QEMU_BUILD_BUG_ON(sizeof(VencClient) % 4);

void s5l8920_venc_set_iommu(DeviceState *dev, hwaddr (*xlate)(void *, unsigned, uint32_t), void *opaque)
{
    S5L8920_VENC(dev)->xlate = xlate;
    S5L8920_VENC(dev)->xlate_opaque = opaque;
}

static void G_GNUC_PRINTF(2, 3) venc_trace(S5L8920VencState *s, const char *format, ...)
{
    va_list ap;

    if (s->trace) {
        va_start(ap, format);
        vfprintf(s->trace, format, ap);
        va_end(ap);
        fflush(s->trace);
    }
}

static bool venc_dma(S5L8920VencState *s, uint32_t va, void *buf, size_t len, bool write)
{
    uint8_t *p = buf;

    while (len) {
        size_t n = MIN(len, 0x1000 - (va & 0xfff));
        hwaddr pa = s->xlate ? s->xlate(s->xlate_opaque, s->dart_sid, va) : va;

        if (pa == (hwaddr)-1 ||
            address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED, p, n, write) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "s5l8920.venc: %s fault at 0x%08x\n", write ? "write" : "read", va);
            return false;
        }
        va += n;
        p += n;
        len -= n;
    }
    return true;
}

static void venc_irq_update(S5L8920VencState *s)
{
    qemu_set_irq(s->irq, (s->regs[R_INT_STATUS / 4] & s->regs[R_INT_MASK / 4]) != 0);
}

static void venc_done(void *opaque)
{
    S5L8920VencState *s = opaque;

    s->regs[R_INT_STATUS / 4] |= s->pending;
    s->pending = 0;
    venc_irq_update(s);
}

static void venc_finish(S5L8920VencState *s, uint32_t interrupt, uint64_t ns)
{
    s->pending |= interrupt;
    timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

/* Puts a command's output in the ring and moves CODEC_PTR past it. */
static bool venc_output(S5L8920VencState *s, GByteArray *out)
{
    static const uint8_t zero[32];
    uint32_t start = s->regs[R_EXT_BUF_START / 4], end = s->regs[R_EXT_BUF_END / 4], at = s->regs[R_CODEC_PTR / 4];
    uint32_t length = out->len, room = end - at, n;

    g_byte_array_append(out, zero, -length & 31);
    if (at < start || at >= end || out->len > end - start) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8920.venc: %u bytes do not fit the ring 0x%08x-0x%08x\n", length, start, end);
        return false;
    }
    n = MIN(out->len, room);
    if (!venc_dma(s, at, out->data, n, true) || !venc_dma(s, start, out->data + n, out->len - n, true)) {
        return false;
    }
    at += out->len;
    s->regs[R_CODEC_PTR / 4] = at < end ? at : at - end + start;
    s->regs[R_UNIT_SIZE / 4] = s->regs[R_VSTREAM_SIZE / 4] = length;
    return true;
}

static void venc_session(S5L8920VencState *s, VencClient *c)
{
    *c = (VencClient) {
        .width = s->regs[R_IMG_SIZE_X / 4],
        .height = s->regs[R_IMG_SIZE_Y / 4],
        .rate.qp = s->regs[R_RC_CONFIG / 4] & 63,
    };
}

static bool venc_size_ok(const VencClient *c)
{
    return c->width >= 16 && c->height >= 16 && c->width <= 2048 && c->height <= 2048 && !((c->width | c->height) & 1);
}

static bool venc_parameter_sets(S5L8920VencState *s, const VencClient *c)
{
    static const uint8_t profile_idc[4] = { 66, 77, 100, 66 };
    g_autoptr(GByteArray) out = g_byte_array_new();
    uint32_t profile = s->regs[R_PROFILE / 4], sps;

    if (!venc_size_ok(c)) {
        return false;
    }
    h264_encoder_sps(out, profile_idc[profile & 3], profile >> 2 & 63, c->width, c->height,
                     (s->regs[R_REF_PIC_SEL / 4] >> 8 & 15) + 1, false);
    sps = out->len;
    h264_encoder_pps(out, 0);
    if (!s->h2) {
        h264_encoder_pps(out, 1);   /* the driver's user side takes the H3's two apart by halving their length */
    }
    s->regs[R_HDR_SIZE / 4] = sps << 16 | (out->len - sps);
    return venc_output(s, out);
}

static bool venc_picture(S5L8920VencState *s, VencClient *c)
{
    uint32_t *r = s->regs, control = r[R_FRAME_TYPE_CTL / 4], type = control & 1 ? control >> 1 & 3 : 1;
    bool controlled = r[R_RC_CONFIG / 4] & 0x200;
    g_autoptr(GByteArray) out = g_byte_array_new();
    g_autofree uint8_t *raw = NULL, *source = NULL, *reference = NULL, *recon = NULL;
    uint32_t cw = ROUND_UP(c->width, 16), ch = ROUND_UP(c->height, 16);
    size_t luma, coded;
    H264EncoderPicture p;

    if (!venc_size_ok(c)) {
        return false;
    }
    luma = (size_t)c->width * c->height;
    coded = (size_t)cw * ch * 3 / 2;
    if (!c->idrs) {
        type = 2;
    }
    if (coded != luma * 3 / 2 && type == 1) {
        type = 0;                   /* the reference's lines past the picture are not in the guest's memory */
    }
    if (type == 2) {
        c->frame_num = 0;
    }
    raw = g_malloc(luma * 3 / 2);
    source = g_malloc(coded);
    recon = g_malloc(coded);
    if (!venc_dma(s, r[R_CUR_Y / 4], raw, luma, false) ||
        !venc_dma(s, r[R_CUR_C / 4], raw + luma, luma / 2, false)) {
        return false;
    }
    h264_encoder_pad(source, raw, c->width, c->height);
    if (type == 1) {
        reference = g_malloc(coded);
        if (!venc_dma(s, r[R_REF_PICY / 4], reference, luma, false) ||
            !venc_dma(s, r[R_REF_PICC / 4], reference + luma, luma / 2, false)) {
            return false;
        }
    }
    p = (H264EncoderPicture) {
        .width = cw,
        .height = ch,
        .source = source,
        .reference = reference,
        .recon = recon,
        .qp = controlled ? c->rate.qp : r[R_RC_CONFIG / 4] & 63,
        .frame_num = c->frame_num,
        .idr_pic_id = c->idrs & 1,
        .idr = type == 2,
        .raw = s->h2,
    };
    h264_encoder_picture(&p, out);
    c->frame_num++;
    c->idrs += p.idr;
    for (uint32_t y = 0; y < c->height * 3 / 2; y++) {
        uint32_t row = y < c->height ? y : ch + y - c->height;
        uint32_t va = y < c->height ? r[R_RECON_PICY / 4] + y * c->width
                                    : r[R_RECON_PICC / 4] + (y - c->height) * c->width;
        if (!venc_dma(s, va, recon + (size_t)row * cw, c->width, true)) {
            return false;
        }
    }
    if (r[R_ENC_STAT_LOG / 4] & 1u << 31) {
        /* Big-endian: one word, then for each slice its macroblocks, prediction error, bits, activity and, on the
         * H3, the bits of its residual. The driver ends the list by a slice of no macroblocks. */
        uint32_t log[1 + 2 * 5] = { 0, cw * ch / 256, p.sad, out->len * 8, p.intra_sad, s->h2 ? 0 : p.residual_bits };
        for (unsigned i = 0; i < ARRAY_SIZE(log); i++) {
            log[i] = cpu_to_be32(log[i]);
        }
        if (!venc_dma(s, r[R_ENC_STAT_LOG / 4] & ~(1u << 31), log, sizeof(log), true)) {
            return false;
        }
    }
    r[R_FW_INFO / 4] = p.inter << 16 | p.intra;
    r[R_STAT_ACT / 4] = p.sad / (cw * ch / 256);
    r[R_RC_QOUT / 4] = p.qp;
    venc_trace(s, "picture type %u frame_num %u qp %u %ux%u at 0x%x 0x%x: %u bytes, intra %u inter %u\n",
               type, p.frame_num, p.qp, c->width, c->height, r[R_CUR_Y / 4], r[R_CUR_C / 4], out->len, p.intra, p.inter);
    if (controlled) {
        uint32_t fps = MAX(r[R_RC_FRAME_RATE / 4], 1), bound = r[R_RC_QBOUND / 4];
        h264_encoder_rate(&c->rate, r[R_RC_BIT_RATE / 4] / fps, fps, out->len * 8, type != 1, bound & 63, bound >> 8 & 63);
    }
    return venc_output(s, out);
}

static bool venc_save(S5L8920VencState *s, VencClient *c, bool save)
{
    uint32_t state[1 + VENC_CLIENT_WORDS];
    uint32_t va = s->regs[R_STATE_ADDR / 4] & ~(1u << 31);

    if (save) {
        state[0] = cpu_to_le32(VENC_STATE_MAGIC);
        for (unsigned i = 0; i < VENC_CLIENT_WORDS; i++) {
            state[1 + i] = cpu_to_le32(((uint32_t *)c)[i]);
        }
        return venc_dma(s, va, state, sizeof(state), true);
    }
    venc_session(s, c);             /* the driver wrote the session's registers again */
    if (!venc_dma(s, va, state, sizeof(state), false)) {
        return false;
    }
    if (le32_to_cpu(state[0]) == VENC_STATE_MAGIC) {
        VencClient saved;
        for (unsigned i = 0; i < VENC_CLIENT_WORDS; i++) {
            ((uint32_t *)&saved)[i] = le32_to_cpu(state[1 + i]);
        }
        if (saved.width == c->width && saved.height == c->height) {
            *c = saved;
        }
    }
    return true;
}

static void venc_command(S5L8920VencState *s)
{
    uint32_t control = s->regs[R_FW_CONTROL / 4], op = control & 0xff, client = control >> 8 & 0xff;
    VencClient *c = (VencClient *)s->clients[client % VENC_CLIENTS];
    bool ok = client < VENC_CLIENTS;
    uint64_t ns = 100000;

    s->regs[R_UNIT_SIZE / 4] = s->regs[R_VSTREAM_SIZE / 4] = 0;
    switch (ok ? op : 0) {
    case OP_SESSION:
        venc_session(s, c);
        venc_trace(s, "session %u: %ux%u profile 0x%x refs 0x%x rc 0x%x fps %u bits/s %u qp 0x%x\n", client, c->width,
                   c->height, s->regs[R_PROFILE / 4], s->regs[R_REF_PIC_SEL / 4], s->regs[R_RC_CONFIG / 4],
                   s->regs[R_RC_FRAME_RATE / 4], s->regs[R_RC_BIT_RATE / 4], s->regs[R_RC_QBOUND / 4]);
        ok = venc_parameter_sets(s, c);
        break;
    case OP_PICTURE:
        c[VENC_CLIENTS] = c[0];
        ok = venc_picture(s, c);
        ns = (uint64_t)c->width * c->height / 256 * VENC_MB_NS;
        break;
    case OP_PICTURE_AGAIN:
        venc_trace(s, "again: ");
        c[0] = c[VENC_CLIENTS];
        ok = venc_picture(s, c);
        ns = (uint64_t)c->width * c->height / 256 * VENC_MB_NS;
        break;
    case OP_RESTORE:
    case OP_SAVE:
        ok = venc_save(s, c, op == OP_SAVE);
        break;
    default:                        /* 4, the session's end, answers nothing */
        venc_trace(s, "command 0x%x\n", control);
        return;
    }
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR, "s5l8920.venc: command 0x%x failed\n", control);
        venc_trace(s, "command 0x%x failed\n", control);
    }
    venc_finish(s, INT_DONE, ns);   /* a failure too: a client that hears nothing waits for good */
}

static uint64_t venc_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8920VencState *s = opaque;

    return s->regs[offset / 4];
}

static void venc_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    S5L8920VencState *s = opaque;

    switch (offset) {
    case R_INT_STATUS:
        return;
    case R_INT_CLEAR:
        s->regs[R_INT_STATUS / 4] = 0;
        venc_irq_update(s);
        return;
    }
    s->regs[offset / 4] = value;
    switch (offset) {
    case R_INT_MASK:
        venc_irq_update(s);
        break;
    case R_SW_RESET:
        if (value & 1) {
            timer_del(s->done);
            s->pending = 0;
            s->regs[R_INT_STATUS / 4] = s->regs[R_CODEC_PTR / 4] = 0;
            venc_irq_update(s);
        }
        break;
    case R_DMA_START:
        if (value & 1) {
            venc_trace(s, "firmware: %u bytes\n", s->regs[R_FW_SIZE / 4] * 4);
            venc_finish(s, INT_FW_LOADED, 100000);
        }
        break;
    case R_FW_START:
        if (value & 1) {
            s->regs[R_FW_INFO / 4] = FW_ALIVE;
            s->regs[R_CODEC_PTR / 4] = s->regs[R_EXT_BUF_START / 4];
        }
        break;
    case R_FW_END:
        if (value & 1) {
            venc_finish(s, INT_FW_ENDED, 100000);
        }
        break;
    case R_FRAME_START:
        if (value & 1) {
            venc_command(s);
        }
        break;
    }
}

static const MemoryRegionOps venc_ops = {
    .read = venc_read,
    .write = venc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void venc_reset(DeviceState *dev)
{
    S5L8920VencState *s = S5L8920_VENC(dev);

    timer_del(s->done);
    s->pending = 0;
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->clients, 0, sizeof(s->clients));
    qemu_set_irq(s->irq, 0);
}

static void venc_init(Object *obj)
{
    S5L8920VencState *s = S5L8920_VENC(obj);
    const char *trace = getenv("IT_VENC_TRACE");

    memory_region_init_io(&s->iomem, obj, &venc_ops, s, TYPE_S5L8920_VENC, VENC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, venc_done, s);
    s->trace = trace && *trace ? fopen(trace, "a") : NULL;
}

static const VMStateDescription venc_vmstate = {
    .name = TYPE_S5L8920_VENC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, S5L8920VencState, VENC_SIZE / 4),
        VMSTATE_UINT32_2DARRAY(clients, S5L8920VencState, VENC_CLIENTS * 2, VENC_CLIENT_WORDS),
        VMSTATE_TIMER_PTR(done, S5L8920VencState),
        VMSTATE_UINT32(pending, S5L8920VencState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property venc_properties[] = {
    DEFINE_PROP_BOOL("h2", S5L8920VencState, h2, false),            /* the S5L8920's and S5L8922's, not the A4's */
    DEFINE_PROP_UINT32("dart-sid", S5L8920VencState, dart_sid, 0),
};

static void venc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, venc_reset);
    device_class_set_props(dc, venc_properties);
    dc->vmsd = &venc_vmstate;
    dc->desc = "S5L8920/A4 H.264 encoder";
}

static const TypeInfo venc_info = {
    .name = TYPE_S5L8920_VENC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8920VencState),
    .instance_init = venc_init,
    .class_init = venc_class_init,
};

static void venc_register(void)
{
    type_register_static(&venc_info);
}
type_init(venc_register)
