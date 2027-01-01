#include "hw/arm/ipod_touch_lcd.h"
#include "hw/arm/spike-probe.h"
#include "hw/arm/panel-gamma.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "ui/pixel_ops.h"
#include "ui/console.h"
#include "hw/display/framebuffer.h"
#include "exec/cpu-common.h"
#include "qemu/log.h"
#include "hw/arm/guest-services/gles.h"
#include "trace.h"
#include "hw/trace-printf.h"

static int lcd_brightness = 255;

bool lcd_backlight_is_off(void)
{
    return qatomic_read(&lcd_brightness) == 0;
}

static int (*backlight_read)(void *);
static void *backlight_opaque;

void ios_backlight_register(int (*read)(void *opaque), void *opaque)
{
    backlight_opaque = opaque;
    backlight_read = read;
}

int ios_backlight_level(void)
{
    return backlight_read ? backlight_read(backlight_opaque) : -1;
}

#define LCD_FB_WIDTH  320     /* the shipped panel; s->pw/s->ph are this one's */
#define LCD_FB_HEIGHT 480

static bool lcd_panel_is_native(const IPodTouchLCDState *s)
{
    return s->pw == LCD_FB_WIDTH && s->ph == LCD_FB_HEIGHT;
}

/*
 * -trace ipod_touch_lcd_frame_log: one line per frame-pipeline event, with both clocks.
 *
 * Frame timing on this machine has three stages and they are paced by three
 * different things, so a trace that only records one of them cannot tell a
 * dropped guest frame from a host sampling artifact:
 *
 *   vsync  the model's 60 Hz frame interrupt to the guest
 *   flip   the guest writing a new scanout base to reg 0x24 (a present)
 *   scan   this model reading the framebuffer out to the host window
 *
 * Timestamps are taken here rather than on the host's stderr reader because
 * pipe buffering adds tens of milliseconds of jitter to a 16 ms signal.
 */
static int lcd_frametrace(void)
{
    return trace_event_get_state_backends(TRACE_IPOD_TOUCH_LCD_FRAME_LOG);
}

/*
 * The same caching for the two flags consulted from the MMIO handlers. Both
 * sit on paths the guest hits constantly -- IT_LCD_READY guards registers this
 * file's own comment describes as "polled thousands of times", and LCD_TRACE was
 * read on every single register write -- and getenv() is a linear scan of
 * environ each time, run synchronously on the vCPU thread. None of these are
 * meant to be togglable mid-run.
 */
static int lcd_ready_hack(void)
{
    static int on = -1;
    if (on < 0) {
        on = getenv("IT_LCD_READY") ? 1 : 0;
    }
    return on;
}

static int lcd_trace(void)
{
    return trace_event_get_state_backends(TRACE_IPOD_TOUCH_LCD_LOG);
}


/*
 * IT_VSYNC_DIVISOR: deliver the panel's frame interrupt every Nth period.
 *
 * The panel signals 60 Hz because that is what the hardware did, but under an
 * interpreter the guest may only manage one or two frames a second. It still
 * takes all sixty interrupts and runs the whole compositing path for each,
 * discovering only at the end that it is out of time -- so the great majority
 * of that work is thrown away, and the frames it does finish are late. Asking
 * for fewer frames it can actually complete may produce more of them.
 */
static int lcd_vsync_divisor(void)
{
    static int n = -1;
    if (n < 0) {
        const char *v = getenv("IT_VSYNC_DIVISOR");
        n = v ? atoi(v) : 1;
        if (n < 1) {
            n = 1;
        }
    }
    return n;
}

/* True while refresh_timer_tick is driving a frame out; see lcd_refresh(). */
static bool lcd_in_vsync_present;

/* The last frame went from the GPU to the page (gles_scanout_present), past the console's surface. */
bool lcd_console_behind;
#ifdef __EMSCRIPTEN__
/* The committed frame (lcd_commit) is the GPU's copy, and `front` is behind. */
static bool lcd_front_on_gpu;
#endif

static int lcd_vsync_legacy(void)
{
    static int on = -1;
    if (on < 0) {
        on = getenv("IT_LCD_VSYNC_LEGACY") ? 1 : 0;
    }
    return on;
}

static int lcd_vsync_trace(void)
{
    return trace_event_get_state_backends(TRACE_IPOD_TOUCH_LCD_VSYNC_LOG);
}

static void lcd_ft(const char *ev, uint32_t arg)
{
    if (!lcd_frametrace()) {
        return;
    }
    TRACE_PRINTF(trace_ipod_touch_lcd_frame_log, "[FT] %s %" PRId64 " %" PRId64 " 0x%08x\n", ev,
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), arg);
}

/* 7E18 AppleM2CLCD enables sources at +8 and acknowledges +0xc with W1C.
 * Its idle path clears enable bit 0; a constant status of 1 and an interrupt
 * driven by the last acknowledgment caused unexpected interrupts at 60 Hz. */
/*
 * S5L8900 (iPod touch 1G) window-1 register layout, mapped onto the S5L8720
 * offsets this model decodes. The two CLCD generations keep the same
 * per-window fields (depth, framebuffer base, horizontal span, resolution) at
 * different offsets, and the 8900's frame interrupt has no enable/status pair:
 * it is raised every frame and acknowledged by any write to +0x18. Offsets the
 * 8900 layout does not share (LCDCON2 at +8, the VIDCON block at +0x200) are
 * stored in plane_regs and otherwise ignored. Registers 0x8/0xC are the
 * 8720's IRQ enable/status and must not be reached from the 8900 map, so those
 * addresses translate to an unused slot.
 */
static hwaddr lcd_s5l8900_offset(hwaddr addr)
{
    switch (addr) {
    case 0x5c: return 0x20;   /* W1 depth (0x700) */
    case 0x60: return 0x24;   /* W1 framebuffer base */
    case 0x64: return 0x30;   /* W1 resolution */
    case 0x68: return 0x28;   /* W1 hspan (pixels, 0x140) */
    case 0x8:
    case 0xC:
    case 0x14:
    case 0x18: return 0x10;   /* LCDCON2, irq enable/status: handled by the caller */
    default:   return addr;
    }
}

/* Where `len` bytes at a bus address are in memory, -1 if an IOMMU has their pages not in a row. */
static hwaddr lcd_bus_pa(const IPodTouchLCDState *s, uint32_t va, uint32_t len)
{
    hwaddr pa = s->xlate ? s->xlate(s->xlate_opaque, va, 0) : va;

    for (uint32_t off = 0x1000 - (va & 0xfff); s->xlate && pa != (hwaddr)-1 && off < len; off += 0x1000) {
        if (s->xlate(s->xlate_opaque, va + off, 0) != pa + off) return -1;
    }
    return pa;
}

/* What the panel scans out: window 1, or on the S5L8900 iBoot's window 2
 * (base at 0x78) until the kernel programs window 1. */
static uint32_t lcd_scanout_base(IPodTouchLCDState *s)
{
    if (s->s5l8900 && !s->w1_framebuffer_base) {
        return s->plane_regs[0x78 / 4];
    }
    if (s->xlate) {
        /*
         * Behind an IOMMU: scan out from the frame's PA when its pages are
         * contiguous there (the usual case, and the one that keeps dirty
         * tracking); otherwise gather it a page at a time each frame.
         */
        uint32_t va = s->w1_framebuffer_base;
        hwaddr pa = lcd_bus_pa(s, va, s->pw * s->ph * 4);

        s->scanout_va = va;
        s->gather = pa == (hwaddr)-1;
        return s->gather ? va : pa;
    }
    return s->w1_framebuffer_base;
}

void ipod_lcd_set_iommu(DeviceState *lcd, hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid),
                        void *opaque)
{
    IPodTouchLCDState *s = IPOD_TOUCH_LCD(lcd);

    s->xlate = xlate;
    s->xlate_opaque = opaque;
}

/* len bytes at a bus address: through the IOMMU when there is one (page by page,
 * unmapped pages read black), else physical. */
static void lcd_bus_read(const IPodTouchLCDState *s, uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (!s->xlate) {
        cpu_physical_memory_read(addr, buf, len);
        return;
    }
    for (uint32_t off = 0; off < len;) {
        uint32_t va = addr + off;
        uint32_t n = MIN(0x1000 - (va & 0xfff), len - off);
        hwaddr pa = s->xlate(s->xlate_opaque, va, 0);

        if (pa == (hwaddr)-1) {
            memset(buf + off, 0, n);
        } else {
            cpu_physical_memory_read(pa, buf + off, n);
        }
        off += n;
    }
}

/* A non-contiguous frame into buf. */
static void lcd_gather(IPodTouchLCDState *s, uint8_t *buf)
{
    lcd_bus_read(s, s->scanout_va, buf, s->pw * s->ph * 4);
}

