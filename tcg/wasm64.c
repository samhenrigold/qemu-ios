/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * WebAssembly backend with forked TCI, based on tci.c
 *
 * Copyright (c) 2009, 2011, 2016 Stefan Weil
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "tcg/tcg.h"
#include "tcg/tcg-ldst.h"
#include "tcg/helper-info.h"
#include "exec/cpu-common.h"
#include <ffi.h>
#include <emscripten.h>
#include "wasm64.h"
#include "accel/tcg/tb-context.h"

/* TBs executed more than this value will be compiled to wasm (IT_WASM_THRESHOLD) */
#define HOT_RUNS 200
static int INSTANTIATE_NUM = HOT_RUNS;

/* Guest instructions by how they ran, counted from the -icount budget. */
static struct {
    uint64_t insns_wasm, insns_tci_cold;
    uint64_t instantiated, evicted, modules, module_bytes;
    double instantiate_ms;
} wasm_stats;

#define EM_JS_PRE(ret, name, args, body...) EM_JS(ret, name, args, body)

#define DEC_PTR(p) bigintToI53Checked(p)
#define ENC_PTR(p) BigInt(p)
#if defined(WASM64_MEMORY64_2)
#define ENC_WASM_TABLE_IDX(i) Number(i)
#else
#define ENC_WASM_TABLE_IDX(i) i
#endif

/* Room for the functions of @n TBs in this thread's table; returns the first index. */
EM_JS_PRE(uintptr_t, reserve_table, (int n),
{
    return ENC_PTR(wasmTable.grow(ENC_WASM_TABLE_IDX(ENC_PTR(n))));
});

/* Empties table slots, so that nothing keeps their module alive. */
EM_JS_PRE(void, clear_table, (uintptr_t first, int n),
{
    for (let i = 0; i < n; i++) {
        wasmTable.set(ENC_WASM_TABLE_IDX(first + ENC_PTR(i)), null);
    }
});

/* The module puts its functions into the table itself. */
EM_JS_PRE(void, instantiate_wasm, (const void *wasm, int size,
                                   const uintptr_t *helpers, int nhelpers),
{
    const memory_v = new DataView(HEAP8.buffer);
    const bytes = HEAP8.slice(DEC_PTR(wasm), DEC_PTR(wasm) + size);
    const h = {};
    for (let i = 0; i < nhelpers; i++) {
        h[i] = wasmTable.get(ENC_WASM_TABLE_IDX(
            memory_v.getBigInt64(DEC_PTR(helpers) + i * 8, true)));
    }
    try {
        new WebAssembly.Instance(new WebAssembly.Module(bytes),
                                 { "e": { "m": wasmMemory, "t": wasmTable }, h });
    } catch (e) {
        /* A thread that dies here holds the BQL: say why. */
        err("tcg/wasm64: module rejected: " + e);
        throw e;
    }
});

/*
 * JavaScriptCore counts the whole wasm memory in each thread's heap and collects
 * once that has grown up to fourfold, by gigabytes of garbage: 5 MB a second of
 * longjmp's exceptions and calls' BigInts. Memories no one touches count too and
 * cost nothing, so a few bring the next collection on.
 */
EM_JS(void, collect_garbage, (void), {
    try {
        for (let i = 0; i < 16; i++) {
            new WebAssembly.Memory({ "initial": 16384, "maximum": 16384 });
        }
    } catch (e) {
        /* No room for one: the engine collects by itself when it is short. */
    }
});

__thread uintptr_t tci_tb_ptr;

static void tci_args_l(uint32_t insn, const void *tb_ptr, void **l0)
{
    int diff = sextract32(insn, 12, 20);
    *l0 = diff ? (void *)tb_ptr + diff : NULL;
}

static void tci_args_r(uint32_t insn, TCGReg *r0)
{
    *r0 = extract32(insn, 8, 4);
}

static void tci_args_nl(uint32_t insn, const void *tb_ptr,
                        uint8_t *n0, void **l1)
{
    *n0 = extract32(insn, 8, 4);
    *l1 = sextract32(insn, 12, 20) + (void *)tb_ptr;
}

static void tci_args_rl(uint32_t insn, const void *tb_ptr,
                        TCGReg *r0, void **l1)
{
    *r0 = extract32(insn, 8, 4);
    *l1 = sextract32(insn, 12, 20) + (void *)tb_ptr;
}

static void tci_args_rr(uint32_t insn, TCGReg *r0, TCGReg *r1)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
}

static void tci_args_ri(uint32_t insn, TCGReg *r0, tcg_target_ulong *i1)
{
    *r0 = extract32(insn, 8, 4);
    *i1 = sextract32(insn, 12, 20);
}

static void tci_args_rrm(uint32_t insn, TCGReg *r0,
                         TCGReg *r1, MemOpIdx *m2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *m2 = extract32(insn, 16, 16);
}

static void tci_args_rrr(uint32_t insn, TCGReg *r0, TCGReg *r1, TCGReg *r2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
}

static void tci_args_rrs(uint32_t insn, TCGReg *r0, TCGReg *r1, int32_t *i2)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *i2 = sextract32(insn, 16, 16);
}

