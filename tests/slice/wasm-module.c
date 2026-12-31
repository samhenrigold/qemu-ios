/* The module the wasm TCG backend builds of a batch of blocks: every section is as long as it says, each block's
 * helper call, slow path, link and goto reach the function they name, and a link to a block elsewhere stays off.
 * SLICE include/tcg/wasm64-low.h define WASM_LOW_
 * SLICE tcg/wasm64.h range struct WasmContext { | typedef uintptr_t (*wasm_tb_func)
 * SLICE tcg/wasm64.h define WASM_
 * SLICE tcg/wasm64.h range enum { WASM_NO_ACCESS | static inline void *get_tci_ptr
 * SLICE tcg/wasm64.c fn out8 out_leb128 out_name out_const out_load out_goto
 * SLICE tcg/wasm64.c define WASM_SECTION_LEN
 * SLICE tcg/wasm64.c fn begin_section end_section out_op_leb128 out_access access_key build_module
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter -Wno-sign-compare
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void CPUArchState;
static CPUArchState *tcg_wasm_env(void) { return (void *)2048; }
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static const char helper_lookup_tb_ptr[1];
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

int main(void)
{
    /* Bodies of one call, one link and one goto; only the places to fill in matter. */
    enum { CALL_AT = 0, ADDR_AT = 2, FUNC_AT = 7, GOTO_AT = 9, SIZE = 11 };
    uint8_t body[2][SIZE] = { };
    struct WasmHelper helpers[2] = {
        { 100, 0, WASM_NO_ACCESS, 3, { 0x60, 0, 0 } }, { 200, 5, WASM_LD_I32, 3, { 0x60, 0, 0 } },
    };
    struct WasmReloc relocs[2] = { { CALL_AT, 0 }, { GOTO_AT, WASM_GOTO } };
    uint32_t hints[1] = { 7 << 1 | 1 };
    struct WasmTBHeader tb[2] = { }, elsewhere = { }, *tbs[2] = { &tb[0], &tb[1] };
    uintptr_t slots[2] = { (uintptr_t)&tb[1], (uintptr_t)&elsewhere };
    GByteArray *b = g_byte_array_new();
    GArray *used = g_array_new(false, false, sizeof(uintptr_t));
    const uint8_t *p, *end;
    int sections = 0, last = 0;

    for (int i = 0; i < 2; i++) {
        wasm_fill_leb128(body[i] + ADDR_AT, 0, WASM_ADDRESS_LEN);
        tb[i] = (struct WasmTBHeader){
            .body = body[i], .body_size = SIZE, .helpers = &helpers[i], .nhelpers = 1, .relocs = relocs,
            .nrelocs = 2, .hints = hints, .nhints = 1,
            .links = { { (uintptr_t)&slots[i], ADDR_AT, FUNC_AT } },
        };
    }
    build_module(b, used, 0x1234, tbs, 2);
    assert(used->len == 2 && g_array_index(used, uintptr_t, 1) == 200);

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
            assert(leb(&p) == 2 && leb(&p) == 2 && leb(&p) == 3); /* functions after the two imports */
        } else if (id == 10) {
            assert(leb(&p) == 5);               /* the blocks, goto, probe, the slow path */
            for (int i = 0; i < 2; i++) {
                const uint8_t *q, *start;

                assert(leb(&p) == SIZE);
                start = p;
                assert(leb(&p) == (i ? 6 : 0));       /* its own helper by import, or the slow path that calls it */
                q = start + ADDR_AT;
                assert(leb(&q) == (i ? 0 : (uint32_t)(uintptr_t)&tb[1]));
                assert(leb(&q) == 3);                 /* the linked block, or itself */
                q = start + GOTO_AT;
                assert(leb(&q) == 4);                 /* the function after the blocks' */
                p = start + SIZE;
            }
            for (int i = 0; i < 3; i++) {
                p += leb(&p);
            }
        }
        if (id == 9 || id == 10) {
            assert(p == next);
        }
        p = next;
    }
    assert(p == end && sections == 6);
    return 0;
}
