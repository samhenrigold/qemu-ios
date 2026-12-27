/*
 * Apple S5L8930 "A4" boards, Cortex-A8: iPad 1 (K48AP, -M ipad1). What
 * differs per board is an A4Board below; the rest is the SoC.
 *
 * Milestone 1 of docs/archive/ipad1-PLAN.md: enter the iOS 3.2.2 (7B500) kernel
 * directly, with no bootrom or iBoot, and get its console on UART0. Only the
 * devices the kernel's platform expert needs are modeled. Every other
 * peripheral address falls into an unimplemented-device window that logs the
 * access (-d unimp) instead of faulting, so bring-up can see what the kernel
 * reaches for next.
 *
 * Boot input is a K48KBOOT bundle from firmwarekit (LightTouchMac FirmwareKit KBoot): a flat image of
 * physical memory (kernel, filled device tree, boot_args) followed by a 24-byte
 * trailer {char magic[8]; u32 load_pa, entry_pa, bootargs_pa, image_len}.
 * Between the image and the trailer sit optional segments {"K48SEG\0\0";
 * u32 pa, len, flags; data unless flags bit 0 = zero-fill}: iBoot's boot-logo
 * framebuffer. We copy it into DRAM on every reset and start the CPU at entry_pa in ARM state
 * with the MMU off and r0 = bootargs_pa, which is the state the kernel's
 * _start expects from iBoot.
 */

#include "qemu/osdep.h"
#include "hw/arm/ios-boot-args.h"
#include "hw/arm/machines-qom.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/config-file.h"
#include "qemu/option.h"
#include "net/net.h"
#include "net/util.h"
#include "system/address-spaces.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/split-irq.h"
#include "hw/misc/unimp.h"
#include "hw/misc/ios_baseband.h"
#include "system/runstate.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "hw/core/sysbus.h"
#include "hw/arm/exynos4210.h"
#include "hw/arm/ipod_touch_buttons.h"
#include "hw/arm/ipod_touch_mipi_dsi.h"
#include "hw/arm/ipod_touch_usb_otg.h"
#include "hw/arm/ipod_touch_usb_phys.h"
#include "hw/arm/ipod_touch_spi.h"
#include "hw/arm/ipod_touch_amc.h"
#include "hw/arm/ipod_touch_pke.h"
#include "hw/arm/ipod_touch_lis302dl.h"
#include "hw/arm/ipod_touch_cs42l58.h"
#include "hw/arm/ipod_touch_cd3272_mikey.h"
#include "chardev/char.h"
#include "hw/i2c/i2c.h"
#include "hw/arm/s5l8930.h"
#include "hw/intc/pl192.h"
#include "hw/core/qdev-properties.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpregs.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/multiprocessing.h"
#include "hw/arm/guest-services/general.h"
#include "hw/arm/guest-services/gles.h"
#include "hw/arm/guest-pasteboard.h"
#include "hw/arm/guest-package.h"
#include "hw/arm/ipod-agent.h"
#include "hw/arm/it_iboot.h"
#include "qemu/guest-random.h"
#include "ui/console.h"
#include "ui/input.h"
#include "qapi/visitor.h"
#include "hw/misc/ios_vibrator.h"

/*
 * One A4 board: everything this machine does differently per product. The
 * rest of the file is the S5L8930 and is shared; a new board is a new
 * A4Board plus a machine type naming it (a subclass of ipad1-machine, so the
 * properties and app bridge come along).
 */
typedef struct A4I2CDevice {
    uint8_t bus;                         /* i2c0 or i2c2 */
    uint8_t addr;
    const char *type;
    int16_t irq_pin;                     /* GPIO pin its gpio-out 0 drives, active low; 0 = none */
    int16_t irq2_pin;                    /* the gyro's INT2 (its outs are pin levels, not inverted) */
} A4I2CDevice;

typedef struct A4PowerKnob {
    int x, y, dx, dy;
} A4PowerKnob;

typedef struct A4Board {
    const char *desc;
    uint64_t dram_size;                  /* also mirrored right above itself (iBoot) */
    uint32_t chipid[2];                  /* ChipID fuse words 0-1 */
    uint8_t board_id;                    /* PMGR POWER_ID[23:16] */
    uint32_t apll, mpll;                 /* PMGR APLL and MPLL CON0 as iBoot leaves them; 0, 0: the iPad's (N81 too) */
    const uint8_t *product_id;           /* /product product-id (20 bytes) as iBoot fills it; NULL: left zero */
    /* Panel: scan-out size, the DSI ID read, lanes. */
    uint16_t width, height;
    uint32_t panel_id;
    uint8_t dsi_lanes;
    /* Touch: Zephyr2 profile, and whether the digitizer (portrait-native)
     * sits under a landscape panel. */
    const MTSensorProfile *mt_profile;
    bool touch_landscape;
    A4PowerKnob pwroff_knob[5];          /* slide-to-power-off, per UIDeviceOrientation */
    int pwroff_drag_len;
    int pwroff_watch_ms;                 /* request to halt, before the warning; 0 = 25 s */
    /* I2C slaves in creation order (that order is the snapshot's). */
    A4I2CDevice i2c[10];
    const char *accel_dt;                /* the DT accelerometer's "orientation" (ios_dt_mount) */
    bool accel_flip_z;                   /* its z the other way from the rule (the LIS model's flip-z) */
    uint8_t compass_orientation;         /* the AK8973 model's orientation (the DT compass node's encoding) */
    const char *gyro_dt;                 /* the DT gyro's "orientation" (ios_dt_mount) */
    uint32_t mt_tx_fifo;                 /* multitouch SPI TX FIFO bytes (its firmware is one burst); 0 = default */
    int8_t bt_uart;                      /* BCM4329 HCI, nothing attached */
    int8_t gauge_uart;                   /* bq27545 HDQ gas gauge; -1 = none */
    uint16_t gauge_mah;
    /* BCM4329 CIS/firmware identity: picks AppleBCMWLAN's board personality. */
    const char *wifi_board;
    const char *wifi_fw_version;
    uint8_t wifi_mac[6];
    /* Baseband on spi2 (cell stream, docs/baseband/): IFX protocol version (0 = none),
     * DT max-data-size, MRDY (AP out) / SRDY (AP in) GPIOs. */
    uint8_t bb_ifx;
    uint16_t bb_max_data;
    uint16_t bb_mrdy, bb_srdy;
    /* buttons/ringerab's polarity (its GPIO function's flags 0x100): which level of pin 4 is "silent".
     * GPIO inputs rest high, which on an active-high switch is silent: every system sound muted. */
    bool ringer_active_high;
    /* The vibration motor: whether there is one, the SoC PWM channel driving it (the 4.x DT's pwm/vibrator
     * reg) and the motor driver's enable GPIO (the 6.x DT's pmu/vib-pwm function-enable; 0 = none). */
    bool vibrator;
    uint8_t vibrator_pwm;
    uint16_t vibrator_enable;
    /* The SWI command that sets the backlight current: the DT's swi command-iset (K48 1, N81 and N90 3). */
    uint8_t swi_iset;
} A4Board;

/* iPad 1 (K48AP): values measured on the real unit unless said otherwise. */
static const A4Board a4_k48 = {
    .desc = "iPad 1 (K48AP, S5L8930)",
    .dram_size = 0x10000000,
    /* docs/ipad1/hw1-probes.log */
    .chipid = { 0x31800387, 0x80758000 },
    .board_id = 0x02,
    .width = 1024, .height = 768,
    /*
     * The K48 Pinot panel's ID read, a1 e5 69 09: raw-panel-id in a real
     * unit's DeviceTree (docs/ipad1/iboot.md), whose lcd-panel-id 0xa1e506c9
     * is iBoot's normalization of those four bytes. iBoot-1219 panics on a
     * panel type it does not know ("Mismatch between PINOT_TYPE and panel
     * ID"); 817/931 took the iPod's ID the model used to answer.
     */
    .panel_id = 0x0969e5a1,
    .dsi_lanes = 4,                      /* K48 DT #lanes */
    .mt_profile = &mt_profile_k48,
    .touch_landscape = true,
    /*
     * Where the knob sits on the landscape panel, and which way the track
     * runs, per interface orientation (UIDeviceOrientation 1-4): the sheet is
     * at the top of the UI, which the panel shows rotated. Measured off
     * screendumps of the sheet; 2 and 4 are 1 and 3 turned half way round.
     * With the LIS331 mounted flipped (eb5d4e5c58) accel-orientation is
     * UIDeviceOrientation, so portrait and upside down swap places here.
     */
    .pwroff_knob = {
        [1] = {  73, 477,  0, -1 },     /* portrait: track runs up the panel */
        [2] = { 950, 290,  0,  1 },     /* upside down */
        [3] = { 418,  69,  1,  0 },     /* landscape, home button right */
        [4] = { 605, 698, -1,  0 },     /* landscape, home button left */
    },
    .pwroff_drag_len = 430,              /* knob to past the track's end */
    .i2c = {
        /* I2C0 carries the D1815 PMU; its interrupt is GPIO pin 0x0D, active low. */
        { 0, 0x74, TYPE_S5L8930_D1815, 0x0d },
        { 0, 0x20, TYPE_S5L8930_TCA6408, 0x11 },
        { 0, 0x09, TYPE_S5L8930_LTC4099 },
        /*
         * CS42L61 codec (i2c0/audio0). AppleCS42L61Audio treats it as a plain
         * MAP-addressed register file (0x01-0x6f, read back for its register
         * dump) and never checks the chip ID, so the iPod's CS42L58 model
         * fits unchanged. Its MCLK comes from the PWM block, which stays in
         * the unimplemented window.
         */
        { 0, 0x4a, TYPE_CS42L58 },
        /*
         * AK8973 magnetometer (DT i2c0/compass, 0x1e). The DT also lists a
         * compass1 at the same address on i2c2 for the other board build;
         * with nothing there its probe fails its reset check, as on a unit
         * of this build.
         */
        { 0, 0x1e, TYPE_S5L8930_AK8973 },
        /*
         * CD3282 "Mikey" headset controller (i2c0/mikey). AppleCS42L61Audio
         * resolves the codec's 'mikey' platform function during its power-up
         * (c08213d4 -> c082273c) and waits until AppleCD3282Mikey provides
         * it, so without this slave the codec never registers its "Codec"
         * IOAudio2 device and mediaserverd fails every sound with '!dev'.
         * The iPod's CD3272 model (all registers read 0: nothing plugged in)
         * is enough for the driver to start.
         */
        { 0, 0x39, TYPE_CD3272MIKEY },
        /* I2C2: LIS331DLH accelerometer and TSL2581 light sensor. */
        { 2, 0x19, TYPE_LIS302DL },
        { 2, 0x39, TYPE_S5L8930_TSL2581, 0x25 },     /* DT als interrupt */
    },
    /* Read without it, "portrait" (1) was upside down (SpringBoard's interface orientation 2); checked against
     * springboardservices: upright reads 1 and a clockwise turn 4, then 2, then 3, as on hardware. */
    .accel_dt = "0100000000ff000000000100",
    .bt_uart = 3,                        /* uart3/bluetooth,n88 */
    .gauge_uart = 5,
    .swi_iset = 1,
    .gauge_mah = 6500,                   /* DesignCapacity from ioreg */
    /* K48 USI board: the CIS strings pick AppleBCMWLAN's "K48 USI X17B" personality. */
    .wifi_board = "P=K48 m=u80",
    /* what the K48 image in wifiFirmwareLoader reports */
    .wifi_fw_version = "wl0: Jul 21 2010 21:58:50 version 4.218.175.43",
    .wifi_mac = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 },  /* = DT */
};

/*
 * iPod touch 4G (N81AP): portrait 640x960 Retina panel, no SPI NOR on the
 * board (firmwarekit's KBoot grafts K48's into the DT, docs/n81), PMU-only
 * battery, no chargers/expander/compass/Mikey, BT on uart1. docs/n81/README.md.
 */
static const A4Board a4_n81 = {
    .desc = "iPod touch 4G (N81AP, S5L8930)",
    .dram_size = 0x10000000,
    .chipid = { 0x31800387, 0x80758000 },    /* same die as K48 */
    .board_id = 0x08,
    .width = 640, .height = 960,
    .panel_id = 0x0969e5a1,                  /* ponytail: K48's; nothing checks it on kboot= */
    .dsi_lanes = 4,                          /* N81 DT #lanes */
    .mt_profile = &mt_profile_n81,
    .touch_landscape = false,
    /* AppleMultitouchN1SPI sends Common.mtprops' N1F55 firmware (53196 bytes) in one DMA burst. */
    .mt_tx_fifo = 0x10000,
    /* Measured off the 8C148 sheet. SpringBoard is portrait-only on the
     * iPod, so the sheet is the same whichever way the device is held. */
    .pwroff_knob = {
        [1] = { 116, 134, 1, 0 }, [2] = { 116, 134, 1, 0 },
        [3] = { 116, 134, 1, 0 }, [4] = { 116, 134, 1, 0 },
    },
    .pwroff_drag_len = 460,
    /* 4.2.1's launchd waits out a 20 s job exit timeout first: RB_HALT ~30-40 s in. */
    .pwroff_watch_ms = 60000,
    .i2c = {
        { 0, 0x74, TYPE_S5L8930_D1815, 0x0d },
        /* CS42L59 (audio0): the same MAP register file the CS42L61 driver saw. */
        { 0, 0x4a, TYPE_CS42L59 },
        { 2, 0x19, TYPE_LIS302DL },
        { 2, 0x49, TYPE_S5L8930_TSL2581, 0x25 },     /* DT als interrupt */
        { 2, 0x68, TYPE_S5L8930_L3G4200D, 0x21, 0x05 },   /* gyro,ap3gdl: INT1, INT2 */
    },
    .accel_dt = "00ff0000ff00000000000100",
    /*
     * The rule gives z read as -z here, but 6.1.6's CoreMotion then reads face up as z +1 (Apple's
     * face up is -1), and its fusion, the gyro being right, took every forward or back tilt the wrong
     * way and kept re-levelling: "down" re-centred in gyro-steered Real Racing.
     */
    .accel_flip_z = true,
    .gyro_dt = "00ff0000ff0000000000ff00",
    .bt_uart = 1,                            /* uart1/bluetooth,n88 */
    .gauge_uart = -1,
    .swi_iset = 3,
    .wifi_board = "P=N81",
    /* n81.bin in the 8C148 rootfs: 4.221.38.1, Wed 2010-10-13 15:39:39 */
    .wifi_fw_version = "wl0: Oct 13 2010 15:39:39 version 4.221.38.1",
    .wifi_mac = { 0x02, 0x00, 0x00, 0x81, 0x00, 0x01 },  /* synthetic, locally administered */
};

/* The iPhone 4's product-id, as iBoot for n90ap carries it (10B329 and 11D257, just ahead of "DEVICEINFOBBT"). */
static const uint8_t a4_n90_product_id[20] = {
    0x1e, 0xdd, 0x21, 0x60, 0x59, 0x20, 0x2d, 0x7c, 0xf2, 0x6c,
    0x0e, 0x50, 0x98, 0x97, 0x7a, 0x6c, 0xf5, 0x44, 0x36, 0xd9,
};

