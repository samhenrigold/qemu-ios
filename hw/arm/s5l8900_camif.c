/*
 * The S5L8900's camera interface ("camin,s5l8900x", AppleH1CamIn), the part of it that needs no camera: a picture read
 * from memory is scaled, turned and changed in format on its way back to memory. From iPhone OS 2.0 on it is
 * CoreSurface's accelerator, and every movie frame and every hardware-scaled picture goes through it.
 *
 * The registers are Samsung's CAMIF (S3C6400 user's manual, chapter 15): a codec path at 0x18 and a preview path
 * 0x54 above it, whose memory sources are at 0xd4 and 0x100. Without a sensor, capturing never ends, as before.
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "trace.h"

typedef struct S5L8900CamIfState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[0x1000 / 4];
} S5L8900CamIfState;

#define CIGCTRL         0x08
#define CIGCTRL_RESET   BIT(31)
#define CISTATUS_MSDONE BIT(12)

/* Where each path's registers are. The first four of `dst` are the plane's four buffers, of which a transfer uses one. */
typedef struct CamPath {
    unsigned dst, format, control, scaler, status, src, width, kick, offset, clear;
} CamPath;

static const CamPath cam_paths[2] = {
    { 0x18, 0x48, 0x4c, 0x58, 0x64, 0x0d4, 0x0f8, 0x0fc, 0x130, 0x30 },     /* codec */
    { 0x6c, 0x9c, 0xa0, 0xac, 0xb8, 0x100, 0x124, 0x128, 0x148, 0x03 },     /* preview */
};

enum { CAM_420 = 0, CAM_422 = 2, CAM_RGB = 3, CAM_NV12 = 4, CAM_SIDE = 4096 };

static bool cam_bus(uint32_t at, uint8_t *row, unsigned n, bool write)
{
    return address_space_rw(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, row, n, write) == MEMTX_OK;
}

/* A picture's planes in memory: 4:2:0 in three, NV12 in two, the rest in one. */
typedef struct CamPicture {
    unsigned kind, w, h;
    bool luma_first, rgb565;    /* 'yuvs', not '2vuy'; 'L565', not 'BGRA' */
    uint32_t base[3], pitch[3];
} CamPicture;

/* One row to or from three bytes a pixel: Y, Cb, Cr, or R, G, B. */
static bool cam_row(const CamPicture *p, unsigned y, uint8_t *px, bool write)
{
    uint8_t a[CAM_SIDE * 4], b[CAM_SIDE], c[CAM_SIDE];
    unsigned bytes = p->kind == CAM_RGB && !p->rgb565 ? 4 : p->kind == CAM_RGB || p->kind == CAM_422 ? 2 : 1;
    uint32_t at = p->base[0] + y * p->pitch[0];
    uint32_t cb = p->base[1] + y / 2 * p->pitch[1], cr = p->base[2] + y / 2 * p->pitch[2];
    bool planar = p->kind == CAM_420, nv12 = p->kind == CAM_NV12, chroma = !write || !(y & 1);

    if (!write && (!cam_bus(at, a, p->w * bytes, false) ||
                   (nv12 && !cam_bus(cb, b, ROUND_UP(p->w, 2), false)) ||
                   (planar && (!cam_bus(cb, b, DIV_ROUND_UP(p->w, 2), false) ||
                               !cam_bus(cr, c, DIV_ROUND_UP(p->w, 2), false))))) {
        return false;
    }
    for (unsigned x = 0; x < p->w; x++, px += 3) {
        uint8_t *u, *v, *l;
        if (p->kind == CAM_RGB && p->rgb565) {
            if (write) {
                stw_le_p(a + x * 2, (px[0] >> 3) << 11 | (px[1] >> 2) << 5 | px[2] >> 3);
            } else {
                unsigned k = lduw_le_p(a + x * 2);
                px[0] = (k >> 11) * 255 / 31;
                px[1] = (k >> 5 & 63) * 255 / 63;
                px[2] = (k & 31) * 255 / 31;
            }
            continue;
        }
        if (p->kind == CAM_RGB) {
            l = a + x * 4 + 2;
            u = a + x * 4 + 1;
            v = a + x * 4;
            if (write) {
                a[x * 4 + 3] = 255;
            }
        } else if (p->kind == CAM_422) {
            uint8_t *pair = a + (x & ~1u) * 2;
            l = pair + (x & 1) * 2 + !p->luma_first;
            u = pair + p->luma_first;
            v = pair + 2 + p->luma_first;
        } else {
            l = a + x;
            u = planar ? b + x / 2 : b + (x & ~1u);
            v = planar ? c + x / 2 : u + 1;
        }
        if (write) {
            *l = px[0];
            *u = px[1];
            *v = px[2];
        } else {
            px[0] = *l;
            px[1] = *u;
            px[2] = *v;
        }
    }
    return !write || (cam_bus(at, a, p->w * bytes, true) &&
                      (!chroma || !nv12 || cam_bus(cb, b, ROUND_UP(p->w, 2), true)) &&
                      (!chroma || !planar || (cam_bus(cb, b, DIV_ROUND_UP(p->w, 2), true) &&
                                              cam_bus(cr, c, DIV_ROUND_UP(p->w, 2), true))));
}