static void tci_args_rrbb(uint32_t insn, TCGReg *r0, TCGReg *r1,
                          uint8_t *i2, uint8_t *i3)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *i2 = extract32(insn, 16, 6);
    *i3 = extract32(insn, 22, 6);
}

static void tci_args_rrrc(uint32_t insn,
                          TCGReg *r0, TCGReg *r1, TCGReg *r2, TCGCond *c3)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
    *c3 = extract32(insn, 20, 4);
}

static void tci_args_rrrrrc(uint32_t insn, TCGReg *r0, TCGReg *r1,
                            TCGReg *r2, TCGReg *r3, TCGReg *r4, TCGCond *c5)
{
    *r0 = extract32(insn, 8, 4);
    *r1 = extract32(insn, 12, 4);
    *r2 = extract32(insn, 16, 4);
    *r3 = extract32(insn, 20, 4);
    *r4 = extract32(insn, 24, 4);
    *c5 = extract32(insn, 28, 4);
}

static bool tci_compare32(uint32_t u0, uint32_t u1, TCGCond condition)
{
    bool result = false;
    int32_t i0 = u0;
    int32_t i1 = u1;
    switch (condition) {
    case TCG_COND_EQ:
        result = (u0 == u1);
        break;
    case TCG_COND_NE:
        result = (u0 != u1);
        break;
    case TCG_COND_LT:
        result = (i0 < i1);
        break;
    case TCG_COND_GE:
        result = (i0 >= i1);
        break;
    case TCG_COND_LE:
        result = (i0 <= i1);
        break;
    case TCG_COND_GT:
        result = (i0 > i1);
        break;
    case TCG_COND_LTU:
        result = (u0 < u1);
        break;
    case TCG_COND_GEU:
        result = (u0 >= u1);
        break;
    case TCG_COND_LEU:
        result = (u0 <= u1);
        break;
    case TCG_COND_GTU:
        result = (u0 > u1);
        break;
    default:
        g_assert_not_reached();
    }
    return result;
}

static bool tci_compare64(uint64_t u0, uint64_t u1, TCGCond condition)
{
    bool result = false;
    int64_t i0 = u0;
    int64_t i1 = u1;
    switch (condition) {
    case TCG_COND_EQ:
        result = (u0 == u1);
        break;
    case TCG_COND_NE:
        result = (u0 != u1);
        break;
    case TCG_COND_LT:
        result = (i0 < i1);
        break;
    case TCG_COND_GE:
        result = (i0 >= i1);
        break;
    case TCG_COND_LE:
        result = (i0 <= i1);
        break;
    case TCG_COND_GT:
        result = (i0 > i1);
        break;
    case TCG_COND_LTU:
        result = (u0 < u1);
        break;
    case TCG_COND_GEU:
        result = (u0 >= u1);
        break;
    case TCG_COND_LEU:
        result = (u0 <= u1);
        break;
    case TCG_COND_GTU:
        result = (u0 > u1);
        break;
    default:
        g_assert_not_reached();
    }
    return result;
}

static uint64_t tci_qemu_ld(CPUArchState *env, uint64_t taddr,
                            MemOpIdx oi, const void *tb_ptr)
{
    MemOp mop = get_memop(oi);
    uintptr_t ra = (uintptr_t)tb_ptr;

    switch (mop & MO_SSIZE) {
    case MO_UB:
        return helper_ldub_mmu(env, taddr, oi, ra);
    case MO_SB:
        return helper_ldsb_mmu(env, taddr, oi, ra);
    case MO_UW:
        return helper_lduw_mmu(env, taddr, oi, ra);
    case MO_SW:
        return helper_ldsw_mmu(env, taddr, oi, ra);
    case MO_UL:
        return helper_ldul_mmu(env, taddr, oi, ra);
    case MO_SL:
        return helper_ldsl_mmu(env, taddr, oi, ra);
    case MO_UQ:
        return helper_ldq_mmu(env, taddr, oi, ra);
    default:
        g_assert_not_reached();
    }
}

static void tci_qemu_st(CPUArchState *env, uint64_t taddr, uint64_t val,
                        MemOpIdx oi, const void *tb_ptr)
{
    MemOp mop = get_memop(oi);
    uintptr_t ra = (uintptr_t)tb_ptr;

    switch (mop & MO_SIZE) {
    case MO_UB:
        helper_stb_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UW:
        helper_stw_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UL:
        helper_stl_mmu(env, taddr, val, oi, ra);
        break;
    case MO_UQ:
        helper_stq_mmu(env, taddr, val, oi, ra);
        break;
    default:
        g_assert_not_reached();
    }
}

/* Counts a run; true once the dispatcher has something to do for the TB. */
static inline bool inc_counter(void *tb_ptr)
{
    struct WasmTBHeader *h = tb_ptr;

    if (h->func || h->counter >= INSTANTIATE_NUM) {
        return true;
    }
    h->counter++;
    return false;
}

static __thread struct WasmContext ctx = {
    .tb_ptr = 0,
    .stack = NULL,
    .buf128 = NULL,
};

/*
 * libffi's port to wasm makes every call from JavaScript, which took a third of
 * the interpreter's time: call the usual helper types directly.
 */
typedef uint32_t tci_arg_0;
typedef uint64_t tci_arg_1;
#define CALL_KEY(ret, n, wide) ((ret) << 8 | (n) << 4 | (wide))
#define CALL_0(ret, R, SET) \
    case CALL_KEY(ret, 0, 0): SET(((R (*)(void))func)()); return;
