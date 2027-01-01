/* The iPhone 5's GPS has no position before the modem is on its network: one that came first made iOS 8's CommCenter
 * abort at every restart. Without a network it has one after a minute.
 * SLICE hw/usb/dev-mdm9x15.c define MDM_PDS_(ASSISTED|COLD)_MS
 * SLICE hw/usb/dev-mdm9x15.c fn mdm_pds_acquired
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
typedef struct {
    bool registered;
} IosBbCore;
typedef struct {
    struct {
        IosBbCore bb;
    } *baseband;
    int64_t pds_acquired_ms;
} MDM9x15State;

static bool mdm_registered(IosBbCore *bb) { return bb->registered; }
#include "slice.h"

int main(void)
{
    __typeof__(*((MDM9x15State *)0)->baseband) modem = {{false}};
    MDM9x15State s = {.baseband = &modem};

    assert(!mdm_pds_acquired(&s, 1000) && !mdm_pds_acquired(&s, 9000));
    modem.bb.registered = true;
    assert(!mdm_pds_acquired(&s, 9100) && !mdm_pds_acquired(&s, 12000));
    assert(mdm_pds_acquired(&s, 12100));
    modem.bb.registered = false; /* it keeps the position it has */
    assert(mdm_pds_acquired(&s, 13000));

    s.pds_acquired_ms = 0;
    assert(!mdm_pds_acquired(&s, 20000) && !mdm_pds_acquired(&s, 79999) && mdm_pds_acquired(&s, 80000));
    puts("PASS: the first position follows the network, or a minute without one");
}
