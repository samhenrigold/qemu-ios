/* Cross-renderer (CGL <-> ANGLE) and backward-compatible (SNAP_VERSION 8 -> 9)
 * GL snapshot codecs:
 *   - snap_rb_format normalizes CGL-only (DEPTH_COMPONENT32, unsized) and ES-only
 *     (RGB565) renderbuffer formats so either renderer restores them cleanly;
 *   - v9 GLSL records preserve original guest ES GLSL and rewrite for the loading
 *     renderer (GLSL 1.20 on CGL, ES GLSL + rect rewrite on ANGLE), while v8
 *     snapshots without the raw-source word still load on both renderers;
 *   - ANGLE ES 1.1 snap_capture_gl mirrors front stencil/mask to back for CGL,
 *     and CGL snap_apply_gl skips zeroed fixed-function state from ANGLE ES 2.0;
 *   - CGL snap_get_framebuffers remaps a colliding sibling private drawable FBO
 *     from ANGLE (where FBO names are per-context) rather than clobbering it.
 *
 * SLICE:rb hw/arm/gles-host.c fn gles_rb_format
 * SLICE:fetch hw/arm/gles-framebuffer-fetch.h fn gles_extension_prefix_end gles_fetch_glsl
 * SLICE:clip hw/arm/gles-clip-distance.h range static char *gles_clip_insert | static char *gles_clip_fragment_glsl
 * SLICE:glsl hw/arm/gles-host.c fn gles_es2_glsl gles_es2_fetch_glsl gles_angle_rect_glsl gles_rewrite_glsl
 * SLICE:snapbase hw/arm/gles-host-snapshot.c.inc define SNAP_MAGIC|SNAP_VERSION|SNAP_SCAN_GAP
 * SLICE:snapbase hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray | /* Every matrix of the stack
 * SLICE:snapgl hw/arm/gles-host-snapshot.c.inc fn snap_get_stack snap_set_stack snap_capture_gl snap_set_enable snap_apply_gl
 * SLICE:snapobj hw/arm/gles-host-snapshot.c.inc fn snap_rb_format snap_get_framebuffers snap_put_shader_src snap_cgl_to_es_glsl snap_compile_shader snap_put_glsl snap_set_uniform snap_get_glsl
 * VARIANT
 * VARIANT -DGLES_HOST_ANGLE=1
 * CFLAGS -Wno-unused-variable -Wno-pointer-to-int-cast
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
typedef char GLchar;
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NO_ERROR 0
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_FUNC_ADD 0x8006
#define GL_ALWAYS 0x0207
#define GL_KEEP 0x1E00
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_FRONT_AND_BACK 0x0408
#define GL_FLAT 0x1D00
#define GL_SMOOTH 0x1D01
#define GL_MODELVIEW 0x1700
#define GL_PROJECTION 0x1701
#define GL_TEXTURE 0x1702
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#define GL_TEXTURE0 0x84C0
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_TEXTURE_BINDING_RECTANGLE_ARB 0x84F6
#define GL_MAX_TEXTURE_UNITS 0x84E2
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#define GL_BLEND 0x0BE2
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_STENCIL_TEST 0x0B90
#define GL_SCISSOR_TEST 0x0C11
#define GL_DITHER 0x0BD0
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#define GL_SAMPLE_COVERAGE 0x80A0
#define GL_ALPHA_TEST 0x0BC0
#define GL_FOG 0x0B60
#define GL_LIGHTING 0x0B50
#define GL_LIGHT0 0x4000
#define GL_LIGHT1 0x4001
#define GL_LIGHT2 0x4002
#define GL_LIGHT3 0x4003
#define GL_LIGHT4 0x4004
#define GL_LIGHT5 0x4005
#define GL_LIGHT6 0x4006
#define GL_LIGHT7 0x4007
#define GL_COLOR_MATERIAL 0x0B57
#define GL_NORMALIZE 0x0BA1
#define GL_RESCALE_NORMAL 0x803A
#define GL_POINT_SMOOTH 0x0B10
#define GL_LINE_SMOOTH 0x0B20
#define GL_MULTISAMPLE 0x809D
#define GL_COLOR_LOGIC_OP 0x0BF2
#define GL_CLIP_PLANE0 0x3000
#define GL_CLIP_PLANE1 0x3001
#define GL_CLIP_PLANE2 0x3002
#define GL_CLIP_PLANE3 0x3003
#define GL_CLIP_PLANE4 0x3004
#define GL_CLIP_PLANE5 0x3005
#define GL_POINT_SPRITE 0x8861
#define GL_COORD_REPLACE 0x8862
#define GL_PERSPECTIVE_CORRECTION_HINT 0x0C50
#define GL_POINT_SMOOTH_HINT 0x0C51
#define GL_LINE_SMOOTH_HINT 0x0C52
#define GL_FOG_HINT 0x0C54
#define GL_GENERATE_MIPMAP_HINT 0x8192
#define GL_VIEWPORT 0x0BA2
#define GL_SCISSOR_BOX 0x0C10
#define GL_DEPTH_RANGE 0x0B70
#define GL_COLOR_CLEAR_VALUE 0x0C22
#define GL_DEPTH_CLEAR_VALUE 0x0B73
#define GL_STENCIL_CLEAR_VALUE 0x0B91
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_DEPTH_WRITEMASK 0x0B72
#define GL_SAMPLE_COVERAGE_INVERT 0x80AB
#define GL_SAMPLE_COVERAGE_VALUE 0x80AA
#define GL_STENCIL_WRITEMASK 0x0B98
#define GL_STENCIL_BACK_WRITEMASK 0x8CA5
#define GL_BLEND_SRC 0x0BE1
#define GL_BLEND_DST 0x0BE0
#define GL_BLEND_SRC_RGB 0x80C9
#define GL_BLEND_DST_RGB 0x80C8
#define GL_BLEND_SRC_ALPHA 0x80CB
#define GL_BLEND_DST_ALPHA 0x80CA
#define GL_BLEND_EQUATION_RGB 0x8009
#define GL_BLEND_EQUATION_ALPHA 0x883D
#define GL_BLEND_COLOR 0x8005
#define GL_DEPTH_FUNC 0x0B74
#define GL_CULL_FACE_MODE 0x0B45
#define GL_FRONT_FACE 0x0B46
#define GL_STENCIL_FUNC 0x0B92
#define GL_STENCIL_REF 0x0B97
#define GL_STENCIL_VALUE_MASK 0x0B93
#define GL_STENCIL_FAIL 0x0B94
#define GL_STENCIL_PASS_DEPTH_FAIL 0x0B95
#define GL_STENCIL_PASS_DEPTH_PASS 0x0B96
#define GL_STENCIL_BACK_FUNC 0x8800
#define GL_STENCIL_BACK_REF 0x8CA3
#define GL_STENCIL_BACK_VALUE_MASK 0x8CA4
#define GL_STENCIL_BACK_FAIL 0x8801
#define GL_STENCIL_BACK_PASS_DEPTH_FAIL 0x8802
#define GL_STENCIL_BACK_PASS_DEPTH_PASS 0x8803
#define GL_POLYGON_OFFSET_FACTOR 0x8038
#define GL_POLYGON_OFFSET_UNITS 0x2A00
#define GL_LINE_WIDTH 0x0B21
#define GL_POINT_SIZE 0x0B11
#define GL_ALPHA_TEST_FUNC 0x0BC1
#define GL_ALPHA_TEST_REF 0x0BC2
#define GL_SHADE_MODEL 0x0B54
#define GL_LOGIC_OP_MODE 0x0BF0
#define GL_AMBIENT 0x1200
#define GL_DIFFUSE 0x1201
#define GL_SPECULAR 0x1202
#define GL_POSITION 0x1203
#define GL_SPOT_DIRECTION 0x1204
#define GL_SPOT_EXPONENT 0x1205
#define GL_SPOT_CUTOFF 0x1206
#define GL_CONSTANT_ATTENUATION 0x1207
#define GL_LINEAR_ATTENUATION 0x1208
#define GL_QUADRATIC_ATTENUATION 0x1209
#define GL_LIGHT_MODEL_AMBIENT 0x0B53
#define GL_LIGHT_MODEL_TWO_SIDE 0x0B52
#define GL_EMISSION 0x1600
#define GL_SHININESS 0x1601
#define GL_FOG_MODE 0x0B65
#define GL_FOG_DENSITY 0x0B62
#define GL_FOG_START 0x0B63
#define GL_FOG_END 0x0B64
#define GL_FOG_COLOR 0x0B66
#define GL_CURRENT_COLOR 0x0B00
#define GL_CURRENT_NORMAL 0x0B02
#define GL_POINT_SIZE_MIN 0x8126
#define GL_POINT_SIZE_MAX 0x8127
#define GL_POINT_DISTANCE_ATTENUATION 0x8129
#define GL_POINT_FADE_THRESHOLD_SIZE 0x8128
#define GL_MATRIX_MODE 0x0BA0
#define GL_MODELVIEW_STACK_DEPTH 0x0BA3
#define GL_MODELVIEW_MATRIX 0x0BA6
#define GL_PROJECTION_STACK_DEPTH 0x0BA4
#define GL_PROJECTION_MATRIX 0x0BA7
#define GL_TEXTURE_STACK_DEPTH 0x0BA5
#define GL_TEXTURE_MATRIX 0x0BA8
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_TEXTURE_ENV_COLOR 0x2201
#define GL_COMBINE_RGB 0x8571
#define GL_COMBINE_ALPHA 0x8572
#define GL_SOURCE0_RGB 0x8580
#define GL_SOURCE0_ALPHA 0x8588
#define GL_OPERAND0_RGB 0x8590
#define GL_OPERAND0_ALPHA 0x8598
#define GL_RGB_SCALE 0x8573
#define GL_ALPHA_SCALE 0x0D1C
#define GL_CURRENT_TEXTURE_COORDS 0x0B03
#define GL_FRAMEBUFFER_BINDING_EXT 0x8CA6
#define GL_RENDERBUFFER_BINDING_EXT 0x8CA7
#define GL_FRAMEBUFFER_EXT 0x8D40
#define GL_RENDERBUFFER_EXT 0x8D41
#define GL_COLOR_ATTACHMENT0_EXT 0x8CE0
#define GL_DEPTH_ATTACHMENT_EXT 0x8D00
#define GL_STENCIL_ATTACHMENT_EXT 0x8D20
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT 0x8CD1
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_CURRENT_VERTEX_ATTRIB 0x8626
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_SHADER_TYPE 0x8B4F
#define GL_SHADER_SOURCE_LENGTH 0x8B88
#define GL_LINK_STATUS 0x8B82
#define GL_ACTIVE_ATTRIBUTES 0x8B89
#define GL_ACTIVE_UNIFORMS 0x8B86
#define GL_FLOAT 0x1406
#define GL_FLOAT_VEC2 0x8B50
#define GL_FLOAT_VEC3 0x8B51
#define GL_FLOAT_VEC4 0x8B52
#define GL_FLOAT_MAT2 0x8B5A
#define GL_FLOAT_MAT3 0x8B5B
#define GL_FLOAT_MAT4 0x8B5C
#define GL_INT 0x1404
#define GL_INT_VEC2 0x8B53
#define GL_INT_VEC3 0x8B54
#define GL_INT_VEC4 0x8B55
#define GL_BOOL 0x8B56
#define GL_BOOL_VEC2 0x8B57
#define GL_BOOL_VEC3 0x8B58
#define GL_BOOL_VEC4 0x8B59
#define GL_SAMPLER_2D 0x8B5E
#define GL_SAMPLER_CUBE 0x8B60
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_RGB8 0x8051
#define GL_RGBA8 0x8058
#define GL_DEPTH_COMPONENT16 0x81A5
#define GL_DEPTH24_STENCIL8_EXT 0x88F0
#define GLES_MAX_TEXUNITS 8
#define GLES_MAX_ATTRIBS 16
#define GLES_PRIVATE_NAME 0x40000000u
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

typedef struct { GHashTable *glsl, *glsl_src, *uloc; uint32_t glsl_next; } GLESGroup;
typedef struct {
    GLESGroup *group;
    uint32_t api_version;
    GLuint fbo;
    GHashTable *glsl, *glsl_src, *uloc;
    uint32_t glsl_next;
} GLESHost;
static GLESHost gh;

#ifdef GLES_HOST_ANGLE
typedef struct { bool es2; unsigned refs; } *CGLContextObj;
static CGLContextObj angle_current;
static bool gles_fixed_host(void) { return !(angle_current && angle_current->es2); }
static bool gles_angle_create(CGLContextObj share, bool es2, CGLContextObj *out)
{ (void)share; *out = g_new0(__typeof__(**out), 1); (*out)->es2 = es2; (*out)->refs = 1; return true; }
static int CGLSetCurrentContext(CGLContextObj c) { angle_current = c; return 0; }
static void CGLReleaseContext(CGLContextObj c) { if (!--c->refs) g_free(c); }
#else
static bool gles_fixed_host(void) { return true; }
#endif

static GHashTable **gles_glsl_table(uint32_t **next) { *next = &gh.glsl_next; return &gh.glsl; }
static GHashTable **gles_uloc_table(void) { return &gh.uloc; }
static GHashTable *gles_uloc_map(uint32_t p, bool create) { (void)p; (void)create; return NULL; }
static GLint gles_uloc_guest(uint32_t p, GLint loc) { (void)p; return loc; }
static GHashTable **gles_glsl_src_table(void) { return &gh.glsl_src; }
static void gles_glsl_src_set(GLuint host, const char *src)
{
    if (!gh.glsl_src) gh.glsl_src = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    g_hash_table_replace(gh.glsl_src, GUINT_TO_POINTER(host), g_strdup(src));
}
static const char *gles_glsl_src_get(GLuint host)
{ return gh.glsl_src ? g_hash_table_lookup(gh.glsl_src, GUINT_TO_POINTER(host)) : NULL; }

#include "rb.h"
#include "fetch.h"
#include "clip.h"
#include "glsl.h"

/* ---- minimal GL capture/apply/FBO/shader mock ---------------------------- */
static int fixed_calls, es2_use_calls;
static GLint back_st_func, back_st_wm;
static GLint mock_front_st[6] = { GL_ALWAYS, 1, 0xff, GL_KEEP, GL_KEEP, GL_KEEP };
static GLint mock_st_wm = 0x55;
static GLint mock_blend_src = GL_SRC_ALPHA, mock_blend_dst = GL_ONE_MINUS_SRC_ALPHA;

