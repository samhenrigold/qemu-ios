/* ANGLE snapshot save/restore of unattachable texture formats (GL_ALPHA, GL_LUMINANCE,
 * GL_LUMINANCE_ALPHA, plus GL_RGB, GL_BGRA_EXT, GL_R8, GL_RG8) and ES 1.1 multi-level
 * mipmaps (explicit levels, glGenerateMipmapOES, and GL_GENERATE_MIPMAP).
 *
 * Uses a faithful in-memory OpenGL ES mock enforcing real ANGLE/ES rules:
 *   - FBO color attachment is INCOMPLETE for GL_ALPHA/GL_LUMINANCE/GL_LUMINANCE_ALPHA;
 *   - ES 1.1 glFramebufferTexture2DOES refuses level > 0;
 *   - glTexImage2D refuses mismatched internalformat/format for unsized ES formats;
 *   - glTexSubImage2D enforces format match (BGRA only into BGRA);
 *   - ES 3.0 shared context texelFetch draw path reads (bound_tex, BASE_LEVEL) into an
 *     RGBA8 renderbuffer for glReadPixels.
 *
 * SLICE:level hw/arm/gles-host.c fn gles_level_key
 * SLICE:angle hw/arm/gles-host-angle.c.inc fn gles_angle_effective_ifmt gles_angle_tex_meta_gen_mips gles_angle_GenerateMipmap gles_angle_tex_meta_set gles_angle_tex_meta_es1_auto_mip gles_angle_rect_sized gles_angle_TexImage2D gles_angle_TexSubImage2D gles_angle_CopyTexImage2D
 * SLICE:snapbase hw/arm/gles-host-snapshot.c.inc define SNAP_SCAN_GAP
 * SLICE:snapbase hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray | /* ---- per-context GL state
 * SLICE:snaptex hw/arm/gles-host-snapshot.c.inc fn snap_scan_textures snap_angle_compile snap_angle_link snap_angle_reader_init snap_angle_reader_read snap_angle_reader_destroy snap_put_textures snap_upload_texture snap_get_textures
 * CFLAGS -DGLES_HOST_ANGLE=1 -Wno-unused-variable
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NO_ERROR 0
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_INVALID_OPERATION 0x0502
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_GENERATE_MIPMAP 0x8191
#define GL_TEXTURE_BASE_LEVEL 0x813C
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_REPEAT 0x2901
#define GL_SCISSOR_TEST 0x0C11
#define GL_BLEND 0x0BE2
#define GL_DEPTH_TEST 0x0B71
#define GL_STENCIL_TEST 0x0B90
#define GL_CULL_FACE 0x0B44
#define GL_ALPHA 0x1906
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_LUMINANCE 0x1909
#define GL_LUMINANCE_ALPHA 0x190A
#define GL_ALPHA8 0x803C
#define GL_LUMINANCE8 0x8040
#define GL_LUMINANCE8_ALPHA8 0x8045
#define GL_RGB8 0x8051
#define GL_RGBA8 0x8058
#define GL_RGBA4 0x8056
#define GL_RGB5_A1 0x8057
#define GL_BGRA_EXT 0x80E1
#define GL_RED 0x1903
#define GL_RG 0x8227
#define GL_R8 0x8229
#define GL_RG8 0x822B
#define GL_FRAMEBUFFER_EXT 0x8D40
#define GL_RENDERBUFFER_EXT 0x8D41
#define GL_COLOR_ATTACHMENT0_EXT 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_EXT 0x8CD5
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT 0x8CD6
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GLES_PRIVATE_NAME 0x40000000u
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

typedef struct { GLsizei w, h; GLint ifmt; } GLESAngleTexMeta;
typedef struct GLESAngleContext {
    unsigned refs;
    bool es2;
    uint8_t active_unit;
    GLuint rect[8];
    GHashTable *rect_size;
    GHashTable *tex_meta;
    /* per-context bindings */
    GLuint bound_tex2d, bound_fbo, bound_rb, bound_prog;
    GLint vp[4];
    GLenum err;
} *CGLContextObj;

static CGLContextObj angle_current;
static int helper_contexts_live;
static GHashTable *gles_texture_names;
static void gles_texture_named(GLuint name)
{
    if (!gles_texture_names) gles_texture_names = g_hash_table_new(g_direct_hash, g_direct_equal);
    if (name) g_hash_table_add(gles_texture_names, GUINT_TO_POINTER(name));
}
static struct { GHashTable *table; } gles_tex_charge;
static bool gles_charge_texture(GLenum target, unsigned level, uint64_t bytes)
{ (void)target; (void)level; (void)bytes; return true; }
static void gles_unpack_tight(void) {}
static bool gles_angle_es2(void) { return angle_current && angle_current->es2; }
#define gles_fixed_host() (!gles_angle_es2())
static unsigned gles_angle_unit(void) { return angle_current ? angle_current->active_unit : 0; }

#include "level.h"

/* ---- faithful in-memory OpenGL ES mock ----------------------------------- */
typedef struct {
    GLsizei w, h;
    GLint ifmt;
    uint8_t *px;    /* stored in ES format bytes: 1, 2, 3, or 4 Bpp */
} MockLevel;

