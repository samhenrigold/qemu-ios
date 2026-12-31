/*
 * What hangs off the iPhone 5's (S5L8950, N42AP) i2c0: the D1972 PMU, the
 * TriStar accessory switch and the LM3534 backlight driver.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/cutils.h"
#include "hw/arm/ipod_touch_buttons.h"
#include "hw/arm/s5l8950.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/rtc.h"
#include "system/runstate.h"
#include "trace.h"

/* The PMU took the guest's power-off (standby, or the charging halt), the
 * evidence a QEMU SHUTDOWN event alone isn't (qemu_ios_ui's clean stop). */
static int a6_guest_shutdown;

bool s5l8950_guest_shutdown_confirmed(void)
{
    return qatomic_read(&a6_guest_shutdown);
}

void s5l8950_guest_shutdown(void)
{
    qatomic_set(&a6_guest_shutdown, 1);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

/* The D1972: N42's driver starts an ADC conversion with register 48 bit 5 and takes its end at event register 2 bit 5
 * (80bdc86c..c8de); the 12-bit result is in registers 49/4a (80bde192..e1c0). The readings are fixed, not a measured
 * phone's. */
typedef struct A6PMU {
    I2CSlave parent_obj;
    uint8_t regs[256], reg;
    unsigned log_count;
    uint32_t chip;
    bool address;
    uint32_t rtc_latch;
    int64_t clock_offset;   /* the machine's rtc-epoch less the host's clock, 0 without one */
    qemu_irq irq, ap_power;
    qemu_irq gpio[18];
    bool ap_off, ap_waking;
    QEMUTimer *adc_timer, *alarm_timer;
} A6PMU;
/*
 * Where each of Dialog's parts keeps the same things, from their drivers'
 * reads and writes: N42's D1972 (11A465), the iPad 2's D1946 (9B206), the iPad
 * 3's D1974 and the iPad 4's D2018 (11A465 of J1 and P101).
 */
typedef struct A6PMUMap {
    uint8_t event, events;      /* first event register, how many */
    uint8_t status, mask;       /* first of each */
    uint8_t standby;            /* 1: standby, 2: hibernate */
    uint8_t adc;                /* control, then the result's low nibble and high byte */
    uint8_t adc_start;          /* in control, over the channel */
    uint8_t adc_event, adc_done; /* the event register, and its bit */
    uint8_t alarm_event;        /* bit 0: the RTC alarm; the alarm's registers end 2 before rtc */
    uint8_t rtc, gpio, gpios;
    uint8_t restart, halt;      /* and what tells a restart from a halt under power */
} A6PMUMap;
static const A6PMUMap *a6_pmu_map(const A6PMU *s)
{
    static const A6PMUMap d1972 = {1, 9, 0x0a, 0x12, 0x1b, 0x48, 0x20, 2, 0x20, 6, 0x64, 0x68, 12, 0x99, 0xb0};
    static const A6PMUMap d1946 = {1, 9, 0x0a, 0x12, 0x1b, 0x43, 0x20, 2, 0x20, 7, 0x5d, 0x61, 18, 0x80, 0xaf};
    static const A6PMUMap d1974 = {1, 10, 0x0b, 0x15, 0x1f, 0x44, 0x20, 10, 0x04, 8, 0x60, 0x64, 16, 0x82, 0xb6};
    static const A6PMUMap d2018 = {1, 10, 0x0b, 0x15, 0x1f, 0x48, 0x40, 10, 0x04, 8, 0x64, 0x68, 17, 0x86, 0xbb};

    switch (s->chip) {
    case 0x1946: return &d1946;
    case 0x1974: return &d1974;
    case 0x2018: return &d2018;
    default: return &d1972;
    }
}
static void a6_pmu_set_ap_power(A6PMU *s, bool on)
{
    if (!s->ap_power || s->ap_off != on) {
        return;
    }
    s->ap_off = !on;
    s->ap_waking = on;
    qemu_set_irq(s->ap_power, on);
}
static void a6_pmu_irq_update(A6PMU *s)
{
    const A6PMUMap *m = a6_pmu_map(s);
    bool pending = false;
    for (unsigned i = 0; i < m->events; i++) {
        pending |= s->regs[m->event + i] & ~s->regs[m->mask + i];
    }
    /* Original DT: PMU interrupt is GPIO 6, active low. */
    qemu_set_irq(s->irq, !pending);
    if (pending && s->ap_off) {
        a6_pmu_set_ap_power(s, true);
    }
}
void a6_pmu_reassert(DeviceState *dev)
{
    a6_pmu_irq_update((A6PMU *)dev);
}
void a6_pmu_cancel_resume(DeviceState *dev)
{
    A6PMU *s = (A6PMU *)dev;
    s->ap_waking = false;
    s->ap_off = false;
}
bool a6_pmu_take_suspend(DeviceState *dev)
{
    A6PMU *s = (A6PMU *)dev;
    uint8_t halt = a6_pmu_map(s)->halt;
    if ((s->regs[halt] & 0xd0) != 0x80) {
        return false;
    }
    /* N42 LLB 1000b7f4 consumes this marker with AND2f/OR40. */
    s->regs[halt] = (s->regs[halt] & 0x2f) | 0x40;
    s->ap_waking = false;
    s->ap_off = false;
    return true;
}
/* Original N42 wake decoder at 80bdd47a/80bdd492 maps event1 bits
 * 1/0 to hold/menu. Preserve the latch while masked, as with ADC events. */
void a6_pmu_button(DeviceState *dev, bool hold)
{
    A6PMU *s = (A6PMU *)dev;
    s->regs[1] |= hold ? 2 : 1;
    a6_pmu_irq_update(s);
    /* Home/Hold are physical wake inputs even when IRQ delivery is masked. */
    if (s->ap_off) {
        a6_pmu_set_ap_power(s, true);
    }
}
static void a6_pmu_adc_complete(void *opaque)
{
    A6PMU *s = opaque;
    const A6PMUMap *m = a6_pmu_map(s);
    uint8_t adc = m->adc;
    uint16_t raw = 0x800;
    unsigned channel = s->regs[adc] & (m->adc_start - 1);
    /* N42's calibration resistor and external NTCs are separate analog
     * inputs. Equal counts make the native calibration correction force
     * the external sensors to the reference resistor's temperature. */
    if (channel == 10) {
        raw = 256;
    } else if (channel >= 11 && channel <= (m->adc_event == 2 ? 14 : 18)) {
        raw = 800;
    }
    if (channel == 6) {
        /* Channel 6 is the Lightning port's USB data lines, which TriStar
         * switches to the ADC to tell a host from a charger (its switch
         * writes 01=0c and 0d around each conversion). A host's pull-downs
         * hold them at 0 V, as the D1815's brick-ID mux reads for one
         * (s5l8930_i2c.c). Mid-scale read as no host: AppleARMPMUCharger
         * called the cable Detached right after the OTG driver started, the
         * device never connected and no host (usbmuxd, or the OTG model's
         * built-in one) got past its first SETUP. */
        raw = 0;
    }
    s->regs[adc + 1] = raw & 0xf;
    s->regs[adc + 2] = raw >> 4;
    s->regs[adc] &= ~m->adc_start;
    s->regs[m->adc_event] |= m->adc_done;
    a6_pmu_irq_update(s);
    qemu_log_mask(LOG_UNIMP, "A6 PMU ADC channel%u raw%u completed\n",
                  channel, raw);
}
/* N42 D1972 getRTC at 80bddfa0 reads64..67 twice until equal.
 * PMURTC adds its persisted offset at A5..A8 (80be56e4/80be57b4).
 * Reuse the older Dialog model's QEMU RTC clock, with a coherent LE read. */
static uint32_t a6_pmu_rtc_clock(const A6PMU *s)
{
    struct tm tm;
    qemu_get_timedate(&tm, 0);
    return (uint32_t)(mktimegm(&tm) + s->clock_offset);
}
/*
 * The Dialog parts' RTC alarm: a counter value (LE) and the control register after it, bit 6 armed. True once it is
 * due, else the timer is set for its second. The kernel of iOS 8 and later (AppleD1972PMURTC, 14G57 810ea954) arms it
 * 2 s ahead to pair the counter with mach time for kern.monotonicclock_usecs and waits 2 s for the event; without one
 * each of timed's reads stalled for those 2 s and failed, and what it was told meanwhile (lockdown's time zone) waited
 * behind them.
 */
bool dialog_rtc_alarm_due(QEMUTimer *timer, const uint8_t *alarm, uint32_t now)
{
    int64_t left = (int64_t)ldl_le_p(alarm) - now, ms = qemu_clock_get_ms(QEMU_CLOCK_HOST);

    timer_del(timer);
    if (!(alarm[4] & 0x40)) {
        return false;
    }
    if (left > 0) {
        timer_mod(timer, ms - ms % 1000 + left * 1000);
        return false;
    }
    return true;
}
static void a6_pmu_alarm(void *opaque)
{
    A6PMU *s = opaque;
    const A6PMUMap *m = a6_pmu_map(s);

    /* shortcut: an alarm doesn't wake a sleeping device, until the Clock app's alarms have to ring on one */
    if (dialog_rtc_alarm_due(s->alarm_timer, s->regs + m->rtc - 6, a6_pmu_rtc_clock(s)) && !s->ap_off) {
        s->regs[m->alarm_event] |= 1;
        a6_pmu_irq_update(s);
    }
}
static int a6_pmu_event(I2CSlave *dev, enum i2c_event event)
{
    if (event == I2C_START_SEND)
        ((A6PMU *)dev)->address = true;
    return 0;
}
static int a6_pmu_send(I2CSlave *dev, uint8_t data)
{
    A6PMU *s = (A6PMU *)dev;
    const A6PMUMap *m = a6_pmu_map(s);
    if (s->address) {
        s->reg = data;
        s->address = false;
    } else {
        /* bounded: uint8_t reg addresses the 256-byte register file. */
        uint8_t reg = s->reg++, previous = s->regs[reg];
        trace_a6_pmu_register(
            true, reg, data,
            current_cpu ? CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : 0);
        /* bounded: uint8_t reg addresses the 256-byte register file. */
        s->regs[reg] = data;
        if (reg >= m->gpio && reg < m->gpio + m->gpios) {
            trace_a6_pmu_gpio(reg - m->gpio, previous, data);
            qemu_set_irq(s->gpio[reg - m->gpio],
                         (data & 0x60) == 0x60 || (data & 2));
        }
        if (reg == m->standby && (data & 3)) {
            /* Original D1972: hibernate uses B0=80 then 1B|=2;
             * standby (80bdf914) uses 1B|=1 after flash shutdown.
             * Both rail commands are consumed, not persistent bits. */
            s->regs[reg] &= ~3;
            if (data & 1) {
                /* Native standby is the final shutdown operation. Hibernate
                 * uses bit 1 and retains the independently powered devices. */
                qatomic_set(&a6_guest_shutdown, 1);
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
            } else {
                a6_pmu_set_ap_power(s, false);
            }
        }
        if (reg == m->restart && (data & 0x29) == 0x29) {
            /* Original D1972 halt with VBUS writes B0=90, then uses
             * restart 99|=29 to enter iBoot's off-but-charging state.
             * As on the A4 PMU, this is a completed guest shutdown,
             * distinct from an ordinary restart or retained-RAM sleep. */
            if ((s->regs[m->halt] & 0xd0) == 0x90) {
                qatomic_set(&a6_guest_shutdown, 1);
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
            } else {
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            }
        }
        if (reg == m->adc) {
            if ((data & m->adc_start) && !(previous & m->adc_start)) {
                timer_mod(s->adc_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
            } else if (!(data & m->adc_start)) {
                timer_del(s->adc_timer);
            }
        }
        if (reg == m->rtc - 2) {
            a6_pmu_alarm(s);
        }
        a6_pmu_irq_update(s);
    }
    return 0;
}
static uint8_t a6_pmu_recv(I2CSlave *dev)
{
    A6PMU *s = (A6PMU *)dev;
    const A6PMUMap *m = a6_pmu_map(s);
    /* bounded: uint8_t reg addresses the 256-byte register file. */
    uint8_t reg = s->reg++, value = s->regs[reg];
    /* D1972 STATUS A/B (original N42 11A465): power source reads
     * eight bytes from 0x0a at 80bdf460. 80be1f3a tests A bit3 for
     * VBUS, then 80be1f4e checks A bit6 for a selected/valid source;
     * 80be415c uses B bits1/2 for the charging phase.
     * This fixed virtual supply complements the full HDQ battery. */
    if (reg == m->status) {
        value |= 0x48;
    } else if (reg == m->status + 1) {
        value = (value & ~0x06) | 0x02;
    }
    if (reg == m->status + 2) {
        /* Original N42 GPIO getter80b0b5ec reads pin5 in bank0C.
         * It releases the wire by setting control6D mode60 (input).
         * The HDQ line has a pull-up; output mode follows data bit1.
         * Preserve other GPIO inputs and let a driven reset go low. */
        uint8_t control = s->regs[m->gpio + 5];
        bool high = (control & 0x60) == 0x60 || (control & 2);
        value = (value & ~0x20) | (high ? 0x20 : 0);
    }
    if (s->chip != 0x1972 && reg == m->status + 3) {
        /* The iPads' DT: button_halleffect, active low as the other buttons, is GPIO14. Open: no Smart Cover, under
         * which SpringBoard turns the screen off as it starts. */
        value |= 0x40;
    }
    if (reg == m->rtc) {
        s->rtc_latch = a6_pmu_rtc_clock(s);
    }
    if (reg >= m->rtc && reg < m->rtc + 4) {
        value = s->rtc_latch >> (8 * (reg - m->rtc));
    }
    if (reg >= m->event && reg < m->event + m->events) {
        s->regs[reg] = 0;
        a6_pmu_irq_update(s);
    }
    trace_a6_pmu_register(
        false, reg, value,
        current_cpu ? CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : 0);
    return value;
}
static void a6_pmu_init(Object *obj)
{
    A6PMU *s = (A6PMU *)obj;
    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->ap_power, "ap-power", 1);
    qdev_init_gpio_out_named(DEVICE(obj), s->gpio, "gpio", ARRAY_SIZE(s->gpio));
    s->adc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6_pmu_adc_complete, s);
    s->alarm_timer = timer_new_ms(QEMU_CLOCK_HOST, a6_pmu_alarm, s);
}
static void a6_pmu_reset(DeviceState *dev)
{
    A6PMU *s = (A6PMU *)dev;
    if (s->ap_waking) {
        s->ap_waking = false;
        s->ap_off = false;
        a6_pmu_irq_update(s);
        return;
    }
    timer_del(s->adc_timer);
    timer_del(s->alarm_timer);
    s->ap_off = false;
    s->rtc_latch = 0;
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[a6_pmu_map(s)->gpio + 5] = 0x60; /* released battery single-wire input */
    memset(s->regs + a6_pmu_map(s)->mask, 0xff, a6_pmu_map(s)->events);
    s->reg = 0;
    s->address = false;
    a6_pmu_irq_update(s);
}
static void a6_pmu_finalize(Object *obj)
{
    timer_free(((A6PMU *)obj)->adc_timer);
    timer_free(((A6PMU *)obj)->alarm_timer);
}
static const Property a6_pmu_properties[] = {
    /* the part's number: 0x1946, 0x1972, 0x1974 or 0x2018 */
    DEFINE_PROP_UINT32("chip", A6PMU, chip, 0x1972),
    DEFINE_PROP_INT64("clock-offset", A6PMU, clock_offset, 0),
};
static void a6_pmu_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);
    sc->event = a6_pmu_event;
    sc->send = a6_pmu_send;
    sc->recv = a6_pmu_recv;
    device_class_set_props(DEVICE_CLASS(klass), a6_pmu_properties);
    device_class_set_legacy_reset(DEVICE_CLASS(klass), a6_pmu_reset);
}
static const TypeInfo a6_pmu_type = {
    .name = "a6.d1972-registers",
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(A6PMU),
    .class_init = a6_pmu_class_init,
    .instance_init = a6_pmu_init,
    .instance_finalize = a6_pmu_finalize,
};

