/* A page the guest programs reads back at its address as it was written, the image has it where its logical block lives, and
 * a kept iPod gets both again: as before, now that the browser build holds the bytes only once. Random writes, among them
 * a logical page written again and an address programmed again, against a model with two copies.
 *
 * SLICE hw/arm/ipod_touch_fmss.c define FMSS_MAX_WRITE_ENTRIES[[:space:]]
 * SLICE hw/arm/ipod_touch_fmss.c fn find_bit_index fmss_block_key fmss_key_compare ipod_touch_fmss_io_failed fmss_stop fmss_io_error
 * SLICE hw/arm/ipod_touch_fmss.c range #ifdef __EMSCRIPTEN__\n/* For the iPod kept between visits | /* Record a page programmed
 * SLICE hw/arm/ipod_touch_fmss.c fn fmss_remember_physical fmss_recall_physical
 * SLICE hw/arm/ipod_touch_fmss.c range #ifdef __EMSCRIPTEN__\n/* The image's page at HOME | static void fmss_load_page_inner(
 * SLICE hw/arm/ipod_touch_fmss.c fn fmss_store_page fmss_write_dma_read write_nand_pages
 * SLICE hw/arm/ipod_touch_fmss.c typedef FMSSPhysicalPage
 * SLICE hw/arm/ipod_touch_fmss.c fn fmss_pre_save fmss_invalid_page
 * SLICE hw/arm/ipod_touch_fmss.c range #ifdef __EMSCRIPTEN__\n#define FMSS_KEPT_HOME | static void ipod_touch_fmss_class_init(
 * PKG glib-2.0
 * CFLAGS -Wall -Wno-unused-function -Wno-comment
 * VARIANT
 * VARIANT -D__EMSCRIPTEN__
 */
#include <assert.h>
#include <errno.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define trace_event_get_state_backends(id) 0
#define TRACE_PRINTF(fn, ...) do { if (0) printf(__VA_ARGS__); } while (0)
#define NAND_BYTES_PER_PAGE 4096
#define NAND_BYTES_PER_SPARE 64
#define NAND_PAGES_PER_BLOCK 128
#define RECORD (NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE)
#define RUN_STATE_IO_ERROR 1
#define LOG_GUEST_ERROR 1
#define qemu_log_mask(...) ((void)0)
#define error_report(...) ((void)0)
#define qatomic_read(p) (*(p))
#define qatomic_set(p, value) (*(p) = (value))
static bool fmss_io_failed;
static struct { uint64_t shadowed; } fmss_stats;
typedef struct {
    char *nand_overlay, *nand_path;
    void *image;
    GTree *phys_pages;
    GHashTable *overlay_pages;
    uint32_t reg_cs_buf_addr, reg_pages_in_addr, reg_num_pages, reg_pages_out_addr, reg_page_spare_out_addr;
    uint8_t page_buffer[NAND_BYTES_PER_PAGE], page_spare_buffer[NAND_BYTES_PER_SPARE];
    bool read_clean;
} IPodTouchFMSSState;

static uint8_t memory[65536];
typedef struct { void *mr; uint64_t size; } MemoryRegionSection;
static void *get_system_memory(void) { return memory; }
static MemoryRegionSection memory_region_find(void *root, uint64_t at, size_t n)
{ return (MemoryRegionSection){ at + n <= sizeof(memory) ? memory : NULL, n }; }
static bool memory_region_is_ram(void *mr) { return mr == memory; }
static void memory_region_unref(void *mr) {}
#define int128_eq(a, b) ((a) == (b))
#define int128_make64(a) (a)
#define MEMTX_OK 0
#define MEMTXATTRS_UNSPECIFIED 0
static int address_space_memory;
static unsigned address_space_read(void *space, uint64_t at, int attrs, void *p, size_t n)
{ memcpy(p, memory + at, n); return MEMTX_OK; }
static uint32_t ldl_le_p(const void *p) { uint32_t n; memcpy(&n, p, 4); return n; }
static void qemu_system_vmstop_request_prepare(void) {}
static void qemu_system_vmstop_request(int state) { assert(0); }
static bool fmss_physical(void) { return false; }
static bool fmss_erase_on(void) { return false; }
static bool fmss_block_is_erased(IPodTouchFMSSState *s, uint32_t cs, uint32_t block) { return false; }
static bool fmss_erase_block(IPodTouchFMSSState *s, uint32_t cs, uint32_t block) { return true; }
static bool fmss_legacy_on(void) { return false; }
static bool fmss_dump_on(void) { return false; }
static bool fmss_rtrace(void) { return false; }
static void fmss_overlay_index(IPodTouchFMSSState *s) {}
static void fmss_quiesce(IPodTouchFMSSState *s) {}