#define LCD_GAMMA_CTRL  0x400   /* bit0: the output gamma on */
#define LCD_LUT_ADDR    0x408
#define LCD_LUT_WDATA   0x40c
#define LCD_LUT_RDATA   0x410
#define LCD_LUT_GAMMA   4       /* tables 4, 5, 6 */

/* The output gamma as the panel shows it, 8 bits in and out. A change repaints the whole panel. */
static void lcd_gamma_update(IPodTouchLCDState *s)
{
    s->gamma_identity = panel_gamma(s->lut + LCD_LUT_GAMMA, s->calib, s->gamma_ctrl & 1, s->gamma8);
    s->invalidate = 1;
}

/*
 * The tables out of reset, as the n72's iBoot loads them: a straight line, f(i) = 4i. Under kboot (fb-base) the
 * gamma is on, as iBoot leaves it; otherwise iBoot turns it on itself.
 */
static void lcd_gamma_reset(IPodTouchLCDState *s)
{
    memset(s->lut, 0, sizeof(s->lut));
    s->lut_addr = 0;
    s->gamma_ctrl = s->fb_base ? 1 : 0;
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 256; i++) {
            s->lut[LCD_LUT_GAMMA + c][i] = MAX(i - 1, 0) * 4 << 10 | i * 4;
        }
    }
    panel_gamma_reset(s->calib);
    lcd_gamma_update(s);
}

static uint32_t lcd_lut_read(const IPodTouchLCDState *s, hwaddr addr)
{
    switch (addr) {
    case LCD_GAMMA_CTRL:
        return s->gamma_ctrl;
    case LCD_LUT_ADDR:
        return s->lut_addr;
    default:
        return s->lut[(s->lut_addr >> 12) & 7][s->lut_addr & 0xff];
    }
}

static void lcd_lut_write(IPodTouchLCDState *s, hwaddr addr, uint32_t val)
{
    unsigned t = (s->lut_addr >> 12) & 7;

    if (addr == LCD_GAMMA_CTRL) {
        s->gamma_ctrl = val;
        lcd_gamma_update(s);
        return;
    }
    if (addr == LCD_LUT_ADDR) {
        s->lut_addr = val;
        return;
    }
    if (!(s->lut_addr & 0x10000)) {
        return;
    }
    s->lut[t][s->lut_addr & 0xff] = val & 0xfffff;
    /* The entry steps: the n72's iBoot loads a table from one address write, bit 31 on each entry. */
    s->lut_addr = (s->lut_addr & ~0xffu) | ((s->lut_addr + 1) & 0xff);
    if (t >= LCD_LUT_GAMMA && t < LCD_LUT_GAMMA + 3) {
        lcd_gamma_update(s);
    }
}

static void lcd_update_irq(IPodTouchLCDState *s)
{
    qemu_set_irq(s->irq, (s->irq_status & s->irq_enable) != 0);
}

static void lcd_write_irq(IPodTouchLCDState *s, unsigned offset, uint32_t value)
{
    if (offset == 8) {
        s->irq_enable = value;
    } else {
        s->render = value; /* Preserve the old snapshot wire field. */
        s->irq_status &= ~value;
    }
    lcd_update_irq(s);
}

static void lcd_vblank_irq(IPodTouchLCDState *s)
{
    s->irq_status |= 1;
    lcd_update_irq(s);
}

static void lcd_restore_irq(IPodTouchLCDState *s, int version)
{
    if (version < 3) {
        s->irq_enable = version >= 2 ? s->plane_regs[2] : (s->render == 1);
        s->irq_status = 0;
    }
    lcd_update_irq(s);
}

static uint64_t ipod_touch_lcd_read(void *opaque, hwaddr addr, unsigned size)
{
    // printf("%s: read from location 0x%08x\n", __func__, addr);

    IPodTouchLCDState *s = (IPodTouchLCDState *)opaque;
    /* The S5L8720 driver reads RGB1 control after programming geometry,
     * then ORs rotation into it. This existing latch is readable independently
     * of the optional broader plane register readback. */
    if (!s->s5l8900 && addr == 0x40) {
        return s->plane_regs[addr / 4];
    }
    if (!s->s5l8900 && !lcd_panel_is_native(s) && (addr == 0x28 || addr == 0x30)) {
        /* A larger panel than iBoot's timing table knows (panel=, issue #21):
         * the window-1 span and size read as the panel's, which is what the
         * kernel adopts at start. */
        return addr == 0x28 ? s->pw : s->pw << 16 | s->ph;
    }
    if (s->planes_enabled && !(addr & 3) && addr >= 0x10 &&
        addr < sizeof(s->plane_regs)) return s->plane_regs[addr / 4];
    if (s->s5l8900 && !lcd_panel_is_native(s)) {
        /* The same for the S5L8900 (panel=, issue #21): AppleH1CLCD wraps the
         * boot framebuffer from the size of the window iBoot left enabled
         * (window 2, +0x7c; 0x014001e0 in 3A101a), and window 1 (+0x64 size,
         * +0x68 span) is programmed from it. The shipped panel's geometry
         * words read as this panel's; any other value reads as written. */
        bool size = addr == 0x64 || addr == 0x7c, span = addr == 0x68 || addr == 0x80;
        if (size && s->plane_regs[addr / 4] == (LCD_FB_WIDTH << 16 | LCD_FB_HEIGHT)) {
            return s->pw << 16 | s->ph;
        }
        if (span && s->plane_regs[addr / 4] == LCD_FB_WIDTH) {
            return s->pw;
        }
    }
    if (s->s5l8900) {
        hwaddr raw = addr;
        if (raw == 0x14) {
            return s->irq_enable;
        }
        if (raw == 0x18) {
            return s->irq_status;       /* pending, not the last ack written */
        }
        addr = lcd_s5l8900_offset(addr);
        switch (addr) {
        case 0x0:
            return 0;
        case 0x20: case 0x24: case 0x28: case 0x30:
            break;                      /* the shared window-1 fields below */
        default:
            /*
             * LCDCON2 (0x8: the kernel's AppleH1CLCD picks the window iBoot
             * left enabled from its bits 0x40/0x20/0x10/0x8 and reads that
             * window's base/span/size to wrap the boot framebuffer), the
             * VIDCON/VIDTCON block, window 2 (iBoot's logo window, 0x70-0x84),
             * QLEN: plain storage the driver reads back, as in devos50's model.
             * Indexed by the raw offset -- the write path stores it there.
             */
            return (!(raw & 3) && raw < sizeof(s->plane_regs)) ? s->plane_regs[raw / 4] : 0;
        }
    }
    switch(addr)
    {
        case LCD_GAMMA_CTRL:
        case LCD_LUT_ADDR:
        case LCD_LUT_RDATA:
            return lcd_lut_read(s, addr);
        case 0x0:
            /*
             * ctrl-readback: 4.2.1's AppleM2CLCD (N18) powers the controller
             * up by setting bit 0 here and polling it (8C148 0x8082f7ec, six
             * 2 ms tries); a constant 2 failed that, the display stayed "off"
             * to the driver, and from the power-off animation on no swap was
             * scheduled: SpringBoard waited in swap_wait forever.
             */
            return s->ctrl_readback ? s->plane_regs[0] | 2 : 2;
        case 0x4:
            return s->lcd_con;
        case 0x8:
            return s->irq_enable;
        case 0xC:
            return s->irq_status;
        case 0x20:
            return s->w1_display_depth_info;
        case 0x24:
            return s->w1_framebuffer_base;
        case 0x28:
            return s->w1_hspan;
        case 0x30:
            return s->w1_display_resolution_info;
        case 0x1b10:
            /*
             * fb-base (kboot): bit 0 as iBoot leaves the blend output on, and
             * 0x1b24 its size ((w-1) << 16 | (h-1), what 4.x writes to
             * 0x1b74/0x1b7c). 5.x's AppleM2CLCD::start_hardware (9B206
             * 0x80784454) adopts iBoot's display only when both are set, else
             * it never adds the framebuffer (SpringBoard: "invalid context").
             * ponytail: 0x1b24 is constant, not the guest's writes; fine while
             * nothing resizes the output.
             */
            return s->fb_base ? 3 : 2;
        case 0x1b24:
            return s->fb_base ? ((s->pw - 1) << 16) | (s->ph - 1) : 0;
	case 0x1b14:
	    return 0x3;
        default:
            /*
             * IT_LCD_READY: report "ready" for every register this model does
             * not implement. 3.1.3's AppleM2TVOut close path sleeps waiting on
             * three independent ready handshakes (SDO_CLKCON & 0x2,
             * enable.reg.clkgating_rdy, mix_ctrl.reg.reg_mixer_ready_clk_down)
             * and logs "TVOUT SHUT DOWN PROBLEM: ..." when they never assert.
             * That wait happens on the SpringBoard thread, so the UI never
             * comes up. Reads seen spinning here: 0x410 (status beside the
             * 0x408/0x40c indirect address/data port, polled thousands of
             * times) and the 0x1b80..0x1bb0 mixer/SDO status block.
             *
             * Returning all-ones satisfies any `status & mask` readiness test.
             * It is a bring-up probe, not a model: once the specific bits are
             * known they should be implemented properly per register.
             */
            if (lcd_ready_hack()) {
                return 0xffffffff;
            }
            qemu_log_mask(LOG_UNIMP, "%s: read invalid location 0x%08x.\n",
                          __func__, (unsigned)addr);
            break;
    }
    return 0;
}

