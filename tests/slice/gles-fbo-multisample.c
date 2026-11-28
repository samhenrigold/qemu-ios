/* APPLE_framebuffer_multisample (756, 847) and FBO discard/invalidate (846, 928, 929).
 *
 * Apps call glRenderbufferStorageMultisampleAPPLE without checking GL_EXTENSIONS
 * or GL_MAX_SAMPLES_APPLE. Verify 1x fallback gives the renderbuffer real storage
 * (keeping the FBO complete so glClear does not raise 0x506), glResolveMultisampleFramebufferAPPLE
 * blits color from READ_FRAMEBUFFER_APPLE into DRAW_FRAMEBUFFER_APPLE, and
 * glDiscardFramebufferEXT / glInvalidateFramebuffer / glInvalidateSubFramebuffer
 * succeed as no-ops while validating their arguments.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c fn gles_reject gles_is_drawable gles_host_fbo gles_rb_format gles_invalidate_fb_call gles_renderbuffer_storage gles_renderbuffer_storage_multisample gles_fbo_color_size gles_resolve_multisample
 * CFLAGS -I$ROOT/include -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"

#define GLES_CHARGE_RENDERBUFFER 0

static GHashTable *gles_charge_table(bool per_context)
{
    (void)per_context;
    return NULL;
}

static gpointer gles_charge_key(unsigned kind, uint32_t obj, unsigned target, unsigned level)
{
    (void)kind; (void)obj; (void)target; (void)level;
    return NULL;
}

static bool gles_charge(GHashTable *table, gpointer key, uint64_t bytes, uint64_t *old)
{
    (void)table; (void)key; (void)bytes;
    if (old) {
        *old = 0;
    }
    return true;
}

static void gles_texture_begin(void)
{
    while (glGetError() != GL_NO_ERROR) {}
}

static int64_t gles_sync_surface(CPUState *cpu)
{
    (void)cpu;
    return 0;
}

#include "slice.h"

int gles_guest_rw(CPUState *cpu, vaddr addr, void *p, size_t n, bool w)
{
    (void)cpu; (void)addr; (void)p; (void)n; (void)w;
    abort();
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

    gh.rb_sized = g_hash_table_new(g_direct_hash, g_direct_equal);
    gh.fbo_drawable = g_hash_table_new(g_direct_hash, g_direct_equal);

    /* 1. glRenderbufferStorageMultisampleAPPLE (slot 756): 1x fallback keeps FBO complete. */
    GLuint msaa_fbo = 0, msaa_color = 0, msaa_depth = 0;
    glGenFramebuffersEXT(1, &msaa_fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, msaa_fbo);
    glGenRenderbuffersEXT(1, &msaa_color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, msaa_color);
    gh.bound_renderbuffer = msaa_color;

    uint32_t a[7] = {GL_RENDERBUFFER_EXT, 4, 0x8058 /* GL_RGBA8_OES */, 16, 16, 0, 0};
    assert(gles_renderbuffer_storage_multisample(5, a) == 0);
    assert(gh.error == GL_NO_ERROR);
    assert(g_hash_table_contains(gh.rb_sized, GUINT_TO_POINTER(msaa_color)));
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, msaa_color);

    glGenRenderbuffersEXT(1, &msaa_depth);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, msaa_depth);
    gh.bound_renderbuffer = msaa_depth;
    a[2] = 0x81A5; /* GL_DEPTH_COMPONENT16 */
    assert(gles_renderbuffer_storage_multisample(5, a) == 0);
    assert(gh.error == GL_NO_ERROR);
    assert(g_hash_table_contains(gh.rb_sized, GUINT_TO_POINTER(msaa_depth)));
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT,
                                 GL_RENDERBUFFER_EXT, msaa_depth);

    assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glViewport(0, 0, 16, 16);
    glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    assert(glGetError() == GL_NO_ERROR);

    /* Validation errors on slot 756. */
    uint32_t bad_samples[5] = {GL_RENDERBUFFER_EXT, (uint32_t)-1, 0x8058, 16, 16};
    assert(gles_renderbuffer_storage_multisample(5, bad_samples) < 0);
    assert(gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    assert(gles_renderbuffer_storage_multisample(4, a) < 0);
    assert(gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    uint32_t bad_target[5] = {GL_TEXTURE_2D, 4, 0x8058, 16, 16};
    assert(gles_renderbuffer_storage_multisample(5, bad_target) < 0);
    assert(gh.error == GL_INVALID_ENUM);
    gh.error = GL_NO_ERROR;

    uint32_t bad_size[5] = {GL_RENDERBUFFER_EXT, 4, 0x8058, (uint32_t)-4, 16};
    assert(gles_renderbuffer_storage_multisample(5, bad_size) < 0);
    assert(gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    /* 2. glResolveMultisampleFramebufferAPPLE (slot 847): blits READ -> DRAW. */
    GLuint resolve_fbo = 0, resolve_color = 0;
    glGenFramebuffersEXT(1, &resolve_fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, resolve_fbo);
    glGenRenderbuffersEXT(1, &resolve_color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, resolve_color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, 16, 16);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, resolve_color);
    assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    gh.bound_read_framebuffer = msaa_fbo;
    gh.bound_framebuffer = resolve_fbo;
    assert(gles_resolve_multisample(NULL) == 0);
    assert(gh.error == GL_NO_ERROR);

    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, resolve_fbo);
    uint8_t px[4] = {0};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    assert(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255);

    /* Resolving when READ == DRAW is a clean no-op. */
    gh.bound_read_framebuffer = resolve_fbo;
    gh.bound_framebuffer = resolve_fbo;
    assert(gles_resolve_multisample(NULL) == 0);
    assert(gh.error == GL_NO_ERROR);

    /* 3. glDiscardFramebufferEXT (846), glInvalidateFramebuffer (928), glInvalidateSubFramebuffer (929). */
    int64_t r = -1;
    uint32_t inv[7] = {GL_FRAMEBUFFER_EXT, 2, 0x1000, 0, 0, 16, 16};
    assert(gles_invalidate_fb_call(846, 3, inv, &r) && r == 0 && gh.error == GL_NO_ERROR);
    inv[0] = 0x8CA8; /* GL_READ_FRAMEBUFFER_APPLE */
    assert(gles_invalidate_fb_call(928, 3, inv, &r) && r == 0 && gh.error == GL_NO_ERROR);
    inv[0] = 0x8CA9; /* GL_DRAW_FRAMEBUFFER_APPLE */
    assert(gles_invalidate_fb_call(929, 7, inv, &r) && r == 0 && gh.error == GL_NO_ERROR);

    /* Invalid target / count / subrect dimensions. */
    inv[0] = GL_TEXTURE_2D;
    assert(gles_invalidate_fb_call(928, 3, inv, &r) && gh.error == GL_INVALID_ENUM);
    gh.error = GL_NO_ERROR;

    inv[0] = GL_FRAMEBUFFER_EXT;
    inv[1] = (uint32_t)-1;
    assert(gles_invalidate_fb_call(846, 3, inv, &r) && gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    inv[1] = 1;
    inv[5] = (uint32_t)-1;
    assert(gles_invalidate_fb_call(929, 7, inv, &r) && gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    /* Unrelated slots are not claimed. */
    assert(!gles_invalidate_fb_call(927, 3, inv, &r));
    assert(!gles_invalidate_fb_call(930, 3, inv, &r));

    g_hash_table_destroy(gh.rb_sized);
    g_hash_table_destroy(gh.fbo_drawable);
    puts("fbo multisample and invalidate PASS");
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    return 0;
}
