/*
 * Recorded sets of blocks (docs/spikes/wasm): which blocks a guest ran, to
 * translate and compile them in a later run before it waits for them.
 *
 * A set is a hint about where blocks start and never more: what is translated
 * is what the guest's own memory holds there, for a CPU state that this guest
 * has been in, and the result is an ordinary block, found by its physical page
 * and that state and invalidated by a write like any other.
 *
 * IT_TB_RECORD=FILE    records a set
 * IT_TB_PRELOAD=FILE   the set of a saved state, translated before the guest
 *                      runs where its pages are in memory where they were
 * IT_TB_SET=FILE, or tb_trace_add(): more sets, such as an app's. When a page
 *                      runs for the first time, the blocks recorded for that
 *                      address and content are translated with it, wherever in
 *                      memory it is. The other sets' pages are found so too.
 *
 * With IT_TB_PRELOAD given a recording leaves out what that set has.
 *
 * The file, little-endian: "ITBS1", 3 zeros, u32 states, u32 pages; a state is
 * u64 cs_base, u32 flags; a page u32 virtual page, u32 physical page or 0, u64
 * hash of its content, u32 blocks; a block u16 offset / 2 | hot << 15, u8 state.
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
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
#include "qemu/units.h"
#include "accel/tcg/tb-trace.h"
#include "tcg/tcg.h"
#include "tb-internal.h"
#include "tb-context.h"
#include "internal-common.h"

/* shortcut: 4 KiB pages, as every guest's here; the format has 11 bits for a halfword's place in one. */
#define PAGE 4096
#define SET_MAGIC "ITBS1\0\0"
#define STATE_LEN 12
#define PAGE_LEN 20
#define BLOCK_LEN 3
#define HOT 0x8000
/* A block that starts above may reach into the next page, which need not be mapped. */
#define LAST_OFFSET (PAGE - 4)

typedef struct TBPage {
    struct TBPage *next; /* the same page in another set */
    const uint8_t *data, *states;
    unsigned nstates;
    bool own; /* of the IT_TB_PRELOAD set */
} TBPage;

typedef struct TBRecord {
    uint64_t hash, state;
    TranslationBlock *tb;
    uint32_t page, hint;
    uint16_t at;
} TBRecord;

static GHashTable *pages; /* by page_key() */
static GHashTable *seen; /* the CPU states the guest has been in, or its own set has */
static GArray *records;
static unsigned flushes;
static bool recording, translating;

/*
 * The pages looked up already, by RAM page: that page's number << 32 | the
 * virtual page + 1. Cleared by a write to the page, on whatever thread, and
 * then looked up again.
 */
static uint64_t looked_up[1 << 16];
static uint64_t hashes[1 << 16];

static struct {
    uint64_t gen, gen_ns, invalidated;
    uint64_t preloaded, stale, preload_ns;
    uint64_t pages_ahead, ahead, ahead_ns, strange;
} stats;

#if defined(EMSCRIPTEN) && !defined(CONFIG_TCG_INTERPRETER)
void tcg_wasm_instantiate_tb(const void *tc_ptr);
bool tcg_wasm_tb_is_hot(const void *tc_ptr);
void tcg_wasm_report(void);
#else
static void tcg_wasm_instantiate_tb(const void *tc_ptr) {}
static bool tcg_wasm_tb_is_hot(const void *tc_ptr) { return true; }
static void tcg_wasm_report(void) {}
#endif

static uint64_t page_hash(const void *page)
{
    uint64_t h = 0xcbf29ce484222325ull;

    for (int i = 0; i < PAGE; i += 8) {
        h = (rol64(h, 5) ^ ldq_le_p(page + i)) * 0x9e3779b97f4a7c15ull;
    }
    return h ^ h >> 32;
}

static uint64_t page_key(uint32_t page, uint64_t hash)
{
    return hash ^ page * 0x9e3779b97f4a7c15ull;
}

