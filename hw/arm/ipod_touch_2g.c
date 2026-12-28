#include "qemu/osdep.h"
#include "hw/arm/machines-qom.h"
#include "hw/arm/it_iboot.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/boot.h"
#include "system/address-spaces.h"
#include "hw/misc/unimp.h"
#include "hw/core/irq.h"
#include "system/system.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "hw/core/platform-bus.h"
#include "hw/block/flash.h"
#include "hw/core/qdev-clock.h"
#include "hw/arm/exynos4210.h"
#include "hw/arm/ipod_touch_2g.h"
#include "hw/arm/guest-services/gles.h"
#include "hw/arm/ipod_touch_pcf50633_pmu.h"
#include "target/arm/cpregs.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/multiprocessing.h"
#include "qemu/error-report.h"
#include "net/util.h"
#include "ui/input.h"
#include "ui/clipboard.h"
#include "trace.h"
#include "hw/trace-printf.h"

// The D1759 PMU raises this GPIO IRQ when a wake button (hold/menu) is pressed.
// It lands in the same GPIO interrupt group the button code already drives.
#define PMU_WAKE_IRQ 0x61

/*
 * ARM1176 c7 whole-cache maintenance and the c15 peripheral port remap, which the CPU model doesn't define: nothing
 * to model, so no state (a .fieldoffset here would be an offset into CPUARMState, not into this machine).
 */
#define IT2G_CP_NOP(p_name, p_crn, p_crm, p_op2)                                \
    {                                                                          \
        .cp = 15, .name = p_name, .opc1 = 0, .crn = p_crn, .crm = p_crm,       \
        .opc2 = p_op2, .access = PL1_RW, .state = ARM_CP_STATE_AA32,           \
        .type = ARM_CP_NOP | ARM_CP_OVERRIDE,                                  \
    }

const int S5L8900_GPIO_IRQS[5] = { S5L8900_GPIO_G0_IRQ, S5L8900_GPIO_G1_IRQ, S5L8900_GPIO_G2_IRQ, S5L8900_GPIO_G3_IRQ, S5L8900_GPIO_G4_IRQ };

static MemoryRegion *allocate_ram(MemoryRegion *top, const char *name,
                                  uint32_t addr, uint32_t size)
{
    MemoryRegion *sec = g_new(MemoryRegion, 1);
    memory_region_init_ram(sec, NULL, name, size, &error_fatal);
    memory_region_add_subregion(top, addr, sec);
    return sec;
}

static const char *const n72_security_profiles[] = {
    [N72_SECURITY_RETAIL] = "retail",
    [N72_SECURITY_SECURE_DEVELOPMENT] = "secure-development",
    [N72_SECURITY_INSECURE_DEVELOPMENT] = "insecure-development",
};

static char *ipod_touch_get_security_profile(Object *obj, Error **errp)
{
    return g_strdup(n72_security_profiles[IPOD_TOUCH_MACHINE(obj)->security_profile]);
}

static void ipod_touch_set_security_profile(Object *obj, const char *value,
                                            Error **errp)
{
    IPodTouchMachineState *s = IPOD_TOUCH_MACHINE(obj);
    if (s->cpu) {
        error_setg(errp, "security-profile must be set before the machine starts");
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(n72_security_profiles); i++) {
        if (!strcmp(value, n72_security_profiles[i])) {
            s->security_profile = i;
            return;
        }
    }
    error_setg(errp, "security-profile must be retail, secure-development, "
               "or insecure-development");
}

/* Unit ECID is a board input. Stock ROM/iBSS reads the immutable fuse words;
 * no descriptor or guest-memory identity is fabricated here. */
static void ipod_touch_get_ecid(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    uint64_t value = IPOD_TOUCH_MACHINE(obj)->ecid;
    visit_type_uint64(v, name, &value, errp);
}

static void ipod_touch_set_ecid(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    IPodTouchMachineState *s = IPOD_TOUCH_MACHINE(obj);
    uint64_t value;
    if (s->cpu) {
        error_setg(errp, "ecid must be set before the machine starts");
        return;
    }
    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    if (value >= (1ULL << 42)) {
        error_setg(errp, "S5L8720 ECID must fit its 42 fuse bits");
        return;
    }
    s->ecid = value;
    s->ecid_explicit = true;
}

/* The BCM card's factory identity is separate from NOR/NVRAM. Old
 * AppleBCM4325 drivers read its CISTPL_FUNCE MAC before firmware bring-up. */
static char *ipod_touch_get_wifi_mac(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (!nms->wifi_mac_explicit) {
        return g_strdup("");
    }
    const uint8_t *m = nms->wifi_mac;
    return g_strdup_printf("%02x:%02x:%02x:%02x:%02x:%02x",
                           m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ipod_touch_set_wifi_mac(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    uint8_t mac[6];
    if (nms->cpu) {
        error_setg(errp, "wifi-mac must be set before the machine starts");
        return;
    }
    if (net_parse_macaddr(mac, value) < 0) {
        error_setg(errp, "wifi-mac must be a MAC address");
        return;
    }
    memcpy(nms->wifi_mac, mac, sizeof(mac));
    nms->wifi_mac_explicit = true;
}

static char *ipod_touch_get_bt_mac(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (!nms->bt_mac_explicit) {
        return g_strdup("");
    }
    const uint8_t *m = nms->bt_mac;
    return g_strdup_printf("%02x:%02x:%02x:%02x:%02x:%02x",
                           m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ipod_touch_set_bt_mac(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    uint8_t mac[6];
    if (nms->cpu) {
        error_setg(errp, "bt-mac must be set before the machine starts");
        return;
    }
    if (net_parse_macaddr(mac, value) < 0) {
        error_setg(errp, "bt-mac must be a MAC address");
        return;
    }
    memcpy(nms->bt_mac, mac, sizeof(mac));
    nms->bt_mac_explicit = true;
}

static void ipod_touch_get_osk(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    bool value = IPOD_TOUCH_MACHINE(obj)->osk_enabled;
    visit_type_bool(v, name, &value, errp);
}

static void ipod_touch_set_osk(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (nms->cpu) {
        error_setg(errp, "osk must be set before the machine starts");
        return;
    }
    bool value;
    if (visit_type_bool(v, name, &value, errp)) {
        nms->osk_enabled = value;
    }
}

static char *ipod_touch_get_direct_iboot(Object *obj, Error **errp)
{
    return g_strdup(IPOD_TOUCH_MACHINE(obj)->direct_iboot);
}

static void ipod_touch_set_direct_iboot(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (nms->cpu) {
        error_setg(errp, "direct-iboot must be set before the machine starts");
        return;
    }
    if (strlen(value) >= sizeof(nms->direct_iboot)) {
        error_setg(errp, "direct-iboot path is too long");
        return;
    }
    g_strlcpy(nms->direct_iboot, value, sizeof(nms->direct_iboot));
}

static char *ipod_touch_get_gid_blobs(Object *obj, Error **errp)
{
    return g_strdup(IPOD_TOUCH_MACHINE(obj)->gid_blobs);
}

static void ipod_touch_set_gid_blobs(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);

    if (strlen(value) >= sizeof(nms->gid_blobs)) {
        error_setg(errp, "gid-blobs path is too long");
        return;
    }
    g_autofree char *data = NULL;
    g_autoptr(GError) error = NULL;
    gsize size;
    if (!g_file_get_contents(value, &data, &size, &error)) {
        error_setg(errp, "gid-blobs: cannot read '%s': %s", value, error->message);
        return;
    }
    if (!ipod_touch_aes_set_gid_blobs((const uint8_t *)data, size)) {
        error_setg(errp, "gid-blobs: '%s' is not a list of 64-byte KBAG || IV-key records", value);
        return;
    }
    g_strlcpy(nms->gid_blobs, value, sizeof(nms->gid_blobs));
}

static char *ipod_touch_get_aes_uid(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->aes_mode_readback ? "hardware" : nms->aes_uid_engine ? "engine" : "legacy");
}

static void ipod_touch_set_aes_uid(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);

    if (strcmp(value, "hardware") && strcmp(value, "engine") && strcmp(value, "legacy")) {
        error_setg(errp, "aes-uid must be 'hardware', 'engine' or 'legacy'");
        return;
    }
    nms->aes_mode_readback = !strcmp(value, "hardware");
    nms->aes_uid_engine = nms->aes_mode_readback || !strcmp(value, "engine");
    ipod_touch_aes_set_uid_engine(nms->aes_uid_engine);
    ipod_touch_aes_set_mode_readback(nms->aes_mode_readback);
}

static char *ipod_touch_get_panel(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return nms->panel_w ? g_strdup_printf("%ux%u", nms->panel_w, nms->panel_h) : g_strdup("");
}

/* "panel=WxH": a panel of another size than the shipped 320x480 (issue #21). */
static void ipod_touch_set_panel(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    unsigned w, h;
    char end;
    if (nms->cpu) {
        error_setg(errp, "panel must be set before the machine starts");
        return;
    }
    /* 511 rows: the S5L8720 window size the kernel programs keeps 9 bits of
     * height (320x568 came back as 320x56 and UIKit laid out 56 rows). */
    if (sscanf(value, "%ux%u%c", &w, &h, &end) != 2 || w < 64 || h < 64 || w > 1024 || h > 511 || (w & 1)) {
        error_setg(errp, "panel must be WxH (even width 64..1024, height 64..511)");
        return;
    }
    nms->panel_w = w;
    nms->panel_h = h;
}

static char *ipod_touch_get_direct_llb(Object *obj, Error **errp)
{
    return g_strdup(IPOD_TOUCH_MACHINE(obj)->direct_llb);
}

static void ipod_touch_set_direct_llb(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (nms->cpu) {
        error_setg(errp, "direct-llb must be set before the machine starts");
        return;
    }
    if (strlen(value) >= sizeof(nms->direct_llb)) {
        error_setg(errp, "direct-llb path is too long");
        return;
    }
    g_strlcpy(nms->direct_llb, value, sizeof(nms->direct_llb));
}

/* The host's date for guest code patched to ask for it. Nothing here does, but the register is in the saved state. */
static uint64_t host_gmt_seconds(CPUARMState *env, const ARMCPRegInfo *ri)
{
    return (uint64_t)(uint32_t)time(NULL);
}
static void host_gmt_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t v)
{
    /* read-only clock source; ignore writes */
}

static const ARMCPRegInfo it2g_cp_reginfo_tcg[] = {
    IT2G_CP_NOP("DCIALL", 7, 6, 0),
    IT2G_CP_NOP("PPMRR", 15, 2, 4),
    IT2G_CP_NOP("DCCIALL", 7, 14, 0),
    IT2G_CP_NOP("DCCALL", 7, 10, 0),
    { .cp = 15, .name = "QEMU_CALL", .opc1 = 3, .crn = 15, .crm = 15, .opc2 = 0,
      .access = PL0_RW, .state = ARM_CP_STATE_AA32,
      .type = ARM_CP_IO | ARM_CP_NO_RAW | ARM_CP_RAISES_EXC, /* gles_guest_rw */
      .readfn = qemu_call_status, .writefn = qemu_call },
    { .cp = 15, .name = "HOST_GMT_SECONDS",
      .opc0 = 0, .opc1 = 3, .crn = 15, .crm = 15, .opc2 = 1,
      .access = PL0_RW, .state = ARM_CP_STATE_AA32, .type = ARM_CP_IO,
      .readfn = host_gmt_seconds, .writefn = host_gmt_write },
};

static void ipod_touch_cpu_setup(MachineState *machine, MemoryRegion **sysmem, ARMCPU **cpu, AddressSpace **nsas)
{
    Object *cpuobj = object_new(machine->cpu_type);
    *cpu = ARM_CPU(cpuobj);
    CPUState *cs = CPU(*cpu);

    *sysmem = get_system_memory();

    object_property_set_link(cpuobj, "memory", OBJECT(*sysmem), &error_abort);

    object_property_set_bool(cpuobj, "has_el3", false, NULL);

    object_property_set_bool(cpuobj, "has_el2", false, NULL);

    object_property_set_bool(cpuobj, "realized", true, &error_fatal);

    *nsas = cpu_get_address_space(cs, ARMASIdx_NS);

    define_arm_cp_regs(*cpu, it2g_cp_reginfo_tcg);

    object_unref(cpuobj);
}

/* All boot-image callers share bounds/error handling: never jump into a
 * missing image or spill an oversized image into the next hardware window. */
static size_t ipod_touch_stage_boot_image(IPodTouchMachineState *nms,
                                         const char *path, hwaddr base,
                                         size_t capacity, Error **errp)
{
    g_autofree char *data = NULL;
    g_autoptr(GError) error = NULL;
    gsize size;

    if (!g_file_get_contents(path, &data, &size, &error)) {
        error_setg(errp, "Cannot read boot image '%s': %s", path, error->message);
        return 0;
    }
    if (!size || size > capacity) {
        error_setg(errp, "Boot image '%s' must contain 1..%zu bytes (got %zu)",
                   path, capacity, size);
        return 0;
    }
    if (address_space_write(nms->nsas, base, MEMTXATTRS_UNSPECIFIED,
                            data, size) != MEMTX_OK) {
        error_setg(errp, "Cannot stage boot image '%s' at 0x%" HWADDR_PRIx,
                   path, base);
        return 0;
    }
    return size;
}

/*
 * Put the boot ROM back at the reset vector, on every reset: "vrom" is RAM at address 0, which is also the exception
 * vector page, so the running guest has overwritten it by then.
 */
