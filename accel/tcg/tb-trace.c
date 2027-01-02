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
 * IT_TB_PRELOAD=FILE   the set of a saved state; IT_TB_PRELOAD_NOW=1: all before the guest goes on
 * IT_TB_SET=FILE, or tb_trace_add(): more sets, such as an app's
 *
 * A page of code is known by its virtual address and its content, wherever in
 * memory it is. Memory is searched for a new set's pages, and a page that comes
 * later is looked up when it first runs. The blocks that ran often are compiled
 * at once, but those of IT_TB_PRELOAD in the guest's idle moments, first of all.
 * The rest, and what a later search finds, wait for such moments too, but not
 * while tb_trace_rest(): between the frames of a game, say.
 *
 * With IT_TB_PRELOAD given a recording leaves out what that set has, and with
 * IT_TB_HOT what did not run often: 1 KB of memory each, for 10 us when it runs.
 *
 * The file, little-endian: "ITBS1", 3 zeros, u32 states, u32 pages; a state is
 * u64 cs_base, u32 flags; a page u32 virtual page, u64 hash of its content, u32
 * blocks; a block u16 offset / 2 | hot << 15, u8 state.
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
#include "qemu/main-loop.h"
#include "exec/icount.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/runstate.h"
#include "accel/tcg/tb-trace.h"
#include "tcg/tcg.h"
#include "tb-internal.h"
#include "tb-context.h"
#include "internal-common.h"

/* shortcut: 4 KiB pages, as every guest's here; the format has 11 bits for a halfword's place in one. */
#define PAGE 4096
#define SET_MAGIC "ITBS1\0\0"
#define STATE_LEN 12
#define PAGE_LEN 16
#define BLOCK_LEN 3
#define HOT 0x8000
/*
 * A set comes over a network: one is as large as this at most (Home's has 0.8
 * MB, a large app's 0.3), has at most this many pages of one content, and no
 * more is compiled ahead once this much of the code buffer is full.
 */
#define SET_MAX (2 * MiB)
#define SAME_MAX 8
#define CODE_MAX (tcg_code_capacity() / 2)
/* A block that starts above may reach into the next page, which need not be mapped. */
#define LAST_OFFSET (PAGE - 4)

typedef struct TBPage {
    struct TBPage *next; /* of the same content, in another set or at another address */
    const uint8_t *data, *states;
    unsigned nstates;
    uint32_t done_at; /* the physical page + 1 its blocks were last translated for, or are to be */
    uint32_t hot_at; /* and its hot ones, from hot_work */
    bool own; /* of the IT_TB_PRELOAD set */
} TBPage;

/* Blocks to translate when there is time: @p's, whose content is at the physical page @at. */
typedef struct TBWork {
    TBPage *p;
    uint32_t at;
} TBWork;

typedef struct TBRecord {
    uint64_t hash, state;
    TranslationBlock *tb;
    uint32_t page;
    uint16_t at;
} TBRecord;

static GHashTable *pages; /* by the hash of their content */
static GHashTable *seen; /* the CPU states the guest has been in, or its own set has */
static GArray *records;
static unsigned flushes;
static bool recording, translating;
static GQueue hot_work, work;

/* The guest's memory, and how much of it is searched for the newest sets' pages. */
static struct RAM {
    const uint8_t *host;
    uint32_t at, pages; /* the physical page it starts at */
} ram[16];
static unsigned ram_parts;
static uint32_t ram_pages, searched;
static bool resting;

/*
 * The pages looked up already, by RAM page: that page's number << 32 | the
 * virtual page + 1. Cleared by a write to the page, on whatever thread, and
 * then looked up again.
 */
static uint64_t looked_up[1 << 16];
static uint64_t hashes[1 << 16];

static struct {
    uint64_t gen, gen_ns, invalidated;
    uint64_t preload_ns, found, idle_ns;
    uint64_t pages_ahead, ahead, ahead_ns, strange;
} stats;

#if defined(EMSCRIPTEN) && !defined(CONFIG_TCG_INTERPRETER)
void tcg_wasm_instantiate_tb(const void *tc_ptr);
bool tcg_wasm_can_preload_home(void);
bool tcg_wasm_tb_is_hot(const void *tc_ptr);
void tcg_wasm_report(void);
#else
static void tcg_wasm_instantiate_tb(const void *tc_ptr) {}
static bool tcg_wasm_can_preload_home(void) { return true; }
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

/* The fields of a page in a set. */
static uint32_t page_of(const TBPage *p)
{
    return ldl_le_p(p->data);
}

static uint64_t hash_of(const TBPage *p)
{
    return ldq_le_p(p->data + 4);
}

