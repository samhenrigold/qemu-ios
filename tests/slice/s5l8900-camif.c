/* The S5L8900's camera interface from memory to memory, set up as iPhone OS 2.2.1's AppleH1CamIn does for a movie frame:
 * planar to packed, planar turned clockwise, and packed to half-size BGRA.
 *
 * SLICE hw/arm/s5l8900_camif.c range typedef struct S5L8900CamIfState | static uint64_t cam_read
 * SLICE hw/arm/s5l8900_camif.c fn cam_write
 * PKG glib-2.0
 */
#include <glib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int SysBusDevice, MemoryRegion, qemu_irq;
typedef uint64_t hwaddr;
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ROUND_UP(n, d) (DIV_ROUND_UP(n, d) * (d))
#define extract32(v, at, n) ((uint32_t)(v) >> (at) & ((1u << (n)) - 1))
#define MEMTXATTRS_UNSPECIFIED 0
#define MEMTX_OK 0
#define trace_s5l8900_camif_transfer(...) ((void)0)
#define qemu_set_irq(irq, level) ((irq) = (level))
static void stw_le_p(void *p, unsigned v) { ((uint8_t *)p)[0] = v; ((uint8_t *)p)[1] = v >> 8; }
static unsigned lduw_le_p(const void *p) { return ((const uint8_t *)p)[0] | ((const uint8_t *)p)[1] << 8; }
static int address_space_memory;
static uint8_t ram[0x1000];
static int address_space_rw(void *as, hwaddr a, int attrs, void *p, size_t n, bool write)
{
    assert(a >= 0x08000000 && a + n <= 0x08000000 + sizeof(ram));
    memcpy(write ? ram + (a - 0x08000000) : p, write ? p : ram + (a - 0x08000000), n);
    return MEMTX_OK;
}
#include "slice.h"

enum { SRC = 0x08000100, CB = 0x08000200, CR = 0x08000300, OUT = 0x08000400, OUT_CB = 0x08000500, OUT_CR = 0x08000600 };

/* A 4x2 source at SRC, and the rest as the driver leaves it. */
static void source(S5L8900CamIfState *s, const CamPath *p, unsigned bytes, unsigned skip)
{
    uint32_t *r = s->regs, *src = r + p->src / 4;
    memset(s, 0, sizeof(*s));
    src[0] = SRC;
    src[1] = CB;
    src[2] = CR;
    src[3] = SRC + (4 * bytes + skip) + 4 * bytes;
    src[6] = skip;
    r[p->width / 4] = 4;
    r[p->dst / 4] = OUT;
    r[p->dst / 4 + 4] = OUT_CB;
    r[p->dst / 4 + 8] = OUT_CR;
}

int main(void)
{
    S5L8900CamIfState s;
    static const uint8_t luma[2][6] = { { 16, 32, 48, 64, 99, 99 }, { 80, 96, 112, 128, 99, 99 } };
    memcpy(ram + 0x100, luma, sizeof(luma));
    memcpy(ram + 0x200, (uint8_t[]){ 10, 20 }, 2);
    memcpy(ram + 0x300, (uint8_t[]){ 30, 40 }, 2);

    /* 'y420' to '2vuy' through the codec path, two pixels skipped after each row of either. */
    source(&s, &cam_paths[0], 1, 2);
    s.regs[0x48 / 4] = 0x40040002;
    s.regs[0x4c / 4] = 2;
    s.regs[0x130 / 4] = 2;
    cam_write(&s, 0xfc, 0xa9, 4);
    assert(!memcmp(ram + 0x400, (uint8_t[]){ 10, 16, 30, 32, 20, 48, 40, 64 }, 8));
    assert(!memcmp(ram + 0x40c, (uint8_t[]){ 10, 80, 30, 96, 20, 112, 40, 128 }, 8));
    assert(s.irq && s.regs[0x64 / 4] == 0x1000 && !s.regs[0xb8 / 4] && !(s.regs[0xfc / 4] & 1));
    cam_write(&s, 0x08, 0x30, 4);       /* AppleH1CamIn's acknowledgment */
    assert(!s.irq && !s.regs[0x64 / 4]);

    /* The same turned clockwise through the preview path, as the panel's video window wants it: 2 wide, 4 high. */
    source(&s, &cam_paths[1], 1, 2);
    s.regs[0x9c / 4] = 0x00042002;
    cam_write(&s, 0x128, 0xa9, 4);
    assert(!memcmp(ram + 0x400, (uint8_t[]){ 80, 16, 96, 32, 112, 48, 128, 64 }, 8));
    assert(ram[0x500] == 10 && ram[0x501] == 20 && ram[0x600] == 30 && ram[0x601] == 40);
    assert(s.irq && s.regs[0xb8 / 4] == 0x1000);

    /* '2vuy' red and white halves to one row of two 'BGRA' pixels. */
    static const uint8_t packed[8] = { 90, 81, 240, 81, 128, 235, 128, 235 };
    memcpy(ram + 0x100, packed, 8);
    memcpy(ram + 0x108, packed, 8);
    source(&s, &cam_paths[0], 2, 0);
    s.regs[0x48 / 4] = 0x60020001;
    s.regs[0x58 / 4] = 0x5000;
    cam_write(&s, 0xfc, 0x20a9, 4);
    for (unsigned c = 0; c < 8; c++) {
        static const uint8_t bgra[8] = { 0, 0, 255, 255, 255, 255, 255, 255 };
        assert(ABS(ram[0x400 + c] - bgra[c]) <= 2);
    }

    /* A source that ends before it starts is refused, and still answered. */
    source(&s, &cam_paths[0], 1, 0);
    s.regs[0xe0 / 4] = SRC - 0x40;
    s.regs[0x48 / 4] = 0x40040002;
    memset(ram + 0x400, 0xa5, 16);
    cam_write(&s, 0xfc, 0xa9, 4);
    assert(ram[0x400] == 0xa5 && s.irq);
    puts("PASS: s5l8900 camif: planar to packed, turned, scaled to BGRA, refusal");
    return 0;
}