static void ipod_touch_load_bootrom(IPodTouchMachineState *nms)
{
    ipod_touch_stage_boot_image(nms, nms->bootrom_path, VROM_MEM_BASE,
                                0x20000, &error_fatal);
}

/*
 * direct-iboot and direct-llb: enter a decrypted iBoot (or LLB, which then finds iBoot staged) instead of the boot
 * ROM, which checks signatures. The images are raw, and load at the address their vector table holds at 0x20:
 * 0x0ff00000 for iBoot (IBOOT_MEM_BASE), 0x22000000 for LLB.
 */
#define LLB_LOAD_BASE 0x22000000

/*
 * boot-args: the kernel command line, handed over by iBoot itself.
 *
 * Release iBoots ignore the boot-args variable: they format
 * gBootArgs.commandLine with snprintf(commandLine, 0x100, "%s ", "") (7E18:
 * "gBootArgs.commandLine = [ ]"). The literal-pool slot holding that format's
 * address is found by pattern (it_iboot_find_boot_args_format, every n72 iBoot
 * 2.1.1 .. 4.2.1) and pointed at commandLine itself, filled with the
 * arguments, '%' doubled, so snprintf copies them onto themselves and iBoot
 * hands the kernel exactly them (the idea is Martijn de Vos's). commandLine is iBoot BSS, cleared when it starts,
 * so both are written before each NAND read iBoot makes; reads made from
 * anywhere else (LLB, the kernel) are left alone. Empty boot-args leaves
 * iBoot's own empty command line.
 */
#define BOOT_ARGS_CMDLINE_LEN   256
#define IBOOT_SCAN_PA_START     0x0ff00000u
#define IBOOT_SCAN_LEN          0x00040000u   /* the n72 iBoot image and its BSS */

static const char *ipod_touch_requested_boot_args(IPodTouchMachineState *nms)
{
    return nms->boot_args[0] ? nms->boot_args : NULL;
}

/* `args` with every '%' doubled, as the format snprintf reads: false if it doesn't fit `out`. */
static bool boot_args_as_format(const char *args, char *out, size_t size)
{
    size_t n = 0;

    for (; *args; args++) {
        if (n + (*args == '%' ? 2 : 1) >= size) {
            return false;
        }
        if (*args == '%') {
            out[n++] = '%';
        }
        out[n++] = *args;
    }
    out[n] = '\0';
    return true;
}

static void ipod_touch_boot_args_before_nand_read(Notifier *notifier, void *data)
{
    IPodTouchMachineState *nms = container_of(notifier, IPodTouchMachineState,
                                             boot_args_nand_read);
    const char *args = ipod_touch_requested_boot_args(nms);
    uint32_t pc = nms->cpu->env.regs[15];
    char format[BOOT_ARGS_CMDLINE_LEN] = { 0 };
    uint8_t slot[4];

    if (!args || pc - IBOOT_SCAN_PA_START >= IBOOT_SCAN_LEN) {
        return;
    }
    if (!nms->boot_args_format) {
        g_autofree uint8_t *image = g_try_malloc(IBOOT_SCAN_LEN);
        if (!image) {
            return;
        }
        cpu_physical_memory_read(IBOOT_SCAN_PA_START, image, IBOOT_SCAN_LEN);
        nms->boot_args_format = it_iboot_find_boot_args_format(
            image, IBOOT_SCAN_LEN, IBOOT_SCAN_PA_START, &nms->boot_args_command_line);
        if (!nms->boot_args_format) {
            warn_report_once("boot-args: this iBoot's command-line format was not found; "
                             "the kernel gets iBoot's own command line");
            return;
        }
    }
    boot_args_as_format(args, format, sizeof(format));   /* the setter checked it fits */
    stl_le_p(slot, nms->boot_args_command_line);
    cpu_physical_memory_write(nms->boot_args_format, slot, sizeof(slot));
    cpu_physical_memory_write(nms->boot_args_command_line, format, sizeof(format));
}

static void ipod_touch_load_direct_boot(IPodTouchMachineState *nms)
{
    const char *iboot_path = nms->direct_iboot[0] ? nms->direct_iboot : NULL;
    const char *llb_path = nms->direct_llb[0] ? nms->direct_llb : NULL;
    size_t fsize;

    if (llb_path) {
        fsize = ipod_touch_stage_boot_image(nms, llb_path, LLB_LOAD_BASE,
                                            SRAM1_MEM_BASE - LLB_LOAD_BASE,
                                            &error_fatal);
        fprintf(stderr, "[IT_DIRECT] staged LLB '%s' (%llu bytes) at 0x%08x\n",
                llb_path, (unsigned long long)fsize, LLB_LOAD_BASE);
    }

    if (iboot_path) {
        fsize = ipod_touch_stage_boot_image(nms, iboot_path, IBOOT_MEM_BASE,
                                            0x100000, &error_fatal);
        fprintf(stderr, "[IT_DIRECT] staged iBoot '%s' (%llu bytes) at 0x%08x\n",
                iboot_path, (unsigned long long)fsize, IBOOT_MEM_BASE);
        /*
         * iBoot's miu_init reads SYSIC[0x44] bits[31:24] as the boot security
         * epoch and panics ("Epoch Mismatch") unless it equals the epoch baked
         * into the image: 3 for iBoot-596 (3.0), 4 for 636 on. The boot chain
         * we skip would have latched it, so the SYSIC model synthesizes the
         * byte on read from the staged image's own value (see
         * ipod_touch_sysic_read()).
         */
        nms->sysic->epoch = it_iboot_epoch(nms->nsas, IBOOT_MEM_BASE, fsize);
        if (!nms->sysic->epoch) {
            warn_report_once("direct-iboot: no security epoch found in '%s'; "
                             "iBoot will panic \"Epoch Mismatch\"", iboot_path);
        }
    }
}

static void ipod_touch_cpu_reset(void *opaque)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE((MachineState *)opaque);
    ARMCPU *cpu = nms->cpu;
    CPUState *cs = CPU(cpu);
    bool resume = nms->resume_boot;

    nms->resume_boot = false;
    nms->boot_args_format = 0;
    if (!resume) {
        /* Across a hibernate the guest's side of these lives on in DRAM. */
        ipod_agent_reset(nms->agent);
        guest_pkg_reset(&nms->pkg);
        gles_host_set_debug(nms->gles_debug);
        gles_host_reset();
    }
    cpu_reset(cs);
    /* The remap comes out of reset showing the ROM; drop the DRAM alias now,
     * before the ROM is staged through the address space into its place. */
    memory_region_set_enabled(&nms->dram_at_zero, false);
    ipod_touch_load_bootrom(nms);

    /* A wake runs the real chain even when the cold boot substituted iBoot:
     * the ROM loads LLB from NOR, and LLB is what resumes the kernel. */
    if (nms->direct_iboot[0] && !resume) {
        /* Boot-chain substitution: enter the decrypted iBoot directly, skipping
         * the bootrom + LLB signature/personalization checks. */
        ipod_touch_load_direct_boot(nms);
        cpu_set_pc(CPU(cpu), nms->direct_llb[0] ? LLB_LOAD_BASE : IBOOT_MEM_BASE);
        return;
    }

    cpu_set_pc(CPU(cpu), VROM_MEM_BASE);
}

/*
 * The PMU's AP rail. Off (hibernate): the CPU stops where the kernel parked it.
 * On (a wake): the SoC takes a power-on reset into its boot ROM, DRAM intact.
 */
static void ipod_touch_ap_power(void *opaque, int n, int on)
{
    IPodTouchMachineState *nms = opaque;

    if (on) {
        nms->resume_boot = true;
        if (nms->sdio_state) {
            nms->sdio_state->ap_waking = true;
        }
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        arm_set_cpu_off(arm_cpu_mp_affinity(nms->cpu));
    }
}

static void ipod_touch_remap(void *opaque, int n, int dram)
{
    IPodTouchMachineState *nms = opaque;

    memory_region_set_enabled(&nms->dram_at_zero, dram);
}

static void ipod_touch_memory_setup(MachineState *machine, MemoryRegion *sysmem, AddressSpace *nsas)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(machine);

    MemoryRegion *insecure = allocate_ram(sysmem, "insecure_ram",
                                          INSECURE_RAM_MEM_BASE, 0x3000000);
    allocate_ram(sysmem, "secure_ram", SECURE_RAM_MEM_BASE, 0x4B04000);
    allocate_ram(sysmem, "iboot", IBOOT_MEM_BASE, 0x100000);
    allocate_ram(sysmem, "llb", LLB_LOAD_BASE, 0x100000);
    allocate_ram(sysmem, "sram1", SRAM1_MEM_BASE, 0x100000);
    allocate_ram(sysmem, "framebuffer", FRAMEBUFFER_MEM_BASE, 0x400000);
    allocate_ram(sysmem, "edgeic", EDGEIC_MEM_BASE, 0x1000);
    sysbus_create_simple("ipodtouch.swi", SWI_MEM_BASE, NULL);

    /* The bootrom itself is (re)staged by ipod_touch_load_bootrom(), which also
     * runs on every reset -- see the note there. */
    allocate_ram(sysmem, "vrom", 0x0, 0x20000);
    ipod_touch_load_bootrom(nms);
    /* ponytail: the remap shows DRAM over the ROM's 128 KiB window only; the
     * resume trampoline needs 0xb0 bytes. Widen if a guest reads further. */
    memory_region_init_alias(&nms->dram_at_zero, NULL, "dram-at-zero", insecure,
                             0, 0x20000);
    memory_region_set_enabled(&nms->dram_at_zero, false);
    memory_region_add_subregion_overlap(sysmem, VROM_MEM_BASE, &nms->dram_at_zero, 1);
}

static char *ipod_touch_get_bootrom_path(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->bootrom_path);
}

static void ipod_touch_set_bootrom_path(Object *obj, const char *value, Error **errp)
{
    gboolean bootrom_exists = g_file_test(value, G_FILE_TEST_EXISTS);
    if(!bootrom_exists) {
        error_report("bootrom at path \"%s\" must exist", value);
        exit(1);
    }
    
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    g_strlcpy(nms->bootrom_path, value, sizeof(nms->bootrom_path));
}

static char *ipod_touch_get_nor_path(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->nor_path);
}

static void ipod_touch_set_nor_path(Object *obj, const char *value, Error **errp)
{
    gboolean nor_exists = g_file_test(value, G_FILE_TEST_EXISTS);
    if(!nor_exists) {
        error_report("NOR at path \"%s\" must exist", value);
        exit(1);
    }

    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    g_strlcpy(nms->nor_path, value, sizeof(nms->nor_path));
}

static char *ipod_touch_get_nor_rw(Object *obj, Error **errp)
{
    return g_strdup(IPOD_TOUCH_MACHINE(obj)->nor_rw_path);
}

static void ipod_touch_set_nor_rw(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *s = IPOD_TOUCH_MACHINE(obj);
    if (s->cpu) {
        error_setg(errp, "nor-rw must be configured before the machine starts");
    } else if (strlen(value) >= sizeof(s->nor_rw_path)) {
        error_setg(errp, "nor-rw path is too long");
    } else {
        g_strlcpy(s->nor_rw_path, value, sizeof(s->nor_rw_path));
    }
}

static bool ipod_touch_get_wifi(Object *obj, Error **errp)
{
    return IPOD_TOUCH_MACHINE(obj)->wifi;
}

static void ipod_touch_set_wifi(Object *obj, bool value, Error **errp)
{
    IPodTouchMachineState *s = IPOD_TOUCH_MACHINE(obj);
    if (s->cpu) {
        error_setg(errp, "wifi host bridge must be set before the machine starts");
        return;
    }
    s->wifi = value;
}

static char *ipod_touch_get_boot_args(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->boot_args);
}

static void ipod_touch_set_boot_args(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (nms->cpu) {
        error_setg(errp, "boot-args must be set before the machine starts");
        return;
    }
    char format[BOOT_ARGS_CMDLINE_LEN];
    if (!boot_args_as_format(value, format, sizeof(format))) {
        error_setg(errp, "boot-args exceeds the kernel's 255-byte command line "
                   "(each %% counts twice)");
        return;
    }
    g_strlcpy(nms->boot_args, value, sizeof(nms->boot_args));
}

static char *ipod_touch_get_nand_path(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->nand_path);
}

static void ipod_touch_set_nand_path(Object *obj, const char *value, Error **errp)
{
    /*
     * Either a directory of .page files or a packed image
     * (imgtools/pack_nand.py). The packed form is one mapping instead of an
     * fopen/fread/fclose per 4 KB the guest reads, which is what makes this
     * usable on a phone.
     */
    if (!g_file_test(value, G_FILE_TEST_IS_DIR) &&
        !g_file_test(value, G_FILE_TEST_IS_REGULAR)) {
        error_report("no NAND at \"%s\": expected a page directory or a "
                     "packed image", value);
        exit(1);
    }
    
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    g_strlcpy(nms->nand_path, value, sizeof(nms->nand_path));
}

static char *ipod_touch_get_nand_overlay(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->nand_overlay);
}

static void ipod_touch_set_nand_overlay(Object *obj, const char *value, Error **errp)
{
    /* Create the overlay directory (and its cs0..cs3 subdirs) on demand so the
     * user only has to name a path. Writes land here; the base 'nand' image is
     * never modified. */
    if (g_mkdir_with_parents(value, 0755) != 0 &&
        !g_file_test(value, G_FILE_TEST_IS_DIR)) {
        error_report("NAND overlay at path \"%s\" could not be created", value);
        exit(1);
    }

    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    g_strlcpy(nms->nand_overlay, value, sizeof(nms->nand_overlay));
}

