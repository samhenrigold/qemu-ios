/* A jump cache entry filled with another block forgets the function of the one before, which the wasm build keeps in it: a
 * page mapped anew can hold a block with the same PC and state. What it held moves to the second way with its function.
 * SLICE accel/tcg/tb-jmp-cache.h fn tb_jmp_cache_fill
 * CFLAGS -Wall -Wextra -Werror -DEMSCRIPTEN
 */
#include <assert.h>
#include <stdint.h>

typedef struct TranslationBlock { int x; } TranslationBlock;
typedef uint64_t vaddr;
typedef struct {
    struct { TranslationBlock *tb; vaddr pc; uint64_t wasm_code; uint32_t wasm_state; } array[4];
} CPUJumpCache;
#define qatomic_read(p) (*(p))
#define qatomic_set(p, v) (*(p) = (v))
#include "slice.h"

int main(void)
{
    TranslationBlock a, b;
    CPUJumpCache jc = { .array[2] = { &a, 0x1000, 77, 5 } };

    tb_jmp_cache_fill(&jc, 3, 0x1000, &b);
    assert(jc.array[2].tb == &b && jc.array[2].pc == 0x1000 && !jc.array[2].wasm_state);
    assert(jc.array[3].tb == &a && jc.array[3].pc == 0x1000 && jc.array[3].wasm_state == 5 && jc.array[3].wasm_code == 77);
    return 0;
}
