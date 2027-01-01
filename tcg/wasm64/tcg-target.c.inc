/* SPDX-License-Identifier: MIT */
/*
 * Tiny Code Generator for QEMU
 *
 * Copyright (c) 2009, 2011 Stefan Weil
 * Copyright (c) 2018 SiFive, Inc
 * Copyright (c) 2008-2009 Arnaud Patard <arnaud.patard@rtp-net.org>
 * Copyright (c) 2009 Aurelien Jarno <aurelien@aurel32.net>
 * Copyright (c) 2008 Fabrice Bellard
 *
 * Based on tci/tcg-target.c.inc and riscv/tcg-target.c.inc
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "fpu/softfloat-types.h"
#include "qemu/queue.h"
#include "../wasm64.h"

/* This is included to get the number of threads via tcg_max_ctxs. */
#include "../tcg-internal.h"

/* Used for function call generation. */
#define TCG_TARGET_CALL_STACK_OFFSET 0
#define TCG_TARGET_STACK_ALIGN       8
#define TCG_TARGET_CALL_ARG_I32      TCG_CALL_ARG_NORMAL
#define TCG_TARGET_CALL_ARG_I64      TCG_CALL_ARG_NORMAL
#define TCG_TARGET_CALL_ARG_I128     TCG_CALL_ARG_NORMAL
#define TCG_TARGET_CALL_RET_I128     TCG_CALL_RET_NORMAL

typedef uint32_t tcg_insn_unit_tci;

static const int tcg_target_reg_alloc_order[] = {
    TCG_REG_R2,
    TCG_REG_R3,
    TCG_REG_R4,
    TCG_REG_R5,
    TCG_REG_R6,
    TCG_REG_R7,
    TCG_REG_R8,
    TCG_REG_R9,
    TCG_REG_R10,
    TCG_REG_R11,
    TCG_REG_R12,
    TCG_REG_R13,
    TCG_REG_R14,
    TCG_REG_R15,
    /* 2 of these are call clobbered, so use them last. */
    TCG_REG_R1,
    TCG_REG_R0,
};

#ifdef CONFIG_DEBUG_TCG
static const char *const tcg_target_reg_names[TCG_TARGET_NB_REGS] = {
    "r00",
    "r01",
    "r02",
    "r03",
    "r04",
    "r05",
    "r06",
    "r07",
    "r08",
    "r09",
    "r10",
    "r11",
    "r12",
    "r13",
    "r14",
    "r15",
};
#endif

/* No call arguments via registers.  All will be stored on the "stack". */
static const int tcg_target_call_iarg_regs[] = { };

static TCGReg tcg_target_call_oarg_reg(TCGCallReturnKind kind, int slot)
{
    tcg_debug_assert(kind == TCG_CALL_RET_NORMAL);
    tcg_debug_assert(slot >= 0 && slot < 128 / TCG_TARGET_REG_BITS);
    return TCG_REG_R0 + slot;
}

static TCGConstraintSetIndex
tcg_target_op_def(TCGOpcode op, TCGType type, unsigned flags)
{
    return C_NotImplemented;
}

/* Test if a constant matches the constraint. */
static bool tcg_target_const_match(int64_t val, int ct,
                                   TCGType type, TCGCond cond, int vece)
{
    return ct & TCG_CT_CONST;
}

static void tcg_out_nop_fill(tcg_insn_unit *p, int count)
{
    memset(p, 0, sizeof(*p) * count);
}

static bool patch_reloc(tcg_insn_unit *code_ptr, int type,
                        intptr_t value, intptr_t addend)
{
    intptr_t diff = value - (intptr_t)(code_ptr + 4);

    tcg_debug_assert(addend == 0);
    tcg_debug_assert(type == 20);

    if (diff == sextract32(diff, 0, type)) {
        tcg_patch32(code_ptr,
                    deposit32(*(uint32_t *)code_ptr, 32 - type, type, diff));
        return true;
    }
    return false;
}

#ifndef WASM64_MEMORY64_2
#error The wasm64 backend needs 32-bit memory addresses (--enable-wasm64-32bit-address-limit)
#endif

typedef enum {
    OPC_UNREACHABLE = 0x00,
    OPC_BLOCK = 0x02,
    OPC_LOOP = 0x03,
    OPC_IF = 0x04,
    OPC_ELSE = 0x05,
    OPC_END = 0x0b,
    OPC_BR = 0x0c,
    OPC_BR_IF = 0x0d,
    OPC_BR_TABLE = 0x0e,
    OPC_RETURN = 0x0f,
    OPC_CALL = 0x10,
    OPC_RETURN_CALL = 0x12,
    OPC_SELECT = 0x1b,
    OPC_LOCAL_GET = 0x20,
    OPC_LOCAL_SET = 0x21,
    OPC_LOCAL_TEE = 0x22,

    OPC_I32_LOAD = 0x28,
    OPC_I64_LOAD = 0x29,
    OPC_I32_LOAD8_S = 0x2c,
    OPC_I32_LOAD8_U = 0x2d,
    OPC_I32_LOAD16_S = 0x2e,
    OPC_I32_LOAD16_U = 0x2f,
    OPC_I64_LOAD8_S = 0x30,
    OPC_I64_LOAD8_U = 0x31,
    OPC_I64_LOAD16_S = 0x32,
    OPC_I64_LOAD16_U = 0x33,
    OPC_I64_LOAD32_S = 0x34,
    OPC_I64_LOAD32_U = 0x35,
    OPC_I32_STORE = 0x36,
    OPC_I64_STORE = 0x37,
    OPC_I32_STORE8 = 0x3a,
    OPC_I32_STORE16 = 0x3b,

    OPC_I32_CONST = 0x41,
    OPC_I64_CONST = 0x42,

    OPC_I32_EQZ = 0x45,
    OPC_I32_EQ = 0x46,
    OPC_I32_NE = 0x47,
    OPC_I32_LT_S = 0x48,
    OPC_I32_LT_U = 0x49,
    OPC_I32_GT_S = 0x4a,
    OPC_I32_GT_U = 0x4b,
    OPC_I32_LE_S = 0x4c,
    OPC_I32_LE_U = 0x4d,
    OPC_I32_GE_S = 0x4e,
    OPC_I32_GE_U = 0x4f,

    OPC_I64_EQZ = 0x50,
    OPC_I64_EQ = 0x51,
    OPC_I64_NE = 0x52,
    OPC_I64_LT_S = 0x53,
    OPC_I64_LT_U = 0x54,
    OPC_I64_GT_S = 0x55,
    OPC_I64_GT_U = 0x56,
    OPC_I64_LE_S = 0x57,
    OPC_I64_LE_U = 0x58,
    OPC_I64_GE_S = 0x59,
    OPC_I64_GE_U = 0x5a,

    OPC_I32_CLZ = 0x67,
    OPC_I32_CTZ = 0x68,
    OPC_I32_ADD = 0x6a,
    OPC_I32_SUB = 0x6b,
    OPC_I32_MUL = 0x6c,
    OPC_I32_DIV_S = 0x6d,
    OPC_I32_DIV_U = 0x6e,
    OPC_I32_REM_S = 0x6f,
    OPC_I32_REM_U = 0x70,
    OPC_I32_AND = 0x71,
    OPC_I32_OR = 0x72,
    OPC_I32_XOR = 0x73,
    OPC_I32_SHL = 0x74,
    OPC_I32_SHR_S = 0x75,
    OPC_I32_SHR_U = 0x76,
    OPC_I32_ROTL = 0x77,
    OPC_I32_ROTR = 0x78,

    OPC_I64_CLZ = 0x79,
    OPC_I64_CTZ = 0x7a,
    OPC_I64_POPCNT = 0x7b,
    OPC_I64_ADD = 0x7c,
    OPC_I64_SUB = 0x7d,
    OPC_I64_MUL = 0x7e,
    OPC_I64_DIV_S = 0x7f,
    OPC_I64_DIV_U = 0x80,
    OPC_I64_REM_S = 0x81,
    OPC_I64_REM_U = 0x82,
    OPC_I64_AND = 0x83,
    OPC_I64_OR = 0x84,
    OPC_I64_XOR = 0x85,
    OPC_I64_SHL = 0x86,
    OPC_I64_SHR_S = 0x87,
    OPC_I64_SHR_U = 0x88,
    OPC_I64_ROTL = 0x89,
    OPC_I64_ROTR = 0x8a,

    OPC_I32_WRAP_I64 = 0xa7,
    OPC_I64_EXTEND_I32_S = 0xac,
    OPC_I64_EXTEND_I32_U = 0xad,
    OPC_I32_EXTEND8_S = 0xc0,
    OPC_I32_EXTEND16_S = 0xc1,
    OPC_I64_EXTEND8_S = 0xc2,
    OPC_I64_EXTEND16_S = 0xc3,
} WasmInsn;

typedef enum {
    WASM_VOID = 0x40, /* a block's result only */
    WASM_I64 = 0x7e,
    WASM_I32 = 0x7f,
} WasmType;

static WasmType wasm_type(TCGType type)
{
    tcg_debug_assert(type == TCG_TYPE_I32 || type == TCG_TYPE_I64);
    return type == TCG_TYPE_I32 ? WASM_I32 : WASM_I64;
}

typedef struct WasmBuf {
    uint8_t *data;
    size_t len, size;
} WasmBuf;

static __thread WasmBuf body; /* of the TB being translated */

/*
 * Without -icount a TB leaves the test of whether an exit is requested, which is
 * its first load and branch, to the start of its function (tcg/wasm64.c).
 */
static __thread bool check_left;
static __thread bool body_ended; /* the rest is where that branch would lead */

static void tcg_wasm_out8(TCGContext *s, uint8_t v)
{
    if (body_ended) {
        return;
    }
    if (body.len == body.size) {
        body.size = MAX(body.size * 2, 4096);
        body.data = g_realloc(body.data, body.size);
    }
    body.data[body.len++] = v;
}

static void tcg_wasm_out_leb128(TCGContext *s, uint32_t v)
{
    for (; v >= 0x80; v >>= 7) {
        tcg_wasm_out8(s, v | 0x80);
    }
    tcg_wasm_out8(s, v);
}

/*
 * After a goto_tb, which leaves the TB it is linked to on wasm's stack, comes
 * what to do if there is none: store a PC and leave with an exit value. Those go
 * on the stack too, and to the function's exit.
 */
static __thread struct {
    bool on, has_pc;
    uint32_t pc;
} unlinked;

static void tcg_wasm_out_op(TCGContext *s, WasmInsn opc)
{
    g_assert(!unlinked.on);
    tcg_wasm_out8(s, opc);
}

static void tcg_wasm_out_op_block(TCGContext *s, WasmInsn opc, WasmType t)
{
    tcg_wasm_out8(s, opc);
    tcg_wasm_out8(s, t);
}

static void tcg_wasm_out_const(TCGContext *s, WasmType t, int64_t v)
{
    tcg_wasm_out8(s, t == WASM_I32 ? OPC_I32_CONST : OPC_I64_CONST);
    v = t == WASM_I32 ? (int32_t)v : v;
    for (; v < -0x40 || v >= 0x40; v >>= 7) {
        tcg_wasm_out8(s, v | 0x80);
    }
    tcg_wasm_out8(s, v & 0x7f);
}