#define CALL_1(ret, R, SET, a) \
    case CALL_KEY(ret, 1, a): \
        SET(((R (*)(tci_arg_##a))func)(stack[0])); return;
#define CALL_2(ret, R, SET, a, b) \
    case CALL_KEY(ret, 2, a | b << 1): \
        SET(((R (*)(tci_arg_##a, tci_arg_##b))func)(stack[0], stack[1])); return;
#define CALL_3(ret, R, SET, a, b, c) \
    case CALL_KEY(ret, 3, a | b << 1 | c << 2): \
        SET(((R (*)(tci_arg_##a, tci_arg_##b, tci_arg_##c))func) \
            (stack[0], stack[1], stack[2])); return;
#define CALL_4(ret, R, SET, a, b, c, d) \
    case CALL_KEY(ret, 4, a | b << 1 | c << 2 | d << 3): \
        SET(((R (*)(tci_arg_##a, tci_arg_##b, tci_arg_##c, tci_arg_##d))func) \
            (stack[0], stack[1], stack[2], stack[3])); return;
#define EACH_1(M, ...) M(__VA_ARGS__, 0) M(__VA_ARGS__, 1)
#define EACH_2(M, ...) EACH_1(M, __VA_ARGS__, 0) EACH_1(M, __VA_ARGS__, 1)
#define EACH_3(M, ...) EACH_2(M, __VA_ARGS__, 0) EACH_2(M, __VA_ARGS__, 1)
#define EACH_4(M, ...) EACH_3(M, __VA_ARGS__, 0) EACH_3(M, __VA_ARGS__, 1)
#define CALLS(...) CALL_0(__VA_ARGS__) EACH_1(CALL_1, __VA_ARGS__) \
    EACH_2(CALL_2, __VA_ARGS__) EACH_3(CALL_3, __VA_ARGS__) \
    EACH_4(CALL_4, __VA_ARGS__)
#define SET_NONE(x) x
#define SET_STACK(x) stack[0] = (x)

static void tci_call(ffi_cif *cif, void *func, uint64_t *stack)
{
    void *call_slots[MAX_CALL_IARGS];
    unsigned wide = 0, size = 0;

    for (unsigned i = 0, s = 0; i < cif->nargs; ++i) {
        size = MAX(size, cif->arg_types[i]->size);
        wide |= (cif->arg_types[i]->size == 8) << i;
        call_slots[i] = &stack[s];
        s += DIV_ROUND_UP(cif->arg_types[i]->size, 8);
    }
    if (size <= 8 && cif->nargs <= 4) {
        unsigned ret = cif->rtype == &ffi_type_void ? 0 : cif->rtype->size;

        switch (CALL_KEY(ret, cif->nargs, wide)) {
        CALLS(0, void, SET_NONE)
        CALLS(4, uint32_t, SET_STACK)
        CALLS(8, uint64_t, SET_STACK)
        }
    }
    ffi_call(cif, func, stack, call_slots);
}

/*
 * A call that can switch coroutines keeps every value Asyncify may have to
 * restore live across the whole function it is in: JavaScriptCore then moved
 * some 100 of them for each op interpreted. So the interpreter's loop makes no
 * such call and stays a function of its own, called by pointer because Binaryen
 * inlines a function with one caller whatever its attributes.
 */
#define OUTLINED(fn) ({ static typeof(fn) *volatile outlined = fn; outlined; })

/*
 * Runs up to an op that calls out and returns where it ends; NULL at the end of
 * the run, with its value in @ret.
 */
static uint32_t *tci_run(uint32_t *tb_ptr, tcg_target_ulong *regs,
                         uintptr_t *ret)
{
    for (;;) {
        uint32_t insn;
        TCGOpcode opc;
        TCGReg r0, r1, r2, r3, r4;
        tcg_target_ulong t1;
        uint8_t pos, len;
        TCGCond condition;
        uint32_t tmp32;
        int32_t ofs;
        void *ptr;

        insn = *tb_ptr++;
        opc = extract32(insn, 0, 8);

        switch (opc) {
        case INDEX_op_and:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] & regs[r2];
            break;
        case INDEX_op_or:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] | regs[r2];
            break;
        case INDEX_op_xor:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ^ regs[r2];
            break;
        case INDEX_op_add:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] + regs[r2];
            break;
        case INDEX_op_sub:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] - regs[r2];
            break;
        case INDEX_op_mul:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] * regs[r2];
            break;
        case INDEX_op_extract:
            tci_args_rrbb(insn, &r0, &r1, &pos, &len);
            regs[r0] = extract64(regs[r1], pos, len);
            break;
        case INDEX_op_sextract:
            tci_args_rrbb(insn, &r0, &r1, &pos, &len);
            regs[r0] = sextract64(regs[r1], pos, len);
            break;
        case INDEX_op_shl:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] << (regs[r2] % TCG_TARGET_REG_BITS);
            break;
        case INDEX_op_shr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] >> (regs[r2] % TCG_TARGET_REG_BITS);
            break;
        case INDEX_op_sar:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ((tcg_target_long)regs[r1]
                        >> (regs[r2] % TCG_TARGET_REG_BITS));
            break;
        case INDEX_op_neg:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = -regs[r1];
            break;
        case INDEX_op_setcond:
            tci_args_rrrc(insn, &r0, &r1, &r2, &condition);
            regs[r0] = tci_compare64(regs[r1], regs[r2], condition);
            break;
        case INDEX_op_movcond:
            tci_args_rrrrrc(insn, &r0, &r1, &r2, &r3, &r4, &condition);
            tmp32 = tci_compare64(regs[r1], regs[r2], condition);
            regs[r0] = regs[tmp32 ? r3 : r4];
            break;
        case INDEX_op_tci_setcond32:
            tci_args_rrrc(insn, &r0, &r1, &r2, &condition);
            regs[r0] = tci_compare32(regs[r1], regs[r2], condition);
            break;
        case INDEX_op_tci_movcond32:
            tci_args_rrrrrc(insn, &r0, &r1, &r2, &r3, &r4, &condition);
            tmp32 = tci_compare32(regs[r1], regs[r2], condition);
            regs[r0] = regs[tmp32 ? r3 : r4];
            break;
        case INDEX_op_mov:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = regs[r1];
            break;
        case INDEX_op_tci_movi:
            tci_args_ri(insn, &r0, &t1);
            regs[r0] = t1;
            break;
        case INDEX_op_tci_movl:
            tci_args_rl(insn, tb_ptr, &r0, &ptr);
            regs[r0] = *(tcg_target_ulong *)ptr;
            break;
        case INDEX_op_ld:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(tcg_target_ulong *)ptr;
            break;
        case INDEX_op_ld8u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint8_t *)ptr;
            break;
        case INDEX_op_ld8s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int8_t *)ptr;
            break;
        case INDEX_op_ld16u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint16_t *)ptr;
            break;
        case INDEX_op_ld16s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int16_t *)ptr;
            break;
        case INDEX_op_st:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(tcg_target_ulong *)ptr = regs[r0];
            break;
        case INDEX_op_st8:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint8_t *)ptr = regs[r0];
            break;
        case INDEX_op_st16:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint16_t *)ptr = regs[r0];
            break;
        case INDEX_op_ld32u:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(uint32_t *)ptr;
            break;
        case INDEX_op_ld32s:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            regs[r0] = *(int32_t *)ptr;
            break;
        case INDEX_op_st32:
            tci_args_rrs(insn, &r0, &r1, &ofs);
            ptr = (void *)(regs[r1] + ofs);
            *(uint32_t *)ptr = regs[r0];
            break;
        case INDEX_op_divs:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int64_t)regs[r1] / (int64_t)regs[r2];
            break;
        case INDEX_op_divu:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint64_t)regs[r1] / (uint64_t)regs[r2];
            break;
        case INDEX_op_rems:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int64_t)regs[r1] % (int64_t)regs[r2];
            break;
        case INDEX_op_remu:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint64_t)regs[r1] % (uint64_t)regs[r2];
            break;
        case INDEX_op_tci_divs32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int32_t)regs[r1] / (int32_t)regs[r2];
            break;
        case INDEX_op_tci_divu32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint32_t)regs[r1] / (uint32_t)regs[r2];
            break;
        case INDEX_op_tci_rems32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (int32_t)regs[r1] % (int32_t)regs[r2];
            break;
        case INDEX_op_tci_remu32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = (uint32_t)regs[r1] % (uint32_t)regs[r2];
            break;
        case INDEX_op_ctpop:
            tci_args_rr(insn, &r0, &r1);
            regs[r0] = ctpop64(regs[r1]);
            break;
        case INDEX_op_clz:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ? clz64(regs[r1]) : regs[r2];
            break;
        case INDEX_op_ctz:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = regs[r1] ? ctz64(regs[r1]) : regs[r2];
            break;
        case INDEX_op_tci_clz32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            tmp32 = regs[r1];
            regs[r0] = tmp32 ? clz32(tmp32) : regs[r2];
            break;
        case INDEX_op_tci_ctz32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            tmp32 = regs[r1];
            regs[r0] = tmp32 ? ctz32(tmp32) : regs[r2];
            break;
        case INDEX_op_rotl:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = rol64(regs[r1], regs[r2] & 63);
            break;
        case INDEX_op_rotr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ror64(regs[r1], regs[r2] & 63);
            break;
        case INDEX_op_tci_rotl32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = rol32(regs[r1], regs[r2] & 31);
            break;
        case INDEX_op_tci_rotr32:
            tci_args_rrr(insn, &r0, &r1, &r2);
            regs[r0] = ror32(regs[r1], regs[r2] & 31);
            break;
        case INDEX_op_br:
            tci_args_l(insn, tb_ptr, &ptr);
            tb_ptr = ptr;
            continue;
        case INDEX_op_brcond:
            tci_args_rl(insn, tb_ptr, &r0, &ptr);
            if (regs[r0]) {
                tb_ptr = ptr;
            }
            break;
        case INDEX_op_exit_tb:
            tci_args_l(insn, tb_ptr, &ptr);
            ctx.tb_ptr = 0;
            *ret = (uintptr_t)ptr;
            return NULL;
        case INDEX_op_goto_tb:
            tci_args_l(insn, tb_ptr, &ptr);
            if (tb_ptr != *(void **)ptr) {
                tb_ptr = *(void **)ptr;
                ctx.tb_ptr = tb_ptr;
                if (inc_counter(tb_ptr)) {
                    return NULL; /* enter to wasm TB */
                }
                tb_ptr = get_tci_ptr(tb_ptr);
            }
            break;
        case INDEX_op_goto_ptr:
            tci_args_r(insn, &r0);
            ptr = (void *)regs[r0];
            if (!ptr) {
                ctx.tb_ptr = 0;
                return NULL;
            }
            tb_ptr = ptr;
            ctx.tb_ptr = tb_ptr;
            if (inc_counter(tb_ptr)) {
                return NULL; /* enter to wasm TB */
            }
            tb_ptr = get_tci_ptr(tb_ptr);
            break;
        case INDEX_op_mb:
            /* Ensure ordering for all kinds */
            smp_mb();
            break;
        default:
            return tb_ptr; /* a call */
        }
    }
}

