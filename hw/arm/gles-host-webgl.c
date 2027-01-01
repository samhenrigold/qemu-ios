/*
 * OpenGL ES 1.1 on WebGL 2 (and 2.0: gles-host-webgl-es2.c.inc), for the GL bridge in a browser (gles-host.c, as its ANGLE build sees it).
 *
 * WebGL has no fixed function and no share groups, so each guest context is a struct here: its calls only change that
 * struct, and a draw turns it into a shader variant, a block of uniforms and vertices. What WebGL has to do goes into
 * a batch of commands for the thread that owns the one WebGL context. That thread returns to its event loop between
 * batches, which the vCPU's cannot: Chrome recycles presented pictures and finishes fences only there. Any thread
 * with the BQL may call in; only a read back waits.
 *
 * Copyright (c) 2026 the qemu-ios contributors.
 */
#include "qemu/osdep.h"
#include "qemu/collect.h"
#include "qemu/doing.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "qemu/bitops.h"
#include <math.h>
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <webgl/webgl2.h>
#include "cpu.h"
#include "hw/arm/guest-services/gles.h"
#define ES1_IMPLEMENTATION
#include "gles-host-webgl.h"

#define UNITS       8       /* what a state saved on the Mac holds */
#define DRAW_UNITS  2       /* what the shaders sample: an MBX has no more */
#define ES2_ATTRIBS 16
#define MV_DEPTH    32
#define AUX_DEPTH   4
#define MAX_LEVELS  13
#define PANEL_W     320
#define PANEL_H     480

#define refuse(...) gles_host_refuse("webgl:" __VA_ARGS__)

/* ------------------------------------------------------------------ commands to the WebGL thread */

typedef struct { GLenum func, op[3]; GLint ref; GLuint mask, write; } Stencil;
#define PLAIN_STENCIL { GL_ALWAYS, { GL_KEEP, GL_KEEP, GL_KEEP }, 0, ~0u, ~0u }

/* Fixed-function raster state WebGL shares with ES 1.1. All words, so two are equal when their bytes are. */
typedef struct {
    GLint viewport[4], scissor[4];
    GLfloat depth_range[2], offset[2];
    GLenum blend[4], equation[2], depth_func, cull, front;
    Stencil stencil[2];     /* front, back: one in ES 1.1 */
    GLfloat blend_color[4]; /* ES 2.0's */
    uint32_t on;            /* RASTER_* */
} Raster;
enum {
    RASTER_BLEND = 1, RASTER_DEPTH = 2, RASTER_CULL = 4, RASTER_SCISSOR = 8, RASTER_STENCIL = 16, RASTER_OFFSET = 32,
    RASTER_DEPTH_WRITE = 64, RASTER_RED = 128, RASTER_GREEN = 256, RASTER_BLUE = 512, RASTER_ALPHA = 1024,
    RASTER_COLOR = RASTER_RED | RASTER_GREEN | RASTER_BLUE | RASTER_ALPHA,
};

/* Which shader a draw needs: per sampled unit, and for the rest of the pipeline. */
typedef struct {
    uint64_t unit[DRAW_UNITS], rest;
} Key;
enum { BASE_RGBA, BASE_RGB, BASE_ALPHA, BASE_LUMINANCE, BASE_LA };
enum { ENV_MODULATE, ENV_REPLACE, ENV_DECAL, ENV_BLEND, ENV_ADD, ENV_COMBINE };
/* Key.unit: on, base, mode, sprite coordinates, then for ENV_COMBINE two functions and per argument source and operand. */
#define UNIT_ON             1u
#define UNIT_BASE(k)        ((k) >> 1 & 7)
#define UNIT_MODE(k)        ((k) >> 4 & 7)
#define UNIT_SPRITE         (1u << 7)
#define UNIT_COMBINE(k, a)  ((k) >> (8 + 3 * (a)) & 7)
#define UNIT_SRC(k, a, i)   ((k) >> (14 + 15 * (a) + 5 * (i)) & 7)
#define UNIT_OP(k, a, i)    ((k) >> (17 + 15 * (a) + 5 * (i)) & 3)
/* Key.rest */
#define REST_ALPHA(k)       ((k) & 15)              /* 1 + func - GL_NEVER, 0 off */
#define REST_FOG(k)         ((k) >> 4 & 3)          /* linear, exp, exp2 */
#define REST_LIGHTING       (1u << 6)
#define REST_TWO_SIDE       (1u << 7)
#define REST_COLOR_MATERIAL (1u << 8)
#define REST_FLAT           (1u << 9)
#define REST_POINTS         (1u << 10)
#define REST_NORMALIZE      (1u << 11)
#define REST_LIGHTS(k)      ((k) >> 16 & 0xff)
#define REST_CLIPS(k)       ((k) >> 24 & 0x3f)

/* The uniform block, in vec4s. */
enum {
    U_MVP = 0, U_TEX = 4, U_ENV = 12, U_SCALE = 14, U_MISC = 15, U_BASIC,
    U_FOG_COLOR = U_BASIC, U_FOG, U_MV, U_NORMAL = U_MV + 4, U_POINT_ATT = U_NORMAL + 3, U_POINT, U_CLIP,
    U_SCENE = U_CLIP + 6, U_AMBIENT, U_DIFFUSE, U_SPECULAR, U_EMISSION, U_SHININESS, U_LIGHT, U_ALL = U_LIGHT + 8 * 6,
};

QEMU_BUILD_BUG_ON(U_AMBIENT != 34 || U_DIFFUSE != 35);     /* vertex_lighting spells them out */

typedef struct { GLfloat pos[4], color[4], tex[DRAW_UNITS][4], normal[3]; } Vertex;

enum { C_RASTER, C_DRAW, C_CLEAR, C_TEX_IMAGE, C_TEX_PACKED, C_TEX_SUB, C_TEX_PARAM, C_TEX_DELETE, C_MIPMAP, C_COPY, C_RB_STORAGE,
       C_RB_DELETE, C_FBO, C_FBO_DELETE, C_READ, C_PRESENT, C_LINK, C_LINKED, C_PROGRAM_DELETE, C_UNIFORM, C_DRAW2, C_NONE };
typedef struct { uint32_t op, size; } Cmd;
typedef struct { Cmd c; Raster raster; } CRaster;
typedef struct { Cmd c; Key key; GLuint fbo, tex[DRAW_UNITS]; GLenum mode; uint32_t first, count, nu; bool indexed;
                 GLfloat u[][4]; } CDraw;
typedef struct { Cmd c; GLuint fbo; GLbitfield mask; GLfloat color[4], depth; GLint stencil; } CClear;
typedef struct { Cmd c; GLuint id; GLint level, x, y; GLsizei w, h; uint8_t *rgba; } CTex;
typedef struct { Cmd c; GLuint id; GLint level; GLenum format; GLsizei w, h, size; uint8_t *data; } CPacked;
typedef struct { Cmd c; GLuint id; GLint p[5]; } CTexParam;
typedef struct { Cmd c; GLuint id; } CId;
typedef struct { Cmd c; GLuint fbo, from, tex; GLint level, xo, yo, x, y; GLsizei w, h; } CCopy;    /* from: a texture, in place of fbo */
typedef struct { Cmd c; GLuint id; GLenum format; GLsizei w, h; } CStorage;
typedef struct { Cmd c; GLuint id, color, depth, stencil; GLint level; bool texture; } CFbo;
typedef struct { Cmd c; GLuint fbo, tex; GLint x, y; GLsizei w, h; uint8_t *rgba; } CRead;
typedef struct { GLuint tex; GLint place[4], how[4]; } Plane;    /* x, y, w, h; rotation, flip */
typedef struct { Cmd c; Plane planes[2]; uint8_t *lut; double at; uint32_t *hash; } CPresent;

typedef struct {
    GByteArray *cmds, *verts;
    GArray *index;
    uint64_t seq;
} Batch;

static Batch *batch;
static uint64_t submitted, finished;
static QemuMutex done_lock;
static QemuCond done_cond;
static pthread_t webgl_thread;
static em_proxying_queue *webgl_queue;
static GLuint next_id;          /* our own names of WebGL objects, 0 for none */
static bool check_errors, record_pipelines, has_pvrtc;
static int salt;               /* IT_WEBGL_SALT=N: programs no cache has seen, as on a first visit */
static struct {
    uint64_t draws, batches, presents, programs, reads, causes[READ_CAUSES];
    double exec_ms, compile_ms, read_wait_ms, throttle_ms, call_ms;
} stats;

static void webgl_run(void *opaque);

static Batch *batch_new(void)
{
    Batch *b = g_new0(Batch, 1);

    b->cmds = g_byte_array_sized_new(16384);
    b->verts = g_byte_array_sized_new(16384);
    b->index = g_array_sized_new(false, false, sizeof(uint32_t), 1024);
    return b;
}

static void webgl_wait(uint64_t seq, double *ms)
{
    double t0 = emscripten_get_now();

    Doing before = doing(DOING_GRAPHICS);

    qemu_mutex_lock(&done_lock);
    while (finished < seq) qemu_cond_wait(&done_cond, &done_lock);
    qemu_mutex_unlock(&done_lock);
    doing(before);
    *ms += emscripten_get_now() - t0;
}

/* Hands what was recorded to the WebGL thread, which may be a few batches behind, not more. */
static void webgl_submit(void)
{
    if (!batch->cmds->len) return;
    batch->seq = ++submitted;
    emscripten_proxy_async(webgl_queue, webgl_thread, webgl_run, batch);
    batch = batch_new();
    if (submitted > 8) webgl_wait(submitted - 8, &stats.throttle_ms);
}

/* Room for a command, valid until the next one. */
static void *emit(uint32_t op, size_t size)
{
    guint at = batch->cmds->len;
    Cmd *c;

    size = ROUND_UP(size, 8);
    g_byte_array_set_size(batch->cmds, at + size);
    c = (Cmd *)(batch->cmds->data + at);
    memset(c, 0, size);
    c->op = op;
    c->size = size;
    return c;
}

/* ------------------------------------------------------------------ ES 1.1 state */

typedef struct {
    GLuint id;
    GLint w, h;             /* level 0's */
    uint32_t levels;        /* which levels have an image */
    unsigned base;
    GLint min, mag, wrap_s, wrap_t, max_level;
    bool packed;            /* PVRTC in WebGL too */
    bool gen_mipmap, sent;  /* sent: the parameters above are WebGL's */
} Tex;
typedef struct { GLuint id; GLint w, h; GLenum format; } Rb;
typedef struct { GLenum type; GLuint name; GLint level; } Attach;
typedef struct { GLuint id; Attach at[3]; bool dirty; } Fbo;    /* at: color, depth, stencil */

/* Framebuffers belong to the group too, as they do on the Mac's GL, whose saved states name them so. */
typedef struct { unsigned refs; GHashTable *tex, *rb, *fbo, *glsl; } Group;     /* glsl: ES 2.0's shaders and programs */

typedef struct { const uint8_t *p; GLint size, stride; GLenum type; bool on; } Array;
typedef struct { GLfloat m[MV_DEPTH][16]; int depth; } Stack;
typedef struct { Array array; bool normalized; unsigned bytes; GLfloat constant[4]; } Attrib;

typedef struct {
    bool on;
    GLuint bound;
    Tex zero;               /* texture 0 */
    GLint mode, combine[2], src[2][3], op[2][3], coord_replace;
    GLfloat color[4], scale[2], coord[4];
    Stack matrix;
    Array array;
} Unit;

typedef struct {
    GLfloat ambient[4], diffuse[4], specular[4], position[4], direction[3], exponent, cutoff, att[3];
} Light;

struct Es1Context {
    Group *group;
    GLenum error;
    Raster raster;
    GLfloat clear_color[4], clear_depth, line_width, point_size, alpha_ref, sample_value;
    GLint clear_stencil;
    bool sample_invert;
    GLenum alpha_func, shade, logic_op;
    GLint hint[5], unpack, pack;
    bool alpha_test, fog, lighting, color_material, normalize, rescale, sprite, logic, dither, a2c, a2one, coverage,
         multisample, point_smooth, line_smooth, light_on[8], clip_on[6];
    Light light[8];
    GLfloat scene[4], ambient[4], diffuse[4], specular[4], emission[4], shininess;
    bool two_side;
    GLint fog_mode;
    GLfloat fog_density, fog_start, fog_end, fog_color[4];
    GLfloat color[4], normal[3], point_min, point_max, point_fade, point_att[3], clip[6][4];
    GLenum matrix_mode;
    Stack mv, proj;
    Unit unit[UNITS];
    unsigned active, client;
    Array vertex, colors, normals;
    GLuint fbo, rb;
    bool es2;
    GLuint program;
    Attrib attrib[ES2_ATTRIBS];
};

static Es1Context *es;
static Raster recorded;     /* what the stream last set */
static bool recorded_valid;

int es1_none(void)
{
    if (es && !es->error) es->error = GL_INVALID_OPERATION;
    return 0;
}
static void fail(GLenum error) { if (!es->error) es->error = error; }

static Tex tex_new(void)
{
    return (Tex){ .id = ++next_id, .min = GL_NEAREST_MIPMAP_LINEAR, .mag = GL_LINEAR, .wrap_s = GL_REPEAT,
                  .wrap_t = GL_REPEAT, .max_level = 1000 };
}
static void tex_free(gpointer p)
{
    ((CId *)emit(C_TEX_DELETE, sizeof(CId)))->id = ((Tex *)p)->id;
    g_free(p);
}
static void rb_free(gpointer p)
{
    ((CId *)emit(C_RB_DELETE, sizeof(CId)))->id = ((Rb *)p)->id;
    g_free(p);
}
static void fbo_free(gpointer p)
{
    ((CId *)emit(C_FBO_DELETE, sizeof(CId)))->id = ((Fbo *)p)->id;
    g_free(p);
}
static void *named(GHashTable *t, GLuint name) { return name ? g_hash_table_lookup(t, GUINT_TO_POINTER(name)) : NULL; }

/* shortcut: a texture deleted in one context is gone at once from a sibling that still has it bound, where GL keeps
 * it until the unbind; keep a reference per binding if an app shares textures between threads. */
static Tex *bound_tex(unsigned u)
{
    Unit *t = &es->unit[u];
    return t->bound ? named(es->group->tex, t->bound) : &t->zero;
}

static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

static void stack_reset(Stack *s) { s->depth = 1; memcpy(s->m[0], identity, sizeof(identity)); }

static const GLfloat white[4] = { 1, 1, 1, 1 }, black[4] = { 0, 0, 0, 1 };

Es1Context *es1_create(Es1Context *share, bool es2)
{
    Es1Context *c = g_new0(Es1Context, 1);

    c->es2 = es2;
    for (int i = 0; i < ES2_ATTRIBS; i++) c->attrib[i].constant[3] = 1;

    if (share) {
        c->group = share->group;
        c->group->refs++;
    } else {
        c->group = g_new0(Group, 1);
        c->group->refs = 1;
        c->group->tex = g_hash_table_new_full(NULL, NULL, NULL, tex_free);
        c->group->rb = g_hash_table_new_full(NULL, NULL, NULL, rb_free);
        c->group->fbo = g_hash_table_new_full(NULL, NULL, NULL, fbo_free);
    }
    c->raster = (Raster){ .depth_range = { 0, 1 }, .blend = { GL_ONE, GL_ZERO, GL_ONE, GL_ZERO },
        .equation = { GL_FUNC_ADD, GL_FUNC_ADD }, .depth_func = GL_LESS, .cull = GL_BACK, .front = GL_CCW,
        .stencil = { PLAIN_STENCIL, PLAIN_STENCIL }, .on = RASTER_COLOR | RASTER_DEPTH_WRITE };
    c->clear_depth = c->line_width = c->point_size = c->sample_value = 1;
    c->alpha_func = GL_ALWAYS;
    c->shade = GL_SMOOTH;
    c->logic_op = GL_COPY;
    for (int i = 0; i < 5; i++) c->hint[i] = GL_DONT_CARE;
    c->unpack = c->pack = 4;
    c->dither = c->multisample = true;
    for (int i = 0; i < 8; i++) {
        c->light[i] = (Light){ .ambient = { 0, 0, 0, 1 }, .diffuse = { 0, 0, 0, 1 }, .specular = { 0, 0, 0, 1 },
                               .position = { 0, 0, 1, 0 }, .direction = { 0, 0, -1 }, .cutoff = 180, .att = { 1 } };
    }
    memcpy(c->light[0].diffuse, white, sizeof(white));
    memcpy(c->light[0].specular, white, sizeof(white));
    for (int i = 0; i < 4; i++) {
        c->scene[i] = c->ambient[i] = i < 3 ? 0.2f : 1;
        c->diffuse[i] = i < 3 ? 0.8f : 1;
    }
    memcpy(c->specular, black, sizeof(black));
    memcpy(c->emission, black, sizeof(black));
    memcpy(c->color, white, sizeof(white));
    c->fog_mode = GL_EXP;
    c->fog_density = c->fog_end = 1;
    c->normal[2] = 1;
    c->point_max = 64;
    c->point_fade = 1;
    c->point_att[0] = 1;
    c->matrix_mode = GL_MODELVIEW;
    stack_reset(&c->mv);
    stack_reset(&c->proj);
    for (int i = 0; i < UNITS; i++) {
        Unit *u = &c->unit[i];
        u->mode = u->combine[0] = u->combine[1] = GL_MODULATE;
        for (int a = 0; a < 2; a++) {
            u->src[a][0] = GL_TEXTURE;
            u->src[a][1] = GL_PREVIOUS;
            u->src[a][2] = GL_CONSTANT;
            for (int k = 0; k < 3; k++) u->op[a][k] = a || k == 2 ? GL_SRC_ALPHA : GL_SRC_COLOR;
            u->scale[a] = 1;
        }
        u->coord[3] = 1;
        u->zero = tex_new();
        stack_reset(&u->matrix);
    }
    return c;
}

