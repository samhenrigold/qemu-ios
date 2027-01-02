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
#include "qemu/collect.h"
#include "qemu/doing.h"
#include "tcg/tcg.h"
#include "tcg/tcg-ldst.h"
#include "tcg/helper-info.h"
#include "exec/helper-proto-common.h"
#include "exec/cpu-common.h"
#include "hw/core/cpu.h"
#include "qemu/main-loop.h"
#include <ffi.h>
#include <emscripten.h>
#include <emscripten/eventloop.h>
#include "wasm64.h"
#include "accel/tcg/tb-context.h"
#include "../accel/tcg/tb-hash.h"
#include "exec/tb-flush.h"
#include "exec/translation-block.h"
#include "accel/tcg/tcg-accel-ops.h"

/* TBs executed more than this value will be compiled to wasm (IT_WASM_THRESHOLD) */
static int INSTANTIATE_NUM = 200;

unsigned tcg_wasm_longjmps; /* counted in accel/tcg/cpu-exec.c */

/* Guest instructions by how they ran, counted from the -icount budget. */
static struct {
    uint64_t insns_wasm, insns_tci_cold;
    uint64_t runs_wasm, runs_tci; /* how often the dispatcher started either */
    uint64_t instantiated, functions, evicted, modules, module_bytes;
    unsigned collections;
    double instantiate_ms;
} wasm_stats;

#define EM_JS_PRE(ret, name, args, body...) EM_JS(ret, name, args, body)

#define DEC_PTR(p) bigintToI53Checked(p)
#define ENC_PTR(p) BigInt(p)
#define ENC_WASM_TABLE_IDX(i) Number(i)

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

/* IT_WASM_DUMP=DIR: keeps each module as DIR/N.wasm, under Node only. */
EM_JS_PRE(void, dump_module, (const void *wasm, int size, const char *path),
{
    require("fs").writeFileSync(UTF8ToString(DEC_PTR(path)),
                                HEAPU8.slice(DEC_PTR(wasm), DEC_PTR(wasm) + size));
});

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

static __thread struct WasmContext *thread_ctx;
#define ctx (*thread_ctx)

__thread uint32_t *tcg_wasm_ra;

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

        tb_ptr = tci_run(tb_ptr, regs, &ret);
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
                ctx.ra = (uintptr_t)tb_ptr;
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
            taddr = (uint32_t)regs[r1];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_ld_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = (uint32_t)regs[r1];
            oi = regs[r2];
            regs[r0] = tci_qemu_ld(env, taddr, oi, tb_ptr);
            break;
        case INDEX_op_qemu_st:
            tci_args_rrm(insn, &r0, &r1, &oi);
            taddr = (uint32_t)regs[r1];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
            break;
        case INDEX_op_tci_qemu_st_rrr:
            tci_args_rrr(insn, &r0, &r1, &r2);
            taddr = (uint32_t)regs[r1];
            oi = regs[r2];
            tci_qemu_st(env, taddr, regs[r0], oi, tb_ptr);
            break;
        default:
            g_assert_not_reached();
        }
    }
}

/*
 * shortcut: only the first CPU runs TBs as wasm, as they have its addresses and
 * its thread's table indexes as constants, any other interprets them; give each
 * CPU its own TBs for a machine whose second one matters.
 */
CPUArchState *tcg_wasm_env(void)
{
    return cpu_env(first_cpu);
}

static __thread bool jit_thread;

/*
 * TBs are instantiated many to a module: an engine's fixed cost of a module is
 * far more than a TB's code. A TB that has run INSTANTIATE_NUM times waits until
 * BATCH do, or until it has run as many times again. More of those translated
 * ahead of time join one, so that more of the branches between them stay in it.
 */
#define BATCH_MAX 256
#define MODULES_MAX 1024

static int BATCH = 64; /* IT_WASM_BATCH */
static int BATCH_AHEAD = BATCH_MAX; /* IT_WASM_BATCH_AHEAD */
static int MODULES = 512; /* IT_WASM_MODULES */
static int BLOCKS = 80 * 1024; /* IT_WASM_BLOCKS: in all modules together */

/*
 * Once they are full, make_room() drops those that were not used since it last
 * came by. TBs reach each other through what go_on() reads from the header and leaves in two places that are
 * close together, where the TBs are not: a cell for each goto_tb, here, and the
 * jump cache. Both hold a header's wasm_code(), or 0.
 */
static struct WasmModule {
    WasmCell cells[BATCH_MAX][2];
    struct WasmTBHeader *tbs[BATCH_MAX];
    uint32_t exits[BATCH_MAX];
    int num;
    bool used;
} modules[MODULES_MAX];
static uintptr_t table_base;

static struct WasmTBHeader *waiting[BATCH_MAX];
static int waiting_num;
static unsigned instances_flush_count;

static uintptr_t module_table_base(const struct WasmModule *m)
{
    return table_base + (m - modules) * BATCH_MAX;
}

static int modules_dropped; /* since the last visit to the event loop */
static int modules_live, blocks_live;

static void drop_module_count(struct WasmModule *m, bool evicted)
{
    if (m->num) {
        clear_table(module_table_base(m), m->num);
        if (evicted) {
            wasm_stats.evicted += m->num;
        }
        blocks_live -= m->num;
        modules_live--;
        m->num = 0;
        modules_dropped++;
    }
}

