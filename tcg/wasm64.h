/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TCG_WASM_H
#define TCG_WASM_H

#include "tcg/wasm64-low.h"

/* What compiled TBs and the dispatcher share, at WASM_LOW_CTX. */
struct WasmContext {
    /* GETPC(): where in its TB the last helper call was */
    uint32_t ra;

    /* The TB to be executed */
    void *tb_ptr;

    /* Where a helper stores the 128 bits it returns */
    uint64_t buf128[2];
};
QEMU_BUILD_BUG_ON(WASM_LOW_CTX + sizeof(struct WasmContext) > WASM_LOW_CPU);

/* A TB's exit value when it left for ctx.tb_ptr, which is not compiled. */
#define WASM_EXIT_TO_TB UINT64_MAX

/* The CPU state TBs run on: they have its address as a constant. */
CPUArchState *tcg_wasm_env(void);

/* Instantiated Wasm function of a TB */
typedef uintptr_t (*wasm_tb_func)(void);

/*
 * A helper: its table index and its encoded function type. The slow path of a
 * guest access calls one of the module's own functions for that helper and
 * @oi instead, (address, [value,] return address), so that it is short.
 */
enum { WASM_NO_ACCESS, WASM_LD_I32, WASM_LD_I64, WASM_ST_I32, WASM_ST_I64 };
struct WasmHelper {
    uintptr_t func;
    uint32_t oi;
    uint8_t access, type_len, type[18];
};

/* A call in a TB's body: where its function index goes, which helper it is. */
struct WasmReloc {
    uint32_t at, helper;
};

/*
 * In place of a helper, one of the module's own functions: it goes to the TB it
 * is given, or to the one the jump cache has for a PC, cs_base and flags.
 */
#define WASM_GOTO UINT32_MAX
#define WASM_PROBE (UINT32_MAX - 1)

/* A goto_tb: where its target's address and function index go, if @slot is set. */
struct WasmLink {
    uintptr_t slot; /* the target's address is read from here when it runs */
    uint32_t addr_at, func_at;
};

/* The bytes a function's index and a TB's address take, to be filled in later. */
#define WASM_INDEX_LEN 2
#define WASM_ADDRESS_LEN 5

/* @v, or for an i32.const its value as an int32_t, in @len bytes whatever it is. */
static inline void wasm_fill_leb128(uint8_t *p, int64_t v, int len)
{
    for (int i = 0; i < len; i++, v >>= 7) {
        p[i] = (v & 0x7f) | (i < len - 1 ? 0x80 : 0);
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
    uint32_t *hints; /* where a branch is mostly taken or not: its place << 1 | taken */
    struct WasmLink links[2];
    uint32_t body_size, nhelpers, nrelocs, nhints;

    /* How many times the TB ran before it was queued for a module, or since. */
    int32_t counter;
    bool queued;
    bool checks_exit; /* first of all, so that it can be run for nothing */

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