/* 64 logical pages, from 100, which live in the chips' first 16 pages. Others are the FTL's own. */
#define HOMES 16
#define PAGES 96
static bool fmss_generated_layout(IPodTouchFMSSState *s, uint32_t logical, uint32_t *cs, uint32_t *page)
{
    *cs = logical % 4;
    *page = (logical - 100) / 4;
    return logical >= 100 && logical < 100 + 4 * HOMES;
}
static uint8_t image[4][PAGES][RECORD];
static int nand_image_read(void *n, unsigned chip, uint32_t page, uint8_t *record) { memcpy(record, image[chip][page], RECORD); return 0; }
static int nand_image_write(void *n, unsigned chip, uint32_t page, const uint8_t *record) { memcpy(image[chip][page], record, RECORD); return 0; }
#include "slice.h"

static uint8_t at_address[4][PAGES][RECORD], in_image[4][PAGES][RECORD];
static bool programmed[4][PAGES];

static void check(IPodTouchFMSSState *s)
{
    uint8_t data[NAND_BYTES_PER_PAGE], spare[NAND_BYTES_PER_SPARE];

    assert(!memcmp(image, in_image, sizeof(image)));
    for (unsigned cs = 0; cs < 4; cs++) {
        for (unsigned page = 0; page < PAGES; page++) {
            assert(fmss_recall_physical(s, cs, page, data, spare) == programmed[cs][page]);
            if (programmed[cs][page]) {
                assert(!memcmp(data, at_address[cs][page], sizeof(data)));
                assert(!memcmp(spare, at_address[cs][page] + sizeof(data), sizeof(spare)));
            }
        }
    }
}

static void program(IPodTouchFMSSState *s, unsigned cs, uint32_t page, uint32_t logical, uint8_t fill)
{
    uint32_t words[] = { 0x00801000 | 1u << cs, page, 0 }, addresses[] = { 1024, 3072 }, spare[3] = { logical, fill, ~fill }, home_cs, home;
    uint8_t *to = at_address[cs][page];

    memcpy(memory + 16, words, sizeof(words));
    memcpy(memory + 64, addresses, sizeof(addresses));
    memcpy(memory + 80, spare, sizeof(spare));
    memset(memory + 1024, fill, NAND_BYTES_PER_PAGE);
    memcpy(memory + 1024, &logical, 4);
    write_nand_pages(s);
    programmed[cs][page] = true;
    memcpy(to, memory + 1024, NAND_BYTES_PER_PAGE);
    memset(to + NAND_BYTES_PER_PAGE, 0, NAND_BYTES_PER_SPARE);
    memcpy(to + NAND_BYTES_PER_PAGE, spare, sizeof(spare));
    if (fmss_generated_layout(s, logical, &home_cs, &home)) {
        uint32_t clean = 0x00FF00FF;
        memcpy(in_image[home_cs][home], to, NAND_BYTES_PER_PAGE);
        memset(in_image[home_cs][home] + NAND_BYTES_PER_PAGE, 0, NAND_BYTES_PER_SPARE);
        memcpy(in_image[home_cs][home] + NAND_BYTES_PER_PAGE + 8, &clean, 4);
    }
}

int main(void)
{
    g_autoptr(GRand) random = g_rand_new_with_seed(1);
    IPodTouchFMSSState s = { .image = image, .nand_path = "image", .reg_cs_buf_addr = 16, .reg_pages_out_addr = 64,
                             .reg_page_spare_out_addr = 80 };
#ifdef __EMSCRIPTEN__
    FILE *log = tmpfile();
#endif

    s.phys_pages = g_tree_new_full(fmss_key_compare, NULL, NULL, g_free);
    for (unsigned i = 0; i < 64; i++) {     /* each once, as an app is installed */
        program(&s, i % 4, 32 + i / 4, 100 + i, i);
    }
    check(&s);
#ifdef __EMSCRIPTEN__
    assert(g_tree_nnodes(s.phys_pages) == 0);
#endif
    for (unsigned i = 0; i < 4000; i++) {
        program(&s, g_rand_int_range(random, 0, 4), g_rand_int_range(random, 0, PAGES), g_rand_int_range(random, 90, 170), i);
        if (i % 50) continue;
        check(&s);
#ifdef __EMSCRIPTEN__
        /* Kept, and loaded into another that had pages of its own: what was there, then what was written since. */
        ipod_fmss_keep_to(&s, log, i % 500 == 0);
        fmss_at_home_none();
        g_tree_remove_all(s.phys_pages);
        fmss_remember_physical(&s, 1, 40, memory, memory);
        rewind(log);
        assert(ipod_fmss_keep_from(&s, log));
        fseek(log, 0, SEEK_END);
        check(&s);
#endif
    }
#ifdef __EMSCRIPTEN__
    fmss_pre_save(&s);      /* a saved state, which has the bytes of every page */
    assert(g_hash_table_size(fmss_at_home) == 0);
    check(&s);
    fclose(log);
#endif
    return 0;
}
