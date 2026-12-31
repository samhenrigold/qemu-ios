/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TCG_WASM_H
#define TCG_WASM_H

#include "qemu/coroutine-tls.h"

/*
 * WasmContext is a data shared among QEMU and wasm modules.
 */
struct WasmContext {
    /*
     * Pointer to the TB to be executed.
     */
    void *tb_ptr;

    /*
     * Pointer to the tci_tb_ptr variable.
     */
    void *tci_tb_ptr;

    /*
     * Buffer to store 128bit return value on call.
     */
    void *buf128;

    /*
     * Pointer to the CPUArchState struct.
     */
    CPUArchState *env;

    /*
     * Pointer to a stack array.
     */
    uint64_t *stack;

    /*
     * Set by a TB that left because a helper switched coroutines (the stack is
     * unwinding): the TB to re-enter, and its registers and block index.
     */
    uint32_t rewind_pending;
    void *resume_tb;
    uint64_t save[17];
};

/* Instantiated Wasm function of a TB */
typedef uintptr_t (*wasm_tb_func)(struct WasmContext *);

/* Set while this thread's stack unwinds for a coroutine switch (util/coroutine-wasm.c). */
QEMU_DECLARE_CO_TLS(uint32_t, qemu_coroutine_wasm_switching)

/*
 * A TB of the Wasm backend starts from a header which contains pointers for
 * each data stored in the following region in the TB.
 */
struct WasmTBHeader {
    /*
     * Pointer to the region containing TCI instructions.
     */
    void *tci_ptr;

    /*
     * Pointer to the region containing Wasm instructions.
     */
    void *wasm_ptr;
    int wasm_size;

    /*
     * Pointer to the array containing imported function pointers.
     */
    void *import_ptr;
    int import_size;

    /* How many times the TB ran before its instantiation. */
    int32_t counter;

    /*
     * The instantiated function (its table index on the one thread that runs
     * TBs), 0 before that. TBs tail call each other through it.
     */
    uintptr_t func;
};

static inline void *get_tci_ptr(void *tb_ptr)
{
    return ((struct WasmTBHeader *)tb_ptr)->tci_ptr;
}

#endif