/* BT.601 with luma in 16...235, as the movies and the JPEG block's pictures are. */
static void cam_color(uint8_t *px, size_t n, bool to_rgb)
{
    for (; n--; px += 3) {
        int a = px[0], b = px[1], c = px[2], o[3];
        if (to_rgb) {
            int l = (a - 16) * 76309 + 32768;
            b -= 128;
            c -= 128;
            o[0] = (l + 104597 * c) >> 16;
            o[1] = (l - 25675 * b - 53279 * c) >> 16;
            o[2] = (l + 132201 * b) >> 16;
        } else {
            o[0] = 16 + ((16829 * a + 33039 * b + 6416 * c + 32768) >> 16);
            o[1] = 128 + ((-9714 * a - 19071 * b + 28784 * c + 32768) >> 16);
            o[2] = 128 + ((28784 * a - 24103 * b - 4681 * c + 32768) >> 16);
        }
        for (unsigned i = 0; i < 3; i++) {
            px[i] = MIN(255, MAX(0, o[i]));
        }
    }
}

/* Scaled down by the average of what each pixel covers; up, or alike, by the nearest. */
static void cam_sample(const uint8_t *in, unsigned w, unsigned h, unsigned ow, unsigned oh,
                       unsigned x, unsigned y, uint8_t *px)
{
    unsigned x0 = (uint64_t)x * w / ow, x1 = MAX(x0 + 1, (uint64_t)(x + 1) * w / ow);
    unsigned y0 = (uint64_t)y * h / oh, y1 = MAX(y0 + 1, (uint64_t)(y + 1) * h / oh);
    unsigned sum[3] = { 0 }, n = (x1 - x0) * (y1 - y0);

    for (unsigned v = y0; v < y1; v++) {
        for (unsigned u = x0; u < x1; u++) {
            for (unsigned c = 0; c < 3; c++) {
                sum[c] += in[((size_t)v * w + u) * 3 + c];
            }
        }
    }
    for (unsigned c = 0; c < 3; c++) {
        px[c] = (sum[c] + n / 2) / n;
    }
}