/* 0, which no guest's is, for one that does not fit. */
static uint64_t state_key(uint32_t flags, uint64_t cs_base)
{
    return cs_base <= UINT32_MAX ? cs_base << 32 | flags : 0;
}

static uint64_t *new_key(uint64_t key)
{
    return g_memdup2(&key, sizeof(key));
}

static void init_tables(void)
{
    if (!pages) {
        pages = g_hash_table_new(g_int64_hash, g_int64_equal);
        seen = g_hash_table_new(g_int64_hash, g_int64_equal);
        records = g_array_new(false, false, sizeof(TBRecord));
        recording = getenv("IT_TB_RECORD") != NULL;
    }
}

/* Takes @data. Each page of the set, in its order, also goes to @all. */
static bool add_set(uint8_t *data, size_t len, GPtrArray *all)
{
    size_t at = 16;
    uint32_t nstates, npages;
    const uint8_t *states = data + at;

    if (len < at || memcmp(data, SET_MAGIC, 8)) {
        goto bad;
    }
    nstates = ldl_le_p(data + 8);
    npages = ldl_le_p(data + 12);
    if (nstates > 256 || len - at < nstates * STATE_LEN) {
        goto bad;
    }
    at += nstates * STATE_LEN;
    /* All of it first: none of a set that is cut short is used. */
    for (uint32_t i = 0, p = at; i < npages; i++) {
        uint32_t blocks;

        if (len - p < PAGE_LEN) {
            goto bad;
        }
        blocks = ldl_le_p(data + p + 16);
        p += PAGE_LEN;
        if (blocks > PAGE || blocks > (len - p) / BLOCK_LEN) {
            goto bad;
        }
        p += blocks * BLOCK_LEN;
    }
    for (uint32_t i = 0; i < npages; i++) {
        uint64_t key = page_key(ldl_le_p(data + at), ldq_le_p(data + at + 8));
        TBPage *page = g_new(TBPage, 1), *have = g_hash_table_lookup(pages, &key);

        *page = (TBPage){ .data = data + at, .states = states, .nstates = nstates, .own = all };
        if (have) {
            page->next = have->next;
            have->next = page;
        } else {
            g_hash_table_insert(pages, new_key(key), page);
        }
        if (all) {
            g_ptr_array_add(all, page);
        }
        at += PAGE_LEN + ldl_le_p(page->data + 16) * BLOCK_LEN;
    }
    return true;
bad:
    error_report("tb-trace: not a set of blocks");
    g_free(data);
    return false;
}

static void read_set(const char *variable, GPtrArray *all)
{
    char *data;
    gsize len;

    if (!getenv(variable)) {
        return;
    }
    if (!g_file_get_contents(getenv(variable), &data, &len, NULL)) {
        error_report("tb-trace: cannot read %s", getenv(variable));
        exit(2);
    }
    add_set((uint8_t *)data, len, all);
}

static void record(TranslationBlock *tb, uint32_t page, uint32_t hint, uint64_t hash)
{
    TBRecord r = {
        .hash = hash, .state = state_key(tb->flags, tb->cs_base), .tb = tb,
        .page = page, .hint = hint, .at = (tb->pc % PAGE) / 2,
    };

    if (recording) {
        g_array_append_val(records, r);
    }
}