static char *ipod_touch_get_usb_tcp_addr(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    return g_strdup(nms->usb_tcp_addr);
}

static void ipod_touch_set_usb_tcp_addr(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    g_strlcpy(nms->usb_tcp_addr, value, sizeof(nms->usb_tcp_addr));
}

static bool ipod_touch_get_usb_attached(Object *obj, Error **errp)
{
    return IPOD_TOUCH_MACHINE(obj)->usb_attached;
}

static void ipod_touch_set_usb_attached(Object *obj, bool value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    nms->usb_attached = value;
    if (nms->pmu_state) {
        pcf50633_set_usb_cable(nms->pmu_state, value);
    }
}

static void ipod_touch_get_battery_level(Object *obj, Visitor *v, const char *name,
                                        void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (nms->pmu_state) pcf50633_update_battery(nms->pmu_state);
    unsigned counts = nms->pmu_state ? nms->pmu_state->adc_values[4] : nms->battery_adc;
    int64_t value = pcf50633_level_for_adc(counts);
    visit_type_int(v, name, &value, errp);
}

static void ipod_touch_set_battery_level(Object *obj, Visitor *v, const char *name,
                                        void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    int64_t value;
    if (!visit_type_int(v, name, &value, errp)) {
        return;
    }
    if (value < 0 || value > 100) {
        error_setg(errp, "battery-level must be between 0 and 100");
        return;
    }
    nms->battery_adc = pcf50633_adc_for_level(value);
    if (nms->pmu_state) {
        pcf50633_set_battery_level(nms->pmu_state, value);
    }
}

static void ipod_touch_get_battery_drain(Object *obj, Visitor *v, const char *name,
                                        void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    double value = nms->pmu_state ? nms->pmu_state->drain_rate : nms->battery_drain;
    visit_type_number(v, name, &value, errp);
}

static void ipod_touch_set_battery_drain(Object *obj, Visitor *v, const char *name,
                                        void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    double value;
    if (!visit_type_number(v, name, &value, errp)) return;
    if (!isfinite(value) || value < 0 || value > 100) {
        error_setg(errp, "battery-drain must be between 0 and 100 percent per minute");
        return;
    }
    nms->battery_drain = value;
    if (nms->pmu_state) pcf50633_set_battery_drain(nms->pmu_state, value);
}

static char *ipod_touch_get_battery_charging(Object *obj, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    unsigned mode = nms->pmu_state ? nms->pmu_state->charging_mode : nms->battery_charging;
    return g_strdup(mode == 1 ? "on" : mode == 2 ? "off" : "auto");
}

static void ipod_touch_set_battery_charging(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    unsigned mode;
    if (!strcmp(value, "auto")) {
        mode = 0;
    } else if (!strcmp(value, "on")) {
        mode = 1;
    } else if (!strcmp(value, "off")) {
        mode = 2;
    } else {
        error_setg(errp, "battery-charging must be auto, on or off");
        return;
    }
    nms->battery_charging = mode;
    if (nms->pmu_state) {
        pcf50633_set_charging_mode(nms->pmu_state, mode);
    }
}

/*
 * Accelerometer controls on the machine, whose QOM path is stable (the i2c device is parented to its bus):
 *   qom-set path=/machine property=accel-orientation value=3   (1-6, UIDeviceOrientation)
 *   qom-set path=/machine property=accel-shake value=true
 */
static double ipod_touch_accel_angle(IPodTouchMachineState *nms, bool pitch)
{
    if (nms->lis302dl_state) {
        return (pitch ? nms->lis302dl_state->pitch_mdeg :
                        nms->lis302dl_state->roll_mdeg) / 1000.0;
    }
    return pitch ? nms->accel_pitch : nms->accel_roll;
}

static bool ipod_touch_accel_flat(IPodTouchMachineState *nms)
{
    return nms->lis302dl_state ? nms->lis302dl_state->flat_pose : nms->accel_flat;
}

static void ipod_touch_get_accel_angle(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    double value = ipod_touch_accel_angle(IPOD_TOUCH_MACHINE(obj), !strcmp(name, "accel-pitch"));
    visit_type_number(v, name, &value, errp);
}

static void ipod_touch_set_accel_angle(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    double value;
    if (!visit_type_number(v, name, &value, errp)) return;
    if (!isfinite(value) || value < -180 || value > 180) {
        error_setg(errp, "%s must be finite and between -180 and 180 degrees", name);
        return;
    }
    nms->accel_pitch = ipod_touch_accel_angle(nms, true);
    nms->accel_roll = ipod_touch_accel_angle(nms, false);
    nms->accel_flat = ipod_touch_accel_flat(nms);
    if (!strcmp(name, "accel-pitch")) nms->accel_pitch = value;
    else nms->accel_roll = value;
    if (nms->lis302dl_state) lis302dl_apply_attitude(nms->lis302dl_state,
        nms->accel_pitch, nms->accel_roll, nms->accel_flat);
}

static char *ipod_touch_get_accel_pose(Object *obj, Error **errp)
{
    return g_strdup(ipod_touch_accel_flat(IPOD_TOUCH_MACHINE(obj)) ? "flat" : "upright");
}

static void ipod_touch_set_accel_pose(Object *obj, const char *value, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    if (strcmp(value, "flat") && strcmp(value, "upright")) {
        error_setg(errp, "accel-pose must be upright or flat");
        return;
    }
    nms->accel_pitch = ipod_touch_accel_angle(nms, true);
    nms->accel_roll = ipod_touch_accel_angle(nms, false);
    nms->accel_flat = !strcmp(value, "flat");
    if (nms->lis302dl_state) lis302dl_apply_attitude(nms->lis302dl_state,
        nms->accel_pitch, nms->accel_roll, nms->accel_flat);
}

static void ipod_touch_get_accel_orientation(Object *obj, Visitor *v, const char *name,
                                             void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    int64_t val = nms->lis302dl_state ? nms->lis302dl_state->orientation : 0;
    visit_type_int(v, name, &val, errp);
}

static void ipod_touch_set_accel_orientation(Object *obj, Visitor *v, const char *name,
                                             void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    int64_t val;
    if (!visit_type_int(v, name, &val, errp)) {
        return;
    }
    if (nms->lis302dl_state) {
        lis302dl_apply_orientation(nms->lis302dl_state, (uint32_t)val);
    }
}

static void ipod_touch_get_accel_axis(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    LIS302DLState *s = IPOD_TOUCH_MACHINE(obj)->lis302dl_state;
    char axis = name[strlen(name) - 1];
    int64_t value = s ? (axis == 'x' ? s->base_x : axis == 'y' ? s->base_y : s->base_z) : 0;
    visit_type_int(v, name, &value, errp);
}

static void ipod_touch_set_accel_axis(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    int64_t val;
    if (!visit_type_int(v, name, &val, errp)) {
        return;
    }
    /* name is "accel-x" / "accel-y" / "accel-z" */
    if (nms->lis302dl_state) {
        lis302dl_set_axis_value(nms->lis302dl_state, name[strlen(name) - 1], (int)CLAMP(val, -128, 127));
    }
}

static void ipod_touch_set_accel_shake(Object *obj, Visitor *v, const char *name,
                                       void *opaque, Error **errp)
{
    IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(obj);
    bool val;
    if (!visit_type_bool(v, name, &val, errp)) {
        return;
    }
    if (val && nms->lis302dl_state) {
        lis302dl_shake(nms->lis302dl_state);
    }
}


static void ipod_touch_set_agent_request(Object *obj, const char *value, Error **errp)
{
    int error = ipod_agent_submit(IPOD_TOUCH_MACHINE(obj)->agent, value);
    if (error) {
        error_setg(errp, "%s", ipod_agent_submit_error(error));
    }
}

static void ipod_touch_cancel_agent_request(Object *obj, const char *value, Error **errp)
{
    ipod_agent_cancel(IPOD_TOUCH_MACHINE(obj)->agent, value);
}

static char *ipod_touch_get_agent_result(Object *obj, Error **errp)
{
    return ipod_agent_take_result(IPOD_TOUCH_MACHINE(obj)->agent);
}

static char *ipod_touch_get_agent_status(Object *obj, Error **errp)
{
    return g_strdup(ipod_agent_status(IPOD_TOUCH_MACHINE(obj)->agent,
                                     qemu_clock_get_ms(QEMU_CLOCK_REALTIME)));
}

static char *ipod_touch_get_gles_rejects(Object *obj, Error **errp)
{
    return gles_host_rejects();
}

static bool ipod_touch_get_gles_debug(Object *obj, Error **errp)
{
    return IPOD_TOUCH_MACHINE(obj)->gles_debug;
}

static void ipod_touch_set_gles_debug(Object *obj, bool value, Error **errp)
{
    IPOD_TOUCH_MACHINE(obj)->gles_debug = value;
    gles_host_set_debug(value);
}

static void ipod_touch_instance_finalize(Object *obj)
{
    ipod_agent_publish(NULL);
    ipod_agent_free(IPOD_TOUCH_MACHINE(obj)->agent);
}

/* Read-only physical display observation; dark pixels are not power-off. */
static bool ipod_touch_get_display_sleeping(Object *obj, Error **errp)
{
    return lcd_backlight_is_off();
}

static void ipod_touch_instance_init(Object *obj)
{
    object_property_add_bool(obj, "display-sleeping", ipod_touch_get_display_sleeping, NULL);
    object_property_set_description(obj, "display-sleeping",
        "Guest-controlled LCD backlight is off; not PMU standby or shutdown");
    IPOD_TOUCH_MACHINE(obj)->agent = ipod_agent_new();
    /* -M ...,rtc-epoch=N: the PMU clock reads N (Unix seconds) at power-on and runs on; 0 is the host's */
    object_property_add_uint64_ptr(obj, "rtc-epoch", &IPOD_TOUCH_MACHINE(obj)->rtc_epoch, OBJ_PROP_FLAG_READWRITE);
    ipod_agent_publish(IPOD_TOUCH_MACHINE(obj)->agent);
    object_property_add_str(obj, "agent-request", NULL, ipod_touch_set_agent_request);
    object_property_add_str(obj, "agent-cancel", NULL, ipod_touch_cancel_agent_request);
    object_property_add_str(obj, "agent-result", ipod_touch_get_agent_result, NULL);
    object_property_add_str(obj, "agent-status", ipod_touch_get_agent_status, NULL);
    object_property_add_str(obj, "gles-rejects", ipod_touch_get_gles_rejects, NULL);
    object_property_set_description(obj, "gles-rejects",
        "Every refusal the GL bridge made so far, one NAME<tab>COUNT per line");
    object_property_add_bool(obj, "gles-debug", ipod_touch_get_gles_debug, ipod_touch_set_gles_debug);
    object_property_set_description(obj, "gles-debug",
        "Paint what the GL bridge refuses magenta instead of black (default off; tests turn it on)");

    object_property_add_str(obj, "security-profile", ipod_touch_get_security_profile,
                            ipod_touch_set_security_profile);
    object_property_set_description(obj, "security-profile",
        "Immutable N72 physical security fuses (default retail)");
    object_property_add(obj, "ecid", "uint64", ipod_touch_get_ecid,
                        ipod_touch_set_ecid, NULL, NULL);
    object_property_set_description(obj, "ecid", "S5L8720 unit ECID (42 bits)");
    object_property_add_str(obj, "bootrom", ipod_touch_get_bootrom_path, ipod_touch_set_bootrom_path);
    object_property_set_description(obj, "bootrom", "Path to the S5L8720 bootrom binary");

	object_property_add_str(obj, "nor", ipod_touch_get_nor_path, ipod_touch_set_nor_path);
    object_property_set_description(obj, "nor", "Path to the S5L8720 NOR image");
    object_property_add_str(obj, "nor-rw", ipod_touch_get_nor_rw, ipod_touch_set_nor_rw);
    object_property_set_description(obj, "nor-rw", "Existing private writable NOR copy; empty keeps writes in memory");

    object_property_add_str(obj, "nand", ipod_touch_get_nand_path, ipod_touch_set_nand_path);
    object_property_set_description(obj, "nand", "Path to the NAND files");

    object_property_add_str(obj, "nandrw", ipod_touch_get_nand_overlay, ipod_touch_set_nand_overlay);
    object_property_set_description(obj, "nandrw", "Path to a writable NAND overlay directory (copy-on-write); NAND writes are stored here and read back on top of the read-only 'nand' image");

    object_property_add_bool(obj, "wifi", ipod_touch_get_wifi, ipod_touch_set_wifi);
    object_property_set_description(obj, "wifi",
        "Connect the BCM4325 data path to the optional wifi0 host network "
        "backend. The physical SDIO combo chip remains present when off");

    /* No default override: unconfigured boots retain firmware defaults. */
    object_property_add_str(obj, "boot-args", ipod_touch_get_boot_args, ipod_touch_set_boot_args);
    object_property_set_description(obj, "boot-args",
        "Kernel command line iBoot hands over (at most 255 bytes, each % counting twice); "
        "empty keeps iBoot's own");

    object_property_add_str(obj, "usb-tcp-addr", ipod_touch_get_usb_tcp_addr, ipod_touch_set_usb_tcp_addr);
    object_property_set_description(obj, "usb-tcp-addr",
        "host:port of a USB-over-TCP host bridge (e.g. usbmuxd's QEMU backend). "
        "Empty disables the link");

    /* On by default: the emulated device is effectively tethered to the host. */
    IPOD_TOUCH_MACHINE(obj)->usb_attached = true;
    IPOD_TOUCH_MACHINE(obj)->battery_adc = 850;
    object_property_add(obj, "battery-level", "int", ipod_touch_get_battery_level,
                        ipod_touch_set_battery_level, NULL, NULL);
    object_property_set_description(obj, "battery-level",
        "Battery voltage target (0-100 percent); guest sampling and filtering apply");
    object_property_add(obj, "battery-drain", "number", ipod_touch_get_battery_drain,
                        ipod_touch_set_battery_drain, NULL, NULL);
    object_property_set_description(obj, "battery-drain",
        "Percent per virtual minute while unplugged or charging is forced off; zero disables drain");
    object_property_add_str(obj, "battery-charging", ipod_touch_get_battery_charging,
                            ipod_touch_set_battery_charging);

    object_property_add_bool(obj, "usb-attached", ipod_touch_get_usb_attached, ipod_touch_set_usb_attached);
    object_property_set_description(obj, "usb-attached",
        "Report a USB cable as present to the PMU. iOS leaves the whole USB device "
        "stack parked until it sees this");

    /* Accelerometer (LIS302DL) host controls; see the getters/setters above. */
    object_property_add_str(obj, "accel-pose", ipod_touch_get_accel_pose, ipod_touch_set_accel_pose);
    object_property_add(obj, "accel-pitch", "number", ipod_touch_get_accel_angle, ipod_touch_set_accel_angle, NULL, NULL);
    object_property_add(obj, "accel-roll", "number", ipod_touch_get_accel_angle, ipod_touch_set_accel_angle, NULL, NULL);
    object_property_add(obj, "accel-orientation", "int",
                        ipod_touch_get_accel_orientation,
                        ipod_touch_set_accel_orientation, NULL, NULL);
    object_property_set_description(obj, "accel-orientation",
        "Set the reported device orientation: 1=portrait, 2=portrait-upside-down, "
        "3=landscape-home-right, 4=landscape-home-left, 5=face-up, 6=face-down");
    object_property_add(obj, "accel-x", "int", ipod_touch_get_accel_axis, ipod_touch_set_accel_axis, NULL, NULL);
    object_property_add(obj, "accel-y", "int", ipod_touch_get_accel_axis, ipod_touch_set_accel_axis, NULL, NULL);
    object_property_add(obj, "accel-z", "int", ipod_touch_get_accel_axis, ipod_touch_set_accel_axis, NULL, NULL);
    object_property_add(obj, "accel-shake", "bool", NULL, ipod_touch_set_accel_shake, NULL, NULL);

    guest_pb_init(&IPOD_TOUCH_MACHINE(obj)->pb, obj, "ipod-touch");
    guest_pkg_init(&IPOD_TOUCH_MACHINE(obj)->pkg, obj);
}

