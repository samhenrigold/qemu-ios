#include "qemu/osdep.h"
#include "exec/cpu-common.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "trace.h"

/* 7E18 AppleM2ScalerCSCDriver: 0xc0732388 programs formats, 0xc07323f0
 * source geometry, 0xc073246c destination geometry, 0xc0730288 acknowledges
 * completion. The device-tree scaler node supplies VIC interrupt 0x25. */
typedef struct {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[0x1000 / 4];
    /* iPad: buffers are dart2 IOVAs (DT mapper-scaler, stream 2). */
    hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid);
    void *xlate_opaque;
    unsigned sid;
    uint32_t version;   /* +0x260, the block's version: 0 on the S5L8720 (no tiled buffers) */
    QEMUTimer *done;    /* the running transfer's end */
} IPodScalerState;

void ipod_scaler_set_iommu(DeviceState *dev,
                           hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid),
                           void *opaque, unsigned sid);
void ipod_scaler_set_iommu(DeviceState *dev,
                           hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid),
                           void *opaque, unsigned sid)
{
    IPodScalerState *s = (IPodScalerState *)dev;

    s->xlate = xlate;
    s->xlate_opaque = opaque;
    s->sid = sid;
}

/*
 * AppleM2ScalerCSCDriver reads +0x260 once at start (8F190 0x80a45696, kept at driver+0x34) and gates features
 * on it: tiled buffers from 0x20002, more capabilities past 0x20006 and past 0x40006. 4.3's QuartzCore scales an
 * EAGL layer from a tiled surface, which version 0 refuses ("Scaler block (version = 0x0) for this chip does not
 * support tiled buffers"). scaler_row addresses a tiled buffer's tiles; their pixels are linear, as the host writes them.
 */
void ipod_scaler_set_version(DeviceState *dev, uint32_t version);
void ipod_scaler_set_version(DeviceState *dev, uint32_t version)
{
    IPodScalerState *s = (IPodScalerState *)dev;

    s->version = version;
    s->regs[0x260 / 4] = version;
}

static hwaddr scaler_pa(IPodScalerState *s, uint32_t va)
{
    return s->xlate ? s->xlate(s->xlate_opaque, va, s->sid) : va;
}

/* Write `len` bytes at a bus address (an IOVA behind the IOMMU), a page at a
 * time. False if any page is unmapped. */
static bool scaler_write_bus(IPodScalerState *s, uint32_t va, const void *buf,
                             unsigned len)
{
    const uint8_t *p = buf;

    while (len) {
        unsigned n = MIN(len, 0x1000 - (va & 0xfff));
        hwaddr pa = scaler_pa(s, va);

        if (pa == (hwaddr)-1) {
            return false;
        }
        cpu_physical_memory_write(pa, p, n);
        va += n;
        p += n;
        len -= n;
    }
    return true;
}

/*
 * The bus address of row `y` of a buffer programmed at `stride` bytes a row (+0x1c/+0x3c). A tiled buffer (+0x10/+0x30
 * bit 10, which AppleM2ScalerCSCHal sets from the request's isSourceTiled/isDestTiled: 9B206 0x80a4e286) is a grid
 * of 4 KiB tiles, 16 rows of 256 bytes each, a power of two of them across (potTilesX; the stride is potTilesX * 256
 * bytes), so a row of tiles is 16 strides long; the kernel maps the surface's own pages a tile apiece through the DART
 * from the start of each row of tiles and leaves the padding past them unmapped (isTiledAddressSourceMisaligned's
 * potTilesX, potTilesY and PAGE_SIZE). The tile pages hold the surface as the CPU sees it, which is how the GL bridge
 * writes it: rows of `pitch` = tilesX * 256 bytes, linear across a row of tiles. A 1x iPad app's 2x destination
 * (960x640 at 4096: 15 of each 16 pages; issue 47), the iPad 3.2 Zoom source (11 of 16 at 683 wide) and 5.1.1's 2x
 * source (320x480 at 2048: 5 of 8; issue 96) are tiled; a linear buffer is read at its stride, whatever the stride.
 */