/*
 * What each TCG register, and each 8-byte slot of call arguments, holds at this
 * point: a constant, or the value of a wasm local. A constant and a move are
 * noted here and emit nothing. A local is reused once no slot refers to it: an
 * engine's first tiers clear every local of a function each time it is entered.
 * A value is an i32 or an i64 as the TCG type it was made with; the high half of
 * a 32-bit value is read as 0.
 */
enum { ARG_SLOT = TCG_TARGET_NB_REGS,
       NB_SLOTS = ARG_SLOT + TCG_STATIC_CALL_ARGS_SIZE / 8 };

typedef struct Slot {
    enum { SLOT_NONE, SLOT_CONST, SLOT_LOCAL } kind;
    WasmType type;
    int local;
    int64_t value;
} Slot;

static __thread Slot slots[NB_SLOTS];
/* i32 locals from 1, i64 ones from FIRST_I64, renumbered in tcg/wasm64.c. */
#define FIRST_I64 64
static __thread int nb_i32, nb_i64;
static __thread int segment_local; /* 0 without a loop */
static __thread int cur_segment; /* see struct Branch */
static __thread size_t last_set; /* the body's length after its last local.set */
static __thread int last_set_local;

static int new_local(WasmType type)
{
    int local = type == WASM_I32 ? ++nb_i32 : FIRST_I64 + nb_i64++;

    g_assert(nb_i32 < FIRST_I64 && nb_i64 < FIRST_I64); /* so an index is one byte */
    return local;
}

static int local_refs(int local)
{
    int n = local == segment_local;

    for (int i = 0; i < NB_SLOTS; i++) {
        n += slots[i].kind == SLOT_LOCAL && slots[i].local == local;
    }
    return n;
}

/* A local for a value that no slot is given: good until the next one is set. */
static int spare_local(WasmType type)
{
    int first = type == WASM_I32 ? 1 : FIRST_I64;
    int end = first + (type == WASM_I32 ? nb_i32 : nb_i64);

    for (int i = first; i < end; i++) {
        if (!local_refs(i)) {
            return i;
        }
    }
    return new_local(type);
}

typedef struct RelocInfo {
    struct WasmReloc val;
    int segment;
    QSIMPLEQ_ENTRY(RelocInfo) entry;
} RelocInfo;

static __thread QSIMPLEQ_HEAD(, RelocInfo) relocs;

/* @what goes here once the TB joins a module (tcg/wasm64.c). */
static void add_reloc(uint32_t what)
{
    RelocInfo *r = tcg_malloc(sizeof(*r));

    r->val = (struct WasmReloc){ body.len, what };
    r->segment = cur_segment;
    QSIMPLEQ_INSERT_TAIL(&relocs, r, entry);
}

static void tcg_wasm_out_local(TCGContext *s, WasmInsn opc, int local)
{
    tcg_wasm_out_op(s, opc);
    if (local >= FIRST_I64) {
        add_reloc(WASM_LOCAL64);
        local -= FIRST_I64;
    }
    tcg_wasm_out8(s, local);
}

/* No value in a register lives past a label. */
static void forget_slots(int first)
{
    for (int i = first; i < NB_SLOTS; i++) {
        slots[i].kind = SLOT_NONE;
    }
}

static void init_slots(void)
{
    forget_slots(0);
    slots[TCG_AREG0] = (Slot){ SLOT_CONST, WASM_I64, 0,
                               (uintptr_t)tcg_wasm_env() };
    slots[TCG_REG_CALL_STACK] = (Slot){ SLOT_CONST, WASM_I64, 0, WASM_LOW_STACK };
}

static void tcg_wasm_out_get(TCGContext *s, int slot, WasmType type)
{
    const Slot *v = &slots[slot];

    if (v->kind == SLOT_CONST) {
        tcg_wasm_out_const(s, type, v->type == WASM_I32 && type == WASM_I64 ?
                           (uint32_t)v->value : v->value);
        return;
    }
    g_assert(v->kind == SLOT_LOCAL);
    if (last_set == body.len && last_set_local == v->local) {
        body.data[body.len - 2] = OPC_LOCAL_TEE;
        last_set = 0;
    } else {
        tcg_wasm_out_local(s, OPC_LOCAL_GET, v->local);
    }
    if (v->type != type) {
        tcg_wasm_out_op(s, type == WASM_I32 ? OPC_I32_WRAP_I64
                                            : OPC_I64_EXTEND_I32_U);
    }
}

static void tcg_wasm_out_set(TCGContext *s, int slot, WasmType type)
{
    Slot *v = &slots[slot];

    if (v->kind != SLOT_LOCAL || v->type != type || local_refs(v->local) > 1) {
        v->kind = SLOT_NONE;
        *v = (Slot){ SLOT_LOCAL, type, spare_local(type) };
    }
    tcg_wasm_out_local(s, OPC_LOCAL_SET, v->local);
    last_set = body.len;
    last_set_local = v->local;
}

static bool slot_is_const(int slot, int64_t value)
{
    return slots[slot].kind == SLOT_CONST && slots[slot].value == value;
}

static void tcg_wasm_out_o1_i2(TCGContext *s, TCGType type,
                               WasmInsn opc32, WasmInsn opc64,
                               TCGReg ret, TCGReg arg1, TCGReg arg2)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_get(s, arg1, t);
    tcg_wasm_out_get(s, arg2, t);
    tcg_wasm_out_op(s, t == WASM_I32 ? opc32 : opc64);
    tcg_wasm_out_set(s, ret, t);
}

static const struct {
    WasmInsn i32;
    WasmInsn i64;
} tcg_cond_to_inst[] = {
    [TCG_COND_EQ] =  { OPC_I32_EQ,   OPC_I64_EQ },
    [TCG_COND_NE] =  { OPC_I32_NE,   OPC_I64_NE },
    [TCG_COND_LT] =  { OPC_I32_LT_S, OPC_I64_LT_S },
    [TCG_COND_GE] =  { OPC_I32_GE_S, OPC_I64_GE_S },
    [TCG_COND_LE] =  { OPC_I32_LE_S, OPC_I64_LE_S },
    [TCG_COND_GT] =  { OPC_I32_GT_S, OPC_I64_GT_S },
    [TCG_COND_LTU] = { OPC_I32_LT_U, OPC_I64_LT_U },
    [TCG_COND_GEU] = { OPC_I32_GE_U, OPC_I64_GE_U },
    [TCG_COND_LEU] = { OPC_I32_LE_U, OPC_I64_LE_U },
    [TCG_COND_GTU] = { OPC_I32_GT_U, OPC_I64_GT_U }
};

/*
 * An operand of a comparison. V8's optimizing compiler on arm64 (13.6 and 14.6)
 * tests all 64 bits when a branch depends on i32.wrap_i64(i64.and): hide it.
 */
static void tcg_wasm_out_get_cond(TCGContext *s, TCGReg r, WasmType t)
{
    if (t == WASM_I32 && slots[r].kind == SLOT_LOCAL &&
        slots[r].type == WASM_I64) {
        tcg_wasm_out_get(s, r, WASM_I64);
        tcg_wasm_out_const(s, WASM_I64, UINT32_MAX);
        tcg_wasm_out_op(s, OPC_I64_AND);
        tcg_wasm_out_op(s, OPC_I32_WRAP_I64);
        return;
    }
    tcg_wasm_out_get(s, r, t);
}

/* @truth: any value but 0 will do for true. */
static void tcg_wasm_out_cond(TCGContext *s, TCGType type, TCGCond cond,
                              TCGReg arg1, TCGReg arg2, bool truth)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_get_cond(s, arg1, t);
    if (slot_is_const(arg2, 0) && cond == TCG_COND_EQ) {
        tcg_wasm_out_op(s, t == WASM_I32 ? OPC_I32_EQZ : OPC_I64_EQZ);
        return;
    }
    if (slot_is_const(arg2, 0) && cond == TCG_COND_NE && truth && t == WASM_I32) {
        return;
    }
    tcg_wasm_out_get_cond(s, arg2, t);
    tcg_wasm_out_op(s, t == WASM_I32 ? tcg_cond_to_inst[cond].i32
                                     : tcg_cond_to_inst[cond].i64);
}

static void tcg_wasm_out_setcond(TCGContext *s, TCGType type, TCGReg ret,
                                 TCGReg arg1, TCGReg arg2, TCGCond cond)
{
    tcg_wasm_out_cond(s, type, cond, arg1, arg2, false);
    tcg_wasm_out_set(s, ret, WASM_I32);
}

static void tcg_wasm_out_negsetcond(TCGContext *s, TCGType type, TCGReg ret,
                                    TCGReg arg1, TCGReg arg2, TCGCond cond)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_const(s, t, 0);
    tcg_wasm_out_cond(s, type, cond, arg1, arg2, false);
    if (t == WASM_I64) {
        tcg_wasm_out_op(s, OPC_I64_EXTEND_I32_U);
    }
    tcg_wasm_out_op(s, t == WASM_I32 ? OPC_I32_SUB : OPC_I64_SUB);
    tcg_wasm_out_set(s, ret, t);
}

static void tcg_wasm_out_movcond(TCGContext *s, TCGType type, TCGReg ret,
                                 TCGReg c1, TCGReg c2,
                                 TCGReg v1, TCGReg v2,
                                 TCGCond cond)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_get(s, v1, t);
    tcg_wasm_out_get(s, v2, t);
    tcg_wasm_out_cond(s, type, cond, c1, c2, true);
    tcg_wasm_out_op(s, OPC_SELECT);
    tcg_wasm_out_set(s, ret, t);
}

static void tcg_wasm_out_sextract(TCGContext *s, TCGType type, TCGReg dest,
                                  TCGReg arg, int len)
{
    WasmType t = wasm_type(type);

    if (len == 32) {
        tcg_wasm_out_get(s, arg, WASM_I32);
        if (t == WASM_I64) {
            tcg_wasm_out_op(s, OPC_I64_EXTEND_I32_S);
        }
    } else {
        tcg_debug_assert(len == 8 || len == 16);
        tcg_wasm_out_get(s, arg, t);
        tcg_wasm_out_op(s, t == WASM_I32 ?
                        (len == 8 ? OPC_I32_EXTEND8_S : OPC_I32_EXTEND16_S) :
                        (len == 8 ? OPC_I64_EXTEND8_S : OPC_I64_EXTEND16_S));
    }
    tcg_wasm_out_set(s, dest, t);
}

/* The low @len bits, up to 32: an i32 does for a value of 64 bits too. */
static void tcg_wasm_out_zext(TCGContext *s, TCGReg dest, TCGReg arg, int len)
{
    if (len == 32 && slots[arg].type == WASM_I32) {
        slots[dest] = slots[arg];
        return;
    }
    tcg_wasm_out_get(s, arg, WASM_I32);
    if (len < 32) {
        tcg_wasm_out_const(s, WASM_I32, (1u << len) - 1);
        tcg_wasm_out_op(s, OPC_I32_AND);
    }
    tcg_wasm_out_set(s, dest, WASM_I32);
}

static void tcg_wasm_out_ldst(TCGContext *s, WasmInsn opc, uint32_t offset)
{
    tcg_wasm_out_op(s, opc);
    tcg_wasm_out_leb128(s, 0); /* alignment */
    tcg_wasm_out_leb128(s, offset);
}

