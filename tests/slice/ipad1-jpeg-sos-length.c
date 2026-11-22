/* The JPEG block's header pass reads a scan header's component selectors only from inside its segment. An SOS
 * marker's length counts its own two bytes, the component count, two bytes a component and three more; one shorter
 * (2, at the end of the stream the guest hands over) was read anyway, up to seven bytes past the guest's stream in
 * the host buffer it was copied into. It is refused as a corrupt stream.
 *
 * SLICE hw/arm/s5l8920_jpeg.c range static const uint8_t zigzag | /* ---- the block
 * PKG glib-2.0
 */
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <glib.h>
#include "slice.h"

/* SOI, an 8-bit 16x16 SOF0 of `ncomp` components, then an SOS of length `sos` that ends the stream. */
static bool parse(unsigned ncomp, unsigned sos)
{
    uint8_t head[] = { 0xff, 0xd8, 0xff, 0xc0, 0, 8 + 3 * ncomp, 8, 0, 16, 0, 16, ncomp,
                       1, 0x11, 0, 2, 0x11, 0, 3, 0x11, 0 };
    size_t sof = 12 + 3 * ncomp, n = sof + 4;
    uint8_t *p = g_malloc(n);   /* exactly the stream: ASan sees a read past it */
    memcpy(p, head, sof);
    memcpy(p + sof, (uint8_t[]){ 0xff, 0xda, sos >> 8, sos & 0xff }, 4);
    JpegFrame f;
    bool ok = jpeg_parse(p, n, &f);
    g_free(p);
    return ok;
}

int main(void)
{
    assert(!parse(1, 2));
    assert(!parse(3, 2));
    return 0;
}