static void glGetIntegerv(GLenum p, GLint *v)
{
    switch (p) {
    case GL_STENCIL_WRITEMASK: *v = mock_st_wm; break;
    case GL_BLEND_SRC: case GL_BLEND_SRC_RGB: case GL_BLEND_SRC_ALPHA: *v = mock_blend_src; break;
    case GL_BLEND_DST: case GL_BLEND_DST_RGB: case GL_BLEND_DST_ALPHA: *v = mock_blend_dst; break;
    case GL_BLEND_EQUATION_RGB: case GL_BLEND_EQUATION_ALPHA: *v = 0; break; /* test fallback to GL_FUNC_ADD */
    case GL_STENCIL_FUNC: *v = mock_front_st[0]; break;
    case GL_STENCIL_REF: *v = mock_front_st[1]; break;
    case GL_STENCIL_VALUE_MASK: *v = mock_front_st[2]; break;
    case GL_STENCIL_FAIL: *v = mock_front_st[3]; break;
    case GL_STENCIL_PASS_DEPTH_FAIL: *v = mock_front_st[4]; break;
    case GL_STENCIL_PASS_DEPTH_PASS: *v = mock_front_st[5]; break;
    case GL_MODELVIEW_STACK_DEPTH: case GL_PROJECTION_STACK_DEPTH: case GL_TEXTURE_STACK_DEPTH: *v = 1; break;
    case GL_MAX_TEXTURE_UNITS: case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: *v = 2; break;
    case GL_ACTIVE_TEXTURE: *v = GL_TEXTURE0; break;
    case GL_SHADE_MODEL: *v = GL_SMOOTH; break;
    default: *v = 0; break;
    }
}
static void glGetFloatv(GLenum p, GLfloat *v) { (void)p; *v = 0; }
static void glGetBooleanv(GLenum p, GLboolean *v) { (void)p; *v = 0; }
static GLboolean glIsEnabled(GLenum c) { (void)c; return 0; }
static GLenum glGetError(void) { return GL_NO_ERROR; }
static void glGetLightfv(GLenum n, GLenum p, GLfloat *v) { (void)n; (void)p; *v = 0; }
static void glGetMaterialfv(GLenum f, GLenum p, GLfloat *v) { (void)f; (void)p; *v = 0; }
static void glGetClipPlane(GLenum p, double *v) { (void)p; memset(v, 0, 4 * sizeof(double)); }
static void glGetTexEnviv(GLenum t, GLenum p, GLint *v) { (void)t; (void)p; *v = 0; }
static void glGetTexEnvfv(GLenum t, GLenum p, GLfloat *v) { (void)t; (void)p; *v = 0; }
static void glGetVertexAttribfv(GLuint i, GLenum p, GLfloat *v) { (void)i; (void)p; memset(v, 0, 16); }
static void glMatrixMode(GLenum m) { (void)m; }
static void glPopMatrix(void) {}
static void glPushMatrix(void) {}
static void glLoadIdentity(void) {}
static void glLoadMatrixf(const GLfloat *m) { (void)m; fixed_calls++; }
static void glViewport(GLint a, GLint b, GLsizei c, GLsizei d) { (void)a; (void)b; (void)c; (void)d; }
static void glScissor(GLint a, GLint b, GLsizei c, GLsizei d) { (void)a; (void)b; (void)c; (void)d; }
static void glDepthRange(double a, double b) { (void)a; (void)b; }
static void glClearColor(GLfloat a, GLfloat b, GLfloat c, GLfloat d) { (void)a; (void)b; (void)c; (void)d; }
static void glClearDepth(double d) { (void)d; }
static void glClearStencil(GLint s) { (void)s; }
static void glColorMask(GLboolean a, GLboolean b, GLboolean c, GLboolean d) { (void)a; (void)b; (void)c; (void)d; }
static void glDepthMask(GLboolean f) { (void)f; }
static void glStencilMask(GLuint m) { (void)m; }
static void glStencilMaskSeparate(GLenum f, GLuint m) { if (f == GL_BACK) back_st_wm = (GLint)m; }
static void glBlendFunc(GLenum a, GLenum b) { (void)a; (void)b; }
static void glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) { (void)a; (void)b; (void)c; (void)d; }
static void glBlendEquation(GLenum a) { (void)a; }
static void glBlendEquationSeparate(GLenum a, GLenum b) { assert(a != 0 && b != 0); }
static void glBlendColor(GLfloat a, GLfloat b, GLfloat c, GLfloat d) { (void)a; (void)b; (void)c; (void)d; }
static void glDepthFunc(GLenum f) { (void)f; }
static void glCullFace(GLenum f) { (void)f; }
static void glFrontFace(GLenum f) { (void)f; }
static void glStencilFunc(GLenum a, GLint b, GLuint c) { (void)a; (void)b; (void)c; }
static void glStencilFuncSeparate(GLenum f, GLenum fn, GLint r, GLuint m)
{ (void)r; (void)m; if (f == GL_BACK) back_st_func = (GLint)fn; }
static void glStencilOp(GLenum a, GLenum b, GLenum c) { (void)a; (void)b; (void)c; }
static void glStencilOpSeparate(GLenum f, GLenum a, GLenum b, GLenum c) { (void)f; (void)a; (void)b; (void)c; }
static void glPolygonOffset(GLfloat a, GLfloat b) { (void)a; (void)b; }
static void glLineWidth(GLfloat w) { (void)w; }
static void glSampleCoverage(GLfloat v, GLboolean inv) { (void)v; (void)inv; }
static void glPointSize(GLfloat s) { (void)s; fixed_calls++; }
static void glAlphaFunc(GLenum f, GLfloat r) { (void)f; (void)r; fixed_calls++; }
static void glShadeModel(GLenum m) { (void)m; fixed_calls++; }
static void glLogicOp(GLenum m) { (void)m; fixed_calls++; }
static void glHint(GLenum t, GLenum m) { (void)t; (void)m; }
static void glEnable(GLenum c) { (void)c; }
static void glDisable(GLenum c) { (void)c; }
static void glLightfv(GLenum a, GLenum b, const GLfloat *c) { (void)a; (void)b; (void)c; }
static void glLightf(GLenum a, GLenum b, GLfloat c) { (void)a; (void)b; (void)c; }
static void glClipPlane(GLenum a, const double *b) { (void)a; (void)b; }
static void glLightModelfv(GLenum a, const GLfloat *b) { (void)a; (void)b; }
static void glLightModeli(GLenum a, GLint b) { (void)a; (void)b; }
static void glMaterialfv(GLenum a, GLenum b, const GLfloat *c) { (void)a; (void)b; (void)c; }
static void glMaterialf(GLenum a, GLenum b, GLfloat c) { (void)a; (void)b; (void)c; }
static void glFogi(GLenum a, GLint b) { (void)a; (void)b; }
static void glFogf(GLenum a, GLfloat b) { (void)a; (void)b; }
static void glFogfv(GLenum a, const GLfloat *b) { (void)a; (void)b; }
static void glColor4fv(const GLfloat *v) { (void)v; }
static void glNormal3fv(const GLfloat *v) { (void)v; }
static void glPointParameterf(GLenum a, GLfloat b) { (void)a; (void)b; }
static void glPointParameterfv(GLenum a, const GLfloat *b) { (void)a; (void)b; }
static void glActiveTexture(GLenum u) { (void)u; }
static void glBindTexture(GLenum t, GLuint n) { (void)t; (void)n; }
static void glTexEnvi(GLenum a, GLenum b, GLint c) { (void)a; (void)b; (void)c; }
static void glTexEnvfv(GLenum a, GLenum b, const GLfloat *c) { (void)a; (void)b; (void)c; }
static void glTexEnvf(GLenum a, GLenum b, GLfloat c) { (void)a; (void)b; (void)c; }
static void glMultiTexCoord4fv(GLenum a, const GLfloat *b) { (void)a; (void)b; }
static void glBindRenderbufferEXT(GLenum t, GLuint n) { (void)t; (void)n; }
static void glUseProgram(GLuint p) { (void)p; }
static void gles_es2_use_program(GLuint p) { (void)p; es2_use_calls++; }
static void glVertexAttrib4fv(GLuint i, const GLfloat *v) { (void)i; (void)v; }

