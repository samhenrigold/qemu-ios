/* The I/O processor's idle task asks for rest by a write to its control block, which the model kept as a cache control: the
 * core spun, 100 million instructions a second on an iPod touch 3G at Home.
 *
 * SLICE hw/arm/s5l8930_iop.c range #define IOP_REST | #define IOP_VIC_COUNT
 * SLICE hw/arm/s5l8930_iop.c fn iop_ctrl_write
 */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#define HWADDR_PRIx PRIx64
#define qemu_log_mask(...) ((void)0)
typedef uint64_t hwaddr;
typedef struct DeviceState { int runs, stops, rests; } DeviceState;
typedef struct { bool running, fw_size_mask; uint32_t fw_base, fw_size, fw_config, self_addr, ctrl_regs[16]; DeviceState *core; } S5L8930IOPState;
static void s5l8930_iop_core_run(DeviceState *d, uint32_t base, uint32_t size) { d->runs++; }
static void s5l8930_iop_core_stop(DeviceState *d) { d->stops++; }
static void s5l8930_iop_core_rest(DeviceState *d) { d->rests++; }
#define DEVICE(s) ((DeviceState *)NULL)
static void s5l8930_iop_core_set_iop(DeviceState *d, DeviceState *iop) {}
static void iop_run(S5L8930IOPState *s) {}
#include "slice.h"

int main(void)
{
    DeviceState core = { 0 };
    S5L8930IOPState s = { .core = &core };

    iop_ctrl_write(&s, 0x08, 1, 4);
    assert(core.rests == 1);
    iop_ctrl_write(&s, 0x08, 0, 4);
    iop_ctrl_write(&s, 0x0c, 1, 4);
    iop_ctrl_write(&s, 0x20, 1, 4);
    assert(core.rests == 1 && s.ctrl_regs[3] == 1 && s.ctrl_regs[8] == 1);
    s.core = NULL;
    iop_ctrl_write(&s, 0x08, 1, 4);
    puts("PASS: a write of 1 at 0x08 rests the core, and the cache controls beside it do not");
    return 0;
}
