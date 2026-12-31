/*
 * Apple S5L8950 (A6), iPhone 5 N42AP.
 *
 * Bring-up uses the original N42 kernel and device tree. Hardware addresses
 * and interrupt assignments come from that DT; no A4 board substitution.
 * Initial milestone: Swift execution, DRAM, AIC v1 and the native UART6.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/arm/ios-camera.h"
#include "hw/arm/ios-boot-args.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/exynos4210.h"
#include "hw/arm/s5l8930.h"
#include "hw/arm/s5l8950.h"
#include "hw/arm/ipod_touch_buttons.h"
#include "hw/arm/ipod_touch_cs42l58.h"
#include "hw/arm/ipod_touch_lis302dl.h"
#include "hw/arm/ipod_touch_mipi_dsi.h"
#include "hw/arm/ipod_touch_spi.h"
#include "hw/arm/ipod_touch_usb_otg.h"
#include "hw/arm/ipod_touch_usb_phys.h"
#include "hw/i2c/i2c.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "hw/misc/ios_baseband.h"
#include "hw/misc/ios_vibrator.h"
#include "hw/usb/mdm9x15.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/rtc.h"
#include "qemu/cutils.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "hw/arm/guest-services/general.h"
#include "hw/arm/guest-services/gles.h"
#include "hw/arm/guest-package.h"
#include "hw/arm/guest-pasteboard.h"
#include "hw/arm/ipod-agent.h"
#include "qemu/guest-random.h"
#include "target/arm/cpregs.h"
#include "target/arm/arm-powerctl.h"
#include "chardev/char.h"
#include "net/net.h"
#include "net/util.h"
#include "ui/console.h"
#include "ui/input.h"
#include "trace.h"

#define TYPE_S5L8950_MACHINE MACHINE_TYPE_NAME("iPhone-5")
OBJECT_DECLARE_SIMPLE_TYPE(S5L8950State, S5L8950_MACHINE)
#define TYPE_S5L8940_MACHINE MACHINE_TYPE_NAME("iPhone-4S")
#define TYPE_K93_MACHINE MACHINE_TYPE_NAME("iPad-2")
#define TYPE_S5L8945_MACHINE MACHINE_TYPE_NAME("iPad-3")
#define TYPE_S5L8955_MACHINE MACHINE_TYPE_NAME("iPad-4")
#define A6_RAM_BASE 0x80000000ULL
#define A6_IRQS 192

/*
 * What differs between the boards this file makes. The A5 (S5L8940) has the
 * A6's blocks at the same addresses and interrupts, so the iPhone 4S is the
 * iPhone 5's machine but for this table and the parts "a5" chooses: Cortex-A9
 * cores, whose deadline timer is the interrupt controller's rather than the
 * CPU's, and the 4S's own parts around the SoC. Those, and the A5's side of
 * the interrupt controller and the PMGR, follow iPhonEmu's iPhone 4S
 * (github.com/kazin1898/iPhonEmu, docs/n94/hardware.md, same license).
 */
typedef struct S5L8950Board {
    const char *desc, *cpu_type;
    bool a5;
    uint64_t ram_size;
    unsigned width, height;
    uint32_t panel_id;
    const MTSensorProfile *touch;
    unsigned touch_atn;         /* GPIO */
    unsigned touch_spi;
    uint32_t pmu;               /* Dialog's part number, and where it answers on i2c0 */
    uint8_t pmu_address;
    unsigned pmu_irq;           /* GPIO, active low */
    unsigned gpio_ports;
    unsigned console_uart;
    unsigned battery_mah;
    unsigned cdma_channels, cdma_version;
    uint32_t ae2_sram_base, ae2_sram_size;
    uint32_t usb_sram;          /* 64 KiB, the EHCI's; 0: none in the DT */
    unsigned buttons[4];        /* GPIO of Home, Hold, volume up, volume down */
    unsigned wlan_port;         /* EHCI root port, 1-based; 0: on SDIO (a6_init_sdio_wifi) */
    unsigned wlan_ready, wlan_host_ready, modem_ready, modem_host_ready; /* GPIO */
    bool hsic_modem;            /* the MDM9615, on the EHCI beside the Wi-Fi */
    bool edp;                   /* an iPad's panel: no MIPI DSI */
    const char *codec;          /* on the A6's SPI port the touch leaves free */
    const char *accel_dt, *gyro_dt, *compass_dt; /* the DT's orientation rows, its bytes in hex */
    bool accel_ap3dsh;          /* the iPhone 5's, on i2c1, with its gyro on i2c0; else a LIS331DLH and both on i2c2 */
    unsigned gyro_irq[2];       /* GPIO: INT1, INT2 */
    uint8_t gyro_address, als_i2c, als_address, compass_address;
    unsigned speaker_amps;      /* CS35L19s on i2c0, from 0x40 */
    unsigned tristar_irq;       /* GPIO; 0: a 30-pin dock */
    unsigned vibrator_enable;   /* GPIO: the motor driver's enable, the DT's vibrator function-enable; 0: no motor */
    uint32_t scaler_base[2], jpeg_base[2];
    unsigned jpeg_irq[2];       /* 0: none */
    uint32_t jpeg_version;      /* its last byte is the DT's: jpeg hw-type, iOS 7 on */
    uint32_t wlan_ehci;         /* a second EHCI, for the Wi-Fi alone; 0: the first has it */
    unsigned wlan_ehci_irq;
    uint32_t i2s_nco;           /* PMGR: i2s0's NCO word, 64 times its rate (2b1100: 44.1 kHz), i2s1's 16 bytes on */
    const uint8_t *product_id;  /* what iBoot puts in the DT; NULL: left alone */
} S5L8950Board;

/* N42.mtprops supplies C1F57,1 / firmware 0x0264. Sensor geometry below
 * describes the virtual panel; physical N42 electrode geometry is unmeasured.
 * frame_* converts that virtual surface to the coordinates consumed by the
 * original N42 driver. Measured from native UIKit's UITouch location setter
 * on 11A465: raw (1085,1258)->(80,441.5), (4421,1258)->(307.5,441.5),
 * (1335,6406)->(97,0 clipped), and (3804,2703)->(266.5,312), in points.
 * Fit the unclipped samples per axis, then refine against a nine-point grid;
 * the panel is 320 x 568 points. */
static const MTSensorProfile a6_mt_profile = {
    .family_id = 0x57,
    .bcd_version = 0x264,
    .rows = 15,
    .cols = 10,
    .surface_width = 5000,
    .surface_height = 8875,
    .region_desc_len = 1,
    .region_param_len = 1,
    .frame_x0 = -75,
    .frame_width = 4654,
    .frame_y0 = -169,
    .frame_height = 6374,
    /* What 6.x to 9.x work out for this family; 10.x works out a wider screen, 10 points off at its sides. */
    .edges = {-81, -72, 4575, 6295},
    .contact_flags = true,
};

/*
 * The iPhone 4S's N1F56,1 sensor (10B329's N94.mtprops: 56264 bytes of
 * firmware, version 0x0084) under the iPhone 4's 3.5-inch panel, whose
 * surface and frame it takes (iPhonEmu's mt_profile_n94).
 */
static const MTSensorProfile a5_mt_profile = {
    .family_id = 0x56,
    .bcd_version = 0x84,
    .rows = MT_SENSOR_ROWS,
    .cols = MT_SENSOR_COLUMNS,
    .surface_width = MT_SENSOR_SURFACE_WIDTH,
    .surface_height = MT_SENSOR_SURFACE_HEIGHT,
    .region_desc = {MT_SENSOR_REGION_DESC},
    .region_desc_len = 1,
    .region_param = {MT_SENSOR_REGION_PARAM},
    .region_param_len = 1,
    .frame_x0 = -69,
    .frame_width = 4748,
    .frame_y0 = -215,
    .frame_height = 7360,
};

/*
 * The Retina iPads' sensor, the original iPad's (mt_profile_k48) but for
 * frame_y0. iOS places a touch at the fingertip, off the contact's center by
 * the ellipse a frame reports (MultitouchHID, _mthm_ComputeFingerEllipseTipOffset_mm);
 * with the K48's frame that was 12.5 of 1024 points too high. Measured as the
 * K48's: a Safari page marks each touch at its pageX/pageY, sixteen taps, on
 * J1 9B176 and 11D257 and P101 10A407 (x and the scale were right).
 */
static const MTSensorProfile retina_ipad_mt_profile = {
    .family_id = 0x13,
    .rows = 40,
    .cols = 50,
    .bcd_version = 0x146,
    .surface_width = 14745,
    .surface_height = 19660,
    .region_desc = {0x01, 0x01, 0x00, 0x28, 0x01, 0x00, 0x1e, 0x00},
    .region_desc_len = 8,
    .region_param = {0x00, 0x00, 0x09, 0x00, 0x64, 0x02},
    .region_param_len = 6,
    .frame_x0 = -72,
    .frame_width = 14566,
    .frame_y0 = -205,
    .frame_height = 19465,
};

/* Each board's original iBoot copies this product identity, the model's and not the unit's, into the IPSW device
 * tree's reserved slot. MobileGestalt's MGIsDeviceOfType and MGGetProductType use these bytes, separately from
 * hw.model, to select native hardware such as the GPS. Zeroed, iOS 7's VirtualAudio (11D257) takes the board for one
 * it doesn't know, which has no category to record in: no app and no Siri gets the microphone ('nohw'). */
static const uint8_t a6_n42_product_id[20] = {
    0x93, 0xea, 0x0f, 0xa9, 0x8b, 0x3e, 0x08, 0x14, 0xa0, 0x74,
    0xa3, 0x4f, 0xd5, 0x59, 0x84, 0x84, 0x30, 0xe8, 0xa7, 0xca,
};
static const uint8_t a5_n94_product_id[20] = {
    0xc0, 0x79, 0xcf, 0x0f, 0x89, 0x3f, 0xe5, 0x1f, 0x5f, 0xe7,
    0xe1, 0x9c, 0xe5, 0xa2, 0x4f, 0x81, 0xcd, 0x85, 0x4a, 0xeb,
};
static const uint8_t a5_k93_product_id[20] = {
    0x83, 0x26, 0x39, 0x82, 0x0b, 0x5d, 0x5d, 0x92, 0xa6, 0x84,
    0xbd, 0xc1, 0x5a, 0x97, 0x25, 0xc3, 0xe2, 0x9c, 0xc1, 0x3c,
};
static const uint8_t a5_j1_product_id[20] = {
    0x24, 0x29, 0xe6, 0x98, 0x20, 0xaf, 0xff, 0xe9, 0x52, 0x3f,
    0x8c, 0xfc, 0x60, 0x8c, 0x9a, 0x9b, 0x89, 0x2e, 0x20, 0x31,
};
static const uint8_t a6_p101_product_id[20] = {
    0x47, 0x99, 0xd6, 0x14, 0x72, 0x21, 0x7d, 0x4d, 0x8d, 0xb0,
    0xa1, 0x84, 0x64, 0xdc, 0xcd, 0xd9, 0x9c, 0x1c, 0xc9, 0xc8,
};

static const S5L8950Board board_n42 = {
    .desc = "iPhone 5 (N42AP, S5L8950/A6)",
    .cpu_type = ARM_CPU_TYPE_NAME("apple-swift"),
    .ram_size = 1 * GiB,
    .width = 640,
    .height = 1136,
    .panel_id = 0x00a1d13c,
    .touch = &a6_mt_profile,
    .touch_atn = 201,
    .touch_spi = 1,
    .pmu = 0x1972,
    .pmu_address = 0x74,
    .pmu_irq = 6,
    .codec = "cs42l65",
    .speaker_amps = 1,
    .tristar_irq = 31,
    .vibrator_enable = 95,      /* 0xb07 */
    .scaler_base = {0x38300000, 0x38400000},
    .jpeg_base = {0x38200000, 0x38500000},
    .jpeg_irq = {118, 126},
    .jpeg_version = 0x2005d,
    .gpio_ports = 29,
    .console_uart = 6,
    .battery_mah = 1440,
    .cdma_channels = 0x2c,      /* DT max-channel 0x2b, inclusive */
    .cdma_version = 5,
    .ae2_sram_base = 0x40000000,
    .ae2_sram_size = 3 * MiB,
    .buttons = {0, 1, 2, 3},
    .hsic_modem = true,
    .wlan_port = 4,
    .wlan_ready = 57,
    .wlan_host_ready = 54,
    .modem_ready = 211,
    .modem_host_ready = 17,
    .accel_dt = "01000000000100000000ff00",
    .accel_ap3dsh = true,
    .gyro_dt = "ff000000000100000000ff00",
    .gyro_irq = {0xe1, 0x43},
    .gyro_address = 0x6a,
    .i2s_nco = 0x2b4,
    .product_id = a6_n42_product_id,
};

static const S5L8950Board board_n94 = {
    .desc = "iPhone 4S (N94AP, S5L8940/A5)",
    .cpu_type = ARM_CPU_TYPE_NAME("cortex-a9"),
    .a5 = true,
    .ram_size = 512 * MiB,
    .width = 640,
    .height = 960,
    .panel_id = 0x00a1d13c,
    .touch = &a5_mt_profile,
    .touch_atn = 0x15,
    .touch_spi = 1,
    .pmu = 0x1881,
    .pmu_address = 0x74,
    .pmu_irq = 13,
    .accel_dt = "ff00000000ff00000000ff00",
    .gyro_dt = "ff00000000ff000000000100",
    .gyro_irq = {0x21, 0x20},
    .gyro_address = 0x6a,
    .als_i2c = 1,
    .als_address = 0x49,
    .compass_address = 0x0d,
    .compass_dt = "ff000000000100000000ff00",
    .scaler_base = {0x38300000, 0x38400000},
    .jpeg_base = {0x38200000},
    .jpeg_irq = {118},
    .jpeg_version = 0x1000e,
    .gpio_ports = 28,
    .console_uart = 0,
    .battery_mah = 1432,
    .cdma_channels = 0x2d,      /* DT max-channel 0x2c, inclusive */
    .cdma_version = 3,
    .ae2_sram_base = 0x34000000,
    .ae2_sram_size = 0x30000,
    .usb_sram = 0x34030000,
    .buttons = {0, 1, 3, 2},
    .wlan_port = 3,
    .wlan_ready = 31,           /* 0x307 */
    .wlan_host_ready = 47,      /* 0x507 */
    .modem_ready = 17,          /* 0x201 */
    .modem_host_ready = 56,     /* 0x700 */
    .i2s_nco = 0x114,
    .product_id = a5_n94_product_id,
};

/* The Wi-Fi iPad 2: the iPhone 4S's chip and display pipe under an iPad's board. Its Wi-Fi is on SDIO. */
static const S5L8950Board board_k93 = {
    .desc = "iPad 2 (K93AP, S5L8940/A5)",
    .cpu_type = ARM_CPU_TYPE_NAME("cortex-a9"),
    .a5 = true,
    .ram_size = 512 * MiB,
    .width = 1024,
    .height = 768,
    .panel_id = 0x00a1d13c,
    .touch = &retina_ipad_mt_profile,
    .touch_atn = 0x15,
    .touch_spi = 1,
    .pmu = 0x1946,
    .pmu_address = 0x3c,
    .pmu_irq = 13,
    .accel_dt = "00010000ff0000000000ff00",
    .gyro_dt = "ff00000000ff000000000100",
    .gyro_irq = {0x21, 0x11},
    .gyro_address = 0x68,
    .als_i2c = 2,
    .als_address = 0x39,
    .compass_address = 0x0e,
    .compass_dt = "00010000ff00000000000100",
    .scaler_base = {0x38300000, 0x38400000},
    .jpeg_base = {0x38200000},
    .jpeg_irq = {118},
    .jpeg_version = 0x1000e,
    .gpio_ports = 28,
    .console_uart = 0,
    .battery_mah = 6930,
    .cdma_channels = 0x2d,
    .cdma_version = 3,
    .ae2_sram_base = 0x34000000,
    .ae2_sram_size = 0x30000,
    .usb_sram = 0x34030000,
    .buttons = {0, 1, 57, 59},
    .i2s_nco = 0x114,
    .product_id = a5_k93_product_id,
};

/* The Wi-Fi iPads (3rd and 4th generation): J1AP is the A5's kind of board, P101AP the A6's. */
static const S5L8950Board board_j1 = {
    .desc = "iPad 3 (J1AP, S5L8945/A5X)",
    .cpu_type = ARM_CPU_TYPE_NAME("cortex-a9"),
    .a5 = true,
    .ram_size = 1 * GiB,
    .width = 2048,
    .height = 1536,
    .edp = true,
    .touch = &retina_ipad_mt_profile,
    .touch_atn = 57,
    .touch_spi = 1,
    .pmu = 0x1974,
    .pmu_address = 0x3c,
    .pmu_irq = 40,
    .accel_dt = "0100000000ff000000000100",
    .gyro_dt = "00ff0000ff0000000000ff00",
    .gyro_irq = {0x45, 0x35},
    .gyro_address = 0x68,
    .als_i2c = 2,
    .als_address = 0x39,
    .compass_address = 0x0e,
    .compass_dt = "00010000ff00000000000100",
    .scaler_base = {0x38400000, 0x38500000},
    .jpeg_base = {0x38200000, 0x38300000},
    .jpeg_irq = {118, 166},
    .jpeg_version = 0x2005d,
    .gpio_ports = 29,
    .console_uart = 0,
    .battery_mah = 11560,
    .cdma_channels = 0x2d,
    .cdma_version = 3,
    .ae2_sram_base = 0x34000000,
    .ae2_sram_size = 0x30000,
    .buttons = {36, 37, 56, 50},
    .wlan_port = 2,
    .wlan_ehci = 0x36c00000,
    .wlan_ehci_irq = 162,
    .wlan_ready = 66,           /* 0x802 */
    .wlan_host_ready = 70,      /* 0x806 */
    .i2s_nco = 0x134,
    .product_id = a5_j1_product_id,
};

