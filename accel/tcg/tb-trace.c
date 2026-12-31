/*
 * Working-set experiment (docs/spikes/wasm).
 *
 * IT_TB_RECORD=FILE writes one record per block translated: where it starts,
 * the CPU state it was translated for, the guest-physical address of each
 * page it covers and a hash of its guest bytes.
 *
 * IT_TB_PRELOAD=FILE translates those blocks before the guest asks for them.
 * A block is translated only if guest memory still holds the recorded bytes
 * at the recorded physical address. It is then an ordinary block: found by
 * physical page and CPU state, and invalidated by a write to its page like
 * any other.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "exec/cpu-common.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/tb-cpu-state.h"
#include "qemu/timer.h"
#include "accel/tcg/tb-trace.h"
#include "tcg/tcg.h"
#include "tb-internal.h"
#include "tb-context.h"
#include "internal-common.h"

typedef struct TBRecord {
    uint64_t pc, cs_base, phys[2], hash;
    uint32_t flags, cflags, size;
    uint32_t hot; /* how often it ran, 0 if too seldom for the wasm backend to compile it */
} TBRecord;

static GArray *records;
static GPtrArray *recorded_tbs; /* the block of each record */
static unsigned recorded_flushes;
static bool preloading;
static struct {
    uint64_t gen, gen_ns, invalidated;
    uint64_t preloaded, stale, preload_ns;
} stats;

#if defined(EMSCRIPTEN) && !defined(CONFIG_TCG_INTERPRETER)
void tcg_wasm_instantiate_tb(const void *tc_ptr);
void tcg_wasm_enter_tb(CPUState *cpu, const void *tc_ptr, int times);
uint32_t tcg_wasm_tb_runs(const void *tc_ptr);
void tcg_wasm_report(void);
#else
static void tcg_wasm_instantiate_tb(const void *tc_ptr) {}
static void tcg_wasm_enter_tb(CPUState *cpu, const void *tc_ptr, int times) {}
static uint32_t tcg_wasm_tb_runs(const void *tc_ptr) { return 1; }
static void tcg_wasm_report(void) {}
#endif

static uint64_t fnv1a(uint64_t h, const uint8_t *p, size_t n)
{
    while (n--) {
        h = (h ^ *p++) * 0x100000001b3ull;
    }
    return h;
}

void tb_trace_invalidated(void)
{
    stats.invalidated++;
}

void tb_trace_gen(CPUState *cpu, TranslationBlock *tb, int64_t ns)
{
    static int recording = -1;
    vaddr mask = qemu_target_page_mask();
    size_t first = MIN(tb->size, -(tb->pc | mask));
    TBRecord r = {
        .pc = tb->pc, .cs_base = tb->cs_base, .flags = tb->flags,
        .cflags = tb->cflags, .size = tb->size, .phys = { -1, -1 },
        .hash = 0xcbf29ce484222325ull,
    };

    if (preloading) {
        return;
    }
    stats.gen++;
    stats.gen_ns += ns;
    if (recording < 0) {
        recording = getenv("IT_TB_RECORD") != NULL;
        records = g_array_new(false, false, sizeof(TBRecord));
        recorded_tbs = g_ptr_array_new();
    }
    /* One-off blocks (an instruction count in cflags) are not worth keeping. */
    if (!recording || tb_page_addr0(tb) == -1 || (tb->cflags & CF_COUNT_MASK)) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        vaddr va = i ? (tb->pc & mask) + qemu_target_page_size() : tb->pc;
        size_t len = i ? tb->size - first : first;
        CPUTLBEntryFull *full;
        void *host;

        if (!len) {
            break;
        }
        if (probe_access_full(cpu_env(cpu), va, 0, MMU_INST_FETCH,
                              cpu_mmu_index(cpu, true), true, &host, &full, 0)
            || !host) {
            return;
        }
        r.phys[i] = (full->phys_addr & mask) | (va & ~mask);
        r.hash = fnv1a(r.hash, host, len);
    }
    if (recorded_flushes != qatomic_read(&tb_ctx.tb_flush_count)) {
        /* shortcut: a flush forgets what came before; save at each flush if a recording ever outlasts one. */
        recorded_flushes = qatomic_read(&tb_ctx.tb_flush_count);
        g_array_set_size(records, 0);
        g_ptr_array_set_size(recorded_tbs, 0);
    }
    g_array_append_val(records, r);
    g_ptr_array_add(recorded_tbs, tb);
}

void tb_trace_save(void)
{
    const char *path = getenv("IT_TB_RECORD");

    if (!path || !records) {
        return;
    }
    for (guint i = 0; i < records->len; i++) {
        TranslationBlock *tb = g_ptr_array_index(recorded_tbs, i);

        g_array_index(records, TBRecord, i).hot = tcg_wasm_tb_runs(tb->tc.ptr);
    }
    if (!g_file_set_contents(path, records->data,
                             records->len * sizeof(TBRecord), NULL)) {
        error_report("tb-trace: cannot write %s", path);
    }
}

static int env_int(const char *name, int otherwise)
{
    return getenv(name) ? atoi(getenv(name)) : otherwise;
}