typedef struct {
    GLuint name;
    GLint min_f, mag_f, wrap_s, wrap_t, gen_mip, base_lvl, max_lvl;
    MockLevel lvl[13];
} MockTex;

typedef struct {
    GLuint name;
    GLsizei w, h;
    GLenum ifmt;
    uint8_t *px;    /* RGBA8 */
} MockRB;

typedef struct {
    GLuint name;
    bool is_rb;
    GLuint obj;
    GLint lvl;
    bool bad;
} MockFBO;

static GHashTable *mock_tex, *mock_rb, *mock_fbo;
static GLuint mock_next_id = 100;
static int mock_draw_reads;

static void mock_level_clear(MockLevel *l) { g_free(l->px); memset(l, 0, sizeof(*l)); }
static void mock_tex_free(gpointer p)
{
    MockTex *t = p;
    for (int i = 0; i < 13; i++) mock_level_clear(&t->lvl[i]);
    g_free(t);
}
static void mock_rb_free(gpointer p) { MockRB *r = p; g_free(r->px); g_free(r); }

static void mock_reset_store(void)
{
    if (mock_tex) g_hash_table_destroy(mock_tex);
    if (mock_rb) g_hash_table_destroy(mock_rb);
    if (mock_fbo) g_hash_table_destroy(mock_fbo);
    mock_tex = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, mock_tex_free);
    mock_rb = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, mock_rb_free);
    mock_fbo = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    if (angle_current) {
        g_hash_table_remove_all(angle_current->tex_meta);
        g_hash_table_remove_all(angle_current->rect_size);
        angle_current->bound_tex2d = 0;
        angle_current->bound_fbo = 0;
        angle_current->bound_rb = 0;
    }
    if (gles_texture_names) g_hash_table_remove_all(gles_texture_names);
}

static size_t mock_bpp(GLenum fmt)
{
    switch (fmt) {
    case GL_ALPHA: case GL_LUMINANCE: case GL_RED: return 1;
    case GL_LUMINANCE_ALPHA: case GL_RG: return 2;
    case GL_RGB: return 3;
    case GL_RGBA: case GL_BGRA_EXT: return 4;
    default: return 0;
    }
}

static bool mock_pair_ok(GLint ifmt, GLenum fmt)
{
    switch (ifmt) {
    case GL_ALPHA: return fmt == GL_ALPHA;
    case GL_LUMINANCE: return fmt == GL_LUMINANCE;
    case GL_LUMINANCE_ALPHA: return fmt == GL_LUMINANCE_ALPHA;
    case GL_RGB: return fmt == GL_RGB;
    case GL_RGBA: return fmt == GL_RGBA;
    case GL_BGRA_EXT: return fmt == GL_BGRA_EXT;
    case GL_R8: return gles_angle_es2() && fmt == GL_RED;
    case GL_RG8: return gles_angle_es2() && fmt == GL_RG;
    case GL_RGB8: return gles_angle_es2() && fmt == GL_RGB;
    case GL_RGBA8: return gles_angle_es2() && fmt == GL_RGBA;
    default: return false;
    }
}

static bool mock_fbo_attachable(GLint ifmt)
{
    switch (ifmt) {
    case GL_RGBA: case GL_RGBA8: case GL_RGB: case GL_RGB8:
    case GL_BGRA_EXT: case GL_R8: case GL_RG8:
        return true;
    default:
        /* GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA are NOT FBO-attachable on ANGLE! */
        return false;
    }
}

static void mock_expand_rgba(const MockLevel *l, uint8_t *out)
{
    size_t n = (size_t)l->w * l->h;
    for (size_t i = 0; i < n; i++) {
        uint8_t *d = out + i * 4;
        switch (l->ifmt) {
        case GL_ALPHA:
            d[0] = 0; d[1] = 0; d[2] = 0; d[3] = l->px[i]; break;
        case GL_LUMINANCE:
            d[0] = d[1] = d[2] = l->px[i]; d[3] = 255; break;
        case GL_LUMINANCE_ALPHA:
            d[0] = d[1] = d[2] = l->px[i * 2]; d[3] = l->px[i * 2 + 1]; break;
        case GL_RGB: case GL_RGB8:
            d[0] = l->px[i * 3]; d[1] = l->px[i * 3 + 1]; d[2] = l->px[i * 3 + 2]; d[3] = 255; break;
        case GL_BGRA_EXT:
            d[0] = l->px[i * 4 + 2]; d[1] = l->px[i * 4 + 1]; d[2] = l->px[i * 4]; d[3] = l->px[i * 4 + 3]; break;
        case GL_R8:
            d[0] = l->px[i]; d[1] = 0; d[2] = 0; d[3] = 255; break;
        case GL_RG8:
            d[0] = l->px[i * 2]; d[1] = l->px[i * 2 + 1]; d[2] = 0; d[3] = 255; break;
        default:
            memcpy(d, l->px + i * 4, 4); break;
        }
    }
}