/* FBO mock */
typedef struct { GLint color_type, color_obj; } MockFbo;
static GHashTable *mock_fbos;
static GLuint bound_fbo;
static GLboolean glIsFramebufferEXT(GLuint n) { return mock_fbos && g_hash_table_contains(mock_fbos, GUINT_TO_POINTER(n)); }
static GLuint gles_private_name(GLboolean (*in_use)(GLuint))
{ GLuint n = GLES_PRIVATE_NAME; while (in_use(n)) n++; return n; }
static void glBindFramebufferEXT(GLenum t, GLuint n)
{
    (void)t; bound_fbo = n;
    if (n && !g_hash_table_contains(mock_fbos, GUINT_TO_POINTER(n))) {
        g_hash_table_insert(mock_fbos, GUINT_TO_POINTER(n), g_new0(MockFbo, 1));
    }
}
static void glGetFramebufferAttachmentParameterivEXT(GLenum t, GLenum att, GLenum p, GLint *v)
{
    (void)t;
    MockFbo *f = g_hash_table_lookup(mock_fbos, GUINT_TO_POINTER(bound_fbo));
    if (!f || att != GL_COLOR_ATTACHMENT0_EXT) { *v = 0; return; }
    *v = p == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT ? f->color_type : f->color_obj;
}
static void glFramebufferTexture2DEXT(GLenum t, GLenum att, GLenum tt, GLuint obj, GLint lvl)
{
    (void)t; (void)tt; (void)lvl;
    MockFbo *f = g_hash_table_lookup(mock_fbos, GUINT_TO_POINTER(bound_fbo));
    if (f && att == GL_COLOR_ATTACHMENT0_EXT) { f->color_type = GL_TEXTURE; f->color_obj = (GLint)obj; }
}
static void glFramebufferRenderbufferEXT(GLenum t, GLenum att, GLenum rt, GLuint obj)
{
    (void)t; (void)rt;
    MockFbo *f = g_hash_table_lookup(mock_fbos, GUINT_TO_POINTER(bound_fbo));
    if (f && att == GL_COLOR_ATTACHMENT0_EXT) { f->color_type = GL_RENDERBUFFER_EXT; f->color_obj = (GLint)obj; }
}

