/* Native AP stop/reload/start must not execute the old IOP image.
 * SLICE hw/arm/s5l8950.c fn a6_iop_stop_work a6_iop_start_work a6_iop_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#define A6_RAM_BASE 0x80000000ULL
#define LOG_UNIMP 0
#define PSCI_OFF 0
#define PSCI_ON 1
#define NOT_HALTED 0
#define HALT_PSCI 3
#define CPU(x) (x)
#define OBJECT(x) (x)
#define ARM_CPU(x) (x)
#define ARMCPU CPUState
#define RUN_ON_CPU_NULL ((run_on_cpu_data){0})
#define qemu_log_mask(...) ((void)0)
typedef uint64_t hwaddr;
typedef struct {
    int unused;
} MemoryRegion;
typedef struct {
    unsigned halted, power_state;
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
    uint32_t iop_regs[1024];
    CPUState *iop_cpu;
    MemoryRegion iop_mem, iop_fw, ram;
    bool iop_fw_mapped;
    const S5L8950Board *board;
} S5L8950State;
typedef union {
    uint64_t host_int;
} run_on_cpu_data;
typedef void (*run_on_cpu_func)(CPUState *cpu, run_on_cpu_data data);
static CPUState *current_cpu;
static struct {
    run_on_cpu_func fn;
    CPUState *cpu;
} queue[16];
static unsigned queued, ran;
static void async_run_on_cpu(CPUState *c, run_on_cpu_func fn, run_on_cpu_data d)
{
    queue[queued].fn = fn;
    queue[queued++].cpu = c;
}
/* The target's thread, after it left cpu_exec: FIFO */
static void drain(void)
{
    while (ran < queued) {
        queue[ran].fn(queue[ran].cpu, RUN_ON_CPU_NULL);
        ran++;
    }
}
static unsigned kicks, resets, aliases, removals, errors;
static uint64_t alias_offset;
static void qemu_cpu_kick(CPUState *c)
{
    kicks++;
}
static void cpu_reset(CPUState *c)
{
    resets++;
    c->halted = 1;
}
static void error_report(const char *s)
{
    errors++;
}
static void object_unparent(void *p)
{
}
static void memory_region_del_subregion(MemoryRegion *a, MemoryRegion *b)
{
    removals++;
}
static void memory_region_init_alias(MemoryRegion *a, void *b, const char *name,
                                     MemoryRegion *ram, uint64_t off,
                                     uint64_t size)
{
    assert(size == 0x100000);
    aliases++;
    alias_offset = off;
}
static void memory_region_add_subregion_overlap(MemoryRegion *a, uint64_t off,
                                                MemoryRegion *b, int priority)
{
    assert(!off && priority == 1);
}
#include "slice.h"
int main(void)
{
    CPUState ap = {0}, iop = {.power_state = PSCI_ON};
    S5L8950State s = {.board = &n42, .iop_cpu = &iop};
    current_cpu = &ap;
    /* Nothing resets or writes the IOP from the AP's thread: the epilogue of its last TB would overwrite it. */
    a6_iop_write(&s, 0, 0, 4);
    assert(iop.power_state == PSCI_ON && !iop.halted && !resets && queued == 1);
    drain();
    assert(iop.power_state == PSCI_OFF && iop.halted &&
           iop.env.halt_reason == HALT_PSCI && !resets);
    a6_iop_write(&s, 4, 0x80b88000, 4);
    assert(iop.power_state == PSCI_OFF && !resets);
    a6_iop_write(&s, 0, 1, 4);
    assert(resets == 0 && iop.power_state == PSCI_OFF && aliases == 1 &&
           alias_offset == 0xb88000 && queued == 2);
    drain();
    assert(iop.power_state == PSCI_ON && !iop.halted && resets == 1);
    /* Stop then start, nothing run between: the start wins; start then stop: the stop wins. */
    a6_iop_write(&s, 0, 0, 4);
    a6_iop_write(&s, 0, 1, 4);
    drain();
    assert(resets == 2 && removals == 1 && aliases == 2 && iop.power_state == PSCI_ON);
    a6_iop_write(&s, 0, 1, 4);
    a6_iop_write(&s, 0, 0, 4);
    drain();
    assert(iop.power_state == PSCI_OFF && iop.halted);
    a6_iop_write(&s, 0, 1, 4);
    drain();
    current_cpu = &iop;
    a6_iop_write(&s, 0, 0, 4);
    drain();
    assert(iop.power_state == PSCI_ON && !iop.halted);
    current_cpu = &ap;
    unsigned before = queued;
    a6_iop_write(&s, 4, 0x1000, 4);
    a6_iop_write(&s, 0, 1, 4);
    assert(errors == 1 && queued == before && aliases == 4);
    puts(
        "PASS: AP stop and start reach the IOP as queued work, in order; start remaps; core writes and invalid bases cannot restart it");
}