static MockTex *mock_get_tex(GLuint name, bool create)
{
    MockTex *t = name ? g_hash_table_lookup(mock_tex, GUINT_TO_POINTER(name)) : NULL;
    if (!t && create && name) {
        t = g_new0(MockTex, 1);
        t->name = name;
        t->min_f = GL_NEAREST_MIPMAP_NEAREST;
        t->mag_f = GL_LINEAR;
        t->wrap_s = t->wrap_t = GL_REPEAT;
        t->max_lvl = 1000;
        g_hash_table_insert(mock_tex, GUINT_TO_POINTER(name), t);
    }
    return t;
}

static void mock_downsample(MockTex *t, GLint max_lvl)
{
    MockLevel *l0 = &t->lvl[0];
    if (!l0->px || l0->w <= 0 || l0->h <= 0) return;
    size_t bpp = mock_bpp(l0->ifmt == GL_RGBA8 ? GL_RGBA : l0->ifmt == GL_RGB8 ? GL_RGB :
                          l0->ifmt == GL_R8 ? GL_RED : l0->ifmt == GL_RG8 ? GL_RG : (GLenum)l0->ifmt);
    GLsizei w = l0->w, h = l0->h;
    for (GLint lv = 1; lv < 13; lv++) {
        mock_level_clear(&t->lvl[lv]);
        if ((w == 1 && h == 1) || lv > max_lvl) continue;
        GLsizei pw = w, ph = h;
        w = MAX(w / 2, 1); h = MAX(h / 2, 1);
        const uint8_t *src = t->lvl[lv - 1].px;
        uint8_t *dst = g_malloc((size_t)w * h * bpp);
        for (GLsizei y = 0; y < h; y++) {
            for (GLsizei x = 0; x < w; x++) {
                GLsizei sx = MIN(x * 2, pw - 1), sy = MIN(y * 2, ph - 1);
                memcpy(dst + ((size_t)y * w + x) * bpp, src + ((size_t)sy * pw + sx) * bpp, bpp);
            }
        }
        t->lvl[lv] = (MockLevel){ w, h, l0->ifmt, dst };
    }
}

static bool gles_angle_create(CGLContextObj share, bool es2, CGLContextObj *out)
{
    CGLContextObj c = g_new0(struct GLESAngleContext, 1);
    c->refs = 1;
    c->es2 = es2;
    c->rect_size = share ? g_hash_table_ref(share->rect_size) : g_hash_table_new(g_direct_hash, g_direct_equal);
    c->tex_meta = share ? g_hash_table_ref(share->tex_meta)
                        : g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    if (share) helper_contexts_live++;
    *out = c;
    return true;
}
static int CGLSetCurrentContext(CGLContextObj c) { angle_current = c; return 0; }
static void CGLReleaseContext(CGLContextObj c)
{
    if (--c->refs) return;
    if (angle_current == c) angle_current = NULL;
    g_hash_table_unref(c->rect_size);
    g_hash_table_unref(c->tex_meta);
    g_free(c);
    helper_contexts_live--;
}

static GLenum glGetError(void)
{
    GLenum e = angle_current ? angle_current->err : GL_NO_ERROR;
    if (angle_current) angle_current->err = GL_NO_ERROR;
    return e;
}
static void glFinish(void) {}
static GLboolean glIsTexture(GLuint name) { return g_hash_table_contains(mock_tex, GUINT_TO_POINTER(name)); }
static void glActiveTexture(GLenum tex) { if (angle_current) angle_current->active_unit = (uint8_t)(tex - GL_TEXTURE0); }
static void glBindTexture(GLenum target, GLuint name)
{
    if (!angle_current) return;
    if (target == GL_TEXTURE_RECTANGLE_ARB) {
        angle_current->rect[angle_current->active_unit] = name;
        if (name) mock_get_tex(name, true);
    } else {
        angle_current->bound_tex2d = name;
        if (name) mock_get_tex(name, true);
    }
}
static GLint gles_angle_rect_begin(void)
{
    GLint old = angle_current->bound_tex2d;
    angle_current->bound_tex2d = angle_current->rect[angle_current->active_unit];
    return old;
}
#define GLES_ANGLE_ON_RECT(target, call) do { \
    if ((target) == GL_TEXTURE_RECTANGLE_ARB && angle_current) { \
        GLint old_ = gles_angle_rect_begin(); GLenum t_ = GL_TEXTURE_2D; call; \
        angle_current->bound_tex2d = old_; \
    } else { GLenum t_ = (target); call; } \
} while (0)