/* Shader / program mock */
typedef struct { bool is_prog; GLenum type; char *src; GLuint shs[4]; int nsh; } MockGlsl;
static GHashTable *mock_glsl;
static GLuint next_glsl = 1;
static GLuint glCreateShader(GLenum type)
{
    GLuint id = next_glsl++;
    MockGlsl *m = g_new0(MockGlsl, 1); m->type = type;
    g_hash_table_insert(mock_glsl, GUINT_TO_POINTER(id), m);
    return id;
}
static GLuint glCreateProgram(void)
{
    GLuint id = next_glsl++;
    MockGlsl *m = g_new0(MockGlsl, 1); m->is_prog = true;
    g_hash_table_insert(mock_glsl, GUINT_TO_POINTER(id), m);
    return id;
}
static GLboolean glIsProgram(GLuint id)
{ MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(id)); return m && m->is_prog; }
static void glShaderSource(GLuint sh, GLsizei c, const GLchar *const *s, const GLint *l)
{
    (void)c; (void)l;
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(sh));
    assert(m && !m->is_prog);
    g_free(m->src); m->src = g_strdup(s[0]);
}
static void glCompileShader(GLuint sh) { (void)sh; }
static void glAttachShader(GLuint pr, GLuint sh)
{
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(pr));
    assert(m && m->is_prog && m->nsh < 4);
    m->shs[m->nsh++] = sh;
}
static void glDeleteShader(GLuint sh) { (void)sh; }
static void glGetShaderiv(GLuint sh, GLenum p, GLint *v)
{
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(sh));
    if (!m) { *v = 0; return; }
    *v = p == GL_SHADER_TYPE ? (GLint)m->type : (m->src ? (GLint)strlen(m->src) + 1 : 0);
}
static void glGetShaderSource(GLuint sh, GLsizei sz, GLsizei *len, GLchar *out)
{
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(sh));
    if (m && m->src) snprintf(out, sz, "%s", m->src);
    if (len) *len = m && m->src ? (GLsizei)strlen(m->src) : 0;
}
static void glGetAttachedShaders(GLuint pr, GLsizei max, GLsizei *n, GLuint *out)
{
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(pr));
    *n = m ? MIN(m->nsh, max) : 0;
    for (int i = 0; i < *n; i++) out[i] = m->shs[i];
}
static void glGetProgramiv(GLuint pr, GLenum p, GLint *v) { (void)pr; *v = (p == GL_LINK_STATUS); }
static void glGetActiveAttrib(GLuint pr, GLuint i, GLsizei b, GLsizei *l, GLint *s, GLenum *t, GLchar *n)
{ (void)pr; (void)i; (void)b; (void)l; (void)s; (void)t; *n = 0; }
static GLint glGetAttribLocation(GLuint pr, const GLchar *n) { (void)pr; (void)n; return -1; }
static void glBindAttribLocation(GLuint pr, GLuint loc, const GLchar *n) { (void)pr; (void)loc; (void)n; }
static void glGetActiveUniform(GLuint pr, GLuint i, GLsizei b, GLsizei *l, GLint *s, GLenum *t, GLchar *n)
{ (void)pr; (void)i; (void)b; (void)l; (void)s; (void)t; *n = 0; }
static GLint glGetUniformLocation(GLuint pr, const GLchar *n) { (void)pr; (void)n; return -1; }
static void glGetUniformiv(GLuint pr, GLint l, GLint *v) { (void)pr; (void)l; *v = 0; }
static void glGetUniformfv(GLuint pr, GLint l, GLfloat *v) { (void)pr; (void)l; *v = 0; }
static void glUniform1fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniform2fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniform3fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniform4fv(GLint l, GLsizei c, const GLfloat *v) { (void)l; (void)c; (void)v; }
static void glUniformMatrix2fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { (void)l; (void)c; (void)t; (void)v; }
static void glUniformMatrix3fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { (void)l; (void)c; (void)t; (void)v; }
static void glUniformMatrix4fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { (void)l; (void)c; (void)t; (void)v; }
static void glUniform1iv(GLint l, GLsizei c, const GLint *v) { (void)l; (void)c; (void)v; }
static void glUniform2iv(GLint l, GLsizei c, const GLint *v) { (void)l; (void)c; (void)v; }
static void glUniform3iv(GLint l, GLsizei c, const GLint *v) { (void)l; (void)c; (void)v; }
static void glUniform4iv(GLint l, GLsizei c, const GLint *v) { (void)l; (void)c; (void)v; }
static void gles_bind_layout_locations(GLuint pr) { (void)pr; }
static void gles_clip_link(GLuint pr) { (void)pr; }
static void gles_link_program(GLuint pr) { (void)pr; }
static void gles_fetch_link(GLuint pr) { (void)pr; }