static void drop_module(struct WasmModule *m)
{
    drop_module_count(m, true);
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

#define WASM_SECTION_LEN 5

/* A section's size goes in front of it; returns where. */
static guint begin_section(GByteArray *b, uint8_t id)
{
    out8(b, id);
    g_byte_array_set_size(b, b->len + WASM_SECTION_LEN);
    return b->len;
}

static void end_section(GByteArray *b, guint start)
{
    wasm_fill_leb128(b->data + start - WASM_SECTION_LEN, b->len - start,
                     WASM_SECTION_LEN);
}

/* An i32.const or i64.const: signed, so bit 6 of the last byte is the sign. */
static void out_const(GByteArray *b, uint8_t op, int64_t v)
{
    out8(b, op);
    for (; v < -0x40 || v >= 0x40; v >>= 7) {
        out8(b, v | 0x80);
    }
    out8(b, v & 0x7f);
}

static void out_op_leb128(GByteArray *b, uint8_t op, uint64_t v)
{
    out8(b, op);
    out_leb128(b, v);
}

static void out_load(GByteArray *b, uint8_t op, uint32_t offset)
{
    out8(b, op);
    out8(b, 0);
    out_leb128(b, offset);
}

int tcg_wasm_pc_offset;

WasmState tcg_wasm_states[WASM_STATES];

/* The place in tcg_wasm_states[] of TBs looked up by these. */
uint32_t tcg_wasm_state(uint64_t cs_base, uint64_t key)
{
    static GMutex lock;
    uint32_t i = WASM_NO_STATE + 1;

    g_mutex_lock(&lock);
    while (tcg_wasm_states[i].key && (tcg_wasm_states[i].cs_base != cs_base ||
                                      tcg_wasm_states[i].key != key)) {
        g_assert(++i < WASM_STATES);
    }
    tcg_wasm_states[i] = (WasmState){ cs_base, key };
    g_mutex_unlock(&lock);
    return i;
}

/* Bits of a jump cache entry's wasm_state from here on are those of tcg_probe_fields[]. */
#define WASM_FIELDS_SHIFT (WASM_STATE_SHIFT + ctz32(WASM_STATES))

static uint32_t leave(uint64_t exit)
{
    ctx.exit = exit;
    return 0;
}

static struct WasmModule *module_of(const struct WasmTBHeader *h)
{
    return &modules[(h->func - table_base) / BATCH_MAX];
}

static uint32_t wasm_code(const struct WasmTBHeader *h)
{
    return h->func << WASM_ENTRY_BITS | h->entry;
}

/*
 * Where @from, which a TB gave back, leads if out_run()'s function does not know:
 * the wasm_code() to go on with, or 0 and ctx.exit.
 */
static uint32_t go_on(uint64_t from)
{
    uint32_t low = from;
    struct WasmTBHeader *h;

    if (low & WASM_GO_LINK) {
        WasmCell *cell = (WasmCell *)(uintptr_t)(low & ~7);
        struct WasmModule *m = &modules[((uintptr_t)cell - (uintptr_t)modules) / sizeof(*m)];
        int i = cell - m->cells[0], n = i % 2;
        const TranslationBlock *tb = m->tbs[i / 2]->tb;
        const uintptr_t *to = &tb->jmp_target_addr[n];

        h = (void *)qatomic_read(to);
        if ((void *)h == tb->tc.ptr + tb->jmp_reset_offset[n]) {
            *(uint32_t *)((void *)tcg_wasm_env() + tcg_wasm_pc_offset) = from >> 32;
            return leave((uintptr_t)tb | n);
        }
        if (h->func) {
            qatomic_set(&cell->code, wasm_code(h));
            smp_mb(); /* tb_target_set_jmp_target() writes the target first */
            if (qatomic_read(to) != (uintptr_t)h) {
                qatomic_set(&cell->code, 0);
            }
        }
    } else if (low >> WASM_STATE_SHIFT == WASM_NO_STATE) {
        h = (void *)(uintptr_t)(from >> 32);
    } else {
        const WasmState *s = &tcg_wasm_states[low >> WASM_STATE_SHIFT];
        uint64_t fields = 0;

        h = (void *)helper_lookup_tb_ptr(tcg_wasm_env());
        for (int i = 0; i < ARRAY_SIZE(tcg_probe_fields); i++) {
            const TCGProbeField *f = &tcg_probe_fields[i];
            const void *p = (void *)tcg_wasm_env() + f->offset;

            fields |= (uint64_t)(f->size == 1 ? *(uint8_t *)p : *(uint32_t *)p) << f->shift;
        }
        tcg_debug_assert(!(fields & MAKE_64BIT_MASK(0, WASM_FIELDS_SHIFT)) && fields <= UINT32_MAX);
        if (h && h->func && h->tb->cs_base == (s->cs_base | fields) &&
            (h->tb->flags | (uint64_t)h->tb->cflags << 32) == s->key) {
            CPUJumpCache *jc = first_cpu->tb_jmp_cache;
            uint32_t set = tb_jmp_cache_hash_func(from >> 32, h->tb->cs_base) & ~1;

            for (int way = set; way < set + 2; way++) {
                if (tb_jmp_cache_tb(jc, way) == h->tb && jc->array[way].pc == from >> 32) {
                    jc->array[way].wasm_code = wasm_code(h);
                    jc->array[way].wasm_state = low | fields;
                }
            }
        }
    }
    if (!h) {
        return leave(0);
    }
    if (!h->func) {
        ctx.tb_ptr = h;
        return leave(WASM_EXIT_TO_TB);
    }
    module_of(h)->used = true;
    return wasm_code(h);
}

/*
 * The function (wasm_code()) -> exit value that runs that TB and those it
 * leads to as long as they are instantiated. TBs return to it instead of calling
 * each other. @go is the function of go_on().
 */
static void out_run(GByteArray *b, uint32_t go)
{
    enum { CODE, LOW, STATE, E, FROM }; /* E: the address of the jump cache's set */
    unsigned shift = TARGET_PAGE_BITS - TB_JMP_PAGE_BITS;
    const size_t array = offsetof(CPUJumpCache, array);
    const size_t size = sizeof(((CPUJumpCache *)0)->array[0]);
    g_autoptr(GByteArray) c = g_byte_array_new();

    QEMU_BUILD_BUG_ON(sizeof(((CPUJumpCache *)0)->array[0]) != 16 || sizeof(WasmState) != 16 || WASM_STATE_SHIFT != 3);
    QEMU_BUILD_BUG_ON(TB_EXIT_MASK >= WASM_GO);
    g_byte_array_append(c, (uint8_t[]){
        2, 3, 0x7f, 1, 0x7e, 0x03, 0x40,  /* locals, loop */
        0x20, CODE, 0x41, (1 << WASM_ENTRY_BITS) - 1, 0x71, 0x20, CODE, 0x41, WASM_ENTRY_BITS, 0x76,
        0x11, 0, 0, 0x22, FROM, 0xa7, 0x22, LOW, /* (local.tee FROM (call_indirect entry, func)) */
        0x41, WASM_GO, 0x71, 0x45, 0x04, 0x40, 0x20, FROM, 0x0f, 0x0b, /* an exit value: return it */
        0x20, LOW, 0x41, WASM_GO_LINK, 0x71, 0x04, 0x40, 0x20, LOW, 0x41, 0x78, 0x71, /* if a link */
    }, 47);
    out_load(c, 0x28, 0);                 /* i32.load: the cell */
    g_byte_array_append(c, (uint8_t[]){
        0x22, CODE, 0x0d, 1, 0x05,        /* (br_if loop (local.tee CODE)) else */
        0x20, LOW,
    }, 7);
    for (int i = 0; i < ARRAY_SIZE(tcg_probe_fields); i++) {
        const TCGProbeField *f = &tcg_probe_fields[i];

        g_byte_array_append(c, (uint8_t[]){ 0x41, 0 }, 2);
        out_load(c, f->size == 1 ? 0x2d : 0x28, /* i32.load8_u, i32.load */
                 (uintptr_t)tcg_wasm_env() + f->offset);
        out_const(c, 0x41, f->shift);
        g_byte_array_append(c, (uint8_t[]){ 0x74, 0x72 }, 2); /* i32.shl, i32.or */
    }
    g_byte_array_append(c, (uint8_t[]){ 0x22, STATE }, 2);
    out_const(c, 0x41, (int32_t)(~0u << WASM_FIELDS_SHIFT));
    g_byte_array_append(c, (uint8_t[]){ 0x71, 0x20, LOW, 0x41, WASM_GO, 0x6b, 0x41, 1, 0x74 }, 9);
    out_load(c, 0x28, (uintptr_t)&tcg_wasm_states[0].cs_base); /* of STATE: 16 bytes each, and LOW is 8 * which */
    g_byte_array_append(c, (uint8_t[]){ 0x72, 0x21, E }, 3);

    /* E = tb_jmp_cache_hash_func(FROM >> 32, E) & ~1, as an offset */
    g_byte_array_append(c, (uint8_t[]){ 0x20, FROM, 0x42, 32, 0x88, 0xa7, 0x22, LOW, 0x20, LOW }, 10);
    out_const(c, 0x41, shift);
    g_byte_array_append(c, (uint8_t[]){ 0x76, 0x73, 0x20, E }, 4); /* i32.shr_u, i32.xor */
    out_const(c, 0x41, (int32_t)0x9e3779b1);
    out8(c, 0x6c);                        /* i32.mul */
    out_const(c, 0x41, 32 - TB_JMP_PAGE_BITS);
    g_byte_array_append(c, (uint8_t[]){ 0x76, 0x73, 0x22, E }, 4);
    out_const(c, 0x41, shift);
    out8(c, 0x76);
    out_const(c, 0x41, TB_JMP_PAGE_MASK);
    g_byte_array_append(c, (uint8_t[]){ 0x71, 0x20, E }, 3); /* i32.and */
    out_const(c, 0x41, TB_JMP_ADDR_MASK & ~1);
    g_byte_array_append(c, (uint8_t[]){ 0x71, 0x72 }, 2); /* i32.or */
    out_const(c, 0x41, ctz32(size));
    g_byte_array_append(c, (uint8_t[]){ 0x74, 0x41, 0 }, 3); /* i32.shl */
    out_load(c, 0x28, (uintptr_t)&first_cpu->tb_jmp_cache); /* i32.load */
    g_byte_array_append(c, (uint8_t[]){ 0x6a, 0x21, E }, 3); /* i32.add */

    for (int way = 0; way < 2; way++) {
        g_byte_array_append(c, (uint8_t[]){ 0x02, 0x40, 0x20, E }, 4); /* block */
        out_load(c, 0x28, array + size * way + offsetof(CPUJumpCache, array[0].wasm_state) - array);
        g_byte_array_append(c, (uint8_t[]){ 0x20, STATE, 0x47, 0x0d, 0, 0x20, E }, 7); /* br_if: another */
        out_load(c, 0x28, array + size * way + offsetof(CPUJumpCache, array[0].pc) - array);
        g_byte_array_append(c, (uint8_t[]){ 0x20, LOW, 0x47, 0x0d, 0, 0x20, E }, 7);
        out_load(c, 0x28, array + size * way);
        g_byte_array_append(c, (uint8_t[]){ 0x45, 0x0d, 0, 0x20, E }, 5); /* br_if: no TB */
        out_load(c, 0x28, array + size * way + offsetof(CPUJumpCache, array[0].wasm_code) - array);
        g_byte_array_append(c, (uint8_t[]){ 0x21, CODE, 0x0c, 2, 0x0b }, 5); /* br loop, end */
    }
    g_byte_array_append(c, (uint8_t[]){ 0x0b, 0x20, FROM }, 3); /* end */
    out_op_leb128(c, 0x10, go);
    g_byte_array_append(c, (uint8_t[]){
        0x22, CODE, 0x0d, 0, 0x0b,        /* (br_if loop (local.tee CODE)) end */
        0x41, 0,
    }, 7);
    out_load(c, 0x29, WASM_LOW_CTX + offsetof(struct WasmContext, exit));
    out8(c, 0x0b);
    out_leb128(b, c->len);
    g_byte_array_append(b, c->data, c->len);
}

/* The code of a guest access's slow path (struct WasmHelper): calls its helper, function @to. */
static void out_access(GByteArray *b, const struct WasmHelper *h, uint32_t to)
{
    bool store = h->access == WASM_ST_I32 || h->access == WASM_ST_I64;
    g_autoptr(GByteArray) c = g_byte_array_new();

    out8(c, 0);
    if (h->access >= WASM_LD_BLOCK) {
        /* These find their return address where helpers with GETPC() do. */
        g_byte_array_append(c, (uint8_t[]){ 0x41, 0, 0x20, 1 }, 4);
        out_load(c, 0x36, WASM_LOW_CTX + offsetof(struct WasmContext, ra)); /* i32.store */
        out_const(c, 0x42, (uintptr_t)tcg_wasm_env());
        g_byte_array_append(c, (uint8_t[]){ 0x20, 0 }, 2);
        if (h->access == WASM_ST_BLOCK) {
            out_const(c, 0x41, (int32_t)(uintptr_t)env_cpu(tcg_wasm_env())->neg.block_words);
        }
        out_const(c, 0x41, (int32_t)h->oi);
        out_op_leb128(c, 0x10, to);
        out8(c, 0x0b);
        out_leb128(b, c->len);
        g_byte_array_append(b, c->data, c->len);
        return;
    }
    out_const(c, 0x42, (uintptr_t)tcg_wasm_env());
    g_byte_array_append(c, (uint8_t[]){ 0x20, 0, 0xad }, 3); /* i64.extend_i32_u */
    if (store) {
        g_byte_array_append(c, (uint8_t[]){ 0x20, 1 }, 2);
    }
    out_const(c, 0x41, h->oi);
    g_byte_array_append(c, (uint8_t[]){ 0x20, 1 + store, 0xad }, 3);
    out_op_leb128(c, 0x10, to);
    if (h->access == WASM_LD_I32) {
        out8(c, 0xa7);                  /* i32.wrap_i64 */
    }
    out8(c, 0x0b);
    out_leb128(b, c->len);
    g_byte_array_append(b, c->data, c->len);
}

/* A load into 32 and one into 64 bits may have the helper and the operand in common, but not the slow path's result. */
static void *access_key(const struct WasmHelper *h)
{
    return (void *)((uintptr_t)h->func << 32 | (uintptr_t)h->access << 28 | h->oi);
}

/* What the functions of a module are numbered by. */
typedef struct ModuleFuncs {
    GHashTable *index, *access_index;
    int first, regions; /* the TBs' functions; those for accesses come after */
    uintptr_t base; /* the table index of the first */
} ModuleFuncs;

/*
 * TBs in one function, in the order they are in it. All have the same flags,
 * cs_base and cflags.
 */
typedef struct Region {
    struct WasmTBHeader **tbs;
    int num;
    uint32_t *exits; /* the exit value of each if an exit is requested */
} Region;

static int REGION = 16; /* TBs to a function, at most; IT_WASM_REGION */

static bool same_state(const TranslationBlock *a, const TranslationBlock *b)
{
    return a->flags == b->flags && a->cs_base == b->cs_base &&
           a->cflags == b->cflags;
}

/* Which of @tbs link @l leads to, or probably will: it is checked when it runs. */
static int link_target(const struct WasmTBHeader *from, const struct WasmLink *l,
                       struct WasmTBHeader **tbs, int num)
{
    const TranslationBlock *a = from->tb;

    for (int i = 0; l->slot && i < num; i++) {
        const TranslationBlock *b = tbs[i]->tb;

        if (*(struct WasmTBHeader **)l->slot == tbs[i] ||
            (b->pc == l->pc && same_state(a, b))) {
            return i;
        }
    }
    return -1;
}

static int by_pc(const void *a, const void *b)
{
    const TranslationBlock *x = (*(struct WasmTBHeader **)a)->tb;
    const TranslationBlock *y = (*(struct WasmTBHeader **)b)->tb;

    return x->pc < y->pc ? -1 : x->pc > y->pc;
}

/*
 * Splits @tbs, which it sorts, into the TBs that lead to each other: a branch
 * between two in one function needs no call. By address, most branches go
 * forward and are direct. Gives each its function and entry; returns how many
 * functions there are.
 */
static int form_regions(Region *regions, struct WasmTBHeader **sorted,
                        uint32_t *exits, struct WasmTBHeader **tbs, int num)
{
    int group[BATCH_MAX], size[BATCH_MAX], n = 0, at = 0;

    qsort(tbs, num, sizeof(*tbs), by_pc);
    for (int i = 0; i < num; i++) {
        group[i] = i;
        size[i] = 1;
    }
    for (int i = 0; i < num; i++) {
        for (int k = 0; k < ARRAY_SIZE(tbs[i]->links); k++) {
            struct WasmLink *l = &tbs[i]->links[k];
            int to = l->to = link_target(tbs[i], l, tbs, num);
            int a = group[i], b = to < 0 ? a : group[to];

            if (a != b && size[a] + size[b] <= REGION &&
                same_state(tbs[i]->tb, tbs[to]->tb)) {
                size[a] += size[b];
                for (int j = 0; j < num; j++) {
                    group[j] = group[j] == b ? a : group[j];
                }
            }
        }
    }
    for (int g = 0; g < num; g++) {
        Region *r = &regions[n];

        *r = (Region){ .tbs = &sorted[at], .exits = &exits[at] };
        for (int i = 0; i < num; i++) {
            if (group[i] == g) {
                tbs[i]->func = n;
                tbs[i]->entry = r->num;
                r->exits[r->num] = (uintptr_t)tbs[i]->tb | TB_EXIT_REQUESTED;
                r->tbs[r->num++] = tbs[i];
            }
        }
        at += r->num;
        n += r->num > 0;
    }
    return n;
}

/* The branch from TB @from of a function of @num to TB @to of it. */
static void fill_link(uint8_t *p, const struct WasmLink *l, int from, int to,
                      int num)
{
    int depth = l->depth - from; /* and the blocks of the TBs after this one */

    memset(p, 0x00, WASM_LINK_LEN); /* unreachable */
    if (to > from) {
        *p++ = 0x0c;                /* br to where the TB starts */
        wasm_fill_leb128(p, depth + to - 1, WASM_INDEX_LEN);
    } else {
        *p++ = 0x41;                /* (local.set 0 (i32.const to)) */
        wasm_fill_leb128(p, to, WASM_INDEX_LEN);
        p += WASM_INDEX_LEN;
        *p++ = 0x21;
        *p++ = 0;
        *p++ = 0x0c;                /* br to the loop */
        wasm_fill_leb128(p, depth + num - 1, WASM_INDEX_LEN);
    }
}

/* Where byte @at of a TB's code is without the parts of it that are left out. */
static uint32_t kept_at(const struct WasmTBHeader *h, const bool *keep, uint32_t at)
{
    uint32_t to = at;

    for (int k = 0; k < ARRAY_SIZE(h->links); k++) {
        to -= !keep[k] && h->links[k].end <= at ? h->links[k].end - h->links[k].start : 0;
    }
    return to;
}

/* The function of region @r; @hints gets its branch hints. */
static void out_region(GByteArray *b, GByteArray *hints, const ModuleFuncs *f,
                       const Region *r, struct WasmTBHeader **tbs)
{
    g_autoptr(GByteArray) c = g_byte_array_new();
    int n32 = 0, n64 = 0, nhints = 0;
    bool back = false;

    for (int i = 0; i < r->num; i++) {
        n32 = MAX(n32, r->tbs[i]->n32);
        n64 = MAX(n64, r->tbs[i]->n64);
        nhints += r->tbs[i]->nhints;
        for (int k = 0; k < ARRAY_SIZE(r->tbs[i]->links); k++) {
            int to = r->tbs[i]->links[k].to;

            back |= to >= 0 && tbs[to]->func == r->tbs[i]->func &&
                    tbs[to]->entry <= i;
        }
    }
    out_leb128(hints, nhints + r->tbs[0]->check_left);
    g_byte_array_append(c, (uint8_t[]){ 2, n32, 0x7f, n64, 0x7e }, 5);
    if (back) {
        g_byte_array_append(c, (uint8_t[]){ 0x03, 0x40 }, 2); /* loop */
    }
    if (r->tbs[0]->check_left) { /* the same for all: their cflags are */
        g_byte_array_append(c, (uint8_t[]){ 0x41, 0 }, 2);
        out_load(c, 0x28, (uintptr_t)&env_cpu(tcg_wasm_env())->neg.icount_decr.u32);
        g_byte_array_append(c, (uint8_t[]){ 0x41, 0, 0x48 }, 3); /* i32.lt_s 0 */
        out_leb128(hints, c->len);
        out8(hints, 1);
        out8(hints, 0);
        g_byte_array_append(c, (uint8_t[]){ 0x04, 0x40, 0x20, 0, 0x41, 2, 0x74 }, 7);
        out_const(c, 0x41, (int32_t)(uintptr_t)r->exits);
        g_byte_array_append(c, (uint8_t[]){ /* i32.add i64.load32_u return end */
            0x6a, 0x35, 0, 0, 0x0f, 0x0b
        }, 6);
    }
    if (r->num > 1 || back) {
        for (int i = 0; i < r->num; i++) {
            g_byte_array_append(c, (uint8_t[]){ 0x02, 0x40 }, 2); /* block */
        }
        g_byte_array_append(c, (uint8_t[]){ 0x20, 0, 0x0e, r->num - 1 }, 4); /* br_table */
        for (int i = 0; i < r->num; i++) {
            out8(c, i);
        }
    }
    for (int i = 0; i < r->num; i++) {
        const struct WasmTBHeader *h = r->tbs[i];
        bool keep[ARRAY_SIZE(h->links)];
        uint32_t from = 0;
        guint body;

        if (r->num > 1 || back) {
            out8(c, 0x0b); /* end: where a branch to this TB leads */
        }
        if (h->segment_local) {
            g_byte_array_append(c, (uint8_t[]){
                0x41, 0, 0x21, h->segment_local, 0x03, 0x40, 0x02, 0x40
            }, 8);
        }
        for (int k = 0; k < h->nsegments; k++) {
            g_byte_array_append(c, (uint8_t[]){ 0x02, 0x40 }, 2);
        }
        if (h->segment_local) {
            g_byte_array_append(c, (uint8_t[]){ 0x20, h->segment_local, 0x0e }, 3);
            out_leb128(c, h->nsegments);
            for (int k = 0; k <= h->nsegments; k++) {
                out_leb128(c, k);
            }
            out8(c, 0x0b);
        }
        body = c->len;
        for (int k = 0; k < ARRAY_SIZE(h->links); k++) {
            const struct WasmLink *l = &h->links[k];

            keep[k] = !l->slot || (l->to >= 0 && tbs[l->to]->func == h->func);
        }
        for (int k = 0; k < ARRAY_SIZE(h->links); k++) {
            /* In the order they come in: a TB emits its goto_tb 1 first at times. */
            const struct WasmLink *l =
                &h->links[k ^ (h->links[1].slot && h->links[1].start < h->links[0].start)];

            if (!keep[l - h->links]) {
                g_byte_array_append(c, h->body + from, l->start - from);
                from = l->end;
            }
        }
        g_byte_array_append(c, h->body + from, h->body_size - from);
        for (int k = 0; k < h->nhints; k++) {
            out_leb128(hints, body + kept_at(h, keep, h->hints[k] >> 1));
            out8(hints, 1);
            out8(hints, h->hints[k] & 1);
        }
        for (int k = 0; k < h->nrelocs; k++) {
            uint8_t *p = c->data + body + kept_at(h, keep, h->relocs[k].at);
            uint32_t what = h->relocs[k].helper, to;
            const struct WasmHelper *helper = &h->helpers[what];

            if (what == WASM_LOCAL64) {
                *p += 1 + n32;
                continue;
            } else if (what >= WASM_LEAVE) {
                int n = what - WASM_LEAVE;

                wasm_fill_leb128(p, (uint64_t)h->links[n].pc << 32 | (uintptr_t)&h->cells[n] |
                                 WASM_GO_LINK | WASM_GO, WASM_VALUE_LEN);
                continue;
            } else if (helper->access) {
                to = f->first + f->regions + GPOINTER_TO_UINT(
                    g_hash_table_lookup(f->access_index, access_key(helper)));
            } else {
                to = GPOINTER_TO_UINT(g_hash_table_lookup(
                    f->index, (void *)helper->func));
            }
            wasm_fill_leb128(p, to, WASM_INDEX_LEN);
        }
        for (int k = 0; k < ARRAY_SIZE(h->links); k++) {
            const struct WasmLink *l = &h->links[k];

            if (l->slot && keep[k]) {
                wasm_fill_leb128(c->data + body + kept_at(h, keep, l->cell_at),
                                 (int32_t)(uintptr_t)&h->cells[k], WASM_ADDRESS_LEN);
                wasm_fill_leb128(c->data + body + kept_at(h, keep, l->value_at),
                                 (int32_t)((f->base + h->func) << WASM_ENTRY_BITS | tbs[l->to]->entry),
                                 WASM_ADDRESS_LEN);
                fill_link(c->data + body + kept_at(h, keep, l->code_at), l, i,
                          tbs[l->to]->entry, r->num);
            }
        }
        if (h->segment_local) {
            g_byte_array_append(c, (uint8_t[]){ 0x0b, 0x00 }, 2); /* end, unreachable */
        }
    }
    if (back) {
        out8(c, 0x0b);
    }
    out8(c, 0x00);
    out8(c, 0x0b);
    out_leb128(b, c->len);
    g_byte_array_append(b, c->data, c->len);
}

static const uint8_t magic[] = { 0, 'a', 's', 'm', 1, 0, 0, 0 };

/* The memory, the table and @num helpers, whose types are those from @type. */
static void out_imports(GByteArray *b, int num, int type)
{
    static const uint8_t memory[] = { 0x02, 0x03, 0, 0x80, 0x80, 0x04 };
    static const uint8_t table[] = { 0x01, 0x70, 0x00, 0 };
    guint at = begin_section(b, 2);

    out_leb128(b, 2 + num);
    out_name(b, "e");
    out_name(b, "m");
    g_byte_array_append(b, memory, sizeof(memory));
    out_name(b, "e");
    out_name(b, "t");
    g_byte_array_append(b, table, sizeof(table));
    for (int i = 0; i < num; i++) {
        char name[12];

        snprintf(name, sizeof(name), "%d", i);
        out_name(b, "h");
        out_name(b, name);
        out8(b, 0);
        out_leb128(b, type + i);
    }
    end_section(b, at);
}

/* Puts @num functions from @first in the table's slots from @base. */
static void out_elements(GByteArray *b, uintptr_t base, int first, int num)
{
    guint at = begin_section(b, 9);

    out8(b, 1);
    out8(b, 0);
    out_const(b, 0x41, base);
    out8(b, 0x0b);
    out_leb128(b, num);
    for (int i = 0; i < num; i++) {
        out_leb128(b, first + i);
    }
    end_section(b, at);
}

/* The module of out_run()'s function, which it puts in the table at @slot. */
static void build_run(GByteArray *b, GArray *helpers, uintptr_t slot)
{
    static const uint8_t types[] = { 2, 0x60, 1, 0x7f, 1, 0x7e, 0x60, 1, 0x7e, 1, 0x7f };
    uintptr_t go = (uintptr_t)go_on;
    guint at;

    g_array_append_val(helpers, go);
    g_byte_array_append(b, magic, sizeof(magic));
    at = begin_section(b, 1);
    g_byte_array_append(b, types, sizeof(types));
    end_section(b, at);
    out_imports(b, 1, 1);
    at = begin_section(b, 3);
    g_byte_array_append(b, (uint8_t[]){ 1, 0 }, 2);
    end_section(b, at);
    out_elements(b, slot, 1, 1);
    at = begin_section(b, 10);
    out8(b, 1);
    out_run(b, 0);
    end_section(b, at);
}

/*
 * One module of @num TBs, whose functions it puts in the table from @base.
 * Leaves in each TB's func which of those it is in; returns how many there are.
 * They read @exits when they run.
 */
static int build_module(GByteArray *b, GArray *helpers, uintptr_t base,
                        uint32_t *exits, WasmCell (*cells)[2],
                        struct WasmTBHeader **tbs, int num)
{
    /* A wasm_tb_func, then one for each kind of access from WASM_LD_I32 */
    enum { OWN_TYPES = 7 };
    static const uint8_t own_types[] = {
        0x60, 1, 0x7f, 1, 0x7e,
        0x60, 2, 0x7f, 0x7f, 1, 0x7f, 0x60, 2, 0x7f, 0x7f, 1, 0x7e,
        0x60, 3, 0x7f, 0x7f, 0x7f, 0, 0x60, 3, 0x7f, 0x7e, 0x7f, 0,
        0x60, 2, 0x7f, 0x7f, 1, 0x7f, 0x60, 2, 0x7f, 0x7f, 0,
    };
    g_autoptr(GHashTable) index = g_hash_table_new(NULL, NULL);
    g_autoptr(GPtrArray) uses = g_ptr_array_new();
    g_autoptr(GHashTable) access_index = g_hash_table_new(NULL, NULL);
    g_autoptr(GPtrArray) accesses = g_ptr_array_new();
    g_autoptr(GByteArray) code = g_byte_array_new();
    g_autoptr(GByteArray) hints = g_byte_array_new();
    struct WasmTBHeader *sorted[BATCH_MAX];
    Region regions[BATCH_MAX];
    ModuleFuncs f = { .index = index, .access_index = access_index, .base = base };
    guint at;

    f.regions = form_regions(regions, sorted, exits, tbs, num);
    memset(cells, 0, num * sizeof(*cells));
    for (int i = 0; i < num; i++) {
        tbs[i]->cells = cells[i];
    }
    for (int i = 0; i < num; i++) {
        for (int k = 0; k < tbs[i]->nhelpers; k++) {
            struct WasmHelper *h = &tbs[i]->helpers[k];

            if (!g_hash_table_contains(index, (void *)h->func)) {
                g_hash_table_insert(index, (void *)h->func,
                                    GUINT_TO_POINTER(uses->len));
                g_ptr_array_add(uses, h);
                g_array_append_val(helpers, h->func);
            }
            if (h->access && !g_hash_table_contains(access_index, access_key(h))) {
                g_hash_table_insert(access_index, access_key(h),
                                    GUINT_TO_POINTER(accesses->len));
                g_ptr_array_add(accesses, h);
            }
        }
    }
    f.first = uses->len;

    g_byte_array_append(b, magic, sizeof(magic));

    at = begin_section(b, 1);  /* types: our own, then one for each helper */
    out_leb128(b, OWN_TYPES + uses->len);
    g_byte_array_append(b, own_types, sizeof(own_types));
    for (int i = 0; i < uses->len; i++) {
        struct WasmHelper *h = g_ptr_array_index(uses, i);
        g_byte_array_append(b, h->type, h->type_len);
    }
    end_section(b, at);

    out_imports(b, uses->len, OWN_TYPES);

    at = begin_section(b, 3);  /* functions */
    out_leb128(b, f.regions + accesses->len);
    for (int i = 0; i < f.regions; i++) {
        out8(b, 0);
    }
    for (int i = 0; i < accesses->len; i++) {
        struct WasmHelper *h = g_ptr_array_index(accesses, i);
        out8(b, 1 + h->access - WASM_LD_I32);
    }
    end_section(b, at);

    out_elements(b, base, f.first, f.regions);

    for (int i = 0; i < f.regions; i++) {
        out_leb128(hints, f.first + i);
        out_region(code, hints, &f, &regions[i], tbs);
    }

    at = begin_section(b, 0);
    out_name(b, "metadata.code.branch_hint");
    out_leb128(b, f.regions);
    g_byte_array_append(b, hints->data, hints->len);
    end_section(b, at);

    at = begin_section(b, 10);  /* code */
    out_leb128(b, f.regions + accesses->len);
    g_byte_array_append(b, code->data, code->len);
    for (int i = 0; i < accesses->len; i++) {
        struct WasmHelper *h = g_ptr_array_index(accesses, i);
        out_access(b, h, GPOINTER_TO_UINT(g_hash_table_lookup(index, (void *)h->func)));
    }
    end_section(b, at);
    return f.regions;
}

/*
 * The engine frees a collected module only from this thread's event loop: visit
 * it once this many are dropped. Not for nothing, as WebKit's loop waits a whole
 * second there if one of the engine's own timers, a collection's say, is more
 * than that overdue (WorkerDedicatedRunLoop::runInMode). Collecting first puts
 * those off, and leaves something to free.
 */
#define MODULES_PER_VISIT 64

static bool visit_due;
static void (*vcpu_loop)(void *);

/*
 * An engine compiles a function once it has been called a number of times: call
 * the TBs of a new module that often now, not while the guest waits for them.
 * With an exit requested a TB returns at its first check and does nothing.
 * JavaScriptCore's baseline tier takes 10 calls in iOS 26.
 */
static int WARM = 20; /* IT_WASM_WARM */

static void warm_module(const struct WasmModule *m)
{
    CPUState *cpu = current_cpu;

    qatomic_set(&cpu->neg.icount_decr.u16.high, -1);
    for (int i = 0; i < m->num; i++) {
        for (int k = 0; k < WARM && m->tbs[i]->checks_exit; k++) {
            ((wasm_tb_func)(uintptr_t)m->tbs[i]->func)(m->tbs[i]->entry);
        }
    }
    qatomic_set(&cpu->neg.icount_decr.u16.high, 0);
    /* Not to lose a request made meanwhile: cpu_exit() sets its flag first. */
    smp_mb();
    if (qatomic_read(&cpu->exit_request) || qatomic_read(&cpu->interrupt_request)) {
        qatomic_set(&cpu->neg.icount_decr.u16.high, -1);
    }
}

static uint64_t (*run)(uint32_t code); /* out_run()'s function, once there is a module */

static bool full(int modules_more, int blocks_more)
{
    return modules_live + modules_more > MODULES || blocks_live + blocks_more > BLOCKS;
}

static GByteArray *wasm_buf;
static GArray *wasm_helpers;

static void build_into_module(struct WasmModule *m, struct WasmTBHeader **tbs, int num)
{
    if (!wasm_buf) {
        wasm_buf = g_byte_array_new();
        wasm_helpers = g_array_new(false, false, sizeof(uintptr_t));
    }
    g_byte_array_set_size(wasm_buf, 0);
    g_array_set_size(wasm_helpers, 0);
    if (!run) { /* not sooner: the first TB says where its PC is */
        run = (void *)(table_base + MODULES * BATCH_MAX);
        build_run(wasm_buf, wasm_helpers, (uintptr_t)run);
        instantiate_wasm(wasm_buf->data, wasm_buf->len,
                         (uintptr_t *)wasm_helpers->data, wasm_helpers->len);
        g_byte_array_set_size(wasm_buf, 0);
        g_array_set_size(wasm_helpers, 0);
    }
    wasm_stats.functions += build_module(wasm_buf, wasm_helpers, module_table_base(m),
                                         m->exits, m->cells, tbs, num);
    if (getenv("IT_WASM_DUMP")) {
        g_autofree char *path = g_strdup_printf("%s/%" PRIu64 ".wasm",
                                                getenv("IT_WASM_DUMP"),
                                                wasm_stats.modules);
        dump_module(wasm_buf->data, wasm_buf->len, path);
    }
    instantiate_wasm(wasm_buf->data, wasm_buf->len, (uintptr_t *)wasm_helpers->data,
                     wasm_helpers->len);
    for (int i = 0; i < num; i++) {
        m->tbs[i] = tbs[i];
        m->tbs[i]->func += module_table_base(m);
    }
    m->num = num;
    blocks_live += m->num;
    modules_live++;
    warm_module(m);
    wasm_stats.modules++;
    if (modules_dropped >= MODULES_PER_VISIT) {
        modules_dropped = 0;
        visit_due = true;
        cpu_exit(current_cpu);
    }
    wasm_stats.module_bytes += wasm_buf->len;
    wasm_stats.instantiated += m->num;
}

/*
 * Pack surviving small modules into full ones so MODULES slots hold BLOCKS TBs
 * instead of filling with 1..64-TB modules. Returns true if any slot was freed.
 */
static bool compact_small_modules(void)
{
    int target = MAX(MODULES / 16, 1), freed = 0;

    while (freed < target) {
        struct WasmModule *src[BATCH_MAX];
        struct WasmTBHeader *pack[BATCH_MAX];
        int k = 0, pack_num = 0;
        bool used = false;

        for (int i = 0; i < MODULES; i++) {
            struct WasmModule *m = &modules[i];

            if (m->num > 0 && m->num < BATCH_MAX / 2 &&
                pack_num + m->num <= BATCH_MAX) {
                src[k++] = m;
                used |= m->used;
                for (int j = 0; j < m->num; j++) {
                    pack[pack_num++] = m->tbs[j];
                }
                if (pack_num == BATCH_MAX) {
                    break;
                }
            }
        }
        if (k < 2) {
            break;
        }
        for (int j = 0; j < pack_num; j++) {
            pack[j]->func = 0;
            pack[j]->cells = NULL;
        }
        for (int j = 0; j < k; j++) {
            drop_module_count(src[j], false);
        }
        build_into_module(src[0], pack, pack_num);
        src[0]->used = used;
        freed += k - 1;
    }
    return freed > 0;
}

/*
 * A place for a module of @num TBs. Were the oldest to go, those compiled first,
 * which are the hottest, would be compiled again at once, and others for them. A
 * sixteenth goes at a time, as every link and the jump cache have to be filled
 * again after it; that is also what tells which modules are in use. Their TBs
 * keep part of their count so hot ones return sooner.
 */
static struct WasmModule *make_room(int num)
{
    static unsigned hand;
    bool flushed = false, dropped = false;
    struct WasmModule *m;

    if (modules_live + 1 > MODULES && blocks_live + num <= BLOCKS) {
        flushed = compact_small_modules();
    }
    while (dropped ? full(MAX(MODULES / 16, 1), num + BLOCKS / 16) : full(1, num)) {
        m = &modules[hand++ % MODULES];
        if (m->used || !m->num) {
            m->used = false;
            continue;
        }
        for (int i = 0; i < m->num; i++) {
            m->tbs[i]->func = 0;
            m->tbs[i]->cells = NULL;
            m->tbs[i]->counter = INSTANTIATE_NUM * 3 / 4;
        }
        drop_module(m);
        dropped = true;
    }
    if (dropped || flushed) {
        for (int i = 0; i < MODULES; i++) {
            memset(modules[i].cells, 0, sizeof(modules[i].cells));
        }
        tcg_flush_jmp_cache(current_cpu);
    }
    for (m = modules; m->num; m++) {
    }
    return m;
}

static void instantiate_waiting(void)
{
    double t0 = emscripten_get_now();
    Doing before = doing(DOING_MODULE);
    struct WasmModule *m = make_room(waiting_num);
    int num = waiting_num;

    for (int i = 0; i < num; i++) {
        waiting[i]->queued = false;
    }
    waiting_num = 0;
    build_into_module(m, waiting, num);
    wasm_stats.instantiate_ms += emscripten_get_now() - t0;
    doing(before);
}

static void enter_vcpu_loop(void *cpu)
{
    doing(DOING_RUN);
    bql_lock();
    vcpu_loop(cpu);
}

bool tcg_wasm_leave_thread(void (*loop)(void *), CPUState *cpu)
{
    if (!jit_thread || !visit_due) {
        return false;
    }
    visit_due = false;
    vcpu_loop = loop;
    bql_unlock();
    doing(DOING_GC);
    collect_garbage();
    doing(DOING_VISIT);
    emscripten_set_timeout(enter_vcpu_loop, 0, cpu);
    return true;
}

static void init_wasm(void)
{
    QEMU_BUILD_BUG_ON(WASM_LOW_STACK + TCG_STATIC_CALL_ARGS_SIZE
                      + TCG_STATIC_FRAME_SIZE > WASM_LOW_END);
    jit_thread = current_cpu == first_cpu;
    thread_ctx = jit_thread ? (struct WasmContext *)WASM_LOW_CTX
                            : g_new0(struct WasmContext, 1);
    tcg_wasm_ra = &ctx.ra;
    if (getenv("IT_WASM_THRESHOLD")) {
        INSTANTIATE_NUM = atoi(getenv("IT_WASM_THRESHOLD"));
    }
    if (getenv("IT_WASM_WARM")) {
        WARM = atoi(getenv("IT_WASM_WARM"));
    }
    if (getenv("IT_WASM_REGION")) {
        REGION = MIN(MAX(atoi(getenv("IT_WASM_REGION")), 1), 64);
    }
    if (getenv("IT_WASM_BATCH")) {
        BATCH = MIN(atoi(getenv("IT_WASM_BATCH")), BATCH_MAX);
    }
    if (getenv("IT_WASM_BATCH_AHEAD")) {
        BATCH_AHEAD = MIN(atoi(getenv("IT_WASM_BATCH_AHEAD")), BATCH_MAX);
    }
    if (getenv("IT_WASM_MODULES")) {
        MODULES = MIN(MAX(atoi(getenv("IT_WASM_MODULES")), 1), MODULES_MAX);
    }
    if (getenv("IT_WASM_BLOCKS")) {
        BLOCKS = MAX(atoi(getenv("IT_WASM_BLOCKS")), 2 * BATCH_MAX);
    }
    if (jit_thread) {
        table_base = reserve_table(MODULES * BATCH_MAX + 1);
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

static void wait_for_module(struct WasmTBHeader *header, int batch)
{
    header->queued = header->hot = true;
    header->counter = 0;
    waiting[waiting_num++] = header;
    if (waiting_num >= batch) {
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
    } else if (!header->func && !header->queued && !full(1, waiting_num + 1)) {
        wait_for_module(header, BATCH_AHEAD);
    }
}

bool tcg_wasm_can_preload_home(void);
bool tcg_wasm_can_preload_home(void)
{
    sync_instances();
    return jit_thread && modules_live < MODULES / 2 &&
           blocks_live + waiting_num < BLOCKS / 2;
}

bool tcg_wasm_tb_is_hot(const void *tc_ptr);
bool tcg_wasm_tb_is_hot(const void *tc_ptr)
{
    const struct WasmTBHeader *header = tc_ptr;

    return header->hot || header->counter >= INSTANTIATE_NUM;
}

void tcg_wasm_report(void);
void tcg_wasm_report(void)
{
    fprintf(stderr, " insns_wasm=%" PRIu64 " insns_tci_cold=%" PRIu64
            " runs_wasm=%" PRIu64 " runs_tci=%" PRIu64
            " instantiated=%" PRIu64 " functions=%" PRIu64
            " instantiate_ms=%.1f evicted=%" PRIu64 " modules=%" PRIu64
            " module_bytes=%" PRIu64 " wasm_mb=%.0f longjmps=%u collections=%u",
            wasm_stats.insns_wasm,
            wasm_stats.insns_tci_cold, wasm_stats.runs_wasm,
            wasm_stats.runs_tci,
            wasm_stats.instantiated, wasm_stats.functions, wasm_stats.instantiate_ms,
            wasm_stats.evicted, wasm_stats.modules, wasm_stats.module_bytes,
            (uintptr_t)sbrk(0) / 1e6, tcg_wasm_longjmps, wasm_stats.collections);
}

static inline uint16_t insn_budget(CPUArchState *env)
{
    return env_cpu(env)->neg.icount_decr.u16.low;
}

/*
 * Each longjmp leaves the engine's record of the stack behind, about 1 KB, each
 * module what it was compiled from, and a run of blocks now and then a BigInt.
 * Those take a minute of play to matter. Collecting takes a phone 20 ms, a frame
 * and as much of the sound: wait for a time when the guest has nothing to do for
 * longer than that, or for any idle moment once there is twice as much.
 */
#define LONGJMPS_PER_COLLECTION 16384
#define MODULES_PER_COLLECTION 64
#define RUNS_PER_COLLECTION (1 << 22)
#define COLLECTION_NS (25 * SCALE_MS)

void tcg_wasm_idle(void)
{
    static uint64_t longjmps, modules, runs;
    uint64_t all_runs = wasm_stats.runs_wasm + wasm_stats.runs_tci;
    /* How much there is, in percent of what is worth collecting */
    uint64_t due = (tcg_wasm_longjmps - longjmps) * 100 / LONGJMPS_PER_COLLECTION +
                   (wasm_stats.modules - modules) * 100 / MODULES_PER_COLLECTION +
                   (all_runs - runs) * 100 / RUNS_PER_COLLECTION;
    int64_t deadline;

    if (due < 100 || !jit_thread) {
        return;
    }
    deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL, QEMU_TIMER_ATTR_ALL);
    if (due < 200 && deadline >= 0 && deadline < COLLECTION_NS) {
        return;
    }
    longjmps = tcg_wasm_longjmps;
    modules = wasm_stats.modules;
    runs = all_runs;
    wasm_stats.collections++;
    bql_unlock();
    doing(DOING_GC);
    collect_garbage();
    doing(DOING_RUN);
    bql_lock();
}

uintptr_t tcg_qemu_tb_exec(CPUArchState *env, const void *v_tb_ptr)
{
    sync_instances();
    doing_set(DOING_RUNS, doing_words[DOING_RUNS] + 1);
    ctx.tb_ptr = (void *)v_tb_ptr;
    while (true) {
        struct WasmTBHeader *header = ctx.tb_ptr;
        /* Blocks that leave by longjmp are not counted, nor those chained before them. */
        uint16_t budget = insn_budget(env);
        uint64_t *insns = &wasm_stats.insns_tci_cold;
        uintptr_t res;

        if (jit_thread && !header->func && inc_counter(header)) {
            if (header->queued) {
                instantiate_waiting();
            } else {
                wait_for_module(header, BATCH);
            }
        }
        bool compiled = jit_thread && header->func;
        if (compiled) {
            /* Runs this TB and those it reaches that are instantiated too. */
            insns = &wasm_stats.insns_wasm;
            wasm_stats.runs_wasm++;
            module_of(header)->used = true;
            res = run(wasm_code(header));
        } else {
            wasm_stats.runs_tci++;
            res = tcg_qemu_tb_exec_tci(env);
        }
        *insns += (uint16_t)(budget - insn_budget(env));
        if (compiled ? res != WASM_EXIT_TO_TB : !ctx.tb_ptr) {
            return res;
        }
    }
}