static void glGetIntegerv(GLenum p, GLint *v)
{
    if (p == GL_TEXTURE_BINDING_2D) *v = angle_current ? (GLint)angle_current->bound_tex2d : 0;
    else if (p == GL_PACK_ALIGNMENT) *v = 4;
    else *v = 0;
}
static void glPixelStorei(GLenum p, GLint v) { (void)p; (void)v; }
static void glTexParameteri(GLenum target, GLenum p, GLint v)
{
    GLuint name = target == GL_TEXTURE_RECTANGLE_ARB ? angle_current->rect[angle_current->active_unit] : angle_current->bound_tex2d;
    MockTex *t = mock_get_tex(name, false);
    if (!t) return;
    if (p == GL_TEXTURE_MAX_LEVEL && !gles_angle_es2()) return;
    switch (p) {
    case GL_TEXTURE_MIN_FILTER: t->min_f = v; break;
    case GL_TEXTURE_MAG_FILTER: t->mag_f = v; break;
    case GL_TEXTURE_WRAP_S: t->wrap_s = v; break;
    case GL_TEXTURE_WRAP_T: t->wrap_t = v; break;
    case GL_GENERATE_MIPMAP: t->gen_mip = v; break;
    case GL_TEXTURE_BASE_LEVEL: t->base_lvl = v; break;
    case GL_TEXTURE_MAX_LEVEL: t->max_lvl = v; break;
    }
}
static void glGetTexParameteriv(GLenum target, GLenum p, GLint *v)
{
    GLuint name = target == GL_TEXTURE_RECTANGLE_ARB ? angle_current->rect[angle_current->active_unit] : angle_current->bound_tex2d;
    MockTex *t = mock_get_tex(name, false);
    if (!t) { *v = 0; return; }
    if (p == GL_TEXTURE_MAX_LEVEL && !gles_angle_es2()) { *v = 1000; return; }
    switch (p) {
    case GL_TEXTURE_MIN_FILTER: *v = t->min_f; break;
    case GL_TEXTURE_MAG_FILTER: *v = t->mag_f; break;
    case GL_TEXTURE_WRAP_S: *v = t->wrap_s; break;
    case GL_TEXTURE_WRAP_T: *v = t->wrap_t; break;
    case GL_GENERATE_MIPMAP: *v = t->gen_mip; break;
    case GL_TEXTURE_BASE_LEVEL: *v = t->base_lvl; break;
    case GL_TEXTURE_MAX_LEVEL: *v = t->max_lvl; break;
    default: *v = 0; break;
    }
}
static const void *gles_angle_unpack(GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px)
{ (void)w; (void)h; (void)fmt; (void)type; return px; }

static void mock_raw_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    (void)target; (void)border; (void)type;
    MockTex *t = mock_get_tex(angle_current->bound_tex2d, false);
    if (!t || level < 0 || level >= 13 || !mock_pair_ok(ifmt, fmt)) {
        angle_current->err = GL_INVALID_OPERATION;
        return;
    }
    mock_level_clear(&t->lvl[level]);
    if (w <= 0 || h <= 0) return;
    size_t n = (size_t)w * h * mock_bpp(fmt);
    t->lvl[level] = (MockLevel){ w, h, ifmt, g_malloc0(n) };
    if (pixels) memcpy(t->lvl[level].px, pixels, n);
    if (level == 0 && !gles_angle_es2() && t->gen_mip) mock_downsample(t, 12);
}
static void gles_angle_tex_image_2d(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                    GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    mock_raw_TexImage2D(target, level, ifmt, w, h, border, fmt, type, pixels);
}
static void mock_raw_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                   GLenum fmt, GLenum type, const void *pixels)
{
    (void)target; (void)type;
    MockTex *t = mock_get_tex(angle_current->bound_tex2d, false);
    if (!t || level < 0 || level >= 13 || !t->lvl[level].px || !mock_pair_ok(t->lvl[level].ifmt, fmt)) {
        angle_current->err = GL_INVALID_OPERATION;
        return;
    }
    size_t bpp = mock_bpp(fmt);
    MockLevel *l = &t->lvl[level];
    for (GLsizei r = 0; r < h; r++) {
        memcpy(l->px + ((size_t)(y + r) * l->w + x) * bpp, (const uint8_t *)pixels + (size_t)r * w * bpp, (size_t)w * bpp);
    }
}
static void mock_raw_CopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                                    GLsizei w, GLsizei h, GLint border)
{
    (void)target; (void)border;
    MockFBO *fb = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    MockTex *src_t = (fb && !fb->is_rb) ? mock_get_tex(fb->obj, false) : NULL;
    MockTex *dst_t = mock_get_tex(angle_current->bound_tex2d, false);
    assert(src_t && src_t->lvl[fb->lvl].px && dst_t);
    g_autofree uint8_t *rgba = g_malloc((size_t)src_t->lvl[fb->lvl].w * src_t->lvl[fb->lvl].h * 4);
    mock_expand_rgba(&src_t->lvl[fb->lvl], rgba);
    size_t bpp = mock_bpp(ifmt);
    g_autofree uint8_t *buf = g_malloc((size_t)w * h * bpp);
    for (GLsizei r = 0; r < h; r++) {
        for (GLsizei c = 0; c < w; c++) {
            const uint8_t *s = rgba + ((size_t)(y + r) * src_t->lvl[fb->lvl].w + (x + c)) * 4;
            uint8_t *d = buf + ((size_t)r * w + c) * bpp;
            if (ifmt == GL_LUMINANCE) d[0] = s[0];
            else if (ifmt == GL_ALPHA) d[0] = s[3];
            else if (ifmt == GL_LUMINANCE_ALPHA) { d[0] = s[0]; d[1] = s[3]; }
            else memcpy(d, s, bpp);
        }
    }
    mock_raw_TexImage2D(GL_TEXTURE_2D, level, (GLint)ifmt, w, h, 0, ifmt, GL_UNSIGNED_BYTE, buf);
}
static void glGenerateMipmap(GLenum target)
{
    assert(target == GL_TEXTURE_2D);
    MockTex *t = mock_get_tex(angle_current->bound_tex2d, false);
    if (t) mock_downsample(t, t->max_lvl);
}
static void glGenerateMipmapOES(GLenum target)
{
    assert(target == GL_TEXTURE_2D);
    MockTex *t = mock_get_tex(angle_current->bound_tex2d, false);
    if (t) mock_downsample(t, 12);
}

