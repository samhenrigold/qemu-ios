/* ANGLE bridge operations:
 *   1. glDrawTex*OES (gles_draw_tex): sets GL_TEXTURE_CROP_RECT_OES from gh.crop or level-0 tex_meta and calls
 *      ANGLE's glDrawTexfOES in ES 1.1 contexts (no-op in ES 2.0 or zero size).
 *   2. ES 1.1 multisample resolve (gles_resolve_multisample / gles_resolve_multisample_es1): queries FBO sizes via
 *      GL_FRAMEBUFFER_EXT (never ES 3.0's GL_READ_FRAMEBUFFER_EXT), copies read_fbo through gh.feedback_tex into
 *      draw_fbo via glDrawTexfOES, and restores all guest ES 1.1 and raster state.
 *   3. iOS 4 CoreAnimation GPU blit in ES 2.0 contexts (gles_surface_copy): blits color-renderable surfaces on GPU
 *      with ES-valid formats/types, checks FBO completeness, skips non-color-renderable A8/L8/LA88 and ES 1.1.
 *
 * SLICE:key hw/arm/gles-host.c fn gles_level_key
 * SLICE:ops hw/arm/gles-host.c fn gles_draw_tex gles_surface_copy gles_fbo_color_size gles_resolve_multisample_es1 gles_resolve_multisample
 * CFLAGS -DGLES_HOST_ANGLE=1 -DGLES_HOST_EAGL=1 -I$ROOT/include
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int GLenum;
typedef int GLint;
typedef unsigned int GLuint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef struct CPUState CPUState;

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NONE 0
#define GL_NO_ERROR 0
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_OPERATION 0x0502
#define GL_OUT_OF_MEMORY 0x0505
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_HALF_FLOAT_ARB 0x140B
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_RGBA16 0x805B
#define GL_RGBA16F_ARB 0x881A
#define GL_BGRA 0x80E1
#define GL_TEXTURE 0x1702
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_NEAREST 0x2600
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_CROP_RECT_OES 0x8B9D
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_MODULATE 0x2100
#define GL_REPLACE 0x1E01
#define GL_TEXTURE0 0x84C0
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_MAX_TEXTURE_UNITS 0x84E2
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_VIEWPORT 0x0BA2
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_DEPTH_WRITEMASK 0x0B72
#define GL_SCISSOR_TEST 0x0C11
#define GL_BLEND 0x0BE2
#define GL_DEPTH_TEST 0x0B71
#define GL_STENCIL_TEST 0x0B90
#define GL_ALPHA_TEST 0x0BC0
#define GL_FOG 0x0B60
#define GL_CULL_FACE 0x0B44
#define GL_COLOR_LOGIC_OP 0x0BF2
#define GL_DITHER 0x0BD0
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#define GL_SAMPLE_COVERAGE 0x80A0
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_FRAMEBUFFER_EXT 0x8D40
#define GL_READ_FRAMEBUFFER_EXT 0x8CA8
#define GL_DRAW_FRAMEBUFFER_EXT 0x8CA9
#define GL_FRAMEBUFFER_BINDING_EXT 0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING_EXT 0x8CAA
#define GL_DRAW_FRAMEBUFFER_BINDING_EXT 0x8CA6
#define GL_RENDERBUFFER_EXT 0x8D41
#define GL_RENDERBUFFER_BINDING_EXT 0x8CA7
#define GL_RENDERBUFFER_WIDTH_EXT 0x8D42
#define GL_RENDERBUFFER_HEIGHT_EXT 0x8D43
#define GL_COLOR_ATTACHMENT0_EXT 0x8CE0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT 0x8CD1
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_EXT 0x8CD2
#define GL_FRAMEBUFFER_COMPLETE_EXT 0x8CD5
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT 0x8CD6

#define GLES_MAX_TEXUNITS 4
#define GLES_MAX_TEX_BYTES ((size_t)4096 * 4096 * 4)
#define GLES_CHARGE_FEEDBACK 4

#define GLES_SURFACE_BGRA32 0x42475241
#define GLES_SURFACE_RGBA32 0x52474241
#define GLES_SURFACE_RGB565 0x4c353635
#define GLES_SURFACE_RGBA4444 0x34343434
#define GLES_SURFACE_RGBA5551 0x31353535
#define GLES_SURFACE_A8 0x41303038
#define GLES_SURFACE_L8 0x4c303038
#define GLES_SURFACE_LA88 0x32433038
#define GLES_SURFACE_LA88_IOS7 0x4c413838
#define GLES_SURFACE_LA8_IOS10 0x4c413038
#define GLES_SURFACE_ARGB64 0x62363461
#define GLES_SURFACE_AG32 0x62333261
#define GLES_SURFACE_RGBA16F 0x52476841

#include "key.h"

typedef struct {
    GLsizei w, h;
    GLint ifmt;
} GLESAngleTexMeta;

typedef struct {
    bool es2;
    GHashTable *tex_meta;
} FakeAngleCtx;

static FakeAngleCtx angle_ctx;
static FakeAngleCtx *angle_current = &angle_ctx;
#define gles_fixed_host() (!(angle_current && angle_current->es2))

typedef struct {
    GLenum target;
    uint32_t width, height, format;
} GLESSurface;

static struct {
    GHashTable *crop;
    GLuint fbo, sync_fbo, copy_fbo, feedback_tex;
    uint32_t bound_framebuffer, bound_read_framebuffer;
    uint32_t drawable_width, drawable_height;
    GLenum error;
} gh;

static struct {
    GHashTable *table;
} gles_tex_charge;

/* Stateful mock GL ES 1.1 / ES 3.0 backend. */
static struct {
    GLenum active_unit;
    GLuint bound_tex[GLES_MAX_TEXUNITS];
    GLboolean tex2d_on[GLES_MAX_TEXUNITS];
    GLboolean cube_on[GLES_MAX_TEXUNITS];
    GLint env_mode[GLES_MAX_TEXUNITS];
    GLint crop[64][4];
    GLint vp[4];
    GLboolean color_mask[4];
    GLboolean depth_mask;
    GLboolean caps[0x10000];
    GLuint fb_draw, fb_read, rb_bound;
    GLenum error;
    /* Simulated FBO color contents and renderbuffer sizes (indexed by small id). */
    GLuint fbo_color_type[16];
    GLuint fbo_color_name[16];
    uint32_t fbo_pixel[16];
    GLint rb_w[16], rb_h[16];
    uint32_t feedback_pixel;
    /* Call counters and last arguments. */
    int draw_tex_calls;
    GLfloat draw_tex_args[5];
    int copy_tex_calls, copy_sub_calls;
    int blit_calls;
    GLint last_tex_ifmt;
    GLenum last_tex_fmt, last_tex_type;
    bool force_fbo_incomplete;
} gls;

