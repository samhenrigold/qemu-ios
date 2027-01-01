/* A luminance texture of a state saved on the Mac is red alone there and grey in the browser: Real Racing 2's track map
 * came back red.
 * SLICE hw/arm/gles-host-webgl.c range enum { BASE_RGBA | \n
 * SLICE hw/arm/gles-host-webgl.c fn base_format to_rgba
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef int GLint, GLsizei;
typedef unsigned GLenum;
enum { GL_UNSIGNED_BYTE = 0x1401, GL_ALPHA = 0x1906, GL_RGB, GL_RGBA, GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_BGRA_EXT = 0x80E1,
       GL_RGB8_OES = 0x8051, GL_RGBA4_OES = 0x8056, GL_RGB5_A1_OES, GL_RGBA8_OES, GL_RGB565_OES = 0x8D62,
       GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033, GL_UNSIGNED_SHORT_5_5_5_1, GL_UNSIGNED_SHORT_5_6_5 = 0x8363 };
#define ROUND_UP(n, d) (((n) + (d) - 1) / (d) * (d))
#define lduw_le_p(p) ((p)[0] | (p)[1] << 8)
#include "slice.h"

int main(void)
{
    static const uint8_t saved[] = { 200, 0, 0, 90 };
    g_autofree uint8_t *la = to_rgba(base_format(0x8045), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 1, saved);
    g_autofree uint8_t *color = to_rgba(base_format(GL_RGBA), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 1, saved);

    assert(la[0] == 200 && la[1] == 200 && la[2] == 200 && la[3] == 90);
    assert(!memcmp(color, saved, 4));
    return 0;
}