static uint32_t blocks_of(const TBPage *p)
{
    return ldl_le_p(p->data + 12);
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

/* Takes @data, which came from @from. */
static void add_set(uint8_t *data, size_t len, bool own, const char *from)
{
    size_t at = 16;
    uint32_t nstates, npages;
    const uint8_t *states = data + at;

    if (len < at || len > SET_MAX || memcmp(data, SET_MAGIC, 8)) {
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
        blocks = ldl_le_p(data + p + 12);
        p += PAGE_LEN;
        if (blocks > PAGE || blocks > (len - p) / BLOCK_LEN) {
            goto bad;
        }
        p += blocks * BLOCK_LEN;
    }
    for (uint32_t i = 0; i < npages; i++) {
        uint64_t key = ldq_le_p(data + at + 4);
        TBPage p = { .data = data + at, .states = states, .nstates = nstates, .own = own };
        TBPage *have = g_hash_table_lookup(pages, &key);
        unsigned same = 0;

        for (const TBPage *q = have; q; q = q->next) {
            same++;
        }
        if (have && same < SAME_MAX) {
            p.next = have->next;
            have->next = g_memdup2(&p, sizeof(p));
        } else if (!have) {
            g_hash_table_insert(pages, new_key(key), g_memdup2(&p, sizeof(p)));
        }
        at += PAGE_LEN + blocks_of(&p) * BLOCK_LEN;
    }
    for (uint32_t i = 0; own && i < nstates; i++) {
        uint64_t key = state_key(ldl_le_p(states + i * STATE_LEN + 8), ldq_le_p(states + i * STATE_LEN));

        if (key) {
            g_hash_table_add(seen, new_key(key));
        }
    }
    searched = 0;
    return;
bad:
    error_report("tb-trace: no blocks compiled ahead: %s is not a whole set in the ITBS1 format. One recorded before 2027 "
                 "has to be made again: docs/spikes/wasm/record.sh", from);
    g_free(data);
}

static void read_set(const char *variable, bool own)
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
    add_set((uint8_t *)data, len, own, getenv(variable));
}

static void record(TranslationBlock *tb, uint32_t page, uint64_t hash)
{
    TBRecord r = {
        .hash = hash, .state = state_key(tb->flags, tb->cs_base), .tb = tb,
        .page = page, .at = (tb->pc % PAGE) / 2,
    };

    if (recording) {
        g_array_append_val(records, r);
    }
}

static uint32_t slot_of(uint64_t ram_page)
{
    return ram_page % ARRAY_SIZE(looked_up);
}

/* The blocks of @p that ran often, or the others. @cpu has the page mapped. */
static void translate_page(CPUState *cpu, const TBPage *p, bool hot, const TranslationBlock *but)
{
    uint32_t n = blocks_of(p);
    const uint8_t *block = p->data + PAGE_LEN;

    /* A flush by a full buffer would leave from here by a longjmp. */
    if (tcg_code_size() + n * 4 * KiB + MiB > CODE_MAX) {
        return;
    }
    for (uint32_t i = 0; i < n; i++, block += BLOCK_LEN) {
        uint16_t at = lduw_le_p(block);
        const uint8_t *state = p->states + block[2] * STATE_LEN;
        TCGTBCPUState s = { .pc = (vaddr)page_of(p) * PAGE + (at & ~HOT) * 2 % PAGE, .cflags = curr_cflags(cpu) };
        TranslationBlock *tb;
        uint64_t key;

        if (!(at & HOT) == hot || block[2] >= p->nstates || s.pc % PAGE > LAST_OFFSET) {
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
            record(tb, page_of(p), hash_of(p));
        }
        if (hot) {
            tcg_wasm_instantiate_tb(tb->tc.ptr);
        }
        stats.ahead++;
    }
}

static const uint8_t *ram_page_host(uint32_t at)
{
    for (unsigned i = 0; i < ram_parts; i++) {
        if (at - ram[i].at < ram[i].pages) {
            return ram[i].host + (size_t)(at - ram[i].at) * PAGE;
        }
    }
    return NULL;
}

static void add_work(GQueue *queue, TBPage *p, uint32_t at)
{
    TBWork *w = g_new(TBWork, 1);

    *w = (TBWork){ .p = p, .at = at };
    p->done_at = at + 1;
    g_queue_push_tail(queue, w);
}