static bool lcd_needs_plane_composition(const uint32_t *r, unsigned pw, unsigned ph);

/*
 * A swap: AppleM2CLCD programs window 1 and commits it with +0x4 bit 4, once a frame. When it commits the page
 * the panel already shows, the guest renders in place (software CoreAnimation with page flipping off, 3.0 on the
 * iPhone 3GS) and starts the next frame in that page as soon as the swap completes; scanned live, the panel showed
 * cleared and half-drawn frames in every animation (issue 98). The frame as committed is copied here and shown
 * until the next commit, as the second page a real panel would scan out. A commit of another page (page
 * flipping, the bridge's triple buffering) or a composition of planes is scanned live as before.
 * ponytail: a writer that changes the page and never commits again after CoreAnimation has is not shown.
 */
static void lcd_commit(IPodTouchLCDState *s)
{
    uint32_t base = s->w1_framebuffer_base;
    bool same = base && base == s->last_commit_base;

    spike_probe_swaps++;

    s->last_commit_base = base;
    if (!same || lcd_needs_plane_composition(s->plane_regs, s->pw, s->ph)) {
        if (s->front_valid) {
            s->front_valid = false;
            s->invalidate = 1;
        }
        return;
    }
    if (!s->front) {
        s->front = g_malloc(s->pw * s->ph * 4);
    }
#ifdef __EMSCRIPTEN__
    hwaddr pa = lcd_bus_pa(s, base, s->pw * s->ph * 4);
    lcd_front_on_gpu = pa != (hwaddr)-1 && gles_scanout_latch(pa, s->pw, s->ph);
    if (lcd_front_on_gpu) {
        s->front_valid = true;
        s->front_gen++;
        return;
    }
#endif
    gles_scanout_flush(lcd_bus_pa(s, base, 4));
    lcd_bus_read(s, base, s->front, s->pw * s->ph * 4);
    s->front_valid = true;
    s->front_gen++;
}

static void ipod_touch_lcd_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    IPodTouchLCDState *s = (IPodTouchLCDState *)opaque;
    // printf("%s: writing 0x%08x to 0x%08x\n", __func__, val, addr);

    if (lcd_trace()) {
        TRACE_PRINTF(trace_ipod_touch_lcd_log, "[LCD] wr [0x%04x] <- 0x%08x\n", (unsigned)addr, (unsigned)val);
    }

    if (!(addr & 3) && addr < sizeof(s->plane_regs)) s->plane_regs[addr / 4] = val;
    if (s->s5l8900) {
        if (addr == 0x14) {
            /* Interrupt enable: AppleH1CLCD sets bit 0 around each window
             * update and clears the register when it disables the display. */
            s->irq_enable = val;
            lcd_update_irq(s);
            return;
        }
        if (addr == 0x18) {
            /* Any write to +0x18 acknowledges the frame interrupt. */
            s->irq_status = 0;
            lcd_update_irq(s);
            return;
        }
        addr = lcd_s5l8900_offset(addr);
    }
    switch(addr) {
        case LCD_GAMMA_CTRL:
        case LCD_LUT_ADDR:
        case LCD_LUT_WDATA:
            if (!s->s5l8900) {          /* the S5L8720's port; the S5L8900's H1 CLCD has none modeled */
                lcd_lut_write(s, addr, val);
            }
            break;
        case 0x4:
            s->lcd_con = val;
            if (!s->s5l8900 && (val & 0x10)) {
                lcd_commit(s);
            }
            break;
        case 0x8:
        case 0xC:
            lcd_write_irq(s, addr, val);
            break;
        case 0x20:
            s->w1_display_depth_info = val;
            break;
        case 0x24:
            if (val != s->w1_framebuffer_base) {
                lcd_ft("flip", (uint32_t)val);
            }
            s->w1_framebuffer_base = val;
            break;
        case 0x28:
            s->w1_hspan = val;
            break;
        case 0x30:
            s->w1_display_resolution_info = val;
            break;
    }
}

void lcd_changebrightness(int brightness)
{
    qatomic_set(&lcd_brightness, brightness & 0xFF);
    if (lcd_trace()) {
        TRACE_PRINTF(trace_ipod_touch_lcd_log, "[LCD] brightness <- %d\n", lcd_brightness);
    }
}

/*
 * IT_LCD_BRIGHT overrides the panel backlight level the guest programmed.
 * draw_line32_32 scales every channel by lcd_brightness/255, so a guest that
 * leaves the backlight at 0 produces a solid-black screendump even when the
 * framebuffer is full of pixels. Useful both as a probe and for guests whose
 * backlight register we do not model.
 */
static int lcd_bright_effective(void)
{
    static int ovr = -2;
    if (ovr == -2) {
        const char *v = getenv("IT_LCD_BRIGHT");
        ovr = v ? atoi(v) : -1;
    }
    return ovr >= 0 ? ovr : lcd_brightness;
}

/*
 * Brightness as a lookup table.
 *
 * The panel's backlight scales every channel of every pixel, which used to
 * mean a getenv-backed accessor call and three float multiply-and-rounds per
 * pixel -- 153,600 pixels a frame, up to ninety frames a second, on the
 * iothread with the BQL held. The arithmetic only has 256 possible answers.
 */
static uint8_t lcd_bright_lut[3][256];     /* R, G, B: the panel's gamma, then the backlight */

static void lcd_bright_lut_sync(const IPodTouchLCDState *s, int bri)
{
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 256; i++) {
            lcd_bright_lut[c][i] = (uint8_t)lround(s->gamma8[c][i] * (double)bri / 255.0);
        }
    }
}

static void lcd_invalidate(void *opaque)
{
    IPodTouchLCDState *s = opaque;
    s->invalidate = 1;
}

/*
 * Set for a frame whose conversion is the identity: rgb_to_pixel32() packs
 * 0x00RRGGBB, which is byte-for-byte the guest's little-endian BGRX pixel, so
 * at full backlight into an x8r8g8b8 surface the "conversion" is a copy with
 * the ignored top byte zeroed. lcd_refresh() owns this; see there for why the
 * surface format has to be checked and not assumed.
 */
static bool lcd_line_is_copy;

static void draw_line32_32(void *opaque, uint8_t *d, const uint8_t *s, int width, int deststep)
{
    uint32_t *dp = (uint32_t *)d;

    if (lcd_line_is_copy) {
        memcpy(dp, s, (size_t)width * 4);
        return;
    }

    /* The LUT is synchronized once per frame by lcd_refresh(). */
    do {
        *dp++ = rgb_to_pixel32(lcd_bright_lut[0][s[2]], lcd_bright_lut[1][s[1]],
                               lcd_bright_lut[2][s[0]]);
        s += 4;
    } while (-- width != 0);
}

/* 7E18 AppleM2CLCD c05e3640..c05e3efc: RGB enables 4[4:5],
 * video enable 4[3], limited range 4[8], plane geometry and Q10 matrix.
 * ponytail: progressive NV12 and BGRA only; other formats/transforms still
 * require register traces. Filter rounding/edge extension need hardware QA. */
static bool lcd_plane_range(uint32_t base, unsigned stride, unsigned rows,
                            unsigned bytes)
{
    return base >= 0x08000000 && rows && stride >= bytes &&
        (uint64_t)base + (uint64_t)(rows - 1) * stride + bytes <= 0x10000000;
}

/* The driver uploads nine half-phases, high halfword first, signed Q7.
 * Phases 9..15 are the reversed taps of phases 7..1. */
static int lcd_filter_tap(const uint32_t *bank, unsigned taps,
                          unsigned phase, unsigned tap)
{
    if (phase > 8) {
        phase = 16 - phase;
        tap = taps - 1 - tap;
    }
    unsigned v = bank[phase * taps / 2 + tap / 2];
    v = (v >> ((tap & 1) ? 0 : 16)) & 0xfff;
    return (v & 0x800) ? (int)v - 4096 : v;
}