static const S5L8950Board board_p101 = {
    .desc = "iPad 4 (P101AP, S5L8955/A6X)",
    .cpu_type = ARM_CPU_TYPE_NAME("apple-swift"),
    .ram_size = 1 * GiB,
    .width = 2048,
    .height = 1536,
    .edp = true,
    .touch = &retina_ipad_mt_profile,
    .touch_atn = 203,
    .touch_spi = 3,
    .pmu = 0x2018,
    .pmu_address = 0x3c,
    .pmu_irq = 195,
    .accel_dt = "0100000000ff000000000100",
    .gyro_dt = "00ff0000ff0000000000ff00",
    .gyro_irq = {0xc1, 0x81},
    .gyro_address = 0x68,
    .als_i2c = 2,
    .als_address = 0x39,
    .compass_address = 0x0e,
    .compass_dt = "00010000ff00000000000100",
    .codec = "cs42l81",
    .speaker_amps = 2,
    .tristar_irq = 39,
    .scaler_base = {0x38300000, 0x38400000},
    .jpeg_base = {0x38200000, 0x38500000},
    .jpeg_irq = {118, 126},
    .jpeg_version = 0x2005d,
    .gpio_ports = 29,
    .console_uart = 6,
    .battery_mah = 11560,
    .cdma_channels = 0x2c,
    .cdma_version = 5,
    .ae2_sram_base = 0x34000000,
    .ae2_sram_size = 0x30000,
    .buttons = {0, 1, 3, 12},
    .wlan_port = 2,
    .wlan_ready = 196,          /* 0x1804 */
    .wlan_host_ready = 11,      /* 0x103 */
    .i2s_nco = 0x2b4,      /* the A6's; not seen in use, its codec is i2s0's clock */
    .product_id = a6_p101_product_id,
};

static void a6_mouse_event(void *opaque, int x, int y, int z, int buttons)
{
    IPodTouchMultitouchState *mt = opaque;
    float px = x / 32768.0f, py = 1.0f - y / 32768.0f;
    mt->touch_x = mt->host_turned ? py : px;
    mt->touch_y = mt->host_turned ? 1.0f - px : py;
    if (buttons && !mt->touch_down) {
        ipod_touch_multitouch_on_touch(mt);
    } else if (!buttons && mt->touch_down) {
        ipod_touch_multitouch_on_release(mt);
    } else if (buttons) {
        ipod_touch_multitouch_on_motion(mt);
    }
}

struct S5L8950State {
    MachineState parent_obj;
    const S5L8950Board *board;
    QEMUTimer *ap_timer[2];     /* the A5's: the AIC counts the AP's deadline */
    int64_t ap_deadline[2];
    ARMCPU *cpu[2];
    ARMCPU *iop_cpu;
    MemoryRegion iop_mem, iop_dram, iop_phys_dram, iop_periph, iop_fw, iop_ctrl,
        iop_private;
    bool iop_fw_mapped;
    uint32_t iop_regs[0x1000 / 4];
    uint32_t local_timer[2][3];
    QEMUTimer *iop_timer;
    int64_t iop_timer_deadline;
    uint32_t iop_timer_control, iop_timer_reload, iop_timer_status;
    uint32_t iop_other_mask;
    uint32_t nand_dll_control;
    MemoryRegion ram, low_ram, sram, peripheral, aic;
    MemoryRegion ae2_sram, usb_sram;
    unsigned ae2_accesses;
    unsigned ae2_unimplemented_accesses;
    unsigned audio_accesses;
    uint64_t rtc_epoch;     /* "rtc-epoch": the PMU clock at power-on (Unix seconds), 0 = the host's */
    ARMCPU *ae2_cpu;
    MemoryRegion ae2_mem, ae2_low_ram, ae2_dram, ae2_cached_dram;
    MemoryRegion ae2_peripheral, ae2_high_sram, ae2_unimplemented, ae2_control;
    MemoryRegion ae2_work_sram;
    MemoryRegion display_dma_fifo;
    bool ae2_fw_mapped;
    MemoryRegion ae2_irq_control;
    uint32_t ae2_pending, ae2_irq_enable, ae2_fiq_enable;
    uint32_t ae2_host_pending;
    bool ae2_wfi_seen;
    QEMUTimer *ae2_wfi_timer;
    uint32_t ae2_regs[0x2000 / 4];
    DeviceState *gpio;
    DeviceState *pmu;
    QEMUTimer *ap_off_timer;
    bool resume_boot;
    bool button_down[IPOD_TOUCH_BUTTON_VOLDOWN + 1];
    char *kboot, *nand, *restore_image;
    char *usb_tcp_addr; /* the host USB bridge (usbmuxd-qemu); unset: the built-in host */
    int restore_fd;
    uint64_t restore_size;
    bool ppn;
    bool wifi;                  /* the iPad 2's: "wifi", "wifi-mac" */
    MACAddr wifi_mac;
    bool camera;
    bool quiet_boot; /* omit -v in the RAM boot handoff */
    bool baseband;
    DeviceState *baseband_usb;
    USBBus *hsic_bus;
    Chardev *gauge;
    uint32_t level[6], software[6], mask[6], destination[A6_IRQS];
    /* destination's bits 0-2 (AP CPU 0, AP CPU 1, the IOP) per word of sources */
    uint32_t routed[3][6];
    uint32_t global_config, ipi[2], ipi_mask[2];
    uint32_t pmgr[0x7000 / 4];
    uint64_t pmgr_transition_done;
    bool pmgr_transition_pending;
    A6I2C *i2c[3];
    unsigned unimplemented, unimplemented_iop;
    GuestPackage pkg;
    GuestPasteboard pb;
    IPodAgent *agent;
    uint64_t powerdown_sequence;
};

/* Native N42 DT handshake: HOST_READY GPIO2.1 /6.6, DEVICE_READY GPIO26.3
 * /7.1, EHCI ports2/4. An attached HSIC peer acknowledges host readiness;
 * an absent peer cannot assert DEVICE_READY. Wire both handshake levels
 * by default, as required by the older native HSIC state machine. */
static void a6_hsic_ready(void *opaque, int link, int level)
{
    S5L8950State *s = opaque;
    if (!link && s->baseband_usb) {
        qemu_set_irq(qdev_get_gpio_in_named(s->baseband_usb, "host-ready", 0),
                     level);
        return;
    }
    char wlan[2] = {(char)('0' + s->board->wlan_port), 0};
    const char *path = link ? wlan : "2";
    bool attached = false;
    USBPort *port;
    if (s->hsic_bus) {
        QTAILQ_FOREACH(port, &s->hsic_bus->used, next)
        {
            if (!strcmp(port->path, path) && port->dev) {
                if (link && object_dynamic_cast(OBJECT(port->dev), "usb-bcm-hsic")) {
                    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(port->dev), "host-ready", 0), level);
                }
                attached = port->dev->attached;
                break;
            }
        }
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, link ? s->board->wlan_ready
                                             : s->board->modem_ready), level && attached);
}

/* N42 PMU GPIO10 is the active-low BCM4334 module reset. A powered,
 * attached peer may announce readiness after reset release before the AP
 * raises HOST_READY; subsequent host-ready transitions use the usual path. */
static void a6_wlan_reset(void *opaque, int pin, int level)
{
    S5L8950State *s = opaque;
    bool ready = false;
    USBPort *port;

    if (s->hsic_bus) {
        QTAILQ_FOREACH(port, &s->hsic_bus->used, next)
        {
            if (port->dev &&
                object_dynamic_cast(OBJECT(port->dev), "usb-bcm-hsic")) {
                qemu_set_irq(
                    qdev_get_gpio_in_named(DEVICE(port->dev), "reset", 0),
                    !level);
                ready = level && port->dev->attached;
                break;
            }
        }
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, s->board->wlan_ready), ready);
}

/* The existing qemu-ios guest-services ABI, shared with the other machines.
 * Graphics uses the common host executor and request validation. The optional
 * factory-imaging transport supplies one read-only stream only when explicitly
 * configured; its writes use the guest's native block/FTL drivers. */
static void a6_qemu_call(CPUARMState *env, const ARMCPRegInfo *ri,
                         uint64_t value)
{
    S5L8950State *s = S5L8950_MACHINE(qdev_get_machine());
    CPUState *cpu = env_cpu(env);
    qemu_call_t q;
    if (qemu_call_rw(cpu, value, &q, false))
        return;
    if (qemu_call_refused(s->agent, env, &q)) {
        qemu_call_rw(cpu, value, &q, true);
        return;
    }
    q.retval = -1;
    q.error = QC_ERR_ENOSYS;
    if (q.call_number == QC_GLES || q.call_number == QC_GLES_PING) {
        q.retval = q.call_number == QC_GLES ? qc_handle_gles(cpu, &q.args.gles)
                                            : QC_GLES_PING_MAGIC;
        q.error = 0;
    } else if ((q.call_number >= QC_AG_HELLO &&
                q.call_number <= QC_AG_HOSTTIME) ||
               (q.call_number >= QC_UI_POLL &&
                q.call_number <= QC_AG_UI_ROUTE)) {
        uint64_t candidate = 0;
        if (q.call_number == QC_AG_HELLO || q.call_number == QC_AG_UI_ROUTE) {
            qemu_guest_getrandom_nofail(&candidate, sizeof(candidate));
        }
        q.retval = ipod_agent_call(
            s->agent, q.call_number, q.args.ag.token,
            q.args.ag.buffer_guest_ptr, q.args.ag.offset, q.args.ag.length,
            qemu_clock_get_ms(QEMU_CLOCK_REALTIME), candidate,
            qemu_call_space(env), guest_copy, cpu);
        q.error = q.retval < 0 ? EINVAL : 0;
    } else {
        int32_t err = 0;
        if (guest_pb_call(&s->pb, cpu, &q, &err) ||
            guest_pkg_call(&s->pkg, cpu, &q, &err)) {
            q.error = err;
        }
    }
    if (s->restore_image && s->restore_fd >= 0 && q.call_number == 0x500) {
        uint32_t n = q.args.ag.length;
        uint64_t off = q.args.ag.token;
        if (n && n <= 65536 && off <= s->restore_size &&
            n <= s->restore_size - off) {
            g_autofree uint8_t *buffer = g_malloc(n);
#ifdef _WIN32
            ssize_t count = _lseeki64(s->restore_fd, (int64_t)off, SEEK_SET) >= 0
                ? read(s->restore_fd, buffer, n) : -1;
#else
            ssize_t count = pread(s->restore_fd, buffer, n, off);
#endif
            if (count >= 0 && !guest_copy(cpu, q.args.ag.buffer_guest_ptr,
                                          buffer, count, true)) {
                q.retval = count;
                q.error = 0;
            } else
                q.error = 5;
        } else
            q.error = 22;
    }
    qemu_call_rw(cpu, value, &q, true);
}

static const ARMCPRegInfo a6_guest_cpregs[] = {
    {.name = "QEMU_CALL",
     .cp = 15,
     .opc1 = 3,
     .crn = 15,
     .crm = 15,
     .opc2 = 0,
     .access = PL0_RW,
     .state = ARM_CP_STATE_AA32,
     .type = ARM_CP_IO | ARM_CP_NO_RAW | ARM_CP_RAISES_EXC,
     .readfn = qemu_call_status,
     .writefn = a6_qemu_call},
};

static hwaddr a6_scaler_xlate(void *opaque, uint32_t va, unsigned sid)
{
    return s5l8930_dart_dev_xlate(opaque, sid, va);
}

static hwaddr a6_jpeg_xlate(void *opaque, unsigned sid, uint32_t va)
{
    return s5l8930_dart_dev_xlate(opaque, sid, va);
}

static void a6_set_destination(S5L8950State *s, int irq, uint32_t value)
{
    s->destination[irq] = value;
    for (int target = 0; target < 3; target++) {
        if (value & (1u << target)) {
            s->routed[target][irq / 32] |= 1u << (irq & 31);
        } else {
            s->routed[target][irq / 32] &= ~(1u << (irq & 31));
        }
    }
}

/*
 * Drive @cpu's IRQ line only when @level differs from what the CPU holds:
 * every raise, even of a line already up, is a cpu_interrupt that sends the
 * CPU out of its chained TBs to look at it, and this runs on every AIC access
 * and every source's edge. The CPU's own interrupt_request is the reference,
 * so a CPU reset (which clears it) gets the line again on the next update.
 */
static void a6_irq_drive(ARMCPU *cpu, bool level)
{
    bool held = qatomic_read(&CPU(cpu)->interrupt_request) & CPU_INTERRUPT_HARD;

    if (level != held) {
        qemu_set_irq(qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ), level);
    }
}

static void a6_irq_update(S5L8950State *s)
{
    uint32_t pending[3] = {0};

    for (int w = 0; w < 6; w++) {
        uint32_t active = (s->level[w] | s->software[w]) & ~s->mask[w];

        for (int target = 0; target < 3; target++) {
            pending[target] |= active & s->routed[target][w];
        }
    }
    if (s->iop_cpu) {
        a6_irq_drive(s->iop_cpu, pending[2] || ((s->iop_timer_status & 1) &&
                                                !(s->iop_other_mask & 2)));
    }
    for (int cpu = 0; cpu < 2; cpu++) {
        a6_irq_drive(s->cpu[cpu], pending[cpu] ||
                     (s->ipi[cpu] & ~s->ipi_mask[cpu]) != 0);
    }
}

/*
 * The AIC's counter, the A5's timers and the A6's generic timer share one 24 MHz clock, so these convert as
 * gt_ns_to_ticks and gt_ticks_to_ns do: exactly. In whole nanoseconds a tick (41) the guest's time ran 1.6% fast, ahead
 * of what real time paces: iOS 6 to 10's audio read the microphone's ring before the samples were in it.
 */
#define A6_COUNTER_HZ 24000000

static uint64_t a6_ticks(uint64_t ns)
{
    return muldiv64(ns, A6_COUNTER_HZ, NANOSECONDS_PER_SECOND);
}

static uint64_t a6_ticks_ns(uint64_t ticks)
{
    return muldiv64_round_up(ticks, NANOSECONDS_PER_SECOND, A6_COUNTER_HZ);
}

/*
 * The A5's per-CPU deadline timer, 0x2010 to 0x2018 of the AIC: bit 0 of the
 * control enables it, writing the count starts it, and at zero it sets status
 * bit 0, a FIQ, until that is written back. The kernel acknowledges some FIQs
 * without a new count, so it counts again from the last one, though not from
 * less than a millisecond: a deadline a few ticks off would come back at once,
 * for ever. The FIQ waits for the bits AppleInterruptController sets in the
 * global configuration when it starts; one before it has a handler is lost,
 * and with it the clock.
 */
static void a5_ap_timer_update(S5L8950State *s, int cpu)
{
    qemu_set_irq(qdev_get_gpio_in(DEVICE(s->cpu[cpu]), ARM_CPU_FIQ),
                 (s->local_timer[cpu][2] & 1) && (s->global_config & 0x70));
}

static void a5_ap_timer_start(S5L8950State *s, int cpu, uint32_t count)
{
    if (!(s->local_timer[cpu][0] & 1)) {
        timer_del(s->ap_timer[cpu]);
        return;
    }
    s->ap_deadline[cpu] =
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
        MAX(a6_ticks_ns(count), 1);
    timer_mod(s->ap_timer[cpu], s->ap_deadline[cpu]);
}

static void a5_ap_timer_expired(S5L8950State *s, int cpu)
{
    s->local_timer[cpu][2] |= 1;
    if (s->local_timer[cpu][1]) {
        a5_ap_timer_start(s, cpu, MAX(s->local_timer[cpu][1], 24000));
    }
    a5_ap_timer_update(s, cpu);
}

static void a5_ap_timer0_expired(void *opaque)
{
    a5_ap_timer_expired(opaque, 0);
}

static void a5_ap_timer1_expired(void *opaque)
{
    a5_ap_timer_expired(opaque, 1);
}

static void a5_ap_timer_write(S5L8950State *s, int cpu, unsigned reg,
                              uint32_t value)
{
    if (reg == 2) {
        s->local_timer[cpu][2] &= ~value;
    } else {
        /* only a new count, or the timer going on or off, starts it over */
        bool start = reg == 1 || ((s->local_timer[cpu][0] ^ value) & 1);

        s->local_timer[cpu][reg] = value;
        if (start) {
            a5_ap_timer_start(s, cpu, s->local_timer[cpu][1]);
        }
    }
    a5_ap_timer_update(s, cpu);
}

/* Original N42 IOP 247c programs a relative countdown at 2014 in the
 * same 24 MHz domain as the AIC counter (251c/2540). 2010 bit0 enables it,
 * 2018 bit0 is W1C, and other-interrupt mask bit1 gates event 70001.
 * The storage worker uses this timer for timed sleeps after reset. */
static void a6_iop_timer_expired(void *opaque)
{
    S5L8950State *s = opaque;
    s->iop_timer_status |= 1;
    trace_a6_iop_timer_log(s->iop_timer_control, s->iop_timer_reload,
                           s->iop_timer_status, s->iop_other_mask);
    a6_irq_update(s);
}