static uint32_t scaler_row(uint32_t base, unsigned y, unsigned stride, unsigned pitch, bool tiled)
{
    return tiled ? base + y / 16 * 16 * stride + y % 16 * pitch : base + y * stride;
}

/* Read `len` bytes at a bus address, a page at a time. False if any page is unmapped. */
static bool scaler_read_bus(IPodScalerState *s, uint32_t va, void *buf, unsigned len)
{
    uint8_t *p = buf;

    while (len) {
        unsigned n = MIN(len, 0x1000 - (va & 0xfff));
        hwaddr pa = scaler_pa(s, va);

        if (pa == (hwaddr)-1) {
            return false;
        }
        cpu_physical_memory_read(pa, p, n);
        va += n;
        p += n;
        len -= n;
    }
    return true;
}

/*
 * 32-bit RGB to 32-bit RGB with scaling: what Accessibility > Zoom asks for.
 * CA renders the visible crop (683x512 at 1.5x on the iPad) and the scaler
 * blows it up onto the framebuffer. +0x10/+0x30 formats (low 3 bits 6 =
 * 32 bpp, same layout both sides, so pixels are copied as they are), +0x14
 * source, +0x1c source stride in pixels, +0x24 source w << 16 | h, +0x34
 * destination, +0x3c destination stride in pixels, +0x40 destination
 * w << 16 | h, +0x50/+0x54 x/y step in 16.16.
 *
 * Both sides are addressed the same way (scaler_row), tiled or linear as
 * their format says. The iPad 3.2 Zoom source is tiled; 4.x's crop on the
 * iPhone 4 is linear at the stride it programs (432 pixels for a 427-wide
 * crop, not a multiple of 64), which reading the source as packed at
 * ALIGN(w, 64) sheared into streaks.
 * ponytail: nearest sampling where the hardware has polyphase taps at +0x70
 * on.
 */
static bool scaler_rgb(IPodScalerState *s)
{
    uint32_t *r = s->regs;
    unsigned sw = (r[0x24 / 4] >> 16) & 0x1fff, sh = r[0x24 / 4] & 0x1fff;
    unsigned dw = (r[0x40 / 4] >> 16) & 0x1fff, dh = r[0x40 / 4] & 0x1fff;
    unsigned ss = (r[0x1c / 4] & 0xffff) * 4, ds = (r[0x3c / 4] & 0xffff) * 4, pitch = sw;
    uint32_t sx = r[0x50 / 4], sy = r[0x54 / 4];
    bool stiled = r[0x10 / 4] & 0x400, dtiled = r[0x30 / 4] & 0x400;

    if ((r[0x10 / 4] & 7) != 6 || (r[0x30 / 4] & 7) != 6 || !sw || !sh ||
        !dw || !dh || sw > 2048 || sh > 2048 || dw > 2048 || dh > 2048 ||
        ss < sw * 4 || ds < dw * 4) {
        return false;
    }
    /* Rotated 90 degrees when the steps walk the destination's rows down the source's
     * columns: a 1x iPhone app on the iPad's landscape panel (320x480 -> 480x320 at 1:1,
     * 960x640 at 2x), the way the rest of the portrait UI is turned. */
    bool rot = sx && sy && sw != sh && ((uint64_t)dw * sx) >> 16 == sh && ((uint64_t)dh * sy) >> 16 == sw;
    /* +0x58 bits 0-1 are the turn (11D257 AppleM2ScalerCSCDriver 0x808457f8): 3 is a quarter turn clockwise,
     * the source's top row along the destination's right edge. CoreAnimation asks for it to put a landscape-right
     * app's 960x640 layer on the iPhone 4's portrait panel; turned the other way, the app showed upside down
     * (issue 47). */
    bool cw = rot && (r[0x58 / 4] & 3) == 3;
    sx = sx ? sx : ((uint64_t)sw << 16) / dw;
    sy = sy ? sy : ((uint64_t)sh << 16) / dh;
    g_autofree uint8_t *src = g_malloc((size_t)pitch * sh * 4);
    for (unsigned y = 0; y < sh; y++) {
        if (!scaler_read_bus(s, scaler_row(r[0x14 / 4], y, ss, ROUND_UP(sw * 4, 256), stiled),
                             src + (size_t)y * pitch * 4, sw * 4)) {
            return false;
        }
    }
    g_autofree uint32_t *row = g_new(uint32_t, dw);
    for (unsigned y = 0; y < dh; y++) {
        const uint32_t *line = (const uint32_t *)src +
            (size_t)MIN(((uint64_t)y * sy) >> 16, sh - 1) * pitch;

        for (unsigned x = 0; x < dw; x++) {
            if (cw) {       /* destination (x, y) is source column y, row sh - 1 - x */
                unsigned v = sh - 1 - MIN(((uint64_t)x * sx) >> 16, sh - 1);
                row[x] = ((const uint32_t *)src)[(size_t)v * pitch + MIN(((uint64_t)y * sy) >> 16, sw - 1)];
            } else if (rot) {   /* destination (x, y) is source column sw - 1 - y, row x */
                unsigned u = sw - 1 - MIN(((uint64_t)y * sy) >> 16, sw - 1);
                row[x] = ((const uint32_t *)src)[(size_t)MIN(((uint64_t)x * sx) >> 16, sh - 1) * pitch + u];
            } else {
                row[x] = line[MIN(((uint64_t)x * sx) >> 16, sw - 1)];
            }
        }
        if (!scaler_write_bus(s, scaler_row(r[0x34 / 4], y, ds, ROUND_UP(dw * 4, 256), dtiled), row, dw * 4)) {
            return false;
        }
    }
    return true;
}