/*
 * iPhone 4 (N90AP, GSM): 512 MiB, the portrait 640x960 panel and N1 digitizer
 * N81 has, the iPad's CS42L61 + Mikey, HDQ gauge, BT on uart3. No NOR
 * (grafted, as N81). The baseband (spi2, its GPIOs) is left to the cell
 * stream's model; `baseband=off` (default) unmatches its DT node at boot.
 * docs/n90/README.md.
 */
static const A4Board a4_n90 = {
    .desc = "iPhone 4 (N90AP, S5L8930)",
    .dram_size = 0x20000000,
    .chipid = { 0x31800387, 0x80758000 },    /* same die as K48 */
    .board_id = 0x00,
    /* The real unit's clock-frequencies: APLL 800 MHz (P 6, M 200, S 1), MPLL 500 MHz (P 3, M 125, S 2). */
    .apll = 0xA0018641, .mpll = 0xA000C3EA,
    .product_id = a4_n90_product_id,
    .width = 640, .height = 960,
    .panel_id = 0x0969e5a1,                  /* ponytail: K48's, as N81's */
    .dsi_lanes = 4,
    .mt_profile = &mt_profile_n81,           /* multi-touch,n90: N1F55 too */
    .touch_landscape = false,
    .mt_tx_fifo = 0x10000,
    /* SpringBoard is portrait-only on the iPhone too: N81's sheet. */
    .pwroff_knob = {
        [1] = { 116, 134, 1, 0 }, [2] = { 116, 134, 1, 0 },
        [3] = { 116, 134, 1, 0 }, [4] = { 116, 134, 1, 0 },
    },
    .pwroff_drag_len = 460,
    .pwroff_watch_ms = 60000,
    .i2c = {
        { 0, 0x74, TYPE_S5L8930_D1815, 0x0d },
        { 0, 0x4a, TYPE_CS42L58 },               /* audio0, cs42l61 as on K48 */
        /* compass1 (akm8975b, 0x0c, identity orientation): the unit's AK8975B.
         * The DT's akm8973s (0x1e) and compass2 (0x0d) nodes find nothing. */
        { 0, 0x0c, TYPE_S5L8930_AK8975 },
        { 0, 0x39, TYPE_CD3272MIKEY },           /* the codec waits for 'mikey' */
        { 2, 0x19, TYPE_LIS302DL },
        { 2, 0x68, TYPE_S5L8930_L3G4200D, 0x21, 0x05 },   /* gyro,ap3gdl: INT1, INT2 */
    },
    .accel_dt = "00010000ff0000000000ff00",
    .gyro_dt = "010000000001000000000100",
    .bt_uart = 3,
    .gauge_uart = 5,
    .swi_iset = 3,
    .gauge_mah = 1420,                       /* bq27540, iPhone 4 battery */
    .wifi_board = "P=N90 V=u",               /* AppleBCMWLAN's "N90 USI - 4329 B1" */
    /* n90.bin in the 8C148 rootfs: 4.221.38.1, Wed 2010-10-13 15:40:46 */
    .wifi_fw_version = "wl0: Oct 13 2010 15:40:46 version 4.221.38.1",
    .wifi_mac = { 0x02, 0x00, 0x00, 0x90, 0x00, 0x01 },  /* synthetic, locally administered */
    .bb_ifx = 2, .bb_max_data = 0x7fc,       /* DT spi2 protocol-version, max-data-size */
    .bb_mrdy = 0x0605, .bb_srdy = 0x0104,
    .ringer_active_high = true,              /* function-button_ringerab flags 0x100; K48's are 0 */
    .vibrator = true, .vibrator_pwm = 1, .vibrator_enable = 0x0e07,
};

#define TYPE_IPAD1_MACHINE MACHINE_TYPE_NAME("ipad1")
OBJECT_DECLARE_TYPE(IPad1MachineState, IPad1MachineClass, IPAD1_MACHINE)

struct IPad1MachineClass {
    MachineClass parent;
    const A4Board *board;
};

struct IPad1MachineState {
    MachineState parent;
    const A4Board *board;
    ARMCPU *cpu;
    MemoryRegion dram;
    MemoryRegion dram_hi;                /* DRAM mirror at 0x50000000 (iBoot) */
    MemoryRegion dram_lo;                /* DRAM's first page at PA 0 (the kernel's reset-vector page) */
    MemoryRegion chipid;
    MemoryRegion sram;
    MemoryRegion bootrom;
    MemoryRegion bootrom_alias;
    MemoryRegion cpu_debug;
    DeviceState *vic[S5L8930_VIC_COUNT];
    DeviceState *gpio;
    DeviceState *pmu;
    DeviceState *cdma;
    DeviceState *ltc;                    /* charger: USB cable level */
    DeviceState *codec;                  /* audio0 on i2s0: its LRCLK is i2s0's while i2s0 is the slave */
    synopsys_usb_state *usb_otg;
    IPodTouchMultitouchState *mt;
    char *kboot_path;
    uint32_t panel_w, panel_h;           /* "panel=WxH" (as the pipe scans), issue #21; 0 = the board's */
    char *iboot_path;
    char *bootrom_path;
    bool development_fuses;
    char *gid_blobs_path;
    char *nand_path;
    char *nand_overlay_path;
    char *nor_path;
    char *nor_rw_path;                   /* private writable NOR copy (effaceable persists); empty = in-memory */
    char *die_id;                        /* ChipID words 2-3 of the unit, hex pair */
    char *imei;                          /* the unit's IMEI, for the modem (baseband=on) to report */
    char *usb_tcp_addr;                  /* host bridge, empty = no link */
    bool usb_cable;                      /* cable present; runtime qom-set */
    bool wifi;                           /* BCM4329 behind the IOP's SDIO ring */
    uint64_t rtc_epoch;                  /* rtc-epoch: the PMU clock at power-on (Unix seconds), 0 = the host's */
    bool quiet_boot;                    /* omit -v in the RAM boot handoff */
    bool baseband;                       /* leave the kboot DT's baseband node matchable (default off) */
    DeviceState *bb_modem;               /* the ios-baseband behind spi2 (baseband=on, radio boards) */
    DeviceState *dart1;
    bool camera;                         /* leave the kboot DT's isp node matchable (default off) */
    bool ring_silent;                    /* ring-switch: the side switch at silent (default off: ring) */
    uint8_t wifi_mac[6];                 /* BCM4329 CIS MAC (wifi-mac) */
    bool wifi_mac_explicit;
    char *wifi_country;                  /* the access point's 802.11d country (wifi-country), NULL = the card's */
    bool iop_core;                       /* run the IOP firmware on a second core (default; off: the HLE) */
    DeviceState *iopcore;
    bool resume_boot;                    /* the next reset is the AP's power-on out of hibernate */
    bool resumed;                        /* this reset resumed the kernel */
    DeviceState *pmgr;                   /* its timebase runs on across a hibernate */
    QEMUTimer *ap_off_timer;             /* the PMU's hibernate cut, a moment after the command */
    bool gles_debug;                     /* paint what the GL bridge refuses magenta (tests) */
    bool kbd_cmd, kbd_shift;
    bool btn_hold, btn_home;             /* button-hold/-home properties */
    int kbd_btn_held[Q_KEY_CODE__MAX];   /* qcode -> 1 + button pin */
    int mtt_x[MT_MAX_FINGERS], mtt_y[MT_MAX_FINGERS];  /* latched per slot */
    bool mtt_seen[MT_MAX_FINGERS];
    GuestPasteboard pb;                  /* hw/arm/guest-pasteboard.c */
    GuestPackage pkg;                    /* hw/arm/guest-package.c */
    IPodAgent *agent;                    /* hw/arm/ipod-agent.c: it_agent, as on the iPod */
    /* App controls, same property names as the iPod machine. */
    LIS302DLState *accel;
    DeviceState *compass;                /* AK8973; takes its pose from accel */
    double accel_pitch, accel_roll;      /* degrees, as the app sends them */
    bool accel_flat;
    double battery_level;                /* % */
    double battery_drain;                /* accepted for the bridge; unused */
    QEMUTimer *pwroff_timer;             /* system_powerdown gesture */
    DeviceState *display;                /* its dart2 also serves the scaler */
    int pwroff_phase, pwroff_step, pwroff_orient;
    bool usb_charger;                    /* the port grants charge current */
    Chardev *gauge;
};


/* GHWCFG1-4 of the DWC OTG core; same synthesis as the S5L8720's. */
static uint32_t s5l8930_usb_hwcfg[] = { 0, 0x7a8f60d0, 0x082000e8, 0x01f08024 };

#define KBOOT_MAGIC "K48KBOOT"
#define KBOOT_TRAILER_LEN 24
#define IPAD1_IBOOT_BASE 0x5ff00000     /* iBoot-817.29 link address */
#define KBOOT_SEGMENT_LEN 20

static void ipad1_amc_port_kick(void *cdma)
{
    s5l8930_cdma_kick(cdma);
}

static void ipad1_amc_port_sink(void *cdma)
{
    s5l8930_cdma_sink_done(cdma, S5L8930_AMC_PORT_BASE, AMC_PORT_SIZE);
}

static hwaddr ipad1_dart1_xlate(void *dart, unsigned sid, uint32_t va)
{
    return s5l8930_dart_dev_xlate(dart, sid, va);
}

static qemu_irq ipad1_irq(IPad1MachineState *s, int irq)
{
    qemu_irq ap = qdev_get_gpio_in(s->vic[irq / 32], irq % 32);
    DeviceState *split;

    if (!s->iopcore) {
        return ap;
    }
    /* The IOP's VICs see the same sources under the same numbers. */
    split = qdev_new(TYPE_SPLIT_IRQ);
    qdev_prop_set_uint16(split, "num-lines", 2);
    qdev_realize_and_unref(split, NULL, &error_fatal);
    qdev_connect_gpio_out(split, 0, ap);
    qdev_connect_gpio_out(split, 1, s5l8930_iop_core_irq(s->iopcore, irq));
    return qdev_get_gpio_in(split, 0);
}

/*
 * Stage the K48KBOOT bundle and point the CPU at it. Done on every reset, like
 * the iPod machine's bootrom staging: iOS writes over the memory the bundle
 * occupies, so a reset that did not re-stage it would resume into junk.
 */
/*
 * The guest-services trap (mcr p15,3,Rn,c15,c15,0) the GLES shim uses, as on
 * the iPod machine. GLES, the pasteboard, guest packages (it_boot,
 * hw/arm/guest-package.c) and the guest agent (it_agent: the foreground app,
 * lock state, launch, sync; no stock service answers those); the iPod's
 * keyboard services are replaced by the USB keyboard here
 * (docs/ipad1/guest-services.md).
 */
static void ipad1_qemu_call(CPUARMState *env, const ARMCPRegInfo *ri,
                            uint64_t value)
{
    CPUState *cs = env_cpu(env);
    IPad1MachineState *s = IPAD1_MACHINE(qdev_get_machine());
    qemu_call_t q;
    int32_t err = 0;

    if (qemu_call_rw(cs, value, &q, false)) {
        return;
    }
    if (qemu_call_refused(s->agent, env, &q)) {
        qemu_call_rw(cs, value, &q, true);
        return;
    }
    switch (q.call_number) {
    case QC_GLES:
        q.retval = qc_handle_gles(cs, &q.args.gles);
        break;
    case QC_GLES_PING:
        q.retval = QC_GLES_PING_MAGIC;
        break;
    case QC_AG_HELLO:
    case QC_AG_POLL:
    case QC_AG_READ:
    case QC_AG_WRITE:
    case QC_AG_DONE:
    case QC_AG_HOSTTIME:
    case QC_UI_POLL:
    case QC_UI_READ:
    case QC_UI_WRITE:
    case QC_UI_DONE:
    case QC_AG_UI_ROUTE: {
        uint64_t candidate = 0;
        if (q.call_number == QC_AG_HELLO || q.call_number == QC_AG_UI_ROUTE) {
            qemu_guest_getrandom_nofail(&candidate, sizeof(candidate));
        }
        q.retval = ipod_agent_call(s->agent, q.call_number, q.args.ag.token,
                                   q.args.ag.buffer_guest_ptr, q.args.ag.offset,
                                   q.args.ag.length,
                                   qemu_clock_get_ms(QEMU_CLOCK_REALTIME),
                                   candidate, qemu_call_space(env), guest_copy, cs);
        err = q.retval < 0 ? EINVAL : 0;
        break;
    }
    default:
        if (!guest_pb_call(&s->pb, cs, &q, &err) &&
            !guest_pkg_call(&s->pkg, cs, &q, &err)) {
            return;
        }
    }
    q.error = err;
    qemu_call_rw(cs, value, &q, true);
}

static const ARMCPRegInfo ipad1_cp_reginfo[] = {
    { .name = "QEMU_CALL", .cp = 15, .opc1 = 3, .crn = 15, .crm = 15,
      .opc2 = 0, .access = PL0_RW, .state = ARM_CP_STATE_AA32,
      .type = ARM_CP_IO | ARM_CP_NO_RAW | ARM_CP_RAISES_EXC, /* gles_guest_rw */
      .readfn = qemu_call_status,
      .writefn = ipad1_qemu_call },
};

/*
 * A kboot DT property edit: the node named `name` gets `prop` overwritten in
 * place (same slot, zero-padded) when the slot holds `vlen` bytes. Returns
 * the offset past the node at `off`, or 0 when malformed.
 */
static size_t a4_dt_walk(uint8_t *dt, size_t len, size_t off, const A4DTEdit *e, int depth)
{
    uint32_t nprops, nchildren;
    uint8_t *slot = NULL;
    uint32_t slot_len = 0;
    bool named = false;

    if (depth > 32 || off + 8 > len) {
        return 0;
    }
    nprops = ldl_le_p(dt + off);
    nchildren = ldl_le_p(dt + off + 4);
    off += 8;
    for (uint32_t i = 0; i < nprops; i++) {
        uint32_t plen;

        if (off + 36 > len) {
            return 0;
        }
        plen = ldl_le_p(dt + off + 32) & 0x7fffffff;
        if (plen > len - off - 36) {
            return 0;
        }
        if (!strncmp((char *)dt + off, "name", 32)) {
            named = plen > strlen(e->name) && !memcmp(dt + off + 36, e->name, strlen(e->name) + 1);
        }
        if (!strncmp((char *)dt + off, e->prop, 32)) {      /* "name" itself may be edited */
            slot = dt + off + 36;
            slot_len = plen;
        }
        off += 36 + ((plen + 3) & ~3u);
    }
    if (named && slot && slot_len >= e->vlen) {
        memset(slot, 0, slot_len);
        memcpy(slot, e->value, e->vlen);
    }
    for (uint32_t i = 0; i < nchildren; i++) {
        off = a4_dt_walk(dt, len, off, e, depth + 1);
        if (!off) {
            return 0;
        }
    }
    return off;
}

/* The DT a kboot bundle carries, found through its boot_args (iBoot's struct:
 * virtBase +4, physBase +8, deviceTreeP +0x30, deviceTreeLength +0x34). */
void a4_dt_edit(uint8_t *image, size_t image_len, uint32_t load_pa,
                uint32_t bootargs_pa, const A4DTEdit *e)
{
    size_t ba = bootargs_pa - load_pa, dt;
    uint32_t vbase, pbase, dtp, dtlen;

    if (bootargs_pa < load_pa || ba + 0x38 > image_len) {
        return;
    }
    vbase = ldl_le_p(image + ba + 4);
    pbase = ldl_le_p(image + ba + 8);
    dtp = ldl_le_p(image + ba + 0x30);
    dtlen = ldl_le_p(image + ba + 0x34);
    dt = (size_t)dtp - vbase + pbase - load_pa;
    if (dtp < vbase || dt > image_len || dtlen > image_len - dt ||
        !a4_dt_walk(image + dt, dtlen, 0, e, 0)) {
        warn_report("ipad1: kboot device tree not walkable; '%s' left as is", e->name);
    }
}