static void do_work(CPUState *cpu, GQueue *queue)
{
    g_autofree TBWork *w = g_queue_pop_head(queue);
    const uint8_t *host = ram_page_host(w->at);
    vaddr va = (vaddr)page_of(w->p) * PAGE;
    uint64_t ram_page = qemu_ram_addr_from_host((void *)host) / PAGE;
    uint32_t slot = slot_of(ram_page);

    if (queue == &hot_work) {
        if (w->p->hot_at == w->at + 1) { /* look_up_page() put it in front */
            return;
        }
        if (w->p->own && !tcg_wasm_can_preload_home()) {
            return;
        }
        w->p->hot_at = w->at + 1;
    } else if (w->p->own && w->p->hot_at != w->at + 1) {
        /* Hot blocks were skipped for room: leave looked_up clear for look_up_page(). */
        return;
    }
    /* As in tb_trace_gen(): and then it has nothing to look up. */
    qatomic_set_mb(&looked_up[slot], ram_page << 32 | (page_of(w->p) + 1));
    hashes[slot] = page_hash(host);
    if (hashes[slot] != hash_of(w->p)) {
        qatomic_set(&looked_up[slot], 0);
        return;
    }
    /* The translator reads through the TLB, and the guest may have something else there or nothing. */
    tlb_set_page(cpu, va, (hwaddr)w->at * PAGE, PAGE_READ | PAGE_EXEC, cpu_mmu_index(cpu, true), PAGE);
    translating = true;
    translate_page(cpu, w->p, queue == &hot_work, NULL);
    translating = false;
    tlb_flush_page(cpu, va);
}

static bool find_ram(Int128 start, Int128 len, const MemoryRegion *mr, hwaddr offset, void *opaque)
{
    uint64_t at = int128_get64(start) / PAGE, n = int128_get64(len) / PAGE;

    if (memory_region_is_ram((MemoryRegion *)mr) && ram_parts < ARRAY_SIZE(ram) && at + n < UINT32_MAX) {
        ram[ram_parts++] = (struct RAM){ memory_region_get_ram_ptr((MemoryRegion *)mr) + offset, at, n };
        ram_pages += n;
    }
    return false;
}

static void find_all_ram(CPUState *cpu)
{
    if (!ram_parts) {
        RCU_READ_LOCK_GUARD();
        flatview_for_each_range(address_space_to_flatview(cpu->as), find_ram, NULL);
    }
}

/* Looks for the sets' pages in the next @n of the guest's memory. */
static void search(uint32_t n)
{
    for (; n && searched < ram_pages; n--, searched++) {
        uint32_t i = 0, in = searched;
        uint64_t key;

        while (in >= ram[i].pages) {
            in -= ram[i++].pages;
        }
        key = page_hash(ram[i].host + (size_t)in * PAGE);
        for (TBPage *p = g_hash_table_lookup(pages, &key); p; p = p->next) {
            if (!p->done_at) { /* the first copy: a guest's empty pages, say, are thousands */
                add_work(&hot_work, p, ram[i].at + in);
                add_work(&work, p, ram[i].at + in);
                stats.found += blocks_of(p);
            }
        }
    }
}

void tb_trace_rest(bool rest)
{
    qatomic_set(&resting, rest);
}

bool tb_trace_idle(CPUState *cpu)
{
    int64_t t0 = get_clock();
    bool more;

    /*
     * The queues and the sets are the first CPU's: another one, an I/O processor asleep for good, has its own memory map
     * and no such pages in it. shortcut: nor does a second core of the same kind translate ahead, give each its queues
     * once a board with two is in the browser.
     */
    if (cpu != first_cpu || !pages || !g_hash_table_size(pages) || qatomic_read(&resting) || !runstate_is_running()) {
        return false;
    }
    find_all_ram(cpu);
    if (searched == ram_pages && !hot_work.length && !work.length) {
        return false;
    }
    /* Whatever wakes the guest needs the BQL, and waits no longer than one page takes. */
    bql_unlock();
    do {
        if (hot_work.length) {
            do_work(cpu, &hot_work);
            if (!hot_work.length) {
                tcg_wasm_instantiate_tb(NULL);
            }
        } else if (searched < ram_pages) {
            search(64);
        } else {
            do_work(cpu, &work);
        }
        more = hot_work.length || searched < ram_pages || work.length;
    } while (more && get_clock() - t0 < SCALE_MS);
    if (!more) {
        tcg_wasm_instantiate_tb(NULL);
    }
    stats.idle_ns += get_clock() - t0;
    bql_lock();
    return more;
}

static int64_t preloaded_at;

