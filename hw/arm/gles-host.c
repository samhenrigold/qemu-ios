/*
 * OpenGL ES 1.1 high-level emulation -- host-side renderer.
 *
 * QC_GLES requests arrive here from the guest's MBXGLEngine replacement and are
 * executed against a real OpenGL context on the host. The MBX is not involved
 * at any point: the stock engine's only use of IOKit is inside
 * GLESCreateSharegroup, and once the engine is ours there is no reason to keep
 * that rendezvous alive.
 *
 * The host context is legacy-profile CGL on macOS and an EAGL ES 1.1 context
 * on iOS (see the include block below, and gles-host-eagl.c). CGL on modern
 * macOS is still a
 * genuine fixed-function GL 2.1 implementation (measured: "2.1 Metal - 91.7",
 * glMatrixMode/glOrtho/glColor4f/glVertexPointer/glDrawArrays all real). ES 1.1
 * is close enough to that subset that most entry points forward one-to-one,
 * which is the whole reason this approach is viable -- there is no shader
 * translation anywhere in this file.
 *
 * Coverage includes fixed-function drawing, textures (including decoded PVRTC
 * and palettes), framebuffer/buffer objects, lighting, material and state
 * queries. Guest memory transfers are bounded by each operation's data shape.
 * Unsupported dispatch slots report their use and return without guessing at
 * hardware behavior; this is not a claim of complete OpenGL ES coverage.
 *
 * Copyright (c) 2026 the qemu-ios contributors.
 */

#include "qemu/osdep.h"
#include "powervr/pvrtc.h"
#include "migration/blocker.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/target_page.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "system/cpus.h"
#ifdef __EMSCRIPTEN__
#include "hw/arm/spike-probe.h"
#endif
#include "exec/tlb-flags.h"
#include "system/address-spaces.h"
#include "system/ram_addr.h"
#include "system/ramblock.h"
#include "system/ramlist.h"
#include "system/physmem.h"
#include "hw/core/sysbus.h"
#include "hw/arm/ipod_touch_2g.h"
#include "hw/arm/guest-services/general.h"
#include "trace.h"
#include "hw/trace-printf.h"

/*
 * TWO HOSTS, ONE RENDERER.
 *
 * Everything below the include block is platform-neutral: it speaks
 * fixed-function GL and reads the finished frame back into guest memory, and
 * that is all it ever needs the host for. The only parts that differ between
 * macOS and iOS are (a) which header spells the API and (b) who creates the
 * context, so those are the only parts that are conditional:
 *
 *   macOS   OpenGL.framework, a legacy CGL context (created here).
 *   iOS     OpenGLES.framework ES 1.1, an EAGLContext (created in
 *           gles-host-eagl.m -- context creation is the one piece that has to
 *           be Objective-C).
 *
 * iOS is the easier of the two targets, not the harder one: the guest API IS
 * the host API there, so the desktop-vs-ES differences run the other way. What
 * has to be bridged is the handful of places where this file was written
 * against desktop GL -- the *EXT framebuffer-object names are *OES in ES, and
 * glOrtho/glFrustum/glClearDepth take doubles on the desktop and floats in ES.
 * Nothing here is a reimplementation; each shim below is a rename.
 */
/* TargetConditionals.h is Apple-only; non-Apple builds are never iOS. */
#ifdef __APPLE__
#include <TargetConditionals.h>
#else
#define TARGET_OS_IPHONE 0
#endif

/* A texture's level as a hash table's key. Four bits up, a name from GLES_PRIVATE_NAME (bit 30) on would lose that bit and
 * be a guest's: its deletion took the guest's texture out of the next saved state. Those go to the end of 32 bits. */
static gpointer gles_level_key(uint32_t name, unsigned level)
{
    uint32_t key = name >> 30 ? (name & 0x3fffffff) + 0x0f000000 : name;
    return GUINT_TO_POINTER(key << 4 | level);
}

#if TARGET_OS_IPHONE || defined(GLES_HOST_ANGLE)
#define GLES_HOST_EAGL 1
#endif

#ifdef GLES_HOST_EAGL

#ifdef GLES_HOST_ANGLE
#define GL_GLES_PROTOTYPES 1
#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>
/* The ES 2.0 slots run in a guest ES 2.0 context's own ANGLE context, and shared
 * wire validation also names ES3 and desktop pixel enums. */
#include <GLES3/gl3.h>
#define GL_UNSIGNED_SHORT_4_4_4_4_REV 0x8365
#define GL_UNSIGNED_SHORT_1_5_5_5_REV 0x8366
#define GL_UNSIGNED_INT_8_8_8_8 0x8035
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#define glBlitFramebufferEXT          glBlitFramebuffer
#define GL_READ_FRAMEBUFFER_EXT       GL_READ_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER_EXT       GL_DRAW_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER_BINDING_EXT GL_READ_FRAMEBUFFER_BINDING
#define GL_DRAW_FRAMEBUFFER_BINDING_EXT GL_DRAW_FRAMEBUFFER_BINDING
#define GL_RGBA16F_ARB                GL_RGBA16F
#define GL_RGBA16                     0x805B  /* GL_RGBA16_EXT (EXT_texture_norm16) */
#define GL_HALF_FLOAT_ARB             GL_HALF_FLOAT
#include "gles-host-angle.c.inc"
#else
#include <OpenGLES/ES1/gl.h>
#include <OpenGLES/ES1/glext.h>
#endif

/* Framebuffer objects are core in ES 1.1's OES form. Same tokens, same
 * arguments, different suffix. */
#define glIsFramebufferEXT           glIsFramebufferOES
#define glIsRenderbufferEXT          glIsRenderbufferOES
#define glGenerateMipmapEXT          glGenerateMipmapOES
#define glGenFramebuffersEXT          glGenFramebuffersOES
#define glBindFramebufferEXT          glBindFramebufferOES
#define glFramebufferTexture2DEXT     glFramebufferTexture2DOES
#define glGenRenderbuffersEXT         glGenRenderbuffersOES
#define glBindRenderbufferEXT         glBindRenderbufferOES
#define glRenderbufferStorageEXT      glRenderbufferStorageOES
#define glFramebufferRenderbufferEXT  glFramebufferRenderbufferOES
#define glCheckFramebufferStatusEXT   glCheckFramebufferStatusOES
#define glDeleteFramebuffersEXT       glDeleteFramebuffersOES
#define glDeleteRenderbuffersEXT      glDeleteRenderbuffersOES
#define glGetRenderbufferParameterivEXT glGetRenderbufferParameterivOES
#define glGetFramebufferAttachmentParameterivEXT glGetFramebufferAttachmentParameterivOES
#ifndef GL_RGB8
#define GL_RGB8                       GL_RGB8_OES
#endif
#ifndef GL_RGBA8
#define GL_RGBA8                      GL_RGBA8_OES
#endif
#define GL_FRAMEBUFFER_EXT            GL_FRAMEBUFFER_OES
#define GL_FRAMEBUFFER_BINDING_EXT GL_FRAMEBUFFER_BINDING_OES
#define GL_RENDERBUFFER_BINDING_EXT GL_RENDERBUFFER_BINDING_OES
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES
#define GL_RENDERBUFFER_EXT           GL_RENDERBUFFER_OES
#define GL_RENDERBUFFER_WIDTH_EXT     GL_RENDERBUFFER_WIDTH_OES
#define GL_RENDERBUFFER_HEIGHT_EXT    GL_RENDERBUFFER_HEIGHT_OES
#define GL_RENDERBUFFER_INTERNAL_FORMAT_EXT GL_RENDERBUFFER_INTERNAL_FORMAT_OES
#define GL_COLOR_ATTACHMENT0_EXT      GL_COLOR_ATTACHMENT0_OES
#define GL_DEPTH_ATTACHMENT_EXT       GL_DEPTH_ATTACHMENT_OES
#define GL_FRAMEBUFFER_COMPLETE_EXT   GL_FRAMEBUFFER_COMPLETE_OES
#ifndef GL_DEPTH_COMPONENT16
#define GL_DEPTH_COMPONENT16          GL_DEPTH_COMPONENT16_OES
#endif
#define GL_DEPTH24_STENCIL8_EXT       GL_DEPTH24_STENCIL8_OES
#define GL_STENCIL_ATTACHMENT_EXT     GL_STENCIL_ATTACHMENT_OES

/* ES has no double-precision entry points; the guest only ever had floats. */
#define glOrtho(l, r, b, t, n, f)     glOrthof(l, r, b, t, n, f)
#define glFrustum(l, r, b, t, n, f)   glFrustumf(l, r, b, t, n, f)
#define glDepthRange(n, f)            glDepthRangef(n, f)
#define glClearDepth(d)               glClearDepthf(d)

/*
 * Enums that exist only as values on ES: the guest can name a client-array
 * type this host cannot serve, and gles_pointer_ok has to be able to recognize
 * it in order to reject it. Defining them is not claiming support.
 */
#ifndef GL_INT
#define GL_INT                        0x1404
#endif
#ifndef GL_UNSIGNED_INT
#define GL_UNSIGNED_INT               0x1405
#endif
#ifndef GL_DOUBLE
#define GL_DOUBLE                     0x140A
#endif

/*
 * Readback format for a BGRA destination.
 *
 * The desktop asks for GL_BGRA + UNSIGNED_INT_8_8_8_8_REV, which lands as
 * B,G,R,A bytes on a little-endian host. ES has no packed-int pixel types, but
 * GL_EXT_read_format_bgra (present on every iOS GL stack, verified on the
 * runtime) gives the same byte order from GL_BGRA + GL_UNSIGNED_BYTE. Measured
 * against a red triangle: RGBA reads ff0000ff, BGRA reads 0000ffff.
 */
#define GLES_BGRA_READ_TYPE           GL_UNSIGNED_BYTE

/* GL_BGRA is GL_BGRA_EXT in ES's headers -- same token, and the extension that
 * defines it (GL_APPLE_texture_format_BGRA8888) is present on every iOS GL
 * stack. It is what an IOSurface color attachment is described with. */
#ifndef GL_BGRA
#define GL_BGRA                       GL_BGRA_EXT
#endif

/* Context management and the IOSurface render target live in
 * gles-host-eagl.c; both need Objective-C. */
bool gles_eagl_context_create(void);
void gles_eagl_make_current(void);
bool gles_eagl_iosurface_bind(uint32_t width, uint32_t height,
                              unsigned long target,
                              unsigned long internal_format,
                              unsigned long format, unsigned long type);
void *gles_eagl_iosurface_lock(size_t *stride);
void gles_eagl_iosurface_unlock(void);

#else /* macOS: legacy CGL */

#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#define GLES_BGRA_READ_TYPE           GL_UNSIGNED_INT_8_8_8_8_REV

#endif

/* Whether the current host context has ES 1.1's fixed-function state. CGL's legacy context has both
 * pipelines in one; an ANGLE context has one or the other (gles-host-angle.c.inc), and the ES1
 * queries and switches the bridge's own checks use are errors in a programmable one. */
#ifndef gles_fixed_host
#define gles_fixed_host() true
#endif

/* The physical LCD remains portrait. Individual CA drawables can be landscape
 * or smaller layers; their storage is tracked separately per graphics context.
 * GLES_FB_MAX is the largest GPU's MAX_RENDERBUFFER_SIZE (the SGX 543MP3's,
 * contrib/it-gles/gles_gpus.h); the guest front end holds each drawable to its
 * own GPU's, 2048 on the SGX 535 and 1024 on the MBX. */
#define GLES_FB_MAX    4096
static unsigned gles_fb_w = 320, gles_fb_h = 480;   /* the iPod panel: lcd->pw/ph at init */
#define GLES_FB_WIDTH  gles_fb_w
#define GLES_FB_HEIGHT gles_fb_h

/* Ceilings on guest-supplied sizes. The guest is the thing being emulated, so
 * a corrupt or hostile value must not be able to drive a multi-GB g_malloc
 * (which aborts QEMU on failure). A 4Kx4K RGBA texture and 64K object names are
 * both far above anything this device does. */
#define GLES_MAX_TEX_BYTES ((size_t)4096 * 4096 * 4)
#define GLES_MAX_NAMES     65536u
/* Every grow-and-keep scratch buffer (client arrays, indices, texels) and the
 * native contexts and share groups a guest may hold: a guest can only make the
 * host allocate this much. */
#define GLES_MAX_SCRATCH      GLES_MAX_TEX_BYTES
#define GLES_MAX_CONTEXTS     256u
/* What the GL objects of every context may hold together, as the host stores
 * them: texture levels (PVRTC and palettes decoded to RGBA), renderbuffers,
 * each context's drawable and its readback, and buffer objects' bytes. The
 * GPUs of the devices emulated drew on the device's RAM, 128 MB (the iPhone and
 * the iPod touch 1G and 2G) to 512 MB (the iPhone 4), and an app had a fraction
 * of it; past this an allocation fails with GL_OUT_OF_MEMORY, as their drivers'
 * did. Decoded PVRTC is 8-16x its size on the device, so the cap is the largest
 * RAM rather than a device's texture budget. */
#define GLES_MAX_GPU_BYTES    ((uint64_t)512 << 20)

/* [off, off + len) lies inside a `size`-byte buffer. Every buffer-object, index
 * and client-array range check goes through here, so none of them can wrap. */
static inline bool gles_range_ok(uint64_t off, uint64_t len, uint64_t size)
{
    return off <= size && len <= size - off;
}

/*
 * The bytes elements [first, first + count) of an array at `ptr` occupy, as
 * [*off, *off + *len): the last element takes esz bytes, not a full stride.
 * False (and nothing to read) when that range does not lie in [0, limit).
 * count > 0.
 */
static inline bool gles_array_range(uint64_t ptr, uint64_t stride, uint64_t esz,
                                    uint64_t first, uint64_t count, uint64_t limit,
                                    uint64_t *off, uint64_t *len)
{
    uint64_t skip, tail;

    return !__builtin_mul_overflow(stride, first, &skip) &&
           !__builtin_add_overflow(ptr, skip, off) &&
           !__builtin_mul_overflow(stride, count - 1, &tail) &&
           !__builtin_add_overflow(tail, esz, len) &&
           gles_range_ok(*off, *len, limit);
}

/*
 * Texture units modeled. ES 1.1 requires at least 2 and the MBX has exactly 2;
 * 8 costs four pointers apiece and means a guest that asks for more than the
 * hardware had still gets coherent state rather than a silently dropped array.
 */
#define GLES_MAX_TEXUNITS  8u
#define GLES_MAX_ATTRIBS   16u     /* ES 2.0 generic vertex attributes */

/* Bit positions in the bound-array mask: the three non-texture arrays take
 * 0..2, then one bit per texture unit. */
#define GLES_TEXCOORD_BIT  3u
/* Set when the draw is skinned (gles_skin): the host's modelview was pushed. */
#define GLES_SKIN_BIT      (GLES_TEXCOORD_BIT + GLES_MAX_TEXUNITS)

/*
 * OES_matrix_palette, which the bridge implements itself: the Mac's GL has no ARB_matrix_palette, and ANGLE's ES1
 * none either. The limits are the SGX's, 11 palette matrices and 4 vertex units (3.2.2 GLEngine _gleGetState's
 * constant at 0xb0ea, IMGSGX535GLDriver glrSetConfigData's cfg+0x6C; Apple's "OpenGL ES Hardware Platform Guide
 * for iOS", table 1-3, agrees); the guest library lowers them to the MBX's 9 and 3 (fe_limit).
 */
#define GLES_MAX_PALETTE      11u
#define GLES_MAX_VERTEX_UNITS 4u
#ifndef GL_MATRIX_PALETTE_OES
#define GL_MAX_VERTEX_UNITS_OES                   0x86A4
#define GL_WEIGHT_ARRAY_TYPE_OES                  0x86A9
#define GL_WEIGHT_ARRAY_STRIDE_OES                0x86AA
#define GL_WEIGHT_ARRAY_SIZE_OES                  0x86AB
#define GL_WEIGHT_ARRAY_POINTER_OES               0x86AC
#define GL_WEIGHT_ARRAY_OES                       0x86AD
#define GL_MATRIX_PALETTE_OES                     0x8840
#define GL_MAX_PALETTE_MATRICES_OES               0x8842
#define GL_CURRENT_PALETTE_MATRIX_OES             0x8843
#define GL_MATRIX_INDEX_ARRAY_OES                 0x8844
#define GL_MATRIX_INDEX_ARRAY_SIZE_OES            0x8846
#define GL_MATRIX_INDEX_ARRAY_TYPE_OES            0x8847
#define GL_MATRIX_INDEX_ARRAY_STRIDE_OES          0x8848
#define GL_MATRIX_INDEX_ARRAY_POINTER_OES         0x8849
#define GL_WEIGHT_ARRAY_BUFFER_BINDING_OES        0x889E
#define GL_MATRIX_INDEX_ARRAY_BUFFER_BINDING_OES  0x8B9E
#endif

#ifndef GL_POINT_SIZE_ARRAY_OES
#define GL_POINT_SIZE_ARRAY_OES       0x8B9C
#endif
#ifndef GL_TEXTURE_CROP_RECT_OES
#define GL_TEXTURE_CROP_RECT_OES      0x8B9D
#endif
#ifndef GL_TEXTURE_BINDING_CUBE_MAP
#define GL_TEXTURE_BINDING_CUBE_MAP   0x8514
#endif
static float gles_f(uint32_t bits);
static float gles_x(uint32_t value);
static bool gles_refuse(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void gles_debug_mark(void);
static void gles_debug_texture(GLenum target);
static void gles_draw_diagnostic(void);

/* Bytes held by every buffer object of every context, and by every texture
 * level, renderbuffer and drawable (gles_charge), against GLES_MAX_GPU_BYTES. */
static size_t gles_buffer_bytes;
static uint64_t gles_held_bytes;

/* Whether an object going from `old` to `new` bytes stays within GLES_MAX_GPU_BYTES. */
static inline bool gles_budget_ok(uint64_t old, uint64_t new)
{
    return new <= old || gles_buffer_bytes + gles_held_bytes + (new - old) <= GLES_MAX_GPU_BYTES;
}

/*
 * Grow-and-keep scratch of at least n bytes in *buf, or NULL past
 * GLES_MAX_SCRATCH: a guest size never decides a host allocation unchecked.
 */
static void *gles_scratch(void *buf, size_t *size, size_t n, const char *who)
{
    void **p = buf;

    if (n > GLES_MAX_SCRATCH) {
        if (gles_refuse("cap:%s", who)) {
            fprintf(stderr, "[gles] %s: %zu bytes of scratch exceeds the cap; dropped\n", who, n);
        }
        return NULL;
    }
    if (n > *size) {
        *p = g_realloc(*p, n);
        *size = n;
    }
    return *p;
}

/* Host unpack state for pixels the bridge built itself, tightly packed. */
static inline void gles_unpack_tight(void)
{
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}


/* Guest vertex/texcoord array state. The guest hands us a pointer into its own
 * address space; nothing is read from it until a draw call, exactly as GL
 * specifies, so the guest is free to refill the buffer between calls. */
/*
 * A buffer object's bytes, held here rather than on the host GL.
 *
 * The host never sees a VBO: the draw path already has to marshal client arrays
 * out of guest memory into scratch and hand GL a host pointer, and a buffer's
 * contents are just that same scratch with a longer lifetime. Keeping them here
 * means the two sources meet at one place (gles_bind_array) instead of forking
 * the whole draw path.
 */
typedef struct {
    uint8_t *data;
    size_t size;
    uint32_t name;
    unsigned refs;
    uint32_t usage;
    /* An open glMapBuffer: the guest memory the shim gave it, its length and access. Zero map_va: unmapped. */
    uint32_t map_va, map_size, map_access, map_offset;
    bool map_range;
} GLESBuffer;

typedef struct {
    uint32_t enabled;
    uint32_t size;      /* components per element */
    uint32_t type;      /* GL_FLOAT etc, in ES enum values (same as desktop) */
    uint32_t stride;
    /*
     * Guest VA, OR a byte offset into `vbo` when one is set. GL decides which
     * at the moment gl*Pointer is called -- the binding in force then is
     * captured with the pointer -- so the resolution happens there and not at
     * draw time, and the draw path pays a null check rather than a lookup.
     */
    uint32_t ptr;
    GLESBuffer *vbo;

    /* Scratch for pulling this array across. Grown as needed, never shrunk.
     * Per-array rather than shared, because a single draw needs several of
     * them live at once -- position, color and normal all point into their
     * own copy while glDrawArrays runs. */
    uint8_t *buf;
    size_t buf_size;
    /* Second scratch, used only to widen GL_FIXED to float. */
    float *fbuf;
    size_t fbuf_size;

    /* Which client-state enum turns this array on, e.g. GL_VERTEX_ARRAY. */
    GLenum client_state;
} GLESArray;

/* OES vertex arrays are context-local containers. Buffer storage remains in
 * the share group; these references keep captured storage alive after delete. */
typedef struct {
    GLESArray attr[GLES_MAX_ATTRIBS];
    bool normalized[GLES_MAX_ATTRIBS];
    GLESBuffer *element;
    bool realized;
} GLESVertexArray;

typedef struct {
    uint32_t base, stride, width, height, format, uv, uvstride;
    GLenum target;
    bool window;    /* GLES_SURFACE_WINDOW_ORDER: memory row 0 is the texture's last row */
    /* Rendered into by the host since the guest's copy was last written: the
     * host texture is the newer one, and the guest memory is written at the
     * frame's flush, not while the frame is half drawn (gles_sync_surface). */
    bool dirty;
    /* (A snapshot keeps the fields above: GLES_SURFACE_SNAP_BYTES.) The page
     * generation (gles_surface_changed) the texture was last uploaded at, and
     * the surface's pages as RAM offsets from base's page on, found at the
     * guest's bind: the memory the GPU samples. npages 0: not tracked (NV12,
     * or not RAM), so re-read at every draw. */
    uint64_t gen;
    unsigned npages;
    bool detached;      /* detached from its texture, which still holds its pixels (gles_surface_forget) */
#ifdef GLES_HOST_WEBGL
    bool drawn;         /* rendered into since it was last flushed */
    bool kept;          /* flushed, but shown from the GPU; its memory is behind while also dirty (gles_scanout_keep) */
#endif
    ram_addr_t pages[];
} GLESSurface;
#define GLES_SURFACE_SNAP_BYTES 36
QEMU_BUILD_BUG_ON(offsetof(GLESSurface, dirty) >= GLES_SURFACE_SNAP_BYTES ||
                  offsetof(GLESSurface, gen) < GLES_SURFACE_SNAP_BYTES);

typedef struct {
    uint32_t width, height, format;
} GLESPVRTCLevel;

/* A PVRTC level as the guest sent it, in `packed` by gles_level_key: what a saved state keeps of it, an eighth or a
 * sixteenth of its pixels, and what is decoded again where the host's GL has to have those. */
typedef struct {
    uint32_t width, height, format, size;
    uint8_t data[];
} GLESPacked;

typedef struct {
    /* 4096 (our texture cap) down to 1. */
    GLESPVRTCLevel levels[13];
    unsigned immutable_levels;
} GLESPVRTC;

typedef struct {
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    CGLContextObj root;
#endif
    unsigned refs;
    GHashTable *buffers, *surfaces, *rb_sized, *pvrtc, *packed;
    GHashTable *charged;        /* gles_charge_key -> bytes, the group's named objects */
    uint32_t next_buffer_name;
    GHashTable *glsl;           /* guest shader/program id -> host id */
    uint32_t glsl_next;
    GHashTable *uloc;           /* guest program id -> uniform location map */
    GHashTable *fetch_programs; /* host program id -> translated fetch metadata */
} GLESGroup;

typedef struct {
    GLuint host;
    GLenum target;
    bool begun, ended, restored;
    GLuint saved, partial;
} GLESQuery;

typedef struct {
    GLESGroup *group;
    GHashTable *surfaces, *pvrtc, *packed;
    /* gles_charge_key -> bytes: named objects (the group's table, when there is
     * one), and this context's own texture 0 and drawable. */
    GHashTable *charged, *own_charged;
    GLESPVRTC default_pvrtc;
    bool inited;
    bool failed;
    /* 0: older guest did not supply its API; 1/2: explicit GLES version. */
    uint32_t api_version;
    GHashTable *queries; /* context-local guest query names -> GLESQuery */
    uint32_t next_query, active_query;
    GLESQuery *deleted_query; /* an active query outlives deletion of its name */
    uint32_t clip_enabled; /* APPLE shader clip planes, independent of ES1 fixed planes */
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    CGLContextObj cgl;
#endif
    GLuint drawable_renderbuffer, resolve_fbo; /* shared CA color RBO and local resolve FBO */
    GLuint fbo, tex, depth, sync_fbo;   /* sync_fbo: gles_surface_writeback's scratch */
    GLuint copy_fbo;                    /* gles_surface_copy's draw side */
    GLuint feedback_tex;              /* pre-draw color for SGX feedback blends */
    GLuint fetch_barrier_fbo;         /* scratch source for barrier-path resolve */
    GLuint fetch_position_buffer;     /* private transform-feedback scratch */
    size_t fetch_position_bytes;
    uint32_t drawable_width, drawable_height;
    /* The drawable's color has no alpha: the layer asked for kEAGLColorFormatRGB565 (or its EGL config is 5,6,5,0),
     * so GL_DST_ALPHA reads 1.0 and a read gives alpha 255, as on the device. Not saved: a restored drawable texture
     * comes back RGBA, and a later bind of the layer gives it its format again. */
    bool drawable_rgb;
    /* Set once the guest shim reports its CA layer size. Shims that predate
     * GLES_OP_DRAWABLE_STORAGE keep the legacy panel-sized crop. */
    bool drawable_announced;
    unsigned diagnostic_draw_count; /* opt-in draw capture, independently bounded per context */
    unsigned diagnostic_call_count;

    /*
     * True when the color attachment is an IOSurface and the present can read
     * the frame straight out of it. False means the readback path below, which
     * is both the macOS behavior and the iOS fallback.
     */
    bool iosurface;

    GLESArray vertex;
    /*
     * ONE TEXCOORD ARRAY PER TEXTURE UNIT. There used to be a single one, which
     * silently modeled a single-texturing GL: an app that set unit 0's coords,
     * switched to unit 1 and set those overwrote the only slot, so at draw time
     * unit 0 had no array bound at all and every fragment sampled the same
     * texel. That renders as flat untextured color with the lighting and
     * geometry still perfectly correct -- which is what Temple Run looked like,
     * and it is not a subtle-looking bug, so it hid as "textures are broken".
     *
     * Multitexturing is how this era did lightmaps, detail maps and decals, so
     * this is a whole family of titles rather than one.
     */
    GLESArray texcoord[GLES_MAX_TEXUNITS];
    unsigned client_active_unit;    /* glClientActiveTexture, as an index */
    GLESArray color;
    GLESArray normal;
    /* GL_POINT_SIZE_ARRAY_OES: per-point sizes for point sprites. Desktop GL
     * has no such array, so the draw path emulates it (see GLES_SLOT_DRAW_ARRAYS). */
    GLESArray pointsize;
    /* OES_matrix_palette (GLES_MAX_PALETTE): its two arrays, its enable, whether it is the matrix mode (the host
     * keeps the mode before it), the current palette matrix and the palette. A draw with it enabled is skinned
     * here (gles_skin), into `skin`. */
    GLESArray weight, matrix_index;
    bool palette_on, palette_mode;
    uint32_t palette_current;
    float palette[GLES_MAX_PALETTE][16];
    float *skin;
    size_t skin_size;

    /* Scratch for glDrawElements' index list. */
    uint8_t *ibuf;
    size_t ibuf_size;

    /* Grow-never-shrink staging buffer for texture uploads. A streaming
     * glTexSubImage2D runs per frame, so malloc/free'ing it each call (as the
     * texture slots used to) allocates megabyte buffers 60x/s for no reason. */
    uint8_t *txbuf;
    size_t txbuf_size;
    uint8_t *zerobuf;           /* cleared storage for contentless textures */
    size_t zerobuf_size;

    /* Where a compressed upload is expanded to RGBA8 before it goes to the
     * host. Same grow-and-keep idiom, and separate from txbuf because the
     * decode reads one while writing the other. */
    uint8_t *decbuf;
    size_t decbuf_size;

    /* Buffer objects: name -> GLESBuffer. Created lazily; a title that uses no
     * VBOs never allocates it. The two bindings are resolved pointers rather
     * than names, because that is what the draw path wants. */
    GHashTable *buffers;
    uint32_t next_buffer_name;
    GLESBuffer *array_buffer;
    /* GL_TEXTURE_CROP_RECT_OES per texture name (int[4]), for glDrawTex*OES. */
    GHashTable *crop;
    GLESBuffer *element_buffer;

    uint8_t *readback;  /* drawable_width * drawable_height * 4 */
    size_t readback_size;

    /*
     * Framebuffer objects, wired to real host FBOs -- with ONE exception.
     *
     * Exactly one of the guest's framebuffers is the drawable: CoreAnimation
     * owns its color renderbuffer and we present out of gh.fbo, so that one
     * has to keep resolving to gh.fbo. Every OTHER framebuffer the guest
     * creates is a genuine offscreen target and gets a genuine host FBO.
     *
     * Telling them apart needs no guesswork. EAGL gives the drawable its
     * storage through -renderbufferStorage:fromDrawable:, which is not a GL
     * call at all, so the drawable renderbuffer is precisely the one the guest
     * never passes to glRenderbufferStorage. rb_sized records the ones it
     * does; a color attachment missing from that set marks its framebuffer
     * as the drawable, in fbo_drawable.
     */
    GHashTable *rb_sized;       /* renderbuffer name -> given explicit storage */
    GHashTable *fbo_drawable;   /* framebuffer name -> guest drawable renderbuffer */
    uint32_t bound_renderbuffer;
    uint32_t bound_framebuffer;
    uint32_t bound_read_framebuffer;
    /* Set whenever the render target or its attachments change; the draw path
     * revalidates completeness only when it is set, which is what makes the
     * check cheap enough to leave on permanently. */
    bool fb_dirty;

    uint64_t draws;
    /* Draws split by WHERE they landed. "The screen is blank but the app is
     * drawing" has two completely different causes -- geometry going to an
     * offscreen target that is never sampled back, or no geometry at all --
     * and the frame counter alone cannot tell them apart. */
    uint64_t draws_drawable, draws_offscreen;
    bool depth_cleared_this_frame;
    /* Visibility state captured at the FIRST draw of the frame, not at present.
     * Sampling at present catches whatever was drawn last -- typically a 2D
     * overlay with its own ortho -- and hides the state of the scene draws.
     * This exact mistake is on record from Super Monkey Ball. */
    bool vis_captured;
    float vis_proj[16], vis_mv[16];
    GLint vis_depth, vis_func, vis_blend, vis_src, vis_dst;
    GLint vis_tex2d, vis_cull, vis_units;
    uint32_t vis_fb;
    /* The surface the guest last asked us to present into. CoreAnimation hands
     * out a different one per layer, so a change here is the app switching
     * which CAEAGLLayer is on screen. */
    uint32_t last_surface_base, last_surface_w, last_surface_h, last_surface_fmt;
    unsigned surface_changes;
    /* Draws made into the currently bound offscreen target, so its result can
     * be sampled when the guest binds away from it. */
    unsigned offscreen_draws_here;
    uint64_t last_report_drawable, last_report_offscreen;
    uint64_t presents;

    /* Split by call, and reported per burst of frames. "The scene is empty"
     * has two very different causes -- the app issued no geometry, or it
     * issued plenty and none of it landed on screen -- and a single number
     * cannot tell them apart. */
    uint64_t draw_arrays;
    uint64_t draw_elements;
    uint64_t last_report_present;
    uint64_t last_report_arrays;
    uint64_t last_report_elements;

    /* When nonzero, log every draw for one frame. See gles_trace_draw. */
    int trace_draws;

    /*
     * Where the frame time goes, behind IT_GLES_PROF. Sampling the clock is
     * itself measurable at this call rate -- tens of thousands of requests a
     * second -- so it is off unless asked for, and the totals are reported
     * alongside the frame rate they explain.
     *
     *   t_call    everything between entering and leaving gles_host_call
     *   t_fetch   pulling guest memory across (vertex/color/normal arrays,
     *             index lists)
     *   t_err     glGetError, which is the one call in the draw path that
     *             cannot be pipelined -- it drains the driver's queue
     *   t_present waiting for the GPU and writing the frame into guest memory
     */
    uint64_t calls;
    uint64_t t_call, t_fetch, t_err, t_present;
    uint64_t last_report_calls;
    uint64_t last_report_t_call, last_report_t_fetch;
    uint64_t last_report_t_err, last_report_t_present;

    /*
     * Frame-to-frame interval over the reporting burst. A mean of 60 fps is
     * exactly what a stutter looks like when it is averaged: sixty frames
     * containing one 300 ms stall and fifty-nine 3 ms frames still average out
     * near 60. "Starts and stops" is a claim about the tail, so the tail is
     * what gets recorded -- the worst interval and how many were over 33 ms
     * (two panel refreshes) and 100 ms (visible as a hitch).
     */
    uint64_t last_present_ns;
    uint64_t frame_gap_max;
    uint32_t frames_over_33ms;
    uint32_t frames_over_100ms;

    /*
     * What this frame actually drew, by primitive, reset at every present.
     *
     * This exists because a run of draws got attributed to the wrong screen
     * twice: once by reading the tail of a back-to-front sorted list and
     * describing the whole frame from it, and once by using the fog COLOR as
     * a proxy for which scene was on screen. Both were guesses about scene
     * identity dressed as measurements, and both survived review because the
     * numbers they produced looked plausible.
     *
     * A frame's primitive mix is not a proxy for the scene -- it IS the frame.
     * Printing it whenever the mix CHANGES marks every transition
     * structurally, at one line per transition rather than one per frame, and
     * leaves nothing for the next reader to infer.
     */
    uint32_t f_tris, f_linestrips, f_tristrips, f_other;
    uint32_t last_sig;

    /*
     * Set when a per-draw trace burst is armed, cleared when the frame it
     * covers has been presented and written out. Without this the draw list
     * and the picture come from different instants, which is exactly the gap
     * that let "the obstacles are submitted but never drawn" go unverified
     * through three sessions: a handful of stills from one moment were
     * compared against a draw list from another.
     */
    bool dump_pending;

    /*
     * GL_UNPACK_ALIGNMENT as the guest last set it. Zero means "never set",
     * which is treated as ES 1.1's default of 4 -- not 1. Getting that default
     * backwards is silent: it only shows up as sheared rows on the non-4-byte
     * formats, and only at widths that are not already aligned.
     */
    uint32_t unpack_alignment;
    uint32_t unpack_row_bytes;      /* GL_UNPACK_ROW_BYTES_APPLE, 0 = packed */
    uint32_t pack_alignment;
    GLenum error;

    /* ES 2.0 (iPad GLI shim): generic attribute arrays, fetched from the
     * guest at draw time like the ES1 client arrays, and the program in use.
     * A nonzero program is what sends a draw down the ES 2.0 path. */
    GLESArray attr[GLES_MAX_ATTRIBS];
    bool attr_normalized[GLES_MAX_ATTRIBS];
    GLfloat attr_value[GLES_MAX_ATTRIBS][4];
    bool attr_value_set[GLES_MAX_ATTRIBS];
    GHashTable *vaos;
    uint32_t vao_binding, next_vao_name;
    GLuint program;             /* guest id; nonzero = ES 2.0 draws */
    GLint fetch_sampler;        /* the program's framebuffer fetch (gles_es2_fetch_glsl); -1 for none */
    GLint fetch_size;
    GLuint fetch_tex;
    GLint fetch_tex_size[2];
    GHashTable *glsl;           /* shader/program names, without a group */
    uint32_t glsl_next;
    GHashTable *uloc;
    GHashTable *fetch_programs;
} GLESHost;

/* A boot on ANGLE (gl-renderer=angle, gles_host_class_init): this file's entry points forward to its
 * second build, gles-host-angle.c, whose GL is ANGLE's. */
#if defined(GLES_HOST_WITH_ANGLE) && !defined(GLES_HOST_ANGLE)
static bool gles_on_angle;
int64_t gles_angle_host_call(CPUState *cpu, uint32_t slot, uint32_t ctx, uint32_t argc, const uint32_t *args);
void gles_angle_host_leave(void);
void gles_angle_host_stats(uint64_t *draws, uint64_t *presents);
void gles_angle_host_set_allowed(bool allowed);
void gles_angle_host_reset(void);
int gles_angle_host_context_count(void);
bool gles_angle_host_refuse(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
char *gles_angle_host_rejects(void);
char *gles_angle_host_refusals(uint64_t *serial);
void gles_angle_host_set_debug(bool on);
bool gles_angle_host_debug(void);
uint64_t gles_angle_host_ram_gen(uint64_t addr, uint64_t len);
bool gles_angle_host_available(void);
GByteArray *gles_angle_snapshot_save(void);
bool gles_angle_snapshot_load(const uint8_t *p, size_t n);
#define GLES_ON_ANGLE(call) do { if (gles_on_angle) return call; } while (0)
#define GLES_ON_ANGLE_VOID(call) do { if (gles_on_angle) { call; return; } } while (0)
#else
#define GLES_ON_ANGLE(call) do { } while (0)
#define GLES_ON_ANGLE_VOID(call) do { } while (0)
#endif

/* Old guest engines retain their legacy context. New engines pass opaque
 * host handles, so every GC gets independent native GL and client-array state. */
static int gles_live_contexts;
static Error *gles_save_blocker;

static bool gles_begin_context(void)
{
#if defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
    /* The CGL and ANGLE backends save live GL state (gles-host-snapshot.c.inc);
     * the iOS-host EAGL backend cannot yet. */
    if (!qatomic_read(&gles_live_contexts)) {
        error_setg(&gles_save_blocker,
                   "Live OpenGL ES state cannot be saved (including accelerated system UI)");
        Error *error = NULL;
        if (migrate_add_blocker_internal(&gles_save_blocker, &error)) {
            error_free(error);
            return false;
        }
    }
#endif
    qatomic_inc(&gles_live_contexts);
    return true;
}

static void gles_end_context(void)
{
    qatomic_dec(&gles_live_contexts);
    if (!qatomic_read(&gles_live_contexts)) migrate_del_blocker(&gles_save_blocker);
}

int gles_host_context_count(void)
{
    GLES_ON_ANGLE(gles_angle_host_context_count());
    return qatomic_read(&gles_live_contexts);
}

static GLESHost gh_legacy;
static GLESHost *gh_current = &gh_legacy;
/* The A6's renderer features (s5l8950.c, gles_host_set_a6): framebuffer fetch reported to the shim, CoreAnimation
 * layers in native shared renderbuffers. Off, every other board renders as it was qualified. One flag for both
 * builds of this file: the ANGLE one (gles-host-angle.c) reads the CGL one's. */
#if !defined(GLES_HOST_ANGLE) || defined(GLES_HOST_ANGLE_ONLY)
bool gles_host_a6;

void gles_host_set_a6(bool on)
{
    gles_host_a6 = on;
}
#else
extern bool gles_host_a6;
#endif
#define gles_a6 gles_host_a6
#define gh (*gh_current)


/* ---------------------------------------------------------- GPU memory ----
 *
 * Each image the host stores for the guest (a texture level of one face, a
 * renderbuffer's storage, a context's drawable) is charged in a table, so that
 * replacing it charges the difference and deleting it gives its bytes back.
 * The chain glGenerateMipmap or GL_GENERATE_MIPMAP adds is not charged (a third
 * of level 0 at most). */
enum { GLES_CHARGE_TEXTURE = 1, GLES_CHARGE_RENDERBUFFER, GLES_CHARGE_DRAWABLE, GLES_CHARGE_FEEDBACK, GLES_CHARGE_CAPTURE };
QEMU_BUILD_BUG_ON(sizeof(gpointer) < sizeof(uint64_t));

/* An image's key: its object's kind and name, a cube face (1-6, else 0) and a level. */
static gpointer gles_charge_key(unsigned kind, uint32_t name, unsigned face, uint32_t level)
{
    return (gpointer)(uintptr_t)((uint64_t)name << 16 | kind << 8 | (face & 15) << 4 | MIN(level, 15u));
}

/* Where an image is charged: the share group's table for a named object, the
 * context's own for its texture 0 and its drawable. */
static GHashTable *gles_charge_table(bool own)
{
    GHashTable **table = own ? &gh.own_charged : &gh.charged;

    if (!*table) *table = g_hash_table_new(g_direct_hash, g_direct_equal);
    return *table;
}

/* The image at `key` holds `bytes` from now on, in place of what it held (0
 * forgets it); *old, if given, gets what that was. False, with nothing
 * changed, when the total would pass GLES_MAX_GPU_BYTES: the caller fails the
 * call with GL_OUT_OF_MEMORY instead of allocating. */
static bool gles_charge(GHashTable *table, gpointer key, uint64_t bytes, uint64_t *old)
{
    static uint64_t reported;   /* the largest total logged, in 64 MiB steps */
    uint64_t held = (uintptr_t)g_hash_table_lookup(table, key);

    if (old) *old = held;
    if (!gles_budget_ok(held, bytes)) {
        if (gles_refuse("cap:gpu-memory")) {
            fprintf(stderr, "[gles] GL objects hold %" PRIu64 " MiB; %" PRIu64 " bytes more would pass the "
                    "%" PRIu64 " MiB cap: GL_OUT_OF_MEMORY\n", (gles_held_bytes + gles_buffer_bytes) >> 20,
                    bytes - held, GLES_MAX_GPU_BYTES >> 20);
        }
        return false;
    }
    gles_held_bytes = gles_held_bytes - held + bytes;
    if (bytes) g_hash_table_insert(table, key, (gpointer)(uintptr_t)bytes);
    else g_hash_table_remove(table, key);
    if ((gles_held_bytes + gles_buffer_bytes) >> 26 > reported) {
        reported = (gles_held_bytes + gles_buffer_bytes) >> 26;
        fprintf(stderr, "[gles] GL objects hold %" PRIu64 " MiB (cap %" PRIu64 " MiB)\n",
                (gles_held_bytes + gles_buffer_bytes) >> 20, GLES_MAX_GPU_BYTES >> 20);
    }
    return true;
}

/* Gives back every image a table holds and frees it. */
static void gles_charge_free(GHashTable *table)
{
    GHashTableIter it;
    gpointer value;

    if (!table) return;
    g_hash_table_iter_init(&it, table);
    while (g_hash_table_iter_next(&it, NULL, &value)) gles_held_bytes -= (uintptr_t)value;
    g_hash_table_destroy(table);
}

/* Gives back the images of the textures `ids` names (every face and level). */
static void gles_charge_forget_textures(const uint32_t *ids, uint32_t n)
{
    g_autoptr(GHashTable) names = g_hash_table_new(g_direct_hash, g_direct_equal);
    GHashTableIter it;
    gpointer key, value;

    if (!gh.charged) return;
    for (uint32_t i = 0; i < n; i++) {
        if (ids[i]) g_hash_table_add(names, GUINT_TO_POINTER(ids[i]));
    }
    g_hash_table_iter_init(&it, gh.charged);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        uint64_t k = (uintptr_t)key;
        if ((k >> 8 & 0xff) == GLES_CHARGE_TEXTURE &&
            g_hash_table_contains(names, GUINT_TO_POINTER((uint32_t)(k >> 16)))) {
            gles_held_bytes -= (uintptr_t)value;
            g_hash_table_iter_remove(&it);
        }
    }
}

/* A context's drawable: its color and depth-stencil storage and its readback. */
/* The drawable's color and its readback buffer, 4 bytes a pixel each: its depth and stencil are the guest's own
 * renderbuffers (gles_drawable_depth_stencil), charged as theirs. */
static bool gles_charge_drawable(uint32_t width, uint32_t height, uint64_t *old)
{
    return gles_charge(gles_charge_table(true), gles_charge_key(GLES_CHARGE_DRAWABLE, 0, 0, 0),
                       (uint64_t)width * height * 8, old);
}

/* The last gles_charge_texture, which gles_texture_end takes back if the host refuses the upload. */
static struct {
    GHashTable *table;
    gpointer key;
    uint64_t old;
} gles_tex_charge;

/* Charges a glTexImage2D-like upload of `bytes` into `level` of the texture bound
 * on `target`. False past the budget: fail the call with GL_OUT_OF_MEMORY. */
static bool gles_charge_texture(uint32_t target, uint32_t level, uint64_t bytes)
{
    GLint name = 0;
    unsigned face = 0;

    if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) {
        face = target - GL_TEXTURE_CUBE_MAP_POSITIVE_X + 1;
        glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &name);
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    } else if (target == GL_TEXTURE_RECTANGLE_ARB) {
        face = 7;
        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE_ARB, &name);
#endif
    } else {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    }
    gles_tex_charge.table = gles_charge_table(!name);
    gles_tex_charge.key = gles_charge_key(GLES_CHARGE_TEXTURE, name, face, level);
    if (!gles_charge(gles_tex_charge.table, gles_tex_charge.key, bytes, &gles_tex_charge.old)) {
        gles_tex_charge.table = NULL;
        return false;
    }
    return true;
}

/*
 * Profiling and strictness switches, read once.
 *
 *   IT_GLES_PROF    account for the frame time (see the t_* fields above)
 *   IT_GLES_STRICT  check glGetError after every pointer call and every draw
 *
 * IT_GLES_STRICT defaults ON, and that is a measurement talking, not caution.
 * glGetError is a synchronization point -- it drains the driver's command
 * queue, so it cannot be pipelined -- and the draw path calls it up to nine
 * times per draw (twice per bound array, once after the draw). That reads like
 * an obvious bottleneck and it is not: profiled through Cube Runner's title
 * screen, its menus and its gameplay, at 400-500 requests a frame, glGetError
 * accounts for 0.1% of wall time. Removing it would buy nothing, so it stays,
 * and the switch exists only to take it out of the way when profiling
 * something else.
 *
 * The checks earn their keep: a pointer the host had refused left a null array
 * armed and the next draw took QEMU down inside the driver. gles_pointer_ok is
 * now the primary guard -- it rejects the type/size combinations desktop GL
 * does not accept, from tables rather than from the driver's verdict, so the
 * bad call never reaches it -- and these are the backstop for a combination we
 * have not thought of.
 */
static int gles_prof = -1;
static int gles_strict = -1;
/*
 * IT_GLES_SWIZZLE=1 restores the old readback -- RGBA plus a per-pixel byte
 * swap -- and =2 alternates between old and new every 300 frames. Alternating
 * is the only honest way to measure this here: the machine runs several
 * emulators at once and its load moves by a factor of five within a minute, so
 * two boots minutes apart cannot be compared. Interleaved, both paths see the
 * same conditions.
 */
static int gles_swizzle;
static int gles_swizzle_mode;
/*
 * IT_GLES_NO_IOSURFACE=1 forces the readback present even where the IOSurface
 * attachment would work. The two paths produce identical pixels by design, so
 * the only way to tell them apart is to time them against each other on the
 * same device in the same run -- and the same argument as IT_GLES_SWIZZLE
 * applies: a comparison across two boots measures the phone's mood.
 */
static int gles_no_iosurface;

static void gles_read_switches(void)
{
    const char *v;

    if (gles_prof >= 0) {
        return;
    }
    v = getenv("IT_GLES_NO_IOSURFACE");
    gles_no_iosurface = v ? atoi(v) : 0;
    v = getenv("IT_GLES_PROF");
    gles_prof = v ? atoi(v) : 0;
    v = getenv("IT_GLES_STRICT");
    gles_strict = v ? atoi(v) : 1;
    v = getenv("IT_GLES_SWIZZLE");
    gles_swizzle_mode = v ? atoi(v) : 0;
    gles_swizzle = (gles_swizzle_mode == 1);
}

/* Nanoseconds, or 0 when profiling is off -- so the caller pays nothing. */
static inline uint64_t gles_t(void)
{
    return gles_prof ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
}

/* ---------------------------------------------------------------- context */

/*
 * Create the host context and make it current, or say why not.
 *
 * The contract both backends satisfy: on success a fixed-function context is
 * current on THIS thread and the shared FBO setup below can run against it. On
 * failure gles_host_init marks the host failed and every request from then on
 * returns -1, which is the guest's cue to fall back to its software renderer.
 * A missing context is therefore never fatal to the emulator.
 */
#if defined(GLES_HOST_ANGLE)

static bool gles_platform_context_create(void)
{
    if (!gles_angle_create(gh.group ? gh.group->root : NULL, gh.api_version == 2, &gh.cgl)) return false;
    if (gh.group && !gh.group->root) gh.group->root = CGLRetainContext(gh.cgl);
    if (CGLSetCurrentContext(gh.cgl) != 0) return false;
    fprintf(stderr, "[gles-angle] context api=%u renderer=%s version=%s\n",
            gh.api_version, glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}
static void gles_platform_make_current(void) { CGLSetCurrentContext(gh.cgl); }
static bool gles_platform_attach_iosurface(void) { return false; }
static void *gles_platform_frame_lock(size_t *stride) { return NULL; }
static void gles_platform_frame_unlock(void) {}

#elif defined(GLES_HOST_EAGL)

static bool gles_platform_context_create(void)
{
    return gles_eagl_context_create();
}

static inline void gles_platform_make_current(void)
{
    gles_eagl_make_current();
}

/*
 * Make the frame buffer's color attachment an IOSurface, if this OS still
 * allows it. The caller has the texture bound; on success this has taken the
 * place of its glTexImage2D.
 */
static bool gles_platform_attach_iosurface(void)
{
    return gles_eagl_iosurface_bind(GLES_FB_WIDTH, GLES_FB_HEIGHT,
                                    GL_TEXTURE_2D, GL_RGBA, GL_BGRA,
                                    GL_UNSIGNED_BYTE);
}

static inline void *gles_platform_frame_lock(size_t *stride)
{
    return gles_eagl_iosurface_lock(stride);
}

static inline void gles_platform_frame_unlock(void)
{
    gles_eagl_iosurface_unlock();
}

#else /* CGL */

static bool gles_platform_context_create(void)
{
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAAccelerated,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFAAlphaSize, (CGLPixelFormatAttribute)8,
        kCGLPFADepthSize, (CGLPixelFormatAttribute)16,
        (CGLPixelFormatAttribute)0,
    };
    CGLPixelFormatObj pix = NULL;
    GLint npix = 0;
    CGLError e;

    e = CGLChoosePixelFormat(attrs, &pix, &npix);
    if (e || !pix) {
        fprintf(stderr, "[gles] CGLChoosePixelFormat failed (%d)\n", e);
        return false;
    }
    e = CGLCreateContext(pix, gh.group ? gh.group->root : NULL, &gh.cgl);
    CGLDestroyPixelFormat(pix);
    if (e || !gh.cgl) {
        fprintf(stderr, "[gles] CGLCreateContext failed (%d)\n", e);
        return false;
    }
    if (gh.group && !gh.group->root) {
        gh.group->root = CGLRetainContext(gh.cgl);
    }
    CGLSetCurrentContext(gh.cgl);
    return true;
}

/*
 * Every request used to call CGLSetCurrentContext unconditionally. All of them
 * arrive on the one vCPU thread and nothing else on this process's threads
 * touches CGL, so after the first it is always already current -- and the
 * check is a thread-local read against a call into the GL stack.
 */
static inline void gles_platform_make_current(void)
{
    if (CGLGetCurrentContext() != gh.cgl) {
        CGLSetCurrentContext(gh.cgl);
    }
}

/*
 * macOS keeps the readback present, on purpose.
 *
 * CGLTexImageIOSurface2D exists and the same attachment could be built here,
 * but the problem it solves is a tiler's: an on-demand tile resolve into
 * driver staging, which is what makes glReadPixels pathological on a phone and
 * merely unremarkable on an immediate-mode desktop GPU. The macOS path is the
 * one that is measured, boots and renders today, so it keeps the code that was
 * measured. Half-converting it would buy an unmeasured maybe and put the
 * working host at risk.
 */
static bool gles_platform_attach_iosurface(void)
{
    return false;
}

static inline void *gles_platform_frame_lock(size_t *stride)
{
    return NULL;
}

static inline void gles_platform_frame_unlock(void)
{
}

#endif /* GLES_HOST_EAGL */

/*
 * The host framebuffer a guest framebuffer name means. Everything resolves to
 * itself except the drawable -- and framebuffer 0, which on iOS is never the
 * render target (EAGL always renders into an FBO) but is what an app binds to
 * mean "back to the screen".
 */
/*
 * Host-private GL objects (the drawable's FBO, color texture and depth
 * buffer) take names from a range no guest glGen* reaches, so the guest's
 * first glGenTextures still returns 1, as on the device. Bobby Carrot binds
 * its textures by load order from 1 without reading the generated names; with
 * our color texture holding name 1 every sprite drew with its neighbor's
 * texture and the backdrop sampled the render target itself (issue 12).
 * Legacy GL, and ES, create an object on first bind, so a probed name is as
 * good as a generated one; the snapshot scan covers this range too.
 */
#define GLES_PRIVATE_NAME 0x40000000u

static GLuint gles_private_name(GLboolean (*in_use)(GLuint))
{
    GLuint name = GLES_PRIVATE_NAME;

    while (in_use(name)) {
        name++;
    }
    return name;
}

/* The guest never names the private range: a texture, renderbuffer or
 * framebuffer name there is refused (or, in a delete, skipped), so the guest
 * cannot bind, redefine or delete the drawable's own objects. */
static bool gles_guest_name_ok(uint32_t name)
{
    return name < GLES_PRIVATE_NAME;
}

/* Every texture name a guest has bound, in any share group: a guest may make up its own (GTA: Chinatown Wars binds 1993
 * and 65535), and GL can't list them for a snapshot. */
static GHashTable *gles_texture_names;

static void gles_texture_named(GLuint name)
{
    if (!gles_texture_names) gles_texture_names = g_hash_table_new(g_direct_hash, g_direct_equal);
    if (name) g_hash_table_add(gles_texture_names, GUINT_TO_POINTER(name));
}

static bool gles_guest_names(GLuint *ids, uint32_t n)
{
    bool ok = true;

    for (uint32_t i = 0; i < n; i++) {
        if (!gles_guest_name_ok(ids[i])) {
            ids[i] = 0;
            ok = false;
        }
    }
    return ok;
}

static bool gles_is_drawable(uint32_t name)
{
    return !name || g_hash_table_contains(gh.fbo_drawable,
                                          GUINT_TO_POINTER(name));
}

static GLuint gles_host_fbo(uint32_t name)
{
    return gles_is_drawable(name) ? gh.fbo : name;
}

/*
 * Make a framebuffer name mean the drawable, or stop meaning it.
 *
 * This is a property of the framebuffer's CURRENT COLOR ATTACHMENT, not of the
 * name, because an engine may reuse one framebuffer object and swap what is
 * attached to it. The role therefore flips while the framebuffer is bound, and
 * the live binding has to follow it -- otherwise the calls between here and the
 * next glBindFramebuffer land on the wrong target.
 */
static void gles_drawable_depth_stencil(void);

static void gles_set_drawable(uint32_t name, uint32_t renderbuffer)
{
    if (!name) {
        return;
    }
    bool was_drawable = gles_is_drawable(name);
    if (renderbuffer) {
        g_hash_table_insert(gh.fbo_drawable, GUINT_TO_POINTER(name),
                            GUINT_TO_POINTER(renderbuffer));
    } else {
        g_hash_table_remove(gh.fbo_drawable, GUINT_TO_POINTER(name));
    }
    if (was_drawable != !!renderbuffer && gh.bound_framebuffer == name) {
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gles_host_fbo(name));
        gles_drawable_depth_stencil();
    }
}

/* Every attachment change, with the role it left the framebuffer in. Which
 * framebuffer is the drawable decides where a whole pass lands, and getting it
 * wrong sends a render-to-texture to the screen with no error anywhere. */
static void gles_trace_attach(const char *what, uint32_t attach, uint32_t obj)
{
    if (!getenv("IT_GLES_VERBOSE")) {
        return;
    }
    fprintf(stderr, "[gles] %s(attach=0x%x obj=%u) on fb %u -> %s (host %u)\n",
            what, attach, obj, gh.bound_framebuffer,
            gles_is_drawable(gh.bound_framebuffer) ? "DRAWABLE" : "offscreen",
            gles_host_fbo(gh.bound_framebuffer));
}


/*
 * ES renderbuffer formats in desktop GL terms. Most are spelled the same, but
 * GL_RGB565 is ES-only and desktop GL rejects it -- which would leave the
 * framebuffer INCOMPLETE and the app staring at an empty target.
 */
static GLenum gles_rb_format(uint32_t fmt)
{
    switch (fmt) {
    case 0x8D62: return GL_RGB8;    /* GL_RGB565 -- no desktop equivalent */
    case 0x8058: return GL_RGBA8;   /* GL_RGBA8_OES  */
    case 0x8051: return GL_RGB8;    /* GL_RGB8_OES   */
    default:     return fmt;        /* RGBA4, RGB5_A1, DEPTH_COMPONENT16... */
    }
}

/* OES_matrix_palette as a new context has it: disabled, matrix 0 current, the arrays unset (type 0, which glGet
 * answers as the initial FLOAT and UNSIGNED_BYTE), every palette matrix identity. */
static void gles_palette_reset(GLESHost *h)
{
    h->palette_on = h->palette_mode = false;
    h->palette_current = 0;
    h->weight.client_state = GL_WEIGHT_ARRAY_OES;
    h->matrix_index.client_state = GL_MATRIX_INDEX_ARRAY_OES;
    for (unsigned i = 0; i < GLES_MAX_PALETTE; i++) {
        for (unsigned k = 0; k < 16; k++) h->palette[i][k] = k % 5 == 0;
    }
}

static bool gles_host_init(void)
{
    if (gh.inited) {
        return true;
    }
    if (gh.failed) {
        return false;
    }

    IPodTouchMachineState *ipod = (IPodTouchMachineState *)
        object_dynamic_cast(OBJECT(qdev_get_machine()), TYPE_IPOD_TOUCH_MACHINE);
    if (ipod && ipod->lcd_state) {
        gles_fb_w = ipod->lcd_state->pw;
        gles_fb_h = ipod->lcd_state->ph;
    }
    if (!gles_charge_drawable(GLES_FB_WIDTH, GLES_FB_HEIGHT, NULL)) {
        return false;       /* not failed: a later call may find the memory given back */
    }

    bool legacy = gh_current == &gh_legacy;
    if (legacy && !gles_begin_context()) return false;
    if (!gles_platform_context_create()) {
        if (legacy) gles_end_context();
        gh.failed = true;
        return false;
    }

    if (!gh.rb_sized) gh.rb_sized = g_hash_table_new(g_direct_hash, g_direct_equal);
    gh.fbo_drawable = g_hash_table_new(g_direct_hash, g_direct_equal);

    gh.fbo = gles_private_name(glIsFramebufferEXT);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.fbo);

    gh.tex = gles_private_name(glIsTexture);
    glBindTexture(GL_TEXTURE_2D, gh.tex);
    /*
     * Storage for the color attachment, from one of two places. An IOSurface
     * gives the CPU a mapped view of the very memory the GPU renders into, so
     * the present becomes a copy out of it instead of a glReadPixels; ordinary
     * texture storage is the fallback and stays the readback path. Either way
     * this is the same attachment to the same FBO and the guest cannot tell.
     */
    gh.iosurface = !gles_no_iosurface && gles_platform_attach_iosurface();
    if (!gh.iosurface) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, GLES_FB_WIDTH, GLES_FB_HEIGHT,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                              GL_TEXTURE_2D, gh.tex, 0);

    /* No depth or stencil of its own: the drawable takes what the guest attaches
     * to its framebuffer (gles_drawable_depth_stencil). */

    /*
     * An IOSurface attachment that the driver accepts and then cannot render to
     * is the one failure that must not be fatal: it would take the whole HLE
     * down over a fast path. Rebuild the attachment out of ordinary texture
     * storage and check again -- that configuration is the one that has been
     * running all along.
     */
    if (gh.iosurface
        && glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)
           != GL_FRAMEBUFFER_COMPLETE_EXT) {
        fprintf(stderr, "[gles] FBO incomplete with an IOSurface color "
                "attachment; presenting by readback\n");
        gh.iosurface = false;
        glBindTexture(GL_TEXTURE_2D, gh.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, GLES_FB_WIDTH, GLES_FB_HEIGHT,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                  GL_TEXTURE_2D, gh.tex, 0);
    }

    if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)
        != GL_FRAMEBUFFER_COMPLETE_EXT) {
        fprintf(stderr, "[gles] FBO incomplete\n");
        if (legacy) gles_end_context();
        gh.failed = true;
        return false;
    }

    /*
     * Both matrices start as IDENTITY, because that is what ES 1.1 specifies
     * and therefore what every app was written against.
     *
     * This used to pre-load a viewport-sized ortho "so that a guest which never
     * touches the matrix stack still draws in framebuffer pixel coordinates".
     * That convenience was a trap. glFrustumf/glOrthof MULTIPLY into the
     * current matrix, and an app is entitled to skip glLoadIdentity for its
     * very first projection because the spec promises identity is already
     * there. Super Monkey Ball does exactly that:
     *
     *     glMatrixMode(GL_PROJECTION);
     *     glFrustumf(-0.0866, 0.0866, -0.1299, 0.1299, 0.15, 1000);
     *
     * so its perspective matrix came out as ortho(320x480) x frustum -- every
     * world coordinate scaled down by 160 in x and 240 in y, which collapsed
     * the entire 3D scene into a few slivers radiating from one corner while
     * the 2D HUD (which sets its own ortho each frame) drew perfectly. The
     * measured projection was diag=(0.0108 0.0048 1.0003) against the
     * (1.732 1.1547 -1.0003) the app asked for: off by exactly 2/320 and 2/480.
     *
     * A guest that truly never sets a projection now gets clip coordinates,
     * which is what it would get on the device.
     */
    /* A new context has texture and renderbuffer 0 bound, as ES gives one: the
     * guest never reads back (and binds again) the drawable's private names. */
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, 0);

    glViewport(0, 0, GLES_FB_WIDTH, GLES_FB_HEIGHT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    gh.vertex.client_state   = GL_VERTEX_ARRAY;
    for (unsigned u = 0; u < GLES_MAX_TEXUNITS; u++) {
        gh.texcoord[u].client_state = GL_TEXTURE_COORD_ARRAY;
    }
    gh.color.client_state    = GL_COLOR_ARRAY;
    gh.normal.client_state   = GL_NORMAL_ARRAY;
    /* glNormalPointer takes no size; the array is always 3 components. */
    gh.normal.size = 3;
    gh.pointsize.client_state = GL_POINT_SIZE_ARRAY_OES;
    gh.pointsize.size = 1;
    gles_palette_reset(&gh);

    gh.drawable_width = GLES_FB_WIDTH;
    gh.drawable_height = GLES_FB_HEIGHT;
    gh.readback_size = (size_t)GLES_FB_WIDTH * GLES_FB_HEIGHT * 4;
    gh.readback = g_malloc0(gh.readback_size);
    gh.inited = true;
    if (trace_event_get_state_backends(TRACE_GLES_CONTEXT_LOG)) TRACE_PRINTF(trace_gles_context_log, "[gles-context] initialized %p legacy=%d\n", (void *)gh_current, gh_current == &gh_legacy);


    fprintf(stderr, "[gles] host GL up: %s / %s, present by %s\n",
            glGetString(GL_VERSION), glGetString(GL_RENDERER),
            gh.iosurface ? "IOSurface" : "readback");
    return true;
}

/* ------------------------------------------------------------ guest arrays */

static uint32_t gles_type_size(uint32_t type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:  return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2;
    case GL_FLOAT:          return 4;
    /* GL_FIXED is an ES 1.1 type with no desktop equivalent, so the enum is
     * spelled out. Its 16.16 data would still need converting before a desktop
     * draw could use it; nothing we render yet uses fixed-point arrays. */
    case 0x140C:            return 4;
    default:                return 0;
    }
}

/* GL_FIXED is an ES 1.1 type with no desktop equivalent. */
#define GLES_FIXED 0x140C

/*
 * Does this array's type have to be widened to float before the host will take
 * it?
 *
 * ES 1.1 and desktop GL do NOT accept the same array types, and the difference
 * is not symmetric across the four pointer calls:
 *
 *   glVertexPointer     ES: BYTE SHORT FIXED FLOAT   desktop: SHORT INT FLOAT DOUBLE
 *   glTexCoordPointer   ES: BYTE SHORT FIXED FLOAT   desktop: SHORT INT FLOAT DOUBLE
 *   glNormalPointer     ES: BYTE SHORT FIXED FLOAT   desktop: BYTE SHORT INT FLOAT DOUBLE
 *   glColorPointer      ES: UBYTE FIXED FLOAT        desktop: BYTE UBYTE SHORT ... FLOAT
 *
 * So GL_BYTE positions and texture coordinates are legal ES and illegal
 * desktop, while GL_BYTE normals and UNSIGNED_BYTE colors are legal in both.
 *
 * THIS IS WHY IT MATTERS, and it cost a QEMU crash to find: a rejected
 * glVertexPointer does not fail loudly. It sets GL_INVALID_ENUM and leaves the
 * array's pointer at NULL -- while glEnableClientState(GL_VERTEX_ARRAY) has
 * already succeeded. The next glDrawArrays then walks a null pointer inside the
 * driver and takes the whole emulator down with SIGSEGV in
 * gleRunVertexSubmitImmediate. Cube Runner stores its cube geometry as bytes,
 * which was an entirely sensible thing to do in 2009, and it hit this on its
 * very first draw call.
 *
 * Widening is only correct because these are the types whose values are used
 * unscaled. Normals and colors are NOT widened here: GL_BYTE normals and
 * GL_UNSIGNED_BYTE colors are normalized to [-1,1] and [0,1] by both ES and
 * desktop GL, so passing them through keeps that conversion in the driver where
 * it belongs -- converting them by hand would mean reimplementing the scaling
 * and getting it subtly wrong.
 */
static bool gles_needs_widen(GLenum client_state, uint32_t type)
{
    if (type == GLES_FIXED) {
        return true;            /* no desktop equivalent for any array */
    }
    if (type == GL_BYTE && (client_state == GL_VERTEX_ARRAY ||
                            client_state == GL_TEXTURE_COORD_ARRAY)) {
        return true;
    }
    return false;
}

/*
 * Pull `count` elements of a client array out of guest memory and point the
 * host GL at the copy.
 *
 * A stride of 0 means tightly packed, per GL. Anything else and we still have
 * to copy the whole span including the gaps, because the host GL will walk it
 * with the same stride.
 *
 * Returns true if the array was bound and the caller must disable it again.
 */
static const char *gles_array_name(GLenum client_state)
{
    switch (client_state) {
    case GL_VERTEX_ARRAY:        return "vertex";
    case GL_TEXTURE_COORD_ARRAY: return "texcoord";
    case GL_COLOR_ARRAY:         return "color";
    case GL_NORMAL_ARRAY:        return "normal";
    default:                     return "unknown";
    }
}

/*
 * Would desktop GL accept this pointer call?
 *
 * These are GL 2.1's tables for the four gl*Pointer entry points, and they are
 * spelled out rather than inferred because the four do NOT agree: GL_BYTE is
 * legal for colors and normals and illegal for positions and texture
 * coordinates, and sizes differ per call. The types ES allows and desktop does
 * not are widened before we get here (gles_needs_widen), so anything this
 * rejects is a genuine combination neither API accepts.
 *
 * Asking the driver instead -- call, then glGetError -- is what this replaces;
 * that answer costs a queue drain per array per draw.
 */
static bool gles_pointer_ok(GLenum client_state, uint32_t size, GLenum type)
{
    bool float_like = (type == GL_FLOAT || type == GL_DOUBLE);
    bool wide_int = (type == GL_SHORT || type == GL_INT);

    switch (client_state) {
    case GL_VERTEX_ARRAY:
        return (size >= 2 && size <= 4) && (float_like || wide_int);
    case GL_TEXTURE_COORD_ARRAY:
        return (size >= 1 && size <= 4) && (float_like || wide_int);
    case GL_COLOR_ARRAY:
        return (size == 3 || size == 4) &&
               (float_like || wide_int ||
                type == GL_BYTE || type == GL_UNSIGNED_BYTE ||
                type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT);
    case GL_NORMAL_ARRAY:
        /* glNormalPointer takes no size; normals are always 3-vectors. */
        return float_like || wide_int || type == GL_BYTE;
    default:
        return false;
    }
}

static int64_t gles_pvrtc_store(uint32_t target, uint32_t level, uint32_t format, uint32_t w, uint32_t h, uint32_t size,
                                const uint8_t *src, bool replace);
static int64_t gles_reject(GLenum error);
static void gles_buffer_bind(GLESBuffer **slot, GLESBuffer *b);

/* A layout gl*Pointer and glVertexAttribPointer accept: 1 to 4 components of a
 * type the bridge sizes, and a stride that is a non-negative GLsizei. */
static bool gles_array_layout_ok(uint32_t size, uint32_t type, uint32_t stride)
{
    return size >= 1 && size <= 4 && gles_type_size(type) && stride <= INT32_MAX;
}

/*
 * The one setter for every client and attribute array, ES 1.1's and ES 2.0's.
 * It captures the ARRAY_BUFFER binding in force now, because that is when GL
 * decides what the pointer means: with a buffer bound it is an offset into it,
 * without one a guest virtual address. A layout GL would refuse leaves the
 * array as it was, as GL does, so the draw path only ever sees sizes, types and
 * strides it can size from and the host accepts.
 */
static int64_t gles_set_pointer(GLESArray *a, uint32_t size, uint32_t type,
                                uint32_t stride, uint32_t ptr)
{
    if (!gles_array_layout_ok(size, type, stride)) {
        gles_refuse("pointer:layout");
        return gles_reject(gles_type_size(type) ? GL_INVALID_VALUE : GL_INVALID_ENUM);
    }
    a->size = size;
    a->type = type;
    a->stride = stride;
    a->ptr = ptr;
    gles_buffer_bind(&a->vbo, gh.array_buffer);
    return 0;
}

/* No pointer: nothing is in the guest's first page. A zero `ptr` alone is not that: it is a legitimate offset into a
 * bound buffer, and GTA: Chinatown Wars sets its arrays at 0 and draws from first = address / stride. */
static bool gles_array_null(const GLESArray *a, uint32_t first, uint32_t stride)
{
    return !a->vbo && a->ptr + (uint64_t)first * stride < 4096;
}

/* The bytes of elements [first, first + count) of an enabled array, from its
 * buffer or read from the guest into its scratch, and its stride; NULL if it
 * has none or they cannot be had. */
static const uint8_t *gles_array_bytes(CPUState *cpu, GLESArray *a, uint32_t first,
                                       uint32_t count, uint32_t *stride_out)
{
    uint32_t esz, stride;
    uint64_t need, off;
    const uint8_t *base;

    if (!a->enabled || !count) {
        return NULL;
    }
    esz = gles_type_size(a->type) * a->size;
    if (!esz) {
        return NULL;
    }
    stride = a->stride ? a->stride : esz;
    if (gles_array_null(a, first, stride)) {
        return NULL;
    }

    if (a->vbo) {
        /*
         * The pointer was an offset into the buffer bound when gl*Pointer was
         * called, and the bytes are already here -- no guest read at all. This
         * is the only branch in the draw path that VBO support adds; the
         * guest-VA case below is untouched.
         */
        if (!gles_array_range(a->ptr, stride, esz, first, count, a->vbo->size, &off, &need)) {
            if (gles_refuse("vbo-overrun:%s", gles_array_name(a->client_state))) {
                fprintf(stderr, "[gles] %s array reads past its buffer "
                        "(offset %u, buffer %zu bytes); array disabled\n",
                        gles_array_name(a->client_state), a->ptr, a->vbo->size);
            }
            gles_debug_mark();
            return NULL;
        }
        base = a->vbo->data + off;
    } else {
        if (!gles_array_range(a->ptr, stride, esz, first, count, UINT64_C(1) << 32, &off, &need) ||
            !gles_scratch(&a->buf, &a->buf_size, need, "array")) {
            gles_debug_mark();
            return NULL;
        }
        {
            uint64_t t0 = gles_t();
            int rc = gles_guest_rw(cpu, off, a->buf, need, 0);
            gh.t_fetch += gles_t() - t0;
            if (rc != 0) {
                if (!gles_guest_fault_pending() &&  /* else it is reissued */
                    gles_refuse("guest-read:array")) {
                    fprintf(stderr, "[gles] failed to read %" PRIu64 " bytes of array data "
                            "at guest 0x%08x\n", need, a->ptr);
                }
                return NULL;
            }
        }
        base = a->buf;
    }
    *stride_out = stride;
    return base;
}

static bool gles_bind_array(CPUState *cpu, GLESArray *a, uint32_t first,
                            uint32_t count)
{
    uint32_t stride;
    const uint8_t *base = gles_array_bytes(cpu, a, first, count, &stride);
    const void *data;
    GLenum type;

    if (!base) {
        return false;
    }
    data = base;
    type = a->type;

    /* Convert the types the host would refuse. See gles_needs_widen. */
    if (gles_needs_widen(a->client_state, type)) {
        uint32_t i, c;

        if (!gles_scratch(&a->fbuf, &a->fbuf_size, (size_t)count * a->size * sizeof(float), "array")) {
            return false;
        }
        for (i = 0; i < count; i++) {
            const uint8_t *row = base + (size_t)stride * i;
            for (c = 0; c < a->size; c++) {
                float v;
                if (type == GLES_FIXED) {
                    v = (float)((const int32_t *)row)[c] / 65536.0f;
                } else {
                    /* GL_BYTE positions are used unscaled, not normalized. */
                    v = (float)((const int8_t *)row)[c];
                }
                a->fbuf[(size_t)i * a->size + c] = v;
            }
        }
        data = a->fbuf;
        type = GL_FLOAT;
        stride = 0;   /* the converted copy is tightly packed */
    }

    /*
     * Decide up front whether the host will take this pointer, instead of
     * asking it afterwards. Same protection, no synchronization: see the note
     * on IT_GLES_STRICT.
     */
    if (!gles_pointer_ok(a->client_state, a->size, type)) {
        if (gles_refuse("pointer:%s:%u:0x%x", gles_array_name(a->client_state), a->size, type)) {
            fprintf(stderr, "[gles] refusing %s pointer (size=%u type=0x%x) -- "
                    "not a combination desktop GL accepts; array disabled for "
                    "this draw\n", gles_array_name(a->client_state),
                    a->size, type);
        }
        gles_debug_mark();
        return false;
    }

    glEnableClientState(a->client_state);
    if (gles_strict) {
        uint64_t t0 = gles_t();
        while (glGetError() != GL_NO_ERROR) {
            /* Drain, so the check below sees only this call's error. */
        }
        gh.t_err += gles_t() - t0;
    }
    switch (a->client_state) {
    case GL_VERTEX_ARRAY:
        glVertexPointer(a->size, type, stride, data);
        break;
    case GL_TEXTURE_COORD_ARRAY:
        glTexCoordPointer(a->size, type, stride, data);
        break;
    case GL_COLOR_ARRAY:
        glColorPointer(a->size, type, stride, data);
        break;
    case GL_NORMAL_ARRAY:
        /* glNormalPointer has no size argument; normals are always 3-vectors. */
        glNormalPointer(type, stride, data);
        break;
    default:
        glDisableClientState(a->client_state);
        return false;
    }

    /*
     * An array that is enabled but whose pointer the host refused is a loaded
     * gun: the driver dereferences NULL inside the next draw and takes QEMU
     * down with it, with no diagnostic naming the array. gles_pointer_ok above
     * is what now prevents that; this is the belt-and-braces version, kept for
     * bring-up because a combination we have not thought of would otherwise
     * reach the driver.
     */
    if (gles_strict) {
        uint64_t t0 = gles_t();
        GLenum e = glGetError();

        gh.t_err += gles_t() - t0;
        if (e != GL_NO_ERROR) {
            if (gles_refuse("pointer-host:%s:%u:0x%x", gles_array_name(a->client_state), a->size, type)) {
                fprintf(stderr, "[gles] host refused %s pointer "
                        "(size=%u type=0x%x stride=%u): GL error 0x%x -- "
                        "array disabled for this draw\n",
                        gles_array_name(a->client_state),
                        a->size, type, stride, e);
            }
            glDisableClientState(a->client_state);
            gles_debug_mark();
            return false;
        }
    }
    return true;
}

/*
 * Bind every enabled client array for a draw covering elements [first, first+count).
 *
 * Returns a mask of which arrays were bound so the caller can unbind exactly
 * those. Leaving an array enabled across draws would make the next draw walk a
 * scratch buffer that has since been reallocated for a different array.
 */
/* Which texture units have a coordinate array enabled, as a bitmask. A draw
 * with texturing on but 0x00 here samples one texel for every fragment, which
 * looks like flat untextured color rather than like a missing array. */
static unsigned gles_texcoord_mask(void)
{
    unsigned i, m = 0;

    for (i = 0; i < GLES_MAX_TEXUNITS; i++) {
        if (gh.texcoord[i].enabled) {
            m |= 1u << i;
        }
    }
    return m;
}

/*
 * GL_POINT_SIZE_ARRAY_OES has no desktop counterpart, so a GL_POINTS draw with
 * it enabled becomes one glPointSize + one-point glDrawArrays per point. The
 * other arrays are already bound from element 0 for this draw, so the host
 * index is i, not first + i. Particle systems are the only users and they are
 * a few hundred points at most.
 * ponytail: per-point draws; batch runs of equal size if a profile says so.
 */
static void gles_draw_sized_points(CPUState *cpu, uint32_t first,
                                   uint32_t count)
{
    GLESArray *a = &gh.pointsize;
    uint32_t stride = a->stride ? a->stride : 4;
    uint64_t off, need;
    const uint8_t *base;
    GLfloat saved = 1.0f;
    uint32_t i;

    if (gles_array_null(a, first, stride) || (a->type != GL_FLOAT && a->type != 0x140C)) {
        if (!gles_array_null(a, first, stride)) gles_refuse("pointsize:type:0x%x", a->type);
        glDrawArrays(GL_POINTS, 0, count);
        return;
    }
    /* Each point's size is 4 bytes, whatever the stride. */
    if (a->vbo) {
        if (!gles_array_range(a->ptr, stride, 4, first, count, a->vbo->size, &off, &need)) {
            glDrawArrays(GL_POINTS, 0, count);
            return;
        }
        base = a->vbo->data + off;
    } else {
        if (!gles_array_range(a->ptr, stride, 4, first, count, UINT64_C(1) << 32, &off, &need) ||
            !gles_scratch(&a->buf, &a->buf_size, need, "pointsize")) {
            glDrawArrays(GL_POINTS, 0, count);
            return;
        }
        if (gles_guest_rw(cpu, off, a->buf, need, 0)) {
            if (!gles_guest_fault_pending()) {
                glDrawArrays(GL_POINTS, 0, count);
            }
            return;
        }
        base = a->buf;
    }
    glGetFloatv(GL_POINT_SIZE, &saved);
    for (i = 0; i < count; i++) {
        uint32_t raw;
        float s;

        memcpy(&raw, base + (size_t)stride * i, 4);
        s = a->type == GL_FLOAT ? gles_f(raw) : gles_x(raw);
        glPointSize(s > 0 ? s : 1.0f);
        glDrawArrays(GL_POINTS, i, 1);
    }
    glPointSize(saved);
}

/*
 * OES_draw_texture: a screen-aligned rectangle at window coords (x, y), size
 * (w, h), depth z in [0, 1], textured from each enabled unit's crop rect with
 * no vertex transform at all. Desktop GL has nothing like it, so it is drawn
 * as an immediate-mode quad under a temporary window-space ortho, with the
 * guest's matrices, matrix mode, enables and active unit put back afterwards.
 * A texture with no crop rect set uses its whole level 0.
 * ponytail: immediate mode; a VBO path only matters if a game DrawTex-es
 * thousands of sprites a frame.
 */
static void gles_draw_tex(float x, float y, float z, float w, float h)
{
#ifndef GLES_HOST_EAGL
    GLint vp[4], mode = 0, active = 0;
    float s0[GLES_MAX_TEXUNITS], s1[GLES_MAX_TEXUNITS];
    float t0[GLES_MAX_TEXUNITS], t1[GLES_MAX_TEXUNITS];
    bool on[GLES_MAX_TEXUNITS];
    unsigned u;
    float zn;

    if (w == 0 || h == 0) return;
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    for (u = 0; u < GLES_MAX_TEXUNITS; u++) {
        GLint bound = 0, tw = 0, th = 0;
        const GLint *rect;
        glActiveTexture(GL_TEXTURE0 + u);
        on[u] = glIsEnabled(GL_TEXTURE_2D);
        if (!on[u]) continue;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        if (tw <= 0 || th <= 0) { on[u] = false; continue; }
        rect = gh.crop ? g_hash_table_lookup(gh.crop, GUINT_TO_POINTER((guint)bound)) : NULL;
        if (rect) {
            s0[u] = (float)rect[0] / tw;  s1[u] = (float)(rect[0] + rect[2]) / tw;
            t0[u] = (float)rect[1] / th;  t1[u] = (float)(rect[1] + rect[3]) / th;
        } else {
            s0[u] = 0; s1[u] = 1; t0[u] = 0; t1[u] = 1;
        }
    }
    glActiveTexture(active);

    /* glOrtho(near=-1, far=1) maps z_eye to -z_eye in NDC; window z in [0,1]
     * wants NDC 2z-1. */
    z = z < 0 ? 0 : z > 1 ? 1 : z;
    zn = -(2.0f * z - 1.0f);

    glPushAttrib(GL_ENABLE_BIT);
    glDisable(GL_LIGHTING);
    glDisable(GL_CULL_FACE);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(vp[0], vp[0] + vp[2], vp[1], vp[1] + vp[3], -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    glBegin(GL_QUADS);
    {
        const float xs[4] = { x, x + w, x + w, x };
        const float ys[4] = { y, y, y + h, y + h };
        unsigned v;
        for (v = 0; v < 4; v++) {
            for (u = 0; u < GLES_MAX_TEXUNITS; u++) {
                if (!on[u]) continue;
                glMultiTexCoord2f(GL_TEXTURE0 + u,
                                  (v == 1 || v == 2) ? s1[u] : s0[u],
                                  (v >= 2) ? t1[u] : t0[u]);
            }
            glVertex3f(xs[v], ys[v], zn);
        }
    }
    glEnd();

    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(mode);
    glPopAttrib();
#elif defined(GLES_HOST_WEBGL)
    const GLint *crop[GLES_MAX_TEXUNITS] = { NULL };
    GLint active;

    if (w == 0 || h == 0) return;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    for (unsigned u = 0; u < GLES_MAX_TEXUNITS && gh.crop; u++) {
        GLint bound = 0;
        glActiveTexture(GL_TEXTURE0 + u);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        crop[u] = g_hash_table_lookup(gh.crop, GUINT_TO_POINTER((guint)bound));
    }
    glActiveTexture(active);
    es1_draw_tex((float[5]){ x, y, z, w, h }, crop, GLES_MAX_TEXUNITS);
#else
    (void)x; (void)y; (void)z; (void)w; (void)h;
#endif
}

/* Component c of an array element as GL reads it; `norm` scales the integer
 * types to [-1, 1] as GL does a normal's. */
static float gles_elem(const uint8_t *p, GLenum type, unsigned c, bool norm)
{
    switch (type) {
    case GL_FLOAT: { float v; memcpy(&v, p + 4 * c, 4); return v; }
    case GLES_FIXED: { int32_t v; memcpy(&v, p + 4 * c, 4); return v / 65536.0f; }
    case GL_SHORT: { int16_t v; memcpy(&v, p + 2 * c, 2); return norm ? (2.0f * v + 1) / 65535 : v; }
    case GL_BYTE: return norm ? (2.0f * (int8_t)p[c] + 1) / 255 : (int8_t)p[c];
    default: return 0;
    }
}

/*
 * OES_matrix_palette on the CPU: each vertex's eye position is the weighted sum
 * of its units' palette matrices applied to it, and with lighting on its
 * normal the weighted sum of their upper 3x3s' inverse transposes applied to
 * it (the extension's second formulation). The host draws those under an
 * identity modelview (pushed here, popped by gles_unbind_arrays), the
 * projection as it is. The bound-array bits, or 0 to draw unskinned: the
 * palette is off or an array is missing.
 */
static uint32_t gles_skin(CPUState *cpu, uint32_t first, uint32_t count)
{
    GLESArray *v = &gh.vertex, *n = &gh.normal, *mi = &gh.matrix_index, *wt = &gh.weight;
    bool normals;
    uint32_t vs, ms, ws, ns = 0;
    const uint8_t *vp, *mp, *wp, *np = NULL;
    float it[GLES_MAX_PALETTE][9];
    GLint mode = GL_MODELVIEW;

    if (!gh.palette_on || !mi->enabled || !wt->enabled) {
        return 0;
    }
    normals = n->enabled && glIsEnabled(GL_LIGHTING);
    vp = gles_array_bytes(cpu, v, first, count, &vs);
    mp = gles_array_bytes(cpu, mi, first, count, &ms);
    wp = gles_array_bytes(cpu, wt, first, count, &ws);
    if (normals) {
        np = gles_array_bytes(cpu, n, first, count, &ns);
    }
    if (!vp || !mp || !wp || (normals && !np) ||
        !gles_scratch(&gh.skin, &gh.skin_size, (size_t)count * 7 * sizeof(float), "skin")) {
        return 0;
    }
    for (unsigned m = 0; normals && m < GLES_MAX_PALETTE; m++) {
        const float *M = gh.palette[m];       /* column-major: row r, column c at M[c * 4 + r] */
        float a = M[0], b = M[4], c = M[8], d = M[1], e = M[5], f = M[9], g = M[2], h = M[6], i = M[10];
        float cof[9] = { e * i - f * h, f * g - d * i, d * h - e * g,
                         c * h - b * i, a * i - c * g, b * g - a * h,
                         b * f - c * e, c * d - a * f, a * e - b * d };
        float det = a * cof[0] + b * cof[1] + c * cof[2];
        for (unsigned k = 0; k < 9; k++) {
            it[m][k] = det ? cof[k] / det : 0;   /* the inverse transpose, row-major */
        }
    }
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t *vr = vp + (size_t)vs * k, *mr = mp + (size_t)ms * k, *wr = wp + (size_t)ws * k;
        float in[4] = { 0, 0, 0, 1 }, nin[3] = { 0 };
        float *out = gh.skin + (size_t)k * 4, *nout = gh.skin + (size_t)count * 4 + (size_t)k * 3;

        for (unsigned c = 0; c < v->size; c++) {
            in[c] = gles_elem(vr, v->type, c, false);
        }
        for (unsigned c = 0; normals && c < 3; c++) {
            nin[c] = gles_elem(np + (size_t)ns * k, n->type, c, true);
        }
        memset(out, 0, 4 * sizeof(float));
        memset(nout, 0, 3 * sizeof(float));
        for (unsigned u = 0; u < mi->size; u++) {
            float w = u < wt->size ? gles_elem(wr, wt->type, u, false) : 0;
            const float *M;

            if (mr[u] >= GLES_MAX_PALETTE || !w) {
                continue;
            }
            M = gh.palette[mr[u]];
            for (unsigned r = 0; r < 4; r++) {
                out[r] += w * (M[r] * in[0] + M[4 + r] * in[1] + M[8 + r] * in[2] + M[12 + r] * in[3]);
            }
            for (unsigned r = 0; normals && r < 3; r++) {
                const float *T = it[mr[u]] + r * 3;
                nout[r] += w * (T[0] * nin[0] + T[1] * nin[1] + T[2] * nin[2]);
            }
        }
    }
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(4, GL_FLOAT, 0, gh.skin);
    if (normals) {
        glEnableClientState(GL_NORMAL_ARRAY);
        glNormalPointer(GL_FLOAT, 0, gh.skin + (size_t)count * 4);
    }
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(mode);
    return 1u | (normals ? 4u : 0) | 1u << GLES_SKIN_BIT;
}

static uint32_t gles_bind_all_arrays(CPUState *cpu, uint32_t first,
                                     uint32_t count)
{
    GLESArray *arrays[] = { &gh.vertex, &gh.color, &gh.normal };
    uint32_t bound = gles_skin(cpu, first, count);
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(arrays); i++) {
        if (bound & (1u << i)) {
            continue;                           /* skinned */
        }
        if (gles_bind_array(cpu, arrays[i], first, count)) {
            bound |= 1u << i;
        }
    }

    /*
     * Texture coordinates are per-unit, and glTexCoordPointer applies to
     * whichever unit is CLIENT-active -- so each one has to be selected before
     * its array is bound. The guest's own client-active unit is restored
     * afterwards, because it is state the guest can observe and did not ask us
     * to change.
     */
    for (i = 0; i < GLES_MAX_TEXUNITS; i++) {
        if (!gh.texcoord[i].enabled) {
            continue;
        }
        glClientActiveTexture(GL_TEXTURE0 + i);
        if (gles_bind_array(cpu, &gh.texcoord[i], first, count)) {
            bound |= 1u << (GLES_TEXCOORD_BIT + i);
        }
    }
    glClientActiveTexture(GL_TEXTURE0 + gh.client_active_unit);
    if (gles_guest_fault_pending()) {
        bound &= ~1u;       /* an array page is being faulted in: no draw yet */
    }
    return bound;
}

/*
 * Bytes per texel for the ES 1.1 format/type pairs. The packed 16-bit types
 * override the format's component count -- 5_6_5 is GL_RGB but two bytes, not
 * three -- so type is checked second and wins.
 */
/* The ES half-float type, which the desktop spells GL_HALF_FLOAT (0x140B). */
#define GLES_HALF_FLOAT_OES 0x8D61
/* OES_packed_depth_stencil's format and type, the desktop's (EXT_packed_depth_stencil) values. */
#define GLES_DEPTH_STENCIL_OES 0x84F9
#define GLES_UNSIGNED_INT_24_8_OES 0x84FA

static unsigned gles_components(uint32_t fmt)
{
    switch (fmt) {
    case GL_BGRA:
    case GL_RGBA:            return 4;
    case GL_RGB:             return 3;
    case 0x8227:             return 2; /* GL_RG_EXT */
    case GL_LUMINANCE_ALPHA: return 2;
    case GL_RED:             return 1; /* GL_RED_EXT */
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_DEPTH_COMPONENT: return 1;
    default:                 return 0;
    }
}

/*
 * Bytes per texel of every format/type pair the firmwares' drivers accept, from
 * the enums in their engine binaries: the ES 1.1 set, APPLE/IMG BGRA8888 with
 * its REV type, the two REV 16-bit types (EXT/IMG_read_format), the packed
 * 8_8_8_8 and 4_4_4_4/5_5_5_1 orders, OES_texture_float and _half_float, and
 * OES_depth_texture and OES_packed_depth_stencil (4.2.1's SGX). Zero is a pair no
 * driver of theirs took.
 */
static size_t gles_texel_bytes(uint32_t fmt, uint32_t type)
{
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
        return fmt == GL_RGB ? 2 : 0;
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return fmt == GL_RGBA ? 2 : 0;
    case GL_UNSIGNED_SHORT_4_4_4_4_REV:
    case GL_UNSIGNED_SHORT_1_5_5_5_REV:
        return fmt == GL_BGRA ? 2 : 0;
    case GL_UNSIGNED_INT_8_8_8_8:
    case GL_UNSIGNED_INT_8_8_8_8_REV:
        return fmt == GL_BGRA || fmt == GL_RGBA ? 4 : 0;
    case GL_UNSIGNED_BYTE:
        return fmt == GL_DEPTH_COMPONENT ? 0 : gles_components(fmt);
    case GL_UNSIGNED_SHORT:
        return fmt == GL_DEPTH_COMPONENT ? 2 : 0;
    case GL_UNSIGNED_INT:
        return fmt == GL_DEPTH_COMPONENT ? 4 : 0;
    case GLES_UNSIGNED_INT_24_8_OES:
        return fmt == GLES_DEPTH_STENCIL_OES ? 4 : 0;
    case GL_FLOAT:
        return 4 * gles_components(fmt);
    case GLES_HALF_FLOAT_OES:
        return 2 * gles_components(fmt);
    default:
        return 0;
    }
}

/* The pixel type the host takes for a guest one: only the half float is spelled differently. */
static GLenum gles_host_type(uint32_t type)
{
#ifndef GLES_HOST_EAGL
    if (type == GLES_HALF_FLOAT_OES) return GL_HALF_FLOAT_ARB;
#endif
    return type;
}

/* GL_UNPACK_ALIGNMENT in force, defaulting to ES 1.1's 4 if the guest never
 * set it. */
static uint32_t gles_unpack(void)
{
    return gh.unpack_alignment ? gh.unpack_alignment : 4;
}

/*
 * How many bytes a w*h image of `bpp` texels occupies in guest memory under the
 * current GL_UNPACK_ALIGNMENT.
 *
 * The last row is deliberately NOT padded. GL only pads *between* rows, and the
 * guest is entitled to allocate exactly this much -- so fetching a padded final
 * row can run off the end of the allocation and into an unmapped page, which
 * fails the read and drops the whole texture. Under-reading shears the image;
 * over-reading loses it entirely.
 */
static size_t gles_image_bytes(uint32_t w, uint32_t h, size_t bpp,
                               size_t align);

/*
 * A w*h upload as the guest's unpack state lays it out: the guest bytes it
 * covers, and the host unpack state that reads exactly those bytes. Staging --
 * guest texels or, for NULL pixels, zeros -- is sized from `bytes`, and the
 * host is given this alignment and row length right before the upload, so the
 * two can never disagree about how much the host reads. CoreAnimation uploads
 * CGImage backing stores with the Apple row-bytes extension; ignoring it
 * rejected the upload and left the texture black.
 */
typedef struct {
    size_t bytes;
    GLint alignment, row_length;    /* row_length 0: alignment rules */
} GLESUnpack;

static GLESUnpack gles_unpack_layout(uint32_t w, uint32_t h, size_t bpp)
{
    uint32_t rb = gh.unpack_row_bytes;

    if (rb && w && h && bpp && rb % bpp == 0 && rb >= w * bpp &&
        h <= GLES_MAX_TEX_BYTES / rb) {
        return (GLESUnpack){ (size_t)rb * (h - 1) + (size_t)w * bpp, 1, rb / bpp };
    }
    return (GLESUnpack){ gles_image_bytes(w, h, bpp, gles_unpack()), gles_unpack(), 0 };
}

static void gles_unpack_apply(const GLESUnpack *u)
{
    glPixelStorei(GL_UNPACK_ALIGNMENT, u->alignment);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, u->row_length);
}

static size_t gles_image_bytes(uint32_t w, uint32_t h, size_t bpp,
                               size_t align)
{
    if (!w || !h) {
        return 0;
    }
    /* Bound before multiplying: guest dimensions are unsigned ABI words. */
    if (!bpp || (align != 1 && align != 2 && align != 4 && align != 8) ||
        w > GLES_MAX_TEX_BYTES / bpp) {
        return SIZE_MAX;
    }
    size_t row = ((size_t)w * bpp + align - 1) & ~(align - 1);
    if (h > GLES_MAX_TEX_BYTES / row) {
        return SIZE_MAX;
    }
    return row * (h - 1) + (size_t)w * bpp;
}

static int64_t gles_reject(GLenum error)
{
    if (!gh.error) {
        gh.error = error;
    }
    return -1;
}

/* ---------------------------------------------------------------- refusals
 *
 * The A008 popover shadow rendered as a black box for days because the bridge's
 * refusals were one log line each in a stream nobody reads. Every path that
 * refuses, drops or degrades what the guest asked for now counts itself here
 * by name (the machine's gles-rejects property), so a test fails on the first
 * one, and under gles-debug=on paints what it would have left black magenta,
 * so a screenshot shows it too.
 */
typedef struct GLESReject {
    uint64_t count;
    uint64_t serial;    /* gles_rejects_serial when the count last moved */
} GLESReject;
static GHashTable *gles_rejects;
/* Moves with every count that does, so a host polling gles_host_refusals hears of each. The
 * table has its own lock: the host reads it from its own threads. */
static uint64_t gles_rejects_serial;
static GMutex gles_rejects_lock;
static bool gles_debug;

static bool gles_reject_note(const char *name, uint64_t n, bool at_least)
{
    GLESReject *r;
    uint64_t count;

    g_mutex_lock(&gles_rejects_lock);
    if (!gles_rejects) {
        gles_rejects = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    }
    /* Names carry guest values: past this many, the rest count under one. */
    if (g_hash_table_size(gles_rejects) >= 1024 && !g_hash_table_contains(gles_rejects, name)) {
        name = "refusals:more";
    }
    r = g_hash_table_lookup(gles_rejects, name);
    if (r) {
        count = at_least ? MAX(r->count, n) : r->count + n;
        if (count != r->count) {
            r->count = count;
            r->serial = ++gles_rejects_serial;
        }
        g_mutex_unlock(&gles_rejects_lock);
        return false;
    }
    r = g_new(GLESReject, 1);
    r->count = n;
    r->serial = ++gles_rejects_serial;
    g_hash_table_insert(gles_rejects, g_strdup(name), r);
    g_mutex_unlock(&gles_rejects_lock);
    fprintf(stderr, "[gles] REFUSED %s\n", name);
    return true;
}

static bool gles_refuse(const char *fmt, ...)
{
    char name[96];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(name, sizeof(name), fmt, ap);
    va_end(ap);
    GLES_ON_ANGLE(gles_angle_host_refuse("%s", name));
    return gles_reject_note(name, 1, false);
}

bool gles_host_refuse(const char *fmt, ...)
{
    char name[96];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(name, sizeof(name), fmt, ap);
    va_end(ap);
    GLES_ON_ANGLE(gles_angle_host_refuse("%s", name));
    return gles_reject_note(name, 1, false);
}

static gint gles_strcmp_data(gconstpointer a, gconstpointer b, gpointer d)
{
    return strcmp(a, b);
}

/* The GL call a refusal is about: the function of the wire id that is the first field after
 * these kinds' prefix, or the entry point a guest shim counted as unimplemented; "" for the rest. */
static const char *gles_reject_call(const char *name)
{
    static const char *const by_id[] = {
        "slot:", "glerror:", "bad-call:argc:", "bad-call:no-spill:", "guest-read:spill:",
    };
    static const char unimplemented[] = "shim:unimpl:";

    for (size_t i = 0; i < sizeof(by_id) / sizeof(by_id[0]); i++) {
        if (g_str_has_prefix(name, by_id[i])) {
            const char *digits = name + strlen(by_id[i]);
            char *end;
            unsigned long id = strtoul(digits, &end, 10);
            const char *fn = end > digits && (*end == ':' || !*end) && id <= UINT32_MAX ?
                gles_id_name(id) : "?";
            return strcmp(fn, "?") ? fn : "";
        }
    }
    if (g_str_has_prefix(name, unimplemented) && !g_str_has_prefix(name, "shim:unimpl:field:")) {
        return name + strlen(unimplemented);
    }
    return "";
}

/* The table, sorted by name: every entry (since NULL), or those whose count moved after *since. */
static char *gles_rejects_list(const uint64_t *since)
{
    GString *out = g_string_new(NULL);
    GList *keys = gles_rejects ?
        g_list_sort_with_data(g_hash_table_get_keys(gles_rejects),
                              gles_strcmp_data, NULL) : NULL;

    for (GList *k = keys; k; k = k->next) {
        const GLESReject *r = g_hash_table_lookup(gles_rejects, k->data);
        if (!since) {
            g_string_append_printf(out, "%s\t%" PRIu64 "\n", (char *)k->data, r->count);
        } else if (r->serial > *since) {
            g_string_append_printf(out, "%s\t%" PRIu64 "\t%s\n", (char *)k->data, r->count,
                                   gles_reject_call(k->data));
        }
    }
    g_list_free(keys);
    return g_string_free(out, false);
}

char *gles_host_rejects(void)
{
    GLES_ON_ANGLE(gles_angle_host_rejects());
    char *out;

    g_mutex_lock(&gles_rejects_lock);
    out = gles_rejects_list(NULL);
    g_mutex_unlock(&gles_rejects_lock);
    return out;
}

char *gles_host_refusals(uint64_t *serial)
{
    GLES_ON_ANGLE(gles_angle_host_refusals(serial));
    char *out = NULL;

    if (!serial) {
        return NULL;
    }
    g_mutex_lock(&gles_rejects_lock);
    if (*serial != gles_rejects_serial) {
        out = gles_rejects_list(serial);
        *serial = gles_rejects_serial;
    }
    g_mutex_unlock(&gles_rejects_lock);
    return out;
}

void gles_host_set_debug(bool on)
{
    GLES_ON_ANGLE_VOID(gles_angle_host_set_debug(on));
    gles_debug = on;
}

bool gles_host_debug(void)
{
    GLES_ON_ANGLE(gles_angle_host_debug());
    return gles_debug;
}

/*
 * The guest shims' log text (GLES_OP_LOG), which arrives a fragment at a time. Lines
 * are assembled and a line already printed 3 times is dropped after that, with a
 * count at each power of ten: mbxshim reports the same surface on every frame (two
 * lines a frame, ~55K a session and most of a 5 MB engine log on Android).
 * IT_GLES_VERBOSE prints everything.
 */
static void gles_guest_log(const char *text)
{
    static GString *line;
    static GHashTable *seen;
    static int verbose = -1;

    if (verbose < 0) {
        verbose = getenv("IT_GLES_VERBOSE") != NULL;
    }
    if (verbose) {
        fputs(text, stderr);
        return;
    }
    if (!line) {
        line = g_string_new(NULL);
        seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    for (const char *p = text; *p; p++) {
        g_string_append_c(line, *p);
        if (*p != '\n' && line->len < 1024) {
            continue;
        }
        uint64_t count = GPOINTER_TO_SIZE(g_hash_table_lookup(seen, line->str)) + 1;
        if (count <= 3) {
            fputs(line->str, stderr);
        } else if (count == 10 || count == 100 || count == 1000 || count == 10000 ||
                   count == 100000 || count == 1000000) {
            fprintf(stderr, "[gles] (the guest line below, %" PRIu64 " times)\n%s",
                    count, line->str);
        }
        if (g_hash_table_size(seen) < 4096 || count > 1) {
            g_hash_table_replace(seen, g_strdup(line->str), GSIZE_TO_POINTER(count));
        }
        g_string_truncate(line, 0);
    }
}

/* A guest shim's "[gles-reject] NAME COUNT" line (GLES_OP_LOG): the shim counts its own
 * refusals and reports each name at 1, 2, 4, 8... calls, so COUNT is a floor. */
static bool gles_shim_reject_line(const char *line)
{
    static const char tag[] = "[gles-reject] ";
    char name[80];
    unsigned long n = 1;
    int len = 0;

    if (strncmp(line, tag, sizeof(tag) - 1)) {
        return false;
    }
    if (sscanf(line + sizeof(tag) - 1, "%79s%n %lu", name, &len, &n) < 1) {
        return true;
    }
    gles_reject_note(name, n, true);
    return true;
}

/* The 'A008' of a surface format, or its hex when it is not four printable bytes. */
static const char *gles_fourcc(uint32_t f, char out[12])
{
    for (unsigned i = 0; i < 4; i++) {
        out[i] = f >> (24 - 8 * i);
        if (out[i] < 0x20 || out[i] > 0x7e) {
            snprintf(out, 12, "0x%08x", f);
            return out;
        }
    }
    out[4] = 0;
    return out;
}

/* Only expose formats our decoder accepts, never the host's unrelated list. */
static const GLint gles_compressed_formats[] = {
    0x8C00, 0x8C01, 0x8C02, 0x8C03, /* PVRTC */
    0x8B90, 0x8B91, 0x8B92, 0x8B93, 0x8B94, /* 4-bit palettes */
    0x8B95, 0x8B96, 0x8B97, 0x8B98, 0x8B99, /* 8-bit palettes */
};
/* How many of them glGet lists: the SGX driver's ES 2.0 context gives the PVRTC four alone, as ES 2.0 has no
 * OES_compressed_paletted_texture (NUM_COMPRESSED_TEXTURE_FORMATS 4; 14 in ES 1.1, the GLEngine adding the ten). */
static unsigned gles_compressed_count(void)
{
    return gh.api_version == 2 ? 4 : ARRAY_SIZE(gles_compressed_formats);
}

/* glGet has no capacity argument. Reject unknown pnames BEFORE host dispatch. */
static unsigned gles_query_count(uint32_t pname)
{
    switch (pname) {
    /* ES 2.0 (the iPad GLI shim) */
    case 0x8005:                        /* BLEND_COLOR */
        return 4;
    case 0x8869: case 0x8872: case 0x8B4C: case 0x8B4D: /* MAX_*ATTRIBS / TEXTURE_IMAGE_UNITS */
    case 0x8DFB: case 0x8DFC: case 0x8DFD:              /* MAX_*_VECTORS */
    case 0x8B8D: case 0x8DFA: case 0x8DF9:              /* CURRENT_PROGRAM, SHADER_COMPILER, NUM_SHADER_BINARY_FORMATS */
    case 0x8009: case 0x883D:                           /* BLEND_EQUATION_RGB/ALPHA */
    case 0x80C8: case 0x80C9: case 0x80CA: case 0x80CB: /* BLEND_{DST,SRC}_{RGB,ALPHA} */
    case 0x8800: case 0x8801: case 0x8802: case 0x8803: /* STENCIL_BACK_* */
    case 0x8CA3: case 0x8CA4: case 0x8CA5:
        return 1;
    case GL_COMPRESSED_TEXTURE_FORMATS:
        return gles_compressed_count();
    case GL_MODELVIEW_MATRIX:
    case GL_PROJECTION_MATRIX:
    case GL_TEXTURE_MATRIX:
        return 16;
    case GL_CURRENT_COLOR:
    case GL_CURRENT_TEXTURE_COORDS:
    case GL_COLOR_CLEAR_VALUE:
    case GL_COLOR_WRITEMASK:
    case GL_FOG_COLOR:
    case GL_LIGHT_MODEL_AMBIENT:
    case GL_VIEWPORT:
    case GL_SCISSOR_BOX:
        return 4;
    case GL_CURRENT_NORMAL:
    case GL_POINT_DISTANCE_ATTENUATION:
        return 3;
    case GL_DEPTH_RANGE:
    case GL_MAX_VIEWPORT_DIMS:
    case GL_ALIASED_POINT_SIZE_RANGE:
    case GL_ALIASED_LINE_WIDTH_RANGE:
    case GL_SMOOTH_POINT_SIZE_RANGE:
    case GL_SMOOTH_LINE_WIDTH_RANGE:
        return 2;
    case GL_ACTIVE_TEXTURE:
    case GL_CLIENT_ACTIVE_TEXTURE:
    case GL_MATRIX_PALETTE_OES: case GL_MAX_PALETTE_MATRICES_OES: case GL_MAX_VERTEX_UNITS_OES:
    case GL_CURRENT_PALETTE_MATRIX_OES: case GL_MATRIX_INDEX_ARRAY_OES: case GL_MATRIX_INDEX_ARRAY_SIZE_OES:
    case GL_MATRIX_INDEX_ARRAY_TYPE_OES: case GL_MATRIX_INDEX_ARRAY_STRIDE_OES:
    case GL_MATRIX_INDEX_ARRAY_BUFFER_BINDING_OES: case GL_WEIGHT_ARRAY_OES: case GL_WEIGHT_ARRAY_SIZE_OES:
    case GL_WEIGHT_ARRAY_TYPE_OES: case GL_WEIGHT_ARRAY_STRIDE_OES: case GL_WEIGHT_ARRAY_BUFFER_BINDING_OES:
    case GL_ALPHA_TEST:
    case GL_ALPHA_TEST_FUNC:
    case GL_ALPHA_TEST_REF:
    case GL_ALPHA_BITS:
    case GL_BLEND:
    case GL_BLEND_SRC:
    case GL_BLEND_DST:
    case GL_BLUE_BITS:
    case GL_COLOR_ARRAY:
    case GL_COLOR_ARRAY_SIZE:
    case GL_COLOR_ARRAY_STRIDE:
    case GL_COLOR_ARRAY_TYPE:
    case GL_COLOR_LOGIC_OP:
    case GL_CULL_FACE:
    case GL_CULL_FACE_MODE:
    case GL_DEPTH_BITS:
    case GL_DEPTH_CLEAR_VALUE:
    case GL_DEPTH_FUNC:
    case GL_DEPTH_TEST:
    case GL_DEPTH_WRITEMASK:
    case GL_DITHER:
    case GL_FOG:
    case GL_FOG_DENSITY:
    case GL_FOG_START:
    case GL_FOG_END:
    case GL_FOG_MODE:
    case GL_FOG_HINT:
    case GL_FRONT_FACE:
    case GL_GREEN_BITS:
    case GL_LIGHTING:
    case GL_LIGHT_MODEL_TWO_SIDE:
    case GL_LINE_SMOOTH:
    case GL_LINE_SMOOTH_HINT:
    case GL_LINE_WIDTH:
    case GL_LOGIC_OP_MODE:
    case GL_MATRIX_MODE:
    case GL_MAX_CLIP_PLANES:
    case GL_MAX_LIGHTS:
    case GL_MAX_MODELVIEW_STACK_DEPTH:
    case GL_MAX_PROJECTION_STACK_DEPTH:
    case GL_MAX_TEXTURE_SIZE:
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    case GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB:
    case GL_TEXTURE_BINDING_RECTANGLE_ARB:
#endif
    case GL_MAX_TEXTURE_STACK_DEPTH:
    case GL_MAX_TEXTURE_UNITS:
    case GL_MODELVIEW_STACK_DEPTH:
    case GL_NORMAL_ARRAY:
    case GL_NORMAL_ARRAY_STRIDE:
    case GL_NORMAL_ARRAY_TYPE:
    case GL_NORMALIZE:
    case GL_PACK_ALIGNMENT:
    case GL_PERSPECTIVE_CORRECTION_HINT:
    case GL_POINT_SIZE:
    case GL_POINT_SMOOTH:
    case GL_POINT_SMOOTH_HINT:
    case GL_POLYGON_OFFSET_FACTOR:
    case GL_POLYGON_OFFSET_UNITS:
    case GL_POLYGON_OFFSET_FILL:
    case GL_PROJECTION_STACK_DEPTH:
    case GL_RED_BITS:
    case GL_RESCALE_NORMAL:
    case GL_SAMPLE_ALPHA_TO_COVERAGE:
    case GL_SAMPLE_ALPHA_TO_ONE:
    case GL_SAMPLE_COVERAGE:
    case GL_SAMPLE_COVERAGE_VALUE:
    case GL_SAMPLE_COVERAGE_INVERT:
    case GL_SAMPLE_BUFFERS:
    case GL_SAMPLES:
    case GL_SCISSOR_TEST:
    case GL_STENCIL_BITS:
    case GL_STENCIL_CLEAR_VALUE:
    case GL_STENCIL_FAIL:
    case GL_STENCIL_FUNC:
    case GL_STENCIL_PASS_DEPTH_FAIL:
    case GL_STENCIL_PASS_DEPTH_PASS:
    case GL_STENCIL_REF:
    case GL_STENCIL_TEST:
    case GL_STENCIL_VALUE_MASK:
    case GL_STENCIL_WRITEMASK:
    case GL_SUBPIXEL_BITS:
    case GL_TEXTURE_2D:
    case GL_TEXTURE_BINDING_2D:
    case GL_TEXTURE_COORD_ARRAY:
    case GL_TEXTURE_COORD_ARRAY_SIZE:
    case GL_TEXTURE_COORD_ARRAY_STRIDE:
    case GL_TEXTURE_COORD_ARRAY_TYPE:
    case GL_TEXTURE_STACK_DEPTH:
    case GL_UNPACK_ALIGNMENT:
    case GL_VERTEX_ARRAY:
    case GL_VERTEX_ARRAY_SIZE:
    case GL_VERTEX_ARRAY_STRIDE:
    case GL_VERTEX_ARRAY_TYPE:
    case GL_MULTISAMPLE:
    case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
    case GL_POINT_SIZE_MIN:
    case GL_POINT_SIZE_MAX:
    case GL_POINT_FADE_THRESHOLD_SIZE:
    case GL_GENERATE_MIPMAP_HINT:
    case GL_MAX_ELEMENTS_VERTICES:
    case GL_MAX_ELEMENTS_INDICES:
    case GL_COLOR_MATERIAL:
    case GL_ARRAY_BUFFER_BINDING:
    case 0x8824: /* MAX_DRAW_BUFFERS: ES2 fetch has only color attachment zero */
    case 0x8a52: /* FRAGMENT_SHADER_DISCARDS_SAMPLES_EXT */
    case 0x85b5: /* GL_VERTEX_ARRAY_BINDING_OES */
    case GL_ELEMENT_ARRAY_BUFFER_BINDING:
    case GL_VERTEX_ARRAY_BUFFER_BINDING:
    case GL_NORMAL_ARRAY_BUFFER_BINDING:
    case GL_COLOR_ARRAY_BUFFER_BINDING:
    case GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING:
    case 0x8B9A: /* GL_IMPLEMENTATION_COLOR_READ_TYPE_OES */
    case 0x8B9B: /* GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES */
    case 0x8CA6: /* GL_FRAMEBUFFER_BINDING_OES / GL_DRAW_FRAMEBUFFER_BINDING_APPLE */
    case 0x8CA7: /* GL_RENDERBUFFER_BINDING_OES */
    case 0x8CAA: /* GL_READ_FRAMEBUFFER_BINDING_APPLE */
    case 0x84E8: /* GL_MAX_RENDERBUFFER_SIZE_OES */
    /* The extension queries these drivers answer, same tokens on the desktop: anisotropy
     * and LOD-bias limits, point sprites, cube maps, APPLE multisample (answered 0 above). */
    case 0x84FF: case 0x84FD: case 0x8861: case 0x8513: case 0x8514: case 0x851C: case 0x8D57:
        return 1;
    default:
        if ((pname >= GL_LIGHT0 && pname <= GL_LIGHT7) ||
            (pname >= GL_CLIP_PLANE0 && pname <= GL_CLIP_PLANE5)) {
            return 1;
        }
        return 0;
    }
}

/* ------------------------------------------------- compressed textures ---- */

/*
 * PVRTC and the paletted formats, decoded on the CPU.
 *
 * PVRTC was THE texture format on the PowerVR MBX, so a large share of the
 * 2008-2010 catalog uploads nothing else -- and desktop CGL has no PVRTC at
 * all, nor does any GL this ever runs on outside iOS. So the choice is decode
 * it here or render those titles untextured.
 *
 * A WARNING ABOUT `.pvr` FILES, because it cost a wrong assumption once
 * already: a .pvr is a CONTAINER, not a format. Decoding the 52-byte PVR v2
 * headers in one shipping title's bundle found only four of its nine .pvr
 * assets were actually PVRTC; the other five were uncompressed RGBA4444 merely
 * stored in a .pvr. Nothing here may key off a file extension or an asset
 * pipeline's habits -- the only trustworthy signal is the `internalformat`
 * enum the guest passes, and that is what is switched on below.
 */
#define PVRTC_RGB_4BPP    0x8C00
#define PVRTC_RGB_2BPP    0x8C01
#define PVRTC_RGBA_4BPP   0x8C02
#define PVRTC_RGBA_2BPP   0x8C03
#define GLES_PALETTE_FIRST 0x8B90
#define GLES_PALETTE_LAST  0x8B99

static bool gles_is_pvrtc(uint32_t f)
{
    return f >= PVRTC_RGB_4BPP && f <= PVRTC_RGBA_2BPP;
}

static bool gles_is_paletted(uint32_t f)
{
    return f >= GLES_PALETTE_FIRST && f <= GLES_PALETTE_LAST;
}

static bool pvrtc_decode(const uint8_t *src, uint32_t w, uint32_t h, int bpp,
                         bool alpha, bool padded, uint8_t *dst)
{
    return ltm_pvrtc_decode(src, w, h, bpp, alpha, padded, dst);
}

/*
 * Bytes a PVRTC1 image of this size occupies, or 0 if the size is not one the
 * format can express.
 */
static size_t pvrtc_size(uint32_t w, uint32_t h, int bpp)
{
    uint32_t cw = (bpp == 2) ? 8 : 4;
    uint32_t bw, bh;

    if (!w || !h || (w & (w - 1)) || (h & (h - 1))) {
        return 0;
    }
    /* Levels below one block still occupy a whole block. See pvrtc_decode. */
    bw = w / cw ? w / cw : 1;
    bh = h / 4 ? h / 4 : 1;
    return (size_t)bw * bh * 8;
}

/*
 * The paletted formats: a palette of 16 or 256 entries followed by the index
 * data for EVERY mip level, back to back. Cheap next to PVRTC -- a lookup and a
 * channel widening -- and worth having in the same pass because a title that
 * ships one usually ships no uncompressed fallback.
 */
static bool gles_palette_info(uint32_t fmt, unsigned *idx_bits,
                              unsigned *entry_bytes, uint32_t *type)
{
    if (!gles_is_paletted(fmt)) {
        return false;
    }
    *idx_bits = (fmt <= 0x8B94) ? 4 : 8;
    switch ((fmt - GLES_PALETTE_FIRST) % 5) {
    case 0: *entry_bytes = 3; *type = GL_RGB;  break;   /* RGB8    */
    case 1: *entry_bytes = 4; *type = GL_RGBA; break;   /* RGBA8   */
    case 2: *entry_bytes = 2; *type = GL_UNSIGNED_SHORT_5_6_5;   break;
    case 3: *entry_bytes = 2; *type = GL_UNSIGNED_SHORT_4_4_4_4; break;
    default:*entry_bytes = 2; *type = GL_UNSIGNED_SHORT_5_5_5_1; break;
    }
    return true;
}

static void gles_palette_entry(const uint8_t *e, uint32_t type, uint8_t out[4])
{
    unsigned v;

    switch (type) {
    case GL_RGB:
        out[0] = e[0]; out[1] = e[1]; out[2] = e[2]; out[3] = 0xff;
        return;
    case GL_RGBA:
        out[0] = e[0]; out[1] = e[1]; out[2] = e[2]; out[3] = e[3];
        return;
    default:
        break;
    }
    /* 16-bit entries are the app's native (little-endian) shorts, as Mesa
     * and the device read them. Big-endian made Wolfenstein RPG's
     * PALETTE8_RGB5_A1 walls noise with random alpha (issue 15). */
    v = e[0] | ((unsigned)e[1] << 8);
    if (type == GL_UNSIGNED_SHORT_5_6_5) {
        out[0] = (v >> 11) * 255 / 31;
        out[1] = ((v >> 5) & 0x3f) * 255 / 63;
        out[2] = (v & 0x1f) * 255 / 31;
        out[3] = 0xff;
    } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
        out[0] = (v >> 12) * 17;
        out[1] = ((v >> 8) & 0xf) * 17;
        out[2] = ((v >> 4) & 0xf) * 17;
        out[3] = (v & 0xf) * 17;
    } else {                                   /* 5_5_5_1 */
        out[0] = (v >> 11) * 255 / 31;
        out[1] = ((v >> 6) & 0x1f) * 255 / 31;
        out[2] = ((v >> 1) & 0x1f) * 255 / 31;
        out[3] = (v & 1) ? 0xff : 0;
    }
}

/*
 * Decode one mip level of paletted index data to RGBA8. `idx` points at that
 * level's indices; returns how many index bytes it consumed.
 */
static size_t gles_palette_level(const uint8_t *pal, uint32_t type,
                                 const uint8_t *idx, unsigned idx_bits,
                                 unsigned entry_bytes, uint32_t w, uint32_t h,
                                 uint8_t *dst)
{
    size_t n = (size_t)w * h, i;

    for (i = 0; i < n; i++) {
        unsigned e = (idx_bits == 8) ? idx[i]
                                     : ((i & 1) ? (idx[i / 2] & 0xf)
                                                : (idx[i / 2] >> 4));

        gles_palette_entry(pal + (size_t)e * entry_bytes, type, dst + i * 4);
    }
    return (idx_bits == 8) ? n : (n + 1) / 2;
}

/*
 * Say what a decode actually produced, once per distinct format and size.
 *
 * "The texture is wrong" and "the texture never arrived" look identical from
 * the panel -- both render as a flat fill -- and this layer can produce either.
 * The mean channel values separate them at a glance: real art is never flat,
 * and a decoder that has silently degenerated reports 255,255,255 here while
 * the app looks like it is drawing nothing. Bounded to one line per format and
 * size, so a mip chain costs a handful of lines at load time and nothing after.
 */
static void gles_report_decode(uint32_t fmt, uint32_t w, uint32_t h,
                               const uint8_t *rgba)
{
    static struct { uint32_t fmt, w, h; } seen[32];
    static unsigned n_seen;
    uint64_t sum[4] = { 0, 0, 0, 0 };
    size_t n = (size_t)w * h, i;
    unsigned c;

    for (i = 0; i < n_seen; i++) {
        if (seen[i].fmt == fmt && seen[i].w == w && seen[i].h == h) {
            return;
        }
    }
    if (n_seen == ARRAY_SIZE(seen)) {
        return;
    }
    seen[n_seen++] = (typeof(seen[0])){ fmt, w, h };

    for (i = 0; i < n; i++) {
        for (c = 0; c < 4; c++) {
            sum[c] += rgba[i * 4 + c];
        }
    }
    fprintf(stderr, "[gles] decoded 0x%x %ux%u -> mean rgba %llu,%llu,%llu,%llu"
            "%s\n", fmt, w, h,
            (unsigned long long)(sum[0] / n), (unsigned long long)(sum[1] / n),
            (unsigned long long)(sum[2] / n), (unsigned long long)(sum[3] / n),
            (sum[0] / n == 255 && sum[1] / n == 255 && sum[2] / n == 255)
                ? "  (FLAT WHITE -- decode produced nothing)" : "");
}

/*
 * Grow-and-keep staging for the decoded RGBA8.
 */
static uint8_t *gles_decode_buf(size_t n)
{
    if (n > GLES_MAX_TEX_BYTES) {
        return NULL;
    }
    return gles_scratch(&gh.decbuf, &gh.decbuf_size, n, "decode");
}

/*
 * Decode a known image and check the pixels, once, at startup.
 *
 * This exists because every failure mode of this decoder is a picture: a
 * transposed twiddle, a swapped endpoint, an off-by-one modulation table all
 * produce something that renders, and none of them produce an error. Without a
 * check that names the expected bytes, a refactor can break the format
 * silently and the only symptom is that one game's art looks wrong -- which is
 * exactly the report nobody can act on.
 *
 * The fixture is a 2x2 block grid (8x8 texels) whose four blocks are flat
 * white, green, red and black. Reading the four block centers back therefore
 * tests the endpoint unpack, the interpolation weights (a center must land on
 * its own block's color exactly, with zero bleed) and the twiddle order --
 * green and red are placed so that a row-major block order swaps them.
 */

/*
 * Fetch `n` bytes of guest pixel data into the reusable texture staging buffer.
 * Returns the buffer, or NULL on an out-of-range size or a failed read (the
 * caller skips the upload). Grows the buffer and keeps it, so a per-frame
 * streaming upload does not allocate.
 */
/*
 * `n` zero bytes, for a texture the guest allocated without contents.
 *
 * Grow-and-keep like the other staging buffers, but this one has to be cleared
 * every time: it is handed to GL as image data, and a previous, larger upload
 * would otherwise show through as the tail of the new one.
 */
static const uint8_t *gles_zeroed(size_t n)
{
    if (n > GLES_MAX_TEX_BYTES) {
        if (gles_refuse("cap:zero-fill")) {
            fprintf(stderr, "[gles] zero-fill of %zu bytes exceeds cap; dropped\n", n);
        }
        return NULL;
    }
    if (!gles_scratch(&gh.zerobuf, &gh.zerobuf_size, n, "zero-fill")) {
        return NULL;
    }
    memset(gh.zerobuf, 0, n);
    return gh.zerobuf;
}

static const uint8_t *gles_fetch_texels(CPUState *cpu, uint32_t pixels,
                                        size_t n, const char *who)
{
    if (n > GLES_MAX_TEX_BYTES) {
        if (gles_refuse("cap:%s", who)) {
            fprintf(stderr, "[gles] %s: %zu-byte upload exceeds cap; dropped\n", who, n);
        }
        return NULL;
    }
    if (!gles_scratch(&gh.txbuf, &gh.txbuf_size, n, who)) {
        return NULL;
    }
    if (gles_guest_rw(cpu, pixels, gh.txbuf, n, 0) != 0) {
        if (!gles_guest_fault_pending() && gles_refuse("guest-read:%s", who)) {
            fprintf(stderr, "[gles] %s: cannot read %zu bytes at guest 0x%08x\n",
                    who, n, pixels);
        }
        return NULL;
    }
    return gh.txbuf;
}

/*
 * Report a draw the host rejected, once per distinct error.
 *
 * A rejected draw is silent: the frame simply comes out missing whatever that
 * call would have contributed, which is indistinguishable from the app not
 * having drawn it. Cube Runner renders its obstacles with one glDrawElements
 * each, so "no cubes on screen" and "every cube draw returned GL_INVALID_ENUM"
 * look exactly the same from outside.
 */
/*
 * Texturing is on but no unit has a coordinate array. Every fragment then
 * samples the same texel, which draws as FLAT UNTEXTURED COLOR with the
 * geometry and lighting still perfectly correct -- so it reads as "textures are
 * broken" rather than as a client-array problem, and it is exactly what a
 * single-texcoord-slot bug produces once an app touches unit 1. Warned once.
 */
static void gles_check_texcoords(void)
{
    static bool warned;

    if (warned || !gles_fixed_host() || !glIsEnabled(GL_TEXTURE_2D) || gles_texcoord_mask()) {
        return;
    }
    warned = true;
    fprintf(stderr, "[gles] drawing with GL_TEXTURE_2D enabled but NO texture "
            "coordinate array on any unit -- every fragment samples one texel, "
            "which looks like flat untextured color\n");
}

/*
 * Is the framebuffer we are about to draw into actually complete?
 *
 * Checking only inside glCheckFramebufferStatus is not enough, because that
 * reports what the GUEST asked about, whenever it happened to ask. An app that
 * checks once at startup and later swaps in a different color attachment gets
 * no second opinion -- and a draw into an incomplete framebuffer produces
 * nothing at all, silently, which is indistinguishable from a dozen other
 * causes of a blank screen. Warned once per framebuffer name.
 */
static void gles_check_fb_complete(void)
{
    GLenum st;

    /*
     * NOT gated behind IT_GLES_STRICT. This one has to be on by default: an
     * incomplete framebuffer draws nothing, and the resulting blank screen is
     * indistinguishable from every other cause of a blank screen. A diagnostic
     * you only get by knowing a flag exists is not a diagnostic -- this stayed
     * silent through two rounds of debugging Labyrinth for exactly that reason.
     *
     * The cost is one glCheckFramebufferStatus per render-target change rather
     * than per draw, which is nothing.
     */
    if (!gh.fb_dirty) {
        return;
    }
    gh.fb_dirty = false;
    st = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
    if (st == GL_FRAMEBUFFER_COMPLETE_EXT) {
        return;
    }
    if (gles_refuse("fb-incomplete:0x%x", st)) {
        fprintf(stderr, "[gles] DRAWING INTO INCOMPLETE framebuffer %u (host %u, "
                "status 0x%x) -- this draw produces nothing\n",
                gh.bound_framebuffer, gles_host_fbo(gh.bound_framebuffer), st);
    }
}

/*
 * End of frame on a TILE-BASED DEFERRED renderer.
 *
 * The MBX is a PowerVR: it renders into tile memory and resolves only the
 * color buffer out to the framebuffer. Depth and stencil live and die inside
 * the tile, so every frame begins with them fresh whether or not the app asked
 * -- and omitting glClear(GL_DEPTH_BUFFER_BIT) was normal practice on that
 * hardware because the clear bought nothing.
 *
 * Our host GL has an ordinary persistent depth renderbuffer, so those apps got
 * frame 1 correct and then a depth buffer full of near values that z-failed
 * every fragment afterwards. The screen goes to whatever the color clear is
 * and stays there, with the app still submitting geometry at full rate --
 * Labyrinth's white level, which enables GL_DEPTH_TEST, writes depth, and
 * clears color only.
 *
 * glClear honors depth/stencil write masks and the scissor box. Override
 * them for the clear and restore them afterwards, so guest masks cannot
 * preserve stale depth or stencil into the next frame.
 */
static void gles_frame_end(void)
{
    GLboolean depth_mask = GL_TRUE;
    GLint stencil_mask;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);

    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_mask);
    glStencilMask(~0u);
    if (!depth_mask) {
        glDepthMask(GL_TRUE);
    }
    if (scissor) {
        glDisable(GL_SCISSOR_TEST);
    }
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glStencilMask((GLuint)stencil_mask);
    if (scissor) {
        glEnable(GL_SCISSOR_TEST);
    }
    if (!depth_mask) {
        glDepthMask(GL_FALSE);
    }

    /* Say so once, because it changes what the app sees. An app relying on the
     * tile behavior renders correctly BECAUSE of this; without it the symptom
     * is a screen frozen at the clear color from frame 2 onward. */
    if (!gh.depth_cleared_this_frame && glIsEnabled(GL_DEPTH_TEST)) {
        static bool warned;

        if (!warned) {
            warned = true;
            fprintf(stderr, "[gles] the guest depth-tests but never clears "
                    "depth; invalidating it per frame as the tile-based MBX "
                    "does, which host GL would otherwise persist\n");
        }
    }
    gh.depth_cleared_this_frame = false;
}

#ifdef GLES_HOST_WEBGL
static uint32_t gles_cur_ctx;
/* 1 + the context that has drawn with depth and not yet shown it: of a state saved now the depth would be missing. */
static uint32_t gles_half_drawn;
static bool gles_stop_wanted;

bool gles_stop_when_drawn(bool want)
{
    bool half;

    qatomic_set(&gles_stop_wanted, want);
    smp_mb();       /* the frame may end just now: then it sees the wish, or this its end */
    half = qatomic_read(&gles_half_drawn);
    if (!half) qatomic_set(&gles_stop_wanted, false);
    return half;
}
static void gles_frame_shown(void)
{
    if (gles_half_drawn != gles_cur_ctx + 1) return;
    qatomic_set(&gles_half_drawn, 0);
    if (qatomic_xchg(&gles_stop_wanted, false)) cpu_stop_current();
}
#else
static void gles_frame_shown(void) {}
#endif

static void gles_check_draw(const char *what, uint32_t mode, uint32_t count)
{
    GLenum e;
    uint64_t t0;

#ifdef GLES_HOST_WEBGL
    if (glIsEnabled(GL_DEPTH_TEST)) qatomic_set(&gles_half_drawn, gles_cur_ctx + 1);
#endif
    if (gles_is_drawable(gh.bound_framebuffer)) {
        gh.draws_drawable++;
    } else {
        gh.draws_offscreen++;
        gh.offscreen_draws_here++;
        /*
         * Offscreen draws are few and decide a whole texture, so each one is
         * worth a line. A render-to-texture that comes back flat is either not
         * sampling what it thinks (texture 0 / an incomplete texture), or
         * multiplying itself away (color or blend), and only the per-draw
         * state says which.
         */
        if (gh.draws_offscreen <= 16 && gles_fixed_host()) {
            GLint tex = 0, sb = 0, db = 0;
            GLfloat col[4] = { 0, 0, 0, 0 };

            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
            glGetIntegerv(GL_BLEND_SRC, &sb);
            glGetIntegerv(GL_BLEND_DST, &db);
            glGetFloatv(GL_CURRENT_COLOR, col);
            fprintf(stderr, "[gles]   offscreen draw %s mode=0x%x count=%u "
                    "tex2d=%d bound_tex=%d color=(%.2f %.2f %.2f %.2f) "
                    "blend=%d(0x%x,0x%x) lighting=%d texunits=0x%02x\n",
                    what, mode, count, glIsEnabled(GL_TEXTURE_2D), tex,
                    col[0], col[1], col[2], col[3], glIsEnabled(GL_BLEND),
                    sb, db, glIsEnabled(GL_LIGHTING), gles_texcoord_mask());
        }
    }
    if (!gh.vis_captured && gles_fixed_host()) {
        gh.vis_captured = true;
        glGetFloatv(GL_PROJECTION_MATRIX, gh.vis_proj);
        glGetFloatv(GL_MODELVIEW_MATRIX, gh.vis_mv);
        glGetIntegerv(GL_DEPTH_FUNC, &gh.vis_func);
        glGetIntegerv(GL_BLEND_SRC, &gh.vis_src);
        glGetIntegerv(GL_BLEND_DST, &gh.vis_dst);
        gh.vis_depth = glIsEnabled(GL_DEPTH_TEST);
        gh.vis_blend = glIsEnabled(GL_BLEND);
        gh.vis_tex2d = glIsEnabled(GL_TEXTURE_2D);
        gh.vis_cull  = glIsEnabled(GL_CULL_FACE);
        gh.vis_units = gles_texcoord_mask();
        gh.vis_fb = gh.bound_framebuffer;
    }

    /* Both of these are ALWAYS on -- see the note in gles_check_fb_complete. */
    gles_check_fb_complete();
    gles_check_texcoords();

    /* See IT_GLES_STRICT: this is a queue drain, once per draw. */
    if (!gles_strict) {
        return;
    }
    t0 = gles_t();
    e = glGetError();
    gh.t_err += gles_t() - t0;

    if (e == GL_NO_ERROR) {
        return;
    }
    if (gles_refuse("draw-error:0x%x", e)) {
        fprintf(stderr, "[gles] %s(mode=0x%x, count=%u) -> GL error 0x%x\n",
                what, mode, count, e);
    }
    gles_debug_mark();
}

/*
 * Log one frame's worth of draws, in order, with the state that decides
 * whether each one is visible.
 *
 * Order is the thing a state dump cannot show. Cube Runner's gameplay and its
 * title flythrough have byte-identical GL state at end of frame and submit
 * about the same number of cube draws, yet only the title screen shows any --
 * so the difference has to be in what is drawn when, and against what depth
 * state. The gameplay screen is two flat color bands, which is what two
 * full-screen quads drawn last would look like.
 */

/*
 * The first few POSITIONS this draw will actually use, decoded out of the
 * buffer we fetched from guest memory.
 *
 * Every previous trace printed the modelview translation, which is where the
 * cube was PUT -- not what it is made of. A cube whose fetched vertices are
 * degenerate collapses to nothing while its translation still reads as a
 * perfectly sensible position, so the placement always looked innocent.
 * Fetching these arrays correctly is our job, and a wrong stride, offset, type
 * or pointer on one code path is exactly the defect this layer can produce and
 * then report success for.
 */
static void gles_trace_vertices(void)
{
    const GLESArray *a = &gh.vertex;
    unsigned i, c, n = 3;
    float lo[4], hi[4];

    if (!a->enabled || !a->size) {
        fprintf(stderr, "[gles]     positions: NO VERTEX ARRAY BOUND\n");
        return;
    }
    /*
     * A VBO-sourced array never fills the guest-VA scratch -- its bytes come
     * straight from the stored buffer -- so printing a->buf here would show
     * whatever the last client-array draw left behind. That is a trace that
     * lies, and this trace exists precisely to settle "did the geometry arrive
     * correctly", so it has to read the source the draw actually used.
     */
    if (a->vbo) {
        if (a->ptr >= a->vbo->size) {
            fprintf(stderr, "[gles]     positions: VBO offset %u past a "
                    "%zu-byte buffer\n", a->ptr, a->vbo->size);
            return;
        }
    } else if (!a->buf) {
        fprintf(stderr, "[gles]     positions: NO VERTEX ARRAY BOUND\n");
        return;
    }
    for (c = 0; c < a->size && c < 4; c++) {
        lo[c] = 1e30f;
        hi[c] = -1e30f;
    }
    fprintf(stderr, "[gles]     positions type=0x%x size=%u stride=%u ptr=0x%08x:",
            a->type, a->size, a->stride, a->ptr);
    for (i = 0; i < n; i++) {
        uint32_t esz = gles_type_size(a->type) * a->size;
        uint32_t stride = a->stride ? a->stride : esz;
        const uint8_t *src = a->vbo ? a->vbo->data + a->ptr : a->buf;
        size_t avail = a->vbo ? a->vbo->size - a->ptr : a->buf_size;
        const uint8_t *row = src + (size_t)stride * i;

        if (!esz || !gles_range_ok((uint64_t)stride * i, esz, avail)) {
            break;
        }
        fprintf(stderr, " (");
        for (c = 0; c < a->size && c < 4; c++) {
            float v;

            switch (a->type) {
            case GL_FLOAT:  v = ((const float *)row)[c];               break;
            case GL_BYTE:   v = ((const int8_t *)row)[c];              break;
            case GL_SHORT:  v = ((const int16_t *)row)[c];             break;
            case GLES_FIXED: v = ((const int32_t *)row)[c] / 65536.0f; break;
            default:        v = 0;                                     break;
            }
            fprintf(stderr, "%s%.3f", c ? " " : "", v);
            if (v < lo[c]) {
                lo[c] = v;
            }
            if (v > hi[c]) {
                hi[c] = v;
            }
        }
        fprintf(stderr, ")");
    }
    /* A cube that fetched correctly spans a real extent on every axis; one
     * that fetched zeros spans nothing and draws nothing. */
    fprintf(stderr, "  extent=(");
    for (c = 0; c < a->size && c < 4; c++) {
        fprintf(stderr, "%s%.3f", c ? " " : "", hi[c] - lo[c]);
    }
    fprintf(stderr, ")\n");
}

static void gles_trace_draw(const char *what, uint32_t mode, uint32_t count)
{
    gles_draw_diagnostic();
    GLfloat mv[16], cur_col[4], mat_dif[4], line_width = 0;
    GLboolean depth_mask = 0;
    GLint src = 0, dst = 0;

    if (gh.trace_draws <= 0) {
        return;
    }
    gh.trace_draws--;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    glGetFloatv(GL_MODELVIEW_MATRIX, mv);
    /*
     * The state that decides whether a LINE is visible is not the set that
     * decides it for a triangle, and this app splits cleanly along that line:
     * its title flythrough is 100% GL_TRIANGLES and renders, its gameplay
     * obstacles are 100% GL_LINE_STRIP and do not. A zero line width, a zero
     * alpha under an enabled blend, or a color array that is off for these
     * draws would each produce exactly nothing, and none of the three is
     * visible in the geometry -- which is why the geometry looked innocent for
     * so long.
     */
    glGetFloatv(GL_LINE_WIDTH, &line_width);
    glGetFloatv(GL_CURRENT_COLOR, cur_col);
    glGetMaterialfv(GL_FRONT, GL_DIFFUSE, mat_dif);
    glGetIntegerv(GL_BLEND_SRC, &src);
    glGetIntegerv(GL_BLEND_DST, &dst);
    fprintf(stderr, "[gles]   f%" PRIu64 " draw %-14s mode=0x%x count=%-4u depthmask=%d "
            "depthtest=%d xyz=(%.2f %.2f %.2f)\n"
            "[gles]     linewidth=%.2f blend=%d(src=0x%x dst=0x%x) "
            "color=(%.2f %.2f %.2f %.2f) matdiffuse=(%.2f %.2f %.2f %.2f) "
            "arrays vtx=%u col=%u nrm=%u texunits=0x%02x lighting=%d\n",
            gh.presents, what, mode, count, depth_mask,
            glIsEnabled(GL_DEPTH_TEST), mv[12], mv[13], mv[14],
            line_width, glIsEnabled(GL_BLEND), (unsigned)src, (unsigned)dst,
            cur_col[0], cur_col[1], cur_col[2], cur_col[3],
            mat_dif[0], mat_dif[1], mat_dif[2], mat_dif[3],
            gh.vertex.enabled, gh.color.enabled, gh.normal.enabled,
            gles_texcoord_mask(), glIsEnabled(GL_LIGHTING));
    /*
     * The PROJECTION in force for THIS draw, not the one left at end of frame.
     * The end-of-frame state dump always caught the 2D HUD's ortho, so a broken
     * perspective matrix for the 3D pass could never be seen -- and geometry
     * that is transformed to nothing looks exactly like geometry that was never
     * submitted. m[11] tells the two projections apart at a glance: -1 for a
     * frustum, 0 for an ortho.
     */
    {
        float pr[16];
        glGetFloatv(GL_PROJECTION_MATRIX, pr);
        fprintf(stderr, "[gles]     projection diag=(%.4f %.4f %.4f) "
                "m[11]=%.2f m[14]=%.3f viewport-ok\n",
                pr[0], pr[5], pr[10], pr[11], pr[14]);
    }
    gles_trace_vertices();
}

static void gles_unbind_arrays(uint32_t bound)
{
    GLESArray *arrays[] = { &gh.vertex, &gh.color, &gh.normal };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(arrays); i++) {
        if (bound & (1u << i)) {
            glDisableClientState(arrays[i]->client_state);
        }
    }
    for (i = 0; i < GLES_MAX_TEXUNITS; i++) {
        if (bound & (1u << (GLES_TEXCOORD_BIT + i))) {
            glClientActiveTexture(GL_TEXTURE0 + i);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        }
    }
    glClientActiveTexture(GL_TEXTURE0 + gh.client_active_unit);
    if (bound & (1u << GLES_SKIN_BIT)) {
        GLint mode = GL_MODELVIEW;
        glGetIntegerv(GL_MATRIX_MODE, &mode);
        glMatrixMode(GL_MODELVIEW);
        glPopMatrix();
        glMatrixMode(mode);
    }
}

/*
 * Read a small run of floats out of guest memory -- the argument of the *fv
 * setters and of glMultMatrixf; integer vectors have the same word size.
 *
 * Returns false if the guest pointer is unreadable, and the caller drops the
 * call rather than applying whatever was left in the buffer.
 */
static bool gles_fetch_params(CPUState *cpu, uint32_t ptr, unsigned n,
                                      void *out)
{
    if (!ptr || !n || n > 16 || (uint64_t)ptr + n * 4 > UINT64_C(0x100000000)) {
        gles_refuse("guest-read:params");
        return false;
    }
    if (gles_guest_rw(cpu, ptr, (uint8_t *)out, n * sizeof(float), 0)
        != 0) {
        if (!gles_guest_fault_pending() && gles_refuse("guest-read:params")) {
            fprintf(stderr, "[gles] cannot read %u parameters at guest 0x%08x\n",
                    n, ptr);
        }
        return false;
    }
    return true;
}

/*
 * How many floats a *fv parameter carries. GL says the count depends on the
 * pname, and reading four where the guest allocated one walks off the end of
 * its buffer, so this is not a detail that can be rounded up to 4.
 */
static unsigned gles_light_nparams(uint32_t pname)
{
    switch (pname) {
    case GL_AMBIENT:                /* 0x1200 */
    case GL_DIFFUSE:                /* 0x1201 */
    case GL_SPECULAR:               /* 0x1202 */
    case GL_POSITION:               /* 0x1203 */
        return 4;
    case GL_SPOT_DIRECTION:         /* 0x1204 */
        return 3;
    case GL_SPOT_EXPONENT:
    case GL_SPOT_CUTOFF:
    case GL_CONSTANT_ATTENUATION:
    case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION: return 1;
    default: return 0;
    }
}

static unsigned gles_material_nparams(uint32_t pname)
{
    switch (pname) {
    case GL_AMBIENT:
    case GL_DIFFUSE:
    case GL_SPECULAR:
    case GL_EMISSION:               /* 0x1600 */
    case GL_AMBIENT_AND_DIFFUSE:    /* 0x1602 */
        return 4;
    case GL_SHININESS: return 1;
    default: return 0;
    }
}

static unsigned gles_texenv_nparams(uint32_t target, uint32_t pname)
{
    /* EXT_texture_lod_bias and OES_point_sprite: their own targets, one value each,
     * the same tokens on the desktop. */
    if (target == 0x8500) return pname == 0x8501;
    if (target == 0x8861) return pname == 0x8862;
    if (target != GL_TEXTURE_ENV) return 0;
    switch (pname) {
    case GL_TEXTURE_ENV_COLOR: return 4;
    case GL_TEXTURE_ENV_MODE:
    case GL_COMBINE_RGB: case GL_COMBINE_ALPHA:
    case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
    case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
    case GL_RGB_SCALE: case GL_ALPHA_SCALE: return 1;
    default: return 0;
    }
}

/* The object a glTexImage2D target names: a cube face is a level of the cube
 * map, and texture parameters only exist on the cube map itself. */
static GLenum gles_texture_object(uint32_t target)
{
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X &&
           target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? GL_TEXTURE_CUBE_MAP : target;
}

static unsigned gles_texparam_nparams(uint32_t target, uint32_t pname)
{
    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_CUBE_MAP) return 0;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: case GL_TEXTURE_MAG_FILTER:
    case GL_TEXTURE_WRAP_S: case GL_TEXTURE_WRAP_T:
    case GL_GENERATE_MIPMAP:
    /* EXT_texture_filter_anisotropic (QuartzCore sets 8x on every layer texture) and
     * APPLE_texture_max_level: the same tokens on the desktop. */
    case 0x84FE: case 0x813D: return 1;
    default: return 0;
    }
}

/* gles-debug=on: the texture bound on `target` samples magenta from now on, where an
 * upload or surface bind was refused and would have left it black or incomplete. */
static void gles_debug_texture(GLenum target)
{
    static const uint8_t magenta[4] = { 255, 0, 255, 255 };
    GLenum object = gles_texture_object(target);
    unsigned faces = object == GL_TEXTURE_CUBE_MAP ? 6 : 1;

    if (!gles_debug) return;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (unsigned f = 0; f < faces; f++) {
        glTexImage2D(faces == 6 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : target, 0, GL_RGBA,
                     1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, magenta);
    }
    glTexParameteri(object, GL_TEXTURE_MAX_LEVEL, 0);
    while (glGetError() != GL_NO_ERROR) {
        /* the guest's error is the refusal's, not this paint's */
    }
}

/* gles-debug=on: a refused draw leaves a magenta viewport behind, since the alternative
 * is geometry that silently never appears. Immediate mode, as gles_draw_tex. */
static void gles_debug_mark(void)
{
#ifndef GLES_HOST_EAGL
    GLint mode = 0, program = 0, units = 0;

    if (!gles_debug) return;
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
    glPushAttrib(GL_ENABLE_BIT | GL_CURRENT_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
                 GL_STENCIL_BUFFER_BIT | GL_TEXTURE_BIT | GL_POLYGON_BIT);
    if (program) glUseProgram(0);
    for (GLint u = 0; u < units && u < (GLint)GLES_MAX_TEXUNITS; u++) {
        glActiveTexture(GL_TEXTURE0 + u);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_TEXTURE_CUBE_MAP);
        glDisable(GL_TEXTURE_RECTANGLE_ARB);
    }
    glDisable(GL_LIGHTING); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_FOG);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColorMask(1, 1, 1, 1);
    glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
    glColor4f(1, 0, 1, 1);
    glBegin(GL_QUADS);
    glVertex2f(-1, -1); glVertex2f(1, -1); glVertex2f(1, 1); glVertex2f(-1, 1);
    glEnd();
    glPopMatrix(); glMatrixMode(GL_PROJECTION); glPopMatrix(); glMatrixMode(mode);
    glPopAttrib();
    if (program) glUseProgram(program);
    while (glGetError() != GL_NO_ERROR) {
        /* the guest's error is the refusal's, not this paint's */
    }
#endif
}

/* Which OES_fixed_point parameters are enums or booleans rather than 16.16 numbers, so
 * the *x entry points pass them as they are: fog and texture-environment modes, the
 * combiner selectors (GL_RGB_SCALE and GL_ALPHA_SCALE between them are numbers),
 * filters, wraps, and the two-sided and coord-replace switches. */
static bool gles_pname_is_enum(uint32_t pname)
{
    switch (pname) {
    case GL_FOG_MODE: case GL_TEXTURE_ENV_MODE: case GL_GENERATE_MIPMAP:
    case GL_LIGHT_MODEL_TWO_SIDE: case 0x8862:
    case GL_TEXTURE_MIN_FILTER: case GL_TEXTURE_MAG_FILTER:
    case GL_TEXTURE_WRAP_S: case GL_TEXTURE_WRAP_T:
    case GL_COMBINE_RGB: case GL_COMBINE_ALPHA:
    case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
    case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
        return true;
    default:
        return false;
    }
}

/* A *x parameter as its *f counterpart takes it. */
static float gles_xparam(uint32_t pname, uint32_t raw)
{
    return gles_pname_is_enum(pname) ? (float)(int32_t)raw : gles_x(raw);
}

/* n fixed-point parameters of pname out of guest memory, as floats for the *fv path. */
static bool gles_fetch_xparams(CPUState *cpu, uint32_t ptr, uint32_t pname, unsigned n, float *out)
{
    uint32_t raw[16];

    if (!gles_fetch_params(cpu, ptr, n, raw)) return false;
    for (unsigned i = 0; i < n; i++) out[i] = gles_xparam(pname, raw[i]);
    return true;
}

/* n floats as the fixed-point the *xv getters return, written to the guest. */
static int64_t gles_write_xparams(CPUState *cpu, uint32_t ptr, uint32_t pname, unsigned n, const float *in)
{
    int32_t raw[16];

    if (!ptr) return 0;
    for (unsigned i = 0; i < n; i++) {
        raw[i] = gles_pname_is_enum(pname) ? (int32_t)in[i] : (int32_t)lrintf(in[i] * 65536.0f);
    }
    return gles_guest_rw(cpu, ptr, (uint8_t *)raw, n * 4, 1) ? -1 : 0;
}

/* ------------------------------------------------------------------ present */

/*
 * Read the rendered frame back and put it where the panel will scan it out.
 *
 * This is the debug present path, not the shipping one: the real engine renders
 * into a CoreAnimation-allocated IOSurface and CA composites it. Writing
 * straight to w1_framebuffer_base bypasses CA entirely, so whatever CA draws
 * next will overwrite it. It exists because it makes the pixel path verifiable
 * on its own -- guest issues GL, host renders, pixels appear on the panel --
 * without first having to get the whole MBXGLEngine bundle ABI right.
 *
 * GL's origin is bottom-left and the framebuffer's is top-left, hence the row
 * flip. The panel is BGRA (see lcd_refresh_rotated), GL gives us RGBA.
 */
/*
 * Make this frame's pixels readable by the CPU, or say the fast path is not
 * available. Rows run bottom-up and are BGRA, which is what both destinations
 * want; `stride` is the surface's, not the frame's, so callers must use it.
 *
 * THE SYNCHRONIZATION, in one place because it is the only part of this that
 * can be silently wrong. Two things stand between the guest and a half-drawn
 * frame:
 *
 *   glFlush   submits the frame's commands. It does not wait -- that is the
 *             whole point -- but a lock can only wait for work the driver has
 *             been handed, so without this there is a window where the GPU has
 *             nothing queued and the lock has nothing to wait for.
 *   the lock  IOSurfaceLock, without kIOSurfaceLockAvoidSync, is defined to
 *             perform "a potentially expensive paging operation (such as
 *             readback from a GPU to system memory)" -- that flag exists to
 *             let a caller REFUSE that wait. Taking the lock is therefore
 *             taking the wait, scoped to this surface rather than to every
 *             queue in the context the way glFinish is.
 *
 * What is gone is the DOUBLE wait the old path took: a glFinish that drained
 * the pipeline, followed by a glReadPixels that resolved the tiles a second
 * time into driver staging. What remains is one wait for one surface's GPU
 * work, which is not negotiable while the guest's present is synchronous --
 * CoreAnimation composites the buffer as soon as the request returns, so
 * handing it pixels the GPU has not finished writing would be a torn frame.
 */
static const uint8_t *gles_frame_lock(size_t *stride)
{
    if (!gh.iosurface) {
        return NULL;
    }
    glFlush();
    return gles_platform_frame_lock(stride);
}

/*
 * glReadPixels of a w x h block into `dst`, which holds `room` bytes, with rows
 * padded to `align`. The host is given that alignment first, and nothing is read
 * when the rows would not fit: every readback into a host buffer comes through
 * here, so the buffer's size is checked where the host writes into it.
 */
static bool gles_read_pixels(GLint x, GLint y, uint32_t w, uint32_t h, GLenum fmt,
                             GLenum type, size_t bpp, size_t align, void *dst, size_t room)
{
    size_t n = gles_image_bytes(w, h, bpp, align);

    if (!dst || n > room) {
        if (gles_refuse("readback:size")) {
            fprintf(stderr, "[gles] readback of %ux%u does not fit its %zu-byte buffer; dropped\n",
                    w, h, room);
        }
        return false;
    }
    if (n) {
        glPixelStorei(GL_PACK_ALIGNMENT, align);
        glReadPixels(x, y, w, h, fmt, type, dst);
    }
    return true;
}

static void gles_present_to_panel(void)
{
    IPodTouchMachineState *nms;
    hwaddr fb;
    const uint8_t *frame;
    size_t fstride = 0;
    int y;
    /* Direct panel presentation has no CA transform. A resized drawable must
     * use its CA surface; reading it as a portrait panel would overrun or crop. */
    if (gh.drawable_width != GLES_FB_WIDTH ||
        gh.drawable_height != GLES_FB_HEIGHT) return;

    nms = (IPodTouchMachineState *)object_dynamic_cast(OBJECT(qdev_get_machine()), TYPE_IPOD_TOUCH_MACHINE);
    if (!nms || !nms->lcd_state) {
        return;
    }
    fb = nms->lcd_state->w1_framebuffer_base;
    if (!fb) {
        gles_refuse("present-panel:no-framebuffer");
        return;
    }

    /* The surface is already in the panel's byte order, so the row is a copy
     * and the flip is the only work left. */
    frame = gles_frame_lock(&fstride);
    if (frame) {
        for (y = 0; y < GLES_FB_HEIGHT; y++) {
            const uint8_t *src = frame + (size_t)(GLES_FB_HEIGHT - 1 - y)
                                 * fstride;

            cpu_physical_memory_write(fb + (hwaddr)y * GLES_FB_WIDTH * 4,
                                      src, GLES_FB_WIDTH * 4);
        }
        gles_platform_frame_unlock();
        gh.presents++;
        gles_frame_end();
        return;
    }

    /* Read the DRAWABLE, whatever the guest happens to have bound. Now that
     * offscreen framebuffers are real, "the bound FBO" and "the frame we
     * present" are no longer the same thing, and a guest that presents with
     * its render-to-texture target still bound would otherwise have that
     * texture scanned out to the panel. */
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.fbo);
    glFinish();
    bool read = gles_read_pixels(0, 0, GLES_FB_WIDTH, GLES_FB_HEIGHT, GL_RGBA,
                                 GL_UNSIGNED_BYTE, 4, 1, gh.readback, gh.readback_size);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,
                         gles_host_fbo(gh.bound_framebuffer));
    if (!read) {
        return;
    }

    for (y = 0; y < GLES_FB_HEIGHT; y++) {
        uint8_t row[GLES_FB_MAX * 4];
        const uint8_t *src =
            gh.readback + (size_t)(GLES_FB_HEIGHT - 1 - y) * GLES_FB_WIDTH * 4;
        int x;

        for (x = 0; x < GLES_FB_WIDTH; x++) {
            row[x * 4 + 0] = src[x * 4 + 2];  /* B */
            row[x * 4 + 1] = src[x * 4 + 1];  /* G */
            row[x * 4 + 2] = src[x * 4 + 0];  /* R */
            row[x * 4 + 3] = src[x * 4 + 3];  /* A */
        }
        cpu_physical_memory_write(fb + (hwaddr)y * GLES_FB_WIDTH * 4,
                                  row, GLES_FB_WIDTH * 4);
    }
    gh.presents++;
    gles_frame_end();
}


/*
 * Write the frame we just read back as a PPM, when its draws were traced.
 *
 * The picture and the draw list then come from the same instant, which is the
 * only way to answer "was this geometry actually invisible" rather than
 * inferring it from a screenshot taken at some other moment.
 */
static void gles_dump_frame(const uint8_t *frame, size_t stride,
                            uint32_t rw, uint32_t rh, bool bgra)
{
    const char *dir = getenv("IT_GLES_DUMP_DIR");
    char path[1024];
    FILE *f;
    uint32_t x, y;

    if (!dir || !gh.dump_pending) {
        return;
    }
    gh.dump_pending = false;
    snprintf(path, sizeof(path), "%s/frame-%06" PRIu64 ".ppm", dir, gh.presents);
    f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", rw, rh);
    for (y = 0; y < rh; y++) {
        /* GL's origin is bottom-left; PPM's is top-left. */
        const uint8_t *src = frame + (size_t)(rh - 1 - y) * stride;

        for (x = 0; x < rw; x++) {
            uint8_t rgb[3];

            if (bgra) {
                rgb[0] = src[x * 4 + 2];
                rgb[1] = src[x * 4 + 1];
                rgb[2] = src[x * 4 + 0];
            } else {
                rgb[0] = src[x * 4 + 0];
                rgb[1] = src[x * 4 + 1];
                rgb[2] = src[x * 4 + 2];
            }
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    fprintf(stderr, "[gles] wrote traced frame %" PRIu64 " to %s\n",
            gh.presents, path);

    /*
     * And the PANEL, at the same instant.
     *
     * Everything above is what this layer PRODUCED. What the user sees is what
     * CoreAnimation composited into the scanout buffer, and the two have never
     * been compared at the same moment -- the closest anyone got was a GL frame
     * and a screendump seconds apart, which is how "the obstacles are never
     * drawn" survived three sessions. Reading the panel here makes the pair
     * simultaneous by construction.
     */
    {
        IPodTouchMachineState *nms = (IPodTouchMachineState *)object_dynamic_cast(OBJECT(qdev_get_machine()), TYPE_IPOD_TOUCH_MACHINE);
        hwaddr fb;
        g_autofree uint8_t *panel = NULL;

        if (!nms || !nms->lcd_state) {
            return;
        }
        fb = nms->lcd_state->scanout_base ? nms->lcd_state->scanout_base
                                          : nms->lcd_state->w1_framebuffer_base;
        if (!fb) {
            return;
        }
        panel = g_malloc((size_t)GLES_FB_WIDTH * GLES_FB_HEIGHT * 4);
        cpu_physical_memory_read(fb, panel,
                                 (size_t)GLES_FB_WIDTH * GLES_FB_HEIGHT * 4);
        snprintf(path, sizeof(path), "%s/panel-%06" PRIu64 ".ppm",
                 dir, gh.presents);
        f = fopen(path, "wb");
        if (!f) {
            return;
        }
        fprintf(f, "P6\n%u %u\n255\n", GLES_FB_WIDTH, GLES_FB_HEIGHT);
        for (y = 0; y < GLES_FB_HEIGHT; y++) {
            const uint8_t *src = panel + (size_t)y * GLES_FB_WIDTH * 4;

            for (x = 0; x < GLES_FB_WIDTH; x++) {
                /* The panel is BGRA (see lcd_refresh_rotated). */
                uint8_t rgb[3] = { src[x * 4 + 2], src[x * 4 + 1],
                                   src[x * 4 + 0] };
                fwrite(rgb, 1, 3, f);
            }
        }
        fclose(f);
        fprintf(stderr, "[gles]   panel scanout 0x%08x written alongside\n",
                (unsigned)fb);
    }
}

/*
 * WHICH GC DREW WHAT, and how each one gets its frame to the screen.
 *
 * The app runs several GCs through this one host context, and only a GC that
 * bound a CA drawable can present into a surface -- the rest fall through to
 * the panel blit, which CoreAnimation then paints over. So "the obstacles are
 * drawn by a context that cannot be seen" is a claim about which ctx issues
 * which primitive, and every request already carries its ctx. Counting it is
 * the whole measurement.
 */
#define GLES_MAX_CTX 8
static struct {
    uint32_t ctx;
    uint64_t tris, linestrips, tristrips, other;
    uint64_t present_surface, present_panel;
} gles_ctx_stats[GLES_MAX_CTX];
static uint32_t gles_cur_ctx;

static unsigned gles_ctx_slot(uint32_t ctx)
{
    unsigned i;

    for (i = 0; i < GLES_MAX_CTX; i++) {
        if (gles_ctx_stats[i].ctx == ctx) {
            return i;
        }
        if (!gles_ctx_stats[i].ctx) {
            gles_ctx_stats[i].ctx = ctx;
            return i;
        }
    }
    return GLES_MAX_CTX - 1;
}

static void gles_report_ctx(void)
{
    unsigned i;

    fprintf(stderr, "[gles] per-GC attribution:\n");
    for (i = 0; i < GLES_MAX_CTX && gles_ctx_stats[i].ctx; i++) {
        fprintf(stderr, "[gles]   ctx=0x%08x  tris=%" PRIu64 " linestrips=%"
                PRIu64 " tristrips=%" PRIu64 " other=%" PRIu64
                "  presents: %" PRIu64 " to a CA surface, %" PRIu64
                " to the panel blit (invisible -- CA paints over it)\n",
                gles_ctx_stats[i].ctx, gles_ctx_stats[i].tris,
                gles_ctx_stats[i].linestrips, gles_ctx_stats[i].tristrips,
                gles_ctx_stats[i].other, gles_ctx_stats[i].present_surface,
                gles_ctx_stats[i].present_panel);
    }
}

/* Count a draw into this frame's primitive mix. */
static void gles_note_primitive(uint32_t mode)
{
    unsigned i = gles_ctx_slot(gles_cur_ctx);

    switch (mode) {
    case GL_TRIANGLES:
        gh.f_tris++;       gles_ctx_stats[i].tris++;       break;
    case GL_LINE_STRIP:
        gh.f_linestrips++; gles_ctx_stats[i].linestrips++; break;
    case GL_TRIANGLE_STRIP:
        gh.f_tristrips++;  gles_ctx_stats[i].tristrips++;  break;
    default:
        gh.f_other++;      gles_ctx_stats[i].other++;      break;
    }
}

/*
 * Report the frame's primitive mix when the SHAPE of it changes -- which
 * primitives appear, not how many -- and reset the counters for the next
 * frame. This is the scene marker; see the fields it reads.
 */
static void gles_note_scene(void)
{
    uint32_t sig = (gh.f_tris       ? 1u : 0) | (gh.f_linestrips ? 2u : 0) |
                   (gh.f_tristrips  ? 4u : 0) | (gh.f_other      ? 8u : 0);

    if (sig != gh.last_sig) {
        fprintf(stderr, "[gles] SCENE CHANGE at frame %" PRIu64
                ": triangles=%u line_strips=%u triangle_strips=%u other=%u\n",
                gh.presents, gh.f_tris, gh.f_linestrips, gh.f_tristrips,
                gh.f_other);
        gh.last_sig = sig;
    }
    gh.f_tris = gh.f_linestrips = gh.f_tristrips = gh.f_other = 0;
}

/* Fold this frame's interval into the tail statistics. See the fields. */
static void gles_note_frame_gap(void)
{
    uint64_t now, gap;

    if (!gles_prof) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (gh.last_present_ns) {
        gap = now - gh.last_present_ns;
        if (gap > gh.frame_gap_max) {
            gh.frame_gap_max = gap;
        }
        if (gap > 33 * 1000000ull) {
            gh.frames_over_33ms++;
        }
        if (gap > 100 * 1000000ull) {
            gh.frames_over_100ms++;
        }
    }
    gh.last_present_ns = now;
}

/*
 * Every 60 presented frames, say how many frames and how much geometry went by
 * and how fast. Both halves matter: the frame rate is the number to report for
 * a port, and the draw split is what distinguishes "the app drew nothing this
 * scene" from "the app drew plenty and none of it was visible".
 */
/*
 * The state that decides whether submitted geometry is actually visible.
 *
 * Printed alongside the frame counter so the same scene can be compared
 * against itself over time, and one scene against another. Cube Runner draws
 * tens of cubes per frame in both its title flythrough and its gameplay, but
 * they only appear in one of them -- so the question is not "is it drawing"
 * but "which piece of state differs", and this prints every candidate at once
 * rather than testing them one reboot at a time.
 */
static void gles_dump_state(void)
{
    GLfloat fog_col[4], mv[16], pr[16], depth_range[2];
    GLfloat fog_start = 0, fog_end = 0, fog_density = 0;
    GLint fog_mode = 0, depth_func = 0, cull_face = 0;

    glGetIntegerv(GL_FOG_MODE, &fog_mode);
    glGetFloatv(GL_FOG_START, &fog_start);
    glGetFloatv(GL_FOG_END, &fog_end);
    glGetFloatv(GL_FOG_DENSITY, &fog_density);
    glGetFloatv(GL_FOG_COLOR, fog_col);
    glGetIntegerv(GL_DEPTH_FUNC, &depth_func);
    glGetIntegerv(GL_CULL_FACE_MODE, &cull_face);
    glGetFloatv(GL_DEPTH_RANGE, depth_range);
    glGetFloatv(GL_MODELVIEW_MATRIX, mv);
    glGetFloatv(GL_PROJECTION_MATRIX, pr);

    fprintf(stderr,
            "[gles]   enabled: fog=%d depth=%d lighting=%d cull=%d blend=%d "
            "texture2d=%d\n"
            "[gles]   fog: mode=0x%x start=%.3f end=%.3f density=%.4f "
            "color=(%.2f %.2f %.2f %.2f)\n"
            "[gles]   depth: func=0x%x range=(%.2f %.2f) mask=%d cullmode=0x%x\n"
            "[gles]   modelview  translate=(%.3f %.3f %.3f)  scale=(%.3f %.3f %.3f)\n"
            "[gles]   projection diag=(%.3f %.3f %.3f) m[14]=%.3f\n",
            glIsEnabled(GL_FOG), glIsEnabled(GL_DEPTH_TEST),
            glIsEnabled(GL_LIGHTING), glIsEnabled(GL_CULL_FACE),
            glIsEnabled(GL_BLEND), glIsEnabled(GL_TEXTURE_2D),
            fog_mode, fog_start, fog_end, fog_density,
            fog_col[0], fog_col[1], fog_col[2], fog_col[3],
            depth_func, depth_range[0], depth_range[1],
            (int)glIsEnabled(GL_DEPTH_WRITEMASK), cull_face,
            mv[12], mv[13], mv[14], mv[0], mv[5], mv[10],
            pr[0], pr[5], pr[10], pr[14]);
}

/*
 * The GL state that decides whether a draw is VISIBLE, sampled once per
 * progress line rather than per draw so it can be on permanently.
 *
 * "Geometry is submitted to the right target and the screen stays blank" has a
 * small number of causes and they are all here: a projection that puts the
 * geometry outside the frustum, a depth func that rejects it, a blend that
 * multiplies it away, or texturing that samples nothing. Chasing that set one
 * hypothesis per round -- each needing a fresh capture from the user -- is what
 * made Labyrinth expensive; printing all of it at once costs four GL queries a
 * second.
 */
static void gles_report_visibility(void)
{
    if (!gh.vis_captured) {
        fprintf(stderr, "[gles]   visibility: NO DRAWS this interval\n");
        return;
    }
    fprintf(stderr, "[gles]   visibility @first draw (fb %u): "
            "proj diag=(%.4f %.4f %.4f) m[14]=%.3f  mv xyz=(%.2f %.2f %.2f)  "
            "depth=%d func=0x%x  blend=%d(0x%x,0x%x)  tex2d=%d texunits=0x%02x  "
            "cull=%d\n",
            gh.vis_fb, gh.vis_proj[0], gh.vis_proj[5], gh.vis_proj[10],
            gh.vis_proj[14], gh.vis_mv[12], gh.vis_mv[13], gh.vis_mv[14],
            gh.vis_depth, gh.vis_func, gh.vis_blend, gh.vis_src, gh.vis_dst,
            gh.vis_tex2d, gh.vis_units, gh.vis_cull);
    gh.vis_captured = false;
}

static void gles_report_progress(void)
{
    uint64_t now_ms, dt;
    static int verbose = -1;

    if (verbose < 0) {
        const char *v = getenv("IT_GLES_VERBOSE");
        verbose = v ? atoi(v) : 0;
    }
    if ((!verbose && !gles_prof && gles_swizzle_mode != 2) || gh.presents % 60 != 0) {
        return;
    }
    now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    dt = gh.last_report_present ? now_ms - gh.last_report_present : 0;
    fprintf(stderr, "[gles] %" PRIu64 " frames; last 60 in %" PRIu64 " ms "
            "(%.1f fps), draws since last: %" PRIu64 " arrays / %" PRIu64
            " elements (%" PRIu64 " to the drawable, %" PRIu64
            " offscreen)\n",
            gh.presents, dt, dt ? 60000.0 / (double)dt : 0.0,
            gh.draw_arrays - gh.last_report_arrays,
            gh.draw_elements - gh.last_report_elements,
            gh.draws_drawable - gh.last_report_drawable,
            gh.draws_offscreen - gh.last_report_offscreen);
    gh.last_report_drawable = gh.draws_drawable;
    gh.last_report_offscreen = gh.draws_offscreen;
    gles_report_visibility();
    {
        /* What the DRAWABLE actually contains, read from the same buffer the
         * present just wrote out. Distinguishes "the app drew nothing / drew
         * the clear color" from "we drew a scene and lost it on the way to
         * the panel" -- which no counter can. */
        uint64_t r = 0, g = 0, b = 0;
        unsigned i, n = gh.drawable_width * gh.drawable_height;

        if (gh.readback) {
            for (i = 0; i < n; i += 7) {
                r += gh.readback[i * 4];
                g += gh.readback[i * 4 + 1];
                b += gh.readback[i * 4 + 2];
            }
            n = (n + 6) / 7;
            fprintf(stderr, "[gles]   drawable mean rgb = %llu,%llu,%llu\n",
                    (unsigned long long)(r / n), (unsigned long long)(g / n),
                    (unsigned long long)(b / n));
        }
    }

    /*
     * The accounting line. Percentages are of WALL time over the same 60
     * frames, not of each other, so what is left over is the guest: if the
     * host side adds up to 20% of the interval then the other 80% is the ARM
     * executing the game, and no amount of work here will help.
     */
    if (gles_swizzle_mode == 2) {
        gles_swizzle = (gh.presents / 300) % 2;
    }
    if (gles_prof && dt) {
        double wall = (double)dt * 1e6;      /* ms -> ns */
        fprintf(stderr, "[gles]   readback path: %s\n",
                gles_swizzle ? "RGBA + per-pixel swizzle (old)"
                             : "BGRA direct (new)");
        fprintf(stderr, "[gles]   frame gaps: worst %.1f ms, %u over 33 ms, "
                "%u over 100 ms\n",
                gh.frame_gap_max / 1e6, gh.frames_over_33ms,
                gh.frames_over_100ms);
        gh.frame_gap_max = 0;
        gh.frames_over_33ms = 0;
        gh.frames_over_100ms = 0;
    }
    if (gles_prof && dt) {
        double wall = (double)dt * 1e6;      /* ms -> ns */
        uint64_t calls = gh.calls - gh.last_report_calls;
        uint64_t tc = gh.t_call - gh.last_report_t_call;
        uint64_t tf = gh.t_fetch - gh.last_report_t_fetch;
        uint64_t te = gh.t_err - gh.last_report_t_err;
        uint64_t tp = gh.t_present - gh.last_report_t_present;

        fprintf(stderr, "[gles]   %" PRIu64 " calls (%.0f/frame, %.1f us each);"
                " host %.1f%% of wall  [fetch %.1f%%  glGetError %.1f%%  "
                "present %.1f%%]\n",
                calls, calls / 60.0,
                calls ? (double)tc / calls / 1000.0 : 0.0,
                100.0 * tc / wall, 100.0 * tf / wall,
                100.0 * te / wall, 100.0 * tp / wall);

        gh.last_report_calls = gh.calls;
        gh.last_report_t_call = gh.t_call;
        gh.last_report_t_fetch = gh.t_fetch;
        gh.last_report_t_err = gh.t_err;
        gh.last_report_t_present = gh.t_present;
    }
    /*
     * The state dump and the per-draw trace are the two tools that answer
     * "the app is drawing and nothing appears". They are off unless asked for,
     * because a per-draw log at 60 fps changes the timing it is reporting on.
     *   IT_GLES_VERBOSE=1  state dump every 60 frames
     *   IT_GLES_VERBOSE=2  and one frame of per-draw trace every 300
     */
    if (verbose >= 1) {
        gles_dump_state();
        /*
         * IT_GLES_TRACE_EVERY: frames between per-draw trace bursts. The
         * default of 300 (5 s) is fine for a scene that persists; a round of
         * Cube Runner can be over inside that, which is how a capture came
         * back with no gameplay in it at all.
         */
        if (verbose >= 2) {
            static int every = -1;

            if (every < 0) {
                const char *e = getenv("IT_GLES_TRACE_EVERY");
                every = e ? atoi(e) : 300;
                if (every < 1) {
                    every = 1;
                }
            }
            if (gh.presents % every == 0) {
                gh.trace_draws = 80;
                gh.dump_pending = true;
            }
        }
    }
    if (verbose >= 1) {
        gles_report_ctx();
    }
    gh.last_report_present = now_ms;
    gh.last_report_arrays = gh.draw_arrays;
    gh.last_report_elements = gh.draw_elements;
}

/*
 * Present into a caller-supplied CPU-addressable buffer -- the shipping path.
 *
 * CoreAnimation allocates an IOSurface, hands it to the engine, and composites
 * it; the engine only ever reads its geometry and writes pixels into it. So all
 * the host needs is the address, the stride and the format. No IOSurface
 * knowledge crosses into QEMU, and nothing here has to stay in step with how CA
 * chose to allocate.
 *
 * Returns 0 on success, -1 if the surface is unusable. Unlike most of this
 * file, that error is real and propagates: a bad surface means the frame went
 * nowhere, and silently returning 0 would make a black screen look like a
 * successful present.
 */
#ifdef GLES_HOST_WEBGL
static bool gles_present_keep(CPUState *cpu, uint32_t base, uint32_t stride, uint32_t w, uint32_t h, uint32_t format);
#endif

static int gles_present_to_surface(CPUState *cpu, uint32_t base, uint32_t stride,
                                   uint32_t width, uint32_t height,
                                   uint32_t format)
{
    uint32_t y;
    /* Bytes per pixel of the DESTINATION surface. CA picks this from the
     * drawable's format, so every size below follows it rather than assuming
     * the 32-bit case. */
    uint32_t bpp = (format == GLES_SURFACE_RGB565) ? 2 : 4;
    char fourcc[12];

    bool bgra;

    if (!base || !width || !height) {
        if (gles_refuse("present:bad-surface")) {
            fprintf(stderr, "[gles] present-surface: bad surface "
                    "base=0x%08x %ux%u stride=%u\n", base, width, height, stride);
        }
        return -1;
    }
    /* The drawable formats the engines ask CoreAnimation for: 'BGRA' and 'L565'
     * (GLESBindView, gli_bind_view4), plus 'RGBA' for the direct-trap tests. */
    if (format != GLES_SURFACE_BGRA32 && format != GLES_SURFACE_RGBA32 &&
        format != GLES_SURFACE_RGB565) {
        gles_refuse("present:%s", gles_fourcc(format, fourcc));
        return -1;
    }
    if (gh.drawable_announced ?
        (width != gh.drawable_width || height != gh.drawable_height) :
        (width > GLES_FB_WIDTH * 4 || height > GLES_FB_HEIGHT * 4)) {
        if (gles_refuse("present:size:%ux%u", width, height)) {
            fprintf(stderr, "[gles] present-surface: storage does not match %ux%u\n",
                    width, height);
        }
        return -1;
    }
    if (stride < width * bpp) {
        if (gles_refuse("present:stride")) {
            fprintf(stderr, "[gles] present-surface: stride %u too small for "
                    "width %u at %u bpp\n", stride, width, bpp);
        }
        return -1;
    }

    /* 'BGRA' is what CA uses on this device; accept RGBA too rather than
     * silently producing color-swapped output for it. */
    bgra = (format != GLES_SURFACE_RGBA32);

    /*
     * Which surface CA gave us for THIS frame.
     *
     * nextBuffer hands out a different surface every frame -- the measured pair
     * alternates forever -- so a renderer that writes one buffer while the
     * compositor scans another produces a picture that is correct but stale,
     * which is indistinguishable from a frozen renderer unless you are
     * watching the addresses. Report the rotation and every new base once.
     */
    if (trace_event_get_state_backends(TRACE_GLES_SURFACE_LOG)) {
        static uint32_t seen[8];
        static unsigned n_seen;
        static uint32_t last_base;
        unsigned i;

        for (i = 0; i < n_seen; i++) {
            if (seen[i] == base) {
                break;
            }
        }
        if (i == n_seen && n_seen < ARRAY_SIZE(seen)) {
            seen[n_seen++] = base;
            TRACE_PRINTF(trace_gles_surface_log, "[gles] CA surface #%u: base=0x%08x stride=%u "
                    "%ux%u fmt=0x%08x\n", n_seen, base, stride, width, height,
                    format);
        }
        if (base != last_base) {
            last_base = base;
        } else if ((gh.presents % 120) == 0) {
            TRACE_PRINTF(trace_gles_surface_log, "[gles] CA handed the SAME surface 0x%08x twice "
                    "in a row at frame %" PRIu64 "\n", base, gh.presents);
        }
    }

#ifdef GLES_HOST_WEBGL
    if (gles_present_keep(cpu, base, stride, width, height, format)) {
        gh.presents++;
        gles_frame_end();
        gles_note_scene();
        gles_note_frame_gap();
        gles_report_progress();
        return 0;
    }
    webgl_count_read(READ_PRESENTED);
#endif
    /* Every accepted drawable pixel is copied, including landscape edges. */
    {
        uint32_t rw = MIN(width, gh.drawable_width);
        uint32_t rh = MIN(height, gh.drawable_height);
        const uint8_t *frame = NULL;
        size_t fstride = 0;

        /*
         * The frame, from the render target itself where the host allows it.
         *
         * The IOSurface is BGRA because that is what CoreAnimation wants, so a
         * guest that asked for RGBA has no fast path -- and neither does a run
         * that asked for the old readback in order to time it. Both fall
         * through, and so does any host that never got a surface at all.
         */
        /* The zero-copy path hands back the render target's own BGRA rows, so
         * it can only serve a 32-bit destination; 565 goes via the readback,
         * where GL does the packing. */
        if (bpp == 4 && bgra && !gles_swizzle) {
            frame = gles_frame_lock(&fstride);
        }
        if (frame) {
            for (y = 0; y < rh; y++) {
                /* GL's origin is bottom-left, the surface's is top-left. */
                const uint8_t *src = frame + (size_t)(rh - 1 - y) * fstride;

                if (gles_guest_rw(cpu, base + (hwaddr)y * stride,
                                        (void *)src, rw * 4, 1) != 0) {
                    /* a page being faulted in reissues the whole present: not a refusal */
                    if (!gles_guest_fault_pending() && gles_refuse("present:write")) {
                        fprintf(stderr, "[gles] present-surface: write failed at "
                                "row %u (guest 0x%08x)\n", y, base + y * stride);
                    }
                    gles_platform_frame_unlock();
                    return -1;
                }
            }
            gles_dump_frame(frame, fstride, rw, rh, bgra);
            gles_platform_frame_unlock();
            gh.presents++;
            gles_frame_end();
            gles_note_scene();
            gles_note_frame_gap();
            gles_report_progress();
            return 0;
        }

        /*
         * IT_GLES_PRESENT_TEST: overwrite the frame with flat red just before
         * it goes to the guest surface. If the panel does NOT turn red, then
         * whatever we hand CoreAnimation for this layer is not what reaches
         * the screen -- which separates "we rendered nothing" from "we
         * rendered and it was discarded downstream". No amount of GL-side
         * instrumentation can tell those apart.
         */
        {
            static int t = -1;

            if (t < 0) {
                const char *e = getenv("IT_GLES_PRESENT_TEST");
                t = e ? atoi(e) : 0;
            }
            if (t && (size_t)rw * rh * 2 <= gh.readback_size) {
                size_t i, n = (size_t)rw * rh;
                uint16_t *p16 = (uint16_t *)gh.readback;

                for (i = 0; i < n; i++) {
                    p16[i] = 0xF800;              /* RGB565 red */
                }
                for (y = 0; y < rh; y++) {
                    gles_guest_rw(cpu, base + (hwaddr)y * stride,
                                        (uint8_t *)p16 + (size_t)y * rw * 2,
                                        rw * 2, 1);
                }
                gh.presents++;
                gles_frame_end();
                return 0;
            }
        }

        /* Same as the panel present above: read the drawable, not whichever
         * offscreen target the guest left bound. */
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.fbo);
        glFinish();

        /*
         * Ask GL for the byte order the destination wants instead of reading
         * RGBA and swapping 150k pixels by hand every frame. GL_BGRA with
         * UNSIGNED_INT_8_8_8_8_REV lands as B,G,R,A in memory on a
         * little-endian host, which is exactly CoreAnimation's layout, so the
         * row copy below becomes a memcpy. The swizzle loop was the largest
         * single item in the frame's host time.
         */
        bool read;
        if (bpp == 2) {
            /* GL packs 565 itself, so there is no conversion loop here: the
             * result already matches CA's little-endian 'L565' layout. */
            read = gles_read_pixels(0, 0, rw, rh, GL_RGB, GL_UNSIGNED_SHORT_5_6_5,
                                    2, 1, gh.readback, gh.readback_size);
        } else if (bgra && !gles_swizzle) {
            read = gles_read_pixels(0, 0, rw, rh, GL_BGRA, GLES_BGRA_READ_TYPE,
                                    4, 1, gh.readback, gh.readback_size);
        } else {
            read = gles_read_pixels(0, 0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE,
                                    4, 1, gh.readback, gh.readback_size);
        }
        if (!read) {
            glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gles_host_fbo(gh.bound_framebuffer));
            return -1;
        }
        /*
         * The old path, kept switchable so the two can be compared inside one
         * run. This machine never goes quiet -- eight emulators at once while
         * this was measured -- and a before/after taken from two boots minutes
         * apart measures the host's mood, not the change.
         */
        if (bpp == 4 && bgra && gles_swizzle) {
            uint32_t i, n = rw * rh;

            for (i = 0; i < n; i++) {
                uint8_t *p = gh.readback + (size_t)i * 4;
                uint8_t r = p[0];

                p[0] = p[2];
                p[2] = r;
            }
        }

        for (y = 0; y < rh; y++) {
            /* GL's origin is bottom-left, the surface's is top-left. Only the
             * rw*4 bytes the row actually covers are written, so the staging
             * buffer the swizzle needed is gone with it -- the readback is
             * already in the destination's layout. */
            uint8_t *src = gh.readback + (size_t)(rh - 1 - y) * rw * bpp;

            if (gles_guest_rw(cpu, base + (hwaddr)y * stride,
                                    src, rw * bpp, 1) != 0) {
                if (!gles_guest_fault_pending() && gles_refuse("present:write")) {
                    fprintf(stderr, "[gles] present-surface: write failed at row %u "
                            "(guest 0x%08x)\n", y, base + y * stride);
                }
                return -1;
            }
        }
        /* The dump writes 32-bit pixels; a 565 frame is not its format. */
        if (bpp == 4) {
            gles_dump_frame(gh.readback, (size_t)rw * 4, rw, rh, bgra);
        }
    }
    /* Hand the guest's own render target back; the present borrowed it. */
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,
                         gles_host_fbo(gh.bound_framebuffer));
    gh.presents++;
    gles_frame_end();
    gles_note_scene();
    gles_note_frame_gap();
    gles_report_progress();
    return 0;
}

/* ----------------------------------------------------------------- dispatch */

static float gles_x(uint32_t value)
{
    return (int32_t)value / 65536.0f;
}

static float gles_f(uint32_t bits)
{
    union { uint32_t u; float f; } c = { .u = bits };
    return c.f;
}

/* ------------------------------------------------------- buffer objects ---- */

/* ES enum values, same as desktop. */
#define GLES_ARRAY_BUFFER         0x8892
#define GLES_ELEMENT_ARRAY_BUFFER 0x8893
/* A guest buffer big enough to matter is a few MB of geometry; anything past
 * this is a corrupt size, and g_malloc aborts QEMU rather than failing. */
#define GLES_MAX_BUFFER_BYTES ((size_t)64 * 1024 * 1024)
/* What a buffer object costs before its data (the GLESBuffer and its table slot, roughly), charged to the budget:
 * a bind of any name creates one, so the names alone would otherwise grow the host without bound. */
#define GLES_BUFFER_OBJECT_BYTES 128

static void gles_buffer_destroy(gpointer p)
{
    GLESBuffer *b = p;

    if (b && !--b->refs) {
        gles_buffer_bytes -= b->size + GLES_BUFFER_OBJECT_BYTES;
        g_free(b->data);
        g_free(b);
    }
}

/* Bindings in sibling contexts retain deleted objects until unbound. */
static void gles_buffer_bind(GLESBuffer **slot, GLESBuffer *b)
{
    if (b) b->refs++;
    gles_buffer_destroy(*slot);
    *slot = b;
}

static void gles_vao_array_copy(GLESArray *dst, const GLESArray *src)
{
    dst->enabled = src->enabled;
    dst->size = src->size;
    dst->type = src->type;
    dst->stride = src->stride;
    dst->ptr = src->ptr;
    gles_buffer_bind(&dst->vbo, src->vbo);
    /* Marshal scratch belongs to the live context, not the captured state. */
}

static void gles_vao_free(gpointer ptr)
{
    GLESVertexArray *vao = ptr;
    for (unsigned i = 0; i < GLES_MAX_ATTRIBS; i++) {
        gles_buffer_destroy(vao->attr[i].vbo);
    }
    gles_buffer_destroy(vao->element);
    g_free(vao);
}

static GHashTable *gles_vao_table(void)
{
    if (!gh.vaos) {
        gh.vaos = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gles_vao_free);
        GLESVertexArray *zero = g_new0(GLESVertexArray, 1);
        zero->realized = true;
        g_hash_table_insert(gh.vaos, NULL, zero);
    }
    return gh.vaos;
}

static int gles_vao_bind(uint32_t name)
{
    GHashTable *table = gles_vao_table();
    GLESVertexArray *next = g_hash_table_lookup(table, GUINT_TO_POINTER(name));
    if (!next) {
        return gles_reject(GL_INVALID_OPERATION);
    }
    next->realized = true;
    if (name == gh.vao_binding) {
        return 0;
    }
    GLESVertexArray *old = g_hash_table_lookup(table, GUINT_TO_POINTER(gh.vao_binding));
    for (unsigned i = 0; i < GLES_MAX_ATTRIBS; i++) {
        gles_vao_array_copy(&old->attr[i], &gh.attr[i]);
        old->normalized[i] = gh.attr_normalized[i];
        gles_vao_array_copy(&gh.attr[i], &next->attr[i]);
        gh.attr_normalized[i] = next->normalized[i];
    }
    gles_buffer_bind(&old->element, gh.element_buffer);
    gles_buffer_bind(&gh.element_buffer, next->element);
    gh.vao_binding = name;
    return 0;
}

static int64_t gles_vao_call(CPUState *cpu, uint32_t slot, const uint32_t *a)
{
    if (slot == 837) {
        return gles_vao_bind(a[0]);
    }
    if (slot == 840) {
        GLESVertexArray *v = gh.vaos ? g_hash_table_lookup(gh.vaos, GUINT_TO_POINTER(a[0])) : NULL;
        return a[0] && v && v->realized;
    }
    uint32_t n = a[0];
    if (n > GLES_MAX_NAMES) {
        return gles_reject(GL_INVALID_VALUE);
    }
    if (!n) {
        return 0;
    }
    g_autofree uint32_t *names = g_new0(uint32_t, n);
    GHashTable *table = gles_vao_table();
    if (slot == 839) {
        if (n > GLES_MAX_NAMES - MIN(g_hash_table_size(table) - 1, GLES_MAX_NAMES)) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        for (unsigned i = 0; i < n; i++) {
            do { names[i] = ++gh.next_vao_name; }
            while (!names[i] || g_hash_table_contains(table, GUINT_TO_POINTER(names[i])));
            g_hash_table_insert(table, GUINT_TO_POINTER(names[i]), g_new0(GLESVertexArray, 1));
        }
        if (gles_guest_rw(cpu, a[1], names, n * sizeof(*names), true)) {
            for (unsigned i = 0; i < n; i++) {
                g_hash_table_remove(table, GUINT_TO_POINTER(names[i]));
            }
            return -1;
        }
    } else {
        if (gles_guest_rw(cpu, a[1], names, n * sizeof(*names), false)) {
            return -1;
        }
        for (unsigned i = 0; i < n; i++) {
            if (!names[i]) { continue; }
            if (names[i] == gh.vao_binding) { gles_vao_bind(0); }
            g_hash_table_remove(table, GUINT_TO_POINTER(names[i]));
        }
    }
    return 0;
}

/*
 * The buffer with this name, created empty if the guest has not seen it before.
 *
 * ES 1.1 lets an app bind a name it never generated, so "unknown name" is not
 * an error to report -- it is a buffer coming into existence.
 */
static GLESBuffer *gles_buffer_intern(uint32_t name)
{
    GLESBuffer *b;

    if (!name) {
        return NULL;
    }
    if (!gh.buffers) {
        gh.buffers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                           gles_buffer_destroy);
    }
    b = g_hash_table_lookup(gh.buffers, GUINT_TO_POINTER(name));
    if (!b) {
        if (!gles_budget_ok(0, GLES_BUFFER_OBJECT_BYTES)) {
            gles_refuse("cap:buffers");
            return NULL;                /* bound as 0, as GL_OUT_OF_MEMORY leaves it */
        }
        gles_buffer_bytes += GLES_BUFFER_OBJECT_BYTES;
        b = g_new0(GLESBuffer, 1);
        b->name = name;
        b->refs = 1;
        g_hash_table_insert(gh.buffers, GUINT_TO_POINTER(name), b);
    }
    return b;
}

/* Whichever buffer the guest has bound to this target, or NULL. */
static GLESBuffer *gles_buffer_bound(uint32_t target)
{
    if (target == GLES_ELEMENT_ARRAY_BUFFER) {
        return (GLESBuffer *)gh.element_buffer;
    }
    return (GLESBuffer *)gh.array_buffer;
}

/*
 * Forget every reference to a buffer that is about to be freed.
 *
 * The arrays hold resolved pointers, not names -- that is what keeps the draw
 * path free of lookups -- so a delete has to reach in and clear them, or the
 * next draw walks freed memory. Deleting a bound buffer is legal GL and an
 * engine tearing down a level does exactly this.
 */
static void gles_buffer_forget(const GLESBuffer *b)
{
    GLESArray *arrays[] = { &gh.vertex, &gh.color, &gh.normal, &gh.weight, &gh.matrix_index };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(arrays); i++) {
        if (arrays[i]->vbo == b) {
            gles_buffer_bind(&arrays[i]->vbo, NULL);
            arrays[i]->ptr = 0;
        }
    }
    for (i = 0; i < GLES_MAX_TEXUNITS; i++) {
        if (gh.texcoord[i].vbo == b) {
            gles_buffer_bind(&gh.texcoord[i].vbo, NULL);
            gh.texcoord[i].ptr = 0;
        }
    }
    if (gh.array_buffer == b) {
        gles_buffer_bind(&gh.array_buffer, NULL);
    }
    if (gh.element_buffer == b) {
        gles_buffer_bind(&gh.element_buffer, NULL);
    }
    for (unsigned i = 0; i < GLES_MAX_ATTRIBS; i++) {
        if (gh.attr[i].vbo == b) {
            gles_buffer_bind(&gh.attr[i].vbo, NULL);
            gh.attr[i].ptr = 0;
        }
    }
}


/*
 * The first N matrix-stack operations, with the mode each ran against.
 *
 * A projection that is wrong by a FACTOR rather than by garbage means some
 * earlier matrix survived into it, and only the order of these calls can show
 * which one -- the final matrix cannot.
 */

/*
 * Did that push/pop actually take?
 *
 * Desktop GL only guarantees a PROJECTION stack two deep, and ES guarantees the
 * same -- but an implementation that refuses the push leaves the matrix the app
 * believed it had saved sitting in the live slot. The matching pop then
 * underflows, the app carries on, and every later matrix is silently composed
 * onto the wrong base. Nothing else reports it: the error is raised here and
 * drained by the next draw check long before anyone looks.
 */
static void gles_matrix_stack_check(const char *op)
{
    GLenum e = glGetError();

    if (e == GL_NO_ERROR || !gles_refuse("matrix-stack:%s", op)) {
        return;
    }
    {
        GLint mode = 0, depth = 0, maxd = 0;
        glGetIntegerv(GL_MATRIX_MODE, &mode);
        if (mode == GL_PROJECTION) {
            glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &depth);
            glGetIntegerv(GL_MAX_PROJECTION_STACK_DEPTH, &maxd);
        } else {
            glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &depth);
            glGetIntegerv(GL_MAX_MODELVIEW_STACK_DEPTH, &maxd);
        }
        fprintf(stderr, "[gles] %s FAILED: GL error 0x%x, mode=0x%x "
                "depth=%d/%d -- the matrix stack is now out of step with the "
                "guest's\n", op, e, mode, depth, maxd);
    }
}

static void gles_trace_matrix_op(const char *op, uint32_t arg)
{
    static unsigned n;
    GLint mode = 0;

    if (!getenv("IT_GLES_VERBOSE") || n >= 120) {
        return;
    }
    n++;
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    if (arg) {
        fprintf(stderr, "[gles] mtx %-16s arg=0x%x (mode now 0x%x)\n",
                op, arg, mode);
    } else {
        fprintf(stderr, "[gles] mtx %-16s (mode 0x%x)\n", op, mode);
    }
}

/* The native texture contains decoded RGBA, so retain the original compressed
 * format and dimensions for full-image replacement validation. Named textures
 * share this metadata with their native sharegroup; texture zero is per context. */
static GLESPVRTC *gles_pvrtc_texture(bool create)
{
    GLint name = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    if (!name) {
        return &gh.default_pvrtc;
    }
    if (!gh.pvrtc) {
        if (!create) return NULL;
        gh.pvrtc = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    }
    GLESPVRTC *texture = g_hash_table_lookup(gh.pvrtc, GUINT_TO_POINTER(name));
    if (!texture && create) {
        texture = g_new0(GLESPVRTC, 1);
        g_hash_table_insert(gh.pvrtc, GUINT_TO_POINTER(name), texture);
    }
    return texture;
}

/* Preserve older GL errors while detecting whether this mutation succeeded. */
static void gles_texture_begin(void)
{
    GLenum error;
    while ((error = glGetError()) != GL_NO_ERROR) gles_reject(error);
}

static void gles_surface_forget(GLenum target);

static GLESPacked *gles_packed_level(uint32_t name, unsigned level)
{
    return gh.packed && level < 13 ? g_hash_table_lookup(gh.packed, gles_level_key(name, level)) : NULL;
}

/* Level `level` of the bound 2D texture is these blocks from now on, or with none something else. */
static void gles_packed_set(unsigned level, uint32_t format, uint32_t w, uint32_t h, uint32_t size, const uint8_t *data)
{
    GLint name = 0;
    GLESPacked *p;

    if (!gh.packed || level >= 13) return;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    if (!data || !name) {
        g_hash_table_remove(gh.packed, gles_level_key(name, level));
        return;
    }
    p = g_malloc(sizeof(*p) + size);
    *p = (GLESPacked){ w, h, format, size };
    memcpy(p->data, data, size);
    g_hash_table_replace(gh.packed, gles_level_key(name, level), p);
}

static int64_t gles_texture_end(uint32_t target, uint32_t level,
                                GLESPVRTCLevel image)
{
    GLenum error = glGetError();
    gles_surface_forget(target);        /* a detached surface's pixels are no longer the texture's */
    if (error && gles_tex_charge.table) {
        gles_charge(gles_tex_charge.table, gles_tex_charge.key, gles_tex_charge.old, NULL);
    }
    gles_tex_charge.table = NULL;
    if (error) {
        gles_refuse("upload-error:0x%x:0x%x", target, error);
        return gles_reject(error);
    }
    if (target == GL_TEXTURE_2D && level < 13) {
        GLESPVRTC *texture = gles_pvrtc_texture(image.format != 0);
        if (texture) texture->levels[level] = image;
        gles_packed_set(level, 0, 0, 0, 0, NULL);
    }
    return 0;
}

static int64_t gles_generate_mipmap(uint32_t target)
{
    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_CUBE_MAP) {
        gles_refuse("mipmap:target:0x%x", target);
        return gles_reject(GL_INVALID_ENUM);
    }
    gles_texture_begin();
    /* The level-0 upload capped MAX_LEVEL at 0 (below); desktop GL generates and samples no level past the cap,
     * so lift it to GL's default: the chain this makes is complete. */
    GLESPVRTC *storage = target == GL_TEXTURE_2D ? gles_pvrtc_texture(false) : NULL;
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL,
                    storage && storage->immutable_levels ? storage->immutable_levels - 1 : 1000);
#ifdef GLES_HOST_WEBGL
    if (target == GL_TEXTURE_2D) {      /* WebGL makes none of a compressed level: of its pixels */
        GLint name = 0;
        GLESPacked *p;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
        p = gles_packed_level(name, 0);
        uint8_t *pixels = p ? gles_decode_buf((size_t)p->width * p->height * 4) : NULL;
        int bpp = p && (p->format == PVRTC_RGB_2BPP || p->format == PVRTC_RGBA_2BPP) ? 2 : 4;
        if (pixels && pvrtc_decode(p->data, p->width, p->height, bpp,
                                   p->format == PVRTC_RGBA_2BPP || p->format == PVRTC_RGBA_4BPP,
                                   p->size == pvrtc_size(MAX(p->width, bpp == 2 ? 16u : 8u), MAX(p->height, 8u), bpp), pixels)) {
            gles_unpack_tight();
            glTexImage2D(target, 0, GL_RGBA, p->width, p->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        }
    }
#endif
    glGenerateMipmapEXT(target);
    GLenum error = glGetError();
    if (error) {
        gles_refuse("mipmap:error:0x%x", error);
        return gles_reject(error);
    }
    if (target != GL_TEXTURE_2D) return 0;
    for (unsigned level = 1; level < 13; level++) gles_packed_set(level, 0, 0, 0, 0, NULL);
    GLESPVRTC *texture = gles_pvrtc_texture(false);
    if (texture && texture->levels[0].format) {
        GLESPVRTCLevel image = texture->levels[0];
        for (unsigned level = 1; level < 13; level++) {
            if (image.width == 1 && image.height == 1) image = (GLESPVRTCLevel){0};
            if (image.format) {
                image.width = MAX(image.width / 2, 1u);
                image.height = MAX(image.height / 2, 1u);
            }
            texture->levels[level] = image;
        }
    }
    return 0;
}

static int64_t gles_pvrtc_upload(CPUState *cpu, uint32_t target, uint32_t level,
                                uint32_t format, uint32_t w, uint32_t h,
                                uint32_t border, uint32_t size, uint32_t data,
                                bool replace)
{
    /* A cube map's faces decode like a 2D level (Epic Citadel's environment map). A replace checks the level
     * it overwrites, which is tracked only for 2D textures. */
    bool face = target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
    if (target != GL_TEXTURE_2D && !(face && !replace)) {
        gles_refuse("pvrtc:target:0x%x", target);
        gles_debug_texture(target);
        return gles_reject(GL_INVALID_ENUM);
    }
    if (border || level >= 13 || !w || !h || w > (4096u >> level) || h > (4096u >> level)) {
        gles_refuse("pvrtc:level:%u:%ux%u", level, w, h);
        gles_debug_texture(target);
        return gles_reject(GL_INVALID_VALUE);
    }
    int bpp = (format == PVRTC_RGB_2BPP || format == PVRTC_RGBA_2BPP) ? 2 : 4;
    size_t compact = pvrtc_size(w, h, bpp);
    size_t standard = pvrtc_size(MAX(w, bpp == 2 ? 16u : 8u), MAX(h, 8u), bpp);
    /* The MBX guest driver also sends compact one-word mip tails. Accept that
     * exact legacy representation, not arbitrary trailing or missing bytes. */
    if (!compact || (size != compact && size != standard)) {
        gles_refuse("pvrtc:size:%ux%u/%u", w, h, size);
        gles_debug_texture(target);
        return gles_reject(GL_INVALID_VALUE);
    }
    if (replace) {
        GLESPVRTC *texture = gles_pvrtc_texture(false);
        if (!texture || texture->levels[level].width != w ||
            texture->levels[level].height != h || texture->levels[level].format != format) {
            gles_refuse("pvrtc:replace-mismatch");
            gles_debug_texture(target);
            return gles_reject(GL_INVALID_OPERATION);
        }
    }
    const uint8_t *src = data ? gles_fetch_texels(cpu, data, size, "PVRTC upload") : NULL;
    if (data && !src) return gles_reject(GL_INVALID_OPERATION);
    return gles_pvrtc_store(target, level, format, w, h, size, src, replace);
}

/* A PVRTC level of `size` checked bytes, or zeros for no `src`, into the bound texture: as it is where the host's GL
 * takes PVRTC, else decoded. */
static int64_t gles_pvrtc_store(uint32_t target, uint32_t level, uint32_t format, uint32_t w, uint32_t h, uint32_t size,
                                const uint8_t *src, bool replace)
{
    int bpp = (format == PVRTC_RGB_2BPP || format == PVRTC_RGBA_2BPP) ? 2 : 4;
    size_t standard = pvrtc_size(MAX(w, bpp == 2 ? 16u : 8u), MAX(h, 8u), bpp);
    int64_t result;

#ifdef GLES_HOST_WEBGL
    if (target == GL_TEXTURE_2D && es1_takes_pvrtc(level, w, h)) {
        uint8_t *blocks = gles_decode_buf(standard);

        if (!blocks || (!replace && !gles_charge_texture(target, level, standard))) return gles_reject(GL_OUT_OF_MEMORY);
        /* A compact tail is one block where the format wants two by two: the same one in each place samples the same. */
        for (size_t at = 0; at < standard; at += size ? MIN(size, standard) : standard) {
            if (src) memcpy(blocks + at, src, MIN(size, standard - at));
            else memset(blocks, 0, standard);
        }
        gles_texture_begin();
        glCompressedTexImage2D(target, level, format, w, h, 0, standard, blocks);
        result = gles_texture_end(target, level, (GLESPVRTCLevel){ w, h, format });
        if (!result && src) gles_packed_set(level, format, w, h, size, src);
        return result;
    }
#endif
    uint8_t *dst = gles_decode_buf((size_t)w * h * 4);
    if (!dst) {
        gles_refuse("cap:pvrtc-decode");
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    if (src) {
        if (!pvrtc_decode(src, w, h, bpp,
                          format == PVRTC_RGBA_2BPP || format == PVRTC_RGBA_4BPP,
                          size == standard, dst)) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
    } else {
        memset(dst, 0, (size_t)w * h * 4);
    }
    gles_report_decode(format, w, h, dst);
    if (!replace && !gles_charge_texture(target, level, (uint64_t)w * h * 4)) {
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    gles_texture_begin();
    gles_unpack_tight();
    if (replace) {
        glTexSubImage2D(target, level, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    } else {
        /* An ES host takes RGBA texels only into RGBA storage (GL_RGB would be GL_INVALID_OPERATION, and so would a
         * replacement's RGBA glTexSubImage2D); the RGB formats decode with alpha 255, so they sample the same. */
#ifdef GLES_HOST_ANGLE
        GLenum internal = GL_RGBA;
#else
        GLenum internal = (format == PVRTC_RGB_2BPP || format == PVRTC_RGB_4BPP) ? GL_RGB : GL_RGBA;
#endif
        glTexImage2D(target, level, internal, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    }
    result = gles_texture_end(target, level, (GLESPVRTCLevel){ w, h, format });
    if (!result && src && target == GL_TEXTURE_2D) gles_packed_set(level, format, w, h, size, src);
    return result;
}

/* IOSurface-backed textures are aliases of guest memory. Upload on bind;
 * publish rendering before an FBO switch or flush makes it visible to CA. */
/* CA can replace a portrait layer with a landscape layer during layout.
 * Allocate all drawable attachments together and publish them only after the
 * replacement is complete. A failed resize leaves the old storage usable.
 * Guest texture/renderbuffer/framebuffer bindings and viewport stay intact. */
/* EXT_texture_storage on the legacy 2.1 host. Allocate every level before
 * publishing immutable state; later uploads use the ordinary subimage path. */
static int64_t gles_tex_storage_2d(const uint32_t *a)
{
    uint32_t target = a[0], levels = a[1], internal = a[2], w = a[3], h = a[4];
    GLenum format, type = GL_UNSIGNED_BYTE, host_internal = internal;
    unsigned bpp;
    if (target != GL_TEXTURE_2D) return gles_reject(GL_INVALID_ENUM);
    if (!levels || (int32_t)levels < 0 || !w || !h || w > 4096 || h > 4096) {
        return gles_reject(GL_INVALID_VALUE);
    }
    unsigned max_levels = 1;
    for (unsigned n = MAX(w, h); n > 1; n >>= 1) max_levels++;
    if (levels > max_levels) return gles_reject(GL_INVALID_OPERATION);
    GLint name = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    GLESPVRTC *texture = gles_pvrtc_texture(false);
    if (!name || (texture && texture->immutable_levels)) {
        return gles_reject(GL_INVALID_OPERATION);
    }
    switch (internal) {
    case 0x803c: format = GL_ALPHA; bpp = 1; break; /* ALPHA8_EXT */
    case 0x8040: format = GL_LUMINANCE; bpp = 1; break;
    case 0x8045: format = GL_LUMINANCE_ALPHA; bpp = 2; break;
    case 0x8229: format = GL_RED; bpp = 1; break; /* R8 */
    case 0x822b: format = GL_RG; bpp = 2; break; /* RG8 */
    case 0x8051: format = GL_RGB; bpp = 3; break;
    case 0x8058: format = GL_RGBA; bpp = 4; break;
    case 0x93a1: format = GL_BGRA; host_internal = GL_RGBA8; bpp = 4; break;
    case 0x8d62: format = GL_RGB; host_internal = GL_RGB8;
        type = GL_UNSIGNED_SHORT_5_6_5; bpp = 2; break;
    case 0x8056: format = GL_RGBA; type = GL_UNSIGNED_SHORT_4_4_4_4; bpp = 2; break;
    case 0x8057: format = GL_RGBA; type = GL_UNSIGNED_SHORT_5_5_5_1; bpp = 2; break;
    case 0x881b: format = GL_RGB; type = gles_host_type(0x8d61); bpp = 6; break;
    case 0x881a: format = GL_RGBA; type = gles_host_type(0x8d61); bpp = 8; break;
    case 0x8815: format = GL_RGB; type = GL_FLOAT; bpp = 12; break;
    case 0x8814: format = GL_RGBA; type = GL_FLOAT; bpp = 16; break;
    default:
        gles_refuse("texstorage:format:0x%x", internal);
        return gles_reject(GL_INVALID_ENUM);
    }
    if ((uint64_t)w * h * bpp > GLES_MAX_TEX_BYTES) {
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    for (unsigned level = 0; level < levels; level++) {
        uint64_t bytes = (uint64_t)w * h * bpp;
        if (!gles_charge_texture(target, level, bytes)) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        /* No client data: unpack row-byte settings cannot affect allocation. */
        gles_texture_begin();
        glTexImage2D(target, level, host_internal, w, h, 0, format, type, NULL);
        if (gles_texture_end(target, level, (GLESPVRTCLevel){0})) return -1;
        w = MAX(w / 2, 1u); h = MAX(h / 2, 1u);
    }
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, levels - 1);
    gles_pvrtc_texture(true)->immutable_levels = levels;
    return 0;
}

/* The bound framebuffer's attachment at `point`: {object type, name, texture level}, all 0 for none. */
static void gles_attachment(GLenum point, GLint out[3])
{
    out[0] = out[1] = out[2] = 0;
    glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT,
                                             &out[0]);
    if (out[0] == GL_TEXTURE || out[0] == GL_RENDERBUFFER_EXT) {
        glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT, point,
                                                 GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &out[1]);
    } else {
        out[0] = 0;
    }
    if (out[0] == GL_TEXTURE) {
        glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT, point,
                                                 0x8CD2 /* FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL */, &out[2]);
    }
}

/*
 * The drawable's depth and stencil are the ones the guest attached to the framebuffer it has bound, as on the
 * device, where a framebuffer with no depth attachment passes every depth test and one with no stencil attachment
 * every stencil test: gh.fbo takes the named framebuffer's own DEPTH and STENCIL attachments (which
 * GLES_SLOT_FB_RENDERBUFFER and GLES_SLOT_FB_TEXTURE_2D record there), or none, framebuffer 0 (an EGL surface, whose
 * configs have neither) none. It used to keep a private D24S8 whatever the app attached, so a 2D engine that left
 * GL_DEPTH_TEST on with no depth buffer lost every sprite drawn at the depth of the one before, and a stencil test
 * ran against a buffer the app never made. Called with a drawable bound, which it leaves bound (gh.fbo).
 */
static void gles_drawable_depth_stencil(void)
{
    static const GLenum points[2] = { GL_DEPTH_ATTACHMENT_EXT, GL_STENCIL_ATTACHMENT_EXT };
    GLint want[2][3] = { { 0 } }, have[2][3];
    uint32_t name = gh.bound_framebuffer;

    if (!gh.fbo || !gles_is_drawable(name)) {
        return;
    }
    if (name) {
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, name);
        for (unsigned k = 0; k < 2; k++) {
            gles_attachment(points[k], want[k]);
            /* one the app deleted since: GL detached it only where it was bound */
            if ((want[k][0] == GL_TEXTURE && !glIsTexture(want[k][1])) ||
                (want[k][0] == GL_RENDERBUFFER_EXT && !glIsRenderbufferEXT(want[k][1]))) {
                want[k][0] = want[k][1] = want[k][2] = 0;
            }
        }
    }
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.fbo);
    for (unsigned k = 0; k < 2; k++) {
        gles_attachment(points[k], have[k]);
        if (!memcmp(want[k], have[k], sizeof(have[k]))) {
            continue;
        }
        if (want[k][0] == GL_TEXTURE) {
            glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, points[k], GL_TEXTURE_2D, want[k][1], want[k][2]);
        } else {
            glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, points[k], GL_RENDERBUFFER_EXT, want[k][1]);
        }
        gh.fb_dirty = true;
    }
}

/* The drawable's storage: a w x h color texture, RGB where the layer has no alpha (`rgb`), else RGBA. */
static int64_t gles_drawable_storage(uint32_t width, uint32_t height, bool rgb)
{
    GLint texture, renderbuffer, framebuffer;
    GLuint color = 0, fbo = 0;
    GLenum error, status;
    uint8_t *readback;
    uint64_t charged;

    if (!width || !height || width > GLES_FB_MAX || height > GLES_FB_MAX) {
        gles_refuse("drawable:size:%ux%u", width, height);
        return gles_reject(GL_INVALID_VALUE);
    }
    gh.drawable_announced = true;
    if (width == gh.drawable_width && height == gh.drawable_height && rgb == gh.drawable_rgb) return 0;
    if (!gles_charge_drawable(width, height, &charged)) {
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    readback = g_try_malloc0_n((size_t)width * height, 4);
    if (!readback) {
        gles_charge(gles_charge_table(true), gles_charge_key(GLES_CHARGE_DRAWABLE, 0, 0, 0), charged, NULL);
        gles_refuse("drawable:memory");
        return gles_reject(GL_OUT_OF_MEMORY);
    }

    gles_texture_begin();
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT, &renderbuffer);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &framebuffer);
    color = gles_private_name(glIsTexture);
    glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, rgb ? GL_RGB : GL_RGBA, width, height,
                 0, rgb ? GL_RGB : GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    fbo = gles_private_name(glIsFramebufferEXT);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                              GL_TEXTURE_2D, color, 0);
    status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
    error = glGetError();
    if (error == GL_NO_ERROR && status != GL_FRAMEBUFFER_COMPLETE_EXT)
        error = GL_OUT_OF_MEMORY;
    if (error != GL_NO_ERROR) gles_refuse("drawable:storage:0x%x", error);
    if (error == GL_NO_ERROR) {
        if ((GLuint)texture == gh.tex) texture = color;
        if ((GLuint)framebuffer == gh.fbo) framebuffer = fbo;
        glDeleteTextures(1, &gh.tex);
        if (gh.depth) {                 /* the private depth an older build (or its snapshot) made */
            if ((GLuint)renderbuffer == gh.depth) renderbuffer = 0;
            glDeleteRenderbuffersEXT(1, &gh.depth);
        }
        glDeleteFramebuffersEXT(1, &gh.fbo);
        g_free(gh.readback);
        gh.tex = color; gh.depth = 0; gh.fbo = fbo;
        gh.drawable_rgb = rgb;
        gh.readback = readback;
        gh.readback_size = (size_t)width * height * 4;
        gh.drawable_width = width; gh.drawable_height = height;
        /* The portable readback path handles resized layers on both hosts.
         * The platform's original IOSurface remains owned by its context. */
        gh.iosurface = false;
        gh.fb_dirty = true;
        gh.depth_cleared_this_frame = false;
    } else {
        glDeleteTextures(1, &color);
        glDeleteFramebuffersEXT(1, &fbo);
        g_free(readback);
        gles_charge(gles_charge_table(true), gles_charge_key(GLES_CHARGE_DRAWABLE, 0, 0, 0), charged, NULL);
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, renderbuffer);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer);
    if (error == GL_NO_ERROR && (GLuint)framebuffer == gh.fbo) {
        gles_drawable_depth_stencil();      /* the new gh.fbo takes the bound framebuffer's */
    }
    return error == GL_NO_ERROR ? 0 : gles_reject(error);
}

/* Native renderbuffers belong to the share group. A layer allocated in one
 * context can be attached and rendered in another; per-context surrogate
 * framebuffers cannot stand in for that shared storage. */
static void gles_refresh_drawable_binding(void)
{
    uint32_t rb = gh.bound_framebuffer ? GPOINTER_TO_UINT(g_hash_table_lookup(
        gh.fbo_drawable, GUINT_TO_POINTER(gh.bound_framebuffer))) : 0;
    if (rb && g_hash_table_contains(gh.rb_sized, GUINT_TO_POINTER(rb))) {
        g_hash_table_remove(gh.fbo_drawable, GUINT_TO_POINTER(gh.bound_framebuffer));
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.bound_framebuffer);
    }
}

static int64_t gles_layer_storage(uint32_t width, uint32_t height, bool rgb)
{
    int64_t result = gles_drawable_storage(width, height, rgb);
    GLenum wanted = rgb ? GL_RGB8 : GL_RGBA8;
    if (result < 0) return result;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    GLuint rb = gh.bound_renderbuffer;
    gh.drawable_renderbuffer = rb;
    if (rb) {
        GLint previous, w = 0, h = 0, format = 0;
        GHashTable *table = gles_charge_table(false);
        gpointer key = gles_charge_key(GLES_CHARGE_RENDERBUFFER, rb, 0, 0);
        uint64_t old;
        if (!gles_charge(table, key, (uint64_t)width * height * 4, &old)) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT, &previous);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
        glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_WIDTH_EXT, &w);
        glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_HEIGHT_EXT, &h);
        glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_INTERNAL_FORMAT_EXT, &format);
        gles_texture_begin();
        if (w != width || h != height || format != (GLint)wanted) {
            glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, wanted, width, height);
        }
        GLenum error = glGetError();
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, previous);
        if (error) {
            gles_charge(table, key, old, NULL);
            return gles_reject(error);
        }
        g_hash_table_add(gh.rb_sized, GUINT_TO_POINTER(rb));
        gles_refresh_drawable_binding();
    }
#endif
    return 0;
}

/* Record attachments on the actual named FBO even while an old, unsized
 * drawable uses its surrogate. If storage is later supplied from a sibling
 * context, switching to the named FBO retains its color/depth/stencil bindings. */
static void gles_record_drawable_attachment(const uint32_t *a)
{
    if (!gh.bound_framebuffer) return;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
#ifdef GLES_HOST_ANGLE
    bool split = gles_angle_es2();
#else
    bool split = true;
#endif
    GLint read = 0, draw = 0;
    if (split) {
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT, &read);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_EXT, &draw);
    } else {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &draw);
    }
#else
    GLint draw;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &draw);
#endif
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.bound_framebuffer);
    glFramebufferRenderbufferEXT(a[0], a[1], a[2], a[3]);
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (split) {
        glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, read);
        glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, draw);
    } else {
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, draw);
    }
#else
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, draw);
#endif
}

static bool gles_resolve_drawable(void)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
#ifdef GLES_HOST_ANGLE
    if (!gles_angle_es2()) return true;
#endif
    GLuint rb = gh.drawable_renderbuffer;
    if (!rb || !g_hash_table_contains(gh.rb_sized, GUINT_TO_POINTER(rb))) return true;
    GLint read, draw, bound, width, height;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), mask[4];
    glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT, &bound);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
    glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_WIDTH_EXT, &width);
    glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_HEIGHT_EXT, &height);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, bound);
    if (width <= 0 || height <= 0 || gles_drawable_storage(width, height, gh.drawable_rgb) < 0) return false;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT, &read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_EXT, &draw);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    gles_texture_begin();
    if (!gh.resolve_fbo) gh.resolve_fbo = gles_private_name(glIsFramebufferEXT);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, gh.resolve_fbo);
    glFramebufferRenderbufferEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, rb);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, gh.fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlitFramebufferEXT(0, 0, width, height, 0, 0, width, height,
                         GL_COLOR_BUFFER_BIT, GL_NEAREST);
    GLenum error = glGetError();
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, read);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, draw);
    if (error) {
        gles_refuse("drawable:resolve:0x%x", error);
        gles_reject(error);
        return false;
    }
#endif
    return true;
}

static bool gles_surface_range(uint32_t base, uint32_t stride, unsigned rows,
                               unsigned rowbytes)
{
    return base && rows && stride >= rowbytes && stride <= 32768 &&
        (uint64_t)base + (uint64_t)(rows - 1) * stride + rowbytes <= UINT32_MAX;
}

/* How many pages a surface's rows span from its base's page, as a bind keeps them; 0 for one it
 * doesn't track. ponytail: NV12 (video, new every frame anyway) is not tracked; its two planes
 * would need two page lists. */
static unsigned gles_surface_npages(uint32_t base, uint32_t stride, unsigned w, unsigned h,
                                    unsigned bpp, bool nv12)
{
    if (nv12 || !gles_surface_range(base, stride, h, w * bpp)) {
        return 0;
    }
    uint64_t last = base + (uint64_t)(h - 1) * stride + w * bpp - 1;
    return (last >> TARGET_PAGE_BITS) - (base >> TARGET_PAGE_BITS) + 1;
}

static bool gles_surface_read(CPUState *cpu, uint32_t base, uint32_t stride,
                              unsigned rows, unsigned rowbytes, uint8_t *dst)
{
    if (!gles_surface_range(base, stride, rows, rowbytes)) return false;
    for (unsigned row = 0; row < rows; row++) {
        if (gles_guest_rw(cpu, base + row * stride,
                                dst + (size_t)row * rowbytes, rowbytes, 0)) {
            return false;
        }
    }
    return true;
}

#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
/* NV12 to BGRA, ITU-R BT.601 in 16.16 fixed point, each chroma sample covering its 2x2 block: what
 * VTPixelTransferSession made of '420v' (video range) and '420f' (full range), within 1 per channel
 * (0.55% and 0.49% of all Y, Cb, Cr combinations differ by 1). Its full range scales chroma by 256/255,
 * and both round a little high (the biases). */
static bool gles_surface_nv12(unsigned w, unsigned h, uint32_t format,
                              const uint8_t *input, uint8_t *bgra)
{
    static const struct NV12Matrix { int y0, y, bias, bu, gu, gv, rv; } m[2] = {
        { 16, 76313, 896, 132201, 25675, 53279, 104597 },   /* '420v' */
        { 0, 65536, 1088, 116585, 22642, 46985, 92242 },    /* '420f' */
    };
    const struct NV12Matrix c = m[format == 0x34323066];
    for (unsigned row = 0; row < h; row++) {
        const uint8_t *y = input + (size_t)row * w;
        const uint8_t *uv = input + (size_t)w * h + (size_t)(row / 2) * w;
        uint32_t *out = (uint32_t *)(bgra + (size_t)row * w * 4);
        /* One chroma pair, then its two pixels: this shape vectorizes (16 wide). */
        for (unsigned x = 0; x < w; x += 2) {
            int u = uv[x] - 128, v = uv[x + 1] - 128;
            int cb = c.bu * u, cg = -c.gu * u - c.gv * v, cr = c.rv * v;
            for (unsigned k = 0; k < 2; k++) {
                int l = (y[x + k] - c.y0) * c.y + 32768 + c.bias;
                int b = (l + cb) >> 16, g = (l + cg) >> 16, r = (l + cr) >> 16;
                b = b < 0 ? 0 : b > 255 ? 255 : b;
                g = g < 0 ? 0 : g > 255 ? 255 : g;
                r = r < 0 ? 0 : r > 255 ? 255 : r;
                out[x + k] = (uint32_t)b | (uint32_t)g << 8 | (uint32_t)r << 16 | 0xff000000u;
            }
        }
    }
    return true;
}

/* Render targets use the same BT.601 ranges as imported camera surfaces.
 * Average the four RGB pixels before subsampling each chroma pair. */
static bool gles_bgra_to_nv12(unsigned w, unsigned h, bool full,
                              const uint8_t *bgra, uint8_t *nv12)
{
    if (!w || !h || ((w | h) & 1) || w > 4096 || h > 4096) return false;
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *p = bgra + ((size_t)y * w + x) * 4;
            int value = full ? (77 * p[2] + 150 * p[1] + 29 * p[0] + 128) / 256 :
                16 + (66 * p[2] + 129 * p[1] + 25 * p[0] + 128) / 256;
            nv12[(size_t)y * w + x] = MIN(value, 255);
        }
    }
    uint8_t *uv = nv12 + (size_t)w * h;
    for (unsigned y = 0; y < h; y += 2) {
        for (unsigned x = 0; x < w; x += 2) {
            int r = 0, g = 0, b = 0;
            for (unsigned dy = 0; dy < 2; dy++) for (unsigned dx = 0; dx < 2; dx++) {
                const uint8_t *p = bgra + ((size_t)(y + dy) * w + x + dx) * 4;
                b += p[0]; g += p[1]; r += p[2];
            }
            r = (r + 2) / 4; g = (g + 2) / 4; b = (b + 2) / 4;
            int cb = 128 + (((full ? -43 * r - 85 * g + 128 * b :
                                    -38 * r - 74 * g + 112 * b) + 128) >> 8);
            int cr = 128 + (((full ? 128 * r - 107 * g - 21 * b :
                                     112 * r - 94 * g - 18 * b) + 128) >> 8);
            uv[(size_t)(y / 2) * w + x] = CLAMP(cb, 0, 255);
            uv[(size_t)(y / 2) * w + x + 1] = CLAMP(cr, 0, 255);
        }
    }
    return true;
}
#endif

/* Bytes per pixel of a surface format this host samples, 0 for one it does not. The set
 * is what IOSurface and QuartzCore name in every firmware (immediates in 5F138 through
 * 8C148: the 32-bit orders, the two packed 16-bit RGBA orders, the opaque 16-bit pair)
 * plus the 8-bit masks CoreAnimation builds at runtime. */
static int gles_surface_flush(CPUState *cpu, uint32_t base);

static unsigned gles_surface_bpp(uint32_t fmt)
{
    switch (fmt) {
    case GLES_SURFACE_BGRA32: case GLES_SURFACE_RGBA32:
    case GLES_SURFACE_ARGB32: case GLES_SURFACE_ABGR32:     return 4;
    case GLES_SURFACE_RGB565: case GLES_SURFACE_RGB555: case GLES_SURFACE_RGB555_BE:
    case GLES_SURFACE_RGBA4444: case GLES_SURFACE_RGBA5551:
    case GLES_SURFACE_LA88: case GLES_SURFACE_LA88_IOS7: case GLES_SURFACE_LA8_IOS10:
    case GLES_SURFACE_ARGB1555: case GLES_SURFACE_ARGB1555_TWIDDLED: return 2;
    case GLES_SURFACE_A8: case GLES_SURFACE_L8:             return 1;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    case GLES_SURFACE_ARGB64: case GLES_SURFACE_RGBA16F:    return 8;
    case GLES_SURFACE_AG32:                               return 4;
#endif
    default:                                                return 0;
    }
}

/* Scratch storage must fit both the guest pixels and their expanded upload or
 * readback. In particular a half-float RGBA surface is eight bytes per pixel. */
static size_t gles_surface_pixel_bytes(uint32_t fmt)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (fmt == GLES_SURFACE_AG32) return 8;
#endif
    return MAX(4, gles_surface_bpp(fmt));
}

/* Plane render targets use the shader's red and alpha channels, just as
 * their LUMINANCE / LUMINANCE_ALPHA texture uploads do. Pack readback pixels
 * before applying the guest's one- or two-byte row layout. */
static bool gles_surface_pack_mono(uint32_t fmt, uint8_t *pixels, size_t count)
{
    bool la = fmt == GLES_SURFACE_LA88 || fmt == GLES_SURFACE_LA88_IOS7 ||
              fmt == GLES_SURFACE_LA8_IOS10;
    if (!la && fmt != GLES_SURFACE_L8 && fmt != GLES_SURFACE_A8) return false;
    for (size_t i = 0; i < count; i++) {
        uint8_t red = pixels[i * 4 + 2], alpha = pixels[i * 4 + 3];
        pixels[i * (la ? 2 : 1)] = fmt == GLES_SURFACE_A8 ? alpha : red;
        if (la) pixels[i * 2 + 1] = alpha;
    }
    return true;
}

static GLint gles_surface_internal_format(uint32_t fmt)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (fmt == GLES_SURFACE_RGBA16F) return GL_RGBA16F_ARB;
    if (fmt == GLES_SURFACE_ARGB64 || fmt == GLES_SURFACE_AG32) return GL_RGBA16;
#endif
    return GL_RGBA;
}

static unsigned gles_surface_host_bpp(uint32_t fmt)
{
    return gles_surface_internal_format(fmt) == GL_RGBA ? 4 : 8;
}

/*
 * Knowing when a surface's memory changed.
 *
 * A GPU samples a surface where it lies in memory, so whatever wrote it last
 * (CoreGraphics in any process, the scaler's DMA, our own writeback) is what
 * the next draw sees. The host keeps a texture copy instead, and re-read every
 * sampled surface at every draw. QEMU's VGA dirty log says which RAM pages were
 * written since they were last looked at, by any CPU store or DMA. Its bits are
 * cleared by whoever looks first, so each clear is recorded as a generation per
 * page and every texture on that page compares against it: a surface is
 * re-read only when one of its pages moved past the generation of its last
 * upload.
 */
static uint64_t *gles_page_gen, gles_gen;
static size_t gles_page_gen_len;

/* The RAM offset of the page at `va` as the calling process maps it now, and
 * may read it: the page walk alone would hand an unprivileged caller kernel
 * pages. (Not write: the SGX writes surfaces a process maps read-only.) */
/* DMA marks VGA-dirty only on a logged region: log each RAM region a surface lives in, once. */
static void gles_log_region(MemoryRegion *mr)
{
    static MemoryRegion *logged[4];

    for (unsigned j = 0; j < ARRAY_SIZE(logged) && logged[j] != mr; j++) {
        if (!logged[j]) {
            memory_region_set_log(mr, true, DIRTY_MEMORY_VGA);
            logged[j] = mr;
            break;
        }
    }
}

static bool gles_page_ram(CPUState *cpu, vaddr va, ram_addr_t *ram)
{
    MemTxAttrs attrs = {};
    hwaddr pa, xlat, len = TARGET_PAGE_SIZE;
    MemoryRegion *mr;
    void *host;

    if (probe_access_flags(cpu_env(cpu), va, 0, MMU_DATA_LOAD, cpu_mmu_index(cpu, false),
                           true, &host, 0) & TLB_INVALID_MASK) {
        return false;
    }
    pa = cpu_get_phys_page_attrs_debug(cpu, va, &attrs);
    if (pa == -1) return false;
    WITH_RCU_READ_LOCK_GUARD() {
        mr = address_space_translate(cpu_get_address_space(cpu, cpu_asidx_from_attrs(cpu, attrs)),
                                     pa, &xlat, &len, false, attrs);
    }
    if (!memory_region_is_ram(mr) || len < TARGET_PAGE_SIZE) return false;
    gles_log_region(mr);
    *ram = memory_region_get_ram_addr(mr) + xlat;
    return true;
}

/* RAM offsets of pages[from..n) of the surface at `base` (page index from base's
 * page). Returns how many of the n are known: the first unmapped (or not RAM)
 * page stops it. */
static unsigned gles_surface_map(CPUState *cpu, uint32_t base, unsigned n, ram_addr_t *pages,
                                 unsigned from)
{
    for (unsigned i = from; i < n; i++) {
        vaddr va = (base & TARGET_PAGE_MASK) + (vaddr)i * TARGET_PAGE_SIZE;

        if (i > from && (va & 0xfff)) {         /* inside the 4 KiB page just walked */
            pages[i] = pages[i - 1] + TARGET_PAGE_SIZE;
        } else if (!gles_page_ram(cpu, va, &pages[i])) {
            return i;
        }
    }
    return n;
}

/*
 * An IOSurface's pages, by its kernel ID (the shim's ninth bind argument).
 *
 * The SGX reaches a surface through its own MMU, which the driver loads with
 * the surface's wired pages once; it never uses a CPU mapping. The bridge
 * found them through the binding process's page tables, and 4.x's kernel
 * keeps a user mapping of CoreAnimation's surfaces only for the page touched
 * last (measured: after the shim touched all 1024 pages of a 1024x1024 layer,
 * only the last was mapped), so every attach faulted a 4 MiB surface in page
 * by page, one trapped call per page: ~900 calls, most of 4.2.1's app-close
 * delay. So the pages are found once per surface, carried across those
 * faults, and kept: a surface's memory does not move while it lives. An ID
 * names a live surface only: 1.x's CoreSurface IDs are kernel addresses, used
 * again as soon as a buffer is freed, and the next buffer under one can share
 * none, some or all of the old one's pages. So every page the process maps at
 * an attach is checked against the kept one (4.x's unmapped pages are left as
 * kept), and any other memory starts over. Checking only the last page kept a
 * 1.x label's three pages when that page was not mapped: its texture showed
 * whatever had taken the other two (a bar of noise in place of a table row's
 * text, issue 109).
 */
typedef struct {
    uint32_t offset, npages, resolved;
    ram_addr_t pages[];
} GLESSurfacePages;
static GHashTable *gles_surface_ids;

/* 0: s->pages filled; 1: not RAM, untracked; -1: a page fault is raised, the call comes back. */
/* Whether a page the calling process maps now is other memory than the one kept for it. */
static bool gles_surface_pages_moved(CPUState *cpu, uint32_t base, const GLESSurfacePages *e)
{
    ram_addr_t now;

    for (unsigned i = 0; i < e->resolved; i++) {
        if (gles_page_ram(cpu, (base & TARGET_PAGE_MASK) + (vaddr)i * TARGET_PAGE_SIZE, &now) &&
            now != e->pages[i]) {
            return true;
        }
    }
    return false;
}

static int gles_surface_resolve(CPUState *cpu, uint32_t id, GLESSurface *s)
{
    unsigned n = s->npages;
    GLESSurfacePages *e;
    uint8_t byte;

    if (!id) return gles_surface_map(cpu, s->base, n, s->pages, 0) == n ? 0 : 1;
    if (!gles_surface_ids) gles_surface_ids = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    e = g_hash_table_lookup(gles_surface_ids, GUINT_TO_POINTER(id));
    if (e && (e->offset != (s->base & ~TARGET_PAGE_MASK) || e->npages != n ||
              gles_surface_pages_moved(cpu, s->base, e))) {
        e = NULL;                               /* other memory under the same ID */
    }
    if (!e) {
        /* ponytail: crude bound; an LRU if long sessions ever churn through thousands of live surfaces */
        if (g_hash_table_size(gles_surface_ids) >= 4096) g_hash_table_remove_all(gles_surface_ids);
        e = g_malloc0(sizeof(*e) + n * sizeof(ram_addr_t));
        e->offset = s->base & ~TARGET_PAGE_MASK;
        e->npages = n;
        g_hash_table_replace(gles_surface_ids, GUINT_TO_POINTER(id), e);
    }
    e->resolved = gles_surface_map(cpu, s->base, n, e->pages, e->resolved);
    if (e->resolved < n) {
        vaddr va = (s->base & TARGET_PAGE_MASK) + (vaddr)e->resolved * TARGET_PAGE_SIZE;
        return gles_guest_rw(cpu, va, &byte, 1, 0) && gles_guest_fault_pending() ? -1 : 1;
    }
    memcpy(s->pages, e->pages, n * sizeof(ram_addr_t));
    return 0;
}

/* The newest generation on any page of RAM [addr, addr + len): what a display model that also
 * reads the VGA dirty log checks, since gles_surface_changed clears those bits for everyone (the
 * iPod LCD, which converts only dirty lines, showed a 1.x frame from the gesture before). */
uint64_t gles_host_ram_gen(uint64_t addr, uint64_t len)
{
    GLES_ON_ANGLE(gles_angle_host_ram_gen(addr, len));
    uint64_t gen = 0;

    for (size_t page = addr >> TARGET_PAGE_BITS;
         len && page <= (addr + len - 1) >> TARGET_PAGE_BITS && page < gles_page_gen_len; page++) {
        gen = MAX(gen, gles_page_gen[page]);
    }
    return gen;
}

/* Where the RAM block holding RAM offset `ram` ends: blocks can lie back to back in the offsets. */
static ram_addr_t gles_ram_block_end(ram_addr_t ram)
{
    ram_addr_t offset, end;

    WITH_RCU_READ_LOCK_GUARD() {
        RAMBlock *rb = qemu_ram_block_from_host(qemu_map_ram_ptr(NULL, ram), false, &offset);
        end = qemu_ram_get_offset(rb) + qemu_ram_get_used_length(rb);
    }
    return end;
}

/* Whether any of `s`'s pages was written since its texture was uploaded. */
static bool gles_surface_changed(GLESSurface *s)
{
    bool changed = !s->npages;

    for (unsigned i = 0, j; i < s->npages; i = j) {
        /* one bitmap scan per physically contiguous run, inside one RAM block: a clear may not cross one (the
         * guest can map DRAM's last page and the next block's first at consecutive addresses) */
        ram_addr_t end = gles_ram_block_end(s->pages[i]);
        for (j = i + 1; j < s->npages && s->pages[j] == s->pages[j - 1] + TARGET_PAGE_SIZE && s->pages[j] < end;
             j++) {
        }
        bool any = false;

        for (unsigned k = i; k < j; k++) {
            size_t page = s->pages[k] >> TARGET_PAGE_BITS;

            if (!physical_memory_get_dirty_flag(s->pages[k], DIRTY_MEMORY_VGA)) {
                continue;
            }
            any = true;
            if (page >= gles_page_gen_len) {
                size_t len = MAX(page + 1, gles_page_gen_len * 2);

                gles_page_gen = g_renew(uint64_t, gles_page_gen, len);
                memset(gles_page_gen + gles_page_gen_len, 0, (len - gles_page_gen_len) * sizeof(uint64_t));
                gles_page_gen_len = len;
            }
            gles_page_gen[page] = ++gles_gen;
        }
        if (!any) {
            continue;
        }
        /* one clear per run: each clear walks every TLB entry to re-arm write tracking */
        physical_memory_test_and_clear_dirty(s->pages[i], (ram_addr_t)(j - i) * TARGET_PAGE_SIZE,
                                             DIRTY_MEMORY_VGA, NULL);
    }
    for (unsigned i = 0; i < s->npages && !changed; i++) {
        size_t page = s->pages[i] >> TARGET_PAGE_BITS;

        changed = page < gles_page_gen_len && gles_page_gen[page] > s->gen;
    }
    return changed;
}

/* The pixels of `s` into the bound texture of its target, as desktop GL takes them. */
static int gles_surface_upload(GLESSurface *s, uint32_t fmt, uint8_t *pixels)
{
    unsigned target = s->target, w = s->width, h = s->height;
    GLenum glfmt = GL_BGRA, type = GL_UNSIGNED_BYTE;
    char fourcc[12];

    if (s->window) {                            /* rows reversed: the texture's first is memory's last */
        size_t rb = (size_t)w * gles_surface_bpp(fmt);
        g_autofree uint8_t *row = g_malloc(rb);
        for (unsigned y = 0; y < h / 2; y++) {
            uint8_t *top = pixels + y * rb, *bottom = pixels + (size_t)(h - 1 - y) * rb;
            memcpy(row, top, rb);
            memcpy(top, bottom, rb);
            memcpy(bottom, row, rb);
        }
    }
    switch (fmt) {
    case GLES_SURFACE_RGB555:
    case GLES_SURFACE_RGB555_BE:
        /* Expand backwards in place. L555 has no alpha, including when bit 15 is zero. */
        for (size_t i = (size_t)w * h; i-- > 0;) {
            unsigned value = fmt == GLES_SURFACE_RGB555_BE ? lduw_be_p(pixels + i * 2) :
                lduw_le_p(pixels + i * 2);
            for (unsigned c = 0; c < 3; c++) {
                unsigned component = (value >> (c * 5)) & 31;
                pixels[i * 4 + c] = (component << 3) | (component >> 2);
            }
            pixels[i * 4 + 3] = 255;
        }
        break;
    case GLES_SURFACE_ARGB1555:
    case GLES_SURFACE_ARGB1555_TWIDDLED: {
        /* Into rows of BGRA bytes (the ES 2.0 host has no 1_5_5_5_REV type). The bind checked a
         * twiddled surface square, a power of two and its memory one run of w * h pixels. */
        g_autofree uint8_t *in = g_memdup2(pixels, (size_t)w * h * 2);
        for (unsigned y = 0; y < h; y++) {
            for (unsigned x = 0; x < w; x++) {
                size_t t = fmt == GLES_SURFACE_ARGB1555 ? (size_t)y * w + x : 0;
                for (unsigned b = 0; fmt != GLES_SURFACE_ARGB1555 && (1u << b) < w; b++) {
                    t |= (size_t)((y >> b) & 1) << (2 * b) | (size_t)((x >> b) & 1) << (2 * b + 1);
                }
                unsigned value = in[t * 2] | (in[t * 2 + 1] << 8);
                uint8_t *p = pixels + ((size_t)y * w + x) * 4;
                for (unsigned c = 0; c < 3; c++) {
                    unsigned component = (value >> (c * 5)) & 31;
                    p[c] = (component << 3) | (component >> 2);
                }
                p[3] = value & 0x8000 ? 255 : 0;
            }
        }
        break;
    }
    case GLES_SURFACE_RGB565:   glfmt = GL_RGB;  type = GL_UNSIGNED_SHORT_5_6_5;   break;
    case GLES_SURFACE_RGBA4444: glfmt = GL_RGBA; type = GL_UNSIGNED_SHORT_4_4_4_4; break;
    case GLES_SURFACE_RGBA5551: glfmt = GL_RGBA; type = GL_UNSIGNED_SHORT_5_5_5_1; break;
    /* Sampled as (0, 0, 0, a) and (l, l, l, 1), as the SGX samples the 8-bit surfaces.
     * Refusing A008 left the zero texture (opaque black), so a shadow drew as a solid
     * translucent box. */
    case GLES_SURFACE_A8:       glfmt = GL_ALPHA;     break;
    case GLES_SURFACE_L8:       glfmt = GL_LUMINANCE; break;
    case GLES_SURFACE_LA88:
    case GLES_SURFACE_LA8_IOS10:
    case GLES_SURFACE_LA88_IOS7: glfmt = GL_LUMINANCE_ALPHA; break;
    case GLES_SURFACE_RGBA32:   glfmt = GL_RGBA;      break;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    case GLES_SURFACE_RGBA16F:
        glfmt = GL_RGBA;
        type = GL_HALF_FLOAT_ARB;
        break;
    case GLES_SURFACE_ARGB64:
        /* Big-endian A,R,G,B -> native-endian R,G,B,A, retaining all 16 bits. */
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint8_t *p = pixels + i * 8;
            uint16_t v[4] = { lduw_be_p(p + 2), lduw_be_p(p + 4),
                              lduw_be_p(p + 6), lduw_be_p(p) };
            memcpy(p, v, sizeof(v));
        }
        glfmt = GL_RGBA;
        type = GL_UNSIGNED_SHORT;
        break;
    case GLES_SURFACE_AG32:
#ifdef GLES_HOST_ANGLE
        /* ES 3.0 GL_RGBA16_EXT requires GL_RGBA (not GL_LUMINANCE_ALPHA); expand back-to-front in place. */
        for (size_t i = (size_t)w * h; i-- > 0;) {
            uint8_t *src = pixels + i * 4;
            uint16_t a = lduw_be_p(src), g = lduw_be_p(src + 2);
            uint16_t v[4] = { g, g, g, a };
            memcpy(pixels + i * 8, v, sizeof(v));
        }
        glfmt = GL_RGBA;
        type = GL_UNSIGNED_SHORT;
#else
        /* Big-endian alpha,gray -> native-endian luminance,alpha. */
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint8_t *p = pixels + i * 4;
            uint16_t v[2] = { lduw_be_p(p + 2), lduw_be_p(p) };
            memcpy(p, v, sizeof(v));
        }
        glfmt = GL_LUMINANCE_ALPHA;
        type = GL_UNSIGNED_SHORT;
#endif
        break;
#endif
    case GLES_SURFACE_ARGB32:
    case GLES_SURFACE_ABGR32:
#ifndef GLES_HOST_EAGL
        /* The packed type reads the word most-significant byte first, which for a
         * little-endian row is the byte order reversed: 'ARGB' bytes as BGRA, 'ABGR' as RGBA. */
        glfmt = fmt == GLES_SURFACE_ARGB32 ? GL_BGRA : GL_RGBA;
        type = GL_UNSIGNED_INT_8_8_8_8;
#else
        for (size_t i = 0; i < (size_t)w * h; i++) {   /* ES has no packed 32-bit type: reverse by hand */
            uint8_t *p = pixels + i * 4, t = p[0];
            p[0] = p[3]; p[3] = t; t = p[1]; p[1] = p[2]; p[2] = t;
        }
        glfmt = fmt == GLES_SURFACE_ARGB32 ? GL_BGRA : GL_RGBA;
#endif
        break;
    default:                    break;                  /* 'BGRA', and NV12 already converted to it */
    }
    gles_unpack_tight();
    if (!gles_charge_texture(target, 0, (uint64_t)w * h * gles_surface_host_bpp(fmt))) {
        gles_debug_texture(target);
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    gles_texture_begin();
    glTexImage2D(target, 0, gles_surface_internal_format(fmt), w, h, 0, glfmt, type, pixels);
    if (gles_texture_end(target, 0, (GLESPVRTCLevel){0})) {
        gles_refuse("surface:upload:%s", gles_fourcc(s->format, fourcc));
        gles_debug_texture(target);
        return -1;
    }
    s->gen = gles_gen;
    return 0;
}

/* A tracked surface's pixels straight from RAM: its pages were mapped at the
 * bind, so nothing can fault. */
static void gles_surface_fetch(GLESSurface *s, uint8_t *pixels)
{
    unsigned rowbytes = s->width * gles_surface_bpp(s->format);

    qc_gles_count((size_t)rowbytes * s->height, false);
    WITH_RCU_READ_LOCK_GUARD() {
        for (unsigned row = 0; row < s->height; row++) {
            uint64_t off = (s->base & ~TARGET_PAGE_MASK) + (uint64_t)row * s->stride;
            uint8_t *dst = pixels + (size_t)row * rowbytes;

            for (unsigned done = 0; done < rowbytes;) {
                uint64_t at = off + done;
                unsigned in = at & ~TARGET_PAGE_MASK;
                unsigned n = MIN(rowbytes - done, TARGET_PAGE_SIZE - in);

                memcpy(dst + done, qemu_map_ram_ptr(NULL, s->pages[at >> TARGET_PAGE_BITS] + in), n);
                done += n;
            }
        }
    }
}

/*
 * Whether the calling process still maps `s`'s memory where it was bound. A refresh
 * re-reads a surface's pages when they are written, but the pages were found at the
 * bind: once the guest frees the surface's memory or gives it back (6.x CoreAnimation
 * leaves the texture of an icon or label bound, and the binding process no longer maps
 * it), the next owner's writes mark them changed, and reading them put that memory in
 * the texture: noise in place of the icons, labels and wallpaper, spreading the longer
 * the device ran (issue 47). So is a written page the process stopped mapping while it
 * still maps the rest: under memory pressure 6.x drops single pages of a bound surface (the
 * wallpaper lost one 4 KiB page in every hundred, and their next owners' writes made noise
 * lines across Home, issue 48). The last page and every page written since the upload are
 * checked; the others are left alone, as at the bind (4.x keeps only the page touched last
 * mapped).
 */
static bool gles_surface_mapped(CPUState *cpu, const GLESSurface *s)
{
    unsigned last = s->npages - 1;
    ram_addr_t now;

    for (unsigned i = 0; i < s->npages; i++) {
        size_t page = s->pages[i] >> TARGET_PAGE_BITS;

        if (i != last && !(page < gles_page_gen_len && gles_page_gen[page] > s->gen)) continue;
        if (!gles_page_ram(cpu, (s->base & TARGET_PAGE_MASK) + (vaddr)i * TARGET_PAGE_SIZE, &now) ||
            now != s->pages[i]) {
            return false;
        }
    }
    return true;
}

/* A tracked surface's changed memory into its (bound) texture. */
static void gles_trace_surface(CPUState *cpu, const GLESSurface *s,
                               GLuint texture, uint32_t id, const char *phase,
                               const uint8_t *pixels)
{
    static unsigned captured;
    if (!trace_event_get_state_backends(TRACE_GLES_SURFACE_LOG)) {
        captured = 0;
        return;
    }
    if (s->width < 64 || s->height < 64 || !strcmp(phase, "cache-hit") ||
        captured++ >= 512) {
        return;
    }
    unsigned bpp = gles_surface_bpp(s->format);
    unsigned pixel_bytes = gles_surface_pixel_bytes(s->format);
    if (!bpp) bpp = 1; /* diagnostic luma sample for two-plane imports */
    uint64_t offset = (s->base & ~TARGET_PAGE_MASK) +
        (uint64_t)(s->height / 2) * s->stride + (s->width / 2) * bpp;
    ram_addr_t ram = s->npages ? s->pages[offset >> TARGET_PAGE_BITS] +
        (offset & ~TARGET_PAGE_MASK) : 0;
    uint8_t direct[8] = {0};
    const uint8_t *mid = pixels ? pixels +
        ((size_t)(s->height / 2) * s->width + s->width / 2) * pixel_bytes : direct;
    uint32_t address = s->base + (s->height / 2) * s->stride + (s->width / 2) * bpp;
    int result = cpu_memory_rw_debug(cpu, address, direct, sizeof(direct), false);
    TRACE_PRINTF(trace_gles_surface_log,
        "[gles-transfer] %s ctx=%08x tex=%u id=%u base=%08x size=%ux%u format=%08x bpp=%u "
        "ram-mid=%" PRIx64 " gen=%" PRIu64 " dirty=%u detached=%u "
        "pixels=%u,%u,%u,%u direct=%d:%u,%u,%u,%u\n",
        phase, gles_cur_ctx, texture, id, s->base, s->width, s->height, s->format, bpp,
        (uint64_t)ram, s->gen, s->dirty, s->detached,
        mid[0], mid[1], mid[2], mid[3], result,
        direct[0], direct[1], direct[2], direct[3]);
}

static int gles_surface_reload(GLESSurface *s)
{
    g_autofree uint8_t *pixels = g_malloc((size_t)s->width * s->height * gles_surface_pixel_bytes(s->format));

    gles_surface_fetch(s, pixels);
    return gles_surface_upload(s, s->format, pixels);
}

static bool gles_surface_same(const GLESSurface *a, const GLESSurface *b)
{
    return a->npages && a->npages == b->npages && a->base == b->base && a->stride == b->stride &&
        a->width == b->width && a->height == b->height && a->format == b->format &&
        a->window == b->window &&
        !memcmp(a->pages, b->pages, a->npages * sizeof(ram_addr_t));
}

/*
 * 4.x's CoreAnimation attaches a layer's surface to a texture for the draws
 * that use it and detaches it after (GLEngine's gliSetInteger 0x38E/0x39B),
 * rotating a few texture names among many surfaces, so every frame of an
 * animation re-attached megabytes that had not changed. A detached texture
 * keeps the surface's pixels: it is the cache for the next attach of that
 * surface, to any name, until something else writes the texture
 * (gles_surface_forget) or the surface's memory changes.
 */
static void gles_surface_forget(GLenum target)
{
    GLint name = 0;
    GLESSurface *s;

    if (!gh.surfaces) return;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (target == GL_TEXTURE_RECTANGLE_ARB) {
        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE_ARB, &name);
    } else
#endif
    if (target == GL_TEXTURE_2D) {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    }
    s = name ? g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(name)) : NULL;
    if (s && s->detached) g_hash_table_remove(gh.surfaces, GUINT_TO_POINTER(name));
}

/* Texture `from` (a detached copy of the surface) into `to`, bound at `target`, on the host GPU. */
static bool gles_surface_copy(GLuint from, const GLESSurface *src, GLuint to, GLenum target)
{
#ifdef GLES_HOST_EAGL
    return false;       /* ponytail: no blit on the ES 2.0 host; it re-reads */
#else
    GLint read_fb = 0, draw_fb = 0;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), mask[4];

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT, &read_fb);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_EXT, &draw_fb);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    if (!gles_charge_texture(target, 0, (uint64_t)src->width * src->height * gles_surface_host_bpp(src->format))) return false;
    gles_tex_charge.table = NULL;   /* kept whatever the copy does: the storage is made */
    gles_texture_begin();
    glTexImage2D(target, 0, gles_surface_internal_format(src->format),
                 src->width, src->height, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
    /* the writeback's scratch framebuffer reads, a second one draws (bound first, so it is in use) */
    if (!gh.sync_fbo) gh.sync_fbo = gles_private_name(glIsFramebufferEXT);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, gh.sync_fbo);
    if (!gh.copy_fbo) gh.copy_fbo = gles_private_name(glIsFramebufferEXT);
    glFramebufferTexture2DEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, src->target, from, 0);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, gh.copy_fbo);
    glFramebufferTexture2DEXT(GL_DRAW_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, target, to, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlitFramebufferEXT(0, 0, src->width, src->height, 0, 0, src->width, src->height,
                         GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glFramebufferTexture2DEXT(GL_DRAW_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, target, 0, 0);
    glFramebufferTexture2DEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, src->target, 0, 0);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, read_fb);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, draw_fb);
    return glGetError() == GL_NO_ERROR;
#endif
}

#ifdef GLES_HOST_WEBGL
static void gles_scanout_release(CPUState *cpu, GLuint texture);
static void gles_scanout_sampled(ram_addr_t ram, GLuint texture);
#endif

static int64_t gles_bind_surface(CPUState *cpu, const uint32_t *a, uint32_t id)
{
    bool window = a[0] & GLES_SURFACE_WINDOW_ORDER;
    unsigned target = a[0] & ~GLES_SURFACE_WINDOW_ORDER, w = a[3], h = a[4], fmt = a[5];
    bool nv12 = fmt == 0x34323076 || fmt == 0x34323066;
    unsigned bpp = gles_surface_bpp(fmt);
    GLint texture = 0;
    char fourcc[12];
    static unsigned traced;
    if (getenv("IT_GLES_VERBOSE") && (nv12 || traced++ < 32)) {
        fprintf(stderr, "[gles] surface target=%x base=%08x stride=%u %ux%u fmt=%08x uv=%08x/%u\n",
                target, a[1], a[2], w, h, fmt, a[6], a[7]);
    }
    GLenum binding = GL_TEXTURE_BINDING_2D;
    g_autofree uint8_t *pixels = NULL;
    if (target != GL_TEXTURE_2D) {
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if (target != GL_TEXTURE_RECTANGLE_ARB) {
            gles_refuse("surface:target:0x%x", target);
            return -1;
        }
        binding = GL_TEXTURE_BINDING_RECTANGLE_ARB;
#else
        gles_refuse("surface:target:0x%x", target);
        return -1;
#endif
    }
    glGetIntegerv(binding, &texture);
    if (!texture) {
        gles_refuse("surface:no-texture");
        return -1;
    }
#ifdef GLES_HOST_WEBGL
    gles_scanout_release(cpu, texture);
#endif
    if (!a[1]) {
        GLESSurface *s = gh.surfaces ? g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(texture)) : NULL;
        if (s && s->npages && !s->dirty) {
            s->detached = true;         /* the texture still holds the surface's pixels */
        } else if (s) {                 /* rendered pixels that never reach the guest, as on detach */
            g_hash_table_remove(gh.surfaces, GUINT_TO_POINTER(texture));
        }
        return 0;
    }
    /* The SGX's texture limit is 2048, but CoreAnimation hands the engine wider layer
     * surfaces (Exit Strategy: 2240x416) and the desktop takes 16384; 4096 keeps a bind
     * under 128 MiB for an eight-byte surface. */
    if (!w || !h || w > 4096 || h > 4096) {
        gles_refuse("surface:size:%ux%u", w, h);
        gles_debug_texture(target);
        return -1;
    }
    if (!nv12 && !bpp) {
        gles_refuse("surface:%s", gles_fourcc(fmt, fourcc));
        gles_debug_texture(target);
        return -1;
    }
    if (window && nv12) {
        gles_refuse("surface:window:%s", gles_fourcc(fmt, fourcc));
        return -1;
    }
    /* ponytail: square twiddled surfaces only, the ones seen; a rectangle's order is unconfirmed */
    if (fmt == GLES_SURFACE_ARGB1555_TWIDDLED && (window || w != h || (w & (w - 1)) || a[2] != w * 2)) {
        gles_refuse("surface:%s:%ux%u/%u", gles_fourcc(fmt, fourcc), w, h, a[2]);
        gles_debug_texture(target);
        return -1;
    }
    if (gles_surface_flush(cpu, a[1])) return -1;     /* a rendered alias: its pixels are on the host */

    unsigned npages = gles_surface_npages(a[1], a[2], w, h, bpp, nv12);
    g_autofree GLESSurface *surface = g_malloc0(sizeof(GLESSurface) + npages * sizeof(ram_addr_t));
    surface->base = a[1]; surface->stride = a[2]; surface->width = w; surface->height = h;
    surface->format = fmt; surface->uv = a[6]; surface->uvstride = a[7]; surface->target = target;
    surface->window = window;
    surface->npages = npages;
    if (npages) {
        int r = gles_surface_resolve(cpu, id, surface);
        if (r < 0) return -1;                   /* reissued once the page is in */
        if (r > 0) surface->npages = 0;         /* not RAM: re-read through the MMU at every draw */
#ifdef GLES_HOST_WEBGL
        if (!r) gles_scanout_sampled(surface->pages[0], texture);
#endif
    }
    if (!gh.surfaces) gh.surfaces = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    GLESSurface *old = g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(texture));
    if (old && old->target == target && gles_surface_same(old, surface) && !gles_surface_changed(old)) {
        gles_trace_surface(cpu, old, texture, id, "cache-hit", NULL);
        old->detached = false;  /* the same memory, unwritten since it was uploaded: the texture is current */
        return 0;
    }
    if (surface->npages) {
        GHashTableIter it;
        gpointer key, value;

        g_hash_table_iter_init(&it, gh.surfaces);
        while (g_hash_table_iter_next(&it, &key, &value)) {
            GLESSurface *src = value;
            if (src->detached && GPOINTER_TO_UINT(key) != (unsigned)texture &&
                gles_surface_same(src, surface) && !gles_surface_changed(src)) {
                if (!gles_surface_copy(GPOINTER_TO_UINT(key), src, texture, target)) break;
                gles_trace_surface(cpu, surface, texture, id, "texture-copy", NULL);
                surface->gen = src->gen;
                g_hash_table_replace(gh.surfaces, GUINT_TO_POINTER(texture), g_steal_pointer(&surface));
                return 0;
            }
        }
    }
    gles_surface_changed(surface);              /* what is read next is the current generation */

    pixels = g_malloc((size_t)w * h * gles_surface_pixel_bytes(fmt));
    if (surface->npages) {
        gles_surface_fetch(surface, pixels);    /* every page was just mapped: no fault can come */
    } else if (nv12) {
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if ((w | h) & 1) {
            gles_refuse("surface:nv12:odd-size");
            gles_debug_texture(target);
            return -1;
        }
        g_autofree uint8_t *planes = g_malloc((size_t)w * h * 3 / 2);
        if (!gles_surface_read(cpu, a[1], a[2], h, w, planes) ||
            !gles_surface_read(cpu, a[6], a[7], h / 2, w, planes + (size_t)w * h) ||
            !gles_surface_nv12(w, h, fmt, planes, pixels)) {
            if (!gles_guest_fault_pending()) {
                gles_refuse("surface:read:%s", gles_fourcc(fmt, fourcc));
                gles_debug_texture(target);
            }
            return -1;
        }
#else
        gles_refuse("surface:%s", gles_fourcc(fmt, fourcc));
        gles_debug_texture(target);
        return -1;
#endif
    } else if (!gles_surface_read(cpu, a[1], a[2], h, w * bpp, pixels)) {
        if (!gles_guest_fault_pending()) {      /* else the bind is reissued once the page is in */
            gles_refuse("surface:read:%s", gles_fourcc(fmt, fourcc));
            gles_debug_texture(target);
        }
        return -1;
    }
    gles_trace_surface(cpu, surface, texture, id, "upload", pixels);
    if (gles_surface_upload(surface, nv12 ? GLES_SURFACE_BGRA32 : fmt, pixels)) return -1;
    g_hash_table_replace(gh.surfaces, GUINT_TO_POINTER(texture), g_steal_pointer(&surface));
    return 0;
}

/* -trace gles_obj_log: host microseconds spent moving IOSurface pixels. */
static int64_t gles_us_sync, gles_us_refresh, gles_us_call;
static uint64_t gles_slot_us[8192], gles_slot_calls[8192];
static int gles_obj_stats = -1;

static int64_t gles_sync_surface_1(CPUState *cpu);
static bool gles_refresh_surfaces_1(CPUState *cpu);

static int64_t gles_sync_surface(CPUState *cpu)
{
    int64_t t0 = gles_obj_stats > 0 ? g_get_monotonic_time() : 0, r;
    r = gles_sync_surface_1(cpu);
    if (t0) gles_us_sync += g_get_monotonic_time() - t0;
    return r;
}

static bool gles_refresh_surfaces(CPUState *cpu)
{
    int64_t t0 = gles_obj_stats > 0 ? g_get_monotonic_time() : 0;
    bool r = gles_refresh_surfaces_1(cpu);
    if (t0) gles_us_refresh += g_get_monotonic_time() - t0;
    return r;
}

/* The surface the bound framebuffer renders into, if it is one: the host texture is
 * now the newer copy. Its guest memory is written by gles_surface_flush at the frame's
 * glFlush/glFinish or its return to the default framebuffer (or when something
 * re-reads that memory), never at a switch between two FBOs: CA's
 * display surface is scanned out from that memory, and a partial frame written at a
 * framebuffer switch was latched as a black (dimmed wallpaper only) frame on 4.2.1's
 * app-close zoom. */
static int64_t gles_sync_surface_1(CPUState *cpu)
{
    GLint kind = 0, texture = 0;
    if (!gh.surfaces || !gh.bound_framebuffer) return 0;
    glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
        GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &kind);
    if (kind != GL_TEXTURE) return 0;
    glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
        GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &texture);
    GLESSurface *s = g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(texture));
    if (!s) return 0;
    if (s->detached) {                  /* rendering into a plain texture: no longer the surface's copy */
        g_hash_table_remove(gh.surfaces, GUINT_TO_POINTER(texture));
        return 0;
    }
    if (s->format != GLES_SURFACE_BGRA32 && s->format != GLES_SURFACE_RGBA32 &&
        s->format != GLES_SURFACE_RGB565 && s->format != GLES_SURFACE_RGB555 &&
        s->format != GLES_SURFACE_RGB555_BE
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        && s->format != GLES_SURFACE_ARGB64 && s->format != GLES_SURFACE_AG32 &&
        s->format != GLES_SURFACE_RGBA16F
        && s->format != 0x34323076 && s->format != 0x34323066
#endif
        ) {
        char fourcc[12];
        gles_refuse("surface:render:%s", gles_fourcc(s->format, fourcc));
        TRACE_PRINTF(trace_gles_surface_log,
            "[gles-transfer] unsupported-render ctx=%08x tex=%u base=%08x size=%ux%u format=%08x uv=%08x/%u\n",
            gles_cur_ctx, texture, s->base, s->width, s->height,
            s->format, s->uv, s->uvstride);
        return -1;
    }
    s->dirty = true;
#ifdef GLES_HOST_WEBGL
    s->drawn = true;
#endif
    return 0;
}

/* Texture `texture`'s pixels into its surface's guest memory. */
static int gles_surface_writeback(CPUState *cpu, GLuint texture, GLESSurface *s)
{
#ifdef GLES_HOST_WEBGL
    webgl_count_read(s->kept ? READ_REBOUND : READ_SURFACE);
#endif
    if (s->npages) {
        /* Refresh page generations before checking ownership, as on upload.
         * Cached GPU addresses must not write into a surface's next owner. */
        gles_surface_changed(s);
        if (!gles_surface_mapped(cpu, s)) {
            if (gles_refuse("surface:stale-writeback")) {
                fprintf(stderr, "[gles] discarded writeback to stale surface "
                        "storage (texture %u, base 0x%08x)\n", texture, s->base);
            }
            s->dirty = false;
            s->detached = true;
            return 0;
        }
    }
    GLint framebuffer = 0;
    bool rgb555 = s->format == GLES_SURFACE_RGB555 || s->format == GLES_SURFACE_RGB555_BE;
    bool mono = s->format == GLES_SURFACE_A8 || s->format == GLES_SURFACE_L8 ||
                s->format == GLES_SURFACE_LA88 || s->format == GLES_SURFACE_LA88_IOS7 ||
                s->format == GLES_SURFACE_LA8_IOS10;
    unsigned bpp = gles_surface_bpp(s->format);
    size_t room = (size_t)s->width * s->height * gles_surface_pixel_bytes(s->format);
    g_autofree uint8_t *pixels = g_malloc(room);
    GLenum readfmt = bpp == 2 && !rgb555 && !mono ? GL_RGB :
        s->format == GLES_SURFACE_RGBA32 ? GL_RGBA : GL_BGRA;
    GLenum readtype = bpp == 2 && !rgb555 && !mono ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE;
    unsigned readbpp = bpp == 2 && !rgb555 && !mono ? 2 : 4;
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (s->format == GLES_SURFACE_RGBA16F || s->format == GLES_SURFACE_ARGB64 ||
        s->format == GLES_SURFACE_AG32) {
        readfmt = GL_RGBA;
        readtype = s->format == GLES_SURFACE_RGBA16F ? GL_HALF_FLOAT_ARB : GL_UNSIGNED_SHORT;
        readbpp = 8;
    }
#endif

    /* Read through a scratch framebuffer: the texture is no longer the bound
     * target by the time its frame is flushed. */
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &framebuffer);
    if (!gh.sync_fbo) gh.sync_fbo = gles_private_name(glIsFramebufferEXT);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.sync_fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, s->target, texture, 0);
    bool read = gles_read_pixels(0, 0, s->width, s->height,
                                 readfmt, readtype, readbpp, 1, pixels, room);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, s->target, 0, 0);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer);
    if (!read || glGetError() != GL_NO_ERROR) {
        gles_refuse("surface:writeback");
        s->dirty = false;
        return -1;
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (s->format == 0x34323076 || s->format == 0x34323066) {
        g_autofree uint8_t *planes = g_malloc((size_t)s->width * s->height * 3 / 2);
        if (!gles_bgra_to_nv12(s->width, s->height, s->format == 0x34323066,
                               pixels, planes)) return -1;
        uint32_t bases[] = {s->base, s->uv}, strides[] = {s->stride, s->uvstride};
        for (unsigned plane = 0; plane < 2; plane++) {
            unsigned rows = s->height >> plane;
            const uint8_t *src = planes + (plane ? (size_t)s->width * s->height : 0);
            if (!gles_surface_range(bases[plane], strides[plane], rows, s->width)) return -1;
            for (unsigned row = 0; row < rows; row++) {
                for (unsigned done = 0; done < s->width;) {
                    vaddr va = bases[plane] + row * strides[plane] + done;
                    unsigned in = va & ~TARGET_PAGE_MASK;
                    unsigned n = MIN(s->width - done, TARGET_PAGE_SIZE - in);
                    ram_addr_t ram;
                    if (!gles_page_ram(cpu, va & TARGET_PAGE_MASK, &ram)) {
                        uint8_t byte;
                        /* Ask the normal bridge fault path to make the source
                         * mapping resident; writable CPU permission is not
                         * required for GPU DMA into a shared IOSurface. */
                        gles_guest_rw(cpu, va, &byte, 1, 0);
                        return -1;
                    }
                    WITH_RCU_READ_LOCK_GUARD() {
                        memcpy(qemu_map_ram_ptr(NULL, ram + in), src + (size_t)row * s->width + done, n);
                    }
                    physical_memory_set_dirty_range(ram + in, n, DIRTY_CLIENTS_ALL);
                    done += n;
                }
            }
        }
        s->dirty = false;
        s->gen = gles_gen;
        gles_trace_surface(cpu, s, texture, 0, "writeback-nv12", pixels);
        return 0;
    }
#endif
    if (mono) {
        gles_surface_pack_mono(s->format, pixels, (size_t)s->width * s->height);
    }
    if (rgb555) {
        for (size_t i = 0; i < (size_t)s->width * s->height; i++) {
            unsigned value = (pixels[i * 4] >> 3) |
                ((pixels[i * 4 + 1] >> 3) << 5) | ((pixels[i * 4 + 2] >> 3) << 10);
            if (s->format == GLES_SURFACE_RGB555_BE) {
                stw_be_p(pixels + i * 2, value);
            } else {
                stw_le_p(pixels + i * 2, value);
            }
        }
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (s->format == GLES_SURFACE_ARGB64 || s->format == GLES_SURFACE_AG32) {
        for (size_t i = 0; i < (size_t)s->width * s->height; i++) {
            uint16_t v[4];
            memcpy(v, pixels + i * 8, sizeof(v));
            uint8_t *p = pixels + i * bpp;
            stw_be_p(p, v[3]);
            stw_be_p(p + 2, v[0]);
            if (s->format == GLES_SURFACE_ARGB64) {
                stw_be_p(p + 4, v[1]);
                stw_be_p(p + 6, v[2]);
            }
        }
    }
#endif
    if (trace_event_get_state_backends(TRACE_GLES_SURFACE_LOG)) {
        static unsigned traced;
        uint64_t sum = 0;
        for (size_t i = 0; i < (size_t)s->width * s->height * bpp; i += 97) sum += pixels[i];
        if (traced++ < 40) TRACE_PRINTF(trace_gles_surface_log, "[gles] sync surface tex %d -> %08x %ux%u sample-sum %" PRIu64 "\n",
                                   texture, s->base, s->width, s->height, sum);
    }
    /*
     * Where its pages are known (by the surface's kernel ID), the frame goes to them as
     * the SGX writes a surface, through its own MMU: the binding process may map a
     * surface read-only (5.x SpringBoard's layer surfaces: every store faulted, the
     * kernel returned without making the page writable, and the frame was dropped).
     */
    for (unsigned row = 0; row < s->height; row++) {
        unsigned from = s->window ? s->height - 1 - row : row;
        const uint8_t *src = pixels + (size_t)from * s->width * bpp;
        if (!s->npages) {
            if (gles_guest_rw(cpu, s->base + row * s->stride, (uint8_t *)src, s->width * bpp, 1)) return -1;
            continue;
        }
        qc_gles_count(s->width * bpp, true);
        uint64_t off = (s->base & ~TARGET_PAGE_MASK) + (uint64_t)row * s->stride;
        for (unsigned done = 0, len = s->width * bpp; done < len;) {
            uint64_t at = off + done;
            unsigned in = at & ~TARGET_PAGE_MASK, n = MIN(len - done, TARGET_PAGE_SIZE - in);
            ram_addr_t ram = s->pages[at >> TARGET_PAGE_BITS] + in;
            WITH_RCU_READ_LOCK_GUARD() {
                memcpy(qemu_map_ram_ptr(NULL, ram), src + done, n);
            }
            physical_memory_set_dirty_range(ram, n, DIRTY_CLIENTS_ALL);
            done += n;
        }
    }
    s->dirty = false;
#ifdef GLES_HOST_WEBGL
    s->kept = s->drawn = false;
#endif
    /* Our own write: its aliases see a new generation, this texture already holds it. */
    gles_trace_surface(cpu, s, texture, 0, "writeback", pixels);
    gles_surface_changed(s);
    s->gen = gles_gen;
    return 0;
}

#ifdef GLES_HOST_WEBGL
/*
 * What the panel scans out, kept on the GPU.
 *
 * Reading a frame back stalls WebGL for milliseconds, and the page only has to show it. So a finished frame whose memory
 * the LCD has scanned out before, on either plane, stays in a texture: CoreAnimation's in the one it drew, an app's in a
 * copy of its drawable (gles_present_keep). Its surface is still `dirty`, and the LCD asks for it here at the next refresh.
 * Its guest memory is written when something is known to read it: another binding of it, as the compositor's, a saved
 * state, a screendump, the texture's deletion. For the guest's own CPU (a screenshot), which cannot be seen coming, a
 * frame is also written once it has stood for GLES_SCANOUT_SETTLE_MS. A page the guest's CPU has written since is left
 * alone: the frame would have been in memory before that.
 * shortcut: a guest that reads the panel's memory while it is moving gets the frame before the motion; trap reads of
 * those pages if an app does.
 */
#define GLES_SCANOUT_SETTLE_MS 200
static struct GLESScanout {
    GLESGroup *group;
    GLuint texture;
    bool own;           /* the texture is gles_present_keep's, not the guest's */
    ram_addr_t ram;
    uint64_t serial;    /* of the frame, across all of them */
    int64_t at;         /* when it was finished, host ms */
} gles_scanouts[8];
static ram_addr_t gles_panel_bases[8];  /* the latest the LCD scanned out, the current ones first */
static uint64_t gles_scanout_serial;

/* IT_GLES_READBACK=1: an app's frames, the planes and repeated commits go through the guest's memory, to compare with. */
bool gles_scanout_through_memory(void)
{
    static int on = -1;

    if (on < 0) on = getenv("IT_GLES_READBACK") != NULL;
    return on;
}

static GLESSurface *gles_scanout_surface(const struct GLESScanout *r)
{
    GLESSurface *s = r->group ? g_hash_table_lookup(r->group->surfaces, GUINT_TO_POINTER(r->texture)) : NULL;

    return s && s->kept && s->npages && s->pages[0] == r->ram ? s : NULL;
}

/* The kept surface whose memory starts at `ram`, if there is one. */
static GLESSurface *gles_scanout_find(ram_addr_t ram, struct GLESScanout **found)
{
    for (unsigned i = 0; i < ARRAY_SIZE(gles_scanouts); i++) {
        GLESSurface *s = gles_scanouts[i].ram == ram ? gles_scanout_surface(&gles_scanouts[i]) : NULL;
        if (s) {
            *found = &gles_scanouts[i];
            return s;
        }
    }
    return NULL;
}

static void gles_scanout_write(struct GLESScanout *r, GLESSurface *s, unsigned cause)
{
    size_t row = (size_t)s->width * 4, size = row * s->height;
    g_autofree uint8_t *pixels = g_malloc(size), *rows = g_malloc(size);

    webgl_count_read(cause);
    if (!es1_read_texture(r->group->root->context, r->texture, s->width, s->height, pixels)) {
        gles_refuse("scanout:read");
        return;
    }
    for (unsigned y = 0; y < s->height; y++) memcpy(rows + y * row, pixels + (s->window ? s->height - 1 - y : y) * row, row);
    gles_surface_changed(s);
    for (size_t at = 0; at < size; at += TARGET_PAGE_SIZE) {
        ram_addr_t ram = r->ram + at;
        size_t page = ram >> TARGET_PAGE_BITS, n = MIN(size - at, TARGET_PAGE_SIZE);

        if (page < gles_page_gen_len && gles_page_gen[page] > s->gen) continue;
        WITH_RCU_READ_LOCK_GUARD() {
            memcpy(qemu_map_ram_ptr(NULL, ram), rows + at, n);
        }
        physical_memory_set_dirty_range(ram, n, DIRTY_CLIENTS_ALL);
    }
    s->dirty = false;
    gles_surface_changed(s);
    s->gen = gles_gen;
}

/* Forgets a kept frame, written to its memory first if `write`: without, another has taken its place there. */
static void gles_scanout_drop(struct GLESScanout *r, bool write)
{
    GLESSurface *s = gles_scanout_surface(r);

    if (s) {
        if (write && s->dirty) gles_scanout_write(r, s, READ_MEMORY);
        s->kept = s->dirty = false;
    }
    if (r->own && r->group) {
        CGLContextObj was = angle_current;
        CGLSetCurrentContext(r->group->root);
        g_hash_table_remove(r->group->surfaces, GUINT_TO_POINTER(r->texture));
        glDeleteTextures(1, &r->texture);
        CGLSetCurrentContext(was);
    }
    *r = (struct GLESScanout){ 0 };
}

static bool gles_scanout_keep(GLuint texture, GLESSurface *s)
{
    struct GLESScanout *r = NULL;
    bool known = false;

    if (!s->drawn && s->kept) return true;
    if (!gh.group || !s->npages || s->format != GLES_SURFACE_BGRA32 || s->stride != s->width * 4 ||
        (s->base & ~TARGET_PAGE_MASK)) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(gles_panel_bases); i++) known |= gles_panel_bases[i] == s->pages[0];
    for (unsigned i = 1; i < s->npages; i++) known &= s->pages[i] == s->pages[0] + i * TARGET_PAGE_SIZE;
    if (!known) return false;
    for (unsigned i = 0; i < ARRAY_SIZE(gles_scanouts); i++) {
        struct GLESScanout *c = &gles_scanouts[i];
        if (c->ram == s->pages[0]) { r = c; break; }
        if (!r || c->serial < r->serial) r = c;
    }
    if (r->group != gh.group || r->texture != texture) gles_scanout_drop(r, r->ram != s->pages[0]);
    *r = (struct GLESScanout){ gh.group, texture, r->own, s->pages[0], ++gles_scanout_serial, g_get_monotonic_time() / 1000 };
    gles_surface_changed(s);
    s->gen = gles_gen;
    s->drawn = false;
    s->kept = true;
    return true;
}

/* The drawable, presented into the surface at `base`: a copy of it is kept for the panel and nothing is read back. False
 * where the panel does not scan that memory out, or not as it is. */
static bool gles_present_keep(CPUState *cpu, uint32_t base, uint32_t stride, uint32_t w, uint32_t h, uint32_t format)
{
    if (gles_scanout_through_memory()) return false;
    unsigned npages = gles_surface_npages(base, stride, w, h, 4, false);
    g_autofree GLESSurface *s = NULL;
    struct GLESScanout *r = NULL;
    GLint bound = 0;
    GLuint texture;
    bool known = false;

    if (!gh.group || !npages || format != GLES_SURFACE_BGRA32 || stride != w * 4 || (base & ~TARGET_PAGE_MASK) ||
        w != gh.drawable_width || h != gh.drawable_height) {
        return false;
    }
    s = g_malloc0(sizeof(*s) + npages * sizeof(ram_addr_t));
    if (gles_surface_map(cpu, base, npages, s->pages, 0) != npages) return false;
    for (unsigned i = 0; i < ARRAY_SIZE(gles_panel_bases); i++) known |= gles_panel_bases[i] == s->pages[0];
    for (unsigned i = 1; i < npages; i++) known &= s->pages[i] == s->pages[0] + i * TARGET_PAGE_SIZE;
    if (!known) return false;
    *s = (GLESSurface){ .base = base, .stride = stride, .width = w, .height = h, .format = format, .target = GL_TEXTURE_2D,
                        .window = true, .dirty = true, .drawn = true, .npages = npages };
    for (unsigned i = 0; i < ARRAY_SIZE(gles_scanouts); i++) {
        struct GLESScanout *c = &gles_scanouts[i];
        if (c->own && c->group == gh.group && c->ram == s->pages[0]) r = c;
    }
    texture = r ? r->texture : gles_private_name(glIsTexture);
    GLESSurface *old = r ? g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(texture)) : NULL;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glBindTexture(GL_TEXTURE_2D, texture);
    if (!old || old->width != w || old->height != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.fbo);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gles_host_fbo(gh.bound_framebuffer));
    glBindTexture(GL_TEXTURE_2D, bound);
    glFlush();

    GLESSurface *kept = g_steal_pointer(&s);
    g_hash_table_replace(gh.surfaces, GUINT_TO_POINTER(texture), kept);
    gles_scanout_keep(texture, kept);
    if (gles_scanout_find(kept->pages[0], &r)) r->own = true;
    return true;
}

/* Before the compositor samples the memory at `ram` through another texture. */
static void gles_scanout_sampled(ram_addr_t ram, GLuint texture)
{
    struct GLESScanout *r;
    GLESSurface *s = gles_scanout_find(ram, &r);

    if (s && s->dirty && (r->texture != texture || r->group != gh.group)) gles_scanout_write(r, s, READ_SAMPLED);
}

static bool gles_scanout_ram(hwaddr pa, ram_addr_t *ram)
{
    hwaddr xlat, len = TARGET_PAGE_SIZE;
    MemoryRegion *mr;

    WITH_RCU_READ_LOCK_GUARD() {
        mr = address_space_translate(&address_space_memory, pa, &xlat, &len, false, MEMTXATTRS_UNSPECIFIED);
    }
    if (!pa || !memory_region_is_ram(mr)) return false;
    *ram = memory_region_get_ram_addr(mr) + xlat;
    return true;
}

void gles_scanout_flush(hwaddr pa)
{
    struct GLESScanout *r;
    ram_addr_t ram;
    GLESSurface *s = gles_scanout_ram(pa, &ram) ? gles_scanout_find(ram, &r) : NULL;

    if (s && s->dirty) gles_scanout_write(r, s, READ_MEMORY);
}

/* The frame at a commit of the page already on the panel (lcd_commit), which the guest may draw over from here on. */
static struct { GLuint picture; unsigned w, h; bool flip, shown; } gles_latched;

bool gles_scanout_latch(hwaddr pa, unsigned w, unsigned h)
{
    struct GLESScanout *r;
    ram_addr_t ram;
    GLESSurface *s = gles_scanout_ram(pa, &ram) ? gles_scanout_find(ram, &r) : NULL;

    if (!s || s->width != w || s->height != h || gles_scanout_through_memory()) return false;
    if (gles_surface_changed(s)) return false;      /* drawn by the CPU as well: gles_scanout_present sorts that out */
    if (!gles_latched.picture) gles_latched.picture = es1_new_picture();
    es1_copy_picture(gles_latched.picture, r->group->root->context, r->texture, w, h);
    gles_latched.w = w; gles_latched.h = h;
    gles_latched.flip = s->window;
    gles_latched.shown = false;
    return true;
}

void gles_scanout_present_latched(const uint8_t (*lut)[256], bool changed)
{
    if (gles_latched.shown && !changed) return;
    es1_present((Es1Plane[2]){ { .name = gles_latched.picture, .flip = gles_latched.flip, .w = gles_latched.w,
                                 .h = gles_latched.h } }, lut);
    gles_latched.shown = true;
}

void gles_scanout_read_latched(uint8_t *bgra)
{
    size_t row = (size_t)gles_latched.w * 4;
    g_autofree uint8_t *pixels = g_malloc(row * gles_latched.h);

    webgl_count_read(READ_MEMORY);
    es1_read_picture(gles_latched.picture, gles_latched.w, gles_latched.h, pixels);
    for (unsigned y = 0; y < gles_latched.h; y++) {
        memcpy(bgra + y * row, pixels + (gles_latched.flip ? gles_latched.h - 1 - y : y) * row, row);
    }
}

/* A plane the guest's CPU drew, as a picture, uploaded again when its memory changed. */
static struct GLESMemoryPlane {
    GLESSurface *s;
    GLuint picture;
    uint64_t serial;
} gles_memory_planes[2];

static bool gles_memory_plane(struct GLESMemoryPlane *m, const GLESScanPlane *p, ram_addr_t ram)
{
    size_t row = (size_t)p->w * 4, size = p->stride * (p->h - 1) + row;
    unsigned npages = ((ram & ~TARGET_PAGE_MASK) + size + TARGET_PAGE_SIZE - 1) >> TARGET_PAGE_BITS;
    GLESSurface *s = m->s;
    bool fresh = !s || s->npages != npages || s->pages[0] != (ram & TARGET_PAGE_MASK) || s->width != p->w ||
                 s->height != p->h || s->stride != p->stride;

    if (size > gles_ram_block_end(ram) - ram) return false;
    if (fresh) {
        g_free(s);
        s = m->s = g_malloc0(sizeof(*s) + npages * sizeof(ram_addr_t));
        s->width = p->w; s->height = p->h; s->stride = p->stride; s->npages = npages;
        for (unsigned i = 0; i < npages; i++) s->pages[i] = (ram & TARGET_PAGE_MASK) + i * TARGET_PAGE_SIZE;
    }
    if (gles_surface_changed(s) || fresh) {
        g_autofree uint8_t *pixels = g_malloc(row * p->h);
        WITH_RCU_READ_LOCK_GUARD() {
            const uint8_t *host = qemu_map_ram_ptr(NULL, ram);
            for (unsigned y = 0; y < p->h; y++) memcpy(pixels + y * row, host + (size_t)y * p->stride, row);
        }
        if (!m->picture) m->picture = es1_new_picture();
        es1_set_picture(m->picture, pixels, p->w, p->h);
        m->serial = ++gles_scanout_serial;
        s->gen = gles_gen;
    }
    return true;
}

bool gles_scanout_present(const GLESScanPlane planes[2], const uint8_t (*lut)[256], bool changed)
{
    static GLESScanPlane shown[2];
    static uint64_t shown_serial[2];
    Es1Plane out[2] = { 0 };
    uint64_t serial[2] = { 0 };
    ram_addr_t ram[2] = { 0 };
    bool any = false;
    int64_t now = g_get_monotonic_time() / 1000;

    for (unsigned i = 0; i < ARRAY_SIZE(gles_scanouts); i++) {
        GLESSurface *s = gles_scanout_surface(&gles_scanouts[i]);
        if (s && s->dirty && now - gles_scanouts[i].at > GLES_SCANOUT_SETTLE_MS) gles_scanout_write(&gles_scanouts[i], s, READ_SETTLED);
    }
    for (int p = 0; p < 2; p++) {
        struct GLESScanout *r;
        GLESSurface *s;
        unsigned i = 0;

        if (!planes[p].pa) continue;
        if (!gles_scanout_ram(planes[p].pa, &ram[p])) return false;
        while (i < ARRAY_SIZE(gles_panel_bases) - 1 && gles_panel_bases[i] != ram[p]) i++;
        memmove(gles_panel_bases + 1, gles_panel_bases, i * sizeof(*gles_panel_bases));
        gles_panel_bases[0] = ram[p];

        s = gles_scanout_find(ram[p], &r);
        if (!s) continue;
        if (gles_surface_changed(s)) {          /* the guest's CPU drew there: its memory is the picture again */
            if (s->dirty) {
                gles_refuse("scanout:cpu-write");
                gles_scanout_write(r, s, READ_MEMORY);
            }
            s->kept = false;
            continue;
        }
        if (s->width != planes[p].w || s->height != planes[p].h || s->stride != planes[p].stride) {
            if (s->dirty) gles_scanout_write(r, s, READ_MEMORY);
            continue;
        }
        out[p] = (Es1Plane){ r->group->root->context, r->texture, s->window };
        serial[p] = r->serial;
        any = true;
    }
    if (!any) return false;
    for (int p = 0; p < 2; p++) {
        if (!planes[p].pa) continue;
        if (!out[p].context) {
            if (!gles_memory_plane(&gles_memory_planes[p], &planes[p], ram[p])) return false;
            out[p].name = gles_memory_planes[p].picture;
            serial[p] = gles_memory_planes[p].serial;
        }
        out[p].x = planes[p].x; out[p].y = planes[p].y; out[p].w = planes[p].w; out[p].h = planes[p].h;
        out[p].rotation = planes[p].rotation;
    }
    if (changed || memcmp(serial, shown_serial, sizeof(serial)) || memcmp(planes, shown, sizeof(shown))) {
        es1_present(out, lut);
        memcpy(shown_serial, serial, sizeof(serial));
        memcpy(shown, planes, sizeof(shown));
    }
    return true;
}

/* Before a kept surface's texture goes, in the context that has it. */
static void gles_scanout_release(CPUState *cpu, GLuint texture)
{
    GLESSurface *s = gh.surfaces ? g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(texture)) : NULL;

    if (s && s->kept && s->dirty) gles_surface_writeback(cpu, texture, s);
}
#endif

/* Write every rendered-into surface back to the guest (base == 0), or the ones at
 * `base` before that memory is read again. -1 with a page fault pending: the call
 * is reissued and the rest stays dirty. */
static int gles_surface_flush(CPUState *cpu, uint32_t base)
{
    GHashTableIter it;
    gpointer key, value;

    if (!gh.surfaces) return 0;
    g_hash_table_iter_init(&it, gh.surfaces);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        GLESSurface *s = value;
#ifdef GLES_HOST_WEBGL
        if (s->dirty && !base && gles_scanout_keep(GPOINTER_TO_UINT(key), s)) continue;
#endif
        if (s->dirty && (!base || s->base == base) &&
            gles_surface_writeback(cpu, GPOINTER_TO_UINT(key), s)) return -1;
    }
    return 0;
}

/* IOSurface storage is shared with guest DMA. A texture may be imported before
 * the scaler fills it; refresh sampled aliases at draw time. Never replace the
 * current render target with its older guest-memory copy. */
static bool gles_refresh_surfaces_1(CPUState *cpu)
{
    if (!gh.surfaces || !g_hash_table_size(gh.surfaces)) return true;
    GLint active, units = 0, kind = 0, attachment = 0;
    GLenum targets[] = { GL_TEXTURE_2D,
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        GL_TEXTURE_RECTANGLE_ARB,
#endif
    };
    GLenum bindings[] = { GL_TEXTURE_BINDING_2D,
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        GL_TEXTURE_BINDING_RECTANGLE_ARB,
#endif
    };
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(gles_fixed_host() ? GL_MAX_TEXTURE_UNITS : GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
        GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &kind);
    if (kind == GL_TEXTURE) glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
        GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &attachment);
    bool ok = true;
    for (unsigned unit = 0; unit < GLES_MAX_TEXUNITS && unit < units && ok; unit++) {
        glActiveTexture(GL_TEXTURE0 + unit);
        for (unsigned t = 0; t < ARRAY_SIZE(targets); t++) {
            GLint name = 0;
            /* ES1 samples only enabled targets; an ES 2.0 program samples
             * whatever is bound (no glEnable), so every bound surface counts.
             * Checking the enable under ES 2.0 left CoreAnimation's in-place
             * IOSurface updates (the slide-to-unlock shimmer) un-refreshed. */
            if (!gh.program && !glIsEnabled(targets[t])) continue;
            glGetIntegerv(bindings[t], &name);
            if (!name || name == attachment) continue;
            GLESSurface *surface = g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(name));
            if (!surface || surface->dirty || surface->detached) continue;
            if (surface->npages) {      /* re-read only memory written since its upload */
#ifdef GLES_HOST_WEBGL
                gles_scanout_sampled(surface->pages[0], name);
#endif
                if (!gles_surface_changed(surface)) continue;
                if (!gles_surface_mapped(cpu, surface)) {
                    /* The memory is no longer the surface's: the texture keeps its pixels. */
                    g_hash_table_remove(gh.surfaces, GUINT_TO_POINTER(name));
                    continue;
                }
                if (gles_surface_reload(surface)) { ok = false; break; }
                continue;
            }
            uint32_t a[] = { targets[t] | (surface->window ? GLES_SURFACE_WINDOW_ORDER : 0), surface->base, surface->stride,
                surface->width, surface->height, surface->format, surface->uv, surface->uvstride };
            if (gles_bind_surface(cpu, a, 0)) { ok = false; break; }
        }
    }
    glActiveTexture(active);
    return ok;
}

/* ------------------------------------------------------------ ES 2.0 -------
 *
 * The iPad's GLI shim (contrib/ipad1-gles) forwards ES 2.0 calls under the
 * same wire numbers: 3.2 dispatch slots, which equal the 3.1.3 ones below 761
 * (the ES tail is sent as slot - 3, hence 819..821 below). The host context is
 * legacy desktop GL 2.1, so most of this is a passthrough. The exceptions:
 * strings and arrays live in guest memory; vertex attribute arrays are fetched
 * at draw time exactly like the ES1 client arrays (buffer objects are emulated
 * host-side, so a real GL buffer is never bound); and ES GLSL 1.00 is fed to
 * GLSL 1.20 with its precision qualifiers removed.
 */

#define GLES_MAX_STRING (256 * 1024)

/* A NUL-terminated guest string, or `len` bytes of one when len >= 0. */
static char *gles_es2_string(CPUState *cpu, uint32_t ptr, int32_t len)
{
    GString *s = g_string_new(NULL);
    uint8_t c;

    while (ptr && s->len < GLES_MAX_STRING && (len < 0 || s->len < (size_t)len)) {
        if (gles_guest_rw(cpu, ptr + s->len, &c, 1, 0) != 0 ||
            (len < 0 && !c)) {
            break;
        }
        g_string_append_c(s, c);
    }
    return g_string_free(s, false);
}

#include "gles-framebuffer-fetch.h"
static GLuint gles_glsl_host(uint32_t guest);
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
#include "gles-clip-distance.h"

/* Bind attribute locations preserved by gles_es2_glsl() / gles_angle_rect_glsl()
 * from GLSL ES EXT_separate_shader_objects layout(location = N) qualifiers, which
 * desktop GLSL 1.20 and ANGLE Metal reject. Per the extension spec, layout(location)
 * overrides any prior glBindAttribLocation(). */
static void gles_bind_layout_locations(GLuint program)
{
    GLuint shaders[16];
    GLsizei count = 0;
    glGetAttachedShaders(program, ARRAY_SIZE(shaders), &count, shaders);
    for (GLsizei i = 0; i < count; i++) {
        GLint type = 0;
        glGetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
        if (type != GL_VERTEX_SHADER) {
            continue;
        }
        g_autofree char *source = gles_clip_source(shaders[i]);
        if (!source || !strstr(source, "/*qemu_loc=")) {
            continue;
        }
        GRegex *re = g_regex_new(
            "(?:/\\*qemu_loc=([0-9]+)\\*/[ \\t\\r\\n]*attribute"
            "|attribute[ \\t\\r\\n]+/\\*qemu_loc=([0-9]+)\\*/)"
            "[ \\t\\r\\n]+(?:(?:lowp|mediump|highp)[ \\t\\r\\n]+)?"
            "[A-Za-z_][A-Za-z0-9_]*[ \\t\\r\\n]+([A-Za-z_][A-Za-z0-9_]*)",
            0, 0, NULL);
        GMatchInfo *mi = NULL;
        for (g_regex_match(re, source, 0, &mi);
             g_match_info_matches(mi);
             g_match_info_next(mi, NULL)) {
            g_autofree char *loc_s = g_match_info_fetch(mi, 1);
            if (!loc_s || !loc_s[0]) {
                g_free(loc_s);
                loc_s = g_match_info_fetch(mi, 2);
            }
            g_autofree char *name = g_match_info_fetch(mi, 3);
            if (loc_s && loc_s[0] && name && name[0]) {
                unsigned long loc = strtoul(loc_s, NULL, 10);
                if (loc < GLES_MAX_ATTRIBS) {
                    glBindAttribLocation(program, (GLuint)loc, name);
                }
            }
        }
        g_match_info_free(mi);
        g_regex_unref(re);
    }
}
#endif
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)

/* Capture only a private built-in position output, without adding guest
 * attributes/uniforms. An unsupported capture link falls back to normal link. */
static void gles_link_program(GLuint program)
{
    gles_bind_layout_locations(program);
    bool capture = false;
    if (gles_fetch_capture_supported()) {
        GLuint shaders[16];
        GLsizei count = 0;
        glGetAttachedShaders(program, ARRAY_SIZE(shaders), &count, shaders);
        for (unsigned i = 0; i < count; i++) {
            GLint type = 0;
            glGetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
            if (type == GL_FRAGMENT_SHADER) {
                g_autofree char *source = gles_clip_source(shaders[i]);
                capture |= source && strstr(source, "qemu_fetch_sampler");
            }
        }
        const char *position = "gl_Position";
        glTransformFeedbackVaryingsEXT(program, capture ? 1 : 0, &position,
                                       GL_INTERLEAVED_ATTRIBS_EXT);
    }
    gles_clip_link(program);
    if (capture) {
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            glTransformFeedbackVaryingsEXT(program, 0, NULL, GL_INTERLEAVED_ATTRIBS_EXT);
            gles_clip_link(program);
        }
    }
}
#endif

/* ES GLSL 1.00 -> desktop GLSL 1.20: drop #version and precision statements,
 * and define the precision qualifiers away.
 *
 * An ES shader sees GL_ES defined as 1 (GLSL ES 1.00, 3.4). Desktop GLSL has no
 * such macro, refuses `#define GL_ES` (GL_ is reserved) and fails `#if GL_ES`
 * on the undefined name, so GL_ES is spelled ES_GL_ES, which is defined. The
 * Glitch engine's shaders (N.O.V.A. 3) open with `#if GL_ES && ...`; without
 * this they failed to compile and the game's menu buttons never drew. */
static char *gles_es2_glsl(const char *src)
{
    /* The extension permits redeclaring the built-in for precision. Some
     * shader generators emit that declaration even without any clip output.
     * Remove only a declaration that is otherwise unused; real clipping must
     * retain its semantics rather than silently compiling as unclipped. */
    GRegex *clip_decl = g_regex_new("(?m)^[ \\t]*(?:varying[ \\t]+)?(?:(?:lowp|mediump|highp)[ \\t]+)?float[ \\t]+gl_ClipDistance[ \\t]*\\[[^\\]]+\\][ \\t]*;[ \\t]*$", 0, 0, NULL);
    g_autofree char *without_clip = g_regex_replace_literal(clip_decl, src, -1, 0, "", 0, NULL);
    g_regex_unref(clip_decl);
    if (!strstr(without_clip, "gl_ClipDistance")) src = without_clip;
    GString *out = g_string_new("#version 120\n"
                                "#define lowp\n#define mediump\n#define highp\n#define ES_GL_ES 1\n");
    GString *es = g_string_new(NULL);
    const char *p, *q;

    for (p = src; (q = strstr(p, "GL_ES")); p = q + 5) {
        bool word = (q == src || !(g_ascii_isalnum(q[-1]) || q[-1] == '_')) &&
                    !(g_ascii_isalnum(q[5]) || q[5] == '_');
        g_string_append_len(es, p, q - p);
        g_string_append(es, word ? "ES_GL_ES" : "GL_ES");
    }
    g_string_append(es, p);
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
    /* ES EXT and desktop ARB use the same LOD/gradient semantics, with
     * different built-in spellings. Preserve the directive's behavior. */
    g_string_replace(es, "GL_EXT_shader_texture_lod", "GL_ARB_shader_texture_lod", 0);
    g_string_append(out, "#define texture2DLodEXT texture2DLod\n"
        "#define texture2DProjLodEXT texture2DProjLod\n"
        "#define textureCubeLodEXT textureCubeLod\n"
        "#define texture2DGradEXT texture2DGradARB\n"
        "#define texture2DProjGradEXT texture2DProjGradARB\n"
        "#define textureCubeGradEXT textureCubeGradARB\n");
#endif
    p = es->str;

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p + 1) : strlen(p);
        const char *t = p;

        while (t < p + n && (*t == ' ' || *t == '\t')) {
            t++;
        }
        if (!strncmp(t, "#version", 8) ||
            (!strncmp(t, "#extension", 10) &&       /* dFdx/dFdy/fwidth are core in GLSL 1.20, which knows no OES name */
             (g_strstr_len(t, p + n - t, "GL_OES_standard_derivatives") ||
              g_strstr_len(t, p + n - t, "GL_EXT_separate_shader_objects") ||
              (g_strstr_len(t, p + n - t, "GL_APPLE_clip_distance") &&
               !strstr(src, "gl_ClipDistance"))))) {
            g_string_append_c(out, '\n');           /* keep line numbers */
        } else if (!strncmp(t, "precision", 9) && (t[9] == ' ' || t[9] == '\t')) {
            const char *semi = memchr(t, ';', p + n - t);
            if (semi) {
                g_string_append_len(out, semi + 1, p + n - semi - 1);
            } else {
                g_string_append_c(out, '\n');
            }
        } else {
            g_string_append_len(out, p, n);
        }
        p += n;
    }
    g_string_free(es, true);
    if (strstr(out->str, "layout")) {
        /* EXT_separate_shader_objects allows layout(location = N) on vertex
         * attributes in ES 2.0, which desktop GLSL 1.20 rejects. Preserve the
         * location in a comment so gles_bind_layout_locations() binds it
         * before linking. */
        GRegex *layout_loc = g_regex_new(
            "\\blayout[ \\t]*\\([ \\t]*location[ \\t]*=[ \\t]*([0-9]+)[ \\t]*\\)[ \\t]*",
            0, 0, NULL);
        g_autofree char *rewritten = g_regex_replace(
            layout_loc, out->str, out->len, 0, "/*qemu_loc=\\1*/ ", 0, NULL);
        g_regex_unref(layout_loc);
        if (rewritten) {
            g_string_assign(out, rewritten);
        }
    }
    if (!strstr(src, "gl_ClipDistance") && strstr(src, "GL_APPLE_clip_distance")) {
        g_string_replace(out, "GL_APPLE_clip_distance", "QEMU_APPLE_clip_distance", 0);
        g_string_insert(out, strlen("#version 120\n"), "#define QEMU_APPLE_clip_distance 1\n");
    }
    return g_string_free(out, false);
}

/* APPLE_shader_framebuffer_fetch, which 6.x's WebKit tiles use whatever GL_EXTENSIONS says (its text drew as solid
 * boxes, with the program in use before): neither host GLSL has gl_LastFragData, so it reads a copy of the framebuffer
 * (gles_es2_fetch_refresh), which is what it holds when the draw starts.
 * shortcut: the declarations stand where the #extension stood, so an #extension after it fails the compile; none
 * seen, move them below the last one if one comes. */
static char *gles_es2_fetch_glsl(const char *src)
{
    static const char ext[] = "#extension GL_APPLE_shader_framebuffer_fetch";
    GString *out = g_string_new(src);
    const char *at = strstr(out->str, ext);

    if (at) {
        size_t start = at - out->str;
        const char *eol = strchr(at, '\n');

        g_string_erase(out, start, eol ? eol - at : -1);
        size_t declarations = gles_extension_prefix_end(out->str);
        g_string_insert(out, declarations, "\nuniform sampler2D gles_fetch; uniform highp vec2 gles_fetch_size;\n");
        g_string_replace(out, "gl_LastFragData[0]", "texture2D(gles_fetch, gl_FragCoord.xy / gles_fetch_size)", 0);
    }
    return g_string_free(out, false);
}

/* Whether the program now in use reads its own target, and where its copy goes. */
static void gles_es2_fetch_use(GLuint program)
{
    gh.fetch_sampler = program ? glGetUniformLocation(program, "gles_fetch") : -1;
    gh.fetch_size = program ? glGetUniformLocation(program, "gles_fetch_size") : -1;
}

/* The framebuffer as far as the viewport reaches, for the draw about to run, on a unit past the guest's 8. */
static void gles_es2_fetch_refresh(GLint sampler, GLint size, GLuint *tex, GLint *tex_size)
{
    enum { unit = 15 };
    GLint view[4], active;

    glGetIntegerv(GL_VIEWPORT, view);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0 + unit);
    if (!*tex) {
        glGenTextures(1, tex);
    }
    glBindTexture(GL_TEXTURE_2D, *tex);
    GLint w = view[0] + view[2], h = view[1] + view[3];
    if (tex_size[0] == w && tex_size[1] == h) {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
    } else {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, w, h, 0);
        tex_size[0] = w;
        tex_size[1] = h;
    }
    glActiveTexture(active);
    glUniform1i(sampler, unit);
    glUniform2f(size, w, h);
}

/* In ES 2.0 a vertex shader's gl_PointSize sizes a point and gl_PointCoord is defined for it; a legacy desktop context
 * does neither until VERTEX_PROGRAM_POINT_SIZE and POINT_SPRITE are on (it drew every point one pixel wide). An ES 2.0
 * context has no way to switch either off, so they go on with the program. (An ES host has neither switch.) */
static void gles_es2_use_program(GLuint program)
{
#ifdef GL_VERTEX_PROGRAM_POINT_SIZE
    glEnable(GL_VERTEX_PROGRAM_POINT_SIZE);
    glEnable(GL_POINT_SPRITE);
#endif
    glUseProgram(program);
}

static bool gles_es2_write(CPUState *cpu, uint32_t ptr, const void *data, size_t n)
{
    return ptr && gles_guest_rw(cpu, ptr, (uint8_t *)data, n, 1) == 0;
}

/* Guest array of `n` 32-bit values; NULL if unreadable or absurd. */
static void *gles_es2_fetch(CPUState *cpu, uint32_t ptr, uint64_t n)
{
    void *buf;

    if (!ptr || !n || n > 65536) {
        return NULL;
    }
    buf = g_malloc(n * 4);
    if (gles_guest_rw(cpu, ptr, buf, n * 4, 0) != 0) {
        g_free(buf);
        return NULL;
    }
    return buf;
}

/* Point generic attribute `i` at a host copy of elements [first, first+count). */
static bool gles_es2_bind_attr(CPUState *cpu, unsigned i, uint32_t first,
                               uint32_t count)
{
    GLESArray *a = &gh.attr[i];
    uint32_t esz = gles_type_size(a->type) * a->size, stride, c, k;
    uint64_t need, off;
    const uint8_t *base;
    GLenum type = a->type;

    if (!a->enabled || !count || (esz && gles_array_null(a, first, a->stride ? a->stride : esz))) {
        return false;
    }
    if (!esz) {
        gles_refuse("attrib:type:0x%x:%u", a->type, a->size);
        gles_debug_mark();
        return false;
    }
    stride = a->stride ? a->stride : esz;
    if (a->vbo) {
        if (!gles_array_range(a->ptr, stride, esz, first, count, a->vbo->size, &off, &need)) {
            gles_refuse("vbo-overrun:attrib%u", i);
            gles_debug_mark();
            return false;
        }
        base = a->vbo->data + off;
    } else {
        if (!gles_array_range(a->ptr, stride, esz, first, count, UINT64_C(1) << 32, &off, &need) ||
            !gles_scratch(&a->buf, &a->buf_size, need, "attrib")) {
            gles_debug_mark();
            return false;
        }
        if (gles_guest_rw(cpu, off, a->buf, need, 0)) {
            if (!gles_guest_fault_pending()) gles_refuse("guest-read:attrib");
            return false;
        }
        base = a->buf;
    }
    if (type == GLES_FIXED) {                   /* no desktop equivalent */
        if (!gles_scratch(&a->fbuf, &a->fbuf_size, (size_t)count * a->size * sizeof(float), "attrib")) {
            return false;
        }
        for (c = 0; c < count; c++) {
            for (k = 0; k < a->size; k++) {
                a->fbuf[c * a->size + k] =
                    gles_x(ldl_le_p(base + (size_t)stride * c + k * 4));
            }
        }
        base = (const uint8_t *)a->fbuf;
        type = GL_FLOAT;
        stride = 0;
    }
    /* The pointer first, and the array on only once the host has taken it: an
     * enabled array the host refused keeps its previous pointer, which may be
     * scratch this very call reallocated. */
    if (gles_strict) {
        while (glGetError() != GL_NO_ERROR) {
        }
    }
    glVertexAttribPointer(i, a->size, type, gh.attr_normalized[i], stride, base);
    if (gles_strict && glGetError() != GL_NO_ERROR) {
        gles_refuse("pointer-host:attrib:%u:0x%x", a->size, type);
        gles_debug_mark();
        return false;
    }
    glEnableVertexAttribArray(i);
    return true;
}

/*
 * The vertices a glDrawElements index list needs, as `first` and `nverts`, and
 * the index list to draw with. Indices are absolute, so only the vertices
 * between the smallest and the largest one have to come across; fetching a
 * fixed amount would either truncate the mesh or read guest memory the app
 * never allocated. Games keep a whole level in one array and draw small pieces
 * of it (Asphalt 5: ~70 vertices per draw out of ~15000), so the indices are
 * rebased to the smallest and the arrays are fetched from there, the way
 * glDrawArrays' `first` works. The copy is gh.ibuf -- in place when the indices
 * are already there, never into a guest buffer object the guest may draw from
 * again.
 */
static const uint8_t *gles_rebase_indices(const uint8_t *idx, uint32_t count,
                                          uint32_t isz, uint32_t *first,
                                          uint32_t *nverts)
{
    uint32_t i, lo = UINT32_MAX, hi = 0;
    size_t need = (size_t)count * isz;

    for (i = 0; i < count; i++) {
        /* An index list inside a VBO starts at an arbitrary offset, so the
         * 16-bit read cannot assume alignment the way a cast would. */
        uint32_t v = (isz == 1) ? idx[i] : lduw_le_p(idx + i * 2);
        lo = MIN(lo, v);
        hi = MAX(hi, v);
    }
    if (!count) {
        lo = 0;
    }
    *first = lo;
    *nverts = hi - lo + 1;
    if (!lo) {
        return idx;
    }
    if (idx != gh.ibuf && !gles_scratch(&gh.ibuf, &gh.ibuf_size, need, "index")) {
        return NULL;
    }
    for (i = 0; i < count; i++) {
        if (isz == 1) {
            gh.ibuf[i] = idx[i] - lo;
        } else {
            stw_he_p(gh.ibuf + i * 2, lduw_le_p(idx + i * 2) - lo);
        }
    }
    return gh.ibuf;
}

/* A bounded, opt-in capture for compositing/filter failures. Query only on
 * the renderer's own current context; leave active texture and pixel-pack
 * state unchanged. Off by default, enabled with -trace/trace-event. */
static void gles_draw_diagnostic(void)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    static GHashTable *programs;
    if (!trace_event_get_state_backends(TRACE_GLES_DRAW_LOG)) {
        gh.diagnostic_draw_count = 0;
        g_clear_pointer(&programs, g_hash_table_destroy);
        return;
    }
    if (gh.diagnostic_draw_count >= 32) {
        return;
    }
    unsigned captured = ++gh.diagnostic_draw_count;
    GLint program = 0, vp[4], scissor[4], factors[4], equation[2];
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetIntegerv(GL_SCISSOR_BOX, scissor);
    glGetIntegerv(GL_BLEND_SRC_RGB, factors);
    glGetIntegerv(GL_BLEND_DST_RGB, factors + 1);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, factors + 2);
    glGetIntegerv(GL_BLEND_DST_ALPHA, factors + 3);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, equation);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, equation + 1);
    TRACE_PRINTF(trace_gles_draw_log,
        "[gles-draw] %u ctx=%08x api=%u program=%u vp=%d,%d,%d,%d "
        "scissor=%u:%d,%d,%d,%d blend=%u:%x,%x,%x,%x eq=%x,%x\n",
        captured, gles_cur_ctx, gh.api_version, program,
        vp[0], vp[1], vp[2], vp[3], glIsEnabled(GL_SCISSOR_TEST),
        scissor[0], scissor[1], scissor[2], scissor[3],
        glIsEnabled(GL_BLEND), factors[0], factors[1], factors[2], factors[3],
        equation[0], equation[1]);
    GLint fb = 0, attachment = 0, kind = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &fb);
    glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
        GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &kind);
    if (kind == GL_TEXTURE || kind == GL_RENDERBUFFER_EXT) {
        glGetFramebufferAttachmentParameterivEXT(GL_FRAMEBUFFER_EXT,
            GL_COLOR_ATTACHMENT0_EXT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &attachment);
    }
    TRACE_PRINTF(trace_gles_draw_log, "[gles-draw] framebuffer%u attachment=%x:%u\n",
                 fb, kind, attachment);
#if !defined(GLES_HOST_ANGLE) && !defined(GLES_HOST_EAGL)
    if (kind == GL_TEXTURE) {
        GLint previous, width = 0, height = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glBindTexture(GL_TEXTURE_2D, attachment);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
        glBindTexture(GL_TEXTURE_2D, previous);
        TRACE_PRINTF(trace_gles_draw_log, "[gles-draw] attachment extent=%dx%d alpha-test=%u samples=%u coverage=%u\n",
            width, height, glIsEnabled(GL_ALPHA_TEST), glIsEnabled(GL_MULTISAMPLE), glIsEnabled(GL_SAMPLE_COVERAGE));
    }
#endif
    GLboolean color_mask[4];GLint cull=0,front=0,read_buffer=0,draw_buffer=0;
    glGetBooleanv(GL_COLOR_WRITEMASK,color_mask);glGetIntegerv(GL_CULL_FACE_MODE,&cull);
    glGetIntegerv(GL_FRONT_FACE,&front);glGetIntegerv(GL_READ_BUFFER,&read_buffer);
    glGetIntegerv(0x8825 /* GL_DRAW_BUFFER0 */, &draw_buffer);
    TRACE_PRINTF(trace_gles_draw_log,"[gles-draw] mask=%u,%u,%u,%u cull=%u:%x:%x depth=%u stencil=%u buffers=%x:%x status=%x\n",
        color_mask[0],color_mask[1],color_mask[2],color_mask[3],glIsEnabled(GL_CULL_FACE),cull,front,
        glIsEnabled(GL_DEPTH_TEST),glIsEnabled(GL_STENCIL_TEST),read_buffer,draw_buffer,glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT));
    GLint active;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    for (unsigned unit = 0; unit < 4; unit++) {
        GLint tex = 0, width = 0, height = 0, format = 0;
        glActiveTexture(GL_TEXTURE0 + unit);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
#ifndef GLES_HOST_ANGLE
        if (tex) {
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
            GLint min=0,mag=0,wrap_s=0,wrap_t=0;
            glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,&min);glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,&mag);
            glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,&wrap_s);glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,&wrap_t);
            TRACE_PRINTF(trace_gles_draw_log,"[gles-draw] texture unit%u filter=%x:%x wrap=%x:%x\n",unit,min,mag,wrap_s,wrap_t);
        }
#endif
        TRACE_PRINTF(trace_gles_draw_log,
                     "[gles-draw] texture unit%u name%u %dx%d fmt%x\n",
                     unit, tex, width, height, format);
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
        if (tex && width > 0 && height > 0 &&
            (uint64_t)width * height <= 2 * 1024 * 1024) {
            GLint pack, row;
            glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
            glGetIntegerv(GL_PACK_ROW_LENGTH, &row);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            g_autofree uint8_t *pixels = g_malloc0((size_t)width * height * 4);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            uint8_t *mid = pixels + ((size_t)(height / 2) * width + width / 2) * 4;
            TRACE_PRINTF(trace_gles_draw_log,
                         "[gles-draw] texture unit%u center=%u,%u,%u,%u\n",
                         unit, mid[0], mid[1], mid[2], mid[3]);
            if ((uint64_t)width * height <= 64) {
                GString *values = g_string_new(NULL);
                for (unsigned pixel = 0; pixel < width * height; pixel++) {
                    g_string_append_printf(values, " %02x%02x%02x%02x", pixels[pixel*4],
                        pixels[pixel*4+1], pixels[pixel*4+2], pixels[pixel*4+3]);
                }
                TRACE_PRINTF(trace_gles_draw_log, "[gles-draw] texture unit%u small RGBA:%s\n", unit, values->str);
                g_string_free(values, true);
            }
            glPixelStorei(GL_PACK_ALIGNMENT, pack);
            glPixelStorei(GL_PACK_ROW_LENGTH, row);
        }
#endif
    }
    glActiveTexture(active);
    if (!program) {
#ifndef GLES_HOST_ANGLE
        GLfloat color[4];
        glGetFloatv(GL_CURRENT_COLOR, color);
        TRACE_PRINTF(trace_gles_draw_log,
                     "[gles-draw] color %.6f %.6f %.6f %.6f\n",
                     color[0], color[1], color[2], color[3]);
#endif
        return;
    }
    GLint attributes = 0;
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &attributes);
    for (unsigned i = 0; i < MIN(attributes, 16); i++) {
        GLchar name[160];
        GLsizei length;
        GLint size;
        GLenum type;
        glGetActiveAttrib(program, i, sizeof(name), &length, &size, &type, name);
        GLint index = glGetAttribLocation(program, name), enabled = 0;
        if (index < 0) {
            continue;
        }
        GLfloat value[4] = { 0, 0, 0, 1 };
        glGetVertexAttribiv(index, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
        if (enabled) {
            GLint components = 0, data_type = 0, normalized = 0;
            void *data = NULL;
            glGetVertexAttribiv(index, GL_VERTEX_ATTRIB_ARRAY_SIZE, &components);
            glGetVertexAttribiv(index, GL_VERTEX_ATTRIB_ARRAY_TYPE, &data_type);
            glGetVertexAttribiv(index, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &normalized);
            glGetVertexAttribPointerv(index, GL_VERTEX_ATTRIB_ARRAY_POINTER, &data);
            for (unsigned c = 0; data && c < MIN(components, 4); c++) {
                if (data_type == GL_FLOAT) {
                    memcpy(value + c, (uint8_t *)data + c * 4, 4);
                } else if (data_type == GL_UNSIGNED_BYTE) {
                    value[c] = ((uint8_t *)data)[c] / (normalized ? 255.f : 1.f);
                }
            }
        } else {
            glGetVertexAttribfv(index, GL_CURRENT_VERTEX_ATTRIB, value);
        }
        TRACE_PRINTF(trace_gles_draw_log,
                     "[gles-draw] attrib %s enabled%d first=%.6f,%.6f,%.6f,%.6f\n",
                     name, enabled, value[0], value[1], value[2], value[3]);
    }
    if (!programs) {
        programs = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    }
    uint64_t key = ((uint64_t)gles_cur_ctx << 32) | (uint32_t)program;
    if (!g_hash_table_contains(programs, &key)) {
        uint64_t *saved = g_new(uint64_t, 1);
        *saved = key;
        g_hash_table_add(programs, saved);
        GLuint shaders[4];
        GLsizei count = 0;
        glGetAttachedShaders(program, ARRAY_SIZE(shaders), &count, shaders);
        for (unsigned i = 0; i < count; i++) {
            GLchar text[8192] = { 0 };
            GLsizei length = 0;
            glGetShaderSource(shaders[i], sizeof(text), &length, text);
            TRACE_PRINTF(trace_gles_draw_log,
                         "[gles-draw] shader ctx%08x program%u shader%u: %s\n",
                         gles_cur_ctx, program, shaders[i], text);
        }
    }
    GLint uniforms = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniforms);
    for (unsigned i = 0; i < MIN(uniforms, 32); i++) {
        GLchar name[160];
        GLsizei length;
        GLint size;
        GLenum type;
        GLfloat value[16] = { 0 };
        glGetActiveUniform(program, i, sizeof(name), &length, &size, &type, name);
        GLint location = glGetUniformLocation(program, name);
        if (location < 0) {
            continue;
        }
        glGetUniformfv(program, location, value);
        unsigned n = type == GL_FLOAT_MAT4 ? 16 : type == GL_FLOAT_MAT3 ? 9 :
                     type == GL_FLOAT_MAT2 || type == GL_FLOAT_VEC4 ? 4 :
                     type == GL_FLOAT_VEC3 ? 3 : type == GL_FLOAT_VEC2 ? 2 : 1;
        GString *line = g_string_new(NULL);
        for (unsigned c = 0; c < n; c++) {
            g_string_append_printf(line, " %.6f", value[c]);
        }
        TRACE_PRINTF(trace_gles_draw_log,
                     "[gles-draw] uniform %s type%x size%d:%s\n",
                     name, type, size, line->str);
        g_string_free(line, true);
    }
#endif
}

static void gles_es2_current_attrib(unsigned index, GLfloat value[4])
{
    static const GLfloat initial[4] = {0, 0, 0, 1};
    memcpy(value, gh.attr_value_set[index] ? gh.attr_value[index] : initial, 4 * sizeof(*value));
}

static void gles_es2_attrib_value(unsigned index, const GLfloat value[4])
{
    if (index >= GLES_MAX_ATTRIBS) { gles_reject(GL_INVALID_VALUE); return; }
    memcpy(gh.attr_value[index], value, sizeof(gh.attr_value[index]));
    gh.attr_value_set[index] = true;
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
    /* Compatibility GL treats VertexAttrib(0) as Vertex(), not as an ES2
     * constant setter. Supply that value through the draw adapter instead. */
    if (!index) { return; }
#endif
    glVertexAttrib4fv(index, value);
}

/* GL 2.1 ArrayElement emits a vertex only through generic array zero or the
 * conventional vertex array. ES2 permits both disabled. Repeat the guest's
 * constant zero value to emit the requested vertices without changing inputs
 * to shaders which use another position attribute. This is not VAO state. */
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
static bool gles_es2_emit_vertices(uint32_t count)
{
    uint64_t bytes = (uint64_t)count * 4 * sizeof(GLfloat);
    if (bytes > GLES_MAX_SCRATCH ||
        !gles_scratch(&gh.attr[0].fbuf, &gh.attr[0].fbuf_size, bytes, "attrib0")) {
        return false;
    }
    GLfloat value[4];
    gles_es2_current_attrib(0, value);
    for (unsigned i = 0; i < count; i++) {
        memcpy(gh.attr[0].fbuf + i * 4, value, sizeof(value));
    }
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, gh.attr[0].fbuf);
    glEnableVertexAttribArray(0);
    return true;
}
#endif

static int64_t gles_es2_draw(CPUState *cpu, bool elements, const uint32_t *a)
{
    uint32_t mode = a[0], count, nverts, first = 0, isz = 0, i, bound = 0;
    const uint8_t *idx = NULL;

    if (elements) {
        uint32_t itype = a[2], iptr = a[3];
        size_t need;

        count = a[1];
        isz = gles_type_size(itype);
        if (!count) {
            return 0;
        }
        if (itype != GL_UNSIGNED_BYTE && itype != GL_UNSIGNED_SHORT) {
            gles_refuse("index-type:0x%x", itype);
            gles_debug_mark();
            return 0;
        }
        need = (size_t)count * isz;
        if (gh.element_buffer) {
            if (!gles_range_ok(iptr, need, gh.element_buffer->size)) {
                gles_refuse("vbo-overrun:index");
                gles_debug_mark();
                return -1;
            }
            idx = gh.element_buffer->data + iptr;
        } else {
            if (!gles_scratch(&gh.ibuf, &gh.ibuf_size, need, "index")) {
                return -1;
            }
            if (!iptr || gles_guest_rw(cpu, iptr, gh.ibuf, need, 0)) {
                if (!gles_guest_fault_pending()) gles_refuse("guest-read:index");
                return -1;
            }
            idx = gh.ibuf;
        }
        idx = gles_rebase_indices(idx, count, isz, &first, &nverts);
        if (!idx) {
            return -1;
        }
    } else {
        first = a[1];
        count = nverts = a[2];
    }
    if (!count || !gles_refresh_surfaces(cpu)) {
        return count ? -1 : 0;
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    GLESFetchProgram *clip = gles_fetch_program(gles_glsl_host(gh.program));
    if (clip && clip->clip[0] >= 0 && gh.clip_enabled) {
        GLint samples = 0; glGetIntegerv(GL_SAMPLES, &samples);
        if (samples > 1) {
            gles_refuse("clip:multisample"); return gles_reject(GL_INVALID_OPERATION);
        }
    }
#endif
    for (i = 0; i < GLES_MAX_ATTRIBS; i++) {
        if (gles_es2_bind_attr(cpu, i, first, nverts)) {
            bound |= 1u << i;
        }
    }
    if (gh.fetch_sampler >= 0 && !gles_guest_fault_pending()) {
        gles_es2_fetch_refresh(gh.fetch_sampler, gh.fetch_size, &gh.fetch_tex, gh.fetch_tex_size);
    }
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
    if (!(bound & 1)) {
        if (!gles_es2_emit_vertices(nverts)) {
            for (i = 0; i < GLES_MAX_ATTRIBS; i++) {
                if (bound & (1u << i)) { glDisableVertexAttribArray(i); }
            }
            return -1;
        }
        bound |= 1;
    }
#endif
    bool diagnostic = trace_event_get_state_backends(TRACE_GLES_DRAW_LOG) &&
                      gh.diagnostic_draw_count < 32;
    gles_draw_diagnostic();
    if (diagnostic && gh.diagnostic_draw_count <= 2) {
        for (unsigned k = 0; k < GLES_MAX_ATTRIBS; k++) {
            if (!(bound & (1u << k)) || gh.attr[k].type != GL_FLOAT) { continue; }
            void *pointer = NULL;
            glGetVertexAttribPointerv(k, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
            unsigned components = gh.attr[k].size;
            unsigned stride = gh.attr[k].stride ? gh.attr[k].stride : components * 4;
            GString *line = g_string_new(NULL);
            for (unsigned vertex = 0; pointer && vertex < MIN(nverts, 4); vertex++) {
                g_string_append(line, " [");
                for (unsigned c = 0; c < components; c++) {
                    float f;
                    memcpy(&f, (uint8_t *)pointer + vertex * stride + c * 4, 4);
                    g_string_append_printf(line, " %g", f);
                }
                g_string_append(line, " ]");
            }
            TRACE_PRINTF(trace_gles_draw_log, "[gles-geometry] ctx=%08x attrib%u count%u stride%u:%s\n",
                         gles_cur_ctx, k, nverts, stride, line->str);
            g_string_free(line, true);
        }
        if (elements) {
            GString *line = g_string_new(NULL);
            for (unsigned j = 0; j < MIN(count, 12); j++) {
                g_string_append_printf(line, " %u", isz == 1 ? idx[j] : lduw_le_p(idx + j * 2));
            }
            TRACE_PRINTF(trace_gles_draw_log, "[gles-geometry] indices:%s\n", line->str);
            g_string_free(line, true);
        }
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (clip && clip->clip[0] >= 0) {
        GLfloat enabled[8];
        for (unsigned k=0;k<8;k++) enabled[k] = !!(gh.clip_enabled & (1u<<k));
        glUniform4fv(clip->clip[0],1,enabled);glUniform4fv(clip->clip[1],1,enabled+4);
    }
#endif
#ifdef GLES_HOST_ANGLE
    unsigned rect_swapped = 0;
    GLint rect_old[8] = { 0 };
    GLenum rect_active = GL_TEXTURE0 + (angle_current ? angle_current->active_unit : 0);
    if (clip && clip->rect_count && angle_current) {
        GLuint prog = gles_glsl_host(gh.program);
        for (unsigned k = 0; k < clip->rect_count; k++) {
            GLint unit = 0;
            glGetUniformiv(prog, clip->rect[k].sampler, &unit);
            if (unit < 0 || unit >= 8) continue;
            GLuint tex = angle_current->rect[unit];
            if (!tex) continue;
            unsigned size = GPOINTER_TO_UINT(g_hash_table_lookup(angle_current->rect_size, GUINT_TO_POINTER(tex)));
            GLfloat w = MAX(size >> 16, 1), h = MAX(size & 0xffff, 1);
            glUniform2f(clip->rect[k].inv, 1.0f / w, 1.0f / h);
            if (!(rect_swapped & (1u << unit))) {
                rect_swapped |= 1u << unit;
                glActiveTexture(GL_TEXTURE0 + unit);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &rect_old[unit]);
                glBindTexture(GL_TEXTURE_2D, tex);
            }
        }
        if (rect_swapped) glActiveTexture(rect_active);
    }
#endif
    if (gles_guest_fault_pending()) {
        /* an attribute page is being faulted in: the call is reissued */
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    else if (gles_fetch_program(gles_glsl_host(gh.program)) &&
             gles_fetch_program(gles_glsl_host(gh.program))->sampler >= 0) {
        if (!gles_fetch_draw(gles_fetch_program(gles_glsl_host(gh.program)), mode, count, idx, isz)) {
            gles_reject(GL_OUT_OF_MEMORY);
        }
    }
#endif
    else if (elements) {
        glDrawElements(mode, count, isz == 1 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT, idx);
    } else {
        glDrawArrays(mode, 0, count);            /* `first` applied by the fetch */
    }
#ifdef GLES_HOST_ANGLE
    if (rect_swapped) {
        for (unsigned u = 0; u < 8; u++) {
            if (!(rect_swapped & (1u << u))) continue;
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(GL_TEXTURE_2D, rect_old[u]);
        }
        glActiveTexture(rect_active);
    }
#endif
    if (diagnostic) {
        GLint viewport[4], pack;
        uint8_t pixel[4] = {0};
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(viewport[0] + viewport[2] / 2, viewport[1] + viewport[3] / 2,
                     1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        glPixelStorei(GL_PACK_ALIGNMENT, pack);
        TRACE_PRINTF(trace_gles_draw_log, "[gles-result] ctx=%08x program=%u rgba=%u,%u,%u,%u error=%x\n",
                     gles_cur_ctx, gh.program, pixel[0], pixel[1], pixel[2], pixel[3], glGetError());
    }
    gles_check_draw(elements ? "glDrawElements(ES2)" : "glDrawArrays(ES2)", mode, count);
    for (i = 0; i < GLES_MAX_ATTRIBS; i++) {
        if (bound & (1u << i)) {
            glDisableVertexAttribArray(i);
        }
    }
    gh.draws++;
    gles_note_primitive(mode);
    return 0;
}

/* glGetActiveUniform / glGetActiveAttrib: (prog, index, bufSize, *len, *size, *type, name) */
static int64_t gles_es2_get_active(CPUState *cpu, bool uniform, const uint32_t *a)
{
    GLsizei len = 0, bufsize = MIN(a[2], 1024);
    GLint size = 0;
    GLenum type = 0;
    char name[1024] = "";

    if (uniform) {
        GLESFetchProgram *fetch = gles_fetch_program(a[0]);
        if (fetch && a[1] >= fetch->uniforms->len) { return gles_reject(GL_INVALID_VALUE); }
        GLuint index = fetch ? g_array_index(fetch->uniforms, GLuint, a[1]) : a[1];
        glGetActiveUniform(a[0], index, bufsize, &len, &size, &type, name);
    } else {
        glGetActiveAttrib(a[0], a[1], bufsize, &len, &size, &type, name);
    }
    if (a[3]) gles_es2_write(cpu, a[3], &len, 4);
    if (a[4]) gles_es2_write(cpu, a[4], &size, 4);
    if (a[5]) gles_es2_write(cpu, a[5], &type, 4);
    if (a[6] && bufsize) gles_es2_write(cpu, a[6], name, MIN(len + 1, bufsize));
    return 0;
}

/* glGet{Shader,Program}InfoLog: (obj, bufSize, *len, log) */
static int64_t gles_es2_info_log(CPUState *cpu, bool program, const uint32_t *a)
{
    GLsizei len = 0, bufsize = MIN(a[1], 16384);
    g_autofree char *log = g_malloc0(bufsize + 1);

    if (program) {
        glGetProgramInfoLog(a[0], bufsize, &len, log);
    } else {
        glGetShaderInfoLog(a[0], bufsize, &len, log);
    }
    if (len) {
        fprintf(stderr, "[gles] %s info log: %s\n", program ? "program" : "shader", log);
    }
    if (a[2]) gles_es2_write(cpu, a[2], &len, 4);
    if (a[3] && bufsize) gles_es2_write(cpu, a[3], log, MIN(len + 1, bufsize));
    return 0;
}

/*
 * Shader and program names. Desktop GL picks these itself (glCreateShader /
 * glCreateProgram take no name), so a restored snapshot could not recreate
 * them under the numbers the guest holds. The guest therefore sees its own
 * ids, shared like the objects across the share group, mapped to host ids.
 */
static GHashTable **gles_glsl_table(uint32_t **next)
{
    if (gh.group) {
        *next = &gh.group->glsl_next;
        return &gh.group->glsl;
    }
    *next = &gh.glsl_next;
    return &gh.glsl;
}

static GLuint gles_glsl_host(uint32_t guest)
{
    uint32_t *next;
    GHashTable **t = gles_glsl_table(&next);
    return guest && *t ? GPOINTER_TO_UINT(g_hash_table_lookup(*t, GUINT_TO_POINTER(guest))) : 0;
}

static uint32_t gles_glsl_new(GLuint host)
{
    uint32_t *next;
    GHashTable **t = gles_glsl_table(&next);
    if (!host) {
        return 0;
    }
    if (!*t) {
        *t = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    g_hash_table_insert(*t, GUINT_TO_POINTER(++*next), GUINT_TO_POINTER(host));
    return *next;
}

static uint32_t gles_glsl_guest(GLuint host)
{
    uint32_t *next;
    GHashTable **t = gles_glsl_table(&next);
    GHashTableIter it;
    gpointer k, v;
    if (*t) {
        g_hash_table_iter_init(&it, *t);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            if (GPOINTER_TO_UINT(v) == host) return GPOINTER_TO_UINT(k);
        }
    }
    return 0;
}

/*
 * Uniform locations. The guest caches them, and a program relinked on
 * restore may number its uniforms differently, so a restore records, per
 * program, guest location -> host location wherever they differ. Empty (the
 * identity) for a program that was never restored.
 */
static GHashTable **gles_uloc_table(void)
{
    return gh.group ? &gh.group->uloc : &gh.uloc;
}

static GHashTable *gles_uloc_map(uint32_t program, bool create)
{
    GHashTable **t = gles_uloc_table();
    GHashTable *m = *t ? g_hash_table_lookup(*t, GUINT_TO_POINTER(program)) : NULL;
    if (!m && create && program) {
        if (!*t) *t = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                            (GDestroyNotify)g_hash_table_destroy);
        m = g_hash_table_new(g_direct_hash, g_direct_equal);
        g_hash_table_insert(*t, GUINT_TO_POINTER(program), m);
    }
    return m;
}

/* Keys and values are location + 1, so location 0 and -1 both fit. */
static GLint gles_uloc_host(uint32_t program, GLint loc)
{
    GHashTable *m = gles_uloc_map(program, false);
    gpointer v;
    if (!m || !g_hash_table_lookup_extended(m, GINT_TO_POINTER(loc + 1), NULL, &v)) return loc;
    return GPOINTER_TO_INT(v) - 1;
}

static GLint gles_uloc_guest(uint32_t program, GLint host)
{
    GHashTable *m = gles_uloc_map(program, false);
    GHashTableIter it;
    gpointer k, v;
    if (!m || host < 0) return host;
    g_hash_table_iter_init(&it, m);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        if (GPOINTER_TO_INT(v) - 1 == host) return GPOINTER_TO_INT(k) - 1;
    }
    return host;
}

static bool gles_es2_call(CPUState *cpu, uint32_t slot, uint32_t argc,
                          const uint32_t *ga, int64_t *r);

/* EXT_separate_shader_objects also permits direct updates of ordinary linked
 * programs. The legacy host has no glProgramUniform, so bind only around the
 * existing uniform dispatcher, including its guest-location and memory checks. */
static bool gles_program_uniform(CPUState *cpu, uint32_t slot, uint32_t argc,
                                 const uint32_t *a, int64_t *r)
{
    static const uint16_t ordinary[] = {
        606, 607, 608, 609, 602, 603, 604, 605,
        614, 615, 616, 617, 610, 611, 612, 613, 618, 619, 620
    };
    if (slot < 892 || slot > 910) { return false; }
    unsigned expected = slot < 900 ? 3 + (slot - 892) % 4 : slot < 908 ? 4 : 5;
    GLuint target = argc == expected ? gles_glsl_host(a[0]) : 0;
    GLint linked = 0;
    if (target && glIsProgram(target)) { glGetProgramiv(target, GL_LINK_STATUS, &linked); }
    if (!linked) {
        *r = gles_reject(GL_INVALID_OPERATION);
        return true;
    }
    GLint previous;
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
    uint32_t guest_previous = gh.program;
    glUseProgram(target);
    gh.program = a[0];
    gles_es2_call(cpu, ordinary[slot - 892], argc - 1, a + 1, r);
    gh.program = guest_previous;
    glUseProgram(previous);
    return true;
}

#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
#include "gles-queries.h"
#endif

/* EXT_debug_label (877-878) and EXT_debug_marker (879-881): iOS 10 frameworks
 * and Unity/GLKit apps call these unconditionally without checking
 * GL_EXTENSIONS. Treat them as no-ops (and return an empty label for
 * glGetObjectLabelEXT per the spec) rather than refusing them. */
static bool gles_debug_marker_call(CPUState *cpu, uint32_t slot, uint32_t argc,
                                   const uint32_t *a, int64_t *r)
{
    switch (slot) {
    case 877: /* glLabelObjectEXT(type, object, length, label) */
    case 879: /* glInsertEventMarkerEXT(length, marker) */
    case 880: /* glPushGroupMarkerEXT(length, marker) */
    case 881: /* glPopGroupMarkerEXT() */
        *r = 0;
        return true;
    case 878: { /* glGetObjectLabelEXT(type, object, bufSize, length, label) */
        if (argc < 5 || (int32_t)a[2] < 0) {
            *r = gles_reject(GL_INVALID_VALUE);
            return true;
        }
        GLsizei zero = 0;
        char nul = '\0';
        if (a[3]) {
            gles_es2_write(cpu, a[3], &zero, sizeof(zero));
        }
        if ((int32_t)a[2] > 0 && a[4]) {
            gles_es2_write(cpu, a[4], &nul, 1);
        }
        *r = 0;
        return true;
    }
    default:
        return false;
    }
}

/* EXT_discard_framebuffer (846) and ES 3.0 glInvalidateFramebuffer (928) /
 * glInvalidateSubFramebuffer (929) are pure optimization hints: leaving
 * attachment contents intact is a valid spec-compliant implementation. */
static bool gles_invalidate_fb_call(uint32_t slot, uint32_t argc,
                                    const uint32_t *a, int64_t *r)
{
    switch (slot) {
    case 846: /* glDiscardFramebufferEXT(target, numAttachments, attachments) */
    case 928: /* glInvalidateFramebuffer(target, numAttachments, attachments) */
    case 929: /* glInvalidateSubFramebuffer(target, numAttachments, attachments, x, y, w, h) */
        if (argc < 2) {
            *r = gles_reject(GL_INVALID_VALUE);
            return true;
        }
        if (a[0] != GL_FRAMEBUFFER_EXT && a[0] != 0x8CA8 && a[0] != 0x8CA9) {
            *r = gles_reject(GL_INVALID_ENUM);
            return true;
        }
        if ((int32_t)a[1] < 0) {
            *r = gles_reject(GL_INVALID_VALUE);
            return true;
        }
        if (slot == 929 && (argc < 7 || (int32_t)a[5] < 0 || (int32_t)a[6] < 0)) {
            *r = gles_reject(GL_INVALID_VALUE);
            return true;
        }
        *r = 0;
        return true;
    default:
        return false;
    }
}

static int64_t gles_renderbuffer_storage(uint32_t target, uint32_t internalformat,
                                         uint32_t w, uint32_t h)
{
    GHashTable *table = gles_charge_table(false);
    gpointer key = gles_charge_key(GLES_CHARGE_RENDERBUFFER, gh.bound_renderbuffer, 0, 0);
    uint64_t old, bytes;
    GLenum error;

    if (target != GL_RENDERBUFFER_EXT) {
        return gles_reject(GL_INVALID_ENUM);
    }
    if ((int32_t)w < 0 || (int32_t)h < 0) {
        return gles_reject(GL_INVALID_VALUE);
    }
    bytes = (uint64_t)w * h * 4;
    if (bytes > GLES_MAX_TEX_BYTES) {
        gles_refuse("cap:glRenderbufferStorage");
        return gles_reject(GL_INVALID_VALUE);
    }
    if (!gles_charge(table, key, bytes, &old)) {
        return gles_reject(GL_OUT_OF_MEMORY);
    }
    gles_texture_begin();
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, gles_rb_format(internalformat), w, h);
    error = glGetError();
    if (error) {
        gles_charge(table, key, old, NULL);
        return gles_reject(error);
    }
    /* Storage through GL means this is NOT the drawable; the drawable gets
     * its own from -renderbufferStorage:fromDrawable:, outside GL. */
    g_hash_table_add(gh.rb_sized, GUINT_TO_POINTER(gh.bound_renderbuffer));
    return 0;
}

/* APPLE_framebuffer_multisample (slot 756): apps frequently call
 * glRenderbufferStorageMultisampleAPPLE without checking GL_EXTENSIONS or
 * GL_MAX_SAMPLES_APPLE (which is 0). Fall back to 1x glRenderbufferStorage
 * so the renderbuffer gets valid storage and the FBO stays complete instead
 * of failing every subsequent glClear/draw with GL_INVALID_FRAMEBUFFER_OPERATION. */
static int64_t gles_renderbuffer_storage_multisample(uint32_t argc, const uint32_t *a)
{
    if (argc < 5 || (int32_t)a[1] < 0) {
        return gles_reject(GL_INVALID_VALUE);
    }
    return gles_renderbuffer_storage(a[0], a[2], a[3], a[4]);
}

#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
static bool gles_fbo_color_size(uint32_t guest_fbo, GLint *w, GLint *h)
{
    if (gles_is_drawable(guest_fbo)) {
        *w = gh.drawable_width;
        *h = gh.drawable_height;
        return *w > 0 && *h > 0;
    }
    GLint prev_read = 0, type = GL_NONE, name = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT, &prev_read);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, gles_host_fbo(guest_fbo));
    glGetFramebufferAttachmentParameterivEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                             GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &type);
    glGetFramebufferAttachmentParameterivEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                             GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &name);
    if (type == GL_RENDERBUFFER_EXT && name) {
        GLint prev_rb = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT, &prev_rb);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, name);
        glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_WIDTH_EXT, w);
        glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, GL_RENDERBUFFER_HEIGHT_EXT, h);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, prev_rb);
    } else if (type == GL_TEXTURE && name) {
        GLint level = 0;
        glGetFramebufferAttachmentParameterivEXT(GL_READ_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                                 GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_EXT, &level);
#ifdef GLES_HOST_ANGLE
        GLESAngleTexMeta *m = angle_current
            ? g_hash_table_lookup(angle_current->tex_meta, gles_level_key(name, level))
            : NULL;
        if (m) {
            *w = m->w;
            *h = m->h;
        }
#else
        GLint prev_tex = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
        glBindTexture(GL_TEXTURE_2D, name);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, h);
        glBindTexture(GL_TEXTURE_2D, prev_tex);
#endif
    }
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, prev_read);
    return *w > 0 && *h > 0;
}
#endif

/* APPLE_framebuffer_multisample (slot 847): resolve color from the bound
 * READ_FRAMEBUFFER_APPLE into DRAW_FRAMEBUFFER_APPLE. With 1x fallback storage
 * this is a direct color blit on desktop GL and ANGLE ES 3.0 (and a clean
 * no-op on EAGL or ES 1.1 where glBlitFramebuffer is absent). */
static int64_t gles_resolve_multisample(CPUState *cpu)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
#ifdef GLES_HOST_ANGLE
    if (gles_fixed_host()) {
        return 0;
    }
#endif
    GLuint read_fbo = gles_host_fbo(gh.bound_read_framebuffer);
    GLuint draw_fbo = gles_host_fbo(gh.bound_framebuffer);
    if (read_fbo == draw_fbo) {
        return 0;
    }
    GLint src_w = 0, src_h = 0, dst_w = 0, dst_h = 0;
    if (!gles_fbo_color_size(gh.bound_read_framebuffer, &src_w, &src_h) ||
        !gles_fbo_color_size(gh.bound_framebuffer, &dst_w, &dst_h)) {
        return 0;
    }
    GLint prev_read = 0, prev_draw = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_EXT, &prev_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_EXT, &prev_draw);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, read_fbo);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, draw_fbo);
    gles_texture_begin();
    glBlitFramebufferEXT(0, 0, src_w, src_h, 0, 0, dst_w, dst_h,
                         GL_COLOR_BUFFER_BIT, GL_NEAREST);
    GLenum err = glGetError();
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, prev_read);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, prev_draw);
    if (err) {
        return gles_reject(err);
    }
    if (gh.bound_framebuffer && !gles_is_drawable(gh.bound_framebuffer) &&
        gles_sync_surface(cpu)) {
        return -1;
    }
#else
    (void)cpu;
#endif
    return 0;
}

/* The ES 2.0 slots. False means "not an ES 2.0 slot", for the caller's
 * unhandled-slot warning. */
#ifdef GLES_HOST_ANGLE
/* Rewrite ES 2.0 shaders that sample GL_ARB_texture_rectangle (iOS 10 CoreAnimation)
 * into sampler2D + scaled coordinates (qemu_tex2DRect + qemu_rect_inv_<name>), and
 * preserve EXT_separate_shader_objects layout(location = N) qualifiers for
 * gles_bind_layout_locations(). */
static char *gles_angle_rect_glsl(const char *src)
{
    g_autofree char *work = g_strdup(src);
    if (strstr(work, "GL_EXT_separate_shader_objects")) {
        GRegex *sso = g_regex_new("(?m)^[ \\t]*#extension[ \\t]+GL_EXT_separate_shader_objects[^\\n]*", 0, 0, NULL);
        char *next = g_regex_replace_literal(sso, work, -1, 0, "", 0, NULL);
        g_regex_unref(sso);
        if (next) {
            g_free(work);
            work = next;
        }
    }
    if (strstr(work, "layout")) {
        GRegex *layout_loc = g_regex_new(
            "\\blayout[ \\t]*\\([ \\t]*location[ \\t]*=[ \\t]*([0-9]+)[ \\t]*\\)[ \\t]*",
            0, 0, NULL);
        char *next = g_regex_replace(layout_loc, work, -1, 0, "/*qemu_loc=\\1*/ ", 0, NULL);
        g_regex_unref(layout_loc);
        if (next) {
            g_free(work);
            work = next;
        }
    }
    if (!strstr(work, "sampler2DRect") && !strstr(work, "GL_ARB_texture_rectangle")) {
        return g_steal_pointer(&work);
    }
    GRegex *ext = g_regex_new("(?m)^[ \\t]*#extension[ \\t]+GL_ARB_texture_rectangle[^\\n]*\\n?", 0, 0, NULL);
    g_autofree char *s1 = g_regex_replace_literal(ext, work, -1, 0, "", 0, NULL);
    g_regex_unref(ext);

    GString *decls = g_string_new("lowp vec4 qemu_tex2DRect(sampler2D s, highp vec2 inv, highp vec2 uv) { return texture2D(s, uv * inv); }\n");
    GRegex *decl_re = g_regex_new("\\bsampler2DRect\\s+([A-Za-z_][A-Za-z0-9_]*)", 0, 0, NULL);
    GMatchInfo *mi = NULL;
    GString *body = g_string_new(s1);
    if (g_regex_match(decl_re, s1, 0, &mi)) {
        while (g_match_info_matches(mi)) {
            g_autofree char *name = g_match_info_fetch(mi, 1);
            g_string_append_printf(decls, "uniform highp vec2 qemu_rect_inv_%s;\n", name);
            g_autofree char *pat = g_strdup_printf("\\btexture2DRect\\s*\\(\\s*%s\\s*,", name);
            g_autofree char *rep = g_strdup_printf("qemu_tex2DRect(%s, qemu_rect_inv_%s,", name, name);
            GRegex *call_re = g_regex_new(pat, 0, 0, NULL);
            g_autofree char *next = g_regex_replace_literal(call_re, body->str, -1, 0, rep, 0, NULL);
            g_regex_unref(call_re);
            g_string_assign(body, next);
            g_match_info_next(mi, NULL);
        }
    }
    g_match_info_free(mi);
    g_regex_unref(decl_re);

    GRegex *type_re = g_regex_new("\\bsampler2DRect\\b", 0, 0, NULL);
    g_autofree char *s2 = g_regex_replace_literal(type_re, body->str, -1, 0, "sampler2D", 0, NULL);
    g_regex_unref(type_re);
    g_string_free(body, true);

    char *out = gles_clip_insert(s2, decls->str, "");
    g_string_free(decls, true);
    return out;
}
#endif

static bool gles_es2_call(CPUState *cpu, uint32_t slot, uint32_t argc,
                          const uint32_t *ga, int64_t *r)
{
    static const unsigned vec_n[] = { 1, 2, 3, 4 };
    g_autofree void *v = NULL;
    uint32_t i, a[10] = { 0 };

#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    if (slot >= 634 && slot <= 641) { *r = gles_query_call(cpu,slot,ga); return true; }
#endif
    if (slot >= 837 && slot <= 840) {
        *r = gles_vao_call(cpu, slot, ga);
        return true;
    }
    if (gles_program_uniform(cpu, slot, argc, ga, r)) {
        return true;
    }
    if (gles_debug_marker_call(cpu, slot, argc, ga, r)) {
        return true;
    }
    if (gles_invalidate_fb_call(slot, argc, ga, r)) {
        return true;
    }

    memcpy(a, ga, MIN(argc, 10) * sizeof(*a));
    switch (slot) {             /* guest shader/program ids -> host ids */
    case 593: case 598:
        a[1] = gles_glsl_host(ga[1]);
        /* fall through */
    case 591: case 595: case 596: case 599: case 601: case 625: case 626:
    case 627: case 628: case 629: case 630: case 631: case 632: case 655:
    case 656: case 657: case 658: case 659: case 660: case 759:
        a[0] = gles_glsl_host(ga[0]);
        break;
    case 600:
        a[0] = gles_glsl_host(ga[0]);
        gh.program = a[0] ? ga[0] : 0;
        break;
    case 602 ... 620:                           /* location of the current program */
        a[0] = gles_uloc_host(gh.program, (GLint)ga[0]);
        break;
    }

    *r = 0;
    switch (slot) {
    case 337: glBlendColor(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]), gles_f(a[3])); break;
    case 586: glStencilOpSeparate(a[0], a[1], a[2], a[3]); break;
    case 661: glStencilFuncSeparate(a[0], a[1], a[2], a[3]); break;
    case 662: glStencilMaskSeparate(a[0], a[1]); break;

    case 476: case 479: case 482: case 485: {
        GLfloat value[4] = {0, 0, 0, 1};
        unsigned n = (slot - 476) / 3 + 1;
        for (unsigned k = 0; k < n; k++) { value[k] = gles_f(a[k + 1]); }
        gles_es2_attrib_value(a[0], value);
        break;
    }
    case 489: case 492: case 495: case 503: {
        float f[4] = { 0, 0, 0, 1 };
        unsigned n = slot == 489 ? 1 : slot == 492 ? 2 : slot == 495 ? 3 : 4;
        if (!gles_fetch_params(cpu, a[1], n, f)) { *r = -1; break; }
        gles_es2_attrib_value(a[0], f);
        break;
    }
    case 511:                                   /* index, size, type, norm, stride, ptr */
        if (a[0] >= GLES_MAX_ATTRIBS) { *r = gles_reject(GL_INVALID_VALUE); break; }
        *r = gles_set_pointer(&gh.attr[a[0]], a[1], a[2], a[4], a[5]);
        if (!*r) gh.attr_normalized[a[0]] = a[3] != 0;
        break;
    case 512: case 513:
        if (a[0] < GLES_MAX_ATTRIBS) gh.attr[a[0]].enabled = slot == 512;
        break;
    case 515: case 516: {                        /* index, pname, float* / int* */
        GLint out[4] = { 0 };
        GLESArray *at = a[0] < GLES_MAX_ATTRIBS ? &gh.attr[a[0]] : NULL;
        if (!at) { *r = -1; break; }
        switch (a[1]) {
        case 0x8622: out[0] = at->enabled; break;         /* ENABLED */
        case 0x8623: out[0] = at->size ? at->size : 4; break;
        case 0x8624: out[0] = at->stride; break;
        case 0x8625: out[0] = at->type ? at->type : GL_FLOAT; break;
        case 0x886A: out[0] = gh.attr_normalized[a[0]]; break;
        case 0x889F: out[0] = at->vbo ? at->vbo->name : 0; break;
        case 0x8626: break;                              /* CURRENT_VALUE */
        default: glGetVertexAttribiv(a[0], a[1], out); break;
        }
        GLfloat value[4] = {0};
        unsigned count = a[1] == 0x8626 ? 4 : 1;
        if (count == 4) {
            gles_es2_current_attrib(a[0], value);
            for (unsigned k = 0; k < 4; k++) {
                double f = value[k];
                out[k] = isnan(f) ? 0 : f >= INT_MAX ? INT_MAX : f <= INT_MIN ? INT_MIN : (GLint)lrint(f);
            }
        } else { value[0] = out[0]; }
        gles_es2_write(cpu, a[2], slot == 515 ? (void *)value : (void *)out, count * 4);
        break;
    }
    case 517:                                   /* index, pname, void** */
        if (a[0] < GLES_MAX_ATTRIBS) gles_es2_write(cpu, a[2], &gh.attr[a[0]].ptr, 4);
        break;

    case 591: {                                 /* glDeleteShader and glDeleteProgram */
        uint32_t *next;
        GHashTable **t = gles_glsl_table(&next);
        if (!a[0]) break;
        if (glIsProgram(a[0])) { gles_fetch_forget(a[0]); glDeleteProgram(a[0]); }
        else glDeleteShader(a[0]);
        g_hash_table_remove(*t, GUINT_TO_POINTER(ga[0]));
        if (*gles_uloc_table()) g_hash_table_remove(*gles_uloc_table(), GUINT_TO_POINTER(ga[0]));
        break;
    }
    case 593: glDetachShader(a[0], a[1]); break;
    case 594: *r = gles_glsl_new(glCreateShader(a[0])); break;
    case 595: {                                 /* shader, count, char**, int* */
        g_autofree uint32_t *strs = gles_es2_fetch(cpu, a[2], a[1]);
        g_autofree int32_t *lens = a[3] ? gles_es2_fetch(cpu, a[3], a[1]) : NULL;
        GString *src = g_string_new(NULL);
        g_autofree char *glsl = NULL;
        const char *p;

        /* GLES_MAX_STRING bounds the whole source, not each of its parts. */
        for (i = 0; strs && i < a[1] && src->len < GLES_MAX_STRING; i++) {
            g_autofree char *part = gles_es2_string(cpu, strs[i], lens ? lens[i] : -1);
            g_string_append_len(src, part, MIN(strlen(part), GLES_MAX_STRING - src->len));
        }
        g_autofree char *fetched = gles_es2_fetch_glsl(src->str);
#ifdef GLES_HOST_ANGLE
        glsl = gles_angle_rect_glsl(fetched);   /* ES host compiles ES GLSL directly, with rect rewrite */
        {
            GLint shader_type = 0;
            glGetShaderiv(a[0], GL_SHADER_TYPE, &shader_type);
            if (shader_type == GL_VERTEX_SHADER) {
                char *clipped = gles_clip_vertex_glsl(glsl);
                g_free(glsl);
                glsl = clipped;
            }
            char *adapted = gles_fetch_glsl(glsl);
            g_free(glsl);
            glsl = adapted;
        }
#else
        glsl = gles_es2_glsl(fetched);
#if !defined(GLES_HOST_EAGL)
        GLint shader_type; glGetShaderiv(a[0], GL_SHADER_TYPE, &shader_type);
        if (shader_type == GL_VERTEX_SHADER) {
            char *clipped = gles_clip_vertex_glsl(glsl); g_free(glsl); glsl = clipped;
        }
        char *adapted = gles_fetch_glsl(glsl);
        g_free(glsl); glsl = adapted;
#endif
#endif
        g_string_free(src, true);
        p = glsl;
        glShaderSource(a[0], 1, &p, NULL);
        break;
    }
    case 596: {
        GLint ok = 0;
        glCompileShader(a[0]);
        glGetShaderiv(a[0], GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024] = "";
            glGetShaderInfoLog(a[0], sizeof(log), NULL, log);
            gles_refuse("shader:compile");
            fprintf(stderr, "[gles] ES2 shader %u failed to compile: %s\n", a[0], log);
            if (trace_event_get_state_backends(TRACE_GLES_SURFACE_LOG)) {
                char source[8192] = "";
                glGetShaderSource(a[0], sizeof(source), NULL, source);
                TRACE_PRINTF(trace_gles_surface_log,
                    "[gles-transfer] failed-shader ctx=%08x shader=%u source=%s\n",
                    gles_cur_ctx, a[0], source);
            }
        }
        break;
    }
    case 597: *r = gles_glsl_new(glCreateProgram()); break;
    case 598: glAttachShader(a[0], a[1]); break;
    case 599: {
        GLint ok = 0;
        if (*gles_uloc_table()) {   /* a fresh link: the guest queries anew */
            g_hash_table_remove(*gles_uloc_table(), GUINT_TO_POINTER(ga[0]));
        }
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
        gles_link_program(a[0]);
#elif defined(GLES_HOST_ANGLE)
        gles_bind_layout_locations(a[0]);
        gles_clip_link(a[0]);
#else
        glLinkProgram(a[0]);
#endif
        glGetProgramiv(a[0], GL_LINK_STATUS, &ok);
        if (ok) gles_fetch_link(a[0]); else gles_fetch_forget(a[0]);
        if (!ok) {
            char log[1024] = "";
            glGetProgramInfoLog(a[0], sizeof(log), NULL, log);
            gles_refuse("program:link");
            fprintf(stderr, "[gles] ES2 program %u failed to link: %s\n", a[0], log);
        }
        break;
    }
    case 600:                                      /* gh.program set above */
        gles_es2_use_program(a[0]);
        gles_es2_fetch_use(a[0]);
        break;
    case 601: glValidateProgram(a[0]); break;

    case 602: glUniform1f(a[0], gles_f(a[1])); break;
    case 603: glUniform2f(a[0], gles_f(a[1]), gles_f(a[2])); break;
    case 604: glUniform3f(a[0], gles_f(a[1]), gles_f(a[2]), gles_f(a[3])); break;
    case 605: glUniform4f(a[0], gles_f(a[1]), gles_f(a[2]), gles_f(a[3]), gles_f(a[4])); break;
    case 606: glUniform1i(a[0], a[1]); break;
    case 607: glUniform2i(a[0], a[1], a[2]); break;
    case 608: glUniform3i(a[0], a[1], a[2], a[3]); break;
    case 609: glUniform4i(a[0], a[1], a[2], a[3], a[4]); break;
    case 610 ... 617: {                         /* location, count, value* */
        unsigned n = vec_n[(slot - 610) % 4];
        /* count * n in 64 bits: the host reads count elements of what was fetched */
        if (!(v = gles_es2_fetch(cpu, a[2], (uint64_t)a[1] * n))) { *r = -1; break; }
        switch (slot) {
        case 610: glUniform1fv(a[0], a[1], v); break;
        case 611: glUniform2fv(a[0], a[1], v); break;
        case 612: glUniform3fv(a[0], a[1], v); break;
        case 613: glUniform4fv(a[0], a[1], v); break;
        case 614: glUniform1iv(a[0], a[1], v); break;
        case 615: glUniform2iv(a[0], a[1], v); break;
        case 616: glUniform3iv(a[0], a[1], v); break;
        case 617: glUniform4iv(a[0], a[1], v); break;
        }
        break;
    }
    case 618 ... 620: {                         /* location, count, transpose, value* */
        unsigned n = slot == 618 ? 4 : slot == 619 ? 9 : 16;
        if (!(v = gles_es2_fetch(cpu, a[3], (uint64_t)a[1] * n))) { *r = -1; break; }
        if (slot == 618) glUniformMatrix2fv(a[0], a[1], a[2], v);
        if (slot == 619) glUniformMatrix3fv(a[0], a[1], a[2], v);
        if (slot == 620) glUniformMatrix4fv(a[0], a[1], a[2], v);
        break;
    }
    case 625: case 632: {                       /* program, name */
        g_autofree char *name = gles_es2_string(cpu, a[1], -1);
        if (slot == 625 && name && gles_fetch_private_name(name)) { *r = -1; break; }
        *r = slot == 625 ? gles_uloc_guest(ga[0], glGetUniformLocation(a[0], name))
                         : glGetAttribLocation(a[0], name);
        break;
    }
    case 630: {                                 /* program, index, name */
        g_autofree char *name = gles_es2_string(cpu, a[2], -1);
        glBindAttribLocation(a[0], a[1], name);
        break;
    }
    case 626: case 631: *r = gles_es2_get_active(cpu, slot == 626, a); break;
    case 655: *r = glIsShader(a[0]); break;
    case 656: *r = glIsProgram(a[0]); break;
    case 657: case 658: {                       /* object, pname, int* */
        GLint out = 0;
        if (slot == 657) glGetShaderiv(a[0], a[1], &out);
        else glGetProgramiv(a[0], a[1], &out);
        GLESFetchProgram *fetch = slot == 658 ? gles_fetch_program(a[0]) : NULL;
        if (fetch && a[1] == GL_ACTIVE_UNIFORMS) out = fetch->uniforms->len;
        if (fetch && a[1] == GL_ACTIVE_UNIFORM_MAX_LENGTH) out = fetch->max_name;
        gles_es2_write(cpu, a[2], &out, 4);
        break;
    }
    case 659: case 660: *r = gles_es2_info_log(cpu, slot == 660, a); break;
    case 759: {                                 /* program, max, *count, shaders* */
        GLuint sh[16];
        GLsizei n = 0;
        glGetAttachedShaders(a[0], MIN(a[1], 16), &n, sh);
        for (GLsizei k = 0; k < n; k++) sh[k] = gles_glsl_guest(sh[k]);
        if (a[2]) gles_es2_write(cpu, a[2], &n, 4);
        if (a[3] && n) gles_es2_write(cpu, a[3], sh, n * 4);
        break;
    }
    case 819: gles_refuse("shader:binary"); *r = -1; break;   /* glShaderBinary: no formats */
    case 820: {                                 /* shadertype, precisiontype, range*, precision* */
        bool is_float = a[1] <= 0x8DF2;         /* LOW/MEDIUM/HIGH_FLOAT */
        GLint range[2] = { is_float ? 127 : 31, is_float ? 127 : 30 };
        GLint precision = is_float ? 23 : 0;
        gles_es2_write(cpu, a[2], range, 8);
        gles_es2_write(cpu, a[3], &precision, 4);
        break;
    }
    case 821: break;                            /* glReleaseShaderCompiler */
    default:
        return false;
    }
    (void)argc;
    return true;
}

/*
 * The error the guest's glGetError reads for a host GL error. The tokens ES shares with desktop GL pass as they are;
 * ES 2.0 has no matrix stack, so no stack errors, and neither API has desktop's imaging and table errors, which take
 * INVALID_OPERATION, the error ES gives an operation it does not support.
 */
static GLenum gles_es_error(GLenum error)
{
    switch (error) {
    case GL_NO_ERROR:
    case GL_INVALID_ENUM:
    case GL_INVALID_VALUE:
    case GL_INVALID_OPERATION:
    case GL_OUT_OF_MEMORY:
    case 0x0506:   /* INVALID_FRAMEBUFFER_OPERATION: ES 2.0's, and OES_framebuffer_object's in ES 1.1 */
        return error;
    case GL_STACK_OVERFLOW:
    case GL_STACK_UNDERFLOW:
        return gh.api_version == 2 ? GL_INVALID_OPERATION : error;
    default:
        return GL_INVALID_OPERATION;
    }
}

/* glGetError: the context's first error since the guest last asked, else the host's, in ES terms; reading clears it. */
static GLenum gles_take_error(void)
{
    GLenum error = gh.error;

    gh.error = GL_NO_ERROR;
    return gles_es_error(error ? error : glGetError());
}

/*
 * The host's error after the guest's call `slot` (strict mode drained it before the call): logged and counted as
 * before, and kept as the context's error, the first since the guest last asked, which its next glGetError returns.
 * The strict drain used to swallow it, so a call the host refused looked to the app like one that worked. Engine
 * operations (GLES_OP_*) are not GL calls the app made: their errors are only counted.
 */
static void gles_host_error(uint32_t slot, uint32_t argc, const uint32_t *a)
{
    GLenum e = glGetError();

    if (e == GL_NO_ERROR) {
        return;
    }
    if (slot < GLES_OP_BASE) {
        gles_reject(e);
    }
    if (gles_refuse("glerror:%u:0x%x", slot, e)) {
        fprintf(stderr, "[gles] slot %u raised GL error 0x%x "
                "(args 0x%x 0x%x 0x%x)\n", slot, e,
                argc > 0 ? a[0] : 0, argc > 1 ? a[1] : 0,
                argc > 2 ? a[2] : 0);
    }
}

static int64_t gles_host_call_1(CPUState *cpu, uint32_t slot, uint32_t ctx,
                                uint32_t argc, const uint32_t *a);

/* Whether `slot` changes the current matrix, which in MATRIX_PALETTE_OES mode is the current palette matrix. */
static bool gles_palette_op(uint32_t slot)
{
    static const uint32_t ops[] = {
        GLES_SLOT_LOAD_IDENTITY, GLES_SLOT_LOAD_MATRIXF, GLES_SLOT_LOAD_MATRIXX, GLES_SLOT_MULT_MATRIXF,
        GLES_SLOT_MULT_MATRIXX, GLES_SLOT_TRANSLATEF, GLES_SLOT_TRANSLATEX, GLES_SLOT_SCALEF, GLES_SLOT_SCALEX,
        GLES_SLOT_ROTATEF, GLES_SLOT_ROTATEX, GLES_SLOT_ORTHOF, GLES_SLOT_ORTHOX, GLES_SLOT_FRUSTUMF,
        GLES_SLOT_FRUSTUMX, GLES_SLOT_PUSH_MATRIX, GLES_SLOT_POP_MATRIX,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(ops); i++) {
        if (ops[i] == slot) return true;
    }
    return false;
}

/* A gles_palette_op slot in MATRIX_PALETTE_OES mode: the call itself, run on the host's modelview loaded with the
 * current palette matrix, which takes the result; the modelview and the host's matrix mode are put back. The
 * palette has no stack (the extension: "Not required"), so a push overflows and a pop underflows it. */
static int64_t gles_palette_call(CPUState *cpu, uint32_t slot, uint32_t ctx, uint32_t argc, const uint32_t *a)
{
    GLint mode = GL_MODELVIEW;
    int64_t r;

    if (slot == GLES_SLOT_PUSH_MATRIX || slot == GLES_SLOT_POP_MATRIX) {
        return gles_reject(slot == GLES_SLOT_PUSH_MATRIX ? GL_STACK_OVERFLOW : GL_STACK_UNDERFLOW);
    }
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadMatrixf(gh.palette[gh.palette_current]);
    gh.palette_mode = false;
    r = gles_host_call_1(cpu, slot, ctx, argc, a);
    gh.palette_mode = true;
    glGetFloatv(GL_MODELVIEW_MATRIX, gh.palette[gh.palette_current]);
    glPopMatrix();
    glMatrixMode(mode);
    return r;
}

static int64_t gles_host_call_1(CPUState *cpu, uint32_t slot, uint32_t ctx,
                                uint32_t argc, const uint32_t *a)
{
    if (!gles_host_init()) {
        return -1;
    }
    if (gh.palette_mode && gles_palette_op(slot)) {
        return gles_palette_call(cpu, slot, ctx, argc, a);
    }

    switch (slot) {

    /* ---- engine-level operations (not framework dispatch slots) ---- */
    case GLES_OP_CAPABILITIES:
        return gles_a6 ? gles_fetch_capabilities() | GLES_CAP_MAP_BUFFER | GLES_CAP_NATIVE_DISPATCH |
                                 GLES_CAP_FENCE_FINISH
                       : 0;
    case GLES_OP_BIND_SURFACE:      /* the ninth word, when a shim sends it, is the IOSurface ID */
        return argc == 8 || argc == 9 ? gles_bind_surface(cpu, a, argc == 9 ? a[8] : 0) : -1;
    case GLES_OP_SET_ERROR:
        if (argc != 1) return -1;
        gles_reject(gles_es_error(a[0]));
        return 0;
    case GLES_OP_DRAWABLE_STORAGE: {     /* width, height[, the layer's GL color format: RGB565 has no alpha] */
        bool rgb = argc == 3 && (a[2] == 0x8D62 || a[2] == 0x8051);   /* RGB565, RGB8_OES */
        if (argc != 2 && argc != 3) return -1;
        return (gles_a6 ? gles_layer_storage : gles_drawable_storage)(a[0], a[1], rgb);
    }

    case GLES_OP_PRESENT: {
        uint64_t t0 = gles_t();

        gles_present_to_panel();
        gles_frame_shown();
        gh.t_present += gles_t() - t0;
        gles_ctx_stats[gles_ctx_slot(ctx)].present_panel++;
        /*
         * Report from HERE too.
         *
         * gles_report_progress was only reachable from the present-to-surface
         * path, so the moment a GC lost its drawable and fell back to this
         * blit the frame counter went silent -- and it went silent in exactly
         * the situation being debugged, which reads as the app slowing down
         * when nothing of the sort has happened. A counter that stops counting
         * when the interesting thing starts is worse than no counter.
         */
        gles_note_scene();
        gles_note_frame_gap();
        gles_report_progress();
        return 0;
    }

    case GLES_OP_LOG: {              /* guest bytes, length */
        char buf[512];
        uint32_t n = a[1];

        if (!a[0] || !n) {
            return 0;
        }
        if (n > sizeof(buf) - 1) {
            n = sizeof(buf) - 1;
        }
        if (gles_guest_rw(cpu, a[0], (uint8_t *)buf, n, 0) != 0) {
            return -1;
        }
        buf[n] = 0;
        if (!gles_shim_reject_line(buf)) {
            gles_guest_log(buf);
        }
        return 0;
    }

    case GLES_OP_PRESENT_SURFACE: {  /* base, stride, w, h, format */
        uint64_t t0 = gles_t();
        if (!gles_resolve_drawable()) return -1;

        /*
         * IT_GLES_PANEL_ALSO: blit the same frame straight to where the LCD
         * scans out, in ADDITION to writing CoreAnimation's surface. Anything
         * CA composites afterwards overwrites it, so if the frame becomes
         * visible with this on and not without, the pixels are reaching the
         * surface and CA is discarding them -- which separates our present
         * from CA's compositing. Nothing guest-side can distinguish those:
         * the shim reports the surface accepted and every present accepted in
         * both cases.
         */
        {
            static int also = -1;

            if (also < 0) {
                const char *e = getenv("IT_GLES_PANEL_ALSO");
                also = e ? atoi(e) : 0;
            }
            if (also) {
                gles_present_to_panel();
            }
        }

        /*
         * Which SURFACE we are presenting into, reported when it changes.
         * CoreAnimation gives each CAEAGLLayer its own, so a change is the app
         * putting a different layer on screen -- and an app whose new view
         * renders nothing while the old one keeps drawing looks exactly like a
         * render bug. There is no way to tell those apart from draw counts.
         */
        if (a[0] != gh.last_surface_base || a[2] != gh.last_surface_w
            || a[3] != gh.last_surface_h || a[4] != gh.last_surface_fmt) {
            gh.last_surface_base = a[0];
            gh.last_surface_w = a[2];
            gh.last_surface_h = a[3];
            gh.last_surface_fmt = a[4];
            if (gh.surface_changes++ < 32) {
                fprintf(stderr, "[gles] present target -> base=0x%08x %ux%u "
                        "fmt=%u (change #%u at frame %" PRIu64 ")\n",
                        a[0], a[2], a[3], a[4], gh.surface_changes,
                        gh.presents);
            }
        }
        int64_t r = gles_present_to_surface(cpu, a[0], a[1], a[2], a[3], a[4]);
        gles_frame_shown();
        gh.t_present += gles_t() - t0;
        gles_ctx_stats[gles_ctx_slot(ctx)].present_surface++;
        return r;
    }

    /* ---- framework dispatch slots, numbering from GATE1_slotmap.txt ---- */
    case GLES_SLOT_CLEAR_COLOR:                 /* glClearColor(r,g,b,a) */
        glClearColor(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]), gles_f(a[3]));
        return 0;

    case GLES_SLOT_CLEAR:
        if (a[0] & GL_DEPTH_BUFFER_BIT) {
            gh.depth_cleared_this_frame = true;
        }                       /* glClear(mask) */
        /* ES and desktop agree on these bits, so the mask passes through. */
        glClear(a[0]);
        return 0;

    case GLES_SLOT_VIEWPORT:                    /* glViewport(x,y,w,h) */
        glViewport(a[0], a[1], a[2], a[3]);
        return 0;

    case GLES_SLOT_COLOR4F:                     /* glColor4f(r,g,b,a) */
        glColor4f(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]), gles_f(a[3]));
        return 0;

    case GLES_SLOT_ENABLE:
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if (gh.api_version == 2 && a[0] >= 0x3000 && a[0] < 0x3008) {
            gh.clip_enabled |= 1u << (a[0]-0x3000); return 0;
        }
#endif
        if (a[0] == GL_MATRIX_PALETTE_OES && gh.api_version != 2) {
            gh.palette_on = true;
            return 0;
        }
        glEnable(a[0]);
        return 0;

    case GLES_SLOT_DISABLE:
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if (gh.api_version == 2 && a[0] >= 0x3000 && a[0] < 0x3008) {
            gh.clip_enabled &= ~(1u << (a[0]-0x3000)); return 0;
        }
#endif
        if (a[0] == GL_MATRIX_PALETTE_OES && gh.api_version != 2) {
            gh.palette_on = false;
            return 0;
        }
        glDisable(a[0]);
        return 0;

    case GLES_SLOT_ENABLE_CLIENT_STATE:
    case GLES_SLOT_DISABLE_CLIENT_STATE: {
        bool on = (slot == GLES_SLOT_ENABLE_CLIENT_STATE);
        switch (a[0]) {
        case GL_VERTEX_ARRAY:        gh.vertex.enabled = on;   break;
        /* Per-unit: this enables the array of the CLIENT-active unit only. */
        case GL_TEXTURE_COORD_ARRAY:
            gh.texcoord[gh.client_active_unit].enabled = on;
            break;
        case GL_COLOR_ARRAY:         gh.color.enabled = on;    break;
        case GL_NORMAL_ARRAY:        gh.normal.enabled = on;   break;
        case GL_POINT_SIZE_ARRAY_OES: gh.pointsize.enabled = on; break;
        case GL_WEIGHT_ARRAY_OES:    gh.weight.enabled = on;   break;
        case GL_MATRIX_INDEX_ARRAY_OES: gh.matrix_index.enabled = on; break;
        default:
            if (on) gles_refuse("clientstate:0x%x", a[0]);
            break;
        }
        return 0;
    }

    /*
     * The four client-array pointers. Each captures the ARRAY_BUFFER binding in
     * force right now, because that is when GL decides what the pointer means:
     * with a buffer bound it is an offset into that buffer, without one it is a
     * guest virtual address. Resolving it here rather than at draw time also
     * keeps the draw path's cost at a single null check.
     */
    case GLES_SLOT_VERTEX_POINTER:              /* size,type,stride,ptr */
        return gles_set_pointer(&gh.vertex, a[0], a[1], a[2], a[3]);

    case GLES_SLOT_POINT_SIZE_POINTER_OES:      /* type,stride,ptr */
        return gles_set_pointer(&gh.pointsize, 1, a[0], a[1], a[2]);

    case GLES_SLOT_TEXCOORD_POINTER:
        return gles_set_pointer(&gh.texcoord[gh.client_active_unit], a[0], a[1], a[2], a[3]);

    case GLES_SLOT_COLOR_POINTER:               /* size,type,stride,ptr */
        return gles_set_pointer(&gh.color, a[0], a[1], a[2], a[3]);

    case GLES_SLOT_NORMAL_POINTER:              /* type,stride,ptr */
        return gles_set_pointer(&gh.normal, 3, a[0], a[1], a[2]);  /* always 3, per GL */

    /* OES_matrix_palette: up to GLES_MAX_VERTEX_UNITS unsigned byte indices, weights in float or fixed. */
    case GLES_ID_glMatrixIndexPointerOES:       /* size,type,stride,ptr */
    case GLES_ID_glWeightPointerOES: {
        bool index = slot == GLES_ID_glMatrixIndexPointerOES;
        if (a[0] > GLES_MAX_VERTEX_UNITS) {
            return gles_reject(GL_INVALID_VALUE);
        }
        if (index ? a[1] != GL_UNSIGNED_BYTE : a[1] != GL_FLOAT && a[1] != GLES_FIXED) {
            return gles_reject(GL_INVALID_ENUM);
        }
        return gles_set_pointer(index ? &gh.matrix_index : &gh.weight, a[0], a[1], a[2], a[3]);
    }

    case GLES_ID_glCurrentPaletteMatrixOES:     /* index */
        if (a[0] >= GLES_MAX_PALETTE) {
            return gles_reject(GL_INVALID_VALUE);
        }
        gh.palette_current = a[0];
        return 0;

    case GLES_ID_glLoadPaletteFromModelViewMatrixOES:
        glGetFloatv(GL_MODELVIEW_MATRIX, gh.palette[gh.palette_current]);
        return 0;

    case GLES_SLOT_DRAW_ARRAYS: {               /* mode, first, count */
        uint32_t mode = a[0], first = a[1], count = a[2];
        uint32_t bound;

        if (gh.program) {
            return gles_es2_draw(cpu, false, a);
        }
        if (!gh.vertex.enabled) {
            return 0;
        }
        if (!gles_refresh_surfaces(cpu)) return -1;
        bound = gles_bind_all_arrays(cpu, first, count);
        if (!(bound & 1u)) {                    /* no positions -> no draw */
            /* Unbind the arrays that DID bind: leaving e.g. GL_COLOR_ARRAY
             * enabled on the host, pointing into scratch that a later draw
             * reallocs, is the stale-pointer host crash this file warns about
             * (gles_bind_array's "loaded gun" note) -- reintroduced on the
             * error path if we return without unbinding. */
            gles_unbind_arrays(bound);
            return -1;
        }
        /* We already applied `first` when fetching, so draw from 0. */
        if (mode == GL_POINTS && gh.pointsize.enabled) {
            gles_draw_sized_points(cpu, first, count);
        } else {
            glDrawArrays(mode, 0, count);
        }
        gles_check_draw("glDrawArrays", mode, count);
        gles_trace_draw("glDrawArrays", mode, count);
        gles_unbind_arrays(bound);
        gh.draws++;
        gh.draw_arrays++;
        gles_note_primitive(mode);
        return 0;
    }

    case GLES_SLOT_DRAW_ELEMENTS: {             /* mode, count, type, indices */
        uint32_t mode = a[0], count = a[1], itype = a[2], iptr = a[3];
        uint32_t isz = gles_type_size(itype);
        uint32_t bound, minidx, nverts;
        const uint8_t *idx;
        size_t need;

        if (gh.program) {
            return gles_es2_draw(cpu, true, a);
        }

        /* With an ELEMENT_ARRAY_BUFFER bound, `indices` is an offset into it --
         * and offset 0 is the common case, so the null check below only applies
         * without one. */
        if (!gh.vertex.enabled || !count ||
            (!iptr && !gh.element_buffer)) {
            return 0;
        }
        /* ES 1.1 allows only UNSIGNED_BYTE and UNSIGNED_SHORT here. */
        if (itype != GL_UNSIGNED_BYTE && itype != GL_UNSIGNED_SHORT) {
            gles_refuse("index-type:0x%x", itype);
            gles_debug_mark();
            return -1;
        }

        need = (size_t)count * isz;
        if (gh.element_buffer) {
            if (!gles_range_ok(iptr, need, gh.element_buffer->size)) {
                if (gles_refuse("vbo-overrun:index")) {
                    fprintf(stderr, "[gles] glDrawElements: %zu index bytes at "
                            "offset %u overrun a %zu-byte buffer\n", need, iptr,
                            gh.element_buffer->size);
                }
                gles_debug_mark();
                return -1;
            }
            idx = gh.element_buffer->data + iptr;
        } else {
            if (!gles_scratch(&gh.ibuf, &gh.ibuf_size, need, "index")) {
                return -1;
            }
            if (gles_guest_rw(cpu, iptr, gh.ibuf, need, 0) != 0) {
                if (!gles_guest_fault_pending() && gles_refuse("guest-read:index")) {
                    fprintf(stderr, "[gles] glDrawElements: cannot read %zu index "
                            "bytes at guest 0x%08x\n", need, iptr);
                }
                return -1;
            }
            idx = gh.ibuf;
        }

        idx = gles_rebase_indices(idx, count, isz, &minidx, &nverts);
        if (!idx) {
            return -1;
        }

        if (!gles_refresh_surfaces(cpu)) return -1;
        bound = gles_bind_all_arrays(cpu, minidx, nverts);
        if (!(bound & 1u)) {
            gles_unbind_arrays(bound);           /* see glDrawArrays above */
            return -1;
        }
        glDrawElements(mode, count, itype, idx);
        gles_check_draw("glDrawElements", mode, count);
        gles_trace_draw("glDrawElements", mode, count);
        gles_unbind_arrays(bound);
        gh.draws++;
        gh.draw_elements++;
        gles_note_primitive(mode);
        return 0;
    }

    case GLES_SLOT_GEN_TEXTURES: {              /* n, guest uint* */
        uint32_t n = a[0];
        g_autofree GLuint *ids = NULL;
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glGenTextures");
            return -1;
        }
        ids = g_new0(GLuint, n ? n : 1);
        glGenTextures(n, ids);
        gles_guest_rw(cpu, a[1], (uint8_t *)ids, n * sizeof(GLuint), 1);
        return 0;
    }

    case GLES_SLOT_BIND_TEXTURE:                /* target, texture */
        if (!gles_guest_name_ok(a[1])) {
            gles_refuse("name:private:%u", slot);
            return gles_reject(GL_INVALID_OPERATION);
        }
        glBindTexture(a[0], a[1]);
        gles_texture_named(a[1]);
        return 0;

    case GLES_SLOT_GET_LIGHTFV:
    case GLES_SLOT_GET_MATERIALFV:
    case GLES_SLOT_GET_TEX_ENVFV:
    case GLES_SLOT_GET_TEX_ENVIV:
    case GLES_SLOT_GET_TEX_PARAMETERFV:
    case GLES_SLOT_GET_TEX_PARAMETERIV: {
        unsigned n;
        union { GLfloat f[4]; GLint i[4]; } p = {0};
        if (slot == GLES_SLOT_GET_LIGHTFV) {
            n = a[0] >= GL_LIGHT0 && a[0] <= GL_LIGHT7 ? gles_light_nparams(a[1]) : 0;
        } else if (slot == GLES_SLOT_GET_MATERIALFV) {
            n = (a[0] == GL_FRONT || a[0] == GL_BACK) && a[1] != GL_AMBIENT_AND_DIFFUSE ?
                gles_material_nparams(a[1]) : 0;
        } else if (slot == GLES_SLOT_GET_TEX_ENVFV || slot == GLES_SLOT_GET_TEX_ENVIV) {
            n = gles_texenv_nparams(a[0], a[1]);
        } else {
            n = gles_texparam_nparams(a[0], a[1]);
        }
        if (!n) {
            gles_refuse("get:%u:0x%x/0x%x", slot, a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!a[2]) return 0;
        if ((uint64_t)a[2] + n * 4 > UINT64_C(0x100000000)) return -1;
        switch (slot) {
        case GLES_SLOT_GET_LIGHTFV: glGetLightfv(a[0], a[1], p.f); break;
        case GLES_SLOT_GET_MATERIALFV: glGetMaterialfv(a[0], a[1], p.f); break;
        case GLES_SLOT_GET_TEX_ENVFV: glGetTexEnvfv(a[0], a[1], p.f); break;
        case GLES_SLOT_GET_TEX_ENVIV: glGetTexEnviv(a[0], a[1], p.i); break;
        case GLES_SLOT_GET_TEX_PARAMETERFV: glGetTexParameterfv(a[0], a[1], p.f); break;
        case GLES_SLOT_GET_TEX_PARAMETERIV: glGetTexParameteriv(a[0], a[1], p.i); break;
        }
        return gles_guest_rw(cpu, a[2], (uint8_t *)&p, n * 4, 1) ? -1 : 0;
    }

    case GLES_SLOT_TEX_PARAMETERF:
        if (!gles_texparam_nparams(a[0], a[1])) {
            gles_refuse("texparam:0x%x/0x%x", a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        glTexParameterf(a[0], a[1], gles_f(a[2]));
        return 0;

    case GLES_SLOT_TEX_PARAMETERFV:
    case GLES_SLOT_TEX_PARAMETERIV:
    case GLES_SLOT_TEX_ENVIV: {
        union { GLfloat f[4]; GLint i[4]; } p = {0};
        unsigned n = slot == GLES_SLOT_TEX_ENVIV ? gles_texenv_nparams(a[0], a[1]) :
                                                 gles_texparam_nparams(a[0], a[1]);
        if (slot != GLES_SLOT_TEX_ENVIV && a[0] == GL_TEXTURE_2D &&
            a[1] == GL_TEXTURE_CROP_RECT_OES) {
            /* Desktop GL has no crop rect; it lives here, keyed by the bound
             * texture, until glDrawTex*OES reads it. */
            GLint bound = 0;
            GLint *rect = g_new0(GLint, 4);
            if (!gles_fetch_params(cpu, a[2], 4, &p)) { g_free(rect); return -1; }
            for (unsigned i = 0; i < 4; i++)
                rect[i] = slot == GLES_SLOT_TEX_PARAMETERFV ? (GLint)p.f[i] : p.i[i];
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            if (!gh.crop) gh.crop = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
            g_hash_table_insert(gh.crop, GUINT_TO_POINTER((guint)bound), rect);
            return 0;
        }
        if (!n) {
            gles_refuse("%s:0x%x/0x%x", slot == GLES_SLOT_TEX_ENVIV ? "texenv" : "texparam", a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_params(cpu, a[2], n, &p)) return -1;
        if (slot == GLES_SLOT_TEX_PARAMETERFV) glTexParameterfv(a[0], a[1], p.f);
        else if (slot == GLES_SLOT_TEX_PARAMETERIV) glTexParameteriv(a[0], a[1], p.i);
        else glTexEnviv(a[0], a[1], p.i);
        return 0;
    }

    case GLES_SLOT_TEX_PARAMETERI:              /* target, pname, param */
        /* 0x28FF: a texture parameter only Apple's 5.x GLEngine knows
         * (glTexParameterI_Exec stores it in the texture object and nothing
         * reads it back to the GPU); CoreAnimation sets it on its layer
         * textures. Desktop GL has no such name: take it as the engine does. */
        if (a[1] == 0x28FF) return 0;
        glTexParameteri(a[0], a[1], a[2]);
        return 0;

    case GLES_ID_glTexStorage2DEXT:
        return gles_tex_storage_2d(a);

    case GLES_SLOT_TEX_IMAGE_2D: {
        /* target, level, internalformat, width, height, border, format, type,
         * pixels -- nine arguments, so they arrive spilled. */
        uint32_t target = a[0], level = a[1], ifmt = a[2];
        uint32_t w = a[3], h = a[4], border = a[5];
        uint32_t fmt = a[6], type = a[7], pixels = a[8];
        GLESPVRTC *storage = target == GL_TEXTURE_2D ? gles_pvrtc_texture(false) : NULL;
        if (storage && storage->immutable_levels) return gles_reject(GL_INVALID_OPERATION);
        size_t bpp = gles_texel_bytes(fmt, type), n;
        const uint8_t *px = NULL;   /* borrowed: points into gh.txbuf */
        GLESUnpack unpack;

        if (!bpp) {
            gles_refuse("teximage:0x%x/0x%x", fmt, type);
            gles_debug_texture(target);
            return gles_reject(GL_INVALID_ENUM);
        }
        unpack = gles_unpack_layout(w, h, bpp);
        n = unpack.bytes;
        if (n > GLES_MAX_TEX_BYTES) {
            gles_refuse("cap:glTexImage2D");
            gles_debug_texture(target);
            return gles_reject(GL_INVALID_VALUE);
        }
        if (pixels && n) {
            px = gles_fetch_texels(cpu, pixels, n, "glTexImage2D");
            if (!px) {
                return -1;
            }
        } else if (n) {
            /* A NULL pixel pointer is the "allocate now, fill later" half of
             * the alloc-then-upload idiom, and GL says the contents are
             * UNDEFINED. Undefined is not the same thing on both sides of this
             * shim: the MBX driver handed back cleared pages, while desktop GL
             * hands back whatever was already in that VRAM.
             *
             * So an app that allocates a texture and then fills only the part
             * it actually uses looked perfect on the device and rendered the
             * untouched remainder as STATIC NOISE here. That is precisely what
             * Super Monkey Ball's backgrounds and message panels showed. Zero
             * the storage to match the hardware the guest was written against;
             * it also turns any upload we drop into a visible black region
             * instead of convincing-looking garbage. */
            px = gles_zeroed(n);
            if (!px) {
                return -1;
            }
        }
        if (!gles_charge_texture(target, level, (uint64_t)w * h * bpp)) {
            gles_debug_texture(target);
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        /* The staging buffer, guest texels or zeros, reproduces the guest's
         * row layout verbatim, so the host unpacks it with that layout. */
        gles_unpack_apply(&unpack);
        gles_texture_begin();
        glTexImage2D(target, level, ifmt == GL_BGRA ? GL_RGBA : ifmt, w, h,
                     border, fmt, gles_host_type(type), px);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (gles_texture_end(target, level, (GLESPVRTCLevel){0})) {
            gles_debug_texture(target);
            return -1;
        }
        /*
         * Keep the texture COMPLETE for whatever filter it ends up with.
         *
         * ES 1.1 and desktop GL disagree about an incomplete texture in the
         * way that matters most: ES says texturing is treated as DISABLED, so
         * the fragment keeps its own color, while desktop GL samples
         * (0,0,0,1) -- BLACK. An app that uploads only level 0 and leaves a
         * mipmapping min filter therefore looks fine on the device and paints
         * black here. Labyrinth's board is exactly that: the wood renders into
         * a 512x512 texture correctly (measured), and the floor that samples it
         * comes out black.
         *
         * Capping MAX_LEVEL at the highest level actually supplied makes the
         * texture complete by definition, whatever the filter asks for, without
         * inventing mip data the guest never uploaded. Levels arrive in
         * increasing order, so raising the cap as they come is enough.
         *
         * A cube face is not a texture object: the cap goes on the cube map,
         * or desktop GL raises GL_INVALID_ENUM and the cube stays incomplete
         * (SpinningiPhoneApp's reflection map sampled as zero). Six faces
         * share that cap, so only a face's level 0 on a fresh cube (still at
         * GL's default of 1000) resets it; face-major mip uploads keep theirs.
         */
        {
            GLenum object = gles_texture_object(target);
            GLint cap = 0;

            glGetTexParameteriv(object, GL_TEXTURE_MAX_LEVEL, &cap);
            if ((GLint)level > cap ||
                (level == 0 && (object == GL_TEXTURE_2D || cap == 1000))) {
                glTexParameteri(object, GL_TEXTURE_MAX_LEVEL, (GLint)level);
            }
        }
        /*
         * What actually went INTO each texture, and whether it has the mip
         * chain its filter needs. A texture that samples black takes an entire
         * pass with it when the draw multiplies by it, and nothing else in the
         * log distinguishes "sampled black" from "drew nothing".
         */
        if (level == 0 && target == GL_TEXTURE_2D) {
            GLint name = 0, minf = 0;

            glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
            glGetTexParameteriv(target, GL_TEXTURE_MIN_FILTER, &minf);
            if (name && name <= 32) {
                bool mips = (minf == GL_NEAREST_MIPMAP_NEAREST
                             || minf == GL_LINEAR_MIPMAP_NEAREST
                             || minf == GL_NEAREST_MIPMAP_LINEAR
                             || minf == GL_LINEAR_MIPMAP_LINEAR);
                unsigned long long sum = 0;
                size_t i, cnt = 0;

                /* Mean of the SOURCE bytes. A texture uploaded full of zeros
                 * and a texture never uploaded look identical afterwards, and
                 * a black one takes a whole pass with it when something
                 * multiplies by it. */
                if (px && n) {
                    for (i = 0; i < n; i += 3) {
                        sum += px[i];
                        cnt++;
                    }
                }
                fprintf(stderr, "[gles] texture %d level0 %ux%u fmt=0x%x "
                        "minfilter=0x%x mean=%llu%s%s\n", name, w, h, fmt, minf,
                        cnt ? sum / cnt : 0ULL,
                        mips ? " NEEDS-MIPS" : "",
                        px ? "" : " (NO CONTENT)");
            }
        }
        return 0;
    }

    case GLES_SLOT_TEX_SUB_IMAGE_2D: {
        /* target, level, xoffset, yoffset, width, height, format, type,
         * pixels -- nine arguments, spilled, same shape as glTexImage2D.
         * This is the streaming half of the alloc-then-upload idiom
         * (glTexImage2D with NULL, then glTexSubImage2D per frame or per
         * asset); dropping it leaves every such texture incomplete, which
         * fixed-function GL renders as solid white. */
        uint32_t target = a[0], level = a[1], xoff = a[2], yoff = a[3];
        uint32_t w = a[4], h = a[5], fmt = a[6], type = a[7], pixels = a[8];
        size_t bpp = gles_texel_bytes(fmt, type), n;
        const uint8_t *px = NULL;   /* borrowed: points into gh.txbuf */
        GLESUnpack unpack;

        if (!bpp) {
            gles_refuse("texsubimage:0x%x/0x%x", fmt, type);
            gles_debug_texture(target);
            return gles_reject(GL_INVALID_ENUM);
        }
        unpack = gles_unpack_layout(w, h, bpp);
        n = unpack.bytes;
        if (n > GLES_MAX_TEX_BYTES) {
            gles_refuse("cap:glTexSubImage2D");
            gles_debug_texture(target);
            return gles_reject(GL_INVALID_VALUE);
        }
        if (!pixels || !n) {
            return 0;
        }
        px = gles_fetch_texels(cpu, pixels, n, "glTexSubImage2D");
        if (!px) {
            return -1;
        }
        gles_unpack_apply(&unpack);
        gles_texture_begin();
        glTexSubImage2D(target, level, xoff, yoff, w, h, fmt, gles_host_type(type), px);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (gles_texture_end(target, level, (GLESPVRTCLevel){0})) {
            gles_debug_texture(target);
            return -1;
        }
        return 0;
    }

    case GLES_SLOT_COMPRESSED_TEX_IMAGE_2D: {
        GLESPVRTC *storage = a[0] == GL_TEXTURE_2D ? gles_pvrtc_texture(false) : NULL;
        if (storage && storage->immutable_levels) return gles_reject(GL_INVALID_OPERATION);
        /* target, level, internalformat, width, height, border, imageSize,
         * data -- eight arguments, so they arrive spilled. */
        uint32_t target = a[0], level = a[1], ifmt = a[2];
        uint32_t w = a[3], h = a[4], imgsz = a[6], data = a[7];
        const uint8_t *src;

        if (gles_is_pvrtc(ifmt)) {
            return gles_pvrtc_upload(cpu, target, level, ifmt, w, h, a[5], imgsz, data, false);
        }
        if (!data || !imgsz) {
            return 0;
        }
        src = gles_fetch_texels(cpu, data, imgsz, "glCompressedTexImage2D");
        if (!src) {
            return -1;
        }
        /* Decoded output is always tightly packed RGBA8, whatever the guest's
         * GL_UNPACK_ALIGNMENT says about its own compressed bytes. */
        gles_unpack_tight();

        if (gles_is_paletted(ifmt)) {
            unsigned idx_bits, entry_bytes;
            uint32_t ptype;
            /* A non-positive level means |level|+1 mip levels are packed in
             * after the palette, per OES_compressed_paletted_texture. */
            int32_t slevel = (int32_t)level;
            unsigned nlevels = slevel <= 0 ? (unsigned)(-slevel) + 1 : 1;
            size_t pal_bytes, consumed;
            unsigned lv;

            gles_palette_info(ifmt, &idx_bits, &entry_bytes, &ptype);
            pal_bytes = (size_t)(idx_bits == 4 ? 16 : 256) * entry_bytes;
            if (imgsz < pal_bytes) {
                if (gles_refuse("palette:short:0x%x", ifmt)) {
                    fprintf(stderr, "[gles] paletted texture 0x%x: %u bytes is not "
                            "even a palette; dropped\n", ifmt, imgsz);
                }
                gles_debug_texture(target);
                return -1;
            }
            consumed = pal_bytes;
            for (lv = 0; lv < nlevels; lv++) {
                uint32_t lw = w >> lv, lh = h >> lv;
                size_t idx_bytes;
                uint8_t *dst;

                lw = lw ? lw : 1;
                lh = lh ? lh : 1;
                idx_bytes = (idx_bits == 8) ? (size_t)lw * lh
                                            : ((size_t)lw * lh + 1) / 2;
                if (consumed + idx_bytes > imgsz) {
                    if (gles_refuse("palette:overrun:0x%x", ifmt)) {
                        fprintf(stderr, "[gles] paletted texture 0x%x: level %u "
                                "runs past the %u supplied bytes; stopping\n",
                                ifmt, lv, imgsz);
                    }
                    if (!lv) gles_debug_texture(target);
                    break;
                }
                dst = gles_decode_buf((size_t)lw * lh * 4);
                if (!dst) {
                    return -1;
                }
                gles_palette_level(src, ptype, src + consumed, idx_bits,
                                   entry_bytes, lw, lh, dst);
                gles_report_decode(ifmt, lw, lh, dst);
                if (!gles_charge_texture(target, lv, (uint64_t)lw * lh * 4)) {
                    if (!lv) gles_debug_texture(target);
                    return gles_reject(GL_OUT_OF_MEMORY);
                }
                gles_texture_begin();
                glTexImage2D(target, lv, GL_RGBA, lw, lh, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, dst);
                if (gles_texture_end(target, lv, (GLESPVRTCLevel){0})) return -1;
                consumed += idx_bytes;
            }
            return 0;
        }

        /* Anything else: ETC1, S3TC, a vendor format. Guessing at a layout
         * we have not decoded produces a plausible-looking wrong texture,
         * which is the hardest failure to attribute -- so say so once and
         * leave the texture alone. */
        if (gles_refuse("compressed:0x%x", ifmt)) {
            fprintf(stderr, "[gles] glCompressedTexImage2D: unhandled "
                    "compressed format 0x%x (%ux%u, %u bytes); dropped\n",
                    ifmt, w, h, imgsz);
        }
        gles_debug_texture(target);
        return -1;
    }

    case GLES_SLOT_COMPRESSED_TEX_SUB_IMAGE_2D: {
        if (!gles_is_pvrtc(a[6])) {
            gles_refuse("compressed-sub:0x%x", a[6]);
            gles_debug_texture(a[0]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (a[2] || a[3]) {
            gles_refuse("compressed-sub:offset");
            gles_debug_texture(a[0]);
            return gles_reject(GL_INVALID_OPERATION);
        }
        return gles_pvrtc_upload(cpu, a[0], a[1], a[6], a[4], a[5], 0, a[7], a[8], true);
    }

    case GLES_SLOT_DELETE_TEXTURES: {           /* n, guest uint* */
        uint32_t n = a[0];
        g_autofree GLuint *ids = NULL;
        if (!n || !a[1]) {
            return 0;
        }
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glDeleteTextures");
            return -1;
        }
        ids = g_new0(GLuint, n);
        if (gles_guest_rw(cpu, a[1], (uint8_t *)ids,
                                n * sizeof(GLuint), 0) != 0) {
            return -1;
        }
        if (!gles_guest_names(ids, n)) {
            gles_refuse("name:private:%u", slot);
        }
        if (gh.surfaces) {
            for (unsigned i = 0; i < n; i++) {
#ifdef GLES_HOST_WEBGL
                gles_scanout_release(cpu, ids[i]);
#endif
                g_hash_table_remove(gh.surfaces, GUINT_TO_POINTER(ids[i]));
            }
        }
        if (gh.pvrtc) {
            for (unsigned i = 0; i < n; i++) {
                g_hash_table_remove(gh.pvrtc, GUINT_TO_POINTER(ids[i]));
            }
        }
        for (unsigned i = 0; gh.packed && i < n; i++) {
            for (unsigned level = 0; level < 13; level++) g_hash_table_remove(gh.packed, gles_level_key(ids[i], level));
        }
        gles_charge_forget_textures(ids, n);
        glDeleteTextures(n, ids);
        return 0;
    }

    case GLES_SLOT_ALPHA_FUNC:                  /* func, ref(float) */
        glAlphaFunc(a[0], gles_f(a[1]));
        return 0;

    case GLES_SLOT_BIND_BUFFER: {               /* target, buffer */
        GLESBuffer *b = gles_buffer_intern(a[1]);

        if (a[0] == GLES_ELEMENT_ARRAY_BUFFER) {
            gles_buffer_bind(&gh.element_buffer, b);
        } else {
            gles_buffer_bind(&gh.array_buffer, b);
        }
        return 0;
    }

    case GLES_SLOT_GEN_BUFFERS: {               /* n, guest uint* */
        uint32_t n = a[0], i;
        g_autofree uint32_t *ids = NULL;

        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glGenBuffers");
            return -1;
        }
        ids = g_new0(uint32_t, n ? n : 1);
        for (i = 0; i < n; i++) {
            ids[i] = gh.group ? ++gh.group->next_buffer_name : ++gh.next_buffer_name;
            gles_buffer_intern(ids[i]);
        }
        if (a[1] && n) {
            gles_guest_rw(cpu, a[1], (uint8_t *)ids,
                                n * sizeof(uint32_t), 1);
        }
        return 0;
    }

    case GLES_SLOT_DELETE_BUFFERS: {            /* n, guest uint* */
        uint32_t n = a[0], i;
        g_autofree uint32_t *ids = NULL;

        if (!n || !a[1] || !gh.buffers) {
            return 0;
        }
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glDeleteBuffers");
            return -1;
        }
        ids = g_new0(uint32_t, n);
        if (gles_guest_rw(cpu, a[1], (uint8_t *)ids,
                                n * sizeof(uint32_t), 0) != 0) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            gpointer key = GUINT_TO_POINTER(ids[i]);
            GLESBuffer *b = ids[i] ? g_hash_table_lookup(gh.buffers, key)
                                   : NULL;

            if (b) {
                gles_buffer_forget(b);
                g_hash_table_remove(gh.buffers, key);
            }
        }
        return 0;
    }

    case GLES_SLOT_BUFFER_DATA: {               /* target, size, data, usage */
        GLESBuffer *b = gles_buffer_bound(a[0]);
        size_t n = a[1];

        /* Usage hints are advisory and there is no host object to hint at. */
        if (!b) {
            gles_refuse("buffer:unbound:0x%x", a[0]);
            return -1;
        }
        if (n > GLES_MAX_BUFFER_BYTES || !gles_budget_ok(b->size, n)) {
            gles_refuse("cap:glBufferData");
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        b->data = g_realloc(b->data, n ? n : 1);
        gles_buffer_bytes += n - b->size;
        b->size = n;
        b->usage = a[3];
        b->map_va = b->map_size = 0;        /* new storage ends a mapping */
        /* A NULL data pointer means "allocate, contents undefined" -- the
         * alloc-then-glBufferSubData idiom. Zero it so an app that draws
         * before filling gets degenerate geometry rather than whatever the
         * allocator handed back. */
        if (a[2] && n) {
            if (gles_guest_rw(cpu, a[2], b->data, n, 0) != 0) {
                if (!gles_guest_fault_pending() && gles_refuse("guest-read:glBufferData")) {
                    fprintf(stderr, "[gles] glBufferData: cannot read %zu bytes at "
                            "guest 0x%08x\n", n, a[2]);
                }
                memset(b->data, 0, n);
                return -1;
            }
        } else if (n) {
            memset(b->data, 0, n);
        }
        return 0;
    }

    case GLES_SLOT_BUFFER_SUB_DATA: {           /* target, offset, size, data */
        GLESBuffer *b = gles_buffer_bound(a[0]);
        size_t off = a[1], n = a[2];

        if (!b) {
            gles_refuse("buffer:unbound:0x%x", a[0]);
            return -1;
        }
        if (!n) {
            return 0;
        }
        if (off > b->size || n > b->size - off) {
            if (gles_refuse("buffer:overrun:glBufferSubData")) {
                fprintf(stderr, "[gles] glBufferSubData: %zu bytes at offset %zu "
                        "overruns a %zu-byte buffer; dropped\n", n, off, b->size);
            }
            return -1;
        }
        if (!a[3] ||
            gles_guest_rw(cpu, a[3], b->data + off, n, 0) != 0) {
            if (!gles_guest_fault_pending() && gles_refuse("guest-read:glBufferSubData")) {
                fprintf(stderr, "[gles] glBufferSubData: cannot read %zu bytes at "
                        "guest 0x%08x\n", n, a[3]);
            }
            return -1;
        }
        return 0;
    }

    /*
     * OES_mapbuffer. A buffer's bytes live here (b->data), and the host cannot allocate guest memory, so the guest
     * shim (contrib/it-gles/mbxshim.c) passes memory of its own as a third argument, at least the buffer's size
     * (from glGetBufferParameteriv). The map copies the buffer into it, whatever the access, so a write mapping
     * that fills only part of the buffer keeps the rest; the unmap copies it back unless the mapping was read-only.
     * Asphalt 8 maps its index buffers and memcpy's into the result without checking it: answered 0, as before
     * this, it crashed in libsystem_c.
     */
    case GLES_SLOT_MAP_BUFFER: {                /* target, access, the shim's storage */
        GLESBuffer *b = gles_buffer_bound(a[0]);
        uint32_t storage = argc >= 3 ? a[2] : 0;

        if (!b || !b->size) {
            gles_reject(GL_INVALID_OPERATION);
            return 0;
        }
        if (b->map_va) {
            return b->map_va;                   /* already mapped: the pointer the app has */
        }
        if (!storage) {
            gles_refuse("map:no-guest-storage");  /* a guest package from before the shim's half */
            gles_reject(GL_OUT_OF_MEMORY);
            return 0;
        }
        if (gles_guest_rw(cpu, storage, b->data, b->size, 1) != 0) {
            if (!gles_guest_fault_pending() && gles_refuse("guest-write:glMapBuffer")) {
                fprintf(stderr, "[gles] glMapBuffer: cannot write %zu bytes at guest 0x%08x\n",
                        b->size, storage);
            }
            return 0;
        }
        b->map_va = storage;
        b->map_offset = 0;
        b->map_range = false;
        b->map_size = b->size;
        b->map_access = a[1];
        return storage;
    }

    case GLES_ID_glMapBufferRangeEXT: { /* target, offset, length, flags, storage */
        GLESBuffer *b = gles_buffer_bound(a[0]);
        uint32_t off = a[1], n = a[2], flags = a[3];
        uint32_t storage = argc >= 5 ? a[4] : 0;
        if (a[0] != GL_ARRAY_BUFFER && a[0] != GL_ELEMENT_ARRAY_BUFFER) {
            gles_reject(GL_INVALID_ENUM);
            return 0;
        }
        if (!b) {
            gles_reject(GL_INVALID_OPERATION);
            return 0;
        }
        if ((int32_t)off < 0 || (int32_t)n < 0 || off > b->size ||
            n > b->size - off || (flags & ~0x3fU)) {
            gles_reject(GL_INVALID_VALUE);
            return 0;
        }
        if (!n || b->map_va || !(flags & 3) ||
            ((flags & 1) && (flags & 0x2c)) ||
            ((flags & 0x10) && !(flags & 2))) {
            gles_reject(GL_INVALID_OPERATION);
            return 0;
        }
        if (!storage) {
            gles_reject(GL_OUT_OF_MEMORY);
            return 0;
        }
        /* Preserving invalidated data is permitted. Copying it also avoids
         * exposing uninitialized host bytes to a guest mapping. */
        if (gles_guest_rw(cpu, storage, b->data + off, n, 1) != 0) {
            return 0;
        }
        b->map_va = storage;
        b->map_offset = off;
        b->map_size = n;
        b->map_access = flags;
        b->map_range = true;
        return storage;
    }

    case GLES_ID_glFlushMappedBufferRangeEXT: {
        GLESBuffer *b = gles_buffer_bound(a[0]);
        uint32_t off = a[1], n = a[2];
        if (a[0] != GL_ARRAY_BUFFER && a[0] != GL_ELEMENT_ARRAY_BUFFER) {
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!b || !b->map_va || !b->map_range || !(b->map_access & 0x10)) {
            return gles_reject(GL_INVALID_OPERATION);
        }
        if ((int32_t)off < 0 || (int32_t)n < 0 || off > b->map_size ||
            n > b->map_size - off) {
            return gles_reject(GL_INVALID_VALUE);
        }
        /* The flush offset is relative to the mapping, not the buffer. */
        if (n && gles_guest_rw(cpu, b->map_va + off,
                              b->data + b->map_offset + off, n, 0) != 0) {
            return -1;
        }
        return 0;
    }

    case GLES_SLOT_UNMAP_BUFFER: {              /* target */
        GLESBuffer *b = gles_buffer_bound(a[0]);

        if (!b || !b->map_va) {
            gles_reject(GL_INVALID_OPERATION);
            return 0;
        }
        if ((b->map_range ? ((b->map_access & 2) && !(b->map_access & 0x10)) :
             b->map_access != 0x88B8 /* READ_ONLY */) &&
            b->map_offset <= b->size && b->map_size <= b->size - b->map_offset &&
            gles_guest_rw(cpu, b->map_va, b->data + b->map_offset, b->map_size, 0) != 0) {
            if (!gles_guest_fault_pending() && gles_refuse("guest-read:glUnmapBuffer")) {
                fprintf(stderr, "[gles] glUnmapBuffer: cannot read %u bytes at guest 0x%08x\n",
                        b->map_size, b->map_va);
            }
            return -1;                          /* reissued after the fault, or GL_FALSE */
        }
        b->map_va = b->map_size = 0;
        return 1;
    }

    case GLES_SLOT_GET_BUFFER_PARAMETERIV: {    /* target, pname, params */
        GLESBuffer *b = gles_buffer_bound(a[0]);
        uint32_t v;

        if (!b) {
            return gles_reject(GL_INVALID_OPERATION);
        }
        switch (a[1]) {
        case 0x8764: v = b->size; break;                    /* BUFFER_SIZE */
        case 0x8765: v = b->usage ? b->usage : 0x88E4; break; /* BUFFER_USAGE (STATIC_DRAW by default) */
        case 0x88BB: v = 0x88B9; break;                     /* BUFFER_ACCESS_OES: WRITE_ONLY_OES */
        case 0x88BC: v = b->map_va != 0; break;             /* BUFFER_MAPPED_OES */
        default: return gles_reject(GL_INVALID_ENUM);
        }
        if (a[2] && gles_guest_rw(cpu, a[2], &v, sizeof(v), 1) != 0) {
            return -1;
        }
        return 0;
    }

    case GLES_SLOT_GET_INTEGERV:
    case GLES_SLOT_GET_BOOLEANV:
    case GLES_SLOT_GET_FLOATV: {
        uint32_t pname = a[0];
        unsigned n = gles_query_count(pname);
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if (gh.api_version == 2 && pname >= 0x3000 && pname < 0x3008) n = 1;
#endif
        union { GLint i[16]; GLfloat f[16]; GLboolean b[16]; } v = { 0 };
        bool floating = slot == GLES_SLOT_GET_FLOATV;
        bool boolean = slot == GLES_SLOT_GET_BOOLEANV;
        bool emulated = true;

        if (!a[1] || pname == 0x8DF8) {         /* SHADER_BINARY_FORMATS: none, nothing to write */
            return 0;
        }
        if (!n) {
            gles_refuse("get:0x%x", pname);
            return gles_reject(GL_INVALID_ENUM);
        }
        switch (pname) {
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        case 0x3000 ... 0x3007:
            if (gh.api_version == 2) v.i[0] = !!(gh.clip_enabled & (1u << (pname - 0x3000)));
            else emulated = false;
            break;
        case GL_MAX_CLIP_PLANES:
            if (gh.api_version == 2) v.i[0] = 8;
            else emulated = false;
            break;
#endif
        case GL_VERTEX_ARRAY: v.i[0] = gh.vertex.enabled; break;
        case GL_MATRIX_PALETTE_OES: v.i[0] = gh.palette_on; break;
        case GL_CURRENT_PALETTE_MATRIX_OES: v.i[0] = gh.palette_current; break;
        case GL_MAX_PALETTE_MATRICES_OES: v.i[0] = GLES_MAX_PALETTE; break;
        case GL_MAX_VERTEX_UNITS_OES: v.i[0] = GLES_MAX_VERTEX_UNITS; break;
        case GL_MATRIX_INDEX_ARRAY_OES: v.i[0] = gh.matrix_index.enabled; break;
        case GL_MATRIX_INDEX_ARRAY_SIZE_OES: v.i[0] = gh.matrix_index.size; break;
        case GL_MATRIX_INDEX_ARRAY_TYPE_OES:
            v.i[0] = gh.matrix_index.type ? gh.matrix_index.type : GL_UNSIGNED_BYTE; break;
        case GL_MATRIX_INDEX_ARRAY_STRIDE_OES: v.i[0] = gh.matrix_index.stride; break;
        case GL_MATRIX_INDEX_ARRAY_BUFFER_BINDING_OES:
            v.i[0] = gh.matrix_index.vbo ? gh.matrix_index.vbo->name : 0; break;
        case GL_WEIGHT_ARRAY_OES: v.i[0] = gh.weight.enabled; break;
        case GL_WEIGHT_ARRAY_SIZE_OES: v.i[0] = gh.weight.size; break;
        case GL_WEIGHT_ARRAY_TYPE_OES: v.i[0] = gh.weight.type ? gh.weight.type : GL_FLOAT; break;
        case GL_WEIGHT_ARRAY_STRIDE_OES: v.i[0] = gh.weight.stride; break;
        case GL_WEIGHT_ARRAY_BUFFER_BINDING_OES: v.i[0] = gh.weight.vbo ? gh.weight.vbo->name : 0; break;
        case GL_COLOR_ARRAY: v.i[0] = gh.color.enabled; break;
        case GL_NORMAL_ARRAY: v.i[0] = gh.normal.enabled; break;
        case GL_TEXTURE_COORD_ARRAY:
            v.i[0] = gh.texcoord[gh.client_active_unit].enabled; break;
        case GL_COMPRESSED_TEXTURE_FORMATS:
            memcpy(v.i, gles_compressed_formats, gles_compressed_count() * sizeof(GLint));
            break;
        case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
            v.i[0] = gles_compressed_count();
            break;
        case GL_PACK_ALIGNMENT:
            v.i[0] = gh.pack_alignment ? gh.pack_alignment : 4;
            break;
        case GL_UNPACK_ALIGNMENT:
            v.i[0] = gles_unpack();
            break;
        case GL_ARRAY_BUFFER_BINDING:
            v.i[0] = gh.array_buffer ? gh.array_buffer->name : 0;
            break;
        case 0x8824: v.i[0] = 1; break;
        case 0x8a52: v.i[0] = 1; break;
        case GL_ELEMENT_ARRAY_BUFFER_BINDING:
            v.i[0] = gh.element_buffer ? gh.element_buffer->name : 0;
            break;
        case 0x85b5: /* GL_VERTEX_ARRAY_BINDING_OES */
            v.i[0] = gh.vao_binding;
            break;
        case GL_VERTEX_ARRAY_BUFFER_BINDING:
            v.i[0] = gh.vertex.vbo ? gh.vertex.vbo->name : 0;
            break;
        case GL_NORMAL_ARRAY_BUFFER_BINDING:
            v.i[0] = gh.normal.vbo ? gh.normal.vbo->name : 0;
            break;
        case GL_COLOR_ARRAY_BUFFER_BINDING:
            v.i[0] = gh.color.vbo ? gh.color.vbo->name : 0;
            break;
        case GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING: {
            const GLESBuffer *b = gh.texcoord[gh.client_active_unit].vbo;
            v.i[0] = b ? b->name : 0;
            break;
        }
        case 0x8B9A: /* GL_IMPLEMENTATION_COLOR_READ_TYPE_OES */
            v.i[0] = GL_UNSIGNED_BYTE;
            break;
        case 0x8B9B: /* GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES */
            v.i[0] = GL_RGBA;
            break;
        case 0x8CA6: /* GL_FRAMEBUFFER_BINDING_OES / GL_DRAW_FRAMEBUFFER_BINDING_APPLE */
            v.i[0] = gh.bound_framebuffer;
            break;
        case 0x8CA7: /* GL_RENDERBUFFER_BINDING_OES */
            v.i[0] = gh.bound_renderbuffer;
            break;
        case 0x8CAA: /* GL_READ_FRAMEBUFFER_BINDING_APPLE */
            v.i[0] = gh.bound_read_framebuffer;
            break;
        /* ES 2.0 names desktop GL 2.1 spells in components, or lacks. */
        case 0x8DFB: case 0x8DFC: case 0x8DFD: {    /* MAX_{VERTEX_UNIFORM,VARYING,FRAGMENT_UNIFORM}_VECTORS */
            GLenum comps = pname == 0x8DFB ? 0x8B4A : pname == 0x8DFC ? 0x8B4B : 0x8B49;
            glGetIntegerv(comps, v.i);
            v.i[0] /= 4;
            break;
        }
        case 0x8B8D: v.i[0] = gh.program; break;    /* CURRENT_PROGRAM */
        case 0x8DFA: v.i[0] = 1; break;             /* SHADER_COMPILER */
        case 0x8DF9: v.i[0] = 0; break;             /* NUM_SHADER_BINARY_FORMATS */
        case 0x8D57: v.i[0] = 0; break;             /* MAX_SAMPLES_APPLE: no multisampling here */
        case GL_MATRIX_MODE:
            if (gh.palette_mode) {
                v.i[0] = GL_MATRIX_PALETTE_OES;
                break;
            }
            /* fall through */
        default:
            emulated = false;
            if (boolean) {
                glGetBooleanv(pname, v.b);
            } else if (floating) {
                glGetFloatv(pname, v.f);
            } else {
                glGetIntegerv(pname, v.i);
            }
            break;
        }
        if (emulated && floating) {
            for (unsigned i = 0; i < n; i++) {
                v.f[i] = v.i[i];
            }
        }
        if (emulated && boolean) {
            for (unsigned i = 0; i < n; i++) {
                v.b[i] = v.i[i] != 0;
            }
        }
        gles_guest_rw(cpu, a[1], (uint8_t *)&v,
                            n * (boolean ? sizeof(GLboolean) : sizeof(GLint)), 1);
        return 0;
    }

    case GLES_SLOT_GET_POINTERV: {
        uint32_t ptr;
        switch (a[0]) {
        case GL_VERTEX_ARRAY_POINTER: ptr = gh.vertex.ptr; break;
        case GL_COLOR_ARRAY_POINTER: ptr = gh.color.ptr; break;
        case GL_NORMAL_ARRAY_POINTER: ptr = gh.normal.ptr; break;
        case GL_TEXTURE_COORD_ARRAY_POINTER:
            ptr = gh.texcoord[gh.client_active_unit].ptr; break;
        case GL_MATRIX_INDEX_ARRAY_POINTER_OES: ptr = gh.matrix_index.ptr; break;
        case GL_WEIGHT_ARRAY_POINTER_OES: ptr = gh.weight.ptr; break;
        default:
            gles_refuse("getpointer:0x%x", a[0]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (a[1]) {
            gles_guest_rw(cpu, a[1], (uint8_t *)&ptr, sizeof(ptr), 1);
        }
        return 0;
    }

    case GLES_SLOT_MATRIX_MODE:
        gles_trace_matrix_op("glMatrixMode", a[0]);
        if (a[0] == GL_MATRIX_PALETTE_OES && gh.api_version != 2) {
            gh.palette_mode = true;             /* the host keeps the mode before it */
            return 0;
        }
        glMatrixMode(a[0]);
        if (a[0] - GL_MODELVIEW <= GL_TEXTURE - GL_MODELVIEW) {
            gh.palette_mode = false;
        }
        return 0;

    case GLES_SLOT_LOAD_IDENTITY:
        gles_trace_matrix_op("glLoadIdentity", 0);
        glLoadIdentity();
        return 0;

    case GLES_SLOT_ORTHOF:                      /* l,r,b,t,n,f -- spilled */
        gles_trace_matrix_op("glOrthof", 0);
        glOrtho(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]),
                gles_f(a[3]), gles_f(a[4]), gles_f(a[5]));
        return 0;

    case GLES_SLOT_FRUSTUMF:                    /* l,r,b,t,n,f -- spilled */
        {
            static bool said;
            if (!said && getenv("IT_GLES_VERBOSE")) {
                said = true;
                fprintf(stderr, "[gles] glFrustumf(l=%g r=%g b=%g t=%g "
                        "n=%g f=%g)\n", gles_f(a[0]), gles_f(a[1]),
                        gles_f(a[2]), gles_f(a[3]), gles_f(a[4]), gles_f(a[5]));
            }
        }
        gles_trace_matrix_op("glFrustumf", 0);
        glFrustum(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]),
                  gles_f(a[3]), gles_f(a[4]), gles_f(a[5]));
        return 0;

    /* ---- matrix stack ---- */
    case GLES_SLOT_PUSH_MATRIX:
        gles_trace_matrix_op("glPushMatrix", 0);
        glPushMatrix();
        gles_matrix_stack_check("glPushMatrix");
        return 0;

    case GLES_SLOT_POP_MATRIX:
        gles_trace_matrix_op("glPopMatrix", 0);
        glPopMatrix();
        gles_matrix_stack_check("glPopMatrix");
        return 0;

    case GLES_SLOT_TRANSLATEF:                  /* x,y,z */
        glTranslatef(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]));
        return 0;

    case GLES_SLOT_SCALEF:                      /* x,y,z */
        glScalef(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]));
        return 0;

    case GLES_SLOT_ROTATEF:                     /* angle,x,y,z */
        glRotatef(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]), gles_f(a[3]));
        return 0;

    case GLES_SLOT_MULT_MATRIXF: {              /* const GLfloat m[16] */
        float m[16];
        if (!gles_fetch_params(cpu, a[0], 16, m)) {
            return -1;
        }
        glMultMatrixf(m);
        return 0;
    }

    case GLES_SLOT_LOAD_MATRIXF: {              /* const GLfloat m[16] */
        float m[16];
        GLint mm = 0;
        if (!gles_fetch_params(cpu, a[0], 16, m)) {
            return -1;
        }
        /* Report the first PROJECTION load: an app that builds its own
         * perspective matrix never calls glFrustumf at all, so this is the only
         * place its near/far convention becomes visible. */
        glGetIntegerv(GL_MATRIX_MODE, &mm);
        if (mm == GL_PROJECTION) {
            static bool said;
            if (!said && getenv("IT_GLES_VERBOSE")) {
                said = true;
                fprintf(stderr, "[gles] glLoadMatrixf(PROJECTION) "
                        "diag=(%g %g %g) m[11]=%g m[14]=%g\n",
                        m[0], m[5], m[10], m[11], m[14]);
            }
        }
        glLoadMatrixf(m);
        return 0;
    }

    case GLES_SLOT_SCALEX:                      /* x,y,z in 16.16 fixed */
        glScalef((int32_t)a[0] / 65536.0f,
                 (int32_t)a[1] / 65536.0f,
                 (int32_t)a[2] / 65536.0f);
        return 0;

    /* ---- per-fragment state ---- */
    case GLES_SLOT_BLEND_FUNC:                  /* sfactor, dfactor */
        glBlendFunc(a[0], a[1]);
        return 0;

    case GLES_SLOT_DEPTH_MASK:
        /*
         * Measured on Cube Runner: it calls this exactly once, with 0, at
         * startup, and never clears GL_DEPTH_BUFFER_BIT at all -- every one of
         * its glClear calls is GL_COLOR_BUFFER_BIT alone. So the depth buffer
         * keeps its initial value forever and GL_LESS always passes: the game
         * is a pure painter's-order renderer that sorts its own geometry back
         * to front. Worth knowing before blaming the depth attachment for
         * anything: depth is enabled here but carries no information.
         */
        glDepthMask(a[0] ? GL_TRUE : GL_FALSE);
        return 0;

    case GLES_SLOT_CLEAR_DEPTHF:
        /* ES takes a float in [0,1]; desktop GL takes a double. */
        glClearDepth(gles_f(a[0]));
        return 0;

    case GLES_SLOT_SHADE_MODEL:
        glShadeModel(a[0]);
        return 0;

    case GLES_SLOT_PIXEL_STOREI:                /* pname, param */
        /*
         * Recorded rather than forwarded. The value describes how the GUEST's
         * pixels are laid out, and it has to be applied at each upload against
         * the staging buffer -- forwarding it here would set it on a host
         * context whose alignment the intervening calls are free to change.
         * PACK and UNPACK are independent guest state.
         */
        if (a[0] == 0x85B2) {           /* UNPACK_CLIENT_STORAGE_APPLE: a hint */
            return 0;
        }
        if (a[0] == 0x8A16) {           /* UNPACK_ROW_BYTES_APPLE */
            gh.unpack_row_bytes = a[1];
            return 0;
        }
        if (a[0] != GL_UNPACK_ALIGNMENT && a[0] != GL_PACK_ALIGNMENT) {
            gles_refuse("pixelstore:0x%x", a[0]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (a[1] != 1 && a[1] != 2 && a[1] != 4 && a[1] != 8) {
            gles_refuse("pixelstore:0x%x:value", a[0]);
            return gles_reject(GL_INVALID_VALUE);
        }
        if (a[0] == GL_UNPACK_ALIGNMENT) {
            gh.unpack_alignment = a[1];
        } else {
            gh.pack_alignment = a[1];
        }
        return 0;

    case GLES_SLOT_SCISSOR:                     /* x, y, width, height */
        glScissor(a[0], a[1], a[2], a[3]);
        return 0;

    case GLES_SLOT_DEPTH_FUNC:                  /* func */
        glDepthFunc(a[0]);
        return 0;

    case GLES_SLOT_FRONT_FACE:                  /* mode */
        glFrontFace(a[0]);
        return 0;

    case GLES_SLOT_TEX_ENVI:                    /* target, pname, param */
        /* Desktop GL has no glTexEnvi -- the integer entry point is spelled
         * glTexEnvf there, and every ES 1.1 pname (GL_TEXTURE_ENV_MODE and the
         * combiner selectors) is an enum that survives the float round trip
         * exactly. */
        glTexEnvf(a[0], a[1], (GLfloat)(GLint)a[2]);
        return 0;

    case GLES_SLOT_ACTIVE_TEXTURE:              /* texture */
        glActiveTexture(a[0]);
        return 0;

    case GLES_SLOT_CLIENT_ACTIVE_TEXTURE: {     /* texture */
        /* Remembered, because it decides which unit's array the NEXT
         * glTexCoordPointer / glEnableClientState applies to. Out-of-range is
         * clamped rather than dropped: losing the call would silently steer
         * those setters at the wrong unit. */
        unsigned u = a[0] - GL_TEXTURE0;

        if (u >= GLES_MAX_TEXUNITS) {
            gles_refuse("texunit:%u", u);
            u = GLES_MAX_TEXUNITS - 1;
        }
        gh.client_active_unit = u;
        glClientActiveTexture(GL_TEXTURE0 + u);
        return 0;
    }

    case GLES_SLOT_LINE_WIDTH:
        glLineWidth(gles_f(a[0]));
        return 0;

    case GLES_SLOT_HINT:                        /* target, mode */
        /*
         * Dropped rather than forwarded. Every hint is by definition allowed to
         * do nothing, but the ES hint targets are not all desktop enums, and a
         * bad one sets GL_INVALID_ENUM -- which the guest can read back through
         * glGetError and interpret as a failure of whatever it called next.
         * Trading a no-op hint for a spurious error is a bad bargain.
         */
        return 0;

    /* ---- one-to-one forwards (2026-09-27) ---- */
    case GLES_SLOT_COPY_TEX_SUB_IMAGE_2D: {     /* target,level,xoff,yoff,x,y,w,h */
        GLenum error;
        gles_texture_begin();
        glCopyTexSubImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        error = glGetError();
        if (error) gles_reject(error);
        else if (a[0] == GL_TEXTURE_2D) gles_packed_set(a[1], 0, 0, 0, 0, NULL);
        gles_surface_forget(a[0]);
        return 0;
    }
    case GLES_SLOT_IS_ENABLED:
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        if (gh.api_version == 2 && a[0] >= 0x3000 && a[0] < 0x3008)
            return !!(gh.clip_enabled & (1u << (a[0]-0x3000)));
#endif
        if (a[0] == GL_MATRIX_PALETTE_OES && gh.api_version != 2) {
            return gh.palette_on;
        }
        return glIsEnabled(a[0]);
    case GLES_SLOT_IS_TEXTURE:
        return gles_guest_name_ok(a[0]) && glIsTexture(a[0]);
    case GLES_SLOT_LIGHT_MODELF:                /* pname, param */
        glLightModelf(a[0], gles_f(a[1]));
        return 0;
    case GLES_SLOT_LIGHT_MODELFV: {             /* pname, params */
        float p[4];
        unsigned n = a[0] == GL_LIGHT_MODEL_AMBIENT ? 4 :
                     a[0] == GL_LIGHT_MODEL_TWO_SIDE ? 1 : 0;
        if (!n) {
            gles_refuse("lightmodel:0x%x", a[0]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_params(cpu, a[1], n, p)) return -1;
        glLightModelfv(a[0], p);
        return 0;
    }
    case GLES_SLOT_LIGHTF:                      /* light, pname, param */
        glLightf(a[0], a[1], gles_f(a[2]));
        return 0;
    case GLES_SLOT_LOGIC_OP:
        glLogicOp(a[0]);
        return 0;
    case GLES_SLOT_BLEND_FUNC_SEPARATE:         /* srcRGB,dstRGB,srcA,dstA */
        glBlendFuncSeparate(a[0], a[1], a[2], a[3]);
        return 0;
    case GLES_SLOT_BLEND_EQUATION:
        glBlendEquation(a[0]);
        return 0;
    case GLES_SLOT_BLEND_EQUATION_SEPARATE:     /* modeRGB, modeAlpha */
        glBlendEquationSeparate(a[0], a[1]);
        return 0;
    case GLES_SLOT_POINT_PARAMETERF:            /* pname, param */
        glPointParameterf(a[0], gles_f(a[1]));
        return 0;
    case GLES_SLOT_POINT_PARAMETERFV: {         /* pname, params */
        float p[3];
        unsigned n = a[0] == GL_POINT_DISTANCE_ATTENUATION ? 3 : 1;
        if (!gles_fetch_params(cpu, a[1], n, p)) return -1;
        glPointParameterfv(a[0], p);
        return 0;
    }
    case GLES_SLOT_CLIP_PLANEF: {               /* plane, equation[4] */
        float p[4];
        double d[4];
        if (!gles_fetch_params(cpu, a[1], 4, p)) return -1;
        for (unsigned i = 0; i < 4; i++) d[i] = p[i];
        glClipPlane(a[0], d);
        return 0;
    }

    case GLES_SLOT_DRAW_TEXS_OES:               /* x,y,z,w,h as short/int/fixed/float */
    case GLES_SLOT_DRAW_TEXI_OES:
    case GLES_SLOT_DRAW_TEXX_OES:
    case GLES_SLOT_DRAW_TEXF_OES: {
        float v[5];
        for (unsigned i = 0; i < 5; i++) {
            v[i] = slot == GLES_SLOT_DRAW_TEXF_OES ? gles_f(a[i]) :
                   slot == GLES_SLOT_DRAW_TEXX_OES ? gles_x(a[i]) :
                   slot == GLES_SLOT_DRAW_TEXS_OES ? (float)(int16_t)a[i] :
                                                     (float)(int32_t)a[i];
        }
        gles_draw_tex(v[0], v[1], v[2], v[3], v[4]);
        gh.draws++;
        return 0;
    }
    case GLES_SLOT_DRAW_TEXSV_OES:              /* pointer to 5 values */
    case GLES_SLOT_DRAW_TEXIV_OES:
    case GLES_SLOT_DRAW_TEXXV_OES:
    case GLES_SLOT_DRAW_TEXFV_OES: {
        float v[5];
        if (slot == GLES_SLOT_DRAW_TEXSV_OES) {
            int16_t sv[5];
            if (!a[0] || gles_guest_rw(cpu, a[0], (uint8_t *)sv, sizeof sv, 0)) return -1;
            for (unsigned i = 0; i < 5; i++) v[i] = sv[i];
        } else {
            uint32_t raw[5];
            if (!a[0] || gles_guest_rw(cpu, a[0], (uint8_t *)raw, sizeof raw, 0)) return -1;
            for (unsigned i = 0; i < 5; i++) {
                v[i] = slot == GLES_SLOT_DRAW_TEXFV_OES ? gles_f(raw[i]) :
                       slot == GLES_SLOT_DRAW_TEXXV_OES ? gles_x(raw[i]) :
                                                          (float)(int32_t)raw[i];
            }
        }
        gles_draw_tex(v[0], v[1], v[2], v[3], v[4]);
        gh.draws++;
        return 0;
    }

    /*
     * OES_fixed_point, the rest of it: the *x setters every one of these engines
     * fills, forwarded to their *f counterparts. Enum-valued parameters (a fog
     * mode, a combiner selector) travel as they are; numbers are 16.16. The
     * getters convert back the same way.
     */
    case 770:                                   /* glFogx(pname, param) */
        glFogf(a[0], gles_xparam(a[0], a[1]));
        return 0;
    case 781:                                   /* glLightModelx(pname, param) */
        glLightModelf(a[0], gles_xparam(a[0], a[1]));
        return 0;
    case 804:                                   /* glPointParameterx(pname, param) */
        glPointParameterf(a[0], gles_xparam(a[0], a[1]));
        return 0;
    case 783:                                   /* glLightx(light, pname, param) */
        glLightf(a[0], a[1], gles_xparam(a[1], a[2]));
        return 0;
    case 787:                                   /* glMaterialx(face, pname, param) */
        glMaterialf(a[0], a[1], gles_xparam(a[1], a[2]));
        return 0;
    case 797:                                   /* glTexEnvx(target, pname, param) */
        glTexEnvf(a[0], a[1], gles_xparam(a[1], a[2]));
        return 0;
    case 771: case 782: case 805: {             /* glFogxv, glLightModelxv, glPointParameterxv: pname, params */
        float p[4];
        unsigned n = slot == 771 ? (a[0] == GL_FOG_COLOR ? 4 : 1) :
                     slot == 782 ? (a[0] == GL_LIGHT_MODEL_AMBIENT ? 4 :
                                    a[0] == GL_LIGHT_MODEL_TWO_SIDE ? 1 : 0) :
                                   (a[0] == GL_POINT_DISTANCE_ATTENUATION ? 3 : 1);
        if (!n) {
            gles_refuse("lightmodel:0x%x", a[0]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_xparams(cpu, a[1], a[0], n, p)) return -1;
        if (slot == 771) glFogfv(a[0], p);
        else if (slot == 782) glLightModelfv(a[0], p);
        else glPointParameterfv(a[0], p);
        return 0;
    }
    case 784: case 788: case 798: {             /* glLightxv, glMaterialxv, glTexEnvxv: target, pname, params */
        float p[4];
        unsigned n = slot == 784 ? gles_light_nparams(a[1]) :
                     slot == 788 ? gles_material_nparams(a[1]) : gles_texenv_nparams(a[0], a[1]);
        if (!n) {
            gles_refuse("%s:0x%x/0x%x", slot == 784 ? "light" : slot == 788 ? "material" : "texenv", a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_xparams(cpu, a[2], a[1], n, p)) return -1;
        if (slot == 784) glLightfv(a[0], a[1], p);
        else if (slot == 788) glMaterialfv(a[0], a[1], p);
        else glTexEnvfv(a[0], a[1], p);
        return 0;
    }
    case 800: {                                 /* glTexParameterxv(target, pname, params) */
        float p[4];
        unsigned n;
        if (a[0] == GL_TEXTURE_2D && a[1] == GL_TEXTURE_CROP_RECT_OES) {
            GLint bound = 0;
            GLint *rect = g_new0(GLint, 4);
            if (!gles_fetch_xparams(cpu, a[2], 0, 4, p)) { g_free(rect); return -1; }
            for (unsigned i = 0; i < 4; i++) rect[i] = (GLint)p[i];
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            if (!gh.crop) gh.crop = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
            g_hash_table_insert(gh.crop, GUINT_TO_POINTER((guint)bound), rect);
            return 0;
        }
        n = gles_texparam_nparams(a[0], a[1]);
        if (!n) {
            gles_refuse("texparam:0x%x/0x%x", a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_xparams(cpu, a[2], a[1], n, p)) return -1;
        glTexParameterfv(a[0], a[1], p);
        return 0;
    }
    case 766: {                                 /* glClipPlanex(plane, equation[4]) */
        float p[4];
        double d[4];
        if (!gles_fetch_xparams(cpu, a[1], 0, 4, p)) return -1;
        for (unsigned i = 0; i < 4; i++) d[i] = p[i];
        glClipPlane(a[0], d);
        return 0;
    }
    case 777: case 778: case 779: case 780: {   /* glGetLightxv, glGetMaterialxv, glGetTexEnvxv, glGetTexParameterxv */
        float p[4] = { 0 };
        unsigned n = slot == 777 ? (a[0] >= GL_LIGHT0 && a[0] <= GL_LIGHT7 ? gles_light_nparams(a[1]) : 0) :
                     slot == 778 ? ((a[0] == GL_FRONT || a[0] == GL_BACK) && a[1] != GL_AMBIENT_AND_DIFFUSE ?
                                    gles_material_nparams(a[1]) : 0) :
                     slot == 779 ? gles_texenv_nparams(a[0], a[1]) : gles_texparam_nparams(a[0], a[1]);
        if (!n) {
            gles_refuse("get:%u:0x%x/0x%x", slot, a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (slot == 777) glGetLightfv(a[0], a[1], p);
        else if (slot == 778) glGetMaterialfv(a[0], a[1], p);
        else if (slot == 779) glGetTexEnvfv(a[0], a[1], p);
        else glGetTexParameterfv(a[0], a[1], p);
        return gles_write_xparams(cpu, a[2], a[1], n, p);
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    case 774: case 775: {                       /* glGetClipPlanef/x(plane, equation[4]) */
        double d[4] = { 0 };
        float p[4];
        glGetClipPlane(a[0], d);
        for (unsigned i = 0; i < 4; i++) p[i] = d[i];
        if (slot == 774) return a[1] && gles_guest_rw(cpu, a[1], (uint8_t *)p, sizeof(p), 1) ? -1 : 0;
        return gles_write_xparams(cpu, a[1], 0, 4, p);
    }

    /* APPLE_fence, which the desktop has under the same names. Every engine of
     * these firmwares fills the eight; game engines fence their streamed
     * vertex buffers with them. */
    case 463: {                                 /* glGenFencesAPPLE(n, fences*) */
        uint32_t n = a[0];
        g_autofree GLuint *ids = NULL;
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glGenFencesAPPLE");
            return -1;
        }
        ids = g_new0(GLuint, n ? n : 1);
        glGenFencesAPPLE(n, ids);
        if (a[1] && n) gles_guest_rw(cpu, a[1], (uint8_t *)ids, n * sizeof(GLuint), 1);
        return 0;
    }
    case 464: {                                 /* glDeleteFencesAPPLE(n, fences*) */
        uint32_t n = a[0];
        g_autofree GLuint *ids = NULL;
        if (!n || !a[1]) return 0;
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glDeleteFencesAPPLE");
            return -1;
        }
        ids = g_new0(GLuint, n);
        if (gles_guest_rw(cpu, a[1], (uint8_t *)ids, n * sizeof(GLuint), 0)) return -1;
        glDeleteFencesAPPLE(n, ids);
        return 0;
    }
    case 465: glSetFenceAPPLE(a[0]); return 0;
    case 466: return glIsFenceAPPLE(a[0]);
    case 467: return glTestFenceAPPLE(a[0]);
    case 468: glFinishFenceAPPLE(a[0]); return 0;
    case 469: return glTestObjectAPPLE(a[0], a[1]);
    case 470: glFinishObjectAPPLE(a[0], a[1]); return 0;
#endif

    /* ---- lighting and fog ---- */
    case GLES_SLOT_LIGHTFV: {                   /* light, pname, params */
        float p[4];
        unsigned n = gles_light_nparams(a[1]);
        if (!n) {
            gles_refuse("light:0x%x", a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_params(cpu, a[2], n, p)) {
            return -1;
        }
        glLightfv(a[0], a[1], p);
        return 0;
    }

    case GLES_SLOT_MATERIALFV: {                /* face, pname, params */
        float p[4];
        unsigned n = gles_material_nparams(a[1]);
        if (!n) {
            gles_refuse("material:0x%x", a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_fetch_params(cpu, a[2], n, p)) {
            return -1;
        }
        glMaterialfv(a[0], a[1], p);
        return 0;
    }

    case GLES_SLOT_MATERIALF:                   /* face, pname, param */
        glMaterialf(a[0], a[1], gles_f(a[2]));
        return 0;

    case GLES_SLOT_COPY_TEX_IMAGE_2D:
        if (a[0] == GL_TEXTURE_2D) {
            GLESPVRTC *storage = gles_pvrtc_texture(false);
            if (storage && storage->immutable_levels) return gles_reject(GL_INVALID_OPERATION);
        }
        /* target, level, internalformat, x, y, w, h, border.
         * This is how an app builds a texture out of what it just drew, and
         * dropping it left the texture with no storage at all -- which an FBO
         * it is attached to then reports as INCOMPLETE. */
        if ((uint64_t)a[5] * a[6] * 4 > GLES_MAX_TEX_BYTES) {
            gles_refuse("cap:glCopyTexImage2D");
            return gles_reject(GL_INVALID_VALUE);
        }
        if (!gles_charge_texture(a[0], a[1], (uint64_t)a[5] * a[6] * 4)) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        gles_texture_begin();
        glCopyTexImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        return gles_texture_end(a[0], a[1], (GLESPVRTCLevel){0});

    case GLES_SLOT_TEX_ENVF:                    /* target, pname, param */
        glTexEnvf(a[0], a[1], gles_f(a[2]));
        return 0;

    case GLES_SLOT_TEX_ENVFV: {                 /* target, pname, params */
        float p[4];
        /* GL_TEXTURE_ENV_COLOR is the only vector parameter here; every other
         * pname takes one float, and reading four for those would fault on a
         * guest pointer to a single float. */
        unsigned n = gles_texenv_nparams(a[0], a[1]);
        if (!n) {
            gles_refuse("texenv:0x%x/0x%x", a[0], a[1]);
            return gles_reject(GL_INVALID_ENUM);
        }

        if (!gles_fetch_params(cpu, a[2], n, p)) {
            return -1;
        }
        glTexEnvfv(a[0], a[1], p);
        return 0;
    }

    case GLES_SLOT_TEX_PARAMETERX:              /* target, pname, param */
        /*
         * The value is passed RAW, not shifted.
         *
         * glTexParameterx's parameter is typed GLfixed, but every pname ES 1.1
         * accepts here is enum- or integer-valued -- the filters, the wrap
         * modes, GL_GENERATE_MIPMAP -- and those are passed as themselves. Only
         * a genuinely numeric parameter would be 16.16, and this entry point
         * has none.
         *
         * Treating it as fixed-point turned GL_LINEAR (0x2601) into 0, which is
         * GL_INVALID_ENUM, so the filter was never set and the texture kept the
         * default GL_NEAREST_MIPMAP_LINEAR -- incomplete for anything without a
         * mip chain. It showed up as SpringBoard's icons losing their
         * rounded-corner mask and gloss, both of which are composite-time
         * decoration sampled from exactly such a texture.
         */
        glTexParameteri(a[0], a[1], (int32_t)a[2]);
        return 0;

    case GLES_SLOT_READ_PIXELS: {
        /* x, y, w, h, format, type, guest void* */
        uint32_t x = a[0], y = a[1], w = a[2], h = a[3];
        uint32_t fmt = a[4], type = a[5], dst = a[6];
        size_t px = gles_texel_bytes(fmt, type), n;
        size_t align = gh.pack_alignment ? gh.pack_alignment : 4;

        if (!px) {
            gles_refuse("readpixels:0x%x/0x%x", fmt, type);
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!dst || !w || !h) {
            return 0;
        }
        /* Rows are padded to GL_PACK_ALIGNMENT, same as an upload; sizing this
         * as a bare w*h*bpp would under-allocate and truncate the last rows. */
        n = gles_image_bytes(w, h, px, align);
        if (n > GLES_MAX_TEX_BYTES) {
            gles_refuse("cap:glReadPixels");
            return gles_reject(GL_INVALID_VALUE);
        }
        if (!gles_scratch(&gh.txbuf, &gh.txbuf_size, n, "glReadPixels")) {
            return gles_reject(GL_OUT_OF_MEMORY);
        }
        /* Padding and failed host reads must not expose a previous upload. */
        memset(gh.txbuf, 0, n);
        gles_read_pixels(x, y, w, h, fmt, gles_host_type(type), px, align, gh.txbuf, n);
        int written = gles_guest_rw(cpu, dst, gh.txbuf, n, 1);
        if (trace_event_get_state_backends(TRACE_GLES_SURFACE_LOG) && w >= 640 && h >= 1000 && px == 4) {
            GLint fb = 0, rb = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &fb);
            glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT, &rb);
            size_t stride = ((size_t)w * px + align - 1) / align * align;
            const uint8_t *mid = gh.txbuf + (h / 2) * stride + (w / 2) * px;
            TRACE_PRINTF(trace_gles_surface_log,
                "[gles-transfer] readpixels ctx=%08x fb=%u rb=%u size=%ux%u fmt=%x type=%x dst=%08x write=%d fault=%u pixels=%u,%u,%u,%u\n",
                gles_cur_ctx, fb, rb, w, h, fmt, type, dst, written, gles_guest_fault_pending(), mid[0], mid[1], mid[2], mid[3]);
        }
        return written ? -1 : 0;
    }

    case GLES_SLOT_FOGF:                        /* pname, param */
        glFogf(a[0], gles_f(a[1]));
        return 0;

    case GLES_SLOT_FOGFV: {                     /* pname, params */
        float p[4];
        unsigned n = (a[0] == GL_FOG_COLOR) ? 4 : 1;
        if (!gles_fetch_params(cpu, a[1], n, p)) {
            return -1;
        }
        glFogfv(a[0], p);
        return 0;
    }

    case GLES_SLOT_FINISH:
        glFinish();
        return gles_sync_surface(cpu) ? -1 : gles_surface_flush(cpu, 0);

    case GLES_SLOT_FLUSH:
        glFlush();
        return gles_sync_surface(cpu) ? -1 : gles_surface_flush(cpu, 0);

    case GLES_SLOT_GET_ERROR:
        return gles_take_error();

    /*
     * OES framebuffer objects, executed rather than answered.
     *
     * These used to be a facade: every call returned 0, glCheckFramebufferStatus
     * always claimed COMPLETE, and every draw landed in gh.fbo no matter what
     * the guest had bound. That is accidentally correct for an app with a
     * single render target -- which is most of them, and why it survived --
     * but it silently destroys any app that renders to more than one. Binding
     * a second framebuffer did nothing, so a scene meant for an offscreen
     * texture was drawn over the drawable instead and the texture stayed
     * empty. Labyrinth's 3D level came out WHITE for exactly this reason: it
     * renders the world to a texture via glFramebufferTexture2DOES, then draws
     * that texture to the screen, and the texture it sampled was never
     * written. Its menus are UIKit, which is why only the game looked broken.
     *
     * So the names are real host names and the calls are real host calls. Only
     * the drawable framebuffer is special-cased -- see gh.fbo_drawable.
     */
    case GLES_SLOT_LOAD_MATRIXX:
    case GLES_SLOT_MULT_MATRIXX: {
        int32_t fixed[16];
        GLfloat matrix[16];
        if (!a[0] || gles_guest_rw(cpu, a[0], (uint8_t *)fixed,
                                        sizeof(fixed), 0)) {
            return -1;
        }
        for (unsigned i = 0; i < 16; i++) {
            matrix[i] = gles_x(fixed[i]);
        }
        if (slot == GLES_SLOT_LOAD_MATRIXX) {
            glLoadMatrixf(matrix);
        } else {
            glMultMatrixf(matrix);
        }
        return 0;
    }

    /* Scalar ES1.1 state, including signed 16.16 entry points. */
    case GLES_SLOT_CLEAR_STENCIL:
        glClearStencil(a[0]);
        return 0;
    case GLES_SLOT_COLOR4UB:
        glColor4ub(a[0], a[1], a[2], a[3]);
        return 0;
    case GLES_SLOT_CULL_FACE:
        glCullFace(a[0]);
        return 0;
    case GLES_SLOT_NORMAL3F:
        glNormal3f(gles_f(a[0]), gles_f(a[1]), gles_f(a[2]));
        return 0;
    case GLES_SLOT_POINT_SIZE:
        glPointSize(gles_f(a[0]));
        return 0;
    case GLES_SLOT_POLYGON_OFFSET:
        glPolygonOffset(gles_f(a[0]), gles_f(a[1]));
        return 0;
    case GLES_SLOT_STENCIL_FUNC:
        glStencilFunc(a[0], a[1], a[2]);
        return 0;
    case GLES_SLOT_STENCIL_OP:
        glStencilOp(a[0], a[1], a[2]);
        return 0;
    case GLES_SLOT_MULTI_TEX_COORD4F:
        glMultiTexCoord4f(a[0], gles_f(a[1]), gles_f(a[2]), gles_f(a[3]), gles_f(a[4]));
        return 0;
    case GLES_SLOT_SAMPLE_COVERAGE:
        glSampleCoverage(gles_f(a[0]), a[1]);
        return 0;
    case GLES_SLOT_ALPHA_FUNCX:
        glAlphaFunc(a[0], gles_x(a[1]));
        return 0;
    case GLES_SLOT_CLEAR_COLORX:
        glClearColor(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]), gles_x(a[3]));
        return 0;
    case GLES_SLOT_CLEAR_DEPTHX:
        glClearDepth(gles_x(a[0]));
        return 0;
    case GLES_SLOT_COLOR4X:
        glColor4f(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]), gles_x(a[3]));
        return 0;
    case GLES_SLOT_DEPTH_RANGEF:
        glDepthRange(gles_f(a[0]), gles_f(a[1]));
        return 0;
    case GLES_SLOT_DEPTH_RANGEX:
        glDepthRange(gles_x(a[0]), gles_x(a[1]));
        return 0;
    case GLES_SLOT_FRUSTUMX:
        glFrustum(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]), gles_x(a[3]), gles_x(a[4]), gles_x(a[5]));
        return 0;
    case GLES_SLOT_LINE_WIDTHX:
        glLineWidth(gles_x(a[0]));
        return 0;
    case GLES_SLOT_NORMAL3X:
        glNormal3f(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]));
        return 0;
    case GLES_SLOT_ORTHOX:
        glOrtho(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]), gles_x(a[3]), gles_x(a[4]), gles_x(a[5]));
        return 0;
    case GLES_SLOT_POINT_SIZEX:
        glPointSize(gles_x(a[0]));
        return 0;
    case GLES_SLOT_POLYGON_OFFSETX:
        glPolygonOffset(gles_x(a[0]), gles_x(a[1]));
        return 0;
    case GLES_SLOT_ROTATEX:
        glRotatef(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]), gles_x(a[3]));
        return 0;
    case GLES_SLOT_TRANSLATEX:
        glTranslatef(gles_x(a[0]), gles_x(a[1]), gles_x(a[2]));
        return 0;
    case GLES_SLOT_MULTI_TEX_COORD4X:
        glMultiTexCoord4f(a[0], gles_x(a[1]), gles_x(a[2]), gles_x(a[3]), gles_x(a[4]));
        return 0;
    case GLES_SLOT_SAMPLE_COVERAGEX:
        glSampleCoverage(gles_x(a[0]), a[1]);
        return 0;

    /* Object predicates must distinguish generated names from bound objects. */
    case GLES_SLOT_IS_RENDERBUFFER:
        return gles_guest_name_ok(a[0]) && glIsRenderbufferEXT(a[0]);
    case GLES_SLOT_IS_FRAMEBUFFER:
        /* Zero is the default drawable, not a framebuffer object. */
        return a[0] && gles_guest_name_ok(a[0]) &&
               (gles_is_drawable(a[0]) || glIsFramebufferEXT(a[0]));
    case GLES_SLOT_GENERATE_MIPMAP:
        return gles_generate_mipmap(a[0]);
    case GLES_SLOT_COLOR_MASK:
        glColorMask(a[0] != 0, a[1] != 0, a[2] != 0, a[3] != 0);
        return 0;
    case GLES_SLOT_STENCIL_MASK:
        glStencilMask(a[0]);
        return 0;

    case GLES_SLOT_GEN_RENDERBUFFERS:
    case GLES_SLOT_GEN_FRAMEBUFFERS: {   /* n, guest uint* */
        uint32_t n = a[0];
        g_autofree GLuint *ids = NULL;
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glGenFramebuffers");
            return -1;
        }
        ids = g_new0(GLuint, n ? n : 1);
        if (slot == GLES_SLOT_GEN_RENDERBUFFERS) {
            glGenRenderbuffersEXT(n, ids);
        } else {
            glGenFramebuffersEXT(n, ids);
        }
        if (a[1] && n) {
            gles_guest_rw(cpu, a[1], (uint8_t *)ids,
                                n * sizeof(GLuint), 1);
        }
        return 0;
    }

    case GLES_SLOT_BIND_RENDERBUFFER:    /* target, renderbuffer */
        if (!gles_guest_name_ok(a[1])) {
            gles_refuse("name:private:%u", slot);
            return gles_reject(GL_INVALID_OPERATION);
        }
        gh.bound_renderbuffer = a[1];
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, a[1]);
        return 0;

    case GLES_SLOT_BIND_FRAMEBUFFER:     /* target, framebuffer */
        if (a[0] != GL_FRAMEBUFFER_EXT && a[0] != 0x8CA8 && a[0] != 0x8CA9) {
            return gles_reject(GL_INVALID_ENUM);
        }
        if (!gles_guest_name_ok(a[1])) {
            gles_refuse("name:private:%u", slot);
            return gles_reject(GL_INVALID_OPERATION);
        }
        if (a[0] == 0x8CA8) {            /* GL_READ_FRAMEBUFFER_APPLE */
            gh.bound_read_framebuffer = a[1];
#ifndef GLES_HOST_EAGL
            glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, gles_host_fbo(a[1]));
#endif
            return 0;
        }
        if (gles_sync_surface(cpu)) return -1;
        /* Back to the default framebuffer: the offscreen passes are done. 3.1.3's
         * CoreAnimation never flushes (it double-buffers its display surfaces and
         * signals IOMobileFramebuffer itself), so this is its frame end; 4.2.1's
         * mid-frame switches are between two FBOs and stay deferred. A failed
         * write keeps the surface marked for the next flush; a batched bind has
         * no fault to raise. */
        if (!a[1]) gles_surface_flush(cpu, 0);
        /*
         * Leaving an offscreen target that was drawn into: say what it
         * actually CONTAINS. A render-to-texture pass that runs, reports no
         * error and produces a blank result is invisible otherwise -- the only
         * symptom is whatever samples it later looking wrong, arbitrarily far
         * away. The mean is enough to tell "the scene" from "the clear color".
         */
        /* Diagnostic readback stalls the GPU; never do it during normal play. */
        if (gh.offscreen_draws_here && getenv("IT_GLES_VERBOSE") &&
            atoi(getenv("IT_GLES_VERBOSE")) > 0 &&
            !gles_is_drawable(gh.bound_framebuffer)) {
            /*
             * Sample the WHOLE target, not a corner of it. A 64x64 patch at
             * (0,0) reported pure black for a 512x512 render-to-texture whose
             * content simply did not reach the corner -- the measurement said
             * "this pass drew nothing" when the truth was "this pass drew
             * somewhere else".
             */
            GLint fw = 0, fh = 0;
            g_autofree uint8_t *px = NULL;
            uint64_t r = 0, g = 0, b = 0, al = 0;
            unsigned i, cnt;
            GLint vp[4] = { 0, 0, 0, 0 };

            glGetIntegerv(GL_VIEWPORT, vp);
            fw = vp[2] > 0 ? vp[2] : 64;
            fh = vp[3] > 0 ? vp[3] : 64;
            if (fw > 1024) { fw = 1024; }
            if (fh > 1024) { fh = 1024; }
            px = g_malloc0((size_t)fw * fh * 4);
            gles_read_pixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, 4, 1, px, (size_t)fw * fh * 4);
            cnt = (unsigned)(fw * fh);
            for (i = 0; i < cnt; i++) {
                r += px[i * 4]; g += px[i * 4 + 1];
                b += px[i * 4 + 2]; al += px[i * 4 + 3];
            }
            GLint attach_obj = 0, attach_type = 0, tw = 0, th = 0;

            glGetFramebufferAttachmentParameterivEXT(
                GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &attach_type);
            glGetFramebufferAttachmentParameterivEXT(
                GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &attach_obj);
            GLESSurface *surface = gh.surfaces ?
                g_hash_table_lookup(gh.surfaces, GUINT_TO_POINTER(attach_obj)) : NULL;
            if (attach_type == GL_TEXTURE && surface) {
                tw = surface->width;
                th = surface->height;
            }
            /*
             * The geometry as well as the color. A render-to-texture that
             * comes back flat has three ordinary causes and they are told
             * apart here: an attachment that is not what the guest thinks, a
             * target with no storage (0x0), or a viewport that does not cover
             * it -- the last is easy to hit because the viewport is global
             * state and an app that forgets to set it for the offscreen pass
             * inherits the screen's.
             */
            fprintf(stderr, "[gles] offscreen fb %u after %u draws -> mean rgba "
                    "%llu,%llu,%llu,%llu  attach=type0x%x obj%d %dx%d "
                    "viewport=(%d,%d %dx%d)\n", gh.bound_framebuffer,
                    gh.offscreen_draws_here,
                    (unsigned long long)(r / cnt), (unsigned long long)(g / cnt),
                    (unsigned long long)(b / cnt), (unsigned long long)(al / cnt),
                    attach_type, attach_obj, tw, th,
                    vp[0], vp[1], vp[2], vp[3]);
        }
        gh.offscreen_draws_here = 0;
        gh.bound_framebuffer = a[1];
        if (a[0] == GL_FRAMEBUFFER_EXT) {
            gh.bound_read_framebuffer = a[1];
        }
        gh.fb_dirty = true;
#ifndef GLES_HOST_EAGL
        glBindFramebufferEXT(a[0] == 0x8CA9 ? GL_DRAW_FRAMEBUFFER_EXT : GL_FRAMEBUFFER_EXT,
                             gles_host_fbo(a[1]));
#else
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gles_host_fbo(a[1]));
#endif
        gles_drawable_depth_stencil();      /* this framebuffer's depth and stencil, if it is the drawable */
        return 0;

    case GLES_SLOT_RENDERBUFFER_STORAGE: { /* target, internalformat, w, h */
        return gles_renderbuffer_storage(a[0], a[1], a[2], a[3]);
    }

    case GLES_SLOT_FB_RENDERBUFFER: {    /* target, attach, rbtarget, rb */
        uint32_t attach = a[1], rb = a[3];

        if (!gles_guest_name_ok(rb)) {
            gles_refuse("name:private:%u", slot);
            return gles_reject(GL_INVALID_OPERATION);
        }
        if (attach == GL_COLOR_ATTACHMENT0_EXT) {
            /* Replacing the color attachment ends writes to the outgoing
             * surface as leaving the framebuffer does: mark it now, or the
             * frame's flush sees only the new attachment and never writes
             * the old one back. */
            if (gles_sync_surface(cpu)) return -1;
            /* A color renderbuffer that never got GL storage is the CA
             * drawable, so from now on this framebuffer MEANS gh.fbo. Any
             * other color attachment takes that meaning away again. */
            gles_set_drawable(gh.bound_framebuffer,
                              rb && !g_hash_table_contains(
                                  gh.rb_sized, GUINT_TO_POINTER(rb)) ? rb : 0);
        }
        gles_trace_attach("glFramebufferRenderbuffer", attach, rb);
        gh.fb_dirty = true;
        if (gles_is_drawable(gh.bound_framebuffer)) {
            /* Keep the native named attachment too, so a later allocation
             * of this shared renderbuffer can stop using the surrogate, and
             * the drawable takes the depth and stencil the app attached. */
            gles_record_drawable_attachment(a);
            if (attach != GL_COLOR_ATTACHMENT0_EXT) {
                gles_drawable_depth_stencil();
            }
            return 0;
        }
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, attach,
                                     GL_RENDERBUFFER_EXT, rb);
        return 0;
    }

    case GLES_SLOT_FB_TEXTURE_2D:        /* target, attach, textarget, tex, lvl */
        /* Attaching a texture as color makes this a real offscreen target,
         * even if the very same framebuffer was the drawable a moment ago.
         * Engines reuse ONE framebuffer object and swap its attachments --
         * save the binding, attach a texture, render, attach the drawable
         * renderbuffer back -- and Labyrinth does exactly that. Treating
         * "drawable" as a permanent property of the NAME rather than of the
         * current color attachment sent its render-to-texture pass to the
         * screen and left the texture empty, which composited as a white
         * level while the menus (UIKit) looked perfect. */
        if (!gles_guest_name_ok(a[3])) {
            gles_refuse("name:private:%u", slot);
            return gles_reject(GL_INVALID_OPERATION);
        }
        if (a[1] == GL_COLOR_ATTACHMENT0_EXT) {
            if (gles_sync_surface(cpu)) return -1;   /* as above */
            gles_set_drawable(gh.bound_framebuffer, 0);
        }
        gles_trace_attach("glFramebufferTexture2D", a[1], a[3]);
        gh.fb_dirty = true;
        if (gles_is_drawable(gh.bound_framebuffer)) {
            /* A depth texture on the drawable's framebuffer (OES_depth_texture):
             * on the named framebuffer, then the drawable takes it. */
            if (gh.bound_framebuffer) {
                glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gh.bound_framebuffer);
                glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, a[1], a[2], a[3], a[4]);
            }
            gles_drawable_depth_stencil();
            return 0;
        }
        glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, a[1], a[2], a[3], a[4]);
        return 0;

    case GLES_SLOT_DELETE_RENDERBUFFERS:
    case GLES_SLOT_DELETE_FRAMEBUFFERS: {   /* n, guest const uint* */
        uint32_t n = a[0], i;
        g_autofree GLuint *ids = NULL;
        if (n > GLES_MAX_NAMES) {
            gles_refuse("cap:glDeleteFramebuffers");
            return -1;
        }
        if (!n || !a[1]) {
            return 0;
        }
        ids = g_new0(GLuint, n);
        gles_guest_rw(cpu, a[1], (uint8_t *)ids, n * sizeof(GLuint), 0);
        if (!gles_guest_names(ids, n)) {
            gles_refuse("name:private:%u", slot);
        }
        if (slot == GLES_SLOT_DELETE_RENDERBUFFERS) {
            for (i = 0; i < n; i++) {
                g_hash_table_remove(gh.rb_sized, GUINT_TO_POINTER(ids[i]));
                if (gh.drawable_renderbuffer == ids[i]) gh.drawable_renderbuffer = 0;
                if (ids[i]) {
                    gles_charge(gles_charge_table(false),
                                gles_charge_key(GLES_CHARGE_RENDERBUFFER, ids[i], 0, 0), 0, NULL);
                }
            }
            glDeleteRenderbuffersEXT(n, ids);
        } else {
            for (i = 0; i < n; i++) {
                /* Never let the guest delete gh.fbo out from under the
                 * present path by deleting the name that stands for it. */
                if (g_hash_table_remove(gh.fbo_drawable,
                                        GUINT_TO_POINTER(ids[i]))) {
                    ids[i] = 0;
                }
                /* GL: deleting the bound framebuffer binds 0. Left pointing at the
                 * dead name, the next bind's surface sync asked the default
                 * framebuffer for COLOR_ATTACHMENT0 (INVALID_ENUM; 2.x CA's
                 * eglDestroySurface of the current pixmap). */
                if (ids[i] && ids[i] == gh.bound_framebuffer) {
                    gh.bound_framebuffer = 0;
                    gh.fb_dirty = true;
                }
                if (ids[i] && ids[i] == gh.bound_read_framebuffer) {
                    gh.bound_read_framebuffer = 0;
                }
            }
            glDeleteFramebuffersEXT(n, ids);
        }
        return 0;
    }

    case GLES_SLOT_CHECK_FB_STATUS: {
        /* Report what the host actually thinks. Claiming COMPLETE
         * unconditionally is how an app gets told its render target is fine
         * when nothing was ever attached to it. */
#ifndef GLES_HOST_EAGL
        GLenum target = a[0] == 0x8CA8 ? GL_READ_FRAMEBUFFER_EXT
                      : a[0] == 0x8CA9 ? GL_DRAW_FRAMEBUFFER_EXT
                      : GL_FRAMEBUFFER_EXT;
#else
        GLenum target = GL_FRAMEBUFFER_EXT;
#endif
        GLenum st = glCheckFramebufferStatusEXT(target);

        /*
         * SAY SO. An app that is handed a non-COMPLETE status usually gives up
         * quietly and draws nothing, so the visible result is a white or black
         * screen with no other symptom -- indistinguishable from a dozen
         * unrelated causes. Naming the status turns that into one line.
         */
        if (st != GL_FRAMEBUFFER_COMPLETE_EXT && gles_refuse("fb-status:0x%x", st)) {
            fprintf(stderr, "[gles] framebuffer %u is INCOMPLETE: status "
                    "0x%x -- the guest will most likely render nothing "
                    "into it\n", gh.bound_framebuffer, st);
        }
        return st;
    }

    case GLES_ID_glRenderbufferStorageMultisampleAPPLE: /* target, samples, internalformat, w, h */
        return gles_renderbuffer_storage_multisample(argc, a);

    case GLES_ID_glResolveMultisampleFramebufferAPPLE:
        return gles_resolve_multisample(cpu);

    case GLES_ID_glIsBuffer:
        return a[0] && gh.buffers && g_hash_table_contains(gh.buffers, GUINT_TO_POINTER(a[0]));

    case GLES_ID_glGetBufferPointerv: {         /* target, pname, void** */
        GLESBuffer *b = gles_buffer_bound(a[0]);

        if (!b) {
            return gles_reject(GL_INVALID_OPERATION);
        }
        if (a[1] != 0x88BD) {                   /* GL_BUFFER_MAP_POINTER_OES */
            return gles_reject(GL_INVALID_ENUM);
        }
        if (a[2] && gles_guest_rw(cpu, a[2], &b->map_va, sizeof(b->map_va), 1) != 0) {
            return -1;
        }
        return 0;
    }

    case GLES_SLOT_GET_RB_PARAMETERIV: { /* target, pname, guest int* */
        GLint v = 0;
        if (a[1] == 0x8CAB) {            /* GL_RENDERBUFFER_SAMPLES_APPLE: 1x fallback */
            v = 0;
        } else if (g_hash_table_contains(gh.rb_sized,
                                         GUINT_TO_POINTER(gh.bound_renderbuffer))) {
            glGetRenderbufferParameterivEXT(GL_RENDERBUFFER_EXT, a[1], &v);
        } else {
            /* The drawable: CA owns its storage, so the host renderbuffer has
             * none to report. Report the accepted layer's geometry. */
            switch (a[1]) {
            case 0x8D42: v = gh.drawable_width;  break; /* RENDERBUFFER_WIDTH_OES  */
            case 0x8D43: v = gh.drawable_height; break; /* RENDERBUFFER_HEIGHT_OES */
            case 0x8D44: v = 0x8058;         break; /* INTERNAL_FORMAT -> RGBA8 */
            default:     v = 0;              break;
            }
        }
        if (a[2]) {
            gles_guest_rw(cpu, a[2], (uint8_t *)&v, sizeof(v), 1);
        }
        return 0;
    }

    case GLES_SLOT_GET_FB_ATTACH_PARAM: { /* target, attach, pname, int* */
        GLint v = 0;

        if (!gles_a6) {
            /* Every other board's answer, as qualified: the bound renderbuffer, whatever was asked. The host's own
             * answer names the CA drawable's private surrogate texture (GL_TEXTURE), which no EAGL guest attached. */
            uint32_t bound = gh.bound_renderbuffer;
            if (a[3]) {
                gles_guest_rw(cpu, a[3], (uint8_t *)&bound, sizeof(bound), 1);
            }
            return 0;
        }
        if (!gh.bound_framebuffer) {
            return gles_reject(GL_INVALID_OPERATION);
        }
        if (a[0] == GL_FRAMEBUFFER_EXT && a[1] == GL_COLOR_ATTACHMENT0_EXT &&
            gles_is_drawable(gh.bound_framebuffer)) {
            /* The host drawable is a private texture, while EAGL attached a
             * guest renderbuffer. Report that attachment, independent of the
             * renderbuffer currently bound for storage/query operations. */
            switch (a[2]) {
            case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT:
                v = GL_RENDERBUFFER_EXT;
                break;
            case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT:
                v = GPOINTER_TO_UINT(g_hash_table_lookup(gh.fbo_drawable,
                    GUINT_TO_POINTER(gh.bound_framebuffer)));
                break;
            default:
                return gles_reject(GL_INVALID_ENUM);
            }
        } else {
            glGetFramebufferAttachmentParameterivEXT(a[0], a[1], a[2], &v);
        }
        if (a[3]) {
            gles_guest_rw(cpu, a[3], (uint8_t *)&v, sizeof(v), 1);
        }
        return 0;
    }

    default:
        {
            int64_t r;
            if (gles_es2_call(cpu, slot, argc, a, &r)) {
                return r;
            }
        }
        /* Unimplemented on purpose -- see SCOPE at the top. Returning 0 rather
         * than failing the trap keeps a guest that touches an unhandled state
         * setter running, so the call stream can still be observed end to end.
         *
         * But say so, and count it. Silence here cost real debugging time:
         * Super Monkey Ball's 3D world came through as static noise, and the
         * cause was an entry point the guest called happily and we dropped on
         * the floor without a word. A missing slot must never again be
         * invisible -- an app that renders wrong looks identical to an app
         * that renders right until something says which call went nowhere. */
        if (gles_refuse("slot:%u", slot)) {
            fprintf(stderr, "[gles] UNHANDLED %s (id %u) argc=%u -- "
                    "returning 0; the guest will render wrong\n",
                    gles_id_name(slot), slot, argc);
        }
        /* And tell the app, as the device tells it of an operation it does not support. */
        gles_reject(GL_INVALID_OPERATION);
        if (slot == GLES_ID_glDrawRangeElements) gles_debug_mark();     /* a draw that went nowhere */
        return 0;
    }
}

/*
 * Whether the host will accept GL right now.
 *
 * iOS terminates a process that issues GL commands while it is not foreground,
 * and the vCPU thread has no idea the app was backgrounded -- it will keep
 * servicing guest GL calls into a context the system has already disowned. The
 * app clears this on the way out and sets it on the way back in; the guest sees
 * the same -1 it gets from any other host refusal and falls back to software.
 */
static bool gles_allowed = true;

void gles_host_set_allowed(bool allowed)
{
    GLES_ON_ANGLE_VOID(gles_angle_host_set_allowed(allowed));
    gles_allowed = allowed;
}

#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
static GHashTable *gles_contexts, *gles_groups;
static uint32_t gles_handle = 0x80000000;

static void gles_group_unref(GLESGroup *group)
{
    if (!group || --group->refs) return;
#ifdef GLES_HOST_WEBGL
    for (unsigned i = 0; i < ARRAY_SIZE(gles_scanouts); i++) {
        if (gles_scanouts[i].group == group) gles_scanout_drop(&gles_scanouts[i], true);
    }
#endif
    if (group->root) CGLReleaseContext(group->root);
    g_hash_table_destroy(group->buffers);
    g_hash_table_destroy(group->surfaces);
    g_hash_table_destroy(group->rb_sized);
    g_hash_table_destroy(group->pvrtc);
    g_hash_table_destroy(group->packed);
    gles_charge_free(group->charged);
    if (group->glsl) g_hash_table_destroy(group->glsl);
    if (group->uloc) g_hash_table_destroy(group->uloc);
    if (group->fetch_programs) g_hash_table_destroy(group->fetch_programs);
    g_free(group);
}

static void gles_context_free(GLESHost *state)
{
    if (state->vaos) { g_hash_table_destroy(state->vaos); }
    GLESArray *arrays[] = { &state->vertex, &state->color, &state->normal, &state->pointsize,
                            &state->weight, &state->matrix_index };
    for (unsigned i = 0; i < ARRAY_SIZE(arrays); i++) {
        gles_buffer_destroy(arrays[i]->vbo);
        g_free(arrays[i]->buf); g_free(arrays[i]->fbuf);
    }
    for (unsigned i = 0; i < GLES_MAX_TEXUNITS; i++) {
        gles_buffer_destroy(state->texcoord[i].vbo);
        g_free(state->texcoord[i].buf); g_free(state->texcoord[i].fbuf);
    }
    for (unsigned i = 0; i < GLES_MAX_ATTRIBS; i++) {
        gles_buffer_destroy(state->attr[i].vbo);
        g_free(state->attr[i].buf); g_free(state->attr[i].fbuf);
    }
    gles_buffer_destroy(state->array_buffer);
    gles_buffer_destroy(state->element_buffer);
    g_free(state->ibuf); g_free(state->txbuf); g_free(state->zerobuf);
    g_free(state->decbuf); g_free(state->readback); g_free(state->skin);
    if (state->fbo_drawable) g_hash_table_destroy(state->fbo_drawable);
    if (state->glsl) g_hash_table_destroy(state->glsl);
    if (state->uloc) g_hash_table_destroy(state->uloc);
    if (state->fetch_programs) g_hash_table_destroy(state->fetch_programs);
    if (state->cgl) {
        CGLSetCurrentContext(state->cgl);
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        gles_queries_free(state);
#endif
        glDeleteFramebuffersEXT(1, &state->fbo);
        if (state->sync_fbo) glDeleteFramebuffersEXT(1, &state->sync_fbo);
        if (state->copy_fbo) glDeleteFramebuffersEXT(1, &state->copy_fbo);
        if (state->resolve_fbo) glDeleteFramebuffersEXT(1, &state->resolve_fbo);
        if (state->fetch_barrier_fbo) glDeleteFramebuffersEXT(1, &state->fetch_barrier_fbo);
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
        if (state->fetch_position_buffer) glDeleteBuffers(1, &state->fetch_position_buffer);
#endif
        glDeleteTextures(1, &state->tex);
        if (state->feedback_tex) glDeleteTextures(1, &state->feedback_tex);
        glDeleteRenderbuffersEXT(1, &state->depth);
        CGLSetCurrentContext(NULL);
        CGLReleaseContext(state->cgl);
    }
    gles_group_unref(state->group);
    if (!state->group) {
        if (state->buffers) g_hash_table_destroy(state->buffers);
        if (state->surfaces) g_hash_table_destroy(state->surfaces);
        if (state->rb_sized) g_hash_table_destroy(state->rb_sized);
        if (state->pvrtc) g_hash_table_destroy(state->pvrtc);
        if (state->packed) g_hash_table_destroy(state->packed);
        gles_charge_free(state->charged);
    }
    gles_charge_free(state->own_charged);
    if (gh_current == state) gh_current = &gh_legacy;
    if (state == &gh_legacy) memset(state, 0, sizeof(*state));
    else g_free(state);
}

static int64_t gles_context_operation(unsigned slot, unsigned ctx, unsigned argc,
                                      const uint32_t *args)
{
    if (!gles_contexts) {
        gles_contexts = g_hash_table_new(g_direct_hash, g_direct_equal);
        gles_groups = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    if (slot == GLES_OP_NEW_SHAREGROUP) {
        if (argc || gles_handle == UINT32_MAX ||
            g_hash_table_size(gles_groups) >= GLES_MAX_CONTEXTS) return -1;
        GLESGroup *group = g_new0(GLESGroup, 1);
        group->refs = 1;
        group->buffers = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gles_buffer_destroy);
        group->surfaces = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
        group->rb_sized = g_hash_table_new(g_direct_hash, g_direct_equal);
        group->pvrtc = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
        group->packed = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
        group->charged = g_hash_table_new(g_direct_hash, g_direct_equal);
        uint32_t handle = ++gles_handle;
        g_hash_table_insert(gles_groups, GUINT_TO_POINTER(handle), group);
        return handle;
    }
    if (slot == GLES_OP_NEW_CONTEXT) {
        if ((argc != 1 && argc != 2) || gles_handle == UINT32_MAX ||
            g_hash_table_size(gles_contexts) >= GLES_MAX_CONTEXTS) return -1;
        if (argc == 2 && args[1] != 1 && args[1] != 2) return -1;
        GLESGroup *group = g_hash_table_lookup(gles_groups, GUINT_TO_POINTER(args[0]));
        if (!group) return -1;
        if (!gles_begin_context()) return -1;
        GLESHost *state = g_new0(GLESHost, 1);
        state->api_version = argc == 2 ? args[1] : 0;
        state->group = group; group->refs++;
        state->buffers = group->buffers;
        state->surfaces = group->surfaces;
        state->rb_sized = group->rb_sized;
        state->pvrtc = group->pvrtc;
        state->packed = group->packed;
        state->charged = group->charged;
        uint32_t handle = ++gles_handle;
        g_hash_table_insert(gles_contexts, GUINT_TO_POINTER(handle), state);
        if (trace_event_get_state_backends(TRACE_GLES_CONTEXT_LOG)) TRACE_PRINTF(trace_gles_context_log, "[gles-context] created %08x %p api=%u\n", handle, (void *)state, state->api_version);
        return handle;
    }
    if (slot == GLES_OP_DELETE_CONTEXT) {
        if (argc) return -1;
        GLESHost *state = g_hash_table_lookup(gles_contexts, GUINT_TO_POINTER(ctx));
        if (!state) return -1;
        g_hash_table_remove(gles_contexts, GUINT_TO_POINTER(ctx));
        gles_end_context();
        if (trace_event_get_state_backends(TRACE_GLES_CONTEXT_LOG)) TRACE_PRINTF(trace_gles_context_log, "[gles-context] deleted %08x %p initialized=%d\n", ctx, (void *)state, state->inited);
        gles_context_free(state);
        return 0;
    }
    if (slot == GLES_OP_DELETE_SHAREGROUP) {
        if (argc != 1) return -1;
        GLESGroup *group = g_hash_table_lookup(gles_groups, GUINT_TO_POINTER(args[0]));
        if (!group) return -1;
        g_hash_table_remove(gles_groups, GUINT_TO_POINTER(args[0]));
        gles_group_unref(group);
        return 0;
    }
    return -1;
}

static void gles_drop_all(void);
#include "gles-host-snapshot.c.inc"

/* A guest reboot cannot send destruction calls for its old processes.
 * Drop every native context and DMA alias before the new kernel runs.
 * Keep handles monotonic so a stale request cannot name a new context. */
static void gles_drop_all(void)
{
#ifdef GLES_HOST_WEBGL
    memset(gles_scanouts, 0, sizeof(gles_scanouts));    /* their memory is another machine's by now */
#endif
    if (gles_contexts) {
        GHashTableIter it;
        gpointer value;
        g_hash_table_iter_init(&it, gles_contexts);
        while (g_hash_table_iter_next(&it, NULL, &value))
            gles_context_free(value);
        g_hash_table_remove_all(gles_contexts);
        g_hash_table_iter_init(&it, gles_groups);
        while (g_hash_table_iter_next(&it, NULL, &value))
            gles_group_unref(value);
        g_hash_table_remove_all(gles_groups);
    }
    gles_context_free(&gh_legacy);
    qatomic_set(&gles_live_contexts, 0);
    if (gles_save_blocker) migrate_del_blocker(&gles_save_blocker);
}
#endif

void gles_host_reset(void)
{
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    gles_snapshot_register();
#endif
    GLES_ON_ANGLE_VOID(gles_angle_host_reset());
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    gles_drop_all();
#endif
}

int64_t gles_host_call(CPUState *cpu, uint32_t slot, uint32_t ctx,
                       uint32_t argc, const uint32_t *a)
{
    GLES_ON_ANGLE(gles_angle_host_call(cpu, slot, ctx, argc, a));
    uint64_t t0;
    int64_t r;

    if (!gles_allowed) {
        return -1;
    }

    if (slot >= GLES_OP_NEW_SHAREGROUP && slot <= GLES_OP_DELETE_CONTEXT) {
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
        r = gles_context_operation(slot, ctx, argc, a);
        if (r < 0) gles_refuse("context:op:%u", slot);
        return r;
#else
        return 0; /* legacy EAGL backend, no native-context handles */
#endif
    }
#if !defined(GLES_HOST_EAGL) || defined(GLES_HOST_ANGLE)
    GLESHost *state = gles_contexts ? g_hash_table_lookup(gles_contexts, GUINT_TO_POINTER(ctx)) : NULL;
    if (ctx >= 0x80000000 && !state) {
        gles_refuse("context:unknown");
        return -1;
    }
    gh_current = state ? state : &gh_legacy;
#endif
    gles_read_switches();
    if (!gles_host_init()) {
        gles_refuse("host:no-context");
        return -1;
    }

    gles_platform_make_current();
    if (gles_a6) {
        gles_refresh_drawable_binding();
    }

    gh.calls++;
    gles_cur_ctx = ctx;
    t0 = gles_t();
    int64_t st0 = gles_obj_stats > 0 ? g_get_monotonic_time() : 0;
    if (gles_strict) {
        /*
         * Attribute GL errors to the call that RAISED them.
         *
         * glGetError reports the first error since it was last called, so a
         * check placed anywhere else blames whichever call happened to look
         * next -- which is how a real GL_INVALID_OPERATION first showed up
         * pinned on an innocent glPushMatrix. Draining immediately before and
         * reading immediately after is the only attribution that holds, and it
         * is what turns "something in this frame is wrong" into a slot number.
         */
        while (glGetError() != GL_NO_ERROR) {
            /* drain whatever was pending from before this call */
        }
        r = gles_host_call_1(cpu, slot, ctx, argc, a);
        gles_host_error(slot, argc, a);
    } else {
        r = gles_host_call_1(cpu, slot, ctx, argc, a);
    }
    {
        /* IT_GLES_CALL_TRACE=N: the first N calls, with arguments and result. */
        static long budget = -1;
        if (budget < 0) {
            const char *e = getenv("IT_GLES_CALL_TRACE");
            budget = e ? atol(e) : 0;
        }
        if (budget > 0) {
            budget--;
            fprintf(stderr, "[gles-call] %08x %4u(%u)", ctx, slot, argc);
            for (uint32_t i = 0; i < MAX(argc, 4) && i < 10; i++) {
                fprintf(stderr, " %x", i < argc ? a[i] : 0);
            }
            fprintf(stderr, " -> %" PRId64 "\n", r);
        }
    }
    {
        /* A runtime capture also includes clears, copies and attachment
         * changes, which draw-only diagnostics miss. Bounded and opt-in; no
         * GL queries or GPU readbacks are added to the normal call path. */
        if (!trace_event_get_state_backends(TRACE_GLES_CALL_LOG)) {
            gh.diagnostic_call_count = 0;
        } else if (gh.diagnostic_call_count < 256) {
            enum { max_arguments = 12 }; /* guest-gles protocol argument bound */
            char arguments[max_arguments * 12 + 1];
            size_t used = 0;
            arguments[0] = 0;
            for (unsigned i = 0; i < MIN(argc, max_arguments); i++) {
                used += snprintf(arguments + used, sizeof(arguments) - used,
                                 "%s%08x", i ? "," : "", a[i]);
            }
            TRACE_PRINTF(trace_gles_call_log,
                "[gles-call] %u ctx=%08x fb=%u rb=%u slot=%u %s(%u) [%s] -> %" PRId64 "\n",
                ++gh.diagnostic_call_count, ctx, gh.bound_framebuffer, gh.bound_renderbuffer,
                slot, gles_id_name(slot), argc, arguments, r);
        }
    }
    if (st0) {
        uint64_t elapsed = g_get_monotonic_time() - st0;
        gles_us_call += elapsed;
        if (slot < ARRAY_SIZE(gles_slot_us)) {
            gles_slot_us[slot] += elapsed; gles_slot_calls[slot]++;
        }
    }
    {
        /*
         * -trace gles_obj_log: every 10 s of host time, the live counts of the
         * GL objects the guest created (gen minus delete, all contexts) and the
         * calls/draws/flushes since the last line. For soak tests: a count that
         * only grows is a leak, a flush rate that stalls is a stuck compositor.
         */
        static int64_t tex, fbo, rb, buf, prog, next;
        static uint64_t calls, draws, flushes;
        gles_obj_stats = trace_event_get_state_backends(TRACE_GLES_OBJ_LOG);
        if (gles_obj_stats) {
            int64_t now = g_get_monotonic_time();
            calls++;
            switch (slot) {
            case 98:  tex += a[0]; break;           /* glGenTextures */
            case 59:  tex -= a[0]; break;           /* glDeleteTextures */
            case 674: fbo += a[0]; break;
            case 673: fbo -= a[0]; break;
            case 668: rb += a[0]; break;
            case 667: rb -= a[0]; break;
            case 644: buf += a[0]; break;
            case 643: buf -= a[0]; break;
            case 594: case 597: prog++; break;      /* create shader / program */
            case 591: prog--; break;                /* delete shader or program */
            case 65: case 67: draws++; break;
            case 89: case 90: flushes++; break;
            }
            if (now >= next) {
                if (next) {
                    TRACE_PRINTF(trace_gles_obj_log, "[gles-obj] live tex=%" PRId64 " fbo=%" PRId64
                            " rb=%" PRId64 " buf=%" PRId64 " shader+prog=%" PRId64
                            " | 10s: calls=%" PRIu64 " draws=%" PRIu64
                            " flush=%" PRIu64 " call-ms=%" PRId64 " sync-ms=%" PRId64
                            " refresh-ms=%" PRId64 "\n", tex, fbo, rb, buf, prog,
                            calls, draws, flushes, gles_us_call / 1000,
                            gles_us_sync / 1000, gles_us_refresh / 1000);
                }
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
                if (next) TRACE_PRINTF(trace_gles_obj_log,
                    "[gles-batch] triangles=%" PRIu64 " native-draws=%" PRIu64 "\n",
                    gles_fetch_batch_triangles, gles_fetch_batch_draws);
                gles_fetch_batch_triangles = gles_fetch_batch_draws = 0;
#endif
                for (unsigned rank = 0; rank < 5; rank++) {
                    unsigned top = 0;
                    for (unsigned slot = 1; slot < ARRAY_SIZE(gles_slot_us); slot++)
                        if (gles_slot_us[slot] > gles_slot_us[top]) top = slot;
                    if (!gles_slot_us[top]) break;
                    TRACE_PRINTF(trace_gles_obj_log,
                        "[gles-cost] slot=%u %s calls=%" PRIu64 " host-us=%" PRIu64 "\n",
                        top, gles_id_name(top), gles_slot_calls[top], gles_slot_us[top]);
                    gles_slot_us[top] = 0;
                }
                memset(gles_slot_us, 0, sizeof(gles_slot_us));
                memset(gles_slot_calls, 0, sizeof(gles_slot_calls));
                calls = draws = flushes = 0;
                gles_us_call = gles_us_sync = gles_us_refresh = 0;
                next = now + 10 * G_USEC_PER_SEC;
            }
        }
    }
    gh.t_call += gles_t() - t0;
    return r;
}

void gles_host_leave(void)
{
    GLES_ON_ANGLE_VOID(gles_angle_host_leave());
#ifdef GLES_HOST_ANGLE
    if (angle_current) {
        CGLSetCurrentContext(NULL);
    }
#endif
}

void gles_host_stats(uint64_t *draws, uint64_t *presents)
{
    GLES_ON_ANGLE_VOID(gles_angle_host_stats(draws, presents));
    *draws = gh.draws;
    *presents = gh.presents;
}

#if !defined(GLES_HOST_ANGLE) || defined(GLES_HOST_ANGLE_ONLY)
static char *gles_get_renderer(Object *obj, Error **errp)
{
#if defined(GLES_HOST_ANGLE_ONLY)
    return g_strdup("angle");
#elif defined(GLES_HOST_WITH_ANGLE)
    if (gles_on_angle) return g_strdup("angle");
#endif
    return g_strdup("cgl");
}

static void gles_set_renderer(Object *obj, const char *value, Error **errp)
{
    bool angle = !strcmp(value, "angle");
#ifdef GLES_HOST_ANGLE_ONLY
    if (!angle) {
        error_setg(errp, "gl-renderer is angle on this build, not '%s'", value);
        return;
    }
    if (!gles_angle_load()) {
        fprintf(stderr, "[gles] gl-renderer=angle: ANGLE libraries are not available\n");
    }
    return;
#else
    if (!angle && strcmp(value, "cgl")) {
        error_setg(errp, "gl-renderer is cgl or angle, not '%s'", value);
        return;
    }
#ifdef GLES_HOST_WITH_ANGLE
    gles_on_angle = angle && gles_angle_host_available();
    if (gles_on_angle == angle) return;
#endif
    if (angle) fprintf(stderr, "[gles] gl-renderer=angle: ANGLE is not available here; the GL bridge stays on CGL\n");
#endif
}

void gles_host_class_init(ObjectClass *oc)
{
    object_class_property_add_str(oc, "gl-renderer", gles_get_renderer, gles_set_renderer);
    object_class_property_set_description(oc, "gl-renderer",
        "The GL bridge's host renderer: cgl, or angle");
}
#endif