void es1_destroy(Es1Context *c)
{
    for (int i = 0; i < UNITS; i++) ((CId *)emit(C_TEX_DELETE, sizeof(CId)))->id = c->unit[i].zero.id;
    if (!--c->group->refs) {
        g_hash_table_destroy(c->group->tex);
        g_hash_table_destroy(c->group->rb);
        g_hash_table_destroy(c->group->fbo);
        if (c->group->glsl) g_hash_table_destroy(c->group->glsl);
        g_free(c->group);
    }
    if (es == c) es = NULL;
    g_free(c);
}

void es1_make_current(Es1Context *c) { es = c; }

/* ---- matrices ---- */

static void mul(GLfloat out[16], const GLfloat a[16], const GLfloat b[16])
{
    GLfloat r[16];

    for (int c = 0; c < 4; c++) {
        for (int i = 0; i < 4; i++) {
            r[c * 4 + i] = a[i] * b[c * 4] + a[4 + i] * b[c * 4 + 1] + a[8 + i] * b[c * 4 + 2] + a[12 + i] * b[c * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}
static void transform(GLfloat out[4], const GLfloat m[16], const GLfloat v[4])
{
    for (int i = 0; i < 4; i++) out[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2] + m[12 + i] * v[3];
}
static Stack *stack(int *max)
{
    *max = es->matrix_mode == GL_MODELVIEW ? MV_DEPTH : AUX_DEPTH;
    return es->matrix_mode == GL_MODELVIEW ? &es->mv : es->matrix_mode == GL_PROJECTION ? &es->proj :
           &es->unit[es->active].matrix;
}
static GLfloat *top(Stack *s) { return s->m[s->depth - 1]; }
static GLfloat *current(void) { int max; return top(stack(&max)); }

/* The inverse of m's upper 3x3, as rows of the transform a normal takes: n * M^-1. */
static void normal_matrix(GLfloat out[3][4], const GLfloat m[16])
{
    GLfloat a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
    GLfloat cof[9] = { e * i - f * h, f * g - d * i, d * h - e * g, c * h - b * i, a * i - c * g, b * g - a * h,
                       b * f - c * e, c * d - a * f, a * e - b * d };
    GLfloat det = a * cof[0] + b * cof[1] + c * cof[2];

    for (int k = 0; k < 9; k++) out[k / 3][k % 3] = det ? cof[k] / det : 0;
}
/* A plane under the inverse transpose of m, as glClipPlanef stores it. */
static void plane_to_eye(GLfloat out[4], const GLfloat m[16], const GLfloat p[4])
{
    GLfloat n[3][4], t[3] = { m[12], m[13], m[14] };

    normal_matrix(n, m);
    for (int r = 0; r < 3; r++) out[r] = n[r][0] * p[0] + n[r][1] * p[1] + n[r][2] * p[2];
    out[3] = p[3] - (out[0] * t[0] + out[1] * t[1] + out[2] * t[2]);
}

void es1_glMatrixMode(GLenum mode)
{
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) fail(GL_INVALID_ENUM);
    else es->matrix_mode = mode;
}
void es1_glPushMatrix(void)
{
    int max;
    Stack *s = stack(&max);

    if (s->depth == max) { fail(GL_STACK_OVERFLOW); return; }
    memcpy(s->m[s->depth], s->m[s->depth - 1], sizeof(identity));
    s->depth++;
}
void es1_glPopMatrix(void)
{
    int max;
    Stack *s = stack(&max);

    if (s->depth == 1) fail(GL_STACK_UNDERFLOW);
    else s->depth--;
}
void es1_glLoadIdentity(void) { memcpy(current(), identity, sizeof(identity)); }
void es1_glLoadMatrixf(const GLfloat *m) { memcpy(current(), m, sizeof(identity)); }
void es1_glMultMatrixf(const GLfloat *m) { mul(current(), current(), m); }
void es1_glTranslatef(GLfloat x, GLfloat y, GLfloat z)
{
    es1_glMultMatrixf((GLfloat[16]){ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1 });
}
void es1_glScalef(GLfloat x, GLfloat y, GLfloat z)
{
    es1_glMultMatrixf((GLfloat[16]){ x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1 });
}
void es1_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
    GLfloat n = sqrtf(x * x + y * y + z * z), s = sinf(angle * (float)M_PI / 180), c = cosf(angle * (float)M_PI / 180), k = 1 - c;

    if (!n) return;
    x /= n; y /= n; z /= n;
    es1_glMultMatrixf((GLfloat[16]){ x * x * k + c, y * x * k + z * s, x * z * k - y * s, 0,
                                     x * y * k - z * s, y * y * k + c, y * z * k + x * s, 0,
                                     x * z * k + y * s, y * z * k - x * s, z * z * k + c, 0, 0, 0, 0, 1 });
}
void es1_glOrthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
    if (l == r || b == t || n == f) { fail(GL_INVALID_VALUE); return; }
    es1_glMultMatrixf((GLfloat[16]){ 2 / (r - l), 0, 0, 0, 0, 2 / (t - b), 0, 0, 0, 0, -2 / (f - n), 0,
                                     -(r + l) / (r - l), -(t + b) / (t - b), -(f + n) / (f - n), 1 });
}
void es1_glFrustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
    if (l == r || b == t || n == f || n <= 0 || f <= 0) { fail(GL_INVALID_VALUE); return; }
    es1_glMultMatrixf((GLfloat[16]){ 2 * n / (r - l), 0, 0, 0, 0, 2 * n / (t - b), 0, 0,
                                     (r + l) / (r - l), (t + b) / (t - b), -(f + n) / (f - n), -1,
                                     0, 0, -2 * f * n / (f - n), 0 });
}

/* ---- switches and plain state ---- */

static const struct { GLenum cap; uint32_t bit; } raster_caps[] = {
    { GL_BLEND, RASTER_BLEND }, { GL_DEPTH_TEST, RASTER_DEPTH }, { GL_CULL_FACE, RASTER_CULL },
    { GL_SCISSOR_TEST, RASTER_SCISSOR }, { GL_STENCIL_TEST, RASTER_STENCIL }, { GL_POLYGON_OFFSET_FILL, RASTER_OFFSET },
};
static uint32_t raster_cap(GLenum cap)
{
    for (unsigned i = 0; i < ARRAY_SIZE(raster_caps); i++) {
        if (raster_caps[i].cap == cap) return raster_caps[i].bit;
    }
    return 0;
}
static bool *cap_flag(GLenum cap)
{
    if (cap >= GL_LIGHT0 && cap <= GL_LIGHT7) return &es->light_on[cap - GL_LIGHT0];
    if (cap >= GL_CLIP_PLANE0 && cap <= GL_CLIP_PLANE5) return &es->clip_on[cap - GL_CLIP_PLANE0];
    switch (cap) {
    case GL_TEXTURE_2D: return &es->unit[es->active].on;
    case GL_ALPHA_TEST: return &es->alpha_test;
    case GL_FOG: return &es->fog;
    case GL_LIGHTING: return &es->lighting;
    case GL_COLOR_MATERIAL: return &es->color_material;
    case GL_NORMALIZE: return &es->normalize;
    case GL_RESCALE_NORMAL: return &es->rescale;
    case GL_POINT_SPRITE_OES: return &es->sprite;
    case GL_COLOR_LOGIC_OP: return &es->logic;
    case GL_DITHER: return &es->dither;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: return &es->a2c;
    case GL_SAMPLE_ALPHA_TO_ONE: return &es->a2one;
    case GL_SAMPLE_COVERAGE: return &es->coverage;
    case GL_MULTISAMPLE: return &es->multisample;
    case GL_POINT_SMOOTH: return &es->point_smooth;
    case GL_LINE_SMOOTH: return &es->line_smooth;
    default: return NULL;
    }
}
static void set_cap(GLenum cap, bool on)
{
    uint32_t bit = raster_cap(cap);
    bool *flag = bit ? NULL : cap_flag(cap);

    if (bit) es->raster.on = on ? es->raster.on | bit : es->raster.on & ~bit;
    else if (flag) *flag = on;
    else fail(GL_INVALID_ENUM);
}
void es1_glEnable(GLenum cap) { set_cap(cap, true); }
void es1_glDisable(GLenum cap) { set_cap(cap, false); }
GLboolean es1_glIsEnabled(GLenum cap)
{
    uint32_t bit = raster_cap(cap);
    bool *flag = bit ? NULL : cap_flag(cap);

    if (bit) return !!(es->raster.on & bit);
    if (flag) return *flag;
    fail(GL_INVALID_ENUM);
    return GL_FALSE;
}

void es1_glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (w < 0 || h < 0) { fail(GL_INVALID_VALUE); return; }
    memcpy(es->raster.viewport, (GLint[4]){ x, y, w, h }, 16);
}
void es1_glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (w < 0 || h < 0) { fail(GL_INVALID_VALUE); return; }
    memcpy(es->raster.scissor, (GLint[4]){ x, y, w, h }, 16);
}
static GLfloat clamp01(GLfloat v) { return v > 0 ? MIN(v, 1) : 0; }
void es1_glDepthRangef(GLfloat n, GLfloat f) { es->raster.depth_range[0] = clamp01(n); es->raster.depth_range[1] = clamp01(f); }
void es1_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    memcpy(es->clear_color, (GLfloat[4]){ clamp01(r), clamp01(g), clamp01(b), clamp01(a) }, 16);
}
void es1_glClearDepthf(GLfloat d) { es->clear_depth = clamp01(d); }
void es1_glClearStencil(GLint s) { es->clear_stencil = s; }
void es1_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    es->raster.on = (es->raster.on & ~RASTER_COLOR) | (r ? RASTER_RED : 0) | (g ? RASTER_GREEN : 0) |
                    (b ? RASTER_BLUE : 0) | (a ? RASTER_ALPHA : 0);
}
void es1_glDepthMask(GLboolean on)
{
    es->raster.on = on ? es->raster.on | RASTER_DEPTH_WRITE : es->raster.on & ~RASTER_DEPTH_WRITE;
}
static bool compare_ok(GLenum func)
{
    if (func >= GL_NEVER && func <= GL_ALWAYS) return true;
    fail(GL_INVALID_ENUM);
    return false;
}
void es1_glDepthFunc(GLenum func) { if (compare_ok(func)) es->raster.depth_func = func; }
void es1_glAlphaFunc(GLenum func, GLfloat ref)
{
    if (compare_ok(func)) { es->alpha_func = func; es->alpha_ref = clamp01(ref); }
}
static bool has_face(GLenum face, int i) { return face == GL_FRONT_AND_BACK || face == (i ? GL_BACK : GL_FRONT); }
static bool face_ok(GLenum face)
{
    if (has_face(face, 0) || has_face(face, 1)) return true;
    fail(GL_INVALID_ENUM);
    return false;
}
static void stencil_func(GLenum face, GLenum func, GLint ref, GLuint mask)
{
    if (!face_ok(face) || !compare_ok(func)) return;
    for (int i = 0; i < 2; i++) {
        Stencil *s = &es->raster.stencil[i];
        if (has_face(face, i)) *s = (Stencil){ func, { s->op[0], s->op[1], s->op[2] }, ref, mask, s->write };
    }
}
static void stencil_mask(GLenum face, GLuint mask)
{
    if (!face_ok(face)) return;
    for (int i = 0; i < 2; i++) if (has_face(face, i)) es->raster.stencil[i].write = mask;
}
static void stencil_op(GLenum face, GLenum f, GLenum zf, GLenum zp)
{
    GLenum op[3] = { f, zf, zp };

    if (!face_ok(face)) return;
    for (int i = 0; i < 3; i++) {
        if (op[i] != GL_KEEP && op[i] != GL_ZERO && op[i] != GL_REPLACE && op[i] != GL_INCR && op[i] != GL_DECR &&
            op[i] != GL_INVERT && op[i] != GL_INCR_WRAP && op[i] != GL_DECR_WRAP) { fail(GL_INVALID_ENUM); return; }
    }
    for (int i = 0; i < 2; i++) if (has_face(face, i)) memcpy(es->raster.stencil[i].op, op, sizeof(op));
}
void es1_glStencilFunc(GLenum func, GLint ref, GLuint mask) { stencil_func(GL_FRONT_AND_BACK, func, ref, mask); }
void es1_glStencilMask(GLuint mask) { stencil_mask(GL_FRONT_AND_BACK, mask); }
void es1_glStencilOp(GLenum f, GLenum zf, GLenum zp) { stencil_op(GL_FRONT_AND_BACK, f, zf, zp); }
void es1_glBlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da)
{
    GLenum f[4] = { s, d, sa, da };

    for (int i = 0; i < 4; i++) {
        if (f[i] > GL_ONE && (f[i] < GL_SRC_COLOR || f[i] > GL_SRC_ALPHA_SATURATE) &&
            !(es->es2 && f[i] >= GL_CONSTANT_COLOR && f[i] <= GL_ONE_MINUS_CONSTANT_ALPHA)) { fail(GL_INVALID_ENUM); return; }
    }
    memcpy(es->raster.blend, f, sizeof(f));
}
void es1_glBlendFunc(GLenum s, GLenum d) { es1_glBlendFuncSeparate(s, d, s, d); }
void es1_glBlendEquationSeparate(GLenum rgb, GLenum a)
{
    GLenum e[2] = { rgb, a };

    for (int i = 0; i < 2; i++) {
        if (e[i] != GL_FUNC_ADD && e[i] != GL_FUNC_SUBTRACT && e[i] != GL_FUNC_REVERSE_SUBTRACT && e[i] != GL_MIN &&
            e[i] != GL_MAX) { fail(GL_INVALID_ENUM); return; }
    }
    memcpy(es->raster.equation, e, sizeof(e));
}
void es1_glBlendEquation(GLenum e) { es1_glBlendEquationSeparate(e, e); }
void es1_glCullFace(GLenum f)
{
    if (f == GL_FRONT || f == GL_BACK || f == GL_FRONT_AND_BACK) es->raster.cull = f;
    else fail(GL_INVALID_ENUM);
}
void es1_glFrontFace(GLenum f)
{
    if (f == GL_CW || f == GL_CCW) es->raster.front = f;
    else fail(GL_INVALID_ENUM);
}
void es1_glPolygonOffset(GLfloat factor, GLfloat units) { es->raster.offset[0] = factor; es->raster.offset[1] = units; }
void es1_glLineWidth(GLfloat w) { if (w > 0) es->line_width = w; else fail(GL_INVALID_VALUE); }
void es1_glPointSize(GLfloat s) { if (s > 0) es->point_size = s; else fail(GL_INVALID_VALUE); }
void es1_glSampleCoverage(GLclampf v, GLboolean invert) { es->sample_value = clamp01(v); es->sample_invert = invert; }
void es1_glShadeModel(GLenum m) { if (m == GL_FLAT || m == GL_SMOOTH) es->shade = m; else fail(GL_INVALID_ENUM); }
void es1_glLogicOp(GLenum op) { if (op >= GL_CLEAR && op <= GL_SET) es->logic_op = op; else fail(GL_INVALID_ENUM); }
static const GLenum hints[5] = { GL_PERSPECTIVE_CORRECTION_HINT, GL_POINT_SMOOTH_HINT, GL_LINE_SMOOTH_HINT, GL_FOG_HINT,
                                 GL_GENERATE_MIPMAP_HINT };
void es1_glHint(GLenum target, GLenum mode)
{
    for (int i = 0; i < 5; i++) {
        if (hints[i] == target && mode >= GL_DONT_CARE && mode <= GL_NICEST) { es->hint[i] = mode; return; }
    }
    fail(GL_INVALID_ENUM);
}
void es1_glPixelStorei(GLenum p, GLint v)
{
    if (p != GL_UNPACK_ALIGNMENT && p != GL_PACK_ALIGNMENT) fail(GL_INVALID_ENUM);
    else if (v != 1 && v != 2 && v != 4 && v != 8) fail(GL_INVALID_VALUE);
    else if (p == GL_PACK_ALIGNMENT) es->pack = v;
    else es->unpack = v;
}
void es1_glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { memcpy(es->color, (GLfloat[4]){ r, g, b, a }, 16); }
void es1_glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) { es1_glColor4f(r / 255.f, g / 255.f, b / 255.f, a / 255.f); }
void es1_glNormal3f(GLfloat x, GLfloat y, GLfloat z) { memcpy(es->normal, (GLfloat[3]){ x, y, z }, 12); }
void es1_glMultiTexCoord4f(GLenum t, GLfloat s, GLfloat tt, GLfloat r, GLfloat q)
{
    if (t < GL_TEXTURE0 || t >= GL_TEXTURE0 + UNITS) fail(GL_INVALID_ENUM);
    else memcpy(es->unit[t - GL_TEXTURE0].coord, (GLfloat[4]){ s, tt, r, q }, 16);
}
void es1_glClipPlanef(GLenum p, const GLfloat *eq)
{
    if (p < GL_CLIP_PLANE0 || p > GL_CLIP_PLANE5) fail(GL_INVALID_ENUM);
    else plane_to_eye(es->clip[p - GL_CLIP_PLANE0], top(&es->mv), eq);
}
void es1_glGetClipPlanef(GLenum p, GLfloat *eq)
{
    if (p < GL_CLIP_PLANE0 || p > GL_CLIP_PLANE5) fail(GL_INVALID_ENUM);
    else memcpy(eq, es->clip[p - GL_CLIP_PLANE0], 16);
}
GLenum es1_glGetError(void)
{
    GLenum e = es ? es->error : GL_NO_ERROR;

    if (es) es->error = GL_NO_ERROR;
    return e;
}
const GLubyte *es1_glGetString(GLenum name)
{
    return (const GLubyte *)(name == GL_VERSION ? (es && es->es2 ? "OpenGL ES 2.0" : "OpenGL ES-CM 1.1") : name == GL_RENDERER ? "WebGL 2" : "");
}
void es1_glFinish(void) {}
void es1_glFlush(void) { webgl_submit(); }