static void a6_iop_timer_schedule(S5L8950State *s)
{
    timer_del(s->iop_timer);
    if ((s->iop_timer_control & 1) && !(s->iop_timer_status & 1)) {
        uint64_t ns = a6_ticks_ns(s->iop_timer_reload);
        s->iop_timer_deadline =
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MAX(ns, 1);
        timer_mod(s->iop_timer, s->iop_timer_deadline);
    }
    a6_irq_update(s);
}

static bool a6_iop_timer_write(S5L8950State *s, hwaddr offset, uint32_t value)
{
    switch (offset) {
    case 0x2010:
        s->iop_timer_control = value;
        break;
    case 0x2014:
        s->iop_timer_reload = value;
        break;
    case 0x2018:
        s->iop_timer_status &= ~(value & 1);
        break;
    case 0x201c:
        s->iop_other_mask |= value;
        a6_irq_update(s);
        return true;
    case 0x2020:
        s->iop_other_mask &= ~value;
        a6_irq_update(s);
        return true;
    default:
        return false;
    }
    trace_a6_iop_timer_log(s->iop_timer_control, s->iop_timer_reload,
                           s->iop_timer_status, s->iop_other_mask);
    a6_iop_timer_schedule(s);
    return true;
}

static uint32_t a6_iop_timer_ack(S5L8950State *s)
{
    if ((s->iop_timer_status & 1) && !(s->iop_other_mask & 2)) {
        s->iop_other_mask |= 2;
        a6_irq_update(s);
        return 0x70001;
    }
    return 0;
}

static int a6_aic_cpu(S5L8950State *s, hwaddr *offset)
{
    if (*offset >= 0x5000 && *offset < 0x5100) {
        int cpu = (*offset - 0x5000) / 0x80;
        *offset = 0x2000 + ((*offset - 0x5000) % 0x80);
        return cpu;
    }
    return current_cpu == CPU(s->cpu[1]) ? 1 : 0;
}

static void a6_irq(void *opaque, int irq, int level)
{
    S5L8950State *s = opaque;
    uint32_t bit = 1u << (irq & 31);
    if (level)
        s->level[irq / 32] |= bit;
    else
        s->level[irq / 32] &= ~bit;
    a6_irq_update(s);
}

/* AIC v1's interrupt acknowledgement masks the selected source. A subsequent
 * MASK_CLR write rearms it; level sources remain pending until deasserted. */
static uint64_t a6_aic_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8950State *s = opaque;
    if (s->iop_cpu && current_cpu == CPU(s->iop_cpu)) {
        if (offset == 0x2000)
            return 2;
        if (offset == 0x2010)
            return s->iop_timer_control;
        if (offset == 0x2014) {
            int64_t ns =
                s->iop_timer_deadline - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            return (s->iop_timer_control & 1) && ns > 0
                       ? a6_ticks(ns)
                       : 0;
        }
        if (offset == 0x2018)
            return s->iop_timer_status;
        if (offset == 0x201c || offset == 0x2020)
            return s->iop_other_mask;
        if (offset == 0x2004) {
            for (int irq = 0; irq < A6_IRQS; irq++) {
                uint32_t bit = 1u << (irq & 31);
                if ((s->destination[irq] & 4) &&
                    ((s->level[irq / 32] | s->software[irq / 32]) &
                     ~s->mask[irq / 32] & bit)) {
                    if (irq == 3) {
                        trace_a6_iop_doorbell_log(
                            true, 0x2004, irq, s->software[0], s->mask[0],
                            s->level[0], s->destination[3]);
                    }
                    s->mask[irq / 32] |= bit;
                    a6_irq_update(s);
                    return 0x10000 | irq;
                }
            }
            return a6_iop_timer_ack(s);
        }
    }
    int cpu = a6_aic_cpu(s, &offset);
    if (offset == 0x20 || offset == 0x28) {
        uint64_t ticks =
            a6_ticks(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return offset == 0x20 ? (uint32_t)ticks : ticks >> 32;
    }
    if (offset == 0)
        return 1;
    if (offset == 4)
        return A6_IRQS | (s->board->a5 ? 1 << 16 : 0);
    if (offset == 0x10)
        return s->global_config;
    if (offset == 0x2000)
        return cpu;
    if (s->board->a5 && offset == 0x2014) {
        int64_t ns =
            s->ap_deadline[cpu] - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        return !(s->local_timer[cpu][0] & 1) ? s->local_timer[cpu][1]
               : ns > 0 ? a6_ticks(ns) : 0;
    }
    if (offset >= 0x2010 && offset <= 0x2018)
        return s->local_timer[cpu][(offset - 0x2010) / 4];
    if (offset == 0x2020)
        return s->ipi_mask[cpu];
    if (offset == 0x2004) {
        for (int i = 0; i < 6; i++) {
            uint32_t pending = (s->level[i] | s->software[i]) & ~s->mask[i];
            for (int bit = 0; bit < 32; bit++)
                if ((pending & (1u << bit)) &&
                    (s->destination[i * 32 + bit] & (1u << cpu))) {
                    /* Taken is masked: the driver unmasks it after its handler
                     * (4180; the A5's 11A465, 80bcda66, as the A6's). */
                    s->mask[i] |= 1u << bit;
                    a6_irq_update(s);
                    return 0x10000 | (i * 32 + bit);
                }
        }
        uint32_t ipi = s->ipi[cpu] & ~s->ipi_mask[cpu];
        if (ipi & 0x80000000u) {
            s->ipi_mask[cpu] |= 0x80000000u;
            a6_irq_update(s);
            return 0x40002;
        }
        if (ipi & 1) {
            s->ipi_mask[cpu] |= 1;
            a6_irq_update(s);
            return 0x40001;
        }
        return 0;
    }
    if (offset >= 0x3000 && offset < 0x3000 + A6_IRQS * 4)
        return s->destination[(offset - 0x3000) / 4];
    if (offset >= 0x4100 && offset < 0x4118)
        return s->mask[(offset - 0x4100) / 4];
    if (offset >= 0x4200 && offset < 0x4218)
        return s->level[(offset - 0x4200) / 4];
    qemu_log_mask(LOG_UNIMP, "A6 AIC read +0x%04" HWADDR_PRIx "\n", offset);
    return 0;
}

static void a6_aic_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    S5L8950State *s = opaque;
    if (current_cpu == CPU(s->iop_cpu) &&
        a6_iop_timer_write(s, offset, value)) {
        return;
    }
    int cpu = a6_aic_cpu(s, &offset);
    qemu_log_mask(CPU_LOG_INT,
                  "A6 AIC CPU%d write +0x%04" HWADDR_PRIx " = 0x%08" PRIx64
                  "\n",
                  cpu, offset, value);
    if (offset == 0x10) {
        s->global_config = value;
        for (int i = 0; s->board->a5 && i < 2; i++) {
            a5_ap_timer_update(s, i);
        }
    } else if (offset == 0x2008) {
        if (value & 0x80000000u)
            s->ipi[cpu] |= 0x80000000u;
        for (int target = 0; target < 2; target++)
            if (value & (1u << target))
                s->ipi[target] |= 1;
    } else if (offset == 0x200c)
        s->ipi[cpu] &= ~value;
    else if (offset >= 0x2010 && offset <= 0x2018) {
        if (s->board->a5) {
            a5_ap_timer_write(s, cpu, (offset - 0x2010) / 4, value);
        } else {
            s->local_timer[cpu][(offset - 0x2010) / 4] = value;
        }
    }
    else if (offset == 0x2020 && !s->board->a5)
        s->ipi_mask[cpu] = value;
    else if (offset == 0x2024)
        s->ipi_mask[cpu] |= value;
    else if (offset == 0x2028)
        s->ipi_mask[cpu] &= ~value;
    else if (offset >= 0x3000 && offset < 0x3000 + A6_IRQS * 4)
        a6_set_destination(s, (offset - 0x3000) / 4, value);
    else if (offset >= 0x4000 && offset < 0x4018)
        s->software[(offset - 0x4000) / 4] |= value;
    else if (offset >= 0x4080 && offset < 0x4098)
        s->software[(offset - 0x4080) / 4] &= ~value;
    else if (offset >= 0x4100 && offset < 0x4118)
        s->mask[(offset - 0x4100) / 4] |= value;
    else if (offset >= 0x4180 && offset < 0x4198)
        s->mask[(offset - 0x4180) / 4] &= ~value;
    else
        qemu_log_mask(LOG_UNIMP,
                      "A6 AIC write +0x%04" HWADDR_PRIx " = 0x%08" PRIx64 "\n",
                      offset, value);
    a6_irq_update(s);
    if (offset == 0x300c || ((offset == 0x4000 || offset == 0x4080 ||
                              offset == 0x4100 || offset == 0x4180) &&
                             (value & 8))) {
        trace_a6_iop_doorbell_log(current_cpu == CPU(s->iop_cpu), offset, value,
                                  s->software[0], s->mask[0], s->level[0],
                                  s->destination[3]);
    }
}

static const MemoryRegionOps a6_aic_ops = {
    .read = a6_aic_read,
    .write = a6_aic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};

/* PMGR+0x1700 requests performance-state transitions, which the model completes at once (bit 31, busy, never
 * reads set). 0x1704-0x1728 hold when the last one finished, in the AP timebase: four 64-bit times, high word
 * first, at 0x1704, 0x170c, 0x171c and 0x1724 (14G61's AppleS5L8950XPerformanceController reads them high, low,
 * high). The driver takes mach_absolute_time just after a request and counts the transition done only once a
 * finish time is at or after it, polling until then; a time taken when the next read finds a request outstanding
 * is one the hardware would have finished by. */
static uint32_t a6_pmgr_read(S5L8950State *s, uint32_t reg)
{
    unsigned word = (reg - 0x1704) / 4;
    if (reg >= 0x1704 && reg < 0x172c && word != 4 && word != 5) {
        if (s->pmgr_transition_pending) {
            s->pmgr_transition_done =
                a6_ticks(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            s->pmgr_transition_pending = false;
        }
        return word % 2 ? (uint32_t)s->pmgr_transition_done : s->pmgr_transition_done >> 32;
    }
    /* The A5's requests, done as soon as asked: a CPU or SoC performance
     * state (busy bit 30, busy byte 16-23) and power domains (pending bits
     * 16 and up), which its performance controller polls. */
    if (s->board->a5) {
        uint32_t busy = reg == 0x38 ? 1u << 30 : reg == 0x300 ? 0xff0000
                        : reg == 0x2104 ? 0xffff0000 : 0;
        return s->pmgr[reg / 4] & ~busy;
    }
    return s->pmgr[reg / 4];
}

static void a6_pmgr_write(S5L8950State *s, uint32_t reg, uint32_t value)
{
    if (reg >= 0x1000 && reg < 0x1200) {
        value = (value & ~0xf0u) | ((value & 0xf) << 4);
    }
    /* Original IOP b618/b644 writes bit 6 here then waits for it to
     * clear. It is a completed clock transition command, not a latch. */
    if (reg == 0x1204 && (value & 0x40)) {
        value &= ~0x40u;
    }
    if (reg == 0x1700) {
        s->pmgr_transition_pending = true;
    }
    s->pmgr[reg / 4] = value;
}

static uint64_t a6_unimplemented_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    S5L8950State *s = opaque;
    /* Keep MCA observations independent of unrelated boot-time MMIO noise.
     * This is tracing only: unimplemented registers retain their old result. */
    if (offset >= 0x4196000 && offset < 0x4198000 &&
        s->audio_accesses++ < 2048) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 MCA read %08" HWADDR_PRIx " size%u PC=%08x\n",
                      0x30000000 + offset, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    if (s->ae2_cpu && current_cpu == CPU(s->ae2_cpu) &&
        s->ae2_unimplemented_accesses++ < 2048) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 peripheral read %08" HWADDR_PRIx
                      " size%u PC=%08x\n",
                      0x30000000 + offset, size, s->ae2_cpu->env.regs[15]);
    }
    if (((offset >= 0x41e0000 && offset < 0x41e2000) ||
         (offset >= 0x41a0000 && offset < 0x41a1000) ||
         (offset >= 0x41c0100 && offset < 0x41c2100)) &&
        s->ae2_accesses++ < 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 unimplemented read %08" HWADDR_PRIx
                      " size%u PC=%08x\n",
                      0x30000000 + offset, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    if (offset == 0x1000000)
        return s->nand_dll_control;
    if (offset == 0x1000008) {
        /* Fixed board clock: training converges at tap 16. */
        return s->nand_dll_control ? 16u << 7 : 0;
    }
    if (offset >= 0xf100000 && offset < 0xf107000 && size == 4) {
        return a6_pmgr_read(s, offset - 0xf100000);
    }
    /* The A5's mipi-dsim reg[1], the panel clock's adaptive clocking: ready.
     * The panel is woken through it (iPhonEmu). */
    if (s->board->a5 && offset == 0xf110000) {
        return 0x100;
    }
    if (current_cpu == CPU(s->iop_cpu) && s->unimplemented_iop++ < 2048)
        qemu_log_mask(LOG_UNIMP,
                      "A6 IOP MMIO read %08" HWADDR_PRIx " PC=%08x\n",
                      0x30000000 + offset, s->iop_cpu->env.regs[15]);
    if (s->unimplemented++ < 8192)
        qemu_log_mask(LOG_UNIMP,
                      "A6 unimplemented read 0x%08" HWADDR_PRIx " size %u\n",
                      0x30000000 + offset, size);
    return 0;
}

static void a6_unimplemented_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    S5L8950State *s = opaque;
    if (offset >= 0x4196000 && offset < 0x4198000 &&
        s->audio_accesses++ < 2048) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 MCA write %08" HWADDR_PRIx " = %08x size%u PC=%08x\n",
                      0x30000000 + offset, (unsigned)value, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    if (s->ae2_cpu && current_cpu == CPU(s->ae2_cpu) &&
        s->ae2_unimplemented_accesses++ < 2048) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 peripheral write %08" HWADDR_PRIx
                      " = %08x size%u PC=%08x\n",
                      0x30000000 + offset, (unsigned)value, size,
                      s->ae2_cpu->env.regs[15]);
    }
    if (((offset >= 0x41e0000 && offset < 0x41e2000) ||
         (offset >= 0x41a0000 && offset < 0x41a1000) ||
         (offset >= 0x41c0100 && offset < 0x41c2100)) &&
        s->ae2_accesses++ < 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 unimplemented write %08" HWADDR_PRIx
                      " = %08x size%u PC=%08x\n",
                      0x30000000 + offset, (unsigned)value, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    if (offset == 0x1000000) {
        s->nand_dll_control = value;
        return;
    }
    if (offset == 0xf101220 && (value & 2)) {
        arm_set_cpu_on(1, A6_RAM_BASE, 0, 1, false);
    }
    if (offset >= 0xf100000 && offset < 0xf107000 && size == 4) {
        a6_pmgr_write(s, offset - 0xf100000, value);
        return;
    }
    if (current_cpu == CPU(s->iop_cpu) && s->unimplemented_iop++ < 2048)
        qemu_log_mask(
            LOG_UNIMP, "A6 IOP MMIO write %08" HWADDR_PRIx " = %08x PC=%08x\n",
            0x30000000 + offset, (unsigned)value, s->iop_cpu->env.regs[15]);
    if (s->unimplemented++ < 8192)
        qemu_log_mask(LOG_UNIMP,
                      "A6 unimplemented write 0x%08" HWADDR_PRIx
                      " = 0x%08" PRIx64 " size %u\n",
                      0x30000000 + offset, value, size);
}

static const MemoryRegionOps a6_unimplemented_ops = {
    .read = a6_unimplemented_read,
    .write = a6_unimplemented_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 1, .max_access_size = 8},
};

static uint64_t a6_iop_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8950State *s = opaque;
    uint32_t value = s->iop_regs[off / 4];
    qemu_log_mask(LOG_UNIMP, "A6 IOP %s read +%03x = %08x PC=%08x\n",
                  current_cpu == CPU(s->iop_cpu) ? "core" : "AP", (unsigned)off,
                  value, current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    return value;
}
/* These run on the IOP's own thread, after it has left cpu_exec: a reset from the writer's thread races the
 * TB epilogue storing pinned registers over it. The queue is FIFO, so a stop and a start keep their order. */
static void a6_iop_stop_work(CPUState *cs, run_on_cpu_data data)
{
    ARMCPU *cpu = ARM_CPU(cs);

    cpu->power_state = PSCI_OFF;
    cpu->env.halt_reason = HALT_PSCI;
    cs->halted = 1;
}

static void a6_iop_start_work(CPUState *cs, run_on_cpu_data data)
{
    ARMCPU *cpu = ARM_CPU(cs);

    cpu_reset(cs);
    cpu->power_state = PSCI_ON;
    cpu->env.halt_reason = NOT_HALTED;
    cs->halted = 0;
}