/* Initial no-accessory TriStar register qualification fixture. The original
 * N42 13A344 AppleTHS7383::start reads register 0x0f as one byte and publishes
 * it as TriStar REV; the byte is not an acceptance test. Revision zero names
 * this virtual fixture, not a measured physical CBTL1608 revision. Accessory
 * detection, interrupt status and electrical mux behavior remain unqualified. */
typedef struct A6TriStar {
    I2CSlave parent_obj;
    uint8_t regs[256], reg;
    unsigned log_count;
    bool address;
    qemu_irq irq;
    bool attached_notified;
} A6TriStar;

static int a6_tristar_event(I2CSlave *dev, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        ((A6TriStar *)dev)->address = true;
    }
    return 0;
}

static int a6_tristar_send(I2CSlave *dev, uint8_t value)
{
    A6TriStar *s = (A6TriStar *)dev;
    if (s->address) {
        s->reg = value;
        s->address = false;
    } else {
        if (s->log_count < 128) {
            s->log_count++;
            qemu_log_mask(LOG_UNIMP, "A6 TriStar write reg=%02x value=%02x\n",
                          s->reg, value);
        }
        if (s->reg != 0x0f) {
            s->regs[s->reg] = value;
        }
        s->reg++;
    }
    return 0;
}

static uint8_t a6_tristar_recv(I2CSlave *dev)
{
    A6TriStar *s = (A6TriStar *)dev;
    uint8_t value = s->reg == 0x0f ? 0 : s->regs[s->reg];
    if (s->reg == 0x0c) {
        value = 0x83;
        if (!s->attached_notified) {
            /* THS7383 interrupt status0D bit2: connection changed.
             * Deliver after the initial status query, so the driver's
             * startup read/ack cannot lose the attachment notification.
             * Bit3 also announces the already-populated digital-ID mailbox;
             * otherwise iOS7 clears its cached ID on bit2 and waits forever. */
            s->attached_notified = true;
            s->regs[0x0d] |= 0x0c;
            qemu_set_irq(s->irq, 1);
        }
    } else if (s->reg == 0x0d) {
        s->regs[0x0d] = 0;
        qemu_set_irq(s->irq, 0);
    }
    if (s->log_count < 128) {
        s->log_count++;
        qemu_log_mask(LOG_UNIMP, "A6 TriStar read reg=%02x value=%02x\n",
                      s->reg, value);
    }
    s->reg++;
    return value;
}