static GLuint next_private_id = 0x40000000u;
static unsigned tex_slot(GLuint id) { return id < 64 ? id : (id == gh.feedback_tex ? 63 : 0); }
static unsigned fbo_slot(GLuint id)
{
    if (id < 12) return id;
    if (id == gh.sync_fbo) return 12;
    if (id == gh.copy_fbo) return 13;
    return 14;
}

static void glActiveTexture(GLenum u)
{
    assert(u >= GL_TEXTURE0 && u < GL_TEXTURE0 + GLES_MAX_TEXUNITS);
    gls.active_unit = u - GL_TEXTURE0;
}
static void glBindTexture(GLenum t, GLuint id) { assert(t == GL_TEXTURE_2D); gls.bound_tex[gls.active_unit] = id; }
static void glEnable(GLenum cap)
{
    if (cap == GL_TEXTURE_2D) gls.tex2d_on[gls.active_unit] = GL_TRUE;
    else if (cap == GL_TEXTURE_CUBE_MAP) gls.cube_on[gls.active_unit] = GL_TRUE;
    else gls.caps[cap & 0xffff] = GL_TRUE;
}
static void glDisable(GLenum cap)
{
    if (cap == GL_TEXTURE_2D) gls.tex2d_on[gls.active_unit] = GL_FALSE;
    else if (cap == GL_TEXTURE_CUBE_MAP) gls.cube_on[gls.active_unit] = GL_FALSE;
    else gls.caps[cap & 0xffff] = GL_FALSE;
}
static GLboolean glIsEnabled(GLenum cap)
{
    if (cap == GL_TEXTURE_2D) return gls.tex2d_on[gls.active_unit];
    if (cap == GL_TEXTURE_CUBE_MAP) return gls.cube_on[gls.active_unit];
    return gls.caps[cap & 0xffff];
}
static void glGetIntegerv(GLenum p, GLint *v)
{
    switch (p) {
    case GL_ACTIVE_TEXTURE: *v = GL_TEXTURE0 + gls.active_unit; break;
    case GL_MAX_TEXTURE_UNITS: *v = GLES_MAX_TEXUNITS; break;
    case GL_TEXTURE_BINDING_2D: *v = (GLint)gls.bound_tex[gls.active_unit]; break;
    case GL_VIEWPORT: memcpy(v, gls.vp, sizeof(gls.vp)); break;
    case GL_FRAMEBUFFER_BINDING_EXT: *v = (GLint)gls.fb_draw; break;
    case GL_READ_FRAMEBUFFER_BINDING_EXT:
        assert(angle_ctx.es2); /* ES 1.1 does not have GL_READ_FRAMEBUFFER_BINDING */
        *v = (GLint)gls.fb_read;
        break;
    case GL_RENDERBUFFER_BINDING_EXT: *v = (GLint)gls.rb_bound; break;
    default: assert(!"unexpected glGetIntegerv");
    }
}
static void glGetBooleanv(GLenum p, GLboolean *v)
{
    if (p == GL_COLOR_WRITEMASK) memcpy(v, gls.color_mask, 4);
    else if (p == GL_DEPTH_WRITEMASK) *v = gls.depth_mask;
    else assert(!"unexpected glGetBooleanv");
}
static void glGetTexEnviv(GLenum t, GLenum p, GLint *v)
{
    assert(t == GL_TEXTURE_ENV && p == GL_TEXTURE_ENV_MODE);
    *v = gls.env_mode[gls.active_unit];
}
static void glTexEnvi(GLenum t, GLenum p, GLint v)
{
    assert(t == GL_TEXTURE_ENV && p == GL_TEXTURE_ENV_MODE);
    gls.env_mode[gls.active_unit] = v;
}
static void glTexParameteri(GLenum t, GLenum p, GLint v) { (void)t; (void)p; (void)v; }
static void glTexParameteriv(GLenum t, GLenum p, const GLint *v)
{
    assert(t == GL_TEXTURE_2D && p == GL_TEXTURE_CROP_RECT_OES);
    memcpy(gls.crop[tex_slot(gls.bound_tex[gls.active_unit])], v, 4 * sizeof(GLint));
}
static void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { gls.vp[0] = x; gls.vp[1] = y; gls.vp[2] = w; gls.vp[3] = h; }
static void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    gls.color_mask[0] = r; gls.color_mask[1] = g; gls.color_mask[2] = b; gls.color_mask[3] = a;
}
static void glDepthMask(GLboolean d) { gls.depth_mask = d; }
static void glBindFramebufferEXT(GLenum t, GLuint fb)
{
    if (t == GL_FRAMEBUFFER_EXT) { gls.fb_draw = gls.fb_read = fb; }
    else if (t == GL_READ_FRAMEBUFFER_EXT) { assert(angle_ctx.es2); gls.fb_read = fb; }
    else if (t == GL_DRAW_FRAMEBUFFER_EXT) { assert(angle_ctx.es2); gls.fb_draw = fb; }
    else assert(!"unexpected fb target");
}
static void glBindRenderbufferEXT(GLenum t, GLuint rb) { assert(t == GL_RENDERBUFFER_EXT); gls.rb_bound = rb; }
static void glGetFramebufferAttachmentParameterivEXT(GLenum t, GLenum a, GLenum p, GLint *v)
{
    assert(a == GL_COLOR_ATTACHMENT0_EXT);
    if (!angle_ctx.es2) assert(t == GL_FRAMEBUFFER_EXT);
    GLuint fb = (t == GL_READ_FRAMEBUFFER_EXT) ? gls.fb_read : gls.fb_draw;
    unsigned s = fbo_slot(fb);
    if (p == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT) *v = (GLint)gls.fbo_color_type[s];
    else if (p == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT) *v = (GLint)gls.fbo_color_name[s];
    else if (p == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_EXT) *v = 0;
    else assert(!"unexpected fb attachment param");
}
static void glGetRenderbufferParameterivEXT(GLenum t, GLenum p, GLint *v)
{
    assert(t == GL_RENDERBUFFER_EXT && gls.rb_bound < 16);
    if (p == GL_RENDERBUFFER_WIDTH_EXT) *v = gls.rb_w[gls.rb_bound];
    else if (p == GL_RENDERBUFFER_HEIGHT_EXT) *v = gls.rb_h[gls.rb_bound];
    else assert(!"unexpected rb param");
}
static void glFramebufferTexture2DEXT(GLenum t, GLenum a, GLenum tt, GLuint tx, GLint l)
{
    (void)a; (void)tt; (void)l;
    GLuint fb = (t == GL_READ_FRAMEBUFFER_EXT) ? gls.fb_read : gls.fb_draw;
    gls.fbo_color_type[fbo_slot(fb)] = tx ? GL_TEXTURE : GL_NONE;
    gls.fbo_color_name[fbo_slot(fb)] = tx;
}
static GLenum glCheckFramebufferStatusEXT(GLenum t)
{
    (void)t;
    return gls.force_fbo_incomplete ? GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT : GL_FRAMEBUFFER_COMPLETE_EXT;
}
static void glTexImage2D(GLenum t, GLint lvl, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum fmt, GLenum type, const void *px)
{
    (void)t; (void)lvl; (void)w; (void)h; (void)b; (void)px;
    gls.last_tex_ifmt = ifmt;
    gls.last_tex_fmt = fmt;
    gls.last_tex_type = type;
}
static void glCopyTexImage2D(GLenum t, GLint lvl, GLenum ifmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b)
{
    (void)t; (void)x; (void)y; (void)b;
    gls.copy_tex_calls++;
    gls.feedback_pixel = gls.fbo_pixel[fbo_slot(gls.fb_draw)];
    GLESAngleTexMeta *m = g_new(GLESAngleTexMeta, 1);
    m->w = w; m->h = h; m->ifmt = (GLint)ifmt;
    g_hash_table_replace(angle_ctx.tex_meta, gles_level_key(gls.bound_tex[gls.active_unit], (unsigned)lvl), m);
}
static void glCopyTexSubImage2D(GLenum t, GLint lvl, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)
{
    (void)t; (void)lvl; (void)xo; (void)yo; (void)x; (void)y; (void)w; (void)h;
    gls.copy_sub_calls++;
    gls.feedback_pixel = gls.fbo_pixel[fbo_slot(gls.fb_draw)];
}
static void glDrawTexfOES(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h)
{
    assert(!angle_ctx.es2);
    gls.draw_tex_calls++;
    gls.draw_tex_args[0] = x; gls.draw_tex_args[1] = y; gls.draw_tex_args[2] = z;
    gls.draw_tex_args[3] = w; gls.draw_tex_args[4] = h;
    /* When resolving through gh.feedback_tex, verify clean raster/tex state and transfer the pixel. */
    if (gls.bound_tex[0] == gh.feedback_tex && gh.feedback_tex != 0) {
        assert(gls.tex2d_on[0] && !gls.cube_on[0]);
        for (unsigned u = 1; u < GLES_MAX_TEXUNITS; u++) {
            assert(!gls.tex2d_on[u] && !gls.cube_on[u]);
        }
        assert(gls.env_mode[0] == GL_REPLACE);
        assert(!gls.caps[GL_SCISSOR_TEST] && !gls.caps[GL_BLEND] && !gls.caps[GL_DEPTH_TEST]);
        assert(!gls.caps[GL_STENCIL_TEST] && !gls.caps[GL_ALPHA_TEST] && !gls.caps[GL_FOG]);
        assert(!gls.caps[GL_CULL_FACE] && !gls.caps[GL_COLOR_LOGIC_OP]);
        assert(gls.color_mask[0] && gls.color_mask[1] && gls.color_mask[2] && gls.color_mask[3]);
        assert(!gls.depth_mask);
        gls.fbo_pixel[fbo_slot(gls.fb_draw)] = gls.feedback_pixel;
    }
}
static void glBlitFramebufferEXT(GLint sx0, GLint sy0, GLint sx1, GLint sy1,
                                 GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                                 GLenum mask, GLenum filter)
{
    assert(angle_ctx.es2); /* ES 1.1 has no glBlitFramebuffer */
    (void)sx0; (void)sy0; (void)sx1; (void)sy1; (void)dx0; (void)dy0; (void)dx1; (void)dy1;
    (void)mask; (void)filter;
    assert(!gls.caps[GL_SCISSOR_TEST]);
    assert(gls.color_mask[0] && gls.color_mask[1] && gls.color_mask[2] && gls.color_mask[3]);
    gls.blit_calls++;
}
static GLenum glGetError(void) { GLenum e = gls.error; gls.error = GL_NO_ERROR; return e; }
static GLboolean glIsTexture(GLuint n) { (void)n; return GL_FALSE; }
static GLboolean glIsFramebufferEXT(GLuint n) { (void)n; return GL_FALSE; }

