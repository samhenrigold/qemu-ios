/* The module the wasm TCG backend builds of a batch of blocks: every section is as long as it says, each block's
 * helper call, slow path and goto reach the function they name, a link to a block in the same function is a branch to
 * where that starts, the code for a link that leads elsewhere is left out, and each block's exit reaches its function's.
 * SLICE include/tcg/wasm64-low.h define WASM_LOW_
 * SLICE tcg/wasm64.h range struct WasmContext { | typedef uintptr_t (*wasm_tb_func)
 * SLICE tcg/wasm64.h define WASM_
 * SLICE tcg/wasm64.h range enum { WASM_NO_ACCESS | static inline void *get_tci_ptr
 * SLICE tcg/wasm64.c fn out8 out_leb128 out_name out_const out_load out_goto_tail out_goto
 * SLICE tcg/wasm64.c define WASM_SECTION_LEN
 * SLICE tcg/wasm64.c fn begin_section end_section out_op_leb128 out_access access_key
 * SLICE tcg/wasm64.c range typedef struct ModuleFuncs | /* Which of @tbs link
 * SLICE tcg/wasm64.c define OWN_FUNCTIONS|EXIT_TYPE
 * SLICE tcg/wasm64.c fn link_target by_pc form_regions fill_link kept_at out_region build_module
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter -Wno-sign-compare -Wno-comment
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void CPUArchState;
typedef struct { uint64_t pc, cs_base; uint32_t flags, cflags; } TranslationBlock;
static CPUArchState *tcg_wasm_env(void) { return (void *)2048; }
#define BATCH_MAX 64
#define TB_EXIT_REQUESTED 3
typedef struct { struct { uint32_t block_words[16]; union { uint32_t u32; } icount_decr; } neg; } CPUState;
static CPUState *env_cpu(CPUArchState *env) { return env; }
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static const char helper_lookup_tb_ptr[1];
static void out_follow(GByteArray *b) { g_byte_array_append(b, (uint8_t[]){ 3, 0, 0, 0x0b }, 4); }
static void out_probe(GByteArray *b, uint32_t go, uint32_t lookup) { assert(!"no block looks another up"); }
#include "slice.h"

static uint64_t leb(const uint8_t **p)
{
    uint64_t v = 0;
    int shift = 0;

    do {
        v |= (uint64_t)(**p & 0x7f) << shift;
        shift += 7;
    } while (*(*p)++ & 0x80);
    return v;
}

/* Bodies of one call, one i64 local, one link, one goto and an exit; only the places to fill in matter. */
enum { CALL_AT = 0, LOCAL_AT = 2, START = 3, ADDR_AT = 4, LINK_AT = 9, END = 17, GOTO_AT = 17, EXIT_AT = 19, SIZE = 21,
       IMPORTS = 2 };

/* The body at @p of the @n-th block, whose link leads to @to in its function, or is left out; returns its end. */
static const uint8_t *check_body(const uint8_t *p, int n, struct WasmTBHeader *to, int functions, int exit_depth)
{
    const uint8_t *q = p + CALL_AT;
    int cut = to ? 0 : END - START;

    assert(leb(&q) == (n ? IMPORTS + functions + 3 : 0)); /* its helper by import, or the slow path that calls it */
    assert(p[LOCAL_AT] == 1 + 3 + 1); /* after the argument and as many i32 locals as the most of a block here */
    if (to) {
        q = p + ADDR_AT;
        assert(leb(&q) == (uint32_t)(uintptr_t)to);
        q = p + LINK_AT;
        assert(*q++ == 0x0c && leb(&q) == 1); /* br, out of the link's if, to the next block */
    }
    q = p + GOTO_AT - cut;
    assert(leb(&q) == IMPORTS + functions);
    q = p + EXIT_AT - cut;
    assert(leb(&q) == exit_depth);
    return p + SIZE - cut;
}

