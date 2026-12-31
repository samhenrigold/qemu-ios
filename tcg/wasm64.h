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

    /* Nonzero while the stack unwinds for a coroutine switch. */
    uint32_t switching;

    void *resume_tb;
    uint64_t save[17];
};

/* Instantiated Wasm function of a TB */
typedef uintptr_t (*wasm_tb_func)(struct WasmContext *);

/*
 * Where util/coroutine-wasm.c says, if anywhere, that this thread's stack
 * unwinds for a coroutine switch.
 */
QEMU_DECLARE_CO_TLS(uint32_t *, qemu_coroutine_wasm_switching)

/* A helper: its table index and its encoded function type. */
struct WasmHelper {
    uintptr_t func;
    uint8_t type_len, type[15];
};

/* A call in a TB's body: where its function index goes, which helper it is. */
struct WasmReloc {
    uint32_t at, helper;
};

/* In place of a helper: the module's function that goes to the TB it is given. */
#define WASM_GOTO UINT32_MAX

/* A goto_tb: where its target's address and function index go, if @slot is set. */
struct WasmLink {
    uintptr_t slot; /* the target's address is read from here when it runs */
    uint32_t addr_at, func_at;
};

#define WASM_RELOC_LEN 5

/*
 * An index in as many bytes whatever its value, to be filled in later. Good for
 * a signed constant too: the sign bit is bit 34 (an address in the first 4 GB).
 */
static inline void wasm_fill_leb128(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < WASM_RELOC_LEN; i++, v >>= 7) {
        p[i] = (v & 0x7f) | (i < WASM_RELOC_LEN - 1 ? 0x80 : 0);
    }
}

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
     * The TB's wasm function: its body, the helpers it imports, and where the
     * body calls them. TBs join a module in batches.
     */
    uint8_t *body;
    struct WasmHelper *helpers;
    struct WasmReloc *relocs;
    uint32_t *hints; /* the body's branches that are seldom taken */
    struct WasmLink links[2];
    uint32_t body_size, nhelpers, nrelocs, nhints;

    /* How many times the TB ran before it was queued for a module, or since. */
    int32_t counter;
    bool queued;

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