static bool cam_transfer(S5L8900CamIfState *s, const CamPath *p)
{
    const uint32_t *r = s->regs, *src = r + p->src / 4;
    uint32_t mode = r[p->kick / 4], format = r[p->format / 4], scaler = r[p->scaler / 4];
    CamPicture in = {
        .kind = extract32(mode, 12, 3), .w = r[p->width / 4], .rgb565 = !extract32(scaler, 13, 2),
        .luma_first = mode & 0x10, .base = { src[0], src[1], src[2] },
    };
    /* Turned a quarter, the scaler's width is the picture's height in memory. */
    bool turn = format & BIT(13), down = format & BIT(14), across = format & BIT(15);
    unsigned ow = extract32(format, 16, 13), oh = extract32(format, 0, 13), kind = extract32(format, 29, 3);
    CamPicture out = {
        .kind = kind, .w = turn ? oh : ow, .h = turn ? ow : oh, .rgb565 = !extract32(scaler, 11, 2),
        .luma_first = !(r[p->control / 4] & 2),
        .base = { r[p->dst / 4], r[p->dst / 4 + 4], r[p->dst / 4 + 8] },
    };
    const uint32_t *skip = r + p->offset / 4;       /* pixels after each row; a chroma plane's are half as many */
    unsigned bytes = in.kind == CAM_RGB && !in.rgb565 ? 4 : in.kind == CAM_RGB || in.kind == CAM_422 ? 2 : 1;

    if (!in.w || in.w > CAM_SIDE || !ow || !oh || ow > CAM_SIDE || oh > CAM_SIDE ||
        (in.kind != CAM_420 && in.kind != CAM_422 && in.kind != CAM_RGB && in.kind != CAM_NV12) ||
        (kind != CAM_420 && kind != CAM_422 && kind != CAM_RGB && kind != CAM_NV12)) {
        return false;
    }
    /* The source's height is only in where its first plane ends. */
    in.pitch[0] = in.w * bytes + src[6];
    in.pitch[1] = (in.kind == CAM_NV12 ? ROUND_UP(in.w, 2) : DIV_ROUND_UP(in.w, 2)) + src[7];
    in.pitch[2] = DIV_ROUND_UP(in.w, 2) + src[8];
    uint32_t span = src[3] - src[0] - in.w * bytes;
    if (src[3] < src[0] + in.w * bytes || !in.pitch[0] || span / in.pitch[0] >= CAM_SIDE) {
        return false;
    }
    in.h = span / in.pitch[0] + 1;
    out.pitch[0] = (out.w + skip[0]) * (kind == CAM_RGB && !out.rgb565 ? 4 : kind == CAM_RGB || kind == CAM_422 ? 2 : 1);
    out.pitch[1] = kind == CAM_NV12 ? out.w + skip[2] : (out.w + skip[2]) / 2;
    out.pitch[2] = (out.w + skip[4]) / 2;

    g_autofree uint8_t *px = g_malloc((size_t)in.w * in.h * 3);
    for (unsigned y = 0; y < in.h; y++) {
        if (!cam_row(&in, y, px + (size_t)y * in.w * 3, false)) {
            return false;
        }
    }
    if ((in.kind == CAM_RGB) != (kind == CAM_RGB)) {
        cam_color(px, (size_t)in.w * in.h, kind == CAM_RGB);
    }
    g_autofree uint8_t *row = g_malloc(out.w * 3);
    for (unsigned y = 0; y < out.h; y++) {
        for (unsigned x = 0; x < out.w; x++) {
            unsigned u = turn ? y : x, v = turn ? oh - 1 - x : y;       /* clockwise */
            cam_sample(px, in.w, in.h, ow, oh, across ? ow - 1 - u : u, down ? oh - 1 - v : v, row + x * 3);
        }
        if (!cam_row(&out, y, row, true)) {
            return false;
        }
    }
    return true;
}

static uint64_t cam_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((S5L8900CamIfState *)opaque)->regs[addr / 4];
}

static void cam_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    S5L8900CamIfState *s = opaque;
    const uint32_t *r = s->regs;

    if (addr == cam_paths[0].status || addr == cam_paths[1].status) {
        return;
    }
    s->regs[addr / 4] = value;
    for (unsigned i = 0; i < ARRAY_SIZE(cam_paths); i++) {
        const CamPath *p = &cam_paths[i];
        if (addr == CIGCTRL && (value & (CIGCTRL_RESET | p->clear))) {
            s->regs[p->status / 4] = 0;
        } else if (addr == p->kick && (value & 1)) {
            bool ok = cam_transfer(s, p);
            trace_s5l8900_camif_transfer(i, value, r[p->width / 4], r[p->format / 4], r[p->scaler / 4], ok);
            s->regs[p->kick / 4] &= ~1u;
            s->regs[p->status / 4] = CISTATUS_MSDONE;
        }
    }
    qemu_set_irq(s->irq, (r[cam_paths[0].status / 4] | r[cam_paths[1].status / 4]) != 0);
}

static const MemoryRegionOps cam_ops = {
    .read = cam_read,
    .write = cam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void cam_reset(DeviceState *dev)
{
    S5L8900CamIfState *s = (S5L8900CamIfState *)dev;
    memset(s->regs, 0, sizeof(s->regs));
    qemu_irq_lower(s->irq);
}

static void cam_init(Object *obj)
{
    S5L8900CamIfState *s = (S5L8900CamIfState *)obj;
    memory_region_init_io(&s->iomem, obj, &cam_ops, s, "s5l8900-camif", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription cam_vmstate = {
    .name = "s5l8900-camif",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, S5L8900CamIfState, 0x1000 / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void cam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &cam_vmstate;
    device_class_set_legacy_reset(dc, cam_reset);
}

static const TypeInfo cam_type = {
    .name = "s5l8900.camif",
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8900CamIfState),
    .instance_init = cam_init,
    .class_init = cam_class_init,
};

static void cam_register(void)
{
    type_register_static(&cam_type);
}
type_init(cam_register)
