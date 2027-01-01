/* In the browser a read whose pages are still on their way leaves the guest running: the transfer begins when they are
 * there, and the program started meanwhile ends after it. A machine that stops has no read under way: a saved iPod would
 * lack its data, and the guest would wait for it for good.
 *
 * SLICE hw/arm/ipod_touch_fmss.c define FMSS_CHIPS|FMSS_CHIP_BLOCKS
 * SLICE hw/arm/ipod_touch_fmss.c fn find_bit_index fmss_block_key fmss_go fmss_transfer_co
 * SLICE hw/arm/ipod_touch_fmss.c range #ifdef __EMSCRIPTEN__\n/*\n * The page fetches | static void ipod_touch_fmss_write(
 * PKG glib-2.0
 * CFLAGS -D__EMSCRIPTEN__ -Wno-comment -Wno-dollar-in-identifier-extension
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define NAND_PAGES_PER_BLOCK 128
#define FMSS_STATUS_CLEAN 1
#define FMSS_STATUS_DONE 2
#define EMSCRIPTEN_KEEPALIVE
#define MAIN_THREAD_ASYNC_EM_ASM(code, cs, page) (wanted++, wanted_cs = (cs), wanted_page = (page))
#define qatomic_read(p) (*(p))
#define coroutine_fn
#define LOG_GUEST_ERROR 0
#define qemu_log_mask(...) ((void)0)
#define QEMU_CLOCK_REALTIME 0
#define QEMU_CLOCK_VIRTUAL 1
#define AIO_WAIT_WHILE(ctx, cond) assert(!(cond))
typedef int RunState;
typedef struct { bool pending; } QEMUTimer;
typedef struct {
    void *image;
    GTree *phys_pages;
    uint32_t reg_num_pages, reg_pages_in_addr, reg_cs_buf_addr, reg_cs_status;
    bool read_clean, transferring, go_pending, waits;
    uint32_t transfer_op, transfer_next;
    QEMUTimer *wait_timer, *completion_timer;
} IPodTouchFMSSState;
static GHashTable *fmss_at_home;
static int wanted, wanted_cs, wanted_page, reads, writes;
static uint32_t pages[2], chips[2];
static int64_t qemu_clock_get_ms(int clock) { return 0; }
static int64_t qemu_clock_get_ns(int clock) { return 0; }
static void timer_mod(QEMUTimer *t, int64_t at) { t->pending = true; }
static void timer_del(QEMUTimer *t) { t->pending = false; }
static void aio_wait_kick(void) {}
static void fmss_run_script(IPodTouchFMSSState *s) {}
static void read_nand_pages(IPodTouchFMSSState *s) { reads++; }
static void write_nand_pages(IPodTouchFMSSState *s) { writes++; }
static bool fmss_read_dma_word(uint32_t at, uint32_t *word)
{
    *word = at >= 0x100 ? chips[(at - 0x100) / 4] : pages[at / 4];
    return true;
}
typedef struct { void (*fn)(void *); void *arg; } Coroutine;
static Coroutine co;
static Coroutine *qemu_coroutine_create(void (*fn)(void *), void *arg) { co = (Coroutine){ fn, arg }; return &co; }
static void qemu_coroutine_enter(Coroutine *c) { c->fn(c->arg); }
#include "slice.h"

static void arrive(uint32_t cs, uint32_t page)
{
    uint32_t at = cs * 4096 * 128 + page;
    fmss_here[at / 8] |= 1 << at % 8;
}

int main(void)
{
    QEMUTimer wait = { 0 }, completion = { 0 };
    IPodTouchFMSSState s = { .image = &s, .reg_num_pages = 2, .reg_cs_buf_addr = 0x100, .wait_timer = &wait, .completion_timer = &completion };

    pages[0] = 7; chips[0] = 1 << 0;
    pages[1] = 524287; chips[1] = 1 << 3;       /* the last page of the last chip */
    fmss_transfer(&s, 0xa01);                   /* a page that doesn't say what it has: as ever */
    assert(reads == 1 && !s.transferring);

    assert(!fmss_pages_here(2 * 4096 * 128) && fmss_pages_here(4 * 4096 * 128));
    arrive(0, 7);
    fmss_transfer(&s, 0xa01);
    assert(reads == 1 && s.transferring && wanted == 1 && wanted_cs == 3 && wanted_page == 524287 && wait.pending);
    s.go_pending = true;                        /* what the register's write does, while the transfer is under way */
    fmss_look_again(&s);
    assert(reads == 1 && wanted == 1 && wait.pending && !completion.pending);
    arrive(3, 524287);
    fmss_look_again(&s);
    assert(reads == 2 && !s.transferring && !s.waits && !wait.pending && completion.pending);

    fmss_transfer(&s, 0xa01);                   /* all there: at once */
    assert(reads == 3 && wanted == 1);
    fmss_transfer(&s, 0xa02);                   /* a write lacks nothing */
    assert(writes == 1);

    pages[1] = 9;
    fmss_waiting = &s;
    fmss_transfer(&s, 0xa01);
    assert(fmss_awaits_page() && reads == 3);
    fmss_vm_state(&s, true, 0);
    assert(reads == 3);
    fmss_vm_state(&s, false, 0);                /* a stop: the read ends before anything is saved */
    assert(reads == 4 && !s.transferring && !fmss_awaits_page() && !wait.pending);
    fmss_transfer(&s, 0xa01);
    fmss_quiesce(&s);
    assert(reads == 5 && !s.transferring);

    s.phys_pages = g_tree_new((GCompareFunc)g_direct_equal);
    fmss_at_home = g_hash_table_new(NULL, NULL);
    g_hash_table_add(fmss_at_home, fmss_block_key(3, 9));       /* programmed in this visit: in memory */
    fmss_transfer(&s, 0xa01);
    assert(reads == 6);
    puts("the guest goes on while a page is on its way: ok");
    return 0;
}