typedef struct Hot {
    TranslationBlock *tb;
    uint32_t runs;
} Hot;

static int hottest_first(const void *a, const void *b)
{
    uint32_t x = ((const Hot *)a)->runs, y = ((const Hot *)b)->runs;

    return x < y ? 1 : x > y ? -1 : 0;
}

static void preload_work(CPUState *cpu, run_on_cpu_data data)
{
    g_autoptr(GArray) hot = g_array_new(false, false, sizeof(Hot));
    bool cold = env_int("IT_PRELOAD_COLD", 1);
    g_autofree char *buf = NULL;
    size_t len, page = qemu_target_page_size();
    vaddr mask = qemu_target_page_mask();
    int mmu_idx = cpu_mmu_index(cpu, true);
    int64_t t0 = get_clock();

    if (!g_file_get_contents(getenv("IT_TB_PRELOAD"), &buf, &len, NULL)) {
        error_report("tb-trace: cannot read %s", getenv("IT_TB_PRELOAD"));
        exit(2);
    }
    preloading = true;
    for (TBRecord *r = (TBRecord *)buf; r < (TBRecord *)(buf + len); r++) {
        size_t first = MIN(r->size, -(r->pc | mask));
        uint64_t hash = 0xcbf29ce484222325ull;
        uint8_t bytes[4096];
        TranslationBlock *tb;

        if (!r->hot && !cold) {
            continue;
        }

        cpu_physical_memory_read(r->phys[0], bytes, first);
        hash = fnv1a(hash, bytes, first);
        if (r->size > first) {
            cpu_physical_memory_read(r->phys[1], bytes, r->size - first);
            hash = fnv1a(hash, bytes, r->size - first);
        }
        if (hash != r->hash) {
            stats.stale++;
            continue;
        }
        /*
         * The translator reads through the TLB. The pages may not be mapped
         * yet, so map them for the translation; everything is flushed below.
         */
        tlb_set_page(cpu, r->pc & mask, r->phys[0] & mask,
                     PAGE_READ | PAGE_EXEC, mmu_idx, page);
        if (r->size > first) {
            tlb_set_page(cpu, (r->pc & mask) + page, r->phys[1] & mask,
                         PAGE_READ | PAGE_EXEC, mmu_idx, page);
        }
        /* shortcut: a full code buffer longjmps out of here; size the buffer for the set. */
        tb = tb_gen_code(cpu, (TCGTBCPUState){ .pc = r->pc, .flags = r->flags,
                         .cflags = r->cflags, .cs_base = r->cs_base });
        if (r->hot) {
            tcg_wasm_instantiate_tb(tb->tc.ptr);
            if (!(tb->cflags & CF_NOIRQ)) {
                Hot h = { tb, r->hot };
                g_array_append_val(hot, h);
            }
        }
        stats.preloaded++;
    }
    tcg_wasm_instantiate_tb(NULL);
    int64_t t1 = get_clock();
    int warm = env_int("IT_WARM_ALL", 0), top = MIN(env_int("IT_WARM_TOP", 0), hot->len);
    int64_t until = t1 + env_int("IT_WARM_MS", 1000) * SCALE_MS;
    int passes = 0;

    /* Not g_array_sort(), which casts the function: a trap in wasm. */
    qsort(hot->data, hot->len, sizeof(Hot), hottest_first);
    /* The engine's best compiler wants some 3,400 entries, and counts them only once its first one is done. */
    for (; top && get_clock() < until; passes++) {
        for (int i = 0; i < top; i++) {
            tcg_wasm_enter_tb(cpu, g_array_index(hot, Hot, i).tb->tc.ptr, 100);
        }
    }
    int64_t t2 = get_clock();
    for (int i = top; i < hot->len && warm; i++) {
        tcg_wasm_enter_tb(cpu, g_array_index(hot, Hot, i).tb->tc.ptr, warm);
    }
    fprintf(stderr, "warm-up: %u hot, translated in %.0f ms, the top %d entered %d times in %.0f ms, the rest in %.0f ms\n",
            hot->len, (t1 - t0) / 1e6, top, passes * 100, (t2 - t1) / 1e6, (get_clock() - t2) / 1e6);
    preloading = false;
    tlb_flush(cpu);
    stats.preload_ns = get_clock() - t0;
}

void tb_trace_preload(CPUState *cpu)
{
    if (getenv("IT_TB_PRELOAD")) {
        run_on_cpu(cpu, preload_work, RUN_ON_CPU_NULL);
    }
}

void tb_trace_report(const char *label)
{
    fprintf(stderr, "spike-stat %s tb_gen=%" PRIu64 " tb_gen_ms=%.1f"
            " tb_invalidated=%" PRIu64 " preloaded=%" PRIu64 " stale=%" PRIu64
            " preload_ms=%.1f code_mb=%.1f code_max_mb=%.1f flushes=%u", label,
            stats.gen, stats.gen_ns / 1e6, stats.invalidated, stats.preloaded,
            stats.stale, stats.preload_ns / 1e6, tcg_code_size() / 1e6,
            tcg_code_capacity() / 1e6, qatomic_read(&tb_ctx.tb_flush_count));
    tcg_wasm_report();
    fputc('\n', stderr);
}
