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

/* The exit value when what runs next is ctx.tb_ptr, which is not compiled. */
#define WASM_EXIT_TO_TB UINT64_MAX

/*
 * What a function gives back is an exit value or, with this bit set, where to go
 * on, which out_run() works out. A TB's address and which goto_tb of it, and
 * the PC to store if that is not linked << 32; or one of the other two.
 */
#define WASM_GO 4
#define WASM_GO_PROBE WASM_GO       /* to the TB at the PC << 32 */
#define WASM_GO_PTR (WASM_GO | 8)   /* to the TB whose header is at << 32, or none */

/* The CPU state TBs run on: they have its address as a constant. */
CPUArchState *tcg_wasm_env(void);

/*
 * The function a TB is in, called with which of those in it the TB is; or that
 * of out_run(), with a TB's header.
 */
typedef uintptr_t (*wasm_tb_func)(uint32_t arg);

/*
 * A helper: its table index and its encoded function type. The slow path of a
 * guest access calls one of the module's own functions for that helper and
 * @oi instead, (address, [value,] return address), so that it is short.
 */
enum { WASM_NO_ACCESS, WASM_LD_I32, WASM_LD_I64, WASM_ST_I32, WASM_ST_I64,
       /* helper_ld_block, helper_st_block_done; @oi is their last argument */
       WASM_LD_BLOCK, WASM_ST_BLOCK };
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
 * In place of a helper: not a call but an i64 local, one byte, as they come
 * after the function's i32 ones.
 */
#define WASM_LOCAL64 UINT32_MAX

/* Where in env a TB that leaves by an unlinked goto_tb stores its PC. */
extern int tcg_wasm_pc_offset;

/*
 * A goto_tb, if @slot is set. The code from @start to @end tests for a target in
 * the same function and is left out if there is none: the target's address goes
 * to @addr_at, a branch to it to the WASM_LINK_LEN bytes at @code_at.
 */
struct WasmLink {
    uintptr_t slot; /* the target's address is read from here when it runs */
    uint32_t pc; /* the target's */
    uint32_t start, addr_at, code_at, end;
    uint32_t depth; /* the TB's own blocks around that code */
    int to; /* which TB of a module being built it leads to, or -1 */
};

/* The bytes a function's index and a TB's address take, to be filled in later. */
#define WASM_INDEX_LEN 2
#define WASM_ADDRESS_LEN 5
#define WASM_LINK_LEN 8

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

    const TranslationBlock *tb;

    /*
     * The TB's wasm code: what goes between the blocks its segments are in and
     * their end, the helpers it imports, and where it calls them. TBs join a
     * module in batches, and those that lead to each other a function.
     */
    uint8_t *body;
    uint64_t probe_cs_base, probe_key; /* the same for all TBs of a function */
    struct WasmHelper *helpers;
    struct WasmReloc *relocs;
    uint32_t *hints; /* where a branch is mostly taken or not: its place << 1 | taken */
    struct WasmLink links[2];
    uint32_t body_size, nhelpers, nrelocs, nhints;
    uint8_t nsegments, segment_local; /* labels; the local for a branch back, or 0 */
    uint8_t n32, n64; /* the locals it uses; local 0 is the function's argument */

    /* How many times the TB ran before it was queued for a module, or since. */
    int32_t counter;
    bool queued;
    bool checks_exit; /* first of all, so that it can be run for nothing */
    bool check_left; /* to its function, which does so for the TBs in it at once */
    bool probes; /* it goes on at a PC it looks up */

    /*
     * The instantiated function (its table index on the one thread that runs
     * TBs), 0 before that, and its argument for this TB. TBs tail call each
     * other through them.
     */
    uint32_t func, entry;
};

static inline void *get_tci_ptr(void *tb_ptr)
{
    return ((struct WasmTBHeader *)tb_ptr)->tci_ptr;
}

#endif