/*
 * NV12 to NV12, turned 90 degrees when the destination's orientation is the source's turned: how 4.x puts a
 * decoded movie frame (VXD's 480x270 at stride 512) upright for the iPhone 4's portrait panel
 * (270x480 at stride 320), formats +0x10/+0x30 both 0, planes at +0x14/+0x18 and +0x34/+0x38, plane
 * strides in bytes at +0x1c and +0x3c (UV << 16 | Y). The camera's viewfinder takes the same path scaled
 * down: the ISP's 2592x1936 frame to 640x852, turned. Each side's planes are tiled or linear as its format's
 * bit 10 says (scaler_row), as for RGB: AppleM2ScalerCSCHal sets the bit whatever the format.
 * +0x58 is the turn: bits 0-1 clockwise quarter turns (3) or the other way (1), of the source flipped left to right
 * (bit 2) or top to bottom (bit 3). A movie and the back camera ask for 3, the front camera's viewfinder, a mirror,
 * for 5 (10A405), 0xb (11D257, 14G60) or, on an iPad, 8 (14G60).
 * ponytail: nearest sampling where the hardware has polyphase taps.
 * shortcut: a half turn (2) isn't made. The iPad 2 asks for one, of cameras mounted the other way up, which
 * ios-camera.m's aren't; make both if anything else needs one.
 */