static inline qemu_irq s5l8900_get_irq(IPodTouchMachineState *s, int n)
{
    return s->irq[n / S5L8720_VIC_SIZE][n % S5L8720_VIC_SIZE];
}

static uint32_t s5l8720_usb_hwcfg[] = {
    0,
    0x7a8f60d0,
    0x082000e8,
    0x01f08024
};

/*
 * The volume buttons are active low, hold and menu active high: the DT's function-button_volup/voldown carry 0,
 * function-button_hold/menu 0x100. The volume pads rest high, or iOS sees both held from boot and never dismisses
 * the volume HUD.
 */
static bool volbtn_is_pressed(IPodTouchMultitouchState *s, uint32_t gpio)
{
    return gpio_is_off(s->gpio_state->gpio_state, gpio);
}

static void volbtn_press(IPodTouchMultitouchState *s, uint32_t gpio, bool pressed)
{
    if (pressed) {
        gpio_set_off(s->gpio_state->gpio_state, gpio);
    } else {
        gpio_set_on(s->gpio_state->gpio_state, gpio);
    }
}

static void ipod_touch_key_event(void *opaque, int keycode)
{
    bool do_irq = false;
    int gpio_group = 0, gpio_selector = 0;
    uint32_t button_gpio = 0;

    IPodTouchMultitouchState *s = (IPodTouchMultitouchState *)opaque;
    if(keycode == KEY_P_DOWN || keycode == KEY_P_UP) {
        // power button
        gpio_group = GPIO_BUTTON_POWER_IRQ / NUM_GPIO_PINS;
        gpio_selector = GPIO_BUTTON_POWER_IRQ % NUM_GPIO_PINS;
        button_gpio = GPIO_BUTTON_POWER;

        if(keycode == KEY_P_DOWN && gpio_is_off(s->gpio_state->gpio_state, GPIO_BUTTON_POWER)) {
            gpio_set_on(s->gpio_state->gpio_state, GPIO_BUTTON_POWER);
            do_irq = true;
        }
        else if(keycode == KEY_P_UP && !gpio_is_off(s->gpio_state->gpio_state, GPIO_BUTTON_POWER)) {
            gpio_set_off(s->gpio_state->gpio_state, GPIO_BUTTON_POWER);
            do_irq = true;
        }
    }
    else if(keycode == KEY_H_DOWN || keycode == KEY_H_UP) {
        // home button
        gpio_group = GPIO_BUTTON_HOME_IRQ / NUM_GPIO_PINS;
        gpio_selector = GPIO_BUTTON_HOME_IRQ % NUM_GPIO_PINS;
        button_gpio = GPIO_BUTTON_HOME;

        if(keycode == KEY_H_DOWN && gpio_is_off(s->gpio_state->gpio_state, GPIO_BUTTON_HOME)) {
            gpio_set_on(s->gpio_state->gpio_state, GPIO_BUTTON_HOME);
            do_irq = true;
        }
        else if(keycode == KEY_H_UP && !gpio_is_off(s->gpio_state->gpio_state, GPIO_BUTTON_HOME)) {
            gpio_set_off(s->gpio_state->gpio_state, GPIO_BUTTON_HOME);
            do_irq = true;
        }
    }
    else if(keycode == KEY_MIN_DOWN || keycode == KEY_MIN_UP) {
        // volume down button
        gpio_group = GPIO_BUTTON_VOLDOWN_IRQ / NUM_GPIO_PINS;
        gpio_selector = GPIO_BUTTON_VOLDOWN_IRQ % NUM_GPIO_PINS;
        button_gpio = GPIO_BUTTON_VOLDOWN;

        /* Active low: pressed pulls the pad down. See volbtn_press() above. */
        if(keycode == KEY_MIN_DOWN && !volbtn_is_pressed(s, GPIO_BUTTON_VOLDOWN)) {
            volbtn_press(s, GPIO_BUTTON_VOLDOWN, true);
            do_irq = true;
        }
        else if(keycode == KEY_MIN_UP && volbtn_is_pressed(s, GPIO_BUTTON_VOLDOWN)) {
            volbtn_press(s, GPIO_BUTTON_VOLDOWN, false);
            do_irq = true;
        }
    }
    else if(keycode == KEY_PLUS_DOWN || keycode == KEY_PLUS_UP) {
        // volume up button
        gpio_group = GPIO_BUTTON_VOLUP_IRQ / NUM_GPIO_PINS;
        gpio_selector = GPIO_BUTTON_VOLUP_IRQ % NUM_GPIO_PINS;
        button_gpio = GPIO_BUTTON_VOLUP;

        /* Active low: pressed pulls the pad down. See volbtn_press() above. */
        if(keycode == KEY_PLUS_DOWN && !volbtn_is_pressed(s, GPIO_BUTTON_VOLUP)) {
            volbtn_press(s, GPIO_BUTTON_VOLUP, true);
            do_irq = true;
        }
        else if(keycode == KEY_PLUS_UP && volbtn_is_pressed(s, GPIO_BUTTON_VOLUP)) {
            volbtn_press(s, GPIO_BUTTON_VOLUP, false);
            do_irq = true;
        }
    }
    else return;
    ipod_touch_gpio_input_changed(s->gpio_state, button_gpio);

    // Only an edge interrupts: a host's key repeat sends the same press again.
    if(do_irq) {
        // GPIO_INTLEVEL reads back the pin's level.
        if(gpio_is_on(s->gpio_state->gpio_state, button_gpio)) {
            s->sysic->gpio_int_level[gpio_group] |= (1 << gpio_selector);
        } else {
            s->sysic->gpio_int_level[gpio_group] &= ~(1 << gpio_selector);
        }
        s->sysic->gpio_int_status[gpio_group] |= (1 << gpio_selector);
        qemu_irq_raise(s->sysic->gpio_irqs[gpio_group]);

        // Hold and menu also wake the device through the PMU: it latches the button's EVENT_C bit (reg 0x03) and
        // raises its own interrupt (GPIO IRQ 0x61); iOS reads the EVENT block, then the live STAT (0x19), where the
        // buttons have the same bits.
        if (button_gpio == GPIO_BUTTON_POWER || button_gpio == GPIO_BUTTON_HOME) {
            uint8_t bit = (button_gpio == GPIO_BUTTON_POWER)
                              ? PMU_STAT_HOLD : PMU_STAT_MENU;
            bool pressed = gpio_is_on(s->gpio_state->gpio_state, button_gpio);

            // reg 0x19 tracks the live button level (set while held, cleared on
            // release); the EVENT_C interrupt is edge-latched on the press only.
            pcf50633_set_stat(PCF50633(s->pmu), bit, pressed);
            if (pressed) {
                pcf50633_latch_wake_event(PCF50633(s->pmu), bit);


            }
        }
    }
}

/*
 * Host keyboard -> guest text input. The hardware buttons sit behind the host's Command key, so plain keys are free
 * for text and are queued as unichars.
 */
static IPodTouchMachineState *s_kbd_nms;
static IPodTouchMultitouchState *s_kbd_mt;

static uint16_t qcode_to_unichar(int q, bool shift)
{
	switch (q) {
	case Q_KEY_CODE_A: return shift ? 'A' : 'a';
	case Q_KEY_CODE_B: return shift ? 'B' : 'b';
	case Q_KEY_CODE_C: return shift ? 'C' : 'c';
	case Q_KEY_CODE_D: return shift ? 'D' : 'd';
	case Q_KEY_CODE_E: return shift ? 'E' : 'e';
	case Q_KEY_CODE_F: return shift ? 'F' : 'f';
	case Q_KEY_CODE_G: return shift ? 'G' : 'g';
	case Q_KEY_CODE_H: return shift ? 'H' : 'h';
	case Q_KEY_CODE_I: return shift ? 'I' : 'i';
	case Q_KEY_CODE_J: return shift ? 'J' : 'j';
	case Q_KEY_CODE_K: return shift ? 'K' : 'k';
	case Q_KEY_CODE_L: return shift ? 'L' : 'l';
	case Q_KEY_CODE_M: return shift ? 'M' : 'm';
	case Q_KEY_CODE_N: return shift ? 'N' : 'n';
	case Q_KEY_CODE_O: return shift ? 'O' : 'o';
	case Q_KEY_CODE_P: return shift ? 'P' : 'p';
	case Q_KEY_CODE_Q: return shift ? 'Q' : 'q';
	case Q_KEY_CODE_R: return shift ? 'R' : 'r';
	case Q_KEY_CODE_S: return shift ? 'S' : 's';
	case Q_KEY_CODE_T: return shift ? 'T' : 't';
	case Q_KEY_CODE_U: return shift ? 'U' : 'u';
	case Q_KEY_CODE_V: return shift ? 'V' : 'v';
	case Q_KEY_CODE_W: return shift ? 'W' : 'w';
	case Q_KEY_CODE_X: return shift ? 'X' : 'x';
	case Q_KEY_CODE_Y: return shift ? 'Y' : 'y';
	case Q_KEY_CODE_Z: return shift ? 'Z' : 'z';
	case Q_KEY_CODE_1: return shift ? '!' : '1';
	case Q_KEY_CODE_2: return shift ? '@' : '2';
	case Q_KEY_CODE_3: return shift ? '#' : '3';
	case Q_KEY_CODE_4: return shift ? '$' : '4';
	case Q_KEY_CODE_5: return shift ? '%' : '5';
	case Q_KEY_CODE_6: return shift ? '^' : '6';
	case Q_KEY_CODE_7: return shift ? '&' : '7';
	case Q_KEY_CODE_8: return shift ? '*' : '8';
	case Q_KEY_CODE_9: return shift ? '(' : '9';
	case Q_KEY_CODE_0: return shift ? ')' : '0';
	case Q_KEY_CODE_MINUS: return shift ? '_' : '-';
	case Q_KEY_CODE_EQUAL: return shift ? '+' : '=';
	case Q_KEY_CODE_BRACKET_LEFT:  return shift ? '{' : '[';
	case Q_KEY_CODE_BRACKET_RIGHT: return shift ? '}' : ']';
	case Q_KEY_CODE_BACKSLASH: return shift ? '|' : '\\';
	case Q_KEY_CODE_SEMICOLON: return shift ? ':' : ';';
	case Q_KEY_CODE_APOSTROPHE: return shift ? '"' : '\'';
	case Q_KEY_CODE_GRAVE_ACCENT: return shift ? '~' : '`';
	case Q_KEY_CODE_COMMA: return shift ? '<' : ',';
	case Q_KEY_CODE_DOT: return shift ? '>' : '.';
	case Q_KEY_CODE_SLASH: return shift ? '?' : '/';
	case Q_KEY_CODE_SPC: return ' ';
	case Q_KEY_CODE_RET: return '\n';
	case Q_KEY_CODE_BACKSPACE: return 0x08;
	case Q_KEY_CODE_TAB: return '\t';
	default: return 0;
	}
}

