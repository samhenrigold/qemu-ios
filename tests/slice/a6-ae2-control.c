/* The AP's AE2 hold and start reach the AE2 core as work on its own thread, in order; only the system reset
 * holds it in place.
 *
 * A reset from the AP's thread races the AE2 thread's TB epilogue, which stores its pinned registers to env
 * and so over the reset values.
 *
 * Mutation: call the work function in place in a6_ae2_hold (async branch) or in the start branch of
 * a6_ae2_control_write; the "nothing in place" assertions below must fail.
 *
 * SLICE hw/arm/s5l8950.c fn a6_ae2_hold_work a6_ae2_start_work a6_ae2_hold a6_ae2_control_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define A6_RAM_BASE 0x80000000ULL
#define LOG_UNIMP 0
#define PSCI_OFF 0
#define PSCI_ON 1
#define NOT_HALTED 0
#define CPU(x) (x)
#define OBJECT(x) (x)
#define ARM_CPU(x) (x)
#define ARMCPU CPUState
#define RUN_ON_CPU_NULL ((run_on_cpu_data){0})
#define RUN_ON_CPU_HOST_INT(i) ((run_on_cpu_data){.host_int = (i)})
#define qemu_log_mask(...) ((void)0)
typedef uint64_t hwaddr;
typedef struct {
    int unused;
} MemoryRegion;
typedef struct {
    unsigned halted, power_state;
    uint64_t pc;
    struct {
        unsigned halt_reason;
    } env;
} CPUState;
/* the board table's fields this check's functions read */
typedef struct {
    bool a5;
    uint64_t ram_size;
    unsigned wlan_port, wlan_ready, modem_ready;
    const uint8_t *product_id;
} S5L8950Board;
static const S5L8950Board n42 = {.ram_size = 0x40000000ULL, .wlan_port = 4, .wlan_ready = 57, .modem_ready = 211};
typedef struct {
    uint32_t ae2_regs[2048];
    CPUState *ae2_cpu;
    MemoryRegion ae2_mem, ae2_low_ram, ram;
    bool ae2_fw_mapped, ae2_wfi_seen;
    uint32_t ae2_pending, ae2_irq_enable, ae2_fiq_enable, ae2_host_pending;
    const S5L8950Board *board;
} S5L8950State;
typedef union {
    uint64_t host_int;
} run_on_cpu_data;
typedef void (*run_on_cpu_func)(CPUState *cpu, run_on_cpu_data data);
static unsigned resets;
static struct {
    run_on_cpu_func fn;
    CPUState *cpu;
    run_on_cpu_data data;
} queue[16];
static unsigned queued, ran;
static void async_run_on_cpu(CPUState *c, run_on_cpu_func fn, run_on_cpu_data d)
{
    queue[queued].fn = fn;
    queue[queued].cpu = c;
    queue[queued++].data = d;
}
static void drain(void)
{
    while (ran < queued) {
        queue[ran].fn(queue[ran].cpu, queue[ran].data);
        ran++;
    }
}
static void cpu_reset(CPUState *c)
{
    resets++;
    c->halted = 1;
    c->pc = 0xdead;
}
static void cpu_set_pc(CPUState *c, uint64_t pc)
{
    c->pc = pc;
}
static void error_report(const char *s)
{
}
static void object_unparent(void *p)
{
}
static void memory_region_del_subregion(MemoryRegion *a, MemoryRegion *b)
{
}
static void memory_region_init_alias(MemoryRegion *a, void *b, const char *name,
                                     MemoryRegion *ram, uint64_t off,
                                     uint64_t size)
{
}
static void memory_region_add_subregion(MemoryRegion *a, uint64_t off,
                                        MemoryRegion *b)
{
}
static void a6_ae2_irq_update(S5L8950State *s)
{
}
static void a6_irq(S5L8950State *s, int n, int level)
{
}
#include "slice.h"
int main(void)
{
    CPUState ae2 = {.power_state = PSCI_ON, .pc = 0x1234};
    S5L8950State s = {.board = &n42, .ae2_cpu = &ae2};
    /* Start: remap now, reset on the core's thread, PC passed in */
    s.ae2_regs[2] = 0x80b88000;
    a6_ae2_control_write(&s, 4, 3, 4);
    assert(s.ae2_fw_mapped && !resets && ae2.pc == 0x1234 && queued == 1);
    drain();
    assert(resets == 1 && ae2.pc == 0 && ae2.power_state == PSCI_ON && !ae2.halted);
    /* Hold: the core is untouched until its thread runs the work; the device state is the caller's */
    s.ae2_pending = 5;
    a6_ae2_control_write(&s, 4, 0, 4);
    assert(resets == 1 && ae2.power_state == PSCI_ON && !ae2.halted && !s.ae2_pending);
    drain();
    assert(resets == 2 && ae2.power_state == PSCI_OFF && ae2.halted);
    /* Hold then start with nothing run between: FIFO, the start wins */
    a6_ae2_control_write(&s, 4, 0, 4);
    a6_ae2_control_write(&s, 4, 3, 4);
    drain();
    assert(resets == 4 && ae2.power_state == PSCI_ON && !ae2.halted && ae2.pc == 0);
    /* The system reset holds in place */
    a6_ae2_hold(&s, false);
    assert(resets == 5 && ae2.power_state == PSCI_OFF && ae2.halted && queued == ran);
    puts("PASS: AE2 hold and start from the AP are queued work in order; the system reset holds in place");
}