static void a6_tristar_init(Object *obj)
{
    A6TriStar *s = (A6TriStar *)obj;
    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
}

static void a6_tristar_reset(DeviceState *dev)
{
    A6TriStar *s = (A6TriStar *)dev;
    memset(s->regs, 0, sizeof(s->regs));
    /* AppleTHS7383's original getSystemID reads the initial three-byte
     * mailbox at 0x20: message 0x74, followed by ID bits [9:2] and [1:0].
     * This fixture's virtual ID is zero; physical board strap values and
     * later accessory mailbox messages are not yet qualified. */
    s->regs[0x20] = 0x74;
    /* Original THS7383 getAccessoryID reads 39..3F, requires a 75
     * response at3F and reverses39..3E into the six-byte identity.
     * Standard Lightning USB cable ID 10 0C 00 00 00 00, as observed
     * in https://nyansatan.github.io/lightning/ . CRC is consumed by
     * the controller before exposing this receive window. */
    s->regs[0x3f] = 0x75;
    s->regs[0x3e] = 0x10;
    s->regs[0x3d] = 0x0c;
    s->attached_notified = false;
    qemu_set_irq(s->irq, 0);
    s->log_count = 0;
    s->reg = 0;
    s->address = false;
}

static void a6_tristar_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);
    sc->event = a6_tristar_event;
    sc->send = a6_tristar_send;
    sc->recv = a6_tristar_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), a6_tristar_reset);
}