/* Unmatch a node: its "compatible" becomes "none", the node stays for whoever turns it back on. */
static void a4_dt_unmatch(uint8_t *image, size_t image_len, uint32_t load_pa,
                          uint32_t bootargs_pa, const char *name)
{
    a4_dt_edit(image, image_len, load_pa, bootargs_pa,
               &(A4DTEdit){ name, "compatible", "none", 5 });
}

/* The ring/silent switch's pad, by the board's polarity; it stays put across resets, and both edges
 * interrupt, so a flip at run time reaches the guest. */
static void ipad1_apply_ring_switch(IPad1MachineState *s)
{
    if (s->gpio) {
        s5l8930_gpio_set_rest_level(s->gpio, S5L8930_GPIO_PIN(S5L8930_GPIO_BTN_RINGER),
                                    s->ring_silent == s->board->ringer_active_high);
    }
}

/*
 * A wake from hibernate on kboot, as LLB resumes the kernel (n90/n81
 * LLB-931.71.16 0x84000720 -> 0x8400cc48, the same path as the S5L8920's,
 * s5l8920_resume): the PMU's suspend marker (s5l8930_d1815_take_suspend) and
 * 'XSOM' 'PSUS' at DRAM + 0x80, cleared; then 0 (DRAM's first page, dram_lo,
 * where the kernel left its trampoline) with r0 = 0, SVC, MMU off. The IOP
 * core takes the SoC's reset and the kernel restarts it, as on hardware.
 */
static bool ipad1_resume(IPad1MachineState *s)
{
    const hwaddr mark = S5L8930_DRAM_BASE + 0x80;
    uint32_t m[2];

    address_space_read(&address_space_memory, mark, MEMTXATTRS_UNSPECIFIED, m, sizeof(m));
    if (le32_to_cpu(m[0]) != 0x4d4f5358 /* 'XSOM' */ || le32_to_cpu(m[1]) != 0x53555350 /* 'PSUS' */ ||
        !s5l8930_d1815_take_suspend(s->pmu)) {
        return false;
    }
    address_space_set(&address_space_memory, mark, 0, sizeof(m), MEMTXATTRS_UNSPECIFIED);
    s->resumed = true;     /* ipad1_machine_reset finishes LLB's part */
    s->cpu->env.regs[0] = 0;
    cpu_set_pc(CPU(s->cpu), 0);
    return true;
}

/*
 * The PMU's AP rail on kboot (iBoot/ROM boots don't wire it). Off: the CPU
 * stops where the kernel parked it. On: the SoC's power-on reset with DRAM
 * and the PMU intact, and ipad1_cpu_reset resumes the kernel. The Wi-Fi card
 * model resets with the SoC, as on the S5L8920 (s5l8920_ap_power).
 */
static void ipad1_ap_cut(void *opaque)
{
    IPad1MachineState *s = opaque;

    arm_set_cpu_off(arm_cpu_mp_affinity(s->cpu));
}

static void ipad1_ap_power(void *opaque, int n, int on)
{
    IPad1MachineState *s = opaque;

    if (on) {
        timer_del(s->ap_off_timer);
        s->resume_boot = true;
        object_property_set_bool(OBJECT(s->pmgr), "keep-timebase", true, &error_abort);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        /*
         * The rails drop a moment after the command, not inside the I2C write:
         * 4.x writes 'XSOM' 'PSUS' and its resume vector after "pmu go hib"
         * and then spins until the power goes. ponytail: 20 ms of guest time;
         * the D1755/D1815 delay is unmeasured.
         */
        timer_mod(s->ap_off_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
    }
}

/*
 * After every device reset: on a resume, LLB's I2C setup, which the kernel's
 * driver resumes on (CTRL 0x30, STATUS cleared; n90 LLB 0x8400555c).
 */
static void ipad1_machine_reset(MachineState *machine, ResetType type)
{
    IPad1MachineState *s = IPAD1_MACHINE(machine);

    qemu_devices_reset(type);
    if (s->resumed) {
        s->resumed = false;
        for (int n = 0; n < 3; n++) {
            address_space_stl_le(&address_space_memory, S5L8930_I2C_BASE(n) + 0x08, 0x30,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
            address_space_stl_le(&address_space_memory, S5L8930_I2C_BASE(n) + 0x0c, 0x37,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
}

static void ipad1_cpu_reset(void *opaque)
{
    IPad1MachineState *s = IPAD1_MACHINE(opaque);
    CPUState *cs = CPU(s->cpu);
    g_autofree char *data = NULL;
    g_autoptr(GError) gerr = NULL;
    gsize size;
    const uint8_t *trailer;
    uint32_t load_pa, entry_pa, bootargs_pa, image_len;
    bool resume = s->resume_boot;

    s->resume_boot = false;
    cpu_reset(cs);
    /* Across a hibernate DRAM is kept, and with it the guest's side of these. */
    if (resume && s->pmu && ipad1_resume(s)) {
        return;
    }
    gles_host_set_debug(s->gles_debug);
    gles_host_reset();
    guest_pkg_reset(&s->pkg);
    ipod_agent_reset(s->agent);

    if (s->bootrom_path) {
        cpu_set_pc(cs, 0);
        return;
    }

    /*
     * iboot=: a decrypted iBoot image, entered at its link address the way
     * LLB hands off (r0-r3 = 0, privileged ARM, MMU off). iBoot rebuilds its
     * own MMU, stacks and BSS, so nothing else needs staging.
     */
    if (s->iboot_path) {
        if (!g_file_get_contents(s->iboot_path, &data, &size, &gerr)) {
            error_report("ipad1: cannot read iBoot '%s': %s",
                         s->iboot_path, gerr->message);
            exit(1);
        }
        address_space_write(&address_space_memory, IPAD1_IBOOT_BASE,
                            MEMTXATTRS_UNSPECIFIED, data, size);
        cpu_set_pc(cs, IPAD1_IBOOT_BASE);
        return;
    }

    if (!g_file_get_contents(s->kboot_path, &data, &size, &gerr)) {
        error_report("ipad1: cannot read kboot bundle '%s': %s",
                     s->kboot_path, gerr->message);
        exit(1);
    }
    if (size < KBOOT_TRAILER_LEN ||
        memcmp(data + size - KBOOT_TRAILER_LEN, KBOOT_MAGIC, 8) != 0) {
        error_report("ipad1: '%s' is not a K48KBOOT bundle", s->kboot_path);
        exit(1);
    }
    trailer = (const uint8_t *)data + size - KBOOT_TRAILER_LEN;
    load_pa = ldl_le_p(trailer + 8);
    entry_pa = ldl_le_p(trailer + 12);
    bootargs_pa = ldl_le_p(trailer + 16);
    image_len = ldl_le_p(trailer + 20);

    if (image_len > size - KBOOT_TRAILER_LEN ||
        load_pa < S5L8930_DRAM_BASE ||
        (uint64_t)load_pa + image_len > S5L8930_DRAM_BASE + s->board->dram_size) {
        error_report("ipad1: kboot bundle does not fit in DRAM "
                     "(load 0x%x len 0x%x)", load_pa, image_len);
        exit(1);
    }
    if (s->quiet_boot && !ios_boot_args_quiet((uint8_t *)data, image_len,
                                             load_pa, bootargs_pa)) {
        error_report("quiet-boot: invalid ARM32 boot command line");
        exit(1);
    }
    /*
     * No modem behind spi2 unless one is attached: the baseband node stays in
     * the DT (the cell stream turns it on with baseband=on) but matches nothing,
     * as on a Wi-Fi iPad, so AppleBaseband never waits on a silent radio.
     */
    if (!s->baseband) {
        a4_dt_unmatch((uint8_t *)data, image_len, load_pa, bootargs_pa, "baseband");
    } else if (s->bb_modem) {
        /* lockdownd compares the DT's IMEI with the modem's +CGSN (iBoot fills it on hardware). */
        g_autofree char *imei = object_property_get_str(OBJECT(s->bb_modem), "imei", &error_abort);

        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "baseband", "device-imei", imei, strlen(imei) });
    }
    /*
     * The camera (s5l8930_isp.c) is off by default until it is checked past
     * 4.2.1 and on the iPod touch 4G: unmatched, the board reads as
     * camera-less, as K48 is.
     */
    if (!s->camera) {
        a4_dt_unmatch((uint8_t *)data, image_len, load_pa, bootargs_pa, "isp");
    }
    /*
     * iBoot fills the gyro's and the accelerometer's sensitivity matrices (9
     * words, 16.16) from the unit's syscfg; the IPSW DT reserves them zeroed,
     * AppleAP3GDL refuses a singular one and 6.x's AppleLIS331DLH fails its
     * start without one ("Expected calibration data but didn't find any"),
     * leaving the device with no accelerometer. kboot has no syscfg, so both
     * get a nominal part's identity. Boards without the node walk past.
     */
    {
        static const uint32_t unit_cal[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x10000 };
        uint32_t cal[9];

        for (int i = 0; i < 9; i++) {
            stl_le_p(&cal[i], unit_cal[i]);
        }
        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "gyro", "gyro-sensitivity-calibration", cal, sizeof(cal) });
        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "accelerometer", "accel-sensitivity-calibration", cal, sizeof(cal) });
    }
    /*
     * iBoot fills /product product-id too (6.0 on reserves it zeroed): the
     * device type MobileGestalt's MGIsDeviceOfType compares. Left zero, 7.x
     * CoreMotion places the device on no platform and so gives it no gyro
     * (isGyroAvailable 0), and CoreLocation's orientation detector, which on a
     * gyro device needs one, never starts ("No gyro; not detecting
     * orientation!"): backboardd's device orientation stops following the
     * accelerometer and apps never turn.
     */
    if (s->board->product_id) {
        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "product", "product-id", s->board->product_id, 20 });
    }
    /*
     * The USB keyboard's EHCI, up next to device mode (docs/ipad1/usb-keyboard.md).
     * 4.3-5.1.1 DTs give usb-ehci publish-criteria 0xc: AppleEmbeddedUSBArbitrator's
     * updatePublishedNubs publishes a child whose criteria meet its mask, and the
     * mask has 0x8 while usb-complex has hsic-enabled (which kboot adds), so the
     * EHCI is up from start. 6.0 dropped that bit (0x4: host mode only, as with a
     * Camera Connection Kit) and gave the root port a usb-ehci-port1 node with
     * port-type 2, a dock port left unpowered (PORTSC PP cleared in the middle of
     * the first reset) unless the cable is a host-side one, so 6.x and 7.x never
     * enumerated the keyboard. The 5.x criteria and port-type 0 (the port's other
     * valid type, powered as a built-in port) bring them in line; DTs without the
     * port node or the property walk past.
     */
    {
        static const uint8_t usb_criteria[4] = { 0xc }, usb_port_type[4] = { 0 };

        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "usb-ehci", "publish-criteria", usb_criteria, 4 });
        a4_dt_edit((uint8_t *)data, image_len, load_pa, bootargs_pa,
                   &(A4DTEdit){ "usb-ehci-port1", "port-type", usb_port_type, 4 });
    }
    if (address_space_write(&address_space_memory, load_pa,
                            MEMTXATTRS_UNSPECIFIED, data, image_len) != MEMTX_OK) {
        error_report("ipad1: cannot stage kboot bundle at 0x%x", load_pa);
        exit(1);
    }
    for (gsize off = image_len; off + KBOOT_SEGMENT_LEN <= size - KBOOT_TRAILER_LEN;) {
        const uint8_t *seg = (const uint8_t *)data + off;
        uint32_t pa = ldl_le_p(seg + 8), len = ldl_le_p(seg + 12);
        bool zero = ldl_le_p(seg + 16) & 1;

        off += KBOOT_SEGMENT_LEN + (zero ? 0 : len);
        if (memcmp(seg, "K48SEG\0\0", 8) != 0 || off > size - KBOOT_TRAILER_LEN) {
            error_report("ipad1: malformed segment in kboot bundle");
            exit(1);
        }
        if (zero) {
            address_space_set(&address_space_memory, pa, 0, len, MEMTXATTRS_UNSPECIFIED);
        } else {
            address_space_write(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                                seg + KBOOT_SEGMENT_LEN, len);
        }
    }

    /* cpu_reset leaves us in SVC mode, IRQ/FIQ masked, MMU and caches off. */
    s->cpu->env.regs[0] = bootargs_pa;
    cpu_set_pc(cs, entry_pa);
}

/*
 * Whether the guest turned its portrait UI a quarter into the panel. UIKit
 * decides from the panel's shape: +[UIApplication
 * _startWindowServerIfNecessary] swaps the display's bounds and rotates by
 * pi/2 only when it is wider than tall (K48's 1024x768, not the iPhone 4 /
 * iPod touch 4 640x960); a square or taller panel= gets the UI as scanned.
 * Set at init from the board (touch_landscape) or the panel= override.
 */
static bool ipad1_ui_turned = true;

/*
 * Host touch (panel coordinates, 0..0x7fff) -> digitizer slot 0..n, which
 * wants 0..1 with y from the bottom (see set_finger()). The digitizer is
 * portrait-native: it reports in the guest UI's portrait frame. On a turned
 * panel (found by trying all eight axis maps against slide-to-unlock):
 * digitizer x = 1 - panel y, y-from-bottom = 1 - panel x. On an unturned one
 * the panel is that frame: x = panel x, y-from-bottom = 1 - panel y.
 */
static void ipad1_map_touch(int x, int y, float *fx, float *fy)
{
    if (!ipad1_ui_turned) {
        *fx = x / 32768.0f;
        *fy = 1.0f - y / 32768.0f;
        return;
    }
    *fx = 1.0f - y / 32768.0f;
    *fy = 1.0f - x / 32768.0f;
}

static void ipad1_mouse_event(void *opaque, int x, int y, int z, int buttons)
{
    IPodTouchMultitouchState *mt = opaque;

    ipad1_map_touch(x, y, &mt->touch_x, &mt->touch_y);
    if (buttons && !mt->touch_down) {
        ipod_touch_multitouch_on_touch(mt);
    } else if (!buttons && mt->touch_down) {
        ipod_touch_multitouch_on_release(mt);
    } else if (buttons) {
        ipod_touch_multitouch_on_motion(mt);
    }
}

/*
 * Multi-touch from the host: QEMU's "mtt" events (QMP input-send-event), same
 * two-phase protocol as the iPod panel (ipod_touch_lcd_mtt_event): DATA
 * latches a slot's abs X/Y in panel coordinates, BEGIN/UPDATE/END commit it.
 */
