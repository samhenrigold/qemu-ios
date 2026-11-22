/* The S5L8900 FMC's multi-page read walks the ADM's page list by an index the guest advances (a FIFO pop at a
 * page boundary) and FMDNUM, which the guest can rewrite: popping past the list's 512 entries and then inside a
 * page indexed pages_to_read beyond its end, a host word read as a page number (UBSan's bounds check sees it).
 * SLICE:types include/hw/arm/s5l8900_fmc.h define FMC_
 * SLICE:types include/hw/arm/s5l8900_fmc.h typedef S5L8900FMCState
 * SLICE hw/arm/s5l8900_fmc.c fn fmc_fifo_pop
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef int SysBusDevice, MemoryRegion, qemu_irq, NANDImage;
#define OBJECT_DECLARE_SIMPLE_TYPE(a, b)
#define LOG_GUEST_ERROR 0
#define qemu_log_mask(...) ((void)0)
#include "types.h"
static unsigned buffered;
static uint32_t last_page;
static int fmc_active_bank(S5L8900FMCState *s) { return 0; }
void s5l8900_fmc_set_bank(S5L8900FMCState *s, uint32_t bank) {}
static void s5l8900_fmc_buffer_page(S5L8900FMCState *s, uint32_t page)
{
    buffered++;
    last_page = page;
}
#include "slice.h"

int main(void)
{
    S5L8900FMCState *s = calloc(1, sizeof *s);
    s->cmd = FMC_CMD_READ;
    s->reading_multiple_pages = true;
    s->cur_bank_reading = -1;
    for (unsigned i = 0; i < FMC_MAX_LIST; i++) s->pages_to_read[i] = 1000 + i;
    /* every pop at a page boundary takes the next list entry, the list's last included */
    for (unsigned i = 0; i < FMC_MAX_LIST; i++) {
        s->fmdnum = FMC_BYTES_PER_PAGE;
        fmc_fifo_pop(s);
        assert(buffered == i + 1 && last_page == 1000 + i);
    }
    /* past the list nothing is read, however often the guest pops there or wherever FMDNUM then points */
    for (unsigned i = 0; i < 3 * FMC_MAX_LIST; i++) {
        s->fmdnum = FMC_BYTES_PER_PAGE;
        assert(fmc_fifo_pop(s) == 0);
    }
    s->fmdnum = 4;
    fmc_fifo_pop(s);
    assert(buffered == FMC_MAX_LIST && s->cur_bank_reading == FMC_MAX_LIST);
    free(s);
    puts("PASS: the FMC's multi-page read stays inside the ADM's page list");
}