static void ipod_touch_kbd_enqueue(IPodTouchMachineState *nms, uint16_t ch)
{
	unsigned next = (nms->kbd_tail + 1) % ARRAY_SIZE(nms->kbd_ring);
	if (next == nms->kbd_head) {
		return; /* ring full - drop, rather than overwrite unread input */
	}
	nms->kbd_ring[nms->kbd_tail] = ch;
	nms->kbd_tail = next;
}

/*
 * Command+Left / Command+Right turn the device a quarter turn, the way you would
 * physically rotate it.
 *
 * UIDeviceOrientation's numbering is not rotational, so this steps through the
 * physical order rather than incrementing. Holding the device face-on and turning
 * it clockwise moves the home button bottom -> left -> top -> right, that is
 * Portrait(1) -> LandscapeRight(4) -> PortraitUpsideDown(2) -> LandscapeLeft(3),
 * and counter-clockwise is the same cycle reversed.
 */
static void ipod_touch_kbd_rotate(bool clockwise)
{
	/* indexed by the current orientation; [0] is the unset/face-up case */
	static const uint32_t cw[5]  = { 1, 4, 3, 1, 2 };
	static const uint32_t ccw[5] = { 1, 3, 4, 2, 1 };
	IPodTouchMachineState *nms = s_kbd_nms;
	uint32_t cur;

	if (!nms || !nms->lis302dl_state) {
		return;
	}

	cur = nms->lis302dl_state->orientation;
	if (cur > 4) {
		cur = 0; /* never set, or face up/down: start from portrait */
	}
	lis302dl_apply_orientation(nms->lis302dl_state,
	                           clockwise ? cw[cur] : ccw[cur]);
}

/*
 * Which host keys are currently holding a guest button down, so the release can
 * always be delivered. The button path is gated on Command being held, but
 * releasing Command before the key is natural, and then the key-up fell through
 * to the text path and the button GPIO stayed asserted forever - iOS saw the
 * volume button held and ramped the volume continuously.
 */
static int s_kbd_btn_held[Q_KEY_CODE__MAX];

static void ipod_touch_kbd_button(int qcode, bool shift, bool down)
{
	int base = -1;
	switch (qcode) {
	case Q_KEY_CODE_L: base = KEY_P; break;          /* Command+L      -> power */
	case Q_KEY_CODE_H: if (shift) base = KEY_H; break;/* Command+Shift+H-> home  */
	case Q_KEY_CODE_MINUS: base = KEY_MIN; break;    /* Command+-      -> vol dn */
	case Q_KEY_CODE_EQUAL: base = KEY_PLUS; break;   /* Command+=      -> vol up */
	case Q_KEY_CODE_LEFT:                            /* Command+Left   -> rotate ccw */
	case Q_KEY_CODE_RIGHT:                           /* Command+Right  -> rotate cw  */
		if (down) {
			ipod_touch_kbd_rotate(qcode == Q_KEY_CODE_RIGHT);
		}
		return;
	default: break;
	}
	if (base < 0 || !s_kbd_mt) {
		return;
	}
	if (qcode >= 0 && qcode < Q_KEY_CODE__MAX) {
		s_kbd_btn_held[qcode] = down ? base : 0;
	}
	ipod_touch_key_event(s_kbd_mt, down ? base : (base | KEY_UP));
}

static void ipod_touch_osk_enqueue(IPodTouchMachineState *nms, uint16_t ch);

static void ipod_touch_kbd_event(DeviceState *dev, QemuConsole *src,
                                 InputEvent *evt)
{
	IPodTouchMachineState *nms = s_kbd_nms;
	InputKeyEvent *k = evt->u.key.data;
	int q = qemu_input_key_value_to_qcode(k->key);
	bool down = k->down;

	if (!nms) {
		return;
	}

	switch (q) {
	case Q_KEY_CODE_META_L:
	case Q_KEY_CODE_META_R:
		nms->kbd_cmd = down;
		return;
	case Q_KEY_CODE_SHIFT:
	case Q_KEY_CODE_SHIFT_R:
		nms->kbd_shift = down;
		return;
	default:
		break;
	}

	/*
	 * A key that is currently holding a button down must always release it,
	 * even if Command was let go first.
	 */
	if (!down && q >= 0 && q < Q_KEY_CODE__MAX && s_kbd_btn_held[q]) {
		int base = s_kbd_btn_held[q];
		s_kbd_btn_held[q] = 0;
		if (s_kbd_mt) {
			ipod_touch_key_event(s_kbd_mt, base | KEY_UP);
		}
		return;
	}

	if (nms->kbd_cmd) {
		/* buttons live behind Command now */
		ipod_touch_kbd_button(q, nms->kbd_shift, down);
		return;
	}

	if (down) {
		uint16_t ch = qcode_to_unichar(q, nms->kbd_shift);
		if (ch && nms->osk_enabled) {
			/* Type by tapping iOS's own on-screen keyboard. */
			ipod_touch_osk_enqueue(nms, ch);
			if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_KBD_LOG)) {
				TRACE_PRINTF(trace_ipod_touch_kbd_log, "[KBD] osk 0x%04x '%c'\n", ch,
				        (ch >= 0x20 && ch < 0x7f) ? ch : '.');
			}
			return;
		}
		if (ch) {
			ipod_touch_kbd_enqueue(nms, ch);
			/* The guest agent takes it from the queue (QC_POLL_INPUT, guest-services.c). */
			if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_KBD_LOG)) {
				TRACE_PRINTF(trace_ipod_touch_kbd_log, "[KBD] queued 0x%04x '%c'\n", ch,
				        (ch >= 0x20 && ch < 0x7f) ? ch : '.');
			}
		}
	}
}

static const QemuInputHandler ipod_touch_kbd_handler = {
	.name  = "iPod Touch Keyboard",
	.mask  = INPUT_EVENT_MASK_KEY,
	.event = ipod_touch_kbd_event,
};

/*
 * Scripted "slide to power off", on QEMU's system_powerdown.
 *
 * The only clean shutdown iPhone OS offers, the one that unmounts the root volume and flushes HFS+'s catalog to flash,
 * is the user's gesture: hold the hold button until SpringBoard raises its power-off sheet, then drag the slider. So
 * the machine performs it, on the virtual clock, as SpringBoard times the hold in guest time.
 *
 * Coordinates are display pixels on the 320x480 panel, off 2.1.1's sheet.
 */
/* The sheet is SpringBoard's: Home first, and time for the app in front to quit. */
#define PWROFF_HOME_MS      2500
/*
 * Home is a tap, released long before Hold goes down: both edges in one GPIO status read look like the Home+Hold
 * chord to 2.x's SpringBoard, which then never raises the sheet.
 */
#define PWROFF_HOME_TAP_MS  150
#define PWROFF_HOLD_MS      3500   /* > SpringBoard's hold threshold           */
#define PWROFF_SETTLE_MS    1500   /* sheet slides in and settles              */
#define PWROFF_DRAG_STEPS   24
#define PWROFF_DRAG_STEP_MS 80
#define PWROFF_KNOB_X       65
#define PWROFF_KNOB_Y       68     /* 2.1.1's; see above                        */
#define PWROFF_TRACK_END_X  295

enum {
	PWROFF_IDLE = 0,
	PWROFF_HOME,
	PWROFF_HOME_UP,
	PWROFF_PRESSED,
	PWROFF_SETTLING,
	PWROFF_DRAGGING,
	PWROFF_DARK,
};

/*
 * After the slide: wait for the screen to go dark, then pull the cable.
 *
 * AppleD1759PMU's halt, on every version, masks the PMU down to its wake set
 * (0x07..0x09 = d1 ff f0), writes 0x61, reads the power-source block at 0x04
 * and branches on the USB bit (3). Unplugged, it sets 0x0a bit 0 ("pmu go
 * stdby") and the PMU cuts power. Plugged in, the two drivers differ:
 *   3.x/4.x (AppleD1759PMU-94.7, 7E18 c05fba58): writes 0x6f=0x90 and the
 *     PMU takes the device down itself.
 *   2.x (AppleD1759PMU-36.2, 5F138 c03adaf8): prints "pmu waiting for stdby"
 *     and sleeps on the PMU interrupt. An EVENT_A bit 1/3 (firewire/usb) or
 *     EVENT_C bit 2/3 (charger) event sends it to 0x0a bit 0; EVENT_A bit 2/5
 *     (rtc/acc) or EVENT_C bit 1 (hold) restarts ("pmu restarting").
 * So a tethered 2.x device that has been slid off stays dark and running
 * until the cable comes out, as a real one does. Once the guest has turned the backlight
 * rail off (its own sign it is past user space), unplugging is harmless on
 * 3.x/4.x (they take 0x0a or have already written 0x6f) and ends 2.x's wait.
 */
#define PWROFF_DARK_POLL_MS 100

/* Same effect as a mouse event on the display, but in panel pixels. */
static void ipod_touch_synth_touch(IPodTouchMachineState *nms,
                                   int px, int py, int state)
{
	IPodTouchLCDState *lcd = nms->lcd_state;
	IPodTouchMultitouchState *mt;

	if (!lcd || !lcd->mt) {
		return;
	}
	mt = lcd->mt;

	mt->prev_touch_x = mt->touch_x;
	mt->prev_touch_y = mt->touch_y;
	mt->touch_x = (float)px / lcd->pw;
	mt->touch_y = 1.0f - (float)py / lcd->ph;

	if (state && !mt->touch_down) {
		ipod_touch_multitouch_on_touch(mt);
	} else if (!state && mt->touch_down) {
		ipod_touch_multitouch_on_release(mt);
	}
	/* While the finger is down the digitizer's report timer sends touch_x/touch_y, so setting them is the move. */
}

static void ipod_touch_powerdown_arm(IPodTouchMachineState *nms, int ms)
{
	timer_mod(nms->pwroff_timer,
	          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
	              (int64_t)ms * SCALE_MS);
}

/* Press or release a hardware button by name, for a host UI without a keyboard. */
void ipod_touch_press_button(IPodTouchButton button, bool down)
{
	int base;

	if (!s_kbd_mt) {
		return;
	}

	switch (button) {
	case IPOD_TOUCH_BUTTON_HOME:    base = KEY_H;    break;
	case IPOD_TOUCH_BUTTON_POWER:   base = KEY_P;    break;
	case IPOD_TOUCH_BUTTON_VOLUP:   base = KEY_PLUS; break;
	case IPOD_TOUCH_BUTTON_VOLDOWN: base = KEY_MIN;  break;
	default: return;
	}

	ipod_touch_key_event(s_kbd_mt, down ? base : (base | KEY_UP));
}

static void ipod_touch_powerdown_tick(void *opaque)
{
	IPodTouchMachineState *nms = opaque;
	bool trace = trace_event_get_state_backends(TRACE_IPOD_TOUCH_PWROFF_LOG);

	switch (nms->pwroff_phase) {
	case PWROFF_HOME:
		/* Home is released here; the press went in with the request. */
		if (s_kbd_mt) {
			ipod_touch_key_event(s_kbd_mt, KEY_H_UP);
		}
		nms->pwroff_phase = PWROFF_HOME_UP;
		ipod_touch_powerdown_arm(nms, PWROFF_HOME_MS);
		break;

	case PWROFF_HOME_UP:
		if (trace) {
			TRACE_PRINTF(trace_ipod_touch_pwroff_log, "[PWROFF] home pressed; holding the hold button\n");
		}
		if (s_kbd_mt) {
			ipod_touch_key_event(s_kbd_mt, KEY_P_DOWN);
		}
		nms->pwroff_phase = PWROFF_PRESSED;
		ipod_touch_powerdown_arm(nms, PWROFF_HOLD_MS);
		break;

	case PWROFF_PRESSED:
		/* Hold expired: release the button. The sheet is already up. */
		if (s_kbd_mt) {
			ipod_touch_key_event(s_kbd_mt, KEY_P_UP);
		}
		nms->pwroff_phase = PWROFF_SETTLING;
		ipod_touch_powerdown_arm(nms, PWROFF_SETTLE_MS);
		break;

	case PWROFF_SETTLING:
		ipod_touch_synth_touch(nms, PWROFF_KNOB_X, PWROFF_KNOB_Y, 1);
		nms->pwroff_phase = PWROFF_DRAGGING;
		nms->pwroff_step = 0;
		ipod_touch_powerdown_arm(nms, PWROFF_DRAG_STEP_MS);
		break;

	case PWROFF_DRAGGING: {
		int i = ++nms->pwroff_step;
		int x = PWROFF_KNOB_X +
		        (PWROFF_TRACK_END_X - PWROFF_KNOB_X) * i / PWROFF_DRAG_STEPS;

		if (i < PWROFF_DRAG_STEPS) {
			ipod_touch_synth_touch(nms, x, PWROFF_KNOB_Y, 1);
			ipod_touch_powerdown_arm(nms, PWROFF_DRAG_STEP_MS);
		} else {
			ipod_touch_synth_touch(nms, PWROFF_TRACK_END_X,
			                       PWROFF_KNOB_Y, 0);
			nms->pwroff_phase = PWROFF_DARK;
			ipod_touch_powerdown_arm(nms, PWROFF_DARK_POLL_MS);
			if (trace) {
				TRACE_PRINTF(trace_ipod_touch_pwroff_log, "[PWROFF] slider released; "
				                "waiting for the guest to halt\n");
			}
		}
		break;
	}

	case PWROFF_DARK:
		if (nms->pmu_state &&
		    (nms->pmu_state->regs[PMU_LDO_ENABLE] & PMU_LDO_BACKLIGHT)) {
			ipod_touch_powerdown_arm(nms, PWROFF_DARK_POLL_MS);
			break;
		}
		if (trace) {
			TRACE_PRINTF(trace_ipod_touch_pwroff_log, "[PWROFF] screen dark; unplugging the cable\n");
		}
		ipod_touch_set_usb_attached(OBJECT(nms), false, NULL);
		nms->pwroff_phase = PWROFF_IDLE;
		break;

	default:
		break;
	}
}