static uint8_t lcd_filter_sample(const uint8_t *src, unsigned count,
                                 unsigned step, uint32_t position,
                                 const uint32_t *bank, unsigned taps)
{
    int sum = 0, first = (int)(position >> 16) - (int)(taps / 2 - 1);
    unsigned phase = (position >> 12) & 15;
    for (unsigned t = 0; t < taps; t++) {
        int x = CLAMP(first + (int)t, 0, (int)count - 1);
        sum += src[x * step] * lcd_filter_tap(bank, taps, phase, t);
    }
    return CLAMP((sum + 64) >> 7, 0, 255);
}

static void lcd_filter_plane(const uint8_t *src, unsigned sw, unsigned sh,
                              unsigned stride, unsigned step, uint8_t *dst,
                              unsigned dw, unsigned dh, unsigned xr, unsigned yr,
                              unsigned xp, unsigned yp,
                              const uint32_t *hbank, unsigned htaps,
                              const uint32_t *vbank)
{
    g_autofree uint8_t *rows = g_malloc((size_t)dw * sh);
    for (unsigned y = 0; y < sh; y++)
        for (unsigned x = 0; x < dw; x++)
            rows[y * dw + x] = lcd_filter_sample(src + y * stride, sw, step,
                                                xp + x * xr, hbank, htaps);
    for (unsigned y = 0; y < dh; y++)
        for (unsigned x = 0; x < dw; x++)
            dst[y * dw + x] = lcd_filter_sample(rows + x, sh, dw,
                                                yp + y * yr, vbank, 4);
}

static bool lcd_compose_planes(const IPodTouchLCDState *s, const uint32_t *r, uint8_t *out)
{
    const unsigned pw = s->pw, ph = s->ph;
    memset(out, 0, pw * ph * 4);
    if (r[4/4] & 8) {
        unsigned sw = r[0x134/4] >> 16, sh = r[0x134/4] & 0xffff;
        unsigned cx = r[0x130/4] >> 16, cy = r[0x130/4] & 0xffff;
        unsigned dw = r[0x13c/4] >> 16, dh = r[0x13c/4] & 0xffff;
        unsigned x0 = r[0x138/4] >> 16, y0 = r[0x138/4] & 0xffff;
        unsigned ys = r[0x2e0/4] >> 17, uvs = r[0x2e4/4] >> 17;
        /* Mode 3 matches CA's transition quad: (s,t) -> (height-1-t,s). */
        unsigned rotation = r[0x118/4] & 7;
        unsigned ow = rotation ? dh : dw, oh = rotation ? dw : dh;
        unsigned xr = r[(rotation ? 0x2c4 : 0x2c0)/4];
        unsigned yr = r[(rotation ? 0x2c0 : 0x2c4)/4];
        bool scaled = xr != 0x10000 || yr != 0x10000;
        unsigned cw = (sw + (cx & 1) + 1) & ~1u;
        unsigned ch = (sh + (cy & 1) + 1) / 2;
        uint32_t ybase = r[0x11c/4], uvbase = r[0x120/4];
        if (!sw || !sh || sw > 2048 || sh > 2048 ||
            r[0x118/4] != rotation ||
            (rotation != 0 && rotation != 3) ||
            !ow || !oh || ow > 2048 || oh > 2048 ||
            xr != ((uint64_t)sw << 16) / ow ||
            yr != ((uint64_t)sh << 16) / oh ||
            /* behind the S5L8920's DART, bus addresses (the RGB planes' rule) */
            (!s->xlate && (!lcd_plane_range(ybase, ys, cy + sh, cx + sw) ||
                           !lcd_plane_range(uvbase, uvs, (cy + sh + 1) / 2,
                                            (cx + sw + 1) & ~1u)))) return false;
        ybase += cy * ys + cx;
        uvbase += (cy / 2) * uvs + (cx & ~1u);
        g_autofree uint8_t *y = g_malloc((size_t)sw * sh);
        g_autofree uint8_t *uv = g_malloc((size_t)cw * ch);
        for (unsigned row = 0; row < sh; row++)
            lcd_bus_read(s, ybase + row * ys, y + row * sw, sw);
        for (unsigned row = 0; row < ch; row++)
            lcd_bus_read(s, uvbase + row * uvs, uv + row * cw, cw);
        g_autofree uint8_t *filtered = scaled ? g_malloc((size_t)ow * oh * 3) : NULL;
        if (scaled) {
            lcd_filter_plane(y, sw, sh, sw, 1, filtered, ow, oh, xr, yr, 0, 0,
                             r + 0x140/4, 8, r + 0x1d0/4);
            for (unsigned c = 0; c < 2; c++)
                lcd_filter_plane(uv + c, cw / 2, ch, cw, 2,
                                 filtered + (c + 1) * ow * oh, ow, oh,
                                 xr / 2, yr / 2, (cx & 1) * 0x8000,
                                 (cy & 1) * 0x8000, r + 0x220/4, 4, r + 0x270/4);
        }
        int m[9];
        for (unsigned i = 0; i < 9; i++) {
            unsigned v = r[0x70/4 + i];
            m[i] = (v & 0x1000) ? -(int)(v & 0xfff) : v & 0xfff;
        }
        for (unsigned dy = 0; dy < dh && dy + y0 < ph; dy++) {
            for (unsigned dx = 0; dx < dw && dx + x0 < pw; dx++) {
                unsigned sx = rotation ? dy : dx;
                unsigned sy = rotation ? oh - 1 - dx : dy;
                int input[] = {
                    (scaled ? filtered[sy * ow + sx] : y[sy * sw + sx]) -
                        ((r[1] & 0x100) ? 16 : 0),
                    (scaled ? filtered[ow * oh + sy * ow + sx] :
                        uv[((sy + (cy & 1)) / 2) * cw + ((sx + (cx & 1)) & ~1u)]) - 128,
                    (scaled ? filtered[2 * ow * oh + sy * ow + sx] :
                        uv[((sy + (cy & 1)) / 2) * cw + ((sx + (cx & 1)) & ~1u) + 1]) - 128 };
                uint8_t *p = out + ((dy + y0) * pw + dx + x0) * 4;
                for (unsigned c = 0; c < 3; c++) {
                    int value = (m[c*3] * input[0] + m[c*3+1] * input[1] +
                                 m[c*3+2] * input[2] + 512) >> 10;
                    p[2-c] = CLAMP(value, 0, 255);
                }
                p[3] = 255;
            }
        }
    }
    for (unsigned plane = 0; plane < 2; plane++) {
        if (!(r[1] & (0x10u << plane))) continue;
        const uint32_t *p = r + (0x20 + plane * 0x20) / 4;
        unsigned w = p[4] >> 16, h = p[4] & 0xffff, stride = p[2] * 4;
        unsigned x0 = p[5] >> 16, y0 = p[5] & 0xffff;
        unsigned rotation = p[0] >> 22;
        if (!w || w > 2048 || !h || h > 2048 || p[2] > 8192 || p[3] ||
            (p[0] & 0xf00) != 0x700 || (rotation != 0 && rotation != 1 && rotation != 3) ||
            (!s->xlate && !lcd_plane_range(p[1], stride, h, w * 4))) return false;
        /* RGB scanout can bypass CA composition too. Modes 3 and 1 turn a
         * padded landscape surface into the physical portrait panel, the two
         * ways a landscape app can face (mode 1 is mode 3 turned half round:
         * Jetpack Joyride on a 3GS 6.1.6); geometry and origin are guest
         * registers. */
        unsigned dw = rotation ? h : w, dh = rotation ? w : h;
        g_autofree uint8_t *pixels = g_malloc((size_t)w * h * 4);
        for (unsigned sy = 0; sy < h; sy++)    /* behind an IOMMU (the M2 CLCD), bus addresses */
            lcd_bus_read(s, p[1] + sy * stride, pixels + (size_t)sy * w * 4, w * 4);
        for (unsigned dy = 0; dy < dh && dy + y0 < ph; dy++) {
            for (unsigned dx = 0; dx < dw && dx + x0 < pw; dx++) {
                unsigned sx = rotation == 3 ? dy : rotation ? w - 1 - dy : dx;
                unsigned sy = rotation == 3 ? h - 1 - dx : rotation ? dx : dy;
                const uint8_t *src = pixels + ((size_t)sy * w + sx) * 4;
                uint8_t *dst = out + ((dy + y0) * pw + dx + x0) * 4;
                unsigned alpha = plane ? src[3] : 255;
                for (unsigned c = 0; c < 3; c++)
                    dst[c] = MIN(255, src[c] + (dst[c] * (255 - alpha) + 127) / 255);
                dst[3] = 255;
            }
        }
    }
    return true;
}