static void a6_iop_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    S5L8950State *s = opaque;
    qemu_log_mask(LOG_UNIMP, "A6 IOP %s write +%03x = %08x\n",
                  current_cpu == CPU(s->iop_cpu) ? "core" : "AP", (unsigned)off,
                  (unsigned)value);
    s->iop_regs[off / 4] = value;
    if (off == 0 && value == 0 && current_cpu != CPU(s->iop_cpu)) {
        /* The native AP stops the IOP before replacing its firmware on wake.
         * Retaining DRAM does not permit the old core to keep executing while
         * that image and its message-ring configuration are being rewritten. */
        async_run_on_cpu(CPU(s->iop_cpu), a6_iop_stop_work, RUN_ON_CPU_NULL);
    }
    if (off == 0 && value == 1 && current_cpu != CPU(s->iop_cpu)) {
        uint32_t base = s->iop_regs[1];
        if (base < A6_RAM_BASE ||
            (uint64_t)base + 0x100000 > A6_RAM_BASE + s->board->ram_size) {
            error_report("A6 IOP firmware base outside DRAM");
            return;
        }
        if (s->iop_fw_mapped) {
            memory_region_del_subregion(&s->iop_mem, &s->iop_fw);
            object_unparent(OBJECT(&s->iop_fw));
        }
        memory_region_init_alias(&s->iop_fw, OBJECT(s), "a6.iop-firmware",
                                 &s->ram, base - A6_RAM_BASE, 0x100000);
        memory_region_add_subregion_overlap(&s->iop_mem, 0, &s->iop_fw, 1);
        s->iop_fw_mapped = true;
        async_run_on_cpu(CPU(s->iop_cpu), a6_iop_start_work, RUN_ON_CPU_NULL);
    }
}
static const MemoryRegionOps a6_iop_ops = {
    .read = a6_iop_read,
    .write = a6_iop_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};

static void a6_ae2_irq_update(S5L8950State *s)
{
    if (!s->ae2_cpu) {
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(DEVICE(s->ae2_cpu), ARM_CPU_IRQ),
                 (s->ae2_pending & s->ae2_irq_enable) != 0);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(s->ae2_cpu), ARM_CPU_FIQ),
                 (s->ae2_pending & s->ae2_fiq_enable) != 0);
}

/* Original AE2 firmware: IRQ handler 2d24 reads 1000/1004, FIQ handler
 * 2d68 reads 1010/1014, mask/unmask 2bb0/2c98, soft set/clear 2dac/2dc0.
 * Message doorbell 4 is registered at 339c and acknowledged at 33d0. */
static uint64_t a6_ae2_irq_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8950State *s = opaque;
    switch (offset) {
    case 0x1000:
    case 0x1010:
        return s->ae2_pending;
    case 0x1004:
        return s->ae2_irq_enable;
    case 0x1014:
        return s->ae2_fiq_enable;
    default:
        return 0;
    }
}

static void a6_ae2_irq_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    S5L8950State *s = opaque;
    if (s->ae2_accesses++ < 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 IRQ write +%04x = %08x cpu%d PC=%08x\n",
                      (unsigned)offset, (unsigned)value,
                      current_cpu ? current_cpu->cpu_index : -1,
                      current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    switch (offset) {
    case 0x1008:
        s->ae2_irq_enable |= value;
        break;
    case 0x100c:
        s->ae2_irq_enable &= ~value;
        break;
    case 0x1018:
        s->ae2_fiq_enable |= value;
        break;
    case 0x101c:
        s->ae2_fiq_enable &= ~value;
        break;
    case 0x1020:
        s->ae2_pending |= value;
        break;
    case 0x1024:
        s->ae2_pending &= ~value;
        break;
    default:
        /* Clock/reset words are still unmodeled. AP startup writes reset
         * bit zero and polls for it to clear; no IRQ status is fabricated. */
        return;
    }
    a6_ae2_irq_update(s);
}

static const MemoryRegionOps a6_ae2_irq_ops = {
    .read = a6_ae2_irq_read,
    .write = a6_ae2_irq_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};

/* WFI notification timing is an explicit AE2 bring-up hypothesis. The AP
 * registers IRQ 97 and its original handler (804628d4) clears event bit 4
 * at 341e1024 before invoking EmbeddedIOP's completion callback. Firmware
 * completes its work and enters WFI without an observed host-doorbell
 * write. Probe a latched idle transition, without inspecting commands or
 * manufacturing completion records. Physical timing still needs checking. */
static void a6_ae2_wfi_tick(void *opaque)
{
    S5L8950State *s = opaque;
    CPUState *cpu = CPU(s->ae2_cpu);
    bool idle = s->ae2_cpu->power_state == PSCI_ON && cpu->halted &&
                s->ae2_cpu->env.halt_reason == HALT_WFI;
    if (idle && !(s->ae2_pending & 0x10)) {
        if (!s->ae2_wfi_seen) {
            s->ae2_host_pending |= 0x10;
            a6_irq(s, 97, 1);
            qemu_log_mask(LOG_UNIMP, "A6 AE2 WFI host event\n");
        }
        s->ae2_wfi_seen = true;
    } else {
        s->ae2_wfi_seen = false;
    }
    timer_mod(s->ae2_wfi_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

static uint64_t a6_ae2_control_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8950State *s = opaque;
    uint32_t value =
        offset == 0x1024 ? s->ae2_host_pending : s->ae2_regs[offset / 4];
    qemu_log_mask(LOG_UNIMP, "A6 AE2 control read +%03x = %08x\n",
                  (unsigned)offset, value);
    return value;
}

static void a6_ae2_hold_work(CPUState *cs, run_on_cpu_data data)
{
    cpu_reset(cs);
    ARM_CPU(cs)->power_state = PSCI_OFF;
    cs->halted = 1;
}

static void a6_ae2_start_work(CPUState *cs, run_on_cpu_data data)
{
    ARMCPU *cpu = ARM_CPU(cs);

    cpu_reset(cs);
    cpu_set_pc(cs, data.host_int);
    cpu->power_state = PSCI_ON;
    cpu->env.halt_reason = NOT_HALTED;
    cs->halted = 0;
}

/* async: from a guest write, the CPU is reset on its own thread (see a6_iop_stop_work); the system reset
 * holds it directly, as vCPUs do not run work queued during a reset until resume. */
static void a6_ae2_hold(S5L8950State *s, bool async)
{
    CPUState *cpu = CPU(s->ae2_cpu);

    if (async) {
        async_run_on_cpu(cpu, a6_ae2_hold_work, RUN_ON_CPU_NULL);
    } else {
        a6_ae2_hold_work(cpu, RUN_ON_CPU_NULL);
    }
    s->ae2_pending = 0;
    s->ae2_irq_enable = 0;
    s->ae2_fiq_enable = 0;
    s->ae2_host_pending = 0;
    s->ae2_wfi_seen = false;
    a6_ae2_irq_update(s);
    a6_irq(s, 97, 0);
}

static void a6_ae2_control_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    S5L8950State *s = opaque;
    uint32_t previous = s->ae2_regs[offset / 4];
    s->ae2_regs[offset / 4] = value;
    qemu_log_mask(LOG_UNIMP, "A6 AE2 control write +%03x = %08x\n",
                  (unsigned)offset, (unsigned)value);
    if (offset == 4 && !(value & 3)) {
        a6_ae2_hold(s, true);
    }
    if (offset == 0x1020) {
        /* AppleA5AE2::_signalInterrupt, 80462e1a..2e36, sets doorbell
         * bit 4/5. The original AE2 callback clears it through 341a1024. */
        s->ae2_pending |= value;
        s->ae2_wfi_seen = false;
        a6_ae2_irq_update(s);
    }
    if (offset == 0x1024) {
        s->ae2_host_pending &= ~value;
        a6_irq(s, 97, s->ae2_host_pending != 0);
    }
    /* AppleA5AE2::startCPU, original 11A465 at 80462c54..80462d46:
     * hold control+4 at zero, write firmware entry to +8, then release it
     * with 00ff0003. The AP's EmbeddedIOP control pointers reference the
     * firmware's data/BSS in this same allocation, so the low firmware
     * window must share that memory rather than use a disconnected copy.
     * This does not manufacture the EmbeddedIOP 'nop ' response. */
    if (offset == 4 && (value & 3) == 3 && (previous & 3) != 3) {
        uint32_t entry = s->ae2_regs[8 / 4];
        if (entry < A6_RAM_BASE ||
            (uint64_t)entry + 0x100000 > A6_RAM_BASE + s->board->ram_size) {
            error_report("A6 AE2 firmware entry outside DRAM");
            return;
        }
        if (s->ae2_fw_mapped) {
            memory_region_del_subregion(&s->ae2_mem, &s->ae2_low_ram);
            object_unparent(OBJECT(&s->ae2_low_ram));
        }
        memory_region_init_alias(&s->ae2_low_ram, OBJECT(s), "a6.ae2-firmware",
                                 &s->ram, entry - A6_RAM_BASE, 0x100000);
        memory_region_add_subregion(&s->ae2_mem, 0, &s->ae2_low_ram);
        s->ae2_fw_mapped = true;
        s->ae2_wfi_seen = false;
        async_run_on_cpu(CPU(s->ae2_cpu), a6_ae2_start_work, RUN_ON_CPU_HOST_INT(0));
    }
}

static const MemoryRegionOps a6_ae2_control_ops = {
    .read = a6_ae2_control_read,
    .write = a6_ae2_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};

static uint64_t a6_ae2_unimplemented_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    S5L8950State *s = opaque;
    if (s->ae2_accesses++ < 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 core read %08" HWADDR_PRIx " size%u PC=%08x\n",
                      offset, size, s->ae2_cpu->env.regs[15]);
    }
    return 0;
}

static void a6_ae2_unimplemented_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    S5L8950State *s = opaque;
    if (s->ae2_accesses++ < 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "A6 AE2 core write %08" HWADDR_PRIx
                      " = %08x size%u PC=%08x\n",
                      offset, (unsigned)value, size, s->ae2_cpu->env.regs[15]);
    }
}

static const MemoryRegionOps a6_ae2_unimplemented_ops = {
    .read = a6_ae2_unimplemented_read,
    .write = a6_ae2_unimplemented_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 1, .max_access_size = 8},
};

static void a6_ae2_init(S5L8950State *s, MemoryRegion *memory)
{
    memory_region_init(&s->ae2_mem, OBJECT(s), "a6.ae2-memory", 1ULL << 32);
    memory_region_init_io(&s->ae2_unimplemented, OBJECT(s),
                          &a6_ae2_unimplemented_ops, s, "a6.ae2-unimplemented",
                          1ULL << 32);
    memory_region_add_subregion_overlap(&s->ae2_mem, 0, &s->ae2_unimplemented,
                                        -1);
    if (s->board->ae2_sram_base != 0x34000000) {
        memory_region_init_alias(&s->ae2_high_sram, OBJECT(s),
                                 "a6.ae2-physical-sram", &s->ae2_sram, 0,
                                 s->board->ae2_sram_size);
        memory_region_add_subregion(&s->ae2_mem, s->board->ae2_sram_base,
                                    &s->ae2_high_sram);
    }
    memory_region_init_alias(&s->ae2_dram, OBJECT(s), "a6.ae2-dram", &s->ram, 0,
                             s->board->ram_size);
    memory_region_add_subregion(&s->ae2_mem, A6_RAM_BASE, &s->ae2_dram);
    memory_region_init_alias(&s->ae2_cached_dram, OBJECT(s),
                             "a6.ae2-cached-dram", &s->ram, 0, s->board->ram_size);
    memory_region_add_subregion(&s->ae2_mem, 0xc0000000, &s->ae2_cached_dram);
    memory_region_init_alias(&s->ae2_peripheral, OBJECT(s),
                             "a6.ae2-peripherals", memory, 0x30000000,
                             0x10000000);
    memory_region_add_subregion(&s->ae2_mem, 0x30000000, &s->ae2_peripheral);
    /* The original firmware maps one section at 34000000 and allocates
     * its heap there. This backs that local view with ae2/reg entry
     * 4's AP-visible SRAM; the full physical banking remains unqualified. */
    memory_region_init_alias(&s->ae2_work_sram, OBJECT(s), "a6.ae2-work-sram",
                             &s->ae2_sram, 0,
                             MIN(s->board->ae2_sram_size, 0x100000));
    memory_region_add_subregion_overlap(&s->ae2_mem, 0x34000000,
                                        &s->ae2_work_sram, 1);
    /* A Cortex-A9 runs its instructions; which core the AE2 is isn't known. */
    Object *core = object_new(ARM_CPU_TYPE_NAME("cortex-a9"));
    s->ae2_cpu = ARM_CPU(core);
    object_property_set_link(core, "memory", OBJECT(&s->ae2_mem), &error_abort);
    object_property_set_bool(core, "start-powered-off", true, &error_abort);
    qdev_realize(DEVICE(core), NULL, &error_fatal);
    object_unref(core);
    memory_region_init_io(&s->ae2_irq_control, OBJECT(s), &a6_ae2_irq_ops, s,
                          "a6.ae2-interrupts", 0x3000);
    memory_region_add_subregion_overlap(memory, 0x341a0000, &s->ae2_irq_control,
                                        1);
    memory_region_init_io(&s->ae2_control, OBJECT(s), &a6_ae2_control_ops, s,
                          "a6.ae2-control", 0x2000);
    memory_region_add_subregion_overlap(memory, 0x341e0000, &s->ae2_control, 1);
    s->ae2_wfi_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6_ae2_wfi_tick, s);
    timer_mod(s->ae2_wfi_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

static void a6_reset_soc(S5L8950State *s)
{
    memset(s->level, 0, sizeof(s->level));
    memset(s->software, 0, sizeof(s->software));
    memset(s->mask, 0xff, sizeof(s->mask));
    memset(s->ipi, 0, sizeof(s->ipi));
    memset(s->ipi_mask, 0, sizeof(s->ipi_mask));
    memset(s->local_timer, 0, sizeof(s->local_timer));
    /* iBoot's: the A5's kernel waits on its timer before the IOP, which sets this again, is up */
    s->global_config = s->board->a5 ? 0x70 : 0;
    memset(s->pmgr, 0, sizeof(s->pmgr));
    s->pmgr_transition_done = 0;
    s->pmgr_transition_pending = false;
    s->audio_accesses = 0;
    memset(s->iop_regs, 0, sizeof(s->iop_regs));
    if (s->iop_timer)
        timer_del(s->iop_timer);
    s->iop_timer_control = s->iop_timer_reload = s->iop_timer_status = 0;
    s->iop_timer_deadline = 0;
    s->iop_other_mask = UINT32_MAX;
    if (s->iop_cpu) {
        cpu_reset(CPU(s->iop_cpu));
        s->iop_cpu->power_state = PSCI_OFF;
        CPU(s->iop_cpu)->halted = 1;
    }
    if (s->ae2_cpu) {
        memset(s->ae2_regs, 0, sizeof(s->ae2_regs));
        a6_ae2_hold(s, false);
    }
    for (int i = 0; i < A6_IRQS; i++)
        a6_set_destination(s, i, 1);
}

/* AP hibernate retains the independently powered IOP and its NAND queues,
 * AE2 and peripheral devices. Clearing them after retained-RAM resume leaves
 * native drivers waiting on transactions whose firmware state was lost. */
static void a6_reset_ap(S5L8950State *s)
{
    memset(s->software, 0, sizeof(s->software));
    memset(s->mask, 0xff, sizeof(s->mask));
    memset(s->ipi, 0, sizeof(s->ipi));
    memset(s->ipi_mask, 0, sizeof(s->ipi_mask));
    for (unsigned i = 0; i < A6_IRQS; i++) {
        a6_set_destination(s, i, 1);
    }
}

/* Same kboot AP-rail lifecycle as ipad1.c, using the original N42 LLB
 * handoff at 1001ac0c: XSOM/PSUS at DRAM+80, clear, entry0 and r0=0.
 * Retain DRAM and host-agent tokens; this is not a fresh guest boot. */
static bool a6_resume(S5L8950State *s)
{
    uint32_t marker[2];
    address_space_read(&address_space_memory, A6_RAM_BASE + 0x80,
                       MEMTXATTRS_UNSPECIFIED, marker, sizeof(marker));
    if (le32_to_cpu(marker[0]) != 0x4d4f5358 ||
        le32_to_cpu(marker[1]) != 0x53555350 || !a6_pmu_take_suspend(s->pmu)) {
        return false;
    }
    address_space_set(&address_space_memory, A6_RAM_BASE + 0x80, 0,
                      sizeof(marker), MEMTXATTRS_UNSPECIFIED);
    a6_reset_ap(s);
    for (unsigned i = 0; i < 2; i++) {
        cpu_reset(CPU(s->cpu[i]));
        s->cpu[i]->env.cp15.c14_timer[GTIMER_VIRT].cval = UINT64_MAX;
        s->cpu[i]->env.cp15.c14_timer[GTIMER_PHYS].cval = UINT64_MAX;
        s->cpu[i]->env.regs[0] = 0;
        cpsr_write(&s->cpu[i]->env, ARM_CPU_MODE_SVC | CPSR_I | CPSR_F,
                   0xffffffff, CPSRWriteRaw);
        cpu_set_pc(CPU(s->cpu[i]), 0);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->button_down); i++) {
        qemu_set_irq(qdev_get_gpio_in(s->gpio, s->board->buttons[i]),
                     !s->button_down[i]);
    }
    a6_pmu_reassert(s->pmu);
    fprintf(stderr, "A6 N42AP: resume through retained low-DRAM trampoline\n");
    return true;
}

static void a6_ap_cut(void *opaque)
{
    S5L8950State *s = opaque;
    for (unsigned i = 0; i < 2; i++) {
        arm_set_cpu_off(arm_cpu_mp_affinity(s->cpu[i]));
    }
}

static void a6_ap_power(void *opaque, int n, int on)
{
    S5L8950State *s = opaque;
    if (on) {
        timer_del(s->ap_off_timer);
        s->resume_boot = true;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        /* As on older kboot boards, leave time for XNU to write its
         * suspend markers after the PMU command. Physical delay unmeasured. */
        timer_mod(s->ap_off_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000000);
    }
}