static bool scaler_nv12(IPodScalerState *s)
{
    uint32_t *r = s->regs;
    unsigned sw = (r[0x24 / 4] >> 16) & 0x1fff, sh = r[0x24 / 4] & 0x1fff;
    unsigned dw = (r[0x40 / 4] >> 16) & 0x1fff, dh = r[0x40 / 4] & 0x1fff;
    unsigned sys = r[0x1c / 4] & 0xffff, suvs = r[0x1c / 4] >> 16;
    unsigned dys = r[0x3c / 4] & 0xffff, duvs = r[0x3c / 4] >> 16;
    bool rot = sw != sh && dw != dh && (sw > sh) != (dw > dh);
    unsigned turn = r[0x58 / 4];
    bool ccw = (turn & 3) == 1, flip_u = turn & 4, flip_v = turn & 8;
    bool stiled = r[0x10 / 4] & 0x400, dtiled = r[0x30 / 4] & 0x400;

    if ((r[0x10 / 4] & 7) || (r[0x30 / 4] & 7) || !sw || !sh || sw > 4096 || sh > 4096 || (sw | sh) & 1 ||
        !dw || !dh || (dw | dh) & 1 || sys < sw || suvs < sw || dys < dw || duvs < dw) {
        return false;
    }
    g_autofree uint8_t *y = g_malloc((size_t)sw * sh), *uv = g_malloc((size_t)sw * sh / 2);
    g_autofree uint8_t *row = g_malloc(dw);
    for (unsigned i = 0; i < sh; i++) {
        if (!scaler_read_bus(s, scaler_row(r[0x14 / 4], i, sys, ROUND_UP(sw, 256), stiled), y + (size_t)i * sw, sw) ||
            (!(i & 1) && !scaler_read_bus(s, scaler_row(r[0x18 / 4], i / 2, suvs, ROUND_UP(sw, 256), stiled),
                                          uv + (size_t)i / 2 * sw, sw))) {
            return false;
        }
    }
    /* Destination (x, j) samples source column j, row x when turned, scaled to the source's size. */
    bool back_u = flip_u != (rot && ccw), back_v = flip_v != (rot && !ccw);
    for (unsigned j = 0; j < dh; j++) {
        for (unsigned x = 0; x < dw; x++) {
            unsigned u = rot ? (uint64_t)j * sw / dh : (uint64_t)x * sw / dw;
            unsigned v = rot ? (uint64_t)x * sh / dw : (uint64_t)j * sh / dh;
            row[x] = y[(size_t)(back_v ? sh - 1 - v : v) * sw + (back_u ? sw - 1 - u : u)];
        }
        if (!scaler_write_bus(s, scaler_row(r[0x34 / 4], j, dys, ROUND_UP(dw, 256), dtiled), row, dw)) {
            return false;
        }
    }
    for (unsigned j = 0; j < dh / 2; j++) {      /* chroma pairs, the same turn at half size */
        for (unsigned x = 0; x < dw / 2; x++) {
            unsigned u = rot ? (uint64_t)j * sw / dh : (uint64_t)x * sw / dw;
            unsigned v = rot ? (uint64_t)x * sh / dw : (uint64_t)j * sh / dh;
            const uint8_t *c = uv + (size_t)(back_v ? sh / 2 - 1 - v : v) * sw + 2 * (back_u ? sw / 2 - 1 - u : u);
            row[2 * x] = c[0];
            row[2 * x + 1] = c[1];
        }
        if (!scaler_write_bus(s, scaler_row(r[0x38 / 4], j, duvs, ROUND_UP(dw, 256), dtiled), row, dw)) {
            return false;
        }
    }
    return true;
}

static bool scaler_range(uint64_t base, unsigned stride, unsigned rows,
                         unsigned bytes)
{
    return rows && stride >= bytes && base >= 0x08000000 &&
           base + (uint64_t)(rows - 1) * stride + bytes <= 0x10000000;
}

