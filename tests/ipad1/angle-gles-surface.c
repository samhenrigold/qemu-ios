/* The GL bridge built for ANGLE, against real ANGLE Metal contexts: a sampled surface refreshes from guest memory
 * in an ES 2.0 context as in an ES1 one, the bridge's own checks of a draw raise no GL error in either, and a
 * surface bound at GL_TEXTURE_RECTANGLE (2.x and 3.x CoreAnimation's) samples by texel, takes rendering and is
 * charged to itself, a video frame's NV12 surface converts, an RGB PVRTC texture uploads, and so do a PVRTC cube
 * map's six faces.
 * Run by tests/ipad1/angle-slice.sh.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range #include <TargetConditionals.h> | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c range /* ---------------------------------------------------------- GPU memory | /* ---------------------------------------------------------------- context
 * SLICE hw/arm/gles-host.c fn gles_reject
 * SLICE hw/arm/gles-host.c range #define GLES_PRIVATE_NAME | static bool gles_is_drawable(
 * SLICE hw/arm/gles-host.c range static GLESPVRTC *gles_pvrtc_texture( | static int64_t gles_generate_mipmap(
 * SLICE:pvrtcup hw/arm/gles-host.c fn pvrtc_size pvrtc_decode gles_fetch_texels gles_decode_buf gles_report_decode gles_pvrtc_upload
 * SLICE:helpers hw/arm/gles-host.c fn gles_image_bytes gles_read_pixels
 * SLICE:helpers hw/arm/gles-host.c range static bool gles_surface_range( | /* ------------------------------------------------------------ ES 2.0
 * SLICE:draw hw/arm/gles-host.c fn gles_is_drawable gles_host_fbo gles_texcoord_mask gles_check_texcoords
 * SLICE:draw hw/arm/gles-host.c fn gles_check_fb_complete gles_check_draw
 * SLICE:draw hw/arm/gles-host.c range static const GLint gles_compressed_formats[] = { | static bool gles_is_pvrtc(
 * CFLAGS -DGLES_HOST_ANGLE=1 -I$ANGLE/include -L$ANGLE/out/ltm-metal -Wl,-rpath,$ANGLE/out/ltm-metal -lEGL -lGLESv2
 * CFLAGS -I$ROOT/include -I$ROOT/hw/arm -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion
 * PKG glib-2.0
 */
#include "ipod-gles.h"
#include "slice.h"
static uint8_t ram[0x10000];
int gles_guest_rw(CPUState *cpu, vaddr a, void *p, size_t n, bool write)
{
    if (a < 0x10000000 || a + n > 0x10000000 + sizeof(ram)) return -1;
    if (write) memcpy(ram + (a - 0x10000000), p, n);
    else memcpy(p, ram + (a - 0x10000000), n);
    return 0;
}
/* As tests/slice/ipod-gles-surface.c: guest pages map 1:1 onto ram, and a page is dirty while its bytes differ
 * from what was last cleared. */
#define TARGET_PAGE_BITS 12
#define TARGET_PAGE_SIZE (1u << TARGET_PAGE_BITS)
#define TARGET_PAGE_MASK (~(vaddr)(TARGET_PAGE_SIZE - 1))
#define DIRTY_MEMORY_VGA 0
#define WITH_RCU_READ_LOCK_GUARD()
typedef struct { int unused; } MemTxAttrs;
typedef struct { int unused; } MemoryRegion;
typedef struct AddressSpace AddressSpace;
static MemoryRegion fake_ram;
static uint8_t seen[sizeof(ram)];
static hwaddr cpu_get_phys_page_attrs_debug(CPUState *c, vaddr va, MemTxAttrs *attrs)
{ return va < 0x10000000 || va >= 0x10000000 + sizeof(ram) ? (hwaddr)-1 : va; }
static int cpu_asidx_from_attrs(CPUState *c, MemTxAttrs attrs) { return 0; }
typedef int MMUAccessType;
enum { MMU_DATA_LOAD, MMU_DATA_STORE };
#define TLB_INVALID_MASK 1
static void *cpu_env(CPUState *c) { return NULL; }
static int cpu_mmu_index(CPUState *c, bool ifetch) { return 0; }
static int probe_access_flags(void *env, vaddr va, int size, MMUAccessType type, int idx, bool nonfault,
                              void **host, uintptr_t ra) { return 0; }