static const GLenum snap_attachments[] = {
    GL_COLOR_ATTACHMENT0_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_STENCIL_ATTACHMENT_EXT,
};
#include "snapbase.h"
#include "snapgl.h"
#include "snapobj.h"

static void mock_glsl_free(gpointer p) { MockGlsl *m = p; g_free(m->src); g_free(m); }

static void check_rb_formats(void)
{
    assert(snap_rb_format(0x81A7 /* GL_DEPTH_COMPONENT32 */) == 0x81A6 /* GL_DEPTH_COMPONENT24 */);
    assert(snap_rb_format(0x1902 /* GL_DEPTH_COMPONENT */) == GL_DEPTH_COMPONENT16);
    assert(snap_rb_format(GL_RGBA) == GL_RGBA8);
    assert(snap_rb_format(GL_RGB) == GL_RGB8);
    assert(snap_rb_format(0x1901 /* GL_STENCIL_INDEX */) == 0x8D48 /* GL_STENCIL_INDEX8 */);
    assert(snap_rb_format(0x84F9 /* GL_DEPTH_STENCIL */) == GL_DEPTH24_STENCIL8_EXT);
    assert(snap_rb_format(0x8D62 /* GL_RGB565 */) == GL_RGB8);
    assert(snap_rb_format(GL_DEPTH24_STENCIL8_EXT) == GL_DEPTH24_STENCIL8_EXT);
}