static void glGenFramebuffersEXT(GLsizei n, GLuint *ids)
{
    for (GLsizei i = 0; i < n; i++) {
        GLuint id = mock_next_id++;
        MockFBO *f = g_new0(MockFBO, 1); f->name = id;
        g_hash_table_insert(mock_fbo, GUINT_TO_POINTER(id), f);
        ids[i] = id;
    }
}
static void glDeleteFramebuffersEXT(GLsizei n, const GLuint *ids)
{ for (GLsizei i = 0; i < n; i++) g_hash_table_remove(mock_fbo, GUINT_TO_POINTER(ids[i])); }
static void glBindFramebufferEXT(GLenum t, GLuint id) { (void)t; angle_current->bound_fbo = id; }
static void glFramebufferTexture2DEXT(GLenum t, GLenum a, GLenum tt, GLuint obj, GLint lvl)
{
    (void)t; (void)a; (void)tt;
    MockFBO *f = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    if (!f) return;
    if (obj && lvl > 0 && !gles_angle_es2()) {
        angle_current->err = GL_INVALID_VALUE;
        f->bad = true;
        return;
    }
    f->is_rb = false; f->obj = obj; f->lvl = lvl; f->bad = false;
}
static void glGenRenderbuffersEXT(GLsizei n, GLuint *ids)
{
    for (GLsizei i = 0; i < n; i++) {
        GLuint id = mock_next_id++;
        MockRB *r = g_new0(MockRB, 1); r->name = id;
        g_hash_table_insert(mock_rb, GUINT_TO_POINTER(id), r);
        ids[i] = id;
    }
}
static void glDeleteRenderbuffersEXT(GLsizei n, const GLuint *ids)
{ for (GLsizei i = 0; i < n; i++) g_hash_table_remove(mock_rb, GUINT_TO_POINTER(ids[i])); }
static void glBindRenderbufferEXT(GLenum t, GLuint id) { (void)t; angle_current->bound_rb = id; }
static void glRenderbufferStorageEXT(GLenum t, GLenum ifmt, GLsizei w, GLsizei h)
{
    (void)t;
    MockRB *r = g_hash_table_lookup(mock_rb, GUINT_TO_POINTER(angle_current->bound_rb));
    assert(r && ifmt == GL_RGBA8);
    g_free(r->px); r->w = w; r->h = h; r->ifmt = ifmt;
    r->px = g_malloc0((size_t)w * h * 4);
}
static void glFramebufferRenderbufferEXT(GLenum t, GLenum a, GLenum rt, GLuint obj)
{
    (void)t; (void)a; (void)rt;
    MockFBO *f = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    if (!f) return;
    f->is_rb = true; f->obj = obj; f->lvl = 0; f->bad = false;
}
static GLenum glCheckFramebufferStatusEXT(GLenum t)
{
    (void)t;
    MockFBO *f = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    if (!f || f->bad || !f->obj) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    if (f->is_rb) {
        MockRB *r = g_hash_table_lookup(mock_rb, GUINT_TO_POINTER(f->obj));
        return (r && r->px) ? GL_FRAMEBUFFER_COMPLETE_EXT : GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    }
    MockTex *tx = mock_get_tex(f->obj, false);
    if (!tx || f->lvl < 0 || f->lvl >= 13 || !tx->lvl[f->lvl].px) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    return mock_fbo_attachable(tx->lvl[f->lvl].ifmt) ? GL_FRAMEBUFFER_COMPLETE_EXT : GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
}
static void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *out)
{
    (void)x; (void)y; (void)type;
    assert(fmt == GL_RGBA);
    MockFBO *f = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    assert(f && !f->bad && f->obj);
    if (f->is_rb) {
        MockRB *r = g_hash_table_lookup(mock_rb, GUINT_TO_POINTER(f->obj));
        assert(r && r->w == w && r->h == h && r->px);
        memcpy(out, r->px, (size_t)w * h * 4);
    } else {
        MockTex *tx = mock_get_tex(f->obj, false);
        assert(tx && tx->lvl[f->lvl].px && tx->lvl[f->lvl].w == w && tx->lvl[f->lvl].h == h);
        mock_expand_rgba(&tx->lvl[f->lvl], out);
    }
}
static GLuint glCreateShader(GLenum type) { (void)type; return mock_next_id++; }
static void glShaderSource(GLuint sh, GLsizei n, const char *const *s, const GLint *l) { (void)sh; (void)n; (void)s; (void)l; }
static void glCompileShader(GLuint sh) { (void)sh; }
static void glGetShaderiv(GLuint sh, GLenum p, GLint *v) { (void)sh; *v = (p == GL_COMPILE_STATUS); }
static void glDeleteShader(GLuint sh) { (void)sh; }
static GLuint glCreateProgram(void) { return mock_next_id++; }
static void glAttachShader(GLuint p, GLuint s) { (void)p; (void)s; }
static void glLinkProgram(GLuint p) { (void)p; }
static void glGetProgramiv(GLuint p, GLenum pm, GLint *v) { (void)p; *v = (pm == GL_LINK_STATUS); }
static void glDeleteProgram(GLuint p) { (void)p; }
static void glUseProgram(GLuint p) { angle_current->bound_prog = p; }
static GLint glGetUniformLocation(GLuint p, const char *n) { (void)p; (void)n; return 0; }
static void glUniform1i(GLint l, GLint v) { (void)l; (void)v; }
static void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{ angle_current->vp[0] = x; angle_current->vp[1] = y; angle_current->vp[2] = w; angle_current->vp[3] = h; }
static void glDisable(GLenum c) { (void)c; }
static void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { (void)r; (void)g; (void)b; (void)a; }
static void glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void *p)
{ (void)i; (void)s; (void)t; (void)n; (void)st; (void)p; }
static void glEnableVertexAttribArray(GLuint i) { (void)i; }
static void glDisableVertexAttribArray(GLuint i) { (void)i; }
static void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    (void)mode; (void)first; (void)count;
    assert(angle_current->es2 && angle_current->bound_prog);
    MockFBO *f = g_hash_table_lookup(mock_fbo, GUINT_TO_POINTER(angle_current->bound_fbo));
    MockRB *r = (f && f->is_rb) ? g_hash_table_lookup(mock_rb, GUINT_TO_POINTER(f->obj)) : NULL;
    MockTex *tx = mock_get_tex(angle_current->bound_tex2d, false);
    assert(r && tx && tx->base_lvl >= 0 && tx->base_lvl < 13);
    MockLevel *l = &tx->lvl[tx->base_lvl];
    assert(l->px && l->w == r->w && l->h == r->h);
    assert(tx->min_f == GL_NEAREST && tx->mag_f == GL_NEAREST);
    mock_expand_rgba(l, r->px);
    mock_draw_reads++;
}

