/* The vCPU goes back to its event loop only for modules that were dropped: WebKit can keep it there for a second, and
 * until then there is nothing to free.
 * SLICE tcg/wasm64.c define MODULES_PER_VISIT
 * SLICE tcg/wasm64.c range static int modules_dropped; | static void drop_module_count
 * SLICE tcg/wasm64.c fn drop_module_count drop_module
 * SLICE:made tcg/wasm64.c range     wasm_stats.modules++; |     wasm_stats.module_bytes
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct WasmModule { int num; };
static struct { uint64_t modules, evicted; } wasm_stats;
static bool visit_due;
static void *current_cpu;
static void cpu_exit(void *cpu) { (void)cpu; }
static uintptr_t module_table_base(struct WasmModule *m) { return (uintptr_t)m; }
static void clear_table(uintptr_t first, int n) { (void)first; (void)n; }
#include "slice.h"

static void make_one(void)
{
#include "made.h"
}

int main(void)
{
    struct WasmModule none = { 0 };

    for (int i = 0; i < 1000; i++) {
        drop_module(&none);
        make_one();
        assert(!visit_due);
    }
    for (int i = 1; i <= 2 * MODULES_PER_VISIT; i++) {
        struct WasmModule old = { 16 };

        drop_module(&old);
        make_one();
        assert(visit_due == (i % MODULES_PER_VISIT == 0));
        visit_due = false;
    }
    puts("PASS: a visit to the event loop for every so many dropped modules, and for no others");
    return 0;
}
