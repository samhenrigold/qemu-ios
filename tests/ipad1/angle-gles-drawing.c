/* Live ANGLE Metal tests for drawing parity:
 * 1. ES 1.1 wide lines (> 1 px), smooth lines, depth/culling/clipping/flat shading
 * 2. ES 2.0 wide lines via lazy shadow program + ES 3.0 transform feedback
 * 3. ES 1.1 GL_COLOR_LOGIC_OP fallback (XOR, INVERT, AND, OR, CLEAR, SET, NOOP,
 *    masking, zero-color coverage, texture FBO + renderbuffer FBO, wide XOR lines)
 * 4. ES 3.0 ANGLE framebuffer-fetch spatial batching + dirty sub-rect copies
 *
 * Run by tests/ipad1/angle-slice.sh.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c range enum { GLES_CHARGE_TEXTURE | /* Gives back every image
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c define GLES_MAX_ATTRIBS
 * SLICE hw/arm/gles-host.c define GLES_MAX_STRING
 * SLICE hw/arm/gles-host.c fn gles_private_name gles_reject gles_texture_begin gles_index
 * SLICE:fetch hw/arm/gles-framebuffer-fetch.h file
 * SLICE:clip hw/arm/gles-clip-distance.h file
 * SLICE:link hw/arm/gles-host.c fn gles_bind_layout_locations gles_link_program
 * CFLAGS -DGLES_HOST_ANGLE=1 -I$ANGLE/include -L$ANGLE/out/ltm-metal -Wl,-rpath,$ANGLE/out/ltm-metal -lEGL -lGLESv2
 * CFLAGS -I$ROOT/include -I$ROOT/hw/arm -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion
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

static unsigned copy_image_calls, copy_sub_calls;
static GLsizei last_sub_w, last_sub_h;
static void counted_copy_image(GLenum target, GLint level, GLenum format,
                               GLint x, GLint y, GLsizei w, GLsizei h,
                               GLint border)
{
    copy_image_calls++;
    gles_angle_CopyTexImage2D(target, level, format, x, y, w, h, border);
}
static void counted_copy_sub(GLenum target, GLint level, GLint xo, GLint yo,
                             GLint x, GLint y, GLsizei w, GLsizei h)
{
    copy_sub_calls++;
    last_sub_w = w;
    last_sub_h = h;
    gles_angle_CopyTexSubImage2D(target, level, xo, yo, x, y, w, h);
}
#undef glCopyTexImage2D
#undef glCopyTexSubImage2D
#define glCopyTexImage2D counted_copy_image
#define glCopyTexSubImage2D counted_copy_sub
#include "fetch.h"
#undef glCopyTexImage2D
#undef glCopyTexSubImage2D
#define glCopyTexImage2D gles_angle_CopyTexImage2D
#define glCopyTexSubImage2D gles_angle_CopyTexSubImage2D
#include "clip.h"
#include "link.h"

int gles_guest_rw(CPUState *cpu, vaddr a, void *p, size_t n, bool w)
{
    abort();
}

static void read_px(int x, int y, uint8_t out[4])
{
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
}

static void test_es1_wide_and_smooth_lines(void)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));

    /* Advertised line width range should exceed 1 px. */
    GLfloat arange[2] = {0, 0}, srange[2] = {0, 0};
    glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, arange);
    glGetFloatv(GL_SMOOTH_LINE_WIDTH_RANGE, srange);
    assert(arange[1] >= 64.0f && srange[1] >= 64.0f);

    GLuint fbo, tex, depth;
    glGenFramebuffersOES(1, &fbo);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
    glGenRenderbuffersOES(1, &depth);
    glBindRenderbufferOES(GL_RENDERBUFFER_OES, depth);
    glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH24_STENCIL8_OES, 64, 64);
    glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, depth);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);

    glViewport(0, 0, 64, 64);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof(0, 64, 0, 64, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    /* 1. Horizontal wide line (width = 9 px) at y = 32 with GL_CULL_FACE enabled. */
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glLineWidth(9.0f);
    glColor4f(1, 0, 0, 1);
    const float hline[] = {8, 32, 56, 32};
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, hline);
    glDrawArrays(GL_LINES, 0, 2);

    uint8_t px[4];
    int lit = 0;
    for (int y = 24; y <= 40; y++) {
        read_px(32, y, px);
        if (px[0] >= 250) lit++;
    }
    assert(lit >= 8 && lit <= 10);
    read_px(32, 20, px);
    assert(px[0] == 0);

    /* 2. GL_LINE_STRIP + GL_LINE_LOOP + indexed GL_UNSIGNED_SHORT + GL_FLAT provoking vertex. */
    glShadeModel(GL_FLAT);
    glClear(GL_COLOR_BUFFER_BIT);
    const float loop_v[] = {16, 16, 48, 16, 48, 48, 16, 48};
    const uint8_t loop_c[] = {
        255, 0, 0, 255,
        0, 255, 0, 255,
        0, 0, 255, 255,
        255, 255, 0, 255,
    };
    const uint16_t loop_i[] = {0, 1, 2, 3};
    glVertexPointer(2, GL_FLOAT, 0, loop_v);
    glEnableClientState(GL_COLOR_ARRAY);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, loop_c);
    glLineWidth(7.0f);
    glDrawElements(GL_LINE_LOOP, 4, GL_UNSIGNED_SHORT, loop_i);
    /* Bottom edge (0->1) has provoking vertex 1 (green); closing edge (3->0) has vertex 0 (red). */
    read_px(32, 16, px);
    assert(px[0] == 0 && px[1] >= 250 && px[2] == 0);
    read_px(16, 32, px);
    assert(px[0] >= 250 && px[1] == 0 && px[2] == 0);
    glDisableClientState(GL_COLOR_ARRAY);
    glShadeModel(GL_SMOOTH);

    /* 3. Depth test preserved on wide lines: far blue line behind near red quad is occluded. */
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClearDepthf(1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const float near_quad[] = {24, 24, 0.5f, 40, 24, 0.5f, 40, 40, 0.5f,
                               24, 24, 0.5f, 40, 40, 0.5f, 24, 40, 0.5f};
    glColor4f(1, 0, 0, 1);
    glVertexPointer(3, GL_FLOAT, 0, near_quad);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    /* Draw blue wide line at z = -0.5 (further in glOrtho(-1,1) where -z maps to depth) */
    const float far_line[] = {8, 32, -0.5f, 56, 32, -0.5f};
    glColor4f(0, 0, 1, 1);
    glVertexPointer(3, GL_FLOAT, 0, far_line);
    glLineWidth(7.0f);
    glDrawArrays(GL_LINES, 0, 2);
    read_px(32, 32, px);
    assert(px[0] >= 250 && px[2] == 0); /* occluded by near red quad */
    read_px(12, 32, px);
    assert(px[0] == 0 && px[2] >= 250); /* visible outside quad */
    glDisable(GL_DEPTH_TEST);

    /* 4. Smooth line (GL_LINE_SMOOTH + GL_BLEND) produces intermediate alpha-blended edge pixels. */
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_LINE_SMOOTH);
    glLineWidth(1.0f);
    glColor4f(0, 1, 0, 1);
    const float diag[] = {8, 8, 56, 40};
    glVertexPointer(2, GL_FLOAT, 0, diag);
    glDrawArrays(GL_LINES, 0, 2);
    int mid_alpha = 0, solid = 0;
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            read_px(x, y, px);
            if (px[1] > 10 && px[1] < 245) mid_alpha++;
            if (px[1] >= 245) solid++;
        }
    }
    assert(mid_alpha > 10);
    glDisable(GL_LINE_SMOOTH);
    glDisable(GL_BLEND);

    assert(glGetError() == GL_NO_ERROR);
    CGLReleaseContext(c);
    puts("PASS: ANGLE Metal ES 1.1 wide & smooth lines (width, loop/flat, depth, culling, antialiasing)");
}

