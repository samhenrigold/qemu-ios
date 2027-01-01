/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_COLLECT_H
#define QEMU_COLLECT_H

/*
 * WebKit hands the code of a wasm function that it has compiled better to every
 * thread's heap, and it is freed once each of them has been collected
 * (Callee::reportToVMsForDestruction). A thread that makes no garbage is never
 * collected by itself, so each one has to see to it now and then. The page's own
 * workers do too: docs/spikes/wasm/collect.mjs.
 */
#ifdef EMSCRIPTEN
#define COLLECT_EVERY_MS 30000

void collect_garbage(void);
void collect_garbage_by_timer(int every_ms); /* for a thread that lives in its event loop, or ends: its worker is kept */
#else
static inline void collect_garbage_by_timer(int every_ms)
{
}
#define COLLECT_EVERY_MS 0
#endif

#endif