/* The address @base + @offset; returns the offset to give the load or store. */
static uint32_t tcg_wasm_out_addr(TCGContext *s, TCGReg base, intptr_t offset)
{
    if (slots[base].kind == SLOT_CONST) {
        uint32_t addr = slots[base].value + offset;

        /* JavaScriptCore checks the bounds of a large offset. */
        tcg_wasm_out_const(s, WASM_I32, addr < WASM_LOW_END ? 0 : addr);
        return addr < WASM_LOW_END ? addr : 0;
    }
    tcg_wasm_out_get(s, base, WASM_I32);
    if (offset < 0) { /* wasm's offsets are not */
        tcg_wasm_out_const(s, WASM_I32, offset);
        tcg_wasm_out_op(s, OPC_I32_ADD);
        offset = 0;
    }
    return offset;
}

static void tcg_wasm_out_ld(TCGContext *s, TCGType type,
                            WasmInsn opc32, WasmInsn opc64,
                            TCGReg val, TCGReg base, intptr_t offset)
{
    if (!body.len && base == TCG_AREG0 && s->exitreq_label &&
        offset == offsetof(CPUState, neg.icount_decr.u32) - (intptr_t)sizeof(CPUState) &&
        !(s->gen_tb->cflags & CF_USE_ICOUNT)) {
        check_left = true;
        slots[val] = (Slot){ SLOT_CONST, WASM_I32 };
        return;
    }
    offset = tcg_wasm_out_addr(s, base, offset);
    tcg_wasm_out_ldst(s, type == TCG_TYPE_I32 ? opc32 : opc64, offset);
    tcg_wasm_out_set(s, val, wasm_type(type));
}

/* Of a value's low 8, 16 or 32 bits, an i32 store, or all 64. */
static void tcg_wasm_out_st(TCGContext *s, WasmInsn opc,
                            TCGReg val, TCGReg base, intptr_t offset)
{
    if (base == TCG_REG_CALL_STACK && offset < TCG_STATIC_CALL_ARGS_SIZE) {
        tcg_debug_assert(offset % 8 == 0);
        slots[ARG_SLOT + offset / 8] = slots[val];
        return;
    }
    if (unlinked.on) {
        g_assert(base == TCG_AREG0 && opc == OPC_I32_STORE && !unlinked.has_pc &&
                 slots[val].kind == SLOT_CONST &&
                 (!tcg_wasm_pc_offset || tcg_wasm_pc_offset == offset));
        tcg_wasm_pc_offset = offset;
        unlinked.has_pc = true;
        unlinked.pc = slots[val].value;
        return;
    }
    offset = tcg_wasm_out_addr(s, base, offset);
    tcg_wasm_out_get(s, val, opc == OPC_I64_STORE ? WASM_I64 : WASM_I32);
    tcg_wasm_out_ldst(s, opc, offset);
}

static void tcg_wasm_out_movi(TCGContext *s, TCGType type,
                              TCGReg ret, int64_t arg)
{
    slots[ret] = (Slot){ SLOT_CONST, wasm_type(type), 0,
                         type == TCG_TYPE_I32 ? (int32_t)arg : arg };
}

static void tcg_wasm_out_neg(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_const(s, t, 0);
    tcg_wasm_out_get(s, arg, t);
    tcg_wasm_out_op(s, t == WASM_I32 ? OPC_I32_SUB : OPC_I64_SUB);
    tcg_wasm_out_set(s, ret, t);
}

static void tcg_wasm_out_ctpop64(TCGContext *s, TCGReg ret, TCGReg arg)
{
    tcg_wasm_out_get(s, arg, WASM_I64);
    tcg_wasm_out_op(s, OPC_I64_POPCNT);
    tcg_wasm_out_set(s, ret, WASM_I64);
}

/* Count zeros, or @arg2 if @arg1 is 0: wasm's own count is then the width. */
static void tcg_wasm_out_cz(TCGContext *s, TCGType type,
                            WasmInsn opc32, WasmInsn opc64,
                            TCGReg ret, TCGReg arg1, TCGReg arg2)
{
    WasmType t = wasm_type(type);

    tcg_wasm_out_get(s, arg1, t);
    tcg_wasm_out_op(s, t == WASM_I32 ? opc32 : opc64);
    if (!slot_is_const(arg2, t == WASM_I32 ? 32 : 64)) {
        tcg_wasm_out_get(s, arg2, t);
        tcg_wasm_out_get_cond(s, arg1, t);
        if (t == WASM_I64) {
            tcg_wasm_out_const(s, WASM_I64, 0);
            tcg_wasm_out_op(s, OPC_I64_NE);
        }
        tcg_wasm_out_op(s, OPC_SELECT);
    }
    tcg_wasm_out_set(s, ret, t);
}

typedef struct LabelInfo {
    int label;
    int segment;
    QSIMPLEQ_ENTRY(LabelInfo) entry;
} LabelInfo;

static __thread QSIMPLEQ_HEAD(, LabelInfo) label_info;

/*
 * A TB is a row of segments: a new one starts at each label. All are inside as
 * many nested blocks, of which each ends where a segment starts, so one runs
 * into the next and a branch forward is a br. If a branch goes back, those
 * blocks are in a loop, whose start enters any segment through a br_table.
 */
typedef struct Branch {
    int label;          /* or -1 for the loop */
    int pos;            /* of the depth to fill in */
    int segment, depth; /* where it is, in how many blocks of its own */
    QSIMPLEQ_ENTRY(Branch) entry;
} Branch;

static __thread QSIMPLEQ_HEAD(, Branch) branches;

typedef struct HintInfo {
    int pos;
    bool taken;
    QSIMPLEQ_ENTRY(HintInfo) entry;
} HintInfo;

static __thread QSIMPLEQ_HEAD(, HintInfo) hints;

static void init_blocks(void)
{
    QSIMPLEQ_INIT(&label_info);
    QSIMPLEQ_INIT(&branches);
    QSIMPLEQ_INIT(&hints);
    cur_segment = 0;
    segment_local = 0;
}

/* Whether the br_if or if that comes next is mostly taken. */
static void tcg_wasm_hint(bool taken)
{
    HintInfo *e = tcg_malloc(sizeof(*e));

    *e = (HintInfo){ .pos = body.len, .taken = taken };
    QSIMPLEQ_INSERT_TAIL(&hints, e, entry);
}

static void tcg_wasm_out_branch(TCGContext *s, WasmInsn opc, int depth, int label)
{
    Branch *e = tcg_malloc(sizeof(*e));

    tcg_wasm_out_op(s, opc);
    *e = (Branch){ .label = label, .pos = body.len,
                   .segment = cur_segment, .depth = depth };
    QSIMPLEQ_INSERT_TAIL(&branches, e, entry);
    for (int i = 0; i < WASM_INDEX_LEN; i++) {
        tcg_wasm_out8(s, 0);
    }
}

static int get_segment_of_label(int label)
{
    LabelInfo *e;
    QSIMPLEQ_FOREACH(e, &label_info, entry) {
        if (e->label == label) {
            return e->segment;
        }
    }
    return -1;
}

static void tcg_out_label_cb(TCGContext *s, TCGLabel *l)
{
    LabelInfo *e = tcg_malloc(sizeof(*e));

    if (check_left && l == s->exitreq_label) {
        tcg_wasm_out_op(s, OPC_UNREACHABLE); /* the last op may be a call that does not return */
        body_ended = true;
        return;
    }
    tcg_wasm_out_op(s, OPC_END);
    *e = (LabelInfo){ .label = l->id, .segment = ++cur_segment };
    QSIMPLEQ_INSERT_TAIL(&label_info, e, entry);
    init_slots();
}

static void tcg_wasm_out_br_to_label(TCGContext *s, TCGLabel *l, bool br_if)
{
    int segment = get_segment_of_label(l->id);

    if (segment < 0) {
        if (br_if && l == s->exitreq_label) {
            tcg_wasm_hint(false);
        }
        tcg_wasm_out_branch(s, br_if ? OPC_BR_IF : OPC_BR, 0, l->id);
        return;
    }
    if (br_if) {
        tcg_wasm_out_op_block(s, OPC_IF, WASM_VOID);
    }
    if (!segment_local) {
        segment_local = new_local(WASM_I32);
    }
    tcg_wasm_out_const(s, WASM_I32, segment);
    tcg_wasm_out_local(s, OPC_LOCAL_SET, segment_local);
    tcg_wasm_out_branch(s, OPC_BR, br_if, -1);
    if (br_if) {
        tcg_wasm_out_op(s, OPC_END);
    }
}

#define CTX_ADDR(f) (WASM_LOW_CTX + offsetof(struct WasmContext, f))

typedef struct HelperInfo {
    struct WasmHelper val;
    QSIMPLEQ_ENTRY(HelperInfo) entry;
} HelperInfo;

static __thread QSIMPLEQ_HEAD(, HelperInfo) helpers;

static void init_helpers(void)
{
    QSIMPLEQ_INIT(&helpers);
    QSIMPLEQ_INIT(&relocs);
}

/* Which of the TB's helpers @func is: a new one if it was not called before. */
static uint32_t helper_index(intptr_t func, const uint8_t *type, int type_len,
                             int access, uint32_t oi)
{
    uint32_t idx = 0;
    HelperInfo *e;

    QSIMPLEQ_FOREACH(e, &helpers, entry) {
        if (e->val.func == func && e->val.access == access && e->val.oi == oi) {
            return idx;
        }
        idx++;
    }
    e = tcg_malloc(sizeof(*e));
    e->val = (struct WasmHelper){ .func = func, .oi = oi, .access = access,
                                  .type_len = type_len };
    tcg_debug_assert(type_len <= sizeof(e->val.type));
    memcpy(e->val.type, type, type_len);
    QSIMPLEQ_INSERT_TAIL(&helpers, e, entry);
    return idx;
}

/* A call or branch whose index or depth is filled in once the TB joins a module (tcg/wasm64.c). */
static void tcg_wasm_out_call_reloc(TCGContext *s, WasmInsn opc, uint32_t helper)
{
    tcg_wasm_out_op(s, opc);
    add_reloc(helper);
    for (int i = 0; i < WASM_INDEX_LEN; i++) {
        tcg_wasm_out8(s, 0);
    }
}

/* The call before a goto_ptr was helper_lookup_tb_probe: the function's exit does both. */
static __thread bool probe_pending;

static void tcg_wasm_out_goto_ptr(TCGContext *s, TCGReg arg)
{
    struct WasmTBHeader *h = (struct WasmTBHeader *)s->code_buf;

    if (probe_pending) {
        tcg_debug_assert(arg == TCG_REG_R0);
        g_assert(slots[ARG_SLOT + 2].kind == SLOT_CONST &&
                 slots[ARG_SLOT + 3].kind == SLOT_CONST);
        probe_pending = false;
        h->probes = true;
        h->probe_cs_base = slots[ARG_SLOT + 2].value;
        h->probe_key = slots[ARG_SLOT + 3].value;
        tcg_wasm_out_get(s, ARG_SLOT + 1, WASM_I32);
        tcg_wasm_out_call_reloc(s, OPC_BR, WASM_TO_PROBE);
        return;
    }
    tcg_wasm_out_get(s, arg, WASM_I32);
    tcg_wasm_out_call_reloc(s, OPC_RETURN_CALL, WASM_GOTO);
}