/* A fence is done once set: the guest's texels and arrays were copied at the call that named them. */
static bool fences[1024];
void es1_glGenFencesNV(GLsizei n, GLuint *f)
{
    for (GLsizei i = 0, k = 1; i < n; i++) {
        while (k < (GLsizei)ARRAY_SIZE(fences) && fences[k]) k++;
        f[i] = k < (GLsizei)ARRAY_SIZE(fences) ? k : 0;
        fences[f[i]] = f[i] != 0;
    }
}
void es1_glDeleteFencesNV(GLsizei n, const GLuint *f)
{
    for (GLsizei i = 0; i < n; i++) if (f[i] < ARRAY_SIZE(fences)) fences[f[i]] = false;
}
void es1_glSetFenceNV(GLuint f, GLenum condition) {}
GLboolean es1_glIsFenceNV(GLuint f) { return f < ARRAY_SIZE(fences) && fences[f]; }
GLboolean es1_glTestFenceNV(GLuint f) { return GL_TRUE; }
void es1_glFinishFenceNV(GLuint f) {}

/* ---- lights, material, fog, points ---- */

void es1_glLightfv(GLenum light, GLenum p, const GLfloat *v)
{
    Light *l = &es->light[(light - GL_LIGHT0) & 7];

    if (light < GL_LIGHT0 || light > GL_LIGHT7) { fail(GL_INVALID_ENUM); return; }
    switch (p) {
    case GL_AMBIENT: memcpy(l->ambient, v, 16); break;
    case GL_DIFFUSE: memcpy(l->diffuse, v, 16); break;
    case GL_SPECULAR: memcpy(l->specular, v, 16); break;
    case GL_POSITION: transform(l->position, top(&es->mv), v); break;
    case GL_SPOT_DIRECTION: {
        GLfloat d[4];
        transform(d, top(&es->mv), (GLfloat[4]){ v[0], v[1], v[2], 0 });
        memcpy(l->direction, d, 12);
        break;
    }
    case GL_SPOT_EXPONENT: l->exponent = v[0]; break;
    case GL_SPOT_CUTOFF: l->cutoff = v[0]; break;
    case GL_CONSTANT_ATTENUATION: l->att[0] = v[0]; break;
    case GL_LINEAR_ATTENUATION: l->att[1] = v[0]; break;
    case GL_QUADRATIC_ATTENUATION: l->att[2] = v[0]; break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glLightf(GLenum light, GLenum p, GLfloat v)
{
    if (p < GL_SPOT_EXPONENT) fail(GL_INVALID_ENUM);
    else es1_glLightfv(light, p, &v);
}
void es1_glGetLightfv(GLenum light, GLenum p, GLfloat *v)
{
    Light *l = &es->light[(light - GL_LIGHT0) & 7];

    if (light < GL_LIGHT0 || light > GL_LIGHT7) { fail(GL_INVALID_ENUM); return; }
    switch (p) {
    case GL_AMBIENT: memcpy(v, l->ambient, 16); break;
    case GL_DIFFUSE: memcpy(v, l->diffuse, 16); break;
    case GL_SPECULAR: memcpy(v, l->specular, 16); break;
    case GL_POSITION: memcpy(v, l->position, 16); break;
    case GL_SPOT_DIRECTION: memcpy(v, l->direction, 12); break;
    case GL_SPOT_EXPONENT: *v = l->exponent; break;
    case GL_SPOT_CUTOFF: *v = l->cutoff; break;
    case GL_CONSTANT_ATTENUATION: *v = l->att[0]; break;
    case GL_LINEAR_ATTENUATION: *v = l->att[1]; break;
    case GL_QUADRATIC_ATTENUATION: *v = l->att[2]; break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glLightModelfv(GLenum p, const GLfloat *v)
{
    if (p == GL_LIGHT_MODEL_AMBIENT) memcpy(es->scene, v, 16);
    else if (p == GL_LIGHT_MODEL_TWO_SIDE) es->two_side = v[0] != 0;
    else fail(GL_INVALID_ENUM);
}
void es1_glLightModelf(GLenum p, GLfloat v)
{
    if (p == GL_LIGHT_MODEL_TWO_SIDE) es->two_side = v != 0;
    else fail(GL_INVALID_ENUM);
}
void es1_glMaterialfv(GLenum face, GLenum p, const GLfloat *v)
{
    if (face != GL_FRONT_AND_BACK) { fail(GL_INVALID_ENUM); return; }
    switch (p) {
    case GL_AMBIENT: memcpy(es->ambient, v, 16); break;
    case GL_DIFFUSE: memcpy(es->diffuse, v, 16); break;
    case GL_AMBIENT_AND_DIFFUSE: memcpy(es->ambient, v, 16); memcpy(es->diffuse, v, 16); break;
    case GL_SPECULAR: memcpy(es->specular, v, 16); break;
    case GL_EMISSION: memcpy(es->emission, v, 16); break;
    case GL_SHININESS: es->shininess = v[0]; break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glMaterialf(GLenum face, GLenum p, GLfloat v)
{
    if (p != GL_SHININESS) fail(GL_INVALID_ENUM);
    else es1_glMaterialfv(face, p, &v);
}
void es1_glGetMaterialfv(GLenum face, GLenum p, GLfloat *v)
{
    switch (p) {
    case GL_AMBIENT: memcpy(v, es->ambient, 16); break;
    case GL_DIFFUSE: memcpy(v, es->diffuse, 16); break;
    case GL_SPECULAR: memcpy(v, es->specular, 16); break;
    case GL_EMISSION: memcpy(v, es->emission, 16); break;
    case GL_SHININESS: *v = es->shininess; break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glFogfv(GLenum p, const GLfloat *v)
{
    switch (p) {
    case GL_FOG_MODE:
        if (v[0] == GL_LINEAR || v[0] == GL_EXP || v[0] == GL_EXP2) es->fog_mode = v[0];
        else fail(GL_INVALID_ENUM);
        break;
    case GL_FOG_DENSITY: es->fog_density = v[0]; break;
    case GL_FOG_START: es->fog_start = v[0]; break;
    case GL_FOG_END: es->fog_end = v[0]; break;
    case GL_FOG_COLOR: memcpy(es->fog_color, v, 16); break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glFogf(GLenum p, GLfloat v)
{
    if (p == GL_FOG_COLOR) fail(GL_INVALID_ENUM);
    else es1_glFogfv(p, &v);
}
void es1_glPointParameterfv(GLenum p, const GLfloat *v)
{
    switch (p) {
    case GL_POINT_SIZE_MIN: es->point_min = v[0]; break;
    case GL_POINT_SIZE_MAX: es->point_max = v[0]; break;
    case GL_POINT_FADE_THRESHOLD_SIZE: es->point_fade = v[0]; break;
    case GL_POINT_DISTANCE_ATTENUATION: memcpy(es->point_att, v, 12); break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es1_glPointParameterf(GLenum p, GLfloat v)
{
    if (p == GL_POINT_DISTANCE_ATTENUATION) fail(GL_INVALID_ENUM);
    else es1_glPointParameterfv(p, &v);
}

/* ---- texture environment ---- */

static const GLenum env_modes[] = { GL_MODULATE, GL_REPLACE, GL_DECAL, GL_BLEND, GL_ADD, GL_COMBINE };
static const GLenum env_functions[] = { GL_REPLACE, GL_MODULATE, GL_ADD, GL_ADD_SIGNED, GL_INTERPOLATE, GL_SUBTRACT,
                                        GL_DOT3_RGB, GL_DOT3_RGBA };
static const GLenum env_sources[] = { GL_TEXTURE, GL_CONSTANT, GL_PRIMARY_COLOR, GL_PREVIOUS, GL_TEXTURE0, GL_TEXTURE1 };
static const GLenum env_operands[] = { GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA };

static int index_of(const GLenum *t, unsigned n, GLenum v)
{
    for (unsigned i = 0; i < n; i++) if (t[i] == v) return i;
    return -1;
}
#define INDEX_OF(t, v) index_of(t, ARRAY_SIZE(t), v)

/* The integer parameter p of the active unit, and the values it may take. */
static GLint *env_int(GLenum target, GLenum p, const GLenum **allowed, unsigned *n)
{
    Unit *u = &es->unit[es->active];
    static const GLenum booleans[] = { GL_FALSE, GL_TRUE };

    if (target == GL_POINT_SPRITE_OES && p == GL_COORD_REPLACE_OES) {
        *allowed = booleans; *n = 2;
        return &u->coord_replace;
    }
    if (target != GL_TEXTURE_ENV) return NULL;
    switch (p) {
    case GL_TEXTURE_ENV_MODE: *allowed = env_modes; *n = ARRAY_SIZE(env_modes); return &u->mode;
    case GL_COMBINE_RGB: *allowed = env_functions; *n = ARRAY_SIZE(env_functions); return &u->combine[0];
    case GL_COMBINE_ALPHA: *allowed = env_functions; *n = 6; return &u->combine[1];
    case GL_SRC0_RGB ... GL_SRC2_RGB:
        *allowed = env_sources; *n = ARRAY_SIZE(env_sources); return &u->src[0][p - GL_SRC0_RGB];
    case GL_SRC0_ALPHA ... GL_SRC2_ALPHA:
        *allowed = env_sources; *n = ARRAY_SIZE(env_sources); return &u->src[1][p - GL_SRC0_ALPHA];
    case GL_OPERAND0_RGB ... GL_OPERAND2_RGB: *allowed = env_operands; *n = 4; return &u->op[0][p - GL_OPERAND0_RGB];
    case GL_OPERAND0_ALPHA ... GL_OPERAND2_ALPHA:
        *allowed = env_operands + 2; *n = 2; return &u->op[1][p - GL_OPERAND0_ALPHA];
    default: return NULL;
    }
}
static GLfloat *env_float(GLenum target, GLenum p)
{
    Unit *u = &es->unit[es->active];

    return target != GL_TEXTURE_ENV ? NULL : p == GL_TEXTURE_ENV_COLOR ? u->color : p == GL_RGB_SCALE ? &u->scale[0] :
           p == GL_ALPHA_SCALE ? &u->scale[1] : NULL;
}
void es1_glTexEnvfv(GLenum target, GLenum p, const GLfloat *v)
{
    const GLenum *allowed;
    unsigned n;
    GLint *i = env_int(target, p, &allowed, &n);
    GLfloat *f = i ? NULL : env_float(target, p);

    if (i && index_of(allowed, n, (GLenum)v[0]) >= 0) *i = v[0];
    else if (i || !f) fail(GL_INVALID_ENUM);
    else if (p == GL_TEXTURE_ENV_COLOR) for (int k = 0; k < 4; k++) f[k] = clamp01(v[k]);
    else if (v[0] == 1 || v[0] == 2 || v[0] == 4) *f = v[0];
    else fail(GL_INVALID_VALUE);
}
void es1_glTexEnvf(GLenum target, GLenum p, GLfloat v)
{
    if (p == GL_TEXTURE_ENV_COLOR) fail(GL_INVALID_ENUM);
    else es1_glTexEnvfv(target, p, &v);
}
void es1_glTexEnviv(GLenum target, GLenum p, const GLint *v)
{
    GLfloat f[4] = { v[0] };

    if (p == GL_TEXTURE_ENV_COLOR) for (int k = 0; k < 4; k++) f[k] = (2.0f * v[k] + 1) / 4294967295.0f;
    es1_glTexEnvfv(target, p, f);
}
void es1_glGetTexEnvfv(GLenum target, GLenum p, GLfloat *v)
{
    const GLenum *allowed;
    unsigned n;
    GLint *i = env_int(target, p, &allowed, &n);
    GLfloat *f = i ? NULL : env_float(target, p);

    if (i) *v = *i;
    else if (f) memcpy(v, f, p == GL_TEXTURE_ENV_COLOR ? 16 : 4);
    else fail(GL_INVALID_ENUM);
}
void es1_glGetTexEnviv(GLenum target, GLenum p, GLint *v)
{
    GLfloat f[4] = { 0 };

    es1_glGetTexEnvfv(target, p, f);
    if (p == GL_TEXTURE_ENV_COLOR) for (int k = 0; k < 4; k++) v[k] = f[k] * 2147483647.0;
    else v[0] = f[0];
}

/* ---- textures ---- */

void es1_glActiveTexture(GLenum t)
{
    if (t < GL_TEXTURE0 || t >= GL_TEXTURE0 + UNITS) fail(GL_INVALID_ENUM);
    else es->active = t - GL_TEXTURE0;
}
void es1_glClientActiveTexture(GLenum t)
{
    if (t < GL_TEXTURE0 || t >= GL_TEXTURE0 + UNITS) fail(GL_INVALID_ENUM);
    else es->client = t - GL_TEXTURE0;
}
static bool is_2d(GLenum target)
{
    if (target == GL_TEXTURE_2D) return true;
    fail(GL_INVALID_ENUM);
    return false;
}
static void gen_names(GHashTable *t, GLsizei n, GLuint *names)
{
    /* the lowest unused, as the Mac's GL: apps have counted on 1, 2, 3 (gles_private_name) */
    for (GLuint i = 0, name = 1; i < (GLuint)n; name++) {
        if (g_hash_table_contains(t, GUINT_TO_POINTER(name))) continue;
        names[i++] = name;
    }
}
static Tex *tex_make(GLuint name)
{
    Tex *t = named(es->group->tex, name);

    if (!t && name) {
        t = g_new(Tex, 1);
        *t = tex_new();
        g_hash_table_insert(es->group->tex, GUINT_TO_POINTER(name), t);
    }
    return t;
}
void es1_glGenTextures(GLsizei n, GLuint *names)
{
    if (n < 0) { fail(GL_INVALID_VALUE); return; }
    gen_names(es->group->tex, n, names);
    for (GLsizei i = 0; i < n; i++) tex_make(names[i]);
}
void es1_glBindTexture(GLenum target, GLuint name)
{
    if (!is_2d(target)) return;
    tex_make(name);
    es->unit[es->active].bound = name;
}
void es1_glDeleteTextures(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; i < n; i++) {
        if (!names[i]) continue;
        for (int u = 0; u < UNITS; u++) if (es->unit[u].bound == names[i]) es->unit[u].bound = 0;
        g_hash_table_remove(es->group->tex, GUINT_TO_POINTER(names[i]));
    }
}
GLboolean es1_glIsTexture(GLuint name) { return named(es->group->tex, name) != NULL; }

static GLint *tex_param(Tex *t, GLenum p)
{
    switch (p) {
    case GL_TEXTURE_MIN_FILTER: return &t->min;
    case GL_TEXTURE_MAG_FILTER: return &t->mag;
    case GL_TEXTURE_WRAP_S: return &t->wrap_s;
    case GL_TEXTURE_WRAP_T: return &t->wrap_t;
    case GL_TEXTURE_MAX_LEVEL: return &t->max_level;
    default: return NULL;
    }
}
void es1_glTexParameteri(GLenum target, GLenum p, GLint v)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    GLint *f = t ? tex_param(t, p) : NULL;
    bool ok;

    if (!t) return;
    if (p == GL_GENERATE_MIPMAP) { t->gen_mipmap = v != 0; return; }
    ok = p == GL_TEXTURE_MIN_FILTER ? v == GL_NEAREST || v == GL_LINEAR || (v >= GL_NEAREST_MIPMAP_NEAREST && v <= GL_LINEAR_MIPMAP_LINEAR) :
         p == GL_TEXTURE_MAG_FILTER ? v == GL_NEAREST || v == GL_LINEAR :
         p == GL_TEXTURE_MAX_LEVEL ? v >= 0 : v == GL_REPEAT || v == GL_CLAMP_TO_EDGE || v == GL_MIRRORED_REPEAT_OES;
    if (!f || !ok) { fail(GL_INVALID_ENUM); return; }
    if (*f != v) { *f = v; t->sent = false; }
}
void es1_glTexParameterf(GLenum target, GLenum p, GLfloat v) { es1_glTexParameteri(target, p, v); }
void es1_glTexParameteriv(GLenum target, GLenum p, const GLint *v) { es1_glTexParameteri(target, p, v[0]); }
void es1_glTexParameterfv(GLenum target, GLenum p, const GLfloat *v) { es1_glTexParameteri(target, p, v[0]); }
void es1_glGetTexParameteriv(GLenum target, GLenum p, GLint *v)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    GLint *f = t ? tex_param(t, p) : NULL;

    if (t && p == GL_GENERATE_MIPMAP) *v = t->gen_mipmap;
    else if (f) *v = *f;
    else fail(GL_INVALID_ENUM);
}
void es1_glGetTexParameterfv(GLenum target, GLenum p, GLfloat *v)
{
    GLint i = 0;

    es1_glGetTexParameteriv(target, p, &i);
    *v = i;
}

static int base_format(GLint f)
{
    switch (f) {
    case GL_RGBA: case GL_RGBA8_OES: case GL_RGBA4_OES: case GL_RGB5_A1_OES: case GL_BGRA_EXT: return BASE_RGBA;
    case GL_RGB: case GL_RGB8_OES: case GL_RGB565_OES: return BASE_RGB;
    case GL_ALPHA: case 0x803C /* ALPHA8 */: return BASE_ALPHA;
    case GL_LUMINANCE: case 0x8040 /* LUMINANCE8 */: return BASE_LUMINANCE;
    case GL_LUMINANCE_ALPHA: case 0x8045 /* LUMINANCE8_ALPHA8 */: return BASE_LA;
    default: return -1;
    }
}

/* The texels as RGBA bytes: WebGL has no BGRA, and one storage keeps the shader's formats to a swizzle. Alpha is 1
 * where the texture has none. NULL texels are zeros. NULL for a format there is none of here. */
static uint8_t *to_rgba(unsigned base, GLsizei w, GLsizei h, GLenum fmt, GLenum type, unsigned align, const uint8_t *src)
{
    unsigned bpp = type != GL_UNSIGNED_BYTE ? 2 : fmt == GL_RGBA || fmt == GL_BGRA_EXT ? 4 : fmt == GL_RGB ? 3 :
                   fmt == GL_LUMINANCE_ALPHA ? 2 : 1;
    size_t stride = ROUND_UP((size_t)w * bpp, align);
    bool opaque = base == BASE_RGB || base == BASE_LUMINANCE;
    g_autofree uint8_t *out = NULL;

    if (base_format(fmt) < 0 ||
        (type != GL_UNSIGNED_BYTE && !(type == GL_UNSIGNED_SHORT_5_6_5 && fmt == GL_RGB) &&
         !((type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1) && fmt == GL_RGBA))) return NULL;
    out = g_malloc0((size_t)w * h * 4 + 1);
    for (GLsizei y = 0; y < h; y++) {
        const uint8_t *s = src ? src + y * stride : NULL;
        uint8_t *d = out + (size_t)y * w * 4;

        for (GLsizei x = 0; s && x < w; x++, s += bpp, d += 4) {
            if (type != GL_UNSIGNED_BYTE) {
                unsigned v = lduw_le_p(s);
                if (type == GL_UNSIGNED_SHORT_5_6_5) {
                    unsigned r = v >> 11, g = v >> 5 & 63, b = v & 31;
                    d[0] = r << 3 | r >> 2; d[1] = g << 2 | g >> 4; d[2] = b << 3 | b >> 2; d[3] = 255;
                } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
                    d[0] = (v >> 12) * 17; d[1] = (v >> 8 & 15) * 17; d[2] = (v >> 4 & 15) * 17; d[3] = (v & 15) * 17;
                } else {
                    unsigned r = v >> 11, g = v >> 6 & 31, b = v >> 1 & 31;
                    d[0] = r << 3 | r >> 2; d[1] = g << 3 | g >> 2; d[2] = b << 3 | b >> 2; d[3] = v & 1 ? 255 : 0;
                }
                continue;
            }
            switch (fmt) {
            case GL_BGRA_EXT: d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; break;
            case GL_RGBA: memcpy(d, s, 4); break;
            case GL_RGB: memcpy(d, s, 3); d[3] = 255; break;
            case GL_ALPHA: d[3] = s[0]; break;
            case GL_LUMINANCE: d[0] = d[1] = d[2] = s[0]; d[3] = 255; break;
            default: d[0] = d[1] = d[2] = s[0]; d[3] = s[1]; break;
            }
        }
    }
    if (opaque) for (size_t i = 0; i < (size_t)w * h; i++) out[i * 4 + 3] = 255;
    /* A state saved on the Mac holds a luminance as red alone, as desktop GL reads it back. */
    if (base == BASE_LUMINANCE || base == BASE_LA) for (size_t i = 0; i < (size_t)w * h; i++) out[i * 4 + 1] = out[i * 4 + 2] = out[i * 4];
    return g_steal_pointer(&out);
}

static void tex_mipmaps(Tex *t)
{
    ((CId *)emit(C_MIPMAP, sizeof(CId)))->id = t->id;
    t->levels = ~0u;
}
static bool tex_size_ok(GLint level, GLsizei w, GLsizei h)
{
    if (level >= 0 && level < MAX_LEVELS && w >= 0 && h >= 0 && w <= 4096 && h <= 4096) return true;
    fail(GL_INVALID_VALUE);
    return false;
}
static void tex_defined(Tex *t, GLint level, GLsizei w, GLsizei h, unsigned base)
{
    if (!level) {
        t->w = w;
        t->h = h;
        t->base = base;
        t->packed = false;
    }
    t->levels = w && h ? t->levels | 1u << level : t->levels & ~(1u << level);
    if (!level && t->gen_mipmap && w && h) tex_mipmaps(t);
}
bool es1_takes_pvrtc(GLint level, GLsizei w, GLsizei h)
{
    Tex *t = bound_tex(es->active);

    /* square, as Apple's GPUs want it; and all of a texture's levels, or none */
    return has_pvrtc && w == h && is_power_of_2(w) && t && (!level || t->packed);
}
void es1_glCompressedTexImage2D(GLenum target, GLint level, GLenum format, GLsizei w, GLsizei h, GLint border, GLsizei size,
                                const void *data)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    CPacked *c;

    if (!t || !tex_size_ok(level, w, h)) return;
    c = emit(C_TEX_PACKED, sizeof(*c));
    c->id = t->id; c->level = level; c->format = format; c->w = w; c->h = h; c->size = size; c->data = g_memdup2(data, size);
    if (!level) {
        t->w = w;
        t->h = h;
        t->base = format == GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG || format == GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG ? BASE_RGB : BASE_RGBA;
        t->packed = true;
    }
    t->levels |= 1u << level;
}
static void emit_tex(uint32_t op, Tex *t, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, uint8_t *rgba)
{
    CTex *c = emit(op, sizeof(*c));

    c->id = t->id; c->level = level; c->x = x; c->y = y; c->w = w; c->h = h; c->rgba = rgba;
}
void es1_glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt,
                      GLenum type, const void *px)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    int base = base_format(ifmt);
    uint8_t *rgba;

    if (!t || !tex_size_ok(level, w, h)) return;
    rgba = base < 0 || border ? NULL : to_rgba(base, w, h, fmt, type, es->unpack, px);
    if (!rgba) {
        refuse("teximage:0x%x:0x%x/0x%x", ifmt, fmt, type);
        fail(GL_INVALID_OPERATION);
        return;
    }
    emit_tex(C_TEX_IMAGE, t, level, 0, 0, w, h, rgba);
    tex_defined(t, level, w, h, base);
}
void es1_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type,
                         const void *px)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    uint8_t *rgba;

    if (!t || !tex_size_ok(level, w, h)) return;
    if (!(t->levels & 1u << level) || t->packed) { fail(GL_INVALID_OPERATION); return; }
    if (x < 0 || y < 0 || x + w > MAX(t->w >> level, 1) || y + h > MAX(t->h >> level, 1)) { fail(GL_INVALID_VALUE); return; }
    rgba = to_rgba(t->base, w, h, fmt, type, es->unpack, px);
    if (!rgba) {
        refuse("texsubimage:0x%x/0x%x", fmt, type);
        fail(GL_INVALID_OPERATION);
        return;
    }
    emit_tex(C_TEX_SUB, t, level, x, y, w, h, rgba);
    if (!level && t->gen_mipmap) tex_mipmaps(t);
}
void es1_glGenerateMipmapOES(GLenum target)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;

    if (t && !(t->levels & 1)) fail(GL_INVALID_OPERATION);
    else if (t) tex_mipmaps(t);
}

/* What the shader sees of unit u: its texture's id, 0 if there is none to sample. ES 1.1 leaves a unit with an
 * incomplete texture disabled. */
static GLuint sampled_tex(Tex *t, unsigned *base)
{
    if (!t || !(t->levels & 1)) return 0;
    if (t->min >= GL_NEAREST_MIPMAP_NEAREST) {
        int last = MIN(31 - clz32(MAX(t->w, t->h)), t->max_level);
        uint32_t need = (2u << last) - 1;
        if ((t->levels & need) != need) { refuse("incomplete-mipmaps"); return 0; }
    }
    if (!t->sent) {
        CTexParam *c = emit(C_TEX_PARAM, sizeof(*c));
        c->id = t->id;
        memcpy(c->p, (GLint[5]){ t->min, t->mag, t->wrap_s, t->wrap_t, t->max_level }, sizeof(c->p));
        t->sent = true;
    }
    *base = t->base;
    return t->id;
}
static GLuint sampled(unsigned u, unsigned *base) { return sampled_tex(es->unit[u].on ? bound_tex(u) : NULL, base); }

/* ---- renderbuffers and framebuffers ---- */

static Rb *rb_make(GLuint name)
{
    Rb *r = named(es->group->rb, name);

    if (!r && name) {
        r = g_new0(Rb, 1);
        r->id = ++next_id;
        r->format = GL_RGBA4_OES;
        g_hash_table_insert(es->group->rb, GUINT_TO_POINTER(name), r);
    }
    return r;
}
static Fbo *fbo_make(GLuint name)
{
    Fbo *f = named(es->group->fbo, name);

    if (!f && name) {
        f = g_new0(Fbo, 1);
        f->id = ++next_id;
        f->dirty = true;
        g_hash_table_insert(es->group->fbo, GUINT_TO_POINTER(name), f);
    }
    return f;
}
void es1_glGenRenderbuffersOES(GLsizei n, GLuint *names)
{
    gen_names(es->group->rb, n, names);
    for (GLsizei i = 0; i < n; i++) rb_make(names[i]);
}
void es1_glGenFramebuffersOES(GLsizei n, GLuint *names)
{
    gen_names(es->group->fbo, n, names);
    for (GLsizei i = 0; i < n; i++) fbo_make(names[i]);
}
void es1_glBindRenderbufferOES(GLenum target, GLuint name) { rb_make(name); es->rb = name; }
void es1_glBindFramebufferOES(GLenum target, GLuint name) { fbo_make(name); es->fbo = name; }
void es1_glDeleteRenderbuffersOES(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; i < n; i++) {
        if (es->rb == names[i]) es->rb = 0;
        g_hash_table_remove(es->group->rb, GUINT_TO_POINTER(names[i]));
    }
}
void es1_glDeleteFramebuffersOES(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; i < n; i++) {
        if (es->fbo == names[i]) es->fbo = 0;
        g_hash_table_remove(es->group->fbo, GUINT_TO_POINTER(names[i]));
    }
}
GLboolean es1_glIsRenderbufferOES(GLuint name) { return named(es->group->rb, name) != NULL; }
GLboolean es1_glIsFramebufferOES(GLuint name) { return named(es->group->fbo, name) != NULL; }