static bool scaler_convert(IPodScalerState *s)
{
    uint32_t *r = s->regs;
    unsigned w = (r[0x24 / 4] >> 16) & 0x1fff, h = r[0x24 / 4] & 0x1fff;
    unsigned dw = (r[0x40 / 4] >> 16) & 0x1fff, dh = r[0x40 / 4] & 0x1fff;
    unsigned ys = r[0x1c / 4] & 0xffff, uvs = r[0x1c / 4] >> 16;
    unsigned fmt = r[0x30 / 4] & 7, bpp = fmt == 4 ? 2 : 4;
    unsigned ds = (r[0x3c / 4] & 0xffff) * bpp;
    uint32_t ybase = r[0x14 / 4], uvbase = r[0x18 / 4], dest = r[0x34 / 4];
    bool stiled = r[0x10 / 4] & 0x400, dtiled = r[0x30 / 4] & 0x400;
    /* Match the existing RGB/NV12 nearest-sample scaling approximation.
     * Both planes retain their independent strides and tiling. Native Photos
     * uses this path to fit decoded camera images to the screen. */
    if (!w || !h || w > 4096 || h > 4096 || (w | h) & 1 ||
        !dw || !dh || dw > 4096 || dh > 4096 ||
        (r[0x10 / 4] & ~0x400u) || (fmt != 4 && fmt != 6) || (r[0x30 / 4] & ~0x407u) ||
        r[0x20 / 4] || ((r[0x58 / 4] & 3) && (w != dw || h != dh)) || ys < w || uvs < w || ds < dw * bpp ||
        (!s->xlate && (!scaler_range(ybase, ys, h, w) ||
                       !scaler_range(uvbase, uvs, h / 2, w) ||
                       !scaler_range(dest, ds, dh, dw * bpp)))) return false;
    g_autofree uint8_t *yplane = g_malloc((size_t)w * h);
    g_autofree uint8_t *uvplane = g_malloc((size_t)w * h / 2);
    g_autofree uint8_t *row = g_malloc(dw * bpp);
    /* Snapshot sources before writing: IOSurface transfers may alias. Through the DART on the S5L8920 (3GS). */
    for (unsigned y = 0; y < h; y++) {
        if (!scaler_read_bus(s, scaler_row(ybase, y, ys, ROUND_UP(w, 256), stiled), yplane + y * w, w) ||
            (!(y & 1) && !scaler_read_bus(s, scaler_row(uvbase, y / 2, uvs, ROUND_UP(w, 256), stiled),
                                          uvplane + (y / 2) * w, w))) {
            return false;
        }
    }
    int matrix[9];
    for (unsigned i = 0; i < 9; i++) {
        unsigned v = r[0x220 / 4 + i] & 0xfff;
        matrix[i] = (v ^ 0x800) - 0x800;
    }
    /* A scaled turn (+0x58 bits 0-1, which scaler_rgb honors) is refused above, as every scaled transfer was
     * before scaling came in; a 1:1 one is converted unturned, as the movie path always did. An unscaled side
     * steps by one whatever +0x50/+0x54 hold. */
    uint32_t sx = w == dw ? 0x10000 : r[0x50 / 4] ? r[0x50 / 4] : ((uint64_t)w << 16) / dw;
    uint32_t sy = h == dh ? 0x10000 : r[0x54 / 4] ? r[0x54 / 4] : ((uint64_t)h << 16) / dh;
    for (unsigned y = 0; y < dh; y++) {
        unsigned v = MIN(((uint64_t)y * sy) >> 16, h - 1);
        for (unsigned x = 0; x < dw; x++) {
            unsigned u = MIN(((uint64_t)x * sx) >> 16, w - 1);
            int in[] = { yplane[v * w + u] - ((r[1] & 0x200) ? 16 : 0),
                         uvplane[(v / 2) * w + (u & ~1u)] - 128,
                         uvplane[(v / 2) * w + (u & ~1u) + 1] - 128 };
            unsigned rgb[3];
            for (unsigned c = 0; c < 3; c++) {
                int v = (matrix[c * 3] * in[0] + matrix[c * 3 + 1] * in[1] +
                         matrix[c * 3 + 2] * in[2] + 256) >> 9;
                rgb[c] = MIN(255, MAX(0, v));
            }
            if (fmt == 4) {
                stw_le_p(row + x * 2, ((rgb[0] >> 3) << 11) |
                         ((rgb[1] >> 2) << 5) | (rgb[2] >> 3));
            } else {
                row[x * 4] = rgb[2]; row[x * 4 + 1] = rgb[1];
                row[x * 4 + 2] = rgb[0]; row[x * 4 + 3] = 255;
            }
        }
        if (!scaler_write_bus(s, scaler_row(dest, y, ds, ROUND_UP(dw * bpp, 256), dtiled), row, dw * bpp)) {
            return false;
        }
    }
    return true;
}

static void scaler_irq(IPodScalerState *s)
{
    qemu_set_irq(s->irq, (s->regs[2] & s->regs[3] & 1) != 0);
}

static uint64_t scaler_read(void *opaque, hwaddr off, unsigned size)
{
    IPodScalerState *s = opaque;
    return s->regs[off / 4];
}