static void look_up_page(CPUState *cpu, TranslationBlock *tb, uint64_t hash, hwaddr pa)
{
    int64_t t0 = get_clock();

    for (TBPage *p = g_hash_table_lookup(pages, &hash); p; p = p->next) {
        if (page_of(p) != tb->pc / PAGE) {
            continue;
        }
        if (hot_work.length && t0 - preloaded_at < NANOSECONDS_PER_SECOND) {
            /*
             * The machine has just come up with nothing translated, and the guest enters hundreds of pages at once: what
             * it does not need yet would hold up its first touch. This page is the next one in an idle moment. Not for
             * longer: an app that is opened then does need them.
             */
            if (ram_page_host(pa / PAGE)) {
                TBWork *w = g_new(TBWork, 1);

                *w = (TBWork){ .p = p, .at = pa / PAGE };
                g_queue_push_head(&hot_work, w);
            }
        } else {
            translating = true;
            translate_page(cpu, p, true, tb);
            translating = false;
            if (ram_page_host(pa / PAGE)) {
                p->hot_at = pa / PAGE + 1;
                add_work(&work, p, pa / PAGE);
            }
            stats.pages_ahead++;
        }
    }
    stats.ahead_ns += get_clock() - t0;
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
        read_set("IT_TB_SET", false);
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
        record(tb, page, hashes[slot]);
        if (first && cpu == first_cpu) {
            look_up_page(cpu, tb, hashes[slot], full->phys_addr);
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
    for (const TBPage *p = g_hash_table_lookup(pages, &r->hash); p; p = p->next) {
        const uint8_t *block = p->data + PAGE_LEN, *end = block + blocks_of(p) * BLOCK_LEN;

        for (; p->own && page_of(p) == r->page && block < end; block += BLOCK_LEN) {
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
        if (have_already(r, hot) || (!hot && getenv("IT_TB_HOT"))) {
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
            stq_le_p(b + 4, r->hash);
            stl_le_p(b + 12, 0);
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

/* @soon: only finds the pages, and tb_trace_idle() goes through them. */
static void preload_work(CPUState *cpu, run_on_cpu_data soon)
{
    int64_t t0 = get_clock();
    bool now = !soon.host_int || icount_enabled(); /* an idle moment is the host's, and a run with -icount repeatable */

    init_tables();
    read_set("IT_TB_SET", false);
    read_set("IT_TB_PRELOAD", true);
    find_all_ram(cpu);
    search(UINT32_MAX);
    while (now && hot_work.length) {
        do_work(cpu, &hot_work);
    }
    while (icount_enabled() && work.length) {
        do_work(cpu, &work);
    }
    if (now) {
        tcg_wasm_instantiate_tb(NULL);
    }
    preloaded_at = get_clock();
    stats.preload_ns = preloaded_at - t0;
}

void tb_trace_preload(CPUState *cpu)
{
    if (getenv("IT_TB_PRELOAD")) {
        run_on_cpu(cpu, preload_work, RUN_ON_CPU_HOST_INT(false));
    }
}

void tb_trace_preload_soon(CPUState *cpu)
{
    if (getenv("IT_TB_PRELOAD")) {
        async_run_on_cpu(cpu, preload_work, RUN_ON_CPU_HOST_INT(!getenv("IT_TB_PRELOAD_NOW")));
    }
}

typedef struct NewSet {
    size_t len;
    uint8_t data[];
} NewSet;

static void add_new_set(CPUState *cpu, run_on_cpu_data arg)
{
    g_autofree NewSet *set = arg.host_ptr;

    init_tables();
    add_set(g_memdup2(set->data, set->len), set->len, false, "the app's set");
}

void tb_trace_add(CPUState *cpu, const void *data, size_t len)
{
    NewSet *set;

    if (len > SET_MAX) {
        error_report("tb-trace: a set of %zu bytes is refused", len);
        return;
    }
    set = g_malloc(sizeof(*set) + len);
    set->len = len;
    memcpy(set->data, data, len);
    async_run_on_cpu(cpu, add_new_set, RUN_ON_CPU_HOST_PTR(set));
}

static void forget_work(CPUState *cpu, run_on_cpu_data unused)
{
    if (records) {
        g_array_set_size(records, 0);
    }
}

void tb_trace_forget(CPUState *cpu)
{
    async_run_on_cpu(cpu, forget_work, RUN_ON_CPU_NULL);
}

void tb_trace_report(const char *label)
{
    fprintf(stderr, "spike-stat %s tb_gen=%" PRIu64 " tb_gen_ms=%.1f"
            " tb_invalidated=%" PRIu64 " found=%" PRIu64
            " preload_ms=%.1f pages_ahead=%" PRIu64 " ahead=%" PRIu64
            " ahead_ms=%.1f idle_ms=%.1f to_do=%u strange=%" PRIu64
            " code_mb=%.1f code_max_mb=%.1f flushes=%u", label,
            stats.gen, stats.gen_ns / 1e6, stats.invalidated, stats.found,
            stats.preload_ns / 1e6, stats.pages_ahead, stats.ahead,
            stats.ahead_ns / 1e6, stats.idle_ns / 1e6, hot_work.length + work.length, stats.strange, tcg_code_size() / 1e6,
            tcg_code_capacity() / 1e6, qatomic_read(&tb_ctx.tb_flush_count));
    tcg_wasm_report();
    fputc('\n', stderr);
}
