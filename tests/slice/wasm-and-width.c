/* Regression: a comparison must not see a 64-bit and through a bare i32.wrap_i64. V8's optimizing compiler on arm64
 * folds `if (i32.wrap_i64 (i64.and a b))` into a 64-bit test, so stale high bits took the wrong branch in the guest.
 * SLICE tcg/wasm64/tcg-target.c.inc fn tcg_wasm_out_get_cond
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 */
#include <assert.h>
#include <stdint.h>

typedef enum { WASM_I32, WASM_I64 } WasmType;
typedef enum { OPC_I64_AND, OPC_I32_WRAP_I64 } WasmInsn;
typedef int TCGReg;
typedef struct { int n; int op[4]; int64_t mask; WasmType got; } TCGContext;
static struct { enum { SLOT_CONST, SLOT_LOCAL } kind; WasmType type; } slots[3] = {
    { SLOT_LOCAL, WASM_I32 }, { SLOT_LOCAL, WASM_I64 }, { SLOT_CONST, WASM_I64 },
};
static void tcg_wasm_out_op(TCGContext *s, WasmInsn op) { s->op[s->n++] = op; }
static void tcg_wasm_out_const(TCGContext *s, WasmType t, int64_t v) { assert(t == WASM_I64); s->mask = v; }
static void tcg_wasm_out_get(TCGContext *s, TCGReg r, WasmType t) { s->got = t; }
#include "slice.h"

int main(void)
{
    TCGContext s = { 0 };

    tcg_wasm_out_get_cond(&s, 1, WASM_I32);
    assert(s.got == WASM_I64 && s.mask == UINT32_MAX);
    assert(s.n == 2 && s.op[0] == OPC_I64_AND && s.op[1] == OPC_I32_WRAP_I64);
    s = (TCGContext){ 0 };
    tcg_wasm_out_get_cond(&s, 0, WASM_I32);
    assert(s.got == WASM_I32 && !s.n);
    tcg_wasm_out_get_cond(&s, 2, WASM_I32);
    assert(s.got == WASM_I32 && !s.n);
    return 0;
}
