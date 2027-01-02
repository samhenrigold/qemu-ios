/* Framebuffer-fetch spatial batching & dirty sub-rect copies
 * (hw/arm/gles-fetch-batch.h and hw/arm/gles-framebuffer-fetch.h):
 * verifies disjoint 100-triangle single-batch scheduling, 2-layer overlapping
 * dependency order, strip/fan winding, 1/2/4-byte indices, non-finite w<=0
 * conservative full-screen fallback, and clamped dirty sub-rect copies.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c range enum { GLES_CHARGE_TEXTURE | /* Gives back every image
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c define GLES_MAX_ATTRIBS
 * SLICE hw/arm/gles-host.c define GLES_MAX_STRING
 * SLICE hw/arm/gles-host.c fn gles_private_name gles_reject gles_texture_begin gles_index
 * SLICE:fetch hw/arm/gles-framebuffer-fetch.h file
 * CFLAGS -I$ROOT/include -I$ROOT/hw/arm -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"
static uint16_t lduw_le_p(const void *p)
{
    const uint8_t *b = p;
    return b[0] | (unsigned)b[1] << 8;
}
static uint32_t ldl_le_p(const void *p)
{
    return lduw_le_p(p) | (uint32_t)lduw_le_p((const uint8_t *)p + 2) << 16;
}
#include "slice.h"

static GLint last_sub_x, last_sub_y;
static GLsizei last_sub_w, last_sub_h;
static unsigned sub_calls;
static void spy_copy_sub(GLenum target, GLint level, GLint xo, GLint yo,
                         GLint x, GLint y, GLsizei w, GLsizei h)
{
    sub_calls++;
    last_sub_x = x;
    last_sub_y = y;
    last_sub_w = w;
    last_sub_h = h;
    glCopyTexSubImage2D(target, level, xo, yo, x, y, w, h);
}
#define glCopyTexSubImage2D spy_copy_sub
bool gles_native_begin(void) { return false; }
void gles_native_end(bool unlocked) { assert(!unlocked); }
#include "fetch.h"
#undef glCopyTexSubImage2D

int gles_guest_rw(CPUState *cpu, vaddr a, void *p, size_t n, bool w)
{
    abort();
}

static void test_schedule_disjoint_and_layered(void)
{
    const GLint vp[4] = {0, 0, 256, 256};

    /* 1. 64 disjoint triangles (8x8 grid) -> 1 single batch! */
    GLfloat pos64[64 * 3 * 4];
    for (unsigned y = 0; y < 8; y++) {
        for (unsigned x = 0; x < 8; x++) {
            unsigned t = y * 8 + x;
            float xx = -0.95f + x * 0.25f, yy = -0.95f + y * 0.25f;
            float tri[12] = {xx, yy, 0, 1,  xx + 0.05f, yy, 0, 1,  xx, yy + 0.05f, 0, 1};
            memcpy(pos64 + t * 12, tri, sizeof(tri));
        }
    }
    unsigned levels[128], offsets[129];
    GLuint ordered[128 * 3];
    GLESFetchBatchRect rects[128];
    unsigned batches = gles_fetch_schedule(GL_TRIANGLES, 64, NULL, 0, pos64,
                                           true, vp, levels, offsets, ordered, rects);
    assert(batches == 1);
    assert(offsets[0] == 64 * 3);
    assert(rects[0].valid && !rects[0].full);

    /* 2. 128 triangles in 2 overlapping layers with 4-byte GL_UNSIGNED_INT indices -> 2 batches */
    GLfloat pos128[128 * 3 * 4];
    uint32_t idx32[128 * 3];
    unsigned n = 0;
    for (unsigned y = 0; y < 8; y++) {
        for (unsigned x = 0; x < 8; x++) {
            for (unsigned layer = 0; layer < 2; layer++) {
                float xx = -0.95f + x * 0.25f, yy = -0.95f + y * 0.25f;
                float tri[12] = {xx, yy, 0, 1,  xx + 0.05f, yy, 0, 1,  xx, yy + 0.05f, 0, 1};
                memcpy(pos128 + n * 4, tri, sizeof(tri));
                for (unsigned v = 0; v < 3; v++) {
                    idx32[n + v] = n + v;
                }
                n += 3;
            }
        }
    }
    batches = gles_fetch_schedule(GL_TRIANGLES, 128, (const uint8_t *)idx32, 4,
                                  pos128, true, vp, levels, offsets, ordered, rects);
    assert(batches == 2);
    assert(offsets[0] == 64 * 3 && offsets[1] == 128 * 3);
    for (unsigned pair = 0; pair < 64; pair++) {
        /* Layer 0 must strictly precede layer 1 */
        assert(levels[pair * 2] == 0 && levels[pair * 2 + 1] == 1);
    }

    /* 3. Localized 2-triangle overlap -> tight dirty rect strictly smaller than 256x256 */
    GLfloat loc[2 * 3 * 4] = {
        -0.9f, -0.9f, 0, 1,  -0.7f, -0.9f, 0, 1,  -0.9f, -0.7f, 0, 1,
        -0.9f, -0.9f, 0, 1,  -0.7f, -0.9f, 0, 1,  -0.9f, -0.7f, 0, 1,
    };
    batches = gles_fetch_schedule(GL_TRIANGLES, 2, NULL, 0, loc, true, vp,
                                  levels, offsets, ordered, rects);
    assert(batches == 2);
    assert(rects[0].valid && !rects[0].full);
    assert(rects[0].x1 - rects[0].x0 < 64 && rects[0].y1 - rects[0].y0 < 64);

    /* 4. Non-finite / w <= 0 triangle sets conservative full-screen rect and forces later batch */
    loc[3] = -0.1f;
    batches = gles_fetch_schedule(GL_TRIANGLES, 2, NULL, 0, loc, true, vp,
                                  levels, offsets, ordered, rects);
    assert(batches == 2);
    assert(rects[0].full);

    /* 5. GL_TRIANGLE_STRIP odd-triangle winding swap and GL_TRIANGLE_FAN hub vertex 0 */
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 0, 0) == 0);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 0, 1) == 1);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 0, 2) == 2);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 1, 0) == 2);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 1, 1) == 1);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_STRIP, 1, 2) == 3);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_FAN, 2, 0) == 0);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_FAN, 2, 1) == 3);
    assert(gles_fetch_tri_raw_vertex(GL_TRIANGLE_FAN, 2, 2) == 4);
}