static uintptr_t tcg_qemu_tb_exec_tci(CPUArchState *env)
{
    uint32_t *tb_ptr = get_tci_ptr(ctx.tb_ptr);
    tcg_target_ulong regs[TCG_TARGET_NB_REGS];
    uint64_t stack[(TCG_STATIC_CALL_ARGS_SIZE + TCG_STATIC_FRAME_SIZE)
                   / sizeof(uint64_t)];

    regs[TCG_AREG0] = (tcg_target_ulong)env;
    regs[TCG_REG_CALL_STACK] = (uintptr_t)stack;

    for (;;) {
        uintptr_t ret = 0;
        uint32_t insn;
        TCGReg r0, r1, r2;
        uint8_t len;
        uint64_t taddr;
        MemOpIdx oi;
        void *ptr;

        tb_ptr = OUTLINED(tci_run)(tb_ptr, regs, &ret);
        if (!tb_ptr) {
            return ret;
        }
        insn = tb_ptr[-1];

        switch (extract32(insn, 0, 8)) {
        case INDEX_op_call:
            {
                ffi_cif *cif;
                void *func;

                tci_args_nl(insn, tb_ptr, &len, &ptr);
                func = ((void **)ptr)[0];
                cif = ((void **)ptr)[1];

                /* Helper functions may need to access the "return address" */
                tci_tb_ptr = (uintptr_t)tb_ptr;
                tci_call(cif, func, stack);
            }

            switch (len) {
            case 0: /* void */
                break;
            case 1: /* uint32_t */
                /*
                 * The result winds up "left-aligned" in the stack[0] slot.
                 * Note that libffi has an odd special case in that it will
                 * always widen an integral result to ffi_arg.
                 */
                if (sizeof(ffi_arg) == 8) {
                    regs[TCG_REG_R0] = (uint32_t)stack[0];
                } else {
                    regs[TCG_REG_R0] = *(uint32_t *)stack;
                }
                break;
            case 2: /* uint64_t */
                memcpy(&regs[TCG_REG_R0], stack, 8);
                break;
            case 3: /* Int128 */
                memcpy(&regs[TCG_REG_R0], stack, 16);
                break;
            default:
                g_assert_not_reached();
            }
            break;
        case INDEX_op_qemu_ld:
            tci_args_rrm(insn, &r0, &r1, &oi);
            taddr = regs[r1];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_ld_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = regs[r1];
            oi = regs[r2];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_qemu_st:
            tci_args_rrm(insn, &r0, &r1, &oi);
            taddr = regs[r1];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_st_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = regs[r1];
            oi = regs[r2];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
            break;
        default:
            g_assert_not_reached();
        }
    }
}