static void ipad1_mtt_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    IPad1MachineState *s = IPAD1_MACHINE(qdev_get_machine());
    InputMultiTouchEvent *mtt = evt->u.mtt.data;
    int slot = mtt->slot;
    float fx, fy;

    if (slot < 0 || slot >= MT_MAX_FINGERS) {
        return;
    }
    switch (mtt->type) {
    case INPUT_MULTI_TOUCH_TYPE_DATA:
        if (mtt->axis == INPUT_AXIS_X) {
            s->mtt_x[slot] = mtt->value;
        } else {
            s->mtt_y[slot] = mtt->value;
        }
        s->mtt_seen[slot] = true;
        return;
    case INPUT_MULTI_TOUCH_TYPE_BEGIN:
    case INPUT_MULTI_TOUCH_TYPE_UPDATE:
    case INPUT_MULTI_TOUCH_TYPE_END:
    case INPUT_MULTI_TOUCH_TYPE_CANCEL:
        if (!s->mtt_seen[slot]) {
            return;
        }
        ipad1_map_touch(s->mtt_x[slot], s->mtt_y[slot], &fx, &fy);
        bool down = mtt->type == INPUT_MULTI_TOUCH_TYPE_BEGIN ||
                    mtt->type == INPUT_MULTI_TOUCH_TYPE_UPDATE;
        ipod_touch_multitouch_set_finger(s->mt, slot, fx, fy, down);
        if (!down) {
            s->mtt_seen[slot] = false;
        }
        return;
    default:
        return;
    }
}

static const QemuInputHandler ipad1_mtt_handler = {
    .name  = "iPad Multitouch",
    .mask  = INPUT_EVENT_MASK_MTT,
    .event = ipad1_mtt_event,
};

/* GPIO pin level for the awake path; Home/Hold also go to the PMU, which
 * is the wake source once the kernel has put the AP to sleep. */
static void ipad1_set_button(IPad1MachineState *s, int pin, bool down)
{
    qemu_set_irq(qdev_get_gpio_in(s->gpio, S5L8930_GPIO_PIN(pin)), !down);
    if (pin == S5L8930_GPIO_BTN_HOLD || pin == S5L8930_GPIO_BTN_MENU) {
        s5l8930_d1815_button(s->pmu, pin == S5L8930_GPIO_BTN_HOLD, down);
    }
}

/*
 * QMP system_powerdown -> the user's power-off gesture, as on the iPod machine
 * (ipod_touch_powerdown_req): the one clean shutdown path unmounts the
 * volumes, closes the FTL and ends in the PMU standby write, where QEMU exits.
 * Home first (wakes the panel, or quits a foreground app), hold the hold
 * button until SpringBoard raises "slide to power off", then drag its knob
 * along its track. All on QEMU_CLOCK_VIRTUAL, since
 * SpringBoard's hold threshold is guest time. One sequence at a time; the
 * phase goes back to idle afterwards so a repeat request works.
 */
enum { PWROFF_IDLE, PWROFF_HOME, PWROFF_WAKE, PWROFF_HOLD, PWROFF_SETTLE, PWROFF_DRAG,
       PWROFF_REST, PWROFF_WATCH };
#define PWROFF_WATCH_MS     25000   /* from the request: warn if still running */

static int pwroff_watch_ms(IPad1MachineState *s)
{
    return s->board->pwroff_watch_ms ? s->board->pwroff_watch_ms : PWROFF_WATCH_MS;
}
#define PWROFF_DRAG_STEPS   24

static void ipad1_pwroff_arm(IPad1MachineState *s, int ms)
{
    timer_mod(s->pwroff_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)ms * SCALE_MS);
}

static void ipad1_pwroff_touch(IPad1MachineState *s, int px, int py, bool down)
{
    ipad1_mouse_event(s->mt, px * 32767 / (s->board->width - 1),
                      py * 32767 / (s->board->height - 1), 0, down);
}

static void ipad1_pwroff_tick(void *opaque)
{
    IPad1MachineState *s = opaque;
    int o = s->pwroff_orient, d;
    const A4PowerKnob *knob = &s->board->pwroff_knob[o];

    switch (s->pwroff_phase) {
    case PWROFF_HOME:
        ipad1_set_button(s, S5L8930_GPIO_BTN_MENU, false);
        s->pwroff_phase = PWROFF_WAKE;
        ipad1_pwroff_arm(s, 2000);          /* panel on / app gone */
        break;
    case PWROFF_WAKE:
        ipad1_set_button(s, S5L8930_GPIO_BTN_HOLD, true);
        s->pwroff_phase = PWROFF_HOLD;
        ipad1_pwroff_arm(s, 3500);          /* > SpringBoard's hold threshold */
        break;
    case PWROFF_HOLD:
        ipad1_set_button(s, S5L8930_GPIO_BTN_HOLD, false);
        s->pwroff_phase = PWROFF_SETTLE;
        ipad1_pwroff_arm(s, 1500);          /* the sheet slides in */
        break;
    case PWROFF_SETTLE:
        ipad1_pwroff_touch(s, knob->x, knob->y, true);
        s->pwroff_phase = PWROFF_DRAG;
        s->pwroff_step = 0;
        ipad1_pwroff_arm(s, 80);
        break;
    case PWROFF_DRAG:
        d = s->board->pwroff_drag_len * ++s->pwroff_step / PWROFF_DRAG_STEPS;
        ipad1_pwroff_touch(s, knob->x + knob->dx * d, knob->y + knob->dy * d, true);
        if (s->pwroff_step == PWROFF_DRAG_STEPS) {
            s->pwroff_phase = PWROFF_REST;
        }
        ipad1_pwroff_arm(s, s->pwroff_phase == PWROFF_REST ? 300 : 80);
        break;
    case PWROFF_REST:
        /* Lift at rest: iOS 6 reads a release while moving as a flick back. */
        d = s->board->pwroff_drag_len;
        ipad1_pwroff_touch(s, knob->x + knob->dx * d, knob->y + knob->dy * d, false);
        /* Now the guest halts: QEMU exits on the PMU standby write. */
        s->pwroff_phase = PWROFF_WATCH;
        ipad1_pwroff_arm(s, pwroff_watch_ms(s) - 7600 - 80 * PWROFF_DRAG_STEPS);
        break;
    case PWROFF_WATCH:
        /* Still here: the gesture missed or the guest is stuck. Say so, and
         * accept another request; the caller decides whether to hard-stop.
         * A halt with the cable attached leaves QEMU running in the
         * bootloader's power-off simulation: that one did halt. */
        if (!s5l8930_d1815_guest_shutdown_confirmed()) {
            warn_report("ipad1: system_powerdown: the guest has not halted %d s "
                        "after the request", pwroff_watch_ms(s) / 1000);
        }
        s->pwroff_phase = PWROFF_IDLE;
        break;
    }
}

static void ipad1_powerdown_req(Notifier *n, void *opaque)
{
    IPad1MachineState *s = IPAD1_MACHINE(qdev_get_machine());
    static uint64_t sequence;

    if (s->pwroff_phase != PWROFF_IDLE && s->pwroff_phase != PWROFF_WATCH) {
        return;
    }
    /* Prepared guests expose the existing launchd reboot2(RB_HALT) RPC.
     * Completion still comes from the PMU, never from the RPC reply. Keep
     * the hardware gesture below for older guests without a live agent. */
    if (!strcmp(ipod_agent_status(s->agent,
                                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME)), "alive")) {
        g_autofree char *request = g_strdup_printf("qemu-powerdown-%" PRIu64 " halt\n",
                                                  ++sequence);
        if (!ipod_agent_submit(s->agent, request)) {
            /* Watched as the gesture is: a guest that hasn't halted in pwroff_watch_ms is reported. */
            timer_del(s->pwroff_timer);
            s->pwroff_phase = PWROFF_WATCH;
            ipad1_pwroff_arm(s, pwroff_watch_ms(s));
            return;
        }
    }
    /*
     * The sheet follows the interface orientation, which follows the
     * accelerometer: aim for it there instead of turning the device upright
     * (that visibly flipped the UI to portrait on quit).
     * ponytail: the last accel-orientation set; face up/down (5/6), 0, or a
     * pitch/roll attitude fall back to portrait. Track the UI's own
     * orientation if an app pins one that disagrees with the device.
     */
    s->pwroff_orient = 1;
    if (s->accel && s->accel->orientation >= 1 && s->accel->orientation <= 4) {
        s->pwroff_orient = s->accel->orientation;
    }
    ipad1_set_button(s, S5L8930_GPIO_BTN_MENU, true);
    s->pwroff_phase = PWROFF_HOME;
    ipad1_pwroff_arm(s, 300);
}

static Notifier ipad1_powerdown_notifier = { .notify = ipad1_powerdown_req };

/*
 * Buttons are GPIO port 0 pins 0-4, active low, idle high in the GPIO model.
 * Same host chords as the iPod machine: Cmd+L hold/power, Cmd+Shift+H
 * home/menu, Cmd+- volume down, Cmd+= volume up. A key that pressed a
 * button always releases it, even if Cmd went up first.
 */
static void ipad1_kbd_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    IPad1MachineState *s = IPAD1_MACHINE(qdev_get_machine());
    int q = qemu_input_key_value_to_qcode(evt->u.key.data->key);
    bool down = evt->u.key.data->down;
    int pin = -1;

    switch (q) {
    case Q_KEY_CODE_META_L:
    case Q_KEY_CODE_META_R:
        s->kbd_cmd = down;
        return;
    case Q_KEY_CODE_SHIFT:
    case Q_KEY_CODE_SHIFT_R:
        s->kbd_shift = down;
        return;
    default:
        break;
    }
    if (q < 0 || q >= Q_KEY_CODE__MAX) {
        return;
    }
    if (!down && s->kbd_btn_held[q]) {
        pin = s->kbd_btn_held[q] - 1;
    } else if (down && s->kbd_cmd) {
        switch (q) {
        case Q_KEY_CODE_L:     pin = S5L8930_GPIO_BTN_HOLD; break;
        case Q_KEY_CODE_H:     if (s->kbd_shift) pin = S5L8930_GPIO_BTN_MENU; break;
        case Q_KEY_CODE_MINUS: pin = S5L8930_GPIO_BTN_VOLDOWN; break;
        case Q_KEY_CODE_EQUAL: pin = S5L8930_GPIO_BTN_VOLUP; break;
        default: break;
        }
    }
    if (pin < 0) {
        return;
    }
    s->kbd_btn_held[q] = down ? pin + 1 : 0;
    ipad1_set_button(s, pin, down);
}

/* The app bridge's buttons (contrib/ios-app), on the same pins as the chords. */
void ipad1_press_button(IPodTouchButton button, bool down)
{
    static const int pins[] = {
        [IPOD_TOUCH_BUTTON_HOME] = S5L8930_GPIO_BTN_MENU,
        [IPOD_TOUCH_BUTTON_POWER] = S5L8930_GPIO_BTN_HOLD,
        [IPOD_TOUCH_BUTTON_VOLUP] = S5L8930_GPIO_BTN_VOLUP,
        [IPOD_TOUCH_BUTTON_VOLDOWN] = S5L8930_GPIO_BTN_VOLDOWN,
    };
    IPad1MachineState *s = (IPad1MachineState *)
        object_dynamic_cast(OBJECT(qdev_get_machine()), TYPE_IPAD1_MACHINE);

    if (!s || (unsigned)button >= ARRAY_SIZE(pins)) {
        return;
    }
    ipad1_set_button(s, pins[button], down);
}

static const QemuInputHandler ipad1_kbd_handler = {
    .name  = "iPad Buttons",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = ipad1_kbd_event,
};

static void ipad1_battery_update(IPad1MachineState *s);

/* An I2C controller and the board's slaves on it, wired by type. */
static void ipad1_i2c_create(IPad1MachineState *s, int n)
{
    Object *machine = OBJECT(s);
    DeviceState *ctl = qdev_new(TYPE_S5L8930_I2C);
    SysBusDevice *sbd = SYS_BUS_DEVICE(ctl);
    I2CBus *bus;

    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_I2C_BASE(n));
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_I2C(n)));
    bus = I2C_BUS(qdev_get_child_bus(ctl, "i2c"));

    for (const A4I2CDevice *d = s->board->i2c; d->type; d++) {
        I2CSlave *slave;
        DeviceState *dev;

        if (d->bus != n) {
            continue;
        }
        slave = i2c_slave_new(d->type, d->addr);
        if (object_dynamic_cast(OBJECT(slave), TYPE_S5L8930_TSL2581)) {
            object_property_add_child(OBJECT(s), "lightsensor", OBJECT(slave));   /* qom-set its lux */
        }
        dev = DEVICE(slave);
        if (!strcmp(d->type, TYPE_LIS302DL)) {
            /*
             * AppleLIS331DLH (7B500 c0895000-c0895c00) probes WHO_AM_I without
             * checking the value, writes CTRL_REG1-4 and INT1_CFG/THS/DURATION,
             * and reads OUT_X/Y/Z as 16-bit bursts (sub-address | 0x80); the
             * iPod LIS302DL model does all of that once told the part's
             * WHO_AM_I. The DT interrupt pins (0x24/0x26, 0x25) are not
             * driven: nothing before userland waits on them.
             */
            qdev_prop_set_uint8(dev, "whoami", 0x32);
            qdev_prop_set_string(dev, "dt-orientation", s->board->accel_dt);
            qdev_prop_set_bit(dev, "flip-z", s->board->accel_flip_z);
        }
        if (!strcmp(d->type, TYPE_S5L8930_AK8973)) {
            qdev_prop_set_uint8(dev, "orientation", s->board->compass_orientation);
        }
        if (!strcmp(d->type, TYPE_S5L8930_L3G4200D)) {
            qdev_prop_set_string(dev, "dt-orientation", s->board->gyro_dt);
            if (s->accel) {
                /* the gyro sees each attitude change as a turn (created after the accelerometer) */
                s->accel->motion = true;
            }
        }
        if (!strcmp(d->type, TYPE_S5L8930_D1815)) {
            /* the PMU's clock and the agent's time sync agree on a pinned date */
            qdev_prop_set_uint64(dev, "rtc-epoch", s->rtc_epoch);
            ipod_agent_set_clock_offset(s->agent, s->rtc_epoch ? (int64_t)s->rtc_epoch - ipod_agent_rtc_now() : 0);
        }
        i2c_slave_realize_and_unref(slave, bus, &error_fatal);
        if (d->irq2_pin) {
            qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in(s->gpio, d->irq_pin));
            qdev_connect_gpio_out(dev, 1, qdev_get_gpio_in(s->gpio, d->irq2_pin));
        } else if (d->irq_pin) {
            qdev_connect_gpio_out(dev, 0,
                                  qemu_irq_invert(qdev_get_gpio_in(s->gpio, d->irq_pin)));
        }

        if (!strcmp(d->type, TYPE_S5L8930_D1815)) {
            s->pmu = dev;
            s5l8930_d1815_set_usb_host(dev, s->usb_cable);   /* the cable's far end is a host */
            if (s->kboot_path && !s->bootrom_path && !s->iboot_path) {
                qdev_connect_gpio_out_named(dev, "ap-power", 0,
                                            qemu_allocate_irq(ipad1_ap_power, s, 0));
            }
        } else if (object_dynamic_cast(OBJECT(dev), TYPE_CS42L58)) {   /* or the CS42L59 */
            s->codec = dev;
        } else if (!strcmp(d->type, TYPE_S5L8930_LTC4099)) {
            s->ltc = dev;
            s5l8930_ltc4099_set_usb(dev, s->usb_cable);
        } else if (!strcmp(d->type, TYPE_S5L8930_L3G4200D) && s->accel) {
            s5l8930_l3g_set_accel(dev, s->accel);
        } else if (object_dynamic_cast(OBJECT(dev), TYPE_S5L8930_AK8973)) {
            /* qom-set /machine compass-heading N (degrees); the AK8975 is one too */
            s->compass = dev;
            object_property_add_alias(machine, "compass-heading", OBJECT(dev), "heading");
        } else if (!strcmp(d->type, TYPE_LIS302DL)) {
            s->accel = LIS302DL(dev);
            lis302dl_apply_orientation(s->accel, 1);   /* init ran before the mount was set */
            if (s->compass) {
                s5l8930_ak8973_set_accel(s->compass, s->accel);
            }
            /* Same names as the iPod machine: UIDeviceOrientation 0-6, e.g.
             * qom-set path=/machine property=accel-orientation value=3; raw
             * counts; a shake. accel-pitch/-roll/-pose are machine properties. */
            object_property_add_alias(machine, "accel-orientation", OBJECT(dev), "orientation");
            object_property_set_description(machine, "accel-orientation",
                "UIDeviceOrientation 1-6 (1 portrait, 2 upside down, 3 landscape left = Home right, 4 landscape right = Home left)");
            object_property_add_alias(machine, "accel-x", OBJECT(dev), "x");
            object_property_add_alias(machine, "accel-y", OBJECT(dev), "y");
            object_property_add_alias(machine, "accel-z", OBJECT(dev), "z");
            object_property_add_alias(machine, "accel-shake", OBJECT(dev), "shake");
        }
    }
}