/* The blocks of @p, which @cpu can run: its memory has that content at @page. */
static void translate_page(CPUState *cpu, const TBPage *p, uint32_t page, uint64_t hash,
                           const TranslationBlock *but)
{
    uint32_t n = ldl_le_p(p->data + 16);
    const uint8_t *block = p->data + PAGE_LEN;

    /* A flush by a full buffer would leave from here by a longjmp. */
    if (tcg_code_size() + n * 4 * KiB + MiB > tcg_code_capacity()) {
        return;
    }
    for (uint32_t i = 0; i < n; i++, block += BLOCK_LEN) {
        uint16_t at = lduw_le_p(block);
        const uint8_t *state = p->states + block[2] * STATE_LEN;
        TCGTBCPUState s = { .pc = ((vaddr)page * PAGE) | ((at & ~HOT) * 2 % PAGE), .cflags = curr_cflags(cpu) };
        TranslationBlock *tb;
        uint64_t key;

        if (block[2] >= p->nstates || s.pc % PAGE > LAST_OFFSET) {
            continue;
        }
        s.cs_base = ldq_le_p(state);
        s.flags = ldl_le_p(state + 8);
        key = state_key(s.flags, s.cs_base);
        if (!g_hash_table_contains(seen, &key)) {
            stats.strange++;
            continue;
        }
        if (but && s.pc == but->pc && s.flags == but->flags && s.cs_base == but->cs_base) {
            tb = (TranslationBlock *)but;
        } else {
            tb = tb_gen_code(cpu, s);
            record(tb, page, 0, hash);
        }
        if (at & HOT) {
            tcg_wasm_instantiate_tb(tb->tc.ptr);
        }
        stats.ahead++;
    }
}

static void look_up_page(CPUState *cpu, TranslationBlock *tb, uint32_t slot, uint32_t page)
{
    uint64_t key = page_key(page, hashes[slot]);
    TBPage *p = g_hash_table_lookup(pages, &key);
    int64_t t0 = get_clock();

    if (!p) {
        return;
    }
    translating = true;
    for (; p; p = p->next) {
        translate_page(cpu, p, page, hashes[slot], tb);
        stats.pages_ahead++;
    }
    translating = false;
    stats.ahead_ns += get_clock() - t0;
}

static uint32_t slot_of(uint64_t ram_page)
{
    return ram_page % ARRAY_SIZE(looked_up);
}

void tb_trace_invalidated(const TranslationBlock *tb)
{
    uint64_t ram_page = tb_page_addr0(tb) / PAGE;

    stats.invalidated++;
    if (qatomic_read(&looked_up[slot_of(ram_page)]) >> 32 == ram_page) {
        qatomic_set(&looked_up[slot_of(ram_page)], 0);
    }
}

void tb_trace_gen(CPUState *cpu, TranslationBlock *tb, int64_t ns)
{
    uint64_t ram_page = tb_page_addr0(tb) / PAGE, looking, state;
    uint32_t slot = slot_of(ram_page), page = tb->pc / PAGE;
    CPUTLBEntryFull *full;
    void *host;

    if (flushes != qatomic_read(&tb_ctx.tb_flush_count)) {
        /* shortcut: a flush forgets what came before; save at each flush if a recording ever outlasts one. */
        flushes = qatomic_read(&tb_ctx.tb_flush_count);
        translating = false;
        memset(looked_up, 0, sizeof(looked_up));
        if (records) {
            g_array_set_size(records, 0);
        }
    }
    if (translating) {
        return;
    }
    stats.gen++;
    stats.gen_ns += ns;
    if (!pages) {
        init_tables();
        read_set("IT_TB_SET", NULL);
    }
    /* One-off blocks (an instruction count in cflags) are not worth keeping. */
    if (tb_page_addr0(tb) == -1 || tb->cflags != curr_cflags(cpu)) {
        return;
    }
    state = state_key(tb->flags, tb->cs_base);
    if (state && !g_hash_table_contains(seen, &state)) {
        g_hash_table_add(seen, new_key(state));
    }
    if (!recording && !g_hash_table_size(pages)) {
        return;
    }
    if (probe_access_full(cpu_env(cpu), tb->pc, 0, MMU_INST_FETCH, cpu_mmu_index(cpu, true), true,
                          &host, &full, 0) || !host) {
        return;
    }
    looking = ram_page << 32 | (page + 1);
    if (state && tb->pc % PAGE <= LAST_OFFSET && tb_page_addr1(tb) == -1) {
        bool first = qatomic_read(&looked_up[slot]) != looking;

        if (first) {
            /* Before the content is read: a write from now on is noticed. */
            qatomic_set_mb(&looked_up[slot], looking);
            hashes[slot] = page_hash(host - tb->pc % PAGE);
        }
        record(tb, page, full->phys_addr / PAGE, hashes[slot]);
        if (first) {
            look_up_page(cpu, tb, slot, page);
        }
    }
}

