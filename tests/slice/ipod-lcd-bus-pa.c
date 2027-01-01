/* Where a frame is in memory when the display is behind an IOMMU: the browser build looks its picture up by that, and by the
 * bus address found none, so the iPod touch 3G's panel stood still.
 *
 * SLICE hw/arm/ipod_touch_lcd.c fn lcd_bus_pa
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t hwaddr;
typedef struct { hwaddr (*xlate)(void *opaque, uint32_t va, unsigned sid); void *xlate_opaque; } IPodTouchLCDState;
#include "slice.h"

static hwaddr pages[4];
static hwaddr xlate(void *opaque, uint32_t va, unsigned sid)
{
    hwaddr page = pages[va >> 12 & 3];
    return page == (hwaddr)-1 ? page : page + (va & 0xfff);
}

int main(void)
{
    IPodTouchLCDState direct = { 0 }, mapped = { .xlate = xlate };

    assert(lcd_bus_pa(&direct, 0xf700010, 0x3000) == 0xf700010);
    for (int i = 0; i < 4; i++) pages[i] = 0x4f700000 + i * 0x1000;
    assert(lcd_bus_pa(&mapped, 0x10, 0x3000) == 0x4f700010);
    pages[3] = 0x41000000;
    assert(lcd_bus_pa(&mapped, 0x10, 0x3000) == (hwaddr)-1);    /* its last 16 bytes are elsewhere */
    assert(lcd_bus_pa(&mapped, 0x10, 0x2ff0) == 0x4f700010);
    pages[0] = -1;
    assert(lcd_bus_pa(&mapped, 0x10, 4) == (hwaddr)-1);
    puts("PASS: a frame behind an IOMMU is found in memory, or said not to be in one piece");
    return 0;
}
