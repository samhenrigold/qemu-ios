/* A guest that takes its enumerated USB device off the bus (a core soft reset with an address assigned, as iOS 7 does
 * after "Trust This Computer?") unplugs it from the host bridge, which is dialed again at once. The resets of a boot,
 * before any address, leave the link alone.
 * SLICE:types include/hw/arm/ipod_touch_usb_otg.h range // Maximums supported by OIB | DeviceState *ipod_touch_init_usb_otg
 * SLICE hw/arm/ipod_touch_usb_otg.c define TCP_USB_REPLUG_MS
 * SLICE hw/arm/ipod_touch_usb_otg.c fn synopsys_usb_write
 * CFLAGS -fno-sanitize=shift
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef int SysBusDevice, MemoryRegion, qemu_irq, tcp_usb_state_t;
typedef int64_t QEMUTimer;
typedef uint64_t hwaddr;
#include "types.h"
#define HWADDR_FMT_plx "%016llx"
#define LOG_UNIMP 0
#define QEMU_CLOCK_REALTIME 0
#define qemu_log_mask(...) ((void)0)
#define TRACE_PRINTF(...) ((void)0)
static int links = 1, dials;
static bool synopsys_usb_trace_enabled(void) { return false; }
static void synopsys_usb_update_irq(synopsys_usb_state *s) {}
static void synopsys_usb_in_ep_write(synopsys_usb_state *s, int ep, hwaddr a, uint32_t v) {}
static void synopsys_usb_out_ep_write(synopsys_usb_state *s, int ep, hwaddr a, uint32_t v) {}
static void synopsys_usb_host_rearm(synopsys_usb_state *s, int64_t ms) {}
static void synopsys_usb_tcp_start(synopsys_usb_state *s) { dials += !s->tcp_connected; }
static void tcp_usb_cleanup(tcp_usb_state_t *t) { links--; }
static int64_t qemu_clock_get_ms(int clock) { return 1000; }
static void timer_mod(QEMUTimer *t, int64_t at) { *t = at; }
#include "slice.h"

int main(void)
{
    QEMUTimer retry = 4000;
    static synopsys_usb_state s;
    s.tcp_connected = true;
    s.tcp_retry_timer = &retry;

    synopsys_usb_write(&s, GRSTCTL, GRSTCTL_CORESOFTRESET, 4);
    assert(s.tcp_connected && links == 1 && retry == 4000);

    synopsys_usb_write(&s, DCFG, 1 << DCFG_DEVICEADDR_SHIFT, 4);
    synopsys_usb_write(&s, GRSTCTL, GRSTCTL_CORESOFTRESET, 4);
    assert(!s.tcp_connected && links == 0 && retry > 1000 && retry < 2000);
    puts("usb-otg-replug: ok");
    return 0;
}