static void tcg_wasm_out_goto_tb(TCGContext *s, int which)
{
    struct WasmLink *l = &((struct WasmTBHeader *)s->code_buf)->links[which];
    int to = spare_local(WASM_I32);

    l->slot = get_jmp_target_addr(s, which);
    l->pc = tcg_goto_tb_pc[which];
    tcg_wasm_out_const(s, WASM_I32, l->slot);
    tcg_wasm_out_ldst(s, OPC_I32_LOAD, 0);

    l->start = body.len;
    tcg_wasm_out_local(s, OPC_LOCAL_TEE, to);
    tcg_wasm_out_op(s, OPC_I32_CONST);
    l->addr_at = body.len;
    for (int i = 0; i < WASM_ADDRESS_LEN; i++) {
        tcg_wasm_out8(s, 0);
    }
    tcg_wasm_out_op(s, OPC_I32_EQ);
    tcg_wasm_out_op_block(s, OPC_IF, WASM_VOID);
    l->code_at = body.len;
    l->depth = 1 - cur_segment; /* and what tcg_out_tb_end adds */
    for (int i = 0; i < WASM_LINK_LEN; i++) {
        tcg_wasm_out_op(s, OPC_UNREACHABLE);
    }
    tcg_wasm_out_op(s, OPC_END);
    tcg_wasm_out_local(s, OPC_LOCAL_GET, to);
    l->end = body.len;

    unlinked.on = true;
    unlinked.has_pc = false;
}

static void tcg_wasm_out_exit_tb(TCGContext *s, uintptr_t arg)
{
    if (unlinked.on) {
        g_assert(unlinked.has_pc);
        unlinked.on = false;
        ((struct WasmTBHeader *)s->code_buf)->exits = true;
        tcg_wasm_out_const(s, WASM_I32, unlinked.pc);
        tcg_wasm_out_const(s, WASM_I32, arg);
        tcg_wasm_out_call_reloc(s, OPC_BR, WASM_TO_EXIT);
        return;
    }
    tcg_wasm_out_const(s, WASM_I64, arg);
    tcg_wasm_out_op(s, OPC_RETURN);
}

static void tcg_wasm_out_host_addr(TCGContext *s, TCGReg addr, int addend)
{
    tcg_wasm_out_get(s, addr, WASM_I32);
    tcg_wasm_out_local(s, OPC_LOCAL_GET, addend);
    tcg_wasm_out_op(s, OPC_I32_ADD);
}

/*
 * Leaves the addend of @addr's page in a flat table (include/exec/tlb-common.h),
 * or 0 for the slow path, on wasm's stack and in local @addend. The low @low
 * bits of @addr (2 at most) have to be 0 and, if @mask is not, @addr & @mask not
 * over @limit.
 */
static void tcg_wasm_out_tlb_lookup(TCGContext *s, int addr, int mmu_idx,
                                    bool is_ld, unsigned low, uint32_t mask,
                                    uint32_t limit, int addend)
{
    tcg_wasm_out_get(s, addr, WASM_I32);
    tcg_wasm_out_const(s, WASM_I32, 10);
    tcg_wasm_out_op(s, OPC_I32_ROTR);
    tcg_wasm_out_const(s, WASM_I32, (TLB_FLAT_PAGES - 1) << 2 |
                                    ((1u << low) - 1) << 22);
    tcg_wasm_out_op(s, OPC_I32_AND);
    /* Added, not an offset: JavaScriptCore checks the bounds of a large offset. */
    tcg_wasm_out_const(s, WASM_I32, tlb_flat_table(mmu_idx, !is_ld));
    tcg_wasm_out_op(s, OPC_I32_ADD);
    tcg_wasm_out_ldst(s, OPC_I32_LOAD, 0);
    if (mask) {
        tcg_wasm_out_const(s, WASM_I32, 0);
        tcg_wasm_out_get(s, addr, WASM_I32);
        tcg_wasm_out_const(s, WASM_I32, mask);
        tcg_wasm_out_op(s, OPC_I32_AND);
        tcg_wasm_out_const(s, WASM_I32, limit);
        tcg_wasm_out_op(s, OPC_I32_LE_U);
        tcg_wasm_out_op(s, OPC_SELECT);
    }
    tcg_wasm_out_local(s, OPC_LOCAL_TEE, addend);
}

/* The slow path of the access at @addr: the module's function for @helper. */
static void tcg_wasm_out_slow_path(TCGContext *s, int addr, int data,
                                   WasmType data_type, void *helper,
                                   const uint8_t *type, int type_len,
                                   int access, uint32_t oi)
{
    tcg_wasm_out_get(s, addr, WASM_I32);
    if (data >= 0) {
        tcg_wasm_out_get(s, data, data_type);
    }
    tcg_wasm_out_const(s, WASM_I32, (uintptr_t)s->code_ptr);
    tcg_wasm_out_call_reloc(s, OPC_CALL,
                            helper_index((intptr_t)helper, type, type_len,
                                         access, oi));
}

/* helper_ld_block, helper_st_block and helper_st_block_done, with their fast paths. */
static bool tcg_wasm_out_block_call(TCGContext *s, intptr_t func)
{
    static const uint8_t ld_type[] = {
        0x60, 3, WASM_I64, WASM_I32, WASM_I32, 1, WASM_I32
    }, done_type[] = {
        0x60, 4, WASM_I64, WASM_I32, WASM_I32, WASM_I32, 0
    };
    const int addr = ARG_SLOT + 1;
    uint32_t words = (uintptr_t)env_cpu(tcg_wasm_env())->neg.block_words;
    bool is_ld = func == (intptr_t)helper_ld_block;
    uint32_t desc;
    int addend;

    if (func == (intptr_t)helper_st_block_done) {
        desc = slots[ARG_SLOT + 3].value;
        tcg_wasm_out_get(s, ARG_SLOT + 2, WASM_I32);
        tcg_wasm_out_const(s, WASM_I32, words);
        tcg_wasm_out_op(s, OPC_I32_EQ);
        tcg_wasm_hint(false);
        tcg_wasm_out_op_block(s, OPC_IF, WASM_VOID);
        tcg_wasm_out_slow_path(s, addr, -1, 0, helper_st_block_done, done_type,
                               sizeof(done_type), WASM_ST_BLOCK, desc);
        tcg_wasm_out_op(s, OPC_END);
        forget_slots(ARG_SLOT);
        return true;
    }
    if (!is_ld && func != (intptr_t)helper_st_block) {
        return false;
    }
    desc = slots[ARG_SLOT + 2].value;
    addend = spare_local(WASM_I32);
    tcg_wasm_out_tlb_lookup(s, addr, get_mmuidx(desc & 0xffffff), is_ld, 2,
                            ~TARGET_PAGE_MASK,
                            TARGET_PAGE_SIZE - 4 * (desc >> 24), addend);
    tcg_wasm_hint(true);
    tcg_wasm_out_op_block(s, OPC_IF, WASM_I32);
    tcg_wasm_out_host_addr(s, addr, addend);
    tcg_wasm_out_op(s, OPC_ELSE);
    if (is_ld) {
        tcg_wasm_out_slow_path(s, addr, -1, 0, helper_ld_block, ld_type,
                               sizeof(ld_type), WASM_LD_BLOCK, desc);
    } else {
        tcg_wasm_out_const(s, WASM_I32, words);
    }
    tcg_wasm_out_op(s, OPC_END);
    forget_slots(ARG_SLOT);
    tcg_wasm_out_set(s, TCG_REG_R0, WASM_I32);
    return true;
}

/*
 * The guest's float helpers whose usual case one wasm instruction does: softfloat's
 * own fast path (can_use_fpu(), float32_gen2()), without its zeros. Usual is when the
 * helper would leave no trace but its result: the guest rounds to nearest and has the
 * inexact flag set already, no operand is denormal, and the result is normal, which
 * leaves out NaN, infinity, overflow, underflow and what flush-to-zero would do.
 */
typedef enum { FLOAT_BINOP, FLOAT_UNOP, FLOAT_FROM_INT, FLOAT_TO_INT, FLOAT_WIDEN, FLOAT_NARROW } FloatKind;
static const struct FloatFast {
    const char *name;
    FloatKind kind;
    bool is64;
    uint8_t opc;
} float_fast[] = {
    { "vfp_adds", FLOAT_BINOP, false, 0x92 }, { "vfp_addd", FLOAT_BINOP, true, 0xa0 },
    { "vfp_subs", FLOAT_BINOP, false, 0x93 }, { "vfp_subd", FLOAT_BINOP, true, 0xa1 },
    { "vfp_muls", FLOAT_BINOP, false, 0x94 }, { "vfp_muld", FLOAT_BINOP, true, 0xa2 },
    { "vfp_divs", FLOAT_BINOP, false, 0x95 }, { "vfp_divd", FLOAT_BINOP, true, 0xa3 },
    { "vfp_sqrts", FLOAT_UNOP, false, 0x91 }, { "vfp_sqrtd", FLOAT_UNOP, true, 0x9f },
    { "vfp_sitos", FLOAT_FROM_INT, false, 0xb2 }, { "vfp_uitos", FLOAT_FROM_INT, false, 0xb3 },
    { "vfp_tosizs", FLOAT_TO_INT, false, 0xa8 }, { "vfp_tosizd", FLOAT_TO_INT, true, 0xaa },
    { "vfp_fcvtds", FLOAT_WIDEN, false, 0xbb }, { "vfp_fcvtsd", FLOAT_NARROW, true, 0xb6 },
};

static void tcg_wasm_out_float(TCGContext *s, int slot, bool is64)
{
    tcg_wasm_out_get(s, slot, is64 ? WASM_I64 : WASM_I32);
    tcg_wasm_out_op(s, is64 ? 0xbf : 0xbe);     /* f64.reinterpret_i64, f32.reinterpret_i32 */
}

/* (x << 1) - @less, compared with @with: x without its sign. */
static void tcg_wasm_out_magnitude(TCGContext *s, int slot, int local, bool is64,
                                   uint64_t less, WasmInsn opc32, WasmInsn opc64,
                                   uint64_t with)
{
    WasmType t = is64 ? WASM_I64 : WASM_I32;

    if (local) {
        tcg_wasm_out_local(s, OPC_LOCAL_GET, local);
    } else {
        tcg_wasm_out_get(s, slot, t);
    }
    tcg_wasm_out_const(s, t, 1);
    tcg_wasm_out_op(s, is64 ? OPC_I64_SHL : OPC_I32_SHL);
    if (less) {
        tcg_wasm_out_const(s, t, less);
        tcg_wasm_out_op(s, is64 ? OPC_I64_SUB : OPC_I32_SUB);
    }
    tcg_wasm_out_const(s, t, with);
    tcg_wasm_out_op(s, is64 ? opc64 : opc32);
}

/*
 * Leaves the code in the else branch of an if, for the call, whose then branch is
 * the usual case; the caller ends it. False for a helper that is not one of these.
 * An integer is always exact as a double: tcg_wasm_out_call() knows that one.
 */
