/* The iPhone OS 1.x guest patches: AppleWolfsonAudio's message handler no longer clears the word after a message's
 * argument for any message but CanSystemSleep (the root domain's retain count, on DisplayDims: issue 149's empty
 * panic on a slow host), and the USB wrangler's phyRegistered is guarded; both again after a restart.
 *
 * SLICE hw/arm/ipod_touch_1g.c fn n45_usb_wrangler_quirk n45_write32 n45_find_audio_message_store n45_guest_patches
 * PKG glib-2.0
 */
#include <glib.h>
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define N45_RAM_BASE 0x08000000u
#define N45_RAM_SIZE 0x4000u
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MEMTXATTRS_UNSPECIFIED 0
#define MEMTX_OK 0
#define HWADDR_PRIx PRIx64
#define cpu_to_le32(v) (v)
#define qemu_log_mask(...) ((void)0)
typedef uint64_t hwaddr;
typedef struct { void *nsas; bool usb_wrangler_quirk; } IPodTouch1GMachineState;
static uint32_t ram[N45_RAM_SIZE / 4];
static int writes;
static int address_space_read(void *as, hwaddr a, int attrs, void *buf, size_t n)
{
    memcpy(buf, (char *)ram + (a - N45_RAM_BASE), n);
    return MEMTX_OK;
}
static int address_space_write(void *as, hwaddr a, int attrs, const void *buf, size_t n)
{
    writes++;
    memcpy((char *)ram + (a - N45_RAM_BASE), buf, n);
    return MEMTX_OK;
}
#include "slice.h"

/* 4A102's c04de530 up to its first branch, and the wrangler's phyRegistered with a "ldr pc,[r3,#0x54]" before it */
static const uint32_t handler[] = { 0xe92d40f0, 0xe3a01000, 0xe59d5014, 0xe59f30e0, 0xe28d700c,
                                    0xe1520003, 0xe1a04000, 0xe5851004, 0x0a000003 };
static const uint32_t wrangler[] = { 0xe593f054, 0, 0xe595006c, 0xe5903000, 0xe1a0e00f, 0xe593f054, 0xe5854068 };

static void load_kernel(void)
{
    memset(ram, 0, sizeof(ram));
    memcpy(ram + 100, wrangler, sizeof(wrangler));
    memcpy(ram + 0x400, handler, sizeof(handler));
}

int main(void)
{
    IPodTouch1GMachineState s = { .usb_wrangler_quirk = true };

    n45_guest_patches(&s);          /* iBoot's own timer write: no kernel yet */
    assert(!writes);
    for (int boot = 0; boot < 2; boot++) {
        load_kernel();
        n45_guest_patches(&s);
        uint32_t want[ARRAY_SIZE(handler)];
        memcpy(want, handler, sizeof(want));
        want[7] = 0x05851004;       /* streq r1,[r5,#4]: Z is still cmp r2,r3's */
        assert(!memcmp(ram + 0x400, want, sizeof(want)));
        assert(ram[104] == 0x15903000 && ram[103] == 0xe3500000);
        writes = 0;
        n45_guest_patches(&s);      /* a patched kernel is left alone */
        assert(!writes);
    }
    /* another handler: the store already behind its test */
    load_kernel();
    ram[0x407] = 0x0a000003;
    ram[0x408] = 0xe5851004;
    s.usb_wrangler_quirk = false;
    n45_guest_patches(&s);
    assert(!writes);
    puts("PASS: the audio driver's message handler and the USB wrangler are guarded, once a boot");
}