/*
 * shortcut: one thread runs TBs as wasm (a function's table index is its
 * thread's), any other interprets them; give each thread its own header
 * slots and instances for a machine with more than one vCPU thread.
 */
static int jit_thread_claimed;
static __thread bool jit_thread;

/*
 * TBs are instantiated many to a module: an engine's fixed cost of a module is
 * far more than a TB's code. A TB that has run INSTANTIATE_NUM times waits until
 * BATCH_MAX do, or until it has run as many times again.
 */
#define BATCH_MAX 64
#define MODULES_MAX 4096

static int BATCH = BATCH_MAX; /* IT_WASM_BATCH */
static int MODULES = 1024; /* IT_WASM_MODULES */

/*
 * A ring: a new module takes the oldest one's place. TBs reach each other
 * through the header's func, so clearing that is enough to drop one.
 */
static struct WasmModule {
    struct WasmTBHeader *tbs[BATCH_MAX];
    int num;
} modules[MODULES_MAX];
static unsigned modules_next;
static uintptr_t table_base;

static struct WasmTBHeader *waiting[BATCH_MAX];
static int waiting_num;
static unsigned instances_flush_count;

static uintptr_t module_table_base(const struct WasmModule *m)
{
    return table_base + (m - modules) * BATCH_MAX;
}

static void drop_module(struct WasmModule *m)
{
    if (m->num) {
        clear_table(module_table_base(m), m->num);
        wasm_stats.evicted += m->num;
        m->num = 0;
    }
}

static void out8(GByteArray *b, uint8_t v)
{
    g_byte_array_append(b, &v, 1);
}

