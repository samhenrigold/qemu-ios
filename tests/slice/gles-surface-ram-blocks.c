/* A surface's pages are re-armed for write tracking all at once however scattered, since each time walks every TLB
 * entry (the iPad 3's 3,072-page screen took most of a core), but one RAM block at a time: RAM blocks can lie back to back in the RAM offsets, and physmem's clear asserts its range
 * inside one block. A guest that maps DRAM's last page and the next block's first at consecutive addresses and binds
 * a surface over them aborted the host at the next draw that sampled it.
 *
 * SLICE hw/arm/gles-host.c fn gles_surface_changed
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <glib.h>

#define TARGET_PAGE_BITS 12
#define TARGET_PAGE_SIZE (1u << TARGET_PAGE_BITS)
#define DIRTY_MEMORY_VGA 0
typedef uint64_t ram_addr_t;
typedef struct {
    unsigned npages;
    uint64_t gen;
    ram_addr_t pages[4];
} GLESSurface;
static uint64_t *gles_page_gen, gles_gen;
static size_t gles_page_gen_len;

/* Two blocks back to back: [0, 32 pages) and [32 pages, 64 pages). Every page dirty. */
#define BLOCK ((ram_addr_t)32 * TARGET_PAGE_SIZE)
static ram_addr_t gles_ram_block(ram_addr_t ram, ram_addr_t *start)
{
    *start = ram < BLOCK ? 0 : BLOCK;
    return *start + BLOCK;
}
static bool physical_memory_get_dirty_flag(ram_addr_t addr, unsigned client) { return true; }
static unsigned clears;
static void physical_memory_clear_dirty_pages(const ram_addr_t *pages, unsigned n, unsigned client)
{
    ram_addr_t a, b;

    for (unsigned i = 1; i < n; i++) {
        assert(gles_ram_block(pages[0], &a) == gles_ram_block(pages[i], &b));   /* as physmem asserts */
    }
    clears++;
}
#include "slice.h"

int main(void)
{
    /* Two pages of each block, one contiguous span of offsets: two runs. */
    GLESSurface s = { .npages = 4, .pages = { BLOCK - 2 * TARGET_PAGE_SIZE, BLOCK - TARGET_PAGE_SIZE, BLOCK,
                                              BLOCK + TARGET_PAGE_SIZE } };
    assert(gles_surface_changed(&s) && clears == 2);
    /* Inside one block it is still one. */
    clears = 0;
    for (unsigned i = 0; i < 4; i++) s.pages[i] = TARGET_PAGE_SIZE * (4 + i);
    assert(gles_surface_changed(&s) && clears == 1);
    /* Nor does it matter where in the block they are. */
    clears = 0;
    for (unsigned i = 0; i < 4; i++) s.pages[i] = TARGET_PAGE_SIZE * (30 - 7 * i);
    assert(gles_surface_changed(&s) && clears == 1);
    g_free(gles_page_gen);
    return 0;
}