static void a6_machine_reset(MachineState *machine, ResetType type)
{
    S5L8950State *s = S5L8950_MACHINE(machine);
    if (s->resume_boot) {
        s->resume_boot = false;
        timer_del(s->ap_off_timer);
        if (a6_resume(s)) {
            return;
        }
        /* Standby wake has no retained-RAM handoff: let the PMU's reset
         * take its cold path rather than preserve a stale wake latch. */
        a6_pmu_cancel_resume(s->pmu);
    }
    qemu_devices_reset(type);
}

/*
 * The keyboard's port 1 as a built-in one, or iOS calls the keyboard unsupported at each boot ("Cannot Use Device", which
 * also keeps the device from locking): LaunchBuddy asks about devices on external ports alone. 5.x's are those of
 * port-type 0 and 3, and AppleUSBHubPort gives a port in the DT's hsic-ports 2, as the modem's and the Wi-Fi's. From 6.0
 * they are "removable", as a port is unless the controller has a mask of that name without its bit; no DT has one, so
 * device_type, which nothing reads there, becomes it.
 */
static void a5_dt_keyboard_built_in(uint8_t *image, size_t length, uint32_t load, uint32_t arguments)
{
    static const uint8_t none[4] = { 0 }, hsic_ports[4] = { 7 };
    static const char *const ehci[] = { "usb-ehci", "usb0-ehci", "usb-ehci0" };

    for (int i = 0; i < ARRAY_SIZE(ehci); i++) {
        a4_dt_edit(image, length, load, arguments, &(A4DTEdit){ ehci[i], "hsic-ports", hsic_ports, 4 });
        a4_dt_edit(image, length, load, arguments, &(A4DTEdit){ ehci[i], "removable-ports", none, 4 });
        a4_dt_edit(image, length, load, arguments, &(A4DTEdit){ ehci[i], "device_type", none, 4, "removable" });
    }
}

/*
 * 9.x has the keyboard itself removable as well, unless its port is an internal one, and 9.1's DeviceOMatic, LaunchBuddy's
 * successor, takes no removable keyboard (9.3.5's takes any). AppleUSBEHCIPort is internal when its UsbConnector is the
 * number 0xff, which a device tree, whose properties are data, can't say; so it answers internal (2), not standard (0),
 * without one. The Wi-Fi's and the modem's ports, the only others, are internal too. 9.3.5 has other code there.
 */
static void a6_ehci_ports_internal(uint8_t *image, size_t length)
{
    static const uint8_t code[] = {
        0x00, 0x24,             /* movs r4, #0 */
        0x28, 0xb1,             /* cbz r0, 1f */
        0x01, 0x68, 0x09, 0x6d, 0x88, 0x47,     /* unsigned8BitValue() */
        0xff, 0x28,             /* cmp r0, #0xff */
        0x08, 0xbf, 0x02, 0x24, /* moveq r4, #2 */
        0x20, 0x46, 0x90, 0xbd, /* 1: mov r0, r4; pop {r4, r7, pc} */
    };
    uint8_t *at = memmem(image, length, code, sizeof(code));

    if (at) {
        at[0] = 2;
    }
}

static void a6_dt_identity(S5L8950State *s, uint8_t *image, size_t length,
                           uint32_t load, uint32_t arguments)
{
    if (!s->board->product_id) {
        return;
    }
    a4_dt_edit(image, length, load, arguments,
               &(A4DTEdit){"product", "product-id", s->board->product_id, 20});
}

/* The motor's duty cycle, alone and at full intensity: iBoot writes both from the unit's syscfg (14G60's n42ap iBoot,
 * bff1a9dc: a percentage of 2^32), and at the IPSW DT's zero the driver takes every buzz for silence. Half is what it
 * runs a motor at that has none. */
static void a6_dt_vibrator(S5L8950State *s, uint8_t *image, size_t length,
                           uint32_t load, uint32_t arguments)
{
    static const uint8_t duty[4] = {0, 0, 0, 0x80};
    static const uint8_t intensity[12] = {'y', 't', 'u', 'd', 0, 0, 0, 0x80, 0, 0xc0, 0, 0}; /* the last as it comes */

    if (s->board->vibrator_enable) {
        a4_dt_edit(image, length, load, arguments, &(A4DTEdit){"vibrator", "duty-cycle", duty, sizeof(duty)});
        a4_dt_edit(image, length, load, arguments,
                   &(A4DTEdit){"vibrator", "intensity-config", intensity, sizeof(intensity)});
    }
}

/* iOS 8 and 9: FairPlay's drivers (LSKDIOKit and LSKDIOKitMSE) call kernel_sysctlbyname as they start, and nothing in
 * their personalities waits for its lock, which IOPMrootDomain::start makes on another IOKit thread: before it, XNU
 * panics ("kernel abort type 4", fault_addr 0). A phone's is always first; here a timer tick often stops that thread on
 * its way. Matched on the root domain, which registers itself after its sysctls, they start after it. The longer name
 * takes the place of their IOKitDebug. The kernels before 8.0 don't export the function, and 10.x makes the lock before
 * any driver starts. */
static void a6_fairplay_waits(uint8_t *image, size_t length)
{
    static const char *const drivers[] = {"com_apple_driver_KeyDeliveryIOKit", "com_apple_driver_KeyDeliveryIOKitMSE"};
    static const char provider[] = "<key>IOProviderClass</key><string>IOPMrootDomain</string>";
    static const char debug[] = "<key>IOKitDebug</key><integer IDREF=\"1\"/>";

    if (!memmem(image, length, "_kernel_sysctlbyname", 20) || memmem(image, length, "Darwin Kernel Version 16.", 25)) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(drivers); i++) {
        g_autofree char *class = g_strdup_printf("<key>IOClass</key><string>%s</string><key>IOProviderClass</key>",
                                                 drivers[i]);
        uint8_t *at = memmem(image, length, class, strlen(class));
        if (!at) {
            continue;
        }
        at += strlen(class) - strlen("<key>IOProviderClass</key>");
        uint8_t *end = memmem(at, MIN(128, image + length - at), debug, strlen(debug));
        if (!end || (end += strlen(debug)) - at < strlen(provider)) {
            warn_report("%s isn't as known: it may start too early and panic", drivers[i]);
            continue;
        }
        memset(at, ' ', end - at);
        memcpy(at, provider, strlen(provider));
    }
}

/* Most of XNU's spin locks give up after half a second written in their code, which slto_us doesn't reach ("Spinlock
 * timeout", "spin lock timeout", "hw_lock_bit(): timed out"). It becomes eight seconds, in the kernel's own code alone:
 *   to 8.x    ARM   mov Rd, #0xb70000                       3 places
 *   9.x       Thumb mov.w Rd, #0xc00000                    12, and the next once
 *   10.x      Thumb the same                                1, and the next once
 *   from 9.0  Thumb adds.w Rd, r0, #0xc00000; adc Rx, r1, #0    hw_lock_bit's
 */
static void a6_spin_locks_wait(uint8_t *image, size_t length)
{
    uint8_t *kernel = image + 0x1000;   /* its Mach-O header, then its first segment's command: __TEXT */
    uint32_t size = length > 0x2000 && ldl_le_p(kernel) == 0xfeedface ? ldl_le_p(kernel + 28 + 28) : 0;
    unsigned found = 0;

    if (size > length - 0x1000) {
        size = 0;
    }
    for (uint32_t i = 0; i + 8 <= size; i += 2) {
        uint8_t *at = kernel + i;
        uint16_t first = lduw_le_p(at), second = lduw_le_p(at + 2);
        if (!(i & 3) && (ldl_le_p(at) & 0xffff0fff) == 0xe3a008b7) {
            stl_le_p(at, ldl_le_p(at) ^ 0x800 ^ 0x600);         /* the rotation: 0xb700000 */
            found++;
        } else if ((second & 0xf0ff) == 0x0040 &&
                   (first == 0xf44f || (first == 0xf510 && lduw_le_p(at + 4) == 0xf141 &&
                                        !(lduw_le_p(at + 6) & 0xf0ff)))) {
            stw_le_p(at, first & ~0x0400);                      /* 0xc000000 */
            stw_le_p(at + 2, second | 0x6000);
            found++;
        }
    }
    if (!found) {
        warn_report("the kernel's spin locks aren't as known: a busy host may panic iOS");
    }
}

static void a6_reset(void *opaque)
{
    S5L8950State *s = opaque;
    bool resume = s->resume_boot;
    s->resume_boot = false;
    timer_del(s->ap_off_timer);
    if (resume && a6_resume(s)) {
        return;
    }
    g_autofree char *data = NULL;
    gsize size;
    GError *error = NULL;
    if (!g_file_get_contents(s->kboot, &data, &size, &error) || size < 24 ||
        memcmp(data + size - 24, "K48KBOOT", 8)) {
        error_report("iPhone-5: invalid kboot input: %s",
                     error ? error->message : s->kboot);
        exit(1);
    }
    const uint8_t *trailer = (const uint8_t *)data + size - 24;
    uint32_t load = ldl_le_p(trailer + 8), entry = ldl_le_p(trailer + 12);
    uint32_t arguments = ldl_le_p(trailer + 16),
             length = ldl_le_p(trailer + 20);
    if (length > size - 24 || load < A6_RAM_BASE ||
        (uint64_t)load + length > A6_RAM_BASE + s->board->ram_size) {
        error_report("iPhone-5: kboot image outside A6 DRAM");
        exit(1);
    }
    if (s->quiet_boot &&
        !ios_boot_args_quiet((uint8_t *)data, length, load, arguments)) {
        error_report("quiet-boot: invalid ARM32 boot command line");
        exit(1);
    }
    /* XNU panics when a core waits a quarter of a second for the other's spin lock ("wait queue deadlock", "Spinlock
     * timeout"). The host can keep a core's thread off its CPU longer than that. */
    if (!ios_boot_args_add((uint8_t *)data, length, load, arguments, "slto_us=10000000")) {
        warn_report("no room for slto_us in the boot arguments");
    }
    /* It panics as well when the IOP takes ten seconds over a flash request ("IOP timeout on bus 0", then "unexepcted other
     * vector number: 0x00000002"), as it can when the host's disk is slow. */
    if (!ios_boot_args_add((uint8_t *)data, length, load, arguments, "iopfmi-timeout=60")) {
        warn_report("no room for iopfmi-timeout in the boot arguments");
    }
    /* iBoot supplies fresh entropy in the IPSW DT's reserved random-seed
     * slot. XNU rejects an all-zero seed; regenerate it on every reset,
     * without storing host entropy in the prepared firmware artifact. */
    uint8_t random_seed[64];
    qemu_guest_getrandom_nofail(random_seed, sizeof(random_seed));
    a4_dt_edit(
        (uint8_t *)data, length, load, arguments,
        &(A4DTEdit){"chosen", "random-seed", random_seed, sizeof(random_seed)});
    /* As on ipad1 when camera=off, an absent ISP must not bind its native
     * driver. A silent H4 provider blocks media/flashlight requests and hence
     * SpringBoard input until their RPCs time out. Keep the original node and
     * prepared image intact; describe the hardware this board implements. */
    if (!s->camera) {
        a4_dt_edit((uint8_t *)data, length, load, arguments,
                   &(A4DTEdit){"isp", "compatible", "none", 5});
    }
    a6_spin_locks_wait((uint8_t *)data, length);
    a6_fairplay_waits((uint8_t *)data, length);
    a6_dt_identity(s, (uint8_t *)data, length, load, arguments);
    a6_dt_vibrator(s, (uint8_t *)data, length, load, arguments);
    a4_dt_calibrate_motion((uint8_t *)data, length, load, arguments);
    a4_dt_power_dock_port((uint8_t *)data, length, load, arguments);
    a5_dt_keyboard_built_in((uint8_t *)data, length, load, arguments);
    a6_ehci_ports_internal((uint8_t *)data, length);
    a6_reset_soc(s);
    for (int i = 0; s->board->a5 && i < 2; i++) {
        timer_del(s->ap_timer[i]);
    }
    guest_pkg_reset(&s->pkg);
    ipod_agent_reset(s->agent);
    address_space_write(&address_space_memory, load, MEMTXATTRS_UNSPECIFIED,
                        data, length);
    for (gsize off = length; off + 20 <= size - 24;) {
        const uint8_t *seg = (const uint8_t *)data + off;
        uint32_t pa = ldl_le_p(seg + 8), bytes = ldl_le_p(seg + 12);
        bool zero = ldl_le_p(seg + 16) & 1;
        off += 20 + (zero ? 0 : bytes);
        if (memcmp(seg, "K48SEG\0\0", 8) || off > size - 24 ||
            pa < A6_RAM_BASE ||
            (uint64_t)pa + bytes > A6_RAM_BASE + s->board->ram_size) {
            error_report("iPhone-5: invalid auxiliary RAM segment");
            exit(1);
        }
        if (zero)
            address_space_set(&address_space_memory, pa, 0, bytes,
                              MEMTXATTRS_UNSPECIFIED);
        else
            address_space_write(&address_space_memory, pa,
                                MEMTXATTRS_UNSPECIFIED, seg + 20, bytes);
    }
    for (int i = 0; i < 2; i++) {
        cpu_reset(CPU(s->cpu[i]));
        s->cpu[i]->env.cp15.c14_timer[GTIMER_VIRT].cval = UINT64_MAX;
        s->cpu[i]->env.cp15.c14_timer[GTIMER_PHYS].cval = UINT64_MAX;
    }
    s->cpu[0]->env.regs[0] = arguments;
    cpsr_write(&s->cpu[0]->env, ARM_CPU_MODE_SVC | CPSR_I | CPSR_F, 0xffffffff,
               CPSRWriteRaw);
    cpu_set_pc(CPU(s->cpu[0]), entry);
    fprintf(
        stderr,
        "%s: original kernel entry=0x%08x bootargs=0x%08x\n",
        s->board->desc, entry, arguments);
}

/* Use the existing native launchd halt RPC. The request itself is not proof
 * of shutdown: QEMU exits on PMU standby or the completed charging-halt restart. */
static void a6_powerdown_req(Notifier *notifier, void *opaque)
{
    S5L8950State *s = S5L8950_MACHINE(qdev_get_machine());
    g_autofree char *request = g_strdup_printf(
        "qemu-powerdown-%" PRIu64 " halt\n", ++s->powerdown_sequence);
    int error = ipod_agent_submit(s->agent, request);
    if (error) {
        warn_report("iPhone-5: guest shutdown request: %s",
                    ipod_agent_submit_error(error));
    }
}

static Notifier a6_powerdown_notifier = {.notify = a6_powerdown_req};

/* N42 DT function-remote_wake: hsic-baseband GPIO 1.2, wlan GPIO 25.0,
 * active high. AppleUSBHSICPort samples the line each time it suspends the
 * port and resumes the port at once if it is high; the host never enables USB
 * remote wakeup on either peer. The GPIO model's inputs idle high, so both
 * links resumed ~15 ms after every suspend, 15 times a second with no
 * traffic, and each cycle's power management woke both cores. The lines idle
 * low and the peers raise them for data (-device usb-bcm-hsic exists only
 * once the machine is built). */
static void a6_wire_remote_wake(Notifier *notifier, void *opaque)
{
    S5L8950State *s = S5L8950_MACHINE(qdev_get_machine());
    USBPort *port;

    if (!s->hsic_bus) {
        return;
    }
    QTAILQ_FOREACH(port, &s->hsic_bus->used, next)
    {
        if (port->dev && object_dynamic_cast(OBJECT(port->dev), "usb-bcm-hsic")) {
            qdev_connect_gpio_out_named(DEVICE(port->dev), "device-ready", 0,
                                        qdev_get_gpio_in(s->gpio, s->board->wlan_ready));
        }
    }
    /* the 4S's DT has no remote_wake lines, nor the iPad 3's */
    if (!s->board->hsic_modem) {
        return;
    }
    s5l8930_gpio_set_rest_level(s->gpio, 10, false);
    s5l8930_gpio_set_rest_level(s->gpio, 200, false);
    if (s->baseband_usb) {
        qdev_connect_gpio_out_named(s->baseband_usb, "remote-wake", 0,
                                    qdev_get_gpio_in(s->gpio, 10));
    }
    QTAILQ_FOREACH(port, &s->hsic_bus->used, next)
    {
        if (!strcmp(port->path, "4") && port->dev &&
            object_dynamic_cast(OBJECT(port->dev), "usb-bcm-hsic")) {
            qdev_connect_gpio_out_named(DEVICE(port->dev), "remote-wake", 0,
                                        qdev_get_gpio_in(s->gpio, 200));
        }
    }
}

static Notifier a6_remote_wake_notifier = {.notify = a6_wire_remote_wake};

static uint32_t a6_uart_rx_avail(void *opaque, hwaddr addr, bool to_device)
{
    uint32_t status =
        address_space_ldl_le(&address_space_memory, (addr & ~0xffull) + 0x18,
                             MEMTXATTRS_UNSPECIFIED, NULL);

    /* Original AppleSamsungSerial80a4c3a4: low four count bits, full=16. */
    return to_device ? 0 : (status & 0x100) ? 16 : (status & 0xf);
}

static void a6_uart_cdma_kick(void *opaque)
{
    s5l8930_cdma_kick(DEVICE(opaque));
}

static void a6_uart_rxdma(void *opaque, int pin, int level)
{
    if (level) {
        qemu_bh_schedule(opaque);
    }
}

/*
 * The iPad 2's Wi-Fi: the original iPad's BCM4329, a revision on (9B206's "K94 Second - 4329c0"), behind the same SDHC
 * and IOP firmware task (ipad1.c, docs/ipad1/wifi.md). DT sdio: +0, IRQ 0x27.
 */