static void out_leb128(GByteArray *b, uint64_t v)
{
    for (; v >= 0x80; v >>= 7) {
        out8(b, v | 0x80);
    }
    out8(b, v);
}

static void out_name(GByteArray *b, const char *name)
{
    out8(b, strlen(name));
    g_byte_array_append(b, (const uint8_t *)name, strlen(name));
}

/* A section's size goes in front of it; returns where. */
static guint begin_section(GByteArray *b, uint8_t id)
{
    out8(b, id);
    g_byte_array_set_size(b, b->len + WASM_RELOC_LEN);
    return b->len;
}

static void end_section(GByteArray *b, guint start)
{
    wasm_fill_leb128(b->data + start - WASM_RELOC_LEN, b->len - start);
}

/*
 * The code of (ctx, tb) -> exit value: tail calls the TB if it is instantiated,
 * else returns to the dispatcher for it. No TB (0) ends the run.
 */
static void out_goto(GByteArray *b)
{
#if defined(WASM64_MEMORY64_2)
#define ADDRESS 0xa7,           /* i32.wrap_i64 */
#else
#define ADDRESS
#endif
    g_autoptr(GByteArray) c = g_byte_array_new();
    static const uint8_t head[] = {
        1, 1, 0x7e,             /* one local, i64 */
        0x02, 0x40,             /* block */
        0x20, 1, 0x50, 0x0d, 0, /*   br_if 0 (i64.eqz (local.get 1)) */
        0x20, 1, ADDRESS 0x29, 0, /* (i64.load (local.get 1)) at: */
    }, middle[] = {
        0x22, 2, 0x50, 0x0d, 0, /*   br_if 0 (i64.eqz (local.tee 2)) */
        0x20, 0, 0x20, 2, ADDRESS /* (local.get 0) (local.get 2) */
        0x13, 0, 0,             /*   return_call_indirect, type 0 */
        0x0b,                   /* end */
        0x20, 0, ADDRESS 0x20, 1, /* (local.get 0) (local.get 1) */
        0x37, 0,                /* i64.store at: */
    }, tail[] = {
        0x42, 0, 0x0b,          /* (i64.const 0) */
    };

#undef ADDRESS
    g_byte_array_append(c, head, sizeof(head));
    out_leb128(c, offsetof(struct WasmTBHeader, func));
    g_byte_array_append(c, middle, sizeof(middle));
    out_leb128(c, offsetof(struct WasmContext, tb_ptr));
    g_byte_array_append(c, tail, sizeof(tail));
    out_leb128(b, c->len);
    g_byte_array_append(b, c->data, c->len);
}

/* One module of @num TBs' functions, which it puts in the table from @base. */
static void build_module(GByteArray *b, GArray *helpers, uintptr_t base,
                         struct WasmTBHeader **tbs, int num)
{
    static const uint8_t magic[] = { 0, 'a', 's', 'm', 1, 0, 0, 0 };
    /* (ctx) -> exit value, and the same with a TB to go to */
    static const uint8_t own_types[] = {
        0x60, 1, 0x7e, 1, 0x7e, 0x60, 2, 0x7e, 0x7e, 1, 0x7e
    };
#if defined(WASM64_MEMORY64_2)
    static const uint8_t memory[] = { 0x02, 0x03, 0, 0x80, 0x80, 0x04 };
    static const uint8_t table[] = { 0x01, 0x70, 0x00, 0 };
#else
    static const uint8_t memory[] = { 0x02, 0x07, 0, 0x80, 0x80, 0x10 };
    static const uint8_t table[] = { 0x01, 0x70, 0x04, 0 };
#endif
    g_autoptr(GHashTable) index = g_hash_table_new(NULL, NULL);
    g_autoptr(GPtrArray) uses = g_ptr_array_new();
    guint at;

    for (int i = 0; i < num; i++) {
        for (int k = 0; k < tbs[i]->nhelpers; k++) {
            struct WasmHelper *h = &tbs[i]->helpers[k];

            if (!g_hash_table_contains(index, (void *)h->func)) {
                g_hash_table_insert(index, (void *)h->func,
                                    GUINT_TO_POINTER(uses->len));
                g_ptr_array_add(uses, h);
                g_array_append_val(helpers, h->func);
            }
        }
    }

    g_byte_array_append(b, magic, sizeof(magic));

    at = begin_section(b, 1);  /* types: our two, then one for each helper */
    out_leb128(b, 2 + uses->len);
    g_byte_array_append(b, own_types, sizeof(own_types));
    for (int i = 0; i < uses->len; i++) {
        struct WasmHelper *h = g_ptr_array_index(uses, i);
        g_byte_array_append(b, h->type, h->type_len);
    }
    end_section(b, at);

    at = begin_section(b, 2);  /* imports */
    out_leb128(b, 2 + uses->len);
    out_name(b, "e");
    out_name(b, "m");
    g_byte_array_append(b, memory, sizeof(memory));
    out_name(b, "e");
    out_name(b, "t");
    g_byte_array_append(b, table, sizeof(table));
    for (int i = 0; i < uses->len; i++) {
        char name[12];

        snprintf(name, sizeof(name), "%d", i);
        out_name(b, "h");
        out_name(b, name);
        out8(b, 0);
        out_leb128(b, 2 + i);
    }
    end_section(b, at);

