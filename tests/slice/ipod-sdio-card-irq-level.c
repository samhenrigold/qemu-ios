/* The card's interrupt is a level behind a mask. What the host did not take is told again when it lets the card in again:
 * a download stood still otherwise until the next frame. While it is shut out the line stays down: 3.1.3's handler leaves
 * a masked bit in the status, and was called without end.
 * SLICE include/hw/arm/ipod_touch_sdio.h define SDIO_(CMD|ARGU|STATE|STAC|DSTA|CSR|IRQ|IRQMASK|BADDR|BLKLEN|NUMBLK)
 * SLICE hw/arm/ipod_touch_sdio.c fn update_irq raise_irq_soon ipod_touch_sdio_card_irq ipod_touch_sdio_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t hwaddr;
typedef struct IPodTouchSDIOState {
    uint32_t cmd, arg, state, stac, csr, irq_reg, irq_mask, baddr, blklen, numblk;
    uint64_t mmio_ops;
    struct { bool dongle_started; } fullmac;
    int irq;
    void *mrvl;
} IPodTouchSDIOState;
#define trace_sdio(...) ((void)0)
#define SDPCM_INTSTATUS 0
#define SDPCM_HOSTINTMASK 1
static uint32_t core[2];
static int line;
static uint32_t sdpcm_reg_read(IPodTouchSDIOState *s, uint32_t off) { return core[off]; }
static void sdio_exec_cmd(IPodTouchSDIOState *s) { assert(!"no command here"); }
static void qemu_set_irq(int irq, int level) { line = level; }
#include "slice.h"
#define CARD 0x2
#define DONE 0x1

int main(void)
{
    IPodTouchSDIOState s = { .fullmac.dongle_started = true };

    core[SDPCM_HOSTINTMASK] = 0xe0;
    ipod_touch_sdio_write(&s, SDIO_IRQMASK, CARD | DONE, 4);
    assert(!line);

    core[SDPCM_INTSTATUS] = 0x40;
    raise_irq_soon(&s, CARD);
    assert(line);
    ipod_touch_sdio_write(&s, SDIO_IRQMASK, DONE, 4);
    assert(!line);
    ipod_touch_sdio_write(&s, SDIO_IRQ, CARD, 4);
    raise_irq_soon(&s, CARD);           /* another frame */
    assert(!line);
    raise_irq_soon(&s, DONE);           /* the end of a transfer */
    assert(line);
    ipod_touch_sdio_write(&s, SDIO_IRQ, CARD | DONE, 4);
    assert(!line);
    ipod_touch_sdio_write(&s, SDIO_IRQMASK, CARD | DONE, 4);
    assert(line && s.irq_reg == CARD);

    core[SDPCM_INTSTATUS] = 0;
    ipod_touch_sdio_write(&s, SDIO_IRQ, CARD, 4);
    ipod_touch_sdio_write(&s, SDIO_IRQMASK, DONE, 4);
    ipod_touch_sdio_write(&s, SDIO_IRQMASK, CARD | DONE, 4);
    assert(!line && !s.irq_reg);
    puts("PASS: the card's interrupt waits behind the mask, and is told when the host lets it in");
}