static AddressSpace *cpu_get_address_space(CPUState *c, int i) { return NULL; }
static MemoryRegion *address_space_translate(AddressSpace *as, hwaddr pa, hwaddr *xlat, hwaddr *len,
                                             bool w, MemTxAttrs attrs)
{ *xlat = pa - 0x10000000; return &fake_ram; }
static bool memory_region_is_ram(MemoryRegion *mr) { return mr == &fake_ram; }
static void memory_region_set_log(MemoryRegion *mr, bool on, unsigned client) {}
static ram_addr_t memory_region_get_ram_addr(MemoryRegion *mr) { return 0; }
static void *qemu_map_ram_ptr(void *block, ram_addr_t at) { return ram + at; }
static bool physical_memory_get_dirty_flag(ram_addr_t at, unsigned client)
{ return memcmp(ram + at, seen + at, TARGET_PAGE_SIZE) != 0; }
#define DIRTY_MEMORY_CODE 1
#define DIRTY_CLIENTS_ALL 0xff
#define DIRTY_CLIENTS_NOCODE 0xfd
/* every page holds translated code, and the bytes it was dropped for are counted */
static size_t code_dropped;
static uint8_t physical_memory_range_includes_clean(ram_addr_t at, ram_addr_t len, uint8_t mask) { return mask & (1 << DIRTY_MEMORY_CODE); }
static void tb_invalidate_phys_range(CPUState *cpu, ram_addr_t start, ram_addr_t last) { code_dropped += last - start + 1; }
static void physical_memory_set_dirty_range(ram_addr_t at, ram_addr_t len, uint8_t mask) { assert(!(mask & (1 << DIRTY_MEMORY_CODE))); }
static void physical_memory_clear_dirty_pages(const ram_addr_t *pages, unsigned n, unsigned client)
{
    for (unsigned i = 0; i < n; i++) {
        memcpy(seen + pages[i], ram + pages[i], TARGET_PAGE_SIZE);
    }
}
#include "helpers.h"
#include "draw.h"
/* The decoder is C++ (tests/slice/ipod-pvrtc-upload.c builds it); uploads here have no data to decode. */
static bool ltm_pvrtc_decode(const uint8_t *s, uint32_t w, uint32_t h, int bpp, bool a, bool p, uint8_t *d) { return false; }
#include "pvrtcup.h"

/* Texel (0, 0) of the texture bound at GL_TEXTURE_2D, through a scratch FBO (ES has no glGetTexImage). */
static void texel(uint8_t out[4])
{
    GLint tex = 0, old = 0;
    GLuint fb;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_OES, &old);
    glGenFramebuffersOES(1, &fb);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, old);
    glDeleteFramebuffersOES(1, &fb);
}