static void check(int region)
{
    uint8_t body[2][SIZE] = { };
    struct WasmHelper helpers[2] = {
        { 100, 0, WASM_NO_ACCESS, 3, { 0x60, 0, 0 } }, { 200, 5, WASM_LD_I32, 3, { 0x60, 0, 0 } },
    };
    struct WasmReloc relocs[4] = {
        { CALL_AT, 0 }, { LOCAL_AT, WASM_LOCAL64 }, { GOTO_AT, WASM_GOTO }, { EXIT_AT, WASM_TO_EXIT },
    };
    uint32_t hints[1] = { 2 << 1 | 1 };
    TranslationBlock blocks[2] = { { 0x1000, 0, 1, 2 }, { 0x1010, 0, 1, 2 } };
    struct WasmTBHeader tb[2] = { }, *tbs[2] = { &tb[1], &tb[0] };
    uintptr_t slots[2] = { 1, 1 }; /* not linked yet: where the first leads is known by its PC */
    GByteArray *b = g_byte_array_new();
    GArray *used = g_array_new(false, false, sizeof(uintptr_t));
    const uint8_t *p, *end;
    int sections = 0, last = 0, functions = region == 1 ? 2 : 1;

    uint32_t exits[2];

    REGION = region;
    for (int i = 0; i < 2; i++) {
        body[i][LOCAL_AT] = 1;
        tb[i] = (struct WasmTBHeader){
            .tb = &blocks[i], .body = body[i], .body_size = SIZE, .helpers = &helpers[i], .nhelpers = 1,
            .relocs = relocs, .nrelocs = 4, .hints = hints, .nhints = 1, .n32 = 3, .n64 = 2, .exits = true,
            .links = { { (uintptr_t)&slots[i], i ? 0x9000 : 0x1010, START, ADDR_AT, LINK_AT, END, 1, 0 } },
        };
    }
    assert(build_module(b, used, 0x1234, exits, tbs, 2) == functions);
    assert(used->len == IMPORTS && g_array_index(used, uintptr_t, 1) == 200);
    assert(tb[1].func == functions - 1 && tb[1].entry == 2 - functions && !tb[0].func && !tb[0].entry);

    assert(exits[0] == ((uint32_t)(uintptr_t)&blocks[0] | 3) && exits[1] == ((uint32_t)(uintptr_t)&blocks[1] | 3));

    p = b->data + 8;
    end = b->data + b->len;
    while (p < end) {
        int id = *p++;
        uint64_t size = leb(&p);
        const uint8_t *next = p + size;

        assert(next <= end && (id == 0 || id > last));
        last = id ? id : last;
        sections++;
        if (id == 9) {
            assert(leb(&p) == 1 && *p++ == 0 && *p++ == 0x41 && leb(&p) == 0x1234 && *p++ == 0x0b);
            assert(leb(&p) == functions);
            for (int i = 0; i < functions; i++) {
                assert(leb(&p) == IMPORTS + i);
            }
        } else if (id == 10) {
            assert(leb(&p) == functions + 4); /* and goto, probe, follow, the slow path */
            for (int i = 0; i < functions; i++) {
                uint64_t len = leb(&p);
                const uint8_t *start = p;

                assert(!memcmp(p, (uint8_t[]){ 2, 3, 0x7f, 2, 0x7e, 0x02, EXIT_TYPE }, 7)); /* locals, the exit's block */
                p += 7;
                if (region > 1) {
                    /* two blocks, br_table; the first TB's code, end, the second's */
                    assert(!memcmp(p, (uint8_t[]){ 2, 0x40, 2, 0x40, 0x20, 0, 0x0e, 1, 0, 1, 0x0b }, 11));
                    p = check_body(p + 11, 0, &tb[1], functions, 1);
                    assert(*p++ == 0x0b);
                    p = check_body(p, 1, NULL, functions, 0);
                } else {
                    p = check_body(p, i, NULL, functions, 0);
                }
                assert(*p++ == 0x00 && *p++ == 0x0b && *p++ == 0x12); /* the exit: a tail call */
                assert(leb(&p) == IMPORTS + functions + 2);
                assert(*p++ == 0x0b && p == start + len);
            }
            for (int i = 0; i < 4; i++) {
                p += leb(&p);
            }
        }
        if (id == 9 || id == 10) {
            assert(p == next);
        }
        p = next;
    }
    assert(p == end && sections == 6);
}

int main(void)
{
    struct WasmHelper narrow = { .func = 200, .oi = 5, .access = WASM_LD_I32 }, wide = narrow;

    wide.access = WASM_LD_I64;      /* iOS 5's vld1.8 beside an ldrb: the module was rejected */
    assert(access_key(&narrow) != access_key(&wide));
    check(1);
    check(16);
    return 0;
}