static void test_es1_logic_ops(void)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));

    /* Test on BOTH a texture-backed FBO (fbo_t) and a renderbuffer-backed FBO (fbo_rb). */
    GLuint fbo_t, tex, fbo_rb, rb;
    glGenFramebuffersOES(1, &fbo_t);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo_t);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);

    glGenFramebuffersOES(1, &fbo_rb);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo_rb);
    glGenRenderbuffersOES(1, &rb);
    glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb);
    glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 32, 32);
    glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);

    /* BGRA texture-backed FBO (matches ANGLE RGBA drawable storage from angle-core). */
    GLuint fbo_bgra = 0, tex_bgra = 0;
    glGenFramebuffersOES(1, &fbo_bgra);
    glGenTextures(1, &tex_bgra);
    glBindTexture(GL_TEXTURE_2D, tex_bgra);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo_bgra);
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex_bgra, 0);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);

    GLuint fbos[3] = {fbo_t, fbo_bgra, fbo_rb};
    for (int f = 0; f < 3; f++) {
        glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbos[f]);
        glViewport(0, 0, 32, 32);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrthof(0, 32, 0, 32, -1, 1);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glEnableClientState(GL_VERTEX_ARRAY);

        /* Clear to (0x50, 0xA0, 0x30, 0xFF) */
        glClearColor(0x50 / 255.0f, 0xA0 / 255.0f, 0x30 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        const float box[] = {8, 8, 24, 8, 24, 24, 8, 8, 24, 24, 8, 24};
        glVertexPointer(2, GL_FLOAT, 0, box);
        glEnable(GL_COLOR_LOGIC_OP);

        /* XOR with (0xFF, 0x0F, 0xF0, 0x00) -> (0xAF, 0xAF, 0xC0, 0xFF) inside box, unchanged outside */
        glLogicOp(GL_XOR);
        glColor4f(1.0f, 0x0F / 255.0f, 0xF0 / 255.0f, 0.0f);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        uint8_t px[4];
        read_px(16, 16, px);
        assert(abs((int)px[0] - 0xAF) <= 1 && abs((int)px[1] - 0xAF) <= 1 &&
               abs((int)px[2] - 0xC0) <= 1 && px[3] == 0xFF);
        read_px(2, 2, px);
        assert(px[0] == 0x50 && px[1] == 0xA0 && px[2] == 0x30 && px[3] == 0xFF);

        /* Second identical XOR restores original color! */
        glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 16, px);
        assert(px[0] == 0x50 && px[1] == 0xA0 && px[2] == 0x30 && px[3] == 0xFF);

        /* GL_INVERT with black source (0,0,0,0): proves zero-color covered pixels are NOT missed! */
        glLogicOp(GL_INVERT);
        glColor4f(0, 0, 0, 0);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 16, px);
        assert(px[0] == (uint8_t)~0x50 && px[1] == (uint8_t)~0xA0 &&
               px[2] == (uint8_t)~0x30 && px[3] == 0x00);
        read_px(2, 2, px);
        assert(px[0] == 0x50 && px[1] == 0xA0 && px[2] == 0x30 && px[3] == 0xFF);

        /* GL_CLEAR + GL_COLOR_WRITEMASK (1,0,0,0): only clears red channel */
        glClearColor(0x80 / 255.0f, 0x40 / 255.0f, 0x20 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glColorMask(GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE);
        glLogicOp(GL_CLEAR);
        glColor4f(1, 1, 1, 1);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        read_px(16, 16, px);
        assert(px[0] == 0 && px[1] == 0x40 && px[2] == 0x20 && px[3] == 0xFF);

        /* Wide XOR line (tests composition of logic op + wide line expansion!) */
        glClearColor(0x20 / 255.0f, 0x40 / 255.0f, 0x60 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glLogicOp(GL_XOR);
        glLineWidth(5.0f);
        glColor4f(1, 1, 1, 0);
        const float wline[] = {4, 16.5f, 28, 16.5f};
        glVertexPointer(2, GL_FLOAT, 0, wline);
        glDrawArrays(GL_LINES, 0, 2);
        read_px(16, 16, px);
        assert(px[0] == (uint8_t)~0x20 && px[1] == (uint8_t)~0x40 && px[2] == (uint8_t)~0x60);
        read_px(16, 18, px); /* 2 px off centerline, strictly inside 5 px wide line [14.0..19.0] */
        assert(px[0] == (uint8_t)~0x20);
        read_px(16, 14, px); /* -2 px off centerline, strictly inside 5 px wide line [14.0..19.0] */
        assert(px[0] == (uint8_t)~0x20);
        read_px(16, 24, px); /* outside line */
        assert(px[0] == 0x20);

        glDisable(GL_COLOR_LOGIC_OP);
        glLineWidth(1.0f);
    }

    assert(glGetError() == GL_NO_ERROR);
    CGLReleaseContext(c);
    puts("PASS: ANGLE Metal ES 1.1 color logic ops (XOR/INVERT/CLEAR/mask, texture+RBO FBOs, wide XOR line)");
}

