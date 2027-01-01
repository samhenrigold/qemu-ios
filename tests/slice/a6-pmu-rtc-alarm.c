/* The Dialog parts' RTC alarm fires in its second and not before, on each part's own event register, and never once it
 * is disarmed. A kernel that waits for it in vain fails kern.monotonicclock_usecs after 2 s, each time.
 * SLICE hw/arm/s5l8950_i2c.c typedef A6PMU A6PMUMap
 * SLICE hw/arm/s5l8950_i2c.c fn a6_pmu_map a6_pmu_set_ap_power a6_pmu_irq_update dialog_rtc_alarm_due a6_pmu_alarm
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int unused;
} I2CSlave;
typedef int qemu_irq;
typedef struct {
    int64_t due;                /* ms, 0: not set */
} QEMUTimer;
enum { QEMU_CLOCK_HOST };

static int64_t host_ms = 1500000000700;
static int level = 1;

static int64_t qemu_clock_get_ms(int clock) { return host_ms; }
static void timer_del(QEMUTimer *t) { t->due = 0; }
static void timer_mod(QEMUTimer *t, int64_t ms) { t->due = ms; }
static void qemu_set_irq(qemu_irq irq, int l) { level = l; }
static uint32_t ldl_le_p(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint32_t a6_pmu_rtc_clock(const void *s);
#include "slice.h"
static uint32_t a6_pmu_rtc_clock(const void *s) { return host_ms / 1000 + ((const A6PMU *)s)->clock_offset; }

static void check(uint32_t chip, uint8_t alarm, uint8_t event, int64_t offset)
{
    QEMUTimer timer = {0};
    A6PMU s = {.chip = chip, .alarm_timer = &timer, .clock_offset = offset};
    uint32_t at = a6_pmu_rtc_clock(&s) + 2;

    memcpy(&s.regs[alarm], &at, 4);
    s.regs[alarm + 4] = 0x41;
    a6_pmu_alarm(&s);
    assert(!s.regs[event] && timer.due == host_ms / 1000 * 1000 + 2000);
    host_ms = timer.due;
    a6_pmu_alarm(&s);
    assert(s.regs[event] == 1 && !level && !timer.due);

    s.regs[event] = 0;
    s.regs[alarm + 4] = 0x01;
    a6_pmu_alarm(&s);
    assert(!s.regs[event] && !timer.due);
}

int main(void)
{
    check(0x1972, 0x5e, 6, 1499688000 - 1500000000);
    check(0x1946, 0x57, 7, 0);
    check(0x1974, 0x5a, 8, 0);
    check(0x2018, 0x5e, 8, 0);
    puts("PASS: the RTC alarm of the D1972, D1946, D1974 and D2018");
}