static bool tcg_wasm_out_float_fast(TCGContext *s, const TCGHelperInfo *info)
{
    const struct FloatFast *f = NULL;
    /* Twice the smallest normal number, and twice infinity. */
    uint64_t min2, inf2;
    int nargs, result = 0;
    bool to64;

    for (int i = 0; info->name && !strncmp(info->name, "vfp_", 4) && i < ARRAY_SIZE(float_fast); i++) {
        if (!strcmp(info->name, float_fast[i].name)) {
            f = &float_fast[i];
        }
    }
    if (!f) {
        return false;
    }
    nargs = f->kind == FLOAT_BINOP ? 2 : 1;
    min2 = f->is64 ? 1ull << 53 : 1u << 24;
    inf2 = f->is64 ? 0xffeull << 52 : 0xff000000u;
    to64 = f->kind == FLOAT_WIDEN || (f->is64 && f->kind != FLOAT_NARROW && f->kind != FLOAT_TO_INT);

    if (f->kind == FLOAT_WIDEN) {               /* exact: no flag, no rounding */
        tcg_wasm_out_magnitude(s, ARG_SLOT, 0, false, 0, OPC_I32_LT_U, OPC_I64_LT_U, inf2);
    } else {
        /* float_status: the flags in two bytes, then the rounding mode in one */
        QEMU_BUILD_BUG_ON(offsetof(float_status, float_exception_flags) != 0 ||
                          offsetof(float_status, float_rounding_mode) != 2 ||
                          sizeof(FloatRoundMode) != 1 || float_round_nearest_even != 0);
        tcg_wasm_out_get(s, ARG_SLOT + nargs, WASM_I32);
        tcg_wasm_out_ldst(s, OPC_I32_LOAD, 0);
        tcg_wasm_out_const(s, WASM_I32, 0xff0000 | float_flag_inexact);
        tcg_wasm_out_op(s, OPC_I32_AND);
        tcg_wasm_out_const(s, WASM_I32, float_flag_inexact);
        tcg_wasm_out_op(s, OPC_I32_EQ);
    }
    if (f->kind != FLOAT_FROM_INT && f->kind != FLOAT_NARROW) { /* a denormal double is no normal float */
        for (int i = 0; i < nargs; i++) {
            tcg_wasm_out_magnitude(s, ARG_SLOT + i, 0, f->is64, 1,
                                   OPC_I32_GE_U, OPC_I64_GE_U, min2 - 1);
            tcg_wasm_out_op(s, OPC_I32_AND);
        }
    }
    if (f->kind == FLOAT_TO_INT) {              /* less than 2^31 */
        tcg_wasm_out_magnitude(s, ARG_SLOT, 0, f->is64, 0, OPC_I32_LT_U, OPC_I64_LT_U,
                               f->is64 ? 0x41eull << 53 : 0x9eull << 24);
        tcg_wasm_out_op(s, OPC_I32_AND);
    }
    if (f->kind == FLOAT_BINOP || f->kind == FLOAT_UNOP || f->kind == FLOAT_NARROW) {
        if (!to64) {
            min2 = 1u << 24;
            inf2 = 0xff000000u;
        }
        result = spare_local(to64 ? WASM_I64 : WASM_I32);
        tcg_wasm_out_float(s, ARG_SLOT, f->is64);
        if (nargs == 2) {
            tcg_wasm_out_float(s, ARG_SLOT + 1, f->is64);
        }
        tcg_wasm_out_op(s, f->opc);
        tcg_wasm_out_op(s, to64 ? 0xbd : 0xbc); /* i64.reinterpret_f64, i32.reinterpret_f32 */
        tcg_wasm_out_local(s, OPC_LOCAL_SET, result);
        tcg_wasm_out_magnitude(s, 0, result, to64, min2 + 1,
                               OPC_I32_LT_U, OPC_I64_LT_U, inf2 - min2 - 1);
        tcg_wasm_out_op(s, OPC_I32_AND);
    }

    tcg_wasm_hint(true);
    tcg_wasm_out_op_block(s, OPC_IF, to64 ? WASM_I64 : WASM_I32);
    if (result) {
        tcg_wasm_out_local(s, OPC_LOCAL_GET, result);
    } else if (f->kind == FLOAT_FROM_INT) {
        tcg_wasm_out_get(s, ARG_SLOT, WASM_I32);
        tcg_wasm_out_op(s, f->opc);
        tcg_wasm_out_op(s, to64 ? 0xbd : 0xbc);
    } else {
        tcg_wasm_out_float(s, ARG_SLOT, f->is64);
        tcg_wasm_out_op(s, f->opc);
        if (f->kind == FLOAT_WIDEN) {
            tcg_wasm_out_op(s, 0xbd);
        }
    }
    tcg_wasm_out_op(s, OPC_ELSE);
    return true;
}

/* A helper's type for a typecode: an i128 goes by address. */
static WasmType wasm_type_of_typecode(int code)
{
    return code == dh_typecode_i32 || code == dh_typecode_s32 ? WASM_I32
                                                              : WASM_I64;
}

static void tcg_wasm_out_call(TCGContext *s, intptr_t func,
                              const TCGHelperInfo *info)
{
    int rettype = info->typemask & 7;
    bool ret_i128 = rettype == dh_typecode_i128;
    uint8_t type[sizeof(((struct WasmHelper *)0)->type)] = { 0x60 };
    int nargs = 0, len = 2, slot = ARG_SLOT;
    uint32_t helper;
    bool fast;

    if (func == (intptr_t)helper_lookup_tb_probe) {
        /* Its fast path is a function of the module's own, that calls this on a miss. */
        static const uint8_t lookup_type[] = { 0x60, 1, WASM_I64, 1, WASM_I64 };

        probe_pending = true;
        helper_index((intptr_t)helper_lookup_tb_ptr, lookup_type,
                     sizeof(lookup_type), WASM_NO_ACCESS, 0);
        return;
    }
    if (tcg_wasm_out_block_call(s, func)) {
        return;
    }

    if (info->name && (!strcmp(info->name, "vfp_sitod") || !strcmp(info->name, "vfp_uitod"))) {
        tcg_wasm_out_get(s, ARG_SLOT, WASM_I32);
        tcg_wasm_out_op(s, info->name[4] == 's' ? 0xb7 : 0xb8); /* f64.convert_i32_s, _u */
        tcg_wasm_out_op(s, 0xbd);                               /* i64.reinterpret_f64 */
        forget_slots(ARG_SLOT);
        tcg_wasm_out_set(s, TCG_REG_R0, WASM_I64);
        return;
    }
    fast = tcg_wasm_out_float_fast(s, info);
    if (ret_i128) {
        type[len++] = WASM_I64;
        nargs++;
        tcg_wasm_out_const(s, WASM_I64, CTX_ADDR(buf128));
    }
    for (unsigned m = info->typemask >> 3; m; m >>= 3) {
        WasmType t = wasm_type_of_typecode(m & 7);

        tcg_debug_assert((m & 7) != dh_typecode_void);
        if ((m & 7) == dh_typecode_i128) {
            uint32_t at = WASM_LOW_STACK + (slot - ARG_SLOT) * 8;

            for (int i = 0; i < 2; i++) {
                tcg_wasm_out_const(s, WASM_I32, 0);
                tcg_wasm_out_get(s, slot++, WASM_I64);
                tcg_wasm_out_ldst(s, OPC_I64_STORE, at + 8 * i);
            }
            tcg_wasm_out_const(s, WASM_I64, at);
        } else {
            tcg_wasm_out_get(s, slot++, t);
        }
        type[len++] = t;
        nargs++;
    }
    type[1] = nargs;
    if (rettype != dh_typecode_void && !ret_i128) {
        type[len++] = 1;
        type[len++] = wasm_type_of_typecode(rettype);
    } else {
        type[len++] = 0;
    }
    helper = helper_index(func, type, len, WASM_NO_ACCESS, 0);

    if (!(info->flags & TCG_CALL_NO_READ_GLOBALS)) { /* it may raise an exception */
        tcg_wasm_out_const(s, WASM_I32, 0);
        tcg_wasm_out_const(s, WASM_I32, (uintptr_t)s->code_ptr);
        tcg_wasm_out_ldst(s, OPC_I32_STORE, CTX_ADDR(ra));
    }
    tcg_wasm_out_call_reloc(s, OPC_CALL, helper);
    if (fast) {
        tcg_wasm_out_op(s, OPC_END);
    }
    forget_slots(ARG_SLOT);

    if (ret_i128) {
        for (int i = 0; i < 2; i++) {
            tcg_wasm_out_const(s, WASM_I32, 0);
            tcg_wasm_out_ldst(s, OPC_I64_LOAD, CTX_ADDR(buf128) + 8 * i);
            tcg_wasm_out_set(s, TCG_REG_R0 + i, WASM_I64);
        }
    } else if (rettype != dh_typecode_void) {
        tcg_wasm_out_set(s, TCG_REG_R0, wasm_type_of_typecode(rettype));
    }
}

#define MIN_TLB_MASK_TABLE_OFS INT_MIN

/* The lookup for an access of @oi. */
static void tcg_wasm_out_access_lookup(TCGContext *s, TCGReg addr, MemOpIdx oi,
                                       bool is_ld, int addend)
{
    MemOp opc = get_memop(oi);
    unsigned a_bits = atom_and_align_for_opc(s, opc, MO_ATOM_IFALIGN,
                                             false).align;
    unsigned s_bits = opc & MO_SIZE;
    /*
     * An access is on one page if it is aligned to its size. One that is not
     * goes the slow way, but for 8 bytes at a multiple of 4.
     */
    unsigned low = MIN(MAX(a_bits, s_bits), 2);

    tcg_debug_assert(s_bits <= 3 && a_bits <= 3);
    tcg_wasm_out_tlb_lookup(s, addr, get_mmuidx(oi), is_ld, low,
                            a_bits == 3 ? 7 : s_bits == 3 ? ~TARGET_PAGE_MASK : 0,
                            a_bits == 3 ? 0 : TARGET_PAGE_SIZE - 8, addend);
}

static void tcg_wasm_out_qemu_ld(TCGContext *s, TCGType type, TCGReg data,
                                 TCGReg addr, MemOpIdx oi)
{
    static const struct {
        void *helper;
        WasmInsn i32, i64;
    } ops[] = {
        [MO_UB] = { helper_ldub_mmu, OPC_I32_LOAD8_U, OPC_I64_LOAD8_U },
        [MO_SB] = { helper_ldsb_mmu, OPC_I32_LOAD8_S, OPC_I64_LOAD8_S },
        [MO_UW] = { helper_lduw_mmu, OPC_I32_LOAD16_U, OPC_I64_LOAD16_U },
        [MO_SW] = { helper_ldsw_mmu, OPC_I32_LOAD16_S, OPC_I64_LOAD16_S },
        [MO_UL] = { helper_ldul_mmu, OPC_I32_LOAD, OPC_I64_LOAD32_U },
        [MO_SL] = { helper_ldsl_mmu, OPC_I32_LOAD, OPC_I64_LOAD32_S },
        [MO_UQ] = { helper_ldq_mmu, 0, OPC_I64_LOAD },
    };
    static const uint8_t ftype[] = {
        0x60, 4, WASM_I64, WASM_I64, WASM_I32, WASM_I64, 1, WASM_I64
    };
    int op = get_memop(oi) & MO_SSIZE;
    WasmType t = wasm_type(type);
    int addend = spare_local(WASM_I32);

    tcg_wasm_out_access_lookup(s, addr, oi, true, addend);
    tcg_wasm_hint(true);
    tcg_wasm_out_op_block(s, OPC_IF, t);
    tcg_wasm_out_host_addr(s, addr, addend);
    tcg_wasm_out_ldst(s, t == WASM_I32 ? ops[op].i32 : ops[op].i64, 0);
    tcg_wasm_out_op(s, OPC_ELSE);
    tcg_wasm_out_slow_path(s, addr, -1, 0, ops[op].helper, ftype, sizeof(ftype),
                           t == WASM_I32 ? WASM_LD_I32 : WASM_LD_I64, oi);
    tcg_wasm_out_op(s, OPC_END);
    tcg_wasm_out_set(s, data, t);
}