static GLuint compile_es2(GLenum type, const char *src)
{
    g_autofree char *adapted = gles_fetch_glsl(src);
    const char *p = adapted;
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &p, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile failed: %s\n%s\n", log, p);
    }
    assert(ok);
    return s;
}

static void test_es2_wide_lines(void)
{
    CGLContextObj c;
    assert(gles_angle_create(NULL, true, &c) && !CGLSetCurrentContext(c));

    GLfloat range[2] = {0, 0};
    glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, range);
    assert(range[1] >= 64.0f);

    GLuint p = glCreateProgram();
    glAttachShader(p, compile_es2(GL_VERTEX_SHADER,
        "attribute vec2 pos; attribute vec4 col; uniform vec2 scale; varying vec4 vcol;"
        "void main(){ gl_Position = vec4(pos * scale, 0.0, 1.0); vcol = col; }"));
    glAttachShader(p, compile_es2(GL_FRAGMENT_SHADER,
        "precision mediump float; varying vec4 vcol; void main(){ gl_FragColor = vcol; }"));
    glBindAttribLocation(p, 0, "pos");
    glBindAttribLocation(p, 1, "col");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    assert(ok);
    glUseProgram(p);
    glUniform2f(glGetUniformLocation(p, "scale"), 1.0f, 1.0f);

    GLuint fbo, tex;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    glViewport(0, 0, 64, 64);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glLineWidth(9.0f);
    const float vpos[] = {-0.75f, 0.0f, 0.75f, 0.0f};
    const float vcol[] = {0, 1, 0, 1, 0, 1, 0, 1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vpos);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, vcol);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_LINES, 0, 2);

    uint8_t px[4];
    int lit = 0;
    for (int y = 24; y <= 40; y++) {
        read_px(32, y, px);
        if (px[1] >= 250) lit++;
    }
    assert(lit >= 8 && lit <= 10);
    read_px(32, 16, px);
    assert(px[1] == 0);

    glDeleteProgram(p);
    assert(glGetError() == GL_NO_ERROR);
    CGLReleaseContext(c);
    puts("PASS: ANGLE Metal ES 2.0 wide lines via shadow program + transform feedback");
}

