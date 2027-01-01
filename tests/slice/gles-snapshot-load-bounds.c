/* A GL snapshot is input to the load like any other, so the load takes nothing the live bridge would have refused:
 *
 * - A twiddled ARGB1555 surface ('s551') binds only square, a power of two, its stride two bytes a pixel and not
 *   window-ordered: gles_surface_upload's twiddle indexes a w * h run from the x and y bits up to w, so a restored
 *   64x4 surface read 22 times past its pixels at the first draw. The load refuses what the bind refuses.
 * - A shader source or an attribute or uniform name cut off by the blob's end failed the load (srbytes sets
 *   r->bad), but went on to GL first as a NULL string: glShaderSource, glBindAttribLocation and
 *   glGetUniformLocation read it. The load stops at the cut instead.
 *
 * SLICE hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray | /* ---- per-context GL state
 * SLICE include/hw/arm/guest-services/gles.h define GLES_SURFACE_
 * SLICE:surface hw/arm/gles-host.c range uint32_t base, stride, width, height, format, uv, uvstride; | #define GLES_SURFACE_SNAP_BYTES
 * SLICE hw/arm/gles-host.c fn gles_surface_bpp gles_glsl_table gles_uloc_table gles_uloc_map
 * SLICE hw/arm/gles-host-snapshot.c.inc fn snap_surface_ok
 * SLICE hw/arm/gles-host-snapshot.c.inc range typedef struct { char *name; GLenum type; GLint at; bool valued; | /* All objects of the namespace current
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

typedef unsigned GLenum, GLuint;
typedef int GLint;
typedef float GLfloat;
typedef char GLchar;
typedef uint64_t ram_addr_t;
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5

typedef struct { GHashTable *glsl, *uloc; uint32_t glsl_next; } GLESGroup;
static struct { GLESGroup *group; GHashTable *glsl, *uloc; uint32_t glsl_next; } gh;

/* GL, as far as the load calls it: every string it is handed must be one. */
static GLuint names;
static unsigned linked_now, linked_when_asked;
static GLuint glCreateShader(GLenum type) { (void)type; return ++names; }
static GLuint glCreateProgram(void) { return ++names; }
static void glShaderSource(GLuint sh, int count, const GLchar *const *s, const GLint *len)
{
    (void)sh; (void)len;
    assert(count == 1 && s[0]);
}
static void glCompileShader(GLuint sh) { (void)sh; }
static void glAttachShader(GLuint pr, GLuint sh) { (void)pr; (void)sh; }
static void glDeleteShader(GLuint sh) { assert(sh <= names); }
static void glBindAttribLocation(GLuint pr, GLuint loc, const GLchar *name) { (void)pr; (void)loc; assert(name); }
static void glUseProgram(GLuint pr) { (void)pr; }
static GLint glGetUniformLocation(GLuint pr, const GLchar *name) { (void)pr; assert(name); linked_when_asked = linked_now; return 0; }
static void gles_link_program(GLuint pr) { (void)pr; linked_now++; }
static void gles_fetch_link(GLuint pr) { (void)pr; }
static void snap_set_uniform(GLint loc, GLenum type, const GLfloat *v) { (void)loc; (void)type; (void)v; }

typedef struct {
#include "surface.h"
#include "slice.h"

static bool surface_ok(uint32_t format, uint32_t w, uint32_t h, uint32_t stride, bool window)
{
    GLESSurface s = { .base = 0x10000000, .stride = stride, .width = w, .height = h, .format = format,
                      .target = GL_TEXTURE_2D, .window = window };
    return snap_surface_ok(&s);
}

/* Loads a glsl table of these words, which end inside a run the last one says is 100 bytes long. */
static void truncated(const uint32_t *words, size_t n)
{
    SnapR r = { (const uint8_t *)words, n * 4, 0, false };
    snap_get_glsl(&r);
    assert(r.bad);
}
#define TRUNCATED(...) truncated((const uint32_t[]){ __VA_ARGS__ }, sizeof((uint32_t[]){ __VA_ARGS__ }) / 4)

int main(void)
{
    const uint32_t s551 = GLES_SURFACE_ARGB1555_TWIDDLED;
    assert(surface_ok(s551, 64, 64, 128, false));
    assert(!surface_ok(s551, 64, 4, 128, false));
    assert(!surface_ok(s551, 4, 64, 8, false));
    assert(!surface_ok(s551, 48, 48, 96, false));
    assert(!surface_ok(s551, 64, 64, 256, false));
    assert(!surface_ok(s551, 64, 64, 128, true));
    /* The plain formats keep their rectangles. */
    assert(surface_ok(GLES_SURFACE_ARGB1555, 64, 4, 128, false));
    assert(surface_ok(GLES_SURFACE_BGRA32, 320, 480, 1280, true));

    /* next, count, then: guest, 0, type, source (a shader), or guest, 1, shaders, linked, attributes, uniforms */
    TRUNCATED(1, 1, 5, 0, 0x8B31, 100);
    TRUNCATED(1, 1, 6, 1, 1, 0x8B31, 100);
    TRUNCATED(1, 1, 7, 1, 0, 0, 1, 100);
    TRUNCATED(1, 1, 8, 1, 0, 1, 0, 1, 100);

    /* Every program is linked before the first is asked about: asking waits for it, and a browser links them together. */
    const uint32_t two[] = { 1, 2, 7, 1, 0, 1, 0, 1, 4, 0x75, 0x1406, 0, 64, [13 + 16] = 8, 1, 0, 1, 0, 0 };
    SnapR r = { (const uint8_t *)two, sizeof(two), 0, false };
    linked_now = 0;
    snap_get_glsl(&r);
    assert(!r.bad && linked_when_asked == 2);
    return 0;
}