/* Bridge helper stubs */
static GLuint gles_private_name(GLboolean (*is_fn)(GLuint)) { (void)is_fn; return ++next_private_id; }
static bool gles_is_drawable(uint32_t fb) { return fb == 0; }
static GLuint gles_host_fbo(uint32_t fb) { return fb ? fb : gh.fbo; }
static void gles_texture_begin(void) { gls.error = GL_NO_ERROR; }
static int64_t gles_reject(GLenum err) { gh.error = err; return -1; }
static int64_t gles_sync_surface(CPUState *cpu) { (void)cpu; return 0; }
static GHashTable *gles_charge_table(bool per_ctx) { (void)per_ctx; return NULL; }
static gpointer gles_charge_key(unsigned k, uint32_t o, unsigned t, unsigned l) { (void)k; (void)o; (void)t; (void)l; return NULL; }
static bool gles_charge(GHashTable *t, gpointer k, uint64_t b, uint64_t *o) { (void)t; (void)k; (void)b; (void)o; return true; }
static bool gles_charge_texture(GLenum t, GLint l, uint64_t b) { (void)t; (void)l; (void)b; return true; }
static GLint gles_surface_internal_format(uint32_t fmt)
{
    if (fmt == GLES_SURFACE_RGBA16F) return GL_RGBA16F_ARB;
    if (fmt == GLES_SURFACE_ARGB64 || fmt == GLES_SURFACE_AG32) return GL_RGBA16;
    return GL_RGBA;
}
static unsigned gles_surface_host_bpp(uint32_t fmt) { return gles_surface_internal_format(fmt) == GL_RGBA ? 4 : 8; }

