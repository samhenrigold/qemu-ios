/* The iPhone 5's GPS has no position before the modem is on its network: one that came first made iOS 8's CommCenter
 * abort at every restart. Without a network it has one a minute after the radio is on, however long the start took.
 * SLICE hw/usb/dev-mdm9x15.c define MDM_PDS_(ASSISTED|COLD|LOW_POWER)_MS
 * SLICE hw/usb/dev-mdm9x15.c fn mdm_pds_acquired
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
typedef struct {
    bool registered;
    int cfun;
} IosBbCore;
typedef struct {
    struct {
        IosBbCore bb;
    } *baseband;
    int64_t pds_acquired_ms;
    bool pds_radio_on;
} MDM9x15State;

static bool mdm_registered(IosBbCore *bb) { return bb->registered; }
#include "slice.h"

int main(void)
{
    __typeof__(*((MDM9x15State *)0)->baseband) modem = {{false, 4}};
    MDM9x15State s = {.baseband = &modem};

    /* A slow start: 72 s from locationd's question to the radio, then 8 s to the network. */
    assert(!mdm_pds_acquired(&s, 1000) && !mdm_pds_acquired(&s, 72999));
    modem.bb.cfun = 1;
    assert(!mdm_pds_acquired(&s, 73000) && !mdm_pds_acquired(&s, 80999));
    modem.bb.registered = true;
    assert(!mdm_pds_acquired(&s, 81000) && !mdm_pds_acquired(&s, 83999) && mdm_pds_acquired(&s, 84000));
    modem.bb.registered = false; /* it keeps the position it has */
    modem.bb.cfun = 4;
    assert(mdm_pds_acquired(&s, 85000));

    /* No network to be had. */
    s.pds_acquired_ms = 0;
    s.pds_radio_on = false;
    modem.bb.cfun = 1;
    assert(!mdm_pds_acquired(&s, 100000) && !mdm_pds_acquired(&s, 159999) && mdm_pds_acquired(&s, 160000));

    /* Started in airplane mode. */
    s.pds_acquired_ms = 0;
    s.pds_radio_on = false;
    modem.bb.cfun = 4;
    assert(!mdm_pds_acquired(&s, 200000) && mdm_pds_acquired(&s, 200000 + MDM_PDS_LOW_POWER_MS));
    puts("PASS: the first position follows the network, or a minute of the radio without one");
}