/* 0x81A7 is DEPTH_COMPONENT32, which the Mac's GL gives a guest that asks for 24 bits and a saved state then names. */
static bool depth_format(GLenum f)
{
    return f == GL_DEPTH_COMPONENT16_OES || f == GL_DEPTH_COMPONENT24_OES || f == GL_DEPTH_COMPONENT || f == 0x81A7;
}
static bool stencil_format(GLenum f) { return f == GL_STENCIL_INDEX8_OES; }

void es1_glRenderbufferStorageOES(GLenum target, GLenum format, GLsizei w, GLsizei h)
{
    Rb *r = named(es->group->rb, es->rb);
    /* One depth-stencil format for both: WebGL takes a depth and a stencil only from one image. */
    bool ds = depth_format(format) || stencil_format(format) || format == GL_DEPTH24_STENCIL8_OES;
    CStorage *c;

    if (!r) { fail(GL_INVALID_OPERATION); return; }
    if (w < 0 || h < 0 || w > 4096 || h > 4096) { fail(GL_INVALID_VALUE); return; }
    if (!ds && base_format(format) != BASE_RGBA && base_format(format) != BASE_RGB) { fail(GL_INVALID_ENUM); return; }
    r->w = w; r->h = h; r->format = format;
    c = emit(C_RB_STORAGE, sizeof(*c));
    c->id = r->id; c->w = w; c->h = h; c->format = ds ? GL_DEPTH24_STENCIL8 : GL_RGBA8;
}
void es1_glGetRenderbufferParameterivOES(GLenum target, GLenum p, GLint *v)
{
    Rb *r = named(es->group->rb, es->rb);
    bool ds;

    if (!r) { fail(GL_INVALID_OPERATION); return; }
    ds = r->format == GL_DEPTH24_STENCIL8_OES;
    switch (p) {
    case GL_RENDERBUFFER_WIDTH_OES: *v = r->w; break;
    case GL_RENDERBUFFER_HEIGHT_OES: *v = r->h; break;
    case GL_RENDERBUFFER_INTERNAL_FORMAT_OES: *v = r->format; break;
    case GL_RENDERBUFFER_DEPTH_SIZE_OES: *v = ds || depth_format(r->format) ? 24 : 0; break;
    case GL_RENDERBUFFER_STENCIL_SIZE_OES: *v = ds || stencil_format(r->format) ? 8 : 0; break;
    case GL_RENDERBUFFER_ALPHA_SIZE_OES: *v = base_format(r->format) == BASE_RGBA ? 8 : 0; break;
    case GL_RENDERBUFFER_RED_SIZE_OES: case GL_RENDERBUFFER_GREEN_SIZE_OES: case GL_RENDERBUFFER_BLUE_SIZE_OES:
        *v = base_format(r->format) >= 0 ? 8 : 0; break;
    default: fail(GL_INVALID_ENUM);
    }
}
static Attach *attach_point(Fbo *f, GLenum point)
{
    int i = point == GL_COLOR_ATTACHMENT0_OES ? 0 : point == GL_DEPTH_ATTACHMENT_OES ? 1 : point == GL_STENCIL_ATTACHMENT_OES ? 2 : -1;

    if (!f) fail(GL_INVALID_OPERATION);
    else if (i < 0) fail(GL_INVALID_ENUM);
    return f && i >= 0 ? &f->at[i] : NULL;
}
static void attach(GLenum point, Attach a)
{
    Fbo *f = named(es->group->fbo, es->fbo);
    Attach *at = attach_point(f, point);

    if (!at) return;
    if (!a.name) a = (Attach){ 0 };
    if (a.type == GL_TEXTURE && point != GL_COLOR_ATTACHMENT0_OES) {
        refuse("depth-texture");
        fail(GL_INVALID_OPERATION);
        return;
    }
    if (memcmp(at, &a, sizeof(a))) {
        *at = a;
        f->dirty = true;
    }
}
void es1_glFramebufferRenderbufferOES(GLenum target, GLenum point, GLenum rbt, GLuint name)
{
    attach(point, (Attach){ GL_RENDERBUFFER_OES, name, 0 });
}
void es1_glFramebufferTexture2DOES(GLenum target, GLenum point, GLenum tt, GLuint name, GLint level)
{
    if (is_2d(tt)) attach(point, (Attach){ GL_TEXTURE, name, level });
}
void es1_glGetFramebufferAttachmentParameterivOES(GLenum target, GLenum point, GLenum p, GLint *v)
{
    Attach *a = attach_point(named(es->group->fbo, es->fbo), point);

    if (!a) return;
    switch (p) {
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES: *v = a->type; break;
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES: *v = a->name; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_OES: *v = a->level; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE_OES: *v = 0; break;
    default: fail(GL_INVALID_ENUM);
    }
}

/* The image at an attachment: its id and size; false if there is none. */
static bool attached(const Attach *a, GLuint *id, GLint *w, GLint *h, bool *alpha)
{
    if (a->type == GL_TEXTURE) {
        Tex *t = named(es->group->tex, a->name);
        if (!t || t->packed || !(t->levels & 1u << a->level)) return false;
        *id = t->id; *w = MAX(t->w >> a->level, 1); *h = MAX(t->h >> a->level, 1); *alpha = t->base != BASE_RGB;
        return true;
    }
    Rb *r = a->type ? named(es->group->rb, a->name) : NULL;
    if (!r || !r->w || !r->h) return false;
    *id = r->id; *w = r->w; *h = r->h; *alpha = base_format(r->format) != BASE_RGB;
    return true;
}
static GLenum fbo_status(Fbo *f, GLuint id[3], bool *alpha)
{
    GLint w[3] = { 0 }, h[3] = { 0 };
    bool ignored, any = false;

    for (int i = 0; i < 3; i++) {
        id[i] = 0;
        if (!f->at[i].type) continue;
        if (!attached(&f->at[i], &id[i], &w[i], &h[i], i ? &ignored : alpha)) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
        any = true;
        for (int k = 0; k < i; k++) if (id[k] && (w[k] != w[i] || h[k] != h[i])) return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES;
    }
    return any ? GL_FRAMEBUFFER_COMPLETE_OES : GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_OES;
}
GLenum es1_glCheckFramebufferStatusOES(GLenum target)
{
    Fbo *f = named(es->group->fbo, es->fbo);
    GLuint id[3];
    bool alpha;

    return f ? fbo_status(f, id, &alpha) : GL_FRAMEBUFFER_COMPLETE_OES;
}

/* The bound framebuffer as WebGL has it, with its attachments up to date; 0 (and the error) if it cannot be used.
 * *color: its color texture, if it is one. */
