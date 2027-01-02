/* ANGLE stores RGBA drawables as BGRA so presents copy rows instead of CPU-swizzling RGBA->BGRA,
 * while RGB565 drawables stay RGB and tex_meta still records GL_RGBA for framebuffer fetch copies.
 *
 * SLICE:key hw/arm/gles-host.c fn gles_level_key
 * SLICE:fmt hw/arm/gles-host.c range /* The drawable's texels: | /* The physical LCD remains portrait.
 * SLICE:storage hw/arm/gles-host.c fn gles_drawable_storage
 * SLICE:tex hw/arm/gles-host-angle.c.inc fn gles_angle_tex_image_2d gles_angle_tex_meta_set gles_angle_rect_sized gles_angle_TexImage2D
 * CFLAGS -DGLES_HOST_ANGLE=1 -I$ROOT/include
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef unsigned int GLenum;
typedef int GLint;
typedef unsigned int GLuint;
typedef int GLsizei;
typedef unsigned char GLboolean;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NO_ERROR 0
#define GL_INVALID_VALUE 0x0501
#define GL_OUT_OF_MEMORY 0x0505
#define GL_UNSIGNED_BYTE 0x1401
#define GL_ALPHA 0x1906
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_LUMINANCE 0x1909
#define GL_LUMINANCE_ALPHA 0x190A
#define GL_BGRA_EXT 0x80E1
#define GL_BGRA GL_BGRA_EXT
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_LINEAR 0x2601
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_RENDERBUFFER_EXT 0x8D41
#define GL_RENDERBUFFER_BINDING_EXT 0x8CA7
#define GL_FRAMEBUFFER_BINDING_EXT 0x8CA6
#define GL_FRAMEBUFFER_EXT 0x8D40
#define GL_COLOR_ATTACHMENT0_EXT 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_EXT 0x8CD5
#define GLES_FB_MAX 4096
#define GLES_CHARGE_DRAWABLE 3

#include "key.h"
#include "fmt.h"

typedef struct {
    GLsizei w, h;
    GLint ifmt;
} GLESAngleTexMeta;

typedef struct {
    GLuint rect[8];
    GHashTable *rect_size;
    GHashTable *tex_meta;
} FakeAngleCtx;

static FakeAngleCtx angle_ctx;
static FakeAngleCtx *angle_current = &angle_ctx;

static unsigned gles_angle_unit(void) { return 0; }
static const void *gles_angle_unpack(GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px)
{
    (void)w; (void)h; (void)fmt; (void)type;
    return px;
}

static GLuint bound_tex = 0, bound_fb = 0;
static GLuint next_private = 0x40000000u;

static struct {
    GLint ifmt;
    GLenum fmt;
    GLenum type;
    GLsizei w, h;
    int calls;
} raw_tex;

static void raw_glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                             GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    (void)target; (void)level; (void)border; (void)pixels;
    raw_tex.ifmt = ifmt;
    raw_tex.fmt = fmt;
    raw_tex.type = type;
    raw_tex.w = w;
    raw_tex.h = h;
    raw_tex.calls++;
}

static void glBindTexture(GLenum target, GLuint tex)
{
    (void)target;
    bound_tex = tex;
}

static void glGetIntegerv(GLenum pname, GLint *v)
{
    if (pname == GL_TEXTURE_BINDING_2D) *v = (GLint)bound_tex;
    else if (pname == GL_FRAMEBUFFER_BINDING_EXT) *v = (GLint)bound_fb;
    else *v = 0;
}

#define glTexImage2D raw_glTexImage2D
#define GLES_ANGLE_ON_RECT(target, call) do { GLenum t_ = (target); call; } while (0)
#include "tex.h"
#undef glTexImage2D
#define glTexImage2D gles_angle_TexImage2D

static struct {
    bool drawable_announced;
    uint32_t drawable_width, drawable_height;
    bool drawable_rgb;
    GLuint tex, depth, fbo;
    uint8_t *readback;
    size_t readback_size;
    bool iosurface, fb_dirty, depth_cleared_this_frame;
} gh;

static void gles_refuse(const char *fmt, ...) { (void)fmt; }
static int64_t gles_reject(GLenum err) { (void)err; return -1; }
static bool gles_charge_drawable(uint32_t w, uint32_t h, uint64_t *old)
{
    (void)w; (void)h;
    if (old) *old = 0;
    return true;
}
static GHashTable *gles_charge_table(bool per_ctx) { (void)per_ctx; return NULL; }
static gpointer gles_charge_key(unsigned k, uint32_t o, unsigned t, unsigned l)
{
    (void)k; (void)o; (void)t; (void)l;
    return NULL;
}
static bool gles_charge(GHashTable *t, gpointer k, uint64_t b, uint64_t *o)
{
    (void)t; (void)k; (void)b; (void)o;
    return true;
}
static void gles_texture_begin(void) {}
static GLboolean glIsTexture(GLuint n) { (void)n; return GL_FALSE; }
static GLboolean glIsFramebufferEXT(GLuint n) { (void)n; return GL_FALSE; }
static GLuint gles_private_name(GLboolean (*is_fn)(GLuint)) { (void)is_fn; return ++next_private; }
static void glTexParameteri(GLenum t, GLenum p, GLint v) { (void)t; (void)p; (void)v; }
static void glBindFramebufferEXT(GLenum t, GLuint fb) { (void)t; bound_fb = fb; }
static void glFramebufferTexture2DEXT(GLenum t, GLenum a, GLenum tt, GLuint tx, GLint l)
{
    (void)t; (void)a; (void)tt; (void)tx; (void)l;
}
static GLenum glCheckFramebufferStatusEXT(GLenum t) { (void)t; return GL_FRAMEBUFFER_COMPLETE_EXT; }
static GLenum glGetError(void) { return GL_NO_ERROR; }
static void glDeleteTextures(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glDeleteRenderbuffersEXT(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glDeleteFramebuffersEXT(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
static void glBindRenderbufferEXT(GLenum t, GLuint rb) { (void)t; (void)rb; }
static void gles_drawable_depth_stencil(void) {}

#include "storage.h"

int main(void)
{
    angle_ctx.rect_size = g_hash_table_new(g_direct_hash, g_direct_equal);
    angle_ctx.tex_meta = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

    /* RGBA drawable on ANGLE must allocate BGRA storage to avoid CPU swizzle on present,
     * while tex_meta retains GL_RGBA so framebuffer fetch glCopyTexImage2D sees an ES-valid format. */
    assert(GLES_DRAWABLE_FORMAT == GL_BGRA);
    assert(gles_drawable_storage(2048, 1536, false) == 0);
    assert(raw_tex.calls == 1);
    assert(raw_tex.w == 2048 && raw_tex.h == 1536);
    assert(raw_tex.ifmt == GL_BGRA_EXT && raw_tex.fmt == GL_BGRA_EXT && raw_tex.type == GL_UNSIGNED_BYTE);
    GLESAngleTexMeta *m = g_hash_table_lookup(angle_ctx.tex_meta, gles_level_key(gh.tex, 0));
    assert(m != NULL && m->w == 2048 && m->h == 1536 && m->ifmt == GL_RGBA);

    /* RGB565 drawable must stay GL_RGB (no alpha). */
    assert(gles_drawable_storage(320, 480, true) == 0);
    assert(raw_tex.calls == 2);
    assert(raw_tex.ifmt == GL_RGB && raw_tex.fmt == GL_RGB && raw_tex.type == GL_UNSIGNED_BYTE);

    g_free(gh.readback);
    g_hash_table_destroy(angle_ctx.rect_size);
    g_hash_table_destroy(angle_ctx.tex_meta);
    puts("PASS: ANGLE RGBA drawable uses BGRA storage with GL_RGBA tex_meta; RGB565 stays GL_RGB");
    return 0;
}
