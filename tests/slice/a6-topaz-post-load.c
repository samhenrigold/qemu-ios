/* A restored VXE encoder holds its counts and picture size to what the command FIFO and SETVIDEO allow, or the load
 * fails: a source_count past 8 got past provide-source's == 8 test and wrote sources[] beyond its end, a
 * command_count past 64 drove topaz_commands' memmove past commands[], and a width and height SETVIDEO refuses
 * sized topaz_encode's picture buffer (w * h * 3 / 2, which a large enough pair wraps).
 *
 * SLICE hw/arm/img_topaz.c define TOPAZ_
 * SLICE hw/arm/img_topaz.c range struct IMGTopazState { | static bool topaz_dma
 * SLICE hw/arm/img_topaz.c fn topaz_irq topaz_post_load
 * CFLAGS -I$ROOT/hw/arm
 * PKG glib-2.0
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <glib.h>
#include "img_topaz_h264.h"
void topaz_h264_free(TopazH264 *s) { (void)s; }
typedef int SysBusDevice, MemoryRegion, qemu_irq;
typedef struct IMGTopazState IMGTopazState;
static void qemu_set_irq(int line, int level) { (void)line; (void)level; }
#include "slice.h"

static IMGTopazState s;

static int load(uint32_t commands, uint32_t sources, uint32_t w, uint32_t h)
{
    s.command_count = commands;
    s.source_count = sources;
    s.width = w;
    s.height = h;
    return topaz_post_load(&s, 2);
}

int main(void)
{
    assert(load(0, 0, 0, 0) == 0);
    assert(load(64, 8, 1280, 720) == 0 && s.force_idr);
    assert(load(65, 0, 0, 0) == -EINVAL);
    assert(load(0, 9, 0, 0) == -EINVAL);
    assert(load(0, 0, 4098, 720) == -EINVAL);
    assert(load(0, 0, 1280, 0xfffffffe) == -EINVAL);
    assert(load(0, 0, 1279, 720) == -EINVAL);
    assert(load(0, 0, 1280, 0) == -EINVAL);
    return 0;
}