static void a6_init_sdio_wifi(S5L8950State *s)
{
    BCMSDIOChip chip = {
        .manfid = 0x02d0, .prodid = 0x4329,
        .chipid = 0x00044329,                   /* rev 4 = C0 */
        .sdiod_base = 0x18011000,
        .vers1 = { "", "", "s=C0", "P=K94" },
        .no_common_funce = true,
        .fw_version = "wl0: Mar 12 2012 20:39:39 version 4.221.90.5",
    };
    IPodTouchSDIOState *card = IPOD_TOUCH_SDIO(qdev_new(TYPE_IPOD_TOUCH_SDIO));
    DeviceState *sdio = qdev_new(TYPE_S5L8930_SDIO);

    memcpy(chip.mac, s->wifi_mac.a, sizeof(chip.mac));
    ipod_touch_sdio_set_chip(card, &chip);
    object_property_add_alias(OBJECT(s), "wifi-bssid", OBJECT(card), "bssid");
    card->card_present = true;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(card), &error_fatal);
    if (s->wifi) {
        ipod_touch_sdio_setup_net(card);
    }
    object_property_set_link(OBJECT(sdio), "card", OBJECT(card), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdio), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sdio), 0, 0x30000000);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdio), 0, qemu_allocate_irq(a6_irq, s, 0x27));
    sysbus_connect_irq(SYS_BUS_DEVICE(card), 0, qdev_get_gpio_in(sdio, 0));
}