static void check_glsl_v9_and_v8(void)
{
    const char *guest_fs =
        "#extension GL_ARB_texture_rectangle : require\n"
        "precision mediump float;\n"
        "uniform sampler2DRect u_tex;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "#if GL_ES\n"
        "  gl_FragColor = texture2DRect(u_tex, v_uv);\n"
        "#endif\n"
        "}\n";

#ifdef GLES_HOST_ANGLE
    CGLContextObj c2;
    assert(gles_angle_create(NULL, true, &c2) && !CGLSetCurrentContext(c2));
#endif
    /* 1. v9 round-trip: save original guest ES GLSL, restore & rewrite for this renderer */
    GLuint sh = glCreateShader(GL_FRAGMENT_SHADER);
    gles_glsl_src_set(sh, guest_fs);
    g_autofree char *host_src = gles_rewrite_glsl(GL_FRAGMENT_SHADER, guest_fs);
    const char *p = host_src;
    glShaderSource(sh, 1, &p, NULL);
    gh.glsl = g_hash_table_new(g_direct_hash, g_direct_equal);
    gh.glsl_next = 1;
    g_hash_table_insert(gh.glsl, GUINT_TO_POINTER(1), GUINT_TO_POINTER(sh));

    SnapW w = { g_byte_array_new() };
    snap_put_glsl(&w);

    /* Load v9 on this renderer */
    SnapR r = { w.b->data, w.b->len, 0, false };
    snap_get_glsl(&r, 9);
    assert(!r.bad && r.off == r.n);
    GLuint restored = GPOINTER_TO_UINT(g_hash_table_lookup(gh.glsl, GUINT_TO_POINTER(1)));
    assert(restored);
    /* Raw guest source must be preserved intact for subsequent cross-renderer saves */
    assert(gles_glsl_src_get(restored) && !strcmp(gles_glsl_src_get(restored), guest_fs));
    MockGlsl *m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(restored));
    assert(m && m->src);