/* The linear full-panel RGB0 case keeps framebuffer dirty tracking. Every
 * other enabled plane configuration must honor its programmed stride,
 * dimensions, destination origin, and transform. */
static bool lcd_needs_plane_composition(const uint32_t *r, unsigned pw, unsigned ph)
{
    if (r[1] & 0x28) return true;
    if (!(r[1] & 0x10)) return false;
    const uint32_t *p = r + 0x20 / 4;
    return (p[0] >> 22) || (p[0] & 0xf00) != 0x700 || p[3] ||
        p[2] != pw || p[4] != ((pw << 16) | ph) || p[5];
}

/*
 * Blit a frame put together in rotbuf (a committed page, composed planes or
 * gathered pages) into the host surface, with no dirty tracking: the whole
 * frame is redrawn every time.
 *
 * The panel is presented as it scans out, whatever way the device is held, as
 * on hardware: iOS turns its own UI inside its portrait framebuffer, and the
 * host turns the picture with the device it shows. (The window once turned with
 * the accelerometer, and the touches with it, for a bare QEMU window.)
 */
static void lcd_refresh_composed(IPodTouchLCDState *lcd, DisplaySurface *surface)
{
    const int sw = lcd->pw, sh = lcd->ph;
    uint8_t *dst = surface_data(surface);
    int dstride = surface_stride(surface);
    int bri = lcd_bright_effective();

    lcd_bright_lut_sync(lcd, bri);
    lcd->last_bright = bri;   /* keeps the duplicate-frame test in lcd_refresh honest */
    int sx, sy;

    /*
     * Same identity-conversion shortcut the direct path uses (see
     * draw_line32_32 / lcd_line_is_copy): at full backlight into an x8r8g8b8
     * surface the guest's BGRX pixel is already the destination pixel, so the
     * per-pixel copy skips three LUT loads and the rgb_to_pixel32 call.
     */
    bool fast_copy = (bri == 255 && lcd->gamma_identity &&
                      surface_format(surface) == PIXMAN_x8r8g8b8);

    if (surface_width(surface) != sw || surface_height(surface) != sh) {
        return; /* resize has not landed yet; skip this frame */
    }

    for (sy = 0; sy < sh; sy++) {
        const uint8_t *s = lcd->rotbuf + (size_t)sy * sw * 4;
        uint8_t *d = dst + (size_t)sy * dstride;

        if (fast_copy) {
            memcpy(d, s, (size_t)sw * 4);
        } else {
            for (sx = 0; sx < sw; sx++, s += 4, d += 4) {
                *(uint32_t *)d = rgb_to_pixel32(lcd_bright_lut[0][s[2]],
                                                lcd_bright_lut[1][s[1]],
                                                lcd_bright_lut[2][s[0]]);
            }
        }
    }
    dpy_gfx_update(lcd->con, 0, 0, sw, sh);
}

#ifdef __EMSCRIPTEN__
/* The enabled planes, if the GPU can put them together as lcd_compose_planes() would: no video. */
static bool lcd_gpu_planes(const IPodTouchLCDState *s, const uint32_t *r, GLESScanPlane out[2])
{
    memset(out, 0, 2 * sizeof(*out));
    if (r[1] & 8 || gles_scanout_through_memory()) return false;
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t *p = r + (0x20 + i * 0x20) / 4;
        unsigned rotation = p[0] >> 22;

        if (!(r[1] & (0x10u << i))) continue;
        out[i] = (GLESScanPlane){ .w = p[4] >> 16, .h = p[4] & 0xffff, .stride = p[2] * 4,
                                  .x = p[5] >> 16, .y = p[5] & 0xffff, .rotation = rotation };
        if (!out[i].w || out[i].w > 2048 || !out[i].h || out[i].h > 2048 || p[2] > 8192 || p[3] ||
            (p[0] & 0xf00) != 0x700 || (rotation != 0 && rotation != 1 && rotation != 3) ||
            (!s->xlate && !lcd_plane_range(p[1], out[i].stride, out[i].h, out[i].w * 4))) return false;
        out[i].pa = lcd_bus_pa(s, p[1], out[i].stride * (out[i].h - 1) + out[i].w * 4);
        if (out[i].pa == (hwaddr)-1) return false;
    }
    return true;
}

static bool lcd_present_from_gpu(IPodTouchLCDState *lcd, const GLESScanPlane planes[2])
{
    int bri = lcd_bright_effective();

    lcd_bright_lut_sync(lcd, bri);
    if (!gles_scanout_present(planes, bri == 255 && lcd->gamma_identity ? NULL : lcd_bright_lut,
                              lcd->invalidate || !lcd_console_behind || bri != lcd->last_bright)) {
        return false;
    }
    lcd->last_bright = bri;
    lcd->last_present_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    lcd->invalidate = 0;
    lcd_console_behind = true;
    return true;
}
#endif