static void ipod_touch_powerdown_req(Notifier *n, void *opaque)
{
	IPodTouchMachineState *nms = s_kbd_nms;

	if (!nms || !nms->pwroff_timer) {
		return;
	}
	/* DARK is not in flight: a slide that missed never darkens the screen, and
	 * a second request must still get its own gesture. */
	if (nms->pwroff_phase != PWROFF_IDLE && nms->pwroff_phase != PWROFF_DARK) {
		return;   /* a sequence is already running */
	}
	if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_PWROFF_LOG)) {
		TRACE_PRINTF(trace_ipod_touch_pwroff_log, "[PWROFF] home first, to get SpringBoard in front\n");
	}
	/* Home first: the sheet is SpringBoard's, and an app may be in front. The cable comes out at the end (PWROFF_DARK). */
	if (s_kbd_mt) {
		ipod_touch_key_event(s_kbd_mt, KEY_H_DOWN);
	}
	nms->pwroff_phase = PWROFF_HOME;
	ipod_touch_powerdown_arm(nms, PWROFF_HOME_TAP_MS);
}

static Notifier ipod_touch_powerdown_notifier = {
	.notify = ipod_touch_powerdown_req,
};

/*
 * Host keyboard -> taps on the on-screen keyboard (osk=on).
 *
 * The focused text field lives in the frontmost app's process, so an agent in SpringBoard can't insert into it; taps
 * on iOS's own keyboard go to whoever is in front, with no guest code. The keyboard must be on screen, and we track
 * its page and shift state, which holds only while the guest doesn't auto-capitalize (Settings > General >
 * Keyboard).
 */
#define OSK_TAP_DOWN_MS 60    /* finger-down duration; long enough to register,
                                 short enough not to read as a long press      */
#define OSK_TAP_GAP_MS  140   /* between taps, so UIKit finishes each keystroke */

enum { OSK_IDLE = 0, OSK_DOWN, OSK_GAP };

/*
 * Key centers in panel pixels for the portrait QWERTY keyboard, 320x480.
 * The keyboard occupies the bottom 216 px (y 264..480); rows are 44 px apart.
 *
 * As 2.1.1 draws them: row 1 has ten keys centered on 32i+15, row 2 nine on 32i+31, row 3 seven on 32i+63, rows
 * 54 px apart.
 */
#define OSK_ROW1_Y 296        /* q w e r t y u i o p */
#define OSK_ROW2_Y 350        /* a s d f g h j k l   */
#define OSK_ROW3_Y 404        /* shift z x c v b n m delete */
#define OSK_ROW4_Y 458        /* .?123  space  return */

#define OSK_SHIFT_X   24
#define OSK_DELETE_X 298
#define OSK_PAGE_X    30      /* ".?123" on the letters page, "ABC" on the other */
#define OSK_SPACE_X  160
#define OSK_RETURN_X 285

/* Row contents, in the order they appear on screen. */
static const char osk_alpha_row1[] = "qwertyuiop";
static const char osk_alpha_row2[] = "asdfghjkl";
static const char osk_alpha_row3[] = "zxcvbnm";
static const char osk_num_row1[]   = "1234567890";
static const char osk_num_row2[]   = "-/:;()$&@\"";

/*
 * Measured key centers. The three letter rows are each evenly spaced at a 32px
 * pitch but start at a different left offset, so index them by row rather than
 * deriving the offset from the key count.
 */
static const int osk_row_x0[4] = { 0, 15, 31, 63 };

static int osk_row_x(int index, int row)
{
	return osk_row_x0[row] + 32 * index;
}

/*
 * Where is `ch` on the keyboard? Returns true and fills in the tap position,
 * the page it lives on and whether shift must be latched.
 */
static bool osk_locate(uint16_t ch, int *x, int *y, bool *numeric, bool *shift)
{
	const char *p;
	char lower;

	*numeric = false;
	*shift = false;

	if (ch == ' ') {
		*x = OSK_SPACE_X; *y = OSK_ROW4_Y; return true;
	}
	if (ch == '\n') {
		*x = OSK_RETURN_X; *y = OSK_ROW4_Y; return true;
	}
	if (ch == 0x08) {
		*x = OSK_DELETE_X; *y = OSK_ROW3_Y; return true;
	}

	if (ch >= 'A' && ch <= 'Z') {
		*shift = true;
		lower = ch - 'A' + 'a';
	} else {
		lower = (char)ch;
	}

	if ((p = strchr(osk_alpha_row1, lower)) && lower) {
		*x = osk_row_x(p - osk_alpha_row1, 1); *y = OSK_ROW1_Y; return true;
	}
	if ((p = strchr(osk_alpha_row2, lower)) && lower) {
		*x = osk_row_x(p - osk_alpha_row2, 2); *y = OSK_ROW2_Y; return true;
	}
	if ((p = strchr(osk_alpha_row3, lower)) && lower) {
		*x = osk_row_x(p - osk_alpha_row3, 3); *y = OSK_ROW3_Y; return true;
	}

	*numeric = true;
	if ((p = strchr(osk_num_row1, (char)ch)) && ch) {
		*x = osk_row_x(p - osk_num_row1, 1); *y = OSK_ROW1_Y; return true;
	}
	if ((p = strchr(osk_num_row2, (char)ch)) && ch) {
		*x = osk_row_x(p - osk_num_row2, 2); *y = OSK_ROW2_Y; return true;
	}
	/*
	 * Row 3 of the numeric page is not mapped: its leftmost key is "#+=", a third page this doesn't model, and a tap
	 * there would leave every later coordinate wrong.
	 */
	return false;   /* not typeable without modeling the #+= third page */
}

static void osk_push_tap(IPodTouchMachineState *nms, int x, int y)
{
	unsigned next = (nms->osk_t_tail + 1) % ARRAY_SIZE(nms->osk_tapx);

	if (next == nms->osk_t_head) {
		return;
	}
	nms->osk_tapx[nms->osk_t_tail] = x;
	nms->osk_tapy[nms->osk_t_tail] = y;
	nms->osk_t_tail = next;
}

/*
 * Turn the next queued character into taps, including whatever page and shift
 * changes it needs first. Returns false when nothing is queued.
 */
static bool osk_expand_next_char(IPodTouchMachineState *nms)
{
	int x, y;
	bool numeric, shift;
	uint16_t ch;

	while (nms->osk_p_head != nms->osk_p_tail) {
		ch = nms->osk_pending[nms->osk_p_head];
		nms->osk_p_head = (nms->osk_p_head + 1) % ARRAY_SIZE(nms->osk_pending);

		if (!osk_locate(ch, &x, &y, &numeric, &shift)) {
			continue;   /* character this keyboard cannot produce */
		}

		if (numeric != nms->osk_numeric) {
			osk_push_tap(nms, OSK_PAGE_X, OSK_ROW4_Y);
			nms->osk_numeric = numeric;
			/* switching page drops any latched shift */
			nms->osk_shifted = false;
		}
		if (!numeric && shift != nms->osk_shifted) {
			osk_push_tap(nms, OSK_SHIFT_X, OSK_ROW3_Y);
			nms->osk_shifted = shift;
		}

		osk_push_tap(nms, x, y);

		/* iOS's shift is one-shot: it releases itself after one character. */
		if (nms->osk_shifted) {
			nms->osk_shifted = false;
		}
		return true;
	}
	return false;
}

static void ipod_touch_osk_tick(void *opaque)
{
	IPodTouchMachineState *nms = opaque;
	int x, y;

	switch (nms->osk_phase) {
	case OSK_DOWN:
		/* lift the finger where we put it down */
		ipod_touch_synth_touch(nms, nms->osk_last_x, nms->osk_last_y, 0);
		nms->osk_phase = OSK_GAP;
		timer_mod(nms->osk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
		                              (int64_t)OSK_TAP_GAP_MS * SCALE_MS);
		return;

	case OSK_GAP:
	case OSK_IDLE:
	default:
		break;
	}

	if (nms->osk_t_head == nms->osk_t_tail && !osk_expand_next_char(nms)) {
		nms->osk_phase = OSK_IDLE;
		return;
	}

	x = nms->osk_tapx[nms->osk_t_head];
	y = nms->osk_tapy[nms->osk_t_head];
	nms->osk_t_head = (nms->osk_t_head + 1) % ARRAY_SIZE(nms->osk_tapx);

	if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_OSK_LOG)) {
		TRACE_PRINTF(trace_ipod_touch_osk_log, "[OSK] tap (%d,%d)\n", x, y);
	}
	nms->osk_last_x = x;
	nms->osk_last_y = y;
	ipod_touch_synth_touch(nms, x, y, 1);
	nms->osk_phase = OSK_DOWN;
	timer_mod(nms->osk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
	                              (int64_t)OSK_TAP_DOWN_MS * SCALE_MS);
}

static void ipod_touch_osk_enqueue(IPodTouchMachineState *nms, uint16_t ch)
{
	unsigned next = (nms->osk_p_tail + 1) % ARRAY_SIZE(nms->osk_pending);

	if (next == nms->osk_p_head) {
		return;   /* typing faster than the OSK can be tapped - drop */
	}
	nms->osk_pending[nms->osk_p_tail] = ch;
	nms->osk_p_tail = next;

	if (nms->osk_phase == OSK_IDLE) {
		timer_mod(nms->osk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
	}
}

/* An unrealized device is not in the QOM tree, so neither reset nor migration reaches it. */
static void it_realize_into_qom_tree(DeviceState *dev)
{
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);
}

/*
 * A UART's Rx DMA REQUEST line, routed to the DMAC. `n` carries the request id
 * so one handler serves any port; `opaque` is the controller the port is wired
 * to. The line is high only while that port has Rx DMA selected and bytes
 * waiting, which is what keeps an idle port from feeding the DMAC an empty
 * FIFO -- see pl080_attach_paced_peripheral() below.
 */
static void it_uart_rx_dma_req(void *opaque, int n, int level)
{
    pl080_set_dma_request((PL080State *)opaque, n, level);
}