static void tcg_wasm_out_qemu_st(TCGContext *s, TCGReg data, TCGReg addr,
                                 MemOpIdx oi)
{
    static const struct {
        void *helper;
        WasmInsn insn;
    } ops[] = {
        [MO_8] = { helper_stb_mmu, OPC_I32_STORE8 },
        [MO_16] = { helper_stw_mmu, OPC_I32_STORE16 },
        [MO_32] = { helper_stl_mmu, OPC_I32_STORE },
        [MO_64] = { helper_stq_mmu, OPC_I64_STORE },
    };
    int op = get_memop(oi) & MO_SIZE;
    WasmType t = op == MO_64 ? WASM_I64 : WASM_I32;
    const uint8_t ftype[] = {
        0x60, 5, WASM_I64, WASM_I64, t, WASM_I32, WASM_I64, 0
    };
    int addend = spare_local(WASM_I32);

    tcg_wasm_out_access_lookup(s, addr, oi, false, addend);
    tcg_wasm_hint(true);
    tcg_wasm_out_op_block(s, OPC_IF, WASM_VOID);
    tcg_wasm_out_host_addr(s, addr, addend);
    tcg_wasm_out_get(s, data, t);
    tcg_wasm_out_ldst(s, ops[op].insn, 0);
    tcg_wasm_out_op(s, OPC_ELSE);
    tcg_wasm_out_slow_path(s, addr, data, t, ops[op].helper, ftype, sizeof(ftype),
                           t == WASM_I32 ? WASM_ST_I32 : WASM_ST_I64, oi);
    tcg_wasm_out_op(s, OPC_END);
}

static void tcg_out_op_l(TCGContext *s, TCGOpcode op, TCGLabel *l0)
{
    tcg_insn_unit_tci insn = 0;

    tcg_out_reloc(s, s->code_ptr, 20, l0, 0);
    insn = deposit32(insn, 0, 8, op);
    tcg_out32(s, insn);
}

static void tcg_out_op_p(TCGContext *s, TCGOpcode op, void *p0)
{
    tcg_insn_unit_tci insn = 0;
    intptr_t diff;

    /* Special case for exit_tb: map null -> 0. */
    if (p0 == NULL) {
        diff = 0;
    } else {
        diff = p0 - (void *)(s->code_ptr + 4);
        tcg_debug_assert(diff != 0);
        if (diff != sextract32(diff, 0, 20)) {
            tcg_raise_tb_overflow(s);
        }
    }
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 12, 20, diff);
    tcg_out32(s, insn);
}

static void tcg_out_op_r(TCGContext *s, TCGOpcode op, TCGReg r0)
{
    tcg_insn_unit_tci insn = 0;

    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    tcg_out32(s, insn);
}

static void tcg_out_op_v(TCGContext *s, TCGOpcode op)
{
    tcg_out32(s, (uint8_t)op);
}

static void tcg_out_op_ri(TCGContext *s, TCGOpcode op, TCGReg r0, int32_t i1)
{
    tcg_insn_unit_tci insn = 0;

    tcg_debug_assert(i1 == sextract32(i1, 0, 20));
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 20, i1);
    tcg_out32(s, insn);
}

static void tcg_out_op_rl(TCGContext *s, TCGOpcode op, TCGReg r0, TCGLabel *l1)
{
    tcg_insn_unit_tci insn = 0;

    tcg_out_reloc(s, s->code_ptr, 20, l1, 0);
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    tcg_out32(s, insn);
}

static void tcg_out_op_rr(TCGContext *s, TCGOpcode op, TCGReg r0, TCGReg r1)
{
    tcg_insn_unit_tci insn = 0;

    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrm(TCGContext *s, TCGOpcode op,
                           TCGReg r0, TCGReg r1, TCGArg m2)
{
    tcg_insn_unit_tci insn = 0;

    tcg_debug_assert(m2 == extract32(m2, 0, 16));
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 16, m2);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrr(TCGContext *s, TCGOpcode op,
                           TCGReg r0, TCGReg r1, TCGReg r2)
{
    tcg_insn_unit_tci insn = 0;

    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 4, r2);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrs(TCGContext *s, TCGOpcode op,
                           TCGReg r0, TCGReg r1, intptr_t i2)
{
    tcg_insn_unit_tci insn = 0;

    tcg_debug_assert(i2 == sextract32(i2, 0, 16));
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 16, i2);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrbb(TCGContext *s, TCGOpcode op, TCGReg r0,
                            TCGReg r1, uint8_t b2, uint8_t b3)
{
    tcg_insn_unit_tci insn = 0;

    tcg_debug_assert(b2 == extract32(b2, 0, 6));
    tcg_debug_assert(b3 == extract32(b3, 0, 6));
    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 6, b2);
    insn = deposit32(insn, 22, 6, b3);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrrc(TCGContext *s, TCGOpcode op,
                            TCGReg r0, TCGReg r1, TCGReg r2, TCGCond c3)
{
    tcg_insn_unit_tci insn = 0;

    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 4, r2);
    insn = deposit32(insn, 20, 4, c3);
    tcg_out32(s, insn);
}

static void tcg_out_op_rrrrrc(TCGContext *s, TCGOpcode op,
                              TCGReg r0, TCGReg r1, TCGReg r2,
                              TCGReg r3, TCGReg r4, TCGCond c5)
{
    tcg_insn_unit_tci insn = 0;

    insn = deposit32(insn, 0, 8, op);
    insn = deposit32(insn, 8, 4, r0);
    insn = deposit32(insn, 12, 4, r1);
    insn = deposit32(insn, 16, 4, r2);
    insn = deposit32(insn, 20, 4, r3);
    insn = deposit32(insn, 24, 4, r4);
    insn = deposit32(insn, 28, 4, c5);
    tcg_out32(s, insn);
}

static void tgen_and(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_and, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_AND, OPC_I64_AND, a0, a1, a2);
}

static const TCGOutOpBinary outop_and = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_and,
};

static void tgen_or(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_or, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_OR, OPC_I64_OR, a0, a1, a2);
}

static const TCGOutOpBinary outop_or = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_or,
};

static void tgen_xor(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_xor, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_XOR, OPC_I64_XOR, a0, a1, a2);
}

static const TCGOutOpBinary outop_xor = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_xor,
};

static void tgen_add(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_add, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_ADD, OPC_I64_ADD, a0, a1, a2);
}

static const TCGOutOpBinary outop_add = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_add,
};

static void tgen_sub(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_sub, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_SUB, OPC_I64_SUB, a0, a1, a2);
}

static const TCGOutOpSubtract outop_sub = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_sub,
};

static void tgen_mul(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_mul, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_MUL, OPC_I64_MUL, a0, a1, a2);
}

static const TCGOutOpBinary outop_mul = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_mul,
};

static void tcg_out_sextract(TCGContext *s, TCGType type, TCGReg rd,
                             TCGReg rs, unsigned pos, unsigned len)
{
    tcg_debug_assert(pos == 0);
    tcg_out_op_rrbb(s, INDEX_op_sextract, rd, rs, pos, len);
    tcg_wasm_out_sextract(s, type, rd, rs, len);
}

static const TCGOutOpExtract outop_sextract = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tcg_out_sextract,
};

static void tgen_shl(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    tcg_out_op_rrr(s, INDEX_op_shl, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_SHL, OPC_I64_SHL, a0, a1, a2);
}

static const TCGOutOpBinary outop_shl = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_shl,
};

static void tgen_shr(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGReg orig_a1 = a1;
    if (type < TCG_TYPE_REG) {
        tcg_out_op_rrbb(s, INDEX_op_extract, TCG_REG_TMP, a1, 0, 32);
        a1 = TCG_REG_TMP;
    }
    tcg_out_op_rrr(s, INDEX_op_shr, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_SHR_U, OPC_I64_SHR_U,
                            a0, orig_a1, a2);
}

static const TCGOutOpBinary outop_shr = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_shr,
};

static void tgen_sar(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGReg orig_a1 = a1;
    if (type < TCG_TYPE_REG) {
        tcg_out_op_rrbb(s, INDEX_op_sextract, TCG_REG_TMP, a1, 0, 32);
        a1 = TCG_REG_TMP;
    }
    tcg_out_op_rrr(s, INDEX_op_sar, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_SHR_S, OPC_I64_SHR_S,
                            a0, orig_a1, a2);
}

static const TCGOutOpBinary outop_sar = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_sar,
};

static void tgen_setcond_tci(TCGContext *s, TCGType type, TCGCond cond,
                             TCGReg dest, TCGReg arg1, TCGReg arg2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_setcond32
                     : INDEX_op_setcond);
    tcg_out_op_rrrc(s, opc, dest, arg1, arg2, cond);
}

static void tgen_setcond(TCGContext *s, TCGType type, TCGCond cond,
                         TCGReg dest, TCGReg arg1, TCGReg arg2)
{
    tgen_setcond_tci(s, type, cond, dest, arg1, arg2);
    tcg_wasm_out_setcond(s, type, dest, arg1, arg2, cond);
}

static const TCGOutOpSetcond outop_setcond = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_setcond,
};

static void tgen_negsetcond(TCGContext *s, TCGType type, TCGCond cond,
                            TCGReg dest, TCGReg arg1, TCGReg arg2)
{
    tgen_setcond_tci(s, type, cond, dest, arg1, arg2);
    tcg_out_op_rr(s, INDEX_op_neg, dest, dest);
    tcg_wasm_out_negsetcond(s, type, dest, arg1, arg2, cond);
}

static const TCGOutOpSetcond outop_negsetcond = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_negsetcond,
};

static void tgen_movcond(TCGContext *s, TCGType type, TCGCond cond,
                         TCGReg ret, TCGReg c1, TCGArg c2, bool const_c2,
                         TCGArg vt, bool const_vt, TCGArg vf, bool consf_vf)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_movcond32
                     : INDEX_op_movcond);
    tcg_out_op_rrrrrc(s, opc, ret, c1, c2, vt, vf, cond);
    tcg_wasm_out_movcond(s, type, ret, c1, c2, vt, vf, cond);
}

static const TCGOutOpMovcond outop_movcond = {
    .base.static_constraint = C_O1_I4(r, r, r, r, r),
    .out = tgen_movcond,
};