static void ipad1_init(MachineState *machine)
{
    IPad1MachineState *s = IPAD1_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    Object *cpuobj;
    DeviceState *dev, *iop;
    SysBusDevice *sbd;
    int i;

    s->board = IPAD1_MACHINE_GET_CLASS(s)->board;
    if (g_strcmp0(getenv("IT_CAMERA"), "1") == 0) {   /* camera=on for a session the app starts (no camera= yet) */
        s->camera = true;
    }
    if (!!s->kboot_path + !!s->iboot_path + !!s->bootrom_path != 1) {
        error_report("ipad1: specify exactly one of iboot=, bootrom=, or kboot=");
        exit(1);
    }

    cpuobj = object_new(machine->cpu_type);
    s->cpu = ARM_CPU(cpuobj);
    object_property_set_link(cpuobj, "memory", OBJECT(sysmem), &error_abort);
    object_property_set_bool(cpuobj, "has_el3", false, NULL);
    object_property_set_bool(cpuobj, "has_el2", false, NULL);
    object_property_set_bool(cpuobj, "realized", true, &error_fatal);
    define_arm_cp_regs(s->cpu, ipad1_cp_reginfo);
    object_unref(cpuobj);

    memory_region_init_ram(&s->dram, NULL, "ipad1.dram", s->board->dram_size,
                           &error_fatal);
    memory_region_add_subregion(sysmem, S5L8930_DRAM_BASE, &s->dram);
    /*
     * iBoot is linked at 0x5ff00000 and puts its framebuffer at 0x5f700000,
     * i.e. DRAM seen through a second window 256 MiB up. Not yet confirmed on
     * hardware (an iBEC read of 0x4ff00000 hung), but iBoot needs it.
     */
    memory_region_init_alias(&s->dram_hi, NULL, "ipad1.dram-hi", &s->dram, 0,
                             s->board->dram_size);
    memory_region_add_subregion(sysmem, S5L8930_DRAM_BASE + s->board->dram_size,
                                &s->dram_hi);
    memory_region_init_ram(&s->sram, NULL, "ipad1.sram", S5L8930_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, S5L8930_SRAM_BASE, &s->sram);

    /*
     * Everything in the peripheral window that has no model yet. Real devices
     * added below sit on top of this at higher priority.
     */
    create_unimplemented_device("s5l8930.periph", 0x80000000, 0x40000000);

    if (s->bootrom_path) {
        g_autofree char *rom = NULL;
        gsize size;
        g_autoptr(GError) error = NULL;

        if (!g_file_get_contents(s->bootrom_path, &rom, &size, &error)) {
            error_report("ipad1: cannot read SecureROM: %s", error->message);
            exit(1);
        }
        if (size != 0x10000) {
            error_report("ipad1: A4 SecureROM must be exactly 65536 bytes");
            exit(1);
        }
        memory_region_init_rom(&s->bootrom, NULL, "ipad1.bootrom",
                               size, &error_fatal);
        memcpy(memory_region_get_ram_ptr(&s->bootrom), rom, size);
        memory_region_add_subregion(sysmem, 0, &s->bootrom);
        memory_region_init_alias(&s->bootrom_alias, NULL,
                                 "ipad1.bootrom-alias", &s->bootrom, 0, size);
        memory_region_add_subregion(sysmem, 0xbf000000, &s->bootrom_alias);
    } else {
        /*
         * Past the boot ROM, PA 0 is DRAM's first page. The 6.x and 7.x kernels
         * (xnu-2107, xnu-2423) link at 0x80001000 and leave that page out. In early
         * init they ml_io_map PA 0 (ml_vtophys of gPhysBase, which no longer has a
         * V=P mapping) and copy the reset and exception vectors there for a core
         * reset to land on. Without a page here the copy took an external abort
         * ("sleh_abort at interrupt context", N90 10B329/11D257).
         * ponytail: one page, aliased; the real remap's size is unmeasured.
         */
        memory_region_init_alias(&s->dram_lo, NULL, "ipad1.dram-lo", &s->dram, 0, 0x1000);
        memory_region_add_subregion(sysmem, 0, &s->dram_lo);
    }

    /*
     * ChipID fuses as a real K48AP reads them (docs/ipad1/hw1-probes.log):
     * chip/revision words, then the unit's die-id. The die-id is per unit, so
     * it comes from the die-id machine property ("0xWORD2:0xWORD3", runners
     * take it from identity.json); zeros otherwise.
     */
    {
        uint32_t chipid[] = { s->board->chipid[0], s->board->chipid[1], 0, 0 };

        if (s->development_fuses) {
            /* Engineering security policy: development GID/certificates,
             * no per-device ECID personalization requirement. The ROM still
             * verifies the certificate and image signatures itself. */
            chipid[0] &= ~((1u << 0) | (1u << 7));
        }

        if (s->die_id && sscanf(s->die_id, "%" SCNx32 ":%" SCNx32,
                                &chipid[2], &chipid[3]) != 2) {
            error_report("ipad1: die-id must be \"0xWORD2:0xWORD3\", got \"%s\"",
                         s->die_id);
            exit(1);
        }
        memory_region_init_rom(&s->chipid, NULL, "ipad1.chipid", 0x1000,
                               &error_fatal);
        memcpy(memory_region_get_ram_ptr(&s->chipid), chipid, sizeof(chipid));
        memory_region_add_subregion(sysmem, S5L8930_CHIPID_BASE, &s->chipid);
    }

    /* The kernel maps the cpu-debug-interface but never writes it at boot. */
    memory_region_init_ram(&s->cpu_debug, NULL, "ipad1.cpu-debug", 0x1000,
                           &error_fatal);
    memory_region_add_subregion(sysmem, S5L8930_CPU_DEBUG_BASE, &s->cpu_debug);

    /*
     * Four PL192s, daisy-chained VIC3 -> VIC2 -> VIC1 -> VIC0 -> CPU. The kernel
     * reads VIC0's VECTADDR and expects the chained vectors to come through it.
     */
    s->vic[0] = pl192_manual_init((char *)"vic0",
                                  qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_IRQ),
                                  qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_FIQ),
                                  NULL);
    memory_region_add_subregion(sysmem, S5L8930_VIC_BASE(0),
                                &PL192(s->vic[0])->iomem);
    for (i = 1; i < S5L8930_VIC_COUNT; i++) {
        g_autofree char *name = g_strdup_printf("vic%d", i);
        s->vic[i] = pl192_manual_init(name, NULL);
        memory_region_add_subregion(sysmem, S5L8930_VIC_BASE(i),
                                    &PL192(s->vic[i])->iomem);
        PL192(s->vic[i])->daisy = PL192(s->vic[i - 1]);
    }
    if (s->iop_core) {
        s->iopcore = qdev_new("s5l8930.iop-core");
        object_property_set_link(OBJECT(s->iopcore), "dram", OBJECT(&s->dram), &error_abort);
        object_property_set_link(OBJECT(s->iopcore), "sysmem", OBJECT(sysmem), &error_abort);
        qdev_realize_and_unref(s->iopcore, NULL, &error_fatal);
    }

    sysbus_create_simple("s5l8930.dmc", 0xbf800000, NULL);

    dev = qdev_new(TYPE_S5L8930_PMGR);
    s->pmgr = dev;
    sbd = SYS_BUS_DEVICE(dev);
    /*
     * POWER_ID[31:24] is the boot security epoch LLB writes: the CHIPID fuse
     * field floored at the build's epoch, which iBoot's miu_init demands back
     * ("Epoch Mismatch"). iboot= starts past LLB, so write what the matching
     * LLB would (same floor as its iBoot), read off the image. bootrom= runs
     * LLB, and kboot= no iBoot: both keep the measured byte.
     */
    if (s->iboot_path) {
        g_autofree gchar *img = NULL;
        gsize len = 0;
        uint32_t fuse = (ldl_le_p(memory_region_get_ram_ptr(&s->chipid)) >> 9) & 0x7f;
        uint32_t epoch = 0;

        if (g_file_get_contents(s->iboot_path, &img, &len, NULL)) {
            epoch = it_iboot_find_miu_epoch((const uint8_t *)img, len, fuse);
        }
        if (!epoch || epoch > 0xff) {
            warn_report("ipad1: no security epoch found in iBoot '%s'; "
                        "POWER_ID keeps the measured epoch 1", s->iboot_path);
        } else {
            qdev_prop_set_uint8(dev, "security-epoch", epoch);
        }
    }
    qdev_prop_set_uint8(dev, "board-id", s->board->board_id);
    if (s->board->apll) {
        qdev_prop_set_uint32(dev, "apll", s->board->apll);
        qdev_prop_set_uint32(dev, "mpll", s->board->mpll);
    }
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_PMGR_BASE);
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_TIMER0));
    sysbus_connect_irq(sbd, 1, ipad1_irq(s, S5L8930_IRQ_TIMER1));

    dev = qdev_new(TYPE_S5L8930_GPIO);
    s->gpio = dev;
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_GPIO_BASE);
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_GPIO));
    ipad1_apply_ring_switch(s);

    ipad1_i2c_create(s, 0);
    ipad1_i2c_create(s, 2);

    /*
     * dart1: the IOMMU in front of the ISP, JPEG and video-encoder blocks
     * (DT dart1 mappers); the JPEG and ISP models translate through it. Its
     * driver programs it at every boot (smoke #29) the way it does dart2.
     */
    s->dart1 = sysbus_create_simple(TYPE_S5L8930_DART, S5L8930_DART1_BASE, NULL);

    /* Display pipe, CLCD, DART2, RGBOUT, TV-out; scanout starts at iBoot's FB. */
    dev = qdev_new(TYPE_S5L8930_DISPLAY);
    s->display = dev;
    qdev_prop_set_uint64(dev, "fb-base", 0x4f700000);
    qdev_prop_set_uint16(dev, "width", s->board->width);
    qdev_prop_set_uint16(dev, "height", s->board->height);
    if (s->panel_w) {
        qdev_prop_set_uint32(dev, "panel-width", s->panel_w);
        qdev_prop_set_uint32(dev, "panel-height", s->panel_h);
    }
    ipad1_ui_turned = s->panel_w ? s->panel_w > s->panel_h : s->board->touch_landscape;
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_DISP_PIPE0_BASE);
    sysbus_mmio_map(sbd, 1, S5L8930_CLCD_BASE);
    sysbus_mmio_map(sbd, 2, S5L8930_DART2_BASE);
    sysbus_mmio_map(sbd, 3, S5L8930_RGBOUT_BASE);
    sysbus_mmio_map(sbd, 4, S5L8930_TVOUT_BASE);
    sysbus_mmio_map(sbd, 5, S5L8930_RGBOUT2_BASE);
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_DISP_PIPE0));
    sysbus_connect_irq(sbd, 1, ipad1_irq(s, S5L8930_IRQ_CLCD));
    sysbus_connect_irq(sbd, 2, ipad1_irq(s, S5L8930_IRQ_RGBOUT_PIPE));

    /* MIPI-DSIM: the same Samsung IP as the iPod's; reuse that model. */
    dev = qdev_new(TYPE_IPOD_TOUCH_MIPI_DSI);
    /* kboot= enters the kernel with no iBoot to bring the panel up: start the
     * link the way iBoot's pinot_init leaves it (HS clock running). */
    IPOD_TOUCH_MIPI_DSI(dev)->hs_clock_at_reset = s->kboot_path != NULL;
    qdev_prop_set_uint32(dev, "lanes", s->board->dsi_lanes);
    qdev_prop_set_uint32(dev, "panel-id", s->board->panel_id);
    qdev_prop_set_uint32(dev, "panel-id-len", 4);
    memory_region_add_subregion(sysmem, S5L8930_DSIM_BASE,
                                &IPOD_TOUCH_MIPI_DSI(dev)->iomem);
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);

    /*
     * Wi-Fi: the iPod's Broadcom dongle model, dressed as the unit's BCM4329
     * (the board's CIS strings pick AppleBCMWLAN's personality for it),
     * behind the SDHC and the IOP's SDIO task. Frames go to
     * -netdev ...,id=wifi0. docs/ipad1/wifi.md.
     */
    DeviceState *sdio = NULL;
    {
        BCMSDIOChip bcm4329 = {
            .manfid = 0x02d0, .prodid = 0x4329,
            .chipid = 0x00034329,                   /* rev 3 = B1 (c07a61d2) */
            .sdiod_base = 0x18011000,               /* where initDongle polls */
            .vers1 = { "", "", "s=B1", s->board->wifi_board },
            .no_common_funce = true,
            .fw_version = s->board->wifi_fw_version,
        };
        BCMSDIOChip chip = bcm4329;
        IPodTouchSDIOState *card = IPOD_TOUCH_SDIO(qdev_new(TYPE_IPOD_TOUCH_SDIO));


        memcpy(chip.mac, s->wifi_mac_explicit ? s->wifi_mac : s->board->wifi_mac,
               sizeof(chip.mac));
        ipod_touch_sdio_set_chip(card, &chip);
        /* qom-set /machine wifi-bssid aa:bb:..: a new access point for
         * locationd, which caches a position per BSSID (location.md). */
        object_property_add_alias(OBJECT(machine), "wifi-bssid", OBJECT(card), "bssid");
        if (s->wifi_country) {
            object_property_set_str(OBJECT(card), "country", s->wifi_country, &error_fatal);
        }
        card->card_present = true;
        sysbus_realize_and_unref(SYS_BUS_DEVICE(card), &error_fatal);
        /* The soldered combo chip exists even with host networking disabled.
         * wifi controls the optional bridge, not the board's physical card. */
        if (s->wifi && !qemu_find_netdev("wifi0")) {
            /* Wi-Fi is the iPad's network: with no backend given, NAT it, off
             * the Mac's LAN (lan=off) so macOS never asks for Local Network. */
            QemuOpts *o = qemu_opts_parse_noisily(qemu_find_opts("netdev"),
                                                  "type=user,id=wifi0,lan=off", false);
            Error *err = NULL;
            if (o) {
                netdev_add(o, &err);
            }
            if (err) {
                warn_reportf_err(err, "Wi-Fi has no network: ");
            }
        }
        if (s->wifi) {
            ipod_touch_sdio_setup_net(card);
        }

        sdio = qdev_new(TYPE_S5L8930_SDIO);
        object_property_set_link(OBJECT(sdio), "card", OBJECT(card), &error_fatal);
        sbd = SYS_BUS_DEVICE(sdio);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, S5L8930_SDIO_BASE);
        sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_SDIO));
        sysbus_connect_irq(SYS_BUS_DEVICE(card), 0, qdev_get_gpio_in(sdio, 0));
    }

    /*
     * IOP: high-level emulation of the second core. No IRQ line: like the real
     * firmware, the model raises the AP by writing VIC0's SOFTINT register.
     */
    dev = qdev_new(TYPE_S5L8930_IOP);
    iop = dev;
    if (sdio) {
        object_property_set_link(OBJECT(dev), "sdio", OBJECT(sdio), &error_fatal);
    }
    if (s->nand_path) {
        qdev_prop_set_string(dev, "nand", s->nand_path);
    }
    if (s->nand_overlay_path) {
        qdev_prop_set_string(dev, "nand-overlay", s->nand_overlay_path);
    }
    if (s->iopcore) {
        object_property_set_link(OBJECT(dev), "core", OBJECT(s->iopcore), &error_fatal);
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_IOP_BASE);
    if (!s->iopcore) {   /* with the core, real VICs sit at 0xbf300000 */
        sysbus_mmio_map(sbd, 1, S5L8930_IOP_VIC_BASE);
    }

    /* SHA-1 engine; CDMA channel 4 streams the data into its FIFO. */
    dev = qdev_new(TYPE_S5L8930_SHA1);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_SHA1_BASE);

    /*
     * PKE (RSA) at 0x83100000: the same engine and driver shape as the
     * S5L8720's, so the iPod model is reused. Only iBoot uses it (img3
     * signatures); it computes exactly what it is asked.
     */
    dev = qdev_new(TYPE_IPOD_TOUCH_PKE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(sysmem, S5L8930_PKE_BASE,
                                &IPOD_TOUCH_PKE(dev)->iomem);

    /* PWM (hw/arm/s5l8920_pwm.c): the vibrator's channel drives the motor. */
    dev = sysbus_create_simple("s5l8920.pwm", S5L8930_PWM_BASE, NULL);
    if (s->board->vibrator) {
        qdev_connect_gpio_out(dev, s->board->vibrator_pwm, ios_vibrator_line(OBJECT(machine)));
    }
    /*
     * 6.x and 7.x drive the same motor another way: AppleD1815PMUPWM (the DT's pmu/vib-pwm) sets the
     * PMU's PWM (0x6e enable, 0x6f duty) and raises the driver's enable GPIO for each buzz (startPWM /
     * stopPWM). The enable alone runs the motor; the PMU PWM's own enable is not modeled as a gate.
     */
    if (s->board->vibrator_enable) {
        qdev_connect_gpio_out(s->gpio, S5L8930_GPIO_PIN(s->board->vibrator_enable),
                              ios_vibrator_line(OBJECT(machine)));
    }

    /* CDMA + AES filter; one interrupt line per channel. */
    dev = qdev_new(TYPE_S5L8930_CDMA);
    qdev_prop_set_uint64(dev, "dram-size", s->board->dram_size);
    if (s->gid_blobs_path) {
        qdev_prop_set_string(dev, "gid-blobs", s->gid_blobs_path);
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->cdma = dev;
    sysbus_mmio_map(sbd, 0, S5L8930_CDMA_BASE);
    sysbus_mmio_map(sbd, 1, S5L8930_AES_BASE);
    for (i = 1; i < S5L8930_CDMA_CHANNELS; i++) {     /* channel 0's slot is the global block; 0x30 is the VXD's */
        sysbus_connect_irq(sbd, i, ipad1_irq(s, S5L8930_IRQ_CDMA(i)));
    }

    /* H2FMI: iBoot's own NAND path, reading the IOP's page store. */
    {
        DeviceState *cdma = dev;

        dev = qdev_new(TYPE_S5L8930_H2FMI);
        object_property_set_link(OBJECT(dev), "iop", OBJECT(iop), &error_abort);
        object_property_set_link(OBJECT(dev), "cdma", OBJECT(cdma), &error_abort);
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        for (i = 0; i < 2; i++) {
            sysbus_mmio_map(sbd, i, S5L8930_H2FMI_BASE + i * 0x100000);
            sysbus_connect_irq(sbd, i, ipad1_irq(s, S5L8930_IRQ_FMI(i)));
        }
    }
    /*
     * USB device mode: the same Synopsys DWC OTG core and PHY register layout
     * as the S5L8720 (gap-kernel-platform-mmio.md §6), so both iPod models are
     * reused unchanged. The host bridge (usbmuxd-qemu) is dialed from
     * usb-tcp-addr, or IT_USB_TCP=host:port when that is unset. Without a
     * host the guest would never be configured, the power source would see
     * < 500 mA and let the device deep-sleep a few minutes after SpringBoard,
     * so without a bridge the OTG's built-in host enumerates it; either way
     * it behaves like an iPad on a Mac (charging, idle sleep disabled).
     */
    dev = qdev_new(TYPE_IPOD_TOUCH_USB_PHYS);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_USB_PHY_BASE);

    dev = ipod_touch_init_usb_otg(ipad1_irq(s, S5L8930_IRQ_USB_OTG),
                                  s5l8930_usb_hwcfg);
    s->usb_otg = S5L8900USBOTG(dev);
    synopsys_usb_set_tcp_addr(s->usb_otg, s->usb_tcp_addr);
    /* No bridge: a built-in host enumerates and configures the device, which
     * is what keeps an iPad on a Mac charging and out of deep sleep. */
    s->usb_otg->builtin_host = !s->usb_otg->server_host && !getenv("IT_USB_TCP");
    s->usb_otg->host_charge = s->usb_charger;
    s->usb_otg->withhold_charge = !s->usb_charger;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(sysmem, S5L8930_USB_OTG_BASE,
                                &S5L8900USBOTG(dev)->iomem);
    /*
     * USB host, next to device mode: the DT we build gives usb-complex
     * "hsic-enabled", which makes AppleS5L8930XUSBArbitrator publish the host
     * nubs (EHCI, OHCI0) at start and never tear them down on cable changes,
     * so usbmux and a USB keyboard coexist (docs/ipad1/usb-keyboard.md).
     * AppleUSBEHCIARM/AppleUSBOHCIARM are plain EHCI/OHCI; capabilities at +0.
     * Its USB_CTL read-modify-writes (0xbf108000 bit 0 host, bit 2 HSIC)
     * stay in the unimp window. Attach with -device usb-kbd,bus=ehci.0.
     */
    dev = qdev_new(TYPE_EXYNOS4210_EHCI);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_USB_EHCI_BASE);
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_USB_EHCI));

    dev = qdev_new(TYPE_SYSBUS_OHCI);
    qdev_prop_set_uint32(dev, "num-ports", 1);      /* DT rh-ports */
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_USB_OHCI0_BASE);
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_USB_OHCI0));

    /*
     * SPI: the K48 kernel drives these with the same AppleS5L8900X SPI kext
     * as the iPod, so the iPod controller model is reused; the peripheral on
     * each bus is its "peripheral" property.
     */
    dev = ipod_touch_spi_create(S5L8930_SPI_BASE(0), ipad1_irq(s, S5L8930_IRQ_SPI(0)), 0, "nor", false);
    IPOD_TOUCH_SPI(dev)->nor->nor_path = s->nor_path;
    if (s->nor_rw_path && s->nor_rw_path[0]) {
        /* Guest NOR writes (the effaceable region: format, lockers, keybag key)
         * persist to this private copy across boots; base nor= is optional. */
        ipod_touch_nor_spi_open_overlay(IPOD_TOUCH_SPI(dev)->nor, s->nor_rw_path,
                                        &error_fatal);
    }
    /* NOR chip select is GPIO 0x505 (function-spi_cs0), driven by the kernel. */
    qdev_connect_gpio_out(s->gpio, S5L8930_GPIO_PIN(S5L8930_GPIO_NOR_CS),
        qdev_get_gpio_in_named(DEVICE(IPOD_TOUCH_SPI(dev)->nor), SSI_GPIO_CS, 0));

    if (s->board->mt_tx_fifo) {
        dev = qdev_new(TYPE_IPOD_TOUCH_SPI);
        qdev_prop_set_uint8(dev, "index", 1);
        qdev_prop_set_string(dev, "peripheral", "multitouch");
        qdev_prop_set_uint32(dev, "tx-fifo-depth", s->board->mt_tx_fifo);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, S5L8930_SPI_BASE(1));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, ipad1_irq(s, S5L8930_IRQ_SPI(1)));
    } else {
        dev = ipod_touch_spi_create(S5L8930_SPI_BASE(1), ipad1_irq(s, S5L8930_IRQ_SPI(1)), 1, "multitouch", false);
    }
    s->mt = IPOD_TOUCH_SPI(dev)->mt;
    s->mt->profile = s->board->mt_profile;
    /* Zephyr2 ATN -> GPIO 0x15; reset (0x204) and download (0x107) are ignored. */
    qdev_connect_gpio_out_named(DEVICE(s->mt), "atn", 0,
        qdev_get_gpio_in(s->gpio, S5L8930_GPIO_PIN(S5L8930_GPIO_MT_ATN)));
    qemu_add_mouse_event_handler(ipad1_mouse_event, s->mt, 1, "iPad Touchscreen");
    qemu_input_handler_register(s->gpio, &ipad1_kbd_handler);
    qemu_input_handler_register(s->gpio, &ipad1_mtt_handler);

    /*
     * SPI2 is the baseband link. The Wi-Fi iPad has the controller but no
     * baseband, and the real unit's IORegistry still shows
     * AppleS5L8920XBasebandSPIController/BasebandSPIDevice loaded on it, so
     * model exactly that: a controller with nothing on the bus (reads return
     * 0). Its DT interrupt is the SRDY GPIO, not a VIC line, so none is wired.
     */
    if (s->baseband && s->board->bb_ifx) {
        /* The fake modem behind it (hw/misc/ios_baseband*.c). Its DT irq is SRDY. */
        DeviceState *bb = qdev_new(TYPE_IOS_BASEBAND);

        qdev_prop_set_int32(bb, "ifx-version", s->board->bb_ifx);
        qdev_prop_set_int32(bb, "ifx-max-data", s->board->bb_max_data);
        qdev_prop_set_uint64(bb, "rtc-epoch", s->rtc_epoch);    /* SMS timestamps on the pinned date */
        object_property_add_child(OBJECT(s), "baseband-modem", OBJECT(bb));
        s->bb_modem = bb;
        if (s->imei && s->imei[0]) {
            object_property_set_str(OBJECT(bb), "imei", s->imei, &error_fatal);
        }
        qdev_realize_and_unref(bb, NULL, &error_fatal);
        dev = qdev_new(TYPE_IOS_BASEBAND_SPI);
        object_property_set_link(OBJECT(dev), "modem", OBJECT(bb), &error_abort);
        object_property_set_link(OBJECT(dev), "cdma",
            object_resolve_path_type("", TYPE_S5L8930_CDMA, NULL), &error_abort);
        qdev_prop_set_uint32(dev, "base", S5L8930_SPI_BASE(2));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, S5L8930_SPI_BASE(2));
        qdev_connect_gpio_out(s->gpio, S5L8930_GPIO_PIN(s->board->bb_mrdy),
                              qdev_get_gpio_in_named(bb, "mrdy", 0));
        qdev_connect_gpio_out_named(bb, "srdy", 0,
            qdev_get_gpio_in(s->gpio, S5L8930_GPIO_PIN(s->board->bb_srdy)));
        qdev_connect_gpio_out(s->gpio, S5L8930_GPIO_PIN(0x0101),
                              qdev_get_gpio_in_named(bb, "ctl", 0));   /* radio_on */
        qdev_connect_gpio_out(s->gpio, S5L8930_GPIO_PIN(0x0102),
                              qdev_get_gpio_in_named(bb, "ctl", 1));   /* bb_rst */
    } else {
        ipod_touch_spi_create(S5L8930_SPI_BASE(2), NULL, 2, "none", false);
    }

    /*
     * M2 scaler/CSC: the iPod's (same scaler,s5l8720x driver). Absent, its
     * reset (+0x10 |= 1, then poll for bit 0) never completed, and turning
     * on Accessibility > Zoom, which puts the scaler on CA's display path,
     * hung the UI in "M2Scaler waiting for device reset step 2".
     */
    DeviceState *scaler = sysbus_create_simple("ipodtouch.scaler", S5L8930_SCALER_BASE,
                                               ipad1_irq(s, S5L8930_IRQ_SCALER));
    ipod_scaler_set_iommu(scaler, s5l8930_dart2_xlate, s->display, 2);
    /* 7.x's AppleM2ScalerCSC keys its features on (SoC, block version) and gives tiled buffers to no SoC-0 row
     * below 0x40000 but 0x20007 (11D257 setScalerPropertiesAndExtents' table: 0x20002 has none). Every EAGL layer
     * QuartzCore scales is tiled and the A4 runs 7.x, so its block is 0x20007. 4.x-6.x drivers give tiled buffers
     * from 0x20002 and take their other path above 0x20006. ponytail: still unmeasured on a unit, read +0x260
     * off one to confirm. */
    ipod_scaler_set_version(scaler, 0x20007);

    /* VXD, the H.264 decoder (DT vxd: reg 0x85000000, interrupt 0x30). */
    sysbus_create_simple("s5l8920.vxd", 0x85000000, ipad1_irq(s, 0x30));

    /* The JPEG codec (DT jpeg: reg 0x88200000, interrupt 0x73), through dart1 (mapper-jpeg, stream 0). */
    dev = sysbus_create_simple("s5l8920.jpeg", 0x88200000, ipad1_irq(s, 0x73));
    s5l8920_jpeg_set_iommu(dev, ipad1_dart1_xlate, s->dart1);

    /* The H.264 encoder (DT venc: reg 0x88000000, interrupt 0x2e), through dart1 (mapper-venc, streams 2 and 3,
     * which the driver maps alike). */
    dev = qdev_new("s5l8920.venc");
    qdev_prop_set_uint32(dev, "dart-sid", 2);
    s5l8920_venc_set_iommu(dev, ipad1_dart1_xlate, s->dart1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x88000000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, ipad1_irq(s, 0x2e));

    /* The camera ISP (DT isp: reg 0x88300000 and the ISP CPU's 0x88100000, interrupts 8 and 9). */
    if (s->camera) {
        dev = qdev_new(TYPE_S5L8930_ISP);
        s5l8930_isp_set_dart(dev, s->dart1);
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, 0x88300000);
        sysbus_mmio_map(sbd, 1, 0x88100000);
        sysbus_connect_irq(sbd, 0, ipad1_irq(s, 8));
        sysbus_connect_irq(sbd, 1, ipad1_irq(s, 9));
    }

    /* SWI: backlight and DPSM core voltage; only the busy bit matters, and the backlight level is reported. */
    {
        DeviceState *swi = qdev_new("ipodtouch.swi");
        qdev_prop_set_bit(swi, "backlight", true);
        qdev_prop_set_uint8(swi, "iset-command", s->board->swi_iset);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(swi), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(swi), 0, S5L8930_SWI_BASE);
    }

    /*
     * I2S0-2. i2s0 carries the CS42L61 codec's PCM from CDMA channel 0x1a to
     * the host audio backend, and the microphone's to channel 0x1b; i2s1 (voice) and i2s2 (baseband) are register
     * files whose FIFO data is dropped. The CDMA model paces all three.
     * The codec's LRCLK goes to i2s0, which follows it while its own TX
     * config makes it the slave (the iPod touch 4's CS42L59 masters the
     * clock, the iPad's and the iPhone 4's port does: hw/arm/s5l8930_i2s.c).
     */
    for (i = 0; i < 3; i++) {
        dev = qdev_new(TYPE_S5L8930_I2S);
        qdev_prop_set_bit(dev, "audio-out", i == 0);
        qdev_prop_set_bit(dev, "audio-in", i == 0);
        qdev_prop_set_uint8(dev, "port", i);
        if (i == 0 && s->codec) {
            qdev_connect_clock_in(dev, "lrclk", qdev_get_clock_out(s->codec, "lrclk"));
            object_property_set_link(OBJECT(dev), "codec", OBJECT(s->codec), &error_fatal);
        }
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, S5L8930_I2S_BASE(i));
    }

    /*
     * AMC (audio media codec, amc,s5l8920x): the same AppleAMC_r2 kext family
     * the iPod's 3.1.3 drives, one hardware revision up ("AMC 2.1"), loading
     * the same DE programs. Music's MP3/AAC/ALAC go through it (smoke #72:
     * without the decoder an MP3 stays at 0:00); UI sounds and PCM do not.
     * Its buffer aperture is the 256 KiB at 0x84000000 that the machine
     * already backs as SRAM, laid out as AMC 2.1 (AMC_RESULT_OFFSET_21).
     * The third DT window (0x84300000, 0x5000) stays unimplemented.
     */
    dev = qdev_new(TYPE_IPOD_TOUCH_AMC);
    qdev_prop_set_uint64(dev, "buf-base", S5L8930_SRAM_BASE);
    qdev_prop_set_uint32(dev, "dram-base", S5L8930_DRAM_BASE);
    qdev_prop_set_uint32(dev, "dram-size", s->board->dram_size);
    qdev_prop_set_bit(dev, "rev21", true);