static GLuint target_fbo(bool *alpha, GLuint *color)
{
    Fbo *f = named(es->group->fbo, es->fbo);
    GLuint id[3];

    if (!f || fbo_status(f, id, alpha) != GL_FRAMEBUFFER_COMPLETE_OES) {
        fail(GL_INVALID_FRAMEBUFFER_OPERATION_OES);
        return 0;
    }
    *color = f->at[0].type == GL_TEXTURE ? id[0] : 0;
    if (f->dirty) {
        CFbo *c;
        if (id[1] && id[2] && id[1] != id[2]) {
            refuse("separate-depth-stencil");       /* the stencil goes to the depth's image, which has one */
            id[2] = id[1];
        }
        c = emit(C_FBO, sizeof(*c));
        c->id = f->id; c->color = id[0]; c->depth = id[1]; c->stencil = id[2];
        c->level = f->at[0].level; c->texture = f->at[0].type == GL_TEXTURE;
        f->dirty = false;
    }
    return f->id;
}
static void record_raster(bool alpha)
{
    Raster r = es->raster;

    if (!alpha) r.on &= ~RASTER_ALPHA;      /* an RGB target is stored as RGBA; its alpha stays 1 */
    if (recorded_valid && !memcmp(&r, &recorded, sizeof(r))) return;
    ((CRaster *)emit(C_RASTER, sizeof(CRaster)))->raster = recorded = r;
    recorded_valid = true;
}
void es1_glClear(GLbitfield mask)
{
    bool alpha = true;
    GLuint color, fbo = target_fbo(&alpha, &color);
    CClear *c;

    if (!fbo) return;
    record_raster(alpha);
    c = emit(C_CLEAR, sizeof(*c));
    c->fbo = fbo; c->mask = mask; c->depth = es->clear_depth; c->stencil = es->clear_stencil;
    memcpy(c->color, es->clear_color, 16);
}

static void read_rgba(GLuint fbo, GLuint tex, GLint x, GLint y, GLsizei w, GLsizei h, uint8_t *rgba)
{
    CRead *c = emit(C_READ, sizeof(*c));

    c->fbo = fbo; c->tex = tex; c->x = x; c->y = y; c->w = w; c->h = h; c->rgba = rgba;
    stats.reads++;
    webgl_submit();
    webgl_wait(submitted, &stats.read_wait_ms);
}
void es1_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *out)
{
    bool alpha = true, ok = type == GL_UNSIGNED_BYTE ? fmt == GL_RGBA || fmt == GL_BGRA_EXT : fmt == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5;
    GLuint color, fbo = target_fbo(&alpha, &color);
    g_autofree uint8_t *rgba = NULL;
    size_t stride = ROUND_UP((size_t)w * (type == GL_UNSIGNED_BYTE ? 4 : 2), es->pack);

    if (!fbo) return;
    if (!ok) {
        refuse("readpixels:0x%x/0x%x", fmt, type);
        fail(GL_INVALID_OPERATION);
        return;
    }
    if (w <= 0 || h <= 0) return;
    rgba = g_malloc0((size_t)w * h * 4);
    read_rgba(fbo, 0, x, y, w, h, rgba);
    for (GLsizei row = 0; row < h; row++) {
        const uint8_t *s = rgba + (size_t)row * w * 4;
        uint8_t *d = (uint8_t *)out + row * stride;
        for (GLsizei i = 0; i < w; i++, s += 4) {
            if (type != GL_UNSIGNED_BYTE) {
                stw_le_p(d + i * 2, (s[0] * 31 + 127) / 255 << 11 | (s[1] * 63 + 127) / 255 << 5 | (s[2] * 31 + 127) / 255);
            } else if (fmt == GL_RGBA) {
                memcpy(d + i * 4, s, 4);
            } else {
                d[i * 4] = s[2]; d[i * 4 + 1] = s[1]; d[i * 4 + 2] = s[0]; d[i * 4 + 3] = s[3];
            }
        }
    }
}
static void copy_tex(Tex *t, GLint level, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)
{
    bool alpha = true;
    GLuint color, fbo = target_fbo(&alpha, &color);
    CCopy *c;

    if (!fbo) return;
    c = emit(C_COPY, sizeof(*c));
    c->fbo = fbo; c->tex = t->id; c->level = level; c->xo = xo; c->yo = yo; c->x = x; c->y = y; c->w = w; c->h = h;
    if (!level && t->gen_mipmap) tex_mipmaps(t);
}
void es1_glCopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint border)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;
    int base = base_format(ifmt);

    if (!t || !tex_size_ok(level, w, h)) return;
    if (base < 0) { fail(GL_INVALID_ENUM); return; }
    emit_tex(C_TEX_IMAGE, t, level, 0, 0, w, h, NULL);
    tex_defined(t, level, w, h, base);
    copy_tex(t, level, 0, 0, x, y, w, h);
}
void es1_glCopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)
{
    Tex *t = is_2d(target) ? bound_tex(es->active) : NULL;

    if (!t || !tex_size_ok(level, w, h)) return;
    if (!(t->levels & 1u << level)) { fail(GL_INVALID_OPERATION); return; }
    copy_tex(t, level, xo, yo, x, y, w, h);
}
bool es1_read_texture(Es1Context *c, GLuint name, uint32_t w, uint32_t h, uint8_t *bgra)
{
    Tex *t = named(c->group->tex, name);

    if (!t || !(t->levels & 1) || t->w != (GLint)w || t->h != (GLint)h) return false;
    es1_read_picture(t->id, w, h, bgra);
    return true;
}

/* ---- queries ---- */

static unsigned get2(GLenum p, double v[16]);
static unsigned get(GLenum p, double v[16], bool *color)
{
    const Raster *r = &es->raster;
    const Unit *u = &es->unit[es->active];
    int n;

#define ONE(x) do { v[0] = (x); return 1; } while (0)
#define SEVERAL(a, count) do { for (int i_ = 0; i_ < (count); i_++) v[i_] = (a)[i_]; return count; } while (0)
    *color = false;
    n = es->es2 ? get2(p, v) : 0;
    if (n) return n;
    if (raster_cap(p) || cap_flag(p)) ONE(es1_glIsEnabled(p));
    n = index_of(hints, 5, p);
    if (n >= 0) ONE(es->hint[n]);
    switch (p) {
    case GL_VIEWPORT: SEVERAL(r->viewport, 4);
    case GL_SCISSOR_BOX: SEVERAL(r->scissor, 4);
    case GL_DEPTH_RANGE: SEVERAL(r->depth_range, 2);
    case GL_COLOR_CLEAR_VALUE: *color = true; SEVERAL(es->clear_color, 4);
    case GL_DEPTH_CLEAR_VALUE: ONE(es->clear_depth);
    case GL_STENCIL_CLEAR_VALUE: ONE(es->clear_stencil);
    case GL_COLOR_WRITEMASK: for (int i = 0; i < 4; i++) v[i] = !!(r->on & RASTER_RED << i); return 4;
    case GL_DEPTH_WRITEMASK: ONE(!!(r->on & RASTER_DEPTH_WRITE));
    case GL_STENCIL_WRITEMASK: ONE((GLint)r->stencil[0].write);
    case GL_BLEND_SRC: case GL_BLEND_SRC_RGB_OES: ONE(r->blend[0]);
    case GL_BLEND_DST: case GL_BLEND_DST_RGB_OES: ONE(r->blend[1]);
    case GL_BLEND_SRC_ALPHA_OES: ONE(r->blend[2]);
    case GL_BLEND_DST_ALPHA_OES: ONE(r->blend[3]);
    case GL_BLEND_EQUATION_RGB_OES: ONE(r->equation[0]);
    case GL_BLEND_EQUATION_ALPHA_OES: ONE(r->equation[1]);
    case GL_DEPTH_FUNC: ONE(r->depth_func);
    case GL_CULL_FACE_MODE: ONE(r->cull);
    case GL_FRONT_FACE: ONE(r->front);
    case GL_STENCIL_FUNC: ONE(r->stencil[0].func);
    case GL_STENCIL_REF: ONE(r->stencil[0].ref);
    case GL_STENCIL_VALUE_MASK: ONE((GLint)r->stencil[0].mask);
    case GL_STENCIL_FAIL: ONE(r->stencil[0].op[0]);
    case GL_STENCIL_PASS_DEPTH_FAIL: ONE(r->stencil[0].op[1]);
    case GL_STENCIL_PASS_DEPTH_PASS: ONE(r->stencil[0].op[2]);
    case GL_POLYGON_OFFSET_FACTOR: ONE(r->offset[0]);
    case GL_POLYGON_OFFSET_UNITS: ONE(r->offset[1]);
    case GL_LINE_WIDTH: ONE(es->line_width);
    case GL_POINT_SIZE: ONE(es->point_size);
    case GL_POINT_SIZE_MIN: ONE(es->point_min);
    case GL_POINT_SIZE_MAX: ONE(es->point_max);
    case GL_POINT_FADE_THRESHOLD_SIZE: ONE(es->point_fade);
    case GL_POINT_DISTANCE_ATTENUATION: SEVERAL(es->point_att, 3);
    case GL_SAMPLE_COVERAGE_VALUE: ONE(es->sample_value);
    case GL_SAMPLE_COVERAGE_INVERT: ONE(es->sample_invert);
    case GL_SAMPLE_BUFFERS: case GL_SAMPLES: ONE(0);
    case GL_ALPHA_TEST_FUNC: ONE(es->alpha_func);
    case GL_ALPHA_TEST_REF: ONE(es->alpha_ref);
    case GL_SHADE_MODEL: ONE(es->shade);
    case GL_LOGIC_OP_MODE: ONE(es->logic_op);
    case GL_LIGHT_MODEL_AMBIENT: *color = true; SEVERAL(es->scene, 4);
    case GL_LIGHT_MODEL_TWO_SIDE: ONE(es->two_side);
    case GL_FOG_MODE: ONE(es->fog_mode);
    case GL_FOG_DENSITY: ONE(es->fog_density);
    case GL_FOG_START: ONE(es->fog_start);
    case GL_FOG_END: ONE(es->fog_end);
    case GL_FOG_COLOR: *color = true; SEVERAL(es->fog_color, 4);
    case GL_CURRENT_COLOR: *color = true; SEVERAL(es->color, 4);
    case GL_CURRENT_NORMAL: *color = true; SEVERAL(es->normal, 3);
    case GL_CURRENT_TEXTURE_COORDS: SEVERAL(u->coord, 4);
    case GL_MATRIX_MODE: ONE(es->matrix_mode);
    case GL_MODELVIEW_MATRIX: SEVERAL(top(&es->mv), 16);
    case GL_PROJECTION_MATRIX: SEVERAL(top(&es->proj), 16);
    case GL_TEXTURE_MATRIX: SEVERAL(top((Stack *)&u->matrix), 16);
    case GL_MODELVIEW_STACK_DEPTH: ONE(es->mv.depth);
    case GL_PROJECTION_STACK_DEPTH: ONE(es->proj.depth);
    case GL_TEXTURE_STACK_DEPTH: ONE(u->matrix.depth);
    case GL_MAX_MODELVIEW_STACK_DEPTH: ONE(MV_DEPTH);
    case GL_MAX_PROJECTION_STACK_DEPTH: case GL_MAX_TEXTURE_STACK_DEPTH: ONE(AUX_DEPTH);
    case GL_ACTIVE_TEXTURE: ONE(GL_TEXTURE0 + es->active);
    case GL_CLIENT_ACTIVE_TEXTURE: ONE(GL_TEXTURE0 + es->client);
    case GL_TEXTURE_BINDING_2D: ONE(u->bound);
    case GL_FRAMEBUFFER_BINDING_OES: ONE(es->fbo);
    case GL_RENDERBUFFER_BINDING_OES: ONE(es->rb);
    case GL_PACK_ALIGNMENT: ONE(es->pack);
    case GL_UNPACK_ALIGNMENT: ONE(es->unpack);
    case GL_MAX_TEXTURE_UNITS: ONE(UNITS);
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_RENDERBUFFER_SIZE_OES: ONE(4096);
    case GL_MAX_VIEWPORT_DIMS: v[0] = v[1] = 4096; return 2;
    case GL_MAX_LIGHTS: ONE(8);
    case GL_MAX_CLIP_PLANES: ONE(6);
    case GL_MAX_ELEMENTS_VERTICES: case GL_MAX_ELEMENTS_INDICES: ONE(65536);
    case GL_SUBPIXEL_BITS: ONE(4);
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS: ONE(8);
    case GL_DEPTH_BITS: ONE(24);
    case GL_STENCIL_BITS: ONE(8);
    case GL_ALIASED_POINT_SIZE_RANGE: case GL_SMOOTH_POINT_SIZE_RANGE: v[0] = 1; v[1] = 64; return 2;
    case GL_ALIASED_LINE_WIDTH_RANGE: case GL_SMOOTH_LINE_WIDTH_RANGE: v[0] = v[1] = 1; return 2;
    default: fail(GL_INVALID_ENUM); return 0;
    }
}
void es1_glGetFloatv(GLenum p, GLfloat *out)
{
    double v[16];
    bool color;

    for (unsigned i = 0, n = get(p, v, &color); i < n; i++) out[i] = v[i];
}
void es1_glGetIntegerv(GLenum p, GLint *out)
{
    double v[16];
    bool color;

    for (unsigned i = 0, n = get(p, v, &color); i < n; i++) out[i] = color ? v[i] * 2147483647.0 : lrint(v[i]);
}
void es1_glGetBooleanv(GLenum p, GLboolean *out)
{
    double v[16];
    bool color;

    for (unsigned i = 0, n = get(p, v, &color); i < n; i++) out[i] = v[i] != 0;
}

/* ---- draws ---- */

static Array *client_array(GLenum a)
{
    switch (a) {
    case GL_VERTEX_ARRAY: return &es->vertex;
    case GL_COLOR_ARRAY: return &es->colors;
    case GL_NORMAL_ARRAY: return &es->normals;
    case GL_TEXTURE_COORD_ARRAY: return &es->unit[es->client].array;
    default: fail(GL_INVALID_ENUM); return NULL;
    }
}
void es1_glEnableClientState(GLenum a) { Array *p = client_array(a); if (p) p->on = true; }
void es1_glDisableClientState(GLenum a) { Array *p = client_array(a); if (p) p->on = false; }

static unsigned type_size(GLenum type)
{
    return type == GL_FLOAT ? 4 : type == GL_SHORT ? 2 : type == GL_BYTE || type == GL_UNSIGNED_BYTE ? 1 : 0;
}
static void set_array(Array *a, GLint size, GLenum type, GLsizei stride, const void *p)
{
    if (!type_size(type)) { fail(GL_INVALID_ENUM); return; }
    a->p = p; a->size = size; a->type = type; a->stride = stride ? stride : size * (GLint)type_size(type);
}
void es1_glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *p) { set_array(&es->vertex, size, type, stride, p); }
void es1_glColorPointer(GLint size, GLenum type, GLsizei stride, const void *p) { set_array(&es->colors, size, type, stride, p); }
void es1_glNormalPointer(GLenum type, GLsizei stride, const void *p) { set_array(&es->normals, 3, type, stride, p); }
void es1_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *p)
{
    set_array(&es->unit[es->client].array, size, type, stride, p);
}

/* Elements 0 to n of an array into a field of the vertices, integers scaled to [-1, 1] or [0, 1] for `norm`; the
 * current value where there is no array. Signed ones are divided by their maximum, as Apple's GL and ANGLE do: by
 * ES 1.1's (2c + 1) / 255 Cube Runner's ground, whose normals are the bytes 0, 1, 0, was lit 25 degrees off. */
static void fill(const Array *a, const GLfloat *constant, bool norm, GLfloat *out, unsigned parts, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++, out = (GLfloat *)((uint8_t *)out + sizeof(Vertex))) {
        const uint8_t *s;

        if (!a->on || !a->p) {
            memcpy(out, constant, parts * 4);
            continue;
        }
        s = a->p + (size_t)i * a->stride;
        out[1] = out[2] = 0;
        if (parts == 4) out[3] = 1;
        for (GLint c = 0; c < MIN(a->size, (GLint)parts); c++) {
            switch (a->type) {
            case GL_FLOAT: memcpy(&out[c], s + c * 4, 4); break;
            case GL_SHORT: { int16_t v; memcpy(&v, s + c * 2, 2); out[c] = norm ? MAX(v / 32767.0f, -1) : v; break; }
            case GL_BYTE: out[c] = norm ? MAX((int8_t)s[c] / 127.0f, -1) : (int8_t)s[c]; break;
            default: out[c] = norm ? s[c] / 255.0f : s[c]; break;
            }
        }
    }
}

static uint64_t unit_key(const Unit *u, unsigned base, bool points)
{
    uint64_t k = UNIT_ON | (uint64_t)base << 1 | (uint64_t)INDEX_OF(env_modes, u->mode) << 4;

    if (points && es->sprite && u->coord_replace) k |= UNIT_SPRITE;
    if (u->mode != GL_COMBINE) return k;
    for (int a = 0; a < 2; a++) {
        k |= (uint64_t)INDEX_OF(env_functions, u->combine[a]) << (8 + 3 * a);
        for (int i = 0; i < 3; i++) {
            k |= (uint64_t)INDEX_OF(env_sources, u->src[a][i]) << (14 + 15 * a + 5 * i);
            k |= (uint64_t)INDEX_OF(env_operands, u->op[a][i]) << (17 + 15 * a + 5 * i);
        }
    }
    return k;
}

