/* Wide and smooth line quad expansion helpers (hw/arm/gles-angle-draw.h):
 * segment indexing for GL_LINES/GL_LINE_STRIP/GL_LINE_LOOP, screen-space
 * perpendicular expansion, near-plane clipping, depth preservation, matrix
 * helpers, and ES 2.0 vertex-shader offset wrapping.
 *
 * SLICE:draw hw/arm/gles-angle-draw.h file
 * CFLAGS -I$ROOT/include -I$ROOT/hw/arm -framework OpenGL
 * PKG glib-2.0
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include <OpenGL/OpenGL.h>
#include "draw.h"

static void test_segment_topology(void)
{
    uint32_t i0, i1;
    assert(gles_angle_is_line_mode(GL_LINES));
    assert(gles_angle_is_line_mode(GL_LINE_STRIP));
    assert(gles_angle_is_line_mode(GL_LINE_LOOP));
    assert(!gles_angle_is_line_mode(GL_TRIANGLES));
    assert(!gles_angle_is_line_mode(GL_POINTS));

    assert(gles_angle_line_segments(GL_LINES, 5) == 2);
    gles_angle_line_segment_indices(GL_LINES, 5, 1, &i0, &i1);
    assert(i0 == 2 && i1 == 3);

    assert(gles_angle_line_segments(GL_LINE_STRIP, 4) == 3);
    gles_angle_line_segment_indices(GL_LINE_STRIP, 4, 2, &i0, &i1);
    assert(i0 == 2 && i1 == 3);

    assert(gles_angle_line_segments(GL_LINE_LOOP, 4) == 4);
    gles_angle_line_segment_indices(GL_LINE_LOOP, 4, 3, &i0, &i1);
    assert(i0 == 3 && i1 == 0);

    assert(gles_angle_line_segments(GL_LINE_STRIP, 1) == 0);
    assert(gles_angle_line_segments(GL_LINE_LOOP, 1) == 0);
}

static void test_quad_clip_and_perp(void)
{
    float outA[4], outB[4], tA, tB, perp[2];

    /* Horizontal line in 100x200 viewport -> perpendicular is +Y with NDC step 2/200 = 0.01/px */
    float hA[4] = {-0.5f, 0.0f, 0.25f, 1.0f};
    float hB[4] = { 0.5f, 0.0f, 0.75f, 1.0f};
    assert(gles_angle_line_quad_clip(hA, hB, 100.0f, 200.0f, outA, outB, &tA, &tB, perp));
    assert(fabsf(tA - 0.0f) < 1e-6f && fabsf(tB - 1.0f) < 1e-6f);
    assert(fabsf(perp[0]) < 1e-6f && fabsf(perp[1] - 0.01f) < 1e-6f);
    /* Expanded clip corners preserve exact z/w depth! */
    float hw = 4.0f;
    float cornerA[4] = {outA[0] + perp[0] * hw * outA[3],
                        outA[1] + perp[1] * hw * outA[3],
                        outA[2], outA[3]};
    assert(fabsf(cornerA[2] / cornerA[3] - 0.25f) < 1e-6f);

    /* Diagonal line in non-square 200x100 viewport: dx_scr = 100, dy_scr = 50 */
    float dA[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float dB[4] = {1.0f, 1.0f, 0.0f, 1.0f};
    assert(gles_angle_line_quad_clip(dA, dB, 200.0f, 100.0f, NULL, NULL, NULL, NULL, perp));
    /* Perpendicular in screen space must be orthogonal to (100, 50) and unit length in pixels */
    float px = perp[0] * 100.0f, py = perp[1] * 50.0f;
    assert(fabsf(px * 100.0f + py * 50.0f) < 1e-4f);
    assert(fabsf(hypotf(px, py) - 1.0f) < 1e-5f);

    /* Endpoint A behind near plane (z + w < 0): clipped exactly to z + w = 0 */
    float behindA[4] = {-1.0f, 0.0f, -2.0f, 1.0f}; /* dA = -1 */
    float frontB[4]  = { 1.0f, 0.0f,  0.0f, 1.0f}; /* dB = +1 -> tA = 0.5 */
    assert(gles_angle_line_quad_clip(behindA, frontB, 100.0f, 100.0f, outA, outB, &tA, &tB, perp));
    assert(fabsf(tA - 0.5f) < 1e-6f && fabsf(tB - 1.0f) < 1e-6f);
    assert(fabsf(outA[2] + outA[3]) < 1e-5f);
    assert(fabsf(outA[0]) < 1e-5f);

    /* Both endpoints behind near plane -> rejected */
    float behindB[4] = {1.0f, 0.0f, -3.0f, 1.0f};
    assert(!gles_angle_line_quad_clip(behindA, behindB, 100.0f, 100.0f, outA, outB, &tA, &tB, perp));

    /* Zero-length segment -> rejected */
    assert(!gles_angle_line_quad_clip(hA, hA, 100.0f, 100.0f, outA, outB, &tA, &tB, perp));
}

static void test_matrices(void)
{
    /* Perspective frustum projection (column-major) */
    float n = 1.0f, f = 100.0f;
    float proj[16] = {
        2.0f, 0, 0, 0,
        0, 1.5f, 0, 0,
        0, 0, -(f + n) / (f - n), -1.0f,
        0, 0, -2.0f * f * n / (f - n), 0,
    };
    float inv[16];
    assert(gles_angle_invert4x4(proj, inv));
    for (unsigned c = 0; c < 4; c++) {
        float e[4] = {c == 0, c == 1, c == 2, c == 3}, t[4], r[4];
        gles_angle_mat4_mul_vec4(proj, e, t);
        gles_angle_mat4_mul_vec4(inv, t, r);
        for (unsigned i = 0; i < 4; i++) {
            assert(fabsf(r[i] - e[i]) < 1e-4f);
        }
    }

    float singular[16] = {0};
    assert(!gles_angle_invert4x4(singular, inv));

    /* Non-uniform scale (2, 4, 1) -> inverse-transpose scales normals by (0.5, 0.25, 1) */
    float scale[16] = {
        2, 0, 0, 0,
        0, 4, 0, 0,
        0, 0, 1, 0,
        5, 6, 7, 1,
    };
    float invtr[9];
    gles_angle_mat3_invtr(scale, invtr);
    assert(fabsf(invtr[0] - 0.5f) < 1e-6f);
    assert(fabsf(invtr[4] - 0.25f) < 1e-6f);
    assert(fabsf(invtr[8] - 1.0f) < 1e-6f);
}

static void test_vertex_glsl_wrapper(void)
{
    const char *src =
        "#version 100\n"
        "#extension GL_APPLE_clip_distance : enable\n"
        "attribute vec2 pos;\n"
        "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
    g_autofree char *wrapped = gles_angle_line_vertex_glsl(src);
    /* #version and #extension must remain before our injected declarations */
    const char *ext = strstr(wrapped, "#extension");
    const char *attr = strstr(wrapped, "attribute highp vec2 qemu_line_offset;");
    const char *apply = strstr(wrapped, "gl_Position.xy+=qemu_line_offset*gl_Position.w;");
    assert(ext && attr && apply);
    assert(ext < attr && attr < apply);
}

int main(void)
{
    test_segment_topology();
    test_quad_clip_and_perp();
    test_matrices();
    test_vertex_glsl_wrapper();
    puts("PASS: ANGLE wide/smooth line quad geometry, near-plane clipping, matrix inverse, and ES2 shader wrapper");
    return 0;
}
