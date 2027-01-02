/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_DOING_H
#define QEMU_DOING_H

#include "qemu/atomic.h"

/*
 * What three of the page's threads are doing, in shared memory, so that a page
 * whose machine stops can say where (docs/spikes/wasm/watch.mjs, which knows
 * these numbers too). Only the wasm build keeps it.
 */
typedef enum Doing {
    DOING_RUN, DOING_SLEEP, DOING_LOCK, DOING_GC, DOING_MODULE, DOING_GRAPHICS, DOING_SHADER,
    DOING_VISIT,
} Doing;

enum {
    DOING_VCPU, DOING_MAIN, DOING_GL,       /* each thread's Doing, */
    DOING_CHANGES,                          /* and how often it changed, in the same order */
    DOING_RUNS = DOING_CHANGES + 3,         /* how often the vCPU began to run blocks */
    DOING_RUNNING,                          /* 1 while the machine is not paused */
    DOING_MAIN_UNTIL,                       /* when the main loop's sleep ends: Date.now() & 0x7fffffff, or -1 */
    DOING_INTERRUPTS,                       /* the address of the vCPU's interrupt_request */
    DOING_BQL,                              /* the address of the file name where the BQL was taken, 0: free */
    DOING_BQL_LINE,
    DOING_PAGE,                             /* counted up by the page's thread, -1 while it is hidden */
    DOING_POWER,                            /* the address of the CPU's power_state, PSCI_OFF in hibernation */
    DOING_WORDS
};

#ifdef EMSCRIPTEN
extern int32_t doing_words[DOING_WORDS];
extern __thread int doing_thread;           /* one more than its number; 0: none of them */

static inline void doing_set(int word, int32_t value)
{
    qatomic_set(&doing_words[word], value);
}

/* Returns what the thread did before, to go back to. */
static inline Doing doing(Doing what)
{
    int i = doing_thread - 1;
    Doing before;

    if (i < 0) {
        return DOING_RUN;
    }
    before = doing_words[i];
    doing_set(i, what);
    doing_set(DOING_CHANGES + i, doing_words[DOING_CHANGES + i] + 1);
    return before;
}
#else
static inline void doing_set(int word, int32_t value)
{
}

static inline Doing doing(Doing what)
{
    return DOING_RUN;
}
#endif

#endif
