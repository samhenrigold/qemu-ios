/* Guard AppleA5AE2::startCPU release on iOS 4.3 (control+4 = 1) as well as
 * iOS 5+ (control+4 = 0x00ff0003), and holding when bit 0 clears.
 * SLICE hw/arm/s5l8950.c fn a6_ae2_control_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define A6_RAM_BASE 0x80000000ULL
#define LOG_UNIMP 0
#define qemu_log_mask(...) ((void)0)
#define error_report(...) do { error_reports++; } while (0)
#define OBJECT(p) (p)
#define CPU(p) (p)
#define RUN_ON_CPU_HOST_INT(x) (x)

typedef uint64_t hwaddr;
typedef struct {
    uint64_t ram_size;
} S5L8950Board;
typedef struct {
    uint64_t offset, size;
    bool attached;
} MemoryRegion;
typedef struct {
    const S5L8950Board *board;
    uint32_t ae2_regs[0x410];
    uint32_t ae2_pending, ae2_host_pending;
    bool ae2_wfi_seen, ae2_fw_mapped;
    MemoryRegion ae2_mem, ae2_low_ram, ram;
    void *ae2_cpu;
} S5L8950State;

static int hold_calls, unhold_calls, start_calls, irq_calls, error_reports;
static uint64_t last_alias_offset;

static void a6_ae2_hold(S5L8950State *s, bool hold)
{
    if (hold) {
        hold_calls++;
    } else {
        unhold_calls++;
    }
}
static void a6_ae2_irq_update(S5L8950State *s) { (void)s; }
static void a6_irq(S5L8950State *s, int irq, int level)
{
    (void)s;
    (void)irq;
    (void)level;
    irq_calls++;
}
static void memory_region_del_subregion(MemoryRegion *m, MemoryRegion *sub)
{
    (void)m;
    sub->attached = false;
}
static void object_unparent(void *o) { (void)o; }
static void memory_region_init_alias(MemoryRegion *mr, void *owner,
                                     const char *name, MemoryRegion *orig,
                                     uint64_t offset, uint64_t size)
{
    (void)owner;
    (void)name;
    (void)orig;
    mr->offset = offset;
    mr->size = size;
    last_alias_offset = offset;
}
static void memory_region_add_subregion(MemoryRegion *m, uint64_t off,
                                        MemoryRegion *sub)
{
    (void)m;
    (void)off;
    sub->attached = true;
}
static void a6_ae2_start_work(void *cpu, int data)
{
    (void)cpu;
    (void)data;
}
static void async_run_on_cpu(void *cpu, void (*fn)(void *, int), int data)
{
    (void)cpu;
    assert(fn == a6_ae2_start_work);
    (void)data;
    start_calls++;
}

#include "slice.h"

int main(void)
{
    static const S5L8950Board k93 = { .ram_size = 512ULL * 1024 * 1024 };
    S5L8950State s;
    memset(&s, 0, sizeof(s));
    s.board = &k93;

    /* iOS 4.3 AppleA5AE2::startCPU holds with 0, writes entry to +8, then
     * releases with 1 (without setting bit 1). */
    a6_ae2_control_write(&s, 4, 0, 4);
    assert(hold_calls == 1 && start_calls == 0);

    a6_ae2_control_write(&s, 8, A6_RAM_BASE + 0x12000000, 4);
    a6_ae2_control_write(&s, 4, 1, 4);
    assert(start_calls == 1);
    assert(s.ae2_fw_mapped && s.ae2_low_ram.attached);
    assert(last_alias_offset == 0x12000000);

    /* Redundant write with bit 0 still set must not restart the core. */
    a6_ae2_control_write(&s, 4, 0x00ff0003, 4);
    assert(start_calls == 1);

    /* Clearing bit 0 holds AE2 again, and iOS 5+ release (0x00ff0003) restarts it. */
    a6_ae2_control_write(&s, 4, 2, 4);
    assert(hold_calls == 2);
    a6_ae2_control_write(&s, 8, A6_RAM_BASE + 0x14000000, 4);
    a6_ae2_control_write(&s, 4, 0x00ff0003, 4);
    assert(start_calls == 2);
    assert(last_alias_offset == 0x14000000);
    assert(error_reports == 0);

    puts("PASS: AE2 releases on both iOS 4.3 (1) and iOS 5+ (0x00ff0003) and holds when bit 0 clears");
    return 0;
}