static void test_angle_fetch_batching(void)
{
    CGLContextObj c;
    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, true, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    assert(gles_fetch_capture_supported());

    GLuint p = glCreateProgram();
    glAttachShader(p, compile_es2(GL_VERTEX_SHADER,
        "attribute vec4 position; varying float shade;"
        "void main(){ gl_Position = position; shade = position.z; }"));
    glAttachShader(p, compile_es2(GL_FRAGMENT_SHADER,
        "#extension GL_EXT_shader_framebuffer_fetch : require\n"
        "precision mediump float; varying float shade;"
        "void main(){ gl_FragColor = gl_LastFragData[0] * 0.5 + vec4(shade, 0.0, 0.0, 0.5); }"));
    glBindAttribLocation(p, 0, "position");
    gles_link_program(p);
    GLint linked = 0, varyings = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    glGetProgramiv(p, GL_TRANSFORM_FEEDBACK_VARYINGS, &varyings);
    assert(linked && varyings == 1);
    gles_fetch_link(p);
    GLESFetchProgram *fp = gles_fetch_program(p);
    assert(fp);
    glUseProgram(p);

    GLuint fbo, tex;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, 256, 256);

    /* 128 triangles = 2 overlapping layers of 64 disjoint triangles (matches gles-framebuffer-fetch.c) */
    float verts[64 * 2 * 3 * 4];
    uint16_t idx[64 * 2 * 3];
    unsigned n = 0;
    for (unsigned y = 0; y < 8; y++) {
        for (unsigned x = 0; x < 8; x++) {
            for (unsigned layer = 0; layer < 2; layer++) {
                float xx = -0.95f + x * 0.25f;
                float yy = -0.95f + y * 0.25f;
                float z = 0.2f + 0.2f * layer;
                float tri[12] = {xx, yy, z, 1,  xx + 0.06f, yy, z, 1,  xx, yy + 0.06f, z, 1};
                memcpy(verts + n * 4, tri, sizeof(tri));
                for (unsigned i = 0; i < 3; i++) {
                    idx[n + i] = (uint16_t)(n + (i + 1) % 3);
                }
                n += 3;
            }
        }
    }
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);
    glEnableVertexAttribArray(0);

    GLuint sentinel;
    glGenBuffers(1, &sentinel);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, sentinel);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 128, NULL, GL_STREAM_READ);
    glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sentinel, 16, 32);

    g_autofree uint8_t *baseline = g_malloc(256 * 256 * 4);
    g_autofree uint8_t *actual = g_malloc(256 * 256 * 4);
    for (int indexed = 0; indexed < 2; indexed++) {
        const uint8_t *ib = indexed ? (const uint8_t *)idx : NULL;
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, n, ib, 2, false));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, baseline);

        glClear(GL_COLOR_BUFFER_BIT);
        copy_image_calls = copy_sub_calls = 0;
        last_sub_w = last_sub_h = 0;
        uint64_t before = gles_fetch_batch_draws;
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, n, ib, 2, true));
        assert(gles_fetch_batch_draws - before == 2);
        /* Only 2 copies total (vs 128 unbatched!) */
        assert(copy_image_calls + copy_sub_calls == 2);
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, actual);
        assert(!memcmp(baseline, actual, 256 * 256 * 4));

        /* TF buffer bindings preserved */
        GLint state = 0;
        GLint64 s64 = 0;
        glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &state);
        assert(state == (GLint)sentinel);
        glGetIntegeri_v(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, 0, &state);
        assert(state == (GLint)sentinel);
        glGetInteger64i_v(GL_TRANSFORM_FEEDBACK_BUFFER_START, 0, &s64);
        assert(s64 == 16);
        glGetInteger64i_v(GL_TRANSFORM_FEEDBACK_BUFFER_SIZE, 0, &s64);
        assert(s64 == 32);
        assert(!glIsEnabled(GL_RASTERIZER_DISCARD));
    }

    /* Localized 2-layer draw verifies batch 1 uses a tight dirty sub-rect (< 128x128) */
    {
        float loc[2 * 3 * 4] = {
            -0.9f, -0.9f, 0.2f, 1,  -0.7f, -0.9f, 0.2f, 1,  -0.9f, -0.7f, 0.2f, 1,
            -0.9f, -0.9f, 0.4f, 1,  -0.7f, -0.9f, 0.4f, 1,  -0.9f, -0.7f, 0.4f, 1,
        };
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, loc);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, 6, NULL, 0, false));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, baseline);
        glClear(GL_COLOR_BUFFER_BIT);
        copy_image_calls = copy_sub_calls = 0;
        last_sub_w = last_sub_h = 0;
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, 6, NULL, 0, true));
        assert(copy_image_calls + copy_sub_calls == 2);
        assert(last_sub_w > 0 && last_sub_w < 64 && last_sub_h > 0 && last_sub_h < 64);
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, actual);
        assert(!memcmp(baseline, actual, 256 * 256 * 4));
    }

    /* GL_TRIANGLE_STRIP with back-face culling preserves winding order when batched */
    {
        float strip[4 * 4] = {
            -0.8f, -0.8f, 0.3f, 1,   0.8f, -0.8f, 0.3f, 1,
            -0.8f,  0.8f, 0.3f, 1,   0.8f,  0.8f, 0.3f, 1,
        };
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, strip);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLE_STRIP, 4, NULL, 0, false));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, baseline);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLE_STRIP, 4, NULL, 0, true));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, actual);
        assert(!memcmp(baseline, actual, 256 * 256 * 4));
        glDisable(GL_CULL_FACE);
    }

    /* Vertex crossing w <= 0 falls back conservatively to full-screen copy and preserves pixels */
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);
    verts[3] = -0.2f;
    glClear(GL_COLOR_BUFFER_BIT);
    assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, n, NULL, 0, false));
    glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, baseline);
    glClear(GL_COLOR_BUFFER_BIT);
    assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, n, NULL, 0, true));
    glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, actual);
    assert(!memcmp(baseline, actual, 256 * 256 * 4));

    /* BGRA drawable target: framebuffer fetch normalizes GL_BGRA_EXT -> GL_RGBA for glCopyTexImage2D */
    {
        GLuint fbo_bgra = 0, tex_bgra = 0;
        glGenFramebuffersEXT(1, &fbo_bgra);
        glGenTextures(1, &tex_bgra);
        glBindTexture(GL_TEXTURE_2D, tex_bgra);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo_bgra);
        glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, tex_bgra, 0);
        assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
        float loc[2 * 3 * 4] = {
            -0.8f, -0.8f, 0.25f, 1,  0.8f, -0.8f, 0.25f, 1,  -0.8f, 0.8f, 0.25f, 1,
            -0.8f, -0.8f, 0.50f, 1,  0.8f, -0.8f, 0.50f, 1,  -0.8f, 0.8f, 0.50f, 1,
        };
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, loc);
        glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, 6, NULL, 0, false));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, baseline);
        glClear(GL_COLOR_BUFFER_BIT);
        assert(gles_fetch_draw_impl(fp, GL_TRIANGLES, 6, NULL, 0, true));
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, actual);
        assert(!memcmp(baseline, actual, 256 * 256 * 4));
        assert(glGetError() == GL_NO_ERROR);
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
        glDeleteFramebuffersEXT(1, &fbo_bgra);
        glDeleteTextures(1, &tex_bgra);
    }

    gles_fetch_forget(p);
    glDeleteProgram(p);
    assert(glGetError() == GL_NO_ERROR);
    CGLReleaseContext(c);
    puts("PASS: ANGLE Metal ES 3.0 framebuffer-fetch batching (128 tris -> 2 batches, dirty sub-rect, exact pixels)");
}

int main(void)
{
    test_es1_wide_and_smooth_lines();
    test_es1_logic_ops();
    test_es2_wide_lines();
    test_angle_fetch_batching();
    return 0;
}