    at = begin_section(b, 3);  /* functions */
    out_leb128(b, num + 1);
    for (int i = 0; i <= num; i++) {
        out8(b, i == num);
    }
    end_section(b, at);

    at = begin_section(b, 9);  /* elements: the table slots from @base */
    out8(b, 1);
    out8(b, 0);
#if defined(WASM64_MEMORY64_2)
    out8(b, 0x41);
#else
    out8(b, 0x42);
#endif
    for (; base >= 0x40; base >>= 7) {  /* signed: bit 6 of the last byte is the sign */
        out8(b, base | 0x80);
    }
    out8(b, base);
    out8(b, 0x0b);
    out_leb128(b, num);
    for (int i = 0; i < num; i++) {
        out_leb128(b, uses->len + i);
    }
    end_section(b, at);

    at = begin_section(b, 0);
    out_name(b, "metadata.code.branch_hint");
    out_leb128(b, num);
    for (int i = 0; i < num; i++) {
        out_leb128(b, uses->len + i);
        out_leb128(b, tbs[i]->nhints);
        for (int k = 0; k < tbs[i]->nhints; k++) {
            out_leb128(b, tbs[i]->hints[k]);
            out8(b, 1);
            out8(b, 0);
        }
    }
    end_section(b, at);

    at = begin_section(b, 10);  /* code */
    out_leb128(b, num + 1);
    for (int i = 0; i < num; i++) {
        guint body;

        out_leb128(b, tbs[i]->body_size);
        body = b->len;
        g_byte_array_append(b, tbs[i]->body, tbs[i]->body_size);
        for (int k = 0; k < tbs[i]->nrelocs; k++) {
            struct WasmReloc *r = &tbs[i]->relocs[k];
            uint32_t to = r->helper == WASM_GOTO ? uses->len + num :
                GPOINTER_TO_UINT(g_hash_table_lookup(
                    index, (void *)tbs[i]->helpers[r->helper].func));

            wasm_fill_leb128(b->data + body + r->at, to);
        }
        for (int k = 0; k < ARRAY_SIZE(tbs[i]->links); k++) {
            const struct WasmLink *l = &tbs[i]->links[k];
            struct WasmTBHeader *to;

            if (!l->slot) {
                continue;
            }
            /* Where it is linked now, or the TB's own code if it is not. */
            to = *(struct WasmTBHeader **)l->slot;
            wasm_fill_leb128(b->data + body + l->func_at, uses->len + i);
            for (int j = 0; j < num; j++) {
                if (tbs[j] == to) {
                    wasm_fill_leb128(b->data + body + l->addr_at, (uintptr_t)to);
                    wasm_fill_leb128(b->data + body + l->func_at, uses->len + j);
                    break;
                }
            }
        }
    }
    out_goto(b);
    end_section(b, at);
}

static void instantiate_waiting(void)
{
    static GByteArray *wasm;
    static GArray *helpers;
    struct WasmModule *m = &modules[modules_next++ % MODULES];
    double t0 = emscripten_get_now();

    if (!wasm) {
        wasm = g_byte_array_new();
        helpers = g_array_new(false, false, sizeof(uintptr_t));
    }
    for (int i = 0; i < m->num; i++) {
        m->tbs[i]->func = 0;
        m->tbs[i]->counter = INSTANTIATE_NUM;
    }
    drop_module(m);
    g_byte_array_set_size(wasm, 0);
    g_array_set_size(helpers, 0);
    build_module(wasm, helpers, module_table_base(m), waiting, waiting_num);
    instantiate_wasm(wasm->data, wasm->len, (uintptr_t *)helpers->data,
                     helpers->len);
    for (int i = 0; i < waiting_num; i++) {
        m->tbs[i] = waiting[i];
        waiting[i]->func = module_table_base(m) + i;
        waiting[i]->queued = false;
    }
    m->num = waiting_num;
    waiting_num = 0;
    wasm_stats.modules++;
    wasm_stats.module_bytes += wasm->len;
    wasm_stats.instantiated += m->num;
    wasm_stats.instantiate_ms += emscripten_get_now() - t0;
}

/*
 * The engine frees a collected module only from this thread's event loop, which
 * a vCPU never gets back to by itself: visit it once every this many modules.
 */
#define MODULES_PER_VISIT 64

static inline void visit_event_loop(void)
{
    static uint64_t next_visit = MODULES_PER_VISIT;

    if (wasm_stats.modules >= next_visit) {
        next_visit = wasm_stats.modules + MODULES_PER_VISIT;
        emscripten_sleep(0);
    }
}

static void init_wasm(void)
{
    ctx.stack = g_malloc(TCG_STATIC_CALL_ARGS_SIZE + TCG_STATIC_FRAME_SIZE);
    ctx.buf128 = g_malloc(16);
    ctx.tci_tb_ptr = (uint32_t *)&tci_tb_ptr;
    set_qemu_coroutine_wasm_switching(&ctx.switching);
    jit_thread = !qatomic_xchg(&jit_thread_claimed, 1);
    if (getenv("IT_WASM_THRESHOLD")) {
        INSTANTIATE_NUM = atoi(getenv("IT_WASM_THRESHOLD"));
    }
    if (getenv("IT_WASM_BATCH")) {
        BATCH = MIN(atoi(getenv("IT_WASM_BATCH")), BATCH_MAX);
    }
    if (getenv("IT_WASM_MODULES")) {
        MODULES = MIN(atoi(getenv("IT_WASM_MODULES")), MODULES_MAX);
    }
    if (jit_thread) {
        table_base = reserve_table(MODULES * BATCH_MAX);
    }
}

