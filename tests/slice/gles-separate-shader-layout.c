/* GL_EXT_separate_shader_objects layout(location = N) vertex attributes on
 * legacy desktop OpenGL 2.1 (GLSL 1.20).
 *
 * iOS 10 system shaders (e.g. SUICFlamesView on n42ap) emit
 * `#extension GL_EXT_separate_shader_objects : enable` with
 * `layout(location = N) attribute ...`. Desktop GLSL 1.20 has neither
 * GL_EXT_separate_shader_objects nor GL_ARB_explicit_attrib_location, so
 * gles_es2_glsl() strips the extension directive and preserves each location
 * in a comment that gles_bind_layout_locations() binds before linking.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE:defs hw/arm/gles-host.c define GLES_MAX_ATTRIBS
 * SLICE:defs hw/arm/gles-host.c define GLES_MAX_STRING
 * SLICE:clip hw/arm/gles-clip-distance.h fn gles_clip_source
 * SLICE hw/arm/gles-host.c fn gles_bind_layout_locations gles_es2_glsl
 * CFLAGS -I$ROOT/include -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"
#include "defs.h"
#include "clip.h"
#include "slice.h"

int gles_guest_rw(CPUState *cpu, vaddr addr, void *p, size_t n, bool w)
{
    (void)cpu; (void)addr; (void)p; (void)n; (void)w;
    abort();
}

static GLuint compile_shader(GLenum type, const char *es_src)
{
    g_autofree char *desktop = gles_es2_glsl(es_src);
    const char *p = desktop;
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &p, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "compile failed: %s\n%s\n", log, p);
    }
    assert(ok);
    return s;
}

int main(void)
{
    CGLPixelFormatAttribute attr[] = {kCGLPFAAccelerated, 0};
    CGLPixelFormatObj pf;
    GLint n;
    CGLContextObj ctx;
    assert(!CGLChoosePixelFormat(attr, &pf, &n));
    assert(!CGLCreateContext(pf, NULL, &ctx));
    CGLDestroyPixelFormat(pf);
    assert(!CGLSetCurrentContext(ctx));

    /* Exact shape of iOS 10 SUICFlamesView vertex shader plus alternate
     * qualifier order and an out-of-range location guard. */
    const char *vsrc =
        "#extension GL_EXT_separate_shader_objects : enable\n"
        "layout(location = 0) attribute vec4 in_Polar;\n"
        "layout(location = 2) attribute highp vec4 in_Color;\n"
        "attribute layout(location = 4) mediump vec4 in_Extra;\n"
        "varying mediump vec4 v_Color;\n"
        "void main(void) {\n"
        "    gl_Position = vec4(in_Polar.xy, 0.0, 1.0);\n"
        "    v_Color = in_Color + in_Extra;\n"
        "}\n";
    const char *fsrc =
        "precision mediump float;\n"
        "varying mediump vec4 v_Color;\n"
        "void main(void) {\n"
        "    gl_FragColor = v_Color;\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsrc);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);

    /* Per EXT_separate_shader_objects, layout(location) overrides any prior
     * glBindAttribLocation() call. */
    glBindAttribLocation(prog, 7, "in_Polar");
    glBindAttribLocation(prog, 6, "in_Color");
    gles_bind_layout_locations(prog);
    glLinkProgram(prog);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[2048] = "";
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "link failed: %s\n", log);
    }
    assert(linked);
    assert(glGetAttribLocation(prog, "in_Polar") == 0);
    assert(glGetAttribLocation(prog, "in_Color") == 2);
    assert(glGetAttribLocation(prog, "in_Extra") == 4);

    /* Render a quad using the explicit layout locations and verify output. */
    GLuint fb, rb;
    glGenFramebuffersEXT(1, &fb);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fb);
    glGenRenderbuffersEXT(1, &rb);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, 16, 16);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, rb);
    assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) ==
           GL_FRAMEBUFFER_COMPLETE_EXT);

    glViewport(0, 0, 16, 16);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);

    static const float pos[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
    glEnableVertexAttribArray(0);
    glVertexAttrib4f(2, 0.0f, 1.0f, 0.0f, 1.0f);
    glVertexAttrib4f(4, 0.0f, 0.0f, 0.0f, 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    uint8_t px[4] = {0};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    assert(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255);
    assert(glGetError() == GL_NO_ERROR);

    /* Out-of-range layout(location) must not bind or crash. */
    GLuint bad_vs = compile_shader(
        GL_VERTEX_SHADER,
        "#extension GL_EXT_separate_shader_objects : require\n"
        "layout(location = 99) attribute vec4 pos;\n"
        "void main() { gl_Position = pos; }\n");
    GLuint bad_fs = compile_shader(
        GL_FRAGMENT_SHADER,
        "precision mediump float; void main() { gl_FragColor = vec4(1.0); }\n");
    GLuint bad_prog = glCreateProgram();
    glAttachShader(bad_prog, bad_vs);
    glAttachShader(bad_prog, bad_fs);
    gles_bind_layout_locations(bad_prog);
    glLinkProgram(bad_prog);
    glGetProgramiv(bad_prog, GL_LINK_STATUS, &linked);
    assert(linked);
    assert(glGetError() == GL_NO_ERROR);

    puts("separate shader layout PASS");
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    return 0;
}
