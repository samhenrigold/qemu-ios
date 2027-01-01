/* More frames at once than the dongle holds for the host: the ones the net layer kept follow as the host reads, in order,
 * and not behind the network's next one.
 * SLICE include/hw/arm/ipod_touch_sdio.h typedef SDPCMFrame
 * SLICE:fn hw/arm/ipod_touch_sdio.c fn sdio_fullmac_can_receive sdpcm_take
 * PKG glib-2.0
 */
#include <glib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "slice.h"
#define SDPCM_INTSTATUS 0
#define I_HMB_FRAME_IND 1
typedef struct { GQueue *rx_fifo; struct { void *nic; } fullmac; uint32_t status; } IPodTouchSDIOState;
static IPodTouchSDIOState s;
static GQueue *kept;
static uint32_t sdpcm_reg_read(IPodTouchSDIOState *d, unsigned reg) { return d->status; }
static void sdpcm_reg_write(IPodTouchSDIOState *d, unsigned reg, uint32_t value) { d->status = value; }
static void *qemu_get_queue(void *nic) { return nic; }
static void qemu_flush_queued_packets(void *nc);
#include "fn.h"

static void deliver(uint8_t number)
{
    SDPCMFrame *f = g_new0(SDPCMFrame, 1);

    f->data = g_memdup2(&(uint8_t[4]){ number }, 4);
    f->len = 4;
    g_queue_push_tail(s.rx_fifo, f);
    s.status |= I_HMB_FRAME_IND;
}

static void qemu_flush_queued_packets(void *nc)     /* as net/queue.c */
{
    while (!g_queue_is_empty(kept) && sdio_fullmac_can_receive(&s)) {
        deliver(GPOINTER_TO_UINT(g_queue_pop_head(kept)));
    }
}

static void network_sends(uint8_t number)
{
    if (!sdio_fullmac_can_receive(&s)) {
        g_queue_push_tail(kept, GUINT_TO_POINTER(number));
        return;
    }
    deliver(number);
    qemu_flush_queued_packets(NULL);
}

static uint8_t host_reads(void)
{
    uint8_t first[3], rest[3];

    sdpcm_take(&s, g_queue_peek_head(s.rx_fifo), first, sizeof(first));
    sdpcm_take(&s, g_queue_peek_head(s.rx_fifo), rest, sizeof(rest));
    return first[0];
}

int main(void)
{
    uint8_t next = 1;

    s.rx_fifo = g_queue_new();
    s.fullmac.nic = &s;
    kept = g_queue_new();
    for (uint8_t i = 1; i <= 40; i++) {
        network_sends(i);
    }
    for (; next <= 10; next++) {
        assert(host_reads() == next);
    }
    network_sends(41);
    for (; next <= 41; next++) {
        assert(s.status & I_HMB_FRAME_IND);
        assert(host_reads() == next);
    }
    assert(!(s.status & I_HMB_FRAME_IND) && g_queue_is_empty(s.rx_fifo));
    g_queue_free(s.rx_fifo);
    g_queue_free(kept);
    puts("PASS: frames beyond the dongle's queue reach the host in order");
}
