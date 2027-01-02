/* Once the modules are full, those that were not used since the last round go and those that were stay, whichever are older; a
 * sixteenth goes at a time, their blocks start to count anew, and there is a free place afterwards, also if all are in use.
 * SLICE tcg/wasm64.c fn full drop_module_count drop_module make_room
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { MODULES = 32, BLOCKS = 32 * 16, INSTANTIATE_NUM = 200 };
#define MAX(a, b) ((a) > (b) ? (a) : (b))
struct WasmTBHeader { uint32_t func, counter; void *cells; };
static struct WasmModule { uint64_t cells[16][2]; struct WasmTBHeader *tbs[16]; int num; bool used; } modules[MODULES];
static struct { uint64_t evicted; } wasm_stats;
static int modules_dropped, modules_live, blocks_live, flushes;
static void *current_cpu;
static uintptr_t module_table_base(struct WasmModule *m) { return 0; }
static void clear_table(uintptr_t first, int n) { }
static void tcg_flush_jmp_cache(void *cpu) { flushes++; }
static bool compact_small_modules(void) { return false; }
#include "slice.h"

static struct WasmTBHeader tbs[1000];
static int made;

static struct WasmModule *make_one(int num)
{
    struct WasmModule *m = make_room(num);

    assert(!m->num && modules_live < MODULES && blocks_live + num <= BLOCKS);
    for (int i = 0; i < num; i++) {
        m->tbs[i] = &tbs[made % 1000];
        *m->tbs[i] = (struct WasmTBHeader){ .func = ++made, .counter = 200, .cells = m };
    }
    m->num = num;
    modules_live++;
    blocks_live += num;
    return m;
}

int main(void)
{
    struct WasmModule *old[4], *idle;

    for (int i = 0; i < 4; i++) {
        old[i] = make_one(16);
    }
    idle = make_one(16);
    while (modules_live < MODULES) {
        make_one(8);
    }
    assert(!modules_dropped && !flushes);
    for (int i = 0; i < 4; i++) {
        old[i]->used = true;
    }
    struct WasmTBHeader *of_idle = idle->tbs[0];
    idle->cells[0][0] = old[0]->cells[3][1] = 77;

    make_one(8);                                    /* no place left */
    assert(modules_dropped == 2 && flushes == 1);
    assert(of_idle->counter == INSTANTIATE_NUM * 3 / 4 && !of_idle->cells);   /* the oldest that was not used went, keeping part of its count */
    for (int i = 0; i < 4; i++) {
        assert(old[i]->num == 16 && old[i]->tbs[0]->func && !old[i]->used); /* the older ones in use did not */
    }
    assert(!old[0]->cells[3][1]);

    for (int i = 0; i < MODULES; i++) {
        modules[i].used = true;
    }
    while (flushes < 3) {
        make_one(16);                               /* all in use, and then no room for blocks */
    }
    return 0;
}