#ifdef GLES_HOST_ANGLE
    assert(!g_str_has_prefix(m->src, "#version 120"));
    assert(strstr(m->src, "qemu_tex2DRect") != NULL);
#else
    assert(g_str_has_prefix(m->src, "#version 120\n"));
    assert(strstr(m->src, "ES_GL_ES") != NULL);
    assert(strstr(m->src, "texture2DRect") != NULL);
#endif
    g_byte_array_free(w.b, true);

    /* 2. Legacy v8 CGL blob (#version 120, no raw word) must still load on BOTH CGL and ANGLE */
    const char *cgl_v8_fs =
        "#version 120\n"
        "#define lowp\n#define mediump\n#define highp\n#define ES_GL_ES 1\n"
        "uniform sampler2D u_tex;\n"
        "void main() { gl_FragColor = vec4(1.0); }\n";
    SnapW w8 = { g_byte_array_new() };
    sw32(&w8, 1); /* next */
    sw32(&w8, 1); /* count */
    sw32(&w8, 1); /* guest id */
    sw32(&w8, 0); /* shader */
    sw32(&w8, GL_FRAGMENT_SHADER);
    swbytes(&w8, cgl_v8_fs, strlen(cgl_v8_fs));

    r = (SnapR){ w8.b->data, w8.b->len, 0, false };
    snap_get_glsl(&r, 8);
    assert(!r.bad && r.off == r.n);
    restored = GPOINTER_TO_UINT(g_hash_table_lookup(gh.glsl, GUINT_TO_POINTER(1)));
    m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(restored));
    assert(m && m->src);
#ifdef GLES_HOST_ANGLE
    /* Adapted for ANGLE: #version 120 stripped, default float precision added */
    assert(!strstr(m->src, "#version 120"));
    assert(strstr(m->src, "precision highp float;") != NULL);
#else
    /* Native CGL v8: passed through verbatim (no double #version 120) */
    assert(!strcmp(m->src, cgl_v8_fs));
#endif
    g_byte_array_free(w8.b, true);

    /* 3. Legacy v8 ANGLE blob (ES GLSL without #version 120) must load on BOTH ANGLE and CGL */
    SnapW w8a = { g_byte_array_new() };
    sw32(&w8a, 1); sw32(&w8a, 1); sw32(&w8a, 1); sw32(&w8a, 0);
    sw32(&w8a, GL_FRAGMENT_SHADER);
    swbytes(&w8a, guest_fs, strlen(guest_fs));
    r = (SnapR){ w8a.b->data, w8a.b->len, 0, false };
    snap_get_glsl(&r, 8);
    assert(!r.bad && r.off == r.n);
    restored = GPOINTER_TO_UINT(g_hash_table_lookup(gh.glsl, GUINT_TO_POINTER(1)));
    m = g_hash_table_lookup(mock_glsl, GUINT_TO_POINTER(restored));
#ifdef GLES_HOST_ANGLE
    assert(!strcmp(m->src, guest_fs));
#else
    assert(g_str_has_prefix(m->src, "#version 120\n"));
#endif
    g_byte_array_free(w8a.b, true);

#ifdef GLES_HOST_ANGLE
    /* 4. On ANGLE, snap_get_glsl in an ES 1.1 context (mixed share group) still restores shaders via helper */
    CGLContextObj c1;
    assert(gles_angle_create(NULL, false, &c1) && !CGLSetCurrentContext(c1));
    SnapW w9 = { g_byte_array_new() };
    sw32(&w9, 1); sw32(&w9, 1); sw32(&w9, 1); sw32(&w9, 0);
    sw32(&w9, GL_FRAGMENT_SHADER); sw32(&w9, 1);
    swbytes(&w9, guest_fs, strlen(guest_fs));
    r = (SnapR){ w9.b->data, w9.b->len, 0, false };
    snap_get_glsl(&r, 9);
    assert(!r.bad && r.off == r.n && angle_current == c1);
    assert(g_hash_table_lookup(gh.glsl, GUINT_TO_POINTER(1)) != NULL);
    g_byte_array_free(w9.b, true);
    CGLReleaseContext(c1);
    CGLReleaseContext(c2);