#define glTexSubImage2D mock_raw_TexSubImage2D
#define glCopyTexImage2D mock_raw_CopyTexImage2D
#include "angle.h"
#undef glTexSubImage2D
#undef glCopyTexImage2D
#define glTexImage2D gles_angle_TexImage2D
#define glTexSubImage2D gles_angle_TexSubImage2D
#define glCopyTexImage2D gles_angle_CopyTexImage2D

#include "snapbase.h"
typedef struct {
    CGLContextObj ctx;
    GLuint fbo, rb, prog;
    GLsizei rb_w, rb_h;
    bool es3;
    bool tried;
} SnapAngleReader;
#include "snaptex.h"

static void check_unattachable_formats(bool es2)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, es2, &c) && !CGLSetCurrentContext(c));
    mock_reset_store();
    mock_draw_reads = 0;

    /* 1. GL_ALPHA uploaded with ifmt=GL_RGBA, fmt=GL_ALPHA (as gles_surface_upload(A8)),
     *    then patched with glTexSubImage2D. */
    glBindTexture(GL_TEXTURE_2D, 1);
    uint8_t a_px[4] = { 10, 80, 170, 250 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a_px);
    uint8_t a_sub[1] = { 199 };
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 0, 1, 1, GL_ALPHA, GL_UNSIGNED_BYTE, a_sub);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    assert(glGetError() == GL_NO_ERROR);

    /* 2. GL_LUMINANCE */
    glBindTexture(GL_TEXTURE_2D, 2);
    uint8_t l_px[4] = { 15, 65, 135, 225 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 2, 2, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, l_px);
    assert(glGetError() == GL_NO_ERROR);

    /* 3. GL_LUMINANCE_ALPHA */
    glBindTexture(GL_TEXTURE_2D, 3);
    uint8_t la_px[8] = { 20, 30, 90, 100, 160, 170, 230, 240 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 2, 2, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, la_px);
    assert(glGetError() == GL_NO_ERROR);

    /* 4. GL_BGRA_EXT (must remain BGRA_EXT after restore so BGRA subimage keeps working) */
    glBindTexture(GL_TEXTURE_2D, 4);
    uint8_t bgra_px[8] = { 10, 20, 30, 255, 40, 50, 60, 128 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, bgra_px);
    assert(glGetError() == GL_NO_ERROR);

    /* 5. glCopyTexImage2D into GL_LUMINANCE from an RGBA FBO */
    glBindTexture(GL_TEXTURE_2D, 5);
    uint8_t src_rgba[4] = { 77, 88, 99, 255 };
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_rgba);
    GLuint src_fb; glGenFramebuffersEXT(1, &src_fb);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, src_fb);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, 5, 0);
    glBindTexture(GL_TEXTURE_2D, 6);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 0, 0, 1, 1, 0);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
    glDeleteFramebuffersEXT(1, &src_fb);
    assert(glGetError() == GL_NO_ERROR);

    SnapW w = { g_byte_array_new() };
    snap_put_textures(&w);
    assert(mock_draw_reads >= 4);           /* ALPHA, LUMINANCE, LA, CopyTex LUMINANCE all used draw readback */
    assert(helper_contexts_live == 0);      /* shared helper context cleaned up */
    /* Verify texture 1's MIN_FILTER wasn't left clobbered to GL_NEAREST */
    assert(mock_get_tex(1, false)->min_f == GL_LINEAR);

    /* Wipe and restore */
    mock_reset_store();
    SnapR r = { w.b->data, w.b->len, 0, false };
    snap_get_textures(&r);
    assert(!r.bad && r.off == r.n && glGetError() == GL_NO_ERROR);

    MockTex *t1 = mock_get_tex(1, false);
    assert(t1 && t1->lvl[0].ifmt == GL_ALPHA && t1->lvl[0].w == 2 && t1->lvl[0].h == 2);
    uint8_t expect_a[4] = { 10, 199, 170, 250 };
    assert(!memcmp(t1->lvl[0].px, expect_a, 4));

    MockTex *t2 = mock_get_tex(2, false);
    assert(t2 && t2->lvl[0].ifmt == GL_LUMINANCE && !memcmp(t2->lvl[0].px, l_px, 4));

    MockTex *t3 = mock_get_tex(3, false);
    assert(t3 && t3->lvl[0].ifmt == GL_LUMINANCE_ALPHA && !memcmp(t3->lvl[0].px, la_px, 8));

    MockTex *t4 = mock_get_tex(4, false);
    assert(t4 && t4->lvl[0].ifmt == GL_BGRA_EXT && !memcmp(t4->lvl[0].px, bgra_px, 8));
    /* Subsequent BGRA subimage must still succeed on the restored BGRA texture */
    glBindTexture(GL_TEXTURE_2D, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_BGRA_EXT, GL_UNSIGNED_BYTE, bgra_px + 4);
    assert(glGetError() == GL_NO_ERROR);

    MockTex *t6 = mock_get_tex(6, false);
    assert(t6 && t6->lvl[0].ifmt == GL_LUMINANCE && t6->lvl[0].px[0] == 77);

    g_byte_array_free(w.b, true);
    helper_contexts_live++; /* balance root context release */
    CGLReleaseContext(c);
}