#include "ops.h"

int main(void)
{
    angle_ctx.tex_meta = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    gh.crop = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    gh.fbo = 1;
    gh.drawable_width = 320;
    gh.drawable_height = 480;

    /* ---- 1. glDrawTex*OES in ANGLE ES 1.1 ---- */
    angle_ctx.es2 = false;
    gls.active_unit = 2;
    gls.bound_tex[0] = 5; gls.tex2d_on[0] = GL_TRUE;
    gls.bound_tex[1] = 6; gls.tex2d_on[1] = GL_TRUE;
    gls.bound_tex[2] = 7; gls.tex2d_on[2] = GL_FALSE;

    GLint *c5 = g_new(GLint, 4);
    c5[0] = 4; c5[1] = 8; c5[2] = 16; c5[3] = 24;
    g_hash_table_insert(gh.crop, GUINT_TO_POINTER(5), c5);
    GLESAngleTexMeta *m6 = g_new(GLESAngleTexMeta, 1);
    m6->w = 64; m6->h = 32; m6->ifmt = GL_RGBA;
    g_hash_table_insert(angle_ctx.tex_meta, gles_level_key(6, 0), m6);

    gles_draw_tex(10.0f, 20.0f, 0.25f, 40.0f, 50.0f);
    assert(gls.draw_tex_calls == 1);
    assert(gls.draw_tex_args[0] == 10.0f && gls.draw_tex_args[1] == 20.0f && gls.draw_tex_args[2] == 0.25f);
    assert(gls.draw_tex_args[3] == 40.0f && gls.draw_tex_args[4] == 50.0f);
    assert(gls.crop[5][0] == 4 && gls.crop[5][1] == 8 && gls.crop[5][2] == 16 && gls.crop[5][3] == 24);
    assert(gls.crop[6][0] == 0 && gls.crop[6][1] == 0 && gls.crop[6][2] == 64 && gls.crop[6][3] == 32);
    assert(gls.active_unit == 2);

    /* Zero size or ES 2.0 context must not call glDrawTexfOES. */
    gles_draw_tex(0, 0, 0, 0, 10);
    angle_ctx.es2 = true;
    gles_draw_tex(0, 0, 0, 10, 10);
    assert(gls.draw_tex_calls == 1);

    /* ---- 2. ES 1.1 multisample resolve through a texture ---- */
    angle_ctx.es2 = false;
    gls.fbo_color_type[2] = GL_RENDERBUFFER_EXT; gls.fbo_color_name[2] = 3;
    gls.rb_w[3] = 64; gls.rb_h[3] = 48;
    gls.fbo_pixel[2] = 0x11223344u;
    gls.fbo_color_type[4] = GL_RENDERBUFFER_EXT; gls.fbo_color_name[4] = 5;
    gls.rb_w[5] = 64; gls.rb_h[5] = 48;
    gls.fbo_pixel[4] = 0xDEADBEEFu;

    /* Set noisy guest ES 1.1 state that must be disabled during resolve and restored after. */
    gls.fb_draw = gls.fb_read = 4;
    gls.active_unit = 1;
    gls.bound_tex[0] = 9;
    gls.tex2d_on[0] = GL_FALSE; gls.cube_on[0] = GL_TRUE;
    gls.tex2d_on[1] = GL_TRUE;  gls.cube_on[1] = GL_TRUE;
    gls.env_mode[0] = GL_MODULATE;
    gls.vp[0] = 5; gls.vp[1] = 6; gls.vp[2] = 70; gls.vp[3] = 80;
    gls.color_mask[0] = GL_TRUE; gls.color_mask[1] = GL_FALSE; gls.color_mask[2] = GL_TRUE; gls.color_mask[3] = GL_FALSE;
    gls.depth_mask = GL_TRUE;
    gls.caps[GL_SCISSOR_TEST] = GL_TRUE;
    gls.caps[GL_BLEND] = GL_TRUE;
    gls.caps[GL_DEPTH_TEST] = GL_TRUE;
    gls.caps[GL_STENCIL_TEST] = GL_TRUE;
    gls.caps[GL_ALPHA_TEST] = GL_TRUE;
    gls.caps[GL_FOG] = GL_TRUE;
    gls.caps[GL_CULL_FACE] = GL_TRUE;
    gls.caps[GL_COLOR_LOGIC_OP] = GL_TRUE;

    gh.bound_read_framebuffer = 2;
    gh.bound_framebuffer = 4;
    assert(gles_resolve_multisample(NULL) == 0);
    assert(gh.error == GL_NO_ERROR);
    assert(gls.fbo_pixel[4] == 0x11223344u);
    assert(gls.copy_tex_calls == 1 && gls.copy_sub_calls == 0);
    assert(gls.draw_tex_calls == 2 && gls.blit_calls == 0);

    /* Every piece of guest state must be restored identically. */
    assert(gls.fb_draw == 4 && gls.active_unit == 1 && gls.bound_tex[0] == 9);
    assert(!gls.tex2d_on[0] && gls.cube_on[0] && gls.tex2d_on[1] && gls.cube_on[1]);
    assert(gls.env_mode[0] == GL_MODULATE);
    assert(gls.vp[0] == 5 && gls.vp[1] == 6 && gls.vp[2] == 70 && gls.vp[3] == 80);
    assert(gls.color_mask[0] && !gls.color_mask[1] && gls.color_mask[2] && !gls.color_mask[3]);
    assert(gls.depth_mask == GL_TRUE);
    assert(gls.caps[GL_SCISSOR_TEST] && gls.caps[GL_BLEND] && gls.caps[GL_DEPTH_TEST] &&
           gls.caps[GL_STENCIL_TEST] && gls.caps[GL_ALPHA_TEST] && gls.caps[GL_FOG] &&
           gls.caps[GL_CULL_FACE] && gls.caps[GL_COLOR_LOGIC_OP]);

    /* A second resolve at the same size reuses gh.feedback_tex with glCopyTexSubImage2D. */
    gls.fbo_pixel[2] = 0x55667788u;
    assert(gles_resolve_multisample(NULL) == 0);
    assert(gls.fbo_pixel[4] == 0x55667788u);
    assert(gls.copy_tex_calls == 1 && gls.copy_sub_calls == 1);

    /* ---- 3. iOS 4 CA GPU blit in ES 2.0 contexts (gles_surface_copy) ---- */
    GLESSurface surf = { .target = GL_TEXTURE_2D, .width = 128, .height = 64, .format = GLES_SURFACE_BGRA32 };
    /* ES 1.1: no blit, returns false so caller re-reads. */
    angle_ctx.es2 = false;
    assert(!gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    assert(gls.blit_calls == 0);

    /* ES 2.0 with BGRA32: GPU blit succeeds and restores scissor/color_mask. */
    angle_ctx.es2 = true;
    gls.caps[GL_SCISSOR_TEST] = GL_TRUE;
    gls.color_mask[0] = GL_FALSE; gls.color_mask[1] = GL_TRUE; gls.color_mask[2] = GL_FALSE; gls.color_mask[3] = GL_TRUE;
    assert(gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    assert(gls.blit_calls == 1);
    assert(gls.last_tex_ifmt == GL_RGBA && gls.last_tex_fmt == GL_BGRA && gls.last_tex_type == GL_UNSIGNED_BYTE);
    assert(gls.caps[GL_SCISSOR_TEST] && !gls.color_mask[0] && gls.color_mask[1]);

    /* ES 2.0 with RGBA16F: uses ES-valid GL_RGBA / GL_HALF_FLOAT_ARB (not GL_BGRA / GL_UNSIGNED_BYTE). */
    surf.format = GLES_SURFACE_RGBA16F;
    assert(gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    assert(gls.blit_calls == 2);
    assert(gls.last_tex_ifmt == GL_RGBA16F_ARB && gls.last_tex_fmt == GL_RGBA && gls.last_tex_type == GL_HALF_FLOAT_ARB);

    /* ES 2.0 with non-color-renderable A8/L8/LA88: returns false so caller re-reads in original format. */
    surf.format = GLES_SURFACE_A8;
    assert(!gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    surf.format = GLES_SURFACE_L8;
    assert(!gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    surf.format = GLES_SURFACE_LA88_IOS7;
    assert(!gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    assert(gls.blit_calls == 2);

    /* Incomplete FBO returns false cleanly without calling glBlitFramebufferEXT. */
    surf.format = GLES_SURFACE_BGRA32;
    gls.force_fbo_incomplete = true;
    assert(!gles_surface_copy(10, &surf, 11, GL_TEXTURE_2D));
    assert(gls.blit_calls == 2);

    g_hash_table_destroy(gh.crop);
    g_hash_table_destroy(angle_ctx.tex_meta);
    puts("PASS: ANGLE glDrawTexfOES, ES 1.1 MSAA resolve through texture, and ES 2.0 surface GPU copy");
    return 0;
}