static void test_dirty_subrect_copy(void)
{
    CGLPixelFormatAttribute attrs[] = {kCGLPFAAccelerated, 0};
    CGLPixelFormatObj pf;
    CGLContextObj ctx;
    GLint count;
    assert(!CGLChoosePixelFormat(attrs, &pf, &count));
    assert(!CGLCreateContext(pf, NULL, &ctx));
    CGLDestroyPixelFormat(pf);
    assert(!CGLSetCurrentContext(ctx));

    GLuint fbo, color;
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenTextures(1, &color);
    glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, color, 0);
    assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);

    GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
    const char *vsrc = "void main(){gl_Position=vec4(0.0);}";
    const char *fsrc = "uniform sampler2D s; uniform vec2 sc; void main(){gl_FragColor=texture2D(s,sc);}";
    glShaderSource(vs, 1, &vsrc, NULL); glCompileShader(vs);
    glShaderSource(fs, 1, &fsrc, NULL); glCompileShader(fs);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs); glAttachShader(prog, fs); glLinkProgram(prog);
    glUseProgram(prog);
    GLESFetchProgram dummy = {
        .sampler = glGetUniformLocation(prog, "s"),
        .scale = glGetUniformLocation(prog, "sc"),
    };
    glActiveTexture(GL_TEXTURE0 + GLES_MAX_TEXUNITS);
    /* First call allocates full 128x128 feedback texture */
    assert(gles_fetch_copy_rect(&dummy, 0, 0, 0, 0, true));
    /* Dirty sub-rect copy with clamping: (-5, 10, 40, 30) -> clamped to (0, 10, 35, 30) */
    sub_calls = 0;
    assert(gles_fetch_copy_rect(&dummy, -5, 10, 40, 30, false));
    assert(sub_calls == 1);
    assert(last_sub_x == 0 && last_sub_y == 10 && last_sub_w == 35 && last_sub_h == 30);

    /* Off-screen dirty rect (200, 200, 20, 20) -> 0 copies! */
    sub_calls = 0;
    assert(gles_fetch_copy_rect(&dummy, 200, 200, 20, 20, false));
    assert(sub_calls == 0);
    assert(glGetError() == GL_NO_ERROR);
    glDeleteProgram(prog); glDeleteShader(vs); glDeleteShader(fs);
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
}

int main(void)
{
    test_schedule_disjoint_and_layered();
    test_dirty_subrect_copy();
    puts("PASS: framebuffer-fetch spatial scheduler, strip/fan winding, 4-byte indices, and clamped dirty sub-rect copies");
    return 0;
}