static void light_uniforms(GLfloat (*u)[4])
{
    memcpy(u[U_SCENE], es->scene, 16);
    memcpy(u[U_AMBIENT], es->ambient, 16);
    memcpy(u[U_DIFFUSE], es->diffuse, 16);
    memcpy(u[U_SPECULAR], es->specular, 16);
    memcpy(u[U_EMISSION], es->emission, 16);
    u[U_SHININESS][0] = es->shininess;
    for (int i = 0; i < 8; i++) {
        const Light *l = &es->light[i];
        GLfloat (*v)[4] = &u[U_LIGHT + i * 6];

        if (!es->light_on[i]) continue;
        memcpy(v[0], l->ambient, 16);
        memcpy(v[1], l->diffuse, 16);
        memcpy(v[2], l->specular, 16);
        memcpy(v[3], l->position, 16);
        memcpy(v[4], l->direction, 12);
        v[4][3] = l->exponent;
        memcpy(v[5], l->att, 12);
        v[5][3] = l->cutoff == 180 ? -2 : cosf(l->cutoff * (float)M_PI / 180);
    }
}

static uint32_t index_at(const void *index, GLenum type, uint32_t i)
{
    return type == GL_UNSIGNED_BYTE ? ((const uint8_t *)index)[i] : type == GL_UNSIGNED_SHORT ? lduw_le_p((const uint16_t *)index + i) :
           (uint32_t)ldl_le_p((const uint32_t *)index + i);
}

/* A draw of n vertices made by `make`, or of the client arrays; index NULL for all of them in order. */
static void draw(GLenum mode, uint32_t n, uint32_t count, const void *index, GLenum itype, const Vertex *made)
{
    bool alpha = true, points = mode == GL_POINTS, extended;
    GLuint color, fbo = target_fbo(&alpha, &color), tex[DRAW_UNITS] = { 0 };
    Key key = { 0 };
    GLfloat (*u)[4];
    Vertex *v;
    CDraw *c;
    uint32_t first;

    if (!fbo) return;
    if (mode > GL_TRIANGLE_FAN) { fail(GL_INVALID_ENUM); return; }
    for (unsigned i = 0; i < UNITS; i++) {
        unsigned base = 0;
        if (i >= DRAW_UNITS) {
            if (es->unit[i].on) refuse("texture-unit:%u", i);
            continue;
        }
        tex[i] = sampled(i, &base);
        if (tex[i] && tex[i] == color) {
            refuse("texture-is-target");    /* WebGL draws nothing then; ES leaves the result undefined */
            tex[i] = 0;
        }
        if (tex[i]) key.unit[i] = unit_key(&es->unit[i], base, points);
    }
    if (es->alpha_test && es->alpha_func != GL_ALWAYS) key.rest |= 1 + es->alpha_func - GL_NEVER;
    if (es->fog && !made) key.rest |= (es->fog_mode == GL_LINEAR ? 1 : es->fog_mode == GL_EXP ? 2 : 3) << 4;
    if (es->lighting && !made) {
        key.rest |= REST_LIGHTING | (es->two_side ? REST_TWO_SIDE : 0) | (es->color_material ? REST_COLOR_MATERIAL : 0) |
                    (es->normalize || es->rescale ? REST_NORMALIZE : 0);
        for (int i = 0; i < 8; i++) if (es->light_on[i]) key.rest |= 1ull << (16 + i);
    }
    if (es->shade == GL_FLAT) key.rest |= REST_FLAT;
    if (points) key.rest |= REST_POINTS;
    for (int i = 0; i < 6 && !made; i++) if (es->clip_on[i]) key.rest |= 1ull << (24 + i);
    if (es->logic && es->logic_op != GL_COPY) refuse("logic-op:0x%x", es->logic_op);
    if (mode >= GL_LINES && mode <= GL_LINE_STRIP && es->line_width > 1.5f) refuse("wide-line");

    first = batch->verts->len / sizeof(Vertex);
    g_byte_array_set_size(batch->verts, (first + n) * sizeof(Vertex));
    v = (Vertex *)batch->verts->data + first;
    if (made) {
        memcpy(v, made, n * sizeof(Vertex));
    } else {
        fill(&es->vertex, black, false, v->pos, 4, n);
        fill(&es->colors, es->color, true, v->color, 4, n);
        for (int i = 0; i < DRAW_UNITS; i++) fill(&es->unit[i].array, es->unit[i].coord, false, v->tex[i], 4, n);
        fill(&es->normals, es->normal, true, v->normal, 3, n);
    }

    record_raster(alpha);
    extended = key.rest & ~(uint64_t)(REST_FLAT | 15);
    c = emit(C_DRAW, sizeof(*c) + (extended ? U_ALL : U_BASIC) * 16);
    c->key = key; c->fbo = fbo; c->mode = mode; c->count = count; c->first = first; c->nu = extended ? U_ALL : U_BASIC;
    memcpy(c->tex, tex, sizeof(tex));
    u = c->u;
    if (made) memcpy(u[U_MVP], identity, 64);
    else mul(u[U_MVP], top(&es->proj), top(&es->mv));
    for (int i = 0; i < DRAW_UNITS; i++) {
        memcpy(u[U_TEX + 4 * i], made ? identity : top(&es->unit[i].matrix), 64);
        memcpy(u[U_ENV + i], es->unit[i].color, 16);
        memcpy(&u[U_SCALE][2 * i], es->unit[i].scale, 8);
    }
    u[U_MISC][0] = es->alpha_ref;
    u[U_MISC][1] = es->point_size;
    if (extended) {
        memcpy(u[U_FOG_COLOR], es->fog_color, 16);
        memcpy(u[U_FOG], (GLfloat[4]){ es->fog_density, es->fog_start, es->fog_end }, 16);
        memcpy(u[U_MV], top(&es->mv), 64);
        normal_matrix(&u[U_NORMAL], top(&es->mv));
        memcpy(u[U_POINT_ATT], es->point_att, 12);
        memcpy(u[U_POINT], (GLfloat[4]){ es->point_min, es->point_max }, 16);
        memcpy(u[U_CLIP], es->clip, sizeof(es->clip));
        light_uniforms(u);
    }
    if (index) {
        uint32_t *out;
        c->indexed = true;
        c->first = batch->index->len;
        g_array_set_size(batch->index, c->first + count);
        out = &g_array_index(batch->index, uint32_t, c->first);
        for (uint32_t i = 0; i < count; i++) {
            out[i] = first + index_at(index, itype, i);
        }
    }
    stats.draws++;
    if (batch->verts->len > 4 * MiB || batch->cmds->len > MiB) webgl_submit();
}
static void draw2(GLenum mode, uint32_t n, uint32_t count, const void *index, GLenum itype);
void es1_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (first < 0 || count < 0) { fail(GL_INVALID_VALUE); return; }
    if (es->es2) { if (count) draw2(mode, count, count, NULL, 0); return; }     /* gles-host.c fetches from `first` on */
    if (first) {        /* gles-host.c fetched from `first` on, but draws sized points one at a time */
        Array *a[] = { &es->vertex, &es->colors, &es->normals, &es->unit[0].array, &es->unit[1].array }, was[5];
        for (int i = 0; i < 5; i++) { was[i] = *a[i]; if (a[i]->p) a[i]->p += (size_t)first * a[i]->stride; }
        draw(mode, count, count, NULL, 0, NULL);
        for (int i = 0; i < 5; i++) *a[i] = was[i];
    } else if (count) {
        draw(mode, count, count, NULL, 0, NULL);
    }
}
void es1_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *index)
{
    uint32_t n = 0;

    if (count < 0) { fail(GL_INVALID_VALUE); return; }
    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && !(es->es2 && type == GL_UNSIGNED_INT)) { fail(GL_INVALID_ENUM); return; }
    for (GLsizei i = 0; i < count; i++) n = MAX(n, index_at(index, type, i) + 1);
    if (es->es2) { if (count) draw2(mode, n, count, index, type); return; }
    if (count) draw(mode, n, count, index, type, NULL);
}
/* glDrawTexfOES: quad is x, y, z, width, height in window coordinates; crop per unit is NULL for the whole texture. */
void es1_draw_tex(const float q[5], const GLint *const crop[], unsigned units)
{
    const GLint *vp = es->raster.viewport;
    uint32_t cull = es->raster.on & RASTER_CULL;
    Vertex v[4] = { 0 };

    if (!vp[2] || !vp[3]) return;
    for (int i = 0; i < 4; i++) {
        bool right = i & 1, up = i & 2;
        v[i].pos[0] = 2 * (q[0] + (right ? q[3] : 0) - vp[0]) / vp[2] - 1;
        v[i].pos[1] = 2 * (q[1] + (up ? q[4] : 0) - vp[1]) / vp[3] - 1;
        v[i].pos[2] = 2 * clamp01(q[2]) - 1;
        v[i].pos[3] = 1;
        memcpy(v[i].color, es->color, 16);
        for (unsigned u = 0; u < MIN(units, DRAW_UNITS); u++) {
            Tex *t = bound_tex(u);
            const GLint whole[4] = { 0, 0, t ? t->w : 0, t ? t->h : 0 }, *r = crop[u] ? crop[u] : whole;
            v[i].tex[u][0] = t && t->w ? (float)(r[0] + (right ? r[2] : 0)) / t->w : 0;
            v[i].tex[u][1] = t && t->h ? (float)(r[1] + (up ? r[3] : 0)) / t->h : 0;
            v[i].tex[u][3] = 1;
        }
    }
    es->raster.on &= ~RASTER_CULL;
    draw(GL_TRIANGLE_STRIP, 4, 4, NULL, 0, v);
    es->raster.on |= cull;
}

/* ------------------------------------------------------------------ presenting */

static uint32_t (*hashes)[2];   /* of each picture presented, once webgl_hash_pictures */
#define HASHES 65536

void es1_present(const Es1Plane planes[2], const uint8_t (*lut)[256])
{
    CPresent *c = emit(C_PRESENT, sizeof(*c));

    for (int i = 0; i < 2; i++) {
        const Es1Plane *p = &planes[i];
        Tex *t = p->context ? named(p->context->group->tex, p->name) : NULL;
        c->planes[i] = (Plane){ t ? t->id : p->context ? 0 : p->name, { p->x, p->y, p->w, p->h }, { p->rotation, p->flip } };
    }
    c->lut = lut ? g_memdup2(lut, 768) : NULL;
    c->at = emscripten_get_now();
    if (hashes && stats.presents < HASHES) c->hash = hashes[stats.presents];
    stats.presents++;
    webgl_submit();
}
GLuint es1_new_picture(void) { return ++next_id; }
void es1_set_picture(GLuint name, const void *bgra, int w, int h)
{
    CTex *c = emit(C_TEX_IMAGE, sizeof(*c));

    c->id = name; c->w = w; c->h = h;
    c->rgba = to_rgba(BASE_RGBA, w, h, GL_BGRA_EXT, GL_UNSIGNED_BYTE, 1, bgra);
}
void es1_copy_picture(GLuint name, Es1Context *context, GLuint from, int w, int h)
{
    Tex *t = named(context->group->tex, from);
    CTex *c = emit(C_TEX_IMAGE, sizeof(*c));
    CCopy *copy;

    c->id = name; c->w = w; c->h = h;
    copy = emit(C_COPY, sizeof(*copy));
    copy->from = t ? t->id : 0; copy->tex = name; copy->w = w; copy->h = h;
    if (!t) copy->c.op = C_NONE;
}
void es1_read_picture(GLuint name, int w, int h, uint8_t *bgra)
{
    read_rgba(0, name, 0, 0, w, h, bgra);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        uint8_t r = bgra[i * 4];
        bgra[i * 4] = bgra[i * 4 + 2];
        bgra[i * 4 + 2] = r;
    }
}
bool webgl_present_pixels(const void *bgrx, int w, int h)
{
    static GLuint picture;

    if (!es1_available()) return false;
    if (!picture) picture = es1_new_picture();
    es1_set_picture(picture, bgrx, w, h);
    es1_present((Es1Plane[2]){ { .name = picture, .w = w, .h = h } }, NULL);
    return true;
}
uint32_t webgl_presents(void) { return stats.presents; }
void webgl_hash_pictures(void) { hashes = g_malloc0(sizeof(*hashes) * HASHES); }
bool webgl_picture_hash(uint32_t n, uint32_t out[2])
{
    if (!hashes || n >= MIN(stats.presents, HASHES)) return false;
    memcpy(out, hashes[n], sizeof(hashes[n]));
    return true;
}

/* ------------------------------------------------------------------ the WebGL thread */

EM_JS_DEPS(webgl_host, "$GL");

EM_JS(int, webgl_open, (int w, int h), {
    try {
        const canvas = new OffscreenCanvas(w, h);
        const context = GL.createContext(canvas, {
            majorVersion: 2, minorVersion: 0, alpha: false, antialias: false, depth: false, stencil: false,
            powerPreference: 'high-performance', enableExtensionsByDefault: 0,
        });
        if (!context) return 0;
        GL.makeContextCurrent(context);
        Module.panel = canvas;
        canvas.addEventListener('webglcontextlost', () => err('[webgl] CONTEXT LOST: nothing draws from here on'));
        const info = GLctx.getExtension('WEBGL_debug_renderer_info');
        err('[webgl] ' + (info ? GLctx.getParameter(info.UNMASKED_RENDERER_WEBGL) : 'unnamed renderer'));
        GLctx.getExtension('KHR_parallel_shader_compile');  /* without it WebKit links one at a time */
        return GLctx.getExtension('WEBGL_compressed_texture_pvrtc') ? 3 : 1;
    } catch (e) {
        err('[webgl] none here: ' + e);
        return 0;
    }
});

EM_JS(void, webgl_show, (double at), {
    const picture = Module.panel.transferToImageBitmap();
    postMessage({ cmd: 'callHandler', handler: 'onPicture', args: [picture, at] }, [picture]);
});

typedef struct { GLuint program; GLint u; } Program;

static struct {
    GLuint *name;               /* WebGL's name for each of our ids */
    GLuint names;
    Raster want, now;
    GLbitfield caps;
    GLuint bound[UNITS + 2], fbo, program;  /* the sampled ones, one to change and the panel's second plane */
    unsigned active;
    GLuint vao, vbo, ibo, blank_vao, guest_vao, show, show_place, show_how, show_lut, lut_tex, scratch_fbo;
    GHashTable *programs;
    Key last_key;
    Program *last;
    /* pictures being read back to be hashed, oldest first; a finished one costs no wait */
    struct { GLuint pbo; uint32_t *hash; } hashing[3];
    unsigned hash_next;
} gl;

static GLuint *name_of(GLuint id)
{
    if (id >= gl.names) {
        GLuint n = MAX(id + 1, gl.names * 2);
        gl.name = g_renew(GLuint, gl.name, n);
        memset(gl.name + gl.names, 0, (n - gl.names) * sizeof(GLuint));
        gl.names = n;
    }
    return &gl.name[id];
}
static void use_unit(unsigned u)
{
    if (gl.active != u) glActiveTexture(GL_TEXTURE0 + (gl.active = u));
}
static void use_tex(unsigned u, GLuint id)
{
    GLuint *name = name_of(id);
    bool made = id && !*name;

    if (made) glGenTextures(1, name);
    if (gl.bound[u] == *name) return;
    use_unit(u);
    glBindTexture(GL_TEXTURE_2D, gl.bound[u] = *name);
    if (made) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);    /* GL's own default needs mipmaps to read as anything */
}
static void use_fbo(GLuint name)
{
    if (gl.fbo != name) glBindFramebuffer(GL_FRAMEBUFFER, gl.fbo = name);
}

static void set_raster(const Raster *r)
{
    static const struct { uint32_t bit; GLenum cap; } caps[] = {
        { RASTER_BLEND, GL_BLEND }, { RASTER_DEPTH, GL_DEPTH_TEST }, { RASTER_CULL, GL_CULL_FACE },
        { RASTER_SCISSOR, GL_SCISSOR_TEST }, { RASTER_STENCIL, GL_STENCIL_TEST }, { RASTER_OFFSET, GL_POLYGON_OFFSET_FILL },
    };
    Raster *n = &gl.now;
    uint32_t changed = r->on ^ n->on;

#define DIFFERS(f) memcmp(&r->f, &n->f, sizeof(r->f))
    if (!memcmp(r, n, sizeof(*r))) return;
    for (unsigned i = 0; changed && i < ARRAY_SIZE(caps); i++) {
        if (!(changed & caps[i].bit)) continue;
        if (r->on & caps[i].bit) glEnable(caps[i].cap); else glDisable(caps[i].cap);
    }
    if (changed & RASTER_DEPTH_WRITE) glDepthMask(!!(r->on & RASTER_DEPTH_WRITE));
    if (changed & RASTER_COLOR) {
        glColorMask(!!(r->on & RASTER_RED), !!(r->on & RASTER_GREEN), !!(r->on & RASTER_BLUE), !!(r->on & RASTER_ALPHA));
    }
    if (DIFFERS(viewport)) glViewport(r->viewport[0], r->viewport[1], r->viewport[2], r->viewport[3]);
    if (DIFFERS(scissor)) glScissor(r->scissor[0], r->scissor[1], r->scissor[2], r->scissor[3]);
    if (DIFFERS(depth_range)) glDepthRangef(MIN(r->depth_range[0], r->depth_range[1]), r->depth_range[1]);
    if (DIFFERS(offset)) glPolygonOffset(r->offset[0], r->offset[1]);
    if (DIFFERS(blend)) glBlendFuncSeparate(r->blend[0], r->blend[1], r->blend[2], r->blend[3]);
    if (DIFFERS(blend_color)) glBlendColor(r->blend_color[0], r->blend_color[1], r->blend_color[2], r->blend_color[3]);
    if (DIFFERS(equation)) glBlendEquationSeparate(r->equation[0], r->equation[1]);
    if (DIFFERS(depth_func)) glDepthFunc(r->depth_func);
    if (DIFFERS(cull)) glCullFace(r->cull);
    if (DIFFERS(front)) glFrontFace(r->front);
    for (int i = 0; i < 2 && DIFFERS(stencil); i++) {
        const Stencil *t = &r->stencil[i], *one = &r->stencil[0];   /* WebGL draws only if both faces have its ref and masks */
        GLenum face = i ? GL_BACK : GL_FRONT;
        glStencilFuncSeparate(face, t->func, one->ref, one->mask);
        glStencilOpSeparate(face, t->op[0], t->op[1], t->op[2]);
        glStencilMaskSeparate(face, one->write);
    }
    *n = *r;
}