static int by_page(const void *a, const void *b)
{
    const TBRecord *x = a, *y = b;

    return x->page != y->page ? (x->page < y->page ? -1 : 1)
         : x->hash != y->hash ? (x->hash < y->hash ? -1 : 1)
         : x->state != y->state ? (x->state < y->state ? -1 : 1)
         : x->at - y->at;
}

/* Whether the IT_TB_PRELOAD set has the block, and as hot as it is now. */
static bool have_already(const TBRecord *r, bool hot)
{
    uint64_t key = page_key(r->page, r->hash);

    for (const TBPage *p = g_hash_table_lookup(pages, &key); p; p = p->next) {
        const uint8_t *block = p->data + PAGE_LEN, *end = block + ldl_le_p(p->data + 16) * BLOCK_LEN;

        for (; p->own && block < end; block += BLOCK_LEN) {
            const uint8_t *state = p->states + block[2] * STATE_LEN;

            if ((lduw_le_p(block) & ~HOT) == r->at && block[2] < p->nstates &&
                state_key(ldl_le_p(state + 8), ldq_le_p(state)) == r->state) {
                return !hot || (lduw_le_p(block) & HOT);
            }
        }
    }
    return false;
}

void tb_trace_save(void)
{
    const char *path = getenv("IT_TB_RECORD");
    g_autoptr(GByteArray) states = g_byte_array_new(), out = g_byte_array_new();
    g_autoptr(GHashTable) index = g_hash_table_new(g_int64_hash, g_int64_equal);
    uint32_t npages = 0, count_at = 0;
    const TBRecord *last = NULL;
    uint8_t b[PAGE_LEN];

    if (!path || !records) {
        return;
    }
    qsort(records->data, records->len, sizeof(TBRecord), by_page); /* g_array_sort calls it with an argument too many for wasm */
    for (guint i = 0; i < records->len;) {
        TBRecord *r = &g_array_index(records, TBRecord, i);
        gpointer number;
        bool hot = false;

        /* A block is there again for each write to its page. */
        for (; i < records->len && !by_page(r, &g_array_index(records, TBRecord, i)); i++) {
            hot |= tcg_wasm_tb_is_hot(g_array_index(records, TBRecord, i).tb->tc.ptr);
        }
        if (have_already(r, hot)) {
            continue;
        }
        if (!g_hash_table_lookup_extended(index, &r->state, NULL, &number)) {
            if (g_hash_table_size(index) == 256) {
                continue;
            }
            number = GUINT_TO_POINTER(g_hash_table_size(index));
            g_hash_table_insert(index, &r->state, number);
            stq_le_p(b, r->state >> 32);
            stl_le_p(b + 8, r->state);
            g_byte_array_append(states, b, STATE_LEN);
        }
        if (!last || last->page != r->page || last->hash != r->hash) {
            stl_le_p(b, r->page);
            stl_le_p(b + 4, getenv("IT_TB_PRELOAD") ? 0 : r->hint);
            stq_le_p(b + 8, r->hash);
            stl_le_p(b + 16, 0);
            g_byte_array_append(out, b, PAGE_LEN);
            count_at = out->len - 4;
            npages++;
        }
        stw_le_p(b, r->at | (hot ? HOT : 0));
        b[2] = GPOINTER_TO_UINT(number);
        g_byte_array_append(out, b, BLOCK_LEN);
        stl_le_p(out->data + count_at, ldl_le_p(out->data + count_at) + 1);
        last = r;
    }
    g_byte_array_prepend(out, states->data, states->len);
    memcpy(b, SET_MAGIC, 8);
    stl_le_p(b + 8, states->len / STATE_LEN);
    stl_le_p(b + 12, npages);
    g_byte_array_prepend(out, b, 16);
    if (!g_file_set_contents(path, (char *)out->data, out->len, NULL)) {
        error_report("tb-trace: cannot write %s", path);
    }
}

