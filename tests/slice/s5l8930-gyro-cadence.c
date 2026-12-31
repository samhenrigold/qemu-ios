/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The gyro gives the guest a sample for every period of its rate, however late a busy host runs the timer: the guest
 * integrates them at that rate, so a sample lost is a part of the turn it never sees.
 *
 * SLICE hw/arm/s5l8930_i2c.c range struct S5L8930L3GState { | \nvoid s5l8930_l3g_set_accel
 * SLICE hw/arm/s5l8930_i2c.c fn l3g_schedule l3g_sample
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int I2CSlave;
typedef void *qemu_irq;
typedef void LIS302DLState;
typedef struct { int64_t expire; } QEMUTimer;
typedef struct S5L8930L3GState S5L8930L3GState;
#define L3G_CTRL1 0x20
#define L3G_STATUS 0x27
#define L3G_FIFO_SLOTS 32
#define AP3DSH_WHOAMI 0x3f
#define NANOSECONDS_PER_SECOND 1000000000LL
#define QEMU_CLOCK_VIRTUAL 0
static int64_t now_ns = 5 * NANOSECONDS_PER_SECOND;
static int samples;
static int64_t qemu_clock_get_ns(int clock) { return now_ns; }
static void timer_mod(QEMUTimer *t, int64_t at) { t->expire = at; }
static void timer_del(QEMUTimer *t) { t->expire = INT64_MAX; }
static unsigned l3g_mode(S5L8930L3GState *s) { return 0; }
static void l3g_measure(S5L8930L3GState *s, int64_t at) { samples++; }
static void l3g_load_out(S5L8930L3GState *s) { }
static void l3g_update(S5L8930L3GState *s) { }
#include "slice.h"

int main(void)
{
    QEMUTimer timer;
    S5L8930L3GState s = { .timer = &timer };
    int64_t end = now_ns + 10 * NANOSECONDS_PER_SECOND;

    s.regs[L3G_CTRL1] = 0x08;                           /* 100 Hz */
    l3g_schedule(&s, now_ns);
    while (timer.expire <= end) {
        int64_t late = timer.expire + rand() % 15000000;    /* up to 15 ms */

        now_ns = late > now_ns ? late : now_ns;
        l3g_sample(&s);
    }
    assert(samples == 1000);
    now_ns += 60 * NANOSECONDS_PER_SECOND;              /* the host slept: no burst of a minute's samples */
    l3g_sample(&s);
    assert(timer.expire >= now_ns);
    puts("ok");
    return 0;
}