#ifdef IT_HAVE_AVCODEC
    qdev_prop_set_uint8(dev, "mode", AMC_MODE_DECODE);
#endif
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, S5L8930_AMC_BASE);
    /* AMC 2.1 attaches its status handler (the one that reads 0xa98/0xb18)
     * to the 8th of its 23 lines: [this+0x108] = 7 (7B500 c06e2e88; AMC 2.0
     * uses its only line), registered at c06ec698. */
    sysbus_connect_irq(sbd, 0, ipad1_irq(s, S5L8930_IRQ_AMC + 7));
    /* Its output port, which CDMA channel 0x17 drains (amc dma-channels). */
    sysbus_mmio_map(sbd, 1, S5L8930_AMC_PORT_BASE);
    IPOD_TOUCH_AMC(dev)->port_kick = ipad1_amc_port_kick;
    IPOD_TOUCH_AMC(dev)->port_sink = ipad1_amc_port_sink;
    IPOD_TOUCH_AMC(dev)->port_opaque = s->cdma;
    s5l8930_cdma_set_source(s->cdma, S5L8930_AMC_PORT_BASE, AMC_PORT_SIZE,
                            ipod_touch_amc_port_avail, dev);

    /*
     * UART0-5, same Samsung UART as the S5L8720, including its interrupt
     * scheme. iBoot sets them all up; the kernel's DT has them too. Creation
     * order (plain ones, gauge, Bluetooth) is the snapshot's.
     */
    for (i = 0; i < 6; i++) {
        if (i == s->board->bt_uart || i == s->board->gauge_uart) {
            continue;
        }
        exynos4210_uart_create(S5L8930_UART_BASE(i), 256, i, serial_hd(i),
                               ipad1_irq(s, S5L8930_IRQ_UART(i)), true);
    }
    /*
     * The bq27545 gas gauge's HDQ line (see s5l8930_hdq.c). A 16-byte
     * FIFO like the silicon: AppleS5L8900XSerial reads the Rx count as
     * UFSTAT[3:0] | full(bit 8) << 4 (c068bafa), so a deeper FIFO's count in
     * [7:0] reads as empty once it passes 15 and the echoes were never read.
     */
    if (s->board->gauge_uart >= 0) {
        i = s->board->gauge_uart;
        s->gauge = qemu_chardev_new(NULL, TYPE_CHARDEV_S5L8930_HDQ, NULL, NULL,
                                    &error_abort);
        s5l8930_hdq_set_capacity(s->gauge, s->board->gauge_mah);
        exynos4210_uart_create(S5L8930_UART_BASE(i), 16, i, s->gauge,
                               ipad1_irq(s, S5L8930_IRQ_UART(i)), true);
    }
    /* The BCM4329's HCI link (bluetooth,n88); nothing answers yet. */
    exynos4210_uart_create(S5L8930_UART_BASE(s->board->bt_uart), 256, s->board->bt_uart,
                           NULL, ipad1_irq(s, S5L8930_IRQ_UART(s->board->bt_uart)), true);
    ipad1_battery_update(s);

    s->pwroff_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ipad1_pwroff_tick, s);
    s->ap_off_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, ipad1_ap_cut, s);
    qemu_register_powerdown_notifier(&ipad1_powerdown_notifier);
    qemu_register_reset(ipad1_cpu_reset, s);
}

