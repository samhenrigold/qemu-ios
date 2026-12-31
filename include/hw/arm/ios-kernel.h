/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_IOS_KERNEL_H
#define HW_ARM_IOS_KERNEL_H

#include "exec/hwaddr.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "system/memory.h"

/* From the start of DRAM, the kernel's own code (a few MB in every build). */
#define IOS_KERNEL_TEXT_MAX (4 * MiB)

/* A Thumb BL at `at`: the offset it branches by. */
static inline bool ios_thumb_bl(const uint8_t *at, int32_t *offset)
{
    uint32_t a = lduw_le_p(at), b = lduw_le_p(at + 2);
    uint32_t s = (a >> 10) & 1, i1 = !(((b >> 13) & 1) ^ s), i2 = !(((b >> 11) & 1) ^ s);

    *offset = sextract32(s << 24 | i1 << 23 | i2 << 22 | (a & 0x3ff) << 12 | (b & 0x7ff) << 1, 0, 25);
    return (a & 0xf800) == 0xf000 && (b & 0xd000) == 0xd000;
}

static inline void ios_put_thumb_bl(uint8_t *at, int32_t offset)
{
    uint32_t s = (offset >> 24) & 1, j1 = !(((offset >> 23) & 1) ^ s), j2 = !(((offset >> 22) & 1) ^ s);

    stw_le_p(at, 0xf000 | s << 10 | ((offset >> 12) & 0x3ff));
    stw_le_p(at + 2, 0xd000 | j1 << 13 | j2 << 11 | ((offset >> 1) & 0x7ff));
}

/*
 * iPhone OS 3.x: bsd_init starts the memory status (jetsam) thread fifteen calls before domaininit, and the first thing
 * that thread does is post a kernel event, under a lock domaininit makes: run in between, it panics ("kernel abort type
 * 4", fault_addr 0). It has a lower priority than bsd_init, so it runs there only when bsd_init waits, which is when a
 * driver's thread lost its turn while it held the kernel's memory map. Nothing in the hardware prevents that: a device
 * is only fast enough that it's rare, and a busy host isn't. iOS 4.0 makes the call after domaininit, and so does a 3.x
 * kernel after this. Guest patch (fidelity class P): the sixteen calls take no arguments and follow each other in every
 * 3.x kernel; the function called is known by its instructions.
 *
 * Returns where in `image` the calls are, IOS_JETSAM_CALLS_SIZE bytes, or -1: another iOS, or done already.
 */
#define IOS_JETSAM_CALLS      16
#define IOS_JETSAM_CALLS_SIZE (4 * IOS_JETSAM_CALLS)

static inline ssize_t ios_jetsam_after_domains(uint8_t *image, size_t length)
{
    /* push; add r7; bl; ldr r4; str; bl; ldr r3; mov r1, r0 (two encodings); str; ldr r0; bl: 0 is any */
    static const uint16_t start[] = {0xb590, 0xaf01, 0, 0, 0x4c0b, 0x6020, 0, 0, 0x4b0a, 0, 0x6018, 0x480a, 0, 0,
                                     0x4b09, 0x6821, 0x6018, 0, 0, 0x4b08, 0x4908, 0x6018, 0x4808, 0x6800};

    for (size_t i = 0; i + IOS_JETSAM_CALLS_SIZE <= length; i += 2) {
        int32_t offset[IOS_JETSAM_CALLS];
        int n = 0;

        while (n < IOS_JETSAM_CALLS && ios_thumb_bl(image + i + 4 * n, &offset[n])) {
            n++;
        }
        int64_t function = (int64_t)i + 4 + offset[0];
        if (n < IOS_JETSAM_CALLS || function < 0 || function + sizeof(start) > length) {
            continue;
        }
        n = 0;
        while (n < ARRAY_SIZE(start) && (!start[n] || lduw_le_p(image + function + 2 * n) == start[n])) {
            n++;
        }
        if (n < ARRAY_SIZE(start)) {
            continue;
        }
        for (n = 1; n < IOS_JETSAM_CALLS; n++) {
            ios_put_thumb_bl(image + i + 4 * (n - 1), offset[n] + 4);
        }
        ios_put_thumb_bl(image + i + 4 * (n - 1), offset[0] - 4 * (n - 1));
        return i;
    }
    return -1;
}

/* The same in the RAM iBoot left the kernel in, which starts at `base`. */
static inline void ios_ram_jetsam_after_domains(AddressSpace *as, hwaddr base)
{
    g_autofree uint8_t *text = g_malloc(IOS_KERNEL_TEXT_MAX);
    ssize_t at;

    if (address_space_read(as, base, MEMTXATTRS_UNSPECIFIED, text, IOS_KERNEL_TEXT_MAX) != MEMTX_OK) {
        return;
    }
    at = ios_jetsam_after_domains(text, IOS_KERNEL_TEXT_MAX);
    if (at >= 0) {
        address_space_write(as, base + at, MEMTXATTRS_UNSPECIFIED, text + at, IOS_JETSAM_CALLS_SIZE);
        qemu_log_mask(LOG_UNIMP, "bsd_init: the memory status thread starts after domaininit, 0x%" HWADDR_PRIx "\n",
                      base + at);
    }
}
#endif