#endif
}

static void check_ctx_gl_and_fbos(void)
{
    GLESCtxGL s;
#ifdef GLES_HOST_ANGLE
    /* ES 1.1 capture on ANGLE must mirror front stencil & writemask to back and fill GL_FUNC_ADD */
    CGLContextObj c1;
    assert(gles_angle_create(NULL, false, &c1) && !CGLSetCurrentContext(c1));
    snap_capture_gl(&s);
    assert(s.stencil_back_wm == mock_st_wm);
    assert(s.st[1][0] == mock_front_st[0] && s.st[1][1] == mock_front_st[1]);
    assert(s.blend_eq_rgb == GL_FUNC_ADD && s.blend_eq_a == GL_FUNC_ADD);
    CGLReleaseContext(c1);
#else
    /* CGL loading an ANGLE ES 2.0 snapshot (shade_model == 0): must NOT clobber fixed-function
     * state and must call gles_es2_use_program; also back stencil falls back to st[0] when 0. */
    memset(&s, 0, sizeof(s));
    s.units = 1; s.mv_depth = 1; s.proj_depth = 1; s.unit[0].mat_depth = 1;
    s.st[0][0] = GL_ALWAYS; s.st[1][0] = 0;
    s.program = 7;
    gh.api_version = 2;
    fixed_calls = 0; es2_use_calls = 0; back_st_func = 0;
    snap_apply_gl(&s);
    assert(fixed_calls == 0);
    assert(es2_use_calls == 1);
    assert(back_st_func == GL_ALWAYS);

    /* CGL loading a sibling ANGLE context whose private drawable FBO 0x40000000 collides
     * with context 1's 0x40000000: must remap context 2's h->fbo and s.fbo to 0x40000001. */
    GLESHost h1 = { .fbo = GLES_PRIVATE_NAME };
    GLESHost h2 = { .fbo = GLES_PRIVATE_NAME };
    GLESCtxGL s1 = { .fbo = (GLint)GLES_PRIVATE_NAME };
    GLESCtxGL s2 = { .fbo = (GLint)GLES_PRIVATE_NAME };
    SnapW w1 = { g_byte_array_new() }, w2 = { g_byte_array_new() };
    /* FBO 0x40000000 -> tex 0x40000000 */
    sw32(&w1, 1); sw32(&w1, GLES_PRIVATE_NAME);
    sw32(&w1, GL_TEXTURE); sw32(&w1, GLES_PRIVATE_NAME); sw32(&w1, 0); sw32(&w1, GL_TEXTURE_2D);
    sw32(&w1, 0); sw32(&w1, 0); sw32(&w1, 0); sw32(&w1, 0);
    sw32(&w1, 0); sw32(&w1, 0); sw32(&w1, 0); sw32(&w1, 0);
    /* Sibling FBO 0x40000000 -> tex 0x40000001 */
    sw32(&w2, 1); sw32(&w2, GLES_PRIVATE_NAME);
    sw32(&w2, GL_TEXTURE); sw32(&w2, GLES_PRIVATE_NAME + 1); sw32(&w2, 0); sw32(&w2, GL_TEXTURE_2D);
    sw32(&w2, 0); sw32(&w2, 0); sw32(&w2, 0); sw32(&w2, 0);
    sw32(&w2, 0); sw32(&w2, 0); sw32(&w2, 0); sw32(&w2, 0);

    SnapR r1 = { w1.b->data, w1.b->len, 0, false };
    snap_get_framebuffers(&r1, &h1, &s1, false);
    SnapR r2 = { w2.b->data, w2.b->len, 0, false };
    snap_get_framebuffers(&r2, &h2, &s2, true);
    assert(h1.fbo == GLES_PRIVATE_NAME);
    assert(h2.fbo == GLES_PRIVATE_NAME + 1 && (GLuint)s2.fbo == GLES_PRIVATE_NAME + 1);
    MockFbo *f1 = g_hash_table_lookup(mock_fbos, GUINT_TO_POINTER(GLES_PRIVATE_NAME));
    MockFbo *f2 = g_hash_table_lookup(mock_fbos, GUINT_TO_POINTER(GLES_PRIVATE_NAME + 1));
    assert(f1 && f1->color_obj == (GLint)GLES_PRIVATE_NAME);
    assert(f2 && f2->color_obj == (GLint)(GLES_PRIVATE_NAME + 1));
    g_byte_array_free(w1.b, true);
    g_byte_array_free(w2.b, true);
#endif
}

int main(void)
{
    assert(SNAP_VERSION == 9);
    mock_fbos = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    mock_glsl = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, mock_glsl_free);
    check_rb_formats();
    check_glsl_v9_and_v8();
    check_ctx_gl_and_fbos();
    g_hash_table_destroy(mock_fbos);
    g_hash_table_destroy(mock_glsl);
    if (gh.glsl) g_hash_table_destroy(gh.glsl);
    if (gh.glsl_src) g_hash_table_destroy(gh.glsl_src);
    puts("PASS: cross-renderer (CGL <-> ANGLE) and SNAP_VERSION 8/9 snapshot compatibility");
    return 0;
}