static GLuint compile(GLenum type, const char *source)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "[webgl] SHADER DOES NOT COMPILE: %s\n%s\n", log, source);
    }
    return s;
}
static GLuint link_program(const char *vertex, const char *fragment)
{
    GLuint p = glCreateProgram(), v = compile(GL_VERTEX_SHADER, vertex), f = compile(GL_FRAGMENT_SHADER, fragment);
    GLint ok = 0;

    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) fprintf(stderr, "[webgl] PROGRAM DOES NOT LINK\n");
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

#define HEAD "#version 300 es\nprecision highp float;\nprecision highp int;\nuniform vec4 u[%d];\n"

static void vertex_lighting(GString *s, uint64_t k, const char *normal, const char *out)
{
    bool own = k & REST_COLOR_MATERIAL;

    g_string_append_printf(s, "{ vec3 n = %s; vec4 ma = %s, md = %s; vec3 c = u[%d].rgb + ma.rgb * u[%d].rgb;\n", normal,
                           own ? "color" : "u[34]", own ? "color" : "u[35]", U_EMISSION, U_SCENE);
    for (int i = 0; i < 8; i++) {
        if (!(REST_LIGHTS(k) & 1u << i)) continue;
        g_string_append_printf(s, "c += light(%d, n, e, ma.rgb, md.rgb);\n", U_LIGHT + i * 6);
    }
    g_string_append_printf(s, "%s = clamp(vec4(c, md.a), 0.0, 1.0); }\n", out);
}

static char *vertex_source(const Key *key, int nu)
{
    uint64_t k = key->rest;
    const char *flat = k & REST_FLAT ? "flat " : "";
    bool eye = k & (REST_LIGHTING | REST_POINTS) || REST_FOG(k) || REST_CLIPS(k);
    GString *s = g_string_new(NULL);

    g_string_append_printf(s, HEAD "layout(location=0) in vec4 position; layout(location=1) in vec4 color;\n"
        "layout(location=2) in vec4 tex0; layout(location=3) in vec4 tex1; layout(location=4) in vec3 normal;\n"
        "%sout vec4 front; out vec3 st0, st1;\n#define M4(i) mat4(u[i], u[i + 1], u[i + 2], u[i + 3])\n", nu, flat);
    if (k & REST_TWO_SIDE) g_string_append_printf(s, "%sout vec4 back;\n", flat);
    if (REST_FOG(k)) g_string_append(s, "out float depth;\n");
    for (int i = 0; i < 6; i++) if (REST_CLIPS(k) & 1u << i) g_string_append_printf(s, "out float clip%d;\n", i);
    if (k & REST_LIGHTING) {
        g_string_append_printf(s, "vec3 light(int i, vec3 n, vec3 e, vec3 ma, vec3 md) {\n"
            "vec4 p = u[i + 3], d = u[i + 4], a = u[i + 5]; vec3 l; float k = 1.0;\n"
            "if (p.w == 0.0) l = normalize(p.xyz);\n"
            "else { vec3 v = p.xyz / p.w - e; float r = length(v); l = v / r; k = 1.0 / (a.x + a.y * r + a.z * r * r); }\n"
            "if (a.w > -1.5) { float c = dot(-l, normalize(d.xyz)); k *= c < a.w ? 0.0 : d.w == 0.0 ? 1.0 : pow(max(c, 0.0), d.w); }\n"
            "float nl = max(dot(n, l), 0.0), nh = max(dot(n, normalize(l + vec3(0, 0, 1))), 0.0), m = u[%d].x;\n"
            "float sp = nl > 0.0 ? m == 0.0 ? 1.0 : nh > 0.0 ? pow(nh, m) : 0.0 : 0.0;\n"
            "return k * (u[i].rgb * ma + nl * u[i + 1].rgb * md + sp * u[i + 2].rgb * u[%d].rgb); }\n", U_SHININESS, U_SPECULAR);
    }
    g_string_append_printf(s, "void main() {\ngl_Position = M4(%d) * position;\n", U_MVP);
    if (salt) g_string_append_printf(s, "if (position.x == -%d.0) gl_Position = vec4(0);\n", salt);
    for (int i = 0; i < DRAW_UNITS; i++) {
        g_string_append_printf(s, "st%d = (M4(%d) * tex%d).xyw;\n", i, U_TEX + 4 * i, i);
    }
    if (eye) g_string_append_printf(s, "vec4 eye = M4(%d) * position; vec3 e = eye.xyz / eye.w;\n", U_MV);
    if (k & REST_LIGHTING) {
        g_string_append_printf(s, "vec3 en = vec3(dot(u[%d].xyz, normal), dot(u[%d].xyz, normal), dot(u[%d].xyz, normal));\n%s",
                               U_NORMAL, U_NORMAL + 1, U_NORMAL + 2, k & REST_NORMALIZE ? "en = normalize(en);\n" : "");
        vertex_lighting(s, k, "en", "front");
        if (k & REST_TWO_SIDE) vertex_lighting(s, k, "-en", "back");
    } else {
        g_string_append(s, "front = color;\n");
        if (k & REST_TWO_SIDE) g_string_append(s, "back = color;\n");
    }
    if (REST_FOG(k)) g_string_append(s, "depth = abs(e.z);\n");
    for (int i = 0; i < 6; i++) {
        if (REST_CLIPS(k) & 1u << i) g_string_append_printf(s, "clip%d = dot(eye, u[%d]);\n", i, U_CLIP + i);
    }
    if (k & REST_POINTS) {
        g_string_append_printf(s, "float r = length(e); vec3 a = u[%d].xyz;\n"
            "gl_PointSize = clamp(u[%d].y * inversesqrt(a.x + a.y * r + a.z * r * r), max(u[%d].x, 1.0), u[%d].y);\n",
            U_POINT_ATT, U_MISC, U_POINT, U_POINT);
    }
    g_string_append(s, "}\n");
    return g_string_free(s, false);
}

/* Argument i of a combiner function (a: 0 the color's, 1 the alpha's) for unit n. */
static void env_argument(GString *s, uint64_t k, int n, int a, int i)
{
    static const char *const sources[] = { "t%d", "u[%d]", "color", "c", "t0", "t1" };
    unsigned src = UNIT_SRC(k, a, i), op = UNIT_OP(k, a, i);
    char name[16];

    if (src == 1) snprintf(name, sizeof(name), "u[%d]", U_ENV + n);
    else if (src == 0) snprintf(name, sizeof(name), "t%d", n);
    else snprintf(name, sizeof(name), "%s", sources[src]);
    g_string_append_printf(s, "%s a%d = %s%s.%s;\n", a ? "float" : "vec3", i, op & 1 ? "1.0 - " : "", name,
                           a ? "a" : op & 2 ? "aaa" : "rgb");
}
static void env_combine(GString *s, uint64_t k, int n)
{
    static const char *const functions[] = {
        "a0", "a0 * a1", "a0 + a1", "a0 + a1 - 0.5", "mix(a1, a0, a2)", "a0 - a1",
        "vec3(4.0 * dot(a0 - 0.5, a1 - 0.5))", "vec3(4.0 * dot(a0 - 0.5, a1 - 0.5))",
    };
    g_string_append(s, "{ vec4 r;\n");
    for (int a = 0; a < 2; a++) {
        g_string_append(s, "{\n");
        for (int i = 0; i < 3; i++) env_argument(s, k, n, a, i);
        g_string_append_printf(s, "r.%s = clamp((%s) * u[%d].%c, 0.0, 1.0);\n}\n", a ? "a" : "rgb",
                               functions[UNIT_COMBINE(k, a)], U_SCALE, "xyzw"[n * 2 + a]);
    }
    g_string_append(s, UNIT_COMBINE(k, 0) == 7 ? "c = r.rgbr;\n}\n" : "c = r;\n}\n");
}
static void env(GString *s, uint64_t k, int n)
{
    unsigned base = UNIT_BASE(k);
    bool has_color = base != BASE_ALPHA, has_alpha = base != BASE_RGB && base != BASE_LUMINANCE;

    switch (UNIT_MODE(k)) {
    case ENV_COMBINE: env_combine(s, k, n); return;
    case ENV_REPLACE:
        if (has_color) g_string_append_printf(s, "c.rgb = t%d.rgb;\n", n);
        if (has_alpha) g_string_append_printf(s, "c.a = t%d.a;\n", n);
        return;
    case ENV_DECAL:
        if (base == BASE_RGB) g_string_append_printf(s, "c.rgb = t%d.rgb;\n", n);
        if (base == BASE_RGBA) g_string_append_printf(s, "c.rgb = mix(c.rgb, t%d.rgb, t%d.a);\n", n, n);
        return;
    case ENV_BLEND:
        if (has_color) g_string_append_printf(s, "c.rgb = mix(c.rgb, u[%d].rgb, t%d.rgb);\n", U_ENV + n, n);
        break;
    case ENV_ADD:
        if (has_color) g_string_append_printf(s, "c.rgb = min(c.rgb + t%d.rgb, 1.0);\n", n);
        break;
    default:
        if (has_color) g_string_append_printf(s, "c.rgb *= t%d.rgb;\n", n);
    }
    if (has_alpha) g_string_append_printf(s, "c.a *= t%d.a;\n", n);
}

static char *fragment_source(const Key *key, int nu)
{
    static const char *const base[] = { "", ".rgbr", ".aaaa", ".rrrr", "" }, *const fix[] = {
        "", "t%d.a = 1.0;\n", "t%d.rgb = vec3(0);\n", "t%d.a = 1.0;\n", "" };
    /* the fragments that go: the comparison's opposite */
    static const char *const fails[] = { "true", "c.a >= r", "c.a != r", "c.a > r", "c.a <= r", "c.a == r", "c.a < r" };
    uint64_t k = key->rest;
    const char *flat = k & REST_FLAT ? "flat " : "";
    GString *s = g_string_new(NULL);

    g_string_append_printf(s, HEAD "%sin vec4 front; in vec3 st0, st1; uniform sampler2D s0, s1; out vec4 pixel;\n", nu, flat);
    if (k & REST_TWO_SIDE) g_string_append_printf(s, "%sin vec4 back;\n", flat);
    if (REST_FOG(k)) g_string_append(s, "in float depth;\n");
    for (int i = 0; i < 6; i++) if (REST_CLIPS(k) & 1u << i) g_string_append_printf(s, "in float clip%d;\n", i);
    g_string_append(s, "void main() {\n");
    for (int i = 0; i < 6; i++) if (REST_CLIPS(k) & 1u << i) g_string_append_printf(s, "if (clip%d < 0.0) discard;\n", i);
    g_string_append_printf(s, "vec4 color = %s, c = color, t0 = vec4(0, 0, 0, 1), t1 = t0;\n",
                           k & REST_TWO_SIDE ? "gl_FrontFacing ? front : back" : "front");
    for (int i = 0; i < DRAW_UNITS; i++) {
        uint64_t q = key->unit[i];
        if (!q) continue;
        g_string_append_printf(s, "t%d = texture(s%d, ", i, i);
        if (q & UNIT_SPRITE) g_string_append(s, "gl_PointCoord");
        else g_string_append_printf(s, "st%d.xy / st%d.z", i, i);
        g_string_append_printf(s, ")%s;\n", base[UNIT_BASE(q)]);
        g_string_append_printf(s, fix[UNIT_BASE(q)], i);
    }
    for (int i = 0; i < DRAW_UNITS; i++) if (key->unit[i]) env(s, key->unit[i], i);
    if (REST_FOG(k)) {
        static const char *const factor[] = { "", "(u[%d].z - depth) / (u[%d].z - u[%d].y)", "exp(-u[%d].x * depth)",
                                              "exp(-u[%d].x * u[%d].x * depth * depth)" };
        g_string_append(s, "float f = clamp(");
        g_string_append_printf(s, factor[REST_FOG(k)], U_FOG, U_FOG, U_FOG);
        g_string_append_printf(s, ", 0.0, 1.0);\nc.rgb = mix(u[%d].rgb, c.rgb, f);\n", U_FOG_COLOR);
    }
    if (REST_ALPHA(k)) {
        g_string_append_printf(s, "float r = u[%d].x;\nif (%s) discard;\n", U_MISC, fails[REST_ALPHA(k) - 1]);
    }
    if (salt) g_string_append_printf(s, "if (gl_FragCoord.x == -%d.0) discard;\n", salt);
    g_string_append(s, "pixel = c;\n}\n");
    return g_string_free(s, false);
}

static guint key_hash(gconstpointer p)
{
    const Key *k = p;
    uint64_t h = (k->unit[0] * 31 + k->unit[1]) * 31 + k->rest;
    return h ^ h >> 32;
}
static gboolean key_equal(gconstpointer a, gconstpointer b) { return !memcmp(a, b, sizeof(Key)); }

static Program *use_program(const Key *key, int nu)
{
    if (!gl.last || memcmp(key, &gl.last_key, sizeof(*key))) {
        gl.last = g_hash_table_lookup(gl.programs, key);
        gl.last_key = *key;
    }
    if (!gl.last) {
        double t0 = emscripten_get_now();
        g_autofree char *v = vertex_source(key, nu), *f = fragment_source(key, nu);
        Doing before = doing(DOING_SHADER);

        gl.last = g_new0(Program, 1);
        gl.last->program = link_program(v, f);
        gl.last->u = glGetUniformLocation(gl.last->program, "u");
        glUseProgram(gl.program = gl.last->program);
        glUniform1i(glGetUniformLocation(gl.last->program, "s0"), 0);
        glUniform1i(glGetUniformLocation(gl.last->program, "s1"), 1);
        g_hash_table_insert(gl.programs, g_memdup2(key, sizeof(*key)), gl.last);
        stats.programs++;
        stats.compile_ms += emscripten_get_now() - t0;
        doing(before);
    }
    if (gl.program != gl.last->program) glUseProgram(gl.program = gl.last->program);
    return gl.last;
}

/* IT_WEBGL_RECORD=FILE: every program with the state it is drawn with, which the browser compiles into one pipeline at
 * its first draw. As JSON, one a line, for the page to make ahead (warm-programs.mjs). */
static void record_pipeline(const CDraw *c)
{
    static GHashTable *seen;
    struct { Key key; GLenum blend[4], equation[2]; uint32_t on; GLuint fbo; GLenum shape; } p = { 0 };
    const Raster *r = &gl.want;
    GLint depth = 0;
    g_autofree char *v = NULL, *f = NULL;
    g_autoptr(GBytes) id = NULL;
    FILE *out;

    p.key = c->key;
    p.on = r->on & (RASTER_BLEND | RASTER_COLOR | RASTER_DEPTH | RASTER_DEPTH_WRITE);
    if (p.on & RASTER_BLEND) {
        memcpy(p.blend, r->blend, sizeof(p.blend));
        memcpy(p.equation, r->equation, sizeof(p.equation));
    }
    p.fbo = c->fbo;
    p.shape = c->mode == GL_POINTS ? GL_POINTS : c->mode <= GL_LINE_STRIP ? GL_LINES : GL_TRIANGLES;
    if (!seen) seen = g_hash_table_new(g_bytes_hash, g_bytes_equal);
    id = g_bytes_new(&p, sizeof(p));
    if (!g_hash_table_add(seen, g_bytes_ref(id))) return;

    out = fopen(getenv("IT_WEBGL_RECORD"), g_hash_table_size(seen) == 1 ? "w" : "a");
    if (!out) return;
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depth);
    v = vertex_source(&c->key, c->nu);
    f = fragment_source(&c->key, c->nu);
    g_autoptr(GString) vs = g_string_new(v), fs = g_string_new(f);
    g_string_replace(vs, "\n", "\\n", 0);
    g_string_replace(fs, "\n", "\\n", 0);
    fprintf(out, "{\"vertex\":\"%s\",\"fragment\":\"%s\",\"blend\":%s,\"blendFunc\":[%u,%u,%u,%u],\"equation\":[%u,%u],"
            "\"mask\":%u,\"depthTest\":%s,\"depthWrite\":%s,\"depth\":%s,\"shape\":%u}\n", vs->str, fs->str,
            p.on & RASTER_BLEND ? "true" : "false", p.blend[0], p.blend[1], p.blend[2], p.blend[3], p.equation[0], p.equation[1],
            (p.on & RASTER_COLOR) / RASTER_RED, p.on & RASTER_DEPTH ? "true" : "false",
            p.on & RASTER_DEPTH_WRITE ? "true" : "false", depth ? "true" : "false", p.shape);
    fclose(out);
}