/* The BCM4329's CISTPL_FUNCE MAC; the device tree and NOR carry the same
 * address. Unset keeps a locally administered placeholder. */
static char *ipad1_get_wifi_mac(Object *obj, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    const uint8_t *m = s->wifi_mac;

    if (!s->wifi_mac_explicit) {
        return g_strdup("");
    }
    return g_strdup_printf("%02x:%02x:%02x:%02x:%02x:%02x",
                           m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ipad1_set_wifi_mac(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    uint8_t mac[6];

    if (s->cpu) {
        error_setg(errp, "wifi-mac must be set before the machine starts");
        return;
    }
    if (net_parse_macaddr(mac, value) < 0) {
        error_setg(errp, "wifi-mac must be a MAC address");
        return;
    }
    memcpy(s->wifi_mac, mac, sizeof(mac));
    s->wifi_mac_explicit = true;
}

static char *ipad1_get_wifi_country(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->wifi_country ?: "");
}

static void ipad1_set_wifi_country(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->wifi_country);
    s->wifi_country = g_strdup(value);
}

static char *ipad1_get_kboot(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->kboot_path);
}

static void ipad1_set_kboot(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->kboot_path);
    s->kboot_path = g_strdup(value);
}

static char *ipad1_get_panel(Object *obj, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    return s->panel_w ? g_strdup_printf("%ux%u", s->panel_w, s->panel_h) : g_strdup("");
}

/* "panel=WxH": a panel of another size than the board's, given as the
 * pipe scans it (iPad landscape: portrait 768x1280 is panel=1280x768). */
static void ipad1_set_panel(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    unsigned w, h;
    char end;

    if (sscanf(value, "%ux%u%c", &w, &h, &end) != 2 || w < 64 || h < 64 || w > 2047 || h > 2047 || (w & 15)) {
        error_setg(errp, "panel must be WxH (width a multiple of 16, 64..2047)");
        return;
    }
    s->panel_w = w;
    s->panel_h = h;
}

static char *ipad1_get_iboot(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->iboot_path);
}

static void ipad1_set_iboot(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->iboot_path);
    s->iboot_path = g_strdup(value);
}

static char *ipad1_get_bootrom(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->bootrom_path);
}

static void ipad1_set_bootrom(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->bootrom_path);
    s->bootrom_path = g_strdup(value);
}

static char *ipad1_get_gid_blobs(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->gid_blobs_path);
}

static void ipad1_set_gid_blobs(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->gid_blobs_path);
    s->gid_blobs_path = g_strdup(value);
}

static char *ipad1_get_nand(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->nand_path);
}

static void ipad1_set_nand(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->nand_path);
    s->nand_path = g_strdup(value);
}

static char *ipad1_get_nand_overlay(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->nand_overlay_path);
}

static void ipad1_set_nand_overlay(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->nand_overlay_path);
    s->nand_overlay_path = g_strdup(value);
}

static char *ipad1_get_imei(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->imei);
}

static void ipad1_set_imei(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->imei);
    s->imei = g_strdup(value);
}

static char *ipad1_get_die_id(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->die_id);
}

static void ipad1_set_die_id(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->die_id);
    s->die_id = g_strdup(value);
}

static char *ipad1_get_nor(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->nor_path);
}

static void ipad1_set_nor(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->nor_path);
    s->nor_path = g_strdup(value);
}

static char *ipad1_get_nor_rw(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->nor_rw_path);
}

static void ipad1_set_nor_rw(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->nor_rw_path);
    s->nor_rw_path = g_strdup(value);
}

static char *ipad1_get_usb_tcp_addr(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->usb_tcp_addr);
}

static void ipad1_set_usb_tcp_addr(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    g_free(s->usb_tcp_addr);
    s->usb_tcp_addr = g_strdup(value);
}

static bool ipad1_get_usb_cable(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->usb_cable;
}

/* Plug/unplug at any time (qom-set /machine usb-cable off): the charger's
 * usb_det level flips and the PMU raises the cable event that makes the
 * power source and the USB arbitrator re-evaluate. */
static void ipad1_set_usb_cable(Object *obj, bool value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    if (s->usb_cable == value) {
        return;
    }
    s->usb_cable = value;
    if (s->pmu) {
        if (s->ltc) {
            s5l8930_ltc4099_set_usb(s->ltc, value);
        }
        s5l8930_d1815_set_usb_host(s->pmu, value);
        synopsys_usb_set_cable(s->usb_otg, value);
        s5l8930_d1815_usb_cable_event(s->pmu);
    }
    ipad1_battery_update(s);
}

/*
 * --- battery -------------------------------------------------------------
 * What the status bar shows is IOPMPowerSource as configd's AppleHDQGasGauge
 * fills it from the bq27545 over HDQ (s5l8930_hdq.c), polled while running;
 * AppleD1815PMUPowerSource's boot estimate from the PMU battery voltage
 * (ADC mux 4: 3.90 V showed 63%, 3.525 V 2%, hence 3.50 V + 6.35 mV per %)
 * only covers the seconds before the plugin starts. So level and charge
 * state go to all three: gauge, PMU voltage, LTC4099 charge bits.
 *
 * Charging, as on hardware: configured at 500 mA an iPad 1 reads "Not
 * Charging"; it charges once the host grants more with Apple's vendor power
 * request (0x40/0x40, 500 + 1600 mA), as a Mac's high-power port does, and
 * AppleD1815PMUPowerSource logs "usb stack power 2100mA". usb-charger (default
 * on) is that port: on, the built-in host sends the request and a usbmuxd
 * bridge's reaches the guest; off, neither does (a 500 mA port, or a hub that
 * cannot charge), so the iPad stays connected over USB, the status bar says
 * "Not Charging" and the lock screen keeps its wallpaper (SpringBoard shows
 * the battery only for a charge-capable source). The guest reads the grant at
 * enumeration, so a change takes a replug. Charger and gauge follow it.
 */
static bool ipad1_battery_charging(IPad1MachineState *s)
{
    return s->usb_cable && s->usb_charger;
}

static void ipad1_battery_update(IPad1MachineState *s)
{
    if (!s->pmu) {
        return;
    }
    s5l8930_d1815_set_vbat(s->pmu, 3500 + lround(s->battery_level * 6.35));
    if (s->ltc) {
        s5l8930_ltc4099_set_charging(s->ltc, ipad1_battery_charging(s));
    }
    if (s->gauge) {
        s5l8930_hdq_set_battery(s->gauge, lround(s->battery_level), ipad1_battery_charging(s));
    }
}

static bool ipad1_get_usb_charger(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->usb_charger;
}

/* Takes effect for the built-in host at its next enumeration (cable replug). */
static void ipad1_set_usb_charger(Object *obj, bool value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    s->usb_charger = value;
    if (s->usb_otg) {
        s->usb_otg->host_charge = value;
        s->usb_otg->withhold_charge = !value;
    }
    ipad1_battery_update(s);
}

static void ipad1_get_battery_level(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    int64_t value = lround(IPAD1_MACHINE(obj)->battery_level);
    visit_type_int(v, name, &value, errp);
}

static void ipad1_set_battery_level(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    int64_t value;

    if (!visit_type_int(v, name, &value, errp)) {
        return;
    }
    if (value < 0 || value > 100) {
        error_setg(errp, "battery-level must be between 0 and 100");
        return;
    }
    s->battery_level = value;
    ipad1_battery_update(s);
}

static void ipad1_get_battery_drain(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    visit_type_number(v, name, &IPAD1_MACHINE(obj)->battery_drain, errp);
}

static void ipad1_set_battery_drain(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    double value;

    if (!visit_type_number(v, name, &value, errp)) {
        return;
    }
    if (!isfinite(value) || value < 0 || value > 100) {
        error_setg(errp, "battery-drain must be between 0 and 100 percent per minute");
        return;
    }
    s->battery_drain = value;
}


/* --- tilt --------------------------------------------------------------- */

/*
 * The app's attitude (see hw/arm/ipod-attitude.h), in the device's frame;
 * the sensor's flipped mounting is applied by the LIS331 model itself.
 * ponytail: pitch and the flat pose are unverified on the iPad.
 */
static void ipad1_apply_attitude(IPad1MachineState *s)
{
    lis302dl_apply_attitude(s->accel, s->accel_pitch, s->accel_roll, s->accel_flat);
}

static void ipad1_get_accel_angle(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    double value = !strcmp(name, "accel-pitch") ? s->accel_pitch : s->accel_roll;

    visit_type_number(v, name, &value, errp);
}

static void ipad1_set_accel_angle(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    double value;

    if (!visit_type_number(v, name, &value, errp)) {
        return;
    }
    if (!isfinite(value) || value < -180 || value > 180) {
        error_setg(errp, "%s must be finite and between -180 and 180 degrees", name);
        return;
    }
    *(!strcmp(name, "accel-pitch") ? &s->accel_pitch : &s->accel_roll) = value;
    ipad1_apply_attitude(s);
}

static char *ipad1_get_accel_pose(Object *obj, Error **errp)
{
    return g_strdup(IPAD1_MACHINE(obj)->accel_flat ? "flat" : "upright");
}

static void ipad1_set_accel_pose(Object *obj, const char *value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    if (strcmp(value, "flat") && strcmp(value, "upright")) {
        error_setg(errp, "accel-pose must be upright or flat");
        return;
    }
    s->accel_flat = !strcmp(value, "flat");
    ipad1_apply_attitude(s);
}

static bool ipad1_get_development_fuses(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->development_fuses;
}

static void ipad1_set_development_fuses(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->development_fuses = value;
}

static bool ipad1_get_iop_core(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->iop_core;
}

static void ipad1_set_iop_core(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->iop_core = value;
}

static bool ipad1_get_baseband(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->baseband;
}

static void ipad1_set_baseband(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->baseband = value;
}

static bool ipad1_get_camera(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->camera;
}

static void ipad1_set_camera(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->camera = value;
}

static bool ipad1_get_ring_switch(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->ring_silent;
}