static const TypeInfo a6_tristar_type = {
    .name = "a6.tristar-registers",
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(A6TriStar),
    .class_init = a6_tristar_class_init,
    .instance_init = a6_tristar_init,
};

/* The LM3534 backlight driver: register storage only. BackBoard waits for it (DT lm3534) before it lights the screen. */
typedef struct A6Backlight {
    I2CSlave parent_obj;
    uint8_t regs[256], reg;
    bool address;
    unsigned log_count;
} A6Backlight;

static int a6_backlight_event(I2CSlave *dev, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        ((A6Backlight *)dev)->address = true;
    }
    return 0;
}

static int a6_backlight_send(I2CSlave *dev, uint8_t value)
{
    A6Backlight *s = (A6Backlight *)dev;
    if (s->address) {
        s->reg = value;
        s->address = false;
    } else {
        if (s->log_count++ < 128) {
            qemu_log_mask(LOG_UNIMP, "A6 backlight write %02x=%02x\n",
                          s->reg, value);
        }
        /* bounded: uint8_t reg wraps within the 256-byte register file. */
        s->regs[s->reg++] = value;
    }
    return 0;
}

static uint8_t a6_backlight_recv(I2CSlave *dev)
{
    A6Backlight *s = (A6Backlight *)dev;
    /* bounded: uint8_t reg addresses the 256-byte register file. */
    uint8_t value = s->regs[s->reg];
    if (s->log_count++ < 128) {
        qemu_log_mask(LOG_UNIMP, "A6 backlight read %02x=%02x\n", s->reg,
                      value);
    }
    s->reg++;
    return value;
}

static void a6_backlight_reset(DeviceState *dev)
{
    A6Backlight *s = (A6Backlight *)dev;
    memset(s->regs, 0, sizeof(s->regs));
    s->reg = 0;
    s->address = false;
    s->log_count = 0;
}

static void a6_backlight_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);
    sc->event = a6_backlight_event;
    sc->send = a6_backlight_send;
    sc->recv = a6_backlight_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), a6_backlight_reset);
}

static const TypeInfo a6_backlight_type = {
    .name = "a6.backlight-registers",
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(A6Backlight),
    .class_init = a6_backlight_class_init,
};

static void a6_i2c_slaves_register_types(void)
{
    type_register_static(&a6_pmu_type);
    type_register_static(&a6_tristar_type);
    type_register_static(&a6_backlight_type);
}
type_init(a6_i2c_slaves_register_types)