static void run_draw(const CDraw *c)
{
    Program *p = use_program(&c->key, c->nu);

    use_fbo(*name_of(c->fbo));
    set_raster(&gl.want);
    if (record_pipelines) record_pipeline(c);
    for (int i = 0; i < DRAW_UNITS; i++) if (c->tex[i]) use_tex(i, c->tex[i]);
    glUniform4fv(p->u, c->nu, c->u[0]);
    if (c->indexed) glDrawElements(c->mode, c->count, GL_UNSIGNED_INT, (void *)(uintptr_t)(c->first * 4));
    else glDrawArrays(c->mode, c->first, c->count);
}
static void run_clear(const CClear *c)
{
    use_fbo(*name_of(c->fbo));
    set_raster(&gl.want);
    glClearColor(c->color[0], c->color[1], c->color[2], c->color[3]);
    glClearDepthf(c->depth);
    glClearStencil(c->stencil);
    glClear(c->mask);
}
static void run_fbo(const CFbo *c)
{
    GLuint *name = name_of(c->id);

    if (!*name) glGenFramebuffers(1, name);
    use_fbo(*name);
    if (c->texture) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *name_of(c->color), c->level);
    else glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, *name_of(c->color));
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    if (c->depth && c->stencil) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, *name_of(c->depth));
    } else {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, *name_of(c->depth));
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, *name_of(c->stencil));
    }
}
static void run_read(const CRead *c)
{
    if (c->tex) {
        use_fbo(gl.scratch_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *name_of(c->tex), 0);
    } else {
        use_fbo(*name_of(c->fbo));
    }
    glReadPixels(c->x, c->y, c->w, c->h, GL_RGBA, GL_UNSIGNED_BYTE, c->rgba);
    if (c->tex) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
}

static void hash_finish(unsigned i)
{
    static uint64_t px[PANEL_W * PANEL_H / 2];

    if (!gl.hashing[i].hash) return;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, gl.hashing[i].pbo);
    glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, sizeof(px), px);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (int part = 0; part < 2; part++) {      /* 0: the panel's upper half, WebGL's last rows */
        uint64_t h = 0;
        for (size_t k = 0, n = ARRAY_SIZE(px) / 2; k < n; k++) h = (rol64(h, 5) ^ px[k + (part ? 0 : n)]) * 0x9e3779b97f4a7c15ULL;
        gl.hashing[i].hash[part] = h >> 32;
    }
    gl.hashing[i].hash = NULL;
}
static void run_present(CPresent *c)
{
    static const Raster plain = { .viewport = { 0, 0, PANEL_W, PANEL_H }, .depth_range = { 0, 1 },
        .blend = { GL_ONE, GL_ZERO, GL_ONE, GL_ZERO }, .equation = { GL_FUNC_ADD, GL_FUNC_ADD }, .depth_func = GL_LESS,
        .cull = GL_BACK, .front = GL_CCW, .stencil = { PLAIN_STENCIL, PLAIN_STENCIL }, .on = RASTER_COLOR };

    use_fbo(0);
    set_raster(&plain);
    glUseProgram(gl.program = gl.show);
    for (int i = 0; i < 2; i++) {
        if (!c->planes[i].tex) continue;
        use_tex(UNITS + i, c->planes[i].tex);
        glUniform4iv(gl.show_place + i, 1, c->planes[i].place);
        c->planes[i].how[2] = 1;
    }
    for (int i = 0; i < 2; i++) glUniform4iv(gl.show_how + i, 1, c->planes[i].how);
    glBindVertexArray(gl.blank_vao);
    glUniform1i(gl.show_lut, c->lut != NULL);
    if (c->lut) {
        uint8_t rgba[256][4];
        for (int i = 0; i < 256; i++) for (int k = 0; k < 4; k++) rgba[i][k] = k < 3 ? c->lut[k * 256 + i] : 255;
        use_unit(0);
        glBindTexture(GL_TEXTURE_2D, gl.bound[0] = gl.lut_tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        g_free(c->lut);
    }
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(gl.vao);
    if (c->hash) {
        unsigned i = gl.hash_next++ % ARRAY_SIZE(gl.hashing);
        hash_finish(i);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, gl.hashing[i].pbo);
        glReadPixels(0, 0, PANEL_W, PANEL_H, GL_RGBA, GL_UNSIGNED_BYTE, 0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        gl.hashing[i].hash = c->hash;
    }
    webgl_show(c->at);
}

#include "gles-host-webgl-es2.c.inc"

static void run(Cmd *cmd)
{
    CTex *t = (CTex *)cmd;

    switch (cmd->op) {
    case C_RASTER: gl.want = ((CRaster *)cmd)->raster; break;
    case C_DRAW: run_draw((CDraw *)cmd); break;
    case C_CLEAR: run_clear((CClear *)cmd); break;
    case C_TEX_IMAGE:
        use_tex(UNITS, t->id);
        use_unit(UNITS);
        glTexImage2D(GL_TEXTURE_2D, t->level, GL_RGBA8, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, t->rgba);
        g_free(t->rgba);
        break;
    case C_TEX_PACKED: {
        CPacked *c = (CPacked *)cmd;
        use_tex(UNITS, c->id);
        use_unit(UNITS);
        glCompressedTexImage2D(GL_TEXTURE_2D, c->level, c->format, c->w, c->h, 0, c->size, c->data);
        g_free(c->data);
        break;
    }
    case C_TEX_SUB:
        use_tex(UNITS, t->id);
        use_unit(UNITS);
        glTexSubImage2D(GL_TEXTURE_2D, t->level, t->x, t->y, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, t->rgba);
        g_free(t->rgba);
        break;
    case C_TEX_PARAM: {
        static const GLenum p[5] = { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T,
                                     GL_TEXTURE_MAX_LEVEL };
        use_tex(UNITS, ((CTexParam *)cmd)->id);
        use_unit(UNITS);
        for (int i = 0; i < 5; i++) glTexParameteri(GL_TEXTURE_2D, p[i], ((CTexParam *)cmd)->p[i]);
        break;
    }
    case C_TEX_DELETE: {
        GLuint *name = name_of(((CId *)cmd)->id);
        for (unsigned i = 0; i < ARRAY_SIZE(gl.bound); i++) if (gl.bound[i] == *name) gl.bound[i] = 0;
        glDeleteTextures(1, name);
        *name = 0;
        break;
    }
    case C_MIPMAP:
        use_tex(UNITS, ((CId *)cmd)->id);
        use_unit(UNITS);
        glGenerateMipmap(GL_TEXTURE_2D);
        break;
    case C_COPY: {
        CCopy *c = (CCopy *)cmd;
        use_fbo(c->from ? gl.scratch_fbo : *name_of(c->fbo));
        if (c->from) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *name_of(c->from), 0);
        use_tex(UNITS, c->tex);
        use_unit(UNITS);
        glCopyTexSubImage2D(GL_TEXTURE_2D, c->level, c->xo, c->yo, c->x, c->y, c->w, c->h);
        if (c->from) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        break;
    }
    case C_RB_STORAGE: {
        CStorage *c = (CStorage *)cmd;
        GLuint *name = name_of(c->id);
        if (!*name) glGenRenderbuffers(1, name);
        glBindRenderbuffer(GL_RENDERBUFFER, *name);
        glRenderbufferStorage(GL_RENDERBUFFER, c->format, c->w, c->h);
        break;
    }
    case C_RB_DELETE: {
        GLuint *name = name_of(((CId *)cmd)->id);
        glDeleteRenderbuffers(1, name);
        *name = 0;
        break;
    }
    case C_FBO: run_fbo((CFbo *)cmd); break;
    case C_FBO_DELETE: {
        GLuint *name = name_of(((CId *)cmd)->id);
        if (gl.fbo == *name) use_fbo(0);
        glDeleteFramebuffers(1, name);
        *name = 0;
        break;
    }
    case C_READ: run_read((CRead *)cmd); break;
    case C_PRESENT: run_present((CPresent *)cmd); break;
    case C_LINK: run_link((CLink *)cmd); break;
    case C_LINKED: run_linked((CLinked *)cmd); break;
    case C_PROGRAM_DELETE: {
        GLuint *name = name_of(((CId *)cmd)->id);
        if (gl.program == *name) glUseProgram(gl.program = 0);
        glDeleteProgram(*name);
        *name = 0;
        break;
    }
    case C_UNIFORM: run_uniform((CUniform *)cmd); break;
    case C_DRAW2: run_draw2((CDraw2 *)cmd); break;
    }
}

static void webgl_run(void *opaque)
{
    Batch *b = opaque;
    double t0 = emscripten_get_now();

    doing(DOING_RUN);
    if (b->verts->len) glBufferData(GL_ARRAY_BUFFER, b->verts->len, b->verts->data, GL_STREAM_DRAW);
    if (b->index->len) glBufferData(GL_ELEMENT_ARRAY_BUFFER, b->index->len * 4, b->index->data, GL_STREAM_DRAW);
    for (guint at = 0; at < b->cmds->len;) {
        Cmd *cmd = (Cmd *)(b->cmds->data + at);
        run(cmd);
        for (GLenum e; check_errors && (e = glGetError());) {
            fprintf(stderr, "[webgl] command %u raised 0x%x\n", cmd->op, e);
        }
        at += cmd->size;
    }
    g_byte_array_free(b->cmds, true);
    g_byte_array_free(b->verts, true);
    g_array_free(b->index, true);
    qemu_mutex_lock(&done_lock);
    finished = b->seq;
    stats.batches++;
    stats.exec_ms += emscripten_get_now() - t0;
    qemu_cond_broadcast(&done_cond);
    qemu_mutex_unlock(&done_lock);
    g_free(b);
    doing(DOING_SLEEP);
}

static void webgl_setup(void)
{
    static const struct { GLint size; size_t offset; } fields[] = {
        { 4, offsetof(Vertex, pos) }, { 4, offsetof(Vertex, color) }, { 4, offsetof(Vertex, tex[0]) },
        { 4, offsetof(Vertex, tex[1]) }, { 3, offsetof(Vertex, normal) },
    };

    gl.programs = g_hash_table_new(key_hash, key_equal);
    glGenVertexArrays(1, &gl.blank_vao);
    glGenVertexArrays(1, &gl.vao);
    glBindVertexArray(gl.vao);
    glGenBuffers(1, &gl.vbo);
    glGenBuffers(1, &gl.ibo);
    glBindBuffer(GL_ARRAY_BUFFER, gl.vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.ibo);
    for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
        glEnableVertexAttribArray(i);
        glVertexAttribPointer(i, fields[i].size, GL_FLOAT, false, sizeof(Vertex), (void *)fields[i].offset);
    }
    glGenFramebuffers(1, &gl.scratch_fbo);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glDisable(GL_DITHER);

    gl.show = link_program(
        "#version 300 es\nvoid main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1); }",
        /* lcd_compose_planes(), to the same rounding: 8-bit integers */
        "#version 300 es\nprecision highp float; precision highp int; uniform sampler2D p0, p1, lut;\n"
        "uniform ivec4 place[2], how[2]; uniform int has_lut; out vec4 pixel;\n"
        "ivec4 from(sampler2D picture, int i, ivec2 panel, out bool there) {\n"
        "ivec4 r = place[i]; int turn = how[i].x; ivec2 d = panel - r.xy, size = turn == 0 ? r.zw : r.wz;\n"
        "there = how[i].z == 1 && all(greaterThanEqual(d, ivec2(0))) && all(lessThan(d, size)); if (!there) return ivec4(0);\n"
        "ivec2 s = turn == 0 ? d : turn == 3 ? ivec2(d.y, r.w - 1 - d.x) : ivec2(r.z - 1 - d.y, d.x);\n"
        "if (how[i].y == 1) s.y = r.w - 1 - s.y; return ivec4(texelFetch(picture, s, 0) * 255.0 + 0.5); }\n"
        "void main() { ivec2 at = ivec2(gl_FragCoord.x, " stringify(PANEL_H) " - 1 - int(gl_FragCoord.y)); bool a, b;\n"
        "ivec4 under = from(p0, 0, at, a), over = from(p1, 1, at, b);\n"
        "ivec3 c = b ? min(over.rgb + (under.rgb * (255 - over.a) + 127) / 255, 255) : under.rgb;\n"
        "pixel = vec4(vec3(c) / 255.0, 1); if (has_lut == 1)\n"
        "pixel.rgb = vec3(texelFetch(lut, ivec2(c.r, 0), 0).r, texelFetch(lut, ivec2(c.g, 0), 0).g, texelFetch(lut, ivec2(c.b, 0), 0).b); }");
    glUseProgram(gl.show);
    glUniform1i(glGetUniformLocation(gl.show, "p0"), UNITS);
    glUniform1i(glGetUniformLocation(gl.show, "p1"), UNITS + 1);
    gl.show_place = glGetUniformLocation(gl.show, "place");
    gl.show_how = glGetUniformLocation(gl.show, "how");
    gl.show_lut = glGetUniformLocation(gl.show, "has_lut");
    glGenTextures(1, &gl.lut_tex);
    glBindTexture(GL_TEXTURE_2D, gl.bound[0] = gl.lut_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (unsigned i = 0; i < ARRAY_SIZE(gl.hashing); i++) {
        glGenBuffers(1, &gl.hashing[i].pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, gl.hashing[i].pbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, PANEL_W * PANEL_H * 4, NULL, GL_STREAM_READ);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    /* the state of a context just made, as set_raster compares with */
    gl.now = (Raster){ .depth_range = { 0, 1 }, .blend = { GL_ONE, GL_ZERO, GL_ONE, GL_ZERO },
        .equation = { GL_FUNC_ADD, GL_FUNC_ADD }, .depth_func = GL_LESS, .cull = GL_BACK, .front = GL_CCW,
        .stencil = { PLAIN_STENCIL, PLAIN_STENCIL }, .on = RASTER_COLOR | RASTER_DEPTH_WRITE };
}

static int webgl_state;         /* 0 not tried, 1 up, -1 none */

static void *webgl_main(void *opaque)
{
    int opened, up;

    doing_thread = DOING_GL + 1;
    opened = webgl_open(PANEL_W, PANEL_H);
    up = opened ? 1 : -1;
    has_pvrtc = opened & 2 && !getenv("IT_GLES_DECODE_PVRTC");     /* =1: decode it here all the same */
    if (up > 0) fprintf(stderr, "[webgl] PVRTC %s\n", has_pvrtc ? "passed on" : "decoded");
    if (up > 0) webgl_setup();
    qemu_mutex_lock(&done_lock);
    webgl_state = up;
    qemu_cond_broadcast(&done_cond);
    qemu_mutex_unlock(&done_lock);
    doing(DOING_SLEEP);
    collect_garbage_by_timer(COLLECT_EVERY_MS);
    if (up > 0) emscripten_exit_with_live_runtime();
    return NULL;
}

bool es1_available(void)
{
    pthread_attr_t attr;

    if (webgl_state) return webgl_state > 0;
    qemu_mutex_init(&done_lock);
    qemu_cond_init(&done_cond);
    batch = batch_new();
    webgl_queue = em_proxying_queue_create();
    check_errors = getenv("IT_WEBGL_CHECK") != NULL;
    record_pipelines = getenv("IT_WEBGL_RECORD") != NULL;
    salt = atoi(getenv("IT_WEBGL_SALT") ?: "0");
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1 * MiB);
    pthread_create(&webgl_thread, &attr, webgl_main, NULL);
    pthread_attr_destroy(&attr);
    qemu_mutex_lock(&done_lock);
    while (!webgl_state) qemu_cond_wait(&done_cond, &done_lock);
    qemu_mutex_unlock(&done_lock);
    return webgl_state > 0;
}

static void hashes_finish(void *opaque)
{
    for (unsigned i = 0; i < ARRAY_SIZE(gl.hashing); i++) hash_finish(i);
}
void webgl_count_call(double ms) { stats.call_ms += ms; }
void webgl_count_read(unsigned cause) { stats.causes[cause]++; }
void webgl_report(void)
{
    fprintf(stderr, "bridge call_ms=%.1f\n", stats.call_ms);
    if (webgl_state <= 0) return;
    webgl_submit();
    webgl_wait(submitted, &stats.read_wait_ms);
    fprintf(stderr, "webgl reads: other surfaces %" PRIu64 ", rebound %" PRIu64 ", memory %" PRIu64 ", settled %" PRIu64
            ", sampled %" PRIu64 ", presented elsewhere %" PRIu64 "\n",
            stats.causes[READ_SURFACE], stats.causes[READ_REBOUND], stats.causes[READ_MEMORY], stats.causes[READ_SETTLED],
            stats.causes[READ_SAMPLED], stats.causes[READ_PRESENTED]);
    if (hashes) emscripten_proxy_sync(webgl_queue, webgl_thread, hashes_finish, NULL);
    fprintf(stderr, "webgl presents=%" PRIu64 " draws=%" PRIu64 " batches=%" PRIu64 " exec_ms=%.1f programs=%" PRIu64
            " compile_ms=%.1f reads=%" PRIu64 " read_wait_ms=%.1f throttle_ms=%.1f\n", stats.presents, stats.draws,
            stats.batches, stats.exec_ms, stats.programs, stats.compile_ms, stats.reads, stats.read_wait_ms, stats.throttle_ms);
}
void webgl_reset_report(void)
{
    uint64_t presents = stats.presents;

    fprintf(stderr, "webgl before the script: programs=%" PRIu64 " compile_ms=%.1f read_wait_ms=%.1f\n", stats.programs,
            stats.compile_ms, stats.read_wait_ms);
    memset(&stats, 0, sizeof(stats));
    stats.presents = presents;
}