/*
 * A transfer ends some time after its start, as the block's does: 1 ns a destination pixel (0.6 ms for 640x960), at
 * least 20 us. The pixels are written at the start; the busy bit (+0x4 bit 0) stays set and the done interrupt waits
 * for the end. The end gates the frame: backboardd swaps a landscape game's turned frame only once it is done, so a
 * transfer still running at the VBL costs the game a whole frame. Done at the start write, the interrupt reached the driver's workloop while the
 * submitting thread held the command gate, and the workloop took the CPU the moment the gate opened: the completion
 * of an asynchronous transfer freed the request before AppleM2ScalerCSCDriver's submit path read the request's
 * callback, so the submit path took the freed memory for a synchronous request, released a null DMA command and
 * the kernel panicked (fault_addr 0x280, in SpringBoard, an iPhone 4 on 4.2.1 putting its third app away).
 */
static void scaler_complete(void *opaque)
{
    IPodScalerState *s = opaque;

    s->regs[1] &= ~1u;
    s->regs[3] |= 1;
    scaler_irq(s);
}

static void scaler_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    IPodScalerState *s = opaque;
    trace_ipod_scaler_reg_write(s->iomem.addr, off, value);
    if (off == 0xc) s->regs[3] &= ~value;
    else s->regs[off / 4] = value;
    if (off == 4 && (value & 2)) {
        timer_del(s->done);
        memset(s->regs, 0, sizeof(s->regs));
        s->regs[0x260 / 4] = s->version;
    } else if (off == 4 && (value & 1)) {
        uint64_t pixels = (uint64_t)((s->regs[0x40 / 4] >> 16) & 0x1fff) * (s->regs[0x40 / 4] & 0x1fff);

        if (timer_pending(s->done)) {   /* started again before the last one ended: that one ends now */
            timer_del(s->done);
            s->regs[3] |= 1;
        }
        bool converted = scaler_convert(s) || scaler_rgb(s) || scaler_nv12(s);
        trace_ipod_scaler_transfer(s->iomem.addr, s->sid, s->regs[4], s->regs[5],
                                  s->regs[9], s->regs[12], s->regs[13],
                                  s->regs[16], converted);
        if (!converted) error_report("scaler: unsupported or invalid transfer %08x -> %08x geometry %08x -> %08x",
            s->regs[4], s->regs[12], s->regs[9], s->regs[16]);
        timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MAX(20000, pixels));
    }
    scaler_irq(s);
}

static const MemoryRegionOps scaler_ops = {
    .read = scaler_read, .write = scaler_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* 5.x's reset polls +0x4 and +0x10 with byte loads (9A334 0x809cfddc ldrb): a word access serves them */
    .valid.min_access_size = 1, .valid.max_access_size = 4,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

static void scaler_reset(DeviceState *dev)
{
    IPodScalerState *s = (IPodScalerState *)dev;
    timer_del(s->done);
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[0x260 / 4] = s->version;
    scaler_irq(s);
}

static void scaler_init(Object *obj)
{
    IPodScalerState *s = (IPodScalerState *)obj;
    memory_region_init_io(&s->iomem, obj, &scaler_ops, s, "scaler-csc", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, scaler_complete, s);
}

static int scaler_post_load(void *opaque, int version_id)
{
    scaler_irq(opaque);
    return 0;
}

static const VMStateDescription scaler_vmstate = {
    .name = "ipod-scaler", .version_id = 2, .minimum_version_id = 2,
    .post_load = scaler_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, IPodScalerState, 0x1000 / 4),
        VMSTATE_TIMER_PTR(done, IPodScalerState),
        VMSTATE_END_OF_LIST()
    },
};

static void scaler_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &scaler_vmstate;
    device_class_set_legacy_reset(dc, scaler_reset);
}

static const TypeInfo scaler_type = {
    .name = "ipodtouch.scaler", .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodScalerState), .instance_init = scaler_init,
    .class_init = scaler_class_init,
};
static void scaler_register(void) { type_register_static(&scaler_type); }
type_init(scaler_register)