static void ipad1_set_ring_switch(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->ring_silent = value;
    ipad1_apply_ring_switch(IPAD1_MACHINE(obj));
}

static bool ipad1_get_wifi(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->wifi;
}

static void ipad1_set_wifi(Object *obj, bool value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);
    if (s->cpu) {
        error_setg(errp, "wifi must be set before the machine starts");
        return;
    }
    s->wifi = value;
}

static bool ipad1_get_gles_debug(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->gles_debug;
}

static void ipad1_set_gles_debug(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->gles_debug = value;
    gles_host_set_debug(value);
}

/* A cable-attached halt restarts into iBoot's charging loop instead of
 * terminating QEMU. Expose the same guest PMU evidence used by the native app. */
static bool ipad1_get_guest_shutdown_confirmed(Object *obj, Error **errp)
{
    return s5l8930_d1815_guest_shutdown_confirmed();
}

static char *ipad1_get_gles_rejects(Object *obj, Error **errp)
{
    return gles_host_rejects();
}

/* The iPod machine's agent properties (tests drive the agent over QMP with these). */
static void ipad1_set_agent_request(Object *obj, const char *value, Error **errp)
{
    int error = ipod_agent_submit(IPAD1_MACHINE(obj)->agent, value);
    if (error) {
        error_setg(errp, "%s", ipod_agent_submit_error(error));
    }
}

static void ipad1_cancel_agent_request(Object *obj, const char *value, Error **errp)
{
    ipod_agent_cancel(IPAD1_MACHINE(obj)->agent, value);
}

static char *ipad1_get_agent_result(Object *obj, Error **errp)
{
    return ipod_agent_take_result(IPAD1_MACHINE(obj)->agent);
}

static char *ipad1_get_agent_status(Object *obj, Error **errp)
{
    return g_strdup(ipod_agent_status(IPAD1_MACHINE(obj)->agent,
                                      qemu_clock_get_ms(QEMU_CLOCK_REALTIME)));
}

static bool ipad1_get_quiet_boot(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->quiet_boot;
}

static void ipad1_set_quiet_boot(Object *obj, bool value, Error **errp)
{
    IPAD1_MACHINE(obj)->quiet_boot = value;
}

static void ipad1_instance_init(Object *obj)
{
    object_property_add_bool(obj, "quiet-boot", ipad1_get_quiet_boot,
                             ipad1_set_quiet_boot);
    IPAD1_MACHINE(obj)->usb_cable = true;
    IPAD1_MACHINE(obj)->iop_core = true;
    IPAD1_MACHINE(obj)->wifi = true;
    /* -M ...,rtc-epoch=N: the PMU clock starts at N (a beta before its expiry) rather than the host's */
    object_property_add_uint64_ptr(obj, "rtc-epoch", &IPAD1_MACHINE(obj)->rtc_epoch, OBJ_PROP_FLAG_READWRITE);
    guest_pb_init(&IPAD1_MACHINE(obj)->pb, obj, "ipad1");
    guest_pkg_init(&IPAD1_MACHINE(obj)->pkg, obj);
    IPAD1_MACHINE(obj)->agent = ipod_agent_new();
    ipod_agent_publish(IPAD1_MACHINE(obj)->agent);
    object_property_add_str(obj, "agent-request", NULL, ipad1_set_agent_request);
    object_property_add_str(obj, "agent-cancel", NULL, ipad1_cancel_agent_request);
    object_property_add_str(obj, "agent-result", ipad1_get_agent_result, NULL);
    object_property_add_str(obj, "agent-status", ipad1_get_agent_status, NULL);
    object_property_add_bool(obj, "guest-shutdown-confirmed",
                             ipad1_get_guest_shutdown_confirmed, NULL);
    object_property_set_description(obj, "guest-shutdown-confirmed",
        "The guest PMU observed standby or a halt followed by charging restart");
    object_property_add_str(obj, "gles-rejects", ipad1_get_gles_rejects, NULL);
    object_property_set_description(obj, "gles-rejects",
        "Every refusal the GL bridge made so far, one NAME<tab>COUNT per line");
    IPAD1_MACHINE(obj)->battery_level = 80;
    IPAD1_MACHINE(obj)->usb_charger = true;
}

static void ipad1_instance_finalize(Object *obj)
{
    ipod_agent_publish(NULL);
    ipod_agent_free(IPAD1_MACHINE(obj)->agent);
    g_free(IPAD1_MACHINE(obj)->usb_tcp_addr);
    g_free(IPAD1_MACHINE(obj)->kboot_path);
    g_free(IPAD1_MACHINE(obj)->iboot_path);
    g_free(IPAD1_MACHINE(obj)->bootrom_path);
    g_free(IPAD1_MACHINE(obj)->gid_blobs_path);
    g_free(IPAD1_MACHINE(obj)->nand_path);
    g_free(IPAD1_MACHINE(obj)->nand_overlay_path);
    g_free(IPAD1_MACHINE(obj)->nor_path);
    g_free(IPAD1_MACHINE(obj)->nor_rw_path);
    g_free(IPAD1_MACHINE(obj)->die_id);
}

/*
 * Hold and Home as machine properties, for when a usb-kbd owns the host
 * keyboard and the Cmd chords no longer reach ipad1_kbd_event:
 *   qom-set path=/machine property=button-hold value=true   (then false)
 */
static bool ipad1_get_button_hold(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->btn_hold;
}

static void ipad1_set_button_hold(Object *obj, bool value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    s->btn_hold = value;
    ipad1_set_button(s, S5L8930_GPIO_BTN_HOLD, value);
}

static bool ipad1_get_button_home(Object *obj, Error **errp)
{
    return IPAD1_MACHINE(obj)->btn_home;
}

static void ipad1_set_button_home(Object *obj, bool value, Error **errp)
{
    IPad1MachineState *s = IPAD1_MACHINE(obj);

    s->btn_home = value;
    ipad1_set_button(s, S5L8930_GPIO_BTN_MENU, value);
}

static void ipad1_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    IPAD1_MACHINE_CLASS(klass)->board = &a4_k48;
    mc->desc = a4_k48.desc;
    mc->init = ipad1_init;
    mc->reset = ipad1_machine_reset;
    /* The AP plus the IOP core: TCG sizes its contexts from smp, and the board creates
     * both CPUs itself, so 2 costs nothing with iop-core=off. */
    mc->max_cpus = 2;
    mc->default_cpus = 2;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a8");
    mc->minimum_page_bits = 12;   /* the CPUs never map a page under 4K */
    mc->default_ram_size = a4_k48.dram_size;

    object_class_property_add_str(klass, "wifi-mac", ipad1_get_wifi_mac,
                                  ipad1_set_wifi_mac);
    object_class_property_set_description(klass, "wifi-mac",
        "BCM4329 card MAC (unset keeps the board's placeholder)");
    object_class_property_add_str(klass, "wifi-country", ipad1_get_wifi_country,
                                  ipad1_set_wifi_country);
    object_class_property_set_description(klass, "wifi-country",
        "The access point's 802.11d country, two letters (unset: US)");
    object_class_property_add_str(klass, "kboot", ipad1_get_kboot,
                                  ipad1_set_kboot);
    object_class_property_set_description(klass, "kboot",
        "K48KBOOT bundle from firmwarekit (this or iboot required)");
    object_class_property_add_str(klass, "gid-blobs", ipad1_get_gid_blobs,
                                  ipad1_set_gid_blobs);
    object_class_property_set_description(klass, "gid-blobs",
        "Per-IPSW AES-256 KBAG || IV-key records (96 bytes each)");
    object_class_property_add_str(klass, "bootrom", ipad1_get_bootrom,
                                  ipad1_set_bootrom);
    object_class_property_set_description(klass, "bootrom",
        "A4 SecureROM dump (65536 bytes), entered at reset");
    object_class_property_add_str(klass, "panel", ipad1_get_panel, ipad1_set_panel);
    object_class_property_add_str(klass, "iboot", ipad1_get_iboot,
                                  ipad1_set_iboot);
    object_class_property_set_description(klass, "iboot",
        "decrypted iBoot image, entered at 0x5ff00000 instead of kboot");
    object_class_property_add_str(klass, "nand", ipad1_get_nand, ipad1_set_nand);
    object_class_property_set_description(klass, "nand",
        "NAND page-store directory (geometry.json + bus<b>-ce<c>.pages); blank chips if unset");
    object_class_property_add_str(klass, "nand-overlay", ipad1_get_nand_overlay,
                                  ipad1_set_nand_overlay);
    object_class_property_set_description(klass, "nand-overlay",
        "Copy-on-write directory for guest NAND writes; the nand store is then read-only");
    object_class_property_add_str(klass, "imei", ipad1_get_imei, ipad1_set_imei);
    object_class_property_set_description(klass, "imei",
        "the unit's IMEI (FirmwareKit's device.lock.json machine.imei), for the modem (baseband=on) to report");
    object_class_property_add_str(klass, "die-id", ipad1_get_die_id, ipad1_set_die_id);
    object_class_property_set_description(klass, "die-id",
        "the unit's ChipID die-id words 2-3, \"0xWORD2:0xWORD3\" (identity.json); zeros if unset");
    object_class_property_add_str(klass, "nor", ipad1_get_nor, ipad1_set_nor);
    object_class_property_set_description(klass, "nor",
        "1 MiB SPI NOR image (nvram, syscfg); erased flash if unset");
    object_class_property_add_str(klass, "nor-rw", ipad1_get_nor_rw, ipad1_set_nor_rw);
    object_class_property_set_description(klass, "nor-rw",
        "1 MiB private writable NOR copy; guest writes (effaceable) persist here across boots");
    object_class_property_add_str(klass, "usb-tcp-addr", ipad1_get_usb_tcp_addr,
                                  ipad1_set_usb_tcp_addr);
    object_class_property_set_description(klass, "usb-tcp-addr",
        "usbmuxd-qemu host bridge host:port (default port 1235); unset = IT_USB_TCP or no link");
    object_class_property_add_bool(klass, "development-fuses",
                                  ipad1_get_development_fuses,
                                  ipad1_set_development_fuses);
    object_class_property_set_description(klass, "development-fuses",
        "engineering production/ECID fuse policy for unpersonalized IPSW images (default off)");
    object_class_property_add_bool(klass, "iop-core", ipad1_get_iop_core, ipad1_set_iop_core);
    object_class_property_set_description(klass, "iop-core",
        "Run the kernel's EmbeddedIOP firmware on a second core (arm946) (default on); off = the IOP HLE");
    object_class_property_add_bool(klass, "baseband", ipad1_get_baseband, ipad1_set_baseband);
    object_class_property_set_description(klass, "baseband",
        "kboot= on a radio board: leave the DT's baseband node matched (a modem model is attached); "
        "default off unmatches it (compatible \"none\") at every reset");
    object_class_property_add_bool(klass, "camera", ipad1_get_camera, ipad1_set_camera);
    object_class_property_set_description(klass, "camera",
        "kboot= on a camera board: leave the DT's isp node matched (there is no ISP model yet); "
        "default off unmatches it at every reset");
    object_class_property_add_bool(klass, "ring-switch", ipad1_get_ring_switch, ipad1_set_ring_switch);
    object_class_property_set_description(klass, "ring-switch",
        "the side switch (buttons/ringerab): on = silent, off = ring (default); settable at run time");
    object_class_property_add_bool(klass, "wifi", ipad1_get_wifi, ipad1_set_wifi);
    object_class_property_set_description(klass, "wifi",
        "Host bridge for the soldered BCM4329 (default on). Frames go to "
        "-netdev id=wifi0, or to user networking when none is given; off leaves the card present");
    gles_host_class_init(klass);
    object_class_property_add_bool(klass, "gles-debug", ipad1_get_gles_debug, ipad1_set_gles_debug);
    object_class_property_set_description(klass, "gles-debug",
        "Paint what the GL bridge refuses magenta instead of black (default off; tests turn it on)");
    object_class_property_add_bool(klass, "usb-cable", ipad1_get_usb_cable,
                                   ipad1_set_usb_cable);
    object_class_property_set_description(klass, "usb-cable",
        "USB cable present (default on); settable at runtime to plug/unplug");
    /* The iPod machine's names, so the app bridge drives both unchanged. */
    object_class_property_add_bool(klass, "usb-attached", ipad1_get_usb_cable,
                                   ipad1_set_usb_cable);
    object_class_property_add_bool(klass, "usb-charger", ipad1_get_usb_charger,
                                   ipad1_set_usb_charger);
    object_class_property_set_description(klass, "usb-charger",
        "the USB port grants a high-power port's 2.1 A, so the iPad charges (default on); off = 500 mA, \"Not Charging\", USB data still on (takes a replug)");
    object_class_property_add(klass, "battery-level", "int", ipad1_get_battery_level,
                              ipad1_set_battery_level, NULL, NULL);
    object_class_property_add(klass, "battery-drain", "number", ipad1_get_battery_drain,
                              ipad1_set_battery_drain, NULL, NULL);
    object_class_property_add(klass, "accel-pitch", "number", ipad1_get_accel_angle,
                              ipad1_set_accel_angle, NULL, NULL);
    object_class_property_add(klass, "accel-roll", "number", ipad1_get_accel_angle,
                              ipad1_set_accel_angle, NULL, NULL);
    object_class_property_add_str(klass, "accel-pose", ipad1_get_accel_pose,
                                  ipad1_set_accel_pose);
    object_class_property_add_bool(klass, "button-hold", ipad1_get_button_hold,
                                   ipad1_set_button_hold);
    object_class_property_set_description(klass, "button-hold",
        "Hold/power button pressed; set true then false");
    object_class_property_add_bool(klass, "button-home", ipad1_get_button_home,
                                   ipad1_set_button_home);
    object_class_property_set_description(klass, "button-home",
        "Home button pressed; set true then false");
}

/* Another A4 board: ipad1's properties and init, the board's data. */
static void a4_board_class_init(ObjectClass *klass, const void *data)
{
    const A4Board *board = data;

    IPAD1_MACHINE_CLASS(klass)->board = board;
    MACHINE_CLASS(klass)->desc = board->desc;
    MACHINE_CLASS(klass)->default_ram_size = board->dram_size;
}

static const TypeInfo a4_board_types[] = {
    {
        .name = MACHINE_TYPE_NAME("iPod-Touch-4G"),
        .parent = TYPE_IPAD1_MACHINE,
        .class_init = a4_board_class_init,
        .class_data = (void *)&a4_n81,
    },
    {
        .name = MACHINE_TYPE_NAME("iPhone-4"),
        .parent = TYPE_IPAD1_MACHINE,
        .class_init = a4_board_class_init,
        .class_data = (void *)&a4_n90,
    },
};

static const TypeInfo ipad1_machine_info = {
    .name = TYPE_IPAD1_MACHINE,
    .parent = TYPE_MACHINE,
    .interfaces = arm_machine_interfaces,
    .instance_size = sizeof(IPad1MachineState),
    .class_size = sizeof(IPad1MachineClass),
    .instance_init = ipad1_instance_init,
    .instance_finalize = ipad1_instance_finalize,
    .class_init = ipad1_class_init,
};

static void ipad1_machine_types(void)
{
    type_register_static(&ipad1_machine_info);
    for (int i = 0; i < ARRAY_SIZE(a4_board_types); i++) {
        type_register_static(&a4_board_types[i]);
    }
}

type_init(ipad1_machine_types)
