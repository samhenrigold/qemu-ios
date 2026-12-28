#ifndef IPOD_TOUCH_LCD_H
#define IPOD_TOUCH_LCD_H

#include <math.h>
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/ipod_touch_multitouch.h"

#define TYPE_IPOD_TOUCH_LCD                "ipodtouch.lcd"
OBJECT_DECLARE_SIMPLE_TYPE(IPodTouchLCDState, IPOD_TOUCH_LCD)

#define LCD_REFRESH_RATE_FREQUENCY 10

/*
 * Panel frame interrupt period. 60 Hz is what the guest's display driver is
 * programmed for; the constant used to be spelled inline as
 * NANOSECONDS_PER_SECOND / 60 next to a dead reference to
 * LCD_REFRESH_RATE_FREQUENCY (10 Hz), which is not the rate anything runs at.
 */
/* The panel's refresh: 60 Hz, as the hardware's, unless the "refresh-hz" property asks for more. */
#define LCD_VSYNC_PERIOD_NS(s) (NANOSECONDS_PER_SECOND / (s)->refresh_hz)

typedef struct IPodTouchLCDState
{
    SysBusDevice parent_obj;
    MemoryRegion *sysmem;
    MemoryRegion iomem;
    QemuConsole *con;
    IPodTouchMultitouchState *mt;
    int invalidate;
    uint8_t brightness;
    MemoryRegionSection fbsection;
    /*
     * What the surface currently on screen was drawn from. The blit only
     * redraws the lines the guest wrote since the last frame, so anything that
     * changes the meaning of "unchanged" without dirtying guest memory has to
     * be noticed here and turned into a full repaint: a flip to a different
     * scanout buffer, a new host surface, or a new backlight level (which
     * rescales every pixel with no guest write behind it).
     */
    uint32_t fbsection_base;
    void *last_surface;
    int last_bright;
    uint64_t gles_gen;      /* gles_host_ram_gen of the scanout at the last conversion */
    /*
     * Host time of the last frame pushed by the panel's frame interrupt, in
     * QEMU_CLOCK_REALTIME ns. QEMU's own display poll asks for a second
     * conversion of a frame already on screen; that is dropped while this shows
     * the vsync push is running. See lcd_refresh().
     */
    int64_t last_present_ns;
    qemu_irq irq;
    uint32_t lcd_con;
    bool planes_enabled;
    bool s5l8900;   /* "s5l8900" property: iPod touch 1G register layout */
    uint32_t refresh_hz;   /* "refresh-hz": the frame interrupt's rate, 60 as on the device */
    /*
     * "panel-width"/"panel-height": the panel's pixel geometry, 320x480 as
     * shipped. Any other size is an opt-in larger panel (issue #21): the
     * window-1 size registers read back as the panel's, so the kernel adopts
     * it and UIKit lays out for it (4.2.1's +[UIApplication
     * _startWindowServerIfNecessary] takes the CADisplay's bounds).
     */
    uint32_t pw, ph;
    bool saved_planes_enabled;
    uint32_t plane_regs[0x300 / 4];
    uint32_t plane_scanout[0x300 / 4];

    uint32_t w1_display_resolution_info;
    uint32_t w1_framebuffer_base;
    uint32_t fb_base;       /* "fb-base": window 1's base out of reset (0: none) */
    bool ctrl_readback;     /* "ctrl-readback": +0x00 reads back its enable bit */
    /* An IOMMU in front of the scanout (ipod_lcd_set_iommu); gather: the
     * latched frame is not physically contiguous and is read page by page. */
    hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid);
    void *xlate_opaque;
    uint32_t scanout_va;
    bool gather;
    /*
     * The base actually being scanned out. The panel latches the register at
     * vblank, so a blit driven from anywhere other than the frame interrupt
     * (QEMU's 30 ms display poll, a screendump) still sees a coherent frame
     * rather than whichever buffer the guest had installed at that instant.
     */
    uint32_t scanout_base;
    uint32_t w1_hspan;
    uint32_t w1_display_depth_info;

    uint32_t render; /* Legacy snapshot field: last write to IRQ status. */
    uint32_t irq_enable;
    uint32_t irq_status;

    /* A frame put together off the panel's scanout (lcd_refresh_composed). */
    uint8_t *rotbuf;

    /*
     * The frame the guest last committed (a +0x4 write with bit 4, the swap) into the page already on the panel,
     * copied at that write: software CoreAnimation with one page (3.0 on the iPhone 3GS: MBX2D_PAGE_FLIP=0) starts
     * drawing the next frame into the page the panel scans, so the panel shows this copy instead. Host memory only;
     * dropped by a commit of another page, a reset and a restore.
     */
    uint8_t *front;
    bool front_valid;
    uint32_t front_gen, front_shown_gen;
    uint32_t last_commit_base;

    /*
     * Latched multi-touch contact positions, in console coordinates (0..2^15).
     * QEMU's mtt protocol delivers a slot's X and Y as separate DATA events and
     * only commits them with a following BEGIN/UPDATE/END, so each slot's last
     * reported position has to be held here until the commit arrives.
     * mtt_seen distinguishes "no position yet" from "position (0,0)", which
     * would otherwise be reported to the guest as a tap in the corner.
     */
    int mtt_x[MT_MAX_FINGERS];
    int mtt_y[MT_MAX_FINGERS];
    bool mtt_seen[MT_MAX_FINGERS];

    QEMUTimer *refresh_timer;

    /*
     * Absolute deadline of the next frame interrupt, in QEMU_CLOCK_VIRTUAL ns.
     * The tick advances this by exactly one period instead of re-arming from
     * "now", so the callback's own dispatch latency is not folded into the
     * frame rate. See refresh_timer_tick().
     */
    int64_t next_vsync;

    /*
     * The M2 CLCD's lookup tables, behind the indirect port at +0x408 (bit16 write, bits 12-14 table, bits 0-7
     * entry), +0x40c (data in) and +0x410 (data out). Tables 4-6 are the output gamma of R, G and B: 256 entries of
     * f(i - 1) << 10 | f(i), 10 bits each. While +0x400 (gamma_ctrl) bit0 is on, as the n72's iBoot leaves it after
     * loading them, the panel shows every pixel through them (hw/arm/panel-gamma.h). White on Black reads them back, mirrors them and
     * writes them again with the bit off, then puts it back (AppleM2CLCD, 8C148 0x8082d1fc and 0x8082d740).
     * ponytail: tables 1-3 and 7 (the MIE's degamma and engamma) are kept, not applied.
     */
    uint32_t gamma_ctrl;
    uint32_t lut_addr;
    uint32_t lut[8][256];
    uint32_t calib[3][256];     /* the panel's calibration (panel_gamma) */
    uint8_t gamma8[3][256];     /* tables 4-6 as the panel shows them, 8 bits in, 8 out */
    bool gamma_identity;
} IPodTouchLCDState;

bool lcd_backlight_is_off(void);
/* The board's backlight driver registers how to read the level the guest last programmed into it (the raw
 * code its register takes; 0 with the light off, -1 when not decoded). One per machine; the latest wins. */
void ios_backlight_register(int (*read)(void *opaque), void *opaque);
int ios_backlight_level(void);
void lcd_changebrightness(int brightness);

/* The S5L8920's CLCD scans out through its DART (dart0): window 1 holds an IOVA. */
void ipod_lcd_set_iommu(DeviceState *lcd, hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid),
                        void *opaque);

#endif
