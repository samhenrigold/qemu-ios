/* Masking a pending TV-out source must retire the external interrupt line. Frames tick only while the mixer runs
 * on a clocked SDO.
 *
 * SLICE include/hw/arm/ipod_touch_tvout.h define SDO_|MXR_
 * SLICE hw/arm/ipod_touch_tvout.c fn tvout_ack_vblank tvout_update_irq tvout_running tvout_arm tvout_vblank ipod_touch_tvout_sdo_write ipod_touch_tvout_mixer1_write tvout_post_load ipod_touch_tvout_reset
 */
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#define TVT(...) ((void)0)
#define QEMU_CLOCK_VIRTUAL 0
typedef uint64_t hwaddr;
typedef struct {
    uint32_t sdo_clkcon,sdo_config,sdo_irq,sdo_irq_mask,mixer1_cfg,mixer1_intstat,mixer1_status,mixer2_status,mixer2_cfg;
    int *irq,*irq2;
    bool irq2_pending;
    int vblank_timer;
} IPodTouchTVOutState;
typedef IPodTouchTVOutState DeviceState;
#define IPOD_TOUCH_TVOUT(s) (s)
static void qemu_set_irq(int *irq,int value) { *irq=!!value; }
static void qemu_irq_lower(int *irq) { *irq=0; }
static int64_t qemu_clock_get_ns(int clock) { return 0; }
static bool armed;
static bool timer_pending(int timer) { return armed; }
static void timer_mod(int timer,int64_t deadline) { armed=true; }
static void timer_del(int timer) { armed=false; }
#include "slice.h"
/* The timer firing: no longer pending, then its callback. */
static void fire(IPodTouchTVOutState *s) { armed=false; tvout_vblank(s); }
int main(void) {
    int irq=0,irq2=0;
    IPodTouchTVOutState s={.irq=&irq,.irq2=&irq2};
    fire(&s);assert(!irq && !armed); /* Stopped clocks do not generate frames, nor tick. */
    ipod_touch_tvout_sdo_write(&s,SDO_CLKCON,1,4);assert(!armed);
    ipod_touch_tvout_mixer1_write(&s,MXR_STATUS,1,4);assert(armed);
    assert(!irq); /* Register writes must not complete their own frame. */
    fire(&s);assert(irq && armed);ipod_touch_tvout_sdo_write(&s,SDO_IRQ,1,4);
    tvout_vblank(&s);assert(irq && s.sdo_irq==1 && (s.mixer1_status & 4));
    ipod_touch_tvout_sdo_write(&s,SDO_IRQMASK,1,4);
    assert(!irq && s.sdo_irq==1); /* Status survives; delivery is masked. */
    tvout_vblank(&s);assert(!irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQMASK,0,4);assert(irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQ,2,4);assert(irq && s.sdo_irq==1);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQ,1,4);assert(!irq && !s.sdo_irq);
    ipod_touch_tvout_mixer1_write(&s,MXR_STATUS,1,4);assert(!irq);
    tvout_vblank(&s);assert(irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQMASK,~0u,4);assert(!irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQ,~0u,4);assert(!s.sdo_irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQMASK,0,4);assert(!irq);
    /* Reproduce the guest handler: ACK then queue another frame. There must
     * be no immediate interrupt feedback loop, however often it writes. */
    for (int i=0;i<100;i++) {
        ipod_touch_tvout_mixer1_write(&s,MXR_STATUS,1,4);
        assert(!irq);
    }
    tvout_vblank(&s);assert(irq);
    ipod_touch_tvout_sdo_write(&s,SDO_IRQ,1,4);
    ipod_touch_tvout_sdo_write(&s,SDO_CLKCON,0,4);
    fire(&s);assert(!irq && !armed); /* the clock gated: the ticks stop */
    s.sdo_irq=1;s.sdo_irq_mask=1;irq=1;
    tvout_post_load(&s,3);assert(!irq);
    s.sdo_irq_mask=0;tvout_post_load(&s,3);assert(irq);
    s.mixer1_status=7;tvout_post_load(&s,2);assert(!s.mixer1_status);
    s.irq2_pending=true;irq2=1;
    armed=true;ipod_touch_tvout_reset(&s);
    assert(!irq && !irq2 && !s.sdo_irq && !s.mixer1_status && !armed);
    tvout_vblank(&s);assert(!irq);
    puts("PASS: paced TV-out frames, clock gating, masking, W1C and restore");
}