/* A 4x2 'BGRA' surface bound at unit 1, then guest DMA into it: a draw's refresh reloads it. */
static void refresh(bool es2)
{
    GLESAngleContextRef c;
    GLuint tex;
    uint8_t got[4];
    uint32_t a[] = { GL_TEXTURE_2D, 0x10000000, 16, 4, 2, GLES_SURFACE_BGRA32, 0, 0 };

    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, es2, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    gh.surfaces = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    memset(ram, 0, sizeof(ram));
    for (int i = 0; i < 8; i++) memcpy(ram + i * 4, "\x10\x20\x30\xff", 4);
    glActiveTexture(GL_TEXTURE1);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    assert(!gles_bind_surface(NULL, a, 0));
    texel(got);
    assert(!memcmp(got, "\x30\x20\x10\xff", 4));
    if (es2) gh.program = 1;
    else glEnable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    for (int i = 0; i < 8; i++) memcpy(ram + i * 4, "\x40\x50\x60\xff", 4);
    assert(gles_refresh_surfaces(NULL));
    glActiveTexture(GL_TEXTURE1);
    texel(got);
    assert(!memcmp(got, "\x60\x50\x40\xff", 4));
    assert(glGetError() == GL_NO_ERROR && !gles_rejects);
    g_hash_table_destroy(gh.surfaces);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

/* The first draw's checks (offscreen, so all of them), as gles_check_draw runs them after any draw. */
static void check_draw(bool es2)
{
    GLESAngleContextRef c;
    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, es2, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    gh.fbo_drawable = g_hash_table_new(g_direct_hash, g_direct_equal);
    gh.bound_framebuffer = 7;
    if (!es2) glEnable(GL_TEXTURE_2D);
    gles_check_draw("glDrawArrays", GL_TRIANGLES, 3);
    assert(gh.draws_offscreen == 1 && !gles_rejects && glGetError() == GL_NO_ERROR);
    g_hash_table_destroy(gh.fbo_drawable);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

/* A 4x2 surface at the rectangle target, drawn texel for texel by coordinates in texels through a guest texture
 * matrix (a half-texel shift), and the 2D state the draw borrowed put back. */
static void rectangle(void)
{
    GLESAngleContextRef c;
    GLuint dst, fb, src, plain;
    GLint v = 0;
    GLfloat m[16];
    uint8_t got[32];
    uint32_t a[] = { GL_TEXTURE_RECTANGLE_ARB, 0x10000000, 16, 4, 2, GLES_SURFACE_BGRA32, 0, 0 };
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    static const GLfloat texels[] = { -0.5, -0.5, 3.5, -0.5, -0.5, 1.5, 3.5, 1.5 };

    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    gh.surfaces = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    memset(ram, 0, sizeof(ram));
    for (int i = 0; i < 8; i++) {
        uint8_t px[4] = { 30 * i, 255 - 30 * i, 17 * i, 255 };
        memcpy(ram + i * 4, px, 4);
    }
    glGenTextures(1, &dst);
    glBindTexture(GL_TEXTURE_2D, dst);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffersOES(1, &fb);
    glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, dst, 0);
    glViewport(0, 0, 4, 2);
    glGenTextures(1, &plain);
    glBindTexture(GL_TEXTURE_2D, plain);        /* the unit's 2D binding, which the draw leaves alone */
    glGenTextures(1, &src);
    glBindTexture(GL_TEXTURE_RECTANGLE_ARB, src);
    assert(!gles_bind_surface(NULL, a, 0));
    /* charged to the rectangle texture itself (face 7), not to the unit's 2D binding: each rectangle's image counts
     * against GLES_MAX_GPU_BYTES once */
    assert((uintptr_t)g_hash_table_lookup(gh.charged, gles_charge_key(GLES_CHARGE_TEXTURE, src, 7, 0)) == 4 * 2 * 4);
    assert(!g_hash_table_lookup(gh.charged, gles_charge_key(GLES_CHARGE_TEXTURE, plain, 0, 0)));
    glTexParameteri(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGetTexParameteriv(GL_TEXTURE_RECTANGLE_ARB, GL_TEXTURE_WRAP_S, &v);
    assert(v == GL_CLAMP_TO_EDGE);
    glEnable(GL_TEXTURE_RECTANGLE_ARB);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glMatrixMode(GL_TEXTURE);
    glTranslatef(0.5, 0.5, 0);
    glMatrixMode(GL_MODELVIEW);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, quad);
    glTexCoordPointer(2, GL_FLOAT, 0, texels);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(0, 0, 4, 2, GL_RGBA, GL_UNSIGNED_BYTE, got);
    for (int i = 0; i < 8; i++) {
        assert(got[i * 4] == 17 * i && got[i * 4 + 1] == 255 - 30 * i && got[i * 4 + 2] == 30 * i);
    }
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &v);
    assert(v == (GLint)plain && !glIsEnabled(GL_TEXTURE_2D) && glIsEnabled(GL_TEXTURE_RECTANGLE_ARB));
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE_ARB, &v);
    assert(v == (GLint)src);
    glMatrixMode(GL_TEXTURE);
    glGetFloatv(GL_TEXTURE_MATRIX, m);
    assert(m[0] == 1 && m[5] == 1 && m[12] == 0.5f && m[13] == 0.5f);
    /* The guest's DMA into it, at a draw's refresh; the guest may ask for the rectangle's binding and limit. */
    for (int i = 0; i < 8; i++) memcpy(ram + i * 4, "\x40\x50\x60\xff", 4);
    glMatrixMode(GL_MODELVIEW);
    assert(gles_refresh_surfaces(NULL));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(0, 0, 4, 2, GL_RGBA, GL_UNSIGNED_BYTE, got);
    for (int i = 0; i < 8; i++) assert(!memcmp(got + i * 4, "\x60\x50\x40\xff", 4));
    assert(gles_query_count(GL_TEXTURE_BINDING_RECTANGLE_ARB) == 1 && gles_query_count(GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB) == 1);
    /* A detached copy at the rectangle is forgotten when the guest uploads into it. */
    ((GLESSurface *)g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(src)))->detached = true;
    gles_surface_forget(GL_TEXTURE_RECTANGLE_ARB);
    assert(!g_hash_table_size(gh.surfaces));
    /* Rendering into the rectangle texture: CoreAnimation's offscreen layers. */
    glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_RECTANGLE_ARB, src, 0);
    assert(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES);
    assert(glGetError() == GL_NO_ERROR && !gles_rejects);
    g_hash_table_destroy(gh.surfaces);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