static void tcg_tci_out_movi(TCGContext *s, TCGType type,
                             TCGReg ret, tcg_target_long arg)
{
    switch (type) {
    case TCG_TYPE_I32:
        arg = (int32_t)arg;
        /* fall through */
    case TCG_TYPE_I64:
        break;
    default:
        g_assert_not_reached();
    }

    if (arg == sextract32(arg, 0, 20)) {
        tcg_out_op_ri(s, INDEX_op_tci_movi, ret, arg);
    } else {
        tcg_insn_unit_tci insn = 0;

        new_pool_label(s, arg, 20, s->code_ptr, 0);
        insn = deposit32(insn, 0, 8, INDEX_op_tci_movl);
        insn = deposit32(insn, 8, 4, ret);
        tcg_out32(s, insn);
    }
}

static bool tcg_out_mov(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg)
{
    tcg_out_op_rr(s, INDEX_op_mov, ret, arg);
    slots[ret] = slots[arg];
    return true;
}

static void tcg_out_movi(TCGContext *s, TCGType type,
                         TCGReg ret, tcg_target_long arg)
{
    tcg_tci_out_movi(s, type, ret, arg);
    tcg_wasm_out_movi(s, type, ret, arg);
}

static void stack_bounds_check(TCGReg base, intptr_t offset)
{
    if (base == TCG_REG_CALL_STACK) {
        tcg_debug_assert(offset >= 0);
        tcg_debug_assert(offset < (TCG_STATIC_CALL_ARGS_SIZE +
                                   TCG_STATIC_FRAME_SIZE));
    }
}

static void tcg_out_ldst(TCGContext *s, TCGOpcode op, TCGReg val,
                         TCGReg base, intptr_t offset)
{
    stack_bounds_check(base, offset);
    if (offset != sextract32(offset, 0, 16)) {
        tcg_tci_out_movi(s, TCG_TYPE_PTR, TCG_REG_TMP, offset);
        tcg_out_op_rrr(s, INDEX_op_add, TCG_REG_TMP, TCG_REG_TMP, base);
        base = TCG_REG_TMP;
        offset = 0;
    }
    tcg_out_op_rrs(s, op, val, base, offset);
}

static void tcg_out_ld(TCGContext *s, TCGType type, TCGReg val, TCGReg base,
                       intptr_t offset)
{
    tcg_out_ldst(s, type == TCG_TYPE_I32 ? INDEX_op_ld32u : INDEX_op_ld,
                 val, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD, OPC_I64_LOAD, val, base, offset);
}

static void tgen_ld8u(TCGContext *s, TCGType type, TCGReg dest,
                      TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld8u, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD8_U, OPC_I64_LOAD8_U, dest, base, offset);
}

static const TCGOutOpLoad outop_ld8u = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld8u,
};

static void tgen_ld8s(TCGContext *s, TCGType type, TCGReg dest,
                      TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld8s, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD8_S, OPC_I64_LOAD8_S, dest, base, offset);
}

static const TCGOutOpLoad outop_ld8s = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld8s,
};

static void tgen_ld16u(TCGContext *s, TCGType type, TCGReg dest,
                       TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld16u, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD16_U, OPC_I64_LOAD16_U, dest, base, offset);
}

static const TCGOutOpLoad outop_ld16u = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld16u,
};

static void tgen_ld16s(TCGContext *s, TCGType type, TCGReg dest,
                       TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld16s, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD16_S, OPC_I64_LOAD16_S, dest, base, offset);
}

static const TCGOutOpLoad outop_ld16s = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld16s,
};

static void tgen_ld32u(TCGContext *s, TCGType type, TCGReg dest,
                       TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld32u, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD, OPC_I64_LOAD32_U, dest, base, offset);
}

static const TCGOutOpLoad outop_ld32u = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld32u,
};

static void tgen_ld32s(TCGContext *s, TCGType type, TCGReg dest,
                       TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_ld32s, dest, base, offset);
    tcg_wasm_out_ld(s, type, OPC_I32_LOAD, OPC_I64_LOAD32_S, dest, base, offset);
}

static const TCGOutOpLoad outop_ld32s = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_ld32s,
};

static void tgen_st8(TCGContext *s, TCGType type, TCGReg data,
                     TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_st8, data, base, offset);
    tcg_wasm_out_st(s, OPC_I32_STORE8, data, base, offset);
}

static const TCGOutOpStore outop_st8 = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tgen_st8,
};

static void tgen_st16(TCGContext *s, TCGType type, TCGReg data,
                      TCGReg base, ptrdiff_t offset)
{
    tcg_out_ldst(s, INDEX_op_st16, data, base, offset);
    tcg_wasm_out_st(s, OPC_I32_STORE16, data, base, offset);
}

static const TCGOutOpStore outop_st16 = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tgen_st16,
};

static void tcg_out_st(TCGContext *s, TCGType type, TCGReg val, TCGReg base,
                       intptr_t offset)
{
    tcg_out_ldst(s, type == TCG_TYPE_I32 ? INDEX_op_st32 : INDEX_op_st,
                 val, base, offset);
    tcg_wasm_out_st(s, type == TCG_TYPE_I32 ? OPC_I32_STORE : OPC_I64_STORE,
                    val, base, offset);
}

static const TCGOutOpStore outop_st = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_r = tcg_out_st,
};

static inline bool tcg_out_sti(TCGContext *s, TCGType type, TCGArg val,
                               TCGReg base, intptr_t ofs)
{
    return false;
}

static void tcg_out_ext8s(TCGContext *s, TCGType type, TCGReg rd, TCGReg rs)
{
    tcg_out_sextract(s, type, rd, rs, 0, 8);
}

static void tcg_out_ext8u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_op_rrbb(s, INDEX_op_extract, rd, rs, 0, 8);
    tcg_wasm_out_zext(s, rd, rs, 8);
}

static void tcg_out_ext16s(TCGContext *s, TCGType type, TCGReg rd, TCGReg rs)
{
    tcg_out_sextract(s, type, rd, rs, 0, 16);
}

static void tcg_out_ext16u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_op_rrbb(s, INDEX_op_extract, rd, rs, 0, 16);
    tcg_wasm_out_zext(s, rd, rs, 16);
}

static void tcg_out_ext32s(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_sextract(s, TCG_TYPE_I64, rd, rs, 0, 32);
}

static void tcg_out_ext32u(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_op_rrbb(s, INDEX_op_extract, rd, rs, 0, 32);
    tcg_wasm_out_zext(s, rd, rs, 32);
}

static void tcg_out_exts_i32_i64(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_ext32s(s, rd, rs);
}

static void tcg_out_extu_i32_i64(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_ext32u(s, rd, rs);
}

static void tcg_out_extrl_i64_i32(TCGContext *s, TCGReg rd, TCGReg rs)
{
    tcg_out_op_rr(s, INDEX_op_mov, rd, rs);
    tcg_wasm_out_zext(s, rd, rs, 32);
}

static void tgen_extrh_i64_i32(TCGContext *s, TCGType t, TCGReg a0, TCGReg a1)
{
    tcg_out_op_rrbb(s, INDEX_op_extract, a0, a1, 32, 32);
    tcg_wasm_out_get(s, a1, WASM_I64);
    tcg_wasm_out_const(s, WASM_I64, 32);
    tcg_wasm_out_op(s, OPC_I64_SHR_U);
    tcg_wasm_out_op(s, OPC_I32_WRAP_I64);
    tcg_wasm_out_set(s, a0, WASM_I32);
}

static const TCGOutOpUnary outop_extrh_i64_i32 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_extrh_i64_i32,
};

static void tgen_divs(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_divs32
                     : INDEX_op_divs);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_DIV_S, OPC_I64_DIV_S, a0, a1, a2);
}

static const TCGOutOpBinary outop_divs = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_divs,
};

static void tgen_divu(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_divu32
                     : INDEX_op_divu);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_DIV_U, OPC_I64_DIV_U, a0, a1, a2);
}

static const TCGOutOpBinary outop_divu = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_divu,
};

static void tgen_rems(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_rems32
                     : INDEX_op_rems);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_REM_S, OPC_I64_REM_S, a0, a1, a2);
}

static const TCGOutOpBinary outop_rems = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_rems,
};

static void tgen_remu(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_remu32
                     : INDEX_op_remu);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_REM_U, OPC_I64_REM_U, a0, a1, a2);
}

static const TCGOutOpBinary outop_remu = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_remu,
};

static void tgen_neg(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    tcg_out_op_rr(s, INDEX_op_neg, a0, a1);
    tcg_wasm_out_neg(s, type, a0, a1);
}

static const TCGOutOpUnary outop_neg = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_neg,
};

static void tgen_ctpop(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1)
{
    tcg_out_op_rr(s, INDEX_op_ctpop, a0, a1);
    tcg_wasm_out_ctpop64(s, a0, a1);
}

static TCGConstraintSetIndex cset_ctpop(TCGType type, unsigned flags)
{
    return type == TCG_TYPE_REG ? C_O1_I1(r, r) : C_NotImplemented;
}

static const TCGOutOpUnary outop_ctpop = {
    .base.static_constraint = C_Dynamic,
    .base.dynamic_constraint = cset_ctpop,
    .out_rr = tgen_ctpop,
};

static void tgen_rotl(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_rotl32
                     : INDEX_op_rotl);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_ROTL, OPC_I64_ROTL, a0, a1, a2);
}

static const TCGOutOpBinary outop_rotl = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_rotl,
};

static void tgen_rotr(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_rotr32
                     : INDEX_op_rotr);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_o1_i2(s, type, OPC_I32_ROTR, OPC_I64_ROTR, a0, a1, a2);
}

static const TCGOutOpBinary outop_rotr = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_rotr,
};

static void tgen_clz(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_clz32
                     : INDEX_op_clz);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_cz(s, type, OPC_I32_CLZ, OPC_I64_CLZ, a0, a1, a2);
}

static const TCGOutOpBinary outop_clz = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_clz,
};

static void tgen_ctz(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a2)
{
    TCGOpcode opc = (type == TCG_TYPE_I32
                     ? INDEX_op_tci_ctz32
                     : INDEX_op_ctz);
    tcg_out_op_rrr(s, opc, a0, a1, a2);
    tcg_wasm_out_cz(s, type, OPC_I32_CTZ, OPC_I64_CTZ, a0, a1, a2);
}

static const TCGOutOpBinary outop_ctz = {
    .base.static_constraint = C_O1_I2(r, r, r),
    .out_rrr = tgen_ctz,
};

static void tgen_brcond(TCGContext *s, TCGType type, TCGCond cond,
                        TCGReg arg0, TCGReg arg1, TCGLabel *l)
{
    tgen_setcond_tci(s, type, cond, TCG_REG_TMP, arg0, arg1);
    tcg_out_op_rl(s, INDEX_op_brcond, TCG_REG_TMP, l);
    if (check_left && l == s->exitreq_label) {
        return;
    }
    tcg_wasm_out_cond(s, type, cond, arg0, arg1, true);
    tcg_wasm_out_br_to_label(s, l, true);
}

static const TCGOutOpBrcond outop_brcond = {
    .base.static_constraint = C_O0_I2(r, r),
    .out_rr = tgen_brcond,
};