static void lcd_refresh(void *opaque)
{
    // printf("%s: refreshing LCD screen\n", __func__);

    IPodTouchLCDState *lcd = (IPodTouchLCDState *) opaque;
    DisplaySurface *surface = qemu_console_surface(lcd->con);
    drawfn draw_line;
    int src_width, dest_width;
    int height, first, last;
    int width, linesize;

    if (!lcd || !lcd->con || !surface_bits_per_pixel(surface))
        return;

    /* "vscan" = pushed by the panel's frame interrupt, "scan" = QEMU's own
     * free-running 30 ms display poll. The distinction is the whole point of
     * the change; a trace that cannot tell them apart cannot show it worked. */
    lcd_ft(lcd_in_vsync_present ? "vscan" : "scan", lcd->scanout_base);

    /*
     * The frame interrupt already presents every frame at the panel's own
     * 60 Hz. QEMU's display poll then asks for a second conversion of a frame
     * the window has already been shown -- about 33 of them a second, none of
     * which can contain anything the vsync push did not already draw.
     *
     * Gated on the push having actually run recently rather than on "a UI is
     * attached": with -display none nothing else ever draws, and a screendump
     * arriving through this same path must still be able to force a frame.
     * The frame is only a duplicate if nothing outside guest memory has changed
     * either.
     */
    if (!lcd_in_vsync_present && !lcd->invalidate && !lcd_console_behind &&
        lcd_bright_effective() == lcd->last_bright &&
        lcd->last_present_ns &&
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - lcd->last_present_ns <
            2 * LCD_VSYNC_PERIOD_NS(lcd)) {
        lcd_ft("scanskip", lcd->scanout_base);
        return;
    }

    bool composed = false;
    if (lcd->front_valid) {     /* the committed frame of a page drawn in place (lcd_commit) */
        int bri = lcd_bright_effective();

#ifdef __EMSCRIPTEN__
        if (lcd_front_on_gpu && lcd_in_vsync_present) {
            lcd_bright_lut_sync(lcd, bri);
            gles_scanout_present_latched(bri == 255 && lcd->gamma_identity ? NULL : lcd_bright_lut,
                                         lcd->invalidate || !lcd_console_behind || bri != lcd->last_bright);
            lcd->last_bright = bri;
            lcd->last_present_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            lcd->invalidate = 0;
            lcd_console_behind = true;
            return;
        }
        if (lcd_front_on_gpu) {
            gles_scanout_read_latched(lcd->front);
        }
        lcd->invalidate |= lcd_console_behind;
#endif
        if (lcd->front_shown_gen == lcd->front_gen && !lcd->invalidate && lcd->last_surface == surface &&
            lcd->last_bright == bri) {
            return;
        }
        if (!lcd->rotbuf) lcd->rotbuf = g_malloc(lcd->pw * lcd->ph * 4);
        memcpy(lcd->rotbuf, lcd->front, lcd->pw * lcd->ph * 4);
        lcd->front_shown_gen = lcd->front_gen;
        lcd->last_surface = surface;
        composed = true;
    }
    /*
     * Composition follows the programmed plane registers whether or not
     * lcd-planes (which gates their readback) is on. CoreAnimation scans an
     * opaque GL layer out directly -- a 240x360 surface at (40,60) on one
     * plane, its UI on the other -- and reading that as one full-panel
     * 320-wide framebuffer showed striped garbage over 270 or 480 rows,
     * depending on what followed the surface in memory.
     */
    const uint32_t *planes = lcd->plane_scanout;
    /* The S5L8900 layout keeps its own words in plane_regs (LCDCON2, VIDCON,
     * window 2); the S5L8720 plane test would misread them as a composition. */
    if (!composed && !lcd->s5l8900 && lcd_needs_plane_composition(planes, lcd->pw, lcd->ph)) {
#ifdef __EMSCRIPTEN__
        GLESScanPlane gpu[2];
        if (lcd_in_vsync_present && lcd_gpu_planes(lcd, planes, gpu) && lcd_present_from_gpu(lcd, gpu)) return;
#endif
        if (!lcd->rotbuf) lcd->rotbuf = g_malloc(lcd->pw * lcd->ph * 4);
        gles_scanout_flush(lcd_bus_pa(lcd, planes[0x24 / 4], 4));
        gles_scanout_flush(lcd_bus_pa(lcd, planes[0x44 / 4], 4));
        composed = lcd_compose_planes(lcd, planes, lcd->rotbuf);
        if (!composed) {
            static bool warned;
            if (!warned) { warned = true; fprintf(stderr, "[LCD] unsupported plane configuration\n"); }
        }
    }
    if (!composed && lcd->gather) {
        if (!lcd->rotbuf) lcd->rotbuf = g_malloc(lcd->pw * lcd->ph * 4);
        lcd_gather(lcd, lcd->rotbuf);
        composed = true;
    }
    if (composed) {
        int64_t t = lcd_frametrace() ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
        lcd_refresh_composed(lcd, surface);
#ifdef __EMSCRIPTEN__
        lcd_console_behind = false;
#endif
        if (t) {
            lcd_ft("blitrot",
                   (uint32_t)((qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t)/1000));
        }
        lcd->invalidate = 0;
        if (lcd_in_vsync_present) {
            lcd->last_present_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        }
        return;
    }

    int64_t t_blit = lcd_frametrace() ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    int bri = lcd_bright_effective();

#ifdef __EMSCRIPTEN__
    if (lcd_in_vsync_present) {
        GLESScanPlane panel[2] = { { .pa = lcd->scanout_base, .w = lcd->pw, .h = lcd->ph, .stride = lcd->pw * 4 } };
        if (lcd_present_from_gpu(lcd, panel)) return;
    } else {
        gles_scanout_flush(lcd->scanout_base);
    }
    lcd->invalidate |= lcd_console_behind;
    lcd_console_behind = false;
#endif

    dest_width = 4;
    draw_line = draw_line32_32;

    /* Resolution */
    first = last = 0;
    width = lcd->pw;
    height = lcd->ph;

    src_width =  4 * width;
    linesize = surface_stride(surface);

    /*
     * Only the lines the guest wrote since the last frame are converted, so
     * every way the frame can change without a guest write has to force a full
     * one instead. A flip installs a buffer whose contents this surface has
     * never been diffed against; a new surface starts blank; and the backlight
     * rescales every pixel from the same memory. fbsection also caches a host
     * pointer, so it has to be rebuilt on a flip either way.
     */
    if (lcd->scanout_base != lcd->fbsection_base || !lcd->fbsection.mr) {
        framebuffer_update_memory_section(&lcd->fbsection, lcd->sysmem,
                                          lcd->scanout_base, height, src_width);
        lcd->fbsection_base = lcd->scanout_base;
        lcd->invalidate = 1;
    }
    if (lcd->last_surface != surface) {
        lcd->last_surface = surface;
        lcd->invalidate = 1;
    }
    if (lcd->last_bright != bri) {
        lcd->last_bright = bri;
        lcd->invalidate = 1;
    }
    if (lcd->fbsection.mr && memory_region_is_ram(lcd->fbsection.mr)) {
        /* The GL bridge writes frames back into this memory and clears the dirty bits of the
         * pages it checks, ours among them: its generation says the scanout changed anyway. */
        uint64_t gen = gles_host_ram_gen(memory_region_get_ram_addr(lcd->fbsection.mr) +
                                         lcd->fbsection.offset_within_region,
                                         (uint64_t)src_width * height);
        if (gen != lcd->gles_gen) {
            lcd->gles_gen = gen;
            lcd->invalidate = 1;
        }
    }
    lcd_bright_lut_sync(lcd, bri);

    /* See draw_line32_32(). x8r8g8b8 is what qemu_default_pixman_format() hands
     * out here, but a frontend is free to ask for something else. */
    lcd_line_is_copy = (bri == 255 && lcd->gamma_identity &&
                        surface_format(surface) == PIXMAN_x8r8g8b8);

    framebuffer_update_display(surface, &lcd->fbsection,
                               width, height,
                               src_width,       /* Length of source line, in bytes.  */
                               linesize,        /* Bytes between adjacent horizontal output pixels.  */
                               dest_width,      /* Bytes between adjacent vertical output pixels.  */
                               lcd->invalidate,
                               draw_line, NULL,
                               &first, &last);
    if (first >= 0) {
        dpy_gfx_update(lcd->con, 0, first, width, last - first + 1);
    }
    if (lcd_frametrace()) {
        /* "blit" converted lines, "still" found the scanout buffer untouched:
         * the two have to be distinguishable to count conversions per second. */
        lcd_ft(first >= 0 ? "blit" : "still",
               (uint32_t)((qemu_clock_get_ns(QEMU_CLOCK_REALTIME)
                           - t_blit)/1000));
    }
    lcd->invalidate = 0;
    if (lcd_in_vsync_present) {
        lcd->last_present_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
}

static const MemoryRegionOps lcd_ops = {
    .read = ipod_touch_lcd_read,
    .write = ipod_touch_lcd_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static const GraphicHwOps gfx_ops = {
    .invalidate  = lcd_invalidate,
    .gfx_update  = lcd_refresh,
};

/*
 * A point on the panel as the multitouch model takes it: the guest's portrait
 * framebuffer space, x left to right, y measured from the bottom. x/y come in
 * as 0..2^15 fractions of the panel as it scans out, y measured downwards,
 * which is what both the legacy mouse handler and the multi-touch handler
 * below get.
 */
static void ipod_touch_lcd_map_touch(IPodTouchLCDState *lcd, int x, int y,
                                     float *fx, float *fy)
{
    *fx = x / (float)pow(2, 15);
    *fy = 1.0f - y / (float)pow(2, 15);
}

static void ipod_touch_lcd_mouse_event(void *opaque, int x, int y, int z, int buttons_state)
{
    // printf("x %d y %d z %d state %d\n", x, y, z, buttons_state);

    IPodTouchLCDState *lcd = (IPodTouchLCDState *) opaque;
    float fx, fy;

    ipod_touch_lcd_map_touch(lcd, x, y, &fx, &fy);

    /*
     * Only the position moves here. prev_touch_* is the reference the reported
     * velocity is measured from, and get_frame() advances it when a frame is
     * actually emitted -- moving it on every host event instead silently
     * dropped the distance covered by any motion the report-rate coalescer
     * skipped, and left a finger held still reporting the speed of its last
     * step forever.
     */
    lcd->mt->touch_x = fx;
    lcd->mt->touch_y = fy;

    if(buttons_state && !lcd->mt->touch_down) {
        ipod_touch_multitouch_on_touch(lcd->mt);
    }
    else if(!buttons_state && lcd->mt->touch_down) {
        ipod_touch_multitouch_on_release(lcd->mt);
    }
    else if(buttons_state) {
        /* Drag: report the motion now rather than waiting for the next tick. */
        ipod_touch_multitouch_on_motion(lcd->mt);
    }
}

/*
 * Multi-touch input.
 *
 * The legacy mouse handler above can only ever describe one contact, so pinch
 * and rotate were simply unreachable however good the digitizer model got.
 * QEMU's own multi-touch event kind (INPUT_EVENT_KIND_MTT, "mtt") carries a
 * slot and a tracking id per contact and is what a touchscreen frontend or QMP
 * `input-send-event` sends, so the panel accepts that directly and hands each
 * slot to the digitizer.
 *
 * The wire protocol is the usual two-phase one: DATA events carry the X and Y
 * for a slot, then BEGIN/UPDATE/END commits them. Positions are therefore
 * latched per slot until a commit arrives -- an END for a slot we never saw is
 * ignored rather than reported at (0,0), which would be a phantom tap in the
 * corner.
 *
 * Slots beyond MT_MAX_FINGERS are dropped by the digitizer, not here, so the
 * limit lives in one place.
 */
static void ipod_touch_lcd_mtt_event(DeviceState *dev, QemuConsole *src,
                                     InputEvent *evt)
{
    IPodTouchLCDState *lcd = IPOD_TOUCH_LCD(dev);
    InputMultiTouchEvent *mtt = evt->u.mtt.data;
    int slot = mtt->slot;
    float fx, fy;

    if (!lcd->mt || slot < 0 || slot >= MT_MAX_FINGERS) {
        return;
    }

    switch (mtt->type) {
    case INPUT_MULTI_TOUCH_TYPE_DATA:
        if (mtt->axis == INPUT_AXIS_X) {
            lcd->mtt_x[slot] = mtt->value;
        } else {
            lcd->mtt_y[slot] = mtt->value;
        }
        lcd->mtt_seen[slot] = true;
        return;

    case INPUT_MULTI_TOUCH_TYPE_BEGIN:
    case INPUT_MULTI_TOUCH_TYPE_UPDATE:
        if (!lcd->mtt_seen[slot]) {
            return;
        }
        ipod_touch_lcd_map_touch(lcd, lcd->mtt_x[slot], lcd->mtt_y[slot],
                                 &fx, &fy);
        ipod_touch_multitouch_set_finger(lcd->mt, slot, fx, fy, true);
        return;

    case INPUT_MULTI_TOUCH_TYPE_END:
    case INPUT_MULTI_TOUCH_TYPE_CANCEL:
        if (!lcd->mtt_seen[slot]) {
            return;
        }
        ipod_touch_lcd_map_touch(lcd, lcd->mtt_x[slot], lcd->mtt_y[slot],
                                 &fx, &fy);
        ipod_touch_multitouch_set_finger(lcd->mt, slot, fx, fy, false);
        lcd->mtt_seen[slot] = false;
        return;

    default:
        return;
    }
}

static const QemuInputHandler ipod_touch_lcd_mtt_handler = {
    .name  = "iPod Touch Multitouch",
    .mask  = INPUT_EVENT_MASK_MTT,
    .event = ipod_touch_lcd_mtt_event,
};

/*
 * The panel's frame interrupt, and with it the whole visible frame pipeline.
 *
 * Two things happen here that used not to.
 *
 * 1. The next tick is scheduled from the PREVIOUS DEADLINE, not from "now".
 *    Re-arming at `now + period` folds the callback's own dispatch latency
 *    into the period, permanently: every tick starts its interval from
 *    wherever it happened to run. Measured on an idle 3.1.3 lock screen that
 *    latency is ~1.0-1.4 ms, so a nominally 60 Hz frame interrupt was
 *    delivered at 55.5 Hz -- the guest's animation clock ran 7.5% slow and
 *    random-walked in phase, because the error never got corrected. With an
 *    absolute deadline a tick that runs late is followed by one that runs on
 *    its own schedule, so lateness stays bounded instead of accumulating.
 *
 * 2. When something is actually looking at the console, the frame is pushed to
 *    the host here rather than waiting to be sampled. QEMU's own display
 *    refresh is a free-running 30 ms timer (GUI_REFRESH_INTERVAL_DEFAULT), so
 *    a guest presenting at ~57 fps was being resampled at 33.3 Hz: the host
 *    window advanced by one guest frame on some updates and two on others,
 *    which is judder of exactly the kind the device is reported to show, and
 *    it is entirely an artifact of the sampling rate. Driving the update from
 *    the frame interrupt puts the host window on the guest's own cadence and
 *    phase. Skipped when nothing is listening (-display none), where the blit
 *    would be pure cost.
 */
/* The plane set-up as the panel takes it at a vblank. A movie's plane goes on without a commit of window 1, and a page
 * committed twice before it (lcd_commit) then stayed on the panel for the whole movie. */
static void lcd_latch(IPodTouchLCDState *s)
{
    s->scanout_base = lcd_scanout_base(s);
    memcpy(s->plane_scanout, s->plane_regs, sizeof(s->plane_regs));
    if (s->front_valid && !s->s5l8900 && lcd_needs_plane_composition(s->plane_scanout, s->pw, s->ph)) {
        s->front_valid = false;
        s->invalidate = 1;
    }
}

static void refresh_timer_tick(void *opaque)
{
    IPodTouchLCDState *s = (IPodTouchLCDState *)opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (lcd_frametrace()) {
        lcd_ft("vsync", (uint32_t)(now - s->next_vsync));
    }

    if (lcd_vsync_trace()) {
        static uint64_t enabled, masked;
        if (s->irq_enable & 1) enabled++; else masked++;
        if ((enabled + masked) % 300 == 0) {
            TRACE_PRINTF(trace_ipod_touch_lcd_vsync_log, "[LCDV] vsync: %" PRIu64 " enabled, %" PRIu64
                    " masked (enable=%08x pending=%08x)\n",
                    enabled, masked, s->irq_enable, s->irq_status);
        }
    }
    lcd_vblank_irq(s);

    /*
     * Latch the scanout base, as the panel does at vblank. Without this the
     * blit reads whatever base the guest has installed at the instant the blit
     * happens, so a caller that is not on the frame cadence -- QEMU's own 30 ms
     * display poll, or a screendump -- can show a frame the panel would not
     * have reached yet. The driver already assumes the register takes effect at
     * the next vblank; that is what its triple buffering is for.
     */
    lcd_latch(s);

    /* One ring entry per vsync: a changed scanout base is a new latched frame
     * (a present the panel now shows); an unchanged one held the previous frame
     * -- a dropped/duplicated frame for the jank metric. Stamped in
     * QEMU_CLOCK_VIRTUAL, so the timeline is deterministic under any host load. */
    frame_timeline_record(&s->ftl, s->scanout_base,
                          s->scanout_base != s->ftl_last_base);
    s->ftl_last_base = s->scanout_base;

    int64_t t_probe = spike_probe_frames ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
#ifdef __EMSCRIPTEN__
    bool watched = true;        /* by the page, which is no console listener */
#else
    bool watched = spike_probe_frames == 'h' || (s->con && qemu_console_is_visible(s->con));
#endif
    if (s->con && watched && !lcd_vsync_legacy()) {
        lcd_in_vsync_present = true;
        graphic_hw_update(s->con);
        lcd_in_vsync_present = false;
    }
    if (spike_probe_frames) {
        spike_probe_frame(s->con, t_probe);
    }

    /* IT_LCD_VSYNC_LEGACY restores the old re-arm-from-now behavior, so the
     * two can be A/B'd from one binary. Bisecting only. */
    if (lcd_vsync_legacy()) {
        s->next_vsync = now + LCD_VSYNC_PERIOD_NS(s) * lcd_vsync_divisor();
        timer_mod(s->refresh_timer, s->next_vsync);
        return;
    }

    s->next_vsync += LCD_VSYNC_PERIOD_NS(s) * lcd_vsync_divisor();
    if (s->next_vsync <= now) {
        /*
         * More than a whole frame behind -- the host was descheduled, or the
         * machine was stopped. Catching up by firing back-to-back ticks would
         * hand the guest a burst of frame interrupts it cannot use, so
         * resynchronize to the current time and carry on.
         */
        s->next_vsync = now + LCD_VSYNC_PERIOD_NS(s) * lcd_vsync_divisor();
    }
    timer_mod(s->refresh_timer, s->next_vsync);
}

/*
 * Clear the display controller's registers on a warm reset.
 *
 * These are all programmed fresh by iBoot and the kernel on every boot, but
 * until they are the model would otherwise answer reads with the previous
 * boot's values and keep scanning out of the old framebuffer base. invalidate
 * is set so the first frame after the reset is drawn in full rather than
 * diffed against whatever was on screen before.
 */
static void ipod_touch_lcd_reset(DeviceState *dev)
{
    IPodTouchLCDState *s = IPOD_TOUCH_LCD(dev);

    lcd_changebrightness(255);

    memset(s->plane_regs, 0, sizeof(s->plane_regs));
    memset(s->plane_scanout, 0, sizeof(s->plane_scanout));
    lcd_gamma_reset(s);
    s->lcd_con = 0;
    s->render = 0;
    s->irq_enable = 0;
    s->irq_status = 0;
    lcd_update_irq(s);
    s->w1_display_resolution_info = 0;
    s->w1_framebuffer_base = 0;
    s->scanout_base = 0;
    s->front_valid = false;
    s->last_commit_base = 0;
    frame_timeline_reset(&s->ftl);
    s->ftl_last_base = 0;
    s->w1_hspan = 0;
    s->w1_display_depth_info = 0;
    s->invalidate = 1;
    if (s->fb_base) {
        /*
         * fb-base: a machine that boots the kernel without iBoot (kboot)
         * gets the controller as iBoot leaves it for a 320x480 32 bpp
         * panel, window 1 at fb-base (the S5L8720 iBoot's writes, ipod_touch_lcd_log).
         * AppleM2CLCD sizes its default framebuffer from them ("default
         * framebuffer size is zero" otherwise).
         */
        s->plane_regs[0x00 / 4] = 0x00000003;
        s->plane_regs[0x10 / 4] = 0x00000080;
        s->lcd_con = 0x10;
        s->w1_display_depth_info = 0x00200700;
        s->w1_framebuffer_base = s->fb_base;
        s->w1_hspan = 320;
        s->w1_display_resolution_info = 0x014001e0;
    }
    /* Release through the helper that took the reference: it also turns
     * DIRTY_MEMORY_VGA logging back off. Zeroing the struct by hand dropped the
     * only pointer that could do either, so every warm reset and every restore
     * leaked a MemoryRegion reference and left dirty tracking on for all of
     * guest RAM. */
    if (s->fbsection.mr) {
        /* Only when it was actually populated: the helper dereferences its root
         * MemoryRegion, and at the first reset this section is still zeroed. */
        framebuffer_update_memory_section(&s->fbsection, s->sysmem, 0, 0, 0);
    }
    memset(&s->fbsection, 0, sizeof(s->fbsection));
    s->fbsection_base = 0;
    s->last_surface = NULL;
    s->last_bright = -1;
    s->last_present_ns = 0;
    s->next_vsync = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + LCD_VSYNC_PERIOD_NS(s);
    if (lcd_trace()) {
        TRACE_PRINTF(trace_ipod_touch_lcd_log, "[LCD] ==== reset ====\n");
    }
}

static void ipod_touch_lcd_realize(DeviceState *dev, Error **errp)
{
    IPodTouchLCDState *s = IPOD_TOUCH_LCD(dev);

    if (s->refresh_hz < 1 || s->refresh_hz > 240) {
        error_setg(errp, "refresh-hz must be 1 to 240, not %u", s->refresh_hz);
        return;
    }
    s->con = graphic_console_init(dev, 0, &gfx_ops, s);
    qemu_console_resize(s->con, s->pw, s->ph);

    // add mouse handler
    qemu_add_mouse_event_handler(ipod_touch_lcd_mouse_event, s, 1, "iPod Touch Touchscreen");

    /* ... and the multi-touch one, which routes by event mask and so coexists
     * with the mouse rather than replacing it. */
    qemu_input_handler_register(dev, &ipod_touch_lcd_mtt_handler);

    // initialize the refresh timer
    s->refresh_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, refresh_timer_tick, s);
    s->next_vsync = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + LCD_VSYNC_PERIOD_NS(s);
    timer_mod(s->refresh_timer, s->next_vsync);
}

static char *ipod_touch_lcd_get_frame_timeline(Object *obj, Error **errp)
{
    return frame_timeline_dump(&IPOD_TOUCH_LCD(obj)->ftl);
}

static void ipod_touch_lcd_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    DeviceState *dev = DEVICE(sbd);
    IPodTouchLCDState *s = IPOD_TOUCH_LCD(dev);

    memory_region_init_io(&s->iomem, obj, &lcd_ops, s, "lcd", 0x10000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    object_property_add_str(obj, "frame-timeline",
                            ipod_touch_lcd_get_frame_timeline, NULL);
    object_property_set_description(obj, "frame-timeline",
        "Latched-frame ring, one 'seq virt_ns newframe key' line per vsync in "
        "guest-virtual ns; the jank harness reads it (docs/perf-jank.md)");
}

/*
 * con, sysmem, mt, irq and refresh_timer are all machine wiring, rebuilt by
 * realize on the destination before the snapshot is read. rotbuf is a scratch
 * buffer refilled from guest memory every frame. fbsection is a cached
 * MemoryRegionSection - a host pointer - and must never be migrated; it is
 * rebuilt from w1_framebuffer_base. post_load forces a full repaint, otherwise
 * the destination's blank surface is diffed against a framebuffer it never
 * drew and most of the screen stays black.
 */
static int ipod_touch_lcd_pre_save(void *opaque)
{
    IPodTouchLCDState *s = opaque;
    s->saved_planes_enabled = s->planes_enabled;
    return 0;
}

static int ipod_touch_lcd_post_load(void *opaque, int version_id)
{
    IPodTouchLCDState *s = opaque;
    if (version_id >= 4 && s->saved_planes_enabled != s->planes_enabled) return -EINVAL;
    lcd_restore_irq(s, version_id);
    if (version_id < 2) {
        memset(s->plane_regs, 0, sizeof(s->plane_regs));
        memset(s->plane_scanout, 0, sizeof(s->plane_scanout));
    }


    /* Release through the helper that took the reference: it also turns
     * DIRTY_MEMORY_VGA logging back off. Zeroing the struct by hand dropped the
     * only pointer that could do either, so every warm reset and every restore
     * leaked a MemoryRegion reference and left dirty tracking on for all of
     * guest RAM. */
    if (s->fbsection.mr) {
        /* Only when it was actually populated: the helper dereferences its root
         * MemoryRegion, and at the first reset this section is still zeroed. */
        framebuffer_update_memory_section(&s->fbsection, s->sysmem, 0, 0, 0);
    }
    memset(&s->fbsection, 0, sizeof(s->fbsection));
    s->invalidate = 1;
    s->fbsection_base = 0;
    s->last_surface = NULL;
    s->last_bright = -1;
    /* ...and let the first refresh after the restore through, rather than
     * having it dropped as a duplicate of a frame from before the snapshot. */
    s->last_present_ns = 0;
    /* scanout_base is re-latched by the next frame interrupt anyway, but a
     * repaint can be asked for before that and would otherwise draw black. */
    s->scanout_base = lcd_scanout_base(s);
    s->front_valid = false;     /* the next commit latches again */
    s->last_commit_base = 0;
    lcd_gamma_update(s);
    return 0;
}

/* The lookup tables; a subsection, so saves from before them load with the boot tables. */
static const VMStateDescription vmstate_ipod_touch_lcd_lut = {
    .name = "ipod_touch_lcd/lut",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(gamma_ctrl, IPodTouchLCDState),
        VMSTATE_UINT32(lut_addr, IPodTouchLCDState),
        VMSTATE_UINT32_2DARRAY(lut, IPodTouchLCDState, 8, 256),
        VMSTATE_UINT32_2DARRAY(calib, IPodTouchLCDState, 3, 256),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ipod_touch_lcd = {
    .name = "ipod_touch_lcd",
    .version_id = 4,
    .minimum_version_id = 1,
    .pre_save = ipod_touch_lcd_pre_save,
    .post_load = ipod_touch_lcd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY_V(plane_regs, IPodTouchLCDState, 0x300 / 4, 2),
        VMSTATE_UINT32_ARRAY_V(plane_scanout, IPodTouchLCDState, 0x300 / 4, 2),
        VMSTATE_UINT8(brightness, IPodTouchLCDState),
        VMSTATE_UINT32(lcd_con, IPodTouchLCDState),
        VMSTATE_UINT32(w1_display_resolution_info, IPodTouchLCDState),
        VMSTATE_UINT32(w1_framebuffer_base, IPodTouchLCDState),
        VMSTATE_UINT32(w1_hspan, IPodTouchLCDState),
        VMSTATE_UINT32(w1_display_depth_info, IPodTouchLCDState),
        VMSTATE_UINT32(render, IPodTouchLCDState),
        VMSTATE_UNUSED(4),  /* the host window's rotation, which the panel no longer takes */
        VMSTATE_UINT32_V(irq_enable, IPodTouchLCDState, 3),
        VMSTATE_UINT32_V(irq_status, IPodTouchLCDState, 3),
        VMSTATE_BOOL_V(saved_planes_enabled, IPodTouchLCDState, 4),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_ipod_touch_lcd_lut,
        NULL
    }
};

static const Property lcd_properties[] = {
    DEFINE_PROP_BOOL("planes", IPodTouchLCDState, planes_enabled, false),
    DEFINE_PROP_BOOL("s5l8900", IPodTouchLCDState, s5l8900, false),
    DEFINE_PROP_UINT32("fb-base", IPodTouchLCDState, fb_base, 0),
    DEFINE_PROP_BOOL("ctrl-readback", IPodTouchLCDState, ctrl_readback, false),
    DEFINE_PROP_UINT32("panel-width", IPodTouchLCDState, pw, LCD_FB_WIDTH),
    DEFINE_PROP_UINT32("panel-height", IPodTouchLCDState, ph, LCD_FB_HEIGHT),
    /* Faster than the hardware's 60 Hz on request (Light Touch's experimental 120 Hz): the guest's compositor
     * draws on the frame interrupt, so it follows the rate, but apps that count frames run fast. */
    DEFINE_PROP_UINT32("refresh-hz", IPodTouchLCDState, refresh_hz, 60),
};

static void ipod_touch_lcd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ipod_touch_lcd_realize;
    device_class_set_legacy_reset(dc, ipod_touch_lcd_reset);
    dc->vmsd = &vmstate_ipod_touch_lcd;
    device_class_set_props(dc, lcd_properties);
}

static const TypeInfo ipod_touch_lcd_info = {
    .name          = TYPE_IPOD_TOUCH_LCD,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodTouchLCDState),
    .instance_init = ipod_touch_lcd_init,
    .class_init    = ipod_touch_lcd_class_init,
};

static void ipod_touch_machine_types(void)
{
    type_register_static(&ipod_touch_lcd_info);
}

type_init(ipod_touch_machine_types)
