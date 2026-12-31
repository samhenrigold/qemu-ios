/*
 * QEMU TCG vCPU common functionality
 *
 * Functionality common to all TCG vcpu variants: mttcg, rr and icount.
 *
 * Copyright 2020 SUSE LLC
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef TCG_ACCEL_OPS_H
#define TCG_ACCEL_OPS_H

#include "system/cpus.h"

void tcg_cpu_destroy(CPUState *cpu);
int tcg_cpu_exec(CPUState *cpu);
void tcg_handle_interrupt(CPUState *cpu, int mask);
void tcg_cpu_init_cflags(CPUState *cpu, bool parallel);
void tcg_kick_vcpu_thread(CPUState *cpu);

/*
 * A browser frees the code a thread compiled only once the thread returns to
 * its event loop. True when a vCPU's thread has to: it then returns from @loop,
 * without the BQL, and @loop(@cpu) is called again with it.
 */
#if defined(EMSCRIPTEN) && !defined(CONFIG_TCG_INTERPRETER)
bool tcg_wasm_leave_thread(void (*loop)(void *), CPUState *cpu);
/* The guest is idle, with the BQL held: time to collect garbage if there is much. */
void tcg_wasm_idle(void);
#else
static inline void tcg_wasm_idle(void)
{
}

static inline bool tcg_wasm_leave_thread(void (*loop)(void *), CPUState *cpu)
{
    return false;
}
#endif

#endif /* TCG_ACCEL_OPS_H */