static void preload_work(CPUState *cpu, run_on_cpu_data unused)
{
    g_autoptr(GPtrArray) set = g_ptr_array_new();
    int mmu_idx = cpu_mmu_index(cpu, true);
    int64_t t0 = get_clock();
    uint8_t bytes[PAGE];

    init_tables();
    read_set("IT_TB_SET", NULL);
    read_set("IT_TB_PRELOAD", set);
    if (set->len) {
        const TBPage *p = g_ptr_array_index(set, 0);

        for (unsigned i = 0; i < p->nstates; i++) {
            const uint8_t *state = p->states + i * STATE_LEN;
            uint64_t key = state_key(ldl_le_p(state + 8), ldq_le_p(state));

            if (key) {
                g_hash_table_add(seen, new_key(key));
            }
        }
    }
    translating = true;
    for (guint i = 0; i < set->len; i++) {
        const TBPage *p = g_ptr_array_index(set, i);
        uint32_t page = ldl_le_p(p->data), hint = ldl_le_p(p->data + 4), blocks = ldl_le_p(p->data + 16);
        uint64_t hash = ldq_le_p(p->data + 8), ahead = stats.ahead;

        cpu_physical_memory_read((hwaddr)hint * PAGE, bytes, PAGE);
        if (!hint || page_hash(bytes) != hash) {
            stats.stale += blocks;
            continue;
        }
        /*
         * The translator reads through the TLB. The page may not be mapped yet, so map it for the translation;
         * everything is flushed below.
         */
        tlb_set_page(cpu, (vaddr)page * PAGE, (hwaddr)hint * PAGE, PAGE_READ | PAGE_EXEC, mmu_idx, PAGE);
        translate_page(cpu, p, page, hash, NULL);
        stats.preloaded += stats.ahead - ahead;
        stats.ahead = ahead;
    }
    tcg_wasm_instantiate_tb(NULL);
    translating = false;
    tlb_flush(cpu);
    stats.preload_ns = get_clock() - t0;
}

void tb_trace_preload(CPUState *cpu)
{
    if (getenv("IT_TB_PRELOAD")) {
        run_on_cpu(cpu, preload_work, RUN_ON_CPU_NULL);
    }
}

typedef struct NewSet {
    size_t len;
    uint8_t data[];
} NewSet;

static void add_work(CPUState *cpu, run_on_cpu_data arg)
{
    g_autofree NewSet *set = arg.host_ptr;

    init_tables();
    add_set(g_memdup2(set->data, set->len), set->len, NULL);
    /* Pages that ran before are looked up again when they run anything new. */
    memset(looked_up, 0, sizeof(looked_up));
}

void tb_trace_add(CPUState *cpu, const void *data, size_t len)
{
    NewSet *set = g_malloc(sizeof(*set) + len);

    set->len = len;
    memcpy(set->data, data, len);
    async_run_on_cpu(cpu, add_work, RUN_ON_CPU_HOST_PTR(set));
}

void tb_trace_report(const char *label)
{
    fprintf(stderr, "spike-stat %s tb_gen=%" PRIu64 " tb_gen_ms=%.1f"
            " tb_invalidated=%" PRIu64 " preloaded=%" PRIu64 " stale=%" PRIu64
            " preload_ms=%.1f pages_ahead=%" PRIu64 " ahead=%" PRIu64
            " ahead_ms=%.1f strange=%" PRIu64
            " code_mb=%.1f code_max_mb=%.1f flushes=%u", label,
            stats.gen, stats.gen_ns / 1e6, stats.invalidated, stats.preloaded,
            stats.stale, stats.preload_ns / 1e6, stats.pages_ahead, stats.ahead,
            stats.ahead_ns / 1e6, stats.strange, tcg_code_size() / 1e6,
            tcg_code_capacity() / 1e6, qatomic_read(&tb_ctx.tb_flush_count));
    tcg_wasm_report();
    fputc('\n', stderr);
}