static void ipod_touch_machine_init(MachineState *machine)
{
	IPodTouchMachineState *nms = IPOD_TOUCH_MACHINE(machine);
	MemoryRegion *sysmem;
    AddressSpace *nsas;
    ARMCPU *cpu;

    if (nms->direct_llb[0] && !nms->direct_iboot[0]) {
        error_setg(&error_fatal, "direct-llb requires direct-iboot");
    }
    ipod_touch_cpu_setup(machine, &sysmem, &cpu, &nsas);

    // setup clock
    nms->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(nms->sysclk, 12000000ULL);

    nms->cpu = cpu;
    nms->nsas = nsas;

    // setup VICs
    nms->irq = g_malloc0(sizeof(qemu_irq *) * 2);
    DeviceState *uart1_dev;
    DeviceState *dev = pl192_manual_init("vic0", qdev_get_gpio_in(DEVICE(nms->cpu), ARM_CPU_IRQ), qdev_get_gpio_in(DEVICE(nms->cpu), ARM_CPU_FIQ), NULL);
    PL192State *s = PL192(dev);
    nms->vic0 = s;
    memory_region_add_subregion(sysmem, VIC0_MEM_BASE, &nms->vic0->iomem);
    nms->irq[0] = g_malloc0(sizeof(qemu_irq) * 32);
    for (int i = 0; i < 32; i++) { nms->irq[0][i] = qdev_get_gpio_in(dev, i); }

    dev = pl192_manual_init("vic1", NULL);
    s = PL192(dev);
    nms->vic1 = s;
    memory_region_add_subregion(sysmem, VIC1_MEM_BASE, &nms->vic1->iomem);
    nms->irq[1] = g_malloc0(sizeof(qemu_irq) * 32);
    for (int i = 0; i < 32; i++) { nms->irq[1][i] = qdev_get_gpio_in(dev, i); }

    // // chain VICs together
    nms->vic1->daisy = nms->vic0;

    // init the chip ID module
    dev = qdev_new("ipodtouch.chipid");
    IPodTouchChipIDState *chipid_state = IPOD_TOUCH_CHIPID(dev);
    nms->chipid_state = chipid_state;
    ipod_touch_chipid_set_n72_profile(chipid_state, nms->security_profile);
    if (nms->ecid_explicit) {
        uint64_t id = nms->ecid;
        qdev_prop_set_uint32(dev, "word3", ((id >> 21) & 0x1fffff) |
                             (((id >> 16) & 31) << 21) |
                             (((id >> 2) & 63) << 26));
        /* Preserve unrelated fuse bits supplied through the existing model. */
        qdev_prop_set_uint32(dev, "word4", (chipid_state->word4 & ~0x3ffu) |
                             (((id >> 8) & 255) << 2) | (id & 3));
    }
    memory_region_add_subregion(sysmem, CHIPID_MEM_BASE, &chipid_state->iomem);
    it_realize_into_qom_tree(dev);

    // init clock 0
    dev = qdev_new("ipodtouch.clock");
    qdev_prop_set_bit(dev, "s5l8720", true);
    object_property_set_link(OBJECT(dev), "chipid", OBJECT(chipid_state),
                             &error_fatal);
    IPodTouchClockState *clock0_state = IPOD_TOUCH_CLOCK(dev);
    nms->clock0 = clock0_state;
    memory_region_add_subregion(sysmem, CLOCK0_MEM_BASE, &clock0_state->iomem);
    it_realize_into_qom_tree(dev);

    // init clock 1
    dev = qdev_new("ipodtouch.clock");
    IPodTouchClockState *clock1_state = IPOD_TOUCH_CLOCK(dev);
    nms->clock1 = clock1_state;
    memory_region_add_subregion(sysmem, CLOCK1_MEM_BASE, &clock1_state->iomem);
    it_realize_into_qom_tree(dev);
    qdev_connect_gpio_out_named(dev, "remap", 0,
                                qemu_allocate_irq(ipod_touch_remap, nms, 0));

    // init the timer
    dev = qdev_new("ipodtouch.timer");
    IPodTouchTimerState *timer_state = IPOD_TOUCH_TIMER(dev);
    nms->timer1 = timer_state;
    memory_region_add_subregion(sysmem, TIMER1_MEM_BASE, &timer_state->iomem);
    SysBusDevice *busdev = SYS_BUS_DEVICE(dev);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_TIMER1_IRQ));
    timer_state->sysclk = nms->sysclk;
    it_realize_into_qom_tree(dev);

    // init sysic
    dev = qdev_new("ipodtouch.sysic");
    IPodTouchSYSICState *sysic_state = IPOD_TOUCH_SYSIC(dev);
    nms->sysic = sysic_state;
    sysic_state->direct_boot = nms->direct_iboot[0] != 0;
    memory_region_add_subregion(sysmem, SYSIC_MEM_BASE, &sysic_state->iomem);
    busdev = SYS_BUS_DEVICE(dev);
    for(int grp = 0; grp < GPIO_NUMINTGROUPS_2; grp++) {
        sysbus_connect_irq(busdev, grp, s5l8900_get_irq(nms, S5L8900_GPIO_IRQS[grp]));
    }
    sysbus_realize(busdev, &error_fatal);

    // init GPIO
    dev = qdev_new("ipodtouch.gpio");
    IPodTouchGPIOState *gpio_state = IPOD_TOUCH_GPIO(dev);
    nms->gpio_state = gpio_state;
    memory_region_add_subregion(sysmem, GPIO_MEM_BASE, &gpio_state->iomem);
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);

    // init SDIO
    dev = qdev_new("ipodtouch.sdio");
    IPodTouchSDIOState *sdio_state = IPOD_TOUCH_SDIO(dev);
    nms->sdio_state = sdio_state;
    if (nms->wifi_mac_explicit || nms->bt_mac_explicit) {
        BCMSDIOChip chip = sdio_state->chip;
        if (nms->wifi_mac_explicit) {
            memcpy(chip.mac, nms->wifi_mac, sizeof(chip.mac));
        }
        if (nms->bt_mac_explicit) {
            memcpy(chip.bt_mac, nms->bt_mac, sizeof(chip.bt_mac));
            chip.has_bt_mac = true;
        }
        ipod_touch_sdio_set_chip(sdio_state, &chip);
    }
    /* BCM4325 is soldered onto N72. Disabling host networking must not
     * remove its SDIO function or OTP identity from stock drivers. */
    sdio_state->card_present = true;
    memory_region_add_subregion(sysmem, SDIO_MEM_BASE, &sdio_state->iomem);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_SDIO_IRQ));
    if (nms->wifi) {
        /* Bridge the dongle's 802.3 channel to "-netdev ...,id=wifi0". */
        ipod_touch_sdio_setup_net(sdio_state);
    }

    /* UART interrupt semantics belong to the SoC, not the boot strategy.
     * Both SecureROM and direct-iBoot guests acknowledge S5L UTRSTAT bits. */
    dev = exynos4210_uart_create(UART0_MEM_BASE, 256, 0, serial_hd(0), nms->irq[0][24], true);
    if (!dev) {
        hw_error("Failed to create UART0 device!");
    }

    /*
     * UART1 carries the Bluetooth HCI (the DeviceTree puts a "bluetooth,n72"
     * node under /arm-io/uart1). Its Rx DMA request line is connected below,
     * once DMAC0 exists.
     */
    uart1_dev = exynos4210_uart_create(UART1_MEM_BASE, 256, 1,
                                       it_bt_chardev(serial_hd(1), "BCM4325"),
                                       nms->irq[0][25], true);
    if (!uart1_dev) {
        hw_error("Failed to create UART1 device!");
    }

    dev = exynos4210_uart_create(UART2_MEM_BASE, 256, 2, serial_hd(2), nms->irq[0][26], true);
    if (!dev) {
        hw_error("Failed to create UART0 device!");
    }

    dev = exynos4210_uart_create(UART3_MEM_BASE, 256, 3, serial_hd(3), nms->irq[0][27], true);
    if (!dev) {
        hw_error("Failed to create UART0 device!");
    }

    // init spis
    dev = ipod_touch_spi_create(SPI0_MEM_BASE, s5l8900_get_irq(nms, S5L8720_SPI0_IRQ), 0, "nor", false);
    IPodTouchSPIState *spi0_state = IPOD_TOUCH_SPI(dev);
    spi0_state->nor->nor_path = nms->nor_path;
    spi0_state->nor->boot_args = nms->boot_args;
    if (nms->nor_rw_path[0]) {
        ipod_touch_nor_spi_open_overlay(spi0_state->nor, nms->nor_rw_path, &error_fatal);
    }
    nms->spi0_state = spi0_state;
    qdev_connect_gpio_out(DEVICE(gpio_state), 0,
        qdev_get_gpio_in_named(DEVICE(spi0_state->nor), SSI_GPIO_CS, 0));

    dev = ipod_touch_spi_create(SPI1_MEM_BASE, s5l8900_get_irq(nms, S5L8720_SPI1_IRQ), 1, "none", false);
    IPodTouchSPIState *spi1_state = IPOD_TOUCH_SPI(dev);
    nms->spi1_state = spi1_state;

    ipod_touch_spi_create(SPI2_MEM_BASE, s5l8900_get_irq(nms, S5L8720_SPI2_IRQ), 2, "none", false);
    ipod_touch_spi_create(SPI3_MEM_BASE, s5l8900_get_irq(nms, S5L8720_SPI3_IRQ), 3, "none", false);

    dev = ipod_touch_spi_create(SPI4_MEM_BASE, s5l8900_get_irq(nms, S5L8720_SPI4_IRQ), 4, "multitouch", false);
    IPodTouchSPIState *spi4_state = IPOD_TOUCH_SPI(dev);
    spi4_state->mt->sysic = sysic_state;
    spi4_state->mt->gpio_state = gpio_state;
    nms->spi4_state = spi4_state;

    // init the TVOut instance
    dev = qdev_new("ipodtouch.tvout");
    IPodTouchTVOutState *tvout_state = IPOD_TOUCH_TVOUT(dev);
    nms->tvout_state = tvout_state;
    memory_region_add_subregion(sysmem, TVOUT_MIXER1_MEM_BASE, &tvout_state->mixer1_iomem);
    memory_region_add_subregion(sysmem, TVOUT_MIXER2_MEM_BASE, &tvout_state->mixer2_iomem);
    memory_region_add_subregion(sysmem, TVOUT_SDO_MEM_BASE, &tvout_state->sdo_iomem);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_TVOUT_SDO_IRQ));
    sysbus_connect_irq(busdev, 1, s5l8900_get_irq(nms, S5L8720_TVOUT_VSYNC_IRQ));

    // init the unknown1 module
    dev = qdev_new("ipodtouch.unknown1");
    IPodTouchUnknown1State *unknown1_state = IPOD_TOUCH_UNKNOWN1(dev);
    memory_region_add_subregion(sysmem, UNKNOWN1_MEM_BASE, &unknown1_state->iomem);
    it_realize_into_qom_tree(dev);

    // init the watchdog timer (models reset so the guest can reboot itself)
    dev = qdev_new("ipodtouch.wdt");
    IPodTouchWDTState *wdt_state = IPOD_TOUCH_WDT(dev);
    memory_region_add_subregion(sysmem, WDT_MEM_BASE, &wdt_state->iomem);
    it_realize_into_qom_tree(dev);

    // back the MPVD register window so the power-state path does not fault
    dev = qdev_new("ipodtouch.mpvd");
    IPodTouchMPVDState *mpvd_state = IPOD_TOUCH_MPVD(dev);
    qdev_prop_set_bit(dev, "decode", true);
    memory_region_add_subregion(sysmem, MPVD_MEM_BASE, &mpvd_state->iomem);
    it_realize_into_qom_tree(dev);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s5l8900_get_irq(nms, 45));

    sysbus_create_simple("ipodtouch.h264", H264_MEM_BASE, s5l8900_get_irq(nms, 35));

    // init USB OTG
    dev = ipod_touch_init_usb_otg(s5l8900_get_irq(nms, S5L8720_USB_OTG_IRQ), s5l8720_usb_hwcfg);
    synopsys_usb_state *usb_otg = S5L8900USBOTG(dev);
    nms->usb_otg = usb_otg;
    synopsys_usb_set_tcp_addr(usb_otg, nms->usb_tcp_addr);
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(sysmem, USBOTG_MEM_BASE, &nms->usb_otg->iomem);

    // init two pl080 DMAC0 devices
    dev = qdev_new("pl080");
    PL080State *pl080_1 = PL080(dev);
    object_property_set_link(OBJECT(dev), "downstream", OBJECT(sysmem), &error_fatal);
    memory_region_add_subregion(sysmem, DMAC0_MEM_BASE, &pl080_1->iomem1);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    /*
     * The UART receive request lines. The kernel's serial driver arms a 2048-byte receive channel on the console
     * UART and leaves it armed; on hardware an idle port never asserts its request, so the channel never completes.
     * Unpaced, the DMAC would read 2048 bytes out of an empty FIFO at once and hold a terminal-count interrupt the
     * driver never acknowledges: the boot stops at the Apple logo.
     */
    pl080_attach_paced_peripheral(pl080_1, UART0_RX_DMA_REQ_ID);
    pl080_attach_paced_peripheral(pl080_1, UART1_RX_DMA_REQ_ID);
    /* UART1's is driven: the Bluetooth driver reads URXH by DMA only. */
    sysbus_connect_irq(SYS_BUS_DEVICE(uart1_dev), 2,
                       qemu_allocate_irq(it_uart_rx_dma_req, pl080_1,
                                         UART1_RX_DMA_REQ_ID));
    /* The DT: dmac0 interrupts = <0x10>, dmac1 <0x11>. */
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_DMAC0_IRQ));

    dev = qdev_new("pl080");
    PL080State *pl080_2 = PL080(dev);
    object_property_set_link(OBJECT(dev), "downstream", OBJECT(sysmem), &error_fatal);
    memory_region_add_subregion(sysmem, DMAC1_0_MEM_BASE, &pl080_2->iomem1);
    memory_region_add_subregion(sysmem, DMAC1_1_MEM_BASE, &pl080_2->iomem2);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_DMAC1_IRQ));

    // Init I2C0
    dev = qdev_new("ipodtouch.i2c");
    IPodTouchI2CState *i2c_state = IPOD_TOUCH_I2C(dev);
    i2c_state->base = 0;
    nms->i2c0_state = i2c_state;
    busdev = SYS_BUS_DEVICE(dev);
    memory_region_add_subregion(sysmem, I2C0_MEM_BASE, &i2c_state->iomem);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_I2C0_IRQ));

    // init the PMU
    I2CSlave * pmu = i2c_slave_create_simple(i2c_state->bus, "pcf50633", 0x73);
    spi4_state->mt->pmu = PCF50633(pmu);
    PCF50633(pmu)->usb_cable = nms->usb_attached;
    nms->pmu_state = PCF50633(pmu);
    pcf50633_set_battery_adc(nms->pmu_state, nms->battery_adc);
    pcf50633_set_battery_drain(nms->pmu_state, nms->battery_drain);
    nms->pmu_state->charging_mode = nms->battery_charging;
    /* the PMU's clock and the agent's time sync agree on a pinned date */
    pcf50633_set_rtc_epoch(nms->pmu_state, nms->rtc_epoch);
    ipod_agent_set_clock_offset(nms->agent, nms->pmu_state->rtc_offset);
    qdev_connect_gpio_out(DEVICE(pmu), 0,
                         qdev_get_gpio_in(DEVICE(sysic_state), PMU_WAKE_IRQ));
    qdev_connect_gpio_out_named(DEVICE(pmu), "ap-power", 0,
                                qemu_allocate_irq(ipod_touch_ap_power, nms, 0));

    // init the accelerometer. Keep the handle so the machine's QMP properties
    // (accel-orientation / accel-x/y/z / accel-shake, added in instance_init)
    // can drive it, e.g.  qom-set path=/machine property=accel-orientation value=3
    // The DT accelerometer orientation of 3.0 on; 2.x's says 5, the same mount (ios_dt_mount).
    I2CSlave *accelerometer = i2c_slave_new("lis302dl", 0x1D);
    qdev_prop_set_string(DEVICE(accelerometer), "dt-orientation", "04000000");
    i2c_slave_realize_and_unref(accelerometer, i2c_state->bus, &error_fatal);
    nms->lis302dl_state = LIS302DL(accelerometer);
    lis302dl_apply_attitude(nms->lis302dl_state, nms->accel_pitch, nms->accel_roll, nms->accel_flat);

    // init the audio codec (CS42L58, device tree /arm-io/i2c0/audio0) and the
    // LM48821 speaker amp (/arm-io/i2c0/spkr-amp)
    I2CSlave *codec = i2c_slave_create_simple(i2c_state->bus, "cs42l58", 0x4A);
    I2CSlave *amp = i2c_slave_create_simple(i2c_state->bus, "lm48821", 0x76);

    /*
     * I2S0. The TX FIFO at +0x10 is a PL080 DMA target (dma-parent is
     * dmac0), so PCM arrives as ordinary MMIO writes from the DMA engine.
     *
     * The interrupt goes through the *GPIO* controller, not the VIC. The
     * device tree says i2s0 has interrupts=<0x2c> but its interrupt-parent
     * is the GPIO IC -- the same numbering the multi-touch (0x6d -> group
     * 3, bit 13) and the buttons use -- so 0x2c means GPIO group 1, bit 12,
     * and wiring it as VIC line 0x2c would target an unrelated device.
     *
     * The driver sleeps on it for 10 s before it programs a PL080 channel, and gives up without it; the I2S model
     * raises it itself (it_i2s_arm_ready), which is why it needs the sysic handle.
     */
    dev = qdev_new(TYPE_IPOD_TOUCH_I2S);
    IPOD_TOUCH_I2S(dev)->amplifier = LM48821(amp);
    IPOD_TOUCH_I2S(dev)->codec = CS42L58(codec);
    qdev_connect_clock_in(dev, "lrclk",
                          qdev_get_clock_out(DEVICE(codec), "lrclk"));
    busdev = SYS_BUS_DEVICE(dev);
    IPOD_TOUCH_I2S(dev)->sysic = sysic_state;
    /*
     * The TX DMA request line to dmac0: the driver's channel Config 0x00008a81 is flow type 1 with destination
     * peripheral 10. Unpaced, the PL080 drains the guest's 72 KB audio ring in no time, before it is written.
     */
    IPOD_TOUCH_I2S(dev)->dmac = pl080_1;
    IPOD_TOUCH_I2S(dev)->dma_req_id = I2S0_DMA_REQ_ID;
    pl080_attach_paced_peripheral(pl080_1, I2S0_DMA_REQ_ID);
    IPOD_TOUCH_I2S(dev)->dma_rx_req_id = I2S0_DMA_RX_REQ_ID;
    qdev_prop_set_bit(dev, "host-input", true);
    sysbus_realize(busdev, &error_fatal);
    memory_region_add_subregion(sysmem, I2S0_MEM_BASE,
                                &IPOD_TOUCH_I2S(dev)->iomem);

    // Init I2C1
    dev = qdev_new("ipodtouch.i2c");
    i2c_state = IPOD_TOUCH_I2C(dev);
    nms->i2c1_state = i2c_state;
    i2c_state->base = 1;
    busdev = SYS_BUS_DEVICE(dev);
    memory_region_add_subregion(sysmem, I2C1_MEM_BASE, &i2c_state->iomem);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_I2C1_IRQ));
    
    // Init the light sensor
    I2CSlave *isl29003dl = i2c_slave_new("isl29003dl", 0x44);
    object_property_add_child(OBJECT(machine), "lightsensor", OBJECT(isl29003dl));
    i2c_slave_realize_and_unref(isl29003dl, i2c_state->bus, &error_fatal);
    qdev_connect_gpio_out(DEVICE(isl29003dl), 0,
                          qdev_get_gpio_in(DEVICE(nms->sysic), GPIO_LIGHTSENSOR_IRQ));

    // init the Mikey
    dev = DEVICE(i2c_slave_create_simple(i2c_state->bus, TYPE_CD3272MIKEY, 0x39));
    /* The PMU's inputs 7 (DT mikey function-interrupt_status) and 2 (audio0 function-hp_detect). */
    cd3272_mikey_connect(dev, DEVICE(nms->pmu_state), 7, 2, DEVICE(codec));

    /* AMC (audio media codec) */
    dev = qdev_new(TYPE_IPOD_TOUCH_AMC);
    qdev_prop_set_uint8(dev, "mode", AMC_MODE_DECODE);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    memory_region_add_subregion(sysmem, AMC_MEM_BASE,
                                &IPOD_TOUCH_AMC(dev)->iomem);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_AMC_IRQ));

    // init the FMSS flash controller
    dev = qdev_new("ipodtouch.fmss");
    IPodTouchFMSSState *fmss_state = IPOD_TOUCH_FMSS(dev);
    fmss_state->nand_path = nms->nand_path;
    fmss_state->nand_overlay = nms->nand_overlay[0] ? nms->nand_overlay : NULL;
    nms->fmss_state = fmss_state;
    nms->boot_args_nand_read.notify = ipod_touch_boot_args_before_nand_read;
    notifier_list_add(&fmss_state->before_read, &nms->boot_args_nand_read);
    busdev = SYS_BUS_DEVICE(dev);
    memory_region_add_subregion(sysmem, FMSS_MEM_BASE, &fmss_state->iomem);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_FMSS_IRQ));

    // init the USB module
    dev = qdev_new("ipodtouch.usbphys");
    IPodTouchUSBPhysState *usb_phys_state = IPOD_TOUCH_USB_PHYS(dev);
    nms->usb_phys_state = usb_phys_state;
    qdev_connect_gpio_out_named(dev, "phy-reset", 0,
                               qdev_get_gpio_in_named(DEVICE(nms->usb_otg), "phy-reset", 0));
    memory_region_add_subregion(sysmem, USBPHYS_MEM_BASE, &usb_phys_state->iomem);
    it_realize_into_qom_tree(dev);

    ipod_touch_memory_setup(machine, sysmem, nsas);

    // init the MIPI SDI controller
    dev = qdev_new("ipodtouch.mipidsi");
    IPodTouchMIPIDSIState *mipi_dsi_state = IPOD_TOUCH_MIPI_DSI(dev);
    nms->mipi_dsi_state = mipi_dsi_state;
    memory_region_add_subregion(sysmem, MIPI_DSI_MEM_BASE, &mipi_dsi_state->iomem);
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);

    // init LCD
    dev = qdev_new("ipodtouch.lcd");
    IPodTouchLCDState *lcd_state = IPOD_TOUCH_LCD(dev);
    qdev_prop_set_bit(dev, "planes", true);
    if (nms->panel_w) {
        qdev_prop_set_uint32(dev, "panel-width", nms->panel_w);
        qdev_prop_set_uint32(dev, "panel-height", nms->panel_h);
    }
    lcd_state->sysmem = sysmem;
    lcd_state->mt = spi4_state->mt;
    nms->lcd_state = lcd_state;
    busdev = SYS_BUS_DEVICE(dev);
    memory_region_add_subregion(sysmem, DISPLAY_MEM_BASE, &lcd_state->iomem);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_LCD_IRQ));

    dev = qdev_new("ipodtouch.scaler");
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, SCALER_CSC_MEM_BASE);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, 0x25));

    /*
     * 0x38100000: a block iBoot-385.49's LLB (iPhone OS 2.2/2.2.1) programs in the same routine that latches the
     * security epoch into POWER_ID (+0x40 <- 1, +0x44 <- 0x033f0100, next to the 0x3D700080.. writes). 2.1.1's
     * LLB and every 3.x+ iBoot leave it alone. Unmapped, the store took an external abort and the LLB reset
     * into DFU in a loop, so 2.2 never reached iBoot. Its function is unknown: accepted and read as zero.
     */
    create_unimplemented_device("unknown-38100000", 0x38100000, 0x1000);

    // init SHA1 engine
    dev = qdev_new("ipodtouch.sha1");
    IPodTouchSHA1State *sha1_state = IPOD_TOUCH_SHA1(dev);
    nms->sha1_state = sha1_state;
    busdev = SYS_BUS_DEVICE(dev);
    memory_region_add_subregion(sysmem, SHA1_MEM_BASE, &sha1_state->iomem);
    sysbus_realize(busdev, &error_fatal);
    sysbus_connect_irq(busdev, 0, s5l8900_get_irq(nms, S5L8720_SHA1_IRQ));

    // init AES engine
    dev = qdev_new("ipodtouch.aes");
    IPodTouchAESState *aes_state = IPOD_TOUCH_AES(dev);
    nms->aes_state = aes_state;
    memory_region_add_subregion(sysmem, AES_MEM_BASE, &aes_state->iomem);
    it_realize_into_qom_tree(dev);
    /* The device tree's aes node: interrupts = 0x27. */
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s5l8900_get_irq(nms, S5L8720_AES_IRQ));

    // init PKE engine
    dev = qdev_new("ipodtouch.pke");
    IPodTouchPKEState *pke_state = IPOD_TOUCH_PKE(dev);
    nms->pke_state = pke_state;
    memory_region_add_subregion(sysmem, PKE_MEM_BASE, &pke_state->iomem);
    it_realize_into_qom_tree(dev);

    // init the MBX
    dev = qdev_new("ipodtouch.mbx");
    IPodTouchMBXState *mbx_state = IPOD_TOUCH_MBX(dev);
    nms->mbx_state = mbx_state;
    sysbus_realize(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s5l8900_get_irq(nms, S5L8720_MBX_IRQ));
    memory_region_add_subregion(sysmem, MBX1_MEM_BASE, &mbx_state->iomem1);
    memory_region_add_subregion(sysmem, MBX2_MEM_BASE, &mbx_state->iomem2);

    qemu_register_reset(ipod_touch_cpu_reset, nms);

    /*
     * Route the host keyboard through the modern input handler so we can see
     * the Command modifier (a 0xE0-prefixed extended scancode the legacy path
     * mangles) and tell button combos apart from text. See ipod_touch_kbd_event.
     */
    s_kbd_nms = nms;
    s_kbd_mt = spi4_state->mt;
    qemu_input_handler_register(DEVICE(nms->cpu), &ipod_touch_kbd_handler);

    /*
     * system_powerdown -> the slide-to-power-off gesture (see
     * ipod_touch_powerdown_tick). This is what gives the guest a chance to
     * unmount its filesystems before the machine stops.
     */
    nms->osk_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                  ipod_touch_osk_tick, nms);
    nms->osk_phase = OSK_IDLE;

    nms->pwroff_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     ipod_touch_powerdown_tick, nms);
    nms->pwroff_phase = PWROFF_IDLE;
    qemu_register_powerdown_notifier(&ipod_touch_powerdown_notifier);
}

