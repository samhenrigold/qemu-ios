/* Regression: a 32-bit TCG and must not reach wasm as i64.and. V8's optimizing
 * compiler on arm64 folds `if (i32.wrap_i64 (i64.and a b))` into a 64-bit
 * test, so stale high bits took the wrong branch in the guest.
 * SLICE tcg/wasm64/tcg-target.c.inc fn tcg_wasm_out_o1_i2 tcg_wasm_out_o1_i2_type tgen_and
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function
 */
#include <assert.h>
#include <string.h>

typedef enum { TCG_TYPE_I32, TCG_TYPE_I64 } TCGType;
typedef enum {
    OPC_LOCAL_GET, OPC_LOCAL_SET, OPC_I32_WRAP_I64, OPC_I64_EXTEND_I32_U,
    OPC_I32_AND, OPC_I64_AND, OPC_COUNT
} WasmInsn;
typedef int TCGReg;
typedef struct { int emitted[OPC_COUNT]; } TCGContext;
#define INDEX_op_and 0
#define REG_IDX(r) (r)
#define g_assert_not_reached() assert(0)
static void tcg_out_op_rrr(TCGContext *s, int op, TCGReg a, TCGReg b, TCGReg c) {}
static void tcg_wasm_out_op(TCGContext *s, WasmInsn op) { s->emitted[op]++; }
static void tcg_wasm_out_op_idx(TCGContext *s, WasmInsn op, int idx) { s->emitted[op]++; }
#include "slice.h"

int main(void)
{
    TCGContext s = { 0 };

    tgen_and(&s, TCG_TYPE_I32, 0, 1, 2);
    assert(s.emitted[OPC_I32_AND] == 1 && !s.emitted[OPC_I64_AND]);
    memset(&s, 0, sizeof(s));
    tgen_and(&s, TCG_TYPE_I64, 0, 1, 2);
    assert(s.emitted[OPC_I64_AND] == 1 && !s.emitted[OPC_I32_AND]);
    return 0;
}