static void a6_init(MachineState *machine)
{
    S5L8950State *s = S5L8950_MACHINE(machine);
    MemoryRegion *memory = get_system_memory();
    const S5L8950Board *b = s->board;
    DeviceState *modem_uart = NULL;
    s->restore_fd = -1;
    gles_host_set_a6(true);
    if (s->restore_image) {
        struct stat st;
#ifdef _WIN32
        s->restore_fd = open(s->restore_image, O_RDONLY | O_BINARY);
#else
        s->restore_fd = open(s->restore_image, O_RDONLY | O_CLOEXEC);
#endif
        if (s->restore_fd < 0 || fstat(s->restore_fd, &st) ||
            !S_ISREG(st.st_mode)) {
            error_report("Cannot open regular restore-image file");
            exit(1);
        }
        s->restore_size = st.st_size;
    }
    if (!s->kboot) {
        error_report("%s requires kboot= matching its firmware", b->desc);
        exit(1);
    }
    memory_region_init_ram(&s->ram, NULL, "a6.dram", s->board->ram_size, &error_fatal);
    memory_region_add_subregion(memory, A6_RAM_BASE, &s->ram);
    memory_region_init_alias(&s->low_ram, NULL, "a6.reset-vectors", &s->ram, 0,
                             0x1000);
    memory_region_add_subregion(memory, 0, &s->low_ram);
    memory_region_init_io(&s->peripheral, OBJECT(s), &a6_unimplemented_ops, s,
                          "a6.unimplemented", 0x10000000);
    memory_region_add_subregion_overlap(memory, 0x30000000, &s->peripheral, -1);
    memory_region_init_ram(&s->sram, NULL, "a6.sram", 0x100000, &error_fatal);
    memory_region_add_subregion_overlap(memory, 0x3f000000, &s->sram, 1);
    /* Original N42 ae2/reg entry 4: the audio IOP's dedicated 3 MiB SRAM.
     * The AP loads original s5l8950xae2 firmware here. Its processor and
     * control/interrupt contracts are still under bring-up. */
    memory_region_init_ram(&s->ae2_sram, NULL, "a6.ae2-sram", b->ae2_sram_size,
                           &error_fatal);
    memory_region_add_subregion(memory, b->ae2_sram_base, &s->ae2_sram);
    if (b->usb_sram) {
        /* iOS 5's DT gives the EHCI this as reg 1, and its driver keeps the queue heads and transfers there. */
        memory_region_init_ram(&s->usb_sram, NULL, "a5.usb-sram", 0x10000, &error_fatal);
        memory_region_add_subregion(memory, b->usb_sram, &s->usb_sram);
    }
    for (int i = 0; i < 2; i++) {
        Object *cpu = object_new(machine->cpu_type);
        s->cpu[i] = ARM_CPU(cpu);
        object_property_set_link(cpu, "memory", OBJECT(memory), &error_abort);
        if (b->a5) {
            object_property_set_bool(cpu, "has_el3", false, &error_abort);
        } else {
            object_property_set_int(cpu, "cntfrq", 24000000, &error_abort);
        }
        object_property_set_bool(cpu, "start-powered-off", i != 0,
                                 &error_abort);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        define_arm_cp_regs(s->cpu[i], a6_guest_cpregs);
        object_unref(cpu);
    }
    memory_region_init_io(&s->aic, OBJECT(s), &a6_aic_ops, s, "a6.aic-v1",
                          0x10000);
    memory_region_add_subregion(memory, 0x3f200000, &s->aic);
    if (b->a5) {
        s->ap_timer[0] =
            timer_new_ns(QEMU_CLOCK_VIRTUAL, a5_ap_timer0_expired, s);
        s->ap_timer[1] =
            timer_new_ns(QEMU_CLOCK_VIRTUAL, a5_ap_timer1_expired, s);
        /* DT pl310: the L2 controller */
        sysbus_create_simple("l2x0", 0x3e000000, NULL);
    }
    DeviceState *gpio = qdev_new(TYPE_S5L8930_GPIO);
    s->gpio = gpio;
    qdev_prop_set_uint32(gpio, "ports", b->gpio_ports);
    qdev_prop_set_uint32(gpio, "int-groups", 8);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gpio), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gpio), 0, 0x3fa00000);
    sysbus_connect_irq(SYS_BUS_DEVICE(gpio), 0,
                       qemu_allocate_irq(a6_irq, s, 119));
    /* N42 DT spi1: 0x32100000, IRQ 29; multi-touch,n41 ATN is
     * GPIO interrupt 201 (port 25, pin 1). The shared Samsung SPI model
     * accepts the native C1F57 firmware's 64452-byte download burst. */
    DeviceState *touch_spi = qdev_new(TYPE_IPOD_TOUCH_SPI);
    qdev_prop_set_uint8(touch_spi, "index", b->touch_spi);
    qdev_prop_set_string(touch_spi, "peripheral", "multitouch");
    qdev_prop_set_uint32(touch_spi, "tx-fifo-depth", 0x10000);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(touch_spi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(touch_spi), 0,
                    0x32000000 + b->touch_spi * 0x100000);
    sysbus_connect_irq(SYS_BUS_DEVICE(touch_spi), 0,
                       qemu_allocate_irq(a6_irq, s, 28 + b->touch_spi));
    IPodTouchMultitouchState *mt = IPOD_TOUCH_SPI(touch_spi)->mt;
    mt->profile = b->touch;
    mt->host_turned = b->width > b->height;
    mt->hold_atn = true;
    qdev_connect_gpio_out_named(DEVICE(mt), "atn", 0,
                                qdev_get_gpio_in(gpio, b->touch_atn));
    qemu_add_mouse_event_handler(a6_mouse_event, mt, 1, "iPhone Touchscreen");
    ipod_touch_multitouch_register_input(mt);
    if (b->a5) {
        /* DT i2s0 to i2s3 (i2s-1,samsung). The system's sound, i2s0/audio0,
         * is the CS42L63's; its rate is NCO 0's word in the PMGR. */
        for (int i = 0; i < 4; i++) {
            DeviceState *port = qdev_new(TYPE_S5L8930_I2S);
            qdev_prop_set_bit(port, "audio-out", i == 0);
            qdev_prop_set_bit(port, "audio-in", i == 0);
            qdev_prop_set_uint8(port, "port", i);
            qdev_prop_set_uint64(port, "bclk-nco", 0x3f100000 + b->i2s_nco + i * 0x10);
            object_property_add_child(OBJECT(s), "i2s[*]", OBJECT(port));
            sysbus_realize_and_unref(SYS_BUS_DEVICE(port), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(port), 0, 0x34190000 + i * 0x1000);
        }
    } else {
        /* Original N42 DT: SPI3 uses the same spi-1,samsung controller
         * already used for touch. Its codec register-port protocol is
         * qualified separately in the CS42L65 model. */
        DeviceState *spi = qdev_new(TYPE_IPOD_TOUCH_SPI);
        unsigned codec_spi = b->touch_spi == 1 ? 3 : 1;
        qdev_prop_set_uint8(spi, "index", codec_spi);
        qdev_prop_set_string(spi, "peripheral", b->codec);
        qdev_prop_set_uint32(spi, "trace-transfer-limit", 512);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(spi), 0,
                        0x32000000 + codec_spi * 0x100000);
        sysbus_connect_irq(SYS_BUS_DEVICE(spi), 0,
                           qemu_allocate_irq(a6_irq, s, 28 + codec_spi));
        /* Native i2s-1,samsung ports. Reuse the existing PCM/rate model;
         * An app with an audio session, Siri among them, records from the
         * codec's port, i2s0; one without from the MCA's below (10A551). */
        DeviceState *codec_port = NULL;
        for (int i = 0; i < 3; i++) {
            DeviceState *port = qdev_new(TYPE_S5L8930_I2S);
            if (i == 0) {
                codec_port = port;
            }
            qdev_prop_set_bit(port, "audio-out", i == 0);
            qdev_prop_set_bit(port, "audio-in", i == 0);
            qdev_prop_set_uint8(port, "port", i);
            qdev_prop_set_uint64(port, "bclk-nco", 0x3f100000 + b->i2s_nco + i * 0x10);
            if (i == 0) {
                qdev_connect_clock_in(port, "lrclk",
                                      qdev_get_clock_out(DEVICE(object_resolve_path_type("", b->codec, NULL)), "lrclk"));
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(port), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(port), 0, 0x34190000 + i * 0x1000);
        }
        /* MCA speaker/voice FIFOs use the same PCM sink and DMA pacing.
         * The rate follows the guest's FIFO watermarks (i2s_mca_rate);
         * frame-rate is the rate until it has programmed them, 44.1 kHz as
         * the speaker streams on 11A465 and mostly on 14G61 (a 48 kHz
         * frame clock made 11A465's lock sound play at 1.09x). */
        for (int i = 0; i < 2; i++) {
            DeviceState *port = qdev_new(TYPE_S5L8930_I2S);
            qdev_prop_set_bit(port, "mca", true);
            qdev_prop_set_uint32(port, "frame-rate", 44100);
            qdev_prop_set_bit(port, "audio-out", i == 0);
            qdev_prop_set_bit(port, "audio-in", i == 1);
            object_property_set_link(OBJECT(port), "mic-port", OBJECT(codec_port), &error_abort);
            qdev_prop_set_uint8(port, "port", 6 + i);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(port), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(port), 0, 0x34196000 + i * 0x1000);
        }
    }
    for (int i = 0; i < 3; i++) {
        DeviceState *dev = qdev_new("a6.i2c");
        s->i2c[i] = (A6I2C *)dev;
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x33200000 + i * 0x100000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qemu_allocate_irq(a6_irq, s, 18 + i));
    }
    s->ap_off_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6_ap_cut, s);
    /* the PMU's clock and the agent's time sync agree on a pinned date */
    int64_t clock_offset = s->rtc_epoch ? (int64_t)s->rtc_epoch - ipod_agent_rtc_now() : 0;
    ipod_agent_set_clock_offset(s->agent, clock_offset);
    if (b->pmu == 0x1881) {
        s->pmu = DEVICE(i2c_slave_new(TYPE_S5L8940_D1881, b->pmu_address));
        object_property_set_int(OBJECT(s->pmu), "clock-offset", clock_offset, &error_fatal);
        i2c_slave_realize_and_unref(I2C_SLAVE(s->pmu), s->i2c[0]->bus,
                                    &error_fatal);
        qdev_connect_gpio_out(
            s->pmu, 0, qemu_irq_invert(qdev_get_gpio_in(gpio, b->pmu_irq)));
    } else {
        s->pmu = DEVICE(i2c_slave_new("a6.d1972-registers", b->pmu_address));
        qdev_prop_set_uint32(s->pmu, "chip", b->pmu);
        object_property_set_int(OBJECT(s->pmu), "clock-offset", clock_offset, &error_fatal);
        i2c_slave_realize_and_unref(I2C_SLAVE(s->pmu), s->i2c[0]->bus,
                                    &error_fatal);
        qdev_connect_gpio_out(s->pmu, 0, qdev_get_gpio_in(gpio, b->pmu_irq));
        qdev_connect_gpio_out_named(s->pmu, "ap-power", 0,
                                    qemu_allocate_irq(a6_ap_power, s, 0));
    }
    /* The DT has the motor twice, as the iPhone 4's do by version (ipad1.c): channel 1 of the SoC's PWM, the S5L8920X's
     * block, and the PMU's PWM, which raises the driver's enable. */
    if (b->vibrator_enable) {
        DeviceState *pwm = sysbus_create_simple("s5l8920.pwm", 0x33500000, NULL);
        qdev_connect_gpio_out(pwm, 1, ios_vibrator_line(OBJECT(machine)));
        qdev_connect_gpio_out(gpio, b->vibrator_enable, ios_vibrator_line(OBJECT(machine)));
    }
    if (b != &board_n42) {
        if (b->a5) {
            i2c_slave_create_simple(s->i2c[0]->bus, TYPE_CS42L63, 0x4a);
        }
        i2c_slave_create_simple(s->i2c[b->als_i2c]->bus,
                                TYPE_S5L8930_TSL2581, b->als_address);
    }
    /*
     * The accelerometer and the AP3GDL, mounted as the DT's orientation rows say. The iPhone 5's AP3DSH reads through
     * the LIS331DLH, which keeps the pose; its own address is one no driver looks at.
     */
    I2CSlave *accel = i2c_slave_new(TYPE_LIS302DL, 0x19);
    qdev_prop_set_uint8(DEVICE(accel), "whoami", 0x32);
    qdev_prop_set_string(DEVICE(accel), "dt-orientation", b->accel_dt);
    qdev_prop_set_bit(DEVICE(accel), "flip-z", true);
    i2c_slave_realize_and_unref(accel, s->i2c[2]->bus, &error_fatal);
    lis302dl_apply_orientation(LIS302DL(accel), 1);
    lis302dl_add_controls(LIS302DL(accel), OBJECT(s));
    LIS302DL(accel)->motion = true;
    if (b->compass_dt) {
        I2CSlave *compass = i2c_slave_new(TYPE_S5L8930_AK8975, b->compass_address);
        qdev_prop_set_string(DEVICE(compass), "dt-orientation", b->compass_dt);
        i2c_slave_realize_and_unref(compass, s->i2c[1]->bus, &error_fatal);
        s5l8930_ak8973_set_accel(DEVICE(compass), LIS302DL(accel));
        object_property_add_alias(OBJECT(s), "compass-heading", OBJECT(compass), "heading");
    }
    if (b->accel_ap3dsh) {
        I2CSlave *ap3dsh = i2c_slave_new(TYPE_S5L8930_L3G4200D, 0x1d);
        qdev_prop_set_uint8(DEVICE(ap3dsh), "whoami", 0x3f);
        i2c_slave_realize_and_unref(ap3dsh, s->i2c[1]->bus, &error_fatal);
        s5l8930_l3g_set_accel(DEVICE(ap3dsh), LIS302DL(accel));
        qdev_connect_gpio_out(DEVICE(ap3dsh), 0, qdev_get_gpio_in(gpio, 0x1e));
        qdev_connect_gpio_out(DEVICE(ap3dsh), 1, qdev_get_gpio_in(gpio, 0xe4));
    }
    I2CSlave *gyro = i2c_slave_new(TYPE_S5L8930_L3G4200D, b->gyro_address);
    qdev_prop_set_string(DEVICE(gyro), "dt-orientation", b->gyro_dt);
    i2c_slave_realize_and_unref(gyro, s->i2c[b->accel_ap3dsh ? 0 : 2]->bus, &error_fatal);
    s5l8930_l3g_set_accel(DEVICE(gyro), LIS302DL(accel));
    for (int i = 0; i < 2; i++) {
        /* AppleAP3GDL runs from 5.x on: a line left floating reads as an interrupt that never ends */
        qdev_connect_gpio_out(DEVICE(gyro), i, qdev_get_gpio_in(gpio, b->gyro_irq[i]));
    }
    if (b == &board_n42) {
        i2c_slave_create_simple(s->i2c[0]->bus, "a6.backlight-registers", 0x63);
    }
    for (unsigned i = 0; i < b->speaker_amps; i++) {
        I2CSlave *amp = i2c_slave_new("cs35l19", 0x40 + i);
        qdev_prop_set_bit(DEVICE(amp), "trace-regs", true);
        i2c_slave_realize_and_unref(amp, s->i2c[0]->bus, &error_fatal);
    }
    if (b->tristar_irq) {
        /* Original N42 DT: i2c0/tristar reg=0x1a, GPIO31, native cfg204:
         * active-high level interrupt. An absent accessory has no pending
         * status. The GPIO model's default high is appropriate for older
         * active-low devices only. */
        I2CSlave *tristar = i2c_slave_new("a6.tristar-registers", 0x1a);
        i2c_slave_realize_and_unref(tristar, s->i2c[0]->bus, &error_fatal);
        s5l8930_gpio_set_rest_level(gpio, b->tristar_irq, false);
        qdev_connect_gpio_out(DEVICE(tristar), 0,
                              qdev_get_gpio_in(gpio, b->tristar_irq));
    }
    /* N42's DT advertises the A4 PHY and S5L8900 device-controller
     * compatibility strings, at 36000000/36100000 and IRQ11. Reuse
     * qemu-ios's existing OTG and built-in host, including enumeration
     * and the normal USB charging-current grant (not just VBUS). */
    DeviceState *usb = qdev_new(TYPE_IPOD_TOUCH_USB_PHYS);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(usb), 0, 0x36000000);
    uint32_t hwcfg[] = {0, 0x7a8f60d0, 0x082000e8, 0x01f08024};
    usb = ipod_touch_init_usb_otg(qemu_allocate_irq(a6_irq, s, 11), hwcfg);
    synopsys_usb_state *otg = S5L8900USBOTG(usb);
    synopsys_usb_set_tcp_addr(otg, s->usb_tcp_addr);
    otg->builtin_host = !otg->server_host;
    otg->host_charge = true;
    otg->withhold_charge = false;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
    memory_region_add_subregion(memory, 0x36100000, &otg->iomem);
    /* The baseband's native UART2 TX platform function polls the UART
     * status before publishing. Reuse the existing Samsung UART model
     * with no external endpoint; an absent modem supplies no RX bytes. */
    if (!b->a5) {
        exynos4210_uart_create(0x32700000, 256, 2, NULL,
                               qemu_allocate_irq(a6_irq, s, 0x17), true);
    }
    /* N42's native DT usb-complex range starts at 0x36100000:
     * EHCI child +0x300000, OHCI children +0x400000/+0x500000.
     * Reuse qemu-ios's existing A4 host-controller models. */
    DeviceState *host;
    host = qdev_new(TYPE_EXYNOS4210_EHCI);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(host), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(host), 0, 0x36400000);
    sysbus_connect_irq(SYS_BUS_DEVICE(host), 0,
                       qemu_allocate_irq(a6_irq, s, 12));
    if (b->wlan_ehci) {
        /* the iPad 3's second complex, for the Wi-Fi alone: usb-bus.1. The keyboard's is usb-bus.0 on every board. */
        host = qdev_new(TYPE_EXYNOS4210_EHCI);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(host), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(host), 0, b->wlan_ehci);
        sysbus_connect_irq(SYS_BUS_DEVICE(host), 0,
                           qemu_allocate_irq(a6_irq, s, b->wlan_ehci_irq));
    }
    s->hsic_bus = &SYS_BUS_EHCI(host)->ehci.bus;
    qemu_add_machine_init_done_notifier(&a6_remote_wake_notifier);
    if (b->modem_ready) {
        s5l8930_gpio_set_rest_level(gpio, b->modem_ready, false);
        qdev_connect_gpio_out(gpio, b->modem_host_ready,
                              qemu_allocate_irq(a6_hsic_ready, s, 0));
    }
    if (!b->wlan_port) {
        a6_init_sdio_wifi(s);
    } else {
        s5l8930_gpio_set_rest_level(gpio, b->wlan_ready, false);
        qdev_connect_gpio_out(gpio, b->wlan_host_ready,
                              qemu_allocate_irq(a6_hsic_ready, s, 1));
        qdev_connect_gpio_out_named(
            s->pmu, "gpio", b->edp ? 3 : 10,
            qemu_allocate_irq(a6_wlan_reset, s, 0));
    }
    /* The 4S's modem is an MDM6610, which nothing here models. */
    if (s->baseband && b->hsic_modem) {
        DeviceState *bb = qdev_new(TYPE_IOS_BASEBAND);
        USBDevice *modem = USB_DEVICE(qdev_new("usb-mdm9x15"));

        object_property_set_int(OBJECT(bb), "answer-delay-ms", 1000,
                                &error_fatal);
        object_property_set_str(OBJECT(bb), "smsc", "+10000000000",
                                &error_fatal);
        object_property_set_bool(OBJECT(bb), "gps", true, &error_fatal);
        object_property_set_uint(OBJECT(bb), "rtc-epoch", s->rtc_epoch,
                                 &error_fatal);
        object_property_add_child(OBJECT(s), "baseband-modem", OBJECT(bb));
        qdev_realize_and_unref(bb, NULL, &error_fatal);
        s->baseband_usb = DEVICE(modem);
        object_property_set_link(OBJECT(modem), "baseband", OBJECT(bb),
                                 &error_fatal);
        object_property_set_bool(OBJECT(modem), "managed-power", true,
                                 &error_fatal);
        qdev_prop_set_string(DEVICE(modem), "port", "2");
        object_property_add_child(OBJECT(s), "baseband-usb", OBJECT(modem));
        /* Original N42 DT: PMU GPIO2 supplies the modem; GPIO25.4
         * releases active-low reset; GPIO5.5 is active-low reset detect
         * (10A405 resetDetectInterrupt reports a reset on its falling edge). */
        qdev_connect_gpio_out_named(
            s->pmu, "gpio", 2,
            qdev_get_gpio_in_named(DEVICE(modem), "power", 0));
        /* nRESET is open-drain: input mode releases the pull-up. */
        qdev_connect_gpio_out_named(gpio, "pad", 204,
                                    qemu_irq_invert(qdev_get_gpio_in_named(
                                        DEVICE(modem), "reset", 0)));
        qdev_connect_gpio_out_named(DEVICE(modem), "device-ready", 0,
                                    qdev_get_gpio_in(gpio, 211));
        s5l8930_gpio_set_rest_level(gpio, 45, false);
        qdev_connect_gpio_out_named(
            DEVICE(modem), "reset-detect", 0,
            qemu_irq_invert(qdev_get_gpio_in(gpio, 45)));
        usb_realize_and_unref(modem, s->hsic_bus, &error_fatal);
        /* N42's /dev/cu.debug is the modem UART, not the boot console
         * on UART6. ETL bootstraps the H5 control link here, while the
         * same modem exposes its auxiliary QMI/data channels on HSIC. */
        /* The native UART driver reports16-byte FIFOs (80a4c2ac),
         * unlike the256-byte UARTs used by the older Bluetooth board. */
        modem_uart = qdev_new("exynos4210.uart");
        qdev_prop_set_bit(modem_uart, "s5l8720-irq", true);
        /* As with the existing M68 UART modem, this bounded virtual
         * peer accepts AP writes and holds clear-to-send asserted. */
        qdev_prop_set_bit(modem_uart, "cts", true);
        qdev_prop_set_chr(modem_uart, "chardev",
                          mdm9x15_chardev(DEVICE(modem)));
        qdev_prop_set_uint32(modem_uart, "channel", 1);
        qdev_prop_set_uint32(modem_uart, "rx-size", 16);
        qdev_prop_set_uint32(modem_uart, "tx-size", 16);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(modem_uart), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(modem_uart), 0, 0x32600000);
        sysbus_connect_irq(SYS_BUS_DEVICE(modem_uart), 0,
                           qemu_allocate_irq(a6_irq, s, 0x16));
    }
    for (int i = 0; i < 2; i++) {
        host = qdev_new(TYPE_SYSBUS_OHCI);
        qdev_prop_set_uint32(host, "num-ports", 1);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(host), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(host), 0, 0x36500000 + i * 0x100000);
        sysbus_connect_irq(SYS_BUS_DEVICE(host), 0,
                           qemu_allocate_irq(a6_irq, s, 13 + i));
    }
    /* N42AP's boot-console is UART6, N94AP's UART0 as the A4's. */
    exynos4210_uart_create(0x32500000 + b->console_uart * 0x100000, 256,
                           b->console_uart, serial_hd(0),
                           qemu_allocate_irq(a6_irq, s, 21 + b->console_uart),
                           true);
    if (b->a5) {
        /* The debug port and Bluetooth's, with nothing on them: their
         * drivers panic without a FIFO to read. */
        exynos4210_uart_create(0x32600000, 256, 1, NULL,
                               qemu_allocate_irq(a6_irq, s, 22), true);
        exynos4210_uart_create(0x32800000, 256, 3, NULL,
                               qemu_allocate_irq(a6_irq, s, 24), true);
    }
    /* Original N42 10A405 DT: UART5 +02a00000, IRQ26, and child
     * gas-gauge,bq27540|gas-gauge,hdq. Reuse the same UART/HDQ wire
     * protocol and 16-byte FIFO as the older qemu-ios boards.
     * Capacity is an explicit virtual 1440mAh fixture, not a measured
     * N42 pack's calibrated data-flash contents. */
    s->gauge = qemu_chardev_new(NULL, TYPE_CHARDEV_S5L8930_HDQ, NULL, NULL,
                                &error_fatal);
    s5l8930_hdq_set_capacity(s->gauge, b->battery_mah);
    s5l8930_hdq_set_battery(s->gauge, 100, true);
    exynos4210_uart_create(0x32a00000, 16, 5, s->gauge,
                           qemu_allocate_irq(a6_irq, s, 26), true);
    for (int i = 0; !b->a5 && i < 2; i++) {
        DeviceState *timers = qdev_new(TYPE_OR_IRQ);
        qdev_prop_set_uint16(timers, "num-lines", 2);
        qdev_realize_and_unref(timers, NULL, &error_fatal);
        qdev_connect_gpio_out(DEVICE(s->cpu[i]), GTIMER_PHYS,
                              qdev_get_gpio_in(timers, 0));
        qdev_connect_gpio_out(DEVICE(s->cpu[i]), GTIMER_VIRT,
                              qdev_get_gpio_in(timers, 1));
        qdev_connect_gpio_out(timers, 0,
                              qdev_get_gpio_in(DEVICE(s->cpu[i]), ARM_CPU_FIQ));
    }
    DeviceState *cdma = qdev_new(TYPE_S5L8930_CDMA);
    qdev_prop_set_uint64(cdma, "dram-base", A6_RAM_BASE);
    qdev_prop_set_uint64(cdma, "dram-size", s->board->ram_size);
    /* N42 UART0..6 retain URXH +0x24 at their A6 MMIO addresses. An
     * unconnected UART RX must wait for bytes, as on the older boards. */
    qdev_prop_set_uint64(cdma, "uart-base", 0x32500000);
    qdev_prop_set_uint32(cdma, "uart-ports", 7);
    /* Original N42 CDMA v5: max-channel 0x2b, IRQs 51..93. */
    qdev_prop_set_uint32(cdma, "num-channels", s->board->cdma_channels);
    qdev_prop_set_uint8(cdma, "version", b->cdma_version);
    qdev_prop_set_bit(cdma, "nand-file-aes", true);
    /* AppleKeyStore derives its keys with it (5.x on the A5, 6.0 to 9.x on the A6) and waits forever. */
    qdev_prop_set_bit(cdma, "skg-probe", true);
    qdev_prop_set_uint32(cdma, "paced-base", 0x34190000);
    qdev_prop_set_uint32(cdma, "paced-ports", b->a5 ? 4 : 8);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(cdma), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(cdma), 0, 0x37000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(cdma), 1, 0x37800000);
    for (int i = 1; i < s->board->cdma_channels; i++)
        sysbus_connect_irq(SYS_BUS_DEVICE(cdma), i,
                           qemu_allocate_irq(a6_irq, s, 50 + i));
    if (modem_uart) {
        /* Match the existing Samsung UART/CDMA receive path used by the
         * older boards. N42's UART1 descriptor names URXH32600024. Kick
         * outside the UART callback because CDMA reads re-enter the UART. */
        QEMUBH *kick = qemu_bh_new(a6_uart_cdma_kick, cdma);

        s5l8930_cdma_set_source(cdma, 0x32600024, 4, a6_uart_rx_avail, NULL);
        sysbus_connect_irq(SYS_BUS_DEVICE(modem_uart), 2,
                           qemu_allocate_irq(a6_uart_rxdma, kick, 0));
    }
    DeviceState *nand_store = qdev_new(TYPE_S5L8930_IOP);
    if (s->nand)
        qdev_prop_set_string(nand_store, "nand", s->nand);
    if (s->ppn) {
        qdev_prop_set_uint32(nand_store, "nand-id", 0x014e5050);
        qdev_prop_set_uint8(nand_store, "nand-ce-mask", 1);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(nand_store), &error_fatal);
    DeviceState *fmi = qdev_new(TYPE_S5L8930_H2FMI);
    qdev_prop_set_uint64(fmi, "mmio-base", 0x31200000);
    qdev_prop_set_bit(fmi, "explicit-start", true);
    qdev_prop_set_bit(fmi, "ppn", s->ppn);
    object_property_set_link(OBJECT(fmi), "cdma", OBJECT(cdma), &error_abort);
    object_property_set_link(OBJECT(fmi), "iop", OBJECT(nand_store),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(fmi), &error_fatal);
    for (int i = 0; i < 2; i++) {
        sysbus_mmio_map(SYS_BUS_DEVICE(fmi), i, 0x31200000 + i * 0x100000);
        sysbus_connect_irq(SYS_BUS_DEVICE(fmi), i,
                           qemu_allocate_irq(a6_irq, s, 33 + i));
    }
    /* Separate IOP address space: shared DRAM uses the firmware's c0000000
     * window. A Cortex-A9 runs its instructions; which core it is isn't known. */
    memory_region_init(&s->iop_mem, OBJECT(s), "a6.iop-memory", 1ULL << 32);
    memory_region_init_alias(&s->iop_dram, OBJECT(s), "a6.iop-dram", &s->ram, 0,
                             s->board->ram_size);
    memory_region_add_subregion(&s->iop_mem, 0xc0000000, &s->iop_dram);
    memory_region_init_alias(&s->iop_phys_dram, OBJECT(s),
                             "a6.iop-physical-dram", &s->ram, 0, s->board->ram_size);
    memory_region_add_subregion(&s->iop_mem, A6_RAM_BASE, &s->iop_phys_dram);
    memory_region_init_alias(&s->iop_periph, OBJECT(s), "a6.iop-peripherals",
                             memory, 0x30000000, 0x10000000);
    memory_region_add_subregion(&s->iop_mem, 0x30000000, &s->iop_periph);
    Object *iop = object_new(ARM_CPU_TYPE_NAME("cortex-a9"));
    s->iop_cpu = ARM_CPU(iop);
    s->iop_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6_iop_timer_expired, s);
    object_property_set_link(iop, "memory", OBJECT(&s->iop_mem), &error_abort);
    object_property_set_bool(iop, "start-powered-off", true, &error_abort);
    qdev_realize(DEVICE(iop), NULL, &error_fatal);
    object_unref(iop);
    memory_region_init_io(&s->iop_ctrl, OBJECT(s), &a6_iop_ops, s,
                          "a6.iop-control", 0x1000);
    memory_region_add_subregion_overlap(memory, 0x3f300000, &s->iop_ctrl, 1);
    memory_region_init_alias(&s->iop_private, OBJECT(s),
                             "a6.iop-private-control", &s->iop_ctrl, 0, 0x1000);
    memory_region_add_subregion(&s->iop_mem, 0x10040000, &s->iop_private);
    a6_ae2_init(s, memory);
    /* The video encoder and decoder, at the same place on every board from the A5 to the A6X (DT vxe, vxd). An
     * absent one answers its driver nothing, and mediaserverd waits in the kernel for it. */
    sysbus_create_simple("img.topaz-hp", 0x38000000,
                         qemu_allocate_irq(a6_irq, s, 48));
    sysbus_create_simple("s5l8920.vxd", 0x38100000,
                         qemu_allocate_irq(a6_irq, s, 50));
    if (s->camera) {
        DeviceState *isp_dart =
            sysbus_create_simple(TYPE_S5L8930_DART, 0x3a400000, NULL);
        DeviceState *isp = qdev_new("apple-h4-isp");
        ios_camera_add_file(OBJECT(s));
        qdev_prop_set_bit(isp, "vga-front", b->a5);
        qdev_prop_set_bit(isp, "hd-back", b == &board_k93);
        object_property_set_link(OBJECT(isp), "dart", OBJECT(isp_dart),
                                 &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(isp), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(isp), 0, 0x3a000000);
        sysbus_connect_irq(SYS_BUS_DEVICE(isp), 0,
                           qemu_allocate_irq(a6_irq, s, 7));
    }
    /* H5P shares the pipe's UI address/stride, packet FIFO and basic CLCD ENVID/size registers with H3. */
    DeviceState *display = qdev_new(TYPE_S5L8930_DISPLAY);
    qdev_prop_set_bit(display, "h5p", true);
    qdev_prop_set_bit(display, "h4p", b->a5 && !b->edp);   /* the A5's, not the A5X's */
    /* the last 9 MiB of DRAM but the PRAM's, where iBoot puts it */
    qdev_prop_set_uint64(display, "fb-base",
                         A6_RAM_BASE + b->ram_size -
                             (b->edp ? 16 : 9) * MiB);
    qdev_prop_set_uint16(display, "width", b->width);
    qdev_prop_set_uint16(display, "height", b->height);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(display), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(display), 0, 0x3a100000);
    sysbus_mmio_map(SYS_BUS_DEVICE(display), 1, 0x39200000);
    if (b->a5) {
        /* DT rgbout and tv-out: the second display's own pipe, control
         * block and SDO, as on the A4, and nothing of the panel's. */
        sysbus_mmio_map(SYS_BUS_DEVICE(display), 3, 0x3a200000);
        sysbus_mmio_map(SYS_BUS_DEVICE(display), 4, 0x39400000);
        sysbus_mmio_map(SYS_BUS_DEVICE(display), 5, 0x39600000);
        sysbus_connect_irq(SYS_BUS_DEVICE(display), 2,
                           qemu_allocate_irq(a6_irq, s, 44));
    } else {
        /* N42 clcd/dma-channels names channel 40's destination explicitly
         * as 3a20103c. Route that DMA FIFO aperture to the same pipe command
         * FIFO the AP accesses at 3a10103c. Other offsets in the DMA aperture
         * remain unmodeled rather than aliasing an unqualified register bank. */
        memory_region_init_alias(
            &s->display_dma_fifo, OBJECT(s), "a6.display-dma-fifo",
            sysbus_mmio_get_region(SYS_BUS_DEVICE(display), 0), 0x103c, 4);
        memory_region_add_subregion_overlap(memory, 0x3a20103c,
                                            &s->display_dma_fifo, 1);
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(display), 0,
                       qemu_allocate_irq(a6_irq, s, 43));
    sysbus_connect_irq(SYS_BUS_DEVICE(display), 1,
                       qemu_allocate_irq(a6_irq, s, 42));
    if (!b->edp) {
    /* Original N42 DT: Samsung DSIM-1, four lanes, first reg window
     * 0x39500000, IRQ 41. The native AppleSamsungMIPIDSIController uses
     * the shared STATUS/CLKCTRL/PKTHDR register contract. The second
     * DT window (0x3f110000) is the separate, unmodeled SAC block. */
    DeviceState *dsi = qdev_new(TYPE_IPOD_TOUCH_MIPI_DSI);
    IPOD_TOUCH_MIPI_DSI(dsi)->hs_clock_at_reset = true;
    qdev_prop_set_uint32(dsi, "lanes", 4);
    qdev_prop_set_uint32(dsi, "panel-id", b->panel_id);
    qdev_prop_set_uint32(dsi, "panel-id-len", 4);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dsi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dsi), 0, 0x39500000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dsi), 0,
                       qemu_allocate_irq(a6_irq, s, 41));
    }
    /* Original N42 scaler/dart-nrt compatibility includes the shared
     * Samsung M2 and S5L8930 DART interfaces. Mapper-scaler uses SIDs 2/3;
     * the existing scaler model consumes SID 2. Its reported 0x20007 is
     * the implemented virtual block version, not a measured N42 value. */
    DeviceState *dart =
        sysbus_create_simple(TYPE_S5L8930_DART, 0x38b00000, NULL);
    /* N42's two JPEG providers retain the Samsung codec interface and
     * share mapper-jpeg (streams 0/1) on dart-nrt. */
    for (unsigned i = 0; i < 2 && b->jpeg_irq[i]; i++) {
        DeviceState *jpeg = qdev_new("s5l8920.jpeg");
        qdev_prop_set_uint32(jpeg, "dart-sid", i);
        qdev_prop_set_uint32(jpeg, "version", b->jpeg_version);
        s5l8920_jpeg_set_iommu(jpeg, a6_jpeg_xlate, dart);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(jpeg), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(jpeg), 0, b->jpeg_base[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(jpeg), 0,
                           qemu_allocate_irq(a6_irq, s, b->jpeg_irq[i]));
    }
    /* Both DT siblings are named "scaler": retain their distinct reg,
     * interrupt and device_type properties. Native HAL objects confirm
     * scaler0 at 0x38300000 and scaler1 at 0x38400000. Both providers
     * reference the same mapper-scaler (streams 2/3). */
    for (unsigned i = 0; i < 2; i++) {
        DeviceState *scaler = sysbus_create_simple(
            "ipodtouch.scaler", b->scaler_base[i],
            qemu_allocate_irq(a6_irq, s, 9 + i));
        ipod_scaler_set_iommu(scaler, a6_scaler_xlate, dart, 2);
        ipod_scaler_set_version(scaler, 0x20007);
    }
    qemu_register_reset(a6_reset, s);
    qemu_register_powerdown_notifier(&a6_powerdown_notifier);
}