static void ipod_touch_machine_class_init(ObjectClass *klass, const void *data)
{
    gles_host_class_init(klass);
    object_class_property_add_str(klass, "wifi-mac", ipod_touch_get_wifi_mac,
                                  ipod_touch_set_wifi_mac);
    object_class_property_set_description(klass, "wifi-mac",
        "Provisioned BCM4325 card MAC (unset keeps the legacy card identity)");
    object_class_property_add_str(klass, "bt-mac", ipod_touch_get_bt_mac,
                                  ipod_touch_set_bt_mac);
    object_class_property_set_description(klass, "bt-mac",
        "Provisioned Bluetooth address in the BCM4325 card's Apple OTP");
    object_class_property_add_str(klass, "direct-iboot", ipod_touch_get_direct_iboot, ipod_touch_set_direct_iboot);
    object_class_property_add_str(klass, "panel", ipod_touch_get_panel, ipod_touch_set_panel);
    object_class_property_add_str(klass, "direct-llb", ipod_touch_get_direct_llb, ipod_touch_set_direct_llb);
    object_class_property_add_str(klass, "aes-uid", ipod_touch_get_aes_uid, ipod_touch_set_aes_uid);
    object_class_property_set_description(klass, "aes-uid",
        "UID (and non-KBAG GID) AES operations: 'legacy' (default; keeps keys existing images "
        "were made with), 'engine' (processed like the hardware, with a stand-in key; 4.x "
        "data protection needs it) or 'hardware' (the engine, and the mode register reads "
        "back, so each request has the direction the guest set; images made for it only)");
    object_class_property_add_str(klass, "gid-blobs", ipod_touch_get_gid_blobs, ipod_touch_set_gid_blobs);
    object_class_property_set_description(klass, "gid-blobs",
        "File of 64-byte KBAG || IV-key records extending the AES engine's GID table");
    object_class_property_add(klass, "osk", "bool", ipod_touch_get_osk,
                              ipod_touch_set_osk, NULL, NULL);
    object_class_property_set_description(klass, "osk",
        "Type host keys by tapping the legacy on-screen keyboard");
    MachineClass *mc = MACHINE_CLASS(klass);
    mc->desc = "iPod Touch";
    mc->init = ipod_touch_machine_init;
    mc->max_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm1176");
    mc->minimum_page_bits = 12;   /* the CPUs never map a page under 4K */
}

static const TypeInfo ipod_touch_machine_info = {
    .name          = TYPE_IPOD_TOUCH_MACHINE,
    .parent        = TYPE_MACHINE,
    .interfaces    = arm_machine_interfaces,
    .instance_size = sizeof(IPodTouchMachineState),
    .class_size    = sizeof(IPodTouchMachineClass),
    .class_init    = ipod_touch_machine_class_init,
    .instance_init = ipod_touch_instance_init,
    .instance_finalize = ipod_touch_instance_finalize,
};

static void ipod_touch_machine_types(void)
{
    type_register_static(&ipod_touch_machine_info);
}

type_init(ipod_touch_machine_types)
