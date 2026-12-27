/* The A5's per-CPU deadline timer in its interrupt controller: a count started by its write, one FIQ at zero, held
 * until AppleInterruptController sets up the global configuration, taken back by the acknowledgement, and counting
 * again without a new count, never from under a millisecond.
 *
 * SLICE hw/arm/s5l8950.c define A6_COUNTER_HZ
 * SLICE hw/arm/s5l8950.c fn a6_ticks_ns a5_ap_timer_update a5_ap_timer_start a5_ap_timer_expired a5_ap_timer_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define NANOSECONDS_PER_SECOND 1000000000LL
#define QEMU_CLOCK_VIRTUAL 0
#define ARM_CPU_FIQ 1
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define DEVICE(x) (x)
typedef struct {
    int fiq;
} ARMCPU;
typedef struct {
    int64_t at; /* 0: not armed */
} QEMUTimer;
typedef struct {
    const struct {
        bool a5;
    } *board;
    ARMCPU *cpu[2];
    uint32_t local_timer[2][3], global_config;
    QEMUTimer *ap_timer[2];
    int64_t ap_deadline[2];
} S5L8950State;
static int64_t now = 1000;
static int64_t qemu_clock_get_ns(int clock) { return now; }
static void timer_del(QEMUTimer *t) { t->at = 0; }
static void timer_mod(QEMUTimer *t, int64_t at) { t->at = at; }
static int *qdev_get_gpio_in(ARMCPU *cpu, int n) { assert(n == ARM_CPU_FIQ); return &cpu->fiq; }
static void qemu_set_irq(int *line, int level) { *line = level; }
static uint64_t muldiv64_round_up(uint64_t a, uint32_t b, uint32_t c) { return ((unsigned __int128)a * b + c - 1) / c; }
#include "slice.h"

int main(void)
{
    ARMCPU cpu[2] = {{0}};
    QEMUTimer timer[2] = {{0}};
    S5L8950State s = {.board = (const void *)&(bool){true}, .cpu = {&cpu[0], &cpu[1]}, .ap_timer = {&timer[0], &timer[1]}};

    a5_ap_timer_write(&s, 0, 1, 1000);
    assert(!timer[0].at); /* not enabled */
    a5_ap_timer_write(&s, 0, 0, 1);
    assert(timer[0].at == now + 41667 && !timer[1].at);
    now += 5;
    a5_ap_timer_write(&s, 0, 0, 1);
    assert(timer[0].at == now - 5 + 41667); /* already on: the count goes on */
    now = timer[0].at;
    a5_ap_timer_expired(&s, 0);
    assert(s.local_timer[0][2] == 1 && !cpu[0].fiq); /* nobody to take it yet */
    s.global_config = 0x70;
    a5_ap_timer_update(&s, 0);
    assert(cpu[0].fiq && !cpu[1].fiq);
    assert(timer[0].at == now + 1000000); /* again, but no storm */
    a5_ap_timer_write(&s, 0, 2, 1);
    assert(!cpu[0].fiq && timer[0].at);
    a5_ap_timer_write(&s, 0, 1, 7); /* a count the kernel writes is taken as it is */
    assert(timer[0].at == now + 292);
    a5_ap_timer_write(&s, 0, 0, 0);
    assert(!timer[0].at);
    puts("ok");
    return 0;
}