/* A video frame: a 2x2 '420v' surface (NV12, video range) converted to BGRA by the bridge, black at Y 16 and white at
 * Y 235 with neutral chroma, in an ES1 context (the iPod touch 2G's movie player). */
static void nv12(void)
{
    GLESAngleContextRef c;
    GLuint tex;
    uint8_t got[4];
    uint32_t a[] = { GL_TEXTURE_2D, 0x10000000, 2, 2, 2, 0x34323076, 0x10000100, 2 };

    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    gh.surfaces = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    memset(ram, 0, sizeof(ram));
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    memset(ram, 16, 4);
    ram[256] = ram[257] = 128;
    assert(!gles_bind_surface(NULL, a, 0));
    texel(got);
    assert(!memcmp(got, "\0\0\0\xff", 4));
    memset(ram, 235, 4);
    assert(!gles_bind_surface(NULL, a, 0));
    texel(got);
    assert(!memcmp(got, "\xff\xff\xff\xff", 4));
    assert(glGetError() == GL_NO_ERROR && !gles_rejects);
    g_hash_table_destroy(gh.surfaces);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

/* An RGB PVRTC texture (decoded to RGBA texels) and its replacement, in an ES1 context: an ES host takes them only
 * into RGBA storage. */
static void pvrtc_rgb(void)
{
    GLESAngleContextRef c;
    GLuint tex;

    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, false, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    assert(!gles_pvrtc_upload(NULL, GL_TEXTURE_2D, 0, PVRTC_RGB_4BPP, 8, 8, 0, 32, 0, false));
    assert(!gles_pvrtc_upload(NULL, GL_TEXTURE_2D, 0, PVRTC_RGB_4BPP, 8, 8, 0, 32, 0, true));
    assert(glGetError() == GL_NO_ERROR && !gh.error && !gles_rejects);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

/* A PVRTC cube map (Epic Citadel's environment map, in an ES 2.0 context; and in an ES1 one): each face uploads and is
 * charged on its own. */
static void pvrtc_cube(bool es2)
{
    GLESAngleContextRef c;
    GLuint tex;
    uint64_t held = gles_held_bytes;

    memset(&gh, 0, sizeof(gh));
    assert(gles_angle_create(NULL, es2, &c) && !CGLSetCurrentContext(c));
    gh.cgl = c;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
    for (unsigned f = 0; f < 6; f++) {
        assert(!gles_pvrtc_upload(NULL, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, PVRTC_RGBA_4BPP, 8, 8, 0, 32, 0, false));
    }
    assert(gles_held_bytes - held == 6 * 8 * 8 * 4);
    assert(glGetError() == GL_NO_ERROR && !gh.error && !gles_rejects);
    gles_charge_free(gh.charged);
    CGLSetCurrentContext(NULL);
    CGLReleaseContext(c);
}

int main(void)
{
    rectangle();
    nv12();
    pvrtc_rgb();
    pvrtc_cube(true);
    pvrtc_cube(false);
    refresh(false);
    refresh(true);
    check_draw(true);           /* first: gles_check_texcoords warns once */
    check_draw(false);
    return 0;
}
