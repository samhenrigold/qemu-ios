/* Color logic op fallback helpers (hw/arm/gles-angle-draw.h):
 * all 16 OpenGL ES 1.1 logical operations, self-inverse XOR/INVERT,
 * two-pass coverage detection (including zero-color and white covered pixels),
 * and GL_COLOR_WRITEMASK channel preservation.
 *
 * SLICE:draw hw/arm/gles-angle-draw.h file
 * CFLAGS -I$ROOT/include -I$ROOT/hw/arm -framework OpenGL
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include "draw.h"

static void test_all_16_ops(void)
{
    static const uint8_t vals[] = {0x00, 0x0f, 0x3c, 0x5a, 0xa5, 0xf0, 0xff};
    for (size_t i = 0; i < sizeof(vals); i++) {
        for (size_t j = 0; j < sizeof(vals); j++) {
            uint8_t s = vals[i], d = vals[j];
            assert(gles_angle_logic_op_byte(GL_CLEAR, s, d) == 0x00);
            assert(gles_angle_logic_op_byte(GL_AND, s, d) == (uint8_t)(s & d));
            assert(gles_angle_logic_op_byte(GL_AND_REVERSE, s, d) == (uint8_t)(s & ~d));
            assert(gles_angle_logic_op_byte(GL_COPY, s, d) == s);
            assert(gles_angle_logic_op_byte(GL_AND_INVERTED, s, d) == (uint8_t)(~s & d));
            assert(gles_angle_logic_op_byte(GL_NOOP, s, d) == d);
            assert(gles_angle_logic_op_byte(GL_XOR, s, d) == (uint8_t)(s ^ d));
            assert(gles_angle_logic_op_byte(GL_OR, s, d) == (uint8_t)(s | d));
            assert(gles_angle_logic_op_byte(GL_NOR, s, d) == (uint8_t)~(s | d));
            assert(gles_angle_logic_op_byte(GL_EQUIV, s, d) == (uint8_t)~(s ^ d));
            assert(gles_angle_logic_op_byte(GL_INVERT, s, d) == (uint8_t)~d);
            assert(gles_angle_logic_op_byte(GL_OR_REVERSE, s, d) == (uint8_t)(s | ~d));
            assert(gles_angle_logic_op_byte(GL_COPY_INVERTED, s, d) == (uint8_t)~s);
            assert(gles_angle_logic_op_byte(GL_OR_INVERTED, s, d) == (uint8_t)(~s | d));
            assert(gles_angle_logic_op_byte(GL_NAND, s, d) == (uint8_t)~(s & d));
            assert(gles_angle_logic_op_byte(GL_SET, s, d) == 0xff);
            /* Self-inverse properties */
            uint8_t x = gles_angle_logic_op_byte(GL_XOR, s, d);
            assert(gles_angle_logic_op_byte(GL_XOR, s, x) == d);
            uint8_t inv = gles_angle_logic_op_byte(GL_INVERT, s, d);
            assert(gles_angle_logic_op_byte(GL_INVERT, s, inv) == d);
        }
    }
}

static void test_coverage_and_color_mask(void)
{
    /* 4 pixels:
     * 0: uncovered (pass1 = 0x00000000, pass2 = 0xffffffff)
     * 1: covered writing (0, 0, 0, 0) (pass1 = 0, pass2 = 0)
     * 2: covered writing (255, 255, 255, 255) (pass1 = 0xffffffff, pass2 = 0xffffffff)
     * 3: covered writing (0x0f, 0xf0, 0xaa, 0x55) */
    uint8_t dst[16] = {
        0x11, 0x22, 0x33, 0x44,
        0x50, 0x60, 0x70, 0x80,
        0x12, 0x34, 0x56, 0x78,
        0xaa, 0x55, 0x0f, 0xf0,
    };
    const uint8_t pass1[16] = {
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff,
        0x0f, 0xf0, 0xaa, 0x55,
    };
    const uint8_t pass2[16] = {
        0xff, 0xff, 0xff, 0xff,
        0x00, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff,
        0x0f, 0xf0, 0xaa, 0x55,
    };
    const GLboolean all_on[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};

    uint8_t buf[16];
    memcpy(buf, dst, sizeof(dst));
    gles_angle_logic_op_apply(GL_XOR, buf, pass1, pass2, 4, all_on);
    /* Pixel 0 untouched */
    assert(memcmp(buf + 0, dst + 0, 4) == 0);
    /* Pixel 1: covered with src=0 -> dst ^ 0 = dst */
    assert(memcmp(buf + 4, dst + 4, 4) == 0);
    /* Pixel 2: covered with src=0xff -> ~dst */
    assert(buf[8] == (uint8_t)~0x12 && buf[9] == (uint8_t)~0x34 &&
           buf[10] == (uint8_t)~0x56 && buf[11] == (uint8_t)~0x78);
    /* Pixel 3: dst ^ src */
    assert(buf[12] == (0xaa ^ 0x0f) && buf[13] == (0x55 ^ 0xf0) &&
           buf[14] == (0x0f ^ 0xaa) && buf[15] == (0xf0 ^ 0x55));

    /* GL_INVERT must invert pixel 1 even though src == (0,0,0,0), while leaving pixel 0 untouched */
    memcpy(buf, dst, sizeof(dst));
    gles_angle_logic_op_apply(GL_INVERT, buf, pass1, pass2, 4, all_on);
    assert(memcmp(buf + 0, dst + 0, 4) == 0);
    assert(buf[4] == (uint8_t)~0x50 && buf[5] == (uint8_t)~0x60 &&
           buf[6] == (uint8_t)~0x70 && buf[7] == (uint8_t)~0x80);

    /* Partial color writemask: only R and B updated */
    const GLboolean rb_only[4] = {GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE};
    memcpy(buf, dst, sizeof(dst));
    gles_angle_logic_op_apply(GL_SET, buf, pass1, pass2, 4, rb_only);
    assert(memcmp(buf + 0, dst + 0, 4) == 0);
    assert(buf[4] == 0xff && buf[5] == 0x60 && buf[6] == 0xff && buf[7] == 0x80);
    assert(buf[12] == 0xff && buf[13] == 0x55 && buf[14] == 0xff && buf[15] == 0xf0);
}

int main(void)
{
    test_all_16_ops();
    test_coverage_and_color_mask();
    puts("PASS: all 16 ANGLE color logic ops, 2-pass coverage mask, and color writemask");
    return 0;
}