static __thread bool initdone;

static void sync_instances(void)
{
    unsigned count = qatomic_read(&tb_ctx.tb_flush_count);

    if (!initdone) {
        init_wasm();
        initdone = true;
    }
    if (jit_thread && instances_flush_count != count) {
        /* Every TB went, wherever the flush ran: so do their functions. */
        for (int i = 0; i < MODULES; i++) {
            drop_module(&modules[i]);
        }
        waiting_num = 0;
        instances_flush_count = count;
    }
}

static void wait_for_module(struct WasmTBHeader *header)
{
    header->queued = true;
    header->counter = 0;
    waiting[waiting_num++] = header;
    if (waiting_num == BATCH) {
        instantiate_waiting();
    }
}

/*
 * For blocks translated ahead of time (accel/tcg/tb-trace.c), as many as there
 * are modules for; NULL after the last.
 */
void tcg_wasm_instantiate_tb(const void *tc_ptr);
void tcg_wasm_instantiate_tb(const void *tc_ptr)
{
    struct WasmTBHeader *header = (void *)tc_ptr;

    sync_instances();
    if (!jit_thread) {
        return;
    }
    if (!header) {
        if (waiting_num) {
            instantiate_waiting();
        }
    } else if (!header->func && !header->queued && modules_next < MODULES) {
        wait_for_module(header);
    }
}

/*
 * An engine compiles a function when it has been entered often enough, whatever
 * the run did. A TB asked to exit does so before anything else.
 */
void tcg_wasm_enter_tb(CPUState *cpu, const void *tc_ptr, int times);
void tcg_wasm_enter_tb(CPUState *cpu, const void *tc_ptr, int times)
{
    const struct WasmTBHeader *header = tc_ptr;
    uint16_t was = qatomic_xchg(&cpu->neg.icount_decr.u16.high, -1);

    ctx.env = cpu_env(cpu);
    ctx.tb_ptr = (void *)tc_ptr;
    for (int i = 0; header->func && i < times; i++) {
        ((wasm_tb_func)header->func)(&ctx);
    }
    qatomic_set(&cpu->neg.icount_decr.u16.high, was);
}

/* How often a TB ran, as far as it was counted: 0 if too seldom to compile it. */
uint32_t tcg_wasm_tb_runs(const void *tc_ptr);
uint32_t tcg_wasm_tb_runs(const void *tc_ptr)
{
    const struct WasmTBHeader *header = tc_ptr;

    if (header->func || header->queued) {
        return HOT_RUNS;
    }
    return header->counter >= HOT_RUNS ? header->counter : 0;
}

void tcg_wasm_report(void);
void tcg_wasm_report(void)
{
    fprintf(stderr, " insns_wasm=%" PRIu64 " insns_tci_cold=%" PRIu64
            " instantiated=%" PRIu64
            " instantiate_ms=%.1f evicted=%" PRIu64 " modules=%" PRIu64
            " module_bytes=%" PRIu64 " wasm_mb=%.0f", wasm_stats.insns_wasm,
            wasm_stats.insns_tci_cold,
            wasm_stats.instantiated, wasm_stats.instantiate_ms,
            wasm_stats.evicted, wasm_stats.modules, wasm_stats.module_bytes,
            (uintptr_t)sbrk(0) / 1e6);
}

static inline uint16_t insn_budget(CPUArchState *env)
{
    return env_cpu(env)->neg.icount_decr.u16.low;
}

/* Some 10 s of an app that animates. */
#define RUNS_PER_COLLECTION (1 << 19)

uintptr_t tcg_qemu_tb_exec(CPUArchState *env, const void *v_tb_ptr)
{
    static __thread unsigned runs;

    sync_instances();
    if (++runs % RUNS_PER_COLLECTION == 0) {
        collect_garbage();
    }
    ctx.env = env;
    ctx.tb_ptr = (void *)v_tb_ptr;
    while (true) {
        struct WasmTBHeader *header = ctx.tb_ptr;
        /* Blocks that leave by longjmp are not counted, nor those chained before them. */
        uint16_t budget = insn_budget(env);
        uint64_t *insns = &wasm_stats.insns_tci_cold;
        uintptr_t res;

        visit_event_loop();
        if (jit_thread && !header->func && inc_counter(header)) {
            if (header->queued) {
                instantiate_waiting();
            } else {
                wait_for_module(header);
            }
        }
        if (jit_thread && header->func) {
            /* Runs this TB and those it reaches that are instantiated too. */
            insns = &wasm_stats.insns_wasm;
            res = ((wasm_tb_func)header->func)(&ctx);
        } else {
            res = OUTLINED(tcg_qemu_tb_exec_tci)(env);
        }
        *insns += (uint16_t)(budget - insn_budget(env));
        if (!ctx.tb_ptr) {
            return res;
        }
    }
}