static char *a6_get_kboot(Object *obj, Error **errp)
{
    return g_strdup(S5L8950_MACHINE(obj)->kboot);
}
static void a6_set_kboot(Object *obj, const char *path, Error **errp)
{
    S5L8950State *s = S5L8950_MACHINE(obj);
    g_free(s->kboot);
    s->kboot = g_strdup(path);
}
static char *a6_get_nand(Object *obj, Error **errp)
{
    return g_strdup(S5L8950_MACHINE(obj)->nand);
}
static void a6_set_nand(Object *obj, const char *path, Error **errp)
{
    S5L8950State *s = S5L8950_MACHINE(obj);
    g_free(s->nand);
    s->nand = g_strdup(path);
}
static char *a6_get_usb_tcp_addr(Object *obj, Error **errp)
{
    return g_strdup(S5L8950_MACHINE(obj)->usb_tcp_addr);
}
static void a6_set_usb_tcp_addr(Object *obj, const char *value, Error **errp)
{
    S5L8950State *s = S5L8950_MACHINE(obj);
    g_free(s->usb_tcp_addr);
    s->usb_tcp_addr = g_strdup(value);
}
static char *a6_get_restore_image(Object *obj, Error **errp)
{
    return g_strdup(S5L8950_MACHINE(obj)->restore_image);
}
static void a6_set_restore_image(Object *obj, const char *path, Error **errp)
{
    S5L8950State *s = S5L8950_MACHINE(obj);
    g_free(s->restore_image);
    s->restore_image = g_strdup(path);
}
static bool a6_get_ppn(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->ppn;
}
static void a6_set_ppn(Object *obj, bool value, Error **errp)
{
    S5L8950_MACHINE(obj)->ppn = value;
}
static bool a6_get_camera(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->camera;
}
static void a6_set_camera(Object *obj, bool value, Error **errp)
{
    S5L8950_MACHINE(obj)->camera = value;
}
static bool a6_get_baseband(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->baseband;
}
static void a6_set_baseband(Object *obj, bool value, Error **errp)
{
    S5L8950_MACHINE(obj)->baseband = value;
}
/* N42's original DT buttons functions use GPIO 0/1/2/3 for menu, hold,
 * volume up and volume down, respectively. All have active-low flags.
 * This drives the external pads through the GPIO controller; the original
 * button driver handles debounce, interrupts and lock/wake behavior.
 * Home/Hold also latch PMU event bits; the deep AP power cycle remains
 * separate from these awake GPIO pads. */
void s5l8950_press_button(IPodTouchButton button, bool down)
{
    S5L8950State *s = (S5L8950State *)object_dynamic_cast(
        OBJECT(qdev_get_machine()), TYPE_S5L8950_MACHINE);

    if (!s || !s->gpio || (unsigned)button >= ARRAY_SIZE(s->board->buttons)) {
        return;
    }
    bool was_down = s->button_down[button];
    s->button_down[button] = down;
    if (down && !was_down && s->pmu &&
        (button == IPOD_TOUCH_BUTTON_HOME ||
         button == IPOD_TOUCH_BUTTON_POWER)) {
        if (s->board->pmu == 0x1881) {
            qemu_irq_pulse(qdev_get_gpio_in_named(
                s->pmu, "button", button == IPOD_TOUCH_BUTTON_POWER));
        } else {
            a6_pmu_button(s->pmu, button == IPOD_TOUCH_BUTTON_POWER);
        }
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, s->board->buttons[button]), !down);
}

static bool a6_get_button_home(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->button_down[IPOD_TOUCH_BUTTON_HOME];
}

static void a6_set_button_home(Object *obj, bool value, Error **errp)
{
    s5l8950_press_button(IPOD_TOUCH_BUTTON_HOME, value);
}

/* The shared models' A6 behavior, on this machine only: every other board keeps what it was qualified with. */
static GlobalProperty a6_device_defaults[] = {
    { "exynos4210.uart", "a6-serial", "on" },
    { TYPE_S5L8930_CDMA, "a6", "on" },
    { "s5l8920.vxd", "a6", "on" },
    { TYPE_EXYNOS4210_EHCI, "skip-idle-periodic-qh", "on" },
};

static void a6_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    compat_props_add(mc->compat_props, a6_device_defaults, G_N_ELEMENTS(a6_device_defaults));
    gles_host_class_init(klass);
    mc->desc = board_n42.desc;
    mc->init = a6_init;
    mc->reset = a6_machine_reset;
    mc->default_cpu_type = board_n42.cpu_type;
    /* QEMU counts the storage IOP alongside the two application cores. */
    /* Two application CPUs, the ISP IOP, and the optional AE2 audio CPU.
     * MTTCG reserves one translation context per advertised maximum CPU. */
    mc->default_cpus = 4;
    mc->max_cpus = 4;
    /* the two cores spin on each other's locks against the timebase */
    mc->clock_waits_for_vcpus = true;
    mc->minimum_page_bits = 12;   /* the CPUs never map a page under 4K */
    mc->default_ram_size = board_n42.ram_size;
    object_class_property_add_str(klass, "kboot", a6_get_kboot, a6_set_kboot);
    object_class_property_add_str(klass, "nand", a6_get_nand, a6_set_nand);
    object_class_property_add_str(klass, "usb-tcp-addr", a6_get_usb_tcp_addr,
                                  a6_set_usb_tcp_addr);
    object_class_property_set_description(klass, "usb-tcp-addr",
        "the host USB bridge the device-mode core dials (host:port or a unix socket path); unset: the built-in host");
    object_class_property_add_bool(klass, "ppn", a6_get_ppn, a6_set_ppn);
    object_class_property_add_bool(klass, "camera", a6_get_camera,
                                   a6_set_camera);
    object_class_property_add_bool(klass, "baseband", a6_get_baseband,
                                   a6_set_baseband);
    object_class_property_add_bool(klass, "button-home", a6_get_button_home,
                                   a6_set_button_home);
    object_class_property_add_str(klass, "restore-image", a6_get_restore_image,
                                  a6_set_restore_image);
}
static void a6_set_agent_request(Object *obj, const char *value, Error **errp)
{
    int error = ipod_agent_submit(S5L8950_MACHINE(obj)->agent, value);
    if (error) {
        error_setg(errp, "%s", ipod_agent_submit_error(error));
    }
}
static void a6_cancel_agent_request(Object *obj, const char *value,
                                    Error **errp)
{
    ipod_agent_cancel(S5L8950_MACHINE(obj)->agent, value);
}
static char *a6_get_agent_result(Object *obj, Error **errp)
{
    return ipod_agent_take_result(S5L8950_MACHINE(obj)->agent);
}
static char *a6_get_agent_status(Object *obj, Error **errp)
{
    return g_strdup(ipod_agent_status(S5L8950_MACHINE(obj)->agent,
                                      qemu_clock_get_ms(QEMU_CLOCK_REALTIME)));
}
static bool a6_get_quiet_boot(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->quiet_boot;
}

static void a6_set_quiet_boot(Object *obj, bool value, Error **errp)
{
    S5L8950_MACHINE(obj)->quiet_boot = value;
}

static void a6_instance_init(Object *obj)
{
    S5L8950State *s = S5L8950_MACHINE(obj);
    s->board = &board_n42;
    object_property_add_bool(obj, "quiet-boot", a6_get_quiet_boot,
                             a6_set_quiet_boot);
    /* -M ...,rtc-epoch=N: the PMU clock reads N (Unix seconds) at power-on and runs on; 0 is the host's */
    object_property_add_uint64_ptr(obj, "rtc-epoch", &s->rtc_epoch, OBJ_PROP_FLAG_READWRITE);
    guest_pkg_init(&S5L8950_MACHINE(obj)->pkg, obj);
    guest_pb_init(&S5L8950_MACHINE(obj)->pb, obj, "iphone5");
    S5L8950_MACHINE(obj)->agent = ipod_agent_new();
    ipod_agent_publish(S5L8950_MACHINE(obj)->agent);
    object_property_add_str(obj, "agent-request", NULL, a6_set_agent_request);
    object_property_add_str(obj, "agent-cancel", NULL, a6_cancel_agent_request);
    object_property_add_str(obj, "agent-result", a6_get_agent_result, NULL);
    object_property_add_str(obj, "agent-status", a6_get_agent_status, NULL);
}
static void a6_instance_finalize(Object *obj)
{
    ipod_agent_publish(NULL);
    ipod_agent_free(S5L8950_MACHINE(obj)->agent);
    timer_free(S5L8950_MACHINE(obj)->ap_off_timer);
}

static GlobalProperty a5_device_defaults[] = {
    /* iOS 5's spin lock gives up by the sum of the times since it began, one a round of 1,024 WFEs, not by the
     * last: with a WFE of no length that is some 2 ms, less than the host may hold the other vCPU up. */
    { TYPE_ARM_CPU, "wfe-ms", "1" },
    { "usb-bcm-hsic", "chip", "0x4330" },
    { "usb-bcm-hsic", "module", "M=UNO3 P=N94 V=m" },
};

static void a5_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    compat_props_add(mc->compat_props, a5_device_defaults,
                     G_N_ELEMENTS(a5_device_defaults));
    compat_props_add(mc->compat_props, a6_device_defaults,
                     G_N_ELEMENTS(a6_device_defaults));
    mc->desc = board_n94.desc;
    mc->default_cpu_type = board_n94.cpu_type;
    mc->default_ram_size = board_n94.ram_size;
}

static void a5_instance_init(Object *obj)
{
    S5L8950_MACHINE(obj)->board = &board_n94;
}

static bool k93_get_wifi(Object *obj, Error **errp)
{
    return S5L8950_MACHINE(obj)->wifi;
}

static void k93_set_wifi(Object *obj, bool value, Error **errp)
{
    S5L8950_MACHINE(obj)->wifi = value;
}

static char *k93_get_wifi_mac(Object *obj, Error **errp)
{
    return g_strdup_printf(MAC_FMT, MAC_ARG(S5L8950_MACHINE(obj)->wifi_mac.a));
}

static void k93_set_wifi_mac(Object *obj, const char *value, Error **errp)
{
    if (net_parse_macaddr(S5L8950_MACHINE(obj)->wifi_mac.a, value) < 0) {
        error_setg(errp, "wifi-mac must be a MAC address");
    }
}

static void k93_class_init(ObjectClass *klass, const void *data)
{
    a5_class_init(klass, data);     /* a class's compat_props aren't its parent's */
    MACHINE_CLASS(klass)->desc = board_k93.desc;
    object_class_property_add_bool(klass, "wifi", k93_get_wifi, k93_set_wifi);
    object_class_property_add_str(klass, "wifi-mac", k93_get_wifi_mac, k93_set_wifi_mac);
}

static void k93_instance_init(Object *obj)
{
    S5L8950State *s = S5L8950_MACHINE(obj);

    s->board = &board_k93;
    s->wifi = true;
    s->wifi_mac = (MACAddr){ { 0x02, 0x00, 0x00, 0x93, 0x00, 0x01 } };  /* synthetic, locally administered */
}

static void a5x_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    static GlobalProperty defaults[] = {
        { "usb-bcm-hsic", "chip", "0x4330" },
        /* Mike, "J1/J2" in every driver from 9B176 on; "P=J1" comes only later */
        { "usb-bcm-hsic", "module", "P=J2" },
    };

    compat_props_add(mc->compat_props, a6_device_defaults,
                     G_N_ELEMENTS(a6_device_defaults));
    compat_props_add(mc->compat_props, defaults, G_N_ELEMENTS(defaults));
    mc->desc = board_j1.desc;
    mc->default_cpu_type = board_j1.cpu_type;
    mc->default_ram_size = board_j1.ram_size;
}

static void a5x_instance_init(Object *obj)
{
    S5L8950_MACHINE(obj)->board = &board_j1;
}

static const TypeInfo a5x_machine = {
    .name = TYPE_S5L8945_MACHINE,
    .parent = TYPE_S5L8950_MACHINE,
    .class_init = a5x_class_init,
    .instance_init = a5x_instance_init,
};

static void a6x_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    static GlobalProperty defaults[] = {
        { "usb-bcm-hsic", "module", "M=HEIN V=u" },
    };

    compat_props_add(mc->compat_props, a6_device_defaults,
                     G_N_ELEMENTS(a6_device_defaults));
    compat_props_add(mc->compat_props, defaults, G_N_ELEMENTS(defaults));
    mc->desc = board_p101.desc;
    mc->default_cpu_type = board_p101.cpu_type;
    mc->default_ram_size = board_p101.ram_size;
}

static void a6x_instance_init(Object *obj)
{
    S5L8950_MACHINE(obj)->board = &board_p101;
}

static const TypeInfo a6x_machine = {
    .name = TYPE_S5L8955_MACHINE,
    .parent = TYPE_S5L8950_MACHINE,
    .class_init = a6x_class_init,
    .instance_init = a6x_instance_init,
};

static const TypeInfo a5_machine = {
    .name = TYPE_S5L8940_MACHINE,
    .parent = TYPE_S5L8950_MACHINE,
    .class_init = a5_class_init,
    .instance_init = a5_instance_init,
};

static const TypeInfo k93_machine = {
    .name = TYPE_K93_MACHINE,
    .parent = TYPE_S5L8940_MACHINE,
    .class_init = k93_class_init,
    .instance_init = k93_instance_init,
};

static const TypeInfo a6_machine = {
    .name = TYPE_S5L8950_MACHINE,
    .parent = TYPE_MACHINE,
    .interfaces = arm_machine_interfaces,
    .instance_size = sizeof(S5L8950State),
    .class_init = a6_class_init,
    .instance_init = a6_instance_init,
    .instance_finalize = a6_instance_finalize,
};
static void a6_register_types(void)
{
    type_register_static(&a6_machine);
    type_register_static(&a5_machine);
    type_register_static(&k93_machine);
    type_register_static(&a5x_machine);
    type_register_static(&a6x_machine);
}
type_init(a6_register_types)