static void check_es1_mipmaps(void)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));
    mock_reset_store();

    /* 1. Explicit 3-level RGBA mipmap chain in ES 1.1 */
    glBindTexture(GL_TEXTURE_2D, 10);
    uint8_t m0[4 * 4 * 4], m1[2 * 2 * 4], m2[4] = { 90, 91, 92, 93 };
    for (int i = 0; i < 16; i++) { m0[i*4]=10; m0[i*4+1]=20; m0[i*4+2]=30; m0[i*4+3]=255; }
    for (int i = 0; i < 4; i++) { m1[i*4]=40; m1[i*4+1]=50; m1[i*4+2]=60; m1[i*4+3]=200; }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
    glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m2);

    /* 2. Explicit 3-level GL_ALPHA mipmap chain in ES 1.1 */
    glBindTexture(GL_TEXTURE_2D, 11);
    uint8_t a0[16], a1[4] = { 111, 112, 113, 114 }, a2[1] = { 222 };
    memset(a0, 55, sizeof(a0));
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 4, 4, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a0);
    glTexImage2D(GL_TEXTURE_2D, 1, GL_ALPHA, 2, 2, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a1);
    glTexImage2D(GL_TEXTURE_2D, 2, GL_ALPHA, 1, 1, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a2);

    /* 3. glGenerateMipmapOES in ES 1.1 */
    glBindTexture(GL_TEXTURE_2D, 12);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
    gles_angle_GenerateMipmap(GL_TEXTURE_2D);

    /* 4. GL_GENERATE_MIPMAP = GL_TRUE on a GL_LUMINANCE_ALPHA texture in ES 1.1 */
    glBindTexture(GL_TEXTURE_2D, 13);
    glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
    uint8_t la0[16 * 2];
    for (int i = 0; i < 16; i++) { la0[i * 2] = 73; la0[i * 2 + 1] = 184; }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 4, 4, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, la0);
    assert(glGetError() == GL_NO_ERROR);

    SnapW w = { g_byte_array_new() };
    snap_put_textures(&w);
    assert(helper_contexts_live == 0);

    mock_reset_store();
    SnapR r = { w.b->data, w.b->len, 0, false };
    snap_get_textures(&r);
    assert(!r.bad && r.off == r.n && glGetError() == GL_NO_ERROR);

    MockTex *t10 = mock_get_tex(10, false);
    assert(t10 && t10->lvl[0].w == 4 && t10->lvl[1].w == 2 && t10->lvl[2].w == 1);
    assert(!memcmp(t10->lvl[0].px, m0, sizeof(m0)));
    assert(!memcmp(t10->lvl[1].px, m1, sizeof(m1)));
    assert(!memcmp(t10->lvl[2].px, m2, sizeof(m2)));

    MockTex *t11 = mock_get_tex(11, false);
    assert(t11 && t11->lvl[0].ifmt == GL_ALPHA && t11->lvl[1].ifmt == GL_ALPHA && t11->lvl[2].ifmt == GL_ALPHA);
    assert(!memcmp(t11->lvl[0].px, a0, sizeof(a0)));
    assert(!memcmp(t11->lvl[1].px, a1, sizeof(a1)));
    assert(t11->lvl[2].px[0] == 222);

    MockTex *t12 = mock_get_tex(12, false);
    assert(t12 && t12->lvl[0].w == 4 && t12->lvl[1].w == 2 && t12->lvl[2].w == 1);
    assert(t12->lvl[2].px[0] == 10 && t12->lvl[2].px[1] == 20 && t12->lvl[2].px[2] == 30 && t12->lvl[2].px[3] == 255);

    MockTex *t13 = mock_get_tex(13, false);
    assert(t13 && t13->lvl[0].w == 4 && t13->lvl[1].w == 2 && t13->lvl[2].w == 1);
    assert(t13->lvl[2].ifmt == GL_LUMINANCE_ALPHA && t13->lvl[2].px[0] == 73 && t13->lvl[2].px[1] == 184);

    g_byte_array_free(w.b, true);
    helper_contexts_live++;
    CGLReleaseContext(c);
}

