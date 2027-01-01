/* A snapshot saves each texture level as the RGBA bytes glGetTexImage reads back, and the load uploads them as an
 * RGBA texture the guest can sample and read. A level GL can't read as RGBA (a depth texture: the guest's
 * glTexImage2D with GL_DEPTH_COMPONENT) leaves the buffer as it was, and it was heap the host never wrote: the
 * restored guest got stale host memory as pixels. The buffer starts zeroed, so such a level comes back black.
 *
 * SLICE hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray | /* ---- per-context GL state
 * SLICE hw/arm/gles-host-snapshot.c.inc define SNAP_SCAN_GAP
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c range static GHashTable *gles_texture_names; | static void gles_texture_named(
 * SLICE hw/arm/gles-host-snapshot.c.inc fn snap_scan_textures snap_put_textures
 * CFLAGS -framework OpenGL
 * PKG glib-2.0
 */
#define GL_SILENCE_DEPRECATION
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static bool snap_put_packed(void *w, GLuint name, GLenum target, unsigned level, GLint wd, GLint ht) { return false; }
#include "slice.h"

int main(void)
{
    CGLPixelFormatAttribute attrs[] = { kCGLPFAAccelerated, 0 };
    CGLPixelFormatObj pf;
    GLint count;
    CGLContextObj ctx;
    assert(!CGLChoosePixelFormat(attrs, &pf, &count));
    assert(!CGLCreateContext(pf, NULL, &ctx));
    CGLDestroyPixelFormat(pf);
    assert(!CGLSetCurrentContext(ctx));

    /* 32x32 depth: 4096 bytes read back, as many as ASan fills a fresh allocation with 0xbe. */
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, 32, 32, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, NULL);
    assert(glGetError() == GL_NO_ERROR);

    SnapW w = { g_byte_array_new() };
    snap_put_textures(&w);
    SnapR r = { w.b->data, w.b->len, 0, false };
    assert(sr32(&r) == 1 && sr32(&r) == tex && sr32(&r) == GL_TEXTURE_2D);
    for (int k = 0; k < 6; k++) sr32(&r);
    assert(sr32(&r) == 1 && sr32(&r) == 32 && sr32(&r) == 32);
    sr32(&r);
    uint32_t len;
    const uint8_t *px = srbytes(&r, &len);
    assert(px && len == 32 * 32 * 4);
    for (uint32_t i = 0; i < len; i++) assert(px[i] == 0);
    assert(sr32(&r) == 0 && !r.bad && r.off == r.n);
    g_byte_array_free(w.b, true);
    return 0;
}