static void tcg_out_br(TCGContext *s, TCGLabel *l)
{
    tcg_out_op_l(s, INDEX_op_br, l);
    tcg_wasm_out_br_to_label(s, l, false);
}

static void tcg_out_exit_tb(TCGContext *s, uintptr_t arg)
{
    tcg_out_op_p(s, INDEX_op_exit_tb, (void *)arg);
    tcg_wasm_out_exit_tb(s, arg);
}

static void tcg_out_goto_tb(TCGContext *s, int which)
{
    /* indirect jump method. */
    tcg_out_op_p(s, INDEX_op_goto_tb, (void *)get_jmp_target_addr(s, which));
    set_jmp_reset_offset(s, which);
    tcg_wasm_out_goto_tb(s, which);
}

static void tcg_out_goto_ptr(TCGContext *s, TCGReg a0)
{
    tcg_out_op_r(s, INDEX_op_goto_ptr, a0);
    tcg_wasm_out_goto_ptr(s, a0);
}

void tb_target_set_jmp_target(const TranslationBlock *tb, int n,
                              uintptr_t jmp_rx, uintptr_t jmp_rw)
{
    /* Always indirect, nothing to do */
}

static void tcg_out_addi_ptr(TCGContext *s, TCGReg rd, TCGReg rs,
                             tcg_target_long imm)
{
    /* This function is only used for passing structs by reference. */
    g_assert_not_reached();
}

static void tcg_out_call(TCGContext *s, const tcg_insn_unit *func,
                         const TCGHelperInfo *info)
{
    ffi_cif *cif = info->cif;
    tcg_insn_unit_tci insn = 0;
    uint8_t which;

    if (cif->rtype == &ffi_type_void) {
        which = 0;
    } else {
        tcg_debug_assert(cif->rtype->size == 4 ||
                         cif->rtype->size == 8 ||
                         cif->rtype->size == 16);
        which = ctz32(cif->rtype->size) - 1;
    }
    new_pool_l2(s, 20, s->code_ptr, 0, (uintptr_t)func, (uintptr_t)cif);
    insn = deposit32(insn, 0, 8, INDEX_op_call);
    insn = deposit32(insn, 8, 4, which);
    tcg_out32(s, insn);
    tcg_wasm_out_call(s, (intptr_t)func, info);
}

static void tgen_qemu_ld(TCGContext *s, TCGType type, TCGReg data,
                         TCGReg addr, MemOpIdx oi)
{
    if (oi & ~0xffff) {
        tcg_out_movi(s, TCG_TYPE_I32, TCG_REG_TMP, oi);
        tcg_out_op_rrr(s, INDEX_op_tci_qemu_ld_rrr, data, addr, TCG_REG_TMP);
    } else {
        tcg_out_op_rrm(s, INDEX_op_qemu_ld, data, addr, oi);
    }
    tcg_wasm_out_qemu_ld(s, type, data, addr, oi);
}

static const TCGOutOpQemuLdSt outop_qemu_ld = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tgen_qemu_ld,
};

static void tgen_qemu_st(TCGContext *s, TCGType type, TCGReg data,
                         TCGReg addr, MemOpIdx oi)
{
    if (oi & ~0xffff) {
        tcg_out_movi(s, TCG_TYPE_I32, TCG_REG_TMP, oi);
        tcg_out_op_rrr(s, INDEX_op_tci_qemu_st_rrr, data, addr, TCG_REG_TMP);
    } else {
        tcg_out_op_rrm(s, INDEX_op_qemu_st, data, addr, oi);
    }
    tcg_wasm_out_qemu_st(s, data, addr, oi);
}

static const TCGOutOpQemuLdSt outop_qemu_st = {
    .base.static_constraint = C_O0_I2(r, r),
    .out = tgen_qemu_st,
};

bool tcg_target_has_memory_bswap(MemOp memop)
{
    return false;
}

static bool tcg_out_qemu_ld_slow_path(TCGContext *s, TCGLabelQemuLdst *l)
{
    g_assert_not_reached();
}

static bool tcg_out_qemu_st_slow_path(TCGContext *s, TCGLabelQemuLdst *l)
{
    g_assert_not_reached();
}

static void tcg_out_mb(TCGContext *s, unsigned a0)
{
    tcg_out_op_v(s, INDEX_op_mb);

    /*
     * Wasm's threading proposal provides atomic.fence instruction as the fence
     * operator.
     * https://webassembly.github.io/threads/core/syntax/instructions.html#atomic-memory-instructions
     */
    tcg_wasm_out8(s, 0xfe);
    tcg_wasm_out8(s, 0x03);
    tcg_wasm_out8(s, 0x00);
}

static const TCGOutOpDeposit outop_deposit = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpExtract outop_extract = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpExtract2 outop_extract2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_addco = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpAddSubCarry outop_addci = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_addcio = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpAddSubCarry outop_subbo = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpAddSubCarry outop_subbi = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpAddSubCarry outop_subbio = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpUnary outop_not = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_andc = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_eqv = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_nand = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_nor = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_orc = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpDivRem outop_divs2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpDivRem outop_divu2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpMul2 outop_muls2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_mulsh = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpMul2 outop_mulu2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBinary outop_muluh = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBswap outop_bswap16 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpBswap outop_bswap32 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpUnary outop_bswap64 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpQemuLdSt2 outop_qemu_ld2 = {
    .base.static_constraint = C_NotImplemented,
};

static const TCGOutOpQemuLdSt2 outop_qemu_st2 = {
    .base.static_constraint = C_NotImplemented,
};

static bool tcg_out_xchg(TCGContext *s, TCGType type, TCGReg r1, TCGReg r2)
{
    return false;
}

static void tcg_out_set_borrow(TCGContext *s)
{
    g_assert_not_reached();
}

static void tcg_out_set_carry(TCGContext *s)
{
    g_assert_not_reached();
}

/* Generate global QEMU prologue and epilogue code. */
static inline void tcg_target_qemu_prologue(TCGContext *s)
{
}

static void tcg_out_tb_start(TCGContext *s)
{
    struct WasmTBHeader *h;

    body.len = last_set = 0;
    nb_i32 = nb_i64 = 0;
    init_slots();
    init_blocks();
    init_helpers();
    probe_pending = false;
    check_left = body_ended = false;
    unlinked.on = false;

    /* TB starts from a header */
    h = (struct WasmTBHeader *)(s->code_ptr);
    s->code_ptr += sizeof(struct WasmTBHeader);
    h->counter = 0;
    h->queued = false;
    memset(h->links, 0, sizeof(h->links));
    h->func = 0;
    h->exits = h->probes = false;

    /* Followed by TCI code */
    h->tci_ptr = s->code_ptr;
}

static int tcg_out_tb_end(TCGContext *s)
{
    struct WasmTBHeader *h = (struct WasmTBHeader *)(s->code_buf);
    HelperInfo *e;
    RelocInfo *r;
    HintInfo *t;
    Branch *b;
    int size;

    tcg_debug_assert(!probe_pending);
    g_assert(cur_segment <= UINT8_MAX);
    h->tb = s->gen_tb;
    h->nsegments = cur_segment;
    h->segment_local = segment_local;
    h->n32 = nb_i32;
    h->n64 = nb_i64;

    /* The function's body, then the helpers it calls and where. */
    h->nhelpers = h->nrelocs = h->nhints = 0;
    QSIMPLEQ_FOREACH(e, &helpers, entry) {
        h->nhelpers++;
    }
    QSIMPLEQ_FOREACH(r, &relocs, entry) {
        h->nrelocs++;
    }
    QSIMPLEQ_FOREACH(t, &hints, entry) {
        h->nhints++;
    }
    h->checks_exit = s->exitreq_label != NULL;
    h->check_left = check_left;
    size = body.len;
    if (unlikely((void *)s->code_ptr + size + 8
                 + h->nhelpers * sizeof(struct WasmHelper)
                 + h->nrelocs * sizeof(struct WasmReloc)
                 + h->nhints * sizeof(uint32_t)
                 > s->code_gen_highwater)) {
        return -1;
    }
    h->body = s->code_ptr;
    h->body_size = size;
    memcpy(h->body, body.data, body.len);
    QSIMPLEQ_FOREACH(b, &branches, entry) {
        /* The blocks around segment i: those that end at i + 1 and on. */
        int depth = b->depth - b->segment;

        if (b->label >= 0) {
            int segment = get_segment_of_label(b->label);

            tcg_debug_assert(segment > b->segment);
            depth += segment - 1;
        } else {
            depth += cur_segment;
        }
        wasm_fill_leb128(h->body + b->pos, depth, WASM_INDEX_LEN);
    }
    s->code_ptr = QEMU_ALIGN_PTR_UP(h->body + size, 8);
    h->helpers = (struct WasmHelper *)s->code_ptr;
    size = 0;
    QSIMPLEQ_FOREACH(e, &helpers, entry) {
        h->helpers[size++] = e->val;
    }
    h->relocs = (struct WasmReloc *)&h->helpers[h->nhelpers];
    size = 0;
    QSIMPLEQ_FOREACH(r, &relocs, entry) {
        h->relocs[size] = r->val;
        if (r->val.helper >= WASM_TO_PROBE && r->val.helper < WASM_LOCAL64) {
            h->relocs[size].helper += cur_segment - r->segment + (segment_local > 0);
        }
        size++;
    }
    h->hints = (uint32_t *)&h->relocs[h->nrelocs];
    size = 0;
    QSIMPLEQ_FOREACH(t, &hints, entry) {
        h->hints[size++] = t->pos << 1 | t->taken;
    }
    for (int i = 0; i < ARRAY_SIZE(h->links); i++) {
        h->links[i].depth += cur_segment + (segment_local > 0);
    }
    s->code_ptr = (void *)QEMU_ALIGN_PTR_UP(&h->hints[h->nhints], 8);

    return 0;
}

static void tcg_target_init(TCGContext *s)
{
    /* The current code uses uint8_t for tcg operations. */
    tcg_debug_assert(tcg_op_defs_max <= UINT8_MAX);

    /* Registers available for 32 bit operations. */
    tcg_target_available_regs[TCG_TYPE_I32] = BIT(TCG_TARGET_NB_REGS) - 1;
    /* Registers available for 64 bit operations. */
    tcg_target_available_regs[TCG_TYPE_I64] = BIT(TCG_TARGET_NB_REGS) - 1;
    /*
     * The TCI "registers" are in the local stack frame and
     * cannot be clobbered by the called helper functions. Additionally, Wasm
     * modules for a TB and QEMU itself (i.e. helpers) are separated so also
     * those variables aren't clobbered by the called helper functions.
     * However, the TB assumes a 128-bit return value and assigns to
     * the return value registers.
     */
    tcg_target_call_clobber_regs =
        MAKE_64BIT_MASK(TCG_REG_R0, 128 / TCG_TARGET_REG_BITS);

    s->reserved_regs = 0;
    tcg_regset_set_reg(s->reserved_regs, TCG_REG_TMP);
    tcg_regset_set_reg(s->reserved_regs, TCG_REG_CALL_STACK);

    /* The call arguments come first, followed by the temp storage. */
    tcg_set_frame(s, TCG_REG_CALL_STACK, TCG_STATIC_CALL_ARGS_SIZE,
                  TCG_STATIC_FRAME_SIZE);
}