/* Feed CGL-reported sized internal formats (ALPHA8, LUMINANCE8, LUMINANCE8_ALPHA8,
 * RGB8, RGBA8, R8, RG8) with RGBA8 pixels into ANGLE snap_get_textures. */
static void check_cgl_sized_formats_on_angle(bool es2)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, es2, &c) && !CGLSetCurrentContext(c));
    mock_reset_store();

    static const struct { GLint cgl_ifmt, expect_es1, expect_es2; } cases[] = {
        { GL_ALPHA8,            GL_ALPHA,           GL_ALPHA },
        { GL_LUMINANCE8,        GL_LUMINANCE,       GL_LUMINANCE },
        { GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA },
        { GL_RGB8,              GL_RGB,             GL_RGB },
        { GL_RGBA8,             GL_RGBA,            GL_RGBA },
        { GL_R8,                GL_RGBA,            GL_R8 },
        { GL_RG8,               GL_RGBA,            GL_RG8 },
    };
    const uint8_t px[4] = { 11, 22, 33, 44 };
    SnapW w = { g_byte_array_new() };
    sw32(&w, ARRAY_SIZE(cases));
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        sw32(&w, i + 1);
        sw32(&w, GL_TEXTURE_2D);
        sw32(&w, GL_LINEAR); sw32(&w, GL_LINEAR);
        sw32(&w, GL_CLAMP_TO_EDGE); sw32(&w, GL_CLAMP_TO_EDGE);
        sw32(&w, 0); sw32(&w, 0);
        sw32(&w, 1); sw32(&w, 1); sw32(&w, 1); sw32(&w, cases[i].cgl_ifmt);
        swbytes(&w, px, 4);
        sw32(&w, 0);
    }

    SnapR r = { w.b->data, w.b->len, 0, false };
    snap_get_textures(&r);
    assert(!r.bad && r.off == r.n && glGetError() == GL_NO_ERROR);

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        MockTex *t = mock_get_tex(i + 1, false);
        GLint want = es2 ? cases[i].expect_es2 : cases[i].expect_es1;
        assert(t && t->lvl[0].px && t->lvl[0].ifmt == want);
        if (want == GL_ALPHA) assert(t->lvl[0].px[0] == 44);
        else if (want == GL_LUMINANCE || want == GL_R8) assert(t->lvl[0].px[0] == 11);
        else if (want == GL_LUMINANCE_ALPHA) assert(t->lvl[0].px[0] == 11 && t->lvl[0].px[1] == 44);
        else if (want == GL_RG8) assert(t->lvl[0].px[0] == 11 && t->lvl[0].px[1] == 22);
        else if (want == GL_RGB) assert(t->lvl[0].px[0] == 11 && t->lvl[0].px[1] == 22 && t->lvl[0].px[2] == 33);
        else assert(!memcmp(t->lvl[0].px, px, 4));
    }

    g_byte_array_free(w.b, true);
    helper_contexts_live++;
    CGLReleaseContext(c);
}

int main(void)
{
    check_unattachable_formats(false);
    check_unattachable_formats(true);
    check_es1_mipmaps();
    check_cgl_sized_formats_on_angle(false);
    check_cgl_sized_formats_on_angle(true);
    puts("PASS: ANGLE snapshot preserves ALPHA/LUMINANCE/LA/BGRA, ES 1.1 mipmaps, and CGL sized formats");
    return 0;
}
